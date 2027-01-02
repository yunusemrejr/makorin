#include "context.hpp"
#include "evidence.hpp"
#include "state.hpp"
#include <cstdlib>
#include <fstream>
#include <stdexcept>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

using mk::Json;
namespace {
struct TemporaryDirectory {
  std::string name = "/tmp/makorin-journal-XXXXXX";
  TemporaryDirectory() {
    if (!mkdtemp(name.data()))
      throw std::runtime_error("mkdtemp failed");
  }
  ~TemporaryDirectory() {
    std::error_code error;
    mk::fs::remove_all(name, error);
  }
};
void require(bool condition, const char *message) {
  if (!condition)
    throw std::runtime_error(message);
}
template <class F> void rejects(F action, const char *message) {
  try {
    action();
  } catch (const std::exception &) {
    return;
  }
  throw std::runtime_error(message);
}
} // namespace

void test_journal() {
  TemporaryDirectory temporary;
  mk::fs::path directory = temporary.name;
  auto messages = Json::array({{{"role", "assistant"}, {"content", "answer"}}});
  std::string id;
  {
    mk::Journal journal(directory, "", directory);
    id = journal.id;
    journal.event("prompt", {{"id", "first"}, {"text", "first task"}, {"goal", true}});
    journal.event("call", {{"id", "edit-call"}, {"role", "main"}});
    journal.event("edit_intent", {{"snapshot", "/example/edit.json"},
                                  {"paths", Json::array({"a.txt", "b.txt"})}});
    journal.event("edit_file", {{"snapshot", "/example/edit.json"}, {"path", "a.txt"}});
    journal.event("tool", {{"id", "edit-call"}, {"role", "main"},
                           {"outcome", {{"status", "partial"}}}});
    journal.event("call", {{"id", "send-call"}, {"role", "main"},
                           {"call", {{"name", "send_peer"},
                                     {"args", {{"target", "peer-one"}}}}}});
    journal.event("tool", {{"id", "send-call"}, {"role", "main"},
                           {"tool", "send_peer"}, {"result", {{"id", "message-1"}}},
                           {"outcome", {{"status", "ok"}}}});
    journal.event("call", {{"id", "external-call"}, {"role", "worker"}});
    journal.event("evidence", {{"revision", 1}, {"check", "missing"}});
    journal.event("steering", {{"text", "Keep the first file"}});
    journal.event("summary", {{"request", "orphan-summary-marker"}});
    journal.event("prompt", {{"id", "second"}, {"text", "independent task"}});
    journal.event("summary", {{"request", "committed-summary-marker"}});
    journal.checkpoint(messages);
    require(journal.pending == "first task\n\nKeep the first file" &&
                journal.pending_goal && journal.pending_requests().size() == 1,
            "completed unrelated request removed an earlier pending request");
    auto recall = journal.recall("summary-marker");
    require(recall.find("committed-summary-marker") != std::string::npos &&
                recall.find("orphan-summary-marker") == std::string::npos,
            "recall confused uncommitted and committed summaries");
    require(journal.stats().at("tool_failures") == 1,
            "normalized partial result missing from tool totals");
  }
  {
    mk::Journal journal(directory, id, directory);
    auto pending = journal.pending_requests().at(0);
    require(pending.at("paths") == Json::array({"a.txt"}) &&
                pending.at("intents") == Json::array({"/example/edit.json"}) &&
                pending.at("outstanding").at(0).at("id") == "external-call" &&
                pending.at("outstanding").size() == 1 &&
                pending.at("effects").at(0).at("message_id") == "message-1" &&
                pending.at("effects").at(0).at("completion") == "confirmed" &&
                pending.at("evidence").at("revision") == 1,
            "retry did not restore receipts, checks and outstanding calls");
    journal.event("prompt", {{"id", "first"}, {"text", "first task"}, {"retry", true}});
    journal.event("turn_outcome", {{"status", "unverified"}, {"revision", 1}});
    journal.checkpoint(messages, false);
    require(journal.pending_requests().at(0).at("outcome").at("status") == "unverified",
            "incomplete checkpoint cleared a request");
  }
  {
    mk::Journal journal(directory, id, directory);
    journal.event("abandon", {{"id", "first"}});
    require(journal.pending_requests().empty(), "abandoned request still queued");
    journal.event("usage", {{"role", "main"},
                            {"model", "test/local"},
                            {"usage", {{"input", -100}, {"cached", -1},
                                       {"cost", -0.01}, {"estimated_usd", -0.02}}}});
    journal.event("unpriced_request", {{"role", "main"}, {"model", "test/local"},
                                       {"reserved_usd", 0.125}});
    journal.event("unpriced_request", {{"role", "main"}, {"model", "test/local"},
                                       {"reserved_usd", -0.5}});
    journal.event("usage", {{"role", "main"}, {"model", "test/local"},
                            {"usage", {{"reserved_unknown_usd", 0.0625}}}});
    journal.event("note",
                  {{"text", std::string(1500, 'x') + "middle-search-marker" +
                                std::string(1400, 'x')}});
    require(journal.recall("middle-search-marker", 6000, mk::Recall::notes)
                    .find("middle-search-marker") != std::string::npos,
            "matching note excerpt hid the hit");
    const auto long_match = "begin-" + std::string(800, 'm') + "-end";
    journal.event("note",
                  {{"text", std::string(1000, 'x') + long_match + "tail"}});
    require(
        journal.recall(long_match, 6000, mk::Recall::notes).find(long_match) !=
            std::string::npos,
        "long hit was clipped before its end");
    journal.event("directive_read", {{"agent", "main"}, {"name", "compile-marker.md"},
                                      {"digest", "fixture"}});
    require(journal.recall("compile-marker", 6000, mk::Recall::history)
                    .find("compile-marker.md") != std::string::npos &&
                journal.recall("compile-marker", 6000, mk::Recall::notes)
                    .find("compile-marker") == std::string::npos,
            "directive reads must be searchable without polluting notes");
    journal.event("note", {{"text", "old-rank-marker"}});
  }
  std::string newer;
  {
    mk::Journal journal(directory, "", directory);
    newer = journal.id;
    journal.event("note", {{"text", "new-rank-marker"}});
    // Make event times unambiguous even on coarse fixture clocks.
    auto path = directory / (id + ".jsonl");
    auto old = mk::read_file(path);
    auto position = old.rfind("\"time_ms\":");
    auto end = old.find(',', position);
    old.replace(position, end - position, "\"time_ms\":1");
    mk::save(path, old, true);
  }
  {
    mk::Journal journal(directory, id, directory);
    auto recall = journal.recall("rank-marker");
    require(recall.find(newer) < recall.find(id) && recall.find(id) != std::string::npos,
            "journal mtime displaced a newer event");
    require(journal.recall("rank-marker", 7).size() <= 7,
            "recall exceeded its byte budget");
    auto stats = journal.stats();
    require(!stats.contains("input") && !stats.contains("cost") &&
                !stats.contains("estimated_usd") && stats.at("unpriced") == 2,
            "negative legacy usage changed accounting totals");
    for (const auto *level : {&stats, &stats.at("by_model").at("test/local").at("main")})
      require(level->at("unpriced_requests") == 2 &&
                  level->at("reserved_unknown_usd") == 0.1875,
              "uncertain usage reservation changed after replay");
  }
  std::string metered;
  auto verify_meter = [](const mk::Journal &j) {
    auto view = j.dashboard();
    auto stats = j.stats();
    require(view["model_totals"]["one/a"]["cost"] == 0.375 &&
                view["model_totals"]["one/b"]["estimated_usd"] == 0.25 &&
                view["provider_totals"]["one"]["cost"] == 0.375 &&
                view["provider_totals"]["one"]["estimated_usd"] == 0.25 &&
                view["provider_totals"]["two"]["unpriced_requests"] == 1 &&
                view["totals"]["cost"] == 0.375 &&
                !view["totals"].contains("by_model"),
            "cost changed across roles, switches, unknown prices or replay");
    require(
        view["totals"]["decisions"] == 2 && view["requests"]["decision"] == 1 &&
            view["totals"]["decision_reuses"] == 1 && view["mcp_calls"] == 2 &&
            view["mcp_tools"]["example/query"] == 2,
        "confused calls, choices, reused advice, MCP discovery or native "
        "lookups");
    auto facts = j.insights("facts");
    require(facts.size() == 1 && facts.at(0).at("id") == "native-git",
            "routing without a receipt invented a fact or lost a valid "
            "observation");
    auto cache = mk::cache_stats(stats);
    require(cache.front()["cache_write_tokens"] == 17 &&
                cache.front()["cache_write_samples"] == 1 &&
                cache.front()["uncached_tokens"] == 60 &&
                cache.back()["cache_write_tokens"].is_null(),
            "lost measured cache writes or invented missing coverage");
  };
  {
    mk::Journal j(directory, "", directory);
    metered = j.id;
    j.event("prompt", {{"id", "first"}, {"text", "sample"}});
    j.event("request", {{"role", "decision"}, {"model", "one/b"}});
    j.event("supervision",
            {{"phase", "entry"},
             {"advice", {{"effort", "low"}, {"retrieve", "yes"}}}});
    j.event("supervision", {{"phase", "entry"},
                            {"cache", "hit"},
                            {"advice", {{"effort", "low"}}}});
    j.event("usage", {{"role", "main"},
                      {"model", "one/a"},
                      {"usage",
                       {{"cost", 0.125},
                        {"input", 100},
                        {"cached", 40},
                        {"cache_write", 17}}}});
    j.event("usage", {{"role", "decision"},
                      {"model", "one/b"},
                      {"usage", {{"estimated_usd", 0.25}}}});
    j.event("usage", {{"role", "worker-1"},
                      {"model", "one/a"},
                      {"usage", {{"cost", 0.25}}}});
    j.event("unpriced_request", {{"role", "main"}, {"model", "two/c"}});
    j.event("routing",
            {{"stage", "retrieved"}, {"server", "native"}, {"tool", "git"}});
    j.event(
        "routing",
        {{"stage", "retrieved"}, {"server", "native"}, {"id", "missing-tool"}});
    j.event("routing", {{"stage", "retrieved"},
                        {"server", "native"},
                        {"id", "native-git"},
                        {"tool", "git"}});
    for (auto source : {"routing", "web_search"})
      j.event("mcp_dispatch", {{"source", source},
                               {"role", "main"},
                               {"id", source},
                               {"server", "example"},
                               {"tool", "query"}});
    j.event("routing",
            {{"stage", "failed"}, {"server", "example"}, {"tool", "query"}});
    j.event("call", {{"role", "main"},
                     {"id", "external"},
                     {"tracks_dispatch", true},
                     {"call",
                      {{"name", "mcp_call"},
                       {"args", {{"server", "example"}, {"tool", "query"}}}}}});
    j.event("tool", {{"role", "main"},
                     {"id", "external"},
                     {"tool", "mcp_call"},
                     {"outcome", {{"status", "failed"}}},
                     {"result", {{"error", "rejected"}}}});
    require(j.pending_requests().front().at("effects").empty(),
            "rejected MCP call needs reconciliation");
    verify_meter(j);
  }
  {
    mk::Journal j(directory, metered, directory);
    verify_meter(j);
  }
  // Exercise an interrupted real write at the kernel file-size boundary.
  auto child = fork();
  require(child >= 0, "fork failed");
  if (child == 0) {
    try {
      mk::Journal journal(directory, id, directory);
      auto size = mk::fs::file_size(journal.path);
      rlimit limit{size + 40, size + 40};
      if (signal(SIGXFSZ, SIG_IGN) == SIG_ERR || setrlimit(RLIMIT_FSIZE, &limit))
        _exit(2);
      rejects([&] { journal.event("note", {{"text", std::string(1000, 'x')}}); },
              "limited append unexpectedly succeeded");
      rejects([&] { journal.event("note", {{"text", "unsafe second append"}}); },
              "interrupted writer accepted another append");
      _exit(0);
    } catch (...) {
      _exit(1);
    }
  }
  int status = 0;
  require(waitpid(child, &status, 0) == child && WIFEXITED(status) &&
              WEXITSTATUS(status) == 0,
          "could not reproduce interrupted journal append");
  {
    mk::Journal journal(directory, id, directory);
    journal.event("note", {{"text", "readable after recovery"}});
    bool fragment = false;
    for (const auto &entry : mk::fs::directory_iterator(directory))
      fragment = fragment || entry.path().extension() == ".fragment";
    require(fragment && journal.recall("readable after recovery").size() > 0,
            "reopen failed to recover and preserve the torn append");
  }

  // Write v1 records directly so the fixture has neither request IDs nor new
  // checkpoint metadata, regardless of what the current writer emits.
  auto legacy = "mk-" + mk::random_id();
  auto row = [&](const char *type, Json data) {
    return Json{{"v", 1}, {"session", legacy}, {"type", type}, {"data", data}}.dump() + "\n";
  };
  auto legacy_path = directory / (legacy + ".jsonl");
  auto legacy_log = row("start", {{"cwd", directory.string()}}) +
                    row("prompt", {{"text", "completed legacy request"}}) +
                    row("checkpoint", {{"messages", messages}}) +
                    row("prompt", {{"text", "pending legacy request"}}) +
                    row("call", {{"call", {{"id", "legacy-call"}}}});
  mk::save(legacy_path, legacy_log);
  {
    mk::Journal journal(directory, legacy, directory);
    require(journal.history == messages && journal.pending == "pending legacy request" &&
                journal.pending_requests().at(0).at("outstanding").at(0).at("id") ==
                    "legacy-call",
            "original v1 journal did not open without conversion");
    require(mk::read_file(legacy_path).starts_with(legacy_log),
            "opening v1 rewrote its historical records");
  }
  {
    std::ofstream corrupt(legacy_path, std::ios::app);
    corrupt << row("checkpoint_delta", {{"base", 55}, {"messages", messages}});
  }
  rejects([&] { mk::Journal journal(directory, legacy, directory); },
          "broken legacy checkpoint base accepted");

  // Journal::scrub redacts mixed-case and hyphenated credential keys without
  // touching token-count telemetry or cache metadata keys.
  {
    mk::Journal journal(directory, "", directory);
    journal.event("note",
                  {{"Authorization", "opaque-auth-value"},
                   {"X-API-Key", "opaque-api-key"},
                   {"client_secret", "opaque-client-secret"},
                   {"nested",
                    {{"Refresh-Token", "opaque-refresh"},
                     {"private_key", "opaque-pem"},
                     {"Cookie", "sid=opaque-cookie"}}},
                   {"prompt_tokens", 120},
                   {"cached_tokens", 80},
                   {"cache_key", "prefix-abc"}});
    auto raw = mk::read_file(journal.path);
    for (const char *leaked :
         {"opaque-auth-value", "opaque-api-key", "opaque-client-secret",
          "opaque-refresh", "opaque-pem", "opaque-cookie"})
      require(raw.find(leaked) == std::string::npos,
              (std::string("credential leaked into journal: ") + leaked).c_str());
    require(raw.find("\"prompt_tokens\":120") != std::string::npos &&
                raw.find("\"cached_tokens\":80") != std::string::npos &&
                raw.find("\"cache_key\":\"prefix-abc\"") != std::string::npos,
            "telemetry keys were over-scrubbed in journal");
  }

  // Additional sensitive keys, savings rollups, streaming export, retry join active_request,
  // and non-unsigned checkpoint_delta.base rejection.
  {
    mk::Journal journal(directory, "", directory);
    journal.event("note",
                  {{"x_auth_token", "tok-xauth"},
                   {"private_token", "tok-priv"},
                   {"session_token", "tok-sess"},
                   {"oauth_token", "tok-oauth"},
                   {"signing_key", "key-sign"},
                   {"ssh_key", "key-ssh"}});
    auto raw = mk::read_file(journal.path);
    for (const char *secret : {"tok-xauth", "tok-priv", "tok-sess", "tok-oauth",
                               "key-sign", "key-ssh"})
      require(raw.find(secret) == std::string::npos,
              "extended sensitive_key leaked into journal");

    journal.event("usage",
                  {{"role", "review"},
                   {"model", "deepseek/deepseek-flash"},
                   {"usage",
                    {{"input", 1000},
                     {"output", 100},
                     {"cached", 600},
                     {"cost", 0.01},
                     {"estimated_savings_usd", 0.004}}}});
    auto st = journal.stats();
    auto near = [](double a, double b) { return (a > b ? a - b : b - a) < 1e-9; };
    require(near(st.value("savings", 0.0), 0.004) &&
                near(st.at("model_totals").at("deepseek/deepseek-flash").value("savings", 0.0), 0.004) &&
                near(st.at("provider_totals").at("deepseek").value("savings", 0.0), 0.004) &&
                near(st.at("services").at("review").value("savings", 0.0), 0.004),
            "estimated_savings_usd missing from totals/model/provider/service rollups");

    auto exp_path = directory / "streamed-export.jsonl";
    journal.export_log(exp_path);
    require(mk::read_file(exp_path) == mk::read_file(journal.path),
            "streaming export_log content mismatch");
    rejects([&] { journal.export_log(exp_path); },
            "export_log clobbered existing destination");

    // Stale active_request after retry join must redirect subsequent events to parent.
    journal.event("prompt", {{"id", "parent-req"}, {"text", "initial goal"}, {"goal", true}, {"goal_start", true}});
    journal.event("prompt", {{"id", "child-req"}, {"text", "continue"}, {"goal", true}, {"goal_start", false}, {"retry", false}});
    journal.event("retry", {{"id", "parent-req"}, {"mode", "join"}, {"joined", Json::array({"child-req"})}});
    journal.event("steering", {{"text", "after join steer"}});
    auto pending = journal.pending_requests();
    bool found_parent = false;
    for (const auto &req : pending)
      if (req.at("id") == "parent-req" &&
          req.at("text").get<std::string>().find("after join steer") != std::string::npos)
        found_parent = true;
    require(found_parent, "events after retry join were dropped due to stale active_request");
  }
  {
    auto bad = "mk-" + mk::random_id();
    auto bad_path = directory / (bad + ".jsonl");
    auto bad_row = [&](const char *type, Json data) {
      return Json{{"v", 1}, {"session", bad}, {"type", type}, {"data", data}}.dump() + "\n";
    };
    mk::save(bad_path,
             bad_row("start", {{"cwd", directory.string()}}) +
                 bad_row("checkpoint", {{"messages", messages}}) +
                 bad_row("checkpoint_delta", {{"base", "not-a-number"}, {"messages", messages}}));
    rejects([&] { mk::Journal j(directory, bad, directory); },
            "non-unsigned checkpoint_delta.base accepted");
  }
  {
    mk::Journal j(directory, "", directory);
    const std::string sid = j.id;
    j.event("prompt", {{"id", "p1"}, {"text", "real last request"}});
    j.event("summary", {{"request", "real last request"}});
    j.checkpoint(messages, true);
    j.event("tool",
            {{"id", "t1"},
             {"role", "main"},
             {"result",
              {{"stdout",
                "{\"type\":\"prompt\",\"data\":{\"text\":\"spoofed\"}},"
                "\"request_complete\":false,"}}}});
    bool found = false;
    for (const auto &p : mk::session_previews(directory)) {
      if (p.id == sid) {
        found = true;
        require(p.request == "real last request" && !p.pending,
                "last_request misparsed embedded type/request_complete in data");
      }
    }
    require(found, "session_previews missed journal for last_request test");
  }
  // >512 KiB truncated checkpoint tail ending with "}" (no trailing comma).
  {
    const std::string sid_closed = "mk-" + mk::random_id();
    const auto path_closed = directory / (sid_closed + ".jsonl");
    const std::string pad(600 * 1024, 'z');
    std::string log_closed =
        Json{{"v", 1},
             {"session", sid_closed},
             {"type", "start"},
             {"data", {{"cwd", directory.string()}}}}
            .dump() +
        "\n" +
        Json{{"v", 1},
             {"session", sid_closed},
             {"type", "summary"},
             {"data", {{"request", "large tail done"}}}}
            .dump() +
        "\n" + "{\"v\":1,\"session\":\"" + sid_closed +
        "\",\"data\":{\"messages\":[\"" + pad +
        "\"]},\"type\":\"checkpoint\",\"request_complete\":true,"
        "\"open_requests\":0}\n";
    mk::save(path_closed, log_closed);

    const std::string sid_open = "mk-" + mk::random_id();
    const auto path_open = directory / (sid_open + ".jsonl");
    std::string log_open =
        Json{{"v", 1},
             {"session", sid_open},
             {"type", "start"},
             {"data", {{"cwd", directory.string()}}}}
            .dump() +
        "\n" +
        Json{{"v", 1},
             {"session", sid_open},
             {"type", "prompt"},
             {"data", {{"id", "p1"}, {"text", "large tail open"}}}}
            .dump() +
        "\n" +
        Json{{"v", 1},
             {"session", sid_open},
             {"type", "summary"},
             {"data", {{"request", "large tail open"}}}}
            .dump() +
        "\n" + "{\"v\":1,\"session\":\"" + sid_open +
        "\",\"data\":{\"messages\":[\"" + pad +
        "\"]},\"type\":\"checkpoint\",\"request_complete\":false}\n";
    mk::save(path_open, log_open);

    bool found_closed = false;
    bool found_open = false;
    for (const auto &p : mk::session_previews(directory)) {
      if (p.id == sid_closed) {
        found_closed = true;
        require(!p.pending && p.request == "large tail done",
                "truncated >512 KiB checkpoint ending with open_requests:0} "
                "misclassified as pending");
      } else if (p.id == sid_open) {
        found_open = true;
        require(p.pending && p.request == "large tail open",
                "truncated >512 KiB checkpoint ending with "
                "request_complete:false} misclassified as complete");
      }
    }
    require(found_closed && found_open,
            "session_previews missed large checkpoint tail journals");
  }
  // Malformed retry/tool/edit_result records must not crash Journal::fold.
  {
    const std::string sid = "mk-" + mk::random_id();
    const auto path = directory / (sid + ".jsonl");
    std::string raw =
        Json{{"v", 1}, {"session", sid}, {"type", "start"},
             {"data", {{"cwd", directory.string()}}}}.dump() + "\n" +
        Json{{"v", 1}, {"session", sid}, {"type", "prompt"},
             {"data", {{"id", "p1"}, {"text", "recover"}}}}.dump() + "\n" +
        Json{{"v", 1}, {"session", sid}, {"type", "retry"},
             {"data", {{"id", "p1"}, {"joined", "not-an-array"}}}}.dump() + "\n" +
        Json{{"v", 1}, {"session", sid}, {"type", "retry"},
             {"data", {{"id", "p1"}, {"joined", Json::array({123, nullptr, "nope"})}}}}.dump() + "\n" +
        Json{{"v", 1}, {"session", sid}, {"type", "retry"},
             {"data", {{"joined", Json::array({"nope"})}}}}.dump() + "\n" +
        Json{{"v", 1}, {"session", sid}, {"type", "call"},
             {"data", {{"id", "c1"}, {"role", "main"},
                       {"call", {{"name", "mcp_call"}, {"args", "bad"}}}}}}.dump() + "\n" +
        Json{{"v", 1}, {"session", sid}, {"type", "tool"},
             {"data", {{"id", 42}, {"role", "main"}, {"tool", "mcp_call"}}}}.dump() + "\n" +
        Json{{"v", 1}, {"session", sid}, {"type", "tool"},
             {"data", {{"id", "c1"}, {"role", "main"}, {"tool", "mcp_call"},
                       {"result", {{"ok", true}}}}}}.dump() + "\n" +
        Json{{"v", 1}, {"session", sid}, {"type", "edit_intent"},
             {"data", {{"snapshot", "s1"}, {"paths", Json::array({"ok.txt"})}}}}.dump() + "\n" +
        Json{{"v", 1}, {"session", sid}, {"type", "edit_result"},
             {"data", {{"snapshot", "s1"}, {"applied", "not-an-array"}}}}.dump() + "\n" +
        Json{{"v", 1}, {"session", sid}, {"type", "edit_result"},
             {"data", {{"snapshot", "s1"}, {"applied", Json::array({99, "ok.txt"})}}}}.dump() + "\n";
    mk::save(path, raw);
    mk::Journal loaded(directory, sid, directory);
    auto pending = loaded.pending_requests();
    require(pending.size() == 1 &&
                pending.front().at("paths") == Json::array({"ok.txt"}),
            "malformed Journal::fold records broke valid edit_result recovery");
  }
  // Failure delta-encoding in Evidence::save() and backward-compatible fold().
  {
    std::string sid;
    std::vector<Json> ev_events;
    {
      mk::Journal journal(directory, "", directory);
      sid = journal.id;
      journal.event("prompt", {{"id", "req-delta"}, {"text", "delta test"}});
      mk::Evidence ev(journal);
      ev.record("f1", "main", "mcp_call",
                {{"server", "s"}, {"tool", "t1"}, {"args", Json::object()}},
                {{"status", "failed"}, {"reason", "exit 1"}}, 0, Json::object());
      ev.record("f_exp", "main", "shell", {{"command", "false"}},
                {{"status", "failed"}, {"reason", "exit 1"}}, 0, Json::object());
      ev.record("f2", "main", "mcp_call",
                {{"server", "s"}, {"tool", "t2"}, {"args", Json::object()}},
                {{"status", "failed"}, {"reason", "exit 2"}}, 0, Json::object());
      ev.resolve("f1", "fixed f1");
      std::istringstream in(mk::read_file(journal.path));
      for (std::string line; std::getline(in, line);) {
        if (line.empty())
          continue;
        auto row = Json::parse(line);
        if (row.at("type") == "evidence")
          ev_events.push_back(row.at("data"));
      }
    }
    require(ev_events.size() == 4, "expected 4 evidence events");
    require(ev_events[0].contains("failures") &&
                !ev_events[0].contains("failures_added") &&
                ev_events[0].at("failures").contains("f1"),
            "first evidence event should emit full failures");
    require(!ev_events[1].contains("failures") &&
                !ev_events[1].contains("failures_added") &&
                !ev_events[1].contains("failures_removed"),
            "exploratory shell failure should not emit delta failure");
    require(!ev_events[2].contains("failures") &&
                ev_events[2].at("failures_added").contains("f2") &&
                !ev_events[2].at("failures_added").contains("f1") &&
                !ev_events[2].at("failures_added").contains("f_exp"),
            "third evidence event should delta-encode added failure");
    require(!ev_events[3].contains("failures") &&
                ev_events[3].at("failures_removed") == Json::array({"f1"}),
            "fourth evidence event should delta-encode removed failure");
    mk::Journal reopened(directory, sid, directory);
    auto fails = reopened.pending_requests().front().at("evidence").at("failures");
    require(!fails.contains("f1") && fails.contains("f2") &&
                !fails.contains("f_exp"),
            "folded delta failures mismatch");
    auto insight_fails = reopened.insights("failures");
    require(insight_fails.is_object() && !insight_fails.contains("f1") &&
                insight_fails.contains("f2") && !insight_fails.contains("f_exp"),
            "supervision insights delta failures mismatch");
  }
  {
    const std::string sid = "mk-" + mk::random_id();
    const auto path = directory / (sid + ".jsonl");
    std::string raw =
        Json{{"v", 1}, {"session", sid}, {"type", "start"},
             {"data", {{"cwd", directory.string()}}}}.dump() + "\n" +
        Json{{"v", 1}, {"session", sid}, {"type", "prompt"},
             {"data", {{"id", "req-leg"}, {"text", "legacy"}}}}.dump() + "\n" +
        Json{{"v", 1}, {"session", sid}, {"type", "evidence"},
             {"data", {{"revision", 1}, {"failures", {{"old", {{"tool", "shell"}}}}}}}}.dump() + "\n" +
        Json{{"v", 1}, {"session", sid}, {"type", "evidence"},
             {"data", {{"revision", 2},
                       {"failures_added", {{"new", {{"tool", "shell"}}}}},
                       {"failures_removed", Json::array({"old"})}}}}.dump() + "\n";
    mk::save(path, raw);
    mk::Journal reopened(directory, sid, directory);
    auto fails = reopened.pending_requests().front().at("evidence").at("failures");
    require(!fails.contains("old") && fails.contains("new"),
            "legacy full failures + delta replay failed");
  }
  // Target-based auto-clear on edit success and passing shell check.
  {
    auto prev_cwd = std::filesystem::current_path();
    std::filesystem::current_path(directory);
    struct RestoreCwd {
      std::filesystem::path p;
      ~RestoreCwd() { std::filesystem::current_path(p); }
    } restore_cwd{prev_cwd};
    mk::Journal j(directory, "", directory);
    j.event("prompt", {{"id", "req-autoclear"}, {"text", "auto clear"}});
    mk::Evidence ev(j);
    ev.record("ef1", "main", "edit",
              Json{{"changes", Json::array({{{"path", "a.js"}}})}},
              Json{{"status", "failed"}, {"reason", "before text missing"}}, 0,
              Json::object());
    require(ev.has_failure("ef1"), "edit failure not recorded");
    ev.record("eok1", "main", "edit",
              Json{{"changes", Json::array({{{"path", "a.js"}}})}},
              Json{{"status", "ok"}, {"applied", Json::array({"a.js"})}}, 0,
              Json::object());
    require(!ev.has_failure("ef1"),
            "successful edit on same target did not auto-clear prior edit failure");
    mk::save(directory / "chk_ok.txt", "ok\n", true);
    ev.changed(Json::array({"chk_ok.txt"}));
    auto crev = ev.version();
    ev.record("sf1", "main", "shell",
              Json{{"command", "grep -q nope chk_ok.txt"},
                   {"checks", Json::array({"chk_ok.txt"})}},
              Json{{"status", "failed"}, {"code", 1}, {"reason", "exit 1"}},
              crev, Json::object());
    require(ev.has_failure("sf1"), "declared check failure not recorded");
    auto before_stamps =
        ev.start_check(Json{{"command", "grep -q ok chk_ok.txt"},
                            {"checks", Json::array({"chk_ok.txt"})}});
    ev.record("sok1", "main", "shell",
              Json{{"command", "grep -q ok chk_ok.txt"},
                   {"checks", Json::array({"chk_ok.txt"})}},
              Json{{"status", "ok"}, {"code", 0}}, crev, before_stamps);
    require(!ev.has_failure("sf1"),
            "passing check on same target did not auto-clear prior shell check failure");
  }
  // Trailing session_title must not mask checkpoint completion status.
  {
    const Json messages = Json::array({{{"role", "user"}, {"content", "hi"}}});
    mk::Journal finished(directory, "", directory);
    const std::string done_id = finished.id;
    finished.event("prompt", {{"id", "p_done"}, {"text", "done request"}});
    finished.checkpoint(messages, true);
    finished.event("session_title",
                   {{"title", "Finished Title"}, {"source", "user"}});

    mk::Journal active(directory, "", directory);
    const std::string open_id = active.id;
    active.event("prompt", {{"id", "p_open"}, {"text", "open request"}});
    active.checkpoint(messages, false);
    active.event("session_title",
                 {{"title", "Unfinished Title"}, {"source", "user"}});

    mk::Journal untitled_empty(directory, "", directory);
    const std::string empty_id = untitled_empty.id;
    untitled_empty.event("session_title",
                         {{"title", "Empty Renamed"}, {"source", "user"}});

    bool saw_done = false, saw_open = false, saw_empty = false;
    for (const auto &p : mk::session_previews(directory)) {
      if (p.id == done_id) {
        saw_done = true;
        require(p.request == "Finished Title" && !p.pending,
                "session_title after complete checkpoint marked session unfinished");
      } else if (p.id == open_id) {
        saw_open = true;
        require(p.request == "Unfinished Title" && p.pending,
                "session_title after incomplete checkpoint cleared unfinished status");
      } else if (p.id == empty_id) {
        saw_empty = true;
        require(p.request == "Empty Renamed" && !p.pending,
                "session_title on empty session reported wrong preview or status");
      }
    }
    require(saw_done && saw_open && saw_empty,
            "session_previews missed session_title regression journals");

    const std::string listing = mk::session_list(directory);
    std::string prev_line;
    for (std::istringstream in(listing); in;) {
      std::string line;
      if (!std::getline(in, line))
        break;
      if (line.find(done_id) != std::string::npos)
        require(prev_line.find("unfinished") == std::string::npos &&
                    prev_line.find("Finished Title") != std::string::npos,
                "session_list marked titled completed session unfinished");
      if (line.find(open_id) != std::string::npos)
        require(prev_line.find("unfinished") != std::string::npos &&
                    prev_line.find("Unfinished Title") != std::string::npos,
                "session_list omitted unfinished marker for titled open session");
      prev_line = std::move(line);
    }
  }
}
