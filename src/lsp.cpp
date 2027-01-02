#include "lsp.hpp"
#include "hooks.hpp"
#include "protected.hpp"
#include "raii.hpp"
#include "runtime.hpp"
#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <limits>
#include <optional>
#include <poll.h>
#include <shared_mutex>
#include <spawn.h>
#include <stdexcept>
#include <sys/stat.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <unordered_map>
#include <utility>

namespace mk {

namespace {

using Clock = std::chrono::steady_clock;

constexpr std::size_t kMaxFileBytes = 2u * 1024u * 1024u;
constexpr std::size_t kMaxHeaderBytes = 64u * 1024u;
constexpr std::size_t kMaxStderrTail = 8u * 1024u;
constexpr std::size_t kMaxHoverBytes = 16u * 1024u;
constexpr std::size_t kMaxLocations = 200u;
constexpr std::size_t kMaxSymbols = 500u;
constexpr int kMaxSymbolDepth = 16;
constexpr int kKillPollMs = 200;
constexpr int kPollSliceMs = 50;
constexpr int kCancelWriteTimeoutMs = 200;
constexpr int kDidCloseWriteTimeoutMs = 1000;

enum class FailureKind {
  Transport,
  Timeout,
  Cancelled,
  UnsupportedEncoding,
  RpcError,
};

struct LspError : std::runtime_error {
  FailureKind kind;
  LspError(FailureKind k, const std::string &msg)
      : std::runtime_error(msg), kind(k) {}
};

struct SpawnActionsGuard {
  posix_spawn_file_actions_t actions{};
  explicit SpawnActionsGuard() noexcept {
    ::posix_spawn_file_actions_init(&actions);
  }
  ~SpawnActionsGuard() noexcept { ::posix_spawn_file_actions_destroy(&actions); }
  SpawnActionsGuard(const SpawnActionsGuard &) = delete;
  SpawnActionsGuard &operator=(const SpawnActionsGuard &) = delete;
};

struct SpawnAttrGuard {
  posix_spawnattr_t attr{};
  explicit SpawnAttrGuard() noexcept { ::posix_spawnattr_init(&attr); }
  ~SpawnAttrGuard() noexcept { ::posix_spawnattr_destroy(&attr); }
  SpawnAttrGuard(const SpawnAttrGuard &) = delete;
  SpawnAttrGuard &operator=(const SpawnAttrGuard &) = delete;
};

// Temporarily blocks SIGPIPE on the calling thread and clears any newly
// generated pending SIGPIPE before restoring the previous mask so broken
// pipe writes return EPIPE without altering process-global signal handlers.
class SigpipeBlockGuard {
  sigset_t old_mask_{};
  bool blocked_ = false;
  bool was_pending_ = false;

public:
  SigpipeBlockGuard() noexcept {
    sigset_t block;
    sigemptyset(&block);
    sigaddset(&block, SIGPIPE);
    if (::pthread_sigmask(SIG_BLOCK, &block, &old_mask_) == 0) {
      blocked_ = true;
      sigset_t pending;
      sigemptyset(&pending);
      if (::sigpending(&pending) == 0 && sigismember(&pending, SIGPIPE) == 1)
        was_pending_ = true;
    }
  }
  ~SigpipeBlockGuard() noexcept {
    if (!blocked_)
      return;
    if (!was_pending_) {
      sigset_t drain;
      sigemptyset(&drain);
      sigaddset(&drain, SIGPIPE);
      sigset_t pending;
      sigemptyset(&pending);
      if (::sigpending(&pending) == 0 && sigismember(&pending, SIGPIPE) == 1) {
        struct timespec zero{};
        while (::sigtimedwait(&drain, nullptr, &zero) < 0 && errno == EINTR) {
        }
      }
    }
    ::pthread_sigmask(SIG_SETMASK, &old_mask_, nullptr);
  }
  SigpipeBlockGuard(const SigpipeBlockGuard &) = delete;
  SigpipeBlockGuard &operator=(const SigpipeBlockGuard &) = delete;
};

// Advances pos by one UTF-8 sequence (at least 1 byte) and returns its UTF-16
// code-unit width (2 for valid supplementary code points, 1 otherwise).
std::size_t step_utf8_codepoint(std::string_view s, std::size_t &pos) noexcept {
  const auto b0 = static_cast<unsigned char>(s[pos]);
  if (b0 < 0x80u) {
    ++pos;
    return 1;
  }
  std::size_t len = 0;
  std::uint32_t cp = 0;
  if (b0 >= 0xC2u && b0 <= 0xDFu) {
    len = 2;
    cp = b0 & 0x1Fu;
  } else if (b0 >= 0xE0u && b0 <= 0xEFu) {
    len = 3;
    cp = b0 & 0x0Fu;
  } else if (b0 >= 0xF0u && b0 <= 0xF4u) {
    len = 4;
    cp = b0 & 0x07u;
  } else {
    ++pos;
    return 1;
  }
  if (pos + len > s.size()) {
    ++pos;
    return 1;
  }
  for (std::size_t j = 1; j < len; ++j) {
    const auto bj = static_cast<unsigned char>(s[pos + j]);
    if ((bj & 0xC0u) != 0x80u) {
      ++pos;
      return 1;
    }
    cp = (cp << 6) | (bj & 0x3Fu);
  }
  if ((len == 3 && cp < 0x800u) || (len == 4 && cp < 0x10000u) ||
      (cp >= 0xD800u && cp <= 0xDFFFu) || cp > 0x10FFFFu) {
    ++pos;
    return 1;
  }
  pos += len;
  return cp >= 0x10000u ? 2 : 1;
}

std::string ascii_lower(std::string_view s) {
  std::string out;
  out.reserve(s.size());
  for (char c : s)
    out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
  return out;
}

bool contains_nul(std::string_view s) noexcept {
  return s.find('\0') != std::string_view::npos;
}

bool has_control_char(std::string_view s) noexcept {
  for (char c : s) {
    const auto u = static_cast<unsigned char>(c);
    if (u < 0x20u || u == 0x7Fu)
      return true;
  }
  return false;
}

std::string normalize_extension(std::string_view raw) {
  if (raw.empty() || contains_nul(raw))
    throw std::invalid_argument("LSP extension key must be non-empty");
  std::string ext = ascii_lower(raw);
  if (ext.front() != '.')
    ext.insert(ext.begin(), '.');
  if (ext.size() < 2 || ext.back() == '.')
    throw std::invalid_argument("LSP extension key is invalid: " +
                                std::string(raw));
  char prev = '\0';
  for (std::size_t i = 1; i < ext.size(); ++i) {
    const char c = ext[i];
    const auto u = static_cast<unsigned char>(c);
    const bool ok =
        std::isalnum(u) || c == '+' || c == '-' || c == '_' || c == '.';
    if (!ok || (c == '.' && prev == '.'))
      throw std::invalid_argument("LSP extension key is invalid: " +
                                  std::string(raw));
    prev = c;
  }
  return ext;
}

int parse_int_range(const Json &obj, const char *key, int default_val, int lo,
                    int hi) {
  if (!obj.contains(key) || obj[key].is_null())
    return default_val;
  const Json &v = obj[key];
  if (!v.is_number_integer())
    throw std::invalid_argument(std::string("LSP ") + key +
                                " must be an integer");
  const auto n = v.get<std::int64_t>();
  if (n < lo || n > hi)
    throw std::invalid_argument(std::string("LSP ") + key + " must be in [" +
                                std::to_string(lo) + ", " + std::to_string(hi) +
                                "]");
  return static_cast<int>(n);
}

std::size_t parse_size_range(const Json &obj, const char *key,
                             std::size_t default_val, std::size_t lo,
                             std::size_t hi) {
  if (!obj.contains(key) || obj[key].is_null())
    return default_val;
  const Json &v = obj[key];
  if (!v.is_number_integer())
    throw std::invalid_argument(std::string("LSP ") + key +
                                " must be an integer");
  if (v.is_number_unsigned()) {
    const auto n = v.get<std::uint64_t>();
    if (n < lo || n > hi)
      throw std::invalid_argument(std::string("LSP ") + key + " must be in [" +
                                  std::to_string(lo) + ", " +
                                  std::to_string(hi) + "]");
    return static_cast<std::size_t>(n);
  }
  const auto n = v.get<std::int64_t>();
  if (n < static_cast<std::int64_t>(lo) || n > static_cast<std::int64_t>(hi))
    throw std::invalid_argument(std::string("LSP ") + key + " must be in [" +
                                std::to_string(lo) + ", " + std::to_string(hi) +
                                "]");
  return static_cast<std::size_t>(n);
}

bool is_unreserved_uri_char(unsigned char c) noexcept {
  return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
         (c >= '0' && c <= '9') || c == '-' || c == '.' || c == '_' ||
         c == '~' || c == '/';
}

std::string path_to_file_uri(const fs::path &abs_path) {
  static constexpr char kHex[] = "0123456789ABCDEF";
  const std::string raw = abs_path.generic_string();
  std::string out;
  out.reserve(7 + raw.size() + 8);
  out.append("file://");
  for (char ch : raw) {
    const auto c = static_cast<unsigned char>(ch);
    if (is_unreserved_uri_char(c)) {
      out.push_back(ch);
    } else {
      out.push_back('%');
      out.push_back(kHex[c >> 4]);
      out.push_back(kHex[c & 0x0Fu]);
    }
  }
  return out;
}

int hex_digit(char c) noexcept {
  if (c >= '0' && c <= '9')
    return c - '0';
  if (c >= 'a' && c <= 'f')
    return 10 + (c - 'a');
  if (c >= 'A' && c <= 'F')
    return 10 + (c - 'A');
  return -1;
}

std::optional<fs::path> file_uri_to_path(std::string_view uri) {
  static constexpr std::string_view kScheme = "file://";
  if (!uri.starts_with(kScheme))
    return std::nullopt;
  std::string_view rest = uri.substr(kScheme.size());
  if (rest.starts_with("localhost/")) {
    rest.remove_prefix(9);
  } else if (!rest.starts_with('/')) {
    return std::nullopt;
  }
  std::string decoded;
  decoded.reserve(rest.size());
  for (std::size_t i = 0; i < rest.size(); ++i) {
    if (rest[i] == '%') {
      if (i + 2 >= rest.size())
        return std::nullopt;
      const int hi = hex_digit(rest[i + 1]);
      const int lo = hex_digit(rest[i + 2]);
      if (hi < 0 || lo < 0)
        return std::nullopt;
      const unsigned char byte = static_cast<unsigned char>((hi << 4) | lo);
      if (byte == 0)
        return std::nullopt;
      decoded.push_back(static_cast<char>(byte));
      i += 2;
    } else {
      if (rest[i] == '\0')
        return std::nullopt;
      decoded.push_back(rest[i]);
    }
  }
  if (decoded.empty() || decoded.front() != '/')
    return std::nullopt;
  return fs::path(decoded);
}

bool is_within_root(const fs::path &candidate, const fs::path &canon_root) {
  const fs::path rel = candidate.lexically_relative(canon_root);
  if (rel.empty() || rel.is_absolute())
    return false;
  const auto first = rel.begin();
  return first != rel.end() && *first != "..";
}

std::string uri_to_workspace_rel(std::string_view uri,
                                 const fs::path &canon_root) {
  const auto raw = file_uri_to_path(uri);
  if (!raw)
    return "external";
  std::error_code ec;
  const fs::path canon = fs::weakly_canonical(*raw, ec);
  if (ec || !is_within_root(canon, canon_root))
    return "external";
  return canon.lexically_relative(canon_root).generic_string();
}

// Splits text into lines without trailing '\n' or '\r'.
std::vector<std::string_view> split_lines(std::string_view text) {
  std::vector<std::string_view> lines;
  std::size_t start = 0;
  for (std::size_t i = 0; i < text.size(); ++i) {
    if (text[i] == '\n') {
      const std::size_t len =
          (i > start && text[i - 1] == '\r') ? (i - start - 1) : (i - start);
      lines.push_back(text.substr(start, len));
      start = i + 1;
    }
  }
  std::size_t len = text.size() - start;
  if (len > 0 && text.back() == '\r')
    --len;
  lines.push_back(text.substr(start, len));
  return lines;
}

std::string_view line_at_0based(const std::vector<std::string_view> &lines,
                                std::size_t line0) noexcept {
  return line0 < lines.size() ? lines[line0] : std::string_view{};
}

// Clip text at a UTF-8 code-point boundary so truncation never splits a
// multibyte sequence.
std::string clip_utf8(std::string_view s, std::size_t limit, bool &truncated) {
  if (s.size() <= limit)
    return std::string(s);
  truncated = true;
  std::size_t end = limit;
  while (end > 0 && (static_cast<unsigned char>(s[end]) & 0xC0u) == 0x80u)
    --end;
  return std::string(s.substr(0, end));
}

struct WorkspaceFile {
  fs::path canon_root;
  fs::path canon_path;
  std::string rel_path;
  std::string leaf;
  std::string text;
};

// Reads a workspace-contained file safely via openat(..., O_NOFOLLOW) before
// any LSP server is looked up or spawned.
WorkspaceFile read_contained_file(const fs::path &workspace_root,
                                  const std::string &rel_input) {
  if (rel_input.empty() || contains_nul(rel_input))
    throw std::runtime_error("LSP path must be a non-empty relative path");
  const fs::path rel(rel_input);
  if (rel.is_absolute())
    throw std::runtime_error("LSP path must be relative to workspace");
  if (protected_path(rel))
    throw std::runtime_error("LSP path is protected or invalid");

  std::vector<std::string> parts;
  for (const auto &part : rel) {
    const std::string s = part.string();
    if (s.empty() || s == "." || s == ".." || contains_nul(s) ||
        protected_component(s))
      throw std::runtime_error("LSP path is protected or invalid");
    parts.push_back(s);
  }
  if (parts.empty())
    throw std::runtime_error("LSP path is empty");

  std::error_code ec;
  const fs::path canon_root = fs::canonical(workspace_root, ec);
  if (ec)
    throw std::runtime_error("LSP cannot resolve workspace root: " +
                             ec.message());

  UniqueFd cur(::open(canon_root.c_str(),
                      O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
  if (!cur)
    throw std::runtime_error("LSP cannot open workspace root");

  for (std::size_t i = 0; i + 1 < parts.size(); ++i) {
    const int next_fd =
        ::openat(cur.get(), parts[i].c_str(),
                 O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (next_fd < 0) {
      if (errno == ELOOP)
        throw std::runtime_error("LSP refuses symlink path component");
      throw std::runtime_error("LSP cannot open workspace directory: " +
                               std::string(std::strerror(errno)));
    }
    cur.reset(next_fd);
  }

  const std::string &leaf = parts.back();
  const int file_fd =
      ::openat(cur.get(), leaf.c_str(),
               O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
  if (file_fd < 0) {
    if (errno == ELOOP)
      throw std::runtime_error("LSP refuses symlink target file");
    throw std::runtime_error("LSP cannot open workspace file: " +
                             std::string(std::strerror(errno)));
  }
  UniqueFd fd(file_fd);

  struct stat st{};
  if (::fstat(fd.get(), &st) != 0)
    throw std::runtime_error("LSP cannot stat workspace file");
  if (!S_ISREG(st.st_mode))
    throw std::runtime_error("LSP target must be a regular file");
  if (st.st_nlink != 1)
    throw std::runtime_error("LSP refuses hardlinked workspace file");
  if (st.st_size < 0 ||
      static_cast<std::uint64_t>(st.st_size) > kMaxFileBytes)
    throw std::runtime_error("LSP file exceeds 2 MiB limit");

  std::string text;
  if (st.st_size > 0)
    text.reserve(static_cast<std::size_t>(st.st_size));
  char buf[16384];
  for (;;) {
    const ssize_t n = ::read(fd.get(), buf, sizeof(buf));
    if (n < 0) {
      if (errno == EINTR)
        continue;
      throw std::runtime_error("LSP cannot read workspace file: " +
                               std::string(std::strerror(errno)));
    }
    if (n == 0)
      break;
    if (text.size() + static_cast<std::size_t>(n) > kMaxFileBytes)
      throw std::runtime_error("LSP file exceeds 2 MiB limit");
    text.append(buf, static_cast<std::size_t>(n));
  }

  if (!valid_utf8(text))
    throw std::runtime_error("LSP file is not valid UTF-8");

  std::string norm_rel;
  for (std::size_t i = 0; i < parts.size(); ++i) {
    if (i > 0)
      norm_rel.push_back('/');
    norm_rel.append(parts[i]);
  }
  const fs::path canon_path = fs::canonical(canon_root / norm_rel, ec);
  if (ec || !is_within_root(canon_path, canon_root))
    throw std::runtime_error("LSP resolved path escapes workspace root");

  return WorkspaceFile{canon_root, canon_path, norm_rel, leaf, std::move(text)};
}

// Finds the longest registered normalized extension matching leaf (e.g. .d.ts
// before .ts). Returns empty string if no server matches.
std::string match_extension(const LspRegistry &reg, const std::string &leaf) {
  const std::string lower_leaf = ascii_lower(leaf);
  std::string best;
  for (const auto &[ext, server_id] : reg.ext_to_server) {
    (void)server_id;
    if (lower_leaf.size() >= ext.size() &&
        lower_leaf.ends_with(ext) &&
        ext.size() > best.size()) {
      best = ext;
    }
  }
  return best;
}

bool set_nonblock(int fd) noexcept {
  const int flags = ::fcntl(fd, F_GETFL, 0);
  if (flags < 0)
    return false;
  return ::fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0;
}

std::optional<std::size_t> parse_content_length(std::string_view header) {
  std::optional<std::size_t> result;
  std::size_t pos = 0;
  while (pos < header.size()) {
    std::size_t line_end = header.find("\r\n", pos);
    if (line_end == std::string_view::npos)
      line_end = header.size();
    const std::string_view line = header.substr(pos, line_end - pos);
    pos = line_end + 2;
    if (line.empty())
      continue;
    const std::size_t colon = line.find(':');
    if (colon == std::string_view::npos)
      throw LspError(FailureKind::Transport,
                     "LSP_PROTOCOL_ERROR: malformed header line");
    const std::string name = ascii_lower(line.substr(0, colon));
    if (name != "content-length")
      continue;
    std::string_view val = line.substr(colon + 1);
    while (!val.empty() && (val.front() == ' ' || val.front() == '\t'))
      val.remove_prefix(1);
    while (!val.empty() && (val.back() == ' ' || val.back() == '\t'))
      val.remove_suffix(1);
    if (val.empty())
      throw LspError(FailureKind::Transport,
                     "LSP_PROTOCOL_ERROR: empty Content-Length");
    std::uint64_t parsed = 0;
    for (char c : val) {
      if (c < '0' || c > '9')
        throw LspError(FailureKind::Transport,
                       "LSP_PROTOCOL_ERROR: invalid Content-Length");
      const auto d = static_cast<std::uint64_t>(c - '0');
      if (parsed > (std::numeric_limits<std::uint64_t>::max() - d) / 10)
        throw LspError(FailureKind::Transport,
                       "LSP_PROTOCOL_ERROR: Content-Length overflow");
      parsed = parsed * 10 + d;
    }
    if (result && *result != static_cast<std::size_t>(parsed))
      throw LspError(FailureKind::Transport,
                     "LSP_PROTOCOL_ERROR: conflicting Content-Length headers");
    result = static_cast<std::size_t>(parsed);
  }
  return result;
}

bool id_matches(const Json &id, std::int64_t expected) noexcept {
  if (!id.is_number_integer())
    return false;
  if (id.is_number_unsigned()) {
    const auto u = id.get<std::uint64_t>();
    return expected >= 0 && u == static_cast<std::uint64_t>(expected);
  }
  return id.get<std::int64_t>() == expected;
}

std::string extract_hover_text(const Json &contents) {
  if (contents.is_string())
    return contents.get<std::string>();
  if (contents.is_object()) {
    if (contents.contains("value") && contents["value"].is_string()) {
      const std::string val = contents["value"].get<std::string>();
      if (contents.contains("language") && contents["language"].is_string() &&
          !contents["language"].get<std::string>().empty()) {
        return "```" + contents["language"].get<std::string>() + "\n" + val +
               "\n```";
      }
      return val;
    }
    return {};
  }
  if (contents.is_array()) {
    std::string out;
    for (const auto &item : contents) {
      std::string piece = extract_hover_text(item);
      if (piece.empty())
        continue;
      if (!out.empty())
        out.append("\n\n");
      out.append(piece);
    }
    return out;
  }
  return {};
}

struct FileLineCache {
  fs::path canon_root;
  std::string primary_rel;
  std::vector<std::string_view> primary_lines;
  std::map<std::string, std::string> extra_texts;
  std::map<std::string, std::vector<std::string_view>> extra_lines;

  const std::vector<std::string_view> *lines_for(const std::string &rel) {
    if (rel == "external")
      return nullptr;
    if (rel == primary_rel)
      return &primary_lines;
    auto it = extra_lines.find(rel);
    if (it != extra_lines.end())
      return &it->second;
    try {
      WorkspaceFile wf = read_contained_file(canon_root, rel);
      auto [tit, ok] = extra_texts.emplace(rel, std::move(wf.text));
      (void)ok;
      auto [lit, ok2] = extra_lines.emplace(rel, split_lines(tit->second));
      (void)ok2;
      return &lit->second;
    } catch (...) {
      return nullptr;
    }
  }

  std::size_t to_col_1based(const std::string &rel, std::size_t line0,
                            std::size_t char16) {
    const auto *lines = lines_for(rel);
    if (!lines)
      return char16 + 1;
    return utf16_col_to_utf8(line_at_0based(*lines, line0), char16);
  }
};

Json format_range_fields(const Json &range, const std::string &rel,
                         FileLineCache &cache) {
  Json out = Json::object();
  if (!range.is_object() || !range.contains("start") ||
      !range["start"].is_object())
    return out;
  const Json &start = range["start"];
  auto get_i64 = [](const Json &obj, const char *key,
                    std::int64_t fallback) -> std::int64_t {
    if (!obj.contains(key))
      return fallback;
    const auto &v = obj[key];
    constexpr auto kMaxI64 = std::numeric_limits<std::int64_t>::max();
    if (v.is_number_unsigned()) {
      const auto u = v.get<std::uint64_t>();
      return u <= static_cast<std::uint64_t>(kMaxI64)
                 ? static_cast<std::int64_t>(u)
                 : -1;
    }
    if (v.is_number_integer())
      return v.get<std::int64_t>();
    return -1;
  };
  constexpr auto kMaxI64 = std::numeric_limits<std::int64_t>::max();
  const std::int64_t sl = get_i64(start, "line", 0);
  const std::int64_t sc = get_i64(start, "character", 0);
  if (sl >= 0 && sl < kMaxI64 && sc >= 0) {
    out["line"] = sl + 1;
    out["column"] = cache.to_col_1based(rel, static_cast<std::size_t>(sl),
                                        static_cast<std::size_t>(sc));
  }
  if (range.contains("end") && range["end"].is_object()) {
    const Json &end = range["end"];
    const std::int64_t el = get_i64(end, "line", 0);
    const std::int64_t ec = get_i64(end, "character", 0);
    if (el >= 0 && el < kMaxI64 && ec >= 0) {
      out["end_line"] = el + 1;
      out["end_column"] = cache.to_col_1based(rel, static_cast<std::size_t>(el),
                                              static_cast<std::size_t>(ec));
    }
  }
  return out;
}

Json format_location(const Json &item, const fs::path &canon_root,
                     FileLineCache &cache) {
  std::string uri;
  Json range;
  if (item.contains("targetUri") && item["targetUri"].is_string()) {
    uri = item["targetUri"].get<std::string>();
    if (item.contains("targetSelectionRange") &&
        item["targetSelectionRange"].is_object())
      range = item["targetSelectionRange"];
    else if (item.contains("targetRange") && item["targetRange"].is_object())
      range = item["targetRange"];
  } else if (item.contains("uri") && item["uri"].is_string()) {
    uri = item["uri"].get<std::string>();
    if (item.contains("range") && item["range"].is_object())
      range = item["range"];
  } else {
    return nullptr;
  }
  const std::string rel = uri_to_workspace_rel(uri, canon_root);
  Json out = format_range_fields(range, rel, cache);
  out["path"] = redact(rel);
  return out;
}

Json format_symbol_list(const Json &items, const std::string &primary_rel,
                        const fs::path &canon_root, FileLineCache &cache,
                        std::size_t &count, bool &truncated, int depth) {
  Json out = Json::array();
  if (!items.is_array() || depth > kMaxSymbolDepth) {
    if (depth > kMaxSymbolDepth)
      truncated = true;
    return out;
  }
  for (const auto &sym : items) {
    if (!sym.is_object())
      continue;
    if (count >= kMaxSymbols) {
      truncated = true;
      break;
    }
    ++count;
    Json entry = Json::object();
    if (sym.contains("name") && sym["name"].is_string())
      entry["name"] = safe(redact(sym["name"].get<std::string>()));
    if (sym.contains("kind") && sym["kind"].is_number_integer())
      entry["kind"] = sym["kind"];
    if (sym.contains("detail") && sym["detail"].is_string())
      entry["detail"] = safe(redact(sym["detail"].get<std::string>()));
    if (sym.contains("location") && sym["location"].is_object()) {
      Json loc = format_location(sym["location"], canon_root, cache);
      if (loc.is_object())
        entry.update(loc);
    } else {
      const Json &range =
          (sym.contains("selectionRange") && sym["selectionRange"].is_object())
              ? sym["selectionRange"]
              : (sym.contains("range") && sym["range"].is_object()
                     ? sym["range"]
                     : Json());
      if (range.is_object())
        entry.update(format_range_fields(range, primary_rel, cache));
    }
    if (sym.contains("children") && sym["children"].is_array()) {
      Json children = format_symbol_list(sym["children"], primary_rel,
                                         canon_root, cache, count, truncated,
                                         depth + 1);
      if (!children.empty())
        entry["children"] = std::move(children);
    }
    out.push_back(std::move(entry));
  }
  return out;
}

} // namespace

std::size_t utf8_col_to_utf16(std::string_view line_utf8,
                              std::size_t col_1based) noexcept {
  if (col_1based <= 1)
    return 0;
  const std::size_t target_cp = col_1based - 1;
  std::size_t pos = 0;
  std::size_t cp_seen = 0;
  std::size_t utf16 = 0;
  while (pos < line_utf8.size() && cp_seen < target_cp) {
    utf16 += step_utf8_codepoint(line_utf8, pos);
    ++cp_seen;
  }
  return utf16;
}

std::size_t utf16_col_to_utf8(std::string_view line_utf8,
                              std::size_t utf16_col_0based) noexcept {
  std::size_t pos = 0;
  std::size_t utf16_seen = 0;
  std::size_t cp_seen = 0;
  while (pos < line_utf8.size() && utf16_seen < utf16_col_0based) {
    const std::size_t units = step_utf8_codepoint(line_utf8, pos);
    if (utf16_seen + units > utf16_col_0based)
      break;
    utf16_seen += units;
    ++cp_seen;
  }
  return cp_seen + 1;
}

LspRegistry parse_lsp_config(const Json &config) {
  LspRegistry reg;
  if (config.is_null())
    return reg;
  if (!config.is_object())
    throw std::invalid_argument("LSP config must be an object");
  if (!config.contains("lsp") || config["lsp"].is_null())
    return reg;
  const Json &lsp = config["lsp"];
  if (!lsp.is_object())
    throw std::invalid_argument("config.lsp must be an object");
  if (!lsp.contains("servers") || lsp["servers"].is_null())
    return reg;
  const Json &servers = lsp["servers"];
  if (!servers.is_object())
    throw std::invalid_argument("config.lsp.servers must be an object");

  // Build completely into local registry before returning for atomic update.
  for (auto it = servers.begin(); it != servers.end(); ++it) {
    const std::string &id = it.key();
    if (id.empty() || contains_nul(id) || has_control_char(id))
      throw std::invalid_argument("LSP server id is empty or invalid");
    if (!it.value().is_object())
      throw std::invalid_argument("LSP server '" + id + "' must be an object");
    const Json &entry = it.value();

    LspServerConfig cfg;
    cfg.id = id;

    if (!entry.contains("command") || !entry["command"].is_string())
      throw std::invalid_argument("LSP server '" + id +
                                  "' requires string command");
    cfg.command = entry["command"].get<std::string>();
    if (cfg.command.empty() || contains_nul(cfg.command))
      throw std::invalid_argument("LSP server '" + id +
                                  "' command is empty or contains NUL");

    if (entry.contains("args") && !entry["args"].is_null()) {
      if (!entry["args"].is_array())
        throw std::invalid_argument("LSP server '" + id +
                                    "' args must be an array");
      for (const auto &arg : entry["args"]) {
        if (!arg.is_string())
          throw std::invalid_argument("LSP server '" + id +
                                      "' args entries must be strings");
        std::string s = arg.get<std::string>();
        if (contains_nul(s))
          throw std::invalid_argument("LSP server '" + id +
                                      "' arg contains NUL");
        cfg.args.push_back(std::move(s));
      }
    }

    if (entry.contains("env") && !entry["env"].is_null()) {
      if (!entry["env"].is_object())
        throw std::invalid_argument("LSP server '" + id +
                                    "' env must be an object");
      for (auto eit = entry["env"].begin(); eit != entry["env"].end(); ++eit) {
        const std::string &k = eit.key();
        if (k.empty() || contains_nul(k) || k.find('=') != std::string::npos)
          throw std::invalid_argument("LSP server '" + id +
                                      "' has invalid env key");
        if (!eit.value().is_string())
          throw std::invalid_argument("LSP server '" + id +
                                      "' env values must be strings");
        std::string v = eit.value().get<std::string>();
        if (contains_nul(v))
          throw std::invalid_argument("LSP server '" + id +
                                      "' env value contains NUL");
        cfg.env[k] = std::move(v);
      }
    }

    if (!entry.contains("extensions") || !entry["extensions"].is_object())
      throw std::invalid_argument("LSP server '" + id +
                                  "' requires extensions object");
    for (auto xit = entry["extensions"].begin();
         xit != entry["extensions"].end(); ++xit) {
      const std::string norm_ext = normalize_extension(xit.key());
      if (!xit.value().is_string())
        throw std::invalid_argument("LSP server '" + id +
                                    "' languageId must be a string");
      std::string lang = xit.value().get<std::string>();
      if (lang.empty() || contains_nul(lang) || has_control_char(lang))
        throw std::invalid_argument("LSP server '" + id +
                                    "' languageId is empty or invalid");
      if (cfg.extension_to_language.contains(norm_ext))
        throw std::invalid_argument("LSP server '" + id +
                                    "' defines duplicate extension " +
                                    norm_ext);
      if (reg.ext_to_server.contains(norm_ext))
        throw std::invalid_argument("LSP extension conflict for " + norm_ext +
                                    " between '" + reg.ext_to_server[norm_ext] +
                                    "' and '" + id + "'");
      cfg.extension_to_language.emplace(norm_ext, std::move(lang));
    }

    cfg.request_timeout_ms =
        parse_int_range(entry, "request_timeout_ms", 15000, 1000, 60000);
    cfg.shutdown_timeout_ms =
        parse_int_range(entry, "shutdown_timeout_ms", 3000, 200, 15000);
    cfg.max_message_bytes = parse_size_range(
        entry, "max_message_bytes", 16u * 1024u * 1024u, 65536u, 67108864u);

    for (const auto &[ext, lang] : cfg.extension_to_language) {
      (void)lang;
      reg.ext_to_server.emplace(ext, id);
    }
    reg.servers.emplace(id, std::move(cfg));
  }

  return reg;
}

namespace {
std::mutex g_pool_sync_mutex;
std::unordered_map<const LspPool *, std::shared_ptr<std::shared_mutex>>
    g_pool_sync;

std::shared_ptr<std::shared_mutex> get_pool_lifecycle_mutex(const LspPool *p) {
  std::lock_guard<std::mutex> g(g_pool_sync_mutex);
  auto &m = g_pool_sync[p];
  if (!m)
    m = std::make_shared<std::shared_mutex>();
  return m;
}

void erase_pool_lifecycle_mutex(const LspPool *p) noexcept {
  std::lock_guard<std::mutex> g(g_pool_sync_mutex);
  g_pool_sync.erase(p);
}

} // namespace

struct LspPool::Instance {
  std::mutex op_mutex;
  LspServerConfig config;
  fs::path canon_root;
  std::atomic<pid_t> pid{-1};
  std::atomic<bool> has_io{false};
  std::atomic<bool> ever_started{false};
  UniqueFd in_fd;
  UniqueFd out_fd;
  UniqueFd err_fd;
  std::string read_buf;
  mutable std::mutex stderr_mutex;
  std::string stderr_tail;
  std::int64_t next_id = 0;
  std::atomic<bool> initialized{false};
  std::atomic<std::uint64_t> queries{0};
  std::atomic<std::uint64_t> restarts{0};

  Instance(LspServerConfig cfg, fs::path root)
      : config(std::move(cfg)), canon_root(std::move(root)) {}
  ~Instance() noexcept { shutdown(true); }

  Instance(const Instance &) = delete;
  Instance &operator=(const Instance &) = delete;

  [[nodiscard]] bool alive() const noexcept {
    return pid.load(std::memory_order_relaxed) > 0 &&
           has_io.load(std::memory_order_relaxed);
  }

  void prepare_start(LspServerConfig cfg, fs::path root) {
    config = std::move(cfg);
    canon_root = std::move(root);
    read_buf.clear();
    next_id = 0;
    std::lock_guard<std::mutex> lock(stderr_mutex);
    stderr_tail.clear();
  }

  void reap_if_exited() noexcept {
    const pid_t cur = pid.load(std::memory_order_relaxed);
    if (cur <= 0)
      return;
    int status = 0;
    if (::waitpid(cur, &status, WNOHANG) == cur) {
      has_io.store(false, std::memory_order_relaxed);
      in_fd.reset();
      out_fd.reset();
      pid.store(-1, std::memory_order_relaxed);
      initialized.store(false, std::memory_order_relaxed);
      drain_stderr();
      err_fd.reset();
    }
  }

  std::string stderr_tail_copy() const {
    std::lock_guard<std::mutex> lock(stderr_mutex);
    return stderr_tail;
  }

  void drain_stderr() noexcept {
    if (!err_fd)
      return;
    char buf[4096];
    std::size_t total = 0;
    while (total < 65536) {
      const ssize_t n = ::read(err_fd.get(), buf, sizeof(buf));
      if (n < 0) {
        if (errno == EINTR)
          continue;
        if (errno != EAGAIN && errno != EWOULDBLOCK)
          err_fd.reset();
        break;
      }
      if (n == 0) {
        err_fd.reset();
        break;
      }
      {
        std::lock_guard<std::mutex> lock(stderr_mutex);
        stderr_tail.append(buf, static_cast<std::size_t>(n));
        if (stderr_tail.size() > kMaxStderrTail)
          stderr_tail.erase(0, stderr_tail.size() - kMaxStderrTail);
      }
      total += static_cast<std::size_t>(n);
    }
  }

  std::string format_stderr_suffix() noexcept {
    drain_stderr();
    try {
      std::string tail = stderr_tail_copy();
      if (tail.empty())
        return {};
      std::string clean = safe(redact(trim(tail)));
      if (clean.empty())
        return {};
      return " (stderr: " + clean + ")";
    } catch (...) {
      return {};
    }
  }

  void start() {
    std::vector<std::string> argv_str;
    argv_str.reserve(1 + config.args.size());
    argv_str.push_back(config.command);
    for (const auto &a : config.args)
      argv_str.push_back(a);
    std::vector<char *> argv;
    argv.reserve(argv_str.size() + 1);
    for (auto &s : argv_str)
      argv.push_back(s.data());
    argv.push_back(nullptr);

    // Language servers can run workspace code such as build scripts, macros and
    // plugins. Withhold inherited credentials; configured env is explicit.
    std::map<std::string, std::string> env_map;
    for (const auto &entry : scrubbed_hook_env({})) {
      const auto eq = entry.find('=');
      env_map.emplace(entry.substr(0, eq), entry.substr(eq + 1));
    }
    for (const auto &[k, v] : config.env)
      env_map[k] = v;

    std::vector<std::string> env_str;
    env_str.reserve(env_map.size());
    for (const auto &[k, v] : env_map)
      env_str.push_back(k + "=" + v);
    std::vector<char *> envp;
    envp.reserve(env_str.size() + 1);
    for (auto &s : env_str)
      envp.push_back(s.data());
    envp.push_back(nullptr);

    PipePair in_pipe = PipePair::create(O_CLOEXEC);
    PipePair out_pipe = PipePair::create(O_CLOEXEC);
    PipePair err_pipe = PipePair::create(O_CLOEXEC);

    ensure_fd_above_stdio(in_pipe.read_fd);
    ensure_fd_above_stdio(out_pipe.write_fd);
    ensure_fd_above_stdio(err_pipe.write_fd);

    SpawnActionsGuard actions;
    if (::posix_spawn_file_actions_addchdir_np(&actions.actions,
                                               canon_root.c_str()) != 0)
      throw std::runtime_error("LSP spawn chdir setup failed for '" +
                               config.id + "'");
    ::posix_spawn_file_actions_adddup2(&actions.actions, in_pipe.read_fd.get(),
                                       STDIN_FILENO);
    ::posix_spawn_file_actions_adddup2(&actions.actions,
                                       out_pipe.write_fd.get(), STDOUT_FILENO);
    ::posix_spawn_file_actions_adddup2(&actions.actions,
                                       err_pipe.write_fd.get(), STDERR_FILENO);
    ::posix_spawn_file_actions_addclosefrom_np(&actions.actions, 3);

    SpawnAttrGuard attr;
    ::posix_spawnattr_setflags(&attr.attr, POSIX_SPAWN_SETPGROUP);
    ::posix_spawnattr_setpgroup(&attr.attr, 0);

    pid_t child = -1;
    const int rc =
        ::posix_spawnp(&child, config.command.c_str(), &actions.actions,
                       &attr.attr, argv.data(), envp.data());
    if (rc != 0)
      throw std::runtime_error("LSP spawn failed for '" + config.id +
                               "': " + std::strerror(rc));

    in_pipe.close_read();
    out_pipe.close_write();
    err_pipe.close_write();

    if (!set_nonblock(in_pipe.write_fd.get()) ||
        !set_nonblock(out_pipe.read_fd.get()) ||
        !set_nonblock(err_pipe.read_fd.get())) {
      pid.store(child, std::memory_order_relaxed);
      in_fd = std::move(in_pipe.write_fd);
      out_fd = std::move(out_pipe.read_fd);
      err_fd = std::move(err_pipe.read_fd);
      has_io.store(true, std::memory_order_relaxed);
      shutdown(false);
      throw std::runtime_error("LSP failed to set non-blocking pipes for '" +
                               config.id + "'");
    }

    pid.store(child, std::memory_order_relaxed);
    ever_started.store(true, std::memory_order_relaxed);
    in_fd = std::move(in_pipe.write_fd);
    out_fd = std::move(out_pipe.read_fd);
    err_fd = std::move(err_pipe.read_fd);
    has_io.store(true, std::memory_order_relaxed);
    read_buf.clear();
    {
      std::lock_guard<std::mutex> lock(stderr_mutex);
      stderr_tail.clear();
    }
    initialized.store(false, std::memory_order_relaxed);
  }

  void check_deadline(Clock::time_point deadline) {
    if (transport_cancelled())
      throw LspError(FailureKind::Cancelled, "LSP request interrupted");
    if (Clock::now() >= deadline)
      throw LspError(FailureKind::Timeout,
                     "LSP request timed out for '" + config.id + "'" +
                         format_stderr_suffix());
  }

  int poll_timeout_ms(Clock::time_point deadline) {
    check_deadline(deadline);
    const auto rem =
        std::chrono::ceil<std::chrono::milliseconds>(deadline - Clock::now())
            .count();
    if (rem <= 0)
      throw LspError(FailureKind::Timeout,
                     "LSP request timed out for '" + config.id + "'" +
                         format_stderr_suffix());
    return static_cast<int>(std::min<long long>(rem, kPollSliceMs));
  }

  std::size_t max_read_buf_bytes() const noexcept {
    return config.max_message_bytes + kMaxHeaderBytes + 65536u;
  }

  // Reads any currently available stdout bytes into read_buf (bounded to avoid
  // unbounded buffering while writing a large request frame).
  bool try_read_stdout(bool allow_eof_throw) {
    if (!out_fd)
      return false;
    const std::size_t max_buf = max_read_buf_bytes();
    if (read_buf.size() >= max_buf)
      return false;
    char buf[16384];
    for (;;) {
      const ssize_t n = ::read(out_fd.get(), buf, sizeof(buf));
      if (n > 0) {
        read_buf.append(buf, static_cast<std::size_t>(n));
        if (read_buf.size() >= max_buf)
          return true;
        continue;
      }
      if (n == 0) {
        if (allow_eof_throw)
          throw LspError(FailureKind::Transport,
                         "LSP_SERVER_EXITED: server '" + config.id +
                             "' closed stdout" + format_stderr_suffix());
        has_io.store(false, std::memory_order_relaxed);
        out_fd.reset();
        return false;
      }
      if (errno == EINTR)
        continue;
      if (errno == EAGAIN || errno == EWOULDBLOCK)
        return false;
      if (allow_eof_throw)
        throw LspError(FailureKind::Transport,
                       "LSP_PIPE_BROKEN: read failed for '" + config.id +
                           "': " + std::strerror(errno) +
                           format_stderr_suffix());
      has_io.store(false, std::memory_order_relaxed);
      out_fd.reset();
      return false;
    }
  }

  void write_frame(const Json &msg, Clock::time_point deadline) {
    if (!in_fd)
      throw LspError(FailureKind::Transport,
                     "LSP_PIPE_BROKEN: stdin closed for '" + config.id + "'");
    const std::string body = msg.dump();
    if (body.size() > config.max_message_bytes)
      throw LspError(FailureKind::Transport,
                     "LSP_PROTOCOL_ERROR: outgoing message exceeds limit");
    std::string frame;
    frame.reserve(body.size() + 48);
    frame.append("Content-Length: ");
    frame.append(std::to_string(body.size()));
    frame.append("\r\n\r\n");
    frame.append(body);

    SigpipeBlockGuard sigpipe_guard;
    std::size_t off = 0;
    while (off < frame.size()) {
      drain_stderr();
      check_deadline(deadline);
      const ssize_t n =
          ::write(in_fd.get(), frame.data() + off, frame.size() - off);
      if (n > 0) {
        off += static_cast<std::size_t>(n);
        continue;
      }
      if (n < 0 && errno == EINTR)
        continue;
      if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK) {
        throw LspError(FailureKind::Transport,
                       "LSP_PIPE_BROKEN: write failed for '" + config.id +
                           "': " + std::strerror(errno) +
                           format_stderr_suffix());
      }
      const int ms = poll_timeout_ms(deadline);
      const std::size_t max_buf = max_read_buf_bytes();
      pollfd pfds[3]{
          {in_fd.get(), POLLOUT, 0},
          {(out_fd && read_buf.size() < max_buf) ? out_fd.get() : -1, POLLIN,
           0},
          {err_fd ? err_fd.get() : -1, POLLIN, 0},
      };
      const int pr = ::poll(pfds, 3, ms);
      if (pr < 0 && errno != EINTR)
        throw LspError(FailureKind::Transport,
                       "LSP_PIPE_BROKEN: poll failed during write: " +
                           std::string(std::strerror(errno)));
      if (pr > 0) {
        if (pfds[2].revents & (POLLIN | POLLHUP | POLLERR))
          drain_stderr();
        // Drain stdout while waiting for write readiness to avoid mutual
        // pipe-buffer deadlock on large messages.
        if (pfds[1].revents & (POLLIN | POLLHUP | POLLERR))
          try_read_stdout(false);
        if (pfds[0].revents & (POLLHUP | POLLERR | POLLNVAL))
          throw LspError(FailureKind::Transport,
                         "LSP_PIPE_BROKEN: stdin pipe closed for '" +
                             config.id + "'" + format_stderr_suffix());
      }
    }
  }

  std::optional<Json> try_parse_frame() {
    const std::size_t hdr_end = read_buf.find("\r\n\r\n");
    if (hdr_end == std::string::npos) {
      if (read_buf.size() >= kMaxHeaderBytes)
        throw LspError(FailureKind::Transport,
                       "LSP_PROTOCOL_ERROR: header exceeds 64 KiB limit");
      return std::nullopt;
    }
    if (hdr_end > kMaxHeaderBytes)
      throw LspError(FailureKind::Transport,
                     "LSP_PROTOCOL_ERROR: header exceeds 64 KiB limit");

    const std::optional<std::size_t> content_length =
        parse_content_length(std::string_view(read_buf).substr(0, hdr_end));
    if (!content_length)
      throw LspError(FailureKind::Transport,
                     "LSP_PROTOCOL_ERROR: missing Content-Length header");
    if (*content_length > config.max_message_bytes)
      throw LspError(FailureKind::Transport,
                     "LSP_PROTOCOL_ERROR: message exceeds max_message_bytes");

    const std::size_t body_off = hdr_end + 4;
    if (read_buf.size() < body_off + *content_length)
      return std::nullopt;

    const std::string_view body(read_buf.data() + body_off, *content_length);
    Json parsed = Json::parse(body.begin(), body.end(), nullptr, false);
    read_buf.erase(0, body_off + *content_length);
    if (parsed.is_discarded() || !parsed.is_object())
      throw LspError(FailureKind::Transport,
                     "LSP_PROTOCOL_ERROR: invalid JSON-RPC payload");
    return parsed;
  }

  Json read_message(Clock::time_point deadline) {
    for (;;) {
      drain_stderr();
      if (auto frame = try_parse_frame())
        return std::move(*frame);
      if (!out_fd)
        throw LspError(FailureKind::Transport,
                       "LSP_SERVER_EXITED: server '" + config.id +
                           "' closed stdout" + format_stderr_suffix());
      const int ms = poll_timeout_ms(deadline);
      pollfd pfds[2]{
          {out_fd.get(), POLLIN, 0},
          {err_fd ? err_fd.get() : -1, POLLIN, 0},
      };
      const int pr = ::poll(pfds, 2, ms);
      if (pr < 0 && errno != EINTR)
        throw LspError(FailureKind::Transport,
                       "LSP_PIPE_BROKEN: poll failed during read: " +
                           std::string(std::strerror(errno)));
      if (pr > 0) {
        if (pfds[1].revents & (POLLIN | POLLHUP | POLLERR))
          drain_stderr();
        // Always attempt read before treating POLLHUP as EOF so trailing bytes
        // are not dropped.
        if (pfds[0].revents & (POLLIN | POLLHUP))
          try_read_stdout(true);
        else if (pfds[0].revents & (POLLERR | POLLNVAL))
          throw LspError(FailureKind::Transport,
                         "LSP_PIPE_BROKEN: stdout error for '" + config.id +
                             "'" + format_stderr_suffix());
      }
    }
  }

  void notify(const std::string &method, const Json &params,
              Clock::time_point deadline) {
    Json msg{{"jsonrpc", "2.0"}, {"method", method}, {"params", params}};
    write_frame(msg, deadline);
  }

  void try_send_cancel(std::int64_t req_id) noexcept {
    try {
      if (!in_fd)
        return;
      const auto dl =
          Clock::now() + std::chrono::milliseconds(kCancelWriteTimeoutMs);
      Json msg{{"jsonrpc", "2.0"},
               {"method", "$/cancelRequest"},
               {"params", {{"id", req_id}}}};
      // Write without throwing on global interrupted flag for best-effort
      // cancellation notification.
      const std::string body = msg.dump();
      std::string frame = "Content-Length: " + std::to_string(body.size()) +
                          "\r\n\r\n" + body;
      SigpipeBlockGuard sigpipe_guard;
      std::size_t off = 0;
      while (off < frame.size() && Clock::now() < dl) {
        const ssize_t n =
            ::write(in_fd.get(), frame.data() + off, frame.size() - off);
        if (n > 0) {
          off += static_cast<std::size_t>(n);
          continue;
        }
        if (n < 0 && errno == EINTR)
          continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
          pollfd pfd{in_fd.get(), POLLOUT, 0};
          const auto rem = std::chrono::ceil<std::chrono::milliseconds>(
                               dl - Clock::now())
                               .count();
          if (rem <= 0 || ::poll(&pfd, 1, static_cast<int>(rem)) <= 0)
            break;
          continue;
        }
        break;
      }
    } catch (...) {
    }
  }

  Json request(const std::string &method, const Json &params,
               Clock::time_point deadline, bool cancel_on_abort = true) {
    const std::int64_t req_id = ++next_id;
    Json msg{{"jsonrpc", "2.0"},
             {"id", req_id},
             {"method", method},
             {"params", params}};
    try {
      write_frame(msg, deadline);
      for (;;) {
        Json incoming = read_message(deadline);
        const bool has_method =
            incoming.contains("method") && incoming["method"].is_string();
        const bool has_id =
            incoming.contains("id") && !incoming["id"].is_null();
        if (has_method && !has_id) {
          // Silently drain server notifications while awaiting our response.
          continue;
        }
        if (has_method && has_id) {
          // Reply immediately to unsolicited server-to-client requests so
          // servers never deadlock waiting on the client.
          Json reply{{"jsonrpc", "2.0"},
                     {"id", incoming["id"]},
                     {"error",
                      {{"code", -32601}, {"message", "Method not found"}}}};
          write_frame(reply, deadline);
          continue;
        }
        if (has_id && id_matches(incoming["id"], req_id)) {
          if (incoming.contains("error") && !incoming["error"].is_null()) {
            std::string err_msg = "JSON-RPC error";
            std::int64_t code = 0;
            if (incoming["error"].is_object()) {
              if (incoming["error"].contains("code")) {
                const auto &cv = incoming["error"]["code"];
                if (cv.is_number_unsigned()) {
                  const auto u = cv.get<std::uint64_t>();
                  if (u <= static_cast<std::uint64_t>(
                               std::numeric_limits<std::int64_t>::max()))
                    code = static_cast<std::int64_t>(u);
                } else if (cv.is_number_integer()) {
                  code = cv.get<std::int64_t>();
                }
              }
              if (incoming["error"].contains("message") &&
                  incoming["error"]["message"].is_string())
                err_msg = incoming["error"]["message"].get<std::string>();
            }
            throw LspError(FailureKind::RpcError,
                           "LSP error " + std::to_string(code) + ": " +
                               safe(redact(err_msg)));
          }
          return incoming.contains("result") ? incoming["result"]
                                             : Json(nullptr);
        }
      }
    } catch (const LspError &e) {
      if (cancel_on_abort &&
          (e.kind == FailureKind::Timeout || e.kind == FailureKind::Cancelled))
        try_send_cancel(req_id);
      throw;
    }
  }

  void initialize() {
    const auto deadline =
        Clock::now() + std::chrono::milliseconds(config.request_timeout_ms);
    const std::string root_uri = path_to_file_uri(canon_root);
    const std::string folder_name =
        canon_root.filename().empty() ? std::string("workspace")
                                      : canon_root.filename().string();
    const Json params{
        {"processId", nullptr},
        {"rootUri", root_uri},
        {"workspaceFolders",
         Json::array({{{"uri", root_uri}, {"name", folder_name}}})},
        {"capabilities",
         {{"general", {{"positionEncodings", Json::array({"utf-16"})}}},
          {"textDocument",
           {{"hover",
             {{"contentFormat", Json::array({"markdown", "plaintext"})}}},
            {"definition", {{"linkSupport", true}}},
            {"references", Json::object()},
            {"implementation", {{"linkSupport", true}}},
            {"documentSymbol",
             {{"hierarchicalDocumentSymbolSupport", true}}}}}}}};

    const Json result = request("initialize", params, deadline, true);
    if (result.is_object() && result.contains("capabilities") &&
        result["capabilities"].is_object()) {
      const Json &caps = result["capabilities"];
      if (caps.contains("positionEncoding") &&
          !caps["positionEncoding"].is_null()) {
        if (!caps["positionEncoding"].is_string() ||
            caps["positionEncoding"].get<std::string>() != "utf-16") {
          const std::string enc = caps["positionEncoding"].is_string()
                                      ? caps["positionEncoding"]
                                            .get<std::string>()
                                      : caps["positionEncoding"].dump();
          throw LspError(FailureKind::UnsupportedEncoding,
                         "LSP_UNSUPPORTED_ENCODING: server '" + config.id +
                             "' negotiated '" + safe(enc) +
                             "', expected 'utf-16'");
        }
      }
    }
    notify("initialized", Json::object(), deadline);
    initialized.store(true, std::memory_order_relaxed);
  }

  void shutdown(bool graceful) noexcept {
    const pid_t cur_pid = pid.load(std::memory_order_relaxed);
    if (cur_pid > 0 && graceful &&
        initialized.load(std::memory_order_relaxed) && in_fd && out_fd) {
      try {
        const auto dl = Clock::now() +
                        std::chrono::milliseconds(config.shutdown_timeout_ms);
        (void)request("shutdown", nullptr, dl, false);
        notify("exit", nullptr, dl);
      } catch (...) {
      }
    }

    has_io.store(false, std::memory_order_relaxed);
    in_fd.reset();
    out_fd.reset();
    drain_stderr();

    if (cur_pid > 0) {
      int status = 0;
      pid_t r = ::waitpid(cur_pid, &status, WNOHANG);
      if (r == 0) {
        if (::kill(-cur_pid, SIGTERM) != 0 &&
            (errno == ESRCH || errno == EPERM))
          ::kill(cur_pid, SIGTERM);
        const auto kill_dl =
            Clock::now() + std::chrono::milliseconds(kKillPollMs);
        while (Clock::now() < kill_dl) {
          drain_stderr();
          r = ::waitpid(cur_pid, &status, WNOHANG);
          if (r != 0)
            break;
          std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        if (r == 0) {
          if (::kill(-cur_pid, SIGKILL) != 0 &&
              (errno == ESRCH || errno == EPERM))
            ::kill(cur_pid, SIGKILL);
          while (::waitpid(cur_pid, &status, 0) < 0 && errno == EINTR) {
          }
        }
      } else if (r < 0 && errno == EINTR) {
        while (::waitpid(cur_pid, &status, 0) < 0 && errno == EINTR) {
        }
      }
      pid.store(-1, std::memory_order_relaxed);
    }

    drain_stderr();
    err_fd.reset();
    read_buf.clear();
    initialized.store(false, std::memory_order_relaxed);
  }
};

LspPool::LspPool(const fs::path &workspace_root, const Json &config)
    : registry_(parse_lsp_config(config)) {
  std::error_code ec;
  const fs::path canon = fs::canonical(workspace_root, ec);
  if (!ec) {
    workspace_root_ = canon;
  } else {
    std::error_code ec2;
    const fs::path weak = fs::weakly_canonical(workspace_root, ec2);
    workspace_root_ = ec2 ? workspace_root : weak;
  }
}

LspPool::~LspPool() noexcept {
  std::shared_ptr<std::shared_mutex> lifecycle;
  {
    std::lock_guard<std::mutex> g(g_pool_sync_mutex);
    auto it = g_pool_sync.find(this);
    if (it != g_pool_sync.end())
      lifecycle = it->second;
  }
  std::unique_lock<std::shared_mutex> lc_lock;
  if (lifecycle)
    lc_lock = std::unique_lock<std::shared_mutex>(*lifecycle);
  std::map<std::string, std::unique_ptr<Instance>> doomed;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    doomed = std::move(instances_);
    instances_.clear();
  }
  for (auto &[id, inst] : doomed) {
    (void)id;
    if (inst) {
      std::lock_guard<std::mutex> op_lock(inst->op_mutex);
      inst->shutdown(true);
    }
  }
  if (lc_lock.owns_lock())
    lc_lock.unlock();
  erase_pool_lifecycle_mutex(this);
}

void LspPool::reconfigure(const Json &config) {
  LspRegistry next = parse_lsp_config(config);
  auto lifecycle = get_pool_lifecycle_mutex(this);
  std::unique_lock<std::shared_mutex> lc_lock(*lifecycle);
  std::map<std::string, std::unique_ptr<Instance>> doomed;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    doomed = std::move(instances_);
    instances_.clear();
    registry_ = std::move(next);
  }
  for (auto &[id, inst] : doomed) {
    (void)id;
    if (inst) {
      std::lock_guard<std::mutex> op_lock(inst->op_mutex);
      inst->shutdown(true);
    }
  }
}

Json LspPool::query(const std::string &op, const std::string &rel_path,
                    int line_1based, int column_1based) {
  if (op != "definition" && op != "references" && op != "implementation" &&
      op != "hover" && op != "symbols") {
    throw std::invalid_argument("Unsupported LSP operation: " + op);
  }
  if (op != "symbols" && (line_1based < 1 || column_1based < 1)) {
    throw std::invalid_argument("LSP line and column must be >= 1");
  }

  // Read-before-spawn containment check: validate path, symlinks, file type,
  // size, and UTF-8 before looking up or spawning any server process.
  WorkspaceFile wf = read_contained_file(workspace_root_, rel_path);

  auto lifecycle = get_pool_lifecycle_mutex(this);
  std::shared_lock<std::shared_mutex> lc_lock(*lifecycle);

  LspServerConfig cfg;
  std::string language_id;
  Instance *inst = nullptr;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    const std::string ext = match_extension(registry_, wf.leaf);
    if (ext.empty()) {
      const std::string raw_ext =
          ascii_lower(fs::path(wf.leaf).extension().string());
      throw std::runtime_error(
          "No LSP server configured for extension '" +
          (raw_ext.empty() ? wf.leaf : raw_ext) +
          "'. Configure it under lsp.servers in your settings.");
    }
    const std::string &server_id = registry_.ext_to_server.at(ext);
    cfg = registry_.servers.at(server_id);
    language_id = cfg.extension_to_language.at(ext);
    auto &slot = instances_[cfg.id];
    if (!slot)
      slot = std::make_unique<Instance>(cfg, wf.canon_root);
    inst = slot.get();
  }

  const std::string doc_uri = path_to_file_uri(wf.canon_path);
  const auto lines = split_lines(wf.text);
  const std::size_t line0 =
      op == "symbols" ? 0u : static_cast<std::size_t>(line_1based - 1);
  const std::size_t char16 =
      op == "symbols"
          ? 0u
          : utf8_col_to_utf16(line_at_0based(lines, line0),
                              static_cast<std::size_t>(column_1based));

  std::string lsp_method;
  Json lsp_params = Json::object();
  if (op == "definition") {
    lsp_method = "textDocument/definition";
    lsp_params = {{"textDocument", {{"uri", doc_uri}}},
                  {"position", {{"line", line0}, {"character", char16}}}};
  } else if (op == "references") {
    lsp_method = "textDocument/references";
    lsp_params = {{"textDocument", {{"uri", doc_uri}}},
                  {"position", {{"line", line0}, {"character", char16}}},
                  {"context", {{"includeDeclaration", true}}}};
  } else if (op == "implementation") {
    lsp_method = "textDocument/implementation";
    lsp_params = {{"textDocument", {{"uri", doc_uri}}},
                  {"position", {{"line", line0}, {"character", char16}}}};
  } else if (op == "hover") {
    lsp_method = "textDocument/hover";
    lsp_params = {{"textDocument", {{"uri", doc_uri}}},
                  {"position", {{"line", line0}, {"character", char16}}}};
  } else {
    lsp_method = "textDocument/documentSymbol";
    lsp_params = {{"textDocument", {{"uri", doc_uri}}}};
  }

  Json raw_result;
  {
    std::lock_guard<std::mutex> op_lock(inst->op_mutex);
    for (int attempt = 0; attempt < 2; ++attempt) {
      try {
        inst->reap_if_exited();
        if (!inst->alive() ||
            !inst->initialized.load(std::memory_order_relaxed)) {
          const bool was_used =
              inst->ever_started.load(std::memory_order_relaxed) ||
              inst->initialized.load(std::memory_order_relaxed) ||
              inst->pid.load(std::memory_order_relaxed) > 0;
          inst->shutdown(false);
          inst->prepare_start(cfg, wf.canon_root);
          if (attempt > 0 || was_used)
            inst->restarts.fetch_add(1, std::memory_order_relaxed);
          inst->start();
          inst->initialize();
        } else if (attempt > 0) {
          inst->restarts.fetch_add(1, std::memory_order_relaxed);
        }

        const auto deadline =
            Clock::now() + std::chrono::milliseconds(cfg.request_timeout_ms);

        inst->notify("textDocument/didOpen",
                     {{"textDocument",
                       {{"uri", doc_uri},
                        {"languageId", language_id},
                        {"version", 1},
                        {"text", wf.text}}}},
                     deadline);

        struct DidCloseGuard {
          Instance *inst = nullptr;
          std::string uri;
          bool active = true;
          ~DidCloseGuard() noexcept {
            if (!active || !inst || !inst->alive())
              return;
            try {
              const auto dl =
                  Clock::now() +
                  std::chrono::milliseconds(kDidCloseWriteTimeoutMs);
              inst->notify("textDocument/didClose",
                           {{"textDocument", {{"uri", uri}}}}, dl);
            } catch (...) {
              inst->shutdown(false);
            }
          }
        } close_guard{inst, doc_uri, true};

        try {
          raw_result = inst->request(lsp_method, lsp_params, deadline, true);
          inst->queries.fetch_add(1, std::memory_order_relaxed);
        } catch (const LspError &e) {
          if (e.kind != FailureKind::RpcError)
            close_guard.active = false;
          throw;
        }
        break;
      } catch (const LspError &e) {
        if (e.kind == FailureKind::RpcError)
          throw;
        inst->shutdown(false);
        // Only retry once on transport/crash/protocol failures.
        if (e.kind == FailureKind::Transport && attempt == 0)
          continue;
        throw;
      }
    }
  }

  FileLineCache cache{wf.canon_root, wf.rel_path, lines, {}, {}};
  Json out{{"op", op}, {"path", wf.rel_path}, {"server", cfg.id}};

  if (op == "definition" || op == "references" || op == "implementation") {
    Json locs = Json::array();
    bool truncated = false;
    auto push_loc = [&](const Json &item) {
      if (!item.is_object())
        return;
      if (locs.size() >= kMaxLocations) {
        truncated = true;
        return;
      }
      Json formatted = format_location(item, wf.canon_root, cache);
      if (formatted.is_object())
        locs.push_back(std::move(formatted));
    };
    if (raw_result.is_array()) {
      for (const auto &item : raw_result)
        push_loc(item);
    } else if (raw_result.is_object()) {
      push_loc(raw_result);
    }
    out["locations"] = std::move(locs);
    if (truncated)
      out["truncated"] = true;
  } else if (op == "hover") {
    bool truncated = false;
    std::string text;
    if (raw_result.is_object() && raw_result.contains("contents"))
      text = extract_hover_text(raw_result["contents"]);
    text = clip_utf8(safe(redact(text)), kMaxHoverBytes, truncated);
    out["contents"] = std::move(text);
    if (truncated)
      out["truncated"] = true;
    if (raw_result.is_object() && raw_result.contains("range") &&
        raw_result["range"].is_object()) {
      out["range"] =
          format_range_fields(raw_result["range"], wf.rel_path, cache);
    }
  } else {
    std::size_t count = 0;
    bool truncated = false;
    out["symbols"] = format_symbol_list(raw_result, wf.rel_path, wf.canon_root,
                                        cache, count, truncated, 0);
    if (truncated)
      out["truncated"] = true;
  }

  return out;
}

Json LspPool::status() const {
  std::lock_guard<std::mutex> lock(mutex_);
  Json servers = Json::array();
  for (const auto &[id, cfg] : registry_.servers) {
    Json exts = Json::array();
    for (const auto &[ext, lang] : cfg.extension_to_language) {
      (void)lang;
      exts.push_back(ext);
    }
    servers.push_back({{"id", id}, {"extensions", std::move(exts)}});
  }
  Json active = Json::array();
  for (const auto &[id, inst] : instances_) {
    if (!inst)
      continue;
    active.push_back(
        {{"id", id},
         {"pid", inst->pid.load(std::memory_order_relaxed)},
         {"alive", inst->alive()},
         {"initialized", inst->initialized.load(std::memory_order_relaxed)},
         {"queries", inst->queries.load(std::memory_order_relaxed)},
         {"restarts", inst->restarts.load(std::memory_order_relaxed)},
         {"stderr_tail", safe(redact(trim(inst->stderr_tail_copy())))}});
  }
  return {{"workspace", workspace_root_.string()},
          {"servers", std::move(servers)},
          {"active_instances", std::move(active)}};
}

Json LspPool::shutdown_all() {
  auto lifecycle = get_pool_lifecycle_mutex(this);
  std::unique_lock<std::shared_mutex> lc_lock(*lifecycle);
  std::map<std::string, std::unique_ptr<Instance>> doomed;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    doomed = std::move(instances_);
    instances_.clear();
  }
  std::size_t stopped = 0;
  for (auto &[id, inst] : doomed) {
    (void)id;
    if (inst) {
      std::lock_guard<std::mutex> op_lock(inst->op_mutex);
      if (inst->pid.load(std::memory_order_relaxed) > 0)
        ++stopped;
      inst->shutdown(true);
    }
  }
  return {{"stopped", stopped}};
}

} // namespace mk
