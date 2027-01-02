#include "bridge.hpp"
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <fcntl.h>
#include <fstream>
#include <map>
#include <regex>
#include <set>
#include <signal.h>
#include <sstream>
#include <stdexcept>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
namespace mk {
namespace {
bool valid_message(const std::string &text) {
  // Each UTF-8 code point starts with exactly one non-continuation byte.
  return !text.empty() && text.size() <= 4 * 8000 && valid_utf8(text) &&
         std::count_if(text.begin(), text.end(), [](unsigned char c) {
           return (c & 0xc0) != 0x80;
         }) <= 8000;
}
long long wall() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}
long long awake() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}
struct TransientReadError : std::runtime_error {
  int errnum;
  TransientReadError(const char *msg, int code)
      : std::runtime_error(msg), errnum(code) {}
};
bool is_transient_errno(int code) noexcept {
  return code == EACCES || code == EAGAIN || code == EWOULDBLOCK ||
         code == EINTR || code == ENOENT;
}
std::string read_small(const fs::path &p, size_t limit = 65536) {
  int fd = open(p.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
  if (fd < 0) {
    const int saved = errno;
    if (is_transient_errno(saved))
      throw TransientReadError("cannot open bridge file", saved);
    throw std::runtime_error("cannot open bridge file");
  }
  struct stat st{};
  if (fstat(fd, &st)) {
    const int saved = errno;
    close(fd);
    if (is_transient_errno(saved))
      throw TransientReadError("cannot stat bridge file", saved);
    throw std::runtime_error("unsafe bridge file");
  }
  if (!S_ISREG(st.st_mode) || st.st_uid != getuid() ||
      static_cast<size_t>(st.st_size) > limit) {
    close(fd);
    throw std::runtime_error("unsafe bridge file");
  }
  std::string s;
  char buf[4096];
  ssize_t n;
  for (;;) {
    n = read(fd, buf, sizeof buf);
    if (n > 0) {
      if (static_cast<size_t>(n) > limit - s.size()) {
        close(fd);
        throw std::runtime_error("bridge file too large");
      }
      s.append(buf, n);
      continue;
    }
    if (n < 0 && errno == EINTR)
      continue;
    break;
  }
  const int saved = n < 0 ? errno : 0;
  close(fd);
  if (n < 0) {
    if (is_transient_errno(saved))
      throw TransientReadError("cannot read bridge file", saved);
    throw std::runtime_error("cannot read bridge file");
  }
  return s;
}
std::string proc_start(int pid) {
  std::ifstream f("/proc/" + std::to_string(pid) + "/stat");
  std::string s;
  std::getline(f, s);
  auto p = s.rfind(')');
  if (p == std::string::npos)
    return "";
  std::istringstream in(s.substr(p + 2));
  std::string v;
  for (int i = 0; i <= 19; i++)
    if (!(in >> v))
      return "";
  return v;
}
std::string boot_id() {
  std::ifstream f("/proc/sys/kernel/random/boot_id");
  std::string s;
  std::getline(f, s);
  return s;
}
bool id_ok(const std::string &id) {
  static const std::regex re("[a-z0-9-]{4,64}");
  return std::regex_match(id, re);
}
bool msg_ok(const std::string &id) {
  static const std::regex re("[0-9]{10,16}-[0-9a-f]{8}");
  return std::regex_match(id, re);
}
void safe_dir(const fs::path &p, bool create) {
  bool created = false;
  if (create) {
    created = mkdir(p.c_str(), 0700) == 0;
    if (!created && errno != EEXIST)
      throw std::runtime_error("cannot create bridge directory");
  }
  int fd = open(p.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  if (fd < 0)
    throw std::runtime_error("unsafe bridge directory");
  struct stat st{};
  if (fstat(fd, &st) || !S_ISDIR(st.st_mode) || st.st_uid != getuid()) {
    close(fd);
    throw std::runtime_error("unsafe bridge directory");
  }
  if ((st.st_mode & 077) != 0 && fchmod(fd, 0700)) {
    close(fd);
    throw std::runtime_error("cannot secure bridge directory");
  }
  close(fd);
  if (created) {
    auto parent =
        p.has_filename() ? p.parent_path() : p.parent_path().parent_path();
    int fd = open(parent.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0)
      throw std::runtime_error("cannot open parent of bridge directory");
    int result = fsync(fd);
    close(fd);
    if (result)
      throw std::runtime_error("cannot sync bridge directory creation");
  }
}
class InboxLock {
  int fd_;

public:
  explicit InboxLock(const fs::path &p)
      : fd_(open(p.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)) {
    if (fd_ < 0)
      throw std::runtime_error("cannot open bridge inbox");
    auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(5);
    for (;;) {
      if (flock(fd_, LOCK_EX | LOCK_NB) == 0)
        break;
      int err = errno;
      if (err == EINTR)
        continue;
      if (err != EWOULDBLOCK && err != EAGAIN) {
        close(fd_);
        throw std::runtime_error("cannot lock bridge inbox");
      }
      if (transport_cancelled() || std::chrono::steady_clock::now() >= deadline) {
        const bool was_cancelled = transport_cancelled();
        close(fd_);
        throw std::runtime_error(was_cancelled
                                     ? "Cancelled"
                                     : "timed out locking bridge inbox");
      }
      usleep(10000);
    }
  }
  InboxLock(const InboxLock &) = delete;
  InboxLock &operator=(const InboxLock &) = delete;
  ~InboxLock() { close(fd_); }
  void acknowledge(const fs::path &name) const {
    if (unlinkat(fd_, name.c_str(), 0) && errno != ENOENT)
      throw std::runtime_error("cannot acknowledge bridge message");
    if (fsync(fd_))
      throw std::runtime_error("cannot sync bridge acknowledgment");
  }
};
void atomic_write(const fs::path &dir, const std::string &name,
                  const Json &value) {
  safe_dir(dir, false);
  save(dir / name, value.dump(), true);
}
Json read_json(const fs::path &p) { return Json::parse(read_small(p)); }
bool live(const Json &r, const std::string &id) {
  try {
    if (!r.is_object() || r.value("v", 0) != 1 ||
        r.value("id", std::string()) != id || !id_ok(id))
      return false;
    if (!r.contains("pid") || !r["pid"].is_number_integer())
      return false;
    int pid = r["pid"].get<int>();
    if (pid <= 0 || (kill(pid, 0) < 0 && errno != EPERM))
      return false;
    if (r.value("procStart", std::string()) != proc_start(pid) ||
        proc_start(pid).empty())
      return false;
    auto boot = boot_id();
    if (!boot.empty() && r.value("boot", std::string()) != boot)
      return false;
    if (r.value("shared", false)) {
      auto t = r.value("awake", 0LL), age = awake() - t;
      if (!t || age > 7200000 || age < -60000)
        return false;
    }
    return true;
  } catch (...) {
    return false;
  }
}
std::string workspace(const fs::path &cwd) {
  auto r = run({"git", "-C", cwd.string(), "rev-parse", "--show-toplevel"}, "",
               5, 8192);
  std::error_code ec;
  if (r.code == 0 && !trim(r.out).empty()) {
    auto top = fs::canonical(trim(r.out), ec);
    if (!ec)
      return top.string();
  }
  auto resolved = fs::canonical(cwd, ec);
  return ec ? cwd.lexically_normal().string() : resolved.string();
}
} // namespace
Bridge::Bridge(const std::string &id, const fs::path &cwd)
    : id_(id), cwd_(fs::canonical(cwd).string()), start_(proc_start(getpid())),
      boot_(boot_id()), started_(wall()) {
  if (!std::regex_match(id_, std::regex("mk-[0-9a-f]{24}")) ||
      !fs::is_directory(cwd_) || start_.empty())
    throw std::runtime_error("invalid bridge identity or workspace");
  workspace_ = workspace(cwd_);
  std::string dir = env("YUNUSBRIDGE_DIR");
  if (dir.empty()) {
    dir = env("XDG_RUNTIME_DIR");
    base_ = dir.empty()
                ? fs::path("/tmp") / ("yunusbridge-" + std::to_string(getuid()))
                : fs::path(dir) / "yunusbridge";
  } else
    base_ = dir;
  if (!base_.is_absolute())
    throw std::runtime_error("bridge directory must be absolute");
  safe_dir(base_, true);
  safe_dir(base_ / "sessions", true);
  safe_dir(base_ / "inbox", true);
  auto existing = base_ / "sessions" / (id_ + ".json");
  if (fs::exists(existing)) {
    bool in_use = false;
    try {
      in_use = live(read_json(existing), id_);
    } catch (...) {
    }
    if (in_use)
      throw std::runtime_error("bridge identity already in use");
  }
  safe_dir(base_ / "inbox" / id_, true);
  heartbeat(true);
}
Bridge::~Bridge() { unregister(); }
void Bridge::unregister() noexcept {
  if (!registered_)
    return;
  try {
    auto p = base_ / "sessions" / (id_ + ".json");
    auto r = read_json(p);
    if (r.value("pid", 0) == getpid() &&
        r.value("procStart", std::string()) == start_)
      fs::remove(p);
    registered_ = false;
  } catch (...) {
  }
}
void Bridge::heartbeat(bool busy) {
  safe_dir(base_, false);
  safe_dir(base_ / "sessions", false);
  Json r = {{"v", 1},
            {"id", id_},
            {"harness", "makorin"},
            {"name", "makorin-" + id_.substr(id_.size() - 4)},
            {"workspace", workspace_},
            {"cwd", cwd_},
            {"pid", getpid()},
            {"procStart", start_},
            {"started", started_},
            {"heartbeat", wall()},
            {"awake", awake()},
            {"boot", boot_},
            {"status", busy ? "busy" : "idle"},
            {"wakes", false},
            {"shared", true}};
  atomic_write(base_ / "sessions", id_ + ".json", r);
  registered_ = true;
}
Json Bridge::peers() {
  safe_dir(base_, false);
  safe_dir(base_ / "sessions", false);
  Json out = Json::array();
  std::map<std::string, std::string> ws_cache;
  auto cached_workspace =
      [&](const std::string &peer_cwd) -> const std::string & {
    auto [it, inserted] = ws_cache.emplace(peer_cwd, std::string{});
    if (inserted)
      it->second = workspace(peer_cwd);
    return it->second;
  };
  for (auto &e : fs::directory_iterator(base_ / "sessions")) {
    try {
      auto file = e.path().filename().string();
      if (!file.ends_with(".json"))
        continue;
      auto id = file.substr(0, file.size() - 5);
      if (id == id_ || !id_ok(id))
        continue;
      auto r = read_json(e.path());
      if (!live(r, id) || r.value("workspace", std::string()) != workspace_ ||
          cached_workspace(r.at("cwd").get<std::string>()) != workspace_)
        continue;
      auto name = r.at("name").get<std::string>();
      auto harness = r.at("harness").get<std::string>();
      if (!std::regex_match(name, std::regex("[A-Za-z0-9._-]{1,64}")) ||
          !std::regex_match(harness, std::regex("[a-z][a-z0-9-]{1,31}")) ||
          !(r.value("status", std::string()) == "idle" ||
            r.value("status", std::string()) == "busy"))
        continue;
      if (harness == "basicpi")
        r["display"] = "Basic Pi";
      out.push_back(r);
    } catch (...) {
    }
  }
  return out;
}
bool Bridge::current(const Json &message) {
  if (!message.contains("coordination"))
    return true;
  const auto &c = message.at("coordination");
  static const std::set<std::string> types = {
      "INTENT",  "CLAIM",        "RELEASE", "QUESTION", "FINDING",
      "WARNING", "CHECK_RESULT", "HANDOFF", "ACK",      "SUPERSEDE"};
  if (!c.is_object() || !c.contains("version") ||
      !c.at("version").is_number_integer() || c.at("version") != 1 ||
      !c.contains("type") || !c.at("type").is_string() ||
      !types.contains(c.at("type").get<std::string>()) ||
      !c.contains("expires") || !c.at("expires").is_number_integer() ||
      c.at("expires").get<long long>() <= wall())
    return false;
  if (c.contains("replyTo"))
    return c.size() == 4 && c.at("replyTo").is_string() &&
           msg_ok(c.at("replyTo").get<std::string>());
  return c.size() == 3;
}
Json Bridge::send(const std::string &target, const std::string &text,
                  const Json &coordination) {
  if (target.empty() || !valid_message(text))
    throw std::runtime_error("invalid bridge target or message length");
  Json chosen;
  int matches = 0;
  for (auto &p : peers())
    if (p["id"] == target || p["name"] == target) {
      chosen = p;
      ++matches;
    }
  if (matches != 1)
    throw std::runtime_error("bridge target missing or ambiguous");
  auto peer = chosen["id"].get<std::string>();
  auto dir = base_ / "inbox" / peer;
  safe_dir(base_ / "inbox", false);
  safe_dir(dir, false);
  InboxLock claim(dir);
  size_t count = 0;
  for (auto &e : fs::directory_iterator(dir)) {
    // Count only what receive() can drain. A stray file must not fill the box.
    const auto name = e.path().filename().string();
    if (name.ends_with(".json") && msg_ok(name.substr(0, name.size() - 5)))
      ++count;
  }
  if (count >= 50)
    throw std::runtime_error("bridge inbox full");
  std::string mid = std::to_string(wall()) + "-" + random_id(4);
  Json from = {{"id", id_},
               {"name", "makorin-" + id_.substr(id_.size() - 4)},
               {"harness", "makorin"}};
  Json msg = {{"v", 1},
              {"id", mid},
              {"from", from},
              {"to", peer},
              {"workspace", workspace_},
              {"cwd", cwd_},
              {"text", text},
              {"sent", wall()}};
  if (!coordination.is_null()) {
    msg["coordination"] = coordination;
    if (!current(msg))
      throw std::invalid_argument("Invalid or expired coordination metadata");
  }
  // Verify peer liveness locally without spawning git under InboxLock.
  bool still = false;
  try {
    auto reg = read_json(base_ / "sessions" / (peer + ".json"));
    still = live(reg, peer) && reg.value("workspace", std::string()) == workspace_ &&
            reg["pid"] == chosen["pid"] &&
            reg["procStart"] == chosen["procStart"] &&
            reg["cwd"] == chosen["cwd"];
  } catch (...) {
  }
  if (!still)
    throw std::runtime_error("bridge peer changed");
  save(dir / (mid + ".json"), msg.dump());
  return msg;
}
void Bridge::receive(const std::function<void(const Json &)> &receipt) {
  auto dir = base_ / "inbox" / id_;
  safe_dir(base_, false);
  safe_dir(base_ / "inbox", false);
  safe_dir(dir, false);
  InboxLock claim(dir);
  std::vector<fs::path> paths;
  for (auto &e : fs::directory_iterator(dir)) {
    auto name = e.path().filename().string();
    if (name.ends_with(".json") && msg_ok(name.substr(0, name.size() - 5)))
      paths.push_back(e.path());
  }
  std::sort(paths.begin(), paths.end());
  size_t count = 0;
  for (const auto &p : paths) {
    if (count >= 50)
      break;
    Json msg;
    try {
      // A JSON encoder can escape one supplementary character as 12 bytes.
      const std::string raw = read_small(p, 128 * 1024);
      if (raw.empty()) {
        claim.acknowledge(p.filename());
        ++count;
        continue;
      }
      msg = Json::parse(raw);
      auto id = p.stem().string();
      if (!msg.is_object() || !msg.contains("text") ||
          !msg["text"].is_string() || !msg.contains("from") ||
          !msg["from"].is_object() || !msg["from"].contains("id") ||
          !msg["from"]["id"].is_string()) {
        claim.acknowledge(p.filename());
        ++count;
        continue;
      }
      const auto &text = msg["text"].get_ref<const std::string &>();
      if (msg.value("v", 0) != 1 || msg.value("id", std::string()) != id ||
          msg.value("to", std::string()) != id_ ||
          msg.value("workspace", std::string()) != workspace_ ||
          !id_ok(msg["from"]["id"].get<std::string>()) ||
          !valid_message(text)) {
        claim.acknowledge(p.filename());
        ++count;
        continue;
      }
    } catch (const TransientReadError &) {
      continue;
    } catch (const std::exception &) {
      claim.acknowledge(p.filename());
      ++count;
      continue;
    }
    // A failed receipt leaves the source in place. A process stop releases
    // the claim when the descriptor closes, including between receipt and ack.
    if (current(msg))
      receipt(msg);
    claim.acknowledge(p.filename());
    ++count;
  }
}
} // namespace mk
