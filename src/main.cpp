#include "actions.hpp"
#include "antigravity.hpp"
#include "commands.hpp"
#include "constitution.hpp"
#include "engine.hpp"
#include "provider.hpp"
#include "terminal.hpp"
#include "version.hpp"
#include <algorithm>
#include <atomic>
#include <clocale>
#include <ctime>
#include <future>
#include <iomanip>
#include <iostream>
#include <sstream>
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
      for (auto n = next.fetch_add(1); n < servers.size(); n = next.fetch_add(1)) {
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
  return stopping ? 128 + stopping : interrupted ? 130 : code;
}
Json models(const Json &c) {
  Json m = Json::object();
  for (auto k : {"model", "sub_model", "decision_model", "review_model",
                 "embedding_model"})
    m[k] = c.at(k);
  return m;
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
                          return Json{{"status", "unavailable"},
                                      {"reason", "invalid quota configuration"}};
                        }
                      })});
      requested = false;
    }
  }
  void request() {
    requested = none_of(jobs.begin(), jobs.end(),
                        [&](const Job &job) { return job.generation == generation; });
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
  if (!j.models.empty())
    c.update(j.models);
  j.event("models", models(c));
  Engine engine(j, b, c,
                [&](string who, string what) { term.progress(who, what); });
  auto &cfg = engine.config;
  if (!once)
    term.welcome(j, cfg.at("model"));
  else
    cerr << "Session  " << j.id << "\n";
  auto checkpoint = [&]() { return "makorin resume " + j.id; };
  long long beat = 0;
  Catalog catalogs(cfg);
  const auto &inventory = catalogs.inventory;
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
  int exit_code = 0;
  while (!stopping) {
    interrupted = 0;
    if (stopping)
      break;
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
      auto show = [](const Json &value) {
        cout << safe(redact(dump(value, 2))) << "\n";
      };
      if (!key.empty()) {
        if (arg == "off" && key != "model") {
          cfg[key] = "";
          j.event("models", models(cfg));
        } else if (!arg.empty()) {
          if (arg.find_first_of("<>") != string::npos)
            throw invalid_argument("Replace the placeholder with a model ID");
          catalogs.resolve(arg);
          auto caps = capabilities(cfg, arg);
          if (key == "embedding_model" && !supports_embeddings(caps))
            throw invalid_argument("This model does not support embeddings");
          if (key != "embedding_model" && caps.at("chat") == false &&
              !(key == "decision_model" && native_decision(arg)))
            throw invalid_argument("This model has chat disabled");
          if (cfg.at(key) != arg) {
            cfg[key] = arg;
            catalogs.changed_selection();
            j.event("models", models(cfg));
            if (key == "model") {
              quotas.selection_changed();
              if (live_quota)
                quotas.request();
            }
          }
        }
        term.selection(model_label(key), model_selection(cfg, key));
        if (arg.empty()) {
          catalogs.browse(true);
          show(Commands(cfg, j.id, inventory).model_catalog(cmd));
        }
      } else if (cmd == "/models-refresh") {
        if (arg.empty())
          show(inventory_providers(cfg));
        else
          show(catalogs.refresh(arg));
      } else if (cmd == "/help") {
        string target = arg.empty() || arg.starts_with("/") ? arg : "/" + arg;
        cout << command_help(target) << "\n";
        if (!model_key(target).empty() || target == "/capabilities") {
          catalogs.browse(true);
          show(Commands(cfg, j.id, inventory).model_catalog(target));
        }
      } else if (cmd == "/sessions" || (cmd == "/resume" && arg.empty()))
        cout << session_list(state);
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
        validate_settings(restored);
        next_session = std::move(candidate);
        break;
      } else if (cmd == "/session")
        cout << checkpoint() << "\n";
      else if (cmd == "/usage") {
        cout << safe(usage_table(j.stats()));
        auto windows = quota_line(quotas.current);
        if (!windows.empty())
          cout << "  " << windows << "\n";
      } else if (cmd == "/quota") {
        show(quotas.read());
      } else if (cmd == "/git") {
        auto view = arg.empty() ? "status" : arg;
        auto space = view.find(' ');
        Json params = {{"view", view.substr(0, space)}};
        if (space != string::npos)
          params["path"] = trim(view.substr(space + 1));
        auto result = engine.inspect("git", params);
        if (interactive &&
            (params["view"] == "patch" || params["view"] == "staged-patch"))
          cout << safe(result.at("stdout")) << safe(result.at("stderr"))
               << "\n";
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
        show(engine.inspect("mcp_list", arg.empty() ? Json::object()
                                                    : Json{{"server", arg}}));
      else if (cmd == "/peers")
        show(b.peers());
      else if (cmd == "/inbox") {
        show(j.mail(b, true));
      } else if (cmd == "/skills")
        show(arg.empty() ? skill_catalog(root) : skills(root, arg));
      else if (cmd == "/note") {
        if (arg.empty())
          throw invalid_argument("/note TEXT");
        j.event("note", {{"text", arg}});
        cout << "Recorded\n";
      } else if (cmd == "/history" || cmd == "/notes") {
        cout << safe(
                    j.recall(arg, 6000,
                             cmd == "/notes" ? Recall::notes : Recall::history))
             << "\n";
        cerr << "Recent search · last 2 MiB of up to 12 sessions\n";
      } else if (cmd == "/index" || cmd == "/semantic") {
        string scope;
        if (arg == "--in" || arg.starts_with("--in ")) {
          istringstream parts(arg.substr(4));
          if (!(parts >> quoted(scope)) || scope.empty())
            throw invalid_argument("Expected --in DIR");
          getline(parts, arg, '\0');
          arg = parts.eof() && parts.fail() ? "" : trim(arg);
        }
        show(engine.inspect("search", {{"query", arg},
                                       {"scope", scope},
                                       {"semantic", cmd == "/semantic"}}));
      } else if (cmd == "/export") {
        if (arg.empty())
          throw invalid_argument("/export PATH");
        if (arg.starts_with("~/"))
          arg = env("HOME") + arg.substr(1);
        j.export_log(arg);
        cout << "Saved  " << safe(arg) << "\n";
      } else {
        bool goal = cmd == "/goal";
        if (goal)
          input = arg;
        else if (cmd != "/retry" && input.starts_with("/"))
          throw invalid_argument("Unknown command. Try /help");
        b.heartbeat(true);
        auto start = chrono::steady_clock::now();
        auto job = async(launch::async, [&] {
          return cmd == "/retry" ? engine.retry(arg) : engine.ask(input, goal);
        });
        auto answer = term.await(
            job, interactive,
            [&](int frame) {
              auto seconds = chrono::duration_cast<chrono::seconds>(
                                 chrono::steady_clock::now() - start)
                                 .count();
              if (frame && frame % 240 == 0) {
                b.heartbeat(true);
                j.event("resources", resources());
              }
              quotas.poll();
              return to_string(seconds) + "s  " +
                     meter(j.stats(), cfg.at("model"));
            },
            [&](const string &correction) { return engine.steer(correction); });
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
  auto cleanup = engine.leftovers();
  j.event(
      "stop",
      {{"resources", resources()}, {"cleanup", cleanup}, {"usage", j.stats()}});
  if (!cleanup.at("review_before_removal").empty())
    cerr << "Review before removing  "
         << safe(dump(cleanup["review_before_removal"])) << "\n";
  cerr << "Resume  " << checkpoint() << "\n";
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
  string op = argc > 1 ? argv[1] : "";
  if (op == "--help" || op == "-h") {
    cout << command_help() << "\n";
    return 0;
  }
  if (op == "--version") {
    cout << "makorin " MAKORIN_VERSION "\n";
    return 0;
  }
  auto c = configuration();
  if (op == "doctor")
    return doctor(c);
  auto root = fs::canonical(fs::current_path());
  auto state = workspace_state(root);
  if (op == "sessions") {
    cout << session_list(state);
    return 0;
  }
  bool once = op == "-p" || op == "--print";
  string id;
  if (op == "resume" || op == "--resume") {
    if (argc != 3)
      throw invalid_argument("Usage: makorin resume ID");
    id = argv[2];
    if (id.empty())
      throw invalid_argument("Session ID required");
  } else if ((once && argc != 3) || (!once && argc > 1))
    throw invalid_argument("Run makorin --help for usage");
  Terminal term(!once);
  auto active = make_unique<Journal>(state, id, root);
  auto single = once ? optional<string>(argv[2]) : nullopt;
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
