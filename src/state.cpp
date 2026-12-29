#include "state.hpp"
#include <chrono>
#include <fcntl.h>
#include <fstream>
#include <regex>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/sysinfo.h>
#include <sys/utsname.h>
#include <unistd.h>
namespace mk {
using namespace std;
string dump(const Json &j, int indent) {
  return j.dump(indent, ' ', false, Json::error_handler_t::replace);
}
string clipped(string s, size_t n) {
  if (s.size() <= n)
    return s;
  auto a = n * 2 / 3, b = s.size() - n / 3;
  while (a && (s[a] & 0xc0) == 0x80)
    --a;
  while (b < s.size() && (s[b] & 0xc0) == 0x80)
    ++b;
  return s.substr(0, a) + "\n[… " + to_string(b - a) + " bytes omitted …]\n" +
         s.substr(b);
}
Json resources() {
  static mutex m;
  lock_guard guard(m);
  static unsigned long long previous = 0, idle = 0;
  static Json percent = nullptr;
  ifstream cpu("/proc/stat");
  string name;
  cpu >> name;
  unsigned long long sum = 0, wait = 0, v = 0;
  for (int i = 0; i < 8 && cpu >> v; i++) {
    sum += v;
    if (i == 3 || i == 4)
      wait += v;
  }
  if (previous && sum > previous && wait >= idle)
    percent = clamp(100 - int(100. * (wait - idle) / (sum - previous)), 0, 100);
  if (sum > previous) {
    previous = sum;
    idle = wait;
  }
  ifstream ram("/proc/meminfo");
  unsigned long long total = 0, available = 0;
  for (string line; getline(ram, line);) {
    istringstream in(line);
    in >> name >> v;
    if (name == "MemTotal:")
      total = v;
    if (name == "MemAvailable:") {
      available = v;
      break;
    }
  }
  auto disk = fs::space(fs::current_path());
  struct utsname os{};
  uname(&os);
  double load = 0;
  getloadavg(&load, 1);
  return {{"cpu_percent", percent},
          {"cores", sysconf(_SC_NPROCESSORS_ONLN)},
          {"load_1m", load},
          {"kernel", os.release},
          {"arch", os.machine},
          {"ram_used_mib", (total - available) / 1024},
          {"ram_total_mib", total / 1024},
          {"disk_free_mib", disk.available >> 20},
          {"disk_used_mib", (disk.capacity - disk.free) >> 20},
          {"disk_total_mib", disk.capacity >> 20}};
}
fs::path config_path() {
  return fs::path(env("XDG_CONFIG_HOME", env("HOME") + "/.config")) /
         "makorin/config.json";
}
Json configuration() {
  Json c = Json::object();
  auto p = config_path();
  if (fs::exists(p)) {
    c = Json::parse(read_file(p));
    if (!c.is_object())
      throw runtime_error("Expected a configuration object");
  }
  for (auto k : {"model", "sub_model", "decision_model", "embedding_model",
                 "review_model"})
    if (!c.contains(k))
      c[k] = string(k) == "model" ? "chatgpt/default" : "";
  if (!c.contains("mcp"))
    c["mcp"] = Json::object();
  if (!c["mcp"].is_object())
    throw runtime_error("Expected mcp object");
  return c;
}
fs::path workspace_state(const fs::path &root) {
  // A collision must fail closed. Never let a path hash grant another workspace
  // access.
  uint64_t h = 14695981039346656037ULL;
  for (unsigned char c : root.string()) {
    h ^= c;
    h *= 1099511628211ULL;
  }
  auto base = fs::path(env("XDG_STATE_HOME", env("HOME") + "/.local/state")) /
              "makorin";
  private_dir(base);
  auto dir = base / to_string(h);
  private_dir(dir);
  auto marker = dir / "workspace";
  if (!fs::exists(marker))
    try {
      save(marker, root.string());
    } catch (system_error &e) {
      if (e.code().value() != EEXIST)
        throw;
    }
  if (read_file(marker) != root.string())
    throw runtime_error("Workspace state conflict");
  return dir;
}
Json sessions(const fs::path &state) {
  vector<pair<fs::file_time_type, string>> files;
  for (auto &e : fs::directory_iterator(state))
    if (!e.is_symlink() && e.is_regular_file() &&
        e.path().extension() == ".jsonl")
      files.emplace_back(e.last_write_time(), e.path().stem());
  sort(files.rbegin(), files.rend());
  Json ids = Json::array();
  for (auto &[_, id] : files)
    ids.push_back(id);
  return ids;
}
static string validate(string id) {
  if (id.empty())
    return "mk-" + random_id();
  if (!regex_match(id, regex("mk-[0-9a-f]{24}")))
    throw invalid_argument("Invalid session ID");
  return id;
}
Journal::Journal(fs::path state, string session, const fs::path &root)
    : dir(state), id(validate(session)), path(dir / (id + ".jsonl")) {
  fd = open(path.c_str(),
            O_RDWR | O_APPEND | O_CLOEXEC | O_NOFOLLOW |
                (session.empty() ? O_CREAT | O_EXCL : 0),
            0600);
  if (fd < 0)
    throw system_error(errno, generic_category(),
                       "Session unavailable in " + root.string());
  try {
    if (flock(fd, LOCK_EX | LOCK_NB))
      throw runtime_error("Session already open");
    if (!session.empty()) {
      ifstream f(path);
      string line;
      off_t offset = 0;
      while (getline(f, line)) {
        // A hard stop can leave a torn final record. Preserve the fragment
        // privately.
        if (f.eof()) {
          save(dir / (id + "-" + random_id(3) + ".fragment"), line);
          if (ftruncate(fd, offset))
            throw runtime_error("Cannot recover journal");
          break;
        }
        auto e = Json::parse(line);
        if (!offset &&
            (e.at("data").at("cwd") != root.string() || e.at("session") != id))
          throw runtime_error("Wrong session or directory");
        fold(e);
        offset += line.size() + 1;
      }
      if (!offset || f.bad())
        throw runtime_error("Session unreadable");
    }
    event(session.empty() ? "start" : "resume",
          {{"cwd", root.string()}, {"resources", resources()}});
  } catch (...) {
    close(fd);
    throw;
  }
}
Journal::~Journal() {
  if (fd >= 0)
    close(fd);
}
static void add(Json &o, const string &k, double v = 1) {
  o[k] = o.value(k, 0.) + v;
}
void Journal::fold(const Json &e) {
  auto type = e.at("type").get<string>();
  auto &d = e.at("data");
  if (type == "models")
    models = d;
  if (type == "prompt") {
    pending = d.at("text");
    pending_goal = d.value("goal", false);
    add(totals, "turns");
  }
  if (type == "checkpoint") {
    history = d.at("messages");
    pending.clear();
    pending_goal = false;
  }
  if (type == "edit_applied")
    for (const auto &path : d.at("paths"))
      files.insert(path.get<string>());
  if (type == "compaction")
    add(totals, "compactions");
  if (type == "tool")
    add(totals, "tools");
  if (type == "failure")
    add(totals, "failures");
  if (type != "usage")
    return;
  auto role = d.at("role").get<string>(), model = d.at("model").get<string>();
  auto &u = d.at("usage");
  auto &bucket = totals["by_model"][model][role];
  if (bucket.is_null())
    bucket = Json::object();
  for (auto p : {&totals, &bucket}) {
    add(*p, "rounds");
    for (auto k : {"input", "output", "cached", "cost"})
      if (u.contains(k) && u[k].is_number())
        add(*p, k, u[k].get<double>());
      else
        add(*p, string(k) + "_unknown");
    if (model.starts_with("chatgpt/") || model.starts_with("gemini/"))
      add(*p, "subscription_calls");
    if (!u.contains("estimated_usd") &&
        (!u.contains("cost") || !u.at("cost").is_number()))
      add(*p, "unpriced");
    if (u.contains("estimated_usd"))
      add(*p, "estimated_usd", u.at("estimated_usd").get<double>());
    add(*p, "elapsed_ms", d.value("elapsed_ms", 0LL));
  }
  if (role == "main") {
    totals["last_context"] =
        u.contains("input") ? u.at("input") : Json(nullptr);
    totals["context_model"] = model;
  }
  if (u.contains("quota"))
    bucket["quota"] = u["quota"];
}
static void scrub(Json &j) {
  if (j.is_string())
    j = redact(j.get<string>());
  else if (j.is_structured())
    for (auto it = j.begin(); it != j.end(); ++it) {
      if (j.is_object() &&
          (it.key() == "api_key" || it.key() == "authorization" ||
           it.key() == "password" || it.key() == "access_token"))
        *it = "[redacted]";
      else
        scrub(*it);
    }
}
void Journal::event(string type, Json data) {
  scrub(data);
  lock_guard guard(lock);
  Json e = {{"v", 1},
            {"time_ms", now()},
            {"session", id},
            {"type", type},
            {"data", move(data)}};
  auto line = dump(e) + "\n";
  size_t pos = 0;
  while (pos < line.size()) {
    auto n = write(fd, line.data() + pos, line.size() - pos);
    if (n < 0 && errno == EINTR)
      continue;
    if (n <= 0)
      throw system_error(errno, generic_category(), "journal");
    pos += n;
  }
  if (fdatasync(fd))
    throw system_error(errno, generic_category(), "sync journal");
  fold(e);
}
Json Journal::stats() const {
  lock_guard guard(lock);
  return totals;
}
void Journal::export_log(const fs::path &dest) const {
  lock_guard guard(lock);
  save(dest, read_file(path, 256ULL << 20));
}
string Journal::recall(const string &q, size_t limit) const {
  lock_guard guard(lock);
  string result;
  int count = 0;
  auto ids = sessions(dir);
  for (string key : ids) {
    if (++count > 12)
      break;
    auto p = dir / (key + ".jsonl");
    ifstream f(p);
    if (!f)
      continue;
    if (fs::file_size(p) > 2097152) {
      f.seekg(-2097152, ios::end);
      string part;
      getline(f, part);
    }
    string line, found;
    while (getline(f, line)) {
      if (line.find(q) == string::npos)
        continue;
      auto e = Json::parse(line, nullptr, false);
      if (e.is_discarded())
        continue;
      auto t = e.value("type", "");
      if (t == "note" || t == "summary" ||
          (!q.empty() && (t == "tool" || t == "failure" || t == "prompt")))
        found += key + " " + t + " " + clipped(dump(e["data"]), 900) + "\n";
    }
    if (found.size() > limit)
      found = found.substr(found.size() - limit);
    result += found;
    if (result.size() >= limit)
      break;
  }
  return clipped(result, limit);
}
} // namespace mk
