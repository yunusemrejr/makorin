#include "workflow_review.hpp"
#include "accounting.hpp"
#include "actions.hpp"
#include "context.hpp"
#include "engine.hpp"
#include "evidence.hpp"
#include "jobs.hpp"
#include "lsp.hpp"
#include "router.hpp"
#include "runtime.hpp"
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <future>
#include <latch>
#include <optional>
#include <random>
#include <stdexcept>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>
namespace {
using mk::Json;
void check(bool ok, const char *message) {
  if (!ok)
    throw std::runtime_error(message);
}
struct Environment {
  std::filesystem::path cwd = std::filesystem::current_path();
  std::string path = "/tmp/makorin-faults-XXXXXX";
  std::vector<std::pair<std::string, std::optional<std::string>>> saved;
  Environment() {
    if (!mkdtemp(path.data()))
      throw std::runtime_error("mkdtemp failed");
    for (const char *name : {"HOME", "XDG_CONFIG_HOME", "XDG_STATE_HOME",
                             "XDG_RUNTIME_DIR", "YUNUSBRIDGE_DIR"}) {
      const char *old = getenv(name);
      saved.emplace_back(name,
                         old ? std::optional<std::string>(old) : std::nullopt);
      auto dir = path + "/" + name;
      std::filesystem::create_directories(dir);
      setenv(name, dir.c_str(), 1);
    }
    std::filesystem::create_directories(path + "/root");
    std::filesystem::create_directories(path + "/state");
    std::filesystem::current_path(path + "/root");
  }
  ~Environment() {
    mk::interrupted = 0;
    std::filesystem::current_path(cwd);
    for (const auto &[name, value] : saved)
      if (value)
        setenv(name.c_str(), value->c_str(), 1);
      else
        unsetenv(name.c_str());
    std::error_code ec;
    std::filesystem::remove_all(path, ec);
  }
};
Json config() {
  return {{"model", "chatgpt/default"}, {"sub_model", "ollama/tiny"},
          {"review_model", ""},         {"decision_model", ""},
          {"embedding_model", ""},      {"mcp", Json::object()},
          {"effort", "high"},           {"context_bytes", 30000},
          {"worker_adaptive", false}};
}
Json answer(const std::string &text) {
  return {
      {"text", text},
      {"message", {{"role", "assistant"}, {"content", text}}},
      {"calls", Json::array()},
      {"usage", {{"input", 10}, {"output", 2}, {"cached", 1}, {"cost", 0}}}};
}
Json invoke(const std::string &name, const Json &args) {
  auto result = answer("");
  result["calls"] =
      Json::array({{{"id", "call-one"}, {"name", name}, {"args", args}}});
  result["message"] = {
      {"role", "assistant"},
      {"content", nullptr},
      {"tool_calls",
       Json::array(
           {{{"id", "call-one"},
             {"type", "function"},
             {"function", {{"name", name}, {"arguments", args.dump()}}}}})}};
  return result;
}
} // namespace
void test_faults() {
  Environment env;
  auto root = std::filesystem::current_path();
  auto state = std::filesystem::path(env.path) / "state";

  // Fixed seed gives a reproducible mixture of actual normalized tool events.
  std::string seeded_id;
  int failures = 0;
  {
    mk::Journal j(state, "", root);
    seeded_id = j.id;
    std::mt19937 random(0x4d414b4f);
    j.event("prompt", {{"id", "seeded"}, {"text", "Inspect fixture events"}});
    for (int i = 0; i < 128; ++i) {
      bool bad = (random() % 5) == 0;
      Json args = {{"command", bad ? "false" : "true"}};
      Json result = {{"code", bad ? 1 : 0}};
      auto outcome = mk::tool_outcome("shell", args, result);
      if (bad)
        ++failures;
      j.event("tool", {{"id", "seed-" + std::to_string(i)},
                       {"role", "main"},
                       {"tool", "shell"},
                       {"result", result},
                       {"outcome", outcome}});
    }
    check(j.stats().at("tools") == 128 &&
              j.stats().at("tool_failures") == failures,
          "seeded tool totals incorrect");
  }
  {
    mk::Journal replay(state, seeded_id, root);
    check(replay.stats().at("tools") == 128 &&
              replay.stats().at("tool_failures") == failures,
          "seeded tool totals changed after replay");
  }

  // Invalid provider accounting cannot become a negative cost or cache hit.
  auto usage = mk::receipt(
      Json::object(), "ollama/test",
      {{"input", 10}, {"output", -2}, {"cached", 11}, {"cost", -1.0}});
  check(usage["input"] == 10 && usage["output"].is_null() &&
            usage["cached"].is_null() && usage["cost"].is_null(),
        "invalid usage accepted");
  check(usage["invalid_fields"].size() == 3,
        "invalid usage fields not recorded");

  // Competing edits both start from the same version: exactly one may publish.
  mk::save(root / "race.txt", "original");
  std::latch ready(2), release(1);
  auto edit = [&](std::string value) {
    ready.count_down();
    release.wait();
    try {
      auto result = mk::edit_workspace(root, state / "snapshots",
                                       Json::array({{{"path", "race.txt"},
                                                     {"before", "original"},
                                                     {"after", value},
                                                     {"whole_file", true}}}),
                                       true);
      return result.at("ok") == true;
    } catch (const std::exception &) {
      return false;
    }
  };
  auto a = std::async(std::launch::async, edit, "first"),
       b = std::async(std::launch::async, edit, "second");
  ready.wait();
  release.count_down();
  check(int(a.get()) + int(b.get()) == 1, "concurrent stale edit was accepted");
  auto published = mk::read_file(root / "race.txt");
  check(published == "first" || published == "second",
        "concurrent edit lost or corrupted content");
  {
    mk::Journal j(state, "", root);
    mk::Evidence evidence(j);
    evidence.changed(Json::array({"race.txt"}));
    Json args = {{"command", "test -s race.txt"}};
    auto stamp = evidence.start_check(args);
    auto version = evidence.version();
    // The actual test precedes an independent, same-size replacement.
    check(mk::run({"test", "-s", (root / "race.txt").string()}, "", 5, 1024)
                  .code == 0,
          "fixture check failed");
    mk::save(root / "race.txt", published == "first" ? "other" : "third!",
             true);
    evidence.record("stale-check", "main", "shell", args,
                    {{"status", "ok"}, {"code", 0}}, version, stamp);
    check(evidence.missing(), "stale verification cleared required evidence");
    check(!mk::valid_worker_check("echo tests passed",
                                  {{"status", "ok"}, {"code", 0}}),
          "echo counted as a real check");
  }

  // Lose the acknowledgement after the local write. Only the matching
  // operation may proceed, and even that one must check the saved file.
  for (const std::string mode :
       {"matched", "legacy", "wrong-id", "partial", "sync-error", "outside"}) {
    auto path = mode + ".txt";
    auto changes =
        Json::array({{{"path", path}, {"before", ""}, {"after", "saved"}}});
    if (mode == "partial")
      changes.push_back(
          {{"path", "other.txt"}, {"before", ""}, {"after", "other"}});
    std::string session;
    {
      mk::Journal j(state, "", root);
      session = j.id;
      j.event("prompt", {{"id", mode}, {"text", "Save the requested files"}});
      j.event("call",
              {{"id", "local"},
               {"role", "main"},
               {"call", {{"name", "edit"}, {"args", {{"changes", changes}}}}}});
      auto result =
          mk::edit_workspace(root, state / "snapshots", changes, false,
                             [&](const std::string &type, Json data) {
                               if (type != "edit_intent")
                                 return;
                               if (mode != "legacy")
                                 data["operation"] =
                                     mode == "wrong-id" ? "other" : "local";
                               j.event(type, data);
                             });
      check(result.at("ok") == true, "failed to prepare pending edit");
      if (mode == "partial")
        std::filesystem::remove(root / "other.txt");
      if (mode == "outside")
        mk::save(root / path, "outside work", true);
      if (mode == "sync-error") {
        result["ok"] = false;
        result["uncertain_paths"] = Json::array({path});
        j.event("edit_result", result);
      }
    }
    mk::Journal j(state, session, root);
    mk::Bridge bridge(j.id, root);
    int calls = 0;
    mk::Engine engine(
        j, bridge, config(), [](auto, auto) {},
        [&](auto &, auto &, auto &, auto &, auto &) {
          ++calls;
          return answer("Done");
        });
    auto result = engine.retry(mode);
    if (mode == "matched")
      check(calls > 0 && engine.incomplete() &&
                result.starts_with("Unverified") &&
                !j.pending_requests().empty(),
            "matched edit failed to resume or skipped fresh verification");
    else
      check(calls == 0 && result.starts_with("Unverified effects"),
            "uncertain edit was resumed without reconciliation");
    check(mk::read_file(root / path) ==
              (mode == "outside" ? "outside work" : "saved"),
          "retry overwrote the destination");
  }

  // Mixed applied + conflict snapshot after interrupted edit: /retry <id> resume
  // must keep the conflicted path in required verification paths so checking
  // only the applied path cannot hide the conflicted one.
  {
    auto changes = Json::array(
        {{{"path", "mix_ok.txt"}, {"before", ""}, {"after", "saved"}},
         {{"path", "mix_conflict.txt"}, {"before", ""}, {"after", "saved"}}});
    std::string session;
    {
      mk::Journal j(state, "", root);
      session = j.id;
      j.event("prompt",
              {{"id", "mixed-conflict"}, {"text", "Save both text files"}});
      j.event("call",
              {{"id", "local-mix"},
               {"role", "main"},
               {"call", {{"name", "edit"}, {"args", {{"changes", changes}}}}}});
      auto result =
          mk::edit_workspace(root, state / "snapshots", changes, false,
                             [&](const std::string &type, Json data) {
                               if (type == "edit_intent") {
                                 data["operation"] = "local-mix";
                                 j.event(type, data);
                               }
                             });
      check(result.at("ok") == true, "failed to prepare mixed conflict edit");
      mk::save(root / "mix_conflict.txt", "outside edit", true);
    }
    mk::Journal j(state, session, root);
    mk::Bridge bridge(j.id, root);
    int step = 0;
    mk::Engine engine(
        j, bridge, config(), [](auto, auto) {},
        [&](auto &, auto &, auto &, auto &, auto &) {
          if (step++ == 0)
            return invoke("shell",
                          {{"command", "test -s mix_ok.txt"},
                           {"checks", Json::array({"mix_ok.txt"})},
                           {"rationale", "Check applied file"}});
          return answer("Done");
        });
    auto paused = engine.retry("mixed-conflict");
    check(paused.starts_with("Unverified effects"),
          "mixed conflict did not pause before explicit resume");
    auto resumed = engine.retry("mixed-conflict resume");
    check(engine.incomplete() && resumed.starts_with("Unverified") &&
              resumed.find("mix_conflict.txt") != std::string::npos,
          "mixed applied+conflict resume dropped conflicted path verification");
    check(mk::read_file(root / "mix_conflict.txt") == "outside edit",
          "mixed conflict resume overwrote outside edit");
  }

  // A real pending external call is not repeated merely by repeated retries.
  {
    mk::Journal j(state, "", root);
    mk::Bridge bridge(j.id, root);
    j.event("prompt",
            {{"id", "unresolved"}, {"text", "Investigate pending operation"}});
    j.event("call",
            {{"id", "external"},
             {"role", "main"},
             {"call",
              {{"name", "mcp_call"},
               {"args", {{"server", "offline"}, {"tool", "effect"}}}}}});
    int calls = 0;
    mk::Engine engine(
        j, bridge, config(), [](auto, auto) {},
        [&](auto &, auto &, auto &, auto &, auto &) {
          ++calls;
          return answer("unexpected");
        });
    auto first = engine.retry("unresolved");
    auto second = engine.retry("unresolved");
    check(first.find("Unverified effects") != std::string::npos &&
              second.find("Unverified effects") != std::string::npos &&
              calls == 0 && j.pending_requests().size() == 1,
          "recovery retried uncertain external action");
  }

  // A disappeared model/transport leaves a recoverable request; a later
  // successful provider response must not create a second pending request.
  {
    mk::Journal j(state, "", root);
    mk::Bridge bridge(j.id, root);
    int calls = 0;
    mk::Engine engine(
        j, bridge, config(), [](auto, auto) {},
        [&](auto &, auto &, auto &, auto &, auto &) {
          if (++calls == 1)
            throw std::runtime_error("model unavailable");
          return answer("recovered");
        });
    bool failed = false;
    try {
      (void)engine.ask("Explain latency");
    } catch (const std::exception &e) {
      failed =
          std::string(e.what()).find("model unavailable") != std::string::npos;
    }
    check(failed && j.pending_requests().size() == 1,
          "provider interruption lost pending request");
    auto id = j.pending_requests().at(0).at("id").get<std::string>();
    check(engine.retry(id) == "recovered" && calls == 2 &&
              j.pending_requests().empty(),
          "provider recovery duplicated or lost request");
  }

  // A queued correction survives interruption and journal replay, even when
  // the turn never reached the boundary that would apply it to the checkpoint.
  {
    const std::string correction =
        "Do not edit anything; explain latency only.";
    const std::string request = "Explain latency";
    std::string session_id, request_id;
    bool failed = false;
    {
      mk::Journal j(state, "", root);
      session_id = j.id;
      mk::Bridge bridge(j.id, root);
      mk::Engine *active = nullptr;
      mk::Engine engine(
          j, bridge, config(), [](auto, auto) {},
          [&](auto &, auto &, auto &, auto &, auto &) {
            check(active && active->steer(correction),
                  "could not queue correction before interruption");
            mk::interrupted = 1;
            return invoke(
                "edit",
                {{"changes", Json::array({{{"path", "stale.txt"},
                                           {"before", ""},
                                           {"after", "must not publish"},
                                           {"whole_file", true}}})},
                 {"rationale", "stale pre-correction operation"}});
          });
      active = &engine;
      try {
        (void)engine.ask(request);
      } catch (const std::exception &e) {
        failed = std::string(e.what()) == "Cancelled";
      }
      auto pending = j.pending_requests();
      check(failed && pending.size() == 1, "interruption lost queued request");
      request_id = pending.at(0).at("id").get<std::string>();
      const auto &pending_text = pending.at(0).at("text").get<std::string>();
      auto correction_at = pending_text.find(correction);
      check(correction_at != std::string::npos &&
                pending_text.find(correction,
                                  correction_at + correction.size()) ==
                    std::string::npos &&
                !std::filesystem::exists(root / "stale.txt"),
            "interruption lost queued correction");
    }
    mk::interrupted = 0;
    {
      mk::Journal j(state, session_id, root);
      mk::Bridge bridge(session_id, root);
      int calls = 0;
      mk::Engine engine(
          j, bridge, config(), [](auto, auto) {},
          [&](auto &, auto &, const Json &messages, auto &, auto &) {
            ++calls;
            const auto &text = messages.back().at("content").get<std::string>();
            auto request_at = text.rfind("\nRequest: ");
            check(request_at != std::string::npos &&
                      text.find(request, request_at) != std::string::npos &&
                      text.find(correction, request_at) != std::string::npos,
                  "retry omitted queued correction");
            auto correction_at = text.find(correction, request_at);
            check(text.find(correction, correction_at + correction.size()) ==
                      std::string::npos,
                  "retry duplicated queued correction");
            return answer("inspected without writing");
          });
      check(engine.retry(request_id) == "inspected without writing" &&
                calls == 1 && j.pending_requests().empty(),
            "interrupted steering recovery did not complete once");
    }
  }

  // A prose claim does not create an artifact or discharge its requirement.
  {
    mk::Journal j(state, "", root);
    mk::Bridge bridge(j.id, root);
    int calls = 0;
    mk::Engine engine(
        j, bridge, config(), [](auto, auto) {},
        [&](auto &, auto &, auto &, auto &, auto &) {
          ++calls;
          return answer("Created report.pdf successfully.");
        });
    auto result = engine.ask("Create report.pdf");
    check(result.starts_with("Unverified") && engine.incomplete() &&
              calls >= 1 && !std::filesystem::exists(root / "report.pdf"),
          "unsupported artifact claim accepted");
  }

  // An oversized parallel assignment must not reach its provider; an ordinary
  // sibling remains an independently executable task.
  {
    mk::Journal j(state, "", root);
    mk::Bridge bridge(j.id, root);
    auto cfg = config();
    cfg["context_bytes"] = 27000;
    cfg["providers"]["ollama"]["models"]["tiny"]["context"] = 20000;
    int main_calls = 0;
    std::atomic<int> short_calls = 0, long_calls = 0;
    bool saw_overflow = false;
    std::string final_context;
    mk::Engine engine(
        j, bridge, cfg, [](auto, auto) {},
        [&](auto &, const std::string &model, const Json &messages, auto &,
            auto &) {
          if (delegation_review(messages))
            return answer(workflow_pass);
          if (model == "ollama/tiny") {
            auto text = messages.back().at("content").get<std::string>();
            if (text.find(std::string(1000, 'x')) != std::string::npos)
              ++long_calls;
            else
              ++short_calls;
            return answer("worker result");
          }
          if (main_calls++ == 0)
            return invoke("parallel",
                          {{"tasks", Json::array({"short assignment",
                                                  std::string(11900, 'x')})}});
          final_context = messages.back().at("content").get<std::string>();
          saw_overflow |= messages.back().at("content").get<std::string>().find(
                              "Input limit") != std::string::npos;
          return answer("incomplete");
        });
    (void)engine.ask("Inspect two cases");
    if (!saw_overflow || long_calls != 0 || short_calls != 1)
      throw std::runtime_error("parallel input overflow not isolated: " +
                               std::to_string(long_calls) + " long, " +
                               std::to_string(short_calls) + " short, " +
                               final_context.substr(0, 750));
  }

  // run() must close stdin once output hits limit even when `until` never appears.
  {
    auto r = mk::run({"sh", "-c", "printf 'abcdefghij'; cat"}, "late", 5, 4,
                     "never-present");
    check(r.end == mk::Result::exited && r.out.size() == 4,
          "run() hung or failed on until+limit");
  }

  // ShellJobs destructor cancels active monitors safely and query handles roleless rows.
  {
    mk::Journal j(state, "", root);
    j.event("shell_job", {{"id", "bad-row"}, {"status", "launch failed"}});
    std::future<Json> fut;
    {
      mk::ShellJobs jobs(j);
      auto rows = jobs.query("worker", "", false);
      check(rows.empty(), "query should skip roleless row for non-main role");
      fut = jobs.start(root, "main", "bg-cancel", "sleep 30", 30);
      bool dup_rejected = false;
      try {
        (void)jobs.start(root, "main", "bg-cancel", "true", 5);
      } catch (const std::invalid_argument &) {
        dup_rejected = true;
      }
      check(dup_rejected, "ShellJobs accepted duplicate active job ID");
    }
    auto res = fut.get();
    check(res.value("termination", "") == "cancelled" ||
              res.value("code", 0) == 130,
          "ShellJobs destructor did not cancel active background job");
  }

  // actions destructive-command guard: allow benign commands, block destructive ones.
  {
    auto who = mk::shell(root, "id -un && id -gn && whoami && cat /etc/passwd", 5);
    auto who_out = who.at("stdout").get<std::string>();
    check(who.at("code") == 0 &&
              who_out.find(getuid() ? "makorin" : "root") != std::string::npos &&
              who_out.find("/home/") == std::string::npos,
          "sandbox synthetic /etc/passwd did not resolve uid safely");
    auto allowed = mk::shell(root, "echo \"amount \"; true", 5);
    check(allowed.at("code") == 0, "benign echo command blocked");
    auto grep_ok = mk::shell(root, "echo shutdown | grep shutdown", 5);
    check(grep_ok.at("code") == 0, "grep shutdown blocked");
    auto rm_tmp = mk::shell(root, "mkdir -p /tmp/mk-test-rm && rm -rf /tmp/mk-test-rm", 5);
    check(rm_tmp.at("code") == 0, "rm -rf /tmp/... blocked");
    auto scratch = mk::shell(
        root, "mkdir -p scratch && touch scratch/test && rm -rf scratch/*", 5);
    check(scratch.at("code") == 0, "named scratch cleanup blocked");
    // Here-document bodies are data unless a shell can run them.
    for (const char *text_cmd :
         {"python3 - <<'PY'\nmount = 3\nreboot = mount\nprint(reboot)\nPY",
          "cat > /tmp/ops.md <<EOF\nsystemctl stop foo\nEOF\ntest -s /tmp/ops.md",
          "cat <<-'A' <<B\n\tsudo reboot\n\tA\nshutdown now\nB\ntrue",
          "echo $((1<<2))\necho ok"}) {
      auto doc = mk::shell(root, text_cmd, 5);
      check(doc.at("code") == 0, text_cmd);
    }
    auto mount_ro = mk::shell(root, "mount | head -n 1", 5);
    check(mount_ro.at("code") == 0, "read-only mount | ... blocked");
    for (const char *bad_cmd :
         {"rm -r -f /", "rm -rf /work/*", "rm -rf /work/*/", "rm -rf */",
          "rm -r ./*", "rm --recursive ./size/../*", "rm -rf *", "rm -rf /work/",
          "mount /dev/sda1 /mnt", "sudo reboot", "r\\m -rf /",
          "systemctl stop foo", "sudo sh -c 'rm -rf /'",
          "sh -c -- 'rm -rf /'", "bash -lc -e 'rm -rf /'",
          "bash --noprofile -c 'rm -rf /'",
          "echo \"$(rm -rf /)\"", "echo \"$(mkfs;true)\"",
          "sh <<'EOF'\nrm -rf /\nEOF", "cat <<EOF |\nrm -rf /\nEOF\nbash",
          "cat <<EOF\n$(rm -rf /)\nEOF", "cat <<EOF\nx\nEOF\nrm -rf /",
          "cat <<EOF\nrm -rf /",
          "cat > x <<'EOF'\nsystemctl stop foo\nEOF\nchmod +x x && ./x",
          "cat > x <<'EOF'\nsystemctl stop foo\nEOF\n. ./x",
          "cat > x <<'EOF'\nsystemctl stop foo\nEOF\n/work/x",
          "$SHELL <<'EOF'\nsystemctl stop foo\nEOF",
          "dd if=/dev/zero of=/dev/sda"}) {
      bool blocked = false;
      try {
        (void)mk::shell(root, bad_cmd, 5);
      } catch (const std::exception &) {
        blocked = true;
      }
      check(blocked, bad_cmd);
    }
  }

  // context receipts: NUL bytes, empty string, duplicate ID, NaN bytes_per_token.
  {
    mk::Journal j(state, "", root);
    std::string with_nul("ab\0cd", 5);
    mk::retain_result(j, "nul-id", with_nul, true);
    check(mk::fetch_result(j, "nul-id") == with_nul,
          "NUL receipt truncated");
    mk::retain_result(j, "empty-id", "", false);
    check(mk::fetch_result(j, "empty-id").empty(),
          "empty receipt threw or changed");
    mk::retain_result(j, "empty-id", "replaced", false);
    check(mk::fetch_result(j, "empty-id") == "replaced",
          "duplicate receipt ID did not replace");
    auto nan_cfg = Json{{"bytes_per_token", {{"test/m", std::numeric_limits<double>::quiet_NaN()}}}};
    check(mk::token_estimate("test/m", "hello", nan_cfg) > 0,
          "NaN bytes_per_token broke token_estimate");
  }

  // router strategy handles negative/NaN samples without breaking sort.
  {
    auto ranked = mk::strategy(
        {{"a", {{"samples", -5}, {"posterior", 0.5}}},
         {"b", {{"samples", "bad"}, {"posterior", 0.8}}}},
        Json::array({{{"name", "a"}, {"benefit", 1.0}},
                     {{"name", "b"}, {"benefit", 1.0}}}));
    check(ranked.size() == 2, "router strategy dropped valid options");
  }

  // runtime::run reaps orphan grandchildren holding pipes open after child exit,
  // and read_file handles /proc virtual files with st_size == 0.
  {
    auto t0 = std::chrono::steady_clock::now();
    auto res = mk::run({"/bin/sh", "-c", "sleep 30 & echo child_done"}, "", 10, 4096);
    auto dt = std::chrono::duration_cast<std::chrono::milliseconds>(
                  std::chrono::steady_clock::now() - t0)
                  .count();
    check(res.end == mk::Result::exited && res.code == 0 &&
              res.out.find("child_done") != std::string::npos && dt < 3000,
          "orphan grandchild hung run() past child exit");
    auto comm = mk::read_file("/proc/self/comm", 1024);
    check(!mk::trim(comm).empty(), "read_file returned empty for /proc/self/comm");
  }

  // LspPool: non-blocking status() during a slow request, and idle crash
  // restarts counter incremented on attempt 0.
  {
    const std::string lsp_script = R"(
import json, os, sys, time
def read_msg():
    headers = {}
    while True:
        line = sys.stdin.buffer.readline()
        if not line:
            return None
        if line in (b'\r\n', b'\n'):
            break
        k, v = line.decode('ascii').split(':', 1)
        headers[k.strip().lower()] = v.strip()
    n = int(headers['content-length'])
    body = sys.stdin.buffer.read(n)
    return json.loads(body.decode('utf-8'))
def send(obj):
    data = json.dumps(obj).encode('utf-8')
    sys.stdout.buffer.write(f'Content-Length: {len(data)}\r\n\r\n'.encode('ascii') + data)
    sys.stdout.buffer.flush()
while True:
    msg = read_msg()
    if msg is None:
        break
    m = msg.get('method')
    if m == 'initialize':
        send({'jsonrpc':'2.0','id':msg['id'],'result':{'capabilities':{'hoverProvider':True,'positionEncoding':'utf-16'}}})
    elif m == 'textDocument/hover':
        uri = msg.get('params',{}).get('textDocument',{}).get('uri','')
        if uri.endswith('slow.cpp'):
            time.sleep(0.6)
        send({'jsonrpc':'2.0','id':msg['id'],'result':{'contents':f'pid={os.getpid()}'}})
    elif m == 'shutdown':
        send({'jsonrpc':'2.0','id':msg['id'],'result':None})
    elif m == 'exit':
        break
)";
    mk::save(root / "fast.cpp", "int main() { return 0; }\n", true);
    mk::save(root / "slow.cpp", "int slow() { return 1; }\n", true);
    Json lsp_cfg = {
        {"lsp",
         {{"servers",
           {{"mock",
             {{"command", "python3"},
              {"args", Json::array({"-u", "-c", lsp_script})},
              {"extensions", {{".cpp", "cpp"}}},
              {"request_timeout_ms", 5000}}}}}}}};
    mk::LspPool pool(root, lsp_cfg);
    auto r1 = pool.query("hover", "fast.cpp", 1, 1);
    check(r1.at("contents").get<std::string>().starts_with("pid="),
          "mock LSP hover failed");
    auto st1 = pool.status();
    check(st1.at("active_instances").size() == 1 &&
              st1["active_instances"][0].at("restarts") == 0,
          "initial LSP restarts counter should be 0");
    pid_t pid1 = st1["active_instances"][0].at("pid").get<pid_t>();
    check(pid1 > 0, "expected live mock LSP pid");

    // Kill idle server before next query; restart at attempt 0 must count.
    ::kill(pid1, SIGKILL);
    std::this_thread::sleep_for(std::chrono::milliseconds(60));
    auto r2 = pool.query("hover", "fast.cpp", 1, 1);
    auto st2 = pool.status();
    pid_t pid2 = st2["active_instances"][0].at("pid").get<pid_t>();
    check(pid2 > 0 && pid2 != pid1 &&
              st2["active_instances"][0].at("restarts") == 1 &&
              r2.at("contents").get<std::string>() == "pid=" + std::to_string(pid2),
          "idle crashed LSP did not restart with restarts==1");

    // status() must not block on op_mutex while a query is in flight.
    auto slow_fut = std::async(
        std::launch::async, [&] { return pool.query("hover", "slow.cpp", 1, 1); });
    std::this_thread::sleep_for(std::chrono::milliseconds(80));
    auto t0 = std::chrono::steady_clock::now();
    auto st_during = pool.status();
    auto dt = std::chrono::duration_cast<std::chrono::milliseconds>(
                  std::chrono::steady_clock::now() - t0)
                  .count();
    check(dt < 200 && st_during.at("active_instances").size() == 1,
          "LspPool::status() blocked during active query");
    check(slow_fut.get().at("contents").get<std::string>().starts_with("pid="),
          "slow mock LSP hover failed");
    (void)pool.shutdown_all();
  }
}
