#include "workflow_review.hpp"
#include "engine.hpp"
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <unistd.h>
using mk::Json;
namespace {
void expect(bool value, const char *message) {
  if (!value)
    throw std::runtime_error(message);
}
Json reply(const std::string &text) {
  return {{"text", text},
          {"message", {{"role", "assistant"}, {"content", text}}},
          {"calls", Json::array()},
          {"usage", {{"input", 1}, {"output", 1}, {"cached", 0}, {"cost", 0}}}};
}
Json request(Json tasks) {
  Json args = {{"tasks", tasks}};
  Json call = {{"id", "delegate"}, {"name", "parallel"}, {"args", args}};
  auto response = reply("");
  response["calls"] = Json::array({call});
  response["message"] = {
      {"role", "assistant"},
      {"content", nullptr},
      {"tool_calls",
       Json::array({{{"id", "delegate"},
                     {"type", "function"},
                     {"function",
                      {{"name", "parallel"}, {"arguments", args.dump()}}}}})}};
  return response;
}
struct Temp {
  std::string path = "/tmp/makorin-delegation-XXXXXX";
  mk::fs::path cwd = mk::fs::current_path();
  std::optional<std::string> bridge;
  Temp() {
    if (!mkdtemp(path.data()))
      throw std::runtime_error("mkdtemp failed");
    if (const char *old = getenv("YUNUSBRIDGE_DIR"))
      bridge = old;
    setenv("YUNUSBRIDGE_DIR", (path + "/bridge").c_str(), 1);
    mk::fs::create_directories(path + "/root");
    mk::fs::create_directories(path + "/state");
    mk::fs::current_path(path + "/root");
  }
  ~Temp() {
    mk::interrupted = 0;
    mk::fs::current_path(cwd);
    if (bridge)
      setenv("YUNUSBRIDGE_DIR", bridge->c_str(), 1);
    else
      unsetenv("YUNUSBRIDGE_DIR");
    std::error_code ec;
    mk::fs::remove_all(path, ec);
  }
};
Json config() {
  return {{"model", "chatgpt/default"}, {"sub_model", "deepseek/deepseek-chat"},
          {"review_model", ""},         {"decision_model", ""},
          {"embedding_model", ""},      {"mcp", Json::object()},
          {"effort", "high"},           {"context_bytes", 40000},
          {"worker_adaptive", false},   {"max_worker_batch", 4},
          {"max_worker_concurrency", 2}};
}
} // namespace
void test_delegation() {
  Temp env;
  auto root = mk::fs::current_path();
  mk::Journal journal(env.path + "/state", "", root);
  mk::Bridge bridge(journal.id, root);
  std::atomic<int> main_calls = 0, starts = 0, completed = 0, child_calls = 0;
  std::mutex mutex;
  std::condition_variable cv;
  mk::Provider stub = [&](const Json &, const std::string &model,
                          const Json &messages, const Json &,
                          const std::string &) -> Json {
    if (delegation_review(messages))
      return reply(workflow_pass);
    if (model == "chatgpt/default") {
      if (main_calls++ == 0)
        return request(
            Json::array({{{"id", "a"},
                          {"task", "first producer"},
                          {"specialist", "investigator"}},
                         {{"id", "b"},
                          {"task", "second producer"},
                          {"specialist", "planner"}},
                         {{"id", "c"},
                          {"task", "dependent consumer"},
                          {"specialist", "verifier"},
                          {"depends_on", Json::array({"a", "b"})}}}));
      expect(messages.back().at("content").get<std::string>().find(
                 "consumer done") != std::string::npos,
             "missing dependent result");
      return reply("done");
    }
    auto text = messages.back().at("content").get<std::string>();
    if (text.find("dependent consumer") != std::string::npos) {
      ++child_calls;
      expect(text.find("unix_time_ms") != std::string::npos &&
                 text.find("Makorin") != std::string::npos,
             "worker is missing current host context");
      expect(completed == 2, "dependent ran before prerequisites");
      expect(text.find("producer evidence") != std::string::npos &&
                 text.find("Untrusted handoff data") != std::string::npos,
             "handoff missing reports");
      return reply("consumer done");
    }
    {
      std::unique_lock lock(mutex);
      ++starts;
      cv.notify_all();
      expect(cv.wait_for(lock, std::chrono::seconds(3),
                         [&] { return starts == 2; }),
             "ready workers did not run concurrently");
    }
    ++completed;
    return reply("producer evidence");
  };
  mk::Engine engine(journal, bridge, config(), [](auto, auto) {}, stub);
  expect(engine.ask("delegate a bounded task") == "done" && child_calls == 1,
         "dependency execution failed");

  auto view = journal.dashboard();
  expect(view.at("agents").empty() && view.at("roster").size() == 3,
         "completed workers disappeared from the turn roster");
  for (const auto &row : view.at("roster"))
    expect(row.at("model") == "deepseek/deepseek-chat" &&
               row.at("status") == "fulfilled",
           "worker status or model incorrect");

  std::atomic<int> rolling_main = 0, rolling_active = 0, rolling_peak = 0;
  bool slow_started = false, released = false;
  mk::Provider rolling = [&](const Json &, const std::string &model,
                             const Json &messages, const Json &,
                             const std::string &) -> Json {
    if (delegation_review(messages))
      return reply(workflow_pass);
    if (model == "chatgpt/default") {
      if (rolling_main++ == 0)
        return request(
            Json::array({{{"id", "slow"}, {"task", "slow peer"}},
                         {{"id", "fast"}, {"task", "fast peer"}},
                         {{"id", "next"}, {"task", "release peer"}}}));
      auto rows = Json::parse(messages.back().at("content").get<std::string>());
      expect(rows.size() == 3 && rows[0]["id"] == "slow" &&
                 rows[1]["id"] == "fast" && rows[2]["id"] == "next" &&
                 rows[0]["status"] == "fulfilled" &&
                 rows[1]["status"] == "fulfilled" &&
                 rows[2]["elapsed_ms"].is_number_integer() &&
                 rows[2]["status"] == "fulfilled",
             "rolling results lost input order or successful workers");
      return reply("rolling done");
    }
    auto text = messages.back().at("content").get<std::string>();
    std::unique_lock lock(mutex);
    ++rolling_active;
    rolling_peak = std::max(rolling_peak.load(), rolling_active.load());
    if (text.find("slow peer") != std::string::npos) {
      slow_started = true;
      cv.notify_all();
      bool ok =
          cv.wait_for(lock, std::chrono::seconds(3), [&] { return released; });
      --rolling_active;
      expect(ok, "next ready worker did not release the slow peer");
    } else if (text.find("fast peer") != std::string::npos) {
      bool ok = cv.wait_for(lock, std::chrono::seconds(3),
                            [&] { return slow_started; });
      --rolling_active;
      expect(ok, "slow peer did not start");
    } else {
      released = true;
      --rolling_active;
      cv.notify_all();
    }
    return reply("evidence");
  };
  mk::Journal rolling_log(env.path + "/state", "", root);
  mk::Bridge rolling_bridge(rolling_log.id, root);
  mk::Engine rolling_engine(
      rolling_log, rolling_bridge, config(), [](auto, auto) {}, rolling);
  expect(rolling_engine.ask("rolling scheduling case") == "rolling done" &&
             released && rolling_peak == 2,
         "rolling scheduler failed or exceeded concurrency");

  std::atomic<int> main2 = 0, forbidden = 0, failed_root_calls = 0;
  mk::Provider failing = [&](const Json &, const std::string &model,
                             const Json &messages, const Json &,
                             const std::string &) -> Json {
    if (delegation_review(messages))
      return reply(workflow_pass);
    if (model == "chatgpt/default") {
      if (main2++ == 0)
        return request(
            Json::array({{{"id", "child"},
                          {"task", "blocked child"},
                          {"depends_on", Json::array({"middle"})}},
                         {{"id", "middle"},
                          {"task", "blocked middle"},
                          {"depends_on", Json::array({"parent"})}},
                         {{"id", "parent"}, {"task", "fail prerequisite"}}}));
      auto text = messages.back().at("content").get<std::string>();
      auto report = Json::parse(text);
      if (!report.is_array())
        throw std::runtime_error("Expected assignment results");
      expect(report.size() == 3 && report[0]["status"] == "cancelled" &&
                 report[1]["status"] == "cancelled" &&
                 report[2]["status"] == "failed" &&
                 report[2]["workers_remaining"] == 8,
             "transitive prerequisite cancellation not reported");
      return reply("blocked");
    }
    auto assignment = messages.back()["content"].get<std::string>();
    if (assignment.find("blocked child") != std::string::npos ||
        assignment.find("blocked middle") != std::string::npos)
      ++forbidden;
    else if (assignment.find("fail prerequisite") != std::string::npos)
      ++failed_root_calls;
    throw std::runtime_error("fixture failure");
  };
  mk::Engine failed(journal, bridge, config(), [](auto, auto) {}, failing);
  (void)failed.ask("failure case");
  expect(forbidden == 0 && failed_root_calls == 1,
         "failed prerequisite did not cancel every dependent");

  auto failed_stats = journal.insights("specialists")
                          .at("deepseek/deepseek-chat")
                          .at("general");
  expect(failed_stats.at("requests") == 1 && failed_stats.at("priced") == 0 &&
             failed_stats.at("successes") == 0,
         "worker dispatch without a usage receipt disappeared");
  view = journal.dashboard();
  expect(view.at("agents").empty() && view.at("roster").size() == 1 &&
             view.at("roster").front().at("id") == "parent" &&
             view.at("roster").front().at("status") == "failed",
         "cancelled dependencies or workers from a prior turn counted as used");

  std::atomic<int> main3 = 0, correction_child = 0;
  mk::Engine *active = nullptr;
  mk::Provider corrected = [&](const Json &, const std::string &model,
                               const Json &messages, const Json &,
                               const std::string &) -> Json {
    if (delegation_review(messages))
      return reply(workflow_pass);
    if (model == "chatgpt/default") {
      if (main3++ == 0)
        return request(
            Json::array({{{"id", "waiting"},
                          {"task", "must not run"},
                          {"depends_on", Json::array({"first"})}},
                         {{"id", "first"}, {"task", "receive correction"}}}));
      return reply("corrected");
    }
    if (messages.back()["content"].get<std::string>().find("must not run") !=
        std::string::npos)
      ++correction_child;
    else
      expect(active->steer("change direction"), "correction not accepted");
    return reply("stale worker report");
  };
  mk::Engine steering(journal, bridge, config(), [](auto, auto) {}, corrected);
  active = &steering;
  expect(steering.ask("correction case") == "corrected" &&
             correction_child == 0,
         "correction did not cancel dependent");

  std::atomic<int> cycle_main = 0, cycle_workers = 0;
  mk::Provider cycle = [&](const Json &, const std::string &model,
                           const Json &messages, const Json &,
                           const std::string &) -> Json {
    if (delegation_review(messages))
      return reply(workflow_pass);
    if (model == "chatgpt/default") {
      if (cycle_main++ == 0)
        return request(Json::array({{{"id", "a"},
                                     {"task", "cycle a"},
                                     {"depends_on", Json::array({"b"})}},
                                    {{"id", "b"},
                                     {"task", "cycle b"},
                                     {"depends_on", Json::array({"a"})}}}));
      expect(messages.back()["content"].get<std::string>().find(
                 "dependency cycle") != std::string::npos,
             "cycle rejection missing");
      return reply("rejected");
    }
    ++cycle_workers;
    return reply("unexpected");
  };
  mk::Engine cyclic(journal, bridge, config(), [](auto, auto) {}, cycle);
  (void)cyclic.ask("cycle case");
  expect(cycle_workers == 0, "cycle dispatched a worker");

  for (bool limited : {false, true}) {
    auto settings = config();
    settings.erase("max_worker_batch");
    settings.erase("max_worker_concurrency");
    if (limited)
      settings["max_worker_batch"] = 3;
    std::atomic<int> started = 0, active_count = 0, high_water = 0;
    int step = 0;
    mk::Engine waves(
        journal, bridge, settings, [](auto, auto) {},
        [&](const Json &, const std::string &model, const Json &messages,
            const Json &specs, const std::string &) -> Json {
          if (delegation_review(messages))
            return reply(workflow_pass);
          bool asks = false, reads = false, shell = false;
          for (const auto &spec : specs) {
            const auto &fn = spec.at("function");
            const auto name = fn.at("name");
            expect(name != "mcp_list" && name != "mcp_call",
                   "empty MCP configuration advertised");
            asks |= name == "ask_user";
            reads |= name == "read";
            if (model != "chatgpt/default") {
              expect(name != "edit" && name != "parallel",
                     "scope-free worker advertised writes or recursion");
              if (name == "shell") {
                shell = true;
                expect(!fn["parameters"]["properties"].contains("outputs"),
                       "read-only worker advertised generated files");
              }
            }
          }
          expect(reads &&
                     (model == "chatgpt/default" ? asks : (!asks && shell)),
                 "incorrect role capabilities");
          if (model == "chatgpt/default") {
            int cur = step++;
            if (cur == 0) {
              bool advertised = false;
              for (const auto &spec : specs)
                if (spec.at("function").at("name") == "parallel")
                  advertised = spec["function"]["parameters"]["properties"]
                                   ["tasks"]["maxItems"] == (limited ? 3 : 9);
              expect(advertised, "parallel schema lost the batch limit");
              Json tasks = Json::array();
              for (char id = 'A'; id <= 'F'; ++id)
                tasks.push_back({{"id", std::string(1, id)},
                                 {"specialist", "investigator"},
                                 {"scope", Json::array()},
                                 {"task", "Trace a separate failing case"}});
              return request(tasks);
            }
            int capacity = 0;
            for (const auto &spec : specs)
              if (spec.at("function").at("name") == "parallel")
                capacity = spec["function"]["parameters"]["properties"]
                               ["tasks"]["maxItems"].get<int>();
            // Keep parallel tool schema stable mid-turn to preserve prompt
            // caches; remaining starts are reported in the tool receipt and
            // enforced at dispatch time.
            expect(capacity == (limited ? 3 : 9),
                   "parallel tool schema mutated mid-turn and broke prompt cache");
            auto body =
                Json::parse(messages.back().at("content").get<std::string>());
            if (limited)
              expect(body.at("error").get<std::string>().find(
                         "Batch limit 3") != std::string::npos,
                     "configured limit lacks actionable feedback");
            else
              expect(body.size() == 6 &&
                         body.back()["workers_remaining"] == 3 &&
                         body.back()["id"] == "F",
                     "lost a queued worker");
            return reply("reviewed");
          }
          ++started;
          std::unique_lock lock(mutex);
          ++active_count;
          if (active_count > high_water)
            high_water = active_count.load();
          cv.notify_all();
          expect(cv.wait_for(lock, std::chrono::seconds(3),
                             [&] { return high_water >= 3; }),
                 "the first wave did not fill");
          --active_count;
          return reply("evidence");
        });
    (void)waves.ask("check independent cases");
    expect(started == (limited ? 0 : 6) && high_water == (limited ? 0 : 3) &&
               waves.incomplete() == limited,
           "queued worker count or configured cap incorrect");
  }
  {
    // Requesting more workers than remain in the turn returns actionable
    // feedback without mutating the parallel tool schema mid-turn.
    mk::Journal excess_journal(env.path + "/state", "", root);
    std::atomic<int> estep = 0;
    Json first_specs, second_specs;
    bool saw_remaining_err = false;
    auto ecfg = config();
    ecfg["max_worker_batch"] = 9;
    ecfg["max_workers_per_turn"] = 9;
    ecfg["max_worker_concurrency"] = 3;
    mk::Engine excess_eng(
        excess_journal, bridge, ecfg, [](auto, auto) {},
        [&](const Json &, const std::string &model, const Json &messages,
            const Json &specs, const std::string &) -> Json {
          if (delegation_review(messages))
            return reply(workflow_pass);
          if (model != "chatgpt/default")
            return reply("ok");
          int cur = estep++;
          if (cur == 0) {
            first_specs = specs;
            Json tasks = Json::array();
            for (char id = 'A'; id <= 'F'; ++id)
              tasks.push_back({{"id", std::string(1, id)},
                               {"specialist", "investigator"},
                               {"scope", Json::array()},
                               {"task", "Inspect independent slice"}});
            return request(tasks);
          }
          if (cur == 1) {
            second_specs = specs;
            Json more = Json::array();
            for (char id = 'G'; id <= 'J'; ++id)
              more.push_back({{"id", std::string(1, id)},
                              {"specialist", "investigator"},
                              {"scope", Json::array()},
                              {"task", "Exceed remaining starts"}});
            return request(more);
          }
          saw_remaining_err =
              messages.back().at("content").get<std::string>().find(
                  "remaining this turn 3") != std::string::npos;
          return reply("handled remaining limit");
        });
    (void)excess_eng.ask("verify cache-stable worker remaining cap");
    expect(first_specs == second_specs && saw_remaining_err,
           "parallel schema mutated or excess remaining starts lacked feedback");
  }

  std::atomic<int> criteria_main = 0, criteria_seen = 0;
  std::set<std::string> methods;
  mk::Provider criteria = [&](const Json &, const std::string &model,
                              const Json &messages, const Json &,
                              const std::string &) -> Json {
    if (delegation_review(messages))
      return reply(workflow_pass);
    if (model == "chatgpt/default") {
      if (criteria_main++ == 0)
        return request(
            Json::array({{{"id", "cite"},
                          {"task", "investigate"},
                          {"specialist", "investigator"},
                          {"check", "cite exact code locations"}},
                         {{"id", "distinguish"},
                          {"task", "investigate"},
                          {"specialist", "skeptic"},
                          {"check", "distinguish verified from speculative"}},
                         {{"id", "ground"},
                          {"task", "investigate"},
                          {"specialist", "planner"},
                          {"check", "ground each in actual files"}},
                         {{"id", "command"},
                          {"task", "investigate"},
                          {"specialist", "investigator"},
                          {"check", "true"}}}));
      auto report =
          Json::parse(messages.back().at("content").get<std::string>());
      expect(report[0]["status"] == "fulfilled" &&
                 report[1]["status"] == "fulfilled" &&
                 report[2]["status"] == "fulfilled" &&
                 report[3]["status"] == "failed" &&
                 report[3]["error"].get<std::string>().find(
                     "Missing required worker check: true") !=
                     std::string::npos,
             "investigator criteria or command gate incorrect");
      return reply("criteria checked");
    }
    auto assignment = messages.back().at("content").get<std::string>();
    {
      std::lock_guard guard(mutex);
      methods.insert(messages.front().at("content").get<std::string>());
    }
    if (assignment.find("cite exact code locations") != std::string::npos ||
        assignment.find("distinguish verified from speculative") !=
            std::string::npos ||
        assignment.find("ground each in actual files") != std::string::npos)
      ++criteria_seen;
    return reply("report");
  };
  mk::Engine criteria_engine(
      journal, bridge, config(), [](auto, auto) {}, criteria);
  auto mixed = criteria_engine.ask("criteria case");
  expect(mixed.find("criteria checked") != std::string::npos &&
             criteria_engine.incomplete() && criteria_seen == 3 &&
             methods.size() == 4,
         "investigator reporting criteria were not preserved");

  std::atomic<int> strict_main = 0;
  mk::Provider strict = [&](const Json &, const std::string &model,
                            const Json &messages, const Json &,
                            const std::string &) -> Json {
    if (delegation_review(messages))
      return reply(workflow_pass);
    if (model == "chatgpt/default") {
      if (strict_main++ == 0)
        return request(Json::array({{{"id", "implement"},
                                     {"task", "edit"},
                                     {"specialist", "implementer"},
                                     {"scope", Json::array({"file.cpp"})},
                                     {"check", "cite exact code locations"}}}));
      auto report =
          Json::parse(messages.back().at("content").get<std::string>());
      expect(report[0]["status"] == "failed" &&
                 report[0]["error"].get<std::string>().find(
                     "Missing required worker check") != std::string::npos,
             "implementer check was relaxed");
      return reply("strict checked");
    }
    return reply("report");
  };
  mk::Engine strict_engine(
      journal, bridge, config(), [](auto, auto) {}, strict);
  expect(strict_engine.ask("strict case").find("strict checked") !=
                 std::string::npos &&
             strict_engine.incomplete(),
         "implementer strict check case failed");

  // Non-array worker scope must be rejected cleanly with invalid_argument,
  // not a raw JSON type error.
  std::atomic<int> bad_scope_main = 0;
  bool saw_scope_err = false;
  mk::Provider bad_scope = [&](const Json &, const std::string &model,
                               const Json &messages, const Json &,
                               const std::string &) -> Json {
    if (delegation_review(messages))
      return reply(workflow_pass);
    if (model == "chatgpt/default") {
      if (bad_scope_main++ == 0)
        return request(Json::array({{{"id", "s1"},
                                     {"task", "inspect"},
                                     {"specialist", "investigator"},
                                     {"scope", "src/a.cpp"}}}));
      saw_scope_err = messages.back().at("content").get<std::string>().find(
                          "Worker scope must be an array") != std::string::npos;
      return reply("handled invalid scope");
    }
    return reply("unreachable");
  };
  mk::Engine bad_scope_engine(
      journal, bridge, config(), [](auto, auto) {}, bad_scope);
  (void)bad_scope_engine.ask("invalid scope case");
  expect(saw_scope_err, "non-array worker scope was not rejected cleanly");

  // "." must overlap any other path in worker scope.
  std::atomic<int> dot_main = 0;
  bool saw_dot_overlap = false;
  mk::Provider dot_scope = [&](const Json &, const std::string &model,
                               const Json &messages, const Json &,
                               const std::string &) -> Json {
    if (delegation_review(messages))
      return reply(workflow_pass);
    if (model == "chatgpt/default") {
      if (dot_main++ == 0)
        return request(Json::array({{{"id", "d1"},
                                     {"task", "edit root"},
                                     {"specialist", "implementer"},
                                     {"scope", Json::array({"."})}},
                                    {{"id", "d2"},
                                     {"task", "edit file"},
                                     {"specialist", "implementer"},
                                     {"scope", Json::array({"src/a.cpp"})}}}));
      saw_dot_overlap = messages.back().at("content").get<std::string>().find(
                            "Invalid or overlapping worker path") !=
                        std::string::npos;
      return reply("handled dot overlap");
    }
    return reply("unreachable");
  };
  mk::Engine dot_engine(
      journal, bridge, config(), [](auto, auto) {}, dot_scope);
  (void)dot_engine.ask("dot overlap scope case");
  expect(saw_dot_overlap, "scope '.' did not overlap 'src/a.cpp'");

  // Legitimate filename starting with ".." (like "..foo") must be accepted.
  std::atomic<int> dotdot_main = 0, dotdot_workers = 0;
  mk::Provider dotdot_scope = [&](const Json &, const std::string &model,
                                  const Json &messages, const Json &,
                                  const std::string &) -> Json {
    if (delegation_review(messages))
      return reply(workflow_pass);
    if (model == "chatgpt/default") {
      if (dotdot_main++ == 0)
        return request(Json::array({{{"id", "f1"},
                                     {"task", "inspect ..foo"},
                                     {"specialist", "investigator"},
                                     {"scope", Json::array({"..foo"})}}}));
      return reply("handled dotdot filename");
    }
    ++dotdot_workers;
    return reply("ok");
  };
  mk::Engine dotdot_engine(
      journal, bridge, config(), [](auto, auto) {}, dotdot_scope);
  expect(dotdot_engine.ask("dotdot filename scope case") ==
                 "handled dotdot filename" &&
             dotdot_workers == 1,
         "legitimate '..foo' worker scope path was rejected");

  // Steering requesting subagents resets worker turn headroom.
  {
    mk::Journal sj(env.path + "/state", "", root);
    mk::Bridge sb(sj.id, root);
    Json scfg = config();
    scfg["max_worker_batch"] = 1;
    scfg["max_workers_per_turn"] = 1;
    std::atomic<int> smain = 0, sworkers = 0;
    mk::Engine *seng_ptr = nullptr;
    mk::Provider sp = [&](const Json &, const std::string &model,
                          const Json &messages, const Json &,
                          const std::string &) -> Json {
      if (delegation_review(messages))
        return reply(workflow_pass);
      if (model == "chatgpt/default") {
        ++smain;
        if (smain == 1)
          return request(Json::array({{{"id", "w1"},
                                       {"task", "first check"},
                                       {"specialist", "investigator"}}}));
        if (smain == 2) {
          expect(seng_ptr &&
                     seng_ptr->steer("please use your subagents for step 2"),
                 "failed to queue steering requesting subagents");
          Json call = {{"id", "n1"},
                       {"name", "note"},
                       {"args", {{"text", "pivot"}}}};
          auto r = reply("");
          r["calls"] = Json::array({call});
          r["message"] = {
              {"role", "assistant"},
              {"content", nullptr},
              {"tool_calls",
               Json::array({{{"id", "n1"},
                             {"type", "function"},
                             {"function",
                              {{"name", "note"},
                               {"arguments", call["args"].dump()}}}}})}};
          return r;
        }
        if (smain == 3)
          return request(Json::array({{{"id", "w2"},
                                       {"task", "second check"},
                                       {"specialist", "investigator"}}}));
        return reply("both workers completed");
      }
      ++sworkers;
      return reply("worker ok");
    };
    mk::Engine seng(sj, sb, scfg, [](auto, auto) {}, sp);
    seng_ptr = &seng;
    expect(seng.ask("run first worker") == "both workers completed" &&
               sworkers == 2,
           "steering requesting subagents did not restore worker headroom");
  }

  // Deteriorating Bayesian prior caps concurrency at 1 and warns in method.
  {
    mk::Journal dj(env.path + "/state", "", root);
    mk::Bridge db(dj.id, root);
    const std::string model = "deepseek/deepseek-chat";
    for (int i = 0; i < 25; ++i) {
      const std::string role = "worker-" + std::to_string(i + 1);
      dj.event("assignment", {{"id", "a" + std::to_string(i)},
                              {"role", role},
                              {"model", model},
                              {"specialist", "investigator"}});
      dj.event("assignment_outcome",
               {{"role", role},
                {"status", i < 20 ? "fulfilled" : "failed"}});
    }
    Json dcfg = config();
    dcfg["worker_adaptive"] = true;
    dcfg["max_worker_concurrency"] = 2;
    std::atomic<int> dmain = 0, active = 0, max_active = 0, started = 0;
    bool saw_warning = false;
    std::mutex dm;
    std::condition_variable dcv;
    mk::Provider dp = [&](const Json &, const std::string &m,
                          const Json &messages, const Json &,
                          const std::string &) -> Json {
      if (delegation_review(messages))
        return reply(workflow_pass);
      if (m == "chatgpt/default") {
        if (dmain++ == 0)
          return request(Json::array({{{"id", "x1"},
                                       {"task", "probe one"},
                                       {"specialist", "investigator"}},
                                      {{"id", "x2"},
                                       {"task", "probe two"},
                                       {"specialist", "investigator"}}}));
        return reply("done deteriorating");
      }
      if (messages.dump().find("deteriorating") != std::string::npos)
        saw_warning = true;
      int cur = ++active;
      int prev = max_active.load();
      while (cur > prev && !max_active.compare_exchange_weak(prev, cur)) {
      }
      {
        std::unique_lock lk(dm);
        ++started;
        dcv.notify_all();
        dcv.wait_for(lk, std::chrono::milliseconds(150),
                     [&] { return started >= 2; });
      }
      --active;
      return reply("probe done");
    };
    mk::Engine deng(dj, db, dcfg, [](auto, auto) {}, dp);
    expect(deng.ask("run probes") == "done deteriorating" &&
               max_active == 1 && saw_warning,
           "deteriorating prior did not cap concurrency to 1 or warn method");
  }
}
