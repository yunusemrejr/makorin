#include "actions.hpp"
#include "protected.hpp"
#include "state.hpp"
#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <set>
#include <stdexcept>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/utsname.h>
#include <thread>
#include <unistd.h>

namespace mk {
namespace {
constexpr size_t max_file = 1024 * 1024;
struct Fd {
  int n;
  explicit Fd(int v = -1) : n(v) {}
  ~Fd() {
    if (n >= 0)
      close(n);
  }
  Fd(const Fd &) = delete;
  Fd &operator=(const Fd &) = delete;
  Fd(Fd &&o) : n(o.n) { o.n = -1; }
};
[[noreturn]] void fail(const std::string &message) {
  throw std::runtime_error(message);
}
std::vector<std::string> components(const fs::path &p) {
  if (p.empty() || p.is_absolute())
    fail("path must be relative to workspace");
  if (protected_path(p))
    fail("path is protected or invalid");
  std::vector<std::string> parts;
  for (auto &part : p) {
    auto s = part.string();
    if (s.empty() || s == "." || s == ".." ||
        s.find('\0') != std::string::npos || protected_component(s))
      fail("path is protected or invalid");
    parts.push_back(s);
  }
  if (parts.empty())
    fail("empty path");
  return parts;
}
Fd rootfd(const fs::path &p) {
  int fd = open(p.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
  if (fd < 0)
    fail("cannot open workspace root");
  return Fd(fd);
}
struct Target {
  Fd parent;
  std::string leaf;
};
Target target(int root, const fs::path &p, bool create_parents = false,
              bool allow_missing = false) {
  auto parts = components(p);
  int fd = dup(root);
  if (fd < 0)
    fail("cannot duplicate workspace descriptor");
  Fd current(fd);
  for (size_t i = 0; i + 1 < parts.size(); ++i) {
    int next = openat(current.n, parts[i].c_str(),
                      O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (next < 0 && errno == ENOENT && create_parents) {
      if (mkdirat(current.n, parts[i].c_str(), 0755) && errno != EEXIST)
        fail("cannot create workspace directory");
      if (fsync(current.n))
        fail("cannot sync workspace directory creation");
      next = openat(current.n, parts[i].c_str(),
                    O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    }
    if (next < 0 && errno == ENOENT && allow_missing)
      return {Fd(), parts.back()};
    if (next < 0)
      fail("cannot open workspace directory");
    close(current.n);
    current.n = next;
  }
  return {std::move(current), parts.back()};
}
struct File {
  bool exists = false;
  std::string text;
  mode_t mode = 0644;
  dev_t dev = 0;
  ino_t ino = 0;
};
File load(Target &t) {
  if (t.parent.n < 0)
    return {};
  int fd = openat(t.parent.n, t.leaf.c_str(),
                  O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
  if (fd < 0) {
    if (errno == ENOENT)
      return {};
    fail("cannot safely open workspace file");
  }
  Fd f(fd);
  struct stat st{};
  if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_nlink != 1 ||
      st.st_size < 0 || st.st_size > static_cast<off_t>(max_file))
    fail("workspace file must be a small regular file without hard links");
  File out;
  out.exists = true;
  out.mode = st.st_mode & 0777;
  out.dev = st.st_dev;
  out.ino = st.st_ino;
  char buf[8192];
  for (;;) {
    ssize_t n = read(fd, buf, sizeof(buf));
    if (n < 0 && errno == EINTR)
      continue;
    if (n < 0)
      fail("cannot read workspace file");
    if (!n)
      break;
    if (out.text.size() + n > max_file)
      fail("workspace file too large");
    out.text.append(buf, n);
  }
  if (out.text.find('\0') != std::string::npos)
    fail("binary workspace file");
  return out;
}
bool same(const File &a, const File &b) {
  return a.exists == b.exists &&
         (!a.exists || (a.dev == b.dev && a.ino == b.ino && a.mode == b.mode &&
                        a.text == b.text));
}
struct Change {
  std::string path, before, after, expected_sha256;
  bool remove = false, expect_empty = false, whole_file = false;
  bool unchanged() const {
    return whole_file && !remove && (!before.empty() || expect_empty) &&
           before == after;
  }
  File original;
  std::string result;
};
bool valid_sha256_hex(const std::string &s) {
  return s.size() == 64 &&
         std::all_of(s.begin(), s.end(), [](unsigned char c) {
           return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
         });
}
std::vector<Change> parse(const Json &changes) {
  if (!changes.is_array() || changes.empty() || changes.size() > 100)
    fail("changes must be a nonempty array of at most 100 items");
  std::vector<Change> out;
  for (const auto &j : changes) {
    if (!j.is_object())
      fail("invalid change: each entry needs string path, before and after. "
           "For removal give the full original before (or expected_sha256) "
           "and empty after.");
    if (j.contains("remove") && !j["remove"].is_boolean())
      fail("remove must be boolean");
    const bool is_remove = j.value("remove", false);
    if (j.contains("whole_file") && !j["whole_file"].is_boolean())
      fail("whole_file must be boolean");
    if (j.contains("expect_empty") && !j["expect_empty"].is_boolean())
      fail("expect_empty must be boolean");
    const bool expect_empty = j.value("expect_empty", false);
    std::string expected_sha;
    if (j.contains("expected_sha256")) {
      if (!j["expected_sha256"].is_string() ||
          !valid_sha256_hex(j["expected_sha256"].get<std::string>()))
        fail("expected_sha256 must be a 64-character lowercase hex digest");
      if (!is_remove)
        fail("expected_sha256 is only supported with remove=true");
      expected_sha = j["expected_sha256"].get<std::string>();
    }
    const bool sha_remove = is_remove && !expected_sha.empty();
    if (!j.contains("path") || !j["path"].is_string())
      fail("invalid change: each entry needs string path, before and after. "
           "For removal give the full original before (or expected_sha256) "
           "and empty after.");
    if (!sha_remove) {
      if (!j.contains("before") || !j["before"].is_string()) {
        if (is_remove)
          fail("remove requires full original before (or expected_sha256, or "
               "expect_empty=true with empty before)");
        fail("invalid change: each entry needs string path, before and after. "
             "For removal give the full original before (or expected_sha256) "
             "and empty after.");
      }
      if (is_remove) {
        if (j.contains("after") && !j["after"].is_string())
          fail("remove requires empty after");
      } else if (!j.contains("after") || !j["after"].is_string()) {
        fail("invalid change: each entry needs string path, before and after. "
             "For removal give the full original before (or expected_sha256) "
             "and empty after.");
      }
    } else {
      if ((j.contains("before") && !j["before"].is_string()) ||
          (j.contains("after") && !j["after"].is_string()))
        fail("invalid change: before and after must be strings");
    }
    Change c;
    c.path = j["path"].get<std::string>();
    components(c.path);
    c.path = fs::path(c.path).generic_string();
    c.before = j.contains("before") ? j["before"].get<std::string>() : "";
    c.after = j.contains("after") ? j["after"].get<std::string>() : "";
    c.expected_sha256 = std::move(expected_sha);
    c.remove = is_remove;
    // A leftover probe can be deleted. Writing a new one cannot.
    if (persistence_probe(c.path) && !c.remove)
      fail("Refusing to write a persistence probe or ad-hoc verifier into the "
           "project: " +
           c.path);
    c.whole_file = j.value("whole_file", false);
    c.expect_empty = expect_empty;
    if (c.expect_empty && !c.before.empty())
      fail("expect_empty requires empty before");
    if (c.before.size() > max_file || c.after.size() > max_file ||
        c.before.find('\0') != std::string::npos ||
        c.after.find('\0') != std::string::npos)
      fail("change too large or binary");
    if (c.remove && !sha_remove && (c.before.empty() && !c.expect_empty))
      fail("remove requires full original before (or expected_sha256, or "
           "expect_empty=true with empty before)");
    if (c.remove && !c.after.empty())
      fail("remove requires empty after");
    out.push_back(std::move(c));
  }
  for (size_t i = 0; i < out.size(); ++i)
    for (size_t j = i + 1; j < out.size(); ++j)
      if (out[i].path == out[j].path &&
          (out[i].before.empty() || out[j].before.empty() || out[i].remove ||
           out[j].remove || out[i].whole_file || out[j].whole_file ||
           out[i].expect_empty || out[j].expect_empty))
        fail("duplicate change path with incompatible operations");
  return out;
}
struct LineSpan {
  size_t start = 0;
  size_t end = 0;
  std::string_view text;
  std::string_view eol;
};

std::string_view rstrip_ws(std::string_view s) {
  while (!s.empty() && (s.back() == ' ' || s.back() == '\t' ||
                        s.back() == '\r' || s.back() == '\n'))
    s.remove_suffix(1);
  return s;
}

std::string_view trim_ws(std::string_view s) {
  while (!s.empty() && (s.front() == ' ' || s.front() == '\t' ||
                        s.front() == '\r' || s.front() == '\n'))
    s.remove_prefix(1);
  return rstrip_ws(s);
}

std::vector<LineSpan> split_lines_keep_eol(std::string_view s) {
  std::vector<LineSpan> out;
  size_t pos = 0;
  while (pos < s.size()) {
    const size_t nl = s.find('\n', pos);
    if (nl == std::string_view::npos) {
      out.push_back({pos, s.size(), s.substr(pos), {}});
      break;
    }
    const bool crlf = nl > pos && s[nl - 1] == '\r';
    const size_t text_end = crlf ? nl - 1 : nl;
    out.push_back({pos, nl + 1, s.substr(pos, text_end - pos),
                   crlf ? std::string_view("\r\n") : std::string_view("\n")});
    pos = nl + 1;
  }
  return out;
}

std::string normalize_crlf(std::string_view s,
                           std::vector<size_t> *map_to_orig = nullptr) {
  std::string out;
  out.reserve(s.size());
  if (map_to_orig) {
    map_to_orig->clear();
    map_to_orig->reserve(s.size() + 1);
  }
  for (size_t i = 0; i < s.size(); ++i) {
    if (s[i] == '\r' && i + 1 < s.size() && s[i + 1] == '\n') {
      if (map_to_orig)
        map_to_orig->push_back(i);
      out.push_back('\n');
      ++i;
    } else {
      if (map_to_orig)
        map_to_orig->push_back(i);
      out.push_back(s[i]);
    }
  }
  if (map_to_orig)
    map_to_orig->push_back(s.size());
  return out;
}

std::string adapt_eol(std::string_view s, bool crlf) {
  std::string norm = normalize_crlf(s);
  if (!crlf)
    return norm;
  std::string out;
  out.reserve(norm.size() + 16);
  for (char ch : norm) {
    if (ch == '\n')
      out += "\r\n";
    else
      out.push_back(ch);
  }
  return out;
}

double ratcliff_obershelp(std::string_view a, std::string_view b) {
  constexpr size_t kCap = 256;
  if (a.size() > kCap)
    a = a.substr(0, kCap);
  if (b.size() > kCap)
    b = b.substr(0, kCap);
  if (a.empty() && b.empty())
    return 1.0;
  if (a.empty() || b.empty())
    return 0.0;
  struct Span {
    size_t a_lo, a_hi, b_lo, b_hi;
  };
  std::vector<Span> stack;
  stack.push_back({0, a.size(), 0, b.size()});
  std::vector<size_t> dp;
  size_t matched = 0;
  while (!stack.empty()) {
    const Span cur = stack.back();
    stack.pop_back();
    const size_t blen = cur.b_hi - cur.b_lo;
    if (cur.a_lo >= cur.a_hi || blen == 0)
      continue;
    dp.assign(blen + 1, 0);
    size_t best_len = 0, best_a_end = cur.a_lo, best_b_end = cur.b_lo;
    for (size_t i = cur.a_lo; i < cur.a_hi; ++i) {
      size_t prev = 0;
      for (size_t j = 0; j < blen; ++j) {
        const size_t saved = dp[j + 1];
        if (a[i] == b[cur.b_lo + j]) {
          const size_t v = prev + 1;
          dp[j + 1] = v;
          if (v > best_len) {
            best_len = v;
            best_a_end = i + 1;
            best_b_end = cur.b_lo + j + 1;
          }
        } else {
          dp[j + 1] = 0;
        }
        prev = saved;
      }
    }
    if (best_len > 0) {
      matched += best_len;
      const size_t best_a_start = best_a_end - best_len;
      const size_t best_b_start = best_b_end - best_len;
      if (best_a_start > cur.a_lo && best_b_start > cur.b_lo)
        stack.push_back({cur.a_lo, best_a_start, cur.b_lo, best_b_start});
      if (best_a_end < cur.a_hi && best_b_end < cur.b_hi)
        stack.push_back({best_a_end, cur.a_hi, best_b_end, cur.b_hi});
    }
  }
  return 2.0 * static_cast<double>(matched) /
         static_cast<double>(a.size() + b.size());
}

std::string closest_line_hint(std::string_view before,
                              const std::vector<LineSpan> &lines) {
  std::string_view needle;
  for (const auto &l : split_lines_keep_eol(before)) {
    const auto t = trim_ws(l.text);
    if (!t.empty()) {
      needle = t;
      break;
    }
  }
  if (needle.empty())
    return {};
  constexpr size_t kMaxCmp = 256;
  constexpr size_t kMaxLineLen = 2000;
  constexpr size_t kMaxScanLines = 4000;
  const std::string_view cmp_needle =
      needle.size() > kMaxCmp ? needle.substr(0, kMaxCmp) : needle;
  constexpr double kMinRatio = 0.6;
  double best_ratio = 0.0;
  size_t best_line = 0;
  std::string_view best_text;
  const size_t scan_limit = std::min(lines.size(), kMaxScanLines);
  for (size_t i = 0; i < scan_limit; ++i) {
    const auto cand = trim_ws(lines[i].text);
    if (cand.empty() || cand.size() > kMaxLineLen)
      continue;
    const std::string_view cmp_cand =
        cand.size() > kMaxCmp ? cand.substr(0, kMaxCmp) : cand;
    const double upper =
        2.0 * static_cast<double>(std::min(cmp_needle.size(), cmp_cand.size())) /
        static_cast<double>(cmp_needle.size() + cmp_cand.size());
    if (upper < std::max(best_ratio, kMinRatio))
      continue;
    const double ratio = ratcliff_obershelp(cmp_needle, cmp_cand);
    if (ratio >= kMinRatio && ratio > best_ratio) {
      best_ratio = ratio;
      best_line = i + 1;
      best_text = cand;
    }
  }
  if (best_line == 0)
    return {};
  const std::string safe_best = clipped(std::string(best_text), kMaxCmp);
  return ". Closest: line " + std::to_string(best_line) + ": " +
         dump(Json(safe_best));
}

size_t bounded_match_count(std::string_view haystack, std::string_view needle,
                           size_t first) noexcept {
  size_t count = 1;
  size_t pos = first;
  while (count < 3 &&
         (pos = haystack.find(needle, pos + 1)) != std::string_view::npos)
    ++count;
  return count;
}

std::string duplicate_label(size_t count) {
  return count >= 3 ? "2+" : std::to_string(count);
}

struct ResolvedPatch {
  size_t start = 0;
  size_t end = 0;
  std::string replacement;
};

ResolvedPatch resolve_patch(const std::string &orig, const Change &patch,
                            bool strict_exact) {
  // Tier 1: Exact match.
  size_t first = orig.find(patch.before);
  if (first != std::string::npos) {
    const size_t count = bounded_match_count(orig, patch.before, first);
    if (count > 1)
      fail("before text not unique (matched " + duplicate_label(count) +
           " times): " + patch.path);
    // A single-line anchor carries no line ending, so LF replacement text can
    // match exactly inside a CRLF file. Adopt the ending of the edited line.
    if (!strict_exact && patch.after.find('\n') != std::string::npos &&
        patch.before.find('\r') == std::string::npos &&
        patch.after.find('\r') == std::string::npos) {
      size_t nl = orig.find('\n', first);
      if (nl == std::string::npos)
        nl = orig.rfind('\n');
      if (nl != std::string::npos && nl > 0 && orig[nl - 1] == '\r')
        return {first - (nl == first), first + patch.before.size(),
                adapt_eol(patch.after, true)};
    }
    return {first, first + patch.before.size(), patch.after};
  }
  if (strict_exact)
    fail("before text missing or not unique: " + patch.path);

  // Tier 2: Line-ending-normalized match (eol_edit).
  std::vector<size_t> norm_to_orig;
  const std::string norm_orig = normalize_crlf(orig, &norm_to_orig);
  const std::string norm_before = normalize_crlf(patch.before);
  if (!norm_before.empty()) {
    first = norm_orig.find(norm_before);
    if (first != std::string::npos) {
      const size_t count = bounded_match_count(norm_orig, norm_before, first);
      if (count > 1)
        fail("before text not unique (matched " + duplicate_label(count) +
             " times ignoring line endings): " + patch.path);
      const size_t orig_start = norm_to_orig[first];
      const size_t orig_end = norm_to_orig[first + norm_before.size()];
      const std::string_view span(orig.data() + orig_start,
                                  orig_end - orig_start);
      bool crlf = span.find("\r\n") != std::string_view::npos;
      if (!crlf && span.find('\n') == std::string_view::npos) {
        const size_t nl = orig.find('\n', orig_start);
        crlf = nl != std::string::npos && nl > 0 && orig[nl - 1] == '\r';
      }
      return {orig_start, orig_end, adapt_eol(patch.after, crlf)};
    }
  }

  // Tier 3: Trailing-whitespace-normalized line match (loose_edit).
  const auto orig_lines = split_lines_keep_eol(orig);
  std::string want_src = normalize_crlf(patch.before);
  if (!want_src.empty() && want_src.back() == '\n')
    want_src.pop_back();
  std::vector<std::string_view> want;
  bool any_nonempty = false;
  {
    size_t pos = 0;
    for (;;) {
      const size_t nl = want_src.find('\n', pos);
      const std::string_view raw =
          nl == std::string::npos
              ? std::string_view(want_src).substr(pos)
              : std::string_view(want_src).substr(pos, nl - pos);
      const auto stripped = rstrip_ws(raw);
      if (!stripped.empty())
        any_nonempty = true;
      want.push_back(stripped);
      if (nl == std::string::npos)
        break;
      pos = nl + 1;
    }
  }
  if (any_nonempty && orig_lines.size() >= want.size()) {
    std::vector<size_t> hits;
    for (size_t i = 0; i + want.size() <= orig_lines.size(); ++i) {
      bool ok = true;
      for (size_t k = 0; k < want.size(); ++k) {
        if (rstrip_ws(orig_lines[i + k].text) != want[k]) {
          ok = false;
          break;
        }
      }
      if (ok)
        hits.push_back(i);
    }
    if (hits.size() > 1)
      fail("before text not unique (matched " + std::to_string(hits.size()) +
           " times ignoring trailing whitespace): " + patch.path);
    if (hits.size() == 1) {
      const size_t idx = hits[0];
      const size_t last = idx + want.size() - 1;
      bool crlf = false;
      for (size_t k = idx; k <= last; ++k) {
        if (!orig_lines[k].eol.empty()) {
          crlf = orig_lines[k].eol == "\r\n";
          break;
        }
      }
      std::string replacement;
      if (!patch.after.empty()) {
        std::string norm_after = normalize_crlf(patch.after);
        const bool after_had_nl =
            !norm_after.empty() && norm_after.back() == '\n';
        if (after_had_nl)
          norm_after.pop_back();
        replacement = adapt_eol(norm_after, crlf);
        if (!orig_lines[last].eol.empty()) {
          replacement += orig_lines[last].eol;
        } else if (after_had_nl) {
          const bool before_had_nl =
              !patch.before.empty() && patch.before.back() == '\n';
          const bool is_final_line = last + 1 == orig_lines.size();
          if (!(is_final_line && !before_had_nl))
            replacement += crlf ? "\r\n" : "\n";
        }
      }
      return {orig_lines[idx].start, orig_lines[last].end,
              std::move(replacement)};
    }
  }

  fail("before text missing: " + patch.path +
       closest_line_hint(patch.before, orig_lines));
}

} // namespace
Json workspace_stamp(const fs::path &root, const std::string &path) {
  try {
    auto dir = rootfd(root);
    auto t = target(dir.n, path, false, true);
    struct stat st{};
    if (t.parent.n < 0)
      return false;
    if (fstatat(t.parent.n, t.leaf.c_str(), &st, AT_SYMLINK_NOFOLLOW)) {
      if (errno == ENOENT)
        return false;
      return nullptr;
    }
    if (!S_ISREG(st.st_mode) || st.st_nlink != 1)
      return nullptr;
    return Json::array({st.st_dev, st.st_ino, st.st_size, st.st_mode,
                        st.st_ctim.tv_sec, st.st_ctim.tv_nsec,
                        st.st_mtim.tv_sec, st.st_mtim.tv_nsec});
  } catch (const std::runtime_error &) {
    return nullptr;
  }
}
bool requires_review(const Json &changes, std::set<std::string> paths) {
  auto parsed = parse(changes);
  bool writes = false;
  for (const auto &c : parsed) {
    if (c.unchanged())
      continue;
    writes = true;
    paths.insert(c.path);
    if (c.remove || (!c.before.empty() && c.after.empty()) ||
        (!c.before.empty() && c.after.size() * 2 < c.before.size() &&
         c.before.size() >= 200))
      return true;
  }
  return writes && paths.size() > 3;
}
std::string read_workspace_text(const fs::path &root, const std::string &path) {
  auto fd = rootfd(root);
  auto t = target(fd.n, path);
  auto file = load(t);
  if (!file.exists)
    fail("workspace file does not exist");
  return std::move(file.text);
}
Json read_workspace(const fs::path &root, const std::string &path, int line,
                    int count) {
  if (line < 1 || count < 1 || count > 500)
    fail("line must be positive and count must be 1..500");
  auto root_fd = rootfd(root);
  auto t = target(root_fd.n, path);
  auto f = load(t);
  if (!f.exists)
    fail("workspace file does not exist");
  std::string out;
  int current = 1, selected = 0;
  size_t pos = 0;
  while (pos < f.text.size() && selected < count) {
    auto end = f.text.find('\n', pos);
    if (end == std::string::npos)
      end = f.text.size();
    else
      ++end;
    if (current >= line) {
      out.append(f.text, pos, end - pos);
      ++selected;
    }
    ++current;
    pos = end;
  }
  return {
      {"path", path}, {"line", line}, {"count", selected}, {"content", out}};
}
Json edit_workspace(const fs::path &root, const fs::path &state,
                    const Json &changes, bool reviewed,
                    const std::function<void(const std::string &, const Json &)> &record,
                    const std::function<void()> &before_publish) {
  auto cs = parse(changes);
  if (!reviewed && requires_review(changes))
    fail("changes require review");
  auto root_fd = rootfd(root);
  auto canonical_root = fs::canonical(root);
  auto canonical_state = fs::weakly_canonical(state);
  auto relative_state = canonical_state.lexically_relative(canonical_root);
  if (relative_state.empty() || *relative_state.begin() != "..")
    fail("snapshot state must be outside workspace");
  private_dir(state);
  Fd lock(open((state / "actions.lock").c_str(),
               O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0600));
  if (lock.n < 0)
    fail("cannot lock workspace edits");
  {
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(15);
    for (;;) {
      if (interrupted)
        fail("workspace edit interrupted while waiting for lock");
      if (flock(lock.n, LOCK_EX | LOCK_NB) == 0)
        break;
      if (errno == EINTR)
        continue;
      if (errno != EWOULDBLOCK)
        fail("cannot lock workspace edits");
      if (std::chrono::steady_clock::now() >= deadline)
        fail("timed out waiting for workspace edit lock");
      std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }
  }
  Json snapshot = Json::array();
  Json paths = Json::array();
  std::vector<Change> prepared;
  std::set<std::string> processed;
  for (auto &c : cs) {
    if (!processed.insert(c.path).second)
      continue;
    auto t = target(root_fd.n, c.path, false,
                    c.before.empty() && !c.expect_empty && !c.remove);
    c.original = load(t);
    if (c.expect_empty) {
      if (!c.original.exists || !c.original.text.empty())
        fail("expected existing empty file: " + c.path);
      c.result = c.after;
    } else if (c.remove && !c.expected_sha256.empty()) {
      if (!c.original.exists)
        fail("edit target missing: " + c.path);
      auto actual = sha256_hex(c.original.text);
      if (actual != c.expected_sha256)
        fail("removal digest mismatch: " + c.path + " (expected " +
             c.expected_sha256 + ", actual " + actual + ")");
    } else if (c.before.empty()) {
      if (c.original.exists)
        fail("creation target already exists: " + c.path);
      if (c.remove)
        fail("invalid removal");
      c.result = c.after;
    } else {
      if (!c.original.exists)
        fail("edit target missing: " + c.path);
      if (c.whole_file && c.original.text != c.before)
        fail("file changed since command started: " + c.path);
      if (c.remove) {
        if (c.original.text != c.before) {
          auto actual = sha256_hex(c.original.text);
          std::string hint = "removal requires whole file: " + c.path + " (" +
                             std::to_string(c.original.text.size()) +
                             " bytes, sha256 " + actual + ")";
          if (c.original.text.size() <= 256 &&
              redact(c.original.text) == c.original.text)
            hint += ". Actual content: " + Json(c.original.text).dump();
          fail(hint);
        }
      } else {
        std::vector<ResolvedPatch> patches;
        const bool strict_exact = c.whole_file;
        for (const auto &patch : cs) {
          if (patch.path != c.path)
            continue;
          patches.push_back(
              resolve_patch(c.original.text, patch, strict_exact));
        }
        std::sort(patches.begin(), patches.end(),
                  [](const auto &a, const auto &b) {
                    return a.start < b.start;
                  });
        for (size_t i = 1; i < patches.size(); ++i)
          if (patches[i - 1].end > patches[i].start)
            fail("overlapping changes: " + c.path);
        size_t offset = 0;
        for (const auto &patch : patches) {
          c.result.append(c.original.text, offset, patch.start - offset);
          c.result += patch.replacement;
          if (c.result.size() > max_file)
            fail("edited file too large");
          offset = patch.end;
        }
        c.result.append(c.original.text, offset);
        if (c.result.size() > max_file)
          fail("edited file too large");
      }
    }
    if (!reviewed && c.original.exists && c.original.text.size() >= 200 &&
        c.result.size() * 2 < c.original.text.size())
      fail("changes require review due to file truncation");
    // A declared output with identical text is still a precondition for the
    // rest of its batch. Validate it above, then leave its inode untouched.
    if (c.unchanged())
      continue;
    paths.push_back(c.path);
    snapshot.push_back({{"path", c.path},
                        {"existed", c.original.exists},
                        {"content", c.original.text},
                        {"mode", c.original.mode},
                        {"after", c.remove ? Json(nullptr) : Json(c.result)}});
    prepared.push_back(std::move(c));
  }
  cs = std::move(prepared);
  if (cs.empty())
    return {{"ok", true}, {"applied", Json::array()}, {"snapshot", nullptr}};
  auto snap = state / ("edit-" + random_id() + ".json");
  save(snap,
       Json{{"root", canonical_root.string()}, {"files", std::move(snapshot)}}.dump(),
       false);
  // save() syncs the snapshot directory. Also persist its name if it was
  // created for this edit before journaling a reference to the snapshot.
  auto snapshot_parent = rootfd(fs::canonical(state).parent_path());
  if (fsync(snapshot_parent.n))
    fail("cannot sync snapshot directory entry");
  auto snapshot_path = fs::absolute(snap).string();
  if (record) {
    Json operations = Json::array();
    for (const auto &c : cs)
      operations.push_back({{"path", c.path},
                            {"action", c.remove ? "remove" : c.original.exists ? "update" : "create"},
                            {"before_bytes", c.original.text.size()},
                            {"after_bytes", c.result.size()}});
    record("edit_intent", {{"snapshot", snapshot_path}, {"paths", paths},
                           {"operations", operations}});
  }
  Json result = {{"ok", true},
                 {"applied", Json::array()},
                 {"snapshot", snapshot_path}};
  try {
    for (auto &c : cs) {
      auto t = target(root_fd.n, c.path, !c.original.exists);
      if (!same(c.original, load(t)))
        fail("workspace file changed since review: " + c.path);
      if (c.remove) {
        if (before_publish)
          before_publish();
        if (unlinkat(t.parent.n, t.leaf.c_str(), 0))
          fail("cannot remove file: " + c.path);
      } else {
        std::string tmp = ".makorin-edit-" + random_id();
        Fd f(openat(t.parent.n, tmp.c_str(),
                    O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW,
                    0600));
        if (f.n < 0)
          fail("cannot create edit file");
        try {
          write_all_fd(f.n, c.result);
          if (fchmod(f.n, c.original.mode) || fsync(f.n))
            fail("cannot sync edit file");
          if (!same(c.original, load(t)))
            fail("workspace file changed during edit: " + c.path);
          if (before_publish)
            before_publish();
          if (renameat2(t.parent.n, tmp.c_str(), t.parent.n, t.leaf.c_str(),
                        c.original.exists ? 0 : RENAME_NOREPLACE))
            fail("cannot publish edit: " + c.path);
        } catch (...) {
          unlinkat(t.parent.n, tmp.c_str(), 0);
          throw;
        }
      }
      result["applied"].push_back(c.path);
      if (fsync(t.parent.n)) {
        result["uncertain_paths"] = Json::array({c.path});
        fail("cannot sync workspace change: " + c.path);
      }
      if (record)
        record("edit_file", {{"snapshot", snapshot_path}, {"path", c.path}});
    }
    // Reopen every destination after the batch. A successful rename alone
    // cannot establish that the planned bytes survived publication.
    for (const auto &c : cs) {
      auto t = target(root_fd.n, c.path);
      auto saved = load(t);
      if (c.remove ? saved.exists :
          (!saved.exists || saved.text != c.result || saved.mode != c.original.mode))
        fail("saved file differs from the planned change: " + c.path);
    }
    result["readback"] = "matched";
  } catch (const std::exception &e) {
    result["readback"] = "incomplete";
    result["ok"] = false;
    result["error"] = e.what();
  }
  if (record)
    record("edit_result", result);
  return result;
}

Json load_edit(const fs::path &root, const fs::path &state,
               const std::string &snapshot) {
  auto canonical_root = fs::canonical(root);
  auto canonical_state = fs::canonical(state);
  auto relative_state = canonical_state.lexically_relative(canonical_root);
  if (relative_state.empty() || *relative_state.begin() != "..")
    fail("snapshot state must be outside workspace");
  auto path = fs::path(snapshot);
  auto name = path.filename().string();
  if (name.size() != 34 || !name.starts_with("edit-") ||
      !name.ends_with(".json") ||
      name.substr(5, 24).find_first_not_of("0123456789abcdef") != std::string::npos ||
      (path.has_parent_path() && fs::canonical(path.parent_path()) != canonical_state))
    fail("invalid edit snapshot path");
  constexpr size_t max_snapshot = 6 * 2 * 100 * max_file + 4 * max_file;
  auto saved = Json::parse(read_file(canonical_state / name, max_snapshot));
  if (!saved.is_object() || !saved.contains("root") ||
      !saved.at("root").is_string() || !saved.contains("files") ||
      !saved.at("files").is_array() ||
      fs::path(saved.at("root").get<std::string>()).lexically_normal() !=
          canonical_root ||
      saved.at("files").size() > 100)
    fail("snapshot does not match workspace");
  return saved;
}
Json reconcile_edit(const fs::path &root, const fs::path &state,
                    const std::string &snapshot) {
  auto saved = load_edit(root, state, snapshot);
  auto root_fd = rootfd(fs::canonical(root));
  Json paths = Json::array();
  for (const auto &file : saved.at("files")) {
    if (!file.is_object() || !file.contains("path") ||
        !file.at("path").is_string() || !file.contains("content") ||
        !file.at("content").is_string() || !file.contains("existed") ||
        !file.at("existed").is_boolean() || !file.contains("mode") ||
        !file.at("mode").is_number_integer())
      fail("corrupt snapshot file entry");
    const auto &file_path = file.at("path").get_ref<const std::string &>();
    const auto &before = file.at("content").get_ref<const std::string &>();
    bool existed = file.at("existed").get<bool>();
    auto mode = file.at("mode").get<mode_t>();
    const char *status = "conflict";
    try {
      auto t = target(root_fd.n, file_path, false, true);
      auto actual = load(t);
      bool unchanged = actual.exists == existed &&
                       (!existed || (actual.text == before && actual.mode == mode));
      bool applied = file.contains("after") &&
                     (file.at("after").is_null()
                          ? !actual.exists
                          : file.at("after").is_string() && actual.exists &&
                                actual.mode == mode &&
                                actual.text == file.at("after").get_ref<const std::string &>());
      if (unchanged)
        status = "unchanged";
      else if (applied)
        status = "applied";
    } catch (const std::exception &) {
      // An inaccessible path or replacement with a different file type
      // cannot support a conclusion about which action wrote it.
    }
    paths.push_back({{"path", file_path}, {"state", status}});
  }
  return {{"snapshot", snapshot}, {"paths", std::move(paths)}};
}
int capture_outputs(int argc, char **argv) {
  try {
    auto work = rootfd("/work");
    size_t remaining = 512 * 1024;
    std::vector<std::string> captured;
    captured.reserve(argc > 1 ? static_cast<size_t>(argc - 1) : 0);
    std::vector<std::string> missing;
    for (int i = 1; i < argc; ++i) {
      const std::string path = argv[i];
      // Walk every directory by descriptor, including directories created by
      // the command. No path is reopened after checking it.
      File output;
      try {
        auto t = target(work.n, path, false, true);
        output = load(t);
      } catch (const std::exception &e) {
        fail(path + ": " + e.what());
      }
      if (!output.exists) {
        if (missing.size() < 5)
          missing.push_back(path);
        continue;
      }
      if (output.text.size() > remaining)
        fail("Generated data exceeds 512 KiB at " + path);
      remaining -= output.text.size();
      if (missing.empty())
        captured.push_back(std::move(output.text));
    }
    if (!missing.empty()) {
      std::string joined;
      for (size_t i = 0; i < missing.size(); ++i) {
        if (i)
          joined += ", ";
        joined += missing[i];
      }
      fail("Missing named shell output: " + joined);
    }
    for (const auto &text : captured) {
      write_all_fd(STDOUT_FILENO, text);
      write_all_fd(STDOUT_FILENO, std::string(1, '\0'));
    }
    return 0;
  } catch (const std::exception &e) {
    dprintf(STDERR_FILENO, "Cannot capture output: %s\n", e.what());
    return 65;
  }
}
struct OverlayScratch {
  fs::path base, upper, work;
  bool active = false;
  OverlayScratch() {
    char tmpl[] = "/tmp/makorin-ovl-XXXXXX";
    char *dir = mkdtemp(tmpl);
    if (!dir)
      return;
    base = dir;
    upper = base / "upper";
    work = base / "work";
    std::error_code ec;
    fs::create_directory(upper, ec);
    if (!ec)
      fs::create_directory(work, ec);
    active = !ec;
  }
  ~OverlayScratch() {
    if (!base.empty()) {
      std::error_code ec;
      fs::remove_all(base, ec);
    }
  }
};
std::pair<Json, size_t>
collect_discarded_writes(const fs::path &upper,
                         const std::vector<std::string> &outputs) {
  std::set<std::string> captured;
  for (const auto &o : outputs)
    captured.insert(fs::path(o).lexically_normal().generic_string());
  std::vector<std::string> found;
  size_t total = 0;
  size_t visited = 0;
  std::error_code ec;
  fs::recursive_directory_iterator it(
      upper, fs::directory_options::skip_permission_denied, ec),
      end;
  for (; !ec && it != end && visited < 512; it.increment(ec)) {
    ++visited;
    const auto &p = it->path();
    struct stat st{};
    if (lstat(p.c_str(), &st) != 0)
      continue;
    const bool is_whiteout =
        S_ISCHR(st.st_mode) && major(st.st_rdev) == 0 && minor(st.st_rdev) == 0;
    if (S_ISDIR(st.st_mode))
      continue;
    if (!S_ISREG(st.st_mode) && !S_ISLNK(st.st_mode) && !is_whiteout)
      continue;
    auto rel = p.lexically_relative(upper).generic_string();
    if (rel.empty() || rel == "." || captured.contains(rel))
      continue;
    ++total;
    if (found.size() < 32)
      found.push_back(is_whiteout ? (rel + " (deleted)") : rel);
  }
  std::sort(found.begin(), found.end());
  return {Json(found), total};
}
static Json run_shell(const fs::path &root, const std::string &command,
                      int timeout, const std::vector<std::string> &outputs,
                      RunMonitor *monitor, const std::string &restore,
                      const std::string &input) {
  if (command.empty() || command.size() > 32768 ||
      command.find('\0') != std::string::npos || timeout < 1 || timeout > 300)
    fail("invalid shell command or timeout");
  auto stopped = [&] {
    return monitor && (monitor->stop.stop_requested() || interrupted);
  };
  auto cancelled = [] {
    return Json{{"code", 130},
                {"termination", "cancelled"},
                {"stdout", ""},
                {"stderr", "Cancelled"}};
  };
  if (stopped())
    return cancelled();
  auto is_destructive_device = [](const std::string &tok) {
    auto s = lower_ascii(tok);
    auto check_path = [](const std::string &v) {
      for (const char *prefix :
           {"/dev/sd", "/dev/nvme", "/dev/mapper", "/dev/mem"})
        if (v.starts_with(prefix))
          return true;
      return false;
    };
    if (check_path(s))
      return true;
    auto eq = s.find('=');
    return eq != std::string::npos && check_path(s.substr(eq + 1));
  };
  auto is_root_target = [](const std::string &tok) {
    if (tok.empty())
      return false;
    // Shell sessions start at /work. A project-wide removal is a mistake
    // even inside a temporary overlay. Keep named scratch directories usable.
    auto path = (fs::path("/work") / tok).lexically_normal();
    while (path.filename().empty() && path.has_relative_path())
      path = path.parent_path();
    if (path.filename() == "*")
      path = path.parent_path();
    while (path.filename().empty() && path.has_relative_path())
      path = path.parent_path();
    return path == "/" || path == "/work";
  };
  auto is_destructive_cmd = [&](auto &&self, const std::vector<std::string> &tokens,
                                int depth, auto &&parse_script) -> bool {
    if (tokens.empty())
      return false;
    if (depth > 8)
      return true;
    size_t i = 0;
    while (i < tokens.size()) {
      const auto &t = tokens[i];
      auto eq = t.find('=');
      if (eq != std::string::npos && eq > 0 &&
          std::all_of(t.begin(), t.begin() + eq, [](unsigned char c) {
            return std::isalnum(c) || c == '_';
          }) &&
          !std::isdigit(static_cast<unsigned char>(t[0]))) {
        ++i;
        continue;
      }
      break;
    }
    if (i >= tokens.size())
      return false;
    std::string cmd = lower_ascii(fs::path(tokens[i]).filename().string());
    if (cmd == "sudo" || cmd == "env" || cmd == "command" || cmd == "exec" ||
        cmd == "nohup" || cmd == "nice" || cmd == "timeout" || cmd == "xargs") {
      auto takes_arg = [](const std::string &c, const std::string &opt) {
        if (c == "env")
          return opt == "-u" || opt == "-C" || opt == "-S" ||
                 opt == "--unset" || opt == "--chdir" ||
                 opt == "--split-string";
        if (c == "nice")
          return opt == "-n" || opt == "--adjustment";
        if (c == "timeout")
          return opt == "-k" || opt == "-s" || opt == "--kill-after" ||
                 opt == "--signal";
        if (c == "sudo")
          return opt == "-u" || opt == "-g" || opt == "-C" || opt == "-h" ||
                 opt == "-p" || opt == "-r" || opt == "-t" || opt == "-T" ||
                 opt == "-U";
        if (c == "xargs")
          return opt == "-I" || opt == "-L" || opt == "-n" || opt == "-P" ||
                 opt == "-s" || opt == "-d" || opt == "-a" || opt == "-E" ||
                 opt == "-R";
        return false;
      };
      size_t j = i + 1;
      while (j < tokens.size()) {
        const auto &arg = tokens[j];
        if (arg == "--") {
          ++j;
          break;
        }
        if (arg.starts_with("-") && arg.size() > 1) {
          if (arg.find('=') != std::string::npos) {
            ++j;
            continue;
          }
          if (takes_arg(cmd, arg)) {
            j += (j + 1 < tokens.size()) ? 2 : 1;
            continue;
          }
          ++j;
          continue;
        }
        if (cmd == "env") {
          auto eq = arg.find('=');
          if (eq != std::string::npos && eq > 0 &&
              std::all_of(arg.begin(), arg.begin() + eq, [](unsigned char c) {
                return std::isalnum(c) || c == '_';
              }) &&
              !std::isdigit(static_cast<unsigned char>(arg[0]))) {
            ++j;
            continue;
          }
        }
        break;
      }
      if (cmd == "timeout" && j < tokens.size())
        ++j;
      if (j < tokens.size()) {
        std::vector<std::string> rest(tokens.begin() + j, tokens.end());
        return self(self, rest, depth + 1, parse_script);
      }
      return false;
    }
    if ((cmd == "sh" || cmd == "bash" || cmd == "dash") && i + 2 < tokens.size()) {
      bool saw_c = false;
      for (size_t j = i + 1; j < tokens.size(); ++j) {
        if (tokens[j] == "--") {
          if (saw_c && j + 1 < tokens.size())
            return parse_script(parse_script, tokens[j + 1], depth + 1);
          break;
        }
        if (tokens[j].starts_with("--"))
          continue;
        if (tokens[j].starts_with("-") && tokens[j].size() > 1) {
          if (tokens[j].find('c') != std::string::npos)
            saw_c = true;
          continue;
        }
        if (saw_c)
          return parse_script(parse_script, tokens[j], depth + 1);
        break;
      }
    }
    if (cmd == "mkfs" || cmd.starts_with("mkfs.") || cmd == "fdisk" ||
        cmd == "parted" || cmd == "wipefs" || cmd == "shutdown" ||
        cmd == "reboot" || cmd == "poweroff" || cmd == "systemctl" ||
        cmd == "umount")
      return true;
    if (cmd == "dd") {
      for (size_t j = i + 1; j < tokens.size(); ++j) {
        auto low = lower_ascii(tokens[j]);
        if (low.starts_with("of=") && is_destructive_device(tokens[j]))
          return true;
      }
    }
    if (cmd == "shred" || cmd == "blkdiscard" || cmd == "tee" || cmd == "cp" ||
        cmd == "mv" || cmd == "rm" || cmd == "truncate") {
      for (size_t j = i + 1; j < tokens.size(); ++j) {
        if (is_destructive_device(tokens[j]))
          return true;
      }
    }
    if (cmd == "mount") {
      bool mutating = false;
      for (size_t j = i + 1; j < tokens.size(); ++j) {
        const auto &arg = tokens[j];
        if (arg == "-l" || arg == "--show-labels")
          continue;
        mutating = true;
        break;
      }
      if (mutating)
        return true;
    }
    if (cmd == "rm") {
      bool recursive = false;
      bool after_dd = false;
      std::vector<std::string> targets;
      for (size_t j = i + 1; j < tokens.size(); ++j) {
        const auto &arg = tokens[j];
        if (!after_dd && arg == "--") {
          after_dd = true;
          continue;
        }
        if (!after_dd && arg.starts_with("--")) {
          if (arg == "--recursive")
            recursive = true;
          continue;
        }
        if (!after_dd && arg.starts_with("-") && arg.size() > 1) {
          for (size_t k = 1; k < arg.size(); ++k) {
            if (arg[k] == 'r' || arg[k] == 'R')
              recursive = true;
          }
          continue;
        }
        targets.push_back(arg);
      }
      if (recursive) {
        for (const auto &tgt : targets)
          if (is_root_target(tgt))
            return true;
      }
    }
    return false;
  };
  auto check_shell_guard = [&](auto &&self, const std::string &src,
                               int depth) -> bool {
    if (depth > 8)
      return true;
    std::vector<std::string> current_tokens;
    std::string tok;
    bool in_tok = false;
    bool after_write_redir = false;
    bool single_q = false, double_q = false;
    std::vector<std::pair<std::string, bool>> heredocs; // delimiter, strip tabs
    // A here-document is data for its command, so "mount = x" in a script or
    // "systemctl" in a manual is not an invocation. Skip a body only when it
    // cannot expand a substitution and nothing outside it could run it.
    auto skip_heredocs = [&](size_t newline) {
      size_t pos = newline + 1;
      bool closed = true;
      for (const auto &[delimiter, strip] : heredocs) {
        closed = false;
        while (pos < src.size() && !closed) {
          const size_t end = std::min(src.find('\n', pos), src.size());
          std::string_view line(src.data() + pos, end - pos);
          while (strip && line.starts_with('\t'))
            line.remove_prefix(1);
          closed = line == delimiter;
          pos = std::min(end + 1, src.size());
        }
      }
      heredocs.clear();
      const std::string_view body(src.data() + newline, pos - newline);
      if (!closed || body.find('`') != std::string_view::npos ||
          body.find("$(") != std::string_view::npos)
        return newline;
      static const std::set<std::string> runners = {
          "sh",   "bash",   "dash",    "ksh",   "zsh",   "ash", "shell",
          "eval", "source", "busybox", "xargs", "stdin", "fd",  "parallel"};
      // A body can also be saved and then run by any name, so every command
      // outside it must be one that only reads or stores data.
      static const std::set<std::string> consumers = {
          "cat",  "tee",  "python", "python3", "node", "git",  "grep",
          "head", "tail", "wc",     "ls",      "cd",   "echo", "mkdir",
          "sort", "diff", "printf", "patch",   "test", "true"};
      const std::string outside =
          src.substr(0, newline) + "\n" + src.substr(pos) + "\n";
      std::string segment;
      for (size_t k = 0; k < outside.size(); ++k) {
        const char ch = outside[k];
        const bool duplicate = ch == '&' && k && outside[k - 1] == '>';
        if (duplicate || std::string_view(";|&\n()`").find(ch) ==
                             std::string_view::npos) {
          segment += ch;
          continue;
        }
        const auto command = trim(segment);
        if (!command.empty() &&
            !consumers.contains(command.substr(0, command.find_first_of(" \t<>"))))
          return newline;
        segment.clear();
      }
      std::string word;
      for (char ch : outside) {
        if (std::isalnum(static_cast<unsigned char>(ch)) || ch == '_') {
          word += ch;
          continue;
        }
        if (runners.contains(lower_ascii(word)))
          return newline;
        word.clear();
      }
      return pos - 1;
    };
    auto flush_tok = [&]() -> bool {
      if (in_tok) {
        if (after_write_redir) {
          after_write_redir = false;
          if (is_destructive_device(tok))
            return true;
        }
        current_tokens.push_back(tok);
        tok.clear();
        in_tok = false;
      }
      return false;
    };
    auto flush_cmd = [&] {
      if (flush_tok())
        return true;
      after_write_redir = false;
      if (!current_tokens.empty()) {
        // Check shell wrapper string contents recursively
        for (size_t j = 0; j + 2 < current_tokens.size(); ++j) {
          std::string c = lower_ascii(fs::path(current_tokens[j]).filename().string());
          if (c == "sh" || c == "bash" || c == "dash") {
            bool saw_c = false;
            for (size_t k = j + 1; k < current_tokens.size(); ++k) {
              if (current_tokens[k] == "--") {
                if (saw_c && k + 1 < current_tokens.size() &&
                    self(self, current_tokens[k + 1], depth + 1))
                  return true;
                break;
              }
              if (current_tokens[k].starts_with("--"))
                continue;
              if (current_tokens[k].starts_with("-") &&
                  current_tokens[k].size() > 1) {
                if (current_tokens[k].find('c') != std::string::npos)
                  saw_c = true;
                continue;
              }
              if (saw_c && self(self, current_tokens[k], depth + 1))
                return true;
              break;
            }
          }
        }
        if (is_destructive_cmd(is_destructive_cmd, current_tokens, depth, self))
          return true;
        current_tokens.clear();
      }
      return false;
    };
    for (size_t i = 0; i < src.size(); ++i) {
      char c = src[i];
      if (single_q) {
        if (c == '\'')
          single_q = false;
        else {
          tok += c;
          in_tok = true;
        }
        continue;
      }
      if (double_q) {
        if (c == '\\' && i + 1 < src.size()) {
          tok += src[++i];
          in_tok = true;
        } else if (c == '"') {
          double_q = false;
        } else if (c == '$' && i + 1 < src.size() && src[i + 1] == '(') {
          size_t start = i + 2, j = start;
          int nesting = 1;
          bool sq = false, dq = false;
          for (; j < src.size() && nesting > 0; ++j) {
            char ch = src[j];
            if (sq) {
              if (ch == '\'')
                sq = false;
              continue;
            }
            if (ch == '\\' && j + 1 < src.size()) {
              ++j;
              continue;
            }
            if (dq) {
              if (ch == '"')
                dq = false;
              continue;
            }
            if (ch == '\'')
              sq = true;
            else if (ch == '"')
              dq = true;
            else if (ch == '(')
              ++nesting;
            else if (ch == ')')
              --nesting;
          }
          size_t len = nesting == 0 ? (j - 1 - start) : (src.size() - start);
          if (self(self, src.substr(start, len), depth + 1))
            return true;
          i = nesting == 0 ? (j - 1) : (src.size() - 1);
          in_tok = true;
        } else if (c == '`') {
          size_t start = i + 1, j = start;
          for (; j < src.size(); ++j) {
            if (src[j] == '\\' && j + 1 < src.size()) {
              ++j;
              continue;
            }
            if (src[j] == '`')
              break;
          }
          size_t len = j - start;
          if (self(self, src.substr(start, len), depth + 1))
            return true;
          i = j < src.size() ? j : (src.size() - 1);
          in_tok = true;
        } else {
          tok += c;
          in_tok = true;
        }
        continue;
      }
      if (c == '\\' && i + 1 < src.size()) {
        tok += src[++i];
        in_tok = true;
        continue;
      }
      if (c == '\'') {
        single_q = true;
        in_tok = true;
        continue;
      }
      if (c == '"') {
        double_q = true;
        in_tok = true;
        continue;
      }
      if (c == ';' || c == '|' || c == '&' || c == '\n' || c == '(' ||
          c == ')' || c == '`') {
        if (flush_cmd())
          return true;
        if (c == '\n' && !heredocs.empty())
          i = skip_heredocs(i);
        continue;
      }
      if (c == '$' && i + 1 < src.size() && src[i + 1] == '(') {
        ++i;
        if (flush_cmd())
          return true;
        continue;
      }
      if (c == '#' && !in_tok) {
        while (i + 1 < src.size() && src[i + 1] != '\n')
          ++i;
        continue;
      }
      if (c == '>' || c == '<') {
        if (flush_tok())
          return true;
        if (src.compare(i, 2, "<<") == 0 && src.compare(i, 3, "<<<") != 0) {
          size_t k = i + 2;
          const bool strip = k < src.size() && src[k] == '-';
          k += strip;
          while (k < src.size() && (src[k] == ' ' || src[k] == '\t'))
            ++k;
          const char quote =
              k < src.size() && (src[k] == '\'' || src[k] == '"') ? src[k] : 0;
          k += quote != 0;
          const size_t start = k;
          while (k < src.size() &&
                 (std::isalnum(static_cast<unsigned char>(src[k])) ||
                  src[k] == '_'))
            ++k;
          // Unusual delimiters keep the conservative scan of every line.
          if (k > start && (!quote || (k < src.size() && src[k] == quote))) {
            heredocs.emplace_back(src.substr(start, k - start), strip);
            i = k - (quote == 0);
            continue;
          }
        }
        if (src.compare(i, 3, "<<<") == 0) {
          i += 2;
          continue;
        }
        if (c == '>' || (i + 1 < src.size() && src[i + 1] == '>')) {
          after_write_redir = true;
          if (i + 1 < src.size() &&
              (src[i + 1] == '>' || src[i + 1] == '|' || src[i + 1] == '&'))
            ++i;
        }
        continue;
      }
      if (std::isspace(static_cast<unsigned char>(c))) {
        if (flush_tok())
          return true;
        continue;
      }
      tok += c;
      in_tok = true;
    }
    return flush_cmd();
  };
  if (check_shell_guard(check_shell_guard, command, 0))
    fail("destructive workspace, device or OS command refused");
  auto rfd = rootfd(root);
  constexpr size_t capture_limit = 512 * 1024;
  if (outputs.size() > 64)
    fail("at most 64 named shell outputs");
  std::set<fs::path> unique;
  std::vector<File> originals;
  size_t bytes = 0;
  for (const auto &path : outputs) {
    if (persistence_probe(path))
      fail("Refusing to write a persistence probe or ad-hoc verifier into the "
           "project: " +
           path);
    if (!unique.insert(fs::path(path).lexically_normal()).second)
      fail("duplicate shell output");
    auto t = target(rfd.n, path, false, true);
    auto original = load(t);
    bytes += original.text.size();
    if (bytes > capture_limit)
      fail("shell outputs exceed 512 KiB of original text");
    originals.push_back(std::move(original));
  }
  auto absolute = fs::canonical(root);
  if (absolute == "/")
    fail("workspace root cannot be filesystem root");
  struct ScratchEtc {
    std::string dir;
    ~ScratchEtc() {
      if (!dir.empty()) {
        std::error_code ec;
        fs::remove_all(dir, ec);
      }
    }
  } etc_scratch;
  OverlayScratch ovl;
  const bool use_host_overlay = ovl.active && restore.empty();
  std::string sandbox_path = "/usr/bin:/bin:/usr/local/bin";
  auto build_bwrap_args = [&](bool with_host_overlay) {
    std::vector<std::string> a = {"bwrap",
                                  "--die-with-parent",
                                  "--new-session",
                                  "--unshare-all",
                                  "--clearenv",
                                  "--setenv",
                                  "HOME",
                                  "/tmp",
                                  "--setenv",
                                  "LANG",
                                  "C.UTF-8",
                                  "--setenv",
                                  "LC_ALL",
                                  "C.UTF-8",
                                  // Prevent interactive pagers and progress
                                  // bars from stalling or flooding tool
                                  // observations.
                                  "--setenv",
                                  "PAGER",
                                  "cat",
                                  "--setenv",
                                  "MANPAGER",
                                  "cat",
                                  "--setenv",
                                  "GIT_PAGER",
                                  "cat",
                                  "--setenv",
                                  "LESS",
                                  "-R",
                                  "--setenv",
                                  "PIP_PROGRESS_BAR",
                                  "off",
                                  "--setenv",
                                  "TQDM_DISABLE",
                                  "1",
                                  "--overlay-src",
                                  absolute.string()};
    if (with_host_overlay) {
      a.insert(a.end(),
               {"--overlay", ovl.upper.string(), ovl.work.string(), "/work"});
    } else {
      a.insert(a.end(), {"--tmp-overlay", "/work"});
    }
    a.insert(a.end(), {"--chdir", "/work", "--proc", "/proc", "--dev", "/dev",
                       "--tmpfs", "/tmp", "--ro-bind", "/usr", "/usr",
                       "--symlink", "usr/bin", "/bin", "--symlink", "usr/lib",
                       "/lib", "--symlink", "usr/lib64", "/lib64"});
    return a;
  };
  std::vector<std::string> args = build_bwrap_args(use_host_overlay);
  {
    // Provide synthetic minimal passwd/group entries for the current UID/GID so
    // tools calling getpwuid/getgrgid (Go, Python, whoami, id) work without
    // disclosing host /etc/passwd or /etc/group.
    std::string tmpl = "/tmp/makorin-etc-XXXXXX";
    if (mkdtemp(tmpl.data())) {
      etc_scratch.dir = tmpl;
      const auto uid = getuid();
      const auto gid = getgid();
      std::string passwd = "root:x:0:0:root:/root:/bin/sh\n";
      if (uid != 0 && uid != 65534)
        passwd += "makorin:x:" + std::to_string(uid) + ":" +
                  std::to_string(gid) + ":makorin:/tmp:/bin/sh\n";
      passwd += "nobody:x:65534:65534:nobody:/nonexistent:/usr/sbin/nologin\n";
      std::string group = "root:x:0:\n";
      if (gid != 0 && gid != 65534)
        group += "makorin:x:" + std::to_string(gid) + ":\n";
      group += "nogroup:x:65534:\n";
      auto write_etc = [&](const char *name, const std::string &body) {
        auto path = fs::path(etc_scratch.dir) / name;
        int fd =
            open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
        if (fd < 0)
          return false;
        Fd guard(fd);
        write_all_fd(fd, body);
        return true;
      };
      if (write_etc("passwd", passwd) && write_etc("group", group)) {
        args.insert(args.end(),
                    {"--ro-bind",
                     (fs::path(etc_scratch.dir) / "passwd").string(),
                     "/etc/passwd", "--ro-bind",
                     (fs::path(etc_scratch.dir) / "group").string(),
                     "/etc/group", "--setenv", "USER", "makorin", "--setenv",
                     "LOGNAME", "makorin"});
      }
    }
  }
  {
    std::error_code alt_ec;
    if (fs::exists("/etc/alternatives", alt_ec) && !alt_ec)
      args.insert(args.end(),
                  {"--ro-bind", "/etc/alternatives", "/etc/alternatives"});
    std::error_code fonts_ec;
    if (fs::is_directory("/etc/fonts", fonts_ec) && !fonts_ec)
      args.insert(args.end(), {"--ro-bind", "/etc/fonts", "/etc/fonts"});
  }
  // Rustup shims require the user's configuration and home directory. Expose
  // the stable toolchain itself instead, and only the public crates.io cache.
  // All Cargo state and extracted sources remain disposable under /tmp.
  if (const char *home = std::getenv("HOME");
      home && fs::path(home).is_absolute()) {
    std::error_code rust_ec;
    fs::path base = fs::canonical(home, rust_ec);
    if (rust_ec)
      base.clear();
    utsname host{};
    if (uname(&host) != 0)
      base.clear();
    auto is_valid_toolchain = [&](const fs::path &tc) {
      std::error_code tc_ec;
      return !tc.empty() && fs::canonical(tc, tc_ec) == tc && !tc_ec &&
             fs::is_regular_file(tc / "bin/cargo", tc_ec) && !tc_ec &&
             fs::is_regular_file(tc / "bin/rustc", tc_ec) && !tc_ec;
    };
    fs::path toolchain;
    if (!base.empty()) {
      auto toolchains_dir = base / ".rustup/toolchains";
      auto preferred =
          toolchains_dir /
          (std::string("stable-") + host.machine + "-unknown-linux-gnu");
      if (is_valid_toolchain(preferred)) {
        toolchain = preferred;
      } else if (fs::is_directory(toolchains_dir, rust_ec) && !rust_ec) {
        for (const auto &entry :
             fs::directory_iterator(toolchains_dir, rust_ec)) {
          if (rust_ec)
            break;
          std::error_code st_ec;
          auto st = entry.symlink_status(st_ec);
          if (!st_ec && !fs::is_symlink(st) && fs::is_directory(st) &&
              is_valid_toolchain(entry.path())) {
            toolchain = entry.path();
            break;
          }
        }
      }
    }
    if (!toolchain.empty()) {
      sandbox_path = "/opt/rust/bin:" + sandbox_path;
      args.insert(args.end(),
                  {"--ro-bind", toolchain.string(), "/opt/rust", "--setenv",
                   "CARGO_HOME", "/tmp/cargo", "--dir", "/tmp/cargo/registry"});
      for (const char *kind : {"index", "cache"}) {
        auto reg_dir = base / ".cargo/registry" / kind;
        auto parent = std::string("/tmp/cargo/registry/") + kind;
        std::error_code reg_ec;
        if (!fs::is_directory(reg_dir, reg_ec) || reg_ec)
          continue;
        bool added_parent = false;
        for (const auto &entry : fs::directory_iterator(reg_dir, reg_ec)) {
          if (reg_ec)
            break;
          auto name = entry.path().filename().string();
          if (!name.starts_with("index.crates.io-"))
            continue;
          std::error_code st_ec;
          auto st = entry.symlink_status(st_ec);
          if (st_ec || fs::is_symlink(st) || !fs::is_directory(st))
            continue;
          auto canon = fs::canonical(entry.path(), st_ec);
          if (st_ec || canon != entry.path())
            continue;
          if (!added_parent) {
            args.insert(args.end(), {"--dir", parent});
            added_parent = true;
          }
          args.insert(args.end(),
                      {"--ro-bind", canon.string(), parent + "/" + name});
        }
      }
    }
    // Expose public Go module cache read-only so offline `go test` works
    // without network access or exposing host credentials/source.
    if (!base.empty()) {
      std::error_code go_ec;
      auto mod_dir = base / "go/pkg/mod";
      auto st = fs::symlink_status(mod_dir, go_ec);
      if (!go_ec && !fs::is_symlink(st) && fs::is_directory(st)) {
        auto canon = fs::canonical(mod_dir, go_ec);
        if (!go_ec && canon == mod_dir) {
          args.insert(args.end(),
                      {"--ro-bind", canon.string(), "/opt/gomodcache",
                       "--setenv", "GOMODCACHE", "/opt/gomodcache",
                       "--setenv", "GOPATH", "/tmp/go",
                       "--setenv", "GOCACHE", "/tmp/gocache",
                       "--setenv", "GOPROXY", "off",
                       "--setenv", "GOSUMDB", "off"});
        }
      }
      // Expose an nvm-managed Node runtime read-only when system node is absent
      // (without exposing ~/.npmrc or credentials).
      std::error_code node_ec;
      bool has_sys_node =
          (fs::exists("/usr/bin/node", node_ec) && !node_ec) ||
          (fs::exists("/usr/local/bin/node", node_ec) && !node_ec);
      if (!has_sys_node) {
        auto nvm_root = base / ".nvm/versions/node";
        auto is_valid_node = [&](const fs::path &dir) {
          std::error_code ec;
          return !dir.empty() && fs::canonical(dir, ec) == dir && !ec &&
                 fs::is_regular_file(dir / "bin/node", ec) && !ec;
        };
        fs::path node_dir;
        if (const char *host_path = std::getenv("PATH")) {
          std::string p(host_path);
          size_t pos = 0;
          while (pos <= p.size()) {
            auto sep = p.find(':', pos);
            auto entry = p.substr(pos, sep == std::string::npos ? sep : sep - pos);
            if (!entry.empty()) {
              std::error_code ec;
              auto candidate = fs::path(entry).lexically_normal();
              while (candidate.filename().empty() && candidate.has_relative_path())
                candidate = candidate.parent_path();
              if (candidate.filename() == "bin" &&
                  candidate.parent_path().parent_path() == nvm_root &&
                  is_valid_node(candidate.parent_path())) {
                node_dir = candidate.parent_path();
                break;
              }
            }
            if (sep == std::string::npos)
              break;
            pos = sep + 1;
          }
        }
        if (node_dir.empty() && fs::is_directory(nvm_root, node_ec) && !node_ec) {
          std::vector<fs::path> versions;
          for (const auto &entry : fs::directory_iterator(nvm_root, node_ec)) {
            if (node_ec)
              break;
            std::error_code st_ec;
            auto st = entry.symlink_status(st_ec);
            if (!st_ec && !fs::is_symlink(st) && fs::is_directory(st) &&
                is_valid_node(entry.path()))
              versions.push_back(entry.path());
          }
          if (!versions.empty()) {
            std::sort(versions.begin(), versions.end());
            node_dir = versions.back();
          }
        }
        if (!node_dir.empty()) {
          sandbox_path = "/opt/node/bin:" + sandbox_path;
          args.insert(args.end(),
                      {"--ro-bind", node_dir.string(), "/opt/node", "--setenv",
                       "npm_config_offline", "true", "--setenv",
                       "npm_config_cache", "/tmp/npm-cache"});
        }
      }
    }
  }
  args.insert(args.end(), {"--setenv", "PATH", sandbox_path});
  std::error_code ec;
  size_t count = 0;
  size_t vendor_count = 0;
  fs::recursive_directory_iterator it(absolute, fs::directory_options::none,
                                      ec),
      end;
  if (ec)
    fail("cannot inspect workspace for protected files");
  for (; it != end; it.increment(ec)) {
    if (stopped())
      return cancelled();
    if (ec)
      fail("cannot inspect workspace for protected files");
    auto status = it->symlink_status(ec);
    if (ec)
      fail("cannot inspect workspace path");
    if (fs::is_symlink(status)) {
      it.disable_recursion_pending();
      continue;
    }
    auto rel = it->path().lexically_relative(absolute);
    bool in_vendor = false;
    for (const auto &part : rel) {
      if (part == "node_modules" || part == "target") {
        in_vendor = true;
        break;
      }
    }
    if (in_vendor) {
      if (++vendor_count > 500000)
        fail("workspace vendor directory is too large to inspect safely");
    } else if (++count > 200000)
      fail("workspace is too large to inspect safely");
    auto dest = (fs::path("/work") / rel).string();
    if (!fs::is_directory(status) && !fs::is_regular_file(status)) {
      args.insert(args.end(), {"--ro-bind", "/dev/null", dest});
      continue;
    }
    if (!protected_path(rel))
      continue;
    if (fs::is_directory(status)) {
      args.insert(args.end(), {"--tmpfs", dest});
      it.disable_recursion_pending();
    } else if (fs::is_regular_file(status))
      args.insert(args.end(), {"--ro-bind", "/dev/null", dest});
    else
      fail("protected workspace path has unsupported type");
  }
  if (!restore.empty()) {
    // Only the overlay process receives the preimage. The path and command
    // are separate arguments, and the test starts with stdin at EOF.
    args.insert(
        args.end(),
        {"--setenv", "MAKORIN_COMMAND", command, "--", "/bin/sh", "-c",
         R"SH(cat > "$1" && [ "$(stat -c %s -- "$1")" = "$2" ] || exit 125
exec /bin/sh -c 'eval "unset MAKORIN_COMMAND
$MAKORIN_COMMAND"')SH",
         "makorin-control", restore, std::to_string(input.size())});
  } else if (outputs.empty()) {
    args.insert(args.end(),
                {"--setenv", "MAKORIN_COMMAND", command, "--", "/bin/sh", "-c",
                 R"SH(eval "unset MAKORIN_COMMAND
$MAKORIN_COMMAND")SH"});
  } else {
    // The child sees only the disposable overlay. Pass filenames as argv,
    // never interpolate them into shell source. NUL separates text files.
    // Diagnostics use stderr so command output cannot be mistaken for a file.
    // Resolve our own executable before bubblewrap enters its PID namespace.
    // If the binary was replaced or unlinked while running, Linux reports
    // "<path> (deleted)"; copy our live /proc/self/exe into the scratch dir
    // so bubblewrap can still ro-bind the exact running executable.
    auto binary = fs::read_symlink("/proc/self/exe").string();
    std::error_code bin_ec;
    if (!fs::is_regular_file(binary, bin_ec)) {
      bool resolved = false;
      if (etc_scratch.dir.empty()) {
        std::string tmpl = "/tmp/makorin-etc-XXXXXX";
        if (mkdtemp(tmpl.data()))
          etc_scratch.dir = tmpl;
      }
      if (!etc_scratch.dir.empty()) {
        const auto copy_path = etc_scratch.dir + "/makorin-capture";
        int sfd = open("/proc/self/exe", O_RDONLY | O_CLOEXEC);
        int dfd = sfd >= 0 ? open(copy_path.c_str(),
                                  O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC,
                                  0700)
                           : -1;
        bool copied = false;
        if (sfd >= 0 && dfd >= 0) {
          char buf[65536];
          copied = true;
          for (;;) {
            ssize_t n = read(sfd, buf, sizeof(buf));
            if (n < 0 && errno == EINTR)
              continue;
            if (n <= 0) {
              if (n < 0)
                copied = false;
              break;
            }
            const char *p = buf;
            ssize_t rem = n;
            while (rem > 0) {
              ssize_t w = write(dfd, p, static_cast<size_t>(rem));
              if (w < 0 && errno == EINTR)
                continue;
              if (w <= 0) {
                copied = false;
                break;
              }
              p += w;
              rem -= w;
            }
            if (!copied)
              break;
          }
        }
        if (dfd >= 0)
          close(dfd);
        if (sfd >= 0)
          close(sfd);
        if (copied) {
          binary = copy_path;
          resolved = true;
        }
      }
      constexpr std::string_view deleted_suffix = " (deleted)";
      if (!resolved && binary.size() > deleted_suffix.size() &&
          binary.ends_with(deleted_suffix)) {
        auto stripped =
            binary.substr(0, binary.size() - deleted_suffix.size());
        std::error_code stripped_ec;
        if (fs::is_regular_file(stripped, stripped_ec) &&
            access(stripped.c_str(), X_OK) == 0)
          binary = std::move(stripped);
      }
    }
    args.insert(
        args.end(),
        {"--setenv", "MAKORIN_COMMAND", command, "--ro-bind", binary,
         "/makorin-capture", "--", "/bin/sh", "-c",
         R"SH(/bin/sh -c 'eval "unset MAKORIN_COMMAND
$MAKORIN_COMMAND"' >&2 || exit $?; exec /makorin-capture "$@")SH",
         "makorin"});
    args.insert(args.end(), outputs.begin(), outputs.end());
  }
  if (stopped())
    return cancelled();
  const size_t stream_limit =
      outputs.empty() ? (128 * 1024) : (capture_limit + outputs.size() + 1024);
  auto result = run(args, input, timeout, stream_limit, {}, monitor,
                    outputs.empty() ? CaptureMode::head_tail
                                    : CaptureMode::head);
  bool host_overlay_ran = use_host_overlay;
  if (use_host_overlay && result.end == Result::exited && result.code != 0 &&
      result.out.empty() && result.err.find("bwrap:") != std::string::npos) {
    // Fallback for hosts/containers whose bubblewrap cannot mount host-backed
    // userns overlayfs.
    auto it = std::find(args.begin(), args.end(), "--overlay");
    if (it != args.end() && std::distance(it, args.end()) >= 4) {
      it = args.erase(it, it + 4);
      args.insert(it, {"--tmp-overlay", "/work"});
      host_overlay_ran = false;
      result = run(args, input, timeout, stream_limit, {}, monitor,
                   outputs.empty() ? CaptureMode::head_tail
                                   : CaptureMode::head);
    }
  }
  Json discarded_list = Json::array();
  size_t discarded_total = 0;
  if (host_overlay_ran && result.end == Result::exited) {
    auto [dlist, dtotal] = collect_discarded_writes(ovl.upper, outputs);
    discarded_list = std::move(dlist);
    discarded_total = dtotal;
  }
  if (!outputs.empty()) {
    Json changes = Json::array();
    if (result.code == 0 && result.end == Result::exited) {
      auto fail_with_diag = [&](const std::string &msg) {
        if (!result.err.empty()) {
          auto diag = clipped(redact(result.err), 512);
          if (!diag.empty())
            fail(msg + " (diagnostics: " + diag + ")");
        }
        fail(msg);
      };
      if (result.out.size() > capture_limit + outputs.size())
        fail_with_diag("shell outputs exceed 512 KiB of generated text");
      size_t start = 0;
      for (size_t i = 0; i < outputs.size(); ++i) {
        size_t end = result.out.find('\0', start);
        if (end == std::string::npos)
          fail_with_diag("incomplete shell output");
        const auto after = result.out.substr(start, end - start);
        start = end + 1;
        const auto &before = originals[i];
        for (auto *text : {&before.text, &after}) {
          if (redact(*text) != *text ||
              text->find("PRIVATE KEY-----") != std::string::npos)
            fail_with_diag("refusing potentially sensitive generated edit");
        }
        changes.push_back(
            {{"path", outputs[i]},
             {"before", before.text},
             {"after", after},
             {"whole_file", true},
             {"expect_empty", before.exists && before.text.empty()}});
      }
      if (start != result.out.size())
        fail_with_diag("binary data in shell output");
      // Reject invalid UTF-8 before taking a snapshot or requesting review.
      try {
        (void)changes.dump();
      } catch (const std::exception &e) {
        fail_with_diag(e.what());
      }
    }
    Json response = {{"code", result.code},
                     {"diagnostics", result.err},
                     {"changes", changes}};
    if (discarded_total > 0) {
      response["discarded_writes"] = std::move(discarded_list);
      if (discarded_total > response["discarded_writes"].size())
        response["discarded_writes_total"] = discarded_total;
    }
    if (result.end != Result::exited)
      response["termination"] =
          result.end == Result::cancelled ? "cancelled" : "timed out";
    return response;
  }
  Json response = {
      {"code", result.code}, {"stdout", result.out}, {"stderr", result.err}};
  if (discarded_total > 0) {
    response["discarded_writes"] = std::move(discarded_list);
    if (discarded_total > response["discarded_writes"].size())
      response["discarded_writes_total"] = discarded_total;
  }
  if (result.out_elided > 0 || result.err_elided > 0) {
    response["elided_bytes"] = result.out_elided + result.err_elided;
    response["warning"] =
        "Command output exceeded capture limit (preserved head and tail). "
        "Use targeted commands such as head, tail, sed, or grep -n to inspect "
        "specific sections.";
  }
  if (result.end != Result::exited)
    response["termination"] =
        result.end == Result::cancelled ? "cancelled" : "timed out";
  return response;
}
bool persistence_probe(const std::string &path) {
  auto name = lower_ascii(fs::path(path).filename().string());
  // Scratch names from an unbounded session, not every file that mentions a probe.
  if (name == "test.txt" ||
      (name.starts_with("probe_") && name.ends_with(".txt")))
    return true;
  return name.starts_with("verify_") &&
         (name.ends_with(".js") || name.ends_with(".mjs") ||
          name.ends_with(".cjs"));
}
Json shell(const fs::path &root, const std::string &command, int timeout,
           const std::vector<std::string> &outputs, RunMonitor *monitor) {
  return run_shell(root, command, timeout, outputs, monitor, {}, {});
}

Json regression_control(const fs::path &root, const fs::path &state,
                        const std::string &snapshot, const std::string &path,
                        const std::string &command, int timeout,
                        const std::string &latest_snapshot) {
  auto saved = load_edit(root, state, snapshot);
  std::optional<Json> expected_after;
  if (!latest_snapshot.empty() && latest_snapshot != snapshot) {
    auto latest = load_edit(root, state, latest_snapshot);
    for (const auto &lf : latest.at("files")) {
      if (lf.is_object() && lf.contains("path") && lf.at("path") == path &&
          lf.contains("after")) {
        expected_after = lf.at("after");
        break;
      }
    }
    if (!expected_after)
      fail("Control path does not match the latest edit");
  }
  for (const auto &file : saved.at("files")) {
    if (!file.is_object() || !file.contains("path") ||
        !file.at("path").is_string() || !file.contains("existed") ||
        !file.at("existed").is_boolean() || !file.contains("content") ||
        !file.at("content").is_string() || !file.contains("after"))
      fail("corrupt snapshot file entry");
    if (file.at("path") != path)
      continue;
    auto work = rootfd(root);
    auto t = target(work.n, path);
    auto current = load(t);
    const Json &after_ref = expected_after ? *expected_after : file.at("after");
    if (!file.at("existed").get<bool>() || !current.exists ||
        after_ref != current.text || file.at("content") == current.text)
      fail("Control requires an unchanged, previously existing edited file");
    return run_shell(root, command, timeout, {}, nullptr, path,
                     file.at("content").get_ref<const std::string &>());
  }
  fail("Control path does not match the edit");
}
} // namespace mk
