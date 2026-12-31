#include "actions.hpp"
#include "antigravity.hpp"
#include "catalog.hpp"
#include "commands.hpp"
#include "config_overlay.hpp"
#include "constitution.hpp"
#include "context.hpp"
#include "engine.hpp"
#include "execution_mode.hpp"
#include "guide.hpp"
#include "hooks.hpp"
#include "plan.hpp"
#include "profiles.hpp"
#include "provider.hpp"
#include "ranking.hpp"
#include "serve.hpp"
#include "session_ops.hpp"
#include "session_search.hpp"
#include "supervision.hpp"
#include "terminal.hpp"
#include "text_actions.hpp"
#include "trajectory.hpp"
#include "version.hpp"
#include <algorithm>
#include <atomic>
#include <cctype>
#include <clocale>
#include <cmath>
#include <condition_variable>
#include <ctime>
#include <fcntl.h>
#include <future>
#include <iomanip>
#include <iostream>
#include <limits>
#include <sstream>
#include <sys/file.h>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
namespace mk {
using namespace std;
namespace {
void signal_handler(int sig) {
  if (sig != SIGINT)
    stopping = sig;
  interrupted = 1;
}
string agent_summary(const Journal &log) {
  const auto data = log.dashboard();
  ostringstream out;
  out << data.at("agents").size() << " active / " << data.at("workers_used")
      << " used";
  for (auto &role : data.at("team_order")) {
    const auto &agent = data.at("team").at(role.get<string>());
    out << "\n"
        << agent.at("id").get<string>() << " · "
        << agent.at("specialist").get<string>() << "   "
        << agent.at("status").get<string>() << "   "
        << "calls " << agent.value("calls", 0ULL) << "   tools "
        << agent.value("tools", 0ULL) << "   " << agent.value("model", "")
        << "   " << role.get<string>();
  }
  if (!data.at("team").empty())
    out << "\n/agents reports   Recent worker handoffs";
  return out.str();
}
string job_summary(const Json &result) {
  if (result.empty())
    return "No background shells";
  auto line = [](const Json &job) {
    string s = job.value("id", "") + "   " + job.value("status", "");
    if (job.contains("code"))
      s += "  exit " + to_string(job.at("code").get<int>());
    return s + "   " + job.value("role", "") + "   " +
           to_string(job.value("elapsed_ms", 0LL) / 1000) + "s   " +
           job.value("command", "");
  };
  if (result.is_object())
    return line(result) + "\n" + result.value("output", "");
  string rows;
  for (auto it = result.rbegin(); it != result.rend(); ++it)
    rows += (rows.empty() ? "" : "\n"s) + line(*it);
  return rows;
}
long long parse_nonneg_int_bounded(const string &raw, long long max_val,
                                   const char *flag) {
  if (raw.empty() ||
      raw.find_first_not_of("0123456789") != string::npos)
    throw invalid_argument(string(flag) +
                           " must be a non-negative integer <= " +
                           to_string(max_val));
  size_t idx = 0;
  long long value = 0;
  try {
    value = stoll(raw, &idx);
  } catch (const exception &) {
    throw invalid_argument(string(flag) + " integer out of range");
  }
  if (idx != raw.size() || value < 0 || value > max_val)
    throw invalid_argument(string(flag) +
                           " must be a non-negative integer <= " +
                           to_string(max_val));
  return value;
}
double parse_nonneg_double(const string &raw, const char *flag) {
  if (raw.empty() || isspace(static_cast<unsigned char>(raw[0])) ||
      raw[0] == '-' || raw[0] == '+')
    throw invalid_argument(string(flag) +
                           " must be a finite non-negative number");
  size_t idx = 0;
  double value = 0.0;
  try {
    value = stod(raw, &idx);
  } catch (const exception &) {
    throw invalid_argument(string(flag) + " number out of range");
  }
  if (idx != raw.size() || !isfinite(value) || value < 0.0)
    throw invalid_argument(string(flag) +
                           " must be a finite non-negative number");
  return value;
}
string format_human_shell_result(const Json &res) {
  ostringstream out;
  if (!res.is_object()) {
    out << safe(redact(res.is_string() ? res.get<string>() : dump(res)))
        << "\n";
    return out.str();
  }
  for (const char *code_key : {"code", "returncode", "exit_code"}) {
    auto it = res.find(code_key);
    if (it != res.end() && it->is_number_integer()) {
      out << "exit " << it->get<long long>() << "\n";
      break;
    }
  }
  auto field = [&](initializer_list<const char *> keys) -> string {
    for (const char *k : keys) {
      auto it = res.find(k);
      if (it != res.end() && it->is_string())
        return it->get<string>();
    }
    return {};
  };
  string stdout_text = field({"out", "stdout", "output"});
  string stderr_text = field({"err", "stderr"});
  string err_text = field({"error"});
  if (!stdout_text.empty()) {
    out << safe(redact(stdout_text));
    if (stdout_text.back() != '\n')
      out << "\n";
  }
  if (!stderr_text.empty()) {
    out << "stderr:\n" << safe(redact(stderr_text));
    if (stderr_text.back() != '\n')
      out << "\n";
  }
  if (stdout_text.empty() && stderr_text.empty() && !err_text.empty()) {
    out << safe(redact(err_text));
    if (err_text.back() != '\n')
      out << "\n";
  }
  return out.str();
}
string format_pending_shell_actions(const Json &pending_shell) {
  ostringstream out;
  auto describe = [](const Json &item) -> string {
    if (item.is_string())
      return item.get<string>();
    if (!item.is_object())
      return dump(item);
    if (item.contains("command") && item["command"].is_string())
      return item["command"].get<string>();
    auto extract_args = [](const Json &args) -> string {
      if (args.is_object() && args.contains("command") &&
          args["command"].is_string())
        return args["command"].get<string>();
      if (args.is_string()) {
        auto parsed = Json::parse(args.get<string>(), nullptr, false);
        if (parsed.is_object() && parsed.contains("command") &&
            parsed["command"].is_string())
          return parsed["command"].get<string>();
        return args.get<string>();
      }
      return dump(args);
    };
    if (item.contains("args"))
      return extract_args(item["args"]);
    if (item.contains("function") && item["function"].is_object() &&
        item["function"].contains("arguments"))
      return extract_args(item["function"]["arguments"]);
    if (item.contains("arguments"))
      return extract_args(item["arguments"]);
    return dump(item);
  };
  if (pending_shell.is_array()) {
    for (size_t i = 0; i < pending_shell.size(); ++i)
      out << "  [" << (i + 1) << "] " << safe(redact(describe(pending_shell[i])))
          << "\n";
  } else {
    out << "  [1] " << safe(redact(describe(pending_shell))) << "\n";
  }
  return out.str();
}
string format_agents_summary(const Json &agents, const string &active) {
  if (!agents.is_array())
    return safe(redact(dump(agents, 2)));
  if (agents.empty())
    return "No agents available.";
  ostringstream out;
  for (size_t i = 0; i < agents.size(); ++i) {
    const auto &entry = agents[i];
    if (i)
      out << "\n";
    if (!entry.is_object()) {
      out << safe(redact(dump(entry)));
      continue;
    }
    const string name = entry.value("name", "");
    const bool is_active =
        entry.value("active", false) || (!active.empty() && name == active);
    out << (is_active ? "* " : "  ") << safe(redact(name));
    if (auto origin = entry.value("origin", ""); !origin.empty())
      out << "  [" << safe(redact(origin)) << "]";
    if (entry.contains("exclude_tools") && entry["exclude_tools"].is_array() &&
        !entry["exclude_tools"].empty()) {
      out << "  exclude: ";
      for (size_t j = 0; j < entry["exclude_tools"].size(); ++j) {
        if (j)
          out << ", ";
        out << safe(redact(entry["exclude_tools"][j].is_string()
                               ? entry["exclude_tools"][j].get<string>()
                               : dump(entry["exclude_tools"][j])));
      }
    }
    if (auto desc = entry.value("description", ""); !desc.empty())
      out << "  " << safe(redact(desc));
  }
  return out.str();
}
string format_hooks_summary(const Json &summary) {
  if (!summary.is_object())
    return safe(redact(dump(summary, 2)));
  ostringstream out;
  const size_t count = summary.value("count", size_t{0});
  out << "Hooks: " << count << " configured";
  if (summary.contains("hooks") && summary["hooks"].is_array()) {
    for (const auto &h : summary["hooks"]) {
      if (!h.is_object())
        continue;
      out << "\n  " << safe(redact(h.value("event", ""))) << "  "
          << safe(redact(h.value("label", "")));
      if (h.contains("matcher") && h["matcher"].is_string() &&
          !h["matcher"].get<string>().empty())
        out << "  matcher=" << safe(redact(h["matcher"].get<string>()));
      if (h.contains("timeout") && h["timeout"].is_number())
        out << "  timeout=" << h["timeout"].dump() << "s";
      if (h.value("fail_closed", false))
        out << "  fail_closed";
      if (h.value("argv_mode", false))
        out << "  argv";
    }
  }
  if (summary.contains("recent") && summary["recent"].is_array() &&
      !summary["recent"].empty()) {
    out << "\nRecent hook runs:";
    for (const auto &ev : summary["recent"]) {
      if (!ev.is_object())
        continue;
      out << "\n  " << safe(redact(ev.value("event", ""))) << "  "
          << safe(redact(ev.value("hook", ""))) << "  "
          << safe(redact(ev.value("outcome", "")));
      if (auto detail = ev.value("detail", ""); !detail.empty())
        out << "  " << safe(redact(detail));
    }
  }
  return out.str();
}
int doctor(const Json &c) {
  int code = 0;
  cout << "Config  " << config_path() << "\n";
  cout << "Workspace  " << fs::current_path() << "\n";
  for (auto program : {"git", "bwrap"}) {
    try {
      auto r = run({program, "--version"}, "", 5, 2048);
      cout << safe(trim(r.out)) << "\n";
      if (r.code)
        code = 1;
    } catch (const exception &e) {
      cerr << e.what() << "\n";
      code = 1;
    }
  }
  vector<pair<string, Json>> servers;
  for (const auto &[name, data] : c.at("mcp").items())
    servers.emplace_back(name, data);
  vector<pair<string, bool>> results(servers.size());
  vector<future<void>> jobs;
  atomic<size_t> next{0};
  for (size_t i = 0; i < min<size_t>(servers.size(), 4); ++i) {
    jobs.push_back(async(launch::async, [&] {
      for (auto n = next.fetch_add(1); n < servers.size();
           n = next.fetch_add(1)) {
        const auto &[name, data] = servers[n];
        try {
          if (interrupted)
            throw runtime_error("Cancelled");
          Mcp m(Json{{name, data}});
          auto listed = m.list(name);
          string line = name + "  ";
          for (const auto &tool : listed)
            line += tool.at("name").get<string>() + " ";
          results[n] = {line, !listed.empty()};
        } catch (const exception &e) {
          results[n] = {name + "  " + e.what(), false};
        }
      }
    }));
  }
  for (auto &job : jobs)
    job.get();
  for (const auto &[line, ok] : results) {
    cout << safe(redact(line)) << "\n";
    if (!ok)
      code = 1;
  }
  try {
    auto hooks =
        c.contains("hooks") ? parse_hooks(c.at("hooks")) : vector<HookDef>{};
    cout << "Hooks: " << hooks.size() << " configured\n";
  } catch (const exception &e) {
    cerr << "Hooks: invalid configuration: " << safe(redact(e.what())) << "\n";
    code = 1;
  }
  return stopping ? 128 + stopping : interrupted ? 130 : code;
}
Json models(const Json &c) {
  Json m = Json::object();
  for (auto k : {"model", "sub_model", "decision_model", "review_model",
                 "embedding_model"})
    m[k] = c.at(k);
  return m;
}
Json read_settings(const fs::path &path) {
  if (!fs::exists(path))
    return Json::object();
  auto settings = Json::parse(read_file(path), nullptr, false);
  if (!settings.is_object())
    throw runtime_error("Expected model settings object in " + path.string());
  return settings;
}
// Each writer merges just the roles the user selected. Two terminals may
// have different session snapshots, even when they share the same defaults.
bool update_settings(fs::path path, const function<void(Json &)> &change,
                     bool nonblocking = false) {
  auto lock_path = path;
  lock_path.replace_extension(".lock");
  struct Lock {
    int fd;
    ~Lock() {
      if (fd >= 0)
        close(fd);
    }
  } lock{
      open(lock_path.c_str(), O_CREAT | O_CLOEXEC | O_NOFOLLOW | O_RDWR, 0600)};
  if (lock.fd < 0)
    throw runtime_error("Cannot open model preferences lock");
  if (flock(lock.fd, LOCK_EX | (nonblocking ? LOCK_NB : 0))) {
    if (nonblocking && errno == EWOULDBLOCK)
      return false;
    throw runtime_error("Cannot lock model preferences");
  }
  auto latest = read_settings(path);
  change(latest);
  save(path, dump(latest), true);
  return true;
}
string utc_now() {
  auto t = chrono::system_clock::to_time_t(chrono::system_clock::now());
  tm utc{};
  gmtime_r(&t, &utc);
  ostringstream result;
  result << put_time(&utc, "%Y-%m-%d %H:%M UTC");
  return result.str();
}

// All role pickers in a session share a provider's in-flight request. Only
// the foreground loop publishes completed snapshots to the editor.
class Catalog {
  const Json &config;
  map<string, future<Json>> jobs;
  deque<string> queue;
  long long next_refresh = 0;
  bool dirty = false;
  void start() {
    while (!queue.empty() && jobs.size() < 6 && !interrupted) {
      auto name = queue.front();
      queue.pop_front();
      jobs.emplace(name, async(launch::async, [name, cfg = config] {
                     try {
                       auto result = model_inventory(cfg, name);
                       result["refreshed"] = utc_now();
                       return result;
                     } catch (const exception &e) {
                       return Json{{"error", safe(redact(e.what()))}};
                     }
                   }));
    }
  }
  void schedule(const string &name) {
    if (jobs.contains(name) ||
        find(queue.begin(), queue.end(), name) != queue.end())
      return;
    queue.push_back(name);
    inventory[name]["loading"] = true;
    dirty = true;
  }
  void collect(bool wait) {
    do {
      start();
      for (auto it = jobs.begin(); it != jobs.end();) {
        if (!wait &&
            it->second.wait_for(chrono::seconds(0)) != future_status::ready) {
          ++it;
          continue;
        }
        auto result = it->second.get();
        auto &old = inventory[it->first];
        if (result.contains("error")) {
          old.erase("loading");
          old["error"] = result.at("error");
          expires[it->first] = now() + 30000;
        } else {
          old = std::move(result);
          expires[it->first] = now() + 300000;
        }
        dirty = true;
        it = jobs.erase(it);
      }
    } while (wait && !interrupted && !queue.empty());
    if (wait && interrupted) {
      for (const auto &name : queue)
        if (inventory.contains(name) && inventory[name].is_object())
          inventory[name].erase("loading");
      queue.clear();
    }
  }

public:
  Json &inventory;
  explicit Catalog(Json &cfg)
      : config(cfg), inventory(cfg["_session_inventory"]) {
    inventory = Json::object();
  }
  void changed_selection() { next_refresh = 0; }
  void resolve(const string &model) {
    auto name = model.substr(0, model.find('/'));
    if (!config.value("live_models", true) ||
        (name != "openrouter" && name != "orcarouter"))
      return;
    auto active = inventory_providers(config, true);
    if (find(active.begin(), active.end(), name) == active.end() ||
        expires[name] > now())
      return;
    schedule(name);
    collect(true);
  }
  bool browse(bool wait = false) {
    if (config.value("live_models", true) && now() >= next_refresh) {
      next_refresh = now() + 1000;
      for (auto &name : inventory_providers(config, true))
        if (now() >= expires[name])
          schedule(name);
    }
    collect(wait);
    bool changed = dirty;
    dirty = false;
    return changed;
  }
  Json refresh(const string &name) {
    if (name == "all") {
      auto names = inventory_providers(config, true);
      for (const auto &id : names)
        schedule(id);
      collect(true);
      next_refresh = 0;
      Json summary = Json::object();
      for (auto &id : names) {
        auto &row = inventory.at(id);
        summary[id]["models"] = row.contains("ids") ? row["ids"].size() : 0;
        if (row.contains("error"))
          summary[id]["error"] = row["error"];
        if (row.contains("refreshed"))
          summary[id]["refreshed"] = row["refreshed"];
      }
      return summary;
    }
    auto names = inventory_providers(config);
    if (find(names.begin(), names.end(), name) == names.end())
      throw invalid_argument("Unknown provider. See /models-refresh");
    schedule(name);
    collect(true);
    auto row = inventory.at(name);
    if (row.contains("error"))
      throw runtime_error(
          row.at("error").get<string>() +
          (row.contains("ids") ? ". Keeping the previous model list." : ""));
    row.erase("metadata");
    return row;
  }

private:
  map<string, long long> expires;
};

class QuotaRefresh {
  struct Job {
    unsigned generation;
    future<Json> result;
  };
  vector<Job> jobs;
  unsigned generation = 1;
  bool requested = false;
  const Json &config;
  Journal &journal;

public:
  Json current = Json::object();
  QuotaRefresh(const Json &cfg, Journal &log) : config(cfg), journal(log) {}
  void selection_changed() {
    ++generation;
    current = Json::object();
    requested = false;
  }
  void poll() {
    for (auto it = jobs.begin(); it != jobs.end();) {
      if (it->result.wait_for(chrono::seconds(0)) != future_status::ready) {
        ++it;
        continue;
      }
      auto tag = it->generation;
      auto result = it->result.get();
      it = jobs.erase(it);
      if (tag != generation)
        continue;
      result["generation"] = tag;
      result["model"] = config.at("model");
      journal.event("quota", result);
      current = std::move(result);
    }
    if (requested && jobs.size() < 2) {
      jobs.push_back({generation, async(launch::async, [snapshot = config] {
                        try {
                          return quota(snapshot);
                        } catch (const exception &) {
                          return Json{
                              {"status", "unavailable"},
                              {"reason", "invalid quota configuration"}};
                        }
                      })});
      requested = false;
    }
  }
  void request() {
    requested = none_of(jobs.begin(), jobs.end(), [&](const Job &job) {
      return job.generation == generation;
    });
    poll();
  }
  Json read() {
    current = Json::object();
    request();
    while (current.empty()) {
      if (interrupted)
        throw runtime_error("Quota refresh cancelled");
      this_thread::sleep_for(chrono::milliseconds(15));
      poll();
    }
    return current;
  }
};

int run_session(Journal &j, Json c, Terminal &term,
                const optional<string> &single,
                unique_ptr<Journal> &next_session) {
  const auto root = fs::canonical(fs::current_path());
  const auto &state = j.dir;
  const bool once = single.has_value();
  Bridge b(j.id, root);
  auto configured = models(c);
  const string configured_effort = c.value("effort", "auto");
  const auto defaults = state.parent_path() / "model-defaults.json";
  auto remember = [&](const Json &choices, bool busy = false) {
    if (!update_settings(
            defaults,
            [&](Json &saved) {
              for (auto &[role, choice] : choices.items())
                saved[role] = {{"configured",
                                role == "effort" ? Json(configured_effort)
                                                 : configured.at(role)},
                               {"selected", choice}};
            },
            busy))
      throw runtime_error(
          "Model defaults busy. Selection unchanged. Try again.");
  };
  if (!j.models.empty()) {
    c.update(j.models);
  } else {
    auto saved = read_settings(defaults);
    for (auto &[role, value] : configured.items()) {
      if (!saved.contains(role))
        continue;
      const auto &entry = saved.at(role);
      if (!entry.contains("configured") || !entry.contains("selected") ||
          !entry.at("selected").is_string() ||
          (role == "model" && entry.at("selected") == "")) {
        cerr << "Ignoring invalid " << role << " in " << defaults << "\n";
        continue;
      }
      if (entry.at("configured") == value)
        c[role] = entry.at("selected");
    }
    if (saved.contains("effort") && saved.at("effort").is_object()) {
      const auto &entry = saved.at("effort");
      if (entry.contains("configured") && entry.contains("selected") &&
          entry.at("selected").is_string() &&
          entry.at("configured") == configured_effort) {
        auto candidate = c;
        candidate["effort"] = entry.at("selected");
        try {
          validate_settings(candidate);
          c["effort"] = entry.at("selected");
        } catch (const exception &) {
          cerr << "Ignoring invalid effort in " << defaults << "\n";
        }
      }
    }
  }
  // Legacy selections may be chat models. Keep them on disk, but make their
  // inactive state visible and recoverable in this session.
  if (c.at("decision_model").is_string() &&
      !c.at("decision_model").get<string>().empty() &&
      !decision_model(c.at("decision_model").get<string>())) {
    cerr << "Saved decision model is incompatible; decisions are off for this "
            "session. Choose an OpenRouter decision model or /decision-model "
            "off.\n";
    c["decision_model"] = "";
  }
  j.event("models", models(c));
  Engine engine(j, b, c,
                [&](string who, string what) { term.progress(who, what); });
  auto cfg = engine.config;
  if (!once)
    term.welcome(j, cfg.at("model"));
  else
    cerr << "Session  " << j.id << "\n";
  auto checkpoint = [&]() { return "makorin resume " + j.id; };
  long long beat = 0;
  auto preferences = state / "model-preferences.json";
  auto prefs = read_settings(preferences);
  if (prefs.contains("favorites"))
    cfg["favorites"] = prefs.at("favorites");
  cfg["_recent_models"] = prefs.value("recent", Json::array());
  auto persist = [&](auto change, bool busy = false) {
    return update_settings(
        preferences,
        [&](Json &latest) {
          change(latest);
          prefs = latest;
        },
        busy);
  };
  Catalog catalogs(cfg);
  const auto &inventory = catalogs.inventory;
  auto check_decision_inventory = [&](const string &id) {
    if (id == cfg.value("decision_model", "") ||
        !cfg.value("live_models", true))
      return;
    if (cfg.contains("providers") && cfg["providers"].contains("openrouter") &&
        !cfg["providers"]["openrouter"].value("discovery", true))
      return;
    auto row = inventory.find("openrouter");
    if (row == inventory.end() || row->contains("error") ||
        row->contains("loading") || !row->contains("metadata"))
      return;
    const auto &metadata = row->at("metadata");
    if (!metadata.contains(id) ||
        metadata.at(id).value("kind", "") != "decision")
      throw invalid_argument(
          "Decision model is unavailable in the current OpenRouter inventory");
  };
  QuotaRefresh quotas(cfg, j);
  const bool interactive = !once && term.interactive();
  const bool live_quota = interactive && cfg.value("live_quota", false);
  if (live_quota)
    quotas.request();
  b.heartbeat(false);
  auto tick = [&]() {
    if (now() - beat > 30000) {
      b.heartbeat(false);
      beat = now();
    }
    quotas.poll();
  };
  auto select_model = [&](const string &key, const string &arg, bool busy) {
    bool disable = arg == "off" && key != "model";
    if (!disable) {
      if (arg.find_first_of("<>") != string::npos)
        throw invalid_argument("Replace the placeholder with a model ID");
      if (key == "decision_model" && !decision_model(arg))
        throw invalid_argument("Choose a supported OpenRouter decision model");
      // The live picker already polls discovery. Never join outstanding
      // provider jobs on the terminal input thread during an active turn.
      if (!busy)
        catalogs.resolve(arg);
      if (key == "decision_model")
        check_decision_inventory(arg);
      auto caps = capabilities(cfg, arg);
      if (key == "embedding_model" && !supports_embeddings(caps))
        throw invalid_argument("This model does not support embeddings");
      if (key != "embedding_model" && caps.at("chat") == false &&
          !(key == "decision_model" && native_decision(arg)))
        throw invalid_argument("This model has chat disabled");
    }
    auto selection = models(cfg);
    selection[key] = disable ? "" : arg;
    auto candidate = cfg;
    candidate.update(selection);
    validate_settings(candidate);
    remember({{key, selection.at(key)}}, busy);
    if (cfg.at(key) == selection[key])
      return;
    if (!disable) {
      try {
        bool saved = persist(
            [&](Json &latest) {
              auto recent = latest.value("recent", vector<string>{});
              erase(recent, arg);
              recent.insert(recent.begin(), arg);
              if (recent.size() > 12)
                recent.resize(12);
              latest["recent"] = recent;
            },
            busy);
        if (saved)
          cfg["_recent_models"] = prefs.at("recent");
        else
          term.progress("preferences",
                        "Recent list busy. Skipped saving this shortcut.");
      } catch (const exception &e) {
        term.progress("preferences",
                      "Could not update recent models: " + string(e.what()));
      }
    }
    j.event("models", selection);
    cfg[key] = selection[key];
    if (busy)
      engine.queue_models(cfg);
    catalogs.changed_selection();
    if (key == "model") {
      quotas.selection_changed();
      if (live_quota)
        quotas.request();
    }
  };
  auto inspect = [&](const string &name, const Json &args) {
    engine.configure(cfg);
    return engine.inspect(name, args);
  };
  mutex approval_lock;
  condition_variable approval_changed;
  string approval_token;
  optional<bool> approval;
  string plan_approval_token;
  optional<bool> plan_approval;
  if (interactive) {
    engine.approve_publish = [&](const Json &plan,
                                 const function<void()> &check) {
      unique_lock guard(approval_lock);
      approval.reset();
      approval_token = random_id(4);
      term.progress(
          "GitHub",
          "Commit and push to " + plan.at("repository").get<string>() + " · " +
              plan.at("branch").get<string>() + "\n" +
              plan.at("subject").get<string>() + "\n" + dump(plan.at("paths")) +
              (plan.contains("recovered") ? "\nFrom earlier Makorin work: " +
                                                dump(plan.at("recovered"))
                                          : "") +
              "\nType /git approve " + approval_token +
              " or /git decline within 5 minutes.");
      auto deadline = chrono::steady_clock::now() + chrono::minutes(5);
      try {
        while (!approval && chrono::steady_clock::now() < deadline) {
          approval_changed.wait_for(guard, chrono::milliseconds(150));
          check();
        }
      } catch (...) {
        approval_token.clear();
        throw;
      }
      approval_token.clear();
      return approval.value_or(false);
    };
    engine.plan_exit_handler = [&](const string &plan_summary) {
      unique_lock guard(approval_lock);
      plan_approval.reset();
      plan_approval_token = random_id(4);
      const string shown =
          plan_summary.empty() ? "(empty plan)"
                               : safe(redact(clipped(plan_summary, 2000)));
      term.progress(
          "Plan",
          "Plan ready for review (exit Plan mode to Build mode):\n" + shown +
              "\nType /plan approve " + plan_approval_token +
              " or /plan decline within 5 minutes.");
      auto deadline = chrono::steady_clock::now() + chrono::minutes(5);
      try {
        while (!plan_approval && !interrupted && !stopping &&
               chrono::steady_clock::now() < deadline)
          approval_changed.wait_for(guard, chrono::milliseconds(150));
      } catch (...) {
        plan_approval_token.clear();
        throw;
      }
      plan_approval_token.clear();
      return plan_approval.value_or(false);
    };
  }
  mutex confirm_lock;
  condition_variable confirm_changed;
  bool confirm_pending = false;
  optional<ConfirmDecision> confirm_decision;
  if (interactive && stdin_is_interactive())
    engine.confirm_actions = [&](const Json &pending_shell) {
      const size_t count = pending_shell.is_array() ? pending_shell.size() : 1;
      {
        unique_lock guard(confirm_lock);
        confirm_decision.reset();
        confirm_pending = true;
      }
      term.print("Pending shell action(s):\n" +
                 format_pending_shell_actions(pending_shell) +
                 "Execute " + to_string(count) +
                 " shell action(s)? /approve confirm · /reject REASON · "
                 "/yolo · /human · Ctrl-] comment to reject\n");
      auto deadline = chrono::steady_clock::now() + chrono::minutes(5);
      unique_lock guard(confirm_lock);
      try {
        while (!confirm_decision && !interrupted && !stopping &&
               chrono::steady_clock::now() < deadline) {
          confirm_changed.wait_for(guard, chrono::milliseconds(150));
        }
      } catch (...) {
        confirm_pending = false;
        throw;
      }
      confirm_pending = false;
      if (confirm_decision) {
        auto decision = std::move(*confirm_decision);
        confirm_decision.reset();
        return decision;
      }
      return ConfirmDecision{
          ConfirmDecision::Kind::reject,
          interrupted || stopping ? "Commands cancelled by user."
                                  : "Confirmation expired without reply."};
    };
  auto resolve_confirm = [&](const ConfirmDecision &d) {
    lock_guard guard(confirm_lock);
    if (!confirm_pending || confirm_decision)
      return false;
    confirm_decision = d;
    confirm_pending = false;
    confirm_changed.notify_one();
    return true;
  };
  auto mode_status = [&]() {
    auto m = parse_execution_mode(cfg.value("execution_mode", "yolo"));
    size_t wl = cfg.contains("whitelist_actions") &&
                        cfg["whitelist_actions"].is_array()
                    ? cfg["whitelist_actions"].size()
                    : 0;
    return execution_mode_name(m) + "  (whitelist: " + to_string(wl) + ")";
  };
  auto role_key = [](const string &raw) -> string {
    string r = trim(raw);
    for (char &c : r)
      c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
    if (r == "main" || r == "model")
      return "model";
    if (r == "worker" || r == "workers" || r == "sub" || r == "sub_model" ||
        r == "sub-model")
      return "sub_model";
    if (r == "decision" || r == "decisions" || r == "decision_model" ||
        r == "decision-model")
      return "decision_model";
    if (r == "embedding" || r == "embeddings" || r == "embedding_model" ||
        r == "embedding-model")
      return "embedding_model";
    if (r == "review" || r == "review_model" || r == "review-model")
      return "review_model";
    return "";
  };
  auto show_models = [&](const string &role = "") {
    ostringstream out;
    if (!role.empty()) {
      auto k = role_key(role);
      if (k.empty())
        throw invalid_argument(
            "Unknown role '" + role +
            "'. Valid roles: main, worker, decision, embedding, review");
      out << left << setw(12) << model_label(k) << model_selection(cfg, k)
          << "\n";
      return out.str();
    }
    for (auto key : {"model", "sub_model", "decision_model", "embedding_model",
                     "review_model"})
      out << left << setw(12) << model_label(key) << model_selection(cfg, key)
          << "\n";
    return out.str();
  };
  auto live_command = [&](const string &cmd, const string &arg) {
    if (cmd == "/models") {
      term.progress("models", show_models(arg));
      return true;
    }
    if (cmd == "/git" && (arg == "decline" || arg.starts_with("approve "))) {
      lock_guard guard(approval_lock);
      if (approval_token.empty() || approval ||
          (arg != "decline" && arg != "approve " + approval_token))
        throw invalid_argument("No matching pending GitHub approval");
      approval = arg != "decline";
      approval_changed.notify_all();
      return true;
    }
    if (cmd == "/plan" && (arg == "decline" || arg.starts_with("approve "))) {
      lock_guard guard(approval_lock);
      if (plan_approval_token.empty() || plan_approval ||
          (arg != "decline" && arg != "approve " + plan_approval_token))
        throw invalid_argument("No matching pending plan approval");
      plan_approval = arg != "decline";
      approval_changed.notify_all();
      return true;
    }
    if (cmd == "/plan" && arg.empty()) {
      term.progress("plan", "Mode: " + work_mode_name(engine.work_mode()) +
                                "\nPlan file: " +
                                safe(engine.plan().plan_path().string()));
      return true;
    }
    if (cmd == "/build" && arg.empty()) {
      term.progress("mode", "Mode: " + work_mode_name(engine.work_mode()) +
                                "\nRun /build after this turn to switch modes.");
      return true;
    }
    if (cmd == "/agent" && arg.empty()) {
      term.progress("agents",
                    format_agents_summary(engine.available_agents(),
                                          engine.active_agent()));
      return true;
    }
    if (cmd == "/hooks" && arg.empty()) {
      term.progress("hooks", format_hooks_summary(engine.hook_summary()));
      return true;
    }
    if (cmd == "/todos" && arg.empty()) {
      auto todos = engine.current_todos();
      term.progress("todos", todo_badge(todos).empty()
                                 ? "No tasks recorded."
                                 : safe(redact(format_todos(todos))));
      return true;
    }
    if (cmd == "/approve" && arg.empty()) {
      if (!resolve_confirm(parse_confirm_reply("")))
        throw invalid_argument("No pending shell confirmation");
      term.progress("mode", "Approved pending shell action(s)");
      return true;
    }
    if (cmd == "/reject") {
      if (!resolve_confirm(
              parse_confirm_reply(arg.empty() ? "Rejected by user" : arg)))
        throw invalid_argument("No pending shell confirmation");
      term.progress("mode", "Rejected pending shell action(s)");
      return true;
    }
    if ((cmd == "/yolo" || cmd == "/human") && arg.empty()) {
      if (!resolve_confirm(parse_confirm_reply(cmd)))
        throw invalid_argument("No pending shell confirmation");
      const string next_mode = cmd.substr(1);
      cfg["execution_mode"] = next_mode;
      term.progress("mode", "Execution mode  " + next_mode);
      return true;
    }
    if (cmd == "/mode") {
      if (arg.empty()) {
        term.progress("mode", mode_status());
        return true;
      }
      if ((arg == "yolo" || arg == "human") &&
          resolve_confirm(parse_confirm_reply("/" + arg))) {
        cfg["execution_mode"] = arg;
        term.progress("mode", "Execution mode  " + arg);
        return true;
      }
      return false;
    }
    auto key = model_key(cmd);
    if (!key.empty() && !arg.empty()) {
      j.event("command", {{"name", cmd}, {"argument", arg}});
      select_model(key, arg, true);
      term.progress(model_label(key),
                    model_selection(cfg, key) + "  ·  next request");
    } else if (cmd == "/usage" && arg.empty())
      term.progress("usage", usage_table(j.stats()));
    else if (cmd == "/agents" && arg.empty())
      term.progress("agents", agent_summary(j));
    else if (cmd == "/agents" && arg == "reports")
      term.progress("agents", dump(j.insights("handoffs"), 2));
    else if (cmd == "/jobs")
      term.progress("jobs", job_summary(engine.shell_jobs(arg)));
    else if (cmd == "/session" && arg.empty())
      term.progress("session", checkpoint());
    else if (cmd == "/help")
      term.progress(
          "help",
          command_help(arg.empty() || arg.starts_with("/") ? arg : "/" + arg));
    else
      return false;
    return true;
  };
  int exit_code = 0;
  while (!stopping) {
    interrupted = 0;
    if (stopping)
      break;
    cfg["_model_stats"] = j.stats().value("by_model", Json::object());
    cfg["_quota"] = quotas.current;
    cfg["_profile_names"] = Json::array();
    if (prefs.contains("profiles") && prefs.at("profiles").is_object())
      for (const auto &[id, profile] : prefs.at("profiles").items())
        cfg["_profile_names"].push_back(id);
    auto line = once ? single
                     : term.prompt(
                           cfg, j, inventory, tick,
                           [&]() { return quota_line(quotas.current); },
                           [&] { return catalogs.browse(); });
    if (!line || stopping)
      break;
    string input = trim(*line);
    if (input.empty()) {
      if (once)
        return 2;
      continue;
    }
    auto pos = input.find_first_of(" \t\n");
    string cmd = input.substr(0, pos),
           arg = pos == string::npos ? "" : trim(input.substr(pos + 1));
    if (cmd == "/quit" || cmd == "/exit")
      break;
    try {
      if (input.starts_with("/"))
        j.event("command", {{"name", cmd}, {"argument", arg}});
      auto key = model_key(cmd);
      auto show = [&](const Json &value) {
        term.print(safe(redact(dump(value, 2))) + "\n");
      };
      if (!key.empty()) {
        if (!arg.empty())
          select_model(key, arg, false);
        term.selection(model_label(key), model_selection(cfg, key));
        if (arg.empty() && !interactive) {
          catalogs.browse(true);
          show(Commands(cfg, j.id, inventory).model_catalog(cmd));
        }
      } else if (cmd == "/models") {
        term.print(safe(redact(show_models(arg))));
      } else if (cmd == "/models-refresh") {
        if (arg.empty())
          show(inventory_providers(cfg));
        else
          show(catalogs.refresh(arg));
      } else if (cmd == "/help") {
        string target = arg.empty() || arg.starts_with("/") ? arg : "/" + arg;
        term.print(command_help(target) + "\n");
        if (!model_key(target).empty() || target == "/capabilities") {
          catalogs.browse(true);
          show(Commands(cfg, j.id, inventory).model_catalog(target));
        }
      } else if (cmd == "/sessions" || (cmd == "/resume" && arg.empty()))
        term.print(session_list(state));
      else if (cmd == "/resume") {
        if (once)
          throw invalid_argument("Use makorin resume ID to reopen a session");
        if (arg == j.id)
          throw invalid_argument("Already in this session");
        // Acquire the destination lock while the current journal is still
        // usable.
        auto candidate = make_unique<Journal>(state, arg, root);
        auto restored = c;
        restored.update(candidate->models);
        if (restored.contains("decision_model") &&
            restored["decision_model"].is_string() &&
            !restored["decision_model"].get<string>().empty() &&
            !decision_model(restored["decision_model"].get<string>()))
          restored["decision_model"] = "";
        validate_settings(restored);
        next_session = std::move(candidate);
        break;
      } else if (cmd == "/session")
        term.print(checkpoint() + "\n");
      else if (cmd == "/knowledge" || cmd == "/evidence")
        show(j.knowledge(root, arg));
      else if (cmd == "/requirements")
        show(j.insights("requirements"));
      else if (cmd == "/graph")
        show(j.insights("graph"));
      else if (cmd == "/jobs" && interactive)
        term.progress("jobs", job_summary(engine.shell_jobs(arg)));
      else if (cmd == "/jobs")
        show(engine.shell_jobs(arg));
      else if (cmd == "/agents" && arg == "reports")
        show(j.insights("handoffs"));
      else if (cmd == "/agents" && interactive)
        term.progress("agents", agent_summary(j));
      else if (cmd == "/agents")
        show(Json{{"active", j.dashboard()["agents"]},
                  {"roster", j.insights("team")},
                  {"handoffs", j.insights("handoffs")}});
      else if (cmd == "/retrieval")
        show(j.insights("retrieval"));
      else if (cmd == "/decisions")
        show(Json{{"advice", j.insights("decision_log")},
                  {"actions", j.insights("why")}});
      else if (cmd == "/why" || cmd == "/learning") {
        auto rows = cmd == "/why"
                        ? j.insights("why")
                        : Json{{"operations", j.insights("signals")},
                               {"outcomes_by_task", j.insights("outcomes")},
                               {"prefetch", j.insights("prefetch")},
                               {"specialists", j.insights("specialists")}};
        if (arg.empty())
          show(rows);
        else {
          auto to_low = [](string v) {
            transform(v.begin(), v.end(), v.begin(),
                      [](unsigned char ch) { return char(tolower(ch)); });
            return v;
          };
          string needle = to_low(arg);
          Json matched = rows.is_array() ? Json::array() : Json::object();
          if (rows.is_array()) {
            for (const auto &row : rows)
              if (to_low(dump(row)).find(needle) != string::npos)
                matched.push_back(row);
          } else {
            for (auto &[key, row] : rows.items())
              if (to_low(key).find(needle) != string::npos ||
                  to_low(dump(row)).find(needle) != string::npos)
                matched[key] = row;
          }
          if (matched.empty())
            term.print("No matches\n");
          else
            show(matched);
        }
      } else if (cmd == "/health") {
        auto stats = j.stats();
        show(Json{{"progress", j.insights("progress")},
                  {"tool_observations", j.insights("signals")},
                  {"unresolved", j.dashboard()["failures"]},
                  {"pending", j.pending_requests().size()},
                  {"tool_failures", stats.value("tool_failures", 0)},
                  {"unpriced", stats.value("unpriced", 0)},
                  {"unpriced_requests", stats.value("unpriced_requests", 0)},
                  {"compactions", stats.value("compactions", 0)}});
      } else if (cmd == "/intelligence")
        show(Json{{"session", j.insights("goal").is_object() ? "goal" : "standard"},
                  {"change_review", "plan, read back each batch, verify evidence"},
                  {"verification", cfg.value("minimum_verification", "auto")},
                  {"context", "weighted excerpts and paired receipts"},
                  {"retrieval", "BM25F + concept aliases, RRF, MMR"},
                  {"decision_model", cfg.at("decision_model")},
                  {"recent", j.insights("why")}});
      else if (cmd == "/tools") {
        auto all = capability_index(state, cfg, tool_specs(false),
                                    skill_catalog(root), j.insights("signals"));
        if (arg.empty()) {
          size_t utilities = 0;
          ostringstream listing;
          for (auto &r : all)
            if (r["kind"] == "utility")
              ++utilities;
            else
              listing << safe(r.value("kind", "") + "  " + r.value("name", ""))
                      << "\n";
          listing << utilities
                  << " installed utilities. Search with /tools NAME\n";
          term.print(listing.str());
        } else
          show(rank_capabilities(all, arg, 12));
      } else if (cmd == "/verify") {
        if (!arg.empty()) {
          if (arg != "auto")
            strength(arg);
          cfg["minimum_verification"] = arg;
        }
        term.print("Minimum verification  " +
                   cfg.value("minimum_verification", "auto") + "\n");
      } else if (cmd == "/mode") {
        if (arg.empty()) {
          term.print("Execution mode  " + mode_status() + "\n");
        } else {
          auto m = parse_execution_mode(arg);
          cfg["execution_mode"] = execution_mode_name(m);
          engine.configure(cfg);
          term.print("Execution mode  " + execution_mode_name(m) + "\n");
        }
      } else if (cmd == "/sh") {
        if (arg.empty())
          throw invalid_argument("/sh COMMAND");
        engine.configure(cfg);
        auto res = engine.run_human_command(arg);
        term.print(format_human_shell_result(res));
      } else if (cmd == "/compare") {
        istringstream words(arg);
        vector<string> ids;
        for (string id; words >> id;)
          ids.push_back(id);
        if (ids.size() < compare_min || ids.size() > compare_max)
          throw invalid_argument("/compare requires two to six model IDs");
        catalogs.browse(true);
        show(model_comparison(cfg, inventory, ids));
      } else if (cmd == "/favorite") {
        auto favorites = cfg.value("favorites", vector<string>{});
        if (!arg.empty()) {
          capabilities(cfg, arg);
          persist([&](Json &latest) {
            favorites = latest.value("favorites", favorites);
            if (!erase(favorites, arg))
              favorites.push_back(arg);
            latest["favorites"] = favorites;
          });
          cfg["favorites"] = favorites;
        }
        show(favorites);
      } else if (cmd == "/profile") {
        prefs = read_settings(preferences);
        if (arg.empty()) {
          show(prefs.value("profiles", Json::object()));
          if (once)
            break;
          continue;
        }
        istringstream words(arg);
        string op, name, extra;
        words >> op >> name;
        if (name.empty() || name.size() > 64 || words >> extra ||
            redact(name) != name)
          throw invalid_argument("/profile save NAME or /profile load NAME");
        if (op == "save") {
          auto profile = models(cfg);
          profile["effort"] = cfg.value("effort", "auto");
          persist([&](Json &latest) { latest["profiles"][name] = profile; });
        } else if (op == "load") {
          auto profile = prefs.at("profiles").at(name);
          auto proposed = cfg;
          for (auto &[field, value] : profile.items()) {
            if (field != "effort" && !models(cfg).contains(field))
              throw invalid_argument("Unsupported profile field");
            if (field != "effort" && !value.get<string>().empty()) {
              auto caps = capabilities(cfg, value);
              if (field == "decision_model" &&
                  !decision_model(value.get<string>()))
                throw invalid_argument(
                    "Incompatible decision model in saved profile");
              if (field == "decision_model") {
                catalogs.resolve(value.get<string>());
                check_decision_inventory(value.get<string>());
              }
              if (field == "embedding_model"
                      ? !supports_embeddings(caps)
                      : (caps["chat"] == false && !(field == "decision_model" &&
                                                    native_decision(value))))
                throw invalid_argument("Incompatible role in saved profile");
            }
            proposed[field] = value;
          }
          validate_settings(proposed);
          auto persisted = models(proposed);
          if (profile.contains("effort"))
            persisted["effort"] = proposed.value("effort", "auto");
          remember(persisted);
          for (auto &[field, value] : profile.items())
            cfg[field] = value;
          auto snapshot = models(cfg);
          if (profile.contains("effort"))
            snapshot["effort"] = cfg.value("effort", "auto");
          j.event("models", snapshot);
          quotas.selection_changed();
          catalogs.changed_selection();
        } else
          throw invalid_argument("/profile save NAME or /profile load NAME");
        show(prefs.at("profiles").at(name));
      } else if (cmd == "/cache")
        show(cache_stats(j.stats()));
      else if (cmd == "/usage") {
        term.print(safe(usage_table(j.stats())));
        auto windows = quota_line(quotas.current);
        if (!windows.empty())
          term.print("  " + windows + "\n");
      } else if (cmd == "/quota") {
        show(quotas.read());
      } else if (cmd == "/git") {
        auto view = arg.empty() ? "status" : arg;
        auto space = view.find(' ');
        Json params = {{"view", view.substr(0, space)}};
        if (space != string::npos)
          params["path"] = trim(view.substr(space + 1));
        auto result = inspect("git", params);
        if (interactive &&
            (params["view"] == "patch" || params["view"] == "staged-patch"))
          term.print(safe(result.at("stdout")) + safe(result.at("stderr")) +
                     "\n");
        else
          show(result);
        if (!interactive && result.value("code", 0))
          exit_code = interrupted ? 130 : 1;
      } else if (cmd == "/resources")
        show(resources());
      else if (cmd == "/cleanup")
        show(engine.leftovers());
      else if (cmd == "/capabilities") {
        auto model = arg.empty() ? cfg.at("model").get<string>() : arg;
        catalogs.resolve(model);
        show(capabilities(cfg, model));
      } else if (cmd == "/mcp")
        show(inspect("mcp_list",
                     arg.empty() ? Json::object() : Json{{"server", arg}}));
      else if (cmd == "/lsp") {
        if (arg.empty() || arg == "status")
          show(engine.lsp_status());
        else if (arg == "shutdown")
          show(engine.lsp_shutdown());
        else
          throw invalid_argument("Use /lsp [status|shutdown]");
      } else if (cmd == "/spills") {
        show(engine.spills(arg));
      } else if (cmd == "/search-sessions") {
        if (arg.empty())
          throw invalid_argument("Use /search-sessions QUERY");
        show(SessionSearchIndex(state).search(arg));
      } else if (cmd == "/title") {
        if (arg.empty()) {
          auto info = session_lineage_info(state);
          string current_title;
          for (const auto &row : info)
            if (row.value("id", "") == j.id)
              current_title = row.value("title", "");
          term.print((current_title.empty() ? "(untitled)"
                                            : safe(current_title)) +
                     "\n");
        } else {
          show(set_session_title(j, arg, "user"));
        }
      } else if (cmd == "/lineage") {
        term.print(safe(format_lineage_tree(state, j.id)) + "\n");
      } else if (cmd == "/fork" || cmd == "/rewind") {
        optional<size_t> keep_turns;
        size_t rewind_n = 0;
        if (!arg.empty()) {
          if (arg.find_first_not_of("0123456789") != string::npos ||
              arg.size() > 9)
            throw invalid_argument(cmd == "/fork" ? "Use /fork [TURNS]"
                                                  : "Use /rewind [N]");
          size_t val = stoull(arg);
          if (cmd == "/fork")
            keep_turns = val;
          else
            rewind_n = val;
        }
        auto created =
            fork_session(state, root, j, cmd == "/fork" ? "fork" : "rewind",
                         keep_turns, rewind_n);
        if (once) {
          created["resume"] = "makorin resume " + created.at("id").get<string>();
          show(created);
        } else {
          auto new_id = created.at("id").get<string>();
          auto candidate = make_unique<Journal>(state, new_id, root);
          auto restored = c;
          restored.update(candidate->models);
          if (restored.contains("decision_model") &&
              restored["decision_model"].is_string() &&
              !restored["decision_model"].get<string>().empty() &&
              !decision_model(restored["decision_model"].get<string>()))
            restored["decision_model"] = "";
          validate_settings(restored);
          term.print((cmd == "/fork" ? "Forked -> " : "Rewound -> ") + new_id +
                     "  (makorin resume " + new_id + ")\n");
          next_session = std::move(candidate);
          break;
        }
      } else if (cmd == "/peers")
        show(b.peers());
      else if (cmd == "/inbox") {
        show(j.mail(b, true));
      } else if (cmd == "/skills")
        show(arg.empty() ? skill_catalog(root) : skills(root, arg));
      else if (cmd == "/note") {
        if (arg.empty())
          throw invalid_argument("/note TEXT");
        j.event("note", {{"text", arg}});
        term.print("Recorded\n");
      } else if (cmd == "/history" || cmd == "/notes") {
        term.print(
            safe(j.recall(arg, 6000,
                          cmd == "/notes" ? Recall::notes : Recall::history)) +
            "\n");
        term.print("Recent search · last 2 MiB of up to 12 sessions\n", true);
      } else if (cmd == "/index" || cmd == "/semantic") {
        string scope;
        int offset = 0;
        for (;;) {
          if (cmd == "/semantic" &&
              (arg == "--offset" || arg.starts_with("--offset "))) {
            istringstream parts(arg.size() > 8 ? arg.substr(8) : "");
            string value;
            if (!(parts >> value) || value.size() > 9 ||
                value.find_first_not_of("0123456789") != string::npos)
              throw invalid_argument("Expected --offset NUMBER");
            offset = stoi(value);
            getline(parts, arg, '\0');
            arg = parts.eof() && parts.fail() ? "" : trim(arg);
          } else if (arg == "--in" || arg.starts_with("--in ")) {
            string rest = trim(arg.size() > 4 ? arg.substr(4) : "");
            if (rest.starts_with("\"")) {
              bool escaped = false, closed = false;
              for (size_t i = 1; i < rest.size(); ++i) {
                if (escaped)
                  escaped = false;
                else if (rest[i] == '\\')
                  escaped = true;
                else if (rest[i] == '"') {
                  closed = true;
                  break;
                }
              }
              if (!closed)
                throw invalid_argument("Unclosed quote in --in DIR");
            }
            istringstream parts(rest);
            if (!(parts >> quoted(scope)) || scope.empty())
              throw invalid_argument("Expected --in DIR");
            getline(parts, arg, '\0');
            arg = parts.eof() && parts.fail() ? "" : trim(arg);
          } else {
            break;
          }
        }
        if (cmd == "/semantic" && arg.empty())
          throw invalid_argument("Expected a semantic query");
        show(inspect("search", {{"query", arg},
                                {"scope", scope},
                                {"offset", offset},
                                {"semantic", cmd == "/semantic"}}));
      } else if (cmd == "/export") {
        if (arg.empty())
          throw invalid_argument("/export PATH");
        if (arg.starts_with("~/")) {
          auto home = env("HOME");
          if (home.empty())
            throw invalid_argument("HOME is not set");
          arg = home + arg.substr(1);
        }
        if (arg.ends_with(".traj.json")) {
          save_trajectory(arg,
                          build_trajectory(j, cfg, MAKORIN_VERSION,
                                           engine.exit_status(),
                                           engine.submission()),
                          false);
        } else {
          j.export_log(arg);
        }
        term.print("Saved  " + safe(arg) + "\n");
      } else if (cmd == "/plan") {
        if (!arg.empty())
          throw invalid_argument("Usage: /plan");
        engine.set_work_mode(WorkMode::plan);
        term.print("Mode: plan (read-only)\nPlan file: " +
                   safe(engine.plan().plan_path().string()) + "\n");
      } else if (cmd == "/build") {
        if (!arg.empty())
          throw invalid_argument("Usage: /build");
        engine.set_work_mode(WorkMode::build);
        term.print("Mode: build\n");
      } else if (cmd == "/agent") {
        if (arg.empty()) {
          term.print(format_agents_summary(engine.available_agents(),
                                           engine.active_agent()) +
                     "\n");
        } else {
          auto result = engine.set_agent(arg);
          if (result.is_object() && result.contains("error")) {
            term.print("Error: " + safe(redact(result.value("error", ""))) +
                       "\n");
            if (!interactive)
              exit_code = 1;
          } else {
            string active_name =
                result.is_object()
                    ? result.value("agent", result.value("name", arg))
                    : arg;
            term.print("Agent: " + safe(redact(active_name)) + "\n");
            if (result.is_object() && result.contains("exclude_tools") &&
                result["exclude_tools"].is_array() &&
                !result["exclude_tools"].empty())
              term.print("Excluded tools: " +
                         safe(dump(result["exclude_tools"])) + "\n");
          }
        }
      } else if (cmd == "/hooks") {
        if (!arg.empty())
          throw invalid_argument("Usage: /hooks");
        term.print(format_hooks_summary(engine.hook_summary()) + "\n");
      } else if (cmd == "/todos") {
        if (!arg.empty())
          throw invalid_argument("Usage: /todos");
        auto todos = engine.current_todos();
        term.print((todo_badge(todos).empty()
                        ? "No tasks recorded."
                        : safe(redact(format_todos(todos)))) +
                   "\n");
      } else if (!input.starts_with("/") &&
                 parse_execution_mode(cfg.value("execution_mode", "yolo")) ==
                     ExecutionMode::human) {
        engine.configure(cfg);
        auto res = engine.run_human_command(input);
        term.print(format_human_shell_result(res));
      } else {
        bool goal = cmd == "/goal";
        bool summary = cmd == "/summary";
        if (goal) {
          if (arg.empty()) {
            auto current_goal = j.insights("goal");
            if (current_goal.is_object())
              show(Json{{"goal", current_goal}, {"usage", "/goal TASK"}});
            else
              term.print("No active goal. Usage: /goal TASK\n");
            if (once)
              break;
            continue;
          }
          input = arg;
        } else if (summary) {
          if (!arg.empty())
            throw invalid_argument("Usage: /summary");
        } else if (cmd != "/retry" && input.starts_with("/")) {
          auto custom =
              discover_custom_commands(cfg, root, builtin_command_names());
          auto found = custom.find(cmd.substr(1));
          if (found == custom.end())
            throw invalid_argument("Unknown command. Try /help");
          input = expand_command_template(found->second.body, arg, root);
        }
        engine.configure(cfg);
        b.heartbeat(true);
        string answer;
        if (summary && !interactive) {
          answer = engine.summarize_session();
        } else {
          auto job = async(launch::async, [&] {
            if (summary)
              return engine.summarize_session();
            return cmd == "/retry" ? engine.retry(arg) : engine.ask(input, goal);
          });
          answer = term.await(
              j, job, interactive, cfg, inventory,
              [&] { return catalogs.browse(); },
              [&](int frame) {
                if (frame && frame % 240 == 0) {
                  b.heartbeat(true);
                  j.event("resources", resources());
                }
                quotas.poll();
              },
              [&](const string &correction) {
                auto d = parse_confirm_reply(correction);
                if (resolve_confirm(d)) {
                  if (d.kind == ConfirmDecision::Kind::switch_yolo) {
                    cfg["execution_mode"] = "yolo";
                    term.progress("mode", "Execution mode  yolo");
                  } else if (d.kind == ConfirmDecision::Kind::switch_human) {
                    cfg["execution_mode"] = "human";
                    term.progress("mode", "Execution mode  human");
                  } else {
                    term.progress("mode", "Rejected pending shell action(s)");
                  }
                  return true;
                }
                return engine.steer(correction);
              },
              live_command);
        }
        term.answer(answer);
        if (!interactive) {
          if (interrupted)
            exit_code = 130;
          else if (engine.incomplete() && exit_code == 0)
            exit_code = 2;
        }
        b.heartbeat(false);
        if (live_quota && !interrupted)
          quotas.request();
      }
    } catch (const exception &e) {
      string msg = interrupted
                       ? "Cancelled. Completed actions remain in /history."
                       : redact(e.what());
      j.event("failure", {{"error", msg}});
      term.progress("error", msg);
      if (!interactive)
        exit_code = interrupted ? 130 : 1;
      b.heartbeat(false);
    }
    if (once)
      break;
  }
  // Peer sweepers may remove an orphan inbox after its owner exits.
  b.unregister();
  j.mail(b);
  auto cleanup = engine.leftovers();
  j.event(
      "stop",
      {{"resources", resources()}, {"cleanup", cleanup}, {"usage", j.stats()}});
  if (!cleanup.at("review_before_removal").empty())
    term.print("Review before removing  " +
                   safe(dump(cleanup["review_before_removal"])) + "\n",
               true);
  term.print("Resume  " + checkpoint() + "\n", true);
  // A quota read can outlive the last prompt. Wake its subprocess on exit.
  interrupted = 1;
  return stopping ? 128 + stopping : exit_code;
}
int start(int argc, char **argv) {
  setlocale(LC_ALL, "");
  umask(0077);
  signal(SIGPIPE, SIG_IGN);
  struct sigaction act{};
  act.sa_handler = signal_handler;
  sigemptyset(&act.sa_mask);
  sigaction(SIGINT, &act, nullptr);
  sigaction(SIGTERM, &act, nullptr);
  sigaction(SIGHUP, &act, nullptr);
  vector<string> config_specs;
  Json cli_overrides = Json::object();
  int i = 1;
  auto require_value = [&](const char *flag) -> string {
    if (i + 1 >= argc)
      throw invalid_argument(string(flag) + " requires a value");
    return argv[++i];
  };
  for (; i < argc; ++i) {
    string_view arg = argv[i];
    if (arg == "--config") {
      config_specs.push_back(require_value("--config"));
    } else if (arg == "--set") {
      string spec = require_value("--set");
      if (spec.find('=') == string::npos)
        throw invalid_argument("--set requires KEY.PATH=VALUE");
      config_specs.push_back(std::move(spec));
    } else if (arg == "-o" || arg == "--output") {
      string path = require_value(arg == "-o" ? "-o" : "--output");
      if (path.empty() || path.find('\0') != string::npos)
        throw invalid_argument("Invalid trajectory output path");
      cli_overrides["trajectory_output"] = std::move(path);
    } else if (arg == "--mode") {
      auto m = parse_execution_mode(require_value("--mode"));
      cli_overrides["execution_mode"] = execution_mode_name(m);
    } else if (arg == "--yolo") {
      cli_overrides["execution_mode"] = "yolo";
    } else if (arg == "--wall-time") {
      cli_overrides["wall_time_limit_seconds"] = parse_nonneg_int_bounded(
          require_value("--wall-time"), 86400, "--wall-time");
    } else if (arg == "--cost-limit") {
      cli_overrides["cost_limit_usd"] =
          parse_nonneg_double(require_value("--cost-limit"), "--cost-limit");
    } else if (arg == "--text-actions") {
      cli_overrides["action_mode"] = "text";
    } else {
      break;
    }
  }
  string op = i < argc ? argv[i] : "";
  if (op == "--help" || op == "-h") {
    cout << command_help() << "\n";
    return 0;
  }
  if (i == 1 && argc == 2 &&
      (op == "--constitution" || op == "--delivery-guide")) {
    cout << (op == "--constitution" ? constitution : delivery_markdown);
    return 0;
  }
  if (i == 1 && argc == 2 &&
      (op == "--slop-guide" || op == "--harness-guide" ||
       op == "--engineering-guide")) {
    cout << (op == "--slop-guide" ? guide_markdown
             : op == "--harness-guide" ? harness_markdown
                                        : engineering_markdown);
    return 0;
  }
  if (op == "--version") {
    cout << "makorin " MAKORIN_VERSION "\n";
    return 0;
  }
  if (op == "inspect") {
    string target;
    optional<size_t> step_opt;
    bool summary_only = false;
    bool json_out = false;
    bool show_reasoning = true;
    for (int j = i + 1; j < argc; ++j) {
      string_view a = argv[j];
      if (a == "--step") {
        if (j + 1 >= argc)
          throw invalid_argument("--step requires a 1-based step number");
        auto n = parse_nonneg_int_bounded(argv[++j], 10000000, "--step");
        if (n < 1)
          throw invalid_argument("--step must be >= 1");
        step_opt = static_cast<size_t>(n - 1);
      } else if (a == "--summary") {
        summary_only = true;
      } else if (a == "--json") {
        json_out = true;
      } else if (a == "--no-reasoning") {
        show_reasoning = false;
      } else if (a.starts_with("-")) {
        throw invalid_argument("Unknown inspect option: " + string(a));
      } else if (target.empty()) {
        target = string(a);
      } else {
        throw invalid_argument("Unexpected inspect argument: " + string(a));
      }
    }
    if (target.empty())
      throw invalid_argument(
          "Usage: makorin inspect TARGET [--step N] [--summary] [--json] "
          "[--no-reasoning]");
    auto root = fs::canonical(fs::current_path());
    auto state = workspace_state(root);
    auto files = discover_trajectories(target, state);
    return run_trajectory_inspector(files, step_opt, summary_only, json_out,
                                    show_reasoning);
  }
  auto c = configuration();
  if (!config_specs.empty())
    c = apply_config_overlays(std::move(c), config_specs,
                              config_path().parent_path());
  if (!cli_overrides.empty())
    c = recursive_merge(c, cli_overrides);
  validate_settings(c);
  if (op == "doctor")
    return doctor(c);
  auto root = fs::canonical(fs::current_path());
  auto state = workspace_state(root);
  if (op == "sessions") {
    cout << session_list(state);
    return 0;
  }
  if (op == "serve") {
    ServeOptions opts;
    auto parse_pos_int = [](const char *flag, const string &raw) -> int {
      if (raw.empty() || raw.find_first_not_of("0123456789") != string::npos)
        throw invalid_argument(string(flag) + " requires a positive integer");
      size_t pos = 0;
      unsigned long val = 0;
      try {
        val = stoul(raw, &pos, 10);
      } catch (const exception &) {
        throw invalid_argument(string(flag) + " value out of range");
      }
      if (pos != raw.size() || val == 0 ||
          val > static_cast<unsigned long>(numeric_limits<int>::max()))
        throw invalid_argument(string(flag) + " requires a positive integer");
      return static_cast<int>(val);
    };
    auto parse_pos_double = [](const char *flag, const string &raw) -> double {
      if (raw.empty() ||
          !(isdigit(static_cast<unsigned char>(raw[0])) || raw[0] == '.'))
        throw invalid_argument(string(flag) + " requires a positive number");
      size_t pos = 0;
      double val = 0.0;
      try {
        val = stod(raw, &pos);
      } catch (const exception &) {
        throw invalid_argument(string(flag) + " value out of range");
      }
      if (pos != raw.size() || !isfinite(val) || val <= 0.0)
        throw invalid_argument(string(flag) + " requires a positive number");
      return val;
    };
    for (int i = 2; i < argc; ++i) {
      string flag = argv[i];
      auto need_value = [&]() -> string {
        if (i + 1 >= argc)
          throw invalid_argument("Missing value for " + flag);
        return argv[++i];
      };
      if (flag == "--max-rounds")
        opts.max_rounds = parse_pos_int("--max-rounds", need_value());
      else if (flag == "--timeout")
        opts.timeout_sec = parse_pos_double("--timeout", need_value());
      else if (flag == "--answer-timeout")
        opts.answer_timeout = parse_pos_double("--answer-timeout", need_value());
      else
        throw invalid_argument("Unknown flag for serve: " + flag);
    }
    Journal journal(state, "", root);
    Bridge bridge(journal.id, root);
    return run_serve(journal, bridge, c, opts);
  }
  bool once = op == "-p" || op == "--print";
  string id;
  if (op == "resume" || op == "--resume") {
    if (i + 2 != argc)
      throw invalid_argument("Usage: makorin resume ID");
    id = argv[i + 1];
    if (id.empty())
      throw invalid_argument("Session ID required");
  } else if ((once && i + 2 != argc) || (!once && i < argc))
    throw invalid_argument("Run makorin --help for usage");
  Terminal term(!once);
  auto active = make_unique<Journal>(state, id, root);
  auto single = once ? optional<string>(argv[i + 1]) : nullopt;
  int status = 0;
  for (;;) {
    interrupted = 0;
    unique_ptr<Journal> next;
    auto result = run_session(*active, c, term, single, next);
    if (result)
      status = result;
    if (!next || stopping)
      return status;
    active = std::move(next);
  }
}
} // namespace
} // namespace mk
int main(int argc, char **argv) {
  if (argc > 1 && std::string_view(argv[0]) == "/makorin-capture")
    return mk::capture_outputs(argc, argv);
  try {
    return mk::start(argc, argv);
  } catch (const std::exception &e) {
    std::cerr << "makorin: " << mk::safe(mk::redact(e.what())) << "\n";
    return 1;
  }
}
