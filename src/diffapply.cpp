#include "diffapply.hpp"
#include "raii.hpp"
#include "protected.hpp"
#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <optional>
#include <set>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace mk {
namespace {

constexpr size_t kMaxDiffFileBytes = 4 * 1024 * 1024;
constexpr size_t kMaxDiffSections = 64;

struct HunkLine {
  char kind = ' '; // ' ', '-', '+'
  std::string text; // without trailing \r/\n
  bool no_newline = false;
  bool bare = false; // empty diff line read as empty context
};

struct Hunk {
  int old_start = 1;
  int old_count = 1;
  std::vector<HunkLine> body;

  std::vector<std::pair<char, std::string>> old_seq() const {
    std::vector<std::pair<char, std::string>> out;
    for (const auto &l : body) {
      if (l.kind == ' ' || l.kind == '-')
        out.emplace_back(l.kind, l.text);
    }
    return out;
  }
};

struct Section {
  std::string old_path;
  std::string new_path;
  std::string error;
  std::vector<Hunk> hunks;
};

std::string_view strip_line_ending(std::string_view s) noexcept {
  while (!s.empty() && (s.back() == '\n' || s.back() == '\r'))
    s.remove_suffix(1);
  return s;
}

// A bare CR separates lines only in classic Mac text. Elsewhere it is line
// content, and splitting there would leave half a line behind after an edit.
std::vector<std::string> split_keepends(std::string_view text) {
  const char eol = text.find('\n') == std::string_view::npos ? '\r' : '\n';
  std::vector<std::string> lines;
  for (size_t start = 0; start < text.size();) {
    const size_t end = std::min(text.find(eol, start), text.size() - 1) + 1;
    lines.emplace_back(text.substr(start, end - start));
    start = end;
  }
  return lines;
}

std::string detect_line_ending(const std::vector<std::string> &lines) {
  bool saw_cr = false;
  for (const auto &l : lines) {
    if (l.size() >= 2 && l[l.size() - 2] == '\r' && l.back() == '\n')
      return "\r\n";
    if (!l.empty() && l.back() == '\n')
      return "\n";
    if (!l.empty() && l.back() == '\r')
      saw_cr = true;
  }
  return saw_cr ? "\r" : "\n";
}

std::string strip_markdown_fence(std::string_view raw) {
  auto lines = split_keepends(raw);
  size_t first = 0;
  while (first < lines.size() && trim(lines[first]).empty())
    ++first;
  if (first >= lines.size())
    return std::string(raw);
  std::string head = trim(lines[first]);
  if (!head.starts_with("```"))
    return std::string(raw);
  size_t last = lines.size();
  while (last > first + 1 && trim(lines[last - 1]).empty())
    --last;
  if (last > first + 1 && trim(lines[last - 1]) == "```") {
    std::string out;
    out.reserve(raw.size());
    for (size_t i = first + 1; i + 1 < last; ++i)
      out += lines[i];
    return out;
  }
  return std::string(raw);
}

bool starts_with_header_prefix(std::string_view line,
                               std::string_view prefix) noexcept {
  return line.size() > prefix.size() && line.starts_with(prefix) &&
         (line[prefix.size()] == ' ' || line[prefix.size()] == '\t');
}

bool is_section_header(const std::vector<std::string> &lines, size_t idx) {
  if (idx + 1 >= lines.size())
    return false;
  return starts_with_header_prefix(lines[idx], "---") &&
         starts_with_header_prefix(lines[idx + 1], "+++");
}

bool parse_hunk_header(std::string_view line, int &old_start, int &old_count,
                       int &new_count) noexcept {
  if (!line.starts_with("@@ -"))
    return false;
  size_t pos = 4;
  auto parse_num = [&](long long &out) noexcept -> bool {
    if (pos >= line.size() ||
        !std::isdigit(static_cast<unsigned char>(line[pos])))
      return false;
    long long v = 0;
    while (pos < line.size() &&
           std::isdigit(static_cast<unsigned char>(line[pos]))) {
      v = v * 10 + (line[pos] - '0');
      if (v > 10000000)
        return false;
      ++pos;
    }
    out = v;
    return true;
  };
  long long os = 0, oc = 1, ns = 0, nc = 1;
  if (!parse_num(os))
    return false;
  if (pos < line.size() && line[pos] == ',') {
    ++pos;
    if (!parse_num(oc))
      return false;
  }
  if (pos + 2 >= line.size() || line[pos] != ' ' || line[pos + 1] != '+')
    return false;
  pos += 2;
  if (!parse_num(ns))
    return false;
  if (pos < line.size() && line[pos] == ',') {
    ++pos;
    if (!parse_num(nc))
      return false;
  }
  if (pos + 3 > line.size() || line.substr(pos, 3) != " @@")
    return false;
  old_start = static_cast<int>(os);
  old_count = static_cast<int>(oc);
  new_count = static_cast<int>(nc);
  return true;
}

// Git C-quotes header paths with control or, by default, non-ASCII bytes.
std::optional<std::string> unquote_path(std::string_view quoted) {
  std::string out;
  for (size_t i = 0; i < quoted.size(); ++i) {
    if (quoted[i] == '\0')
      return std::nullopt;
    if (quoted[i] != '\\' || i + 1 == quoted.size()) {
      out += quoted[i];
      continue;
    }
    const char c = quoted[++i];
    if (c >= '0' && c <= '3' && i + 2 < quoted.size() &&
        quoted[i + 1] >= '0' && quoted[i + 1] <= '7' &&
        quoted[i + 2] >= '0' && quoted[i + 2] <= '7') {
      const char decoded =
          static_cast<char>((c - '0') * 64 + (quoted[i + 1] - '0') * 8 +
                            (quoted[i + 2] - '0'));
      if (decoded == '\0')
        return std::nullopt;
      out += decoded;
      i += 2;
    } else {
      constexpr std::string_view names = "abtnvfr", bytes = "\a\b\t\n\v\f\r";
      const auto known = names.find(c);
      out += known == std::string_view::npos ? c : bytes[known];
    }
  }
  return out;
}

std::optional<std::string> parse_header_path(std::string_view line,
                                             size_t prefix_len) {
  std::string_view rest = strip_line_ending(line.substr(prefix_len));
  if (rest.find('\0') != std::string_view::npos)
    return std::nullopt;
  // Strip optional tab-delimited timestamp from `diff -u`.
  auto tab = rest.find('\t');
  if (tab != std::string_view::npos)
    rest = rest.substr(0, tab);
  std::string out = trim(std::string(rest));
  if (out.size() >= 2 && out.front() == '"' && out.back() == '"') {
    auto unquoted =
        unquote_path(std::string_view(out).substr(1, out.size() - 2));
    if (!unquoted)
      return std::nullopt;
    out = std::move(*unquoted);
  }
  if (out.find('\0') != std::string::npos)
    return std::nullopt;
  return out;
}

std::vector<Section> parse_diff(std::string_view diff_text,
                                bool allow_headerless) {
  std::string clean = strip_markdown_fence(diff_text);
  auto lines = split_keepends(clean);
  std::vector<Section> sections;
  size_t i = 0, n = lines.size();

  auto parse_hunks = [&](Section &sec) {
    auto &hunks = sec.hunks;
    while (i < n) {
      int old_start = 1, old_count = 1, new_count = 1;
      if (parse_hunk_header(lines[i], old_start, old_count, new_count)) {
        Hunk h;
        h.old_start = old_start;
        h.old_count = old_count;
        size_t complete_size = 0;
        int old_seen = 0, new_seen = 0;
        ++i;
        while (i < n) {
          const bool hunk_complete =
              old_seen >= old_count && new_seen >= new_count;
          if (hunk_complete && !complete_size)
            complete_size = h.body.size();
          int d1 = 0, d2 = 0, d3 = 0;
          if (parse_hunk_header(lines[i], d1, d2, d3) ||
              (hunk_complete && is_section_header(lines, i)))
            break;
          const std::string &ln = lines[i];
          if (!ln.empty() && ln[0] == '\\') {
            if (!h.body.empty())
              h.body.back().no_newline = true;
          } else if (!ln.empty() &&
                     (ln[0] == ' ' || ln[0] == '-' || ln[0] == '+')) {
            h.body.push_back(
                {ln[0],
                 std::string(strip_line_ending(std::string_view(ln).substr(1))),
                 false});
            if (ln[0] == ' ' || ln[0] == '-')
              ++old_seen;
            if (ln[0] == ' ' || ln[0] == '+')
              ++new_seen;
          } else if (strip_line_ending(ln).empty()) {
            // Bare empty line inside hunk treated as empty context line.
            h.body.push_back({' ', "", false});
            h.body.back().bare = true;
            ++old_seen;
            ++new_seen;
          } else if (ln.starts_with("diff --git ") || ln.starts_with("index ")) {
            break;
          } else if (!hunk_complete && !ln.starts_with("```") &&
                     sec.error.empty()) {
            // Dropping the line would silently lose requested content.
            sec.error = "Diff line " + std::to_string(i + 1) +
                        " inside a hunk needs a ' ', '-' or '+' prefix";
          }
          ++i;
        }
        // Blank separators after the declared lines are not file content.
        while (complete_size && h.body.size() > complete_size &&
               h.body.back().bare)
          h.body.pop_back();
        hunks.push_back(std::move(h));
        continue;
      }
      if (is_section_header(lines, i))
        break;
      ++i;
    }
  };

  while (i < n) {
    if (is_section_header(lines, i)) {
      Section sec;
      auto old_p = parse_header_path(lines[i], 3);
      auto new_p = parse_header_path(lines[i + 1], 3);
      if (!old_p || !new_p) {
        sec.error = "Diff header path contains embedded NUL byte";
      } else {
        sec.old_path = std::move(*old_p);
        sec.new_path = std::move(*new_p);
      }
      i += 2;
      parse_hunks(sec);
      sections.push_back(std::move(sec));
      if (sections.size() > kMaxDiffSections)
        break;
      continue;
    }
    int old_start = 1, old_count = 1, new_count = 1;
    if (allow_headerless && sections.empty() &&
        parse_hunk_header(lines[i], old_start, old_count, new_count)) {
      Section sec;
      parse_hunks(sec);
      sections.push_back(std::move(sec));
      continue;
    }
    ++i;
  }
  return sections;
}

// Git emits renames, mode changes, binary files and empty files without hunks.
// Returns the first such header, because skipping it would report success for
// a change that was never made.
std::string section_without_hunks(std::string_view diff_text) {
  const std::string clean = strip_markdown_fence(diff_text);
  std::string header;
  bool hunks = false;
  for (const auto &line : split_keepends(clean)) {
    int start = 0, before = 0, after = 0;
    if (line.starts_with("diff --git ")) {
      if (!header.empty() && !hunks)
        return header;
      header = strip_line_ending(line);
      hunks = false;
    } else if (parse_hunk_header(line, start, before, after)) {
      hunks = true;
    }
  }
  return hunks ? std::string{} : header;
}

std::optional<size_t> match_hunk_pos(const Hunk &hunk,
                                     const std::vector<std::string> &file_lines,
                                     int fuzz) {
  auto old_seq = hunk.old_seq();
  if (old_seq.empty()) {
    // "@@ -N,0" inserts after line N, unlike nonempty ranges that start at N.
    long long p = static_cast<long long>(hunk.old_start) - (hunk.old_count > 0);
    if (p < 0)
      p = 0;
    if (static_cast<size_t>(p) > file_lines.size())
      p = static_cast<long long>(file_lines.size());
    return static_cast<size_t>(p);
  }
  if (old_seq.size() > file_lines.size())
    return std::nullopt;

  auto matches_at = [&](size_t pos, int max_fuzz) -> bool {
    int mismatches = 0;
    bool anchored = false;
    for (size_t j = 0; j < old_seq.size(); ++j) {
      std::string_view actual = strip_line_ending(file_lines[pos + j]);
      if (old_seq[j].first == '-') {
        if (actual != old_seq[j].second)
          return false;
        anchored = true;
      } else if (actual != old_seq[j].second) {
        if (++mismatches > max_fuzz)
          return false;
      } else {
        anchored |= !trim(std::string(actual)).empty();
      }
    }
    return anchored || mismatches == 0;
  };

  long long start = static_cast<long long>(hunk.old_start) - 1;
  long long limit = static_cast<long long>(file_lines.size() - old_seq.size());
  auto nearby = [&](int max_fuzz) -> std::optional<size_t> {
    for (int d = 0; d <= fuzz; ++d)
      for (long long cand : {start - d, start + d})
        if (cand >= 0 && cand <= limit &&
            matches_at(static_cast<size_t>(cand), max_fuzz))
          return static_cast<size_t>(cand);
    return std::nullopt;
  };
  // Exact context anywhere outranks a fuzzy match at the stated line. Short
  // context would otherwise match whatever happens to sit there.
  if (auto exact = nearby(0))
    return exact;

  // If LLM line numbers drifted outside +/-fuzz, scan the whole file for a
  // UNIQUE exact match (0 context mismatches) so we never misapply.
  std::optional<size_t> unique_pos;
  for (size_t cand = 0; cand <= static_cast<size_t>(limit); ++cand) {
    if (matches_at(cand, 0)) {
      if (unique_pos.has_value())
        return std::nullopt; // Ambiguous — refuse safely.
      unique_pos = cand;
    }
  }
  if (unique_pos)
    return unique_pos;
  for (int mismatches = 1; mismatches <= fuzz; ++mismatches)
    if (auto close = nearby(mismatches))
      return close;
  return std::nullopt;
}

TextDiffResult apply_hunks_to_text(std::string_view original,
                                   const std::vector<Hunk> &hunks, int fuzz) {
  TextDiffResult out;
  if (hunks.empty()) {
    out.error = "Diff section contains no valid @@ hunks";
    return out;
  }
  auto file_lines = split_keepends(original);
  std::string ending = detect_line_ending(file_lines);

  struct Planned {
    size_t pos;
    size_t old_len;
    const Hunk *hunk;
    size_t order;
  };
  std::vector<Planned> plan;
  plan.reserve(hunks.size());

  for (size_t idx = 0; idx < hunks.size(); ++idx) {
    auto pos = match_hunk_pos(hunks[idx], file_lines, fuzz);
    if (!pos.has_value()) {
      out.error = "Hunk #" + std::to_string(idx + 1) + " (near line " +
                  std::to_string(hunks[idx].old_start) +
                  ") did not match current file contents";
      return out;
    }
    size_t old_len = hunks[idx].old_seq().size();
    plan.push_back({*pos, old_len, &hunks[idx], idx});
  }

  // Reject overlapping hunk matches before mutating.
  std::sort(plan.begin(), plan.end(), [](const Planned &a, const Planned &b) {
    if (a.pos != b.pos)
      return a.pos < b.pos;
    return a.order < b.order;
  });
  for (size_t k = 1; k < plan.size(); ++k) {
    if (plan[k - 1].pos + plan[k - 1].old_len > plan[k].pos) {
      out.error = "Overlapping diff hunks detected; split or regenerate the patch";
      return out;
    }
  }

  // Apply bottom-up so earlier line indices remain valid.
  for (size_t k = plan.size(); k-- > 0;) {
    const auto &p = plan[k];
    std::vector<std::string> replacement;
    size_t cursor = p.pos;
    for (const auto &hl : p.hunk->body) {
      if (hl.kind == ' ') {
        if (cursor < file_lines.size()) {
          std::string line = file_lines[cursor++];
          if (hl.no_newline)
            line = std::string(strip_line_ending(line));
          replacement.push_back(std::move(line));
        }
      } else if (hl.kind == '-') {
        ++cursor;
      } else if (hl.kind == '+') {
        replacement.push_back(hl.no_newline ? hl.text : (hl.text + ending));
      }
    }
    file_lines.erase(file_lines.begin() + static_cast<std::ptrdiff_t>(p.pos),
                     file_lines.begin() +
                         static_cast<std::ptrdiff_t>(p.pos + p.old_len));
    file_lines.insert(file_lines.begin() + static_cast<std::ptrdiff_t>(p.pos),
                      replacement.begin(), replacement.end());
  }

  std::string merged;
  merged.reserve(original.size());
  for (size_t i = 0; i < file_lines.size(); ++i) {
    const auto &l = file_lines[i];
    merged += l;
    // Only the final line may stay unterminated.
    if (i + 1 < file_lines.size() && (l.empty() || l.back() != ending.back()))
      merged += ending;
  }
  out.ok = true;
  out.result = std::move(merged);
  out.hunks_applied = static_cast<int>(plan.size());
  return out;
}

bool has_parent_ref(const fs::path &p) {
  for (const auto &part : p) {
    if (part == "..")
      return true;
  }
  return false;
}

std::string normalize_rel_target(std::string_view raw, const fs::path &root,
                                 std::string_view fallback_path) {
  if (raw.starts_with("a/") || raw.starts_with("b/"))
    raw.remove_prefix(2);
  std::string cleaned = trim(std::string(raw));
  if (cleaned.empty() || cleaned == "/dev/null")
    cleaned = trim(std::string(fallback_path));
  if (cleaned.empty() || cleaned.find('\0') != std::string::npos)
    return cleaned;
  fs::path p(cleaned);
  if (p.is_absolute()) {
    std::error_code root_ec, path_ec;
    auto can_root = fs::weakly_canonical(root, root_ec);
    auto can_p = fs::weakly_canonical(p, path_ec);
    if (!root_ec && !path_ec) {
      auto rel = can_p.lexically_relative(can_root);
      if (!rel.empty() && !has_parent_ref(rel))
        return rel.lexically_normal().generic_string();
    }
    return cleaned; // Will fail containment check below.
  }
  return p.lexically_normal().generic_string();
}

bool open_workspace_regular_nofollow(const fs::path &can_root,
                                     const fs::path &norm_rel, UniqueFd &fd_out,
                                     bool &exists_out, std::string &err_out) {
  fd_out.reset();
  exists_out = false;

  std::vector<std::string> parts;
  for (const auto &part : norm_rel) {
    std::string s = part.string();
    if (s.empty() || s == ".")
      continue;
    if (s == "..") {
      err_out = "Diff target escapes workspace: " + norm_rel.string();
      return false;
    }
    parts.push_back(std::move(s));
  }
  if (parts.empty()) {
    err_out = "Empty target path in diff";
    return false;
  }

  UniqueFd dir(::open(can_root.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
  if (!dir) {
    err_out =
        "Cannot open workspace root: " + std::string(std::strerror(errno));
    return false;
  }

  for (size_t i = 0; i + 1 < parts.size(); ++i) {
    UniqueFd next(::openat(dir.get(), parts[i].c_str(),
                           O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    if (!next) {
      if (errno == ENOENT) {
        exists_out = false;
        return true;
      }
      if (errno == ELOOP) {
        err_out = "Refusing symlink in diff target path: " + norm_rel.string();
        return false;
      }
      if (errno == ENOTDIR) {
        err_out =
            "Diff target parent is not a directory: " + norm_rel.string();
        return false;
      }
      err_out = "Cannot open diff target directory component: " +
                std::string(std::strerror(errno));
      return false;
    }
    dir = std::move(next);
  }

  const std::string &leaf = parts.back();
  UniqueFd file_fd(::openat(dir.get(), leaf.c_str(),
                            O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC));
  if (!file_fd) {
    if (errno == ENOENT) {
      exists_out = false;
      return true;
    }
    if (errno == ELOOP) {
      err_out = "Refusing symlink in diff target path: " + norm_rel.string();
      return false;
    }
    if (errno == ENOTDIR) {
      err_out = "Diff target parent is not a directory: " + norm_rel.string();
      return false;
    }
    err_out = "Cannot open diff target: " + std::string(std::strerror(errno));
    return false;
  }

  struct stat st{};
  if (::fstat(file_fd.get(), &st) != 0) {
    err_out = "Cannot stat diff target: " + std::string(std::strerror(errno));
    return false;
  }
  if (!S_ISREG(st.st_mode)) {
    err_out = "Diff target is not a regular file: " + norm_rel.string();
    return false;
  }
  if (st.st_size < 0 || static_cast<size_t>(st.st_size) > kMaxDiffFileBytes) {
    err_out = "File exceeds 4 MiB diff size limit";
    return false;
  }

  exists_out = true;
  fd_out = std::move(file_fd);
  return true;
}

bool validate_target_path(const fs::path &root, std::string_view rel_str,
                          UniqueFd &fd_out, bool &exists_out,
                          std::string &err_out) {
  fd_out.reset();
  exists_out = false;
  if (rel_str.empty()) {
    err_out = "Empty target path in diff";
    return false;
  }
  if (rel_str.find('\0') != std::string_view::npos) {
    err_out = "Diff target path contains embedded NUL byte";
    return false;
  }
  fs::path rel(rel_str);
  if (rel.is_absolute()) {
    err_out = "Diff target must be inside the workspace: " + std::string(rel_str);
    return false;
  }
  auto norm = rel.lexically_normal();
  if (norm.empty() || norm == "." || has_parent_ref(norm)) {
    err_out = "Diff target escapes workspace: " + std::string(rel_str);
    return false;
  }
  if (protected_path(norm)) {
    err_out = "Protected path cannot be modified by diff: " + norm.string();
    return false;
  }
  std::error_code ec;
  fs::path can_root = fs::canonical(root, ec);
  if (ec) {
    err_out = "Cannot resolve workspace root";
    return false;
  }
  return open_workspace_regular_nofollow(can_root, norm, fd_out, exists_out,
                                         err_out);
}

bool read_regular_fd(const UniqueFd &fd, std::string &out, std::string &err) {
  struct stat st{};
  if (::fstat(fd.get(), &st) != 0) {
    err = "Cannot stat target: " + std::string(std::strerror(errno));
    return false;
  }
  if (!S_ISREG(st.st_mode)) {
    err = "Target is not a regular file";
    return false;
  }
  if (st.st_size < 0 || static_cast<size_t>(st.st_size) > kMaxDiffFileBytes) {
    err = "File exceeds 4 MiB diff size limit";
    return false;
  }
  out.clear();
  out.reserve(static_cast<size_t>(st.st_size));
  char buf[8192];
  while (true) {
    ssize_t n = ::read(fd.get(), buf, sizeof(buf));
    if (n > 0) {
      out.append(buf, static_cast<size_t>(n));
      if (out.size() > kMaxDiffFileBytes) {
        err = "File exceeds 4 MiB diff size limit";
        return false;
      }
    } else if (n == 0) {
      break;
    } else if (errno == EINTR) {
      continue;
    } else {
      err = std::string("Read failed: ") + std::strerror(errno);
      return false;
    }
  }
  return true;
}

} // namespace

TextDiffResult apply_unified_diff_text(const std::string &original_text,
                                       const std::string &diff_text, int fuzz) {
  auto sections = parse_diff(diff_text, true);
  if (sections.empty()) {
    TextDiffResult r;
    r.error = "No valid unified diff hunks found";
    return r;
  }
  if (sections.size() > 1) {
    TextDiffResult r;
    r.error = "Expected single-file diff, found multiple file sections";
    return r;
  }
  if (!sections.front().error.empty()) {
    TextDiffResult r;
    r.error = sections.front().error;
    return r;
  }
  return apply_hunks_to_text(original_text, sections.front().hunks, fuzz);
}

DiffApplyResult build_diff_changes(const fs::path &root,
                                   const std::string &diff_text,
                                   const std::string &fallback_path, int fuzz) {
  DiffApplyResult out;
  if (const auto header = section_without_hunks(diff_text); !header.empty()) {
    out.error = "Unsupported diff section without @@ hunks (rename, mode, "
                "binary or empty-file change): " +
                header + ". Nothing was applied; use edit for that file";
    return out;
  }
  auto sections = parse_diff(diff_text, !fallback_path.empty());
  if (sections.empty()) {
    out.error = "No valid unified diff sections or @@ hunks found";
    return out;
  }
  if (sections.size() > kMaxDiffSections) {
    out.error = "Diff touches too many files (limit " +
                std::to_string(kMaxDiffSections) + ")";
    return out;
  }

  std::set<std::string> seen_targets;
  for (const auto &sec : sections) {
    if (!sec.error.empty()) {
      out.error = sec.error;
      return out;
    }
    if (sec.new_path == "/dev/null") {
      out.error =
          "Unified diff file deletion (+++ /dev/null) is not supported; use "
          "edit with remove: true instead";
      return out;
    }
    std::string target_rel =
        normalize_rel_target(sec.new_path, root, fallback_path);
    // Without diff prefixes both headers name the same file, so a/ or b/ can
    // be a real directory. Prefer it over the stripped path when it exists.
    std::error_code real_ec;
    if (sec.old_path == sec.new_path && sec.new_path.size() > 2 &&
        (sec.new_path.starts_with("a/") || sec.new_path.starts_with("b/")) &&
        fs::is_regular_file(root / sec.new_path, real_ec))
      target_rel = fs::path(sec.new_path).lexically_normal().generic_string();
    if (target_rel.empty()) {
      out.error = "Diff section is missing a target path (provide +++ path or "
                  "`path` argument)";
      return out;
    }
    if (!seen_targets.insert(target_rel).second) {
      out.error = "Duplicate file section in diff: " + target_rel;
      return out;
    }

    UniqueFd target_fd;
    bool exists = false;
    std::string err;
    if (!validate_target_path(root, target_rel, target_fd, exists, err)) {
      out.error = err;
      return out;
    }

    std::string before;
    bool is_create = (sec.old_path == "/dev/null");
    if (exists) {
      if (is_create) {
        out.error = "Diff claims new file (--- /dev/null) but target already "
                    "exists: " +
                    target_rel;
        return out;
      }
      if (!read_regular_fd(target_fd, before, err)) {
        out.error = err;
        return out;
      }
    } else if (!is_create) {
      out.error = "Target file does not exist: " + target_rel;
      return out;
    }

    auto applied = apply_hunks_to_text(before, sec.hunks, fuzz);
    if (!applied.ok) {
      out.error = target_rel + ": " + applied.error;
      return out;
    }
    if (!valid_utf8(applied.result)) {
      out.error = target_rel + ": resulting file is not valid UTF-8";
      return out;
    }

    Json change = {{"path", target_rel},
                   {"before", exists ? before : ""},
                   {"after", applied.result},
                   {"whole_file", true}};
    if (exists) {
      if (before.empty())
        change["expect_empty"] = true;
    } else {
      change["create"] = true;
    }
    out.changes.push_back(std::move(change));
    out.files += 1;
    out.hunks += applied.hunks_applied;
  }

  out.ok = true;
  return out;
}

} // namespace mk
