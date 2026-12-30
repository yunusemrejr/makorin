#include "actions.hpp"
#include "protected.hpp"
#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <set>
#include <stdexcept>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/utsname.h>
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
  bool remove = false, expect_empty = false, whole_file = false;
  bool unchanged() const {
    return whole_file && !remove && (!before.empty() || expect_empty) &&
           before == after;
  }
  File original;
  std::string result;
};
std::vector<Change> parse(const Json &changes) {
  if (!changes.is_array() || changes.empty() || changes.size() > 100)
    fail("changes must be a nonempty array of at most 100 items");
  std::vector<Change> out;
  for (const auto &j : changes) {
    if (!j.is_object() || !j.contains("path") || !j.contains("before") ||
        !j.contains("after") || !j["path"].is_string() ||
        !j["before"].is_string() || !j["after"].is_string())
      fail("invalid change");
    Change c;
    c.path = j["path"].get<std::string>();
    components(c.path);
    c.path = fs::path(c.path).generic_string();
    c.before = j["before"].get<std::string>();
    c.after = j["after"].get<std::string>();
    if (j.contains("remove") && !j["remove"].is_boolean())
      fail("remove must be boolean");
    c.remove = j.value("remove", false);
    c.whole_file = j.value("whole_file", false);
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
  for (size_t i = 0; i < out.size(); ++i)
    for (size_t j = i + 1; j < out.size(); ++j)
      if (out[i].path == out[j].path &&
          (out[i].before.empty() || out[j].before.empty() || out[i].remove ||
           out[j].remove || out[i].whole_file || out[j].whole_file ||
           out[i].expect_empty || out[j].expect_empty))
        fail("duplicate change path with incompatible operations");
  return out;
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
  if (lock.n < 0 || flock(lock.n, LOCK_EX))
    fail("cannot lock workspace edits");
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
      std::vector<std::pair<size_t, const Change *>> patches;
      for (const auto &patch : cs) {
        if (patch.path != c.path)
          continue;
        auto pos = c.original.text.find(patch.before);
        if (pos == std::string::npos ||
            c.original.text.find(patch.before, pos + 1) != std::string::npos)
          fail("before text missing or not unique: " + c.path);
        patches.emplace_back(pos, &patch);
      }
      std::sort(patches.begin(), patches.end(),
                [](const auto &a, const auto &b) { return a.first < b.first; });
      for (size_t i = 1; i < patches.size(); ++i)
        if (patches[i - 1].first + patches[i - 1].second->before.size() >
            patches[i].first)
          fail("overlapping changes: " + c.path);
      if (c.remove) {
        if (c.original.text != c.before)
          fail("removal requires whole file");
      } else {
        size_t offset = 0;
        for (auto &[pos, patch] : patches) {
          c.result.append(c.original.text, offset, pos - offset);
          c.result += patch->after;
          if (c.result.size() > max_file)
            fail("edited file too large");
          offset = pos + patch->before.size();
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
          write_all(f.n, c.result);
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
  if (fs::path(saved.at("root").get<std::string>()).lexically_normal() != canonical_root ||
      !saved.at("files").is_array() || saved.at("files").size() > 100)
    fail("snapshot does not match workspace");
  return saved;
}
Json reconcile_edit(const fs::path &root, const fs::path &state,
                    const std::string &snapshot) {
  auto saved = load_edit(root, state, snapshot);
  auto root_fd = rootfd(fs::canonical(root));
  Json paths = Json::array();
  for (const auto &file : saved.at("files")) {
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
                          : actual.exists && actual.mode == mode &&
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
    size_t remaining = 65536;
    for (int i = 1; i < argc; ++i) {
      // Walk every directory by descriptor, including directories created by
      // the command. No path is reopened after checking it.
      auto t = target(work.n, argv[i]);
      auto output = load(t);
      if (!output.exists)
        fail("Missing named shell output");
      if (output.text.size() > remaining)
        fail("Generated data exceeds 64 KiB");
      remaining -= output.text.size();
      write_all(STDOUT_FILENO, output.text);
      write_all(STDOUT_FILENO, std::string(1, '\0'));
    }
    return 0;
  } catch (const std::exception &e) {
    dprintf(STDERR_FILENO, "Cannot capture output: %s\n", e.what());
    return 65;
  }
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
  auto lowered = lower(command);
  for (const char *word :
       {"/dev/sd", "/dev/nvme", "/dev/mapper", "/dev/mem", "mkfs", "fdisk",
        "parted", "wipefs", "shutdown", "reboot", "poweroff", "systemctl",
        "mount ", "umount ", "rm -rf /", "rm -fr /"})
    if (lowered.find(word) != std::string::npos)
      fail("destructive device or OS command refused");
  auto rfd = rootfd(root);
  constexpr size_t capture_limit = 65536;
  if (outputs.size() > 32)
    fail("at most 32 named shell outputs");
  std::set<fs::path> unique;
  std::vector<File> originals;
  size_t bytes = 0;
  for (const auto &path : outputs) {
    if (!unique.insert(path).second)
      fail("duplicate shell output");
    auto t = target(rfd.n, path, false, true);
    auto original = load(t);
    bytes += original.text.size();
    if (bytes > capture_limit)
      fail("shell outputs exceed 64 KiB of original text");
    originals.push_back(std::move(original));
  }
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
    auto toolchain =
        base / ".rustup/toolchains" /
        (std::string("stable-") + host.machine + "-unknown-linux-gnu");
    if (!base.empty() && fs::canonical(toolchain, rust_ec) == toolchain &&
        fs::is_regular_file(toolchain / "bin/cargo", rust_ec) &&
        fs::is_regular_file(toolchain / "bin/rustc", rust_ec)) {
      args.insert(args.end(),
                  {"--ro-bind", toolchain.string(), "/opt/rust", "--setenv",
                   "PATH", "/opt/rust/bin:/usr/bin:/bin", "--setenv",
                   "CARGO_HOME", "/tmp/cargo", "--dir", "/tmp/cargo/registry"});
      constexpr const char *registry = "index.crates.io-1949cf8c6b5b557f";
      for (const char *kind : {"index", "cache"}) {
        auto source = base / ".cargo/registry" / kind / registry;
        auto parent = std::string("/tmp/cargo/registry/") + kind;
        if (fs::is_directory(fs::symlink_status(source, rust_ec)) &&
            fs::canonical(source, rust_ec) == source) {
          args.insert(args.end(), {"--dir", parent, "--ro-bind",
                                   source.string(), parent + "/" + registry});
        }
      }
    }
  }
  std::error_code ec;
  size_t count = 0;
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
  if (!restore.empty()) {
    // Only the overlay process receives the preimage. The path and command
    // are separate arguments, and the test starts with stdin at EOF.
    args.insert(
        args.end(),
        {"--", "/bin/sh", "-c",
         R"SH(cat > "$1" && [ "$(stat -c %s -- "$1")" = "$2" ] || exit 125
exec /bin/sh -c "$3")SH",
         "makorin-control", restore, std::to_string(input.size()), command});
  } else if (outputs.empty())
    args.insert(args.end(), {"--", "/bin/sh", "-c", command});
  else {
    // The child sees only the disposable overlay. Pass filenames as argv,
    // never interpolate them into shell source. NUL separates text files.
    // Diagnostics use stderr so command output cannot be mistaken for a file.
    // Resolve our own executable before bubblewrap enters its PID namespace.
    auto binary = fs::read_symlink("/proc/self/exe").string();
    args.insert(
        args.end(),
        {"--ro-bind", binary, "/makorin-capture", "--", "/bin/sh", "-c",
         R"SH(/bin/sh -c "$1" >&2 || exit $?; shift; exec /makorin-capture "$@")SH",
         "makorin", command});
    args.insert(args.end(), outputs.begin(), outputs.end());
  }
  if (stopped())
    return cancelled();
  auto result = run(args, input, timeout, 128 * 1024, {}, monitor);
  if (!outputs.empty()) {
    Json changes = Json::array();
    if (result.code == 0) {
      if (result.out.size() > capture_limit + outputs.size())
        fail("shell outputs exceed 64 KiB of generated text");
      size_t start = 0;
      for (size_t i = 0; i < outputs.size(); ++i) {
        size_t end = result.out.find('\0', start);
        if (end == std::string::npos)
          fail("incomplete shell output");
        const auto after = result.out.substr(start, end - start);
        start = end + 1;
        const auto &before = originals[i];
        for (auto *text : {&before.text, &after}) {
          if (redact(*text) != *text ||
              text->find("PRIVATE KEY-----") != std::string::npos)
            fail("refusing potentially sensitive generated edit");
        }
        changes.push_back(
            {{"path", outputs[i]},
             {"before", before.text},
             {"after", after},
             {"whole_file", true},
             {"expect_empty", before.exists && before.text.empty()}});
      }
      if (start != result.out.size())
        fail("binary data in shell output");
      // Reject invalid UTF-8 before taking a snapshot or requesting review.
      (void)changes.dump();
    }
    return {{"code", result.code},
            {"diagnostics", result.err},
            {"changes", changes}};
  }
  Json response = {
      {"code", result.code}, {"stdout", result.out}, {"stderr", result.err}};
  if (result.end != Result::exited)
    response["termination"] =
        result.end == Result::cancelled ? "cancelled" : "timed out";
  return response;
}
Json shell(const fs::path &root, const std::string &command, int timeout,
           const std::vector<std::string> &outputs, RunMonitor *monitor) {
  return run_shell(root, command, timeout, outputs, monitor, {}, {});
}

Json regression_control(const fs::path &root, const fs::path &state,
                        const std::string &snapshot, const std::string &path,
                        const std::string &command, int timeout) {
  auto saved = load_edit(root, state, snapshot);
  for (const auto &file : saved.at("files")) {
    if (file.at("path") != path)
      continue;
    auto work = rootfd(root);
    auto t = target(work.n, path);
    auto current = load(t);
    if (!file.at("existed").get<bool>() || !current.exists ||
        file.at("after") != current.text || file.at("content") == current.text)
      fail("Control requires an unchanged, previously existing edited file");
    return run_shell(root, command, timeout, {}, nullptr, path,
                     file.at("content").get_ref<const std::string &>());
  }
  fail("Control path does not match the edit");
}
} // namespace mk
