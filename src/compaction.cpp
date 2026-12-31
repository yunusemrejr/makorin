#include "compaction.hpp"
#include "state.hpp"
#include <algorithm>
#include <cerrno>
#include <charconv>
#include <cstdint>
#include <fcntl.h>
#include <iomanip>
#include <limits>
#include <sstream>
#include <stdexcept>
#include <sys/stat.h>
#include <system_error>
#include <unistd.h>

namespace mk {
namespace {

constexpr std::size_t kMinTokenCount = 10000;
constexpr std::size_t kMaxConfigBytes = 1024 * 1024;

struct ScopedFd {
  int fd = -1;
  explicit ScopedFd(int f = -1) noexcept : fd(f) {}
  ~ScopedFd() {
    if (fd >= 0)
      close(fd);
  }
  int release() noexcept {
    const int old = fd;
    fd = -1;
    return old;
  }
  ScopedFd(const ScopedFd &) = delete;
  ScopedFd &operator=(const ScopedFd &) = delete;
};

struct TempFileGuard {
  int dir_fd = -1;
  std::string name;
  bool active = true;
  ~TempFileGuard() {
    if (active && dir_fd >= 0 && !name.empty())
      unlinkat(dir_fd, name.c_str(), 0);
  }
};

constexpr bool is_ascii_digit(char c) noexcept {
  return c >= '0' && c <= '9';
}

std::string_view trim_ascii_ws(std::string_view s) noexcept {
  while (!s.empty() && (s.front() == ' ' || s.front() == '\t' ||
                        s.front() == '\r' || s.front() == '\n'))
    s.remove_prefix(1);
  while (!s.empty() && (s.back() == ' ' || s.back() == '\t' ||
                        s.back() == '\r' || s.back() == '\n'))
    s.remove_suffix(1);
  return s;
}

std::string parse_integer_digits(std::string_view part, std::string_view raw) {
  if (part.empty())
    throw std::invalid_argument("invalid token count: " + std::string(raw));

  const bool has_comma = part.find(',') != std::string_view::npos;
  const bool has_under = part.find('_') != std::string_view::npos;
  if (has_comma && has_under)
    throw std::invalid_argument("invalid token count: " + std::string(raw));

  std::string digits;
  digits.reserve(part.size());

  if (has_comma) {
    size_t pos = 0;
    size_t group = 0;
    for (;;) {
      const size_t next = part.find(',', pos);
      const std::string_view seg =
          next == std::string_view::npos ? part.substr(pos)
                                         : part.substr(pos, next - pos);
      if (seg.empty() || seg.size() > 3 || (group > 0 && seg.size() != 3))
        throw std::invalid_argument("invalid token count: " + std::string(raw));
      for (char c : seg) {
        if (!is_ascii_digit(c))
          throw std::invalid_argument("invalid token count: " +
                                      std::string(raw));
        digits.push_back(c);
      }
      if (next == std::string_view::npos)
        break;
      pos = next + 1;
      ++group;
    }
    return digits;
  }

  bool prev_under = true;
  for (char c : part) {
    if (is_ascii_digit(c)) {
      digits.push_back(c);
      prev_under = false;
    } else if (c == '_' && !prev_under) {
      prev_under = true;
    } else {
      throw std::invalid_argument("invalid token count: " + std::string(raw));
    }
  }
  if (prev_under || digits.empty())
    throw std::invalid_argument("invalid token count: " + std::string(raw));
  return digits;
}

std::size_t estimate_tokens(std::size_t bytes) noexcept {
  return (bytes + 3) / 4;
}

std::string format_count(std::size_t n) {
  std::string s = std::to_string(n);
  std::string out;
  out.reserve(s.size() + s.size() / 3);
  const std::size_t len = s.size();
  for (std::size_t i = 0; i < len; ++i) {
    if (i > 0 && (len - i) % 3 == 0)
      out.push_back(',');
    out.push_back(s[i]);
  }
  return out;
}

void append_row(std::ostringstream &oss, std::string_view label,
                std::size_t tokens) {
  oss << "  " << std::left << std::setw(26) << label << std::right
      << std::setw(12) << format_count(tokens) << " tokens\n";
}

std::string read_fd_bounded(int fd, const fs::path &label) {
  struct stat st {};
  if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0 ||
      static_cast<std::uint64_t>(st.st_size) > kMaxConfigBytes)
    throw std::runtime_error("Expected a bounded regular file: " +
                             label.string());
  std::string buf;
  if (st.st_size > 0)
    buf.reserve(static_cast<std::size_t>(st.st_size));
  char chunk[8192];
  for (;;) {
    const ssize_t n = read(fd, chunk, sizeof(chunk));
    if (n < 0 && errno == EINTR)
      continue;
    if (n < 0)
      throw std::system_error(errno, std::generic_category(), label.string());
    if (n == 0)
      break;
    if (buf.size() + static_cast<std::size_t>(n) > kMaxConfigBytes)
      throw std::runtime_error("Expected a bounded regular file: " +
                               label.string());
    buf.append(chunk, static_cast<std::size_t>(n));
  }
  return buf;
}

void write_all_fd(int fd, std::string_view data) {
  size_t pos = 0;
  while (pos < data.size()) {
    const ssize_t n = write(fd, data.data() + pos, data.size() - pos);
    if (n < 0 && errno == EINTR)
      continue;
    if (n <= 0)
      throw std::system_error(errno ? errno : EIO, std::generic_category(),
                              "write configuration");
    pos += static_cast<size_t>(n);
  }
}

} // namespace

std::size_t parse_token_count(std::string_view text) {
  std::string_view s = trim_ascii_ws(text);
  if (s.empty())
    throw std::invalid_argument("token count is empty");

  std::size_t scale_digits = 0;
  const char last = s.back();
  if (last == 'k' || last == 'K') {
    scale_digits = 3;
    s.remove_suffix(1);
  } else if (last == 'm' || last == 'M') {
    scale_digits = 6;
    s.remove_suffix(1);
  }
  if (s.empty())
    throw std::invalid_argument("token count is missing digits");

  std::string_view int_part = s;
  std::string_view frac_part;
  const size_t dot = s.find('.');
  if (dot != std::string_view::npos) {
    int_part = s.substr(0, dot);
    frac_part = s.substr(dot + 1);
    if (frac_part.empty() || frac_part.find('.') != std::string_view::npos)
      throw std::invalid_argument("invalid token count: " + std::string(text));
    for (char c : frac_part) {
      if (!is_ascii_digit(c))
        throw std::invalid_argument("invalid token count: " +
                                    std::string(text));
    }
  }

  // Exact base-10 scaling by 10^scale_digits avoids locale-sensitive strtold
  // and floating-point rounding/UB at SIZE_MAX.
  std::string scaled = parse_integer_digits(int_part, text);
  const size_t take = std::min(frac_part.size(), scale_digits);
  scaled.append(frac_part.data(), take);
  if (take < scale_digits)
    scaled.append(scale_digits - take, '0');
  const bool round_up =
      frac_part.size() > scale_digits && frac_part[scale_digits] >= '5';

  const size_t first_nonzero = scaled.find_first_not_of('0');
  const std::string_view digits =
      first_nonzero == std::string::npos
          ? std::string_view("0")
          : std::string_view(scaled).substr(first_nonzero);

  std::size_t result = 0;
  const auto [ptr, ec] =
      std::from_chars(digits.data(), digits.data() + digits.size(), result);
  if (ec == std::errc::result_out_of_range)
    throw std::invalid_argument("token count overflow: " + std::string(text));
  if (ec != std::errc{} || ptr != digits.data() + digits.size())
    throw std::invalid_argument("invalid token count: " + std::string(text));

  if (round_up) {
    if (result == std::numeric_limits<std::size_t>::max())
      throw std::invalid_argument("token count overflow: " + std::string(text));
    ++result;
  }

  if (result < kMinTokenCount)
    throw std::invalid_argument("token count must be at least 10,000");
  return result;
}

AutocompactClamp clamp_autocompact(std::size_t requested, std::size_t window,
                                   std::size_t max_output,
                                   std::string_view model) {
  if (window > 0) {
    const std::size_t most = window > max_output ? window - max_output : window;
    if (requested > most && most > 0) {
      std::string note = std::string(model) + " holds " +
                         std::to_string(window) + " tokens, up to " +
                         std::to_string(max_output) +
                         " of them its reply, so it compacts at " +
                         std::to_string(most);
      return {most, std::move(note)};
    }
  }
  return {requested, {}};
}

std::size_t effective_autocompact(const Json &config, std::string_view model,
                                  std::size_t window, std::size_t max_output,
                                  std::size_t default_tokens,
                                  std::optional<std::size_t> cli_override) {
  std::size_t tokens = default_tokens;
  if (cli_override.has_value()) {
    tokens = *cli_override;
  } else if (config.is_object() && config.contains("autocompact") &&
             config["autocompact"].is_object()) {
    const std::string key(model);
    if (config["autocompact"].contains(key)) {
      const auto &v = config["autocompact"][key];
      if (v.is_number_unsigned()) {
        const auto n = v.get<std::size_t>();
        if (n >= kMinTokenCount)
          tokens = n;
      } else if (v.is_number_integer()) {
        const auto n = v.get<long long>();
        if (n >= static_cast<long long>(kMinTokenCount))
          tokens = static_cast<std::size_t>(n);
      }
    }
  }
  if (window > 0)
    return clamp_autocompact(tokens, window, max_output, model).tokens;
  return tokens;
}

std::string save_autocompact(std::string_view model,
                             std::optional<std::size_t> requested,
                             std::size_t window, std::size_t max_output) {
  fs::path target = config_path();
  struct stat lst {};
  if (lstat(target.c_str(), &lst) == 0 && S_ISLNK(lst.st_mode)) {
    std::error_code ec;
    fs::path resolved = fs::canonical(target, ec);
    if (ec || resolved.empty()) {
      ec.clear();
      resolved = fs::weakly_canonical(target, ec);
    }
    if (ec || resolved.empty())
      throw std::runtime_error("Cannot resolve configuration symlink: " +
                               target.string());
    target = std::move(resolved);
  }

  const fs::path filename = target.filename();
  if (filename.empty() || filename == "." || filename == "..")
    throw std::runtime_error("Invalid configuration path: " + target.string());

  const fs::path raw_parent =
      target.has_parent_path() ? target.parent_path() : fs::path(".");
  fs::create_directories(raw_parent);
  std::error_code ec;
  const fs::path canon_parent = fs::canonical(raw_parent, ec);
  if (ec || canon_parent.empty())
    throw std::runtime_error("Cannot resolve configuration directory: " +
                             raw_parent.string());

  const int dir_fd =
      open(canon_parent.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
  if (dir_fd < 0)
    throw std::system_error(errno, std::generic_category(),
                            canon_parent.string());
  ScopedFd dir_guard(dir_fd);

  Json root = Json::object();
  {
    const int rfd = openat(dir_fd, filename.c_str(),
                           O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
    if (rfd < 0) {
      if (errno == ELOOP)
        throw std::runtime_error("Configuration file must not be a symlink: " +
                                 target.string());
      if (errno != ENOENT)
        throw std::system_error(errno, std::generic_category(), target.string());
    } else {
      ScopedFd read_guard(rfd);
      root = Json::parse(read_fd_bounded(rfd, target));
      if (!root.is_object())
        throw std::runtime_error("Expected a configuration object");
    }
  }

  std::string note;
  const std::string key(model);
  if (requested.has_value()) {
    if (*requested < kMinTokenCount)
      throw std::invalid_argument("token count must be at least 10,000");
    auto clamped = clamp_autocompact(*requested, window, max_output, model);
    note = std::move(clamped.note);
    if (!root.contains("autocompact") || !root["autocompact"].is_object())
      root["autocompact"] = Json::object();
    root["autocompact"][key] = clamped.tokens;
  } else if (root.contains("autocompact") && root["autocompact"].is_object()) {
    root["autocompact"].erase(key);
    if (root["autocompact"].empty())
      root.erase("autocompact");
  }

  const std::string payload = root.dump(2) + "\n";
  const std::string tmp_name = ".makorin-config-" + random_id();
  const int wfd = openat(dir_fd, tmp_name.c_str(),
                         O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC,
                         0600);
  if (wfd < 0)
    throw std::system_error(errno, std::generic_category(), tmp_name);

  TempFileGuard tmp_guard{dir_fd, tmp_name, true};
  ScopedFd write_guard(wfd);
  write_all_fd(write_guard.fd, payload);
  if (fsync(write_guard.fd) != 0)
    throw std::system_error(errno, std::generic_category(), "fsync");
  if (close(write_guard.release()) != 0)
    throw std::system_error(errno, std::generic_category(), "close");
  if (renameat(dir_fd, tmp_name.c_str(), dir_fd, filename.c_str()) != 0)
    throw std::system_error(errno, std::generic_category(), target.string());
  tmp_guard.active = false;
  if (fsync(dir_fd) != 0)
    throw std::system_error(errno, std::generic_category(),
                            "sync configuration directory");
  return note;
}

std::string format_context_report(const ContextSnapshot &snap) {
  const std::size_t sys_tok = estimate_tokens(snap.system_bytes);
  const std::size_t local_tok = estimate_tokens(snap.local_tools_bytes);
  const std::size_t mcp_tok = estimate_tokens(snap.mcp_tools_bytes);
  const std::size_t fixed_sum = sys_tok + local_tok + mcp_tok;
  const bool reported = snap.last_input_tokens > 0;
  const std::size_t conv_tok =
      (reported && snap.last_input_tokens > fixed_sum)
          ? (snap.last_input_tokens - fixed_sum)
          : estimate_tokens(snap.conversation_bytes);
  const std::size_t used_tok =
      reported ? snap.last_input_tokens : (fixed_sum + conv_tok);

  std::ostringstream oss;
  oss << "Context: " << format_count(used_tok);
  if (snap.window > 0) {
    const double pct =
        100.0 * static_cast<double>(used_tok) / static_cast<double>(snap.window);
    oss << " / " << format_count(snap.window) << " (" << std::fixed
        << std::setprecision(1) << pct << "% full)";
  } else {
    oss << " tokens";
  }
  if (snap.compact_at > 0)
    oss << " · compacts at " << format_count(snap.compact_at);
  oss << "\n";

  append_row(oss, "system prompt", sys_tok);
  append_row(oss,
             "local tools (" + std::to_string(snap.local_tools_count) + ")",
             local_tok);
  if (snap.mcp_tools_count > 0) {
    append_row(oss,
               "MCP tools (" + std::to_string(snap.mcp_tools_count) + ")",
               mcp_tok);
  }
  append_row(oss,
             "conversation (" + std::to_string(snap.conversation_messages) +
                 " msgs)",
             conv_tok);

  oss << "(" << (reported ? "reported" : "estimated") << "; "
      << (snap.model.empty() ? "unknown" : snap.model);
  if (!snap.session_id.empty())
    oss << " · session " << snap.session_id;
  oss << ")";
  return oss.str();
}

} // namespace mk
