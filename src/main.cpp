#include "actions.hpp"
#include "antigravity.hpp"
#include "constitution.hpp"
#include "engine.hpp"
#include "provider.hpp"
#include "terminal.hpp"
#include "version.hpp"
#include <clocale>
#include <future>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <sys/stat.h>
#include <unistd.h>
namespace mk {
using namespace std;
namespace {
constexpr auto help = R"(Makorin   /   workspace commands

  /goal TASK              Work through a second evidence pass
  /model [PROVIDER/ID]    Inspect or switch the main model
  /sub-model [MODEL]      Select a worker model
  /decision-model [MODEL] Classify effort and long output
  /embedding-model [ID]   Enable semantic queries
  /review-model [MODEL]   Independent check for consequential actions
  /capabilities [MODEL]   Inspect media and model support

  /usage    /quota        Session accounting and subscription windows
  /resources  /cleanup    Inspect host load and possible leftovers
  /git [VIEW]             Read status, branches, log, diff or staged stats
  /index [--in DIR] [Q]   Map folders or rank files matching Q
  /semantic [--in DIR] Q  Send matching excerpts to the embedding model
  /skills [NAME]          Discover or read a local skill
  /mcp [SERVER]           List servers or inspect tool schemas
  /peers    /inbox        Find collaborators and read messages
  /notes    /note TEXT    Recall or record workspace knowledge
  /history [TEXT]         Search this workspace's recent journals
  /export PATH            Save a private JSONL copy without overwriting
  /session  /sessions     Show resume command or browse this workspace
  /retry                  Repeat an unfinished request
  /help     /quit         Show commands or close the session

Use off to clear an optional model. Ctrl-C cancels work. Ctrl-D exits.
makorin sessions   |   makorin resume ID   |   makorin -p "task"
makorin doctor     |   makorin --version  |   makorin --help)";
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
  vector<future<pair<string, bool>>> jobs;
  for (auto &[name, data] : c.at("mcp").items()) {
    jobs.push_back(async(launch::async, [name, data]() {
      try {
        Mcp m(Json{{name, data}});
        auto tools = m.list(name);
        string line = name + "  ";
        for (auto &t : tools)
          line += t.at("name").get<string>() + " ";
        return make_pair(line, !tools.empty());
      } catch (const exception &e) {
        return make_pair(name + "  " + e.what(), false);
      }
    }));
  }
  for (auto &j : jobs) {
    auto [line, ok] = j.get();
    cout << safe(redact(line)) << "\n";
    if (!ok)
      code = 1;
  }
  return code;
}
Json models(const Json &c) {
  Json m = Json::object();
  for (auto k : {"model", "sub_model", "decision_model", "review_model",
                 "embedding_model"})
    m[k] = c.at(k);
  return m;
}
string model_key(string cmd) {
  if (cmd != "/model" && cmd != "/sub-model" && cmd != "/decision-model" &&
      cmd != "/embedding-model" && cmd != "/review-model")
    return {};
  replace(cmd.begin(), cmd.end(), '-', '_');
  return cmd.substr(1);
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
    cout << help << "\n";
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
  Journal j(state, id, root);
  Bridge b(j.id, root);
  if (!j.models.empty())
    c.update(j.models);
  j.event("models", models(c));
  Terminal term;
  Engine engine(j, b, c,
                [&](string who, string what) { term.progress(who, what); });
  auto &cfg = engine.config;
  if (!once)
    term.welcome(j, cfg.at("model"));
  else
    cerr << "Session  " << j.id << "\n";
  auto checkpoint = [&]() { return "makorin resume " + j.id; };
  long long beat = 0;
  Json quotas = Json::object();
  future<Json> refresh;
  auto refresh_quota = [&]() {
    if (!refresh.valid())
      refresh = async(launch::async, [c] { return quota(c); });
  };
  if (!once && isatty(0) && c.value("live_quota", false))
    refresh_quota();
  auto tick = [&]() {
    if (now() - beat > 30000) {
      b.heartbeat(false);
      beat = now();
    }
    if (refresh.valid() &&
        refresh.wait_for(chrono::seconds(0)) == future_status::ready) {
      quotas = refresh.get();
      j.event("quota", quotas);
    }
  };
  int exit_code = 0;
  while (!stopping) {
    interrupted = 0;
    if (stopping)
      break;
    auto line = once ? optional<string>(argv[2])
                     : term.prompt(cfg.at("model"), j, tick,
                                   [&]() { return quota_line(quotas); });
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
          capabilities(cfg, arg);
          cfg[key] = arg;
          j.event("models", models(cfg));
        }
        const string label = key == "model"             ? "Main"
                             : key == "sub_model"       ? "Workers"
                             : key == "decision_model"  ? "Decisions"
                             : key == "embedding_model" ? "Embeddings"
                                                        : "Review";
        const string choice = cfg.at(key);
        term.selection(label, choice.empty()
                                  ? (key == "sub_model" || key == "review_model"
                                         ? "inherit main"
                                         : "off")
                                  : choice);
        if (arg.empty())
          show(cfg.value(
              "favorites",
              Json::array({"chatgpt/default", "gemini/default",
                           "deepseek/deepseek-flash", "ollama/<model>",
                           "lmstudio/<model>", "llamacpp/<model>"})));
      } else if (cmd == "/help")
        cout << help << "\n";
      else if (cmd == "/sessions")
        cout << session_list(state);
      else if (cmd == "/session")
        cout << checkpoint() << "\n";
      else if (cmd == "/usage") {
        cout << safe(usage_table(j.stats()));
        auto windows = quota_line(quotas);
        if (!windows.empty())
          cout << "  " << windows << "\n";
      } else if (cmd == "/quota") {
        refresh_quota();
        quotas = refresh.get();
        j.event("quota", quotas);
        show(quotas);
      } else if (cmd == "/git")
        show(engine.inspect("git", {{"view", arg.empty() ? "status" : arg}}));
      else if (cmd == "/resources")
        show(resources());
      else if (cmd == "/cleanup")
        show(engine.leftovers());
      else if (cmd == "/capabilities")
        show(capabilities(cfg,
                          arg.empty() ? cfg.at("model").get<string>() : arg));
      else if (cmd == "/mcp")
        show(engine.inspect("mcp_list", arg.empty() ? Json::object()
                                                    : Json{{"server", arg}}));
      else if (cmd == "/peers")
        show(b.peers());
      else if (cmd == "/inbox") {
        auto mail = b.receive();
        j.event("mail", mail);
        show(mail);
      } else if (cmd == "/skills")
        show(skills(root, arg));
      else if (cmd == "/note") {
        if (arg.empty())
          throw invalid_argument("/note TEXT");
        j.event("note", {{"text", arg}});
        cout << "Recorded\n";
      } else if (cmd == "/history" || cmd == "/notes")
        cout << safe(
                    j.recall(arg, 6000,
                             cmd == "/notes" ? Recall::notes : Recall::history))
             << "\n";
      else if (cmd == "/index" || cmd == "/semantic") {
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
        bool goal = cmd == "/goal" || (cmd == "/retry" && j.pending_goal);
        if (cmd == "/retry") {
          if (j.pending.empty())
            throw runtime_error("No unfinished request");
          input = j.pending;
        } else if (cmd == "/goal")
          input = arg;
        else if (input.starts_with("/"))
          throw invalid_argument("Unknown command. Try /help");
        b.heartbeat(true);
        auto start = chrono::steady_clock::now();
        auto job =
            async(launch::async, [&]() { return engine.ask(input, goal); });
        int frame = 0;
        while (job.wait_for(chrono::milliseconds(125)) !=
               future_status::ready) {
          auto seconds = chrono::duration_cast<chrono::seconds>(
                             chrono::steady_clock::now() - start)
                             .count();
          term.busy(frame++, seconds, j.stats(), cfg.at("model"));
          if (frame % 240 == 0) {
            b.heartbeat(true);
            j.event("resources", resources());
          }
        }
        term.clear_progress();
        auto answer = job.get();
        cout << safe(redact(answer)) << "\n" << flush;
        b.heartbeat(false);
        if (c.value("live_quota", false) && !once && isatty(0))
          refresh_quota();
      }
    } catch (const exception &e) {
      string msg = interrupted
                       ? "Cancelled. Completed actions remain in /history."
                       : redact(e.what());
      j.event("failure", {{"error", msg}});
      term.progress("error", msg);
      if (once || !isatty(0))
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
  return stopping ? 128 + stopping : exit_code;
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
