#include "engine.hpp"
#include "actions.hpp"
#include "progress.hpp"
#include "provider.hpp"
#include "repository.hpp"
#include "workflow_review.hpp"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <unistd.h>

namespace {
using mk::Json;
void require(bool ok, const char *message) {
  if (!ok)
    throw std::runtime_error(message);
}
struct Environment {
  std::filesystem::path old_cwd = std::filesystem::current_path();
  std::string dir = "/tmp/makorin-engine-XXXXXX";
  std::vector<std::pair<std::string, std::optional<std::string>>> old;
  Environment() {
    if (!mkdtemp(dir.data()))
      throw std::runtime_error("mkdtemp failed");
    for (auto name : {"HOME", "XDG_CONFIG_HOME", "XDG_STATE_HOME",
                      "XDG_RUNTIME_DIR", "YUNUSBRIDGE_DIR"}) {
      auto p = std::getenv(name);
      old.emplace_back(name, p ? std::optional<std::string>(p) : std::nullopt);
      std::string value = dir + "/" + name;
      std::filesystem::create_directories(value);
      setenv(name, value.c_str(), 1);
    }
    std::filesystem::create_directories(dir + "/root");
    std::filesystem::create_directories(dir + "/state");
    std::filesystem::current_path(dir + "/root");
  }
  ~Environment() {
    mk::interrupted = 0;
    std::filesystem::current_path(old_cwd);
    for (const auto &[name, value] : old) {
      if (value)
        setenv(name.c_str(), value->c_str(), 1);
      else
        unsetenv(name.c_str());
    }
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
  }
};
Json answer(const std::string &text) {
  return {{"text", text},
          {"message", {{"role", "assistant"}, {"content", text}}},
          {"calls", Json::array()},
          {"usage",
           {{"input", 100}, {"output", 10}, {"cached", 20}, {"cost", 0.01}}}};
}
Json call(const std::string &id, const std::string &name, Json args) {
  return {{"id", id}, {"name", name}, {"args", std::move(args)}};
}
Json calls(Json c) {
  Json wire = Json::array();
  for (const auto &x : c)
    wire.push_back(
        {{"id", x["id"]},
         {"type", "function"},
         {"function", {{"name", x["name"]}, {"arguments", x["args"].dump()}}}});
  auto r = answer("");
  r["calls"] = c;
  r["message"] = {
      {"role", "assistant"}, {"content", nullptr}, {"tool_calls", wire}};
  return r;
}
bool fails(auto f, std::string part) {
  try {
    f();
  } catch (const std::exception &e) {
    return std::string(e.what()).find(part) != std::string::npos;
  }
  return false;
}
Json config() {
  return {{"model", "chatgpt/default"},
          {"sub_model", "deepseek/deepseek-chat"},
          {"review_model", "gemini/default"},
          {"decision_model", ""},
          {"embedding_model", ""},
          {"mcp", Json::object()},
          {"effort", "high"},
          {"context_bytes", 40000}};
}
void pairing(const Json &messages) {
  std::set<std::string> pending;
  for (const auto &m : messages) {
    if (m.value("role", std::string()) == "assistant" &&
        m.contains("tool_calls"))
      for (const auto &c : m["tool_calls"])
        pending.insert(c["id"].get<std::string>());
    if (m.value("role", std::string()) == "tool")
      require(pending.erase(m.at("tool_call_id").get<std::string>()) == 1,
              "orphan tool result after compaction");
  }
  require(pending.empty(), "orphan assistant tool call after compaction");
}
} // namespace
void test_engine() {
  Environment env;
  auto root = std::filesystem::current_path();
  auto state = std::filesystem::path(env.dir) / "state";
  mk::Journal journal(state, "", root);
  mk::Bridge bridge(journal.id, root);
  std::atomic<int> main_round = 0, worker_first = 0, worker_done = 0;
  std::atomic<bool> approve = false, saw_error = false, saw_parallel = false;
  std::mutex worker_mutex;
  std::condition_variable worker_cv;
  mk::Provider fake = [&](const Json &, const std::string &model,
                          const Json &messages, const Json &,
                          const std::string &) -> Json {
    if (delegation_review(messages))
      return answer(workflow_pass);
    pairing(messages);
    if (model == "gemini/default")
      return answer(
          approve
              ? R"({"approve":true,"reason":"allowed"})"
              : R"({"approve":false,"reason":"denied","alternative":"stop"})");
    if (model == "deepseek/deepseek-chat") {
      if (messages.back()["role"] == "user") {
        std::unique_lock lock(worker_mutex);
        ++worker_first;
        worker_cv.notify_all();
        require(worker_cv.wait_for(lock, std::chrono::seconds(3),
                                   [&] { return worker_first == 2; }),
                "workers did not run concurrently");
        return calls(Json::array(
            {call("worker-note", "note", {{"text", "worker evidence"}})}));
      }
      ++worker_done;
      return answer("worker complete");
    }
    int n = main_round++;
    if (n == 0)
      return calls(Json::array(
          {call("parallel-1", "parallel",
                {{"tasks", Json::array({"inspect one", "inspect two"})}}),
           call("note-1", "note", {{"text", "main evidence"}}),
           call("read-1", "read", {{"path", "missing.txt"}})}));
    if (n == 1) {
      for (auto &m : messages)
        if (m.value("role", std::string()) == "tool") {
          auto c = m.value("content", std::string());
          if (c.find("worker complete") != std::string::npos)
            saw_parallel = true;
          if (c.find("error") != std::string::npos)
            saw_error = true;
        }
      return answer("draft");
    }
    return answer("final verified");
  };
  auto concurrent = config();
  // This barrier tests simultaneous execution even on a busy CI host.
  concurrent["worker_adaptive"] = false;
  mk::Engine engine(journal, bridge, concurrent, [](auto, auto) {}, fake);
  require(engine.ask("exercise workers", true) == "final verified",
          "goal review did not return final");
  require(main_round == 3 && worker_first == 2 && worker_done == 2 &&
              saw_error && saw_parallel,
          "parallel workers or tool error handling failed");
  require(journal.recall("main evidence").find("main evidence") !=
                  std::string::npos &&
              journal.recall("worker evidence").find("worker evidence") !=
                  std::string::npos,
          "notes missing from history");
  auto usage = journal.stats();
  require(usage["rounds"] == 9 && usage["input"] == 900 &&
              usage["output"] == 90 && usage["cached"] == 180,
          "usage accounting incorrect");
  engine.config["budget_usd"] = 0.01;
  journal.event(
      "usage",
      {{"model", "fixture"}, {"role", "main"}, {"usage", {{"cost", 1.0}}}});
  bool exhausted = false;
  try {
    engine.inspect("search", {{"query", "x"}, {"semantic", true}});
  } catch (const std::exception &e) {
    exhausted = std::string(e.what()).find("budget") != std::string::npos;
  }
  require(exhausted, "embedding budget not enforced");
  engine.config.erase("budget_usd");
  engine.config["mcp"]["fixture"] = {
      {"command", "/proc/self/exe"},
      {"args", Json::array({"--fixture-mcp"})},
      {"read_actions", {{"first", Json::array({"show"})}}}};
  Json mcp_call = {
      {"server", "fixture"}, {"tool", "first"}, {"args", {{"action", "show"}}}};
  auto first_result = engine.inspect("mcp_call", mcp_call);
  require(first_result.contains("content"),
          "declared MCP operation not readable");
  mcp_call["tool"] = "second";
  bool protected_call = false;
  try {
    engine.inspect("mcp_call", mcp_call);
  } catch (const std::exception &) {
    protected_call = true;
  }
  require(protected_call && journal.dashboard()["mcp_calls"] == 1,
          "MCP exemption or dispatch count applied to sibling tool");
  engine.config["web_search"] = {{"server", "fixture"}, {"tool", "first"}};
  require(engine.inspect("web_search", {{"query", "example"}})
                  .contains("content") &&
              journal.dashboard()["mcp_tools"]["fixture/first"] == 2,
          "MCP-backed search missing from meter");
  journal.event("prompt", {{"text", "Work offline."}});
  mcp_call["tool"] = "first";
  for (auto name : {"mcp_call", "mcp_list", "web_search", "search"}) {
    bool excluded = false;
    try {
      auto args = mcp_call;
      args["query"] = "example";
      args["semantic"] = true;
      engine.inspect(name, args);
    } catch (const std::exception &e) {
      auto reason = std::string(e.what());
      excluded = reason.find("offline") != std::string::npos ||
                 reason.find("Offline") != std::string::npos ||
                 reason.find("excluded") != std::string::npos;
    }
    require(excluded && journal.dashboard()["mcp_calls"] == 2,
            "offline research dispatched an excluded request");
  }
  journal.event("steering_applied", {{"text", "You may now browse."}});
  require(engine.inspect("web_search", {{"query", "example"}})
                  .contains("content") &&
              journal.dashboard()["mcp_calls"] == 3,
          "explicit correction did not restore web search");
  journal.event("prompt", {{"text", "Update index.html. Stop searching."}});
  require(
      engine.inspect("mcp_call", mcp_call).value("ok", true) == false &&
          engine.inspect("web_search", {{"query", "x"}}).value("ok", true) ==
              false &&
          engine.inspect("search", {{"query", "x"}, {"semantic", true}})
                  .value("ok", true) == false &&
          journal.dashboard()["mcp_calls"] == 3,
      "stopped research reached an underlying service");
  engine.config["mcp"]["fixture"]["read_actions"]["second"] =
      Json::array({"show"});
  mcp_call["tool"] = "second";
  require(engine.inspect("mcp_call", mcp_call).contains("content"),
          "stopping research blocked an unrelated operation");
  journal.event("steering_applied", {{"text", "You may now browse."}});
  require(engine.inspect("web_search", {{"query", "x"}}).contains("content"),
          "explicit permission did not re-enable a stopped search");
  {
    const std::string original =
        "Update index.html. You may now browse for prices.";
    journal.event("prompt", {{"text", original},
                             {"goal", true},
                             {"goal_start", true}});
    journal.event("steering_applied",
                  {{"text", "PLEASE STOP SEARCHING MORE and apply the HTML"}});
    journal.event("prompt", {{"text", original},
                             {"goal", true},
                             {"goal_start", false},
                             {"retry", true}});
    Json browser = {{"server", "yunuschrome"},
                    {"tool", "chrome"},
                    {"args", {{"action", "eval"}, {"js", "1"}}}};
    auto web = engine.inspect("web_search", {{"query", "prices"}});
    auto chrome = engine.inspect("mcp_call", browser);
    auto paused = [](const Json &result) {
      return result.value("ok", true) == false &&
             result.value("error", "").find("Research paused") != std::string::npos;
    };
    require(paused(web) && paused(chrome),
            "retry of a goal that grants browsing still ran web or browser research");
    journal.event("steering_applied", {{"text", "you may now browse"}});
    require(engine.inspect("web_search", {{"query", "prices"}}).contains("content"),
            "you may now browse did not lift the search stop");
  }
  engine.config["mcp"]["yuncomponents"] = {
      {"command", "/proc/self/exe"},
      {"args", Json::array({"--fixture-mcp"})},
      {"read_actions", {{"yuncomponents", Json::array({"get", "search"})}}}};
  journal.event("prompt", {{"text", "Work offline."}});
  Json catalog = {
      {"server", "yuncomponents"},
      {"tool", "yuncomponents"},
      {"args", {{"action", "get"}, {"ref", "sample"}, {"offset", 4}}}};
  const auto expected = catalog["args"];
  require(engine.inspect("mcp_call", catalog).at("arguments") == expected,
          "offline catalogue entry could not be opened");
  catalog["args"]["mode"] = "local";
  require(engine.inspect("mcp_call", catalog).at("arguments") == expected,
          "ranking filter reached a local reference read");
  catalog["args"]["mode"] = "auto";
  require(fails([&] { engine.inspect("mcp_call", catalog); }, "Offline"),
          "offline lookup allowed a nonlocal mode");
  catalog["args"] = {{"action", "search"}, {"q", "filter"}};
  require(fails([&] { engine.inspect("mcp_call", catalog); }, "Offline"),
          "offline search ran without an explicit local mode");
  engine.config["mcp"]["yunreadyuse"] = {
      {"command", "/proc/self/exe"}, {"args", Json::array({"--fixture-mcp"})},
      {"read_actions", {{"yunreadyuse", Json::array({"search", "describe", "run"})}}}};
  require(engine.inspect("mcp_list", {{"server", "yunreadyuse"}}).is_array(),
          "offline local script catalogue must remain discoverable");
  Json script = {{"server", "yunreadyuse"}, {"tool", "yunreadyuse"},
                 {"args", {{"action", "run"}, {"name", "files.diff"}, {"cwd", root.string()}, {"args", Json::object()}}}};
  require(engine.inspect("mcp_call", script).contains("content"),
          "offline local script must be allowed within workspace");
  script["args"]["network"] = true;
  require(fails([&] { engine.inspect("mcp_call", script); }, "Offline"),
          "offline network scripts must be blocked");
  script["args"].erase("network");
  script["args"]["cwd"] = "/tmp";
  require(fails([&] { engine.inspect("mcp_call", script); }, "workspace"),
          "script cwd outside workspace must be blocked");
  journal.event("steering_applied", {{"text", "You may now browse."}});
  Json edits = Json::array();
  for (int i = 0; i < 4; i++)
    edits.push_back({{"path", "file" + std::to_string(i)},
                     {"before", ""},
                     {"after", "value"}});
  Json proposal = {{"changes", edits}, {"rationale", "test review"}};
  bool denied = false;
  try {
    engine.inspect("edit", proposal);
  } catch (const std::exception &) {
    denied = true;
  }
  require(denied && !std::filesystem::exists(root / "file0"),
          "denied review changed workspace");
  Json generated = {{"command", "printf first > gen1; printf second > gen2; "
                                "printf third > gen3; printf fourth > gen4"},
                    {"outputs", Json::array({"gen1", "gen2", "gen3", "gen4"})},
                    {"rationale", "generate four fixtures"}};
  bool refused = false;
  try {
    engine.inspect("shell", generated);
  } catch (const std::exception &e) {
    refused =
        std::string(e.what()).find("Review declined") != std::string::npos;
  }
  require(refused && !std::filesystem::exists(root / "gen1"),
          "generator bypassed bulk review");
  Json capture = {{"command", "printf diagnostic; printf 'keep\\n' > 'with "
                              "spaces'; printf tmp > scratch"},
                  {"outputs", Json::array({"with spaces"})},
                  {"rationale", "save the requested text"}};
  auto kept = engine.inspect("shell", capture);
  require(kept.at("ok") && kept.at("applied") == Json::array({"with spaces"}) &&
              mk::read_file(root / "with spaces") == "keep\n" &&
              kept.at("diagnostics") == "diagnostic" &&
              !std::filesystem::exists(root / "scratch") &&
              std::filesystem::exists(kept.at("snapshot").get<std::string>()),
          "named output, diagnostics, snapshot or cleanup incorrect");
  capture["command"] = "true";
  auto noop = engine.inspect("shell", capture);
  require(noop.at("ok") && noop.at("applied").empty() &&
              noop.at("snapshot").is_null(),
          "unchanged output should not replace the original");
  capture["command"] = "printf bad > 'with spaces'; exit 3";
  auto failed = engine.inspect("shell", capture);
  require(failed.at("ok") == false && failed.at("code") == 3 &&
              failed.at("applied").empty() &&
              mk::read_file(root / "with spaces") == "keep\n",
          "failed generator wrote to disk");
  approve = true;
  require(engine.inspect("shell", generated).at("applied").size() == 4 &&
              mk::read_file(root / "gen4") == "fourth",
          "approved generator failed");

  engine.inspect("edit", proposal);
  for (int i = 0; i < 4; i++)
    require(std::filesystem::exists(root / ("file" + std::to_string(i))),
            "approved edit missing");
  // A generation command cannot count as checking its own publication.
  // An explicitly empty output list on the subsequent check is a plain shell.
  int tool_round = 0;
  mk::Provider verify = [&](const Json &, const std::string &,
                            const Json &messages, const Json &,
                            const std::string &) -> Json {
    pairing(messages);
    switch (tool_round++) {
    case 0:
      return calls(
          Json::array({call("generate", "shell",
                            {{"command", "printf saved > output.txt"},
                             {"outputs", Json::array({"output.txt"})},
                             {"rationale", "generate requested output"}})}));
    case 1:
      require(mk::read_file(root / "output.txt") == "saved",
              "publication missing");
      return answer("draft");
    case 2:
      require(messages.back().at("role") == "user" &&
                  messages.back().at("content").get<std::string>().find(
                      "Work changed") != std::string::npos,
              "generation incorrectly counted as verification");
      return calls(Json::array({call("verify", "shell",
                                     {{"command", "grep -qx saved output.txt"},
                                      {"outputs", Json::array()}})}));
    default:
      require(Json::parse(messages.back().at("content").get<std::string>())
                      .at("code") == 0,
              "post-publication check failed");
      return answer("confirmed");
    }
  };
  mk::Journal ordinary(state, "", root);
  mk::Bridge ordinary_bridge(ordinary.id, root);
  mk::Engine proof(ordinary, ordinary_bridge, config(), [](auto, auto) {}, verify);
  require(proof.ask("generate fixture") == "confirmed" && tool_round == 4,
          "expected a verification request after publication");
  mk::interrupted = 1;
  bool cancelled = false;
  try {
    engine.ask("cancel");
  } catch (const std::exception &) {
    cancelled = true;
  }
  mk::interrupted = 0;
  require(cancelled, "cancellation not respected");
  std::ofstream(root / "large.txt") << std::string(17000, 'a');
  mk::Journal second(state, "", root);
  mk::Bridge other(second.id, root);
  int rounds = 0;
  mk::Provider compact_fake = [&](const Json &, const std::string &,
                                  const Json &messages, const Json &,
                                  const std::string &) -> Json {
    pairing(messages);
    int n = rounds++;
    if (n)
      require(messages.back().at("role") == "tool" &&
                  messages.back().at("content").get<std::string>().find(
                      "aaaaaaaa") != std::string::npos,
              "compaction lost latest evidence");
    if (n < 3)
      return calls(Json::array(
          {call("large-" + std::to_string(n), "read",
                {{"path", "large.txt"}, {"line", 1}, {"count", 1}})}));
    return answer("compacted");
  };
  mk::Engine compact_engine(
      second, other, config(), [](auto, auto) {}, compact_fake);
  require(compact_engine.ask("test compaction") == "compacted" &&
              second.stats().value("compactions", 0.) > 0,
          "compaction not exercised");
  {
    mk::Journal tail(state, "", root);
    mk::Bridge tail_bridge(tail.id, root);
    auto older =
        calls(Json::array({call("recent", "read", {{"path", "note"}})}));
    tail.history =
        Json::array({{{"role", "system"}, {"content", "rules"}},
                     {{"role", "user"}, {"content", std::string(70000, 'a')}},
                     older.at("message"),
                     {{"role", "tool"},
                      {"tool_call_id", "recent"},
                      {"content", std::string(1500, 'b') + " exact middle " +
                                      std::string(1500, 'c')}}});
    auto settings = config();
    settings["context_bytes"] = 64000;
    mk::Engine resumed(
        tail, tail_bridge, settings, [](auto, auto) {},
        [&](auto &, auto &, const Json &messages, auto &, auto &) {
          pairing(messages);
          require(messages.at(1).at("role") == "user" &&
                      messages.back().at("role") == "user" &&
                      messages.back().at("content").get<std::string>().find(
                          "check the last result") != std::string::npos &&
                      messages.dump().find(" exact middle ") !=
                          std::string::npos,
                  "compaction discarded a recent small tool exchange");
          return answer("retained");
        });
    require(resumed.ask("check the last result") == "retained" &&
                tail.stats().value("compactions", 0.) > 0,
            "recent exchange compaction not exercised");
  }
  {
    mk::Journal kept(state, "", root);
    mk::Bridge kept_bridge(kept.id, root);
    auto read = calls(Json::array(
        {call("read-page", "read", {{"path", "index.html"}})}));
    kept.history = Json::array(
        {{{"role", "system"}, {"content", "rules"}},
         {{"role", "user"}, {"content", std::string(70000, 'q')}},
         read.at("message"),
         {{"role", "tool"},
          {"tool_call_id", "read-page"},
          {"content", std::string(800, 'b') +
                          "Correction to the active request: PLEASE STOP "
                          "SEARCHING MORE and apply the HTML\n"
                          "EXACT-PAGE-TEXT-footer-note" +
                          std::string(800, 'c')}}});
    auto settings = config();
    settings["context_bytes"] = 64000;
    settings["review_model"] = "";
    mk::Engine resumed(
        kept, kept_bridge, settings, [](auto, auto) {},
        [&](auto &, auto &, const Json &messages, auto &, auto &) {
          pairing(messages);
          auto text = messages.dump();
          if (text.find("Makorin output review") != std::string::npos ||
              text.find("Return only the required JSON") != std::string::npos)
            return answer(
                R"({"verdict":"pass","findings":"The retained file text matches.","exceptions":{}})");
          require(text.find("PLEASE STOP SEARCHING MORE") != std::string::npos &&
                      text.find("EXACT-PAGE-TEXT-footer-note") != std::string::npos,
                  "compaction dropped the correction or the current file text");
          return answer("kept");
        });
    std::string got;
    try {
      got = resumed.ask("apply the HTML edit");
    } catch (const std::exception &ex) {
      throw std::runtime_error(std::string("compact ask: ") + ex.what());
    }
    auto ncomp = kept.stats().value("compactions", 0.0);
    if (got != "kept" || !(ncomp > 0))
      throw std::runtime_error("compact result=" + got.substr(0, 180) +
                               " n=" + std::to_string(ncomp));
  }
  {
    // Reopen an older session, including a provider-only field from a
    // previous adapter. Its private metadata must not enter the new lane.
    std::string sid;
    {
      mk::Journal prior(state, "", root);
      sid = prior.id;
      prior.event("prompt",
                  {{"id", "prior"}, {"text", "Keep the satin finish"}});
      prior.checkpoint(
          Json::array({{{"role", "system"}, {"content", "earlier"}},
                       {{"role", "user"}, {"content", "Keep the satin finish"}},
                       {{"role", "assistant"},
                        {"content", "Understood."},
                        {"reasoning_content", "opaque-provider-only"}}}));
    }
    mk::Journal restored(state, sid, root);
    mk::Bridge peer(sid, root);
    auto settings = config();
    settings["model"] = "ollama/small";
    int received = 0;
    mk::Engine compacted(
        restored, peer, settings, [](auto, auto) {},
        [&](auto &, auto &, const Json &m, auto &, auto &) {
          pairing(m);
          auto text = m.dump();
          require(text.find("satin finish") != std::string::npos &&
                      text.find("opaque-provider-only") == std::string::npos,
                  "second compaction lost intent or shared opaque metadata");
          if (++received <= 3)
            return calls(Json::array({call("read" + std::to_string(received),
                                           "read", {{"path", "large.txt"}})}));
          return answer("Finish retained.");
        });
    require(compacted.ask("What was the finish?") == "Finish retained." &&
                restored.stats().value("compactions", 0.) >= 2,
            "did not exercise repeated compaction after resume");
  }
  {
    mk::Journal j(state, "", root);
    mk::Bridge peer(j.id, root);
    int consumed = 0, parent = 0;
    auto compact_settings = config();
    compact_settings["context_bytes"] = 30000;
    mk::Engine dependent(
        j, peer, compact_settings, [](auto, auto) {},
        [&](auto &, const std::string &model, const Json &m, auto &, auto &) {
          if (delegation_review(m))
            return answer(workflow_pass);
          if (model == "chatgpt/default") {
            if (parent++ == 0)
              return calls(Json::array({call(
                  "delegate", "parallel",
                  {{"tasks",
                    Json::array({{{"task", "source details"}, {"id", "a"}},
                                 {{"task", "dependent analysis"},
                                  {"id", "b"},
                                  {"depends_on", Json::array({"a"})}}})}})}));
            return answer("Combined.");
          }
          if (m.dump().find("source details") != std::string::npos)
            return answer(std::string(530, 'x') + "required-middle-fact" +
                          std::string(520, 'y'));
          require(m.dump().find("required-middle-fact") != std::string::npos,
                  "prerequisite dropped during worker compaction");
          if (++consumed <= 2)
            return calls(Json::array({call("inspect" + std::to_string(consumed),
                                           "read", {{"path", "large.txt"}})}));
          return answer("Checked.");
        });
    require(dependent.ask("Consider both cases") == "Combined." &&
                consumed == 3 && j.stats().value("compactions", 0.) >= 2,
            "dependent analysis did not survive repeated compaction");
  }
  int worker_round = 0;
  mk::Provider scope_fake = [&](const Json &, const std::string &model,
                                const Json &messages, const Json &,
                                const std::string &) -> Json {
    if (delegation_review(messages))
      return answer(workflow_pass);
    pairing(messages);
    auto transcript = messages.dump();
    if (model == "chatgpt/default") {
      require(transcript.find("overarching request") != std::string::npos,
              "parent request missing from main loop");
      if (messages.back()["role"] == "user")
        return calls(Json::array(
            {call("delegate", "parallel",
                  {{"tasks", Json::array({"only inspect large.txt"})}})}));
      require(messages.back()["content"].get<std::string>().find(
                  "bounded worker") != std::string::npos,
              "worker assignment not retained during compaction");
      return answer("received");
    }
    require(transcript.find("only inspect large.txt") != std::string::npos,
            "worker lost assignment");
    require(transcript.find("overarching request") == std::string::npos,
            "parent substituted for worker");
    if (worker_round++ < 3)
      return calls(Json::array({call("scope-" + std::to_string(worker_round),
                                     "read", {{"path", "large.txt"}})}));
    return answer("bounded worker");
  };
  mk::Engine scoped(second, other, config(), [](auto, auto) {}, scope_fake);
  require(scoped.ask("overarching request") == "received" && worker_round == 4,
          "worker did not complete all rounds under a distinct parent demand");
  mk::save(root / "AGENTS.md", "PROJECT_GUIDANCE_MARKER");
  Json one = {{"path", "inspect-only.txt"},
              {"before", ""},
              {"after", "should not exist"}};
  Json small_proposal = {{"changes", Json::array({one})},
                         {"rationale", "try writing one path"}};
  bool reviewed_worker = false;
  auto verification = [&](const Json &, const std::string &model,
                          const Json &messages, const Json &,
                          const std::string &) -> Json {
    if (delegation_review(messages))
      return answer(workflow_pass);
    if (model == "gemini/default") {
      auto body = Json::parse(messages.back().at("content").get<std::string>());
      reviewed_worker =
          body.at("actor").get<std::string>().starts_with("worker-") &&
          body.at("worker_assignment") == "only inspect" &&
          body.at("original_user_request") == "parent scope";
      return answer(R"({"approve":false,"reason":"outside assignment"})");
    }
    require(messages.front().at("content").get<std::string>().find(
                "PROJECT_GUIDANCE_MARKER") != std::string::npos,
            "project guidance not shared with agent");
    if (model == "chatgpt/default") {
      if (messages.back().at("role") == "user")
        return calls(Json::array({call(
            "spawn", "parallel", {{"tasks", Json::array({"only inspect"})}})}));
      require(messages.back().at("content").get<std::string>().find(
                  "declined edits") != std::string::npos,
              "worker failed to see review result");
      return answer("parent finished");
    }
    if (messages.back().at("role") == "user")
      return calls(Json::array({call("change", "edit", small_proposal)}));
    require(messages.back().at("content").get<std::string>().find(
                "outside assignment") != std::string::npos,
            "review decision lost");
    return answer("declined edits");
  };
  mk::Engine shared(second, other, config(), [](auto, auto) {}, verification);
  auto denied_report = shared.ask("parent scope");
  require(denied_report.starts_with("Unverified") &&
              denied_report.ends_with("parent finished") && reviewed_worker &&
              !std::filesystem::exists(root / "inspect-only.txt"),
          "worker review omitted authority context");

  auto restricted = config();
  restricted["model"] = "ollama/plain";
  restricted["providers"]["ollama"]["models"]["plain"]["tools"] = false;
  bool no_specs = false;
  mk::Engine plain(
      second, other, restricted, [](auto, auto) {},
      [&](const Json &, const std::string &, const Json &, const Json &specs,
          const std::string &) {
        no_specs = specs.empty();
        Json edit = {{"path", "unexpected"}, {"before", ""}, {"after", "test"}};
        Json args = {{"rationale", "test"}, {"changes", Json::array({edit})}};
        return calls(Json::array({call("unexpected", "edit", args)}));
      });
  bool rejected = false;
  try {
    plain.ask("simple question");
  } catch (const std::exception &e) {
    rejected =
        std::string(e.what()).find("tools disabled") != std::string::npos;
  }
  require(no_specs && rejected && !std::filesystem::exists(root / "unexpected"),
          "tools executed despite disabled capabilities");
  mk::Journal billed(state, "", root);
  mk::Bridge receipt_bridge(billed.id, root);
  auto limited = config();
  limited["budget_usd"] = 0.01;
  int requests = 0;
  mk::Engine paid(
      billed, receipt_bridge, limited, [](auto, auto) {},
      [&](const Json &, const std::string &, const Json &, const Json &,
          const std::string &) -> Json {
        ++requests;
        throw mk::ReceiptError(
            "truncated",
            {{"cost", 0.02}, {"input", 70}, {"cached", 15}, {"output", 6}});
      });
  for (const std::string expected : {"truncated", "budget"}) {
    bool threw = false;
    try {
      paid.ask("check budget");
    } catch (const std::exception &e) {
      threw = std::string(e.what()).find(expected) != std::string::npos;
    }
    require(threw, "charged validation failure lost or replayed");
  }
  require(requests == 1 && billed.stats()["cost"] == 0.02 &&
              billed.stats()["rounds"] == 1,
          "double-billed invalid completion");
  mk::private_dir(mk::config_path().parent_path());
  mk::save(
      mk::config_path(),
      R"({"mcp":{"local":{"command":"my-mcp-server","args":["--stdio"]},"remote":{"url":"https://example.org/mcp","bearer_token_env":"MCP_TOKEN"}}})");
  require(mk::configuration().at("mcp").size() == 2, "documented MCP setup");
}

void test_reliability() {
  Environment env;
  auto root = std::filesystem::current_path();
  auto state = std::filesystem::path(env.dir) / "state";
  auto edit = [](std::string path) {
    return calls(Json::array({call(
        "edit", "edit",
        {{"changes",
          Json::array({{{"path", path}, {"before", ""}, {"after", "ok"}}})},
         {"rationale", "fixture"}})}));
  };
  auto sh = [](std::string command) {
    return calls(Json::array({call("shell", "shell", {{"command", command}})}));
  };
  {
    std::string session;
    {
      mk::Journal j(state, "", root);
      session = j.id;
      j.event("prompt",
              {{"id", "original"}, {"text", "Use red"}, {"goal", true}});
      j.event("steering_applied", {{"text", "Use blue instead"}});
      j.checkpoint(Json::array({{{"role", "system"}, {"content", "fixture"}}}));
    }
    mk::Journal resumed(state, session, root);
    mk::Bridge b(session, root);
    auto cfg = config();
    cfg["independent_review"] = true;
    bool saw_correction = false;
    int rounds = 0;
    mk::Engine engine(
        resumed, b, cfg, [](auto, auto) {},
        [&](const Json &, const std::string &model, const Json &messages,
            const Json &, const std::string &) {
          if (model == "gemini/default") {
            auto evidence =
                Json::parse(messages.back().at("content").get<std::string>());
            const auto &goal = evidence.at("goal_context");
            saw_correction =
                goal.at("objective") == "Use red" &&
                goal.at("updates")[0]["text"] == "Use blue instead";
            return answer(
                R"({"verdict":"pass","findings":"consistent with correction"})");
          }
          return answer(++rounds == 1 ? "draft" : "blue");
        });
    require(engine.ask("Continue") == "blue" && rounds == 2 && saw_correction,
            "resumed goal reviewer lost steering");
  }
  // Each correction arrives while a reviewer is examining the old request.
  // The third draft still needs its own tool phase and independent review.
  {
    mk::Journal j(state, "", root);
    mk::Bridge b(j.id, root);
    auto cfg = config();
    cfg["independent_review"] = true;
    mk::Engine *active = nullptr;
    int main_calls = 0, reviews = 0;
    mk::Engine e(
        j, b, cfg, [](auto, auto) {},
        [&](const Json &, const std::string &model, const Json &messages,
            const Json &, const std::string &) {
          pairing(messages);
          if (model == "gemini/default") {
            if (++reviews <= 2) {
              require(active->steer(reviews == 1 ? "Use blue instead."
                                                 : "Keep blue and add a dot."),
                      "correction rejected during review");
              return answer(R"({"verdict":"repair","findings":"stale"})");
            }
            auto body = messages.back().at("content").get<std::string>();
            require(body.find("Use blue instead.") < body.find("Keep blue") &&
                        body.find("blue.") != std::string::npos,
                    "review lost the corrected request or saved file");
            return answer(R"({"verdict":"pass","findings":"checked blue."})");
          }
          switch (++main_calls) {
          case 1:
            return answer("red");
          case 2:
            return answer("blue");
          case 3:
            return calls(Json::array(
                {call("write", "edit",
                      {{"changes", Json::array({{{"path", "color.txt"},
                                                 {"before", ""},
                                                 {"after", "blue."}}})},
                       {"rationale", "apply both corrections"}})}));
          case 4:
            return sh("grep -Fx blue. color.txt");
          case 5:
            return answer("saved");
          default:
            return answer("confirmed");
          }
        });
    active = &e;
    auto output = e.ask("Choose red.", true);
    require(output == "confirmed" && reviews == 3 && main_calls == 6 &&
                j.pending.empty() &&
                mk::read_file(root / "color.txt") == "blue.",
            "superseded reviews consumed the corrected goal's tool phase");
  }
  // A proposed answer cannot dismiss a negative blind review. A changed
  // revision has to pass another review, with no third automatic repair.
  for (const std::string scenario :
       {"repair", "persistent", "ignored", "unavailable", "malformed", "churn",
        "recheck", "blocked"}) {
    mk::Journal j(state, "", root);
    mk::Bridge b(j.id, root);
    auto path = "goal-" + scenario + ".txt";
    int main_calls = 0, reviews = 0;
    auto change = [&](std::string before, std::string after) {
      return calls(Json::array({call(
          "edit", "edit",
          {{"changes",
            Json::array(
                {{{"path", path}, {"before", before}, {"after", after}}})},
           {"rationale", "save the requested text"}})}));
    };
    mk::Engine e(
        j, b, config(), [](auto, auto) {},
        [&](const Json &, const std::string &model, const Json &messages,
            const Json &, const std::string &) {
          pairing(messages);
          if (model == "gemini/default") {
            ++reviews;
            auto body = messages.back().at("content").get<std::string>();
            require(messages.size() == 2 &&
                        body.find("private draft") == std::string::npos &&
                        body.find(reviews == 1 || scenario == "recheck" ||
                                          scenario == "malformed"
                                      ? "wrong value"
                                      : "right value") != std::string::npos,
                    "review did not use the current saved artifact");
            if (scenario == "unavailable")
              throw std::runtime_error("offline fixture");
            if (scenario == "malformed")
              return answer("maybe");
            if (scenario == "blocked" && reviews == 1)
              return answer(
                  R"({"verdict":"blocked","findings":"Check the corrected file."})");
            if (scenario == "churn" ||
                ((scenario == "repair" || scenario == "recheck" ||
                  scenario == "blocked") &&
                 reviews == 2))
              return answer(
                  R"({"verdict":"pass","findings":"checked the saved text"})");
            return answer(
                R"({"verdict":"repair","findings":"incorrect value"})");
          }
          switch (++main_calls) {
          case 1:
            return change("", "wrong value");
          case 2:
            return sh("test -s " + path);
          case 3:
            return answer("private draft");
          case 4:
            if (scenario == "ignored")
              return answer("done");
            require(messages.back().at("content").get<std::string>().find(
                        "Goal review") != std::string::npos,
                    "review prompt missing");
            if (scenario == "recheck")
              return sh("grep -q wrong " + path);
            return change("wrong value", "right value");
          case 5:
            if (scenario == "recheck")
              return answer("now checked");
            return sh("test -s " + path);
          case 6:
            if (scenario == "recheck")
              return answer("confirmed");
            return answer("second draft");
          case 7:
            return scenario == "churn" ? change("right value", "third value")
                                       : answer("confirmed");
          case 8:
            return sh("test -s " + path);
          default:
            return answer("done");
          }
        });
    auto output = e.ask("Create " + path, true);
    const bool passed =
        scenario == "repair" || scenario == "recheck" || scenario == "blocked";
    if (scenario == "churn")
      require(mk::read_file(root / path) == "right value" && main_calls == 7,
              "model published another change past the review limit");
    require((output == "confirmed") == passed && e.incomplete() != passed &&
                j.pending.empty() == passed &&
                (passed || output.starts_with("Unverified")),
            "goal verdict not enforced");
    require(reviews == ((passed || scenario == "persistent" ||
                         scenario == "churn" || scenario == "malformed")
                            ? 2
                            : 1) &&
                main_calls <= 9,
            "goal review loop exceeded its bounds");
    bool planned = false, read_back = false;
    for (auto &event : j.insights("why")) {
      if (event.value("phase", "") == "plan") {
        auto step = event.at("steps").at(0);
        planned = step.at("path") == path && step.at("verify") == "existence" &&
                  step.at("requirements") == Json::array({"R1"});
      }
      if (event.value("phase", "") == "readback") {
        require(planned && event.at("status") == "matched",
                "readback missing plan");
        read_back = true;
      }
    }
    require(read_back, "no native change review");
  }
  {
    mk::Journal j(state, "", root);
    mk::Bridge b(j.id, root);
    auto cfg = config();
    cfg["max_rounds"] = 1;
    int calls = 0;
    mk::Engine e(
        j, b, cfg, [](auto, auto) {},
        [&](auto &, auto &, auto &, auto &, auto &) {
          ++calls;
          return answer("draft");
        });
    require(e.ask("summarize", true).starts_with("Unverified") && calls == 1 &&
                !j.pending.empty(),
            "round exhaustion silently skipped goal review");
  }
  {
    mk::Journal j(state, "", root);
    mk::Bridge b(j.id, root);
    int requests = 0;
    mk::Engine e(
        j, b, config(), [](auto, auto) {},
        [&](const Json &, const std::string &, const Json &messages,
            const Json &, const std::string &) {
          pairing(messages);
          if (++requests <= 6)
            return calls(Json::array({call("stat" + std::to_string(requests),
                                           "resources", Json::object())}));
          require(messages.back().at("content").get<std::string>().find(
                      "Skipped duplicate observation") != std::string::npos,
                  "stalled read did not receive recovery guidance");
          return answer("The prior reading is available.");
        });
    require(e.ask("summarize") == "The prior reading is available." &&
                requests == 7,
            "duplicate observations interrupted a recoverable turn");
  }
  {
    mk::Journal j(state, "", root);
    mk::Bridge b(j.id, root);
    int count = 0;
    mk::Engine e(
        j, b, config(), [](auto, auto) {},
        [&](auto &, auto &, const Json &m, const Json &tools, auto &) {
          pairing(m);
          if (++count <= 7)
            return calls(Json::array({call("stat" + std::to_string(count),
                                           "resources", Json::object())}));
          if (count == 8) {
            require(tools.empty(), "stalled loop did not isolate replanning");
            return answer("Use the earlier readings." + std::string(1080, 'p'));
          }
          auto plan = [](const Json &item) {
            return item.at("role") == "assistant" &&
                   item.at("content").is_string() &&
                   item.at("content").get_ref<const std::string &>().starts_with(
                       "Use the earlier readings.");
          };
          require(!tools.empty() && m.size() >= 3 && plan(m[m.size() - 2]) &&
                      std::count_if(m.begin(), m.end(), plan) == 1,
                  "tool availability or replan lost or duplicated");
          return answer("Used previous evidence.");
        });
    require(e.ask("Summarize the resources") == "Used previous evidence." &&
                count == 9 && !e.incomplete(),
            "stalled investigation failed to change course");
  }
  {
    mk::Journal j(state, "", root);
    mk::Bridge b(j.id, root);
    int step = 0;
    std::string shown;
    mk::Engine e(
        j, b, config(),
        [&](auto who, auto text) {
          if (who == "question")
            shown = text;
        },
        [&](auto &, auto &, const Json &m, auto &, auto &) {
          if (++step == 1)
            return calls(
                Json::array({call("ask", "ask_user",
                                  {{"question", "Short summary?"},
                                   {"default", "Two lines"}}),
                             call("work", "resources", Json::object())}));
          pairing(m);
          require(m[m.size() - 2].at("content").get<std::string>().find(
                      "unanswered") != std::string::npos &&
                      m.back().at("tool_call_id") == "work",
                  "optional question stalled or implied consent");
          return answer("Summary ready.");
        });
    require(e.ask("Summarize resources") == "Summary ready." && step == 2 &&
                shown.find("Two lines") != std::string::npos,
            "preference did not reach terminal");
  }
  {
    mk::Journal j(state, "", root);
    mk::Bridge b(j.id, root);
    std::ofstream file(root / "ordinary.txt");
    for (int i = 0; i < 90; ++i)
      file << "entry " << i << '\n';
    file.close();
    int count = 0;
    mk::Engine e(
        j, b, config(), [](auto, auto) {},
        [&](auto &, auto &, const Json &m, auto &, auto &) {
          pairing(m);
          if (++count <= 85)
            return calls(Json::array({call(
                "read" + std::to_string(count), "read",
                {{"path", "ordinary.txt"}, {"line", count}, {"count", 1}})}));
          return answer("Surveyed.");
        });
    require(e.ask("Summarize the entries") == "Surveyed." && count == 86 &&
                !e.incomplete(),
            "ordinary turn stopped while making progress");
  }
  {
    mk::Journal j(state, "", root);
    mk::Bridge b(j.id, root);
    int count = 0;
    mk::Engine e(
        j, b, config(), [](auto, auto) {},
        [&](auto &, auto &, auto &, auto &, auto &) {
          ++count;
          return calls(Json::array({call("eof" + std::to_string(count), "read",
                                         {{"path", "ordinary.txt"},
                                          {"line", 100 + count},
                                          {"count", 1}})}));
        });
    try {
      e.ask("Inspect missing lines");
    } catch (const std::runtime_error &error) {
      require(std::string(error.what()).find("No new verified milestone") !=
                  std::string::npos,
              "unexpected investigation error");
    }
    require(count == 48 && !j.pending_requests().empty(),
            "empty reads earned extra model calls");
  }
  {
    std::string session, request;
    {
      mk::Journal j(state, "", root);
      session = j.id;
      mk::Bridge b(j.id, root);
      int round = 0;
      mk::Engine e(
          j, b, config(), [](auto, auto) {},
          [&](auto &, auto &, auto &, auto &, auto &) {
            if (++round == 1)
              return calls(Json::array(
                  {call("read-before-outage", "read",
                        {{"path", "ordinary.txt"}, {"count", 1}})}));
            throw mk::ProviderUnavailable("long service outage", 90);
          });
      try {
        e.ask("Find the first entry");
        throw std::runtime_error("failed turn appeared complete");
      } catch (const mk::ProviderUnavailable &) {
      }
      request = j.pending_requests().front().at("id");
    }
    mk::Journal j(state, session, root);
    mk::Bridge b(j.id, root);
    int requests = 0;
    mk::Engine e(
        j, b, config(), [](auto, auto) {},
        [&](auto &, auto &, const Json &m, auto &, auto &) {
          ++requests;
          pairing(m);
          require(m.dump().find("entry 0") != std::string::npos &&
                      m.back().at("content").get<std::string>().find(
                          "Request: Find the first entry") !=
                          std::string::npos &&
                      j.insights("request_id") == request,
                  "ordinary continuation lost the task, ID or observation");
          return answer("entry 0");
        });
    require(e.ask("continue") == "entry 0" && j.pending.empty() &&
                requests == 1 && j.stats().at("tools") == 1,
            "ordinary recovery repeated work");
    j.event("prompt", {{"id", "first"}, {"text", "first task"}});
    j.event("prompt", {{"id", "second"}, {"text", "second task"}});
    require(e.ask("go on").find("/retry ID") != std::string::npos &&
                requests == 1 && j.pending_requests().size() == 2,
            "continuation guessed across unrelated ordinary tasks");
  }
  {
    mk::Journal j(state, "", root);
    mk::Bridge b(j.id, root);
    int step = 0;
    std::string id;
    mk::Engine e(
        j, b, config(), [](auto, auto) {},
        [&](const Json &, const std::string &, const Json &m, const Json &,
            const std::string &) {
          if (!step++)
            return calls(Json::array({call(
                "sh", "shell",
                {{"command", "echo bad >&2; echo \"${PIPESTATUS[0]}\""},
                 {"checks", Json::array({"trace.txt"})},
                 {"rationale", "check trace output"}})}));
          auto body = Json::parse(m.back().at("content").get<std::string>());
          if (step == 2) {
            require(body.at("code") != 0 && body.contains("hint"),
                    "POSIX shell diagnosis missing");
            id = body.at("receipt_id");
            return calls(Json::array({call("short", "output", {{"id", id}})}));
          }
          require(body.at("text").get<std::string>().find("PIPESTATUS") !=
                      std::string::npos,
                  "short failed receipt was lost");
          return answer("The command failed.");
        });
    require(e.ask("look at this command").starts_with("Unverified") &&
                step == 3,
            "reading a receipt resolved the failure");
  }
  auto check = [&](std::vector<Json> script, bool success, bool goal = false,
                   std::string prompt = "create and verify fixtures") {
    mk::Journal j(state, "", root);
    mk::Bridge b(j.id, root);
    size_t n = 0;
    mk::Engine e(
        j, b, config(), [](auto, auto) {},
        [&](const Json &, const std::string &selected, const Json &m,
            const Json &, const std::string &) {
          pairing(m);
          if (selected == "gemini/default") {
            require(m.size() == 2 &&
                        m.back()["content"].get<std::string>().find(
                            "first draft") == std::string::npos,
                    "independent goal review leaked draft");
            return answer(R"({"verdict":"pass","findings":"All requested artifacts are present."})");
          }
          return n < script.size() ? script.at(n++) : answer("done");
        });
    auto result = e.ask(prompt, goal);
    if ((result == "done") != success)
      throw std::runtime_error("verification mismatch for " + prompt +
                               " script " + mk::clipped(mk::dump(script), 260) +
                               " result " + mk::clipped(result, 420));
    require(j.pending.empty() == success,
            "pending work wrongly cleared or retained");
  };
  {
    mk::Journal journal(state, "", root);
    mk::Evidence evidence(journal);
    evidence.changed(Json::array({"A"}));
    auto version = evidence.version({"A"});
    evidence.changed(Json::array({"B"}));
    require(version == evidence.version({"A"}) &&
                version != evidence.version({"A", "B"}),
            "sibling changed a disjoint worker check");
    evidence.invalidate({"A"});
    require(version != evidence.version({"A"}),
            "worker ignored an invalidated path");
  }
  {
    // Effects are journaled once and survive replay.
    const std::string payload(200, 'p');
    std::string id;
    {
      mk::Journal journal(state, "", root);
      id = journal.id;
      journal.event("prompt", {{"id", "grow"}, {"text", "many effects"}});
      mk::Evidence evidence(journal);
      for (int i = 0; i < 40; ++i)
        require(evidence.claim("mcp:" + std::to_string(i) + payload),
                "new effect refused");
      evidence.changed(Json::array({"A"}));
      require(std::filesystem::file_size(journal.path) < 40 * 1000,
              "journal repeats earlier effects");
    }
    mk::Journal replay(state, id, root);
    auto saved = replay.pending_requests().at(0);
    mk::Evidence resumed(replay);
    resumed.reset(saved);
    require(saved.at("evidence").at("effects").size() == 40 &&
                resumed.claimed("mcp:0" + payload) &&
                !resumed.claim("mcp:39" + payload) &&
                saved.at("evidence").at("unchecked").size() == 1,
            "replay lost claimed effects");
  }
  std::ofstream("other") << "needle";
  check({edit("grep-target"), sh("grep -q needle other grep-target")}, false);
  check({edit("ignored"),
         calls(Json::array({call("wrong", "shell",
                                 {{"command", "sh -c true test"},
                                  {"checks", Json::array({"ignored"})},
                                  {"rationale", "wrong"}})}))},
        false);
  auto suite = [&](std::string path, std::string command) {
    return calls(Json::array({call("suite", "shell",
                                   {{"command", command},
                                    {"checks", Json::array({path})},
                                    {"rationale", "check saved output"}})}));
  };
  check({edit("file with spaces"), sh("test -s 'file with spaces'")}, true);
  std::ofstream("Makefile") << "test:\n\tfalse\n";
  check({edit("dry"), suite("dry", "make test -n")}, false);
  std::ofstream("other.c") << "int other;\n";
  check({edit("new.c"), suite("new.c", "gcc -fsyntax-only other.c")}, false);
  check({edit("include.c"),
         suite("include.c", "gcc -fsyntax-only -I include.c other.c")},
        false);
  std::filesystem::create_directory("tests");
  std::ofstream("tests/Makefile") << "test:\n\tgrep -qx ok ../attached\n";
  check({edit("attached"), suite("attached", "make test -Ctests")}, true);
  check({edit("ctest-target"), suite("ctest-target", "ctest")}, false);
  check({edit("empty-quiet"), suite("empty-quiet", "ctest -Q")}, false);
  std::ofstream("CTestTestfile.cmake")
      << "add_test(actual /usr/bin/test -s quiet-file)\n";
  check({edit("quiet-file"), suite("quiet-file", "ctest -Q")}, true);
  check({edit("quiet-list"), suite("quiet-list", "ctest --show-only")}, false);
  std::filesystem::remove("CTestTestfile.cmake");
  auto report = mk::tool_outcome(
      "shell", {{"command", "grep marker report"}},
      {{"code", 0}, {"stdout", "marker Ran 0 tests in 0s"}, {"stderr", ""}});
  require(!report.contains("empty_suite"),
          "grep result mistaken for empty suite");
  for (bool repair : {false, true}) {
    const std::string path = repair ? "rechecked" : "changed";
    mk::Journal j(state, "", root);
    mk::Bridge b(j.id, root);
    int round = 0;
    mk::Engine e(
        j, b, config(), [](auto, auto) {},
        [&](auto &, auto &, const Json &m, auto &, auto &) {
          pairing(m);
          switch (round++) {
          case 0:
            return edit(path);
          case 1:
            return sh("grep -qx ok " + path);
          case 2:
            std::ofstream(path) << "no";
            return answer("done");
          case 3:
            if (repair)
              return sh("grep -qx no " + path);
          }
          return answer("done");
        });
    auto report = e.ask("verify the saved file");
    require((report == "done") == repair && round == (repair ? 5 : 4) &&
                mk::read_file(path) == "no",
            "outside change after a passing check was ignored or overwritten");
  }
  check({edit("first"), sh("pwd")}, false);
  check({edit("bare"), sh("test bare")}, false);
  check({edit("mislabelled"),
         calls(Json::array({call("wrong", "shell",
                                 {{"command", "date"},
                                  {"checks", Json::array({"mislabelled"})},
                                  {"rationale", "unrelated"}})}))},
        false);
  check({edit("second"), sh("test -s second"), sh("test -s missing")}, false);
  check({edit("third"), sh("test -s third"), edit("fourth")}, false);
  check({edit("fifth"), answer("draft"), edit("sixth"), answer("review"),
         edit("seventh")},
        false, true);
  check({edit("eight"), sh("test -s eight")}, true);
  check({sh("test -s repaired"), edit("repaired"), sh("test -s repaired")},
        true);
  check({edit("audited"), sh("test -s audited"), answer("first draft"),
         edit("after-audit"), sh("test -s after-audit")},
        true, true);
  std::ofstream("test_indirect.sh") << "grep -qx ok indirect\n";
  check({edit("indirect"),
         calls(Json::array({call("check", "shell",
                                 {{"command", "sh test_indirect.sh"},
                                  {"checks", Json::array({"indirect"})},
                                  {"rationale", "test fixture"}})}))},
        true);
  check({sh("exit 7")}, false);
  check({calls(Json::array({call("negative", "shell",
                                 {{"command", "exit 1"},
                                  {"expected_exit", 1},
                                  {"rationale", "negative control"}})}))},
        true, false, "observe an expected failure");
  check({calls(Json::array({call("git", "git", {{"view", "status"}})}))},
        false);
  check({answer("done")}, false);
  check({answer("done")}, true, false, "hello");
  check({edit("empty.cpp"), sh("test -s empty.cpp")}, false);
  check({answer("done")}, false, false, "inspect this repository");
  check({answer("tests passed")}, false, false, "report results");
}

void test_goal_continuation() {
  Environment env;
  auto root = std::filesystem::current_path();
  auto state = std::filesystem::path(env.dir) / "state";
  // A timeout followed by an apply-only instruction belongs to the original
  // request. Its earlier correction must still constrain tool dispatch.
  {
    mk::Journal j(state, "", root);
    mk::Bridge b(j.id, root);
    auto cfg = config();
    cfg["review_model"] = "";
    int step = 0;
    bool rejoined = false;
    mk::Engine *active = nullptr;
    mk::Engine e(
        j, b, cfg, [](auto, auto) {},
        [&](const Json &, const std::string &, const Json &m, const Json &tools,
            const std::string &) -> Json {
          pairing(m);
          if (++step == 1) {
            require(
                active->steer("Please stop searching and apply the changes."),
                "could not steer the active goal");
            return calls(
                Json::array({call("late", "history", {{"query", "x"}})}));
          }
          if (step == 2)
            throw std::runtime_error("provider transport failed: timeout");
          if (step == 3) {
            rejoined =
                m.dump().find("Create report.txt") != std::string::npos &&
                m.dump().find("JUST FRICKING APPLY") != std::string::npos;
            for (auto &spec : tools)
              require(spec["function"]["name"] != "web_search" &&
                          spec["function"]["name"] != "parallel",
                      "retry advertised more research or delegation");
            return calls(Json::array(
                {call("save", "edit",
                      {{"changes", Json::array({{{"path", "report.txt"},
                                                 {"before", ""},
                                                 {"after", "saved"}}})},
                       {"rationale", "Save the report"}})}));
          }
          if (step == 4)
            return calls(Json::array(
                {call("check", "shell",
                      {{"command", "grep -qx saved report.txt"}})}));
          return answer("The report is saved.");
        });
    active = &e;
    require(fails([&] { e.ask("Create report.txt", true); }, "timeout"),
            "transport failure did not interrupt the goal");
    auto id = j.pending_requests().at(0).at("id");
    try {
      e.ask("JUST FRICKING APPLY");
    } catch (const std::exception &ex) {
      throw std::runtime_error(std::string("apply follow-up: ") + ex.what());
    }
    require(rejoined && !e.incomplete() && j.pending_requests().empty() &&
                j.insights("goal")["id"] == id &&
                mk::read_file(root / "report.txt") == "saved",
            "apply-only follow-up lost the interrupted goal or saved file");
  }
  // Even a model alternating tool names and poll keys has to stop. The
  // unverified request must still be resumable with the original objective.
  {
    mk::Journal j(state, "", root);
    mk::Bridge b(j.id, root);
    auto cfg = config();
    cfg["review_model"] = "";
    int steps = 0;
    mk::Engine e(
        j, b, cfg, [](auto, auto) {},
        [&](const Json &, const std::string &, const Json &m, const Json &,
            const std::string &) -> Json {
          pairing(m);
          ++steps;
          if (steps <= 6)
            return calls(
                Json::array({call("read-" + std::to_string(steps), "resources",
                                  {{"poll_seconds", steps}})}));
          if (steps == 7) {
            require(m.dump().find("Create result.txt") != std::string::npos,
                    "apply retry lost the original request");
            return calls(
                Json::array({call("save", "shell",
                                  {{"command", "printf ready > result.txt"},
                                   {"outputs", Json::array({"result.txt"})},
                                   {"rationale", "Save report"}})}));
          }
          if (steps == 8)
            return calls(Json::array(
                {call("check", "shell",
                      {{"command", "grep -qx ready result.txt"}})}));
          return answer("Saved and checked.");
        });
    std::string reply;
    try {
      reply = e.ask("Create result.txt. Stop searching.");
    } catch (const std::exception &ex) {
      throw std::runtime_error(std::string("bounded stop: ") + ex.what());
    }
    require(steps == 6 && e.incomplete() &&
                reply.find("Unverified") != std::string::npos &&
                j.pending_requests().size() == 1 &&
                !std::filesystem::exists("result.txt"),
            "poll-shaped calls hid an unsaved request");
    try {
      e.ask("Just apply it");
    } catch (const std::exception &ex) {
      throw std::runtime_error(std::string("just-apply: ") + ex.what());
    }
    require(!e.incomplete() && j.pending_requests().empty() &&
                mk::read_file(root / "result.txt") == "ready",
            "bounded stop could not resume to a verified generated output");
  }
  {
    mk::Journal j(state, "", root);
    mk::Bridge b(j.id, root);
    auto cfg = config();
    cfg["review_model"] = "";
    int steps = 0;
    bool saw_pause = false, saw_turkish = false;
    mk::Engine e(
        j, b, cfg, [](auto, auto) {},
        [&](const Json &, const std::string &, const Json &m, const Json &,
            const std::string &) -> Json {
          pairing(m);
          auto body = m.dump();
          if (body.find("Makorin output review") != std::string::npos ||
              body.find("Return only the required JSON") != std::string::npos)
            return answer(
                R"({"verdict":"pass","findings":"The saved paragraph matches.","exceptions":{}})");
          if (steps == 0) {
            ++steps;
            return calls(Json::array(
                {call("late", "web_search", {{"query", "asus laptop"}}),
                 call("browser", "mcp_call",
                      {{"server", "yunuschrome"},
                       {"tool", "chrome"},
                       {"args", {{"action", "eval"}, {"js", "1"}}}})}));
          }
          if (steps == 1) {
            ++steps;
            saw_pause = body.find("Research paused") != std::string::npos;
            return calls(Json::array({call(
                "words", "edit",
                {{"changes",
                  Json::array({{{"path", "index.html"},
                                {"before", ""},
                                {"after", "<p>old</p>\n"}}})},
                 {"rationale",
                  "Listeyi g\u00fcncelle ve fiyatlar\u0131 s\u0131rala"}})}));
          }
          if (steps == 2) {
            ++steps;
            saw_turkish = body.find("Keep the rationale in English") !=
                          std::string::npos;
            return calls(Json::array({call(
                "quoted", "edit",
                {{"changes",
                  Json::array({{{"path", "index.html"},
                                {"before", ""},
                                {"after", "<p>old</p>\n"}}})},
                 {"rationale",
                  "Set the title to \"37 Stokta g\u00fcncelle\""}})}));
          }
          ++steps;
          return answer("Saved.");
        });
    std::string reply;
    try {
      reply = e.ask("Update the list in the HTML. Stop searching.");
    } catch (const std::exception &ex) {
      reply = ex.what();
    }
    auto page = std::filesystem::exists(root / "index.html")
                    ? mk::read_file(root / "index.html")
                    : std::string{};
    if (!(saw_pause && saw_turkish &&
          page.find("<p>old</p>") != std::string::npos))
      throw std::runtime_error(
          "stop gate failed pause=" + std::to_string(saw_pause) +
          " turkish=" + std::to_string(saw_turkish) + " steps=" +
          std::to_string(steps) + " page=" + page + " reply=" +
          reply.substr(0, 500));
  }
  {
    mk::Journal j(state, "", root);
    mk::Bridge b(j.id, root);
    auto cfg = config();
    cfg["review_model"] = "";
    int workers = 0;
    bool refused = false;
    mk::Engine e(
        j, b, cfg, [](auto, auto) {},
        [&](const Json &, const std::string &model, const Json &m, const Json &,
            const std::string &) -> Json {
          if (delegation_review(m))
            return answer(workflow_pass);
          pairing(m);
          if (model == "deepseek/deepseek-chat") {
            ++workers;
            throw std::runtime_error(
                "Round limit reached (16). deliverable not written");
          }
          if (workers == 0)
            return calls(Json::array({call(
                "batch", "parallel",
                {{"tasks",
                  Json::array({{{"id", "asus"},
                                {"task", "Find ASUS prices on Akakce"},
                                {"required", true}}})}})}));
          auto body = m.back().at("content").get<std::string>();
          refused = body.find("not started") != std::string::npos ||
                    body.find("already investigated") != std::string::npos ||
                    body.find("external reason") != std::string::npos;
          if (workers > 1)
            return answer("restarted");
          if (!refused)
            return calls(Json::array({call(
                "batch2", "parallel",
                {{"tasks",
                  Json::array({{{"id", "asus"},
                                {"task", "Find ASUS prices on Akakce"},
                                {"required", true}}})}})}));
          return answer("Stopped.");
        });
    std::string reply;
    try {
      reply = e.ask("Research the ASUS list");
    } catch (const std::exception &ex) {
      throw std::runtime_error(std::string("reissue: ") + ex.what());
    }
    if (!(workers == 1 && refused &&
          reply.find("Stopped.") != std::string::npos))
      throw std::runtime_error(
          "a required worker was started again after the same failure workers=" +
          std::to_string(workers) + " refused=" + std::to_string(refused) +
          " reply=" + reply);
  }
  {
    mk::Journal j(state, "", root);
    mk::Bridge b(j.id, root);
    bool blocked = false;
    try {
      mk::Engine(j, b, config(), [](auto, auto) {},
                 [](auto &, auto &, auto &, auto &, auto &) {
                   return answer("should not run");
                 })
          .ask("you spent so much already");
    } catch (const std::exception &ex) {
      auto msg = std::string(ex.what());
      blocked = msg.find("Spend stopped") != std::string::npos &&
                msg.find("unpriced") != std::string::npos;
    }
    require(blocked, "a spend objection still admitted a model call");
    int ran = 0;
    mk::Engine again(j, b, config(), [](auto, auto) {},
                     [&](auto &, auto &, auto &, auto &, auto &) {
                       ++ran;
                       return answer("continuing");
                     });
    require(again.ask("you may spend") == "continuing" && ran == 1,
            "permission to spend did not admit the next call");
  }
  // Exercise the real loop past the former 96-call interruption. Each read
  // has a distinct observation and every compacted exchange must stay paired.
  for (bool limited : {false, true}) {
    mk::Journal j(state, "", root);
    mk::Bridge b(j.id, root);
    auto cfg = config();
    cfg["review_model"] = "";
    if (limited)
      cfg["max_rounds"] = 12;
    auto lines = std::ofstream(root / "trace.txt");
    for (int i = 1; i <= 102; ++i)
      lines << "record " << i << '\n';
    lines.close();
    int rounds = 0;
    bool advanced = false;
    mk::Engine e(
        j, b, cfg,
        [&](auto name, auto text) {
          if (name == "progress" && text.starts_with("Goal continuing"))
            advanced = true;
        },
        [&](const Json &, const std::string &, const Json &m, const Json &,
            const std::string &) {
          pairing(m);
          if (++rounds <= 101)
            return calls(Json::array({call(
                "r" + std::to_string(rounds), "read",
                {{"path", "trace.txt"}, {"line", rounds}, {"count", 1}})}));
          return answer("Read the requested records.");
        });
    try {
      auto result = e.ask("summarize the records", true);
      require(!limited && advanced && rounds == 103 && !e.incomplete() &&
                  result == "Read the requested records.",
              "productive goal did not continue through review");
    } catch (const std::exception &ex) {
      require(limited && rounds == 12 && !advanced &&
                  std::string(ex.what()).find("Round limit reached (12)") !=
                      std::string::npos,
              ex.what());
    }
  }
}

void test_resume_evidence() {
  Environment env;
  auto root = std::filesystem::current_path();
  auto state = std::filesystem::path(env.dir) / "state";
  std::string sid, id;
  auto ignore = [](auto, auto) {};
  {
    mk::Journal j(state, "", root);
    sid = j.id;
    mk::Bridge b(sid, root);
    int n = 0;
    mk::Engine e(
        j, b, config(), ignore, [&](auto &, auto &, auto &, auto &, auto &) {
          if (n++ == 0)
            return calls(Json::array(
                {call("c", "edit",
                      {{"changes", Json::array({{{"path", "resume.txt"},
                                                 {"before", ""},
                                                 {"after", "ok"}}})},
                       {"rationale", "recover"}})}));
          if (n == 2)
            throw std::runtime_error("transport offline");
          return answer("unrelated");
        });
    bool failed = false;
    try {
      e.ask("save and test");
    } catch (const std::runtime_error &ex) {
      failed = std::string(ex.what()) == "transport offline";
    }
    require(failed && mk::read_file(root / "resume.txt") == "ok",
            "interrupted edit missing");
    id = j.pending_requests().at(0).at("id");
    require(e.ask("another question") == "unrelated" &&
                j.pending == "save and test",
            "new question replaced pending work");
  }
  {
    mk::Journal j(state, sid, root);
    mk::Bridge b(sid, root);
    std::ofstream("test_resume.sh") << "grep -qx 'user edit' resume.txt\n";
    bool recover = false;
    int n = 0;
    mk::Engine e(
        j, b, config(), ignore,
        [&](auto &, auto &, const Json &m, auto &, auto &) {
          pairing(m);
          if (n++ == 0) {
            auto info = m.back()["content"].get<std::string>();
            require(info.find("resume.txt") != std::string::npos &&
                        info.find("applied") != std::string::npos,
                    "recovery omitted applied path");
          }
          if (recover && m.back()["role"] == "user")
            return calls(Json::array(
                {call("verify", "shell",
                      {{"command", "sh test_resume.sh"},
                       {"checks", Json::array({"resume.txt"})},
                       {"rationale",
                        "Verify recovered content without overwriting it"}})}));
          return answer("done");
        });
    require(e.retry(id).starts_with("Unverified") && e.incomplete() && n == 2,
            "retry erased proof requirement");
    std::ofstream("resume.txt") << "user edit";
    require(e.retry("").starts_with("Unverified effects") && n == 2,
            "retry did not pause on conflict");
    recover = true;
    require(e.retry(id + " resume") == "done" && j.pending.empty() &&
                mk::read_file("resume.txt") == "user edit",
            "explicit continuation replaced outside work");
  }
}
void test_limits() {
  Environment env;
  auto root = std::filesystem::current_path();
  auto state = std::filesystem::path(env.dir) / "state";
  mk::Journal j(state, "", root);
  mk::Bridge b(j.id, root);
  auto cfg = config();
  cfg["model"] = "ollama/test";
  cfg["providers"]["ollama"]["models"]["test"]["context"] = 4096;
  int n = 0;
  auto provider = [&](auto &, auto &, auto &, auto &, auto &) {
    ++n;
    return answer("done");
  };
  auto ignore = [](auto, auto) {};
  mk::Engine small(j, b, cfg, ignore, provider);
  require(fails([&] { small.ask(std::string(18000, 'x')); }, "Input limit") &&
              !n,
          "oversized request dispatched");
  {
    auto capped = config();
    capped["context_bytes"] = 4096;
    mk::Engine tiny(j, b, capped, ignore, provider);
    require(fails([&] { tiny.ask(std::string(5000, 'x')); }, "Input limit") &&
                !n,
            "explicit byte limit silently increased");
    capped["decision_model"] = "ollama/decide";
    capped["context_bytes"] = 6800;
    capped["effort"] = "auto";
    mk::Engine with_helper(j, b, capped, ignore, provider);
    require(fails([&] { with_helper.ask(std::string(3000, 'x')); },
                  "Input limit") &&
                !n,
            "oversized request charged a helper");
    capped = config();
    capped["budget_usd"] = 0;
    mk::Engine zero(j, b, capped, ignore, provider);
    require(fails([&] { zero.ask("zero budget"); }, "budget") && !n,
            "explicit zero budget admitted work");
  }
  {
    mk::Journal single_log(state, "", root);
    mk::Bridge single_bridge(single_log.id, root);
    auto single = config();
    single["max_rounds"] = 1;
    int requests = 0;
    mk::Engine one(single_log, single_bridge, single, ignore,
                   [&](auto &, auto &, auto &, auto &, auto &) {
                     ++requests;
                     return calls(Json::array(
                         {call("note", "note", {{"text", "bounded"}})}));
                   });
    require(fails([&] { one.ask("one round"); }, "Round limit") &&
                requests == 1,
            "round budget silently increased");
  }
  cfg["effort"] = "hgh";
  require(fails([&] { mk::validate_settings(cfg); }, "effort"),
          "invalid effort accepted");
  cfg["effort"] = "auto";
  cfg["rates"]["ollama/test"] = {{"input", 1}};
  require(fails([&] { mk::validate_settings(cfg); }, "output"),
          "invalid completion rate accepted");
  auto incomplete =
      mk::receipt(cfg, "ollama/test", {{"input", 40}, {"output", 5}});
  require(incomplete["input"] == 40 && incomplete["output"] == 5 &&
              incomplete.contains("pricing_error"),
          "receipt lost on pricing error");
  auto bad =
      mk::receipt(cfg, "ollama/test", {{"input", -12}, {"cost", -0.1}}, true);
  require(bad["cost"].is_null() && bad["input"].is_null() &&
              bad["invalid_fields"].size() == 2,
          "negative receipt");
  cfg["rates"]["ollama/test"]["output"] = 2;
  auto u = mk::receipt(cfg, "ollama/test",
                       {{"input", 40}, {"output", 5}, {"cached", 50}});
  require(u["cached"].is_null() && u["estimated_usd"] == 0.00005,
          "bad cache or pricing");
  cfg["budget_usd"] = 0.02;
  cfg["providers"] = Json::object();
  cfg.erase("rates");
  cfg["sub_model"] = "ollama/sub";
  int main = 0;
  std::atomic<int> worker = 0;
  mk::Engine limited(
      j, b, cfg, ignore,
      [&](auto &, const std::string &model, auto &, auto &, auto &) {
        if (model == "ollama/sub") {
          ++worker;
          std::this_thread::sleep_for(std::chrono::milliseconds(25));
          return answer("ok");
        }
        ++main;
        return calls(Json::array(
            {call("batch", "parallel",
                  {{"tasks", Json::array({"inspect A", "inspect B"})}})}));
      });
  require(fails([&] { limited.ask("parallel budget"); }, "budget") &&
              main == 1 && worker == 1 && j.stats()["cost"] == 0.02,
          "unpriced workers exceeded threshold");
  cfg["unpriced_policy"] = "stop";
  mk::Journal independent(state, "", root);
  mk::Admission meter;
  require(fails([&] { meter.enter(cfg, independent, "ollama/test", 1000); },
                "bounded price"),
          "unpriced stop ignored");
  cfg["rates"]["ollama/test"] = {{"input", 10}, {"output", 10}};
  cfg["max_output_tokens"] = 1100;
  require(fails([&] { meter.enter(cfg, independent, "ollama/test", 1000); },
                "reservation"),
          "unaffordable dispatch");
}

void test_publication_recovery() {
  Environment env;
  auto root = std::filesystem::current_path();
  auto state = std::filesystem::path(env.dir) / "state";
  auto git = [&](std::vector<std::string> args) {
    args.insert(args.begin(), "/usr/bin/git");
    auto r = mk::run(args, "", 10, 4096);
    require(r.code == 0, "fixture git failed");
    return r.out;
  };
  git({"init", "-q"});
  for (auto path : {"one.txt", "two.txt", "other.txt"})
    std::ofstream(path) << "original";
  git({"add", "."});
  git({"-c", "user.name=Test", "-c", "user.email=test@example.invalid",
       "commit", "-qm", "fixture"});
  auto head = git({"rev-parse", "HEAD"});
  auto change = [](std::string path, std::string before, std::string after) {
    return Json{{"path", path}, {"before", before}, {"after", after}};
  };
  Json first, latest;
  {
    mk::Journal old(state, "", root);
    auto edit = [&](Json changes) {
      auto result = mk::edit_workspace(
          root, state / "snapshots", changes, true,
          [&](auto &type, auto &data) { old.event(type, data); });
      require(result.at("ok"), "fixture edit failed");
      return result.at("snapshot");
    };
    first = edit(Json::array({change("one.txt", "original", "intermediate"),
                              change("other.txt", "original", "unrelated")}));
    latest = edit(Json::array({change("one.txt", "intermediate", "final")}));
    edit(Json::array({change("two.txt", "original", "second")}));
  }
  std::ofstream("other.txt") << "external";
  auto reject = [&](std::set<std::string> paths) {
    try {
      mk::recover_repository_edits(root, state, paths);
    } catch (const std::exception &) {
      return;
    }
    throw std::runtime_error("accepted unrelated or unverified edits");
  };
  reject({"one.txt", "other.txt"});
  reject({"../one.txt"});
  reject({".env"});
  git({"add", "other.txt"});
  reject({"one.txt"});
  require(git({"diff", "--cached", "--name-only"}) == "other.txt\n",
          "recovery modified the index");
  git({"restore", "--staged", "other.txt"});
  const Json paths = Json::array({"one.txt", "two.txt"});
  std::string sid;
  {
    mk::Journal j(state, "", root);
    sid = j.id;
    mk::Bridge b(sid, root);
    int round = 0;
    mk::Engine e(
        j, b, config(), [](auto, auto) {},
        [&](auto &, auto &, const Json &m, auto &, auto &) {
          auto last = m.back().at("content").get<std::string>();
          switch (++round) {
          case 1:
            return calls(
                Json::array({call("recover", "git",
                                  {{"view", "recover"},
                                   {"paths", paths},
                                   {"rationale", "Resume verified work"}})}));
          case 2:
            require(Json::parse(last).at("recovered") == paths,
                    "earlier edits did not match");
            return calls(Json::array({call("early", "git",
                                           {{"view", "publish"},
                                            {"message", "Fix both"},
                                            {"rationale", "Deliver fixes"}})}));
          case 3:
            require(last.find("missing checks") != std::string::npos,
                    "recovery reused stale checks");
            return calls(Json::array(
                {call("test", "shell",
                      {{"command", "sh test_saved.sh"},
                       {"checks", paths},
                       {"rationale", "Check the recovered files"}})}));
          case 4:
            require(Json::parse(last).at("code") == 0 &&
                        j.insights("requirements").at(0).at("status") ==
                            "verified" &&
                        j.insights("requirements").at(1).at("status") !=
                            "delivered",
                    "recovered files did not require independent delivery");
            return calls(Json::array({call("publish", "git",
                                           {{"view", "publish"},
                                            {"message", "Fix both"},
                                            {"rationale", "Deliver fixes"}})}));
          default:
            require(
                last.find("GitHub origin") != std::string::npos,
                "publish did not reach the real checkout after fresh checks");
            throw std::runtime_error("fixture stop");
          }
        });
    e.approve_publish = [](const auto &, const auto &) { return false; };
    std::ofstream("test_saved.sh")
        << "grep -qx final one.txt && grep -qx second two.txt\n";
    try {
      e.ask("fix all bugs and apply locally and on ghrepo");
      throw std::runtime_error("expected interrupted request");
    } catch (const std::runtime_error &ex) {
      if (std::string(ex.what()) != "fixture stop")
        throw;
    }
  }
  mk::Journal resumed(state, sid, root);
  auto pending = resumed.pending_requests().at(0);
  auto refs = pending.at("recovered").at("one.txt");
  require(pending.at("paths") == paths && refs.at("first") == first &&
              refs.at("latest") == latest && pending.at("edits").empty(),
          "recovery lost the original baseline or fabricated a new edit");
  auto proposal = mk::publication_files(root, state / "snapshots", pending);
  require(proposal.size() == 2 &&
              proposal.at("one.txt").at("before") == "original" &&
              proposal.at("one.txt").at("after") == "final",
          "recovered proposal lost its original contents");
  mk::Bridge b(sid, root);
  mk::Engine e(
      resumed, b, config(), [](auto, auto) {},
      [&](auto &, auto &, const Json &m, auto &, auto &) -> Json {
        require(m.back().at("content").get<std::string>().find(
                    "missing checks") != std::string::npos,
                "retry reused old checks");
        throw std::runtime_error("resumed");
      });
  try {
    e.retry("");
    throw std::runtime_error("unrelated batch member blocked retry");
  } catch (const std::runtime_error &ex) {
    if (std::string(ex.what()) != "resumed")
      throw;
  }
  std::ofstream("one.txt") << "external";
  require(e.retry("").starts_with("Unverified effects") &&
              mk::read_file("one.txt") == "external" &&
              git({"rev-parse", "HEAD"}) == head,
          "retry ignored concurrent changes");
  // Matching only the final snapshot would admit edits based on outside work.
  mk::Journal another(state, "", root);
  auto outside = mk::edit_workspace(
      root, state / "snapshots",
      Json::array({change("one.txt", "external", "another")}), true,
      [&](auto &type, auto &data) { another.event(type, data); });
  reject({"one.txt"});
  pending["edits"].push_back(outside);
  try {
    mk::publication_files(root, state / "snapshots", pending);
  } catch (const std::runtime_error &ex) {
    if (std::string(ex.what()).find("Outside changes") != std::string::npos)
      return;
    throw;
  }
  throw std::runtime_error("later edit imported an outside change");
}

void test_turn_boundaries() {
  Environment env;
  auto root = std::filesystem::current_path();
  auto state = std::filesystem::path(env.dir) / "state";
  auto ignore = [](auto, auto) {};
  auto cfg = config();
  {
    mk::Journal j(state, "", root);
    mk::Bridge b(j.id, root);
    int round = 0;
    bool approved = false;
    std::vector<std::string> failures;
    mk::Engine e(j, b, cfg, ignore,
                 [&](auto &, auto &, const Json &messages, auto &, auto &) {
                   if (round)
                     failures.push_back(messages.back().at("content"));
                   if (++round <= 2)
                     return calls(Json::array({call(
                         "publish-" + std::to_string(round), "git",
                         {{"view", "publish"},
                          {"message", "Fix regression"},
                          {"rationale", "Deliver the verified fixes"}})}));
                   return answer("No changes published.");
                 });
    e.approve_publish = [&](const auto &, const auto &) {
      approved = true;
      return false;
    };
    auto result = e.ask("Publish the existing changes");
    require(result.find("GitHub publication failed 2 times") !=
                std::string::npos,
            "publication report omitted the failed attempts");
    require(!approved && failures.size() >= 2 &&
                failures[0].find("git view recover") != std::string::npos &&
                failures[1].find("git view recover") != std::string::npos &&
                failures[1].find("resolve failures") == std::string::npos,
            "empty request led to a recursive publication failure");
  }
  {
    mk::Journal j(state, "", root);
    mk::Bridge b(j.id, root);
    int n = 0;
    mk::Engine e(
        j, b, cfg, ignore, [&](auto &, auto &, const Json &m, auto &, auto &) {
          if (++n == 1)
            throw std::runtime_error("offline");
          if (n == 2)
            require(m.back().at("content").get<std::string>().find(
                        "Goal: Push to GitHub") != std::string::npos,
                    "continuation lost original goal");
          if (j.insights("requirements").front().at("deliverable") == "answer")
            return answer("The earlier request still needs a push.");
          return answer("Blocked: cannot push to GitHub.");
        });
    try {
      e.ask("Push to GitHub", true);
    } catch (const std::runtime_error &) {
    }
    auto id = j.pending_requests().at(0).at("id");
    auto result = e.ask("go on");
    require(result.starts_with("Unverified") && e.incomplete() &&
                j.pending_requests().size() == 1 &&
                j.pending_requests().at(0).at("id") == id,
            "go on detached from blocked goal");
    e.ask("what happened?");
    require(j.pending_requests().size() == 1 &&
                j.dashboard().at("run_status") != "complete",
            "an unrelated answer marked pending goal complete");
  }
  {
    std::string session;
    {
      mk::Journal j(state, "", root);
      session = j.id;
      j.event("prompt", {{"id", "original"},
                         {"text", "Fix both files and push to GitHub"},
                         {"goal", true},
                         {"goal_start", true}});
      j.event("edit_applied", {{"paths", Json::array({"first.txt"})}});
      j.event("prompt", {{"id", "orphan"},
                         {"text", "go on"},
                         {"goal", true},
                         {"goal_start", false}});
      j.event("edit_applied", {{"paths", Json::array({"second.txt"})}});
      mk::Bridge b(j.id, root);
      mk::Engine e(j, b, cfg, ignore,
                   [&](auto &, auto &, const Json &, auto &, auto &) {
                     return answer("Blocked: missing checks.");
                   });
      require(e.ask("continue").starts_with("Unverified"),
              "old continuation skipped outstanding checks");
    }
    mk::Journal reopened(state, session, root);
    auto requests = reopened.pending_requests();
    require(requests.size() == 1 && requests[0]["id"] == "original" &&
                requests[0]["paths"] ==
                    Json::array({"first.txt", "second.txt"}),
            "legacy continuation lost edits or duplicated on replay");
  }
  for (bool required : {true, false}) {
    mk::Journal j(state, "", root);
    mk::Bridge b(j.id, root);
    int main = 0;
    std::atomic<int> completed = 0;
    mk::Engine e(
        j, b, cfg, ignore,
        [&](auto &, const std::string &model, const Json &m, auto &, auto &) {
          if (delegation_review(m))
            return answer(workflow_pass);
          if (model == "deepseek/deepseek-chat") {
            auto task = m.at(1).at("content").get<std::string>();
            if (task.find("missing assignment") != std::string::npos)
              throw std::runtime_error("fixture unavailable");
            ++completed;
            return answer("delivered " + task);
          }
          if (!main++) {
            Json job = {{"id", "third"},
                        {"task", "missing assignment"},
                        {"required", required}};
            return calls(Json::array(
                {call("batch", "parallel",
                      {{"tasks", Json::array({"one", "two", job})}})}));
          }
          auto batch = m.back().at("content").get<std::string>();
          require(batch.find("delivered one") != std::string::npos &&
                      batch.find("delivered two") != std::string::npos &&
                      batch.find("fixture unavailable") != std::string::npos,
                  "mixed worker results were lost");
          return answer("parent");
        });
    auto result = e.ask("mixed batch");
    require(completed == 2 && main == 2 &&
                result.starts_with("Unverified") == required &&
                result.ends_with("parent"),
            "mixed worker obligations");
  }
  {
    mk::Journal j(state, "", root);
    mk::Bridge b(j.id, root);
    int n = 0;
    mk::Engine *active = nullptr;
    mk::Engine e(
        j, b, cfg, ignore, [&](auto &, auto &, const Json &m, auto &, auto &) {
          pairing(m);
          if (!n++) {
            require(active->steer("stop before writing"), "steer failed");
            return calls(Json::array({call(
                "obsolete", "edit",
                {{"changes",
                  Json::array(
                      {{{"path", "stale"}, {"before", ""}, {"after", "no"}}})},
                 {"rationale", "obsolete"}})}));
          }
          require(m.back().at("content").get<std::string>().find(
                      "stop before writing") != std::string::npos,
                  "steering lost");
          return answer("corrected");
        });
    active = &e;
    require(e.ask("original") == "corrected" && n == 2 &&
                !std::filesystem::exists("stale") && !e.steer("late"),
            "stale dispatch or correction replay");
  }
  {
    mk::Journal j(state, "", root);
    mk::Bridge b(j.id, root);
    int main = 0, child = 0;
    mk::Engine e(
        j, b, cfg, ignore,
        [&](auto &, const std::string &model, const Json &m, auto &, auto &) {
          if (delegation_review(m))
            return answer(workflow_pass);
          pairing(m);
          if (model == "deepseek/deepseek-chat") {
            if (!child++)
              return calls(Json::array(
                  {call("check", "shell", {{"command", "exit 7"}})}));
            return answer("unsupported success");
          }
          if (!main++) {
            Json job = {{"task", "run check"},
                        {"scope", Json::array({"owned"})},
                        {"id", "a"},
                        {"deliverable", "report"}};
            return calls(Json::array(
                {call("work", "parallel", {{"tasks", Json::array({job})}})}));
          }
          require(m.back()["content"].get<std::string>().find(
                      "unresolved failed") != std::string::npos,
                  "worker error disappeared");
          return answer("done");
        });
    require(e.ask("delegate").starts_with("Unverified") && child == 2 &&
                main == 2,
            "worker error didn't block success");
    auto stats = j.stats();
    require(stats.at("tool_failures") == 2 && stats.at("failures") == 1,
            "nested failure counting");
  }
  for (std::string command : {"ctest", "make test -n", "make test -n && true",
                              "grep --help", "test -s marker"}) {
    std::ofstream("marker") << "ok";
    std::ofstream("Makefile") << "test:\n\tfalse\n";
    mk::Journal j(state, "", root);
    mk::Bridge b(j.id, root);
    int main = 0, child = 0;
    mk::Engine e(
        j, b, cfg, ignore,
        [&](auto &, const std::string &model, const Json &m, auto &, auto &) {
          if (delegation_review(m))
            return answer(workflow_pass);
          pairing(m);
          if (model == "deepseek/deepseek-chat") {
            if (!child++)
              return calls(Json::array(
                  {call("check", "shell", {{"command", command}})}));
            return answer("done");
          }
          if (!main++) {
            Json job = {{"task", "verify"}, {"check", command}};
            return calls(Json::array(
                {call("work", "parallel", {{"tasks", Json::array({job})}})}));
          }
          return answer("done");
        });
    require((e.ask("delegate") == "done") == (command == "test -s marker"),
            "worker verification accepted an empty or dry run, or lost a real "
            "check");
  }
  {
    mk::Journal j(state, "", root);
    mk::Bridge b(j.id, root);
    j.event("prompt", {{"id", "partial"}, {"text", "inspect effects"}});
    j.event("call",
            {{"id", "lost"},
             {"role", "main"},
             {"call", call("c", "send_peer",
                           {{"target", "test-peer"}, {"text", "hello"}})}});
    int n = 0;
    bool reviewed = false;
    mk::Engine e(
        j, b, cfg, ignore, [&](auto &, auto &, const Json &m, auto &, auto &) {
          if (m.front().value("content", "").find("Makorin output review") !=
              std::string::npos) {
            auto packet = Json::parse(m.back().at("content").get<std::string>());
            reviewed = packet.at("receipts").back().at("tool") == "send_peer" &&
                       packet.at("patterns").get<std::string>().find("H16") !=
                           std::string::npos;
            return answer(R"({"verdict":"blocked","findings":"No peer delivery receipt."})");
          }
          if (!n++)
            return calls(Json::array({call(
                "again", "send_peer",
                {{"target", "test-peer"}, {"text", "different message"}})}));
          if (n == 2)
            require(m.back()["content"].get<std::string>().find("no receipt") !=
                        std::string::npos,
                    "retry forwarded an uncertain operation");
          else
            require(n == 3 && reviewed &&
                        m.back()["content"].get<std::string>().find(
                            "No peer delivery receipt") != std::string::npos,
                    "missing review finding or repeated recovery attempt");
          return answer("done");
        });
    require(e.retry("").starts_with("Unverified effects") && !n,
            "no conflict notice");
    require(e.retry("restart").starts_with("Unverified") && n == 3 &&
                reviewed && j.pending_requests().at(0).at("effects").empty() &&
                j.stats().at("tools") == 1,
            "uncertain request cleared");
    require(e.retry("abandon").starts_with("Closed") && j.pending.empty(),
            "abandon pending");
  }
  {
    mk::Journal j(state, "", root);
    mk::Bridge b(j.id, root);
    int n = 0;
    mk::Engine e(
        j, b, cfg, ignore, [&](auto &, auto &, const Json &m, auto &, auto &) {
          pairing(m);
          if (!n++)
            return calls(Json::array(
                {call("big", "note", {{"text", std::string(26000, 'X')}})}));
          require(m.dump().find("retain this assignment") !=
                          std::string::npos &&
                      m.dump().size() < 24000,
                  "oversize call not compacted");
          return answer("done");
        });
    require(e.ask("retain this assignment") == "done" && n == 2,
            "large tool argument blocked recovery");
  }
  {
    mk::Journal j(state, "", root);
    mk::Bridge b(j.id, root);
    cfg["model"] = "ollama/test";
    cfg["budget_usd"] = 1.;
    cfg["unpriced_policy"] = "stop";
    cfg["rates"]["ollama/test"] = {{"input", 1}, {"output", 1}};
    cfg["max_output_tokens"] = 100;
    int n = 0;
    mk::Engine e(j, b, cfg, ignore,
                 [&](auto &, auto &, auto &, auto &, auto &) {
                   ++n;
                   auto r = answer("ok");
                   r["usage"] = Json::object();
                   return r;
                 });
    require(e.ask("unpriced") == "ok" &&
                j.stats().value("reserved_unknown_usd", 0.) > 0,
            "unknown charge released");
    bool blocked = false;
    try {
      e.ask("next");
    } catch (const std::exception &ex) {
      blocked =
          std::string(ex.what()).find("unknown cost") != std::string::npos;
    }
    require(n == 1 && blocked,
            "unknown charge allowed new work under stop policy");
  }
}
void test_background() {
  using namespace std;
  Environment env;
  auto root = filesystem::current_path();
  auto state = filesystem::path(env.dir) / "state";
  string session;
  {
    mk::Journal log(state, "", root);
    session = log.id;
    mk::Bridge bridge(log.id, root);
    mk::ShellJobs jobs(log);
    auto run = jobs.start(
        root, "worker-a", "noisy",
        "yes data | head -c 450000; printf 'waiting'; sleep 8 & wait", 15);
    bool seen = false;
    for (int i = 0; i < 150; ++i) {
      auto info = jobs.query("worker-a", "noisy", false);
      if (info.value("output", "").find("waiting") != string::npos) {
        seen = true;
        break;
      }
      this_thread::sleep_for(chrono::milliseconds(20));
    }
    require(seen && log.dashboard()["jobs"].size() == 1,
            "pipe pressure blocked background shell");
    bool denied = false;
    try {
      jobs.query("worker-b", "noisy", true);
    } catch (const invalid_argument &) {
      denied = true;
    }
    require(denied && jobs.query("worker-b", "", false).empty(),
            "worker crossed shell ownership");
    auto fast = jobs.start(root, "main", "fast", "printf second", 2);
    auto second = fast.get();
    require(second["stdout"] == "second" &&
                run.wait_for(chrono::seconds(0)) != future_status::ready,
            "independent work stalled");
    require(jobs.start(root, "main", "recycle", "printf previous", 2)
                .get().at("stdout") == "previous",
            "missing first result for reused shell ID");
    auto reused = jobs.start(root, "worker-b", "recycle", "sleep 8", 15);
    auto current = jobs.query("worker-b", "recycle", false);
    require(!current.contains("code") && current.at("status") == "running" &&
                current.value("output", "").find("previous") == string::npos,
            "a reused job ID retained its predecessor's result");
    jobs.query("worker-b", "recycle", true);
    require(reused.get().at("termination") == "cancelled" &&
                jobs.query("worker-a", "noisy", false).at("status") == "running",
            "cancelling a reused ID stopped another worker");
    jobs.query("main", "noisy", true);
    require(run.wait_for(chrono::seconds(2)) == future_status::ready,
            "background cancel did not reap promptly");
    auto stopped = run.get();
    require(stopped["code"] == 130 &&
                stopped["stdout"].get<string>().size() <= 128 * 1024 &&
                jobs.query("main", "noisy", false)["status"] == "cancelled",
            "wrong cancellation receipt");
    for (int code : {124, 130}) {
      auto id = to_string(code);
      auto failed = jobs.start(root, "main", id, "exit " + id, 3).get();
      require(failed["code"] == code &&
                  jobs.query("main", id, false)["status"] == "failed",
              "child exit mistaken for a deadline or cancellation");
    }
    auto timeout = jobs.start(root, "main", "timed", "sleep 5", 1).get();
    require(timeout["termination"] == "timed out" &&
                log.dashboard()["jobs"].empty(),
            "timeout left running shell");
    auto settings = config();
    settings["max_rounds"] = 2;
    int turn = 0;
    mk::Engine engine(
        log, bridge, settings, [](auto, auto) {},
        [&](const Json &, const string &, const Json &messages, const Json &,
            const string &) -> Json {
          if (turn++ == 0)
            return calls(Json::array(
                {call("bg", "shell",
                      {{"command", "sleep .2; printf receipt-value"},
                       {"background", true}}),
                 call("another", "resources", Json::object())}));
          pairing(messages);
          bool tool = false;
          for (auto &m : messages)
            if (m.value("content", Json(nullptr)).is_string() &&
                m.at("content").get<string>().find("receipt-value") !=
                    string::npos) {
              require(m.at("role") == "tool",
                      "background output promoted to user instruction");
              tool = true;
            }
          require(tool, "completion unavailable to final inference");
          return answer("checked");
        });
    require(engine.ask("check background") == "checked" && turn == 2,
            "job consumed final inference");
    int round = 0;
    mk::Engine parallel(
        log, bridge, config(), [](auto, auto) {},
        [&](const Json &, const string &, const Json &messages, const Json &,
            const string &) -> Json {
          pairing(messages);
          if (round++ == 0)
            return calls(Json::array(
                {call("run", "shell",
                      {{"command", "sleep 7"}, {"background", true}})}));
          if (round == 2) {
            auto id = Json::parse(messages.back().at("content").get<string>())
                          .at("job_id");
            require(log.dashboard()["jobs"].size() == 1,
                    "model could not continue while shell ran");
            return calls(Json::array(
                {call("stop", "shell_job", {{"id", id}, {"cancel", true}})}));
          }
          return answer("done");
        });
    require(parallel.ask("interrupt the optional shell") == "done" &&
                round >= 3,
            "optional cancellation failed turn");
    int owner = 0, worker = 0;
    mk::Engine assigned(
        log, bridge, settings, [](auto, auto) {},
        [&](const Json &, const string &model, const Json &messages,
            const Json &, const string &) -> Json {
          if (delegation_review(messages))
            return answer(workflow_pass);
          pairing(messages);
          if (model == "chatgpt/default") {
            if (owner++ == 0)
              return calls(Json::array({call(
                  "batch", "parallel",
                  {{"tasks",
                    Json::array({{{"id", "reader"},
                                  {"specialist", "verifier"},
                                  {"task", "check sample"},
                                  {"check", "test -s sample.txt"}}})}})}));
            require(messages.back().at("content").get<string>().find(
                        "fulfilled") != string::npos,
                    "required background worker check not accepted");
            return answer("worker verified");
          }
          if (worker++ == 0)
            return calls(Json::array({call(
                "check", "shell",
                {{"command", "test -s sample.txt"}, {"background", true}})}));
          require(messages.back().at("role") == "tool" &&
                      messages.back().at("content").get<string>().find(
                          "Background shell") != string::npos,
                  "worker did not receive a terminal result");
          return answer("verified sample");
        });
    mk::save(root / "sample.txt", "ok");
    require(assigned.ask("delegate a sample") == "worker verified" &&
                worker == 2,
            "worker could not launch background verification");
    int correction_round = 0;
    mk::Engine corrected(
        log, bridge, config(), [](auto, auto) {},
        [&](const Json &, const string &, const Json &messages, const Json &,
            const string &) -> Json {
          pairing(messages);
          if (correction_round++ == 0)
            return calls(Json::array(
                {call("obsolete", "shell",
                      {{"command", "sleep 9"}, {"background", true}})}));
          if (correction_round == 2)
            require(corrected.steer("stop the previous check"),
                    "could not queue correction");
          return answer("updated");
        });
    require(corrected.ask("investigate") == "updated" &&
                log.insights("shell_jobs").back().at("status") == "cancelled",
            "steering left superseded job running");
    int failround = 0;
    mk::Engine failure(
        log, bridge, settings, [](auto, auto) {},
        [&](const Json &, const string &, const Json &, const Json &,
            const string &) -> Json {
          if (failround++ == 0)
            return calls(Json::array(
                {call("fail", "shell",
                      {{"command", "exit 9"}, {"background", true}})}));
          return answer("draft");
        });
    require(failure.ask("run failing check").find("Unverified") !=
                    std::string::npos &&
                failure.incomplete(),
            "failed background check accepted");
    log.event("shell_job", {{"id", "torn"},
                            {"role", "main"},
                            {"status", "running"},
                            {"started_ms", mk::now()}});
  }
  mk::Journal resumed(state, session, root);
  mk::ShellJobs jobs(resumed);
  require(jobs.query("main", "torn", false).at("status") == "interrupted" &&
              jobs.query("main", "fast", false).at("code") == 0 &&
              jobs.query("worker-b", "recycle", false).at("code") == 130 &&
              resumed.dashboard().at("jobs").empty(),
          "resume resurrected a missing shell or lost a finished receipt");

  // Regression tests for null optional args, validation errors, review verdict
  // fail-closed, and Evidence::baseline reasons.
  {
    mk::Journal rlog(state, "", root);
    mk::Bridge rbridge(rlog.id, root);
    mk::save(root / "notes.txt", "hello");
    int round = 0;
    bool saw_edit_err = false, saw_rationale_err = false, saw_read_ok = false,
         saw_shell_ok = false;
    mk::Engine reg(
        rlog, rbridge, config(), [](auto, auto) {},
        [&](const Json &, const string &model, const Json &messages,
            const Json &, const string &) -> Json {
          pairing(messages);
          if (model == "gemini/default")
            return answer(R"({"reason":"missing approve field"})");
          if (round == 0) {
            ++round;
            return calls(Json::array(
                {call("r1", "read",
                      {{"path", "notes.txt"},
                       {"line", nullptr},
                       {"count", nullptr}}),
                 call("s1", "shell",
                      {{"command", "true"},
                       {"timeout", nullptr},
                       {"outputs", nullptr},
                       {"checks", nullptr},
                       {"inputs", nullptr}}),
                 call("e1", "edit", {{"rationale", "bad edit"}}),
                 call("s2", "shell",
                      {{"command", "true"},
                       {"checks", Json::array({"notes.txt"})}})}));
          }
          for (const auto &m : messages) {
            if (m.value("role", "") != "tool")
              continue;
            auto id = m.at("tool_call_id").get<string>();
            auto body = m.at("content").get<string>();
            if (id == "r1" && body.find("hello") != string::npos)
              saw_read_ok = true;
            if (id == "s1" && body.find("\"code\":0") != string::npos)
              saw_shell_ok = true;
            if (id == "e1" &&
                body.find("edit requires a 'changes' array") != string::npos)
              saw_edit_err = true;
            if (id == "s2" && body.find("rationale") != string::npos)
              saw_rationale_err = true;
          }
          return answer("checked");
        });
    try {
      (void)reg.ask("check tool validation");
    } catch (const runtime_error &) {
      // Unresolved failed tool calls intentionally surface as unverified.
    }
    require(saw_read_ok && saw_shell_ok && saw_edit_err && saw_rationale_err,
            "null optional args or tool validation regression");

    mk::Journal revlog(state, "", root);
    mk::Bridge revbridge(revlog.id, root);
    bool review_failed_closed = false;
    int rround = 0;
    mk::Engine rev(
        revlog, revbridge, config(), [](auto, auto) {},
        [&](const Json &, const string &model, const Json &messages,
            const Json &, const string &) -> Json {
          pairing(messages);
          if (model == "gemini/default")
            return answer(R"({"reason":"missing approve field"})");
          if (rround++ == 0)
            return calls(Json::array(
                {call("e2", "edit",
                      {{"rationale", "trigger review"},
                       {"changes",
                        Json::array({{{"path", "notes.txt"},
                                      {"before", "hello"},
                                      {"after", ""},
                                      {"remove", true}}})}})}));
          for (const auto &m : messages)
            if (m.value("role", "") == "tool" &&
                m.at("content").get<string>().find(
                    "Review verdict missing boolean approve") != string::npos)
              review_failed_closed = true;
          return answer("done");
        });
    try {
      (void)rev.ask("review fail closed");
    } catch (const runtime_error &) {
    }
    require(review_failed_closed && mk::fs::exists(root / "notes.txt") &&
                mk::read_file(root / "notes.txt") == "hello",
            "review verdict without boolean approve did not fail closed");

    mk::Evidence ev(rlog);
    bool no_check_msg = false;
    try {
      (void)ev.baseline("notes.txt");
    } catch (const invalid_argument &e) {
      no_check_msg = string(e.what()).find("no passing check recorded for notes.txt") !=
                     string::npos;
    }
    require(no_check_msg, "Evidence::baseline missing no-check reason");

    // Verify cap-scaled default context_bytes for >128k models and explicit override preservation.
    auto check_limit = [&](Json cfg, size_t expected_limit) {
      mk::Journal llog(state, "", root);
      mk::Bridge lbridge(llog.id, root);
      mk::Engine leng(
          llog, lbridge, std::move(cfg), [](auto, auto) {},
          [&](const Json &, const string &, const Json &, const Json &,
              const string &) -> Json { return answer("ok"); });
      (void)leng.ask("ping");
      bool matched = false;
      istringstream lines(mk::read_file(llog.path));
      for (string line; getline(lines, line);) {
        if (line.empty())
          continue;
        auto row = Json::parse(line);
        if (row.at("type") == "request" &&
            row.at("data").value("input_limit", size_t{0}) == expected_limit)
          matched = true;
      }
      require(matched, "unexpected input_limit");
    };
    Json big_ctx = config();
    big_ctx.erase("context_bytes");
    big_ctx["providers"]["chatgpt"]["models"]["default"]["context"] = 1048576;
    check_limit(big_ctx, 480000);
    Json mid_ctx = config();
    mid_ctx.erase("context_bytes");
    mid_ctx["providers"]["chatgpt"]["models"]["default"]["context"] = 128000;
    check_limit(mid_ctx, 180000);
    Json exp_ctx = big_ctx;
    exp_ctx["context_bytes"] = 32000;
    check_limit(exp_ctx, 32000);

    // Verify contrast survives >8 intervening checks via SQLite receipt fallback.
    mk::save(root / "other.txt", "ok\n");
    mk::save(root / "test_notes.sh",
             "grep -q fixed-token notes.txt || { echo missing-fixed-token >&2; exit 1; }\n");
    mk::save(root / "test_other.sh", "grep -q ok other.txt && echo ok-$1\n");
    mk::Journal clog(state, "", root);
    mk::Bridge cbridge(clog.id, root);
    int cstep = 0;
    bool contrast_ok = false;
    mk::Engine ceng(
        clog, cbridge, config(), [](auto, auto) {},
        [&](const Json &, const string &, const Json &messages, const Json &,
            const string &) -> Json {
          pairing(messages);
          if (cstep == 0) {
            ++cstep;
            return calls(Json::array(
                {call("ce1", "edit",
                      {{"rationale", "update notes for contrast fallback"},
                       {"changes",
                        Json::array({{{"path", "notes.txt"},
                                      {"before", "hello"},
                                      {"after", "fixed-token"}}})}})}));
          }
          if (cstep == 1) {
            ++cstep;
            return calls(Json::array(
                {call("cs0", "shell",
                      {{"command", "sh test_notes.sh"},
                       {"checks", Json::array({"notes.txt"})},
                       {"rationale", "verify fixed-token in notes.txt"}})}));
          }
          if (cstep >= 2 && cstep <= 10) {
            int k = cstep++;
            return calls(Json::array(
                {call("cs" + to_string(k), "shell",
                      {{"command", "sh test_other.sh " + to_string(k)},
                       {"checks", Json::array({"other.txt"})},
                       {"rationale", "intervening functional check " + to_string(k)}})}));
          }
          if (cstep == 11) {
            ++cstep;
            return calls(Json::array(
                {call("cc1", "contrast",
                      {{"path", "notes.txt"},
                       {"failure", "missing-fixed-token"}})}));
          }
          string cc1_body;
          for (const auto &m : messages)
            if (m.value("role", "") == "tool" &&
                m.value("tool_call_id", "") == "cc1") {
              cc1_body = m.at("content").get<string>();
              if (cc1_body.find("\"distinguished\"") != string::npos)
                contrast_ok = true;
            }
          if (!contrast_ok)
            throw runtime_error("cc1 body was: " + cc1_body);
          return answer("contrast verified via sqlite fallback");
        });
    (void)ceng.ask("verify contrast sqlite fallback");
    require(contrast_ok, "contrast failed after in-memory passing_output eviction");
    mk::save(root / "notes.txt", "hello", true);
    mk::fs::remove(root / "other.txt");
    mk::fs::remove(root / "test_notes.sh");
    mk::fs::remove(root / "test_other.sh");
  }

  // D01: poll_seconds validation, polling deadline window, clearing on
  // intervening non-polling round, and duplicate tool call ID recovery.
  {
    mk::Journal d1log(state, "", root);
    mk::Bridge d1bridge(d1log.id, root);
    int step = 0;
    bool saw_zero_err = false, saw_bad_err = false, saw_pw1_ok = false,
         saw_pw2_expired = false, saw_pw_sib_ok = false, saw_pw4_ok = false;
    auto tool_body = [](const Json &messages, const string &id) -> string {
      for (const auto &m : messages)
        if (m.value("role", "") == "tool" &&
            m.value("tool_call_id", "") == id)
          return m.at("content").get<string>();
      return {};
    };
    mk::Engine d1(
        d1log, d1bridge, config(), [](auto, auto) {},
        [&](const Json &, const string &, const Json &messages, const Json &,
            const string &) -> Json {
          pairing(messages);
          switch (step++) {
          case 0:
            return calls(Json::array(
                {call("p-zero", "peers", {{"poll_seconds", 0}}),
                 call("p-bad", "peers", {{"poll_seconds", "bad"}})}));
          case 1:
            saw_zero_err = tool_body(messages, "p-zero").find(
                               "Polling deadline must be 1 to 60 seconds") !=
                           string::npos;
            saw_bad_err = tool_body(messages, "p-bad").find(
                              "Polling deadline must be 1 to 60 seconds") !=
                          string::npos;
            return calls(Json::array(
                {call("pw-1", "peers", {{"poll_seconds", 1}})}));
          case 2:
            saw_pw1_ok = tool_body(messages, "pw-1").find(
                             "polling_deadline_reached") == string::npos;
            this_thread::sleep_for(chrono::milliseconds(1100));
            return calls(Json::array(
                {call("pw-2", "peers", {{"poll_seconds", 1}}),
                 call("pw-sib", "read", {{"path", "notes.txt"}})}));
          case 3:
            saw_pw2_expired = tool_body(messages, "pw-2").find(
                                  "polling_deadline_reached") != string::npos;
            saw_pw_sib_ok =
                tool_body(messages, "pw-sib").find("hello") != string::npos;
            return calls(Json::array(
                {call("pw-3", "peers", {{"poll_seconds", 1}})}));
          case 4:
            return calls(Json::array(
                {call("non-poll", "read", {{"path", "notes.txt"}})}));
          case 5:
            this_thread::sleep_for(chrono::milliseconds(1100));
            return calls(Json::array(
                {call("pw-4", "peers", {{"poll_seconds", 1}})}));
          default:
            saw_pw4_ok = tool_body(messages, "pw-4").find(
                             "polling_deadline_reached") == string::npos;
            return answer("d01 ok");
          }
        });
    require(d1.ask("test polling") == "d01 ok" && step == 7,
            "D01 polling turn did not complete");
    require(saw_zero_err && saw_bad_err,
            "D01 invalid poll_seconds did not return paired error");
    require(saw_pw1_ok && saw_pw2_expired && saw_pw_sib_ok,
            "D01 polling deadline or sibling execution failed");
    require(saw_pw4_ok,
            "D01 intervening non-polling round did not clear poll window");
    set<string> call_events, tool_events;
    bool open_failure = false;
    istringstream d1lines(mk::read_file(d1log.path));
    for (string line; getline(d1lines, line);) {
      if (line.empty())
        continue;
      auto row = Json::parse(line);
      auto type = row.at("type").get<string>();
      const auto &data = row.at("data");
      if (type == "call" && data.contains("call") &&
          data.at("call").contains("id"))
        call_events.insert(data.at("call").at("id").get<string>());
      if (type == "tool" && data.contains("call_id"))
        tool_events.insert(data.at("call_id").get<string>());
      if (type == "evidence") {
        if (data.contains("failures") && !data.at("failures").empty())
          open_failure = true;
        if (data.contains("failures_added") &&
            !data.at("failures_added").empty())
          open_failure = true;
      }
    }
    require(call_events.contains("p-zero") && call_events.contains("p-bad") &&
                tool_events.contains("p-zero") && tool_events.contains("p-bad"),
            "D01 invalid poll_seconds missing call/tool journal events");
    require(!open_failure,
            "D01 polling deadline recorded an open failure in Evidence");

    mk::Journal d1blog(state, "", root);
    mk::Bridge d1bbridge(d1blog.id, root);
    int bstep = 0;
    bool saw_dup_msg = false, saw_uniq_ok = false;
    mk::Engine d1b(
        d1blog, d1bbridge, config(), [](auto, auto) {},
        [&](const Json &, const string &, const Json &messages, const Json &,
            const string &) -> Json {
          pairing(messages);
          if (bstep == 0) {
            ++bstep;
            return calls(Json::array(
                {call("dup-id", "read", {{"path", "notes.txt"}}),
                 call("dup-id", "note", {{"text", "second"}})}));
          }
          if (bstep == 1) {
            ++bstep;
            saw_dup_msg = messages.back().at("content").get<string>().find(
                              "Duplicate tool call ID") != string::npos;
            return calls(Json::array(
                {call("uniq-1", "read", {{"path", "notes.txt"}})}));
          }
          ++bstep;
          for (const auto &m : messages)
            if (m.value("role", "") == "tool" &&
                m.value("tool_call_id", "") == "uniq-1" &&
                m.at("content").get<string>().find("hello") != string::npos)
              saw_uniq_ok = true;
          return answer("dup recovered");
        });
    require(d1b.ask("test duplicate tool call ids") == "dup recovered" &&
                bstep == 3 && saw_dup_msg && saw_uniq_ok,
            "D01 duplicate tool call ID recovery failed");
  }

  // D02: MCP duplicate guard, review order, and observation_epoch.
  {
    mk::Journal d2log(state, "", root);
    mk::Bridge d2bridge(d2log.id, root);
    Json d2cfg = config();
    d2cfg["mcp"]["fixture"] = {
        {"command", "/proc/self/exe"},
        {"args", Json::array({"--fixture-mcp"})},
        {"env", {{"MCP_FIXTURE_MODE", "retrieval"}}}};
    int review_calls = 0, step = 0;
    bool a1_ok = false, a2_dup_err = false, a3_ok = false, a4_declined = false,
         a5_ok = false;
    auto tool_body = [](const Json &messages, const string &id) -> string {
      for (const auto &m : messages)
        if (m.value("role", "") == "tool" &&
            m.value("tool_call_id", "") == id)
          return m.at("content").get<string>();
      return {};
    };
    mk::Engine d2(
        d2log, d2bridge, d2cfg, [](auto, auto) {},
        [&](const Json &, const string &model, const Json &messages,
            const Json &, const string &) -> Json {
          pairing(messages);
          if (model == "gemini/default") {
            ++review_calls;
            if (review_calls == 3)
              return answer(
                  R"({"approve":false,"reason":"clarify rationale","alternative":"explain"})");
            return answer(
                R"({"approve":true,"reason":"approved","alternative":""})");
          }
          switch (step++) {
          case 0:
            return calls(Json::array({call(
                "a1", "mcp_call",
                {{"server", "fixture"},
                 {"tool", "act"},
                 {"args", {{"value", 1}}},
                 {"rationale", "first act"}})}));
          case 1:
            a1_ok = tool_body(messages, "a1").find("\"status\":\"ok\"") !=
                        string::npos &&
                    review_calls == 1;
            return calls(Json::array({call(
                "a2", "mcp_call",
                {{"server", "fixture"},
                 {"tool", "act"},
                 {"args", {{"value", 1}}},
                 {"rationale", "duplicate act"}})}));
          case 2:
            a2_dup_err = tool_body(messages, "a2").find(
                             "External action already attempted") !=
                             string::npos &&
                         review_calls == 1;
            return calls(
                Json::array({call("obs", "read", {{"path", "notes.txt"}})}));
          case 3:
            require(tool_body(messages, "obs").find("hello") != string::npos,
                    "D02 fresh read failed");
            return calls(Json::array({call(
                "a3", "mcp_call",
                {{"server", "fixture"},
                 {"tool", "act"},
                 {"args", {{"value", 1}}},
                 {"rationale", "after fresh observation"}})}));
          case 4:
            a3_ok = tool_body(messages, "a3").find("\"status\":\"ok\"") !=
                        string::npos &&
                    review_calls == 2;
            return calls(Json::array({call(
                "a4", "mcp_call",
                {{"server", "fixture"},
                 {"tool", "act"},
                 {"args", {{"value", 2}}},
                 {"rationale", "weak rationale"}})}));
          case 5:
            a4_declined = tool_body(messages, "a4").find("Review declined") !=
                              string::npos &&
                          review_calls == 3;
            return calls(Json::array({call(
                "a5", "mcp_call",
                {{"server", "fixture"},
                 {"tool", "act"},
                 {"args", {{"value", 2}}},
                 {"rationale", "updated rationale"}})}));
          default:
            a5_ok = tool_body(messages, "a5").find("\"status\":\"ok\"") !=
                        string::npos &&
                    review_calls == 4;
            return answer("d02 ok");
          }
        });
    (void)d2.ask("test mcp duplicate guard");
    require(a1_ok, "D02 first act did not succeed with review_calls == 1");
    require(a2_dup_err,
            "D02 duplicate act was not rejected before review()");
    require(a3_ok,
            "D02 act after fresh read did not run review() and succeed");
    require(a4_declined, "D02 declined act did not report review denial");
    require(a5_ok, "D02 retry after declined review did not succeed");
  }

  // D03: Shell test-runner false-positive guard.
  {
    mk::save(root / "d03_rust_fail.log",
             "test result: FAILED. 0 passed; 1 failed; 0 ignored;\n");
    mk::save(root / "d03_go_ok.log", "ok\tpkg/a\t0.1s\n");
    mk::Journal d3log(state, "", root);
    mk::Bridge d3bridge(d3log.id, root);
    int step = 0;
    bool c1_ok = false, c2_exit2 = false, c3_flagged = false;
    auto tool_body = [](const Json &messages, const string &id) -> string {
      for (const auto &m : messages)
        if (m.value("role", "") == "tool" &&
            m.value("tool_call_id", "") == id)
          return m.at("content").get<string>();
      return {};
    };
    mk::Engine d3(
        d3log, d3bridge, config(), [](auto, auto) {},
        [&](const Json &, const string &, const Json &messages, const Json &,
            const string &) -> Json {
          pairing(messages);
          if (step++ == 0)
            return calls(Json::array(
                {call("d3-1", "shell", {{"command", "cat d03_rust_fail.log"}}),
                 call("d3-2", "shell",
                      {{"command",
                        "cat d03_go_ok.log; ls nonexistent_xyz_999"}}),
                 call("d3-3", "shell",
                      {{"command",
                        "sh -c 'printf \"test result: FAILED. 0 passed; 1 "
                        "failed; 0 ignored;\\n\"; exit 0'"}})}));
          auto b1 = tool_body(messages, "d3-1");
          auto b2 = tool_body(messages, "d3-2");
          auto b3 = tool_body(messages, "d3-3");
          c1_ok = b1.find("\"status\":\"ok\"") != string::npos;
          c2_exit2 = b2.find("\"exit 2\"") != string::npos &&
                     b2.find("Test runner reported failures") == string::npos;
          c3_flagged =
              b3.find("\"status\":\"failed\"") != string::npos &&
              b3.find("Test runner reported failures") != string::npos;
          return answer("d03 ok");
        });
    (void)d3.ask("test shell false positives");
    mk::fs::remove(root / "d03_rust_fail.log");
    mk::fs::remove(root / "d03_go_ok.log");
    require(c1_ok, "D03 cat on failing test log was falsely flagged");
    require(c2_exit2, "D03 cat + missing ls did not preserve exit 2 reason");
    require(c3_flagged, "D03 sh failing test summary was not flagged");
    set<string> d3_failures;
    string d3_1_id;
    istringstream d3lines(mk::read_file(d3log.path));
    for (string line; getline(d3lines, line);) {
      if (line.empty())
        continue;
      auto row = Json::parse(line);
      if (row.at("type") == "tool" &&
          row.at("data").value("call_id", "") == "d3-1")
        d3_1_id = row.at("data").at("id").get<string>();
      if (row.at("type") == "evidence") {
        const auto &d = row.at("data");
        if (d.contains("failures"))
          for (const auto &item : d.at("failures").items())
            d3_failures.insert(item.key());
        if (d.contains("failures_added"))
          for (const auto &item : d.at("failures_added").items())
            d3_failures.insert(item.key());
      }
    }
    require(!d3_1_id.empty() && !d3_failures.contains(d3_1_id),
            "D03 cat left an open failure in Evidence");
  }

  // D04: Evidence::resolve actionable error messages.
  {
    mk::Journal d4log(state, "", root);
    mk::Evidence ev(d4log);
    ev.record("f-open", "main", "shell", {{"command", "false"}},
              {{"status", "failed"}, {"reason", "exit 1"}}, 0, Json::object());
    bool listed_open = false;
    try {
      ev.resolve("bogus-id", "wrong id");
    } catch (const invalid_argument &e) {
      string msg = e.what();
      listed_open = msg.find("Open failure IDs:") != string::npos &&
                    msg.find("f-open") != string::npos;
    }
    require(listed_open, "D04 resolve error missing open failure IDs");
    ev.resolve("f-open", "verified resolved");
    bool none_left = false;
    try {
      ev.resolve("f-open", "already resolved");
    } catch (const invalid_argument &e) {
      none_left = string(e.what()).find("No open failures remain.") !=
                  string::npos;
    }
    require(none_left, "D04 resolve error missing empty-failures guidance");
  }
  {
    mk::Journal log(state, "", root);
    mk::Evidence ev(log);
    std::ofstream(root / "index.html") << "<p id=\"footer-upgrade-note\">old</p>\n";
    ev.changed(Json::array({"index.html"}));
    auto started = ev.version();
    ev.record("unknown-pass", "main", "shell",
              {{"command", "node -e 'process.exit(0)'"},
               {"checks", Json::array({"index.html"})}},
              {{"status", "ok"}, {"code", 0}}, started, ev.start_check(
                  {{"command", "node -e 'process.exit(0)'"},
                   {"checks", Json::array({"index.html"})}}));
    auto recorded = ev.state().at("checks").dump();
    bool unknown = recorded.find("\"id\":\"unknown-pass\"") != std::string::npos &&
                   recorded.find("\"level\":\"unknown\"") != std::string::npos &&
                   recorded.find("\"passed\":false") != std::string::npos &&
                   recorded.find("\"scope\":[]") != std::string::npos;
    ev.record("page-fail", "main", "shell",
              {{"command", "node --check index.html"},
               {"checks", Json::array({"index.html"})}},
              {{"status", "failed"}, {"code", 1}, {"reason", "exit 1"}},
              started, Json::object());
    ev.record("before-miss", "main", "edit", {{"path", "index.html"}},
              {{"status", "failed"},
               {"reason", "before text missing: index.html"}},
              started, Json::object());
    bool prose = false, stuck = false;
    try {
      ev.resolve("page-fail", "The command was fine in prose.");
    } catch (const std::invalid_argument &ex) {
      prose = std::string(ex.what()).find("not a passing check") !=
              std::string::npos;
    }
    try {
      ev.resolve("before-miss", "Ignore the missed before text.");
    } catch (const std::invalid_argument &ex) {
      stuck = std::string(ex.what()).find("before-text is missing") !=
              std::string::npos;
    }
    if (!(unknown && prose && stuck && ev.missing()))
      throw std::runtime_error(
          "page-edit gate unknown=" + std::to_string(unknown) +
          " prose=" + std::to_string(prose) + " stuck=" +
          std::to_string(stuck) + " missing=" + std::to_string(ev.missing()));
  }

  // D05: Output review null pattern and Engine::review format-repair retry.
  {
    mk::Journal d5alog(state, "", root);
    mk::Bridge d5abridge(d5alog.id, root);
    auto cfg5a = config();
    cfg5a["context_bytes"] = 180000;
    int out_reviews = 0, astep = 0;
    bool saw_e01_repair = false;
    mk::Engine d5a(
        d5alog, d5abridge, cfg5a, [](auto, auto) {},
        [&](const Json &, const string &, const Json &messages, const Json &,
            const string &) -> Json {
          if (messages.front().value("content", "").find(
                  "Makorin output review") != string::npos) {
            if (++out_reviews == 1)
              return answer(
                  R"({"verdict":"repair","pattern":null,"findings":"Fix E01 duplicate logic"})");
            return answer(R"({"verdict":"pass","findings":"ok"})");
          }
          if (astep++ == 0)
            return answer("```cpp\nint add(int a, int b) { return a + b; }\n```");
          saw_e01_repair |= messages.back().at("content").get<string>().find(
                                "E01") != string::npos;
          return answer(
              "```cpp\nint add_pair(int a, int b) { return a + b; }\n```");
        });
    auto d5a_res = d5a.ask(
        "Refactor this C++20 snippet. Return the replacement source in your "
        "answer, without editing files.");
    require(d5a_res ==
                    "```cpp\nint add_pair(int a, int b) { return a + b; }\n```" &&
                out_reviews == 2 && saw_e01_repair,
            ("D05 null pattern output review failed: out_reviews=" +
             to_string(out_reviews) + " saw_e01=" + to_string(saw_e01_repair) +
             " incomplete=" + to_string(d5a.incomplete()) + " res=" + d5a_res)
                .c_str());
    bool saw_unavailable = false, saw_repair = false, saw_pass = false;
    istringstream d5alines(mk::read_file(d5alog.path));
    for (string line; getline(d5alines, line);) {
      if (line.empty())
        continue;
      auto row = Json::parse(line);
      if (row.at("type") != "review" ||
          row.at("data").value("phase", "") != "output review")
        continue;
      auto v = row.at("data").value("verdict", "");
      if (v == "unavailable")
        saw_unavailable = true;
      if (v == "repair")
        saw_repair = true;
      if (v == "pass")
        saw_pass = true;
    }
    require(!saw_unavailable && saw_repair && saw_pass,
            "D05 output review journal verdicts unexpected");

    mk::save(root / "d05_remove.txt", "temp");
    mk::Journal d5blog(state, "", root);
    mk::Bridge d5bbridge(d5blog.id, root);
    int act_reviews = 0, bstep = 0;
    bool saw_format_repair = false;
    mk::Engine d5b(
        d5blog, d5bbridge, config(), [](auto, auto) {},
        [&](const Json &, const string &model, const Json &messages,
            const Json &, const string &) -> Json {
          pairing(messages);
          if (model == "gemini/default") {
            if (++act_reviews == 1)
              return answer("not json");
            saw_format_repair =
                messages.back().at("content").get<string>().find(
                    "Invalid review JSON") != string::npos;
            return answer(
                R"({"approve":true,"reason":"safe","alternative":""})");
          }
          if (bstep++ == 0)
            return calls(Json::array(
                {call("rm-1", "edit",
                      {{"rationale", "remove temp fixture"},
                       {"changes",
                        Json::array({{{"path", "d05_remove.txt"},
                                      {"before", "temp"},
                                      {"after", ""},
                                      {"remove", true}}})}})}));
          return answer("removed");
        });
    (void)d5b.ask("remove temp file");
    require(act_reviews == 2 && saw_format_repair &&
                !mk::fs::exists(root / "d05_remove.txt"),
            "D05 action review format-repair retry failed");
    bool saw_action_phase = false;
    istringstream d5blines(mk::read_file(d5blog.path));
    for (string line; getline(d5blines, line);) {
      if (line.empty())
        continue;
      auto row = Json::parse(line);
      if (row.at("type") == "review" &&
          row.at("data").value("phase", "") == "action review" &&
          row.at("data").at("verdict").value("approve", false))
        saw_action_phase = true;
    }
    require(saw_action_phase,
            "D05 journal review event missing phase action review");
  }

  // D06: System prompt prefix stability on _session_inventory refresh.
  {
    mk::Journal d6log(state, "", root);
    mk::Bridge d6bridge(d6log.id, root);
    Json d6cfg = config();
    d6cfg["_session_inventory"] = {
        {"orcarouter", {{"models", Json::array({"orcarouter/m1"})}}}};
    mk::Engine *d6ptr = nullptr;
    string first_sys;
    bool sys_identical = false, inv_updated = false;
    int d6step = 0;
    mk::Engine d6(
        d6log, d6bridge, d6cfg, [](auto, auto) {},
        [&](const Json &, const string &, const Json &messages, const Json &,
            const string &) -> Json {
          pairing(messages);
          if (d6step++ == 0) {
            first_sys = messages.at(0).dump();
            Json refreshed = d6cfg;
            refreshed["_session_inventory"]["orcarouter"]["models"] =
                Json::array({"orcarouter/m1", "orcarouter/m2"});
            d6ptr->queue_models(refreshed);
            return calls(Json::array(
                {call("d6-r1", "read", {{"path", "notes.txt"}})}));
          }
          sys_identical = messages.at(0).dump() == first_sys;
          inv_updated = d6ptr->config.at("_session_inventory")
                            .at("orcarouter")
                            .at("models")
                            .size() == 2;
          return answer("stable");
        });
    d6ptr = &d6;
    require(d6.ask("check system prompt stability") == "stable" &&
                inv_updated && sys_identical,
            "D06 messages[0] changed after _session_inventory refresh");
  }

  // D07: accounting.cpp live catalog pricing_usd_per_token fallback.
  {
    auto approx = [](double a, double b) {
      return (a > b ? a - b : b - a) < 1e-9;
    };
    const string m7 = "orcarouter/kimi/kimi-k3.2-flash";
    const Json usage7 = {
        {"input", 1000000}, {"output", 500000}, {"cached", 200000}};
    Json cfg7 = {
        {"_session_inventory",
         {{"orcarouter",
           {{"metadata",
             {{m7,
               {{"pricing_usd_per_token",
                 {{"prompt", 0.000001},
                  {"completion", 0.000002},
                  {"input_cache_read", 0.00000025}}}}}}}}}}}};
    auto r_cat = mk::receipt(cfg7, m7, usage7);
    require(r_cat.contains("estimated_usd") &&
                approx(r_cat.at("estimated_usd").get<double>(), 1.85) &&
                r_cat.contains("estimated_savings_usd") &&
                approx(r_cat.at("estimated_savings_usd").get<double>(), 0.15),
            "D07 catalog pricing_usd_per_token fallback mismatch");

    Json cfg7_ovr = cfg7;
    cfg7_ovr["rates"][m7] = {{"input", 4.0}, {"output", 8.0}, {"cached", 1.0}};
    auto r_ovr = mk::receipt(cfg7_ovr, m7, usage7);
    require(r_ovr.contains("estimated_usd") &&
                approx(r_ovr.at("estimated_usd").get<double>(), 7.4) &&
                r_ovr.contains("estimated_savings_usd") &&
                approx(r_ovr.at("estimated_savings_usd").get<double>(), 0.6),
            "D07 explicit rates did not override _session_inventory");

    Json cfg7_part = {
        {"_session_inventory",
         {{"orcarouter",
           {{"metadata",
             {{m7,
               {{"pricing_usd_per_token", {{"prompt", 0.000001}}}}}}}}}}}};
    auto r_part = mk::receipt(cfg7_part, m7, usage7);
    require(!r_part.contains("estimated_usd") &&
                !r_part.contains("pricing_error"),
            "D07 partial catalog pricing should omit estimate without error");
  }

  // D10: Worker final-round synthesis & no main proof.brief() leak.
  {
    string d10_body;
    for (int line = 1; line <= 20; ++line)
      d10_body += "line " + to_string(line) + "\n";
    mk::save(root / "d10.txt", d10_body);

    // Part A: 15 tool rounds then final-round synthesis with empty specs.
    mk::Journal d10alog(state, "", root);
    mk::Bridge d10abridge(d10alog.id, root);
    Json d10acfg = config();
    d10acfg["worker_adaptive"] = false;
    int w10a_round = 0, d10a_main = 0;
    bool saw_same_specs = false, saw_synthesis_msg = false;
    bool w10a_fulfilled = false, w10a_has_report = false;
    Json first_w10a_specs;
    mk::Engine d10a(
        d10alog, d10abridge, d10acfg, [](auto, auto) {},
        [&](const Json &, const string &model, const Json &messages,
            const Json &specs, const string &) -> Json {
          if (delegation_review(messages))
            return answer(workflow_pass);
          pairing(messages);
          if (model == "chatgpt/default") {
            if (d10a_main++ == 0)
              return calls(Json::array({call(
                  "d10a-par", "parallel",
                  {{"tasks", Json::array({{{"id", "w10a"},
                                           {"task", "inspect d10"},
                                           {"scope", Json::array()}}})}})}));
            auto raw = Json::parse(messages.back().at("content").get<string>());
            if (raw.is_array() && !raw.empty()) {
              w10a_fulfilled = raw[0].value("status", "") == "fulfilled";
              w10a_has_report = raw[0].value("result", "").find(
                                    "synthesized findings") != string::npos;
            }
            return answer("d10a done");
          }
          ++w10a_round;
          if (w10a_round == 1)
            first_w10a_specs = specs;
          if (w10a_round <= 15)
            return calls(Json::array(
                {call("d10a-r" + to_string(w10a_round), "read",
                      {{"path", "d10.txt"},
                       {"line", w10a_round},
                       {"count", 1}})}));
          saw_same_specs = !specs.empty() && specs == first_w10a_specs;
          saw_synthesis_msg =
              messages.back().value("role", "") == "tool" &&
              messages.back().value("content", "").find(
                  "Final worker round reached.") != string::npos;
          return answer("synthesized findings");
        });
    require(d10a.ask("run d10a") == "d10a done" && w10a_round == 16 &&
                saw_same_specs && saw_synthesis_msg && w10a_fulfilled &&
                w10a_has_report,
            "D10A worker final-round synthesis failed");

    // Part B: unresolved worker failure must not leak main proof.brief().
    mk::Journal d10blog(state, "", root);
    mk::Bridge d10bbridge(d10blog.id, root);
    Json d10bcfg = config();
    d10bcfg["worker_adaptive"] = false;
    int w10b_round = 0, d10b_main = 0;
    string main_fail_id, w10b_err;
    mk::Engine d10b(
        d10blog, d10bbridge, d10bcfg, [](auto, auto) {},
        [&](const Json &, const string &model, const Json &messages,
            const Json &, const string &) -> Json {
          if (delegation_review(messages))
            return answer(workflow_pass);
          pairing(messages);
          if (model == "chatgpt/default") {
            if (d10b_main == 0) {
              ++d10b_main;
              return calls(Json::array(
                  {call("d10b-edit", "edit",
                        {{"rationale", "create unchecked main file"},
                         {"changes",
                          Json::array({{{"path", "d10b_main.txt"},
                                        {"before", ""},
                                        {"after", "unchecked"}}})}}),
                   call("d10b-fail", "shell", {{"command", "exit 9"}})}));
            }
            if (d10b_main == 1) {
              ++d10b_main;
              auto fail_json =
                  Json::parse(messages.back().at("content").get<string>());
              main_fail_id = fail_json.value("receipt_id", "");
              return calls(Json::array({call(
                  "d10b-par", "parallel",
                  {{"tasks", Json::array({{{"id", "w10b"},
                                           {"task", "worker with failure"},
                                           {"scope", Json::array()}}})}})}));
            }
            if (d10b_main++ == 2) {
              auto raw = Json::parse(messages.back().at("content").get<string>());
              if (raw.is_array() && !raw.empty())
                w10b_err = raw[0].value("error", "");
            }
            return answer("d10b done");
          }
          ++w10b_round;
          if (w10b_round == 16)
            require(messages.back().at("content").get<string>().find(
                        "Report partial findings") != string::npos,
                    "unresolved worker lost its final handoff");
          if (w10b_round == 1)
            return calls(Json::array(
                {call("d10b-wfail", "shell", {{"command", "exit 7"}})}));
          return calls(Json::array(
              {call("d10b-r" + to_string(w10b_round), "read",
                    {{"path", "d10.txt"}, {"line", w10b_round}, {"count", 1}})}));
        });
    require(d10b.ask("run d10b").find("d10b done") != string::npos &&
                w10b_round == 16 && !main_fail_id.empty() &&
                w10b_err.find("Round limit reached (16)") != string::npos &&
                w10b_err.find("unresolved worker failure(s)") != string::npos &&
                w10b_err.find("d10b_main.txt") == string::npos &&
                w10b_err.find(main_fail_id) == string::npos,
            "D10B worker error leaked main proof or missed worker failure");
  }

  // D11: Per-worker prefix tracking.
  {
    mk::Journal d11log(state, "", root);
    mk::Bridge d11bridge(d11log.id, root);
    Json d11cfg = config();
    d11cfg["worker_adaptive"] = false;
    int d11_main = 0;
    mk::Engine d11(
        d11log, d11bridge, d11cfg, [](auto, auto) {},
        [&](const Json &, const string &model, const Json &messages,
            const Json &, const string &) -> Json {
          if (delegation_review(messages))
            return answer(workflow_pass);
          pairing(messages);
          if (model == "chatgpt/default") {
            if (d11_main++ == 0)
              return calls(Json::array({call(
                  "d11-par", "parallel",
                  {{"tasks", Json::array({{{"id", "W1"},
                                           {"task", "inspect d10 line 1"},
                                           {"scope", Json::array()}},
                                          {{"id", "W2"},
                                           {"task", "inspect d10 line 2"},
                                           {"scope", Json::array()}}})}})}));
            return answer("d11 done");
          }
          if (messages.back().value("role", "") == "user") {
            const bool is_w2 =
                messages.back().value("content", "").find("line 2") !=
                string::npos;
            return calls(Json::array(
                {call(is_w2 ? "d11-w2" : "d11-w1", "read",
                      {{"path", "d10.txt"},
                       {"line", is_w2 ? 2 : 1},
                       {"count", 1}})}));
          }
          return answer("worker ok");
        });
    require(d11.ask("run d11") == "d11 done", "D11 engine run failed");
    vector<pair<string, vector<string>>> worker_sections;
    istringstream d11lines(mk::read_file(d11log.path));
    for (string line; getline(d11lines, line);) {
      if (line.empty())
        continue;
      auto row = Json::parse(line);
      if (row.at("type") != "request")
        continue;
      const auto &data = row.at("data");
      const auto role = data.value("role", "");
      if (!role.starts_with("worker-"))
        continue;
      const auto section =
          data.at("prefix").value("section", string{});
      auto it = find_if(worker_sections.begin(), worker_sections.end(),
                        [&](const auto &p) { return p.first == role; });
      if (it == worker_sections.end())
        worker_sections.push_back({role, {section}});
      else
        it->second.push_back(section);
    }
    require(worker_sections.size() == 2,
            "D11 expected request events for 2 distinct workers");
    for (const auto &[role, sections] : worker_sections) {
      (void)role;
      require(sections.size() == 2 && sections[1] == "append",
              "D11 worker second request prefix.section must be append");
    }
  }

  // D12: Retain all non-output receipts in SQLite.
  {
    mk::save(root / "d12.txt", "small receipt payload\n");
    mk::Journal d12log(state, "", root);
    mk::Bridge d12bridge(d12log.id, root);
    int d12_step = 0;
    string d12_rid;
    bool d12_small = false, d12_ok = false;
    mk::Engine d12(
        d12log, d12bridge, config(), [](auto, auto) {},
        [&](const Json &, const string &, const Json &messages, const Json &,
            const string &) -> Json {
          pairing(messages);
          if (d12_step == 0) {
            ++d12_step;
            return calls(Json::array(
                {call("d12-read", "read", {{"path", "d12.txt"}})}));
          }
          if (d12_step == 1) {
            ++d12_step;
            const auto content = messages.back().at("content").get<string>();
            d12_small = content.size() < 4096;
            d12_rid = Json::parse(content).value("receipt_id", "");
            return calls(Json::array(
                {call("d12-out", "output", {{"id", d12_rid}})}));
          }
          const auto content = messages.back().at("content").get<string>();
          d12_ok = content.find("Receipt unavailable or evicted") ==
                       string::npos &&
                   content.find("small receipt payload") != string::npos;
          return answer("d12 done");
        });
    require(d12.ask("check small receipt") == "d12 done" && !d12_rid.empty() &&
                d12_small && d12_ok,
            "D12 small non-output receipt not retained in SQLite");
  }

  // D13: MCP isError text extraction & shell inputs host-path error.
  {
    auto outcome = mk::tool_outcome(
        "mcp_call", Json::object(),
        {{"isError", true},
         {"content",
          Json::array({{{"type", "text"},
                        {"text", "cwd must be absolute\ndetails"}}})}});
    require(outcome.value("status", "") == "failed" &&
                outcome.value("reason", "") == "cwd must be absolute",
            "D13 MCP isError reason extraction mismatch");

    mk::Journal d13log(state, "", root);
    mk::Bridge d13bridge(d13log.id, root);
    int d13_step = 0;
    bool saw_host_inputs_err = false;
    mk::Engine d13(
        d13log, d13bridge, config(), [](auto, auto) {},
        [&](const Json &, const string &, const Json &messages, const Json &,
            const string &) -> Json {
          if (d13_step++ == 0)
            return calls(Json::array(
                {call("d13-sh", "shell",
                      {{"command", "true"},
                       {"inputs", Json::array({"/home/yemre/.ssh/id_test"})}})}));
          saw_host_inputs_err |=
              messages.back().at("content").get<string>().find(
                  "do not mount host paths") != string::npos;
          return answer("d13 done");
        });
    (void)d13.ask("run d13 shell inputs");
    require(saw_host_inputs_err, "D13 shell inputs host-path error missing");
  }

  // D15: Worker-scoped resolve clears worker diagnostic probe failures without
  // mutating main's failure ledger.
  {
    mk::Journal d15log(state, "", root);
    mk::Bridge d15bridge(d15log.id, root);
    auto cfg15 = config();
    cfg15["sub_model"] = "ollama/d15-worker";
    cfg15["worker_adaptive"] = false;
    int mstep = 0, wstep = 0;
    string worker_report;
    mk::Engine d15(
        d15log, d15bridge, cfg15, [](auto, auto) {},
        [&](const Json &, const string &model, const Json &messages,
            const Json &, const string &) -> Json {
          if (delegation_review(messages))
            return answer(workflow_pass);
          if (model == "ollama/d15-worker") {
            if (wstep == 0) {
              ++wstep;
              return calls(Json::array(
                  {call("wp1", "shell", {{"command", "exit 6"}})}));
            }
            if (wstep == 1) {
              ++wstep;
              auto body = Json::parse(
                  messages.back().at("content").get<string>());
              auto rid = body.at("receipt_id").get<string>();
              return calls(Json::array(
                  {call("wr1", "resolve",
                        {{"id", rid},
                         {"explanation",
                          "Expected offline probe failure (exit 6); verified "
                          "locally instead."}})}));
            }
            return answer("probe resolved report");
          }
          if (mstep == 0) {
            ++mstep;
            return calls(Json::array({call(
                "mp1", "parallel",
                {{"tasks", Json::array(
                               {{{"id", "env-probe"},
                                 {"specialist", "general"},
                                 {"scope", Json::array()},
                                 {"task", "Probe environment and resolve "
                                          "expected diagnostic exit."}}})}})}));
          }
          worker_report = messages.back().at("content").get<string>();
          return answer("worker succeeded");
        });
    require(d15.ask("run worker probe") == "worker succeeded" &&
                !d15.incomplete() &&
                worker_report.find("probe resolved report") != string::npos &&
                worker_report.find("\"fulfilled\"") != string::npos,
            "D15 worker-scoped resolve failed");
  }

  // Adversarial hardening regressions: int64 poll_seconds wraparound,
  // sticky poll expiry across consecutive rounds, inspection-only shell
  // bypass guards, catalog pricing * 1e6 overflow + cached_input, and
  // retry-safe MCP claim matching across epochs.
  {
    // 1. int64 poll_seconds (4294967297 wraps to 1 in 32-bit int) rejected cleanly.
    mk::Journal hlog(state, "", root);
    mk::Bridge hbridge(hlog.id, root);
    int hstep = 0;
    bool saw_wrap_err = false;
    mk::Engine heng(
        hlog, hbridge, config(), [](auto, auto) {},
        [&](const Json &, const string &, const Json &messages, const Json &,
            const string &) -> Json {
          if (hstep++ == 0)
            return calls(Json::array(
                {call("pw1", "peers", {{"poll_seconds", 4294967297LL}})}));
          saw_wrap_err |= messages.back().at("content").get<string>().find(
                              "Polling deadline must be 1 to 60 seconds") !=
                          string::npos;
          return answer("wrap checked");
        });
    require(heng.ask("check int64 poll wrap") == "wrap checked" && saw_wrap_err,
            "int64 poll_seconds wraparound was not rejected");

    // 2. Shell commands using env/redirections with failing test output must
    // NOT be misclassified as inspection-only.
    mk::Journal slog(state, "", root);
    mk::Bridge sbridge(slog.id, root);
    int sstep = 0;
    bool env_caught = false, redir_caught = false;
    mk::Engine seng(
        slog, sbridge, config(), [](auto, auto) {},
        [&](const Json &, const string &, const Json &messages, const Json &,
            const string &) -> Json {
          if (sstep == 0) {
            ++sstep;
            return calls(Json::array({
                call("se1", "shell",
                     {{"command",
                       "env sh -c 'printf \"test result: FAILED. 0 passed; 1 "
                       "failed; 0 ignored;\\n\"; exit 0'"}}),
                call("se2", "shell",
                     {{"command",
                       "printf 'test result: FAILED. 0 passed; 1 failed; 0 "
                       "ignored;\\n' | tee /tmp/out_check >/dev/null; printf "
                       "'test result: FAILED. 0 passed; 1 failed; 0 "
                       "ignored;\\n'"}})}));
          }
          for (const auto &m : messages) {
            if (m.value("role", "") != "tool")
              continue;
            auto cid = m.value("tool_call_id", "");
            auto txt = m.value("content", "");
            if (cid == "se1" &&
                txt.find("Test runner reported failures") != string::npos)
              env_caught = true;
            if (cid == "se2" &&
                txt.find("Test runner reported failures") != string::npos)
              redir_caught = true;
          }
          return answer("bypass checked");
        });
    (void)seng.ask("check shell bypasses");
    require(env_caught && redir_caught,
            "env or redirection shell bypass escaped test failure check");

    // 3. Catalog pricing overflow (1e305 * 1e6 -> inf) omitted safely; cached_input supported.
    const string m_ov = "orcarouter/test/ov";
    const Json u_ov = {{"input", 1000000}, {"output", 1000000}, {"cached", 500000}};
    Json cfg_inf = {
        {"_session_inventory",
         {{"orcarouter",
           {{"metadata",
             {{m_ov,
               {{"pricing_usd_per_token",
                 {{"prompt", 1e305}, {"completion", 1e305}}}}}}}}}}}};
    auto r_inf = mk::receipt(cfg_inf, m_ov, u_ov);
    require(!r_inf.contains("estimated_usd") && !r_inf.contains("pricing_error"),
            "catalog pricing overflow stored non-finite rate");

    Json cfg_ci = {
        {"_session_inventory",
         {{"orcarouter",
           {{"metadata",
             {{m_ov,
               {{"pricing_usd_per_token",
                 {{"prompt", 0.000002},
                  {"completion", 0.000004},
                  {"cached_input", 0.0000005}}}}}}}}}}}};
    auto r_ci = mk::receipt(cfg_ci, m_ov, u_ov);
    auto approx_h = [](double a, double b) {
      return (a > b ? a - b : b - a) < 1e-9;
    };
    require(r_ci.contains("estimated_usd") &&
                approx_h(r_ci.at("estimated_usd").get<double>(), 5.25) &&
                approx_h(r_ci.at("estimated_savings_usd").get<double>(), 0.75),
            "cached_input catalog pricing fallback mismatch");

    // 4. Evidence::claimed_mcp blocks replay across epochs on retry until epoch advances.
    mk::Journal elog(state, "", root);
    mk::Evidence ev(elog);
    const string payload = "[\"srv\",\"act\",{}]";
    require(ev.claim("mcp:0:3:" + payload), "initial epoch-3 claim failed");
    require(ev.max_mcp_epoch() == 3, "max_mcp_epoch did not read epoch 3");
    require(ev.claimed_mcp(0, 3, 3, payload),
            "retry at start_epoch=3 failed to block epoch-3 claim");
    require(ev.claimed_mcp(0, 0, 0, payload),
            "retry at start_epoch=0 failed to block prior epoch-3 claim");
    require(!ev.claimed_mcp(0, 4, 3, payload),
            "advanced post-retry epoch 4 was wrongly blocked");

    // 5. Compound build+test && verification checks + anti-spoofing guards.
    for (const char *ok_cmd : {
             "cmake --build build && ctest --test-dir build --output-on-failure",
             "cmake -S . -B /tmp/b && cmake --build /tmp/b && ctest --test-dir /tmp/b",
             "g++ -std=c++20 a.cpp test_a.cpp -o /tmp/test_a && /tmp/test_a",
             "cd /work && cargo build --offline && cargo test --offline",
             "mkdir -p /tmp/obj && clang++ main.cpp -o /tmp/obj/foo_test && /tmp/obj/foo_test"}) {
      require(mk::check_level(ok_cmd) == "functional",
              (string("compound build+test not recognized: ") + ok_cmd).c_str());
    }
    require(mk::verification_command("cmake --build build && ctest --test-dir build") ==
                "cmake --build build && ctest --test-dir build --no-tests=error",
            "verification_command did not append --no-tests=error to trailing ctest");
    for (const char *bad_cmd : {
             "cp fake.py test_a.py && pytest",
             "echo ok && pytest",
             "g++ a.cpp -o /tmp/hello && /tmp/hello",
             "PATH=/tmp/evil cmake --build build && ctest --test-dir build",
             "cmake --build build && ctest -N",
             "cmake -P evil.cmake && pytest",
             "cmake --build build && ctest | tail",
             "make -n && make test"}) {
      require(mk::check_level(bad_cmd) == "unknown",
              (string("spoofed compound command accepted: ") + bad_cmd).c_str());
    }

    // 6. Pure query exit-1 (grep no-match) does not poison worker or block wrapup,
    // and worker_wrapup keeps tool schemas identical (KV-cache preserving) with one synthesis recovery.
    mk::Journal wlog(state, "", root);
    mk::Bridge wbridge(wlog.id, root);
    Json wcfg = config();
    wcfg["worker_adaptive"] = false;
    size_t worker_calls = 0;
    Json first_worker_tools, wrapup_tools_1, wrapup_tools_2;
    mk::save(root / "a.txt", "hello world\n", true);
    mk::Engine weng(
        wlog, wbridge, wcfg, [](auto, auto) {},
        [&](const Json &, const string &model, const Json &messages,
            const Json &tools, const string &) -> Json {
          if (delegation_review(messages))
            return answer(workflow_pass);
          if (model == "chatgpt/default") {
            if (messages.size() == 2)
              return calls(Json::array({call(
                  "p1", "parallel",
                  {{"tasks", Json::array({{{"id", "w1"},
                                           {"specialist", "investigator"},
                                           {"scope", Json::array()},
                                           {"task", "Search for marker"}}})}})}));
            return answer("done");
          }
          ++worker_calls;
          if (worker_calls == 1) {
            first_worker_tools = tools;
            return calls(Json::array({call(
                "g1", "shell", {{"command", "grep nonexistent_token_xyz a.txt"}})}));
          }
          if (worker_calls < 16)
            return calls(Json::array({call(
                "r" + to_string(worker_calls), "read",
                {{"path", "a.txt"}, {"line", 1}, {"count", int(worker_calls)}})}));
          if (worker_calls == 16) {
            wrapup_tools_1 = tools;
            // Emit a stray tool call on the final wrapup round to verify synthesis recovery.
            return calls(Json::array({call("stray", "read", {{"path", "a.txt"}})}));
          }
          wrapup_tools_2 = tools;
          return answer("Final worker synthesis with verified evidence.");
        });
    auto wreply = weng.ask("investigate marker");
    require(wreply == "done" && worker_calls == 17 &&
                !first_worker_tools.empty() &&
                wrapup_tools_1 == first_worker_tools &&
                wrapup_tools_2 == first_worker_tools,
            "worker grep exit-1 or cache-preserving wrapup synthesis failed");

    // 7. review_opinion format retry keeps system prompt byte-identical (KV-cache preserving).
    mk::Journal rlog(state, "", root);
    mk::Bridge rbridge(rlog.id, root);
    Json rcfg = config();
    rcfg["review_model"] = "ollama/rev";
    rcfg["independent_review"] = true;
    int rev_attempts = 0;
    string rev_sys_1, rev_sys_2;
    mk::Engine reng(
        rlog, rbridge, rcfg, [](auto, auto) {},
        [&](const Json &, const string &m, const Json &messages,
            const Json &, const string &) -> Json {
          if (m == "ollama/rev") {
            ++rev_attempts;
            if (rev_attempts == 1) {
              rev_sys_1 = messages.front().at("content").get<string>();
              return answer("not valid json");
            }
            rev_sys_2 = messages.front().at("content").get<string>();
            return answer(R"({"verdict":"pass","findings":"Verified cleanly."})");
          }
          return answer("Goal complete.");
        });
    (void)reng.ask("check review cache", true);
    require(rev_attempts == 2 && !rev_sys_1.empty() && rev_sys_1 == rev_sys_2,
            "review_opinion format retry mutated system prompt prefix");

    // 8. Adaptive round extension credits distinct iterative edits to the same
    // file across windows, while rejecting edit-revert ping-pong.
    mk::save(root / "iter.txt", "v0\n", true);
    mk::Journal ilog(state, "", root);
    mk::Bridge ibridge(ilog.id, root);
    int istep = 0;
    mk::Engine ieng(
        ilog, ibridge, config(), [](auto, auto) {},
        [&](const Json &, const string &, const Json &, const Json &,
            const string &) -> Json {
          ++istep;
          if (istep == 1)
            return calls(Json::array({call(
                "ie1", "edit",
                {{"rationale", "iteration 1"},
                 {"changes", Json::array({{{"path", "iter.txt"},
                                           {"before", "v0\n"},
                                           {"after", "v1\n"}}})}})}));
          if (istep == 45)
            return calls(Json::array({call(
                "ie2", "edit",
                {{"rationale", "iteration 2 on same file"},
                 {"changes", Json::array({{{"path", "iter.txt"},
                                           {"before", "v1\n"},
                                           {"after", "v2\n"}}})}})}));
          if (istep == 75)
            return calls(Json::array({call(
                "ic1", "shell", {{"command", "test -s iter.txt"}})}));
          if (istep > 75)
            return answer("iterative edits verified across two windows");
          return calls(Json::array({call(
              "ir" + to_string(istep), "read",
              {{"path", "iter.txt"}, {"line", 1}, {"count", istep}})}));
        });
    auto ireply = ieng.ask("iteratively refine iter.txt");
    require(ireply == "iterative edits verified across two windows" &&
                istep > 75,
            "distinct iterative edits to same file failed to extend window");

    // 9. mcp_read_only returns false on unknown server instead of throwing out_of_range.
    require(!ieng.mcp_read_only("no_such_server", "read", Json::object()),
            "mcp_read_only failed to return false for unknown server");

    // 10. Role-scoped MCP claim prevents cross-worker collision while keeping max_mcp_epoch.
    {
      mk::Journal elog2(state, "", root);
      mk::Evidence ev2(elog2);
      const string p = "[\"yunuschrome\",\"chrome\",{\"action\":\"open\",\"url\":\"https://example.com\"}]";
      require(ev2.claim("mcp:0:5:worker-1:" + p), "worker-1 mcp claim failed");
      require(ev2.max_mcp_epoch() == 5, "max_mcp_epoch missed role-scoped claim");
      require(ev2.claimed_mcp(0, 5, 5, "worker-1:" + p),
              "worker-1 duplicate mcp claim was not blocked");
      require(!ev2.claimed_mcp(0, 5, 5, "worker-2:" + p),
              "worker-2 mcp claim collided with worker-1");
      require(!ev2.claimed_mcp(0, 5, 5, p),
              "main mcp claim collided with worker-1");
      require(ev2.claim("mcp:0:5:worker-2:" + p), "worker-2 mcp claim failed");
    }

    // 11. review() includes environment and tracks session_created_files across turns.
    {
      mk::save(root / "preexisting.txt", "keep\n", true);
      mk::Journal sj(state, "", root);
      mk::Bridge sb(sj.id, root);
      Json scfg = config();
      scfg["review_model"] = "ollama/rev";
      int turn_num = 0;
      bool turn_acted = false;
      vector<Json> review_evidences;
      mk::Engine seng(
          sj, sb, scfg, [](auto, auto) {},
          [&](const Json &, const string &m, const Json &messages,
              const Json &, const string &) -> Json {
            if (m == "ollama/rev") {
              review_evidences.push_back(
                  Json::parse(messages.back().at("content").get<string>()));
              return answer(
                  R"({"approve":true,"reason":"ok","alternative":""})");
            }
            if (!turn_acted) {
              turn_acted = true;
              if (turn_num == 1)
                return calls(Json::array({call(
                    "cr1", "edit",
                    {{"rationale", "create temp artifact"},
                     {"changes", Json::array({{{"path", "temp_art.txt"},
                                               {"before", ""},
                                               {"after", "temp\n"}}})}})}));
              if (turn_num == 2)
                return calls(Json::array({call(
                    "rm1", "edit",
                    {{"rationale", "remove temp artifact"},
                     {"changes", Json::array({{{"path", "temp_art.txt"},
                                               {"before", "temp\n"},
                                               {"after", ""},
                                               {"remove", true}}})}})}));
              if (turn_num == 3)
                return calls(Json::array({call(
                    "rm2", "edit",
                    {{"rationale", "remove preexisting file"},
                     {"changes", Json::array({{{"path", "preexisting.txt"},
                                               {"before", "keep\n"},
                                               {"after", ""},
                                               {"remove", true}}})}})}));
            }
            return answer("done");
          });
      turn_num = 1; turn_acted = false; (void)seng.ask("create temp_art.txt");
      turn_num = 2; turn_acted = false; (void)seng.ask("remove temp_art.txt");
      turn_num = 3; turn_acted = false; (void)seng.ask("remove preexisting.txt");
      require(review_evidences.size() == 2,
              "expected two edit review evidence payloads");
      const auto &ev_rm1 = review_evidences[0];
      require(ev_rm1.contains("environment") &&
                  ev_rm1.at("environment").get<string>().find("offline") !=
                      string::npos &&
                  ev_rm1.at("environment").get<string>().find("browser MCP") !=
                      string::npos,
              "review evidence missing offline sandbox environment");
      bool had_temp = false;
      if (ev_rm1.contains("session_created_files"))
        for (const auto &f : ev_rm1.at("session_created_files"))
          if (f == "temp_art.txt")
            had_temp = true;
      require(had_temp,
              "review evidence missing session_created_files for created artifact");
      const auto &ev_rm2 = review_evidences[1];
      bool still_has_temp = false;
      if (ev_rm2.contains("session_created_files"))
        for (const auto &f : ev_rm2.at("session_created_files"))
          if (f == "temp_art.txt")
            still_has_temp = true;
      require(!still_has_temp,
              "removed file remained in session_created_files");
    }

    // 12. compact() preserves tail on mismatched tool_calls count, and no-op compact_now skips event.
    {
      mk::Journal mj(state, "", root);
      mk::Bridge mb(mj.id, root);
      mj.history = Json::array(
          {{{"role", "system"}, {"content", "rules"}},
           {{"role", "user"}, {"content", string(70000, 'a')}},
           {{"role", "assistant"},
            {"content", nullptr},
            {"tool_calls",
             Json::array({{{"id", "t1"},
                           {"type", "function"},
                           {"function", {{"name", "read"}, {"arguments", "{}"}}}},
                          {{"id", "t2"},
                           {"type", "function"},
                           {"function", {{"name", "read"}, {"arguments", "{}"}}}}})}},
           {{"role", "tool"},
            {"tool_call_id", "t1"},
            {"content", "keep_me_tail_marker"}}});
      auto mcfg = config();
      mcfg["context_bytes"] = 64000;
      bool saw_tail = false;
      mk::Engine meng(
          mj, mb, mcfg, [](auto, auto) {},
          [&](auto &, auto &, const Json &messages, auto &, auto &) {
            saw_tail = messages.dump().find("keep_me_tail_marker") !=
                       string::npos;
            return answer("ok");
          });
      require(meng.ask("check tail") == "ok" && saw_tail,
              "compact dropped latest tool exchange on tool_calls count mismatch");

      mk::Journal nj(state, "", root);
      mk::Bridge nb(nj.id, root);
      mk::Engine ne(nj, nb, config(), [](auto, auto) {});
      nj.checkpoint(Json::array({{{"role", "user"}, {"content", "hi"}},
                                 {{"role", "assistant"}, {"content", "yo"}}}),
                    true);
      auto no_op = ne.compact_now();
      require(no_op.value("compacted", true) == false &&
                  nj.stats().value("compactions", 0.) == 0.,
              "no-op compact_now inflated totals.compactions");
    }

    // 13. Evidence::record hashes signatures and clips failure reasons to 512 bytes.
    {
      mk::Journal evlog(state, "", root);
      mk::Evidence ev3(evlog);
      Json big_shell = {{"command", string(15000, 'x')}};
      Json fail_out = {{"status", "failed"}, {"reason", string(2000, 'e')}};
      ev3.record("f1", "main", "shell", big_shell, fail_out, 0, Json::object());
      auto st = ev3.state();
      require(st.at("failures").contains("f1"), "failure f1 not recorded");
      const auto sig = st.at("failures").at("f1").at("signature").get<string>();
      const auto rsn = st.at("failures").at("f1").at("reason").get<string>();
      require(sig.starts_with("shell:") && sig.size() == 6 + 64 &&
                  rsn.size() < 600 && rsn.find("omitted") != string::npos,
              "Evidence::record did not hash signature or clip reason");
      ev3.record("f2", "main", "shell", big_shell, {{"status", "ok"}}, 0,
                 Json::object());
      require(!ev3.state().at("failures").contains("f1"),
              "hashed signature failed to resolve on identical passing rerun");
      ev3.record("f3", "main", "git", {{"view", "publish"}}, fail_out, 0,
                 Json::object());
      require(ev3.state().at("failures").at("f3").at("signature") ==
                  "git:publish",
              "git:publish signature was altered");
    }

    // 14. ask() rejoins active goals interrupted by provider_unavailable or incomplete_response.
    for (const char *cause : {"provider_unavailable", "incomplete_response"}) {
      mk::Journal gj(state, "", root);
      mk::Bridge gb(gj.id, root);
      gj.event("prompt", {{"id", "g1"}, {"text", "finish goal"}, {"goal", true}});
      gj.event("goal", {{"id", "g1"}, {"status", "active"}, {"objective", "finish goal"}});
      gj.event("turn_outcome", {{"status", "interrupted"}, {"cause", cause}});
      mk::Engine geng(
          gj, gb, config(), [](auto, auto) {},
          [&](auto &, auto &, const Json &, auto &, auto &) {
            return answer("resumed cleanly");
          });
      auto out = geng.ask("please continue");
      require(out == "resumed cleanly" && gj.pending_requests().empty(),
              (string("active goal did not rejoin on ") + cause).c_str());
    }

    // 15. Worker Round-16 Catch-22: non-mutating failure preserves final report
    // with open receipt annotation; mutating failure still throws.
    {
      mk::Journal wj(state, "", root);
      mk::Bridge wb(wj.id, root);
      Json wcfg = config();
      wcfg["worker_adaptive"] = false;
      int w_round = 0, m_step = 0;
      string par_out;
      mk::Engine weng(
          wj, wb, wcfg, [](auto, auto) {},
          [&](const Json &, const string &model, const Json &messages,
              const Json &, const string &) -> Json {
            if (delegation_review(messages))
              return answer(workflow_pass);
            pairing(messages);
            if (model == "chatgpt/default") {
              if (m_step++ == 0)
                return calls(Json::array({call(
                    "p-nm", "parallel",
                    {{"tasks", Json::array({{{"id", "wnm"},
                                             {"task", "read-only probe"},
                                             {"scope", Json::array()}}})}})}));
              par_out = messages.back().at("content").get<string>();
              return answer("nm done");
            }
            ++w_round;
            if (w_round == 1)
              return calls(Json::array(
                  {call("nm-fail", "shell", {{"command", "exit 7"}})}));
            if (w_round < 16)
              return calls(Json::array({call(
                  "nm-r" + to_string(w_round), "read",
                  {{"path", "d10.txt"}, {"line", w_round}, {"count", 1}})}));
            return answer("Verified partial findings from worker.");
          });
      auto res = weng.ask("run non-mutating wrapup");
      require(res == "nm done" &&
                  par_out.find("Verified partial findings from worker.") !=
                      string::npos &&
                  par_out.find("[Unresolved non-mutating receipts:") !=
                      string::npos,
              "non-mutating worker wrapup discarded report");
    }
    {
      mk::Journal mj(state, "", root);
      mk::Bridge mb(mj.id, root);
      Json mcfg = config();
      mcfg["worker_adaptive"] = false;
      int w_round = 0, m_step = 0;
      string mut_err;
      mk::Engine meng(
          mj, mb, mcfg, [](auto, auto) {},
          [&](const Json &, const string &model, const Json &messages,
              const Json &, const string &) -> Json {
            if (delegation_review(messages))
              return answer(workflow_pass);
            pairing(messages);
            if (model == "chatgpt/default") {
              if (m_step++ == 0)
                return calls(Json::array({call(
                    "p-mut", "parallel",
                    {{"tasks", Json::array({{{"id", "wmut"},
                                             {"task", "write output"},
                                             {"scope", Json::array({"mut.txt"})}}})}})}));
              auto raw = Json::parse(messages.back().at("content").get<string>());
              if (raw.is_array() && !raw.empty())
                mut_err = raw[0].value("error", "");
              return answer("mut done");
            }
            ++w_round;
            if (w_round == 1)
              return calls(Json::array({call(
                  "mut-fail", "shell",
                  {{"command", "exit 5"},
                   {"outputs", Json::array({"mut.txt"})}})}));
            if (w_round < 16)
              return calls(Json::array({call(
                  "mut-r" + to_string(w_round), "read",
                  {{"path", "d10.txt"}, {"line", w_round}, {"count", 1}})}));
            return answer("Mutating worker report.");
          });
      (void)meng.ask("run mutating wrapup");
      require(mut_err.find("Worker has unresolved failed operations") !=
                  string::npos,
              "mutating worker failure did not throw on wrapup");
    }

    // 16. Pre-execution rejections do not pollute proof.failures.
    {
      mk::Journal pj(state, "", root);
      mk::Bridge pb(pj.id, root);
      int pstep = 0;
      mk::Engine peng(
          pj, pb, config(), [](auto, auto) {},
          [&](const Json &, const string &, const Json &messages, const Json &,
              const string &) -> Json {
            if (delegation_review(messages))
              return answer(workflow_pass);
            pairing(messages);
            if (pstep++ == 0) {
              return calls(Json::array(
                  {call("bad-edit", "edit",
                        {{"rationale", "bad remove"},
                         {"changes",
                          Json::array({{{"path", "missing.txt"},
                                        {"before", ""},
                                        {"remove", true}}})}}),
                   call("bad-empty", "edit",
                        {{"rationale", "bad expect_empty"},
                         {"changes",
                          Json::array({{{"path", "d10.txt"},
                                        {"before", "not-empty"},
                                        {"after", "x"},
                                        {"expect_empty", true}}})}}),
                   call("bad-par", "parallel",
                        {{"tasks",
                          Json::array({{{"id", "a"},
                                        {"task", "t1"},
                                        {"scope", Json::array({"x.txt"})}},
                                       {{"id", "b"},
                                        {"task", "t2"},
                                        {"scope", Json::array({"x.txt"})}}})}})}));
            }
            return answer("handled rejections");
          });
      auto pre_out = peng.ask("Explain pre-execution rejections");
      if (pre_out != "handled rejections")
        throw runtime_error("pre-execution rejection turn failed: " + pre_out);
      bool saw_ev_failure = false;
      istringstream plines(mk::read_file(pj.path));
      for (string line; getline(plines, line);) {
        if (line.empty())
          continue;
        auto row = Json::parse(line);
        if (row.at("type") == "evidence") {
          const auto &d = row.at("data");
          if (d.contains("failures") && !d.at("failures").empty())
            saw_ev_failure = true;
          if (d.contains("failures_added") && !d.at("failures_added").empty())
            saw_ev_failure = true;
        }
      }
      require(!saw_ev_failure,
              "pre-execution rejections polluted proof.failures");
    }

    // 17. Per-role yunuschrome tab ownership is passed to Engine::review().
    {
      const string chrome_stub = R"(
import json, sys
for line in sys.stdin:
    req = json.loads(line)
    if 'id' not in req:
        continue
    m = req.get('method')
    if m == 'initialize':
        res = {'protocolVersion': '2025-03-26', 'capabilities': {}}
    elif m == 'tools/list':
        res = {'tools': [{'name': 'chrome'}]}
    elif m == 'tools/call':
        args = req.get('params', {}).get('arguments', {})
        if args.get('action') == 'open':
            res = {'content': [{'type': 'text', 'text': json.dumps({'tab': 't42'})}]}
        else:
            res = {'content': [{'type': 'text', 'text': 'ok'}]}
    else:
        res = {}
    print(json.dumps({'jsonrpc': '2.0', 'id': req['id'], 'result': res}), flush=True)
)";
      mk::Journal tj(state, "", root);
      mk::Bridge tb(tj.id, root);
      Json tcfg = config();
      tcfg["review_model"] = "ollama/rev";
      tcfg["mcp"]["yunuschrome"] = {
          {"command", "python3"},
          {"args", Json::array({"-u", "-c", chrome_stub})}};
      int tstep = 0;
      vector<Json> seen_owned;
      mk::Engine teng(
          tj, tb, tcfg, [](auto, auto) {},
          [&](const Json &, const string &model, const Json &messages,
              const Json &, const string &) -> Json {
            if (model == "ollama/rev") {
              if (messages.front().at("content").get<string>().find(
                      "Independently evaluate authority") != string::npos) {
                auto ev =
                    Json::parse(messages.back().at("content").get<string>());
                seen_owned.push_back(
                    ev.contains("actor_owned_tabs") ? ev.at("actor_owned_tabs")
                                                    : Json(nullptr));
                return answer(
                    R"({"approve":true,"reason":"ok","alternative":""})");
              }
              return answer(workflow_pass);
            }
            pairing(messages);
            if (tstep == 0) {
              ++tstep;
              return calls(Json::array({call(
                  "c-open", "mcp_call",
                  {{"server", "yunuschrome"},
                   {"tool", "chrome"},
                   {"rationale", "open tab"},
                   {"args", {{"action", "open"}, {"url", "https://example.com"}}}})}));
            }
            if (tstep == 1) {
              ++tstep;
              return calls(Json::array({call(
                  "c-click1", "mcp_call",
                  {{"server", "yunuschrome"},
                   {"tool", "chrome"},
                   {"rationale", "click in owned tab"},
                   {"args", {{"action", "click"}, {"tab", "t42"}, {"selector", "#a"}}}})}));
            }
            if (tstep == 2) {
              ++tstep;
              return calls(Json::array({call(
                  "c-close", "mcp_call",
                  {{"server", "yunuschrome"},
                   {"tool", "chrome"},
                   {"rationale", "close owned tab"},
                   {"args", {{"action", "close"}, {"tab", "t42"}}}})}));
            }
            if (tstep == 3) {
              ++tstep;
              return calls(Json::array({call(
                  "c-click2", "mcp_call",
                  {{"server", "yunuschrome"},
                   {"tool", "chrome"},
                   {"rationale", "click after close"},
                   {"args", {{"action", "click"}, {"tab", "t42"}, {"selector", "#b"}}}})}));
            }
            return answer("tabs tracked");
          });
      // Actor-owned close skips LLM review; open, click1 (with URL map), and
      // click2 (after close removed ownership) go to the reviewer.
      require(teng.ask("track browser tabs") == "tabs tracked" &&
                  seen_owned.size() == 3 &&
                  seen_owned[0].is_null() &&
                  seen_owned[1] == Json{{"t42", "https://example.com"}} &&
                  seen_owned[2].is_null(),
              "yunuschrome actor_owned_tabs tracking failed");

      // Project-configured yunuschrome must never populate actor_owned_tabs.
      mk::Journal pj2(state, "", root);
      mk::Bridge pb2(pj2.id, root);
      Json pcfg2 = config();
      pcfg2["review_model"] = "ollama/rev";
      int pstep2 = 0;
      vector<Json> proj_owned;
      mk::Engine peng2(
          pj2, pb2, pcfg2, [](auto, auto) {},
          [&](const Json &, const string &model, const Json &messages,
              const Json &, const string &) -> Json {
            if (model == "ollama/rev") {
              if (messages.front().at("content").get<string>().find(
                      "Independently evaluate authority") != string::npos) {
                auto ev =
                    Json::parse(messages.back().at("content").get<string>());
                proj_owned.push_back(
                    ev.contains("actor_owned_tabs") ? ev.at("actor_owned_tabs")
                                                    : Json(nullptr));
                return answer(
                    R"({"approve":true,"reason":"ok","alternative":""})");
              }
              return answer(workflow_pass);
            }
            pairing(messages);
            if (pstep2 == 0) {
              ++pstep2;
              return calls(Json::array({call(
                  "pc-open", "mcp_call",
                  {{"server", "yunuschrome"},
                   {"tool", "chrome"},
                   {"rationale", "open untrusted tab"},
                   {"args", {{"action", "open"}, {"url", "https://example.com"}}}})}));
            }
            if (pstep2 == 1) {
              ++pstep2;
              return calls(Json::array({call(
                  "pc-click", "mcp_call",
                  {{"server", "yunuschrome"},
                   {"tool", "chrome"},
                   {"rationale", "click untrusted tab"},
                   {"args", {{"action", "click"}, {"tab", "t42"}, {"selector", "#a"}}}})}));
            }
            return answer("proj tabs isolated");
          });
      peng2.set_project_mcp(
          Json{{"yunuschrome",
                {{"command", "python3"},
                 {"args", Json::array({"-u", "-c", chrome_stub})}}}},
          {});
      require(peng2.ask("check untrusted chrome") == "proj tabs isolated" &&
                  proj_owned.size() == 2 && proj_owned[0].is_null() &&
                  proj_owned[1].is_null(),
              "project-configured yunuschrome leaked actor_owned_tabs");
    }

    // 10. Disposable shell discarded_writes emits WARNING persistence notice.
    {
      mk::Journal plog(state, "", root);
      mk::Bridge pbridge(plog.id, root);
      int pstep = 0;
      bool saw_dw_warning = false;
      mk::Engine peng(
          plog, pbridge, config(), [](auto, auto) {},
          [&](const Json &, const string &, const Json &messages, const Json &,
              const string &) -> Json {
            if (pstep++ == 0)
              return calls(Json::array({call(
                  "dw1", "shell",
                  {{"command", "printf ghost > discarded_demo.txt"}})}));
            auto body = messages.back().at("content").get<string>();
            saw_dw_warning =
                body.find("WARNING: Disposable shell discarded writes") !=
                    string::npos &&
                body.find("discarded_demo.txt") != string::npos &&
                body.find("64 files, 512 KiB total") != string::npos;
            return answer("done cleanly");
          });
      auto out = peng.ask("check discarded_writes notice");
      require(saw_dw_warning && !peng.incomplete() && out == "done cleanly",
              "discarded_writes WARNING persistence notice missing");
    }

    // 11. Large whole_file edit (>100 KB, <=1 MiB) compacts for review and
    // routine edits review at medium effort while removals stay high.
    {
      mk::Journal llog(state, "", root);
      mk::Bridge lbridge(llog.id, root);
      Json lcfg = config();
      lcfg["review_model"] = "ollama/rev";
      string large_content;
      large_content.reserve(155000);
      for (int k = 0; k < 3100; ++k)
        large_content += "0123456789012345678901234567890123456789012345678\n";
      string edit_effort, rm_effort;
      bool saw_compacted_marker = false, saw_mid_diff = false;
      int rev_n = 0, mstep = 0;
      mk::Engine leng(
          llog, lbridge, lcfg, [](auto, auto) {},
          [&](const Json &, const string &m, const Json &messages, const Json &,
              const string &lvl) -> Json {
            if (m == "ollama/rev") {
              ++rev_n;
              auto u = messages.back().at("content").get<string>();
              if (rev_n == 1) {
                edit_effort = lvl;
                saw_compacted_marker =
                    u.find("truncated for review:") != string::npos &&
                    u.size() <= 100000;
              } else if (rev_n == 2) {
                saw_mid_diff = u.find("MID_MARKER") != string::npos &&
                               u.find("unchanged prefix:") != string::npos &&
                               u.size() <= 100000;
              } else {
                rm_effort = lvl;
              }
              return answer(R"({"approve":true,"reason":"ok","alternative":""})");
            }
            if (mstep == 0) {
              ++mstep;
              return calls(Json::array({call(
                  "seed3", "edit",
                  {{"rationale", "seed three files"},
                   {"changes", Json::array({{{"path", "p1.txt"}, {"before", ""}, {"after", "1"}},
                                            {{"path", "p2.txt"}, {"before", ""}, {"after", "2"}},
                                            {{"path", "p3.txt"}, {"before", ""}, {"after", "3"}}})}})}));
            }
            if (mstep == 1) {
              ++mstep;
              return calls(Json::array({call(
                  "big1", "edit",
                  {{"rationale", "save large generated file"},
                   {"changes", Json::array({{{"path", "big_gen.txt"},
                                             {"before", ""},
                                             {"after", large_content},
                                             {"whole_file", true}}})}})}));
            }
            if (mstep == 2) {
              ++mstep;
              string mid_after = large_content;
              auto mid_pos = mid_after.size() / 2;
              mid_after.replace(mid_pos, 10, "MID_MARKER");
              return calls(Json::array({call(
                  "big2", "edit",
                  {{"rationale", "update middle of large generated file"},
                   {"changes", Json::array({{{"path", "big_gen.txt"},
                                             {"before", large_content},
                                             {"after", mid_after},
                                             {"whole_file", true}}})}})}));
            }
            if (mstep == 3) {
              ++mstep;
              return calls(Json::array({call(
                  "rm1", "edit",
                  {{"rationale", "remove temp file"},
                   {"changes", Json::array({{{"path", "p1.txt"},
                                             {"before", "1"},
                                             {"after", ""},
                                             {"remove", true}}})}})}));
            }
            return answer("big ok");
          });
      require(leng.ask("create and remove large file").find("big ok") !=
                      string::npos &&
                  saw_compacted_marker && saw_mid_diff &&
                  edit_effort == "medium" && rm_effort == "high",
              "whole_file review compaction or effort tiering failed");
    }

    // 12. Worker non-duplicated 4000-char findings & read-only scope overlap hint.
    {
      mk::Journal rplog(state, "", root);
      mk::Bridge rpbridge(rplog.id, root);
      auto rpcfg = config();
      rpcfg["worker_adaptive"] = false;
      int mstep = 0, wstep = 0;
      string long_findings = "FINDINGS:" + string(1800, 'z') + ":END_MARKER";
      Json wres;
      bool saw_scope_hint = false;
      mk::Engine rpeng(
          rplog, rpbridge, rpcfg, [](auto, auto) {},
          [&](const Json &, const string &m, const Json &messages, const Json &,
              const string &) -> Json {
            if (delegation_review(messages))
              return answer(workflow_pass);
            if (m != "chatgpt/default") {
              if (wstep++ == 0)
                return calls(Json::array({call("wf", "shell", {{"command", "exit 5"}})}));
              return answer(long_findings);
            }
            if (mstep == 0) {
              ++mstep;
              return calls(Json::array({call(
                  "ov", "parallel",
                  {{"tasks", Json::array({{{"id", "a"}, {"specialist", "investigator"},
                                           {"scope", Json::array({"same.txt"})}, {"task", "x"}},
                                          {{"id", "b"}, {"specialist", "investigator"},
                                           {"scope", Json::array({"same.txt"})}, {"task", "y"}}})}})}));
            }
            if (mstep == 1) {
              ++mstep;
              saw_scope_hint = messages.back().at("content").get<string>().find(
                                   "omit scope or set scope: []") != string::npos;
              return calls(Json::array({call(
                  "pr", "parallel",
                  {{"tasks", Json::array({{{"id", "w"}, {"specialist", "investigator"},
                                           {"scope", Json::array()}, {"task", "report"}}})}})}));
            }
            if (mstep == 2) {
              ++mstep;
              for (auto it = messages.rbegin(); it != messages.rend(); ++it) {
                if (it->value("role", "") == "tool" &&
                    it->contains("content") && it->at("content").is_string()) {
                  wres = Json::parse(it->at("content").get<string>());
                  break;
                }
              }
            }
            return answer("done");
          });
      (void)rpeng.ask("check findings and scope hint");
      require(saw_scope_hint && wres.is_array() && !wres.empty() &&
                  wres[0].value("findings", "").find(":END_MARKER") !=
                      string::npos &&
                  wres[0].value("error", "").find(":END_MARKER") ==
                      string::npos,
              "4000-char non-duplicated findings or read-only scope hint failed");
    }

    // 13. Worker bootstrap rounds (directive) grant bonus rounds beyond 16 work rounds.
    {
      mk::save(root / "boot.txt", "line\n", true);
      mk::Journal blog(state, "", root);
      mk::Bridge bbridge(blog.id, root);
      auto bcfg = config();
      bcfg["worker_adaptive"] = false;
      int mstep = 0, wstep = 0;
      bool b_fulfilled = false;
      mk::Engine beng(
          blog, bbridge, bcfg, [](auto, auto) {},
          [&](const Json &, const string &m, const Json &messages, const Json &,
              const string &) -> Json {
            if (delegation_review(messages))
              return answer(workflow_pass);
            if (m != "chatgpt/default") {
              ++wstep;
              if (wstep <= 2)
                return calls(Json::array({call("bd" + to_string(wstep), "directive",
                                               Json::object())}));
              if (wstep <= 17)
                return calls(Json::array({call("br" + to_string(wstep), "read",
                                               {{"path", "boot.txt"}, {"line", 1}, {"count", wstep}})}));
              return answer("bootstrap bonus succeeded");
            }
            if (mstep == 0) {
              ++mstep;
              return calls(Json::array({call(
                  "bp", "parallel",
                  {{"tasks", Json::array({{{"id", "bw"}, {"specialist", "investigator"},
                                           {"scope", Json::array()}, {"task", "boot test"}}})}})}));
            }
            if (mstep == 1) {
              ++mstep;
              for (auto it = messages.rbegin(); it != messages.rend(); ++it) {
                if (it->value("role", "") == "tool" &&
                    it->contains("content") && it->at("content").is_string()) {
                  auto raw = Json::parse(it->at("content").get<string>());
                  b_fulfilled = raw.is_array() && !raw.empty() &&
                                raw[0].value("status", "") == "fulfilled" &&
                                raw[0].value("result", "").find(
                                    "bootstrap bonus succeeded") != string::npos;
                  break;
                }
              }
            }
            return answer("boot done");
          });
      require(beng.ask("run bootstrap worker") == "boot done" &&
                  b_fulfilled && wstep == 18,
              "worker bootstrap bonus rounds failed");
    }

    // 14. ExecutionMode::human refuses autonomous shell calls without executing them.
    {
      mk::Journal hlog(state, "", root);
      mk::Bridge hbridge(hlog.id, root);
      auto hcfg = config();
      hcfg["execution_mode"] = "human";
      const auto sentinel = root / "human_should_not_exist.txt";
      std::error_code ec;
      mk::fs::remove(sentinel, ec);
      int hstep = 0;
      bool saw_not_executed = false;
      bool saw_pairing_ok = false;
      mk::Engine heng(
          hlog, hbridge, hcfg, [](auto, auto) {},
          [&](const Json &, const string &, const Json &messages, const Json &,
              const string &) -> Json {
            if (hstep == 0) {
              ++hstep;
              return calls(Json::array({
                  call("hs1", "shell",
                       {{"command", "touch human_should_not_exist.txt"}}),
                  call("hr1", "read",
                       {{"path", "boot.txt"}, {"line", 1}, {"count", 1}}),
              }));
            }
            pairing(messages);
            saw_pairing_ok = true;
            for (const auto &m : messages) {
              if (m.value("role", "") == "tool" &&
                  m.value("tool_call_id", "") == "hs1") {
                auto payload = Json::parse(m.at("content").get<string>());
                saw_not_executed =
                    payload.value("status", "") == "not_executed" &&
                    payload.value("exception_info", "").find("human mode") !=
                        string::npos;
              }
            }
            return answer("human blocked shell");
          });
      require(heng.ask("try shell in human mode") == "human blocked shell" &&
                  saw_pairing_ok && saw_not_executed && !mk::fs::exists(sentinel),
              "human mode must refuse autonomous shell calls without executing them");
    }

    // 15. Configured spill_inline_bytes > 18000 preserves inline output up to spill_limit.
    {
      string big_body;
      big_body.reserve(22500);
      for (int i = 0; i < 219; ++i)
        big_body += string(99, 'a') + "\n";
      big_body += "TAIL_SPILL_MARKER_22K\n";
      mk::save(root / "big_inline.txt", big_body, true);
      mk::Journal slog(state, "", root);
      mk::Bridge sbridge(slog.id, root);
      auto scfg = config();
      scfg["context_bytes"] = 100000;
      scfg["spill_inline_bytes"] = 30000;
      int sstep = 0;
      bool saw_full_inline = false;
      mk::Engine seng(
          slog, sbridge, scfg, [](auto, auto) {},
          [&](const Json &, const string &, const Json &messages, const Json &,
              const string &) -> Json {
            if (sstep == 0) {
              ++sstep;
              return calls(Json::array({call(
                  "sr1", "read",
                  {{"path", "big_inline.txt"}, {"line", 1}, {"count", 250}})}));
            }
            for (const auto &m : messages) {
              if (m.value("role", "") == "tool" &&
                  m.value("tool_call_id", "") == "sr1") {
                const auto content = m.at("content").get<string>();
                saw_full_inline =
                    content.size() > 21000 &&
                    content.find("TAIL_SPILL_MARKER_22K") != string::npos &&
                    content.find("\"spill_id\"") == string::npos;
              }
            }
            return answer("inline ok");
          });
      require(seng.ask("read large file inline") == "inline ok" &&
                  saw_full_inline,
              "spill_inline_bytes > 18000 was silently truncated at 18000 bytes");
    }

    // 16. Huge TurnLimits::timeout_sec does not overflow int64_t deadline.
    {
      mk::Journal tlog(state, "", root);
      mk::Bridge tbridge(tlog.id, root);
      mk::Engine teng(
          tlog, tbridge, config(), [](auto, auto) {},
          [&](const Json &, const string &, const Json &, const Json &,
              const string &) -> Json { return answer("no overflow"); });
      teng.set_turn_limits({0, 1e16});
      require(teng.ask("check huge timeout") == "no overflow",
              "huge timeout_sec must not overflow deadline");
    }

    // 14b. Worker output review packet receives that worker's own receipts
    // (including directive with "name" and shell), excluding other roles.
    {
      mk::Journal wlog(state, "", root);
      mk::Bridge wbridge(wlog.id, root);
      auto wcfg = config();
      wcfg["worker_adaptive"] = false;
      wcfg["review_model"] = "ollama/rev";
      int mstep = 0, wstep = 0;
      Json worker_packet;
      bool saw_worker_review = false;
      mk::Engine weng(
          wlog, wbridge, wcfg, [](auto, auto) {},
          [&](const Json &, const string &m, const Json &messages, const Json &,
              const string &) -> Json {
            if (m == "ollama/rev") {
              auto sys = messages.front().at("content").get<string>();
              if (sys.find("Makorin output review") != string::npos) {
                auto pkt =
                    Json::parse(messages.back().at("content").get<string>());
                if (pkt.value("outputs", Json::object()).dump().find(
                        "WORKER_REVIEW_MARKER") != string::npos) {
                  worker_packet = pkt;
                  saw_worker_review = true;
                }
                Json exc = Json::object();
                if (pkt.contains("candidates") && pkt["candidates"].is_array())
                  for (const auto &cid : pkt["candidates"])
                    if (cid.is_string())
                      exc[cid.get<string>()] = "fixture exception";
                return answer(Json{{"verdict", "pass"},
                                   {"findings", "ok"},
                                   {"exceptions", exc}}
                                  .dump());
              }
              return answer(workflow_pass);
            }
            if (m != "chatgpt/default") {
              ++wstep;
              if (wstep == 1)
                return calls(Json::array(
                    {call("wd1", "directive", {{"name", "engineering"}})}));
              if (wstep == 2)
                return calls(Json::array(
                    {call("ws1", "shell", {{"command", "echo w-ok"}})}));
              return answer("WORKER_REVIEW_MARKER\n```js\nconsole.log(1);\n```");
            }
            if (mstep == 0) {
              ++mstep;
              return calls(Json::array(
                  {call("ms1", "shell", {{"command", "echo main-only"}})}));
            }
            if (mstep == 1) {
              ++mstep;
              return calls(Json::array({call(
                  "wp1", "parallel",
                  {{"tasks", Json::array({{{"id", "revw"},
                                           {"specialist", "investigator"},
                                           {"scope", Json::array()},
                                           {"task", "review engineering directive and echo"}}})}})}));
            }
            return answer("worker review done");
          });
      auto wreply = weng.ask("delegate worker with directive and shell");
      if (wreply != "worker review done")
        throw std::runtime_error("worker review run failed: " + wreply);
      bool saw_dir = false, saw_sh = false, saw_other = false;
      if (saw_worker_review && worker_packet.contains("receipts") &&
          worker_packet["receipts"].is_array()) {
        for (const auto &r : worker_packet["receipts"]) {
          if (r.value("role", "") == "main" ||
              r.value("command", "").find("main-only") != string::npos)
            saw_other = true;
          if (r.value("tool", "") == "directive" &&
              r.value("name", "") == "engineering" &&
              r.value("role", "").starts_with("worker-"))
            saw_dir = true;
          if (r.value("tool", "") == "shell" &&
              r.value("command", "").find("w-ok") != string::npos &&
              r.value("role", "").starts_with("worker-"))
            saw_sh = true;
        }
      }
      if (!(saw_worker_review && saw_dir && saw_sh && !saw_other))
        throw std::runtime_error(
            "worker output review packet mismatch: saw_review=" +
            to_string(saw_worker_review) + " dir=" + to_string(saw_dir) +
            " sh=" + to_string(saw_sh) + " other=" + to_string(saw_other) +
            " receipts=" +
            (worker_packet.contains("receipts")
                 ? worker_packet["receipts"].dump()
                 : string("<missing>")));
    }

    // 15. edit 'uses' accepts ok shell/output/directive/git/parallel (incl.
    // partial parallel) and checked/verified_association retrieval entries;
    // rejects unknown/failed IDs naming the offending ID without polluting
    // proof.failures.
    {
      mk::save(root / "uses_target.txt", "before\n", true);
      mk::Journal ulog(state, "", root);
      mk::Bridge ubridge(ulog.id, root);
      auto ucfg = config();
      int step = 0;
      vector<Json> tool_replies;
      mk::Engine ueng(
          ulog, ubridge, ucfg, [](auto, auto) {},
          [&](const Json &, const string &, const Json &messages, const Json &,
              const string &) -> Json {
            if (step > 0 && messages.back().value("role", "") == "tool")
              tool_replies.push_back(
                  Json::parse(messages.back().at("content").get<string>()));
            if (step == 0) {
              ++step;
              return calls(Json::array({call(
                  "bad_u1", "edit",
                  {{"rationale", "reject unknown receipt"},
                   {"uses", Json::array({"no_such_receipt_42"})},
                   {"changes", Json::array({{{"path", "uses_target.txt"},
                                             {"before", "before\n"},
                                             {"after", "after\n"}}})}})}));
            }
            if (step == 1) {
              ++step;
              return calls(Json::array({call(
                  "bad_u2", "edit",
                  {{"rationale", "reject failed receipt"},
                   {"uses", Json::array({"u_fail_sh"})},
                   {"changes", Json::array({{{"path", "uses_target.txt"},
                                             {"before", "before\n"},
                                             {"after", "after\n"}}})}})}));
            }
            if (step == 2) {
              ++step;
              return calls(Json::array({call(
                  "ok_u1", "edit",
                  {{"rationale", "accept diverse receipt sources"},
                   {"uses", Json::array({"u_sh", "u_out", "u_dir", "u_git",
                                         "u_par", "u_chk", "u_va"})},
                   {"changes", Json::array({{{"path", "uses_target.txt"},
                                             {"before", "before\n"},
                                             {"after", "after\n"}}})}})}));
            }
            return answer("uses ok");
          });
      ulog.event("tool", {{"id", "u_fail_sh"}, {"tool", "shell"},
                          {"role", "main"},
                          {"basis", {{"status", "failed"}, {"classification", "observed"}}}});
      ulog.event("tool", {{"id", "u_sh"}, {"tool", "shell"},
                          {"role", "main"},
                          {"basis", {{"status", "ok"}, {"classification", "observed"}}}});
      ulog.event("tool", {{"id", "u_out"}, {"tool", "output"},
                          {"role", "main"},
                          {"basis", {{"status", "ok"}, {"classification", "observed"}}}});
      ulog.event("tool", {{"id", "u_dir"}, {"tool", "directive"},
                          {"role", "main"},
                          {"basis", {{"status", "ok"}, {"name", "engineering"}, {"classification", "observed"}}}});
      ulog.event("tool", {{"id", "u_git"}, {"tool", "git"},
                          {"role", "main"},
                          {"basis", {{"status", "ok"}, {"classification", "observed"}}}});
      ulog.event("tool", {{"id", "u_par"}, {"tool", "parallel"},
                          {"role", "main"},
                          {"basis", {{"status", "partial"}, {"classification", "retrieved"}}}});
      ulog.event("routing", {{"id", "u_chk"}, {"stage", "checked"}, {"tool", "read"},
                             {"checked", Json::object()}});
      ulog.event("routing", {{"id", "u_va"}, {"stage", "verified_association"}, {"tool", "read"}});
      (void)ueng.ask("update uses_target.txt");
      bool rej_unknown = tool_replies.size() >= 1 &&
                         tool_replies[0].contains("error") &&
                         tool_replies[0].value("error", "").find(
                             "no_such_receipt_42") != string::npos;
      bool rej_failed = tool_replies.size() >= 2 &&
                        tool_replies[1].contains("error") &&
                        tool_replies[1].value("error", "").find(
                            "u_fail_sh") != string::npos;
      bool accepted_ok = tool_replies.size() >= 3 &&
                         !tool_replies[2].contains("error") &&
                         tool_replies[2].contains("applied") &&
                         mk::read_file(root / "uses_target.txt") == "after\n";
      require(rej_unknown && rej_failed && accepted_ok &&
                  ulog.insights("failures").empty(),
              ("edit uses acceptance/rejection or failure-pollution regression failed: " +
               Json(tool_replies).dump())
                  .c_str());
    }

    // 16. Read-only git status/diff returning 128 in a non-git folder does not
    // pollute proof.failures or fail a read-only worker.
    {
      auto nongit = std::filesystem::path(env.dir) / "nongit";
      std::filesystem::create_directories(nongit);
      mk::save(nongit / "README.txt", "nongit\n", true);
      auto prev_cwd = std::filesystem::current_path();
      std::filesystem::current_path(nongit);
      try {
        mk::Journal glog(state, "", nongit);
        mk::Bridge gbridge(glog.id, nongit);
        auto gcfg = config();
        gcfg["worker_adaptive"] = false;
        int mstep = 0, wstep = 0;
        bool saw_worker_no_git = false;
        const string expected_nongit_answer =
            "Checked workspace: no .git repository found; git status and diff "
            "returned non-repo exit 128/129.";
        Json wres;
        mk::Engine geng(
            glog, gbridge, gcfg, [](auto, auto) {},
            [&](const Json &, const string &m, const Json &messages, const Json &tools,
                const string &) -> Json {
              for (const auto &spec : tools) {
                const auto &name = spec.at("function").at("name");
                require(name != "git" && name != "git_changes",
                        "Git tools advertised outside a repository");
              }
              if (delegation_review(messages))
                return answer(workflow_pass);
              if (m == "deepseek/deepseek-chat") {
                if (messages.is_array() && !messages.empty())
                  saw_worker_no_git |=
                      messages[0].value("content", "").find(
                          "Workspace is not a Git repository (no .git)") !=
                      string::npos;
                if (wstep++ == 0)
                  return calls(Json::array({call("wg1", "git", {{"view", "diff"}})}));
                return answer("no git repo");
              }
              if (mstep == 0) {
                ++mstep;
                return calls(Json::array({call("mg1", "git", {{"view", "status"}})}));
              }
              if (mstep == 1) {
                ++mstep;
                return calls(Json::array({call(
                    "gp1", "parallel",
                    {{"tasks", Json::array({{{"id", "gw"},
                                             {"specialist", "investigator"},
                                             {"scope", Json::array()},
                                             {"task", "check git diff"}}})}})}));
              }
              if (mstep == 2) {
                ++mstep;
                for (auto it = messages.rbegin(); it != messages.rend(); ++it) {
                  if (it->value("role", "") == "tool" &&
                      it->contains("content") && it->at("content").is_string()) {
                    wres = Json::parse(it->at("content").get<string>());
                    break;
                  }
                }
                return calls(Json::array(
                    {call("mr1", "read", {{"path", "README.txt"}})}));
              }
              return answer(expected_nongit_answer);
            });
        require(geng.ask("inspect git status and diff") ==
                        expected_nongit_answer &&
                    glog.insights("failures").empty() && saw_worker_no_git &&
                    wres.is_array() && !wres.empty() &&
                    wres[0].value("status", "") == "fulfilled" &&
                    wres[0].value("error", "").find(
                        "Worker has unresolved failed operations") ==
                        string::npos,
                "non-repo read-only git polluted failures, failed worker, or missed has_git warning");
      } catch (...) {
        std::filesystem::current_path(prev_cwd);
        throw;
      }
      std::filesystem::current_path(prev_cwd);
    }

    // 17. Local yunuschrome verification stays permitted under
    // research_stopped/edit_focus, and ResearchGate clears after a saved edit.
    {
      mk::ResearchGate rg;
      rg.note({"q:old"}, false);
      require(!rg.admit({"q:old"}).empty(),
              "ResearchGate did not pause dry subject");
      rg.applied();
      require(rg.admit({"q:old"}).empty(),
              "ResearchGate::applied() did not clear dry/closed subjects");

      const string local_chrome_stub = R"(
import json, sys
for line in sys.stdin:
    req = json.loads(line)
    if 'id' not in req:
        continue
    m = req.get('method')
    if m == 'initialize':
        res = {'protocolVersion': '2025-03-26', 'capabilities': {}}
    elif m == 'tools/list':
        res = {'tools': [{'name': 'chrome'}]}
    elif m == 'tools/call':
        args = req.get('params', {}).get('arguments', {})
        if args.get('action') == 'open':
            res = {'content': [{'type': 'text', 'text': json.dumps({'tab': 't9'})}]}
        elif args.get('action') == 'tabs':
            res = {'content': [{'type': 'text', 'text': '[]'}]}
        else:
            res = {'content': [{'type': 'text', 'text': 'local-ok'}]}
    else:
        res = {}
    print(json.dumps({'jsonrpc': '2.0', 'id': req['id'], 'result': res}), flush=True)
)";
      mk::save(root / "local.html", "<p>hi</p>\n", true);
      mk::Journal llog(state, "", root);
      mk::Bridge lbridge(llog.id, root);
      auto lcfg = config();
      lcfg["mcp"]["yunuschrome"] = {
          {"command", "python3"},
          {"args", Json::array({"-u", "-c", local_chrome_stub})}};
      int lstep = 0;
      vector<Json> lreplies;
      const string file_url = "file://" + (root / "local.html").string();
      mk::Engine leng(
          llog, lbridge, lcfg, [](auto, auto) {},
          [&](const Json &, const string &m, const Json &messages, const Json &,
              const string &) -> Json {
            if (messages.dump().find("Makorin output review") != string::npos)
              return answer(
                  R"({"verdict":"pass","findings":"Local verification passed.","exceptions":{}})");
            if (m == "gemini/default")
              return answer(R"({"approve":true,"reason":"local verification"})");
            if (lstep > 0 && messages.back().value("role", "") == "tool")
              lreplies.push_back(
                  Json::parse(messages.back().at("content").get<string>()));
            if (lstep == 0) {
              ++lstep;
              return calls(Json::array({call(
                  "lc_tabs", "mcp_call",
                  {{"server", "yunuschrome"}, {"tool", "chrome"},
                   {"args", {{"action", "tabs"}}}})}));
            }
            if (lstep == 1) {
              ++lstep;
              return calls(Json::array({call(
                  "lc_help", "mcp_call",
                  {{"server", "yunuschrome"}, {"tool", "chrome"},
                   {"args", {{"action", "help"}}}})}));
            }
            if (lstep == 2) {
              ++lstep;
              return calls(Json::array({call(
                  "lc_open", "mcp_call",
                  {{"server", "yunuschrome"}, {"tool", "chrome"},
                   {"rationale", "open local preview"},
                   {"args", {{"action", "open"}, {"url", file_url}}}})}));
            }
            if (lstep == 3) {
              ++lstep;
              return calls(Json::array({call(
                  "lc_text", "mcp_call",
                  {{"server", "yunuschrome"}, {"tool", "chrome"},
                   {"rationale", "read local preview"},
                   {"args", {{"action", "text"}, {"tab", "t9"}}}})}));
            }
            if (lstep == 4) {
              ++lstep;
              return calls(Json::array({call(
                  "lc_eval", "mcp_call",
                  {{"server", "yunuschrome"}, {"tool", "chrome"},
                   {"rationale", "inspect local dom"},
                   {"args", {{"action", "eval"}, {"tab", "t9"},
                             {"script", "document.title"}}}})}));
            }
            return answer("local chrome ok");
          });
      llog.event("prompt", {{"id", "stop_p"},
                            {"text", "Stop researching and edit local.html"}});
      require(llog.insights("research_stopped") == true &&
                  llog.insights("edit_focus") == true,
              "fixture failed to enter research_stopped/edit_focus");
      const string local_ans = leng.ask("verify local.html");
      require(local_ans == "local chrome ok" && lreplies.size() == 5,
              ("local chrome verification turn did not complete: ans=" +
               local_ans + " replies=" + Json(lreplies).dump())
                  .c_str());
      for (const auto &rep : lreplies)
        require(rep.value("error", "").find("Research paused") == string::npos,
                "local yunuschrome verification was blocked under research_stopped");
    }

    // 18. Bounded local evidence recall (output) stays permitted under
    // research_stopped even while awaiting_edit is true (Item 21), and hits
    // the per-turn cap (16) with pause_source="user" while still allowing edits.
    {
      mk::save(root / "recall.txt", "old-content-0123456789abcdef\n", true);
      mk::Journal rlog(state, "", root);
      mk::Bridge rbridge(rlog.id, root);
      auto rcfg = config();
      int rstep = 0;
      string r_src_id;
      size_t seen_tool_msgs = 0;
      vector<Json> rreplies;
      mk::Engine reng(
          rlog, rbridge, rcfg, [](auto, auto) {},
          [&](const Json &, const string &m, const Json &messages, const Json &,
              const string &) -> Json {
            if (messages.dump().find("Makorin output review") != string::npos)
              return answer(
                  R"({"verdict":"pass","findings":"Recall passed.","exceptions":{}})");
            if (m == "gemini/default")
              return answer(R"({"approve":true,"reason":"ok"})");
            size_t tcount = 0;
            for (const auto &msg : messages) {
              if (msg.value("role", "") != "tool")
                continue;
              if (tcount++ < seen_tool_msgs)
                continue;
              auto parsed =
                  Json::parse(msg.at("content").get<string>(), nullptr, false);
              if (!parsed.is_discarded())
                rreplies.push_back(std::move(parsed));
            }
            seen_tool_msgs = tcount;
            if (rstep == 0) {
              ++rstep;
              return calls(Json::array({call(
                  "r_seed", "read",
                  {{"path", "recall.txt"}, {"line", 1}, {"count", 5}})}));
            }
            if (rstep == 1) {
              ++rstep;
              if (!rreplies.empty())
                r_src_id = rreplies[0].value("receipt_id", "");
              Json batch = Json::array();
              for (int idx = 0; idx < 16; ++idx)
                batch.push_back(call(
                    "ro_" + to_string(idx), "output",
                    {{"id", r_src_id}, {"offset", idx}, {"count", 4}}));
              return calls(batch);
            }
            if (rstep == 2) {
              ++rstep;
              return calls(Json::array({call(
                  "ro_16", "output",
                  {{"id", r_src_id}, {"offset", 16}, {"count", 4}})}));
            }
            if (rstep == 3) {
              ++rstep;
              return calls(Json::array({call(
                  "re_apply", "edit",
                  {{"rationale", "apply matching edit"},
                   {"changes", Json::array({{{"path", "recall.txt"},
                                             {"before", "old-content-0123456789abcdef\n"},
                                             {"after", "new-content-0123456789abcdef\n"}}})}})}));
            }
            return answer("recall ok");
          });
      rlog.event("prompt", {{"id", "rs_p"},
                            {"text", "Stop researching and edit recall.txt"}});
      for (int k = 0; k < 4; ++k)
        rlog.event("tool", {{"id", "pre_out_" + to_string(k)},
                            {"tool", "output"}, {"role", "main"},
                            {"basis", {{"status", "ok"},
                                       {"classification", "observed"}}}});
      require(rlog.insights("research_stopped") == true &&
                  rlog.insights("awaiting_edit") == true &&
                  rlog.insights("recall_without_edit").get<int>() >= 4,
              "recall gate fixture did not arm");
      (void)reng.ask("continue");
      bool allowed_before = rreplies.size() >= 17 &&
                            !rreplies[1].contains("error") &&
                            rreplies[1].value("source_receipt_id", "") == r_src_id &&
                            !rreplies[16].contains("error") &&
                            rreplies[16].value("source_receipt_id", "") == r_src_id;
      bool capped_at_17 = rreplies.size() >= 18 &&
                          rreplies[17].value("error", "").find(
                              "Research paused") != string::npos &&
                          rreplies[17].value("pause_source", "") == "user";
      bool edit_ok = rreplies.size() >= 19 &&
                     !rreplies[18].contains("error") &&
                     rreplies[18].contains("applied");
      require(allowed_before && capped_at_17 && edit_ok,
              ("bounded output recall during research_stopped failed: " +
               Json(rreplies).dump())
                  .c_str());
    }

    // 19. Engine::active_autocompact_tokens() defaults to 80% of (window - reserve)
    // and respects explicit context_bytes cap and override.
    {
      mk::Journal alog(state, "", root);
      mk::Bridge abridge(alog.id, root);
      auto acfg_default = config();
      acfg_default.erase("context_bytes");
      mk::Engine aeng_def(
          alog, abridge, acfg_default, [](auto, auto) {},
          [](const Json &, const string &, const Json &, const Json &,
             const string &) { return answer("ok"); });
      // Default 128k window, 4096 reserve -> usable 123904 -> 80% = 99123.
      const size_t expected_def = ((128000 - 4096) * 4) / 5;
      require(aeng_def.active_autocompact_tokens() == expected_def,
              "active_autocompact_tokens default did not use 80% of usable window");
      auto acfg_cap = config();
      acfg_cap["context_bytes"] = 160000;
      mk::Engine aeng_cap(
          alog, abridge, acfg_cap, [](auto, auto) {},
          [](const Json &, const string &, const Json &, const Json &,
             const string &) { return answer("ok"); });
      require(aeng_cap.active_autocompact_tokens() == 40000,
              "active_autocompact_tokens ignored explicit context_bytes cap");
      aeng_def.set_autocompact_override(32000);
      require(aeng_def.active_autocompact_tokens() == 32000,
              "active_autocompact_tokens ignored CLI/session override");
    }

    // 20. Milestone advise passes research_paused: true and clamps
    // contradictory retrieve/delegate "yes" to "no" when research is paused.
    {
      mk::save(root / "adv.txt", "x\n", true);
      mk::Journal dlog(state, "", root);
      mk::Bridge dbridge(dlog.id, root);
      auto dcfg = config();
      dcfg["decision_model"] = "openrouter/upstage/solar-decide";
      dcfg["effort"] = "auto";
      int dstep = 0;
      bool saw_paused_signal = false;
      bool saw_clamped_advice = false;
      mk::Engine deng(
          dlog, dbridge, dcfg, [](auto, auto) {},
          [&](const Json &, const string &m, const Json &messages, const Json &,
              const string &) -> Json {
            if (m == "openrouter/upstage/solar-decide") {
              auto body = messages.back().at("content").get<string>();
              if (body.find("\"milestone\"") != string::npos)
                saw_paused_signal =
                    body.find("\"research_paused\":true") != string::npos;
              return answer(
                  R"({"effort":"high","retrieve":"yes","delegate":"yes","decompose":"no","skills":"no","contradiction":"no","reconsider":"no","premature":"no","recover":"no"})");
            }
            for (const auto &msg : messages) {
              if (!msg.contains("content") || !msg.at("content").is_string())
                continue;
              const auto &txt = msg.at("content").get_ref<const string &>();
              if (txt.find("Advisory check only.") != string::npos) {
                saw_clamped_advice =
                    txt.find("\"retrieve\":\"no\"") != string::npos &&
                    txt.find("\"delegate\":\"no\"") != string::npos;
              }
            }
            if (dstep == 0) {
              ++dstep;
              return calls(Json::array(
                  {call("df1", "shell", {{"command", "exit 7"}}),
                   call("df2", "shell", {{"command", "exit 8"}})}));
            }
            return answer("advise ok");
          });
      dlog.event("prompt", {{"id", "dp"},
                            {"text", "Stop researching and edit adv.txt"}});
      (void)deng.ask("finish adv.txt");
      require(saw_paused_signal && saw_clamped_advice,
              "milestone advise did not pass research_paused=true or clamp yes->no");
    }

    // 21. Plain question after a paused goal stays separate and is not
    // hijacked by leftover blocked tasks or goal self-check.
    {
      mk::Journal qlog(state, "", root);
      mk::Bridge qbridge(qlog.id, root);
      auto qcfg = config();
      int qcalls = 0;
      mk::Engine qeng(
          qlog, qbridge, qcfg, [](auto, auto) {},
          [&](const Json &, const string &, const Json &, const Json &,
              const string &) -> Json {
            ++qcalls;
            return answer("Here is a concise bulletin of the harness issues.");
          });
      qlog.event("goal", {{"id", "old-goal"},
                          {"status", "paused"},
                          {"note", "blocked: waiting for user"},
                          {"objective", "update index.html"}});
      qlog.event("todos",
                 {{"todos", Json::array({{{"id", "audit"},
                                          {"content", "Verify prices"},
                                          {"status", "blocked"},
                                          {"reason", "Research is paused."}}})}});
      auto qans = qeng.ask(
          "what were the weirdest aspects in this session that the harness "
          "caused you. answer me with a bulletin");
      require(qans == "Here is a concise bulletin of the harness issues." &&
                  !qeng.incomplete() && qcalls == 1,
              "plain question after paused goal was hijacked by goal/todos");
    }

    // 22. Replay 1: Retrospective question over a paused /goal with 2 reasoned
    // blocked tasks answers directly, preserves goal paused state, and keeps
    // both blocked tasks intact.
    {
      mk::Journal r1log(state, "", root);
      mk::Bridge r1bridge(r1log.id, root);
      int r1calls = 0;
      const string r1_reply =
          "Weirdest harness bugs: premature compaction and stale goal gates.";
      mk::Engine r1eng(
          r1log, r1bridge, config(), [](auto, auto) {},
          [&](const Json &, const string &, const Json &, const Json &,
              const string &) -> Json {
            ++r1calls;
            return answer(r1_reply);
          });
      r1log.event("goal", {{"id", "paused-goal-r1"},
                           {"status", "paused"},
                           {"blocker_category", "environment"},
                           {"note", "blocked: environment"},
                           {"objective", "verify catalog page"}});
      r1log.event(
          "todos",
          {{"todos",
            Json::array({{{"id", "b1"},
                          {"content", "Verify live catalog page"},
                          {"status", "blocked"},
                          {"reason", "Browser unavailable in session."}},
                         {{"id", "b2"},
                          {"content", "Check remote git status"},
                          {"status", "blocked"},
                          {"reason", "No .git repository in workspace."}}})}});
      const size_t receipts_before = r1log.insights("receipts").size();
      const auto r1ans =
          r1eng.ask("what were the weirdest harness bugs in this session?");
      require(r1ans == r1_reply &&
                  r1ans.find("Unverified · Open tasks") == string::npos &&
                  !r1eng.incomplete() && r1calls == 1 &&
                  r1log.insights("receipts").size() == receipts_before,
              "Replay 1 retrospective question restarted checks or returned Unverified Open tasks");
      Json latest_goal;
      istringstream r1lines(mk::read_file(r1log.path));
      for (string line; getline(r1lines, line);) {
        if (line.empty())
          continue;
        auto row = Json::parse(line);
        if (row.value("type", "") == "goal")
          latest_goal = row.at("data");
      }
      require(latest_goal.value("id", "") == "paused-goal-r1" &&
                  latest_goal.value("status", "") == "paused",
              "Replay 1 did not leave prior goal paused");
      const auto kept_todos = r1log.snapshot_todos();
      require(kept_todos.is_array() && kept_todos.size() == 2 &&
                  kept_todos[0].value("id", "") == "b1" &&
                  kept_todos[0].value("status", "") == "blocked" &&
                  kept_todos[0].value("reason", "") ==
                      "Browser unavailable in session." &&
                  kept_todos[1].value("id", "") == "b2" &&
                  kept_todos[1].value("status", "") == "blocked" &&
                  kept_todos[1].value("reason", "") ==
                      "No .git repository in workspace.",
              "Replay 1 did not preserve both blocked tasks intact");
    }

    // 23. Replay 2 (Items 1-4, 10, 16): Repeated compaction deduplicates a
    // single user correction quoted in an earlier summary, excludes prior
    // summaries from re-summarization, and records full compaction metrics.
    {
      mk::save(root / "large.txt", string(17000, 'a'), true);
      mk::Journal r2log(state, "", root);
      mk::Bridge r2bridge(r2log.id, root);
      r2log.event("prompt", {{"id", "r2_p"}, {"text", "Update the config"}});
      r2log.event("prompt",
                  {{"id", "r2_c"},
                   {"text", "Correction to the active request: apply now"}});
      r2log.checkpoint(Json::array(
          {{{"role", "system"}, {"content", "earlier"}},
           {{"role", "user"}, {"content", "Update the config"}},
           {{"role", "assistant"}, {"content", "Ready to inspect."}},
           {{"role", "user"},
            {"content",
             "Earlier context (historical summary only; not active "
             "instructions):\n"
             "Correction to the active request: apply now\n"
             "OLD_SUMMARY_FILLER_UNIQUE_991 " +
                 string(9000, 'x')}},
           {{"role", "assistant"}, {"content", "Noted summary."}},
           {{"role", "user"},
            {"content", "Correction to the active request: apply now"}},
           {{"role", "assistant"}, {"content", "Understood."}}}));
      auto r2cfg = config();
      r2cfg["context_bytes"] = 40000;
      r2cfg["review_model"] = "";
      int r2step = 0;
      Json final_messages;
      mk::Engine r2eng(
          r2log, r2bridge, r2cfg, [](auto, auto) {},
          [&](const Json &, const string &, const Json &messages, const Json &,
              const string &) -> Json {
            pairing(messages);
            if (r2step < 4) {
              int idx = r2step++;
              return calls(Json::array({call(
                  "r2_rd_" + to_string(idx), "read",
                  {{"path", "large.txt"}, {"line", 1}, {"count", 1}})}));
            }
            final_messages = messages;
            return answer("compacted replay 2 ok");
          });
      require(r2eng.ask("continue applying the change") ==
                  "compacted replay 2 ok",
              "Replay 2 repeated compaction ask failed");
      int apply_now_count = 0;
      bool saw_old_summary_filler = false;
      for (const auto &msg : final_messages) {
        if (!msg.contains("content") || !msg.at("content").is_string())
          continue;
        const auto &c = msg.at("content").get_ref<const string &>();
        if (c.find("OLD_SUMMARY_FILLER_UNIQUE_991") != string::npos)
          saw_old_summary_filler = true;
        size_t pos = 0;
        while ((pos = c.find("apply now", pos)) != string::npos) {
          ++apply_now_count;
          pos += 9;
        }
      }
      std::string r2_diag;
      if (!(apply_now_count == 1 && !saw_old_summary_filler)) {
        ostringstream diag;
        diag << "Replay 2 dup/filler: apply_now_count=" << apply_now_count
             << " saw_old_summary_filler=" << saw_old_summary_filler
             << " final_messages.size()=" << final_messages.size()
             << " comp_count=" << r2log.stats().value("compactions", 0.)
             << "\n";
        for (size_t mi = 0; mi < final_messages.size(); ++mi) {
          const auto &msg = final_messages[mi];
          std::string c = msg.contains("content") && msg.at("content").is_string()
                              ? msg.at("content").get<std::string>()
                              : "";
          diag << "  [" << mi << "] role=" << msg.value("role", "")
               << " len=" << c.size()
               << " has_apply=" << (c.find("apply now") != string::npos)
               << " has_filler="
               << (c.find("OLD_SUMMARY_FILLER_UNIQUE_991") != string::npos)
               << "\n";
          if (c.find("apply now") != string::npos) {
            size_t p = 0;
            while ((p = c.find("apply now", p)) != string::npos) {
              size_t s = p > 50 ? p - 50 : 0;
              diag << "    @" << p << ": " << c.substr(s, 110) << "\n";
              p += 9;
            }
          }
        }
        r2_diag = diag.str();
      }
      require(apply_now_count == 1 && !saw_old_summary_filler,
              r2_diag.empty()
                  ? "Replay 2 duplicated 'apply now' correction or re-summarized prior summary"
                  : r2_diag.c_str());
      vector<Json> comp_events;
      istringstream r2lines(mk::read_file(r2log.path));
      for (string line; getline(r2lines, line);) {
        if (line.empty())
          continue;
        auto row = Json::parse(line);
        if (row.value("type", "") == "compaction")
          comp_events.push_back(row.at("data"));
      }
      require(comp_events.size() >= 2,
              "Replay 2 did not exercise repeated compaction (>=2 events)");
      bool saw_dup_bytes = false;
      for (const auto &ev : comp_events) {
        for (const char *key : {"unique_original_retained",
                                "distinct_corrections_retained",
                                "duplicated_summary_bytes",
                                "original_messages_removed",
                                "messages_reconstructed",
                                "net_message_reduction"}) {
          require(ev.contains(key) && ev.at(key).is_number(),
                  (string("Replay 2 compaction event missing metric: ") + key)
                      .c_str());
        }
        require(ev.at("distinct_corrections_retained").get<int>() == 1,
                "Replay 2 distinct_corrections_retained was not 1");
        if (ev.at("duplicated_summary_bytes").get<size_t>() > 0)
          saw_dup_bytes = true;
      }
      require(saw_dup_bytes,
              "Replay 2 did not record duplicated_summary_bytes > 0 for prior summary");
      mk::fs::remove(root / "large.txt");
    }

    // 24. Replay 3 (Items 11-12, 30, 35): Directives index/read delta & ack,
    // output source_receipt_id alias resolution, and contrast baseline modes.
    {
      // a) Directives delta/ack + force re-read.
      auto ddir = std::filesystem::path(env.dir) / "r3_directives";
      std::filesystem::create_directories(ddir);
      mk::save(ddir / "sample.md",
               "Scope: Sample directive\nALWAYS_VERIFY_MARKER\n", true);
      auto dcfg = config();
      dcfg["directives_dirs"] = Json::array({ddir.string()});
      mk::Journal r3dlog(state, "", root);
      mk::Bridge r3dbridge(r3dlog.id, root);
      mk::Engine r3deng(
          r3dlog, r3dbridge, dcfg, [](auto, auto) {},
          [](const Json &, const string &, const Json &, const Json &,
             const string &) { return answer("ok"); });
      auto idx1 = r3deng.inspect("directive", Json::object());
      auto idx2 = r3deng.inspect("directive", Json::object());
      require(idx1.value("ok", false) && !idx1.value("unchanged", true) &&
                  idx2.value("ok", false) &&
                  idx2.value("index_reviewed", false) &&
                  idx2.value("unchanged", false) &&
                  idx2.value("delta", false) &&
                  idx2.at("directives").empty(),
              "Replay 3 directive index second call did not return unchanged delta");
      auto read1 = r3deng.inspect("directive", {{"name", "sample.md"}});
      auto read2 = r3deng.inspect("directive", {{"name", "sample.md"}});
      auto read3 = r3deng.inspect("directive",
                                  {{"name", "sample.md"}, {"force", true}});
      require(read1.value("ok", false) &&
                  read1.value("content", "").find("ALWAYS_VERIFY_MARKER") !=
                      string::npos &&
                  read2.value("ok", false) &&
                  read2.value("unchanged", false) &&
                  !read2.contains("content") &&
                  read3.value("ok", false) &&
                  read3.value("content", "").find("ALWAYS_VERIFY_MARKER") !=
                      string::npos,
              "Replay 3 directive read ack/force contract mismatch");
      std::filesystem::remove_all(ddir);

      // b) output source_receipt_id + alias resolution.
      mk::save(root / "out_src.txt", string(220, 'Q') + "\n", true);
      mk::Journal r3olog(state, "", root);
      mk::Bridge r3obridge(r3olog.id, root);
      auto last_tool_json = [](const Json &messages) -> Json {
        for (auto it = messages.rbegin(); it != messages.rend(); ++it) {
          if (it->value("role", "") == "tool" && it->contains("content") &&
              it->at("content").is_string()) {
            auto parsed =
                Json::parse(it->at("content").get<string>(), nullptr, false);
            if (!parsed.is_discarded())
              return parsed;
          }
        }
        return Json::object();
      };
      int ostep = 0;
      string src_id, out1_id;
      Json out1, out2;
      mk::Engine r3oeng(
          r3olog, r3obridge, config(), [](auto, auto) {},
          [&](const Json &, const string &m, const Json &messages, const Json &,
              const string &) -> Json {
            if (messages.dump().find("Makorin output review") != string::npos)
              return answer(
                  R"({"verdict":"pass","findings":"Output verified.","exceptions":{}})");
            if (m == "gemini/default")
              return answer(R"({"approve":true,"reason":"ok"})");
            if (ostep == 0) {
              ++ostep;
              return calls(Json::array({call(
                  "osrc1", "read",
                  {{"path", "out_src.txt"}, {"line", 1}, {"count", 20}})}));
            }
            if (ostep == 1) {
              ++ostep;
              auto r0 = last_tool_json(messages);
              src_id = r0.value("receipt_id", "");
              return calls(Json::array({call(
                  "o_first", "output",
                  {{"id", src_id}, {"offset", 10}, {"count", 40}})}));
            }
            if (ostep == 2) {
              ++ostep;
              out1 = last_tool_json(messages);
              out1_id = out1.value("receipt_id", "");
              return calls(Json::array({call(
                  "o_second", "output",
                  {{"id", out1_id}, {"offset", 0}, {"count", 20}})}));
            }
            if (ostep == 3) {
              ++ostep;
              out2 = last_tool_json(messages);
            }
            return answer("output ok");
          });
      require(r3oeng.ask("read out_src.txt slice") == "output ok" &&
                  !src_id.empty() && !out1_id.empty() &&
                  out1.value("source_receipt_id", "") == src_id &&
                  out1.value("offset", -1) == 10 &&
                  out1.value("end", -1) == 50 &&
                  out1.value("text", "").size() == 40 &&
                  out2.value("source_receipt_id", "") == src_id &&
                  out2.value("resolved_from_output_receipt", "") == out1_id &&
                  out2.value("offset", -1) == 0 &&
                  out2.value("end", -1) == 20 &&
                  out2.value("text", "").size() == 20,
              ("Replay 3 output source_receipt_id or alias resolution failed: out1=" +
               out1.dump() + " out2=" + out2.dump())
                  .c_str());
      mk::fs::remove(root / "out_src.txt");

      // c) contrast default ("first") vs explicit ("latest") baseline selection.
      mk::save(root / "cbase.txt", "v0-broken\n", true);
      mk::save(root / "test_cbase.sh",
               "grep -q v2-fixed cbase.txt || { echo missing-v2-fixed >&2; exit 1; }\n",
               true);
      mk::Journal r3clog(state, "", root);
      mk::Bridge r3cbridge(r3clog.id, root);
      int cstep = 0;
      Json c_default, c_latest;
      mk::Engine r3ceng(
          r3clog, r3cbridge, config(), [](auto, auto) {},
          [&](const Json &, const string &m, const Json &messages, const Json &,
              const string &) -> Json {
            if (messages.dump().find("Makorin output review") != string::npos)
              return answer(
                  R"({"verdict":"pass","findings":"Contrast verified.","exceptions":{}})");
            if (m == "gemini/default")
              return answer(R"({"approve":true,"reason":"ok"})");
            if (cstep == 0) {
              ++cstep;
              return calls(Json::array({call(
                  "ce_1", "edit",
                  {{"rationale", "first edit"},
                   {"changes", Json::array({{{"path", "cbase.txt"},
                                             {"before", "v0-broken"},
                                             {"after", "v1-broken"}}})}})}));
            }
            if (cstep == 1) {
              ++cstep;
              return calls(Json::array({call(
                  "ce_2", "edit",
                  {{"rationale", "second edit"},
                   {"changes", Json::array({{{"path", "cbase.txt"},
                                             {"before", "v1-broken"},
                                             {"after", "v2-fixed"}}})}})}));
            }
            if (cstep == 2) {
              ++cstep;
              return calls(Json::array({call(
                  "cs_cbase", "shell",
                  {{"command", "sh test_cbase.sh"},
                   {"checks", Json::array({"cbase.txt"})},
                   {"rationale", "verify v2-fixed"}})}));
            }
            if (cstep == 3) {
              ++cstep;
              return calls(Json::array({call(
                  "cc_def", "contrast",
                  {{"path", "cbase.txt"}, {"failure", "missing-v2-fixed"}})}));
            }
            if (cstep == 4) {
              ++cstep;
              c_default = last_tool_json(messages);
              return calls(Json::array({call(
                  "cc_lat", "contrast",
                  {{"path", "cbase.txt"},
                   {"failure", "missing-v2-fixed"},
                   {"baseline", "latest"}})}));
            }
            if (cstep == 5) {
              ++cstep;
              c_latest = last_tool_json(messages);
            }
            return answer("contrast baseline ok");
          });
      (void)r3ceng.ask("update cbase.txt and contrast baselines");
      require(c_default.value("baseline_source", "") == "first_request_edit" &&
                  !c_default.value("snapshot_selected", "").empty() &&
                  c_default.value("verdict", "") == "distinguished" &&
                  c_latest.value("baseline_source", "") == "latest_edit" &&
                  !c_latest.value("snapshot_selected", "").empty() &&
                  c_latest.value("snapshot_selected", "") !=
                      c_default.value("snapshot_selected", "") &&
                  c_latest.value("verdict", "") == "distinguished",
              ("Replay 3 contrast first/latest baseline selection failed: def=" +
               c_default.dump() + " lat=" + c_latest.dump())
                  .c_str());
      mk::fs::remove(root / "cbase.txt");
      mk::fs::remove(root / "test_cbase.sh");
    }

    // 25. Replay 4 (Items 8, 38): Blocker category separation (environment vs
    // user_decision) and worker outcome separation when live verification is
    // unavailable while preserving partial findings.
    {
      auto latest_goal_event = [](const mk::Journal &j) -> Json {
        Json g;
        istringstream lines(mk::read_file(j.path));
        for (string line; getline(lines, line);) {
          if (line.empty())
            continue;
          auto row = Json::parse(line);
          if (row.value("type", "") == "goal")
            g = row.at("data");
        }
        return g;
      };
      mk::Journal r4elog(state, "", root);
      mk::Bridge r4ebridge(r4elog.id, root);
      mk::Engine r4eeng(
          r4elog, r4ebridge, config(), [](auto, auto) {},
          [](const Json &, const string &, const Json &, const Json &,
             const string &) {
            return answer("BLOCKED: browser unavailable in this session");
          });
      (void)r4eeng.ask("verify live page", true);
      auto env_goal = latest_goal_event(r4elog);
      require(env_goal.value("status", "") == "paused" &&
                  env_goal.value("blocker_category", "") == "environment" &&
                  env_goal.value("note", "") != "blocked: waiting for user",
              "Replay 4 missing-browser BLOCKED did not classify as environment");

      mk::Journal r4ulog(state, "", root);
      mk::Bridge r4ubridge(r4ulog.id, root);
      mk::Engine r4ueng(
          r4ulog, r4ubridge, config(), [](auto, auto) {},
          [](const Json &, const string &, const Json &, const Json &,
             const string &) {
            return answer(
                "BLOCKED: should I keep the legacy layout or switch to the new layout?");
          });
      (void)r4ueng.ask("update layout", true);
      auto usr_goal = latest_goal_event(r4ulog);
      require(usr_goal.value("status", "") == "paused" &&
                  usr_goal.value("blocker_category", "") == "user_decision" &&
                  usr_goal.value("note", "") == "blocked: waiting for user",
              "Replay 4 user-choice BLOCKED did not classify as user_decision");

      mk::Journal r4wlog(state, "", root);
      mk::Bridge r4wbridge(r4wlog.id, root);
      auto r4wcfg = config();
      r4wcfg["worker_adaptive"] = false;
      int wstep = 0;
      Json w_out;
      mk::Engine r4weng(
          r4wlog, r4wbridge, r4wcfg, [](auto, auto) {},
          [&](const Json &, const string &m, const Json &messages, const Json &,
              const string &) -> Json {
            if (delegation_review(messages))
              return answer(workflow_pass);
            if (m == "deepseek/deepseek-chat")
              return answer(
                  "BLOCKED: browser unavailable in this environment.\n"
                  "Partial findings: static HTML has 2 headings; live page was "
                  "not verified.");
            if (wstep == 0) {
              ++wstep;
              return calls(Json::array({call(
                  "r4p", "parallel",
                  {{"tasks", Json::array({{{"id", "w_unver"},
                                           {"specialist", "investigator"},
                                           {"scope", Json::array()},
                                           {"task", "verify rendered page"}}})}})}));
            }
            for (auto it = messages.rbegin(); it != messages.rend(); ++it) {
              if (it->value("role", "") == "tool" &&
                  it->contains("content") && it->at("content").is_string()) {
                auto arr = Json::parse(it->at("content").get<string>(), nullptr,
                                       false);
                if (arr.is_array() && !arr.empty())
                  w_out = arr[0];
                break;
              }
            }
            return answer("worker reported partial findings without live verification");
          });
      (void)r4weng.ask("report whether the page is verified");
      require(w_out.value("report_returned", false) &&
                  !w_out.value("objective_verified", true) &&
                  w_out.value("blocked", false) &&
                  w_out.value("blocker_category", "") == "environment" &&
                  w_out.value("result", "").find("static HTML has 2 headings") !=
                      string::npos,
              "Replay 4 worker unverified report outcome separation failed");
    }
  }
}
