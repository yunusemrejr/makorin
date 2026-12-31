#include "engine.hpp"
#include "actions.hpp"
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
          {"context_bytes", 24000}};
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
    mk::Engine dependent(
        j, peer, config(), [](auto, auto) {},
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
                {{"command", "echo bad >&2; echo \"${PIPESTATUS[0]}\""}})}));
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
                    string::npos &&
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
}
