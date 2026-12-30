#include "engine.hpp"
#include "provider.hpp"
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
  mk::Engine engine(journal, bridge, config(), [](auto, auto) {}, fake);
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
  require(usage["rounds"] == 7 && usage["input"] == 700 &&
              usage["output"] == 70 && usage["cached"] == 140,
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
  require(protected_call, "MCP exemption applied to sibling tool");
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
  mk::Engine proof(journal, bridge, config(), [](auto, auto) {}, verify);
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
  int worker_round = 0;
  mk::Provider scope_fake = [&](const Json &, const std::string &model,
                                const Json &messages, const Json &,
                                const std::string &) -> Json {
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
  require(shared.ask("parent scope") == "parent finished" && reviewed_worker &&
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
