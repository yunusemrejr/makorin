#include "runtime.hpp"
#include <array>
#include <chrono>
#include <fcntl.h>
#include <fstream>
#include <optional>
#include <poll.h>
#include <regex>
#include <spawn.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <utility>
namespace mk {
using namespace std;
volatile sig_atomic_t interrupted = 0, stopping = 0;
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
  // Every prefix below requires one of these delimiters. Long path lists
  // often contain none. Literal environment values were already handled.
  if (s.find_first_of(" \t-_") == string::npos)
    return s;
  // Avoid recursive regex matching on untrusted, arbitrarily long tokens.
  static const regex prefix(R"((Bearer[ \t]|sk-|gh[pousr]_|github_pat_))",
                            regex::icase);
  string clean;
  auto cursor = s.cbegin();
  smatch m;
  while (regex_search(cursor, s.cend(), m, prefix)) {
    auto start = m[0].first, end = m[0].second;
    // Embedded syllables in identifiers such as task-manager are ordinary
    // source text. Continue at the prefix so a later actual key is still seen.
    if (start != s.cbegin() && isalnum(static_cast<unsigned char>(start[-1]))) {
      clean.append(cursor, end);
      cursor = end;
      continue;
    }
    while (end != s.cend() && (*end == ' ' || *end == '\t'))
      ++end;
    auto value = end;
    while (end != s.cend() &&
           (isalnum((unsigned char)*end) ||
            string_view("._~+/=-").find(*end) != string_view::npos))
      ++end;
    if (end - value >= 8) {
      clean.append(cursor, start);
      clean += "[redacted]";
    } else
      clean.append(cursor, end);
    cursor = end;
  }
  if (cursor == s.cbegin())
    return s;
  clean.append(cursor, s.cend());
  return clean;
}
static void check(bool ok, string what) {
  if (!ok)
    throw system_error(errno, generic_category(), what);
}
string read_file(const fs::path &p, size_t limit) {
  int fd = open(p.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
  check(fd >= 0, p);
  struct stat st{};
  if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_size < 0 ||
      uint64_t(st.st_size) > limit) {
    close(fd);
    throw runtime_error("Expected a bounded regular file: " + p.string());
  }
  string buf;
  if (st.st_size > 0)
    buf.reserve(static_cast<size_t>(st.st_size));
  char chunk[8192];
  for (;;) {
    auto n = read(fd, chunk, sizeof chunk);
    if (n < 0 && errno == EINTR)
      continue;
    if (n < 0) {
      close(fd);
      throw runtime_error("Short read: " + p.string());
    }
    if (n == 0)
      break;
    if (buf.size() + static_cast<size_t>(n) > limit) {
      close(fd);
      throw runtime_error("Expected a bounded regular file: " + p.string());
    }
    buf.append(chunk, static_cast<size_t>(n));
  }
  close(fd);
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
  struct stat st{};
  if (lstat(p.c_str(), &st) || !S_ISDIR(st.st_mode) || st.st_uid != getuid())
    throw runtime_error("Unsafe directory: " + p.string());
  check(chmod(p.c_str(), 0700) == 0, "chmod");
}
// Publish a complete sibling inode. Exports and new files must never clobber a
// target.
void save(const fs::path &p, const string &data, bool replace) {
  auto tmp = p.parent_path() / (".makorin-" + random_id());
  int fd = open(tmp.c_str(), O_CREAT | O_WRONLY | O_CLOEXEC | O_EXCL, 0600);
  check(fd >= 0, tmp);
  try {
    size_t pos = 0;
    while (pos < data.size()) {
      auto n = write(fd, data.data() + pos, data.size() - pos);
      if (n < 0 && errno == EINTR)
        continue;
      check(n > 0, "write");
      pos += n;
    }
    check(fsync(fd) == 0, "fsync");
    check(renameat2(AT_FDCWD, tmp.c_str(), AT_FDCWD, p.c_str(),
                    replace ? 0 : RENAME_NOREPLACE) == 0,
          p);
    // Persist the directory entry before a caller relies on a rollback
    // snapshot.
    auto parent = p.has_parent_path() ? p.parent_path() : fs::path(".");
    int dir = open(parent.c_str(), O_DIRECTORY | O_RDONLY | O_CLOEXEC);
    check(dir >= 0, "open parent directory");
    int rc = fsync(dir);
    int error = errno;
    close(dir);
    if (rc)
      throw system_error(error, generic_category(), "sync parent directory");
  } catch (...) {
    close(fd);
    unlink(tmp.c_str());
    throw;
  }
  close(fd);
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
// Drain both channels even after the capture limit. Otherwise a verbose child
// blocks before it can read stdin, and a cancellation can deadlock on waitpid.
Result run(const vector<string> &argv, const string &input, int timeout,
           size_t limit, string until, RunMonitor *monitor) {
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
  posix_spawn_file_actions_adddup2(&a, in.f[0], 0);
  posix_spawn_file_actions_adddup2(&a, out.f[1], 1);
  posix_spawn_file_actions_adddup2(&a, err.f[1], 2);
  posix_spawn_file_actions_addclosefrom_np(&a, 3);
  posix_spawnattr_t attr;
  posix_spawnattr_init(&attr);
  posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETPGROUP);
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
  bool done = false, truncated = false, until_matched = until.empty();
  auto end = chrono::steady_clock::now() + chrono::seconds(timeout);
  optional<chrono::steady_clock::time_point> exited_at;
  size_t pos = 0, until_scan = 0;
  while (!done || out.f[0] >= 0 || err.f[0] >= 0) {
    bool cancelled = interrupted || (monitor && monitor->stop.stop_requested());
    auto current_time = chrono::steady_clock::now();
    if (cancelled || current_time >= end) {
      // Kill the entire process group unconditionally so orphan grandchildren
      // cannot survive timeout/cancellation even if the direct child exited.
      kill(-pid, SIGKILL);
      if (!done) {
        while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
        }
      }
      r.end = cancelled ? Result::cancelled : Result::timed_out;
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
    if (!until_matched && r.out.size() > until_scan) {
      size_t from =
          until_scan >= until.size() ? until_scan - until.size() + 1 : 0;
      if (r.out.find(until, from) != string::npos)
        until_matched = true;
      until_scan = r.out.size();
    }
    if (pos == input.size() &&
        (until_matched || truncated || r.out.size() >= limit))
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
      auto drain = [&](Pipe &p, string &s) {
        char b[16384];
        auto n = read(p.f[0], b, sizeof b);
        if (n > 0) {
          if (monitor) {
            lock_guard guard(monitor->lock);
            auto &tail = monitor->tail;
            tail.append(b, n);
            if (tail.size() > 8192)
              tail.erase(0, tail.size() - 4096);
          }
          auto count = min<size_t>(n, limit - s.size());
          s.append(b, count);
          truncated |= count < size_t(n);
        } else if (n == 0 || (errno != EAGAIN && errno != EINTR))
          p.drop(0);
      };
      if (fds[1].revents)
        drain(out, r.out);
      if (fds[2].revents)
        drain(err, r.err);
    }
    if (!done)
      done = waitpid(pid, &status, WNOHANG) == pid;
  }
  if (truncated)
    r.err += "\n[output truncated]";
  r.code = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
  return r;
}
} // namespace mk
