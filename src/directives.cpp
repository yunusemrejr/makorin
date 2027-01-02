#include "directives.hpp"
#include "directives_data.hpp"
#include "raii.hpp"
#include "state.hpp"
#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <set>
#include <sstream>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>

namespace mk {
namespace {

constexpr int kMaxWalkDepth = 32;
constexpr std::int64_t kVolatileMtimeSentinel = -2;
constexpr std::uint64_t kVolatileSizeSentinel = 0;
constexpr std::string_view kVolatileMarker =
    "<!-- AUTO-GENERATED & AUTOMATICALLY UPDATED FILE";

struct DirCloser {
  DIR *d = nullptr;
  explicit DirCloser(DIR *dir) noexcept : d(dir) {}
  ~DirCloser() noexcept {
    if (d)
      ::closedir(d);
  }
  DirCloser(const DirCloser &) = delete;
  DirCloser &operator=(const DirCloser &) = delete;
};

struct FingerprintEntry {
  std::string canonical_path;
  std::uint64_t dev = 0;
  std::uint64_t ino = 0;
  std::int64_t mtime_ns = 0;
  std::uint64_t size = 0;
};

bool is_ascii_space(char c) noexcept {
  return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

std::string_view trim_sv(std::string_view sv) noexcept {
  while (!sv.empty() && is_ascii_space(sv.front()))
    sv.remove_prefix(1);
  while (!sv.empty() && is_ascii_space(sv.back()))
    sv.remove_suffix(1);
  return sv;
}

std::string collapse_ws(std::string_view sv) {
  std::string out;
  out.reserve(sv.size());
  bool prev_space = true;
  for (char c : sv) {
    if (is_ascii_space(c)) {
      if (!prev_space) {
        out.push_back(' ');
        prev_space = true;
      }
    } else {
      out.push_back(c);
      prev_space = false;
    }
  }
  while (!out.empty() && out.back() == ' ')
    out.pop_back();
  return out;
}

std::string utf8_safe_trim(std::string_view input, std::size_t max_chars) {
  std::string s = collapse_ws(input);
  if (s.size() <= max_chars)
    return s;
  if (max_chars == 0)
    return {};

  // Prefer the latest sentence boundary ". " with pos in [30, max_chars).
  if (max_chars >= 32) {
    const std::size_t search_end = max_chars - 1;
    std::size_t best = std::string::npos;
    std::size_t pos = s.find(". ", 30);
    while (pos != std::string::npos && pos < search_end) {
      best = pos;
      pos = s.find(". ", pos + 1);
    }
    if (best != std::string::npos)
      return s.substr(0, best + 1);
  }

  if (max_chars <= 3) {
    std::size_t cut = max_chars;
    while (cut > 0 && (static_cast<unsigned char>(s[cut]) & 0xC0) == 0x80)
      --cut;
    return s.substr(0, cut);
  }

  const std::size_t limit = max_chars - 3;
  std::size_t cut = limit;
  const std::size_t sp = s.rfind(' ', limit);
  if (sp != std::string::npos && sp > 0)
    cut = sp;
  while (cut > 0 && (static_cast<unsigned char>(s[cut]) & 0xC0) == 0x80)
    --cut;
  while (cut > 0 && s[cut - 1] == ' ')
    --cut;
  if (cut == 0)
    cut = limit;
  while (cut > 0 && (static_cast<unsigned char>(s[cut]) & 0xC0) == 0x80)
    --cut;
  return s.substr(0, cut) + "...";
}

bool is_markdown_filename(std::string_view name) {
  const std::string low = lower_ascii(name);
  return low.ends_with(".md") || low.ends_with(".markdown");
}

std::string_view strip_md_extension(std::string_view name) {
  if (name.size() >= 9) {
    const std::string low = lower_ascii(name.substr(name.size() - 9));
    if (low == ".markdown")
      return name.substr(0, name.size() - 9);
  }
  if (name.size() >= 3) {
    const std::string low = lower_ascii(name.substr(name.size() - 3));
    if (low == ".md")
      return name.substr(0, name.size() - 3);
  }
  return name;
}

std::string_view basename_sv(std::string_view path) noexcept {
  const std::size_t slash = path.rfind('/');
  return slash == std::string_view::npos ? path : path.substr(slash + 1);
}

bool is_fence_open(std::string_view line, char &fence_char,
                   std::size_t &fence_len) noexcept {
  std::size_t spaces = 0;
  while (spaces < line.size() && line[spaces] == ' ' && spaces < 4)
    ++spaces;
  if (spaces >= 4 || spaces >= line.size())
    return false;
  const char ch = line[spaces];
  if (ch != '`' && ch != '~')
    return false;
  std::size_t len = 0;
  while (spaces + len < line.size() && line[spaces + len] == ch)
    ++len;
  if (len < 3)
    return false;
  fence_char = ch;
  fence_len = len;
  return true;
}

bool is_fence_close(std::string_view line, char fence_char,
                    std::size_t fence_len) noexcept {
  std::size_t spaces = 0;
  while (spaces < line.size() && line[spaces] == ' ' && spaces < 4)
    ++spaces;
  if (spaces >= 4 || spaces >= line.size())
    return false;
  std::size_t len = 0;
  while (spaces + len < line.size() && line[spaces + len] == fence_char)
    ++len;
  if (len < fence_len)
    return false;
  for (std::size_t i = spaces + len; i < line.size(); ++i) {
    if (!is_ascii_space(line[i]))
      return false;
  }
  return true;
}

bool is_horizontal_rule(std::string_view line) noexcept {
  const std::string_view t = trim_sv(line);
  if (t.size() < 3)
    return false;
  char marker = '\0';
  std::size_t count = 0;
  for (char c : t) {
    if (c == ' ' || c == '\t')
      continue;
    if (c != '-' && c != '*' && c != '_')
      return false;
    if (marker == '\0')
      marker = c;
    else if (c != marker)
      return false;
    ++count;
  }
  return count >= 3;
}

bool is_table_separator(std::string_view line) noexcept {
  const std::string_view t = trim_sv(line);
  if (t.empty() || t.find('|') == std::string_view::npos ||
      t.find('-') == std::string_view::npos)
    return false;
  for (char c : t) {
    if (c != '|' && c != '-' && c != ':' && c != ' ' && c != '\t')
      return false;
  }
  return true;
}

std::string_view strip_leading_emphasis(std::string_view sv) noexcept {
  std::size_t n = 0;
  while (n < sv.size() && n < 2 && (sv[n] == '*' || sv[n] == '_'))
    ++n;
  sv.remove_prefix(n);
  return sv;
}

std::string_view extract_explicit_label(std::string_view line) {
  std::string_view s = trim_sv(line);
  s = strip_leading_emphasis(s);
  const std::string low = lower_ascii(s.substr(0, std::min<std::size_t>(s.size(), 10)));
  std::size_t label_len = 0;
  if (low.starts_with("scope"))
    label_len = 5;
  else if (low.starts_with("summary"))
    label_len = 7;
  else
    return {};
  s.remove_prefix(label_len);
  s = strip_leading_emphasis(s);
  if (s.empty() || s.front() != ':')
    return {};
  s.remove_prefix(1);
  s = strip_leading_emphasis(s);
  return trim_sv(s);
}

bool is_yaml_block_or_null(std::string_view val) {
  const std::string_view t = trim_sv(val);
  if (t.empty() || t == "~")
    return true;
  if (lower_ascii(t) == "null")
    return true;
  if (t.front() == '|' || t.front() == '>') {
    bool rest_ok = true;
    for (std::size_t i = 1; i < t.size(); ++i) {
      const char c = t[i];
      if (c != '-' && c != '+' && !std::isdigit(static_cast<unsigned char>(c))) {
        rest_ok = false;
        break;
      }
    }
    if (rest_ok)
      return true;
  }
  return false;
}

std::string unquote_yaml_scalar(std::string_view val) {
  std::string_view t = trim_sv(val);
  if (t.size() >= 2 &&
      ((t.front() == '"' && t.back() == '"') ||
       (t.front() == '\'' && t.back() == '\''))) {
    t = t.substr(1, t.size() - 2);
  }
  return std::string(trim_sv(t));
}

// Parse optional leading YAML frontmatter; returns (body_offset, scalar_summary).
std::pair<std::size_t, std::string> parse_frontmatter(std::string_view text) {
  if (!text.starts_with("---"))
    return {0, {}};
  const std::size_t first_nl = text.find('\n');
  if (first_nl == std::string_view::npos)
    return {0, {}};
  const std::string_view first_line = trim_sv(text.substr(0, first_nl));
  if (first_line != "---")
    return {0, {}};

  std::size_t pos = first_nl + 1;
  std::size_t close_after = std::string_view::npos;
  std::string found_scope, found_summary, found_desc;

  while (pos < text.size()) {
    const std::size_t nl = text.find('\n', pos);
    const std::string_view raw_line =
        nl == std::string_view::npos ? text.substr(pos)
                                     : text.substr(pos, nl - pos);
    const std::size_t next_pos =
        nl == std::string_view::npos ? text.size() : nl + 1;
    const std::string_view line = trim_sv(raw_line);
    if (line == "---" || line == "...") {
      close_after = next_pos;
      break;
    }
    if (!line.empty() && line.front() != '#') {
      const std::size_t colon = line.find(':');
      if (colon != std::string_view::npos && colon > 0) {
        const std::string key = lower_ascii(trim_sv(line.substr(0, colon)));
        const std::string_view raw_val = trim_sv(line.substr(colon + 1));
        if (!is_yaml_block_or_null(raw_val)) {
          std::string val = unquote_yaml_scalar(raw_val);
          if (!val.empty()) {
            if (key == "scope" && found_scope.empty())
              found_scope = std::move(val);
            else if (key == "summary" && found_summary.empty())
              found_summary = std::move(val);
            else if (key == "description" && found_desc.empty())
              found_desc = std::move(val);
          }
        }
      }
    }
    pos = next_pos;
  }

  if (close_after == std::string_view::npos)
    return {0, {}};
  if (!found_scope.empty())
    return {close_after, std::move(found_scope)};
  if (!found_summary.empty())
    return {close_after, std::move(found_summary)};
  return {close_after, std::move(found_desc)};
}

std::string_view strip_prose_prefix(std::string_view line) noexcept {
  std::string_view s = trim_sv(line);
  if (s.starts_with("> "))
    s = trim_sv(s.substr(2));
  else if (s == ">")
    return {};
  if (s.starts_with("- ") || s.starts_with("* ") || s.starts_with("+ "))
    return trim_sv(s.substr(2));
  std::size_t i = 0;
  while (i < s.size() && std::isdigit(static_cast<unsigned char>(s[i])))
    ++i;
  if (i > 0 && i + 1 < s.size() && (s[i] == '.' || s[i] == ')') &&
      s[i + 1] == ' ') {
    return trim_sv(s.substr(i + 2));
  }
  return s;
}

std::string_view strip_heading_marks(std::string_view line) noexcept {
  std::string_view s = trim_sv(line);
  std::size_t hashes = 0;
  while (hashes < s.size() && s[hashes] == '#')
    ++hashes;
  if (hashes == 0 || hashes > 6 || hashes >= s.size() ||
      (s[hashes] != ' ' && s[hashes] != '\t'))
    return {};
  s = trim_sv(s.substr(hashes));
  if (!s.empty() && s.back() == '#') {
    std::size_t end = s.size();
    while (end > 0 && s[end - 1] == '#')
      --end;
    if (end == 0 || s[end - 1] == ' ' || s[end - 1] == '\t')
      s = trim_sv(s.substr(0, end));
  }
  return s;
}

std::string expand_home(std::string_view raw) {
  if (raw == "~")
    return env("HOME");
  if (raw.starts_with("~/"))
    return env("HOME") + std::string(raw.substr(1));
  return std::string(raw);
}

std::int64_t stat_mtime_ns(const struct stat &st) noexcept {
  return static_cast<std::int64_t>(st.st_mtim.tv_sec) * 1000000000LL +
         static_cast<std::int64_t>(st.st_mtim.tv_nsec);
}

bool read_regular_bounded(const fs::path &full, std::size_t max_bytes,
                          struct stat &out_st, std::string &out_content,
                          std::string &out_error, bool nofollow = false) {
  UniqueFd fd(::open(full.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK |
                                     (nofollow ? O_NOFOLLOW : 0)));
  if (!fd) {
    out_error = std::strerror(errno);
    return false;
  }
  if (::fstat(fd.get(), &out_st) != 0) {
    out_error = std::strerror(errno);
    return false;
  }
  if (!S_ISREG(out_st.st_mode)) {
    out_error = "not a regular file";
    return false;
  }
  const int fl = ::fcntl(fd.get(), F_GETFL);
  if (fl < 0 || ::fcntl(fd.get(), F_SETFL, fl & ~O_NONBLOCK) != 0) {
    out_error = std::strerror(errno);
    return false;
  }
  if (out_st.st_size < 0 ||
      static_cast<std::uint64_t>(out_st.st_size) > max_bytes) {
    out_error = "oversized";
    return false;
  }
  out_content.clear();
  out_content.reserve(static_cast<std::size_t>(out_st.st_size));
  char buf[8192];
  for (;;) {
    const ssize_t n = ::read(fd.get(), buf, sizeof(buf));
    if (n < 0) {
      if (errno == EINTR)
        continue;
      out_error = std::strerror(errno);
      return false;
    }
    if (n == 0)
      break;
    if (out_content.size() + static_cast<std::size_t>(n) > max_bytes) {
      out_error = "oversized";
      return false;
    }
    out_content.append(buf, static_cast<std::size_t>(n));
  }
  return true;
}

bool is_subagents_present(const DirectivesBundle &bundle) {
  for (const auto &f : bundle.active_files) {
    if (lower_ascii(basename_sv(f.display_name)) == "subagents.md")
      return true;
  }
  return false;
}

void walk_dir(const fs::path &dir_path, const fs::path &rel_prefix, int depth,
              std::set<std::pair<dev_t, ino_t>> &visited_dirs,
              std::set<std::string> &seen_canonical,
              std::set<std::string> &seen_display_names,
              std::vector<FingerprintEntry> &fp_entries,
              DirectivesBundle &bundle, bool &cap_warned) {
  if (depth > kMaxWalkDepth) {
    bundle.warnings.push_back("Directive directory nesting limit reached: " +
                              dir_path.string());
    return;
  }
  DIR *raw_dir = ::opendir(dir_path.c_str());
  if (!raw_dir)
    return;
  DirCloser dir_guard(raw_dir);
  const int dfd = ::dirfd(raw_dir);
  if (dfd < 0)
    return;

  std::vector<std::string> names;
  while (struct dirent *ent = ::readdir(raw_dir)) {
    const std::string_view name(ent->d_name);
    if (name == "." || name == ".." || name.empty() || name.front() == '.')
      continue;
    names.emplace_back(name);
  }
  std::sort(names.begin(), names.end());

  for (const std::string &name : names) {
    struct stat st{};
    if (::fstatat(dfd, name.c_str(), &st, 0) != 0) {
      if (is_markdown_filename(name)) {
        struct stat lst{};
        if (::fstatat(dfd, name.c_str(), &lst, AT_SYMLINK_NOFOLLOW) == 0 &&
            S_ISLNK(lst.st_mode)) {
          const std::string rel = (rel_prefix / name).generic_string();
          bundle.warnings.push_back("Skipped dangling directive symlink: " +
                                    rel);
        }
      }
      continue;
    }
    const fs::path child_full = dir_path / name;
    const fs::path child_rel = rel_prefix / name;
    if (S_ISDIR(st.st_mode)) {
      if (!visited_dirs.insert({st.st_dev, st.st_ino}).second)
        continue;
      walk_dir(child_full, child_rel, depth + 1, visited_dirs, seen_canonical,
               seen_display_names, fp_entries, bundle, cap_warned);
      continue;
    }
    if (!is_markdown_filename(name))
      continue;
    const std::string display = child_rel.generic_string();
    if (!S_ISREG(st.st_mode)) {
      bundle.warnings.push_back("Skipped non-regular directive: " + display);
      continue;
    }

    std::error_code ec;
    fs::path canon = fs::canonical(child_full, ec);
    if (ec)
      canon = child_full.lexically_normal();
    const std::string canon_str = canon.string();
    if (seen_canonical.contains(canon_str))
      continue;
    if (seen_canonical.size() >= kMaxDirectiveFiles) {
      if (!cap_warned) {
        bundle.warnings.push_back(
            "Directive file limit reached (128); remaining files skipped.");
        cap_warned = true;
      }
      return;
    }

    struct stat fst{};
    std::string content;
    std::string err;
    if (!read_regular_bounded(child_full, kMaxDirectiveBytes, fst, content,
                              err)) {
      if (err == "oversized") {
        bundle.warnings.push_back("Skipped oversized directive (>128 KiB): " +
                                  display);
      } else {
        bundle.warnings.push_back("Skipped unreadable directive '" + display +
                                  "': " + err);
      }
      continue;
    }
    seen_canonical.insert(canon_str);

    const bool is_empty = trim(content).empty();
    if (!is_empty && !seen_display_names.insert(lower_ascii(display)).second) {
      bundle.warnings.push_back(
          "Duplicate directive name '" + display + "' skipped (" + canon_str +
          "); first definition takes precedence.");
      continue;
    }

    const bool is_vol = is_volatile_directive(content);
    const bool mask_volatile = is_vol;
    fp_entries.push_back(FingerprintEntry{
        canon_str,
        static_cast<std::uint64_t>(fst.st_dev),
        mask_volatile ? 0 : static_cast<std::uint64_t>(fst.st_ino),
        mask_volatile ? kVolatileMtimeSentinel : stat_mtime_ns(fst),
        mask_volatile ? kVolatileSizeSentinel
                      : static_cast<std::uint64_t>(content.size())});

    if (is_empty) {
      bundle.empty_files.push_back(display);
      continue;
    }

    DirectiveFile df;
    df.display_name = display;
    df.summary = extract_directive_summary(content);
    df.bytes = content.size();
    df.content = std::move(content);
    df.canonical_path = std::move(canon);
    df.volatile_file = is_vol;
    bundle.active_files.push_back(std::move(df));
  }
}

} // namespace

fs::path default_directives_dir() {
  return config_path().parent_path() / "directives";
}

bool is_volatile_directive(std::string_view content) noexcept {
  return content.substr(0, 512).find(kVolatileMarker) != std::string_view::npos;
}

std::string directive_read_identity(const DirectiveFile &file) {
  if (file.volatile_file && lower_ascii(basename_sv(file.display_name)) == "computer.md") {
    const auto end = file.content.find("\n## Live snapshot\n");
    if (end != std::string::npos)
      return sha256_hex(file.content.substr(0, end));
  }
  return sha256_hex(file.content);
}

std::string extract_directive_summary(std::string_view content,
                                      std::size_t max_chars) {
  if (content.starts_with("\xEF\xBB\xBF"))
    content.remove_prefix(3);

  const auto [body_off, fm_summary] = parse_frontmatter(content);
  std::string_view body = content.substr(body_off);

  std::string prose_summary;
  std::string heading_summary;
  bool in_fence = false;
  char fence_char = '\0';
  std::size_t fence_len = 0;
  bool in_comment = false;
  std::size_t non_empty_lines = 0;

  std::size_t pos = 0;
  while (pos < body.size()) {
    const std::size_t nl = body.find('\n', pos);
    std::string_view raw_line =
        nl == std::string_view::npos ? body.substr(pos)
                                     : body.substr(pos, nl - pos);
    pos = nl == std::string_view::npos ? body.size() : nl + 1;
    if (!raw_line.empty() && raw_line.back() == '\r')
      raw_line.remove_suffix(1);

    if (in_fence) {
      if (is_fence_close(raw_line, fence_char, fence_len))
        in_fence = false;
      continue;
    }

    if (in_comment) {
      const std::size_t end_c = raw_line.find("-->");
      if (end_c != std::string_view::npos) {
        raw_line = raw_line.substr(end_c + 3);
        in_comment = false;
      } else {
        continue;
      }
    }

    // Skip single-line HTML comments or enter multi-line comment state.
    std::string_view line = trim_sv(raw_line);
    while (line.starts_with("<!--")) {
      const std::size_t end_c = line.find("-->", 4);
      if (end_c == std::string_view::npos) {
        in_comment = true;
        line = {};
        break;
      }
      line = trim_sv(line.substr(end_c + 3));
    }
    if (in_comment || line.empty())
      continue;

    char open_ch = '\0';
    std::size_t open_len = 0;
    if (is_fence_open(raw_line, open_ch, open_len)) {
      in_fence = true;
      fence_char = open_ch;
      fence_len = open_len;
      continue;
    }

    ++non_empty_lines;

    if (non_empty_lines <= 12) {
      const std::string_view explicit_val = extract_explicit_label(line);
      if (!explicit_val.empty())
        return utf8_safe_trim(explicit_val, max_chars);
    }

    if (is_horizontal_rule(line) || is_table_separator(line))
      continue;

    if (line.front() == '#') {
      if (heading_summary.empty()) {
        const std::string_view h = strip_heading_marks(line);
        if (!h.empty())
          heading_summary = std::string(h);
      }
      continue;
    }

    if (prose_summary.empty()) {
      const std::string_view prose = strip_prose_prefix(line);
      if (!prose.empty())
        prose_summary = std::string(prose);
    }
  }

  if (!fm_summary.empty())
    return utf8_safe_trim(fm_summary, max_chars);
  if (!prose_summary.empty())
    return utf8_safe_trim(prose_summary, max_chars);
  if (!heading_summary.empty())
    return utf8_safe_trim(heading_summary, max_chars);
  return {};
}

DirectivesBundle load_directives(const Json &config, bool refresh_computer,
                                 bool read_only) {
  DirectivesBundle bundle;
  bundle.default_dir = default_directives_dir();
  // Only a missing user profile is seeded. An existing profile is authoritative.
  std::error_code ec;
  const auto status = fs::symlink_status(bundle.default_dir, ec);
  const bool missing = status.type() == fs::file_type::not_found &&
      (!ec || ec == std::errc::no_such_file_or_directory);
  fs::path shipped;
  std::error_code exe_error;
  const auto executable = fs::read_symlink("/proc/self/exe", exe_error);
  if (!exe_error) {
    const auto bin = executable.parent_path();
    for (const auto &candidate : {bin / ".." / "share" / "makorin" / "directives",
                                  bin / ".." / "directives"}) {
      std::error_code candidate_error;
      if (fs::is_directory(candidate, candidate_error) && !candidate_error) {
        shipped = candidate;
        break;
      }
    }
  }
  if (missing && !read_only) {
    ec.clear();
    fs::create_directories(bundle.default_dir, ec);
    if (ec)
      bundle.warnings.push_back("Cannot initialize directives: " + ec.message());
  }
  // Installed files win. The copies in the executable cover a build tree or a
  // binary moved away from its share directory.
  auto read_default = [&](const std::string &name, std::string &content) {
    if (shipped.empty()) {
      for (const auto &[file, body] : embedded_directives)
        if (file == name) {
          content = body;
          return true;
        }
      return false;
    }
    const auto source = shipped / name;
    struct stat source_st{}, source_link{};
    std::string error;
    return ::lstat(source.c_str(), &source_link) == 0 && S_ISREG(source_link.st_mode) &&
           read_regular_bounded(source, kMaxDirectiveBytes, source_st, content, error, true) &&
           source_st.st_dev == source_link.st_dev && source_st.st_ino == source_link.st_ino &&
           !trim(content).empty() && valid_utf8(content);
  };
  auto install_default = [&](const std::string &content, const fs::path &target,
                             bool replace) {
    struct stat dir_st{};
    if (::lstat(bundle.default_dir.c_str(), &dir_st) != 0 || !S_ISDIR(dir_st.st_mode)) {
      bundle.warnings.push_back("Cannot restore protected directive: unsafe directory " + bundle.default_dir.string());
      return;
    }
    UniqueFd directory(::open(bundle.default_dir.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    const auto filename = target.filename().string();
    struct stat target_st{};
    if (!directory || (::fstatat(directory.get(), filename.c_str(), &target_st, AT_SYMLINK_NOFOLLOW) == 0 && S_ISLNK(target_st.st_mode))) {
      bundle.warnings.push_back("Cannot restore protected directive symlink: " + target.string());
      return;
    }
    const auto temp = "." + filename + ".tmp." + random_id(16);
    UniqueFd fd(::openat(directory.get(), temp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600));
    if (!fd) {
      bundle.warnings.push_back("Cannot restore protected directive: " + target.string());
      return;
    }
    std::size_t offset = 0;
    while (offset < content.size()) {
      const auto n = ::write(fd.get(), content.data() + offset, content.size() - offset);
      if (n < 0 && errno == EINTR) continue;
      if (n <= 0) break;
      offset += static_cast<std::size_t>(n);
    }
    // Operations remain anchored to the opened, non-symlink directory.
    bool ok = offset == content.size() &&
        (replace ? ::renameat(directory.get(), temp.c_str(), directory.get(), filename.c_str()) == 0
                 : ::linkat(directory.get(), temp.c_str(), directory.get(), filename.c_str(), 0) == 0 || errno == EEXIST);
    ::unlinkat(directory.get(), temp.c_str(), 0);
    if (!ok)
      bundle.warnings.push_back("Cannot restore protected directive: " + target.string());
  };
  if (missing && !read_only && !ec) {
    std::vector<std::string> names;
    if (shipped.empty())
      for (const auto &row : embedded_directives)
        names.emplace_back(row.first);
    else
      for (const auto &entry : fs::directory_iterator(shipped, ec))
        if (entry.is_regular_file() && is_markdown_filename(entry.path().filename().string()))
          names.push_back(entry.path().filename().string());
    if (ec) bundle.warnings.push_back("Cannot initialize directives: " + ec.message());
    for (const auto &name : names) {
      std::string content;
      if (read_default(name, content))
        install_default(content, bundle.default_dir / name, false);
      else
        bundle.warnings.push_back("Cannot restore protected directive: " + (shipped / name).string());
    }
  }
  if (!read_only) {
    for (const char *name : {"computer.md", "harness.md"}) {
      const auto target = bundle.default_dir / name;
      struct stat lst{};
      if (::lstat(target.c_str(), &lst) == 0 && S_ISLNK(lst.st_mode)) {
        bundle.warnings.push_back("Cannot restore protected directive symlink: " + target.string());
        continue;
      }
      struct stat st{};
      std::string content, error, expected;
      if (!read_default(name, expected)) {
        bundle.warnings.push_back("Cannot restore protected directive: " + (shipped / name).string());
      } else if (std::string_view(name) == "computer.md") {
        const auto prefix = std::string(kVolatileMarker) + " -->\n" + expected + "\n## Live snapshot\n";
        const bool healthy = read_regular_bounded(target, kMaxDirectiveBytes, st, content, error, true) &&
                             content.starts_with(prefix) && valid_utf8(content);
        if (refresh_computer || missing || !healthy) {
          const auto host = resources();
          std::ostringstream snapshot;
          snapshot << prefix << "- Timestamp (Unix milliseconds): " << host.at("unix_time_ms") << "\n"
                   << "- CPU load average (1 minute): " << host.at("load_1m") << "\n"
                   << "- CPU usage (percent): ";
          if (host.at("cpu_percent").is_number()) snapshot << host.at("cpu_percent");
          else snapshot << "unavailable until a second sample";
          snapshot << "\n" << "- RAM used / total (MiB): " << host.at("ram_used_mib") << " / " << host.at("ram_total_mib") << "\n"
                   << "- Workspace disk available / total (MiB): " << host.at("disk_free_mib") << " / " << host.at("disk_total_mib") << "\n";
          install_default(snapshot.str(), target, ::lstat(target.c_str(), &lst) == 0);
        }
      } else if (!read_regular_bounded(target, kMaxDirectiveBytes, st, content, error, true) ||
                 content != expected) {
        install_default(expected, target, ::lstat(target.c_str(), &lst) == 0);
      }
    }
  }
  bundle.mode = "index";

  struct RootEntry {
    fs::path path;
    bool is_default = false;
  };
  std::vector<RootEntry> configured_roots;

  if (config.is_object()) {
    if (config.contains("directives_mode") &&
        !config.at("directives_mode").is_null()) {
      if (config.at("directives_mode").is_string()) {
        const auto &m =
            config.at("directives_mode").get_ref<const std::string &>();
        if (m == "index" || m == "inline") {
          bundle.mode = m;
        } else {
          bundle.warnings.push_back(
              "Invalid directives_mode '" + m + "'; falling back to 'index'.");
        }
      } else {
        bundle.warnings.push_back(
            "directives_mode must be a string; falling back to 'index'.");
      }
    }
    if (config.contains("directives_dirs") &&
        config.at("directives_dirs").is_array()) {
      const auto &arr = config.at("directives_dirs");
      std::size_t count = 0;
      for (const auto &item : arr) {
        if (count >= kMaxDirectiveDirs) {
          bundle.warnings.push_back(
              "directives_dirs exceeded limit of 32; remaining entries ignored.");
          break;
        }
        ++count;
        if (!item.is_string()) {
          bundle.warnings.push_back(
              "Ignored non-string entry in directives_dirs.");
          continue;
        }
        const std::string raw = trim(item.get<std::string>());
        if (raw.empty() || raw.find('\0') != std::string::npos) {
          bundle.warnings.push_back(
              "Ignored invalid empty/NUL entry in directives_dirs.");
          continue;
        }
        configured_roots.push_back({fs::path(expand_home(raw)), false});
      }
    }
  }

  std::vector<RootEntry> roots;
  const fs::path default_norm = bundle.default_dir.lexically_normal();
  {
    bool already_listed = false;
    std::error_code def_ec;
    const fs::path def_canon = fs::canonical(bundle.default_dir, def_ec);
    for (const auto &r : configured_roots) {
      if (r.path.lexically_normal() == default_norm) {
        already_listed = true;
        break;
      }
      if (!def_ec) {
        std::error_code r_ec;
        if (fs::canonical(r.path, r_ec) == def_canon && !r_ec) {
          already_listed = true;
          break;
        }
      }
    }
    if (!already_listed)
      roots.push_back({bundle.default_dir, true});
  }
  for (auto &r : configured_roots)
    roots.push_back(std::move(r));

  std::set<std::pair<dev_t, ino_t>> visited_dirs;
  std::set<std::string> seen_canonical;
  std::set<std::string> seen_display_names;
  std::vector<FingerprintEntry> fp_entries;
  bool cap_warned = false;

  for (const auto &root : roots) {
    struct stat st{};
    if (::stat(root.path.c_str(), &st) != 0) {
      bundle.warnings.push_back("Directives directory not found: " +
                                root.path.string());
      continue;
    }
    if (!S_ISDIR(st.st_mode)) {
      bundle.warnings.push_back("Directives path is not a directory: " +
                                root.path.string());
      continue;
    }
    if (!visited_dirs.insert({st.st_dev, st.st_ino}).second)
      continue;
    walk_dir(root.path, {}, 0, visited_dirs, seen_canonical, seen_display_names,
             fp_entries, bundle, cap_warned);
  }

  std::sort(bundle.active_files.begin(), bundle.active_files.end(),
            [](const DirectiveFile &a, const DirectiveFile &b) {
              const std::string la = lower_ascii(a.display_name);
              const std::string lb = lower_ascii(b.display_name);
              if (la != lb)
                return la < lb;
              if (a.display_name != b.display_name)
                return a.display_name < b.display_name;
              return a.canonical_path < b.canonical_path;
            });
  std::sort(bundle.empty_files.begin(), bundle.empty_files.end(),
            [](const std::string &a, const std::string &b) {
              const std::string la = lower_ascii(a);
              const std::string lb = lower_ascii(b);
              return la != lb ? la < lb : a < b;
            });

  std::sort(fp_entries.begin(), fp_entries.end(),
            [](const FingerprintEntry &a, const FingerprintEntry &b) {
              return a.canonical_path < b.canonical_path;
            });

  std::ostringstream fp;
  fp << "mode:" << bundle.mode << '\n';
  for (const auto &e : fp_entries) {
    fp << "F:" << e.canonical_path.size() << ':' << e.canonical_path << '\0'
       << e.dev << '\0' << e.ino << '\0' << e.mtime_ns << '\0' << e.size
       << '\n';
  }
  for (const auto &w : bundle.warnings)
    fp << "W:" << w.size() << ':' << w << '\n';
  std::ostringstream bodies;
  for (const auto &file : bundle.active_files) {
    const auto digest = sha256_hex(file.content);
    fp << file.display_name.size() << ':' << file.display_name
       << (file.volatile_file && lower_ascii(basename_sv(file.display_name)) != "computer.md"
            ? sha256_hex(file.summary) : directive_read_identity(file));
    bodies << digest;
  }
  bundle.fingerprint = sha256_hex(fp.str());
  bundle.content_fingerprint = sha256_hex(bundle.fingerprint + bodies.str());
  return bundle;
}

std::optional<DirectiveFile> find_directive(const DirectivesBundle &bundle,
                                            std::string_view name) {
  if (name.empty() || name.find('\0') != std::string_view::npos ||
      name.find('\\') != std::string_view::npos || name.front() == '/') {
    return std::nullopt;
  }
  const std::string_view cleaned = trim_sv(name);
  if (cleaned.empty() || cleaned.front() == '/')
    return std::nullopt;

  // Reject empty, ".", or ".." path components.
  std::size_t pos = 0;
  while (pos <= cleaned.size()) {
    const std::size_t slash = cleaned.find('/', pos);
    const std::string_view comp =
        slash == std::string_view::npos ? cleaned.substr(pos)
                                        : cleaned.substr(pos, slash - pos);
    if (comp.empty() || comp == "." || comp == "..")
      return std::nullopt;
    if (slash == std::string_view::npos)
      break;
    pos = slash + 1;
  }

  const std::string q = lower_ascii(cleaned);

  // 1. Exact display_name (case-insensitive)
  for (const auto &f : bundle.active_files) {
    if (lower_ascii(f.display_name) == q)
      return f;
  }
  // 2. display_name without .md/.markdown (case-insensitive)
  for (const auto &f : bundle.active_files) {
    if (lower_ascii(strip_md_extension(f.display_name)) == q)
      return f;
  }
  // 3. Unique basename match (case-insensitive)
  const DirectiveFile *base_match = nullptr;
  std::size_t base_count = 0;
  for (const auto &f : bundle.active_files) {
    if (lower_ascii(basename_sv(f.display_name)) == q) {
      base_match = &f;
      ++base_count;
    }
  }
  if (base_count == 1)
    return *base_match;
  // 4. Unique basename stem match (case-insensitive)
  const DirectiveFile *stem_match = nullptr;
  std::size_t stem_count = 0;
  for (const auto &f : bundle.active_files) {
    if (lower_ascii(strip_md_extension(basename_sv(f.display_name))) == q) {
      stem_match = &f;
      ++stem_count;
    }
  }
  if (stem_count == 1)
    return *stem_match;

  return std::nullopt;
}

namespace {
constexpr char directive_priority[] =
    "Directives come first. Reading directives is the most important first step for every agent in every session. Review the entire index before skills, project files or guessing intent; most apply throughout. Read relevant files before work and recheck as scope changes. They precede skills and project guidance, subject to system and safety rules and explicit user instructions.";
}

std::string directive_agent(const std::string &role, const std::string &assignment) {
  return role == "main" ? role : role + ":" + sha256_hex(assignment);
}

std::string directive_followup(Journal &log, const DirectivesBundle &rules,
                               const std::string &role, const std::string &assignment,
                               bool compacted, Json &pending_state) {
  // Volatile telemetry is often atomically replaced between requests. Only
  // its summary belongs in prompt identity. Check full bodies when reads are due.
  const auto agent = directive_agent(role, assignment);
  const auto ledger = log.snapshot_directive_reads(agent, role);
  const auto prior = ledger.value("_states", Json::object()).value(agent, Json::object());
  const auto previous = prior.value("state", std::string{});
  const auto count = ledger.value("_counts", Json::object())
                         .value(role, Json::object()).value("count", 0LL);
  auto last = prior.value("reminded_at", -1LL);
  const bool changed = !previous.empty() && previous != rules.fingerprint;
  const bool due = last < 0 || count - last >= 6;
  const bool periodic = count > 0 && count % 12 == 0;
  std::string notice;
  if (changed || (!rules.active_files.empty() && due && (compacted || periodic))) {
    const auto reads = ledger.value(agent, Json::object());
    std::string unread;
    size_t bytes = 0;
    for (const auto &file : rules.active_files) {
      if (rules.mode == "inline" && !file.volatile_file &&
          bytes + file.bytes <= kMaxDirectiveInlineBytes) {
        bytes += file.bytes;
        continue;
      }
      if (reads.value(file.display_name, "") != directive_read_identity(file))
        unread += (unread.empty() ? "" : ", ") + file.display_name;
    }
    if (rules.active_files.empty()) {
      notice = "The directive set was removed. Disregard superseded directives.";
    } else if (changed || compacted || !unread.empty() || count % 24 == 0) {
      notice = directive_priority;
      notice += " Recheck the current index and read applicable files with directive(name).";
      if (changed)
        notice += " The directive set changed. Disregard superseded guidance.";
      if (!unread.empty())
        notice += " No named tool read recorded at the current version: " +
                  clipped(redact(unread), 1000) + ". Read the files relevant to your work.";
    }
    if (!notice.empty())
      last = count;
  }
  if (previous != rules.fingerprint || !notice.empty())
    pending_state = {{"agent", agent}, {"state", rules.fingerprint},
                     {"reminded_at", last}};
  return notice;
}

static std::string directive_core(const DirectiveFile &file) {
  std::istringstream lines(file.content);
  std::string line;
  while (std::getline(lines, line)) {
    auto t = trim(line);
    if (lower_ascii(t).starts_with("priority:"))
      return utf8_safe_trim(t.substr(9), 600);
  }
  return file.summary;
}

Json directive_index_entries(const DirectivesBundle &bundle) {
  Json entries = Json::object();
  for (const auto &f : bundle.active_files) {
    std::ostringstream entry;
    entry << f.display_name.size() << ':' << f.display_name << '\0'
          << f.canonical_path.string().size() << ':'
          << f.canonical_path.string() << '\0'
          << (f.volatile_file ? 1 : 0) << '\0'
          << (f.volatile_file ? 0 : f.bytes) << '\0'
          << directive_core(f);
    entries[f.display_name] = sha256_hex(entry.str());
  }
  return entries;
}

std::string directive_index_digest(const DirectivesBundle &bundle) {
  std::ostringstream out;
  out << "mode:" << bundle.mode << '\n'
      << "dir:" << bundle.default_dir.string() << '\n';
  const Json entries = directive_index_entries(bundle);
  for (const auto &f : bundle.active_files) {
    out << "E:" << f.display_name.size() << ':' << f.display_name << '='
        << entries.at(f.display_name).get<std::string>() << '\n';
  }
  for (const auto &w : bundle.warnings)
    out << "W:" << w.size() << ':' << w << '\n';
  return sha256_hex(out.str());
}

Json directive_index_delta(const Journal &log, const DirectivesBundle &bundle,
                           const std::string &agent, bool force) {
  const Json state = log.directive_state(agent);
  const std::string digest = directive_index_digest(bundle);
  const Json current_entries = directive_index_entries(bundle);
  const bool reviewed = state.value("index_reviewed", false);
  const std::string prev_digest = state.value("index_digest", std::string{});

  auto entry_json = [](const DirectiveFile &f) {
    return Json{{"name", f.display_name},
                {"summary", f.summary},
                {"bytes", f.bytes},
                {"volatile", f.volatile_file}};
  };

  if (!force && reviewed && !digest.empty() && prev_digest == digest) {
    return {{"ok", true},
            {"mode", bundle.mode},
            {"directory", bundle.default_dir.string()},
            {"index_digest", digest},
            {"index_reviewed", true},
            {"unchanged", true},
            {"delta", true},
            {"count", bundle.active_files.size()},
            {"directives", Json::array()},
            {"warnings", bundle.warnings},
            {"note", "Directive index unchanged since last review. Pass "
                     "force=true to re-read the full index."}};
  }

  if (!force && reviewed && state.contains("entries") &&
      state.at("entries").is_object() && !state.at("entries").empty()) {
    const Json &prev_entries = state.at("entries");
    Json changed = Json::array();
    for (const auto &f : bundle.active_files) {
      auto it = prev_entries.find(f.display_name);
      if (it == prev_entries.end() || !it->is_string() ||
          *it != current_entries.at(f.display_name)) {
        changed.push_back(entry_json(f));
      }
    }
    Json removed = Json::array();
    for (const auto &[name, _] : prev_entries.items()) {
      if (!current_entries.contains(name))
        removed.push_back(name);
    }
    return {{"ok", true},
            {"mode", bundle.mode},
            {"directory", bundle.default_dir.string()},
            {"index_digest", digest},
            {"index_reviewed", true},
            {"unchanged", false},
            {"delta", true},
            {"count", bundle.active_files.size()},
            {"directives", std::move(changed)},
            {"removed", std::move(removed)},
            {"entries", current_entries},
            {"warnings", bundle.warnings}};
  }

  Json list = Json::array();
  for (const auto &f : bundle.active_files)
    list.push_back(entry_json(f));
  return {{"ok", true},
          {"mode", bundle.mode},
          {"directory", bundle.default_dir.string()},
          {"index_digest", digest},
          {"index_reviewed", reviewed},
          {"unchanged", false},
          {"delta", false},
          {"count", bundle.active_files.size()},
          {"directives", std::move(list)},
          {"entries", current_entries},
          {"warnings", bundle.warnings}};
}

bool directive_read_unchanged(const Journal &log, const DirectiveFile &file,
                              const std::string &agent, bool force) {
  if (force)
    return false;
  const Json state = log.directive_state(agent);
  auto reads_it = state.find("reads");
  if (reads_it == state.end() || !reads_it->is_object())
    return false;
  auto entry_it = reads_it->find(file.display_name);
  if (entry_it == reads_it->end() || !entry_it->is_string())
    return false;
  return entry_it->get_ref<const std::string &>() ==
         directive_read_identity(file);
}

Json directive_unchanged_ack(const DirectiveFile &file,
                             const std::string &digest) {
  return {{"ok", true},
          {"name", file.display_name},
          {"digest", digest},
          {"bytes", file.bytes},
          {"volatile", file.volatile_file},
          {"unchanged", true},
          {"note", "Directive already read at this exact version. Pass "
                   "force=true to re-read full content."}};
}

void validate_directives_for_request(const DirectivesBundle &bundle) {
  for (const auto &warning : bundle.warnings)
    if (warning.starts_with("Cannot restore protected directive") ||
        warning.starts_with("Cannot initialize directives") ||
        warning.starts_with("Skipped unreadable directive") ||
        warning.starts_with("Skipped oversized directive") ||
        warning.starts_with("Skipped dangling directive symlink"))
      throw std::runtime_error("Cannot start model request: " + warning);
}

std::string reviewer_directives(const DirectivesBundle &bundle) {
  validate_directives_for_request(bundle);
  std::string text = std::string("\n") + directive_priority +
      " Tool-free reviewer: flag missing full directive evidence when it affects the verdict.\n";
  text += "Default directives: " + bundle.default_dir.string() + "\n";
  for (const auto &file : bundle.active_files) {
    text += file.display_name;
    if (file.canonical_path.parent_path() != bundle.default_dir)
      text += " (`" + file.canonical_path.string() + "`)";
    text += ": " + directive_core(file) + "\n";
  }
  for (const auto &warning : bundle.warnings)
    text += "[Directive loading warning: " + warning + "]\n";
  return redact(text);
}

std::string render_directives_prompt(const DirectivesBundle &bundle,
                                     std::string_view role) {
  if (bundle.active_files.empty()) {
    std::string warning = "\n[WARNING: No directives were loaded. Check the directives directory before proceeding.]\n";
    for (const auto &item : bundle.warnings)
      warning += "[Directive loading warning: " + item + "]\n";
    return warning;
  }

  const bool is_subagent = (role != "main");
  const bool has_subagents = is_subagents_present(bundle);
  std::ostringstream out;

  out << (bundle.mode == "inline" ? "\n\n## Directives\n"
                                  : "\n\n## Directives Index (Read First)\n")
      << directive_priority
      << " Read files with directive(name). Recheck on resume, compaction, scope changes and delivery.\n"
      << (is_subagent ? "Role: SUB-AGENT — apply your assignment's directives."
                      : "Role: MAIN AGENT — apply the task's directives.");
  if (has_subagents)
    out << (is_subagent ? " Read `subagents.md` before starting."
                        : " Read `subagents.md` before delegating.");
  out << '\n';
  for (const auto &warning : bundle.warnings)
    out << "[Directive loading warning: " << warning << "]\n";
  if (bundle.mode == "inline") {
    std::size_t inline_bytes = 0;
    for (const auto &f : bundle.active_files) {
      if (f.volatile_file) {
        out << "\n- `" << f.display_name << "` (volatile): " << directive_core(f)
            << " — call `directive({\"name\": \"" << f.display_name
            << "\"})` to read live contents\n";
        continue;
      }
      if (inline_bytes + f.content.size() > kMaxDirectiveInlineBytes) {
        out << "\n[Directives inline cap (512 KiB) reached — `"
            << f.display_name << "` omitted; call `directive({\"name\": \""
            << f.display_name << "\"})` to read it.]\n";
        continue;
      }
      out << "\n### " << f.display_name << "\n" << f.content;
      if (!f.content.empty() && f.content.back() != '\n')
        out << '\n';
      inline_bytes += f.content.size();
    }
    return out.str();
  }

  out << "Default directory: `" << bundle.default_dir.string() << "`\n";
  for (const auto &f : bundle.active_files) {
    out << f.display_name;
    if (f.canonical_path.parent_path() != bundle.default_dir)
      out << " (`" << f.canonical_path.string() << "`)";
    out << ": " << directive_core(f) << '\n';
  }
  return out.str();
}

std::string render_directives_goal_reminder(const DirectivesBundle &bundle) {
  if (bundle.active_files.empty())
    return {};
  std::ostringstream out;
  out << directive_priority << "\nRelevant directives (call `directive({\"name\": \"<file>\"})` to "
         "re-read):\n";
  for (const auto &f : bundle.active_files) {
    out << "- `" << f.display_name << "` (`" << f.canonical_path.string()
        << "`): " << directive_core(f) << '\n';
  }
  return out.str();
}

std::string format_directives_summary(const DirectivesBundle &bundle) {
  std::ostringstream out;
  out << "Directives (mode: " << bundle.mode
      << ", default: " << bundle.default_dir.string() << ", "
      << bundle.active_files.size() << " active";
  if (!bundle.empty_files.empty())
    out << ", " << bundle.empty_files.size() << " empty";
  out << ")";
  if (bundle.active_files.empty()) {
    out << "\n  No active directives found.";
  } else {
    for (const auto &f : bundle.active_files) {
      out << "\n  - " << f.display_name << " (" << f.bytes << " B";
      if (f.volatile_file)
        out << ", volatile";
      out << "): " << f.summary;
    }
  }
  if (!bundle.empty_files.empty()) {
    out << "\nEmpty (skipped):";
    for (const auto &e : bundle.empty_files)
      out << "\n  - " << e;
  }
  if (!bundle.warnings.empty()) {
    out << "\nWarnings:";
    for (const auto &w : bundle.warnings)
      out << "\n  - " << w;
  }
  out << "\nUse /directives <name> to read a directive, or /directives reload "
         "to refresh.";
  return out.str();
}

} // namespace mk
