#include "actions.hpp"
#include "antigravity.hpp"
#include "context.hpp"
#include "mcp.hpp"
#include "repository.hpp"
#include "state.hpp"
#include "terminal.hpp"
#include <fstream>
#include <iostream>
#include <sys/stat.h>
#include <unistd.h>
using namespace mk;
using namespace std;
void test_background(), test_diagnostics(), test_delegation(), test_catalog(),
    test_ranking(), test_intelligence(), test_faults(), test_inspect(),
    test_provider(), test_engine(), test_actions(), test_mcp(), test_index(),
    test_bridge(), test_web(), test_reliability(), test_journal(),
    test_limits(), test_resume_evidence(), test_turn_boundaries();
void test_goal_continuation(), test_publication_recovery(), test_miniswe(),
    test_mini_features(), test_loop_regressions();
void test_harness_ext_core(), test_harness_ext_turns();
int fixture_cli(int, char **), fixture_mcp();
namespace {
void expect(bool v, const char *what) {
  if (!v)
    throw runtime_error(what);
}
template <class F> void rejects(F f) {
  try {
    f();
  } catch (const exception &) {
    return;
  }
  throw runtime_error("Expected rejection");
}
void repository_patch() {
  string name = "/tmp/makorin-git-XXXXXX";
  if (!mkdtemp(name.data()))
    throw runtime_error("mkdtemp failed");
  fs::path dir = name;
  struct Cleanup {
    fs::path p;
    ~Cleanup() {
      error_code e;
      fs::remove_all(p, e);
    }
  } cleanup{dir};
  auto git = [&](vector<string> args) {
    args.insert(args.begin(), {"/usr/bin/git", "-C", dir.string()});
    auto r = run(args, "", 10, 65536);
    if (r.code)
      throw runtime_error("fixture git failed: " + r.err);
  };
  git({"init", "-q"});
  git({"config", "user.name", "Test"});
  git({"config", "user.email", "test@example.invalid"});
  ofstream(dir / "helper") << "#!/bin/sh\ntouch '"
                           << (dir / "executed").string() << "'\n";
  fs::permissions(dir / "helper", fs::perms::owner_all);
  git({"config", "diff.fixture.command", (dir / "helper").string()});
  ofstream(dir / ".gitattributes") << "ordinary.txt diff=fixture\n";
  ofstream(dir / "ordinary.txt") << "original\n";
  ofstream(dir / ".env") << "original private\n";
  git({"add", "-f", "--", "ordinary.txt", ".env"});
  git({"commit", "-qm", "fixture"});
  ofstream(dir / "ordinary.txt") << "staged change\n";
  ofstream(dir / ".env") << "private marker\n";
  git({"add", "--", "ordinary.txt", ".env"});
  ofstream(dir / "ordinary.txt") << "unstaged change\n";
  auto unstaged = repository(dir, "patch");
  auto staged = repository(dir, "staged-patch");
  expect(unstaged.at("stdout").get<string>().find("unstaged change") !=
             string::npos,
         "unstaged patch missing");
  expect(!fs::exists(dir / "executed"), "external diff helper executed");
  auto text = staged.at("stdout").get<string>();
  expect(text.find("staged change") != string::npos &&
             text.find("private marker") == string::npos &&
             text.find(".env") == string::npos,
         "staged patch or protected path handling");
  expect(repository(dir, "patch", "ordinary.txt")["stdout"] ==
             unstaged["stdout"],
         "file filter");
  rejects([&] { repository(dir, "patch", ".env"); });
  rejects([&] { repository(dir, "patch", "../ordinary.txt"); });
  expect(repository(dir, "diff")["stdout"].get<string>().find(
             "unstaged change") == string::npos,
         "existing stat view changed");
  ofstream(dir / "caf\u00e9.txt") << "text\n";
  expect(repository(dir, "status")["stdout"].get<string>().find(
             "caf\u00e9.txt") != string::npos,
         "status quoted a UTF-8 path");
  fs::remove(dir / "caf\u00e9.txt");
  ofstream(dir / "ordinary.txt") << string(100000, 'a') << '\n';
  auto bounded = repository(dir, "patch");
  expect(bounded["stdout"].get<string>().size() <= 65536 &&
             bounded["stderr"].get<string>().find("truncated") != string::npos,
         "patch output bound");
  git({"remote", "add", "origin", "git@github.com:example/test.git"});
  auto head = trim(
      run({"/usr/bin/git", "-C", dir.string(), "rev-parse", "HEAD"}, "", 4, 100)
          .out);
  auto equal = [&](const string &url, const string &ref) {
    expect(url == "git@github.com:example/test.git" &&
               ref.starts_with("refs/heads/"),
           "wrong remote lookup");
    return Result{0, head + "\t" + ref + "\n", ""};
  };
  auto dirty = verify_repository(dir, equal);
  expect(dirty["head_matches"] == true && dirty["worktree_clean"] == false &&
             dirty["verified"] == false,
         "dirty checkout reported verified");
  expect(repository(dir, "diff", "ordinary.txt")
                 .at("stdout")
                 .get<string>()
                 .find("ordinary.txt") != string::npos,
         "scoped diff stat missing");
  rejects([&] { repository(dir, "diff", ".env"); });
  fs::create_directory(dir / "folder");
  ofstream(dir / "folder/file.txt") << "example";
  git({"add", "-f", "--", "folder/file.txt"});
  expect(repository(dir, "staged-patch", "folder")["stdout"].get<string>().find(
             "+example") != string::npos,
         "directory patch hidden");
  expect(repository(dir, "staged-patch", "folder/")["stdout"]
                 .get<string>()
                 .find("+example") != string::npos,
         "trailing slash directory patch hidden");
  expect(repository(dir, "staged-patch", "folder///")["stdout"]
                 .get<string>()
                 .find("+example") != string::npos,
         "multiple trailing slashes directory patch hidden");
  for (const char *bad : {"/", "./", "../", ".env/"})
    rejects([&] { repository(dir, "patch", bad); });
  git({"add", "-Af", "--", "."});
  git({"commit", "-qm", "updated fixture"});
  auto moved = verify_repository(dir, equal);
  expect(moved["worktree_clean"] == true && moved["head_matches"] == false &&
             moved["verified"] == false,
         "old remote tip reported verified");
  head = moved.at("local_head");
  expect(verify_repository(dir, equal)["verified"] == true,
         "clean matched commit did not verify");
  auto offline = verify_repository(
      dir, [](auto, auto) { return Result{128, "", "offline"}; });
  expect(offline["code"] != 0 && offline["head_matches"].is_null() &&
             offline["verified"] == false,
         "lookup failure reused an earlier match");
  auto raced =
      verify_repository(dir, [&](const string &url, const string &ref) {
        ofstream(dir / "unexpected") << "changed";
        return equal(url, ref);
      });
  expect(raced["code"] != 0 && raced["verified"] == false,
         "checkout changed during verify");
  // Use a real bare remote for the wire operation. The only substitution
  // below is the network destination, after the GitHub origin check.
  auto bare = (dir / ".git" / "fixture.git").string();
  git({"init", "-q", "--bare", bare});
  auto ref = "refs/heads/" + moved.at("branch").get<string>();
  git({"push", "-q", bare, "HEAD:" + ref});
  auto remote = [&](const string &url, const string &branch) {
    expect(url == "git@github.com:example/test.git" && branch == ref,
           "publication changed destination");
    return run({"/usr/bin/git", "ls-remote", "--refs", bare, branch}, "", 5,
               2048);
  };
  Json files = {
      {"folder/file.txt", {{"before", "example"}, {"after", "changed"}}},
      {"new file", {{"before", nullptr}, {"after", "new"}}}};
  ofstream(dir / "folder/file.txt") << "changed";
  ofstream(dir / "new file") << "new";
  int approvals = 0, writes = 0, pushes = 0;
  Json saved;
  auto approve = [&](const Json &plan) {
    expect(plan.at("paths").size() == 2 &&
               plan.at("repository") == "example/test",
           "approval omitted files or repository");
    ++approvals;
  };
  auto commit = [&](const Json &plan) {
    ++writes;
    saved = plan;
  };
  auto push = [&](const fs::path &root, const string &url, const string &branch,
                  const string &commit) {
    expect(url == "git@github.com:example/test.git" && branch == ref &&
               saved.at("commit") == commit,
           "push was not pinned to the plan");
    if (++pushes == 1)
      return Result{128, "", "offline"};
    return push_tip(root, bare, branch, commit);
  };
  auto publish = [&](const PublishGate &gate) {
    return publish_repository(dir, files, "Fix fixtures", gate, commit, saved,
                              remote, push);
  };
  git({"add", "--", "unexpected"});
  rejects([&] { publish(approve); });
  git({"restore", "--staged", "--", "unexpected"});
  rejects([&] { publish([](auto &) { throw runtime_error("declined"); }); });
  rejects([&] {
    publish([&](auto &) {
      git({"remote", "set-url", "origin", "git@github.com:other/name.git"});
    });
  });
  git({"remote", "set-url", "origin", "git@github.com:example/test.git"});
  rejects([&] {
    publish([&](auto &) { ofstream(dir / "new file") << "external"; });
  });
  ofstream(dir / "new file") << "new";
  expect(!approvals && !pushes && !writes &&
             verify_repository(dir, remote).at("head_matches") == true,
         "unapproved or stale proposal changed Git history");
  auto failed = publish(approve);
  expect(failed.at("published") == false && failed.at("code") != 0 &&
             writes == 1 && pushes == 1,
         "failed push lost its local commit");
  auto delivered = publish(approve);
  if (!delivered.value("published", false))
    throw runtime_error("isolated push failed: " + delivered.dump());
  expect(delivered.at("head_matches") == true && !delivered.at("verified") &&
             read_file(dir / "unexpected") == "changed" &&
             repository(dir, "status")
                     .at("stdout")
                     .get<string>()
                     .find("? unexpected") != string::npos,
         "unrelated work overwritten or included in the push");
  expect(publish(approve).at("reconciled") == true && approvals == 2 &&
             pushes == 2 && writes == 1,
         "recovery repeated a confirmed push");
  // A recovered proposal still needs approval and a matching remote tip.
  saved = nullptr;
  auto file = dir / "folder/file.txt";
  auto mode =
      workspace_stamp(dir, "folder/file.txt").at(3).get<unsigned>() & 0777;
  ofstream(file) << "recovered";
  files = {{"folder/file.txt",
            {{"before", "changed"},
             {"after", "recovered"},
             {"recovered_mode", mode}}}};
  rejects([&] { publish([&](auto &) { chmod(file.c_str(), mode ^ 0100); }); });
  chmod(file.c_str(), mode);
  expect(pushes == 2 && writes == 1, "mode changed during approval");
  // A matching worktree must not reverse a concurrent mode-only commit.
  chmod(file.c_str(), mode ^ 0100);
  files["folder/file.txt"]["recovered_mode"] = mode ^ 0100;
  rejects([&] { publish([](auto &) {}); });
  chmod(file.c_str(), mode);
  files["folder/file.txt"]["recovered_mode"] = mode;
  expect(pushes == 2 && writes == 1, "recovery ignored the Git mode");
  bool seen = false;
  auto recovered = publish([&](const Json &plan) {
    seen = plan.at("recovered") == Json::array({"folder/file.txt"}) &&
           plan.at("paths") == plan.at("recovered");
  });
  expect(seen && recovered.at("published") && recovered.at("head_matches") &&
             pushes == 3 && writes == 2 &&
             read_file(dir / "unexpected") == "changed",
         "recovered publication omitted approval scope or remote evidence");
  // Failed git commit --only must roll back intent-to-add on newly created files.
  saved = nullptr;
  ofstream(dir / "rollback.txt") << "pending";
  files = {{"rollback.txt", {{"before", nullptr}, {"after", "pending"}}}};
  git({"config", "commit.gpgsign", "true"});
  git({"config", "gpg.program", "/bin/false"});
  rejects([&] { publish([](auto &) {}); });
  git({"config", "--unset", "commit.gpgsign"});
  git({"config", "--unset", "gpg.program"});
  {
    auto st = repository(dir, "status").at("stdout").get<string>();
    expect(st.find("1 .A ") == string::npos &&
               st.find("? rollback.txt") != string::npos,
           "failed publish left intent-to-add entry in git index");
  }
  fs::remove(dir / "rollback.txt");
  git({"remote", "set-url", "origin", "file:///tmp/other"});
  expect(verify_repository(dir, equal)["code"] != 0,
         "non-GitHub origin reached transport");
}
void journal() {
  const Json active = {
      {"model_requests", 2}, {"rounds", 1}, {"tools", 1}, {"turns", 1}};
  expect(meter(active).starts_with("2 calls · 1 receipt   ") &&
             usage_table(active).find("1 usage receipt\n") != string::npos,
         "live counters must distinguish requests and singular receipts");
  string name = "/tmp/makorin-tests-XXXXXX";
  if (!mkdtemp(name.data()))
    throw runtime_error("mkdtemp failed");
  fs::path dir = name;
  struct Cleanup {
    fs::path p;
    ~Cleanup() {
      error_code e;
      fs::remove_all(p, e);
    }
  } temp{dir};
  string id;
  Json before;
  {
    Journal j(dir, "", dir);
    id = j.id;
    rejects([&] { Journal duplicate(dir, id, dir); });
    j.event("models", {{"model", "chatgpt/default"}});
    j.event(
        "usage",
        {{"model", "chatgpt/default"},
         {"role", "main"},
         {"usage",
          {{"input", 100}, {"cached", 70}, {"output", 5}, {"cost", nullptr}}}});
    j.event("models", {{"model", "ollama/local"}});
    j.event("usage",
            {{"model", "ollama/local"},
             {"role", "main"},
             {"usage",
              {{"input", 110}, {"cached", 55}, {"output", 10}, {"cost", 0}}}});
    j.event("checkpoint",
            {{"messages",
              Json::array({{{"role", "user"}, {"content", "older"}}})}});
    j.event("note",
            {{"text", "sk-abcdefghijklmnop"}, {"password", "fixture-only"}});
    j.event("prompt", {{"text", "keep pending"}, {"goal", true}});
    before = j.stats();
    expect(before["cached"] == 125 && before["rounds"] == 2 &&
               before["subscription_calls"] == 1 && before["cost_unknown"] == 1,
           "usage fold");
    expect(usage_table(before).find("ollama/local") != string::npos,
           "usage by model");
    j.export_log(dir / "copy");
    rejects([&] { j.export_log(dir / "copy"); });
    auto copy = read_file(dir / "copy");
    expect(copy.find("fixture-only") == string::npos &&
               copy.find("abcdefghijklmnop") == string::npos,
           "secret leak");
    struct stat st{};
    expect(stat((dir / "copy").c_str(), &st) == 0 && (st.st_mode & 077) == 0,
           "unsafe export");
    ofstream(j.path, ios::app) << "{\"torn";
  }
  {
    Journal resumed(dir, id, dir);
    expect(resumed.pending_goal && resumed.pending == "keep pending" &&
               resumed.history.at(0).at("content") == "older" &&
               resumed.models.at("model") == "ollama/local",
           "resume state");
    expect(resumed.stats() == before, "resume changed totals");
    expect(read_file(resumed.path).find("\"torn") == string::npos,
           "tail recovery");
  }
  // Old journals start with full checkpoints. New turns append only changed
  // messages, including after a restart. A rewritten prefix forces a reset.
  {
    Journal j(dir, id, dir);
    auto next = j.history;
    next.push_back({{"role", "assistant"}, {"content", "delta answer"}});
    j.checkpoint(next);
    expect(!j.pending_goal && j.pending.empty() && j.history == next,
           "delta did not complete pending goal");
    expect(read_file(j.path).find("checkpoint_delta") != string::npos,
           "delta missing");
    j.event("tool", {{"id", "call-42"}, {"result", "compile-error"}});
    j.event("note", {{"text", "remember the fix"}});
    j.event("command", {{"name", "/history"}, {"argument", "compile-error"}});
    auto notes = j.recall("", 4096, Recall::notes);
    auto history = j.recall("", 4096, Recall::history);
    expect(notes.find("remember the fix") != string::npos &&
               notes.find("call-42") == string::npos,
           "notes mixed with tool outputs");
    expect(history.find("compile-error") != string::npos &&
               history.find("/history") == string::npos,
           "empty history lookup omitted receipts or included itself");
    ofstream(j.path, ios::app) << "{\"type\":\"checkpoint_delta\"";
  }
  {
    Journal j(dir, id, dir);
    expect(j.history.size() == 2 && j.history[0]["content"] == "older" &&
               j.history[1]["content"] == "delta answer" && j.pending.empty(),
           "delta replay after torn append");
    j.checkpoint(
        Json::array({{{"role", "system"}, {"content", "replacement"}}}));
    j.event("prompt",
            {{"text", "unfinished task\n" + string(120, 'x') + "\nnext line"}});
    auto listing = session_list(dir);
    expect(listing.find("unfinished task") != string::npos &&
               count(listing.begin(), listing.end(), '\n') == 2,
           "multiline or missing preview");
  }
  {
    Journal j(dir, id, dir);
    expect(j.history.size() == 1 && j.history[0]["content"] == "replacement",
           "full checkpoint reset");
  }
  for (auto text : {"", "{\"type\":", "{}\n"}) {
    auto bad = dir / ("mk-" + random_id() + ".jsonl");
    save(bad, text);
    expect(sessions(dir) == Json::array({id}), "invalid session advertised");
  }
  {
    Journal mixed(dir, "", dir);
    mixed.event("usage",
                {{"role", "main"},
                 {"model", "chatgpt/default"},
                 {"usage", {{"input", 100}, {"cached", 60}, {"output", 3}}}});
    auto first = mixed.stats();
    expect(meter(first, "ollama/next").find("ctx —") != string::npos &&
               meter(first, "chatgpt/default").find("ctx 100") != string::npos,
           "stale model context shown after switch");
    mixed.event("usage", {{"role", "embedding"},
                          {"model", "ollama/vector"},
                          {"usage", {{"input", 300}, {"cost", 0.05}}}});
    mixed.event("tool", {{"tool", "shell"}, {"result", {{"code", 1}}}});
    mixed.event("tool",
                {{"tool", "mcp_call"}, {"result", {{"isError", true}}}});
    auto stats = mixed.stats();
    expect(stats.at("tool_failures") == 2 && stats.at("input") == 400 &&
               meter(stats).find("cache 60%*") != string::npos &&
               meter(stats).find("$0.05000 + ?") == string::npos,
           "unmeasured cache or subscription skewed rates");
  }
  expect(quota_line(
             {{"gemini", Json::array({"Weekly Limit Remaining\t73%",
                                      "Five Hour Limit Remaining\t80%"})}}) ==
             "Gemini 7d 73% left 5h 80% left",
         "subscription windows missing");
  expect(quota_line(
             {{"chatgpt",
               {{"primary", {{"windowDurationMins", 300}, {"usedPercent", 18}}},
                {"secondary",
                 {{"windowDurationMins", 10080}, {"usedPercent", 33}}}}},
              {"gemini", Json::array({"Weekly Limit Remaining\t98%",
                                      "Five Hour Limit Remaining\t97%"})},
              {"gemini_label", "Claude/GPT"},
              {"grok",
               {{"primary",
                 {{"windowDurationMins", 1440}, {"remainingPercent", 91}}}}}}) ==
             "ChatGPT 5h 82% left 7d 67% left   Claude/GPT 7d 98% left 5h 97% "
             "left   Grok 1d 91% left",
         "multi-subscription quota_line formatting failed");
  expect(quota_line({{"gemini",
                      Json::array({nullptr, "Weekly Limit Remaining\t150%"})},
                     {"chatgpt", {{"primary", {{"usedPercent", nullptr}}}}}})
                 .find("quota unavailable") != string::npos,
         "malformed quota displayed as available");
  {
    Journal large(dir, "", dir);
    large.event("prompt", {{"text", "interrupted fixture"}});
    large.event("tool", {{"result", string(750000, 'T')}});
    auto listing = session_list(dir);
    expect(listing.find("unfinished  interrupted fixture") != string::npos,
           "oversized tool hid pending request");
    large.event("summary", {{"request", "completed fixture"}});
    large.checkpoint(Json::array(
        {{{"role", "assistant"}, {"content", string(750000, 'A')}}}));
    listing = session_list(dir);
    expect(listing.find("completed fixture") != string::npos &&
               listing.find("interrupted fixture") == string::npos,
           "large checkpoint hid completed request");
  }
  auto corrupt = [&](string session, string type, Json data) {
    auto bad = "mk-" + random_id();
    {
      Journal j(dir, "", dir);
      bad = j.id;
      ofstream(j.path, ios::app)
          << Json{{"v", 1},
                  {"session", session.empty() ? bad : session},
                  {"type", type},
                  {"data", data}}
                 .dump()
          << "\n";
    }
    rejects([&] { Journal j(dir, bad, dir); });
  };
  corrupt(id, "note", {{"text", "foreign journal"}});
  corrupt("", "checkpoint_delta", {{"base", 0}, {"messages", Json::array()}});
  rejects([&] { Journal mismatch(dir, id, dir / "other"); });
  rejects([&] { Journal escape(dir, "../untrusted", dir); });
}
void runtime() {
  auto x = run({"sh", "-c", "printf err >&2; cat; exit 7"}, string(140000, 'A'),
               3, 512);
  expect(x.code == 7 && x.out.size() == 512 && x.err.starts_with("err") &&
             x.err.find("truncated") != string::npos,
         "bounded pipe multiplexing");
  for (const auto &prefix :
       {"Bearer ", "bearer\t", "sk-", "ghp_", "github_pat_"})
    expect(redact(string(prefix) + "abcdefgh") == "[redacted]",
           "token prefix delimiter missed");
  expect(redact(string(8192, 'd')) == string(8192, 'd'),
         "plain path content changed");
  expect(redact("Bearer " + string(100000, 'A')) == "[redacted]",
         "long token redaction");
  expect(redact("task-scheduler=sk-abcdefghijklmnop") ==
             "task-scheduler=[redacted]",
         "redaction corrupted source");
  auto timeout = run({"sleep", "4"}, "", 1, 8);
  expect(timeout.code == 124, "timeout");
  expect(safe("\033[2J").front() != '\033', "terminal escape");
  auto partial = agy_response(
      {{"status", "SUCCESS"}, {"response", R"({"text":"ok","calls":[]})"}});
  expect(partial["usage"]["input"].is_null() &&
             partial["usage"]["cached"].is_null(),
         "missing Antigravity metrics became zero or stopped completion");
  auto agy = agy_response({{"status", "SUCCESS"},
                           {"response", R"({"text":"ok","calls":[]})"},
                           {"usage",
                            {{"input_tokens", 21},
                             {"cache_read_tokens", 5},
                             {"output_tokens", 1}}}});
  expect(agy["text"] == "ok" && agy["usage"]["cached"] == 5 &&
             agy["usage"]["input"] == 26 && agy["usage"]["output"] == 1 &&
             agy["usage"]["input"].is_number_integer(),
         "agy receipt");
  auto agy_alias = agy_response({{"status", "SUCCESS"},
                                 {"response", R"({"text":"ok","calls":[]})"},
                                 {"usage",
                                  {{"input_tokens", 20},
                                   {"cache_read_tokens", 5},
                                   {"output_tokens", 3},
                                   {"thinking_tokens", 4},
                                   {"reasoning_tokens", 4},
                                   {"total_tokens", 27}}}});
  expect(agy_alias["usage"]["input"] == 20 &&
             agy_alias["usage"]["input"].is_number_integer(),
         "agy_response double-counted thinking/reasoning alias tokens");
  auto agy_not_inc = agy_response({{"status", "SUCCESS"},
                                   {"response", R"({"text":"ok","calls":[]})"},
                                   {"usage",
                                    {{"input_tokens", 20},
                                     {"cache_read_tokens", 5},
                                     {"output_tokens", 3},
                                     {"total_tokens", 35}}}});
  expect(agy_not_inc["usage"]["input"] == 25 &&
             agy_not_inc["usage"]["input"].is_number_integer(),
         "agy_response lost integer type when adding cached tokens");
  auto payload_bad_utf8 = agy_payload(
      Json::array({{{"role", "user"}, {"content", string("hi\xff!", 4)}}}),
      Json::array());
  expect(!payload_bad_utf8.empty(), "agy_payload threw on invalid UTF-8");
  auto ctx_msgs = Json::array(
      {{{"role", "system"}, {"content", "sys"}},
       {{"role", "tool"},
        {"content", "\"receipt_id\":\"1234567890123\xc3\xa9z\" end"}}});
  expect(valid_utf8(useful_context(ctx_msgs, ctx_msgs.size(), 512)),
         "useful_context split a UTF-8 character at receipt truncation");
  for (auto language :
       {std::string(), std::string("JSON"), std::string("json")}) {
    auto text =
        "```" + language + "\n" + R"({"text":"ok","calls":[]})" + "\n```";
    expect(agy_response({{"status", "SUCCESS"}, {"response", text}})["text"] ==
               "ok",
           "valid fenced Antigravity reply rejected");
    rejects([&] {
      agy_response({{"status", "SUCCESS"}, {"response", text + text}});
    });
  }
  rejects([] { agy_response({{"status", "ERROR"}}); });
  expect(resources().at("disk_total_mib") > 0, "disk metrics");
}
void mcp_hardening() {
  // Verify stdio MCP process survives a JSON-RPC application error response.
  string script = R"(
import json, sys
count = 0
for line in sys.stdin:
    req = json.loads(line)
    if 'id' not in req:
        continue
    m = req.get('method')
    if m == 'initialize':
        res = {'protocolVersion': '2025-03-26', 'capabilities': {}}
        print(json.dumps({'jsonrpc': '2.0', 'id': req['id'], 'result': res}), flush=True)
    elif m == 'tools/call':
        count += 1
        if count == 1:
            print(json.dumps({'jsonrpc': '2.0', 'id': req['id'], 'error': {'code': -32602, 'message': 'bad arg'}}), flush=True)
        else:
            print(json.dumps({'jsonrpc': '2.0', 'id': req['id'], 'result': {'count': count}}), flush=True)
)";
  Mcp mcp({{"srv", {{"command", "python3"}, {"args", Json::array({"-u", "-c", script})}}}});
  rejects([&] { mcp.call("srv", "ping", Json::object()); });
  auto ok = mcp.call("srv", "ping", Json::object());
  expect(ok.at("count") == 2, "MCP process restarted after JSON-RPC error");
  // Verify MCP HTTP URL validation via curl_url().
  Mcp bad_user({{"u", {{"url", "http://user@127.0.0.1:9/"}}}});
  rejects([&] { bad_user.list("u"); });
  Mcp bad_remote({{"r", {{"url", "http://example.com/mcp"}}}});
  rejects([&] { bad_remote.list("r"); });
}
} // namespace
int main(int argc, char **argv) {
  if (argc > 1 && std::string_view(argv[0]) == "/makorin-capture")
    return mk::capture_outputs(argc, argv);
  signal(SIGPIPE, SIG_IGN);
  // Isolate unit test suites from the developer's live ~/.config/makorin so
  // user config/directives never leak into hermetic contract tests.
  string isolated_xdg_tmpl = "/tmp/makorin-test-xdg-XXXXXX";
  fs::path isolated_xdg;
  if (mkdtemp(isolated_xdg_tmpl.data())) {
    isolated_xdg = isolated_xdg_tmpl;
    setenv("XDG_CONFIG_HOME", isolated_xdg.c_str(), 1);
  }
  struct CleanupXdg {
    fs::path p;
    ~CleanupXdg() {
      if (!p.empty()) {
        error_code e;
        fs::remove_all(p, e);
      }
    }
  } cleanup_xdg{isolated_xdg};
  string suite;
  if (argc == 3 && string_view(argv[1]) == "--suite") {
    suite = argv[2];
    if (suite.empty())
      return 2;
  } else if (argc > 1) {
    string mode = argv[1];
    if (mode == "--fixture-mcp")
      return fixture_mcp();
    return fixture_cli(argc, argv);
  }
  try {
    bool matched = false;
    using Case = pair<string, void (*)()>;
    auto run_suite = [&](const string &group, initializer_list<Case> cases) {
      // Keep --suite turns as the full historical group for local callers.
      if (!suite.empty() && group != suite &&
          !(suite == "turns" && group.starts_with("turns_")))
        return;
      matched = true;
      for (auto [name, fn] : cases) {
        cout << name << flush;
        fn();
        cout << "  passed\n";
      }
    };
    run_suite("core", {{"journal", journal},
                       {"recovery", test_journal},
                       {"runtime", runtime},
                       {"repository patch", repository_patch},
                       {"providers", test_provider},
                       {"diagnostics", test_diagnostics},
                       {"catalog", test_catalog},
                       {"delegation", test_delegation},
                       {"ranking", test_ranking},
                       {"intelligence", test_intelligence},
                       {"faults", test_faults},
                       {"inspection", test_inspect},
                       {"harness ext core", test_harness_ext_core}});
    run_suite("turns_execution", {{"engine", test_engine},
                                  {"background", test_background}});
    run_suite("turns_reliability", {{"reliability", test_reliability}});
    run_suite("turns_goals", {{"goal continuation", test_goal_continuation}});
    run_suite("turns_recovery", {{"limits", test_limits},
                                 {"turn boundaries", test_turn_boundaries},
                                 {"publication recovery", test_publication_recovery},
                                 {"resume evidence", test_resume_evidence},
                                 {"harness ext turns", test_harness_ext_turns}});
    run_suite("miniswe", {{"miniswe", test_miniswe}});
    run_suite("mini", {{"loop regressions", test_loop_regressions},
                       {"mini features", test_mini_features}});
    run_suite("integrations", {{"actions", test_actions},
                               {"mcp", test_mcp},
                               {"mcp hardening", mcp_hardening},
                               {"index", test_index},
                               {"bridge", test_bridge},
                               {"web", test_web}});
    if (!matched)
      return 2;
  } catch (const exception &e) {
    cerr << "  FAILED  " << e.what() << "\n";
    return 1;
  }
}
