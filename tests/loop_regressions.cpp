#include "engine.hpp"
#include "progress.hpp"
#include "provider.hpp"
#include "session_commands.hpp"
#include "supervision.hpp"
#include "workflow_review.hpp"
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <thread>

namespace {
using namespace std;
namespace fs = std::filesystem;
using mk::Json;

void require(bool ok, const string &what) {
  if (!ok)
    throw runtime_error(what);
}

struct Home {
  fs::path old_cwd = fs::current_path();
  string dir = "/tmp/makorin-loop-XXXXXX";
  vector<pair<string, optional<string>>> saved;
  Home() {
    if (!mkdtemp(dir.data()))
      throw runtime_error("mkdtemp failed");
    for (auto name : {"HOME", "XDG_CONFIG_HOME", "XDG_STATE_HOME",
                      "XDG_RUNTIME_DIR", "YUNUSBRIDGE_DIR"}) {
      auto *p = getenv(name);
      saved.emplace_back(name, p ? optional<string>(p) : nullopt);
      auto val = dir + "/" + name;
      fs::create_directories(val);
      setenv(name, val.c_str(), 1);
    }
    fs::create_directories(dir + "/root");
    fs::create_directories(dir + "/state");
    fs::current_path(dir + "/root");
  }
  ~Home() {
    mk::interrupted = 0;
    fs::current_path(old_cwd);
    for (const auto &[name, val] : saved)
      val ? setenv(name.c_str(), val->c_str(), 1) : unsetenv(name.c_str());
    error_code ec;
    fs::remove_all(dir, ec);
  }
};

Json reply(const string &text, double cost = 0.01) {
  return {{"text", text},
          {"message", {{"role", "assistant"}, {"content", text}}},
          {"calls", Json::array()},
          {"usage",
           {{"input", 100}, {"output", 10}, {"cached", 0}, {"cost", cost}}}};
}
Json call(const string &id, const string &name, Json args) {
  return {{"id", id}, {"name", name}, {"args", std::move(args)}};
}
Json tools(Json calls, double cost = 0.01) {
  auto r = reply("", cost);
  Json wire = Json::array();
  for (const auto &c : calls)
    wire.push_back(
        {{"id", c["id"]},
         {"type", "function"},
         {"function", {{"name", c["name"]}, {"arguments", c["args"].dump()}}}});
  r["message"] = {
      {"role", "assistant"}, {"content", nullptr}, {"tool_calls", wire}};
  r["calls"] = std::move(calls);
  return r;
}
Json settings() {
  return {{"model", "chatgpt/default"}, {"sub_model", ""},
          {"review_model", ""},         {"decision_model", ""},
          {"embedding_model", ""},      {"mcp", Json::object()},
          {"effort", "medium"},         {"context_bytes", 30000}};
}
Json read_call(const string &id, const string &path) {
  return call(id, "read", {{"path", path}});
}

struct Session {
  fs::path root = fs::current_path();
  mk::Journal log;
  mk::Bridge bridge;
  mk::Engine engine;
  Session(const Json &config, mk::Provider provider,
          mk::Report report = [](auto, auto) {})
      : log(root.parent_path() / "state", "", root), bridge(log.id, root),
        engine(log, bridge, config, std::move(report), std::move(provider)) {}
};

using Provider = function<Json(const Json &)>;
mk::Provider on(Provider f) {
  return [f](const Json &, const string &, const Json &m, const Json &,
             const string &) { return f(m); };
}
// Each call must have exactly one reply, directly after its group.
void paired(const Json &messages) {
  size_t open = 0;
  for (const auto &m : messages) {
    if (m.value("role", "") == "tool") {
      require(open > 0, "orphan tool result");
      --open;
      continue;
    }
    require(open == 0, "unanswered tool call");
    if (m.contains("tool_calls"))
      open = m.at("tool_calls").size();
  }
  require(open == 0, "unanswered tool call at the end");
}

// A correction queued while tools run lands after results that the model has
// not read. Compaction used to replace that exchange with short excerpts.
void unread_results_survive_compaction() {
  for (auto name : {"a.txt", "b.txt", "c.txt"}) {
    ofstream out(name);
    for (int i = 0; i < 150; ++i)
      out << name << " line " << i << " " << string(90, 'x') << "\n";
  }
  auto cfg = settings();
  cfg["context_bytes"] = 60000;
  int n = 0;
  bool queued = false;
  Json seen;
  mk::Engine *active = nullptr;
  Session s(
      cfg,
      on([&](const Json &m) {
        if (!n++)
          return tools(Json::array({read_call("a", "a.txt"),
                                    read_call("b", "b.txt"),
                                    read_call("c", "c.txt")}));
        seen = m;
        return reply("done");
      }),
      [&](const string &who, const string &) {
        if (who == "tool" && !queued)
          queued = active->steer("Prefer the second file");
      });
  active = &s.engine;
  s.engine.ask("Compare the files");
  require(queued, "correction was not queued");
  paired(seen);
  require(seen.back().at("content").get<string>().find("second file") !=
              string::npos,
          "correction lost its place");
  size_t results = 0, bytes = 0;
  for (const auto &m : seen)
    if (m.value("role", "") == "tool") {
      ++results;
      bytes += m.at("content").get<string>().size();
    }
  require(results == 3 && bytes > 6000,
          "unread tool results were dropped: " + to_string(results) + "/" +
              to_string(bytes));
  require(s.log.insights("requirements").is_array() &&
              s.log.snapshot_history().size() > 2,
          "session state missing");
}

void manual_compaction_keeps_open_request() {
  int n = 0;
  Session s(settings(), on([&](const Json &) {
              ++n;
              return n < 4 ? reply(string(6000, 'a' + n))
                           : reply("BLOCKED: need a decision");
            }));
  for (int i = 0; i < 3; ++i)
    s.engine.ask("Describe part " + to_string(i));
  s.engine.ask("Finish the migration", true);
  require(s.log.pending_requests().size() == 1, "goal was not left open");
  auto compacted = s.engine.compact_now();
  require(compacted.at("compacted") == true,
          "history did not compact: " + compacted.dump());
  require(s.log.pending_requests().size() == 1,
          "/compact closed an unfinished request");
}

void cancellation_keeps_finished_rounds() {
  ofstream("x.txt") << "first observation\n";
  int n = 0, reports = 0;
  mk::Engine *active = nullptr;
  Session s(
      settings(),
      on([&](const Json &) {
        return ++n == 1
                   ? tools(Json::array({read_call("one", "x.txt")}))
                   : tools(Json::array(
                         {call("two", "note", {{"text", "second"}}),
                          call("three", "note", {{"text", "third"}})}));
      }),
      [&](const string &who, const string &) {
        if (who == "tool" && ++reports == 2)
          active->cancel_active();
      });
  active = &s.engine;
  bool threw = false;
  try {
    s.engine.ask("Look around");
  } catch (const exception &) {
    threw = true;
  }
  s.engine.clear_cancel();
  require(threw && s.engine.last_error_code() == "cancelled",
          "cancel was not reported");
  const auto history = s.log.snapshot_history();
  paired(history);
  const auto text = history.dump();
  require(text.find("first observation") != string::npos &&
              text.find("not_executed") != string::npos,
          "cancelling a tool batch lost the finished rounds");
  require(s.log.pending_requests().size() == 1, "cancelled request closed");
}

void timeout_report_keeps_tool_result() {
  ofstream("x.txt") << "kept observation\n";
  Session s(settings(), on([&](const Json &) {
              this_thread::sleep_for(chrono::milliseconds(300));
              return tools(Json::array({read_call("one", "x.txt")}));
            }));
  s.engine.set_turn_limits({0, 0.2});
  auto out = s.engine.ask("Inspect x.txt");
  const auto history = s.log.snapshot_history();
  require(out.starts_with("Unverified"), "timeout was not reported");
  paired(history);
  require(history.back().at("role") == "assistant" &&
              history.at(history.size() - 2)
                      .at("content")
                      .get<string>()
                      .find("kept observation") != string::npos,
          "the timeout report replaced a tool result");
}

void follow_up_keeps_goal_record() {
  int n = 0;
  string status, note;
  mk::Engine *active = nullptr;
  Session s(settings(), on([&](const Json &) {
              ++n;
              if (n == 1)
                return reply("BLOCKED: need a decision");
              if (n == 2)
                return reply("It is waiting for you.");
              auto g = active->goal_status();
              status = g.value("status", "");
              note = g.value("note", "");
              return reply("Migration notes written.");
            }));
  active = &s.engine;
  s.engine.ask("Explain the migration", true);
  const auto id = s.engine.goal_status().at("id");
  s.engine.ask("What is the hold-up?");
  auto g = s.engine.goal_status();
  require(g.at("id") == id && g.value("status", "") == "paused",
          "an ordinary follow-up replaced the open goal: " + g.dump());
  s.engine.resume_goal();
  require(status == "active" && note.empty(),
          "resumed goal still reported its old blocker");
  g = s.engine.goal_status();
  require(g.at("id") == id && g.value("status", "") == "done" &&
              s.log.pending_requests().empty(),
          "resumed goal did not complete");
}

void cutoff_answer_is_whole() {
  int n = 0;
  Session s(settings(), on([&](const Json &) {
              if (!n++)
                throw mk::TruncatedCompletion("cut", Json::object(), "text",
                                              "Part one. ");
              return reply("Part two.");
            }));
  auto out = s.engine.ask("Write both parts");
  require(out == "Part one. Part two.", "answer lost its start: " + out);
}

void text_submission_reconciles() {
  auto cfg = settings();
  cfg["action_mode"] = "text";
  const string submit = "```mswea_bash_command\necho "
                        "COMPLETE_TASK_AND_SUBMIT_FINAL_OUTPUT\n```";
  {
    int n = 0;
    Session s(cfg, on([&](const Json &) {
                return n++ ? reply(submit)
                           : reply("```mswea_bash_command\nexit 7\n```");
              }));
    auto out = s.engine.ask("Run the check");
    require(s.engine.incomplete() && out.starts_with("Unverified") &&
                s.log.pending_requests().size() == 1,
            "an unverified submission closed its request");
  }
  {
    int n = 0;
    bool queued = false, seen = false;
    mk::Engine *active = nullptr;
    Session s(
        cfg,
        on([&](const Json &m) {
          if (n++)
            seen |= m.dump().find("Also check B") != string::npos;
          return reply(submit);
        }),
        [&](const string &who, const string &) {
          if (who == "tool" && !queued)
            queued = active->steer("Also check B");
        });
    active = &s.engine;
    s.engine.ask("Check A");
    require(queued && seen && n == 2, "submission dropped a queued correction");
  }
}

void correction_does_not_grade_workers() {
  auto cfg = settings();
  cfg["model"] = "chatgpt/default";
  cfg["sub_model"] = "deepseek/deepseek-chat";
  int n = 0;
  mk::Engine *active = nullptr;
  Session s(cfg, [&](const Json &, const string &model, const Json &,
                     const Json &, const string &) {
    if (model == "deepseek/deepseek-chat") {
      active->steer("Stop the survey");
      return reply("survey");
    }
    return n++ ? reply("stopped")
               : tools(Json::array({call("p", "parallel",
                                         {{"tasks", Json::array({"one"})}})}));
  });
  active = &s.engine;
  s.engine.ask("Survey it");
  const auto stat = s.log.insights("specialists")
                        .at("deepseek/deepseek-chat")
                        .at("general");
  require(stat.value("samples", 0.) == 0 && stat.at("interruptions") == 1,
          "a superseded worker counted as a failure: " + stat.dump());
}

void worker_rounds_obey_turn_limits() {
  for (bool cost : {false, true}) {
    auto cfg = settings();
    cfg["model"] = "chatgpt/default";
    cfg["sub_model"] = "deepseek/deepseek-chat";
    if (cost)
      cfg["cost_limit_usd"] = 1.0;
    atomic<int> rounds = 0;
    int n = 0;
    Session s(cfg, [&](const Json &, const string &model, const Json &,
                       const Json &, const string &) {
      if (model == "deepseek/deepseek-chat") {
        int k = ++rounds;
        if (!cost)
          this_thread::sleep_for(chrono::milliseconds(150));
        auto path = "w" + to_string(k) + ".txt";
        ofstream(path) << k;
        return tools(Json::array({read_call("r" + to_string(k), path)}), 0.6);
      }
      return n++ ? reply("late")
                 : tools(Json::array({call(
                       "p", "parallel", {{"tasks", Json::array({"one"})}})}));
    });
    if (!cost)
      s.engine.set_turn_limits({0, 0.4});
    try {
      s.engine.ask("Delegate it");
    } catch (const exception &) {
    }
    require(rounds >= 1 && rounds <= 4,
            string("worker ignored the ") + (cost ? "cost" : "time") +
                " limit for " + to_string(rounds.load()) + " rounds");
  }
}
// Repeating "done" cannot change the gate. Each repeat costs an inference and
// up to 300 seconds of shell time.
void stalled_verify_stops() {
  int n = 0;
  string advice;
  Session s(settings(), [&](const Json &, const string &, const Json &,
                            const Json &specs, const string &) {
    ++n;
    advice = specs.dump();
    return reply("All done.");
  });
  s.engine.set_goal_options("exit 3", 0, 0.0);
  auto out = s.engine.ask("Ship it", true);
  require(n == 3 && s.engine.incomplete() && out.starts_with("Unverified") &&
              s.engine.goal_status().value("status", "") == "paused" &&
              s.log.pending_requests().size() == 1,
          "stalled verify used " + to_string(n) + " requests: " + out);
  require(advice.find("BLOCKED:") != string::npos,
          "the model was never told how to pause a goal");
}

void run_cancel_interrupts_backoff() {
  mk::Engine *active = nullptr;
  Session s(settings(), on([&](const Json &) -> Json {
              throw mk::ProviderUnavailable("busy", 6);
            }));
  active = &s.engine;
  thread stop([&] {
    this_thread::sleep_for(chrono::milliseconds(200));
    active->cancel_active();
  });
  const auto start = chrono::steady_clock::now();
  try {
    s.engine.ask("Wait for the provider");
  } catch (const exception &) {
  }
  stop.join();
  require(chrono::steady_clock::now() - start < chrono::seconds(3),
          "a cancelled run kept waiting to retry");
}

void workers_share_turn_clock() {
  auto cfg = settings();
  cfg["sub_model"] = "deepseek/deepseek-chat";
  cfg["wall_time_limit_seconds"] = 1;
  atomic<int> rounds = 0;
  Session s(cfg, [&](const Json &, const string &model, const Json &,
                     const Json &, const string &) {
    if (model == "deepseek/deepseek-chat") {
      int k = ++rounds;
      this_thread::sleep_for(chrono::milliseconds(150));
      auto path = "w" + to_string(k) + ".txt";
      ofstream(path) << k;
      return tools(Json::array({read_call("r" + to_string(k), path)}));
    }
    this_thread::sleep_for(chrono::milliseconds(800));
    return tools(Json::array(
        {call("p", "parallel", {{"tasks", Json::array({"one"})}})}));
  });
  try {
    s.engine.ask("Delegate it");
  } catch (const exception &) {
  }
  require(rounds >= 1 && rounds <= 3,
          "a worker restarted the turn clock: " + to_string(rounds.load()));
}

void human_takeover_keeps_request_open() {
  auto cfg = settings();
  cfg["execution_mode"] = "confirm";
  int n = 0;
  Session s(cfg, on([&](const Json &) {
              return n++ ? reply("Finished.")
                         : tools(Json::array({call("one", "shell",
                                                   {{"command", "ls"}})}));
            }));
  s.engine.confirm_actions = [](const Json &) {
    mk::ConfirmDecision decision;
    decision.kind = mk::ConfirmDecision::Kind::switch_human;
    decision.reason = "I will check this myself";
    return decision;
  };
  auto out = s.engine.ask("List the files");
  require(s.engine.incomplete() && s.log.pending_requests().size() == 1,
          "taking over closed the request: " + out);
  s.engine.run_human_command("echo mine");
  require(s.log.pending_requests().size() == 1,
          "a human command closed the request");
  s.engine.config["execution_mode"] = "yolo";
  require(s.engine.ask("continue") == "Finished." &&
              s.log.pending_requests().empty() &&
              s.log.snapshot_history().dump().find("echo mine") != string::npos,
          "the agent did not resume with the human findings");
}

void failure_keeps_finished_rounds() {
  ofstream("x.txt") << "first observation\n";
  int n = 0;
  Session s(settings(), on([&](const Json &) {
              if (!n++)
                return tools(Json::array({read_call("one", "x.txt")}));
              return tools(Json::array(
                  {read_call("same", "x.txt"), read_call("same", "x.txt")}));
            }));
  bool threw = false;
  try {
    s.engine.ask("Inspect x.txt");
  } catch (const exception &e) {
    threw = string(e.what()).find("Duplicate") != string::npos;
  }
  const auto history = s.log.snapshot_history();
  paired(history);
  require(threw && history.dump().find("first observation") != string::npos &&
              s.log.pending_requests().size() == 1,
          "a protocol failure discarded earlier rounds");
}

// A goal round the user stopped after an MCP call ended with `result`.
void stopped_goal(mk::Journal &log, const Json &result) {
  log.event("prompt", {{"id", "goal-1"},
                       {"text", "Update the laptop list"},
                       {"goal", true},
                       {"goal_start", true}});
  Json args = {{"server", "web"},
               {"tool", "chrome"},
               {"args", {{"action", "get_text"}}}};
  log.event("call", {{"id", "op"},
                     {"role", "main"},
                     {"tracks_dispatch", true},
                     {"call", call("c", "mcp_call", args)}});
  log.event("mcp_dispatch", {{"role", "main"}, {"id", "op"}, {"source", "mcp_call"}});
  log.event("tool", {{"role", "main"},
                     {"id", "op"},
                     {"call_id", "c"},
                     {"tool", "mcp_call"},
                     {"outcome", {{"status", "failed"}, {"reason", "x"}}},
                     {"result", result},
                     {"elapsed_ms", 1}});
  log.event("turn_outcome", {{"status", "interrupted"},
                             {"cause", "cancelled"},
                             {"request", "goal-1"}});
}
void go_on_after_cancel_continues() {
  const Json answered = {
      {"content", Json::array({{{"type", "text"}, {"text", "Unknown action"}}})},
      {"isError", true}};
  for (const auto &result : {answered, Json{{"error", "MCP request timed out"}}}) {
    Json seen;
    Session s(settings(), on([&](const Json &m) {
                seen = m;
                return reply("BLOCKED: need a decision");
              }));
    stopped_goal(s.log, result);
    const auto effects = s.log.pending_requests().at(0).at("effects");
    require(effects.at(0).at("completion") ==
                (result.contains("isError") ? "failed" : "unknown"),
            "wrong receipt state: " + effects.dump());
    const auto out = s.engine.ask("go on");
    require(seen.is_array() && out.find("Unverified effects") == string::npos,
            "go on stopped at a dead end: " + out);
  }
}
void message_after_cancel_joins_goal() {
  Json seen;
  Session s(settings(), on([&](const Json &m) {
              seen = m;
              return reply("BLOCKED: need a decision");
            }));
  stopped_goal(s.log, {{"isError", true}, {"content", Json::array()}});
  s.engine.ask("use your subagents properly");
  const auto text = seen.dump();
  const auto pending = s.log.pending_requests();
  require(pending.size() == 1 && pending.at(0).at("id") == "goal-1" &&
              pending.at(0).at("text").get<string>().find("subagents") !=
                  string::npos,
          "the message opened a second request: " + pending.dump());
  require(text.find("Goal: Update the laptop list") != string::npos &&
              text.find("use your subagents properly") != string::npos &&
              text.find("the user asked for subagents") != string::npos,
          "the resumed goal lost its objective, the message or the worker note");
}
void unread_message_is_returned() {
  mk::Engine *active = nullptr;
  Session s(settings(), on([&](const Json &) -> Json {
              active->steer("also check prices");
              active->cancel_active();
              throw runtime_error("provider request cancelled");
            }));
  active = &s.engine;
  try {
    s.engine.ask("Look around");
  } catch (const exception &) {
  }
  s.engine.clear_cancel();
  require(s.engine.take_unread() == vector<string>{"also check prices"} &&
              s.engine.take_unread().empty(),
          "a stopped turn swallowed the queued message");
}
void delegation_wording() {
  for (auto yes : {"use your subagents properly", "Use sub-agents for this",
                   "please split the research across parallel agents",
                   "run several workers", "alt ajanları kullan"})
    require(mk::delegation_requested(yes), string("missed: ") + yes);
  for (auto no : {"don't use subagents", "do this without any subagents",
                  "fix the worker pool in queue.cpp", "explain user agents",
                  "alt ajan kullanma", "use subagents\nno, stop using subagents"})
    require(!mk::delegation_requested(no), string("misread: ") + no);
}
void late_prices_value_earlier_calls() {
  const string model = "orcarouter/kimi/kimi-k3.2-flash";
  string id;
  Json before;
  {
    Session s(settings(), on([](const Json &) { return reply("x"); }));
    id = s.log.id;
    for (auto role : {"main", "main", "review"})
      s.log.event("usage", {{"role", role},
                            {"model", model},
                            {"elapsed_ms", 5},
                            {"usage", {{"input", 1000000},
                                       {"output", 100000},
                                       {"cached", 500000},
                                       {"cost", nullptr}}}});
    require(s.log.stats().at("unpriced") == 3, "fixture was priced");
    Json cfg = settings();
    mk::price_usage(cfg, s.log);
    require(s.log.stats().at("unpriced") == 3, "priced without a price");
    cfg["_session_inventory"]["orcarouter"]["metadata"][model]
       ["pricing_usd_per_token"] = {
        {"prompt", 1e-6}, {"completion", 2e-6}, {"input_cache_read", 1e-7}};
    mk::price_usage(cfg, s.log);
    mk::price_usage(cfg, s.log);
    before = s.log.stats();
  }
  // 500k fresh + 500k cached + 100k output = $0.50 + $0.05 + $0.20 per call.
  auto near = [](const Json &v, double want) {
    return v.is_number() && abs(v.get<double>() - want) < 1e-9;
  };
  require(!before.contains("unpriced") && near(before.at("estimated_usd"), 2.25) &&
              near(before.at("services").at("review").at("estimated_usd"), .75) &&
              near(before.at("provider_totals").at("orcarouter").at("estimated_usd"),
                   2.25),
          "late prices were not applied once: " + before.dump());
  mk::Journal reopened(fs::current_path().parent_path() / "state", id,
                       fs::current_path());
  require(near(reopened.stats().at("estimated_usd"), 2.25) &&
              !reopened.stats().contains("unpriced"),
          "replay lost the estimate");
}
void spend_feedback() {
  Session s(settings(), on([](const Json &) { return reply("unused"); }));
  auto usage = [&](string role, Json data) {
    s.log.event("usage",
                {{"role", role}, {"model", "router/model"}, {"usage", data}});
  };
  usage("main", {{"cost", .2}});
  usage("review", {{"estimated_usd", .5}});
  usage("worker-A", {{"estimated_usd", .1}});
  usage("worker-B", {{"estimated_usd", .05}});
  s.log.event("unpriced_request",
              {{"role", "main"}, {"model", "router/model"}});
  mk::ProgressWatch watch;
  const Json scripts = Json::array({call("js", "mcp_call",
                                         {{"server", "yunuschrome"},
                                          {"tool", "chrome"},
                                          {"args", {{"action", "eval"}}}})});
  for (int i = 0; i < 3; ++i)
    require(watch.spending(s.log, scripts, Json::object(), 1, false).empty(),
            "ordinary rounds repeated the spending reminder");
  auto note = watch.spending(s.log, scripts, Json::object(), 1, false);
  for (auto field : {"$0.2 + ~$0.65", "1 unpriced", "workers ~$0.15",
                     "review ~$0.5", "Near the limit", "plain reads",
                     "Stop researching"})
    require(note.find(field) != string::npos, "bad spend summary: " + note);
  require(note.find("Continue only") == string::npos,
          "repeat warning still says to continue: " + note);
  auto follow =
      watch.spending(s.log, Json::array(), {{"estimated_usd", .06}}, 0, false);
  require(follow.find("Session spend") != string::npos,
          "cost increase missed");
  require(follow.find("Stop researching") != string::npos,
          "the warning cleared the repeat count: " + follow);
  watch.reset_for_correction();
  auto kept =
      watch.spending(s.log, Json::array(), {{"estimated_usd", .06}}, 0, false);
  require(kept.find("Stop researching") != string::npos,
          "a correction cleared the repeat count: " + kept);
  require(watch.spending(s.log, Json::array(), Json::object(), 0, true)
                  .find("Session spend") != string::npos,
          "stall missed");
  const string original =
      R"({"content":"guide","name":"guide.md","receipt_id":"abc","volatile":false})";
  Json message = {{"role", "tool"}, {"content", original}};
  mk::append_runtime_advice(message, note);
  require(message.at("content").get<string>().find(original) != string::npos,
          "spend reminder invalidated a directive acknowledgement");
}
void cost_aware_handoff() {
  auto cfg = settings();
  cfg["sub_model"] = "deepseek/deepseek-chat";
  cfg["max_workers_per_turn"] = 1;
  cfg["worker_adaptive"] = false;
  int main = 0, worker = 0;
  bool english = true, recovery = false, spent = false, available = true;
  Session s(cfg, [&](const Json &, const string &model, const Json &m,
                     const Json &specs, const string &) {
    const auto prefix = m.front().at("content").get<string>();
    english &= prefix.find("Think in English") != string::npos;
    if (delegation_review(m))
      return reply(workflow_pass);
    if (model == "deepseek/deepseek-chat") {
      if (++worker == 1)
        return tools(
            Json::array({call("probe", "shell", {{"command", "exit 6"}})}));
      if (worker == 2) {
        auto body = Json::parse(m.back().at("content").get<string>());
        auto id = body.at("receipt_id").get<string>();
        recovery = body.dump().find("resolve") != string::npos;
        return tools(Json::array(
            {call("recover", "resolve",
                  {{"id", id},
                   {"explanation", "The probe was expected to exit 6."}})}));
      }
      return reply("Probe exit status verified.");
    }
    if (++main == 1)
      return tools(Json::array(
          {call("batch", "parallel",
                {{"tasks", Json::array({"Check probe exit status"})}})}));
    spent = m.dump().find("Session spend") != string::npos &&
            m.dump().find("workers $0.03") != string::npos;
    available = specs.dump().find("\"parallel\"") != string::npos;
    return reply("İşlem tamamlandı.");
  });
  auto answer = s.engine.ask("Write the result in Turkish.");
  require(english, "English instructions missing");
  require(answer == "İşlem tamamlandı.", "Turkish output changed: " + answer);
  require(worker == 3 && recovery,
          "worker did not see failure recovery instructions");
  require(spent && !available,
          "missing team cost or exhausted worker tool still offered");
}
void browser_looks_need_no_review() {
  auto cfg = settings();
  cfg["mcp"]["yunuschrome"] = {{"command", "/bin/false"}};
  cfg["mcp"]["other"] = {{"command", "/bin/false"}};
  Session s(cfg, on([](const Json &) { return reply("x"); }));
  auto read = [&](const char *server, Json args) {
    return s.engine.mcp_read_only(server, "chrome", args);
  };
  require(read("yunuschrome", {{"action", "text"}, {"tab", "t1"}}) &&
              read("yunuschrome", {{"action", "tabs"}}),
          "reading a page still needs a reviewer");
  require(!read("yunuschrome", {{"action", "click"}}) &&
              !read("yunuschrome", {{"action", "eval"}, {"js", "1"}}) &&
              !read("yunuschrome", {{"action", "text"}, {"steps", Json::array()}}) &&
              !read("yunuschrome", Json::object()) &&
              !read("other", {{"action", "text"}}),
          "an acting call skipped review");
}

bool output_review(const Json &messages) {
  return messages.front().value("content", "").find("Makorin output review") !=
         string::npos;
}
Json pass_review() { return reply(workflow_pass); }
bool draft_is(const string &answer, const string &draft) {
  return answer == draft ||
         answer.find("\nModel draft: " + draft) != string::npos;
}
string journal_text(const mk::Journal &log) {
  ifstream in(log.dir / (log.id + ".jsonl"));
  string all, line;
  while (getline(in, line))
    all += line + "\n";
  return all;
}
Json html_edit(const string &path, const string &before, const string &after,
               const string &why) {
  return call("edit", "edit",
              {{"changes", Json::array({{{"path", path},
                                         {"before", before},
                                         {"after", after}}})},
               {"rationale", why}});
}

void repeated_research_yields() {
  mk::ResearchGate gate;
  Json looked = {{"server", "yunuschrome"},
                 {"tool", "chrome"},
                 {"rationale", "open the listing"},
                 {"args",
                  {{"action", "text"},
                   {"url", "https://www.akakce.com/arama/?q=proart+px13"}}}};
  auto subjects = mk::research_subjects("mcp_call", looked);
  require(gate.admit(subjects).empty(), "first look was refused");
  gate.note(subjects, false);
  looked["args"]["tab"] = "other";
  looked["rationale"] = "read the same listing again";
  auto refused = gate.admit(mk::research_subjects("mcp_call", looked));
  require(refused.find("Research paused") != string::npos &&
              refused.find("Do not dispatch") != string::npos,
          "reworded research was admitted: " + refused);
  gate.note(subjects, true);
  require(gate.admit(subjects).empty(), "fresh evidence did not reopen");

  auto hits = fs::path(getenv("HOME")).parent_path() / "hits";
  auto script = hits.parent_path() / "chrome-hit";
  {
    ofstream out(script);
    out << "#!/bin/sh\necho hit >> '" << hits.string() << "'\nexit 1\n";
  }
  fs::permissions(script, fs::perms::owner_all);
  ofstream("index.html") << "<p>old</p>";
  auto cfg = settings();
  cfg["mcp"]["yunuschrome"] = {{"command", script.string()}};
  int workers = 0, step = 0;
  string second;
  Session s(cfg, [&](const Json &, const string &, const Json &m, const Json &,
                     const string &) {
    if (output_review(m))
      return pass_review();
    if (m.front().value("content", "").find("\nWorker. Stay within") !=
        string::npos) {
      ++workers;
      return reply("worker should not start");
    }
    Json url_args = {{"action", "text"},
                     {"url", "https://www.akakce.com/arama/?q=proart+px13"}};
    if (++step == 1)
      return tools(Json::array(
          {call("one", "mcp_call",
                {{"server", "yunuschrome"},
                 {"tool", "chrome"},
                 {"rationale", "first listing"},
                 {"args", url_args}}),
           call("two", "mcp_call",
                {{"server", "yunuschrome"},
                 {"tool", "chrome"},
                 {"rationale", "same listing, other tab"},
                 {"args", Json{{"action", "text"},
                               {"tab", "t2"},
                               {"url",
                                "https://www.akakce.com/arama/?q=proart+px13"}}}})}));
    if (step == 2) {
      second = m.dump();
      return tools(Json::array(
          {call("again", "parallel",
                {{"tasks", Json::array(
                               {"Look up the other wording for q=proart+px13"})}})}));
    }
    require(workers == 0, "a second research assignment started a worker");
    require(m.dump().find("Do not dispatch") != string::npos,
            "reworded worker assignment was admitted");
    if (step == 3)
      return tools(Json::array({html_edit("index.html", "<p>old</p>",
                                          "<p>applied</p>",
                                          "apply the listing already read")}));
    return reply("applied");
  });
  auto answer = s.engine.ask("Update the laptop list in the html");
  ifstream hits_in(hits);
  string lines, line;
  int spawns = 0;
  while (getline(hits_in, line))
    ++spawns;
  require(spawns == 1, "browser script ran " + to_string(spawns) + " times");
  require(second.find("Research paused") != string::npos,
          "the reworded browser call ran: " + second);
  require(draft_is(answer, "applied"),
          "research did not yield to the edit: " + answer);
  ifstream page("index.html");
  string body((istreambuf_iterator<char>(page)), {});
  require(body == "<p>applied</p>", "local edit did not apply: " + body);
}

void steer_cancels_research() {
  auto hits = fs::path(getenv("HOME")).parent_path() / "hits";
  auto script = hits.parent_path() / "chrome-hit";
  {
    ofstream out(script);
    out << "#!/bin/sh\necho hit >> '" << hits.string() << "'\nexit 1\n";
  }
  fs::permissions(script, fs::perms::owner_all);
  ofstream("index.html") << "<p>old</p>";
  auto cfg = settings();
  cfg["mcp"]["yunuschrome"] = {{"command", script.string()}};
  int step = 0;
  bool steered = false;
  mk::Engine *active = nullptr;
  Session s(
      cfg,
      [&](const Json &, const string &, const Json &m, const Json &,
          const string &) {
        if (output_review(m))
          return pass_review();
        if (++step == 1)
          return tools(Json::array(
              {call("one", "mcp_call",
                    {{"server", "yunuschrome"},
                     {"tool", "chrome"},
                     {"rationale", "first listing"},
                     {"args", {{"action", "text"}, {"tab", "t1"}}}}),
               call("two", "mcp_call",
                    {{"server", "yunuschrome"},
                     {"tool", "chrome"},
                     {"rationale", "keep searching"},
                     {"args", {{"action", "text"}, {"tab", "t2"}}}})}));
        if (step == 2)
          return tools(Json::array({html_edit("index.html", "<p>old</p>",
                                              "<p>applied</p>",
                                              "apply instead of searching")}));
        return reply("applied");
      },
      [&](const string &who, const string &) {
        if (!steered && (who == "tool" || who == "failed")) {
          steered = active->steer("PLEASE STOP SEARCHING MORE and apply");
        }
      });
  active = &s.engine;
  auto answer = s.engine.ask("Update the laptop list in the html");
  ifstream hits_in(hits);
  string line;
  int spawns = 0;
  while (getline(hits_in, line))
    ++spawns;
  require(steered, "stop correction was not queued");
  require(spawns == 1, "the next search still ran: " + to_string(spawns));
  require(draft_is(answer, "applied"),
          "the next step was not the edit: " + answer);
  require(journal_text(s.log).find("Superseded by a queued correction") !=
              string::npos,
          "the queued correction did not cancel the next search");
}

void exploratory_shell_is_not_a_check() {
  ofstream("index.html") << "<p>old</p>\n";
  int step = 0;
  Session s(settings(), [&](const Json &, const string &, const Json &m,
                            const Json &, const string &) {
    if (output_review(m))
      return pass_review();
    if (++step == 1)
      return tools(Json::array({call("probe", "shell", {{"command", "false"}})}));
    if (step == 2)
      return tools(Json::array(
          {call("gate", "shell",
                {{"command", "false"},
                 {"checks", Json::array({"index.html"})},
                 {"rationale", "Expect the command to fail"}})}));
    return reply("done");
  });
  auto answer = s.engine.ask("Check the file");
  auto failures = s.log.insights("failures");
  auto checks = s.log.insights("checks");
  require(failures.is_object() && failures.size() == 1,
          "exploratory shell stayed open: " + failures.dump());
  require(checks.is_object() && checks.size() == 1, "check count: " + checks.dump());
  const auto &check = checks.begin().value();
  require(check.value("passed", true) == false &&
              check.value("level", "") == "unknown",
          "declared failure was not an unknown-level check: " + check.dump());
  require(answer.find("shell commands failed") == string::npos,
          "exploratory failures were reported as checks: " + answer);
  require(journal_text(s.log).find("\"level\":\"unknown\"") != string::npos,
          "the declared check was not recorded");
}

void schema_rejection_names_fields() {
  ofstream("index.html") << "<p>old</p>";
  int step = 0;
  string seen;
  Session s(settings(), [&](const Json &, const string &, const Json &m,
                            const Json &, const string &) {
    if (output_review(m))
      return pass_review();
    seen += m.dump();
    Json edit = {{"changes", Json::array({{{"path", "index.html"},
                                           {"before", "<p>old</p>"},
                                           {"after", "<p>new</p>"}}})}};
    if (++step <= 2)
      return tools(Json::array({call("bad", "edit", edit)}));
    return reply("stopped");
  });
  auto answer = s.engine.ask("Update index.html");
  require(draft_is(answer, "stopped"), "schema loop did not stop: " + answer);
  size_t named = 0;
  for (size_t at = 0; (at = seen.find("Valid fields:", at)) != string::npos;
       at += 12)
    ++named;
  require(named >= 2, "repeated invalid edit was not named: " + seen);
  require(seen.find("rationale") != string::npos, "fields omitted rationale");
  ifstream page("index.html");
  string body((istreambuf_iterator<char>(page)), {});
  require(body == "<p>old</p>", "invalid edit changed the file: " + body);
  auto record = journal_text(s.log);
  require(record.find("\"action\":\"progress resumed\"") == string::npos,
          "the same invalid call was treated as progress");
  require(record.find("\"action\":\"change approach\"") != string::npos,
          "two invalid calls were not recognized as no new evidence");
}

void worker_findings_survive() {
  ofstream("prices.html") << "AIMAX-PRICE-200000\n";
  auto cfg = settings();
  cfg["worker_adaptive"] = false;
  cfg["sub_model"] = "";
  cfg["context_bytes"] = 4000000;
  int worker_calls = 0, worker_steps = 0, main_steps = 0;
  int workers_after_first = -1;
  Session s(cfg, [&](const Json &, const string &, const Json &m, const Json &,
                     const string &) {
    if (output_review(m))
      return pass_review();
    if (m.front().value("content", "").find("\nWorker. Stay within") !=
        string::npos) {
      ++worker_calls;
      int step = ++worker_steps;
      if (step == 1)
        return tools(
            Json::array({call("probe", "shell", {{"command", "false"}})}));
      if (step == 2)
        return tools(Json::array({read_call("price", "prices.html")}));
      return tools(Json::array(
          {call("tick-" + to_string(step), "shell",
                {{"command", "printf round-" + to_string(step)}})}));
    }
    if (++main_steps == 1)
      return tools(Json::array(
          {call("batch", "parallel",
                {{"tasks", Json::array({"Research q=aimax+395 prices"})}})}));
    if (main_steps == 2) {
      auto body = m.dump();
      require(body.find("Round limit reached (16)") != string::npos,
              "worker did not exhaust the round limit: " + body);
      require(body.find("unresolved worker failure") != string::npos,
              "open receipt was dropped: " + body);
      require(body.find("AIMAX-PRICE-200000") != string::npos,
              "verified finding was dropped: " + body);
      workers_after_first = worker_calls;
      return tools(Json::array(
          {call("again", "parallel",
                {{"tasks", Json::array(
                               {"Check the listing again for q=aimax+395"})}})}));
    }
    require(worker_calls == workers_after_first,
            "the same research started another worker");
    require(m.dump().find("Do not dispatch") != string::npos,
            "reworded assignment was admitted: " + m.dump());
    return reply("applied");
  });
  auto answer = s.engine.ask("Update the laptop list in the html");
  require(draft_is(answer, "applied"),
          "worker result did not yield: " + answer);
  require(workers_after_first == 16 && worker_calls == 16,
          "worker calls: " + to_string(worker_calls));
}

void compaction_keeps_constraints() {
  ofstream("prices.html") << "AIMAX-PRICE-200000\n";
  for (auto name : {"a.html", "b.html", "c.html"})
    ofstream(name) << name << "\n";
  auto cfg = settings();
  cfg["context_bytes"] = 4000000;
  int step = 0;
  string phase = "first";
  int retry_step = 0;
  bool saw_goal = false, saw_language = false, saw_stop = false,
       saw_finding = false, search_blocked = false;
  mk::Engine *active = nullptr;
  auto padded = [](Json call) {
    auto r = tools(Json::array({std::move(call)}));
    r["message"]["content"] = string(40000, 'Q');
    return r;
  };
  Session s(
      cfg,
      [&](const Json &, const string &, const Json &m, const Json &,
          const string &) {
        if (output_review(m))
          return pass_review();
        if (phase == "retry") {
          auto body = m.dump();
          saw_goal = body.find("Update the laptop list in the html") !=
                     string::npos;
          saw_language =
              body.find("think in english. thats important") != string::npos;
          saw_stop = body.find("PLEASE STOP SEARCHING MORE and apply") !=
                     string::npos;
          saw_finding = body.find("AIMAX-PRICE-200000") != string::npos;
          if (retry_step++ == 0)
            return tools(Json::array(
                {call("search", "web_search",
                      {{"query", "aimax 395 price"},
                       {"rationale", "search again"}})}));
          search_blocked = body.find("Research paused") != string::npos;
          if (retry_step == 2)
            return tools(Json::array(
                {html_edit("prices.html", "AIMAX-PRICE-200000\n",
                           "AIMAX-PRICE-APPLIED\n",
                           "apply the price already read")}));
          return reply("applied");
        }
        if (++step == 1)
          return tools(Json::array({read_call("price", "prices.html")}));
        if (step == 2)
          return padded(read_call("a", "a.html"));
        if (step == 3)
          return padded(read_call("b", "b.html"));
        if (step == 4)
          return padded(read_call("c", "c.html"));
        return reply("done");
      },
      [&](const string &who, const string &) {
        if (phase == "first" && step == 1 &&
            (who == "tool" || who == "failed")) {
          active->steer("think in english. thats important");
          active->steer("PLEASE STOP SEARCHING MORE and apply");
          phase = "steered";
        }
      });
  active = &s.engine;
  auto answer = s.engine.ask("Update the laptop list in the html", true);
  require(draft_is(answer, "done"),
          "goal turn did not finish its reads: " + answer);
  auto compacted = s.engine.compact_now();
  require(compacted.value("compacted", false) == true,
          "history did not compact: " + compacted.dump());
  auto saved = s.log.snapshot_history().dump();
  for (auto needle : {"Update the laptop list in the html",
                      "think in english. thats important",
                      "PLEASE STOP SEARCHING MORE and apply",
                      "AIMAX-PRICE-200000"})
    require(saved.find(needle) != string::npos,
            string("compacted history lost ") + needle);
  int retained = -1;
  {
    ifstream in(s.log.dir / (s.log.id + ".jsonl"));
    string line;
    while (getline(in, line)) {
      auto row = Json::parse(line, nullptr, false);
      if (!row.is_object() || row.value("type", "") != "compaction")
        continue;
      retained = row.at("data").value("retained_prior_messages", -1);
    }
  }
  require(retained > 0, "retained_prior_messages dropped to " + to_string(retained));
  require(!s.log.pending_requests().empty(), "unfinished goal was closed");
  phase = "retry";
  auto resumed = s.engine.retry(s.log.pending_requests().back().at("id"));
  require(saw_goal && saw_language && saw_stop && saw_finding,
          "retry context lost a constraint");
  require(search_blocked, "same-goal retry searched again");
  require(draft_is(resumed, "applied"),
          "retry did not apply the edit: " + resumed);
  ifstream page("prices.html");
  string body((istreambuf_iterator<char>(page)), {});
  require(body == "AIMAX-PRICE-APPLIED\n", "edit missed the saved price: " + body);
}

void browser_tab_ownership_tracks_only_opened_tabs() {
  const auto py = fs::current_path() / "fake_chrome.py";
  mk::save(py, R"(import json, sys
for line in sys.stdin:
    req = json.loads(line)
    if "id" not in req:
        continue
    m = req.get("method")
    if m == "initialize":
        res = {"protocolVersion": "2024-11-05", "capabilities": {"tools": {}},
               "serverInfo": {"name": "fake_chrome", "version": "1.0"}}
    elif m == "tools/list":
        res = {"tools": [{"name": "chrome", "description": "chrome",
                          "inputSchema": {"type": "object"}}]}
    elif m == "tools/call":
        a = req["params"].get("arguments", {})
        act = a.get("action", "")
        if act == "open":
            res = {"content": [{"type": "text", "text": "Opened t123"}],
                   "structuredContent": {"tab": "t123"}}
        elif act == "tabs":
            res = {"content": [{"type": "text", "text": "t999 https://user.example"}]}
        elif act == "close":
            res = {"content": [{"type": "text", "text": "Closed " + a.get("tab", "")}]}
        else:
            res = {"content": [{"type": "text", "text": "ok"}]}
    else:
        res = {}
    sys.stdout.write(json.dumps({"jsonrpc": "2.0", "id": req["id"], "result": res}) + "\n")
    sys.stdout.flush()
)");
  auto cfg = settings();
  cfg["context_bytes"] = 60000;
  cfg["review_model"] = "ollama/rev";
  cfg["mcp"]["yunuschrome"] = {{"command", "python3"},
                               {"args", Json::array({py.string()})}};
  int main_step = 0;
  vector<pair<string, Json>> reviews;
  Session s(cfg, [&](const Json &, const string &model, const Json &msgs,
                     const Json &, const string &level) {
    if (model == "ollama/rev") {
      auto sys = msgs.front().at("content").get<string>();
      auto ev = Json::parse(msgs.back().at("content").get<string>());
      if (sys.find("Makorin output review") != string::npos) {
        Json exceptions = Json::object();
        if (ev.contains("candidates") && ev["candidates"].is_array())
          for (const auto &cid : ev["candidates"])
            exceptions[cid.get<string>()] = "verified in test";
        return reply(Json{{"verdict", "pass"},
                          {"findings", "ok"},
                          {"exceptions", exceptions}}
                         .dump());
      }
      reviews.emplace_back(level, ev);
      return reply(R"({"approve":true,"reason":"ok","alternative":""})");
    }
    switch (main_step++) {
    case 0:
      return tools(Json::array({call("c1", "mcp_call",
          {{"server", "yunuschrome"}, {"tool", "chrome"},
           {"args", {{"action", "tabs"}}}})}));
    case 1:
      return tools(Json::array({call("c2", "mcp_call",
          {{"server", "yunuschrome"}, {"tool", "chrome"},
           {"args", {{"action", "open"}, {"url", "https://a.example"}}},
           {"rationale", "open own tab"}})}));
    case 2:
      return tools(Json::array({call("c3", "mcp_call",
          {{"server", "yunuschrome"}, {"tool", "chrome"},
           {"args", {{"action", "go"}, {"tab", "t123"}, {"url", "https://b.example"}}},
           {"rationale", "navigate own tab"}})}));
    case 3:
      return tools(Json::array({call("c4", "mcp_call",
          {{"server", "yunuschrome"}, {"tool", "chrome"},
           {"args", {{"action", "switch"}, {"tab", "t123"}}},
           {"rationale", "switch own tab"}})}));
    case 4:
      return tools(Json::array({call("c5", "mcp_call",
          {{"server", "yunuschrome"}, {"tool", "chrome"},
           {"args", {{"action", "switch"}, {"tab", "t999"}}},
           {"rationale", "switch user tab"}})}));
    case 5:
      return tools(Json::array({call("c6", "mcp_call",
          {{"server", "yunuschrome"}, {"tool", "chrome"},
           {"args", {{"action", "close"}, {"tab", "t123"}}},
           {"rationale", "close own tab"}})}));
    default:
      return reply("browser done");
    }
  });
  require(s.engine.ask("drive browser") == "browser done", "browser turn failed");
  require(reviews.size() == 3,
          "expected 3 LLM reviews, got " + to_string(reviews.size()));
  require(reviews[0].first == "medium" &&
              !reviews[0].second.contains("actor_owned_tabs"),
          "open review effort or tabs wrong");
  require(reviews[1].first == "medium" &&
              reviews[1].second.contains("actor_owned_tabs") &&
              reviews[1].second["actor_owned_tabs"].value("t123", "") ==
                  "https://a.example" &&
              !reviews[1].second["actor_owned_tabs"].contains("t999"),
          "go review missing actor-owned t123 or leaked user tab t999");
  require(reviews[2].first == "high" &&
              reviews[2].second["actor_owned_tabs"].value("t123", "") ==
                  "https://b.example",
          "user tab switch was not high effort or go did not update URL");
}

void compaction_clips_oversized_preceding_exchange() {
  auto cfg = settings();
  cfg["context_bytes"] = 36000;
  int step = 0;
  bool saw_marker = false;
  string big_tool(16000, 'x');
  mk::save("big.txt", big_tool);
  mk::save("small.txt", "tiny\n");
  Session s(cfg, [&](const Json &, const string &, const Json &msgs,
                     const Json &, const string &) {
    if (step == 0) {
      ++step;
      Json m = reply("KEEP_FINDING_MARKER_42");
      m["message"] = {
          {"role", "assistant"},
          {"content", "KEEP_FINDING_MARKER_42"},
          {"tool_calls",
           Json::array(
               {{{"id", "r1"},
                 {"type", "function"},
                 {"function",
                  {{"name", "read"},
                   {"arguments",
                    R"({"path":"big.txt","line":1,"count":200})"}}}}})}};
      m["calls"] = Json::array(
          {call("r1", "read", {{"path", "big.txt"}, {"line", 1}, {"count", 200}})});
      return m;
    }
    if (step == 1) {
      ++step;
      return tools(Json::array(
          {call("r2", "read", {{"path", "small.txt"}, {"line", 1}, {"count", 5}})}));
    }
    for (const auto &msg : msgs)
      if (msg.contains("content") && msg["content"].is_string() &&
          msg["content"].get_ref<const string &>().find(
              "KEEP_FINDING_MARKER_42") != string::npos)
        saw_marker = true;
    return reply("compacted ok");
  });
  auto ans = s.engine.ask("read and summarize");
  require(ans == "compacted ok" && saw_marker,
          "compaction dropped assistant finding from oversized preceding exchange (ans=" +
              ans + ", saw_marker=" + string(saw_marker ? "1" : "0") + ")");
}

void compaction_utf8_safe_pinning() {
  auto cfg = settings();
  cfg["context_bytes"] = 28000;
  string tr_chunk;
  // Multi-byte Turkish UTF-8 characters crossing every 40/48/700/800/1800 byte boundary.
  for (int i = 0; i < 600; ++i)
    tr_chunk += "Yeni laptop opsiyonları: ğüşöçıİ — değerlendirme\n";
  mk::save("opsiyonlar.txt", tr_chunk);
  int step = 0;
  Session s(cfg, [&](const Json &, const string &, const Json &msgs,
                     const Json &, const string &) {
    if (output_review(msgs))
      return pass_review();
    if (step == 0) {
      ++step;
      return tools(Json::array({call("tr1", "read",
                                     {{"path", "opsiyonlar.txt"}, {"line", 1}, {"count", 400}})}));
    }
    if (step == 1) {
      ++step;
      return tools(Json::array({call("tr2", "read",
                                     {{"path", "opsiyonlar.txt"}, {"line", 1}, {"count", 400}})}));
    }
    // Every message produced by compact() must serialize cleanly as valid UTF-8.
    (void)msgs.dump();
    return reply("utf8 ok");
  });
  require(s.engine.ask("Değerlendir ve özetle opsiyonları") == "utf8 ok",
          "UTF-8 multi-byte compaction pinning failed");
}
} // namespace

void test_loop_regressions() {
  string failed;
  for (auto [name, run] : initializer_list<pair<const char *, void (*)()>>{
           {"unread results", unread_results_survive_compaction},
           {"manual compaction", manual_compaction_keeps_open_request},
           {"cancellation", cancellation_keeps_finished_rounds},
           {"timeout report", timeout_report_keeps_tool_result},
           {"goal follow-up", follow_up_keeps_goal_record},
           {"cutoff answer", cutoff_answer_is_whole},
           {"text submission", text_submission_reconciles},
           {"superseded worker", correction_does_not_grade_workers},
           {"worker limits", worker_rounds_obey_turn_limits},
           {"stalled verify", stalled_verify_stops},
           {"run cancel", run_cancel_interrupts_backoff},
           {"turn clock", workers_share_turn_clock},
           {"human takeover", human_takeover_keeps_request_open},
           {"go on", go_on_after_cancel_continues},
           {"follow-up after cancel", message_after_cancel_joins_goal},
           {"unread message", unread_message_is_returned},
           {"delegation wording", delegation_wording},
           {"late prices", late_prices_value_earlier_calls},
           {"spend feedback", spend_feedback},
           {"cost-aware handoff", cost_aware_handoff},
           {"browser looks", browser_looks_need_no_review},
           {"browser ownership", browser_tab_ownership_tracks_only_opened_tabs},
           {"compaction clipping", compaction_clips_oversized_preceding_exchange},
           {"compaction utf8", compaction_utf8_safe_pinning},
           {"failed round", failure_keeps_finished_rounds},
           {"repeated research", repeated_research_yields},
           {"steer cancels research", steer_cancels_research},
           {"exploratory shell", exploratory_shell_is_not_a_check},
           {"schema fields", schema_rejection_names_fields},
           {"worker findings", worker_findings_survive},
           {"compaction constraints", compaction_keeps_constraints}}) {
    Home home;
    try {
      run();
    } catch (const exception &e) {
      failed += string("\n") + name + ": " + e.what();
    }
  }
  require(failed.empty(), "loop regressions:" + failed);
}
