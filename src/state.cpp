#include "state.hpp"
#include "version.hpp"
#include "raii.hpp"
#include "supervision.hpp"
#include "bridge.hpp"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <fcntl.h>
#include <fstream>
#include <iomanip>
#include <iterator>
#include <optional>
#include <sstream>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/sysinfo.h>
#include <sys/utsname.h>
#include <tuple>
#include <unistd.h>
#include <utility>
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
  error_code disk_ec;
  auto cwd_path = fs::current_path(disk_ec);
  fs::space_info disk{0, 0, 0};
  if (!disk_ec)
    disk = fs::space(cwd_path, disk_ec);
  if (disk_ec)
    disk = {0, 0, 0};
  struct utsname os{};
  uname(&os);
  double load = 0;
  getloadavg(&load, 1);
  return {{"harness", "Makorin"}, {"version", MAKORIN_VERSION},
          {"revision", MAKORIN_REVISION},
          {"unix_time_ms", now()}, {"cpu_percent", percent},
          {"cores", sysconf(_SC_NPROCESSORS_ONLN)},
          {"load_1m", load},
          {"kernel", os.release},
          {"arch", os.machine},
          {"ram_used_mib", (total - available) / 1024},
          {"ram_total_mib", total / 1024},
          {"disk_free_mib", disk.available >> 20},
          {"disk_used_mib",
           disk.capacity >= disk.free ? (disk.capacity - disk.free) >> 20 : 0},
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
  bool new_base = !fs::exists(base);
  private_dir(base);
  auto dir = base / to_string(h);
  private_dir(dir);
  auto marker = dir / "workspace";
  if (!fs::exists(marker))
    try {
      save(marker, root.string());
      sync_dir_path(base);
      if (new_base)
        sync_dir_path(fs::canonical(base).parent_path());
    } catch (system_error &e) {
      if (e.code().value() != EEXIST)
        throw;
    }
  if (read_file(marker) != root.string())
    throw runtime_error("Workspace state conflict");
  return dir;
}
bool session_id(const string &id) {
  return id.size() == 27 && id.starts_with("mk-") &&
         id.find_first_not_of("0123456789abcdef", 3) == string::npos;
}
string resolve_session_id(const fs::path &state, const string &prefix) {
  if (prefix.empty()) {
    const auto ids = sessions(state);
    if (ids.empty())
      throw runtime_error("No session found");
    return ids.front().get<string>();
  }
  if (session_id(prefix)) {
    error_code ec;
    const auto st = fs::symlink_status(state / (prefix + ".jsonl"), ec);
    if (!ec && fs::is_regular_file(st))
      return prefix;
  }
  if (prefix.size() > 64 ||
      !all_of(prefix.begin(), prefix.end(), [](unsigned char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
               (c >= '0' && c <= '9') || c == '_' || c == '-';
      }))
    throw invalid_argument("Invalid session prefix: " + prefix);
  vector<string> matches;
  for (const auto &entry : sessions(state)) {
    const auto id = entry.get<string>();
    if (id.starts_with(prefix))
      matches.push_back(id);
  }
  if (matches.empty())
    throw runtime_error("No session matching prefix: " + prefix);
  if (matches.size() > 1)
    throw runtime_error("Ambiguous session prefix: " + prefix + " (" +
                        to_string(matches.size()) + " matches)");
  return matches.front();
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
          save(dir / (id + "-" + random_id(6) + ".fragment"), line);
          if (!offset || ftruncate(fd, offset) || fdatasync(fd))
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
          {{"cwd", root.string()},
           {"version", MAKORIN_VERSION},
           {"revision", MAKORIN_REVISION},
           {"resources", resources()}});
    if (session.empty())
      sync_dir_path(dir);
  } catch (...) {
    close(fd);
    throw;
  }
}
Journal::~Journal() {
  if (fd >= 0)
    close(fd);
}
Json Journal::snapshot_directive_reads(const string &agent, const string &role) const {
  lock_guard guard(lock);
  if (agent.empty())
    return directive_reads;
  // A long session may have hundreds of finished workers. Copy only the
  // current agent's records on the inference path.
  Json view = Json::object();
  if (directive_reads.contains(agent))
    view[agent] = directive_reads.at(agent);
  for (auto key : {"_states", "_counts"}) {
    const auto &id = string_view(key) == "_counts" ? role : agent;
    auto entries = directive_reads.find(key);
    if (entries != directive_reads.end() && entries->contains(id))
      view[key][id] = entries->at(id);
  }
  return view;
}
Json Journal::directive_state(const string &agent) const {
  lock_guard guard(lock);
  const string key = agent.empty() ? "main" : agent;
  Json out = {{"agent", key},
              {"index_reviewed", false},
              {"index_digest", ""},
              {"entries", Json::object()},
              {"reads", Json::object()}};
  if (auto it = directive_index_state.find(key);
      it != directive_index_state.end() && it->is_object()) {
    out["index_reviewed"] = it->value("index_reviewed", false);
    out["index_digest"] = it->value("index_digest", string{});
    if (it->contains("entries") && it->at("entries").is_object())
      out["entries"] = it->at("entries");
  }
  if (auto it = directive_reads.find(key);
      it != directive_reads.end() && it->is_object()) {
    out["reads"] = *it;
  }
  if (auto sit = directive_reads.find("_states");
      sit != directive_reads.end() && sit->is_object() &&
      sit->contains(key) && sit->at(key).is_object()) {
    out["manifest"] = sit->at(key);
  }
  return out;
}
Json Journal::snapshot_history() const {
  lock_guard guard(lock);
  return history;
}
Json Journal::snapshot_models() const {
  lock_guard guard(lock);
  return models;
}
std::string Journal::snapshot_pending() const {
  lock_guard guard(lock);
  return pending;
}
bool Journal::snapshot_pending_goal() const {
  lock_guard guard(lock);
  return pending_goal;
}
std::string Journal::snapshot_work_mode() const {
  lock_guard guard(lock);
  return work_mode;
}
std::string Journal::snapshot_agent_profile() const {
  lock_guard guard(lock);
  return agent_profile;
}
Json Journal::snapshot_todos() const {
  lock_guard guard(lock);
  return todos;
}
std::set<std::string> Journal::snapshot_files() const {
  lock_guard guard(lock);
  return files;
}
static void add(Json &o, const string &k, double v = 1) {
  double next = o.value(k, 0.) + v;
  if (isfinite(next))
    o[k] = next;
}
static bool nonnegative(const Json &o, const char *key) {
  auto it = o.find(key);
  return it != o.end() && it->is_number() && isfinite(it->get<double>()) &&
         it->get<double>() >= 0;
}
static void include(Json &list, const Json &value) {
  if (find(list.begin(), list.end(), value) == list.end())
    list.push_back(value);
}
static void remove(Json &list, const Json &value) {
  auto it = find(list.begin(), list.end(), value);
  if (it != list.end())
    list.erase(it);
}
static Json mail_key(const Json &mail) {
  return Json::array({redact(mail.at("workspace").get<string>()), mail.at("to"),
                      mail.at("id")});
}
void Journal::refresh_pending() {
  auto newest = max_element(
      requests.begin(), requests.end(), [](const auto &a, const auto &b) {
        return a.second.at("sequence") < b.second.at("sequence");
      });
  pending =
      newest == requests.end() ? "" : newest->second.at("text").get<string>();
  pending_goal =
      newest != requests.end() && newest->second.at("goal").get<bool>();
}
void Journal::fold(const Json &e) {
  supervise(monitor,e);
  auto type = e.at("type").get<string>();
  auto &d = e.at("data");
  if (type == "directive_read" && d.is_object() && d.contains("agent") && d.contains("name") && d.contains("digest") && d["agent"].is_string() && d["name"].is_string() && d["digest"].is_string())
    directive_reads[d["agent"].get<string>()][d["name"].get<string>()] = d["digest"];
  if (type == "directive_state" && d.is_object() && d.contains("agent") && d["agent"].is_string())
    directive_reads["_states"][d["agent"].get<string>()] = d;
  if (type == "directive_index" && d.is_object()) {
    const string agent = (d.contains("agent") && d["agent"].is_string() &&
                          !d["agent"].get_ref<const string &>().empty())
                             ? d["agent"].get<string>()
                             : "main";
    Json idx = Json::object();
    idx["index_reviewed"] = d.value("index_reviewed", true);
    if (d.contains("index_digest") && d["index_digest"].is_string())
      idx["index_digest"] = d["index_digest"];
    else if (d.contains("digest") && d["digest"].is_string())
      idx["index_digest"] = d["digest"];
    else
      idx["index_digest"] = "";
    if (d.contains("entries") && d["entries"].is_object())
      idx["entries"] = d["entries"];
    else
      idx["entries"] = Json::object();
    directive_index_state[agent] = std::move(idx);
  }
  if (type == "request") {
    add(totals, "model_requests");
    if (d.is_object() && d.contains("role") && d["role"].is_string()) {
      auto &counter = directive_reads["_counts"][d["role"].get<string>()];
      if (!counter.is_object()) counter = Json::object();
      add(counter, "count");
    }
  }
  if (type == "supervision" && d.contains("advice") &&
      d.at("advice").is_object()) {
    if (d.value("cache", "") == "hit")
      add(totals, "decision_reuses");
    else
      add(totals, "decisions", d.at("advice").size());
  }
  if (type == "models")
    models = d;
  if (type == "mode_changed" && d.is_object()) {
    auto m = d.value("mode", std::string("build"));
    work_mode = (m == "plan") ? "plan" : "build";
  }
  if (type == "agent_changed" && d.is_object()) {
    auto a = d.value("agent", std::string("default"));
    agent_profile = a.empty() ? "default" : a;
  }
  if (type == "todos" && d.is_object() && d.contains("todos") &&
      d.at("todos").is_array()) {
    todos = d.at("todos");
  }
  if (type == "compact")
    monitor["last_compact"] = d.is_object() ? d : Json::object();
  if (type == "mcp_frozen" && d.is_object() && d.contains("tools") &&
      d.at("tools").is_object()) {
    if (!monitor.contains("mcp_frozen") || !monitor["mcp_frozen"].is_object())
      monitor["mcp_frozen"] = Json::object();
    for (const auto &[k, v] : d.at("tools").items())
      if (v.is_string())
        monitor["mcp_frozen"][k] = v;
  }
  if (type == "goal" && d.is_object()) {
    if (d.contains("status") && d["status"].is_string() &&
        d["status"] == "cleared") {
      pending_goal = false;
      monitor["goal"] = d;
    } else {
      if (!monitor.contains("goal") || !monitor["goal"].is_object())
        monitor["goal"] = Json::object();
      for (const auto &[k, v] : d.items())
        monitor["goal"][k] = v;
    }
  }
  if (type == "prompt") {
    ++attempt;
    active_request = d.value("id", "legacy-" + to_string(attempt));
    if (!requests.contains(active_request)) {
      requests[active_request] = {
          {"id", active_request},           {"text", d.at("text")},
          {"goal", d.value("goal", false)}, {"sequence", attempt},
          {"paths", Json::array()},         {"snapshots", Json::array()},
          {"intents", Json::array()},       {"edits", Json::array()},
          {"outstanding", Json::array()},   {"effects", Json::array()},
          {"evidence", Json::object()}};
    }
    if (d.contains("goal_options") && d.at("goal_options").is_object())
      requests.at(active_request)["goal_options"] = d.at("goal_options");
    auto goal = monitor.value("goal", Json::object());
    auto parent = goal.value("id", "");
    if (!parent.empty() && parent != active_request &&
        requests.contains(parent) && d.value("goal", false) &&
        !d.value("goal_start", false) && !d.value("retry", false) &&
        continuation_prompt(d.at("text")))
      requests[active_request]["continuation_of"] = parent;
    refresh_pending();
    add(totals, "turns");
  }
  if (type == "retry" && d.contains("joined") && d.at("joined").is_array() &&
      d.contains("id") && d.at("id").is_string()) {
    auto parent = d.at("id").get<string>();
    for (const auto &joined_id : d.at("joined")) {
      if (!joined_id.is_string())
        continue;
      const string child = joined_id.get<string>();
      if (!requests.contains(parent) || !requests.contains(child) ||
          requests.at(child).value("continuation_of", "") != parent)
        continue;
      auto &target = requests.at(parent);
      auto &source = requests.at(child);
      for (auto key :
           {"paths", "snapshots", "intents", "edits", "outstanding", "effects"})
        for (auto &item : source.at(key))
          include(target[key], item);
      if (source.contains("recovered"))
        for (const auto &[path, refs] : source.at("recovered").items())
          target["recovered"][path] = refs;
      auto &evidence = target["evidence"];
      auto &other = source["evidence"];
      if (other.contains("failures")) {
        if (!evidence.contains("failures"))
          evidence["failures"] = Json::object();
        evidence["failures"].update(other.at("failures"));
      }
      for (auto &effect : other.value("effects", Json::array()))
        include(evidence["effects"], effect);
      requests.erase(child);
      if (active_request == child)
        active_request = parent;
    }
    refresh_pending();
  }
  const string request_id = e.value("request_id", active_request);
  if (type == "abandon" || type == "checkpoint" || type == "checkpoint_delta") {
    auto finished = type == "abandon" ? d.at("id").get<string>() : request_id;
    // A checkpoint can preserve conversation state while the request still
    // has work left to reconcile or verify.
    if (type == "abandon" || d.value("complete", true)) {
      requests.erase(finished);
      if (active_request == finished)
        active_request.clear();
      refresh_pending();
    }
  }
  if (type == "checkpoint" || type == "checkpoint_delta") {
    const auto &messages = d.at("messages");
    if (!messages.is_array())
      throw runtime_error("Invalid checkpoint messages");
    if (type == "checkpoint") {
      history = messages;
    } else {
      if (history.empty() || !d.contains("base") ||
          !d.at("base").is_number_unsigned() ||
          d.at("base").get<size_t>() != history.size())
        throw runtime_error("Broken checkpoint chain");
      history.insert(history.end(), messages.begin(), messages.end());
    }
  }
  if (type == "mail_receipt") {
    auto [it, inserted] = mail_receipts.try_emplace(mail_key(d), d);
    if (inserted)
      pending_mail_keys.push_back(it->first);
  }
  if ((type == "mail_processed" || type == "checkpoint" ||
       type == "checkpoint_delta") &&
      d.contains("processed_mail")) {
    const auto &keys = d.at("processed_mail");
    for (const auto &key : keys) {
      auto it = mail_receipts.find(key);
      if (it != mail_receipts.end())
        it->second = nullptr;
    }
    if (!keys.empty())
      erase_if(pending_mail_keys, [&](const auto &key) {
        return mail_receipts.at(key).is_null();
      });
  }
  auto request = requests.find(request_id);
  if (request != requests.end()) {
    auto &state = request->second;
    if (type == "steering") {
      state["text"] =
          state.at("text").get<string>() + "\n\n" + d.at("text").get<string>();
      refresh_pending();
    } else if (type == "evidence") {
      auto known = state["evidence"].value("effects", Json::array());
      auto known_failures = state["evidence"].value("failures", Json::object());
      if (!known_failures.is_object())
        known_failures = Json::object();
      auto next = d;
      // Older journals repeat the whole list in every event.
      if (!next.contains("effects")) {
        for (auto &effect : next.value("effects_added", Json::array()))
          known.push_back(effect);
        next["effects"] = std::move(known);
      }
      next.erase("effects_added");
      if (!next.contains("failures")) {
        if (next.contains("failures_added") &&
            next.at("failures_added").is_object()) {
          for (const auto &[id, val] : next.at("failures_added").items())
            known_failures[id] = val;
        }
        if (next.contains("failures_removed") &&
            next.at("failures_removed").is_array()) {
          for (const auto &id : next.at("failures_removed"))
            if (id.is_string())
              known_failures.erase(id.get_ref<const string &>());
        }
        next["failures"] = std::move(known_failures);
      }
      next.erase("failures_added");
      next.erase("failures_removed");
      state["evidence"] = std::move(next);
    } else if (type == "git_recovered") {
      for (const auto &[path, refs] : d.at("files").items()) {
        include(state["paths"], path);
        state["recovered"][path] = refs;
      }
    } else if (type == "git_commit") {
      state["git_commit"] = d;
    } else if (type == "turn_outcome") {
      state["outcome"] = d;
    } else if (type == "call") {
      // The first journal format placed the ID inside the call object.
      auto call = d;
      if (!call.contains("id") && d.contains("call") &&
          d.at("call").is_object() && d.at("call").contains("id"))
        call["id"] = d.at("call").at("id");
      if (call.contains("id") && call.at("id").is_string())
        state["outstanding"].push_back(std::move(call));
    } else if ((type == "mcp_dispatch" || type == "peer_dispatch") &&
               d.contains("id") && d.value("source", "") != "routing") {
      for (auto &pending : state["outstanding"])
        if (pending["id"] == d["id"] &&
            pending.value("role", "") == d.value("role", "")) {
          pending["dispatched"] = true;
          break;
        }
    } else if (type == "tool" && d.contains("id") && d.at("id").is_string()) {
      auto &pending = state["outstanding"];
      auto call = find_if(pending.begin(), pending.end(), [&](const auto &c) {
        return c.contains("id") && c.at("id") == d.at("id") &&
               c.value("role", "") == d.value("role", "");
      });
      if (call != pending.end()) {
        auto tool = d.value("tool", "");
        if ((tool == "send_peer" || tool == "mcp_call") &&
            (!call->value("tracks_dispatch", false) ||
             call->value("dispatched", false)) &&
            call->contains("call") && call->at("call").is_object()) {
          auto effect = Json{{"id", d.at("id")},
                             {"tool", tool},
                             {"role", d.value("role", "")}};
          const Json args = call->at("call").contains("args") &&
                                    call->at("call").at("args").is_object()
                                ? call->at("call").at("args")
                                : Json::object();
          for (const char *key : {"target", "server", "tool"})
            if (args.contains(key) && args.at(key).is_string())
              effect[string("call_") + key] = args.at(key);
          auto outcome = d.value("outcome", Json::object());
          const auto &result = d.value("result", Json::object());
          bool confirmed = outcome.contains("status")
                               ? outcome.at("status") == "ok"
                               : !result.contains("error") &&
                                     !(result.contains("isError") &&
                                       result.at("isError") == true);
          // An error returned by the server is a receipt. Only a call without
          // any reply can have taken effect unseen.
          const bool answered =
              (result.contains("isError") && result.at("isError") == true) ||
              (result.contains("error") && result.at("error").is_string() &&
               result.at("error").get_ref<const string &>().starts_with(
                   "MCP tools/call: MCP error:"));
          effect["completion"] = confirmed  ? "confirmed"
                                 : answered ? "failed"
                                            : "unknown";
          if (effect["completion"] == "unknown" && args.contains("args"))
            effect["call_args"] = args.at("args");
          if (tool == "send_peer" && result.contains("id") &&
              result.at("id").is_string())
            effect["message_id"] = result.at("id");
          state["effects"].push_back(std::move(effect));
        }
        pending.erase(call);
      }
    }
    if (type == "edit_intent" || type == "edit_file" || type == "edit_result" ||
        (type == "edit_applied" && d.contains("snapshot") &&
         d.at("snapshot").is_string())) {
      const auto &snapshot = d.at("snapshot");
      include(state["snapshots"], snapshot);
      auto &edits = state["edits"];
      auto batch = find_if(edits.begin(), edits.end(), [&](const auto &edit) {
        return edit.at("snapshot") == snapshot;
      });
      if (batch == edits.end()) {
        edits.push_back({{"snapshot", snapshot},
                         {"paths", Json::array()},
                         {"applied", Json::array()}});
        batch = prev(edits.end());
      }
      if (type == "edit_intent") {
        include(state["intents"], snapshot);
        (*batch)["paths"] = d.at("paths");
        if (d.contains("operation"))
          (*batch)["operation"] = d.at("operation");
      } else if (type == "edit_file") {
        const auto &path = d.at("path");
        include((*batch)["applied"], path);
        include(state["paths"], path);
      } else if (type == "edit_result") {
        batch->update(d);
        if (!d.contains("uncertain_paths") || d.at("uncertain_paths").empty())
          remove(state["intents"], snapshot);
        if (d.contains("applied") && d.at("applied").is_array())
          for (const auto &path : d.at("applied"))
            if (path.is_string())
              include(state["paths"], path);
      } else if (batch->at("paths").empty()) {
        (*batch)["paths"] = d.at("paths");
        (*batch)["applied"] = d.at("paths");
      }
    }
    if (type == "edit_applied") {
      for (const auto &path : d.at("paths"))
        include(state["paths"], path);
    }
  }
  if (type == "edit_file")
    files.insert(d.at("path").get<string>());
  if (type == "edit_result" && d.contains("applied") &&
      d.at("applied").is_array())
    for (const auto &path : d.at("applied"))
      if (path.is_string())
        files.insert(path.get<string>());
  if (type == "edit_applied")
    for (const auto &path : d.at("paths"))
      files.insert(path.get<string>());
  if (type == "compaction")
    add(totals, "compactions");
  if (type == "tool") {
    add(totals, "tools");
    if (d.contains("outcome") && d.at("outcome").is_object()) {
      const auto &outcome = d.at("outcome");
      if (outcome.contains("status") && outcome["status"].is_string()) {
        const auto &status = outcome["status"].get_ref<const string &>();
        if (status == "failed" || status == "partial")
          add(totals, "tool_failures");
      }
    } else if (d.contains("result") && d["result"].is_object()) {
      const auto &r = d["result"];
      if (r.contains("error") ||
          (r.contains("isError") && r["isError"] == true) ||
          (r.contains("ok") && r["ok"] == false) ||
          ((d.value("tool", "") == "shell" || d.value("tool", "") == "git") &&
           r.contains("code") && r["code"] != 0))
        add(totals, "tool_failures");
    }
  }
  if (type == "failure")
    add(totals, "failures");
  if ((type=="response" || type=="adapter_error") && d.contains("model") && d.contains("role")) {
    auto &bucket=totals["by_model"][d.at("model").get<string>()][d.at("role").get<string>()];
    if(bucket.is_null())bucket=Json::object();
    add(bucket,type=="response"?"successes":"errors");
  }
  if (type == "usage_priced") {
    const string role = d.at("role"), model = d.at("model");
    const auto &tokens = d.at("tokens");
    auto &bucket = totals["by_model"][model][role];
    if (!bucket.is_object() || !bucket.contains("unpriced_tokens"))
      return;
    const double calls = tokens.at("calls"), reserved = tokens.at("reserved");
    auto less = [](Json &object, const char *key, double amount) {
      const double left = object.value(key, 0.) - amount;
      if (left > 1e-12)
        object[key] = left;
      else
        object.erase(key);
    };
    for (auto key : {"calls", "input", "output", "cached", "cache_write",
                     "reserved"})
      bucket["unpriced_tokens"][key] =
          max(0., bucket["unpriced_tokens"].value(key, 0.) -
                      tokens.at(key).get<double>());
    vector<Json *> targets{
        &totals, &bucket, &totals["model_totals"][model],
        &totals["provider_totals"][model.substr(0, model.find('/'))]};
    if (role == "embedding" || role == "decision" || role == "review")
      targets.push_back(&totals["services"][role]);
    for (auto *p : targets) {
      less(*p, "unpriced", calls);
      less(*p, "reserved_unknown_usd", reserved);
      add(*p, "estimated_usd", d.at("estimated_usd").get<double>());
    }
    return;
  }
  if (type != "usage" && type != "unpriced_request")
    return;
  auto role = d.at("role").get<string>(), model = d.at("model").get<string>();
  auto &bucket = totals["by_model"][model][role];
  if (bucket.is_null())
    bucket = Json::object();
  // Fold once per receipt, including replay. Never scan the worker ledger
  // or re-add a model's earlier roles when the terminal redraws.
  auto &combined = totals["model_totals"][model];
  auto &provider = totals["provider_totals"][model.substr(0, model.find('/'))];
  for (auto p : {&combined, &provider})
    if (p->is_null())
      *p = Json::object();
  // Maintain these small role totals across model switches without scanning
  // the per-model ledger on each terminal refresh.
  Json *service = nullptr;
  if (role == "embedding" || role == "decision" || role == "review") {
    service = &totals["services"][role];
    if (service->is_null())
      *service = Json::object();
  }
  if (type == "unpriced_request") {
    for (auto p : {&totals, &bucket, service, &combined, &provider}) {
      if (!p)
        continue;
      add(*p, "unpriced_requests");
      if (nonnegative(d, "reserved_usd"))
        add(*p, "reserved_unknown_usd", d.at("reserved_usd").get<double>());
    }
    return;
  }
  auto &u = d.at("usage");
  if (d.contains("prefix")) bucket["prefix"] = d["prefix"];
  const bool has_savings = nonnegative(u, "estimated_savings_usd");
  const bool has_input = nonnegative(u, "input");
  const bool has_cache =
      nonnegative(u, "cached") && has_input && u.at("cached") <= u.at("input");
  const bool has_cost = nonnegative(u, "cost");
  const bool has_estimate = nonnegative(u, "estimated_usd");
  for (auto p : {&totals, &bucket, service, &combined, &provider}) {
    if (!p)
      continue;
    add(*p, "rounds");
    if (has_savings)
      add(*p, "savings", u.at("estimated_savings_usd").get<double>());
    for (auto k : {"input", "output", "cached", "cost"})
      if (string_view(k) == "cached" ? has_cache : nonnegative(u, k))
        add(*p, k, u[k].get<double>());
      else
        add(*p, string(k) + "_unknown");
    if (nonnegative(u, "cache_write")) {
      add(*p, "cache_write", u.at("cache_write").get<double>());
      add(*p, "cache_write_samples");
    }
    // Only paired counts belong in a hit rate. An embedding or a provider
    // with no cache telemetry must not silently dilute another model's rate.
    if (has_cache) {
      add(*p, "cache_input", u.at("input").get<double>());
      add(*p, "cache_hits", u.at("cached").get<double>());
    } else
      add(*p, "cache_incomplete");
    const bool subscription =
        model.starts_with("chatgpt/") || model.starts_with("gemini/") || model.starts_with("grok/");
    if (subscription)
      add(*p, "subscription_calls");
    if (!subscription && !has_estimate && !has_cost) {
      add(*p, "unpriced");
      if (nonnegative(u, "reserved_unknown_usd"))
        add(*p, "reserved_unknown_usd",
            u.at("reserved_unknown_usd").get<double>());
    }
    if (has_estimate)
      add(*p, "estimated_usd", u.at("estimated_usd").get<double>());
    if(nonnegative(d,"elapsed_ms")) add(*p,"elapsed_samples");
    add(*p, "elapsed_ms",
        nonnegative(d, "elapsed_ms") ? d.at("elapsed_ms").get<double>() : 0.);
  }
  if (!has_cost && !has_estimate && has_input && nonnegative(u, "output") &&
      !model.starts_with("chatgpt/") && !model.starts_with("gemini/") &&
      !model.starts_with("grok/")) {
    // Keep what a later price lookup needs to value these calls.
    auto &waiting = bucket["unpriced_tokens"];
    if (!waiting.is_object())
      waiting = {{"calls", 0.},  {"input", 0.},       {"output", 0.},
                 {"cached", 0.}, {"cache_write", 0.}, {"reserved", 0.}};
    add(waiting, "calls");
    for (auto key : {"input", "output"})
      add(waiting, key, u.at(key).get<double>());
    if (has_cache)
      add(waiting, "cached", u.at("cached").get<double>());
    if (nonnegative(u, "cache_write"))
      add(waiting, "cache_write", u.at("cache_write").get<double>());
    if (nonnegative(u, "reserved_unknown_usd"))
      add(waiting, "reserved", u.at("reserved_unknown_usd").get<double>());
  }
  if (role == "main") {
    totals["last_context"] = has_input ? u.at("input") : Json(nullptr);
    totals["context_model"] = model;
  }
  if (u.contains("quota"))
    bucket["quota"] = u["quota"];
}
static bool sensitive_key(string_view raw) {
  string key;
  key.reserve(raw.size());
  for (unsigned char c : raw)
    key.push_back(c == '-' ? '_' : static_cast<char>(tolower(c)));
  static const set<string> exact = {
      "api_key",        "apikey",           "x_api_key",
      "x_auth_token",   "authorization",    "proxy_authorization",
      "password",       "passwd",           "passphrase",
      "access_token",   "refresh_token",    "id_token",
      "auth_token",     "bearer_token",     "private_token",
      "session_token",  "oauth_token",      "client_secret",
      "client_key",     "signing_key",      "encryption_key",
      "ssh_key",        "api_secret",       "secret",
      "secret_key",     "private_key",      "cookie",
      "set_cookie",     "credential",       "credentials"};
  if (exact.contains(key))
    return true;
  for (string_view suffix :
       {"_api_key", "_secret", "_password", "_passphrase", "_access_token",
        "_refresh_token", "_auth_token", "_bearer_token", "_private_token",
        "_session_token", "_oauth_token", "_private_key", "_client_key",
        "_signing_key", "_encryption_key", "_ssh_key"})
    if (key.size() > suffix.size() && key.ends_with(suffix))
      return true;
  return false;
}
static void scrub(Json &j) {
  if (j.is_string())
    j = redact(j.get<string>());
  else if (j.is_structured())
    for (auto it = j.begin(); it != j.end(); ++it) {
      if (j.is_object() && sensitive_key(it.key()))
        *it = "[redacted]";
      else
        scrub(*it);
    }
}
void Journal::event(string type, Json data) {
  lock_guard guard(lock);
  append(std::move(type), std::move(data));
}
void Journal::append(string type, Json data, bool redact_data) {
  if (append_failed)
    throw runtime_error(
        "Journal write interrupted; reopen the session to recover");
  if (redact_data)
    scrub(data);
  Json e = {{"v", 1},
            {"time_ms", now()},
            {"session", id},
            {"type", type},
            {"data", std::move(data)}};
  auto &d = e.at("data");
  if (type == "prompt") {
    e["request_id"] = d.value("id", "legacy-" + to_string(attempt + 1));
    e["attempt"] = attempt + 1;
    e["open_requests"] =
        requests.size() + !requests.contains(e.at("request_id").get<string>());
  } else if (type == "abandon") {
    e["request_id"] = d.at("id");
    e["open_requests"] =
        requests.size() - requests.contains(e.at("request_id").get<string>());
  } else if (!active_request.empty() && type != "resume") {
    e["request_id"] = active_request;
    e["attempt"] = attempt;
  }
  if (type == "checkpoint" || type == "checkpoint_delta") {
    size_t open = requests.size();
    if (d.value("complete", true) && requests.contains(active_request))
      --open;
    e["open_requests"] = open;
    e["request_complete"] = d.value("complete", true);
  }
  auto line = dump(e) + "\n";
  // A short append can leave a fragment. Only startup recovery may truncate
  // it. Refuse every later append from this writer, including completion.
  append_failed = true;
  size_t pos = 0;
  while (pos < line.size()) {
    auto n = write(fd, line.data() + pos, line.size() - pos);
    if (n < 0 && errno == EINTR)
      continue;
    if (n <= 0)
      throw system_error(n < 0 ? errno : EIO, generic_category(), "journal");
    pos += n;
  }
  if (fdatasync(fd))
    throw system_error(errno, generic_category(), "sync journal");
  fold(e);
  append_failed = false;
}
void Journal::checkpoint(const Json &messages, bool complete,
                         const Json &mail) {
  lock_guard guard(lock);
  if (!messages.is_array())
    throw invalid_argument("Expected checkpoint message array");
  auto clean = messages;
  scrub(clean);
  Json data = {{"complete", complete}};
  if (complete && !mail.empty()) {
    data["processed_mail"] = Json::array();
    for (const auto &msg : mail)
      data["processed_mail"].push_back(mail_key(msg));
  }
  // Compare against the exact redacted prefix. Compaction and changed system
  // instructions naturally start a fresh baseline. A torn append can only
  // discard the pending turn, never part of its predecessor.
  if (!history.empty() && clean.size() >= history.size() &&
      equal(history.begin(), history.end(), clean.begin())) {
    data["base"] = history.size();
    data["messages"] = Json::array();
    auto &delta = data["messages"];
    delta.insert(delta.end(), clean.begin() + history.size(), clean.end());
    append("checkpoint_delta", std::move(data), false);
  } else {
    data["messages"] = std::move(clean);
    append("checkpoint", std::move(data), false);
  }
}
Json Journal::pending_requests() const {
  lock_guard guard(lock);
  vector<const Json *> ordered;
  ordered.reserve(requests.size());
  for (const auto &[_, request] : requests)
    ordered.push_back(&request);
  sort(ordered.begin(), ordered.end(), [](const Json *a, const Json *b) {
    return a->at("sequence") < b->at("sequence");
  });
  auto result = Json::array();
  for (const auto *request : ordered) {
    result.push_back(*request);
    result.back().erase("sequence");
  }
  return result;
}
Json Journal::mail(Bridge &bridge, bool acknowledge) {
  lock_guard consumer(mailbox_lock);
  bridge.receive([&](const Json &message) {
    lock_guard guard(lock);
    if (message.at("to") != id)
      throw runtime_error("Bridge recipient does not match the journal");
    if (!mail_receipts.contains(mail_key(message)))
      append("mail_receipt", message);
  });
  lock_guard guard(lock);
  auto result = Json::array(), keys = Json::array();
  // The ID suffix is random, so sorting keys would reorder messages
  // collected in separate batches within the same millisecond.
  for (const auto &key : pending_mail_keys) {
    const auto &receipt = mail_receipts.at(key);
    if (!Bridge::current(receipt)) {
      keys.push_back(key);
      continue;
    }
    result.push_back(receipt);
    if (acknowledge)
      keys.push_back(key);
  }
  if (!keys.empty())
    append("mail_processed", {{"processed_mail", std::move(keys)}});
  return result;
}
void Journal::mail_processed(const Json &mail) {
  lock_guard consumer(mailbox_lock);
  lock_guard guard(lock);
  auto keys = Json::array();
  for (const auto &message : mail) {
    auto key = mail_key(message);
    auto receipt = mail_receipts.find(key);
    if (receipt != mail_receipts.end() && !receipt->second.is_null())
      keys.push_back(std::move(key));
  }
  if (!keys.empty())
    append("mail_processed", {{"processed_mail", std::move(keys)}});
}
Json Journal::stats() const {
  lock_guard guard(lock);
  auto result = totals;
  for (auto field : {"yun", "mcp_calls", "mcp_tools", "requests"})
    if (monitor.contains(field))
      result[field] = monitor.at(field);
  return result;
}
void Journal::export_log(const fs::path &dest) const {
  lock_guard guard(lock);
  constexpr uint64_t limit = 256ULL << 20;
  int src = open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
  if (src < 0)
    throw system_error(errno, generic_category(), path.string());
  struct stat st{};
  if (fstat(src, &st) || !S_ISREG(st.st_mode) || st.st_size < 0 ||
      uint64_t(st.st_size) > limit) {
    close(src);
    throw runtime_error("Expected a bounded regular file: " + path.string());
  }
  auto parent = dest.has_parent_path() ? dest.parent_path() : fs::path(".");
  auto tmp = parent / (".makorin-" + random_id());
  int dst = open(tmp.c_str(), O_CREAT | O_WRONLY | O_CLOEXEC | O_EXCL, 0600);
  if (dst < 0) {
    int err = errno;
    close(src);
    throw system_error(err, generic_category(), tmp.string());
  }
  try {
    char buf[65536];
    uint64_t total = 0;
    for (;;) {
      ssize_t n = read(src, buf, sizeof buf);
      if (n < 0 && errno == EINTR)
        continue;
      if (n < 0)
        throw system_error(errno, generic_category(), "read journal");
      if (n == 0)
        break;
      total += static_cast<uint64_t>(n);
      if (total > limit)
        throw runtime_error("Expected a bounded regular file: " + path.string());
      size_t off = 0;
      while (off < static_cast<size_t>(n)) {
        ssize_t w = write(dst, buf + off, static_cast<size_t>(n) - off);
        if (w < 0 && errno == EINTR)
          continue;
        if (w <= 0)
          throw system_error(errno ? errno : EIO, generic_category(),
                             "write export");
        off += static_cast<size_t>(w);
      }
    }
    if (fsync(dst) != 0)
      throw system_error(errno, generic_category(), "fsync");
    if (renameat2(AT_FDCWD, tmp.c_str(), AT_FDCWD, dest.c_str(),
                  RENAME_NOREPLACE) != 0)
      throw system_error(errno, generic_category(), dest.string());
    sync_dir_path(parent);
  } catch (...) {
    close(src);
    close(dst);
    unlink(tmp.c_str());
    throw;
  }
  close(src);
  close(dst);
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
         e.contains("v") && e["v"] == 1 && e.contains("type") &&
         e["type"].is_string() && e.contains("data") && e["data"].is_object();
}

// Only completed readbacks are eligible. A proposed snapshot, a tool's
// narrative or an interrupted edit cannot establish the chain of changes.
Json recent_edits(const fs::path &state, const set<string> &paths) {
  Json history = Json::array();
  int remaining = 12;
  for (const string id : sessions(state)) {
    if (remaining-- == 0)
      break;
    istringstream tail(journal_tail(state / (id + ".jsonl"), 4 << 20));
    Json edits = Json::object();
    for (string line; getline(tail, line);) {
      if (line.find("\"edit_result\"") == string::npos)
        continue;
      auto row = Json::parse(line, nullptr, false);
      if (!valid_row(row, id) || row.at("type") != "edit_result")
        continue;
      const auto &d = row.at("data");
      if (!d.value("ok", false) || d.value("readback", "") != "matched")
        continue;
      for (const auto &path : d.at("applied"))
        if (paths.contains(path.get<string>()))
          edits[path.get<string>()].push_back(d.at("snapshot"));
    }
    if (!edits.empty())
      history.push_back(std::move(edits));
  }
  return history;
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
  string fragment, note, title;
  bool complete = false, have_end = false, have_checkpoint = false;
  bool truncated = false;
  optional<bool> open_requests;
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
        // the last 512 KiB also preserves the metadata suffix of a larger row.
        if (fragment.size() < 512 * 1024)
          fragment.insert(0, part);
        else
          truncated = true;
        if (start || offset == 0) {
          auto row = Json::parse(fragment, nullptr, false);
          if (valid_row(row, id)) {
            const string type = row.at("type").get<string>();
            const bool checkpoint =
                type == "checkpoint" || type == "checkpoint_delta";
            if (!open_requests &&
                (checkpoint || type == "prompt" || type == "abandon") &&
                row.contains("open_requests") &&
                row["open_requests"].is_number_integer()) {
              open_requests = row["open_requests"].get<long long>() > 0;
            }
            if (checkpoint) {
              if (!have_checkpoint) {
                complete = row.contains("request_complete") &&
                                   row["request_complete"].is_boolean()
                               ? row["request_complete"].get<bool>()
                               : true;
                have_checkpoint = true;
              }
            } else {
              const auto &d = row.at("data");
              if (type == "session_title" && d.contains("title") &&
                  d["title"].is_string() &&
                  !d["title"].get_ref<const string &>().empty()) {
                if (title.empty())
                  title = d["title"].get<string>();
              } else if (type == "prompt" && d.contains("text") &&
                         d["text"].is_string()) {
                return {title.empty() ? d["text"].get<string>() : title,
                        open_requests.value_or(!complete)};
              } else if (type == "summary" && complete &&
                         d.contains("request") && d["request"].is_string()) {
                return {title.empty() ? d["request"].get<string>() : title,
                        open_requests.value_or(false)};
              } else if (note.empty() && type == "note" &&
                         d.contains("text") && d["text"].is_string()) {
                note = d["text"].get<string>();
              }
            }
          } else if (truncated) {
            // Line exceeded 512 KiB and was clipped at the front; inspect only
            // the trailing envelope metadata so data payloads cannot match.
            string_view tail(fragment);
            if (tail.size() > 256)
              tail.remove_prefix(tail.size() - 256);
            auto type_pos = tail.rfind("\"type\":");
            if (type_pos != string_view::npos) {
              string_view suffix = tail.substr(type_pos);
              bool checkpoint =
                  suffix.starts_with("\"type\":\"checkpoint\"") ||
                  suffix.starts_with("\"type\":\"checkpoint_delta\"");
              if (!open_requests &&
                  (checkpoint || suffix.starts_with("\"type\":\"prompt\"") ||
                   suffix.starts_with("\"type\":\"abandon\""))) {
                auto req_pos = tail.rfind("\"open_requests\":");
                if (req_pos != string_view::npos) {
                  string_view req_tail = tail.substr(req_pos);
                  open_requests =
                      !(req_tail.starts_with("\"open_requests\":0,") ||
                        req_tail.starts_with("\"open_requests\":0}"));
                }
              }
              if (checkpoint && !have_checkpoint) {
                complete = tail.rfind("\"request_complete\":false,") ==
                               string_view::npos &&
                           tail.rfind("\"request_complete\":false}") ==
                               string_view::npos;
                have_checkpoint = true;
              } else if (suffix.starts_with("\"type\":\"prompt\"")) {
                return {title.empty() ? string("(large prompt)") : title,
                        open_requests.value_or(!complete)};
              }
            }
          }
          fragment.clear();
          truncated = false;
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
  return {title.empty() ? note : title,
          open_requests.value_or(have_checkpoint ? !complete : false)};
}
vector<SessionPreview> session_previews(const fs::path &state) {
  vector<SessionPreview> result;
  auto ids = sessions(state);
  for (const string id : ids) {
    const auto path = state / (id + ".jsonl");
    auto [preview, pending] = last_request(path, id);
    auto stamp = fs::file_time_type::clock::to_sys(fs::last_write_time(path));
    auto t = chrono::system_clock::to_time_t(stamp);
    tm date{};
    localtime_r(&t, &date);
    replace(preview.begin(), preview.end(), '\n', ' ');
    replace(preview.begin(), preview.end(), '\t', ' ');
    ostringstream when;
    when << put_time(&date, "%Y-%m-%d %H:%M");
    preview = safe(redact(preview));
    if (preview.size() > 100) {
      size_t keep = 100;
      while (keep && (preview[keep] & 0xc0) == 0x80)
        --keep;
      preview.resize(keep);
      preview += "…";
    }
    result.push_back({id, when.str(), std::move(preview), pending});
  }
  return result;
}

string session_list(const fs::path &state) {
  ostringstream out;
  auto previews = session_previews(state);
  if (previews.empty())
    return "No saved sessions in this workspace.\n";
  for (const auto &[id, date, preview, pending] : previews) {
    out << "  " << date;
    if (pending)
      out << "  unfinished";
    if (!preview.empty())
      out << "  " << preview;
    out << "\n  makorin resume " << id << "\n";
  }
  return out.str();
}

string Journal::recall(const string &q, size_t limit, Recall scope) const {
  lock_guard guard(lock);
  if (!limit)
    return {};
  struct Hit {
    long long time;
    string session;
    size_t offset;
    string line;
  };
  vector<Hit> hits;
  auto ids = sessions(dir);
  int count = 0;
  for (const string key : ids) {
    if (++count > 12)
      break;
    auto tail = journal_tail(dir / (key + ".jsonl"), 2097152);
    set<pair<string, size_t>> committed;
    bool legacy_checkpoint = false;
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
      const auto &d = e["data"];
      auto request = e.find("request_id"), ordinal = e.find("attempt");
      const bool linked = request != e.end() && request->is_string() &&
                          ordinal != e.end() && ordinal->is_number_unsigned();
      if (type == "checkpoint" || type == "checkpoint_delta") {
        if (!d.value("complete", true))
          continue;
        if (linked)
          committed.emplace(request->get<string>(), ordinal->get<size_t>());
        else
          legacy_checkpoint = true;
        continue;
      }
      if (type == "prompt")
        legacy_checkpoint = false;
      if (type == "summary") {
        if (linked) {
          if (!committed.erase(
                  {request->get<string>(), ordinal->get<size_t>()}))
            continue;
        } else if (!exchange(legacy_checkpoint, false)) {
          continue;
        }
      }
      const bool context = type == "note" || type == "summary";
      const bool audit =
          type == "prompt" || type == "call" || type == "tool" ||
          type == "failure" || type == "edit_applied" || type == "review" ||
          type == "assignment" || type == "command" || type == "turn_outcome" ||
          type == "edit_intent" || type == "edit_file" ||
          type == "edit_result" || type == "git_recovered" ||
          type == "mail_receipt" || type == "steering" || type == "check" ||
          type == "check_invalidated" || type == "resolution" ||
          type == "assignment_outcome" || type == "steering_applied" ||
          type == "retry" || type == "abandon" || type == "todos" ||
          type == "goal" || type == "goal_verify" || type == "shell_job" ||
          type == "directive_read" || type == "directive_partial" ||
          type == "peer_dispatch";
      if (scope == Recall::notes
              ? type != "note"
              : !(context ||
                  (audit && (scope == Recall::history || !q.empty()))))
        continue;
      if (type == "command" && (d.value("name", "") == "/history" ||
                                d.value("name", "") == "/notes"))
        continue;
      auto data = dump(d);
      if (!q.empty() && data.find(q) == string::npos &&
          type.find(q) == string::npos)
        continue;
      // A matching note or tool result can have its only hit in the
      // omitted middle. Keep enough context on both sides of the match.
      const size_t match = q.empty() ? string::npos : data.find(q);
      if (match != string::npos && data.size() > 900) {
        const size_t lead = min<size_t>(240, 880 - min<size_t>(880, q.size()));
        size_t start_at = match > lead ? match - lead : 0;
        size_t stop = min(data.size(), start_at + 880);
        while (start_at && (data[start_at] & 0xc0) == 0x80)
          --start_at;
        while (stop < data.size() && (data[stop] & 0xc0) == 0x80)
          ++stop;
        data = (start_at ? "… "s : "") +
               data.substr(start_at, stop - start_at) +
               (stop < data.size() ? " …" : "");
      }
      auto time = e.find("time_ms");
      hits.push_back(
          {time != e.end() && time->is_number_integer() ? time->get<long long>()
                                                        : 0,
           key, start, key + " " + type + " " + clipped(data, 900) + "\n"});
    }
  }
  sort(hits.begin(), hits.end(), [](const Hit &a, const Hit &b) {
    return tie(a.time, a.session, a.offset) > tie(b.time, b.session, b.offset);
  });
  string result;
  for (const auto &hit : hits) {
    size_t keep = min(limit - result.size(), hit.line.size());
    if (keep < hit.line.size()) {
      while (keep && (hit.line[keep] & 0xc0) == 0x80)
        --keep;
      result.append(hit.line, 0, keep);
      break;
    }
    result += hit.line;
  }
  return result;
}
} // namespace mk
