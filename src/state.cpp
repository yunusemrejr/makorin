#include "state.hpp"
#include <chrono>
#include <fcntl.h>
#include <fstream>
#include <iomanip>
#include <sstream>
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
static bool session_id(const string &id) {
  return id.size() == 27 && id.starts_with("mk-") &&
         id.find_first_not_of("0123456789abcdef", 3) == string::npos;
}
Json sessions(const fs::path &state) {
  vector<pair<fs::file_time_type, string>> files;
  for (auto &e : fs::directory_iterator(state)) {
    if (e.is_symlink() || !e.is_regular_file() ||
        e.path().extension() != ".jsonl" ||
        !session_id(e.path().stem().string()))
      continue;
    // A crash during creation can leave a partial first record. Keep its bytes
    // for inspection without advertising an ID that cannot be resumed.
    ifstream in(e.path());
    string header;
    if (!getline(in, header) || in.eof())
      continue;
    auto start = Json::parse(header, nullptr, false);
    if (!start.is_object() || start["type"] != "start" ||
        start["session"] != e.path().stem().string())
      continue;
    files.emplace_back(e.last_write_time(), e.path().stem());
  }
  sort(files.rbegin(), files.rend());
  Json ids = Json::array();
  for (auto &[_, id] : files)
    ids.push_back(id);
  return ids;
}
static string validate(string id) {
  if (id.empty())
    return "mk-" + random_id();
  if (!session_id(id))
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
        if (e.at("session") != id || e.at("v") != 1 ||
            (!offset && (e.at("type") != "start" ||
                         e.at("data").at("cwd") != root.string())))
          throw runtime_error("Wrong journal version, session or directory");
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
  if (type == "checkpoint" || type == "checkpoint_delta") {
    const auto &messages = d.at("messages");
    if (!messages.is_array())
      throw runtime_error("Invalid checkpoint messages");
    if (type == "checkpoint") {
      history = messages;
    } else {
      if (history.empty() || d.at("base") != history.size())
        throw runtime_error("Broken checkpoint chain");
      history.insert(history.end(), messages.begin(), messages.end());
    }
    pending.clear();
    pending_goal = false;
  }
  if (type == "edit_applied")
    for (const auto &path : d.at("paths"))
      files.insert(path.get<string>());
  if (type == "compaction")
    add(totals, "compactions");
  if (type == "tool") {
    add(totals, "tools");
    if (d.contains("result") && d["result"].is_object()) {
      const auto &r = d["result"];
      if (r.contains("error") ||
          (r.contains("isError") && r["isError"] == true) ||
          (r.contains("ok") && r["ok"] == false) ||
          (d.value("tool", "") == "shell" && r.contains("code") &&
           r["code"] != 0))
        add(totals, "tool_failures");
    }
  }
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
    // Only paired counts belong in a hit rate. An embedding or a provider
    // with no cache telemetry must not silently dilute another model's rate.
    if (u.contains("input") && u.contains("cached") &&
        u.at("input").is_number() && u.at("cached").is_number() &&
        u.at("input") >= u.at("cached") && u.at("cached") >= 0) {
      add(*p, "cache_input", u.at("input").get<double>());
      add(*p, "cache_hits", u.at("cached").get<double>());
    } else
      add(*p, "cache_incomplete");
    const bool subscription =
        model.starts_with("chatgpt/") || model.starts_with("gemini/");
    if (subscription)
      add(*p, "subscription_calls");
    if (!subscription && !u.contains("estimated_usd") &&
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
void Journal::checkpoint(const Json &messages) {
  // Compare against the exact redacted prefix. Compaction and changed system
  // instructions naturally start a fresh baseline. A torn append can only
  // discard the pending turn, never part of its predecessor.
  if (!history.empty() && messages.size() >= history.size() &&
      equal(history.begin(), history.end(), messages.begin())) {
    Json delta = Json::array();
    delta.insert(delta.end(), messages.begin() + history.size(),
                 messages.end());
    event("checkpoint_delta",
          {{"base", history.size()}, {"messages", move(delta)}});
  } else {
    event("checkpoint", {{"messages", messages}});
  }
}
Json Journal::stats() const {
  lock_guard guard(lock);
  return totals;
}
void Journal::export_log(const fs::path &dest) const {
  lock_guard guard(lock);
  save(dest, read_file(path, 256ULL << 20));
}
// Session browsing must never replay tools or open another writer's journal
// for recovery. Bound each read and ignore an incomplete last line.
static string journal_tail(const fs::path &path, size_t budget) {
  ifstream f(path, ios::binary | ios::ate);
  if (!f || f.tellg() <= 0)
    return {};
  auto size = static_cast<size_t>(f.tellg());
  auto bytes = min(size, budget);
  f.seekg(size - bytes);
  string tail(bytes, '\0');
  if (!f.read(tail.data(), bytes))
    return {};
  auto end = tail.rfind('\n');
  if (end == string::npos)
    return {};
  tail.resize(end + 1);
  if (size > bytes)
    tail.erase(0, tail.find('\n') + 1);
  return tail;
}

static bool valid_row(const Json &e, const string &id) {
  return e.is_object() && e.contains("session") && e["session"] == id &&
         e.contains("type") && e["type"].is_string() && e.contains("data") &&
         e["data"].is_object();
}

// Read in reverse until the last request is known. Keep one block and at
// most one split record in memory. Tool results may be much larger than the
// preview, so use their event suffix to skip deserializing unrelated data.
static pair<string, bool> last_request(const fs::path &path, const string &id) {
  ifstream in(path, ios::binary | ios::ate);
  if (!in || in.tellg() <= 0)
    return {};
  auto offset = static_cast<size_t>(in.tellg());
  constexpr size_t block = 64 * 1024;
  string fragment, note;
  bool complete = false, have_end = false;
  while (offset) {
    auto bytes = min(offset, block);
    offset -= bytes;
    in.seekg(offset);
    string chunk(bytes, '\0');
    if (!in.read(chunk.data(), bytes))
      break;
    // Process only newline-terminated records, just like journal replay.
    size_t end = chunk.size();
    while (end) {
      auto sep = chunk.rfind('\n', end - 1);
      size_t start = sep == string::npos ? 0 : sep + 1;
      if (have_end) {
        string_view part(chunk.data() + start, end - start);
        // A prompt can contain 65,536 escaped control characters. Retaining
        // the last 512 KiB also preserves the type of a larger checkpoint.
        if (fragment.size() < 512 * 1024)
          fragment.insert(0, part);
        if (start || offset == 0) {
          auto type = fragment.rfind("\"type\":");
          if (type != string::npos) {
            string_view suffix(fragment.data() + type, fragment.size() - type);
            if (suffix.starts_with("\"type\":\"checkpoint\"") ||
                suffix.starts_with("\"type\":\"checkpoint_delta\""))
              complete = true;
            else if (suffix.starts_with("\"type\":\"prompt\"") ||
                     suffix.starts_with("\"type\":\"note\"") ||
                     suffix.starts_with("\"type\":\"summary\"")) {
              auto row = Json::parse(fragment, nullptr, false);
              if (valid_row(row, id)) {
                auto &d = row["data"];
                if (row["type"] == "prompt" && d["text"].is_string())
                  return {d["text"].get<string>(), !complete};
                if (row["type"] == "summary" && complete &&
                    d["request"].is_string())
                  return {d["request"].get<string>(), false};
                if (note.empty() && row["type"] == "note" &&
                    d["text"].is_string())
                  note = d["text"];
              }
            }
          }
          fragment.clear();
        }
      }
      if (!start)
        break;
      have_end = true;
      end = sep;
      // A newline at a block boundary starts the preceding record in the
      // next block, even when no bytes remain here.
    }
  }
  return {note, false};
}
string session_list(const fs::path &state) {
  ostringstream out;
  auto ids = sessions(state);
  if (ids.empty())
    return "No saved sessions in this workspace.\n";
  for (const string id : ids) {
    const auto path = state / (id + ".jsonl");
    auto [preview, pending] = last_request(path, id);
    auto stamp = fs::file_time_type::clock::to_sys(fs::last_write_time(path));
    auto t = chrono::system_clock::to_time_t(stamp);
    tm date{};
    localtime_r(&t, &date);
    replace(preview.begin(), preview.end(), '\n', ' ');
    replace(preview.begin(), preview.end(), '\t', ' ');
    out << "  " << put_time(&date, "%Y-%m-%d %H:%M");
    if (pending)
      out << "  unfinished";
    preview = safe(redact(preview));
    if (preview.size() > 100) {
      size_t keep = 100;
      while (keep && (preview[keep] & 0xc0) == 0x80)
        --keep;
      preview.resize(keep);
      preview += "…";
    }
    if (!preview.empty())
      out << "  " << preview;
    out << "\n  makorin resume " << id << "\n";
  }
  return out.str();
}

string Journal::recall(const string &q, size_t limit, Recall scope) const {
  lock_guard guard(lock);
  string result;
  auto ids = sessions(dir);
  int count = 0;
  for (const string key : ids) {
    if (++count > 12)
      break;
    auto tail = journal_tail(dir / (key + ".jsonl"), 2097152);
    // Prefer the latest receipts. Stop before old, verbose tool outputs can
    // displace a recent error or final note from the available context.
    size_t end = tail.size();
    while (end > 0) {
      size_t start = end > 1 ? tail.rfind('\n', end - 2) : string::npos;
      start = start == string::npos ? 0 : start + 1;
      string_view line(tail.data() + start, end - start - 1);
      end = start;
      auto e = Json::parse(line, nullptr, false);
      if (!valid_row(e, key))
        continue;
      auto type = e.at("type").get<string>();
      const bool context = type == "note" || type == "summary";
      const bool audit = type == "prompt" || type == "call" || type == "tool" ||
                         type == "failure" || type == "edit_applied" ||
                         type == "review" || type == "assignment" ||
                         type == "command";
      if (scope == Recall::notes
              ? type != "note"
              : !(context ||
                  (audit && (scope == Recall::history || !q.empty()))))
        continue;
      auto &d = e["data"];
      if (type == "command" && (d.value("name", "") == "/history" ||
                                d.value("name", "") == "/notes"))
        continue;
      auto data = dump(d);
      if (!q.empty() && data.find(q) == string::npos &&
          type.find(q) == string::npos)
        continue;
      result += key + " " + type + " " + clipped(data, 900) + "\n";
      if (result.size() >= limit)
        return clipped(result, limit);
    }
  }
  return result;
}
} // namespace mk
