#include "runtime.hpp"
#include "raii.hpp"
#include "secrets.hpp"
#include <array>
#include <chrono>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <openssl/evp.h>
#include <optional>
#include <poll.h>
#include <regex>
#include <signal.h>
#include <spawn.h>
#include <string_view>
#include <sys/random.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <utility>
namespace mk {
using namespace std;
volatile sig_atomic_t interrupted = 0, stopping = 0;
namespace {
thread_local const std::atomic<bool> *tl_cancel_flag = nullptr;
} // namespace

ScopedCancelFlag::ScopedCancelFlag(const std::atomic<bool> *flag) noexcept
    : prev_(tl_cancel_flag) {
  tl_cancel_flag = flag;
}

ScopedCancelFlag::~ScopedCancelFlag() noexcept { tl_cancel_flag = prev_; }

bool transport_cancelled() noexcept {
  return interrupted != 0 || stopping != 0 ||
         (tl_cancel_flag && tl_cancel_flag->load(std::memory_order_relaxed));
}

std::string lower_ascii(std::string_view s) {
  std::string out;
  out.reserve(s.size());
  for (char c : s) {
    out.push_back((c >= 'A' && c <= 'Z') ? static_cast<char>(c + ('a' - 'A'))
                                         : c);
  }
  return out;
}

std::string sha256_hex(std::string_view data) {
  static constexpr char kHex[] = "0123456789abcdef";
  unsigned char md[EVP_MAX_MD_SIZE];
  unsigned int md_len = 0;
  const unsigned char *ptr =
      data.empty() ? reinterpret_cast<const unsigned char *>("")
                   : reinterpret_cast<const unsigned char *>(data.data());
  if (EVP_Digest(ptr, data.size(), md, &md_len, EVP_sha256(), nullptr) != 1)
    throw std::runtime_error("SHA-256 digest failed");
  std::string out;
  out.reserve(static_cast<size_t>(md_len) * 2);
  for (unsigned int i = 0; i < md_len; ++i) {
    out.push_back(kHex[md[i] >> 4]);
    out.push_back(kHex[md[i] & 0x0f]);
  }
  return out;
}

void write_all_fd(int fd, std::string_view data) {
  size_t pos = 0;
  while (pos < data.size()) {
    const ssize_t n = ::write(fd, data.data() + pos, data.size() - pos);
    if (n < 0 && errno == EINTR)
      continue;
    if (n <= 0)
      throw std::system_error(n < 0 ? errno : EIO, std::generic_category(),
                              "write");
    pos += static_cast<size_t>(n);
  }
}

void sync_dir_path(const fs::path &dir) {
  UniqueFd fd(
      ::open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
  if (!fd)
    throw std::system_error(errno, std::generic_category(),
                            "open state directory");
  while (::fsync(fd.get()) != 0) {
    if (errno == EINTR)
      continue;
    throw std::system_error(errno, std::generic_category(),
                            "sync state directory");
  }
}
long long now() {
  return chrono::duration_cast<chrono::milliseconds>(
             chrono::system_clock::now().time_since_epoch())
      .count();
}
string env(const string &k, string fallback) {
  auto p = getenv(k.c_str());
  return p && *p ? p : fallback;
}
string trim(string s) {
  auto i = s.find_first_not_of(" \t\r\n");
  return i == string::npos ? ""
                           : s.substr(i, s.find_last_not_of(" \t\r\n") - i + 1);
}
bool valid_utf8(const std::string &s) {
  for (size_t i = 0; i < s.size();) {
    unsigned char c = s[i];
    size_t n;
    unsigned cp;
    if (c < 0x80) {
      if (c == 0)
        return false;
      n = 1;
      cp = c;
    } else if (c >= 0xc2 && c <= 0xdf) {
      n = 2;
      cp = c & 31;
    } else if (c >= 0xe0 && c <= 0xef) {
      n = 3;
      cp = c & 15;
    } else if (c >= 0xf0 && c <= 0xf4) {
      n = 4;
      cp = c & 7;
    } else
      return false;
    if (i + n > s.size())
      return false;
    for (size_t j = 1; j < n; ++j) {
      unsigned char b = s[i + j];
      if ((b & 0xc0) != 0x80)
        return false;
      cp = (cp << 6) | (b & 63);
    }
    if ((n == 3 && cp < 0x800) || (n == 4 && cp < 0x10000) ||
        (cp >= 0xd800 && cp <= 0xdfff) || cp > 0x10ffff)
      return false;
    i += n;
  }
  return true;
}
string safe(string s) {
  for (char &c : s)
    if ((static_cast<unsigned char>(c) < 32 && c != '\n' && c != '\t') ||
        c == 127)
      c = '?';
  return s;
}
string redact(string s) {
  static const auto secrets = [] {
    vector<string> values;
    for (auto e = environ; *e; e++) {
      string x = *e;
      auto i = x.find('=');
      if (i != string::npos && x.size() > i + 7 &&
          regex_search(x.substr(0, i),
                       regex("(TOKEN|SECRET|KEY|PASS|COOKIE|AUTH|CREDENTIAL)",
                             regex::icase)))
        values.push_back(x.substr(i + 1));
    }
    sort(values.begin(), values.end(),
         [](auto &a, auto &b) { return a.size() > b.size(); });
    return values;
  }();
  for (auto &key : secrets)
    for (size_t pos = 0; (pos = s.find(key, pos)) != string::npos; pos += 10)
      s.replace(pos, key.size(), "[redacted]");
  return redact_secrets(s);
}
static void check(bool ok, string what) {
  if (!ok)
    throw system_error(errno, generic_category(), what);
}
string read_file(const fs::path &p, size_t limit) {
  UniqueFd fd(open(p.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK));
  check(static_cast<bool>(fd), p);
  struct stat st{};
  if (fstat(fd.get(), &st) || !S_ISREG(st.st_mode) || st.st_size < 0 ||
      uint64_t(st.st_size) > limit)
    throw runtime_error("Expected a bounded regular file: " + p.string());
  string buf;
  if (st.st_size > 0)
    buf.reserve(static_cast<size_t>(st.st_size));
  char chunk[8192];
  for (;;) {
    auto n = read(fd.get(), chunk, sizeof chunk);
    if (n < 0 && errno == EINTR)
      continue;
    if (n < 0)
      throw runtime_error("Short read: " + p.string());
    if (n == 0)
      break;
    if (buf.size() + static_cast<size_t>(n) > limit)
      throw runtime_error("Expected a bounded regular file: " + p.string());
    buf.append(chunk, static_cast<size_t>(n));
  }
  return buf;
}
string random_id(size_t bytes) {
  string s;
  const char *digits = "0123456789abcdef";
  while (bytes--) {
    unsigned char c;
    check(getrandom(&c, 1, 0) == 1, "getrandom");
    s += digits[c >> 4];
    s += digits[c & 15];
  }
  return s;
}
void private_dir(const fs::path &p) {
  fs::create_directories(p);
  UniqueFd fd(open(p.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
  struct stat st{};
  if (!fd || fstat(fd.get(), &st) != 0 || !S_ISDIR(st.st_mode) ||
      st.st_uid != ::geteuid())
    throw runtime_error("Unsafe directory: " + p.string());
  check(fchmod(fd.get(), 0700) == 0, "fchmod");
}
// Publish a complete sibling inode. Exports and new files must never clobber a
// target.
void save(const fs::path &p, const string &data, bool replace) {
  auto tmp = p.parent_path() / (".makorin-" + random_id());
  UniqueFd fd(open(tmp.c_str(), O_CREAT | O_WRONLY | O_CLOEXEC | O_EXCL, 0600));
  check(static_cast<bool>(fd), tmp);
  try {
    size_t pos = 0;
    while (pos < data.size()) {
      auto n = write(fd.get(), data.data() + pos, data.size() - pos);
      if (n < 0 && errno == EINTR)
        continue;
      check(n > 0, "write");
      pos += n;
    }
    check(fsync(fd.get()) == 0, "fsync");
    check(renameat2(AT_FDCWD, tmp.c_str(), AT_FDCWD, p.c_str(),
                    replace ? 0 : RENAME_NOREPLACE) == 0,
          p);
    // Persist the directory entry before a caller relies on a rollback
    // snapshot.
    auto parent = p.has_parent_path() ? p.parent_path() : fs::path(".");
    UniqueFd dir(open(parent.c_str(), O_DIRECTORY | O_RDONLY | O_CLOEXEC));
    check(static_cast<bool>(dir), "open parent directory");
    check(fsync(dir.get()) == 0, "sync parent directory");
  } catch (...) {
    fd.reset();
    unlink(tmp.c_str());
    throw;
  }
}
struct Pipe {
  int f[2];
  Pipe() { check(pipe2(f, O_CLOEXEC) == 0, "pipe"); }
  void drop(int i) {
    if (f[i] >= 0)
      close(exchange(f[i], -1));
  }
  ~Pipe() {
    drop(0);
    drop(1);
  }
};
// Bounded O(1)-memory head+tail capture so long build/test logs keep both
// initial context and trailing errors without splitting multibyte UTF-8.
class HeadTailCapture {
  size_t limit_ = 0;
  size_t head_cap_ = 0;
  size_t tail_cap_ = 0;
  size_t total_ = 0;
  bool overflowed_ = false;
  string head_;
  string tail_;
  size_t tail_pos_ = 0;
  size_t tail_len_ = 0;

  void push_tail(const char *data, size_t n) {
    if (tail_cap_ == 0 || n == 0)
      return;
    if (tail_.size() != tail_cap_)
      tail_.resize(tail_cap_);
    if (n >= tail_cap_) {
      memcpy(tail_.data(), data + (n - tail_cap_), tail_cap_);
      tail_pos_ = 0;
      tail_len_ = tail_cap_;
      return;
    }
    const size_t first = min(n, tail_cap_ - tail_pos_);
    memcpy(tail_.data() + tail_pos_, data, first);
    if (n > first)
      memcpy(tail_.data(), data + first, n - first);
    tail_pos_ = (tail_pos_ + n) % tail_cap_;
    tail_len_ = min(tail_cap_, tail_len_ + n);
  }

  static size_t trim_utf8_end(string_view s) noexcept {
    size_t n = s.size();
    size_t back = 0;
    while (n > 0 && back < 3 &&
           (static_cast<unsigned char>(s[n - 1]) & 0xC0) == 0x80) {
      --n;
      ++back;
    }
    if (n > 0) {
      unsigned char lead = static_cast<unsigned char>(s[n - 1]);
      size_t expected = (lead < 0x80)             ? 1
                        : ((lead & 0xE0) == 0xC0) ? 2
                        : ((lead & 0xF0) == 0xE0) ? 3
                        : ((lead & 0xF8) == 0xF0) ? 4
                                                  : 0;
      if (expected == 0 || expected > back + 1)
        return n - 1;
      return s.size();
    }
    return back > 0 ? 0 : s.size();
  }

  static size_t trim_utf8_start(string_view s) noexcept {
    size_t i = 0;
    while (i < s.size() && i < 4 &&
           (static_cast<unsigned char>(s[i]) & 0xC0) == 0x80)
      ++i;
    return i;
  }

  static constexpr size_t kMarkerReserve = 48;

public:
  explicit HeadTailCapture(size_t limit, CaptureMode mode) noexcept
      : limit_(limit),
        head_cap_(mode == CaptureMode::head_tail && limit >= 128
                      ? (limit - kMarkerReserve) / 2
                      : limit),
        tail_cap_(mode == CaptureMode::head_tail && limit >= 128
                      ? (limit - kMarkerReserve) - head_cap_
                      : 0) {}

  bool overflowed() const noexcept { return overflowed_; }
  size_t captured() const noexcept { return head_.size() + tail_len_; }
  const string &head() const noexcept { return head_; }

  void append(const char *data, size_t n) {
    if (n == 0)
      return;
    total_ += n;
    if (!overflowed_) {
      if (head_.size() <= limit_ && n <= limit_ - head_.size()) {
        head_.append(data, n);
        return;
      }
      overflowed_ = true;
      if (tail_cap_ == 0) {
        const size_t take = limit_ - head_.size();
        head_.append(data, take);
        return;
      }
      if (head_.size() > head_cap_) {
        push_tail(head_.data() + head_cap_, head_.size() - head_cap_);
        head_.resize(head_cap_);
      }
      const size_t need_head = head_cap_ - head_.size();
      const size_t take_head = min(n, need_head);
      head_.append(data, take_head);
      push_tail(data + take_head, n - take_head);
      return;
    }
    push_tail(data, n);
  }

  pair<string, size_t> finalize() {
    if (!overflowed_)
      return {std::move(head_), 0};
    if (tail_cap_ == 0) {
      const size_t elided = total_ > head_.size() ? total_ - head_.size() : 0;
      return {std::move(head_), elided};
    }
    string tail;
    tail.reserve(tail_len_);
    if (tail_len_ == tail_cap_) {
      tail.append(tail_.data() + tail_pos_, tail_cap_ - tail_pos_);
      tail.append(tail_.data(), tail_pos_);
    } else {
      tail.append(tail_.data(), tail_len_);
    }
    head_.resize(trim_utf8_end(head_));
    const size_t skip = trim_utf8_start(tail);
    if (skip > 0)
      tail.erase(0, skip);
    const size_t kept = head_.size() + tail.size();
    const size_t elided = total_ > kept ? total_ - kept : 0;
    string marker = "\n... [" + to_string(elided) + " bytes elided] ...\n";
    // Guarantee combined output never exceeds limit_ even for huge byte counts.
    if (head_.size() + marker.size() + tail.size() > limit_) {
      size_t excess = (head_.size() + marker.size() + tail.size()) - limit_;
      if (excess < tail.size()) {
        tail.erase(0, excess);
        const size_t skip2 = trim_utf8_start(tail);
        if (skip2 > 0)
          tail.erase(0, skip2);
      } else {
        tail.clear();
      }
      const size_t kept2 = head_.size() + tail.size();
      const size_t elided2 = total_ > kept2 ? total_ - kept2 : 0;
      marker = "\n... [" + to_string(elided2) + " bytes elided] ...\n";
      string combined;
      combined.reserve(min(limit_, head_.size() + marker.size() + tail.size()));
      combined.append(head_);
      combined.append(marker);
      combined.append(tail);
      return {std::move(combined), elided2};
    }
    string combined;
    combined.reserve(head_.size() + marker.size() + tail.size());
    combined.append(head_);
    combined.append(marker);
    combined.append(tail);
    return {std::move(combined), elided};
  }
};
// Drain both channels even after the capture limit. Otherwise a verbose child
// blocks before it can read stdin, and a cancellation can deadlock on waitpid.
Result run(const vector<string> &argv, const string &input, int timeout,
           size_t limit, string until, RunMonitor *monitor,
           CaptureMode capture, int stdout_idle_seconds) {
  if (argv.empty())
    throw invalid_argument("empty argv");
  std::error_code dir_ec;
  size_t first = argv.size() > 1 && fs::path(argv.front()).is_absolute() &&
                 fs::is_directory(argv.front(), dir_ec) && !dir_ec;
  vector<char *> args;
  for (size_t i = first; i < argv.size(); i++) {
    if (argv[i].find('\0') != string::npos)
      throw invalid_argument("NUL in argument");
    args.push_back(const_cast<char *>(argv[i].c_str()));
  }
  args.push_back(nullptr);
  Pipe in, out, err;
  posix_spawn_file_actions_t a;
  posix_spawn_file_actions_init(&a);
  if (first)
    posix_spawn_file_actions_addchdir_np(&a, argv[0].c_str());
  ensure_fd_above_stdio(in.f[0]);
  ensure_fd_above_stdio(out.f[1]);
  ensure_fd_above_stdio(err.f[1]);
  posix_spawn_file_actions_adddup2(&a, in.f[0], 0);
  posix_spawn_file_actions_adddup2(&a, out.f[1], 1);
  posix_spawn_file_actions_adddup2(&a, err.f[1], 2);
  posix_spawn_file_actions_addclosefrom_np(&a, 3);
  posix_spawnattr_t attr;
  posix_spawnattr_init(&attr);
  // Makorin ignores SIGPIPE and a child would inherit that. Shells cannot
  // restore it, so "while ...; do echo; done | head -1" would never end.
  sigset_t defaults, unblocked;
  sigemptyset(&unblocked);
  sigemptyset(&defaults);
  sigaddset(&defaults, SIGPIPE);
  posix_spawnattr_setsigdefault(&attr, &defaults);
  posix_spawnattr_setsigmask(&attr, &unblocked);
  posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETPGROUP |
                                      POSIX_SPAWN_SETSIGDEF |
                                      POSIX_SPAWN_SETSIGMASK);
  posix_spawnattr_setpgroup(&attr, 0);
  pid_t pid;
  int rc = posix_spawnp(&pid, args[0], &a, &attr, args.data(), environ);
  posix_spawn_file_actions_destroy(&a);
  posix_spawnattr_destroy(&attr);
  if (rc)
    throw system_error(rc, generic_category(), args[0]);
  in.drop(0);
  out.drop(1);
  err.drop(1);
  for (auto fd : {in.f[1], out.f[0], err.f[0]})
    fcntl(fd, F_SETFL, O_NONBLOCK);
  Result r{};
  int status = 0;
  bool done = false, until_matched = until.empty();
  HeadTailCapture out_cap(limit, capture), err_cap(limit, capture);
  const auto start_time = chrono::steady_clock::now();
  const auto end = start_time + chrono::seconds(timeout);
  const auto idle_limit = chrono::seconds(stdout_idle_seconds);
  auto idle_end = stdout_idle_seconds > 0 ? start_time + idle_limit : end;
  optional<chrono::steady_clock::time_point> exited_at;
  size_t pos = 0, until_scan = 0;
  auto flush_buffers = [&] {
    auto [o, oe] = out_cap.finalize();
    auto [e, ee] = err_cap.finalize();
    r.out = std::move(o);
    r.err = std::move(e);
    r.out_elided = oe;
    r.err_elided = ee;
  };
  while (!done || out.f[0] >= 0 || err.f[0] >= 0) {
    bool cancelled =
        transport_cancelled() || (monitor && monitor->stop.stop_requested());
    auto current_time = chrono::steady_clock::now();
    if (cancelled || current_time >= end || current_time >= idle_end) {
      // Kill the entire process group unconditionally so orphan grandchildren
      // cannot survive timeout/cancellation even if the direct child exited.
      kill(-pid, SIGKILL);
      if (!done) {
        while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
        }
      }
      const bool partial_truncated =
          out_cap.overflowed() || err_cap.overflowed();
      flush_buffers();
      if (partial_truncated)
        r.err += "\n[output truncated]";
      r.end = cancelled ? Result::cancelled
                        : current_time >= end ? Result::timed_out
                                              : Result::idle_timeout;
      r.code = cancelled ? 130 : 124;
      r.err += cancelled ? "\nCancelled" : "\nTimed out";
      return r;
    }
    if (done && (out.f[0] >= 0 || err.f[0] >= 0)) {
      if (!exited_at)
        exited_at = current_time;
      else if (current_time - *exited_at >= chrono::milliseconds(150)) {
        // Direct child exited, but an orphan grandchild still holds pipes open.
        kill(-pid, SIGKILL);
        out.drop(0);
        err.drop(0);
        break;
      }
    }
    if (!until_matched && !out_cap.overflowed() &&
        out_cap.head().size() > until_scan) {
      size_t from =
          until_scan >= until.size() ? until_scan - until.size() + 1 : 0;
      if (out_cap.head().find(until, from) != string::npos)
        until_matched = true;
      until_scan = out_cap.head().size();
    }
    if (pos == input.size() &&
        (until_matched || out_cap.overflowed() || out_cap.captured() >= limit))
      in.drop(1);
    pollfd fds[] = {{pos == input.size() ? -1 : in.f[1], POLLOUT, 0},
                    {out.f[0], POLLIN, 0},
                    {err.f[0], POLLIN, 0}};
    if (poll(fds, 3, 10) > 0) {
      if (fds[0].revents) {
        if (fds[0].revents & (POLLERR | POLLHUP | POLLNVAL)) {
          in.drop(1);
        } else {
          errno = 0;
          auto n = write(in.f[1], input.data() + pos, input.size() - pos);
          if (n > 0)
            pos += n;
          else if (n == 0 || (errno != EAGAIN && errno != EINTR))
            in.drop(1);
        }
      }
      auto drain = [&](Pipe &p, HeadTailCapture &cap) {
        char b[16384];
        auto n = read(p.f[0], b, sizeof b);
        if (n > 0) {
          if (&p == &out && stdout_idle_seconds > 0)
            idle_end = chrono::steady_clock::now() + idle_limit;
          if (monitor) {
            lock_guard guard(monitor->lock);
            auto &tail = monitor->tail;
            tail.append(b, n);
            if (tail.size() > 8192)
              tail.erase(0, tail.size() - 4096);
          }
          cap.append(b, static_cast<size_t>(n));
        } else if (n == 0 || (errno != EAGAIN && errno != EINTR))
          p.drop(0);
      };
      if (fds[1].revents)
        drain(out, out_cap);
      if (fds[2].revents)
        drain(err, err_cap);
    }
    if (!done)
      done = waitpid(pid, &status, WNOHANG) == pid;
  }
  const bool truncated = out_cap.overflowed() || err_cap.overflowed();
  flush_buffers();
  if (truncated)
    r.err += "\n[output truncated]";
  r.code = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
  return r;
}
} // namespace mk
