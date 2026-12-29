#include "actions.hpp"
#include "protected.hpp"
#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <set>
#include <stdexcept>
#include <sys/file.h>
#include <sys/stat.h>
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
std::string lower(std::string s) {
  for (char &c : s)
    c = std::tolower(static_cast<unsigned char>(c));
  return s;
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
void write_all(int fd, const std::string &text) {
  size_t pos = 0;
  while (pos < text.size()) {
    ssize_t n = write(fd, text.data() + pos, text.size() - pos);
    if (n < 0 && errno == EINTR)
      continue;
    if (n <= 0)
      fail("write failed");
    pos += n;
  }
}
struct Change {
  std::string path, before, after;
  bool remove = false, expect_empty = false;
  File original;
  std::string result;
};
std::vector<Change> parse(const Json &changes) {
  if (!changes.is_array() || changes.empty() || changes.size() > 100)
    fail("changes must be a nonempty array of at most 100 items");
  std::vector<Change> out;
  std::set<std::string> paths;
  for (const auto &j : changes) {
    if (!j.is_object() || !j.contains("path") || !j.contains("before") ||
        !j.contains("after") || !j["path"].is_string() ||
        !j["before"].is_string() || !j["after"].is_string())
      fail("invalid change");
    Change c;
    c.path = j["path"].get<std::string>();
    components(c.path);
    if (!paths.insert(c.path).second)
      fail("duplicate change path");
    c.before = j["before"].get<std::string>();
    c.after = j["after"].get<std::string>();
    if (j.contains("remove") && !j["remove"].is_boolean())
      fail("remove must be boolean");
    c.remove = j.value("remove", false);
    if (j.contains("expect_empty") && !j["expect_empty"].is_boolean())
      fail("expect_empty must be boolean");
    c.expect_empty = j.value("expect_empty", false);
    if (c.expect_empty && !c.before.empty())
      fail("expect_empty requires empty before");
    if (c.before.size() > max_file || c.after.size() > max_file ||
        c.before.find('\0') != std::string::npos ||
        c.after.find('\0') != std::string::npos)
      fail("change too large or binary");
    if (c.remove && ((c.before.empty() && !c.expect_empty) || !c.after.empty()))
      fail("remove requires nonempty before and empty after");
    out.push_back(std::move(c));
  }
  return out;
}
} // namespace
bool requires_review(const Json &changes) {
  auto parsed = parse(changes);
  if (parsed.size() > 3)
    return true;
  for (auto &c : parsed)
    if (c.remove || (!c.before.empty() && c.after.empty()) ||
        (!c.before.empty() && c.after.size() * 2 < c.before.size() &&
         c.before.size() >= 200))
      return true;
  return false;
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
                    const Json &changes, bool reviewed) {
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
  if (lock.n < 0 || flock(lock.n, LOCK_EX))
    fail("cannot lock workspace edits");
  Json snapshot = Json::array();
  for (auto &c : cs) {
    auto t = target(root_fd.n, c.path, false,
                    c.before.empty() && !c.expect_empty && !c.remove);
    c.original = load(t);
    if (c.expect_empty) {
      if (!c.original.exists || !c.original.text.empty())
        fail("expected existing empty file: " + c.path);
      c.result = c.after;
    } else if (c.before.empty()) {
      if (c.original.exists)
        fail("creation target already exists: " + c.path);
      if (c.remove)
        fail("invalid removal");
      c.result = c.after;
    } else {
      if (!c.original.exists)
        fail("edit target missing: " + c.path);
      auto pos = c.original.text.find(c.before);
      if (pos == std::string::npos ||
          c.original.text.find(c.before, pos + 1) != std::string::npos)
        fail("before text missing or not unique: " + c.path);
      if (c.remove) {
        if (c.original.text != c.before)
          fail("removal requires whole file");
      } else {
        c.result = c.original.text;
        c.result.replace(pos, c.before.size(), c.after);
        if (c.result.size() > max_file)
          fail("edited file too large");
      }
    }
    if (!reviewed && c.original.exists && c.original.text.size() >= 200 &&
        c.result.size() * 2 < c.original.text.size())
      fail("changes require review due to file truncation");
    snapshot.push_back({{"path", c.path},
                        {"existed", c.original.exists},
                        {"content", c.original.text},
                        {"mode", c.original.mode}});
  }
  auto snap = state / ("edit-" + random_id() + ".json");
  save(snap,
       Json{{"root", fs::absolute(root).string()}, {"files", snapshot}}.dump(),
       false);
  Json applied = Json::array();
  try {
    for (auto &c : cs) {
      auto t = target(root_fd.n, c.path, !c.original.exists);
      if (!same(c.original, load(t)))
        fail("workspace file changed since review: " + c.path);
      if (c.remove) {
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
          write_all(f.n, c.result);
          if (fchmod(f.n, c.original.mode) || fsync(f.n))
            fail("cannot sync edit file");
          if (!same(c.original, load(t)))
            fail("workspace file changed during edit: " + c.path);
          if (renameat2(t.parent.n, tmp.c_str(), t.parent.n, t.leaf.c_str(),
                        c.original.exists ? 0 : RENAME_NOREPLACE))
            fail("cannot publish edit: " + c.path);
        } catch (...) {
          unlinkat(t.parent.n, tmp.c_str(), 0);
          throw;
        }
      }
      applied.push_back(c.path);
    }
  } catch (const std::exception &e) {
    return {{"ok", false},
            {"applied", applied},
            {"snapshot", snap.string()},
            {"error", e.what()}};
  }
  return {{"ok", true}, {"applied", applied}, {"snapshot", snap.string()}};
}
Json shell(const fs::path &root, const std::string &command, int timeout) {
  if (command.empty() || command.size() > 32768 ||
      command.find('\0') != std::string::npos || timeout < 1 || timeout > 300)
    fail("invalid shell command or timeout");
  auto lowered = lower(command);
  for (const char *word :
       {"/dev/sd", "/dev/nvme", "/dev/mapper", "/dev/mem", "mkfs", "fdisk",
        "parted", "wipefs", "shutdown", "reboot", "poweroff", "systemctl",
        "mount ", "umount ", "rm -rf /", "rm -fr /"})
    if (lowered.find(word) != std::string::npos)
      fail("destructive device or OS command refused");
  auto rfd = rootfd(root);
  (void)rfd;
  auto absolute = fs::canonical(root);
  if (absolute == "/")
    fail("workspace root cannot be filesystem root");
  std::vector<std::string> args = {"bwrap",
                                   "--die-with-parent",
                                   "--new-session",
                                   "--unshare-all",
                                   "--clearenv",
                                   "--setenv",
                                   "PATH",
                                   "/usr/bin:/bin",
                                   "--setenv",
                                   "HOME",
                                   "/tmp",
                                   "--ro-bind",
                                   "/etc/alternatives",
                                   "/etc/alternatives",
                                   "--overlay-src",
                                   absolute.string(),
                                   "--tmp-overlay",
                                   "/work",
                                   "--chdir",
                                   "/work",
                                   "--proc",
                                   "/proc",
                                   "--dev",
                                   "/dev",
                                   "--tmpfs",
                                   "/tmp",
                                   "--ro-bind",
                                   "/usr",
                                   "/usr",
                                   "--symlink",
                                   "usr/bin",
                                   "/bin",
                                   "--symlink",
                                   "usr/lib",
                                   "/lib",
                                   "--symlink",
                                   "usr/lib64",
                                   "/lib64"};
  std::error_code ec;
  size_t count = 0;
  fs::recursive_directory_iterator it(absolute, fs::directory_options::none,
                                      ec),
      end;
  if (ec)
    fail("cannot inspect workspace for protected files");
  for (; it != end; it.increment(ec)) {
    if (ec)
      fail("cannot inspect workspace for protected files");
    if (++count > 200000)
      fail("workspace is too large to inspect safely");
    auto status = it->symlink_status(ec);
    if (ec)
      fail("cannot inspect workspace path");
    if (fs::is_symlink(status)) {
      it.disable_recursion_pending();
      continue;
    }
    if (!fs::is_directory(status) && !fs::is_regular_file(status))
      fail("workspace contains a special file that cannot be safely sandboxed");
    if (!protected_path(it->path().lexically_relative(absolute)))
      continue;
    auto rel = it->path().lexically_relative(absolute);
    auto dest = (fs::path("/work") / rel).string();
    if (fs::is_directory(status)) {
      args.insert(args.end(), {"--tmpfs", dest});
      it.disable_recursion_pending();
    } else if (fs::is_regular_file(status))
      args.insert(args.end(), {"--ro-bind", "/dev/null", dest});
    else
      fail("protected workspace path has unsupported type");
  }
  args.insert(args.end(), {"--", "/bin/sh", "-c", command});
  auto result = run(args, "", timeout, 128 * 1024);
  return {
      {"code", result.code}, {"stdout", result.out}, {"stderr", result.err}};
}
} // namespace mk
