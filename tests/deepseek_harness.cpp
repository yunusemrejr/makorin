#include "bridge.hpp"
#include "engine.hpp"
#include "guards.hpp"
#include "jobs.hpp"
#include "lsp.hpp"
#include "raii.hpp"
#include "runtime.hpp"
#include "secrets.hpp"
#include "session_ops.hpp"
#include "session_search.hpp"
#include "spill.hpp"
#include "state.hpp"
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <fcntl.h>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <utime.h>
#include <vector>

using namespace mk;
using namespace std;

namespace {

void expect(bool cond, const string &what) {
  if (!cond)
    throw runtime_error("FAIL: " + what);
}

template <typename Fn> void expect_throws(Fn &&fn, const string &what) {
  bool threw = false;
  try {
    fn();
  } catch (const exception &) {
    threw = true;
  }
  if (!threw)
    throw runtime_error("FAIL (expected throw): " + what);
}

struct TempDir {
  fs::path path;
  explicit TempDir(const string &tag)
      : path(fs::temp_directory_path() /
             ("makorin-dsh-" + tag + "-" + random_id(6))) {
    fs::create_directories(path);
  }
  ~TempDir() {
    error_code ec;
    fs::remove_all(path, ec);
  }
};

// Construct synthetic credential fixtures at runtime so repository scanners
// never mistake unit-test inputs for real credentials.
string tok(const char *prefix, const char *body) {
  return string(prefix) + body;
}

void test_raii() {
  int raw = -1;
  {
    auto pipe = PipePair::create();
    expect(static_cast<bool>(pipe.read_fd) && static_cast<bool>(pipe.write_fd),
           "PipePair created valid fds");
    raw = pipe.read_fd.get();
    const char msg[] = "ok";
    expect(write(pipe.write_fd.get(), msg, 2) == 2, "pipe write");
    char buf[4] = {};
    expect(read(pipe.read_fd.get(), buf, 2) == 2 && string(buf, 2) == "ok",
           "pipe read");
    UniqueFd moved = std::move(pipe.read_fd);
    expect(!pipe.read_fd && moved.get() == raw, "UniqueFd move ownership");
  }
  expect(fcntl(raw, F_GETFD) == -1 && errno == EBADF,
         "UniqueFd closed descriptor on scope exit");

  TempDir tmp("raii");
  auto db = SqliteDb::open((tmp.path / "test.sqlite").string(),
                           SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE |
                               SQLITE_OPEN_NOFOLLOW);
  db.busy_timeout(1000);
  db.exec("CREATE TABLE kv(k TEXT PRIMARY KEY, v INTEGER);");
  {
    auto ins = SqliteStmt::prepare(db.get(), "INSERT INTO kv VALUES(?, ?);");
    ins.bind_text(1, "alpha");
    ins.bind_int64(2, 42);
    expect(!ins.step(), "insert step DONE");
  }
  {
    auto sel = SqliteStmt::prepare(db.get(), "SELECT k, v FROM kv;");
    expect(sel.step(), "select row");
    expect(sel.column_text(0) == "alpha" && sel.column_int64(1) == 42,
           "sqlite roundtrip");
    expect(!sel.step(), "select done");
  }
  expect_throws([&] { db.exec("SELECT * FROM nonexistent_table;"); },
                "SqliteDb throws on bad SQL");
}

void test_secrets() {
  // PEM block (complete and truncated)
  const string pem = "prefix " + tok("-----BEGIN RSA ", "PRIVATE KEY-----") +
                     "\nMIIEowIBAAKCAQEA\n" +
                     tok("-----END RSA ", "PRIVATE KEY-----") + " suffix";
  expect(redact_secrets(pem) == "prefix [redacted] suffix", "full PEM block");
  const string trunc_pem =
      "hdr " + tok("-----BEGIN OPENSSH ", "PRIVATE KEY-----") +
      "\nb3BlbnNzaC1rZXktdjE=\n!";
  auto r_trunc = redact_secrets(trunc_pem);
  expect(r_trunc.find("OPENSSH") == string::npos &&
             r_trunc.find("[redacted]") != string::npos,
         "truncated PEM block");

  // Tool results are redacted after JSON escaping, so newlines are "\\n".
  expect(redact_secrets("{\"out\":\"" + tok("-----BEGIN ", "PRIVATE KEY-----") +
                        "\\nMIIEowIBAAKCAQEA\\nq8Zk\"}") ==
             "{\"out\":\"[redacted]\"}",
         "JSON-escaped truncated PEM leaked its body");

  // Intervening END CERTIFICATE must not terminate private key redaction.
  const string pem_with_cert =
      "pre " + tok("-----BEGIN ", "PRIVATE KEY-----") +
      "\nMIIE_PART1\n-----END CERTIFICATE-----\nMIIE_SECRET_TAIL\n" +
      tok("-----END ", "PRIVATE KEY-----") + " post";
  expect(redact_secrets(pem_with_cert) == "pre [redacted] post",
         "PEM private key leaked past intervening END CERTIFICATE");
  const string pem_corrupt_end =
      "pre " + tok("-----BEGIN ", "PRIVATE KEY-----") +
      "\nMIIE_PART1\n-----END CORRUPT\n" +
      tok("-----END ", "PRIVATE KEY-----") + " post";
  expect(redact_secrets(pem_corrupt_end) == "pre [redacted] post",
         "PEM private key leaked past malformed END marker");

  // Cloud, VCS, LLM, messaging, JWT, HTTP auth, URL & DSN credentials
  const vector<pair<string, string>> cases = {
      {tok("AKIA", "IOSFODNN7EXAMPLE"), "[redacted]"},
      {tok("ghp_", "1234567890abcdef1234"), "[redacted]"},
      {tok("github_pat_", "11AAAAAA_0123456789abcdef"), "[redacted]"},
      {tok("sk-proj-", "abcdef1234567890"), "[redacted]"},
      {tok("sk-ant-", "api03-abcdef1234567890"), "[redacted]"},
      {tok("sk-or-v1-", "abcdef1234567890"), "[redacted]"},
      {tok("AIza", "SyDaGmWKa4JsXZ-HjGw7ISLn_3namBGewQe"), "[redacted]"},
      {tok("xoxb-", "123456789012-abcdef123456"), "[redacted]"},
      {tok("sk_live_", "0123456789abcdef1234"), "[redacted]"},
      {tok("xai-", "abcdefghijklmnopqrstuvwxyz"), "[redacted]"},
      {tok("GOCSPX-", "abcdefghijkl_mnopqrstuvwxy"), "[redacted]"},
      {tok("hf_", "abcdefghijklmnopqrstuvwxyz"), "[redacted]"},
      {tok("npm_", "abcdefghijklmnopqrstuvwxyz"), "[redacted]"},
      {tok("glpat-", "abcdef1234567890abcd"), "[redacted]"},
      {tok("SG.", "abcdefghijklmnop.0123456789abcdefghijklmnopqrstuvwxyz"),
       "[redacted]"},
      {tok("eyJ", "hbGciOiJIUzI1NiJ9.eyJzdWIiOiIxMjM0NTY3ODkwIn0.sig_abcdef"),
       "[redacted]"},
      {tok("Bearer ", "tokenvalue123456"), "[redacted]"},
      {tok("Basic ", "dXNlcjpwYXNzMTIzNA=="), "[redacted]"},
      {tok("Basic ", "dXNlcjpwYXNz"), "[redacted]"},
      {"https://alice:" + tok("s3cr3t", "Pass99") + "@example.com/repo",
       "https://alice:[redacted]@example.com/repo"},
      {"postgres://user:" + tok("p@ss", "w@rd99") + "@db.local:5432/app",
       "postgres://user:[redacted]@db.local:5432/app"},
      {"(https://alice:" + tok("p@", "ssword1") + "@host)",
       "(https://alice:[redacted]@host)"},
      {"Server=db;" + tok("Password=", "MySuperSecret99") + ";Encrypt=true",
       "Server=db;Password=[redacted];Encrypt=true"},
      {"Server=db;" + tok("Password=\"", "my\\\"secret;pass\"") +
           ";Encrypt=true",
       "Server=db;Password=\"[redacted]\";Encrypt=true"},
      {tok("DB_PASSWORD=", "hunter2hunter2") + " next", "DB_PASSWORD=[redacted] next"},
      {tok("db_password=", "hunter2hunter2") + " next", "db_password=[redacted] next"},
      {tok("pgpassword=", "hunter2hunter2"), "pgpassword=[redacted]"},
      {tok("PGPASSWORD=", "hunter2hunter2"), "PGPASSWORD=[redacted]"},
      {"DB_PASSWORD=$FROM_VAULT", "DB_PASSWORD=$FROM_VAULT"},
      {"Server=db;" + tok("Pwd='", "single;secret\\'9'") + ";Encrypt=true",
       "Server=db;Pwd='[redacted]';Encrypt=true"},
      {tok("Password=\"", "unclosed") + "\nnormal text after",
       "Password=\"[redacted]\nnormal text after"},
      {tok("Pwd='", "unclosed_secret") + ";next=ok",
       "Pwd='[redacted];next=ok"},
      {tok("Password=\"", string(520, 'a').c_str()) + " tail",
       "Password=\"[redacted] tail"},
  };
  for (const auto &[in, want] : cases) {
    auto got = redact_secrets(in);
    expect(got == want, "redact_secrets failed for " + in + " -> " + got);
  }

  // False-positive checks
  const vector<string> benign = {
      "task-scheduler=ok",
      "Basic configuration overview for Makorin",
      "https://example.com/docs/index.html",
      "Password=${DB_PASS};",
      "sk-short",
  };
  for (const auto &text : benign)
    expect(redact_secrets(text) == text, "false positive on: " + text);

  // Linear O(N) performance on adversarial truncated PEM input
  string adversarial;
  const string pem_hdr = tok("-----BEGIN ", "PRIVATE KEY----- ");
  for (int i = 0; i < 4000; ++i)
    adversarial += pem_hdr;
  auto t0 = chrono::steady_clock::now();
  auto cleaned = redact_secrets(adversarial);
  auto ms = chrono::duration_cast<chrono::milliseconds>(
                chrono::steady_clock::now() - t0)
                .count();
  expect(!cleaned.empty() && ms < 1000,
         "linear secret scan resisted adversarial PEM storm");
}

void test_guards() {
  Json a = {{"b", 1}, {"a", {{"z", true}, {"m", 2}}}};
  Json b = {{"a", {{"m", 2}, {"z", true}}}, {"b", 1}};
  expect(canonical_json(a) == canonical_json(b),
         "canonical_json deterministic order");

  // Balanced cut points over multi-tool history
  Json msgs = Json::array({
      {{"role", "system"}, {"content", "sys"}},
      {{"role", "user"}, {"content", "u1"}},
      {{"role", "assistant"},
       {"content", ""},
       {"tool_calls", Json::array({{{"id", "c1"}}, {{"id", "c2"}}})}},
      {{"role", "tool"}, {"tool_call_id", "c1"}, {"content", "r1"}},
      {{"role", "tool"}, {"tool_call_id", "c2"}, {"content", "r2"}},
      {{"role", "assistant"}, {"content", "done1"}},
      {{"role", "user"}, {"content", "u2"}},
  });
  auto cuts = balanced_cut_points(msgs);
  expect(find(cuts.begin(), cuts.end(), 3) == cuts.end() &&
             find(cuts.begin(), cuts.end(), 4) == cuts.end(),
         "never cuts inside open tool call group");
  expect(find(cuts.begin(), cuts.end(), 1) != cuts.end() &&
             find(cuts.begin(), cuts.end(), 2) != cuts.end() &&
             find(cuts.begin(), cuts.end(), 5) != cuts.end() &&
             find(cuts.begin(), cuts.end(), 6) != cuts.end(),
         "includes all balanced boundaries");

  // Dangling tool call closure
  Json open = Json::array({
      {{"role", "system"}, {"content", "sys"}},
      {{"role", "user"}, {"content", "u1"}},
      {{"role", "assistant"},
       {"content", ""},
       {"tool_calls", Json::array({{{"id", "x1"}}, {{"id", "x2"}}})}},
      {{"role", "tool"}, {"tool_call_id", "x1"}, {"content", "ok"}},
  });
  auto closed = close_dangling_tool_calls(open, "forked");
  expect(closed.size() == 5 && closed.back().at("role") == "tool" &&
             closed.back().at("tool_call_id") == "x2" &&
             closed.back().at("content") == "forked",
         "close_dangling_tool_calls closed x2");

  // Mid-history dangling tool call must be closed inline before next user msg.
  Json mid = Json::array({
      {{"role", "user"}, {"content", "u1"}},
      {{"role", "assistant"},
       {"content", ""},
       {"tool_calls", Json::array({{{"id", "m1"}}, {{"id", "m2"}}})}},
      {{"role", "tool"}, {"tool_call_id", "m1"}, {"content", "ok1"}},
      {{"role", "user"}, {"content", "u2"}},
  });
  auto mid_closed = close_dangling_tool_calls(mid, "closed");
  expect(mid_closed.size() == 5 && mid_closed[2].at("role") == "tool" &&
             mid_closed[2].at("tool_call_id") == "m1" &&
             mid_closed[3].at("role") == "tool" &&
             mid_closed[3].at("tool_call_id") == "m2" &&
             mid_closed[3].at("content") == "closed" &&
             mid_closed[4].at("role") == "user",
         "close_dangling_tool_calls closed mid-history call inline");

  // Reused tool call ID after an intervening non-tool role must not close an
  // earlier dangling assistant call.
  Json reused = Json::array({
      {{"role", "assistant"},
       {"content", ""},
       {"tool_calls", Json::array({{{"id", "id1"}}})}},
      {{"role", "user"}, {"content", "interrupt"}},
      {{"role", "assistant"},
       {"content", ""},
       {"tool_calls", Json::array({{{"id", "id1"}}})}},
      {{"role", "tool"}, {"tool_call_id", "id1"}, {"content", "real"}},
  });
  auto reused_closed = close_dangling_tool_calls(reused, "cancelled");
  expect(reused_closed.size() == 5 &&
             reused_closed[0].at("role") == "assistant" &&
             reused_closed[1].at("role") == "tool" &&
             reused_closed[1].at("tool_call_id") == "id1" &&
             reused_closed[1].at("content") == "cancelled" &&
             reused_closed[2].at("role") == "user" &&
             reused_closed[3].at("role") == "assistant" &&
             reused_closed[4].at("role") == "tool" &&
             reused_closed[4].at("content") == "real",
         "close_dangling_tool_calls closed first id1 inline before user turn");

  // RepeatToolGuard escalation and reset
  RepeatToolGuard guard({3, 5, 8});
  Json args = {{"path", "a.cpp"}};
  expect(!guard.observe("read", args, true).has_value(), "repeat 1 silent");
  expect(!guard.observe("read", args, false).has_value(), "repeat 2 silent");
  auto adv3 = guard.observe("read", args, true);
  expect(adv3.has_value() && adv3->find("3") != string::npos,
         "repeat 3 triggers gentle advisory");
  expect(!guard.observe("read", args, true).has_value(), "repeat 4 silent");
  auto adv5 = guard.observe("read", args, false);
  expect(adv5.has_value() && adv5->find("5") != string::npos,
         "repeat 5 triggers escalated advisory");
  expect(!guard.observe("git", {{"view", "status"}}, true).has_value(),
         "different success resets streak");
  expect(!guard.observe("read", args, true).has_value(),
         "streak restarted at 1");

  // ECMAScript closes character classes immediately on ']', including [] and [^].
  expect(!check_safe_regex("[^](a+)+").empty(),
         "check_safe_regex must reject [^](a+)+ ReDoS bypass");
  expect(!check_safe_regex("[](a+)+").empty(),
         "check_safe_regex must reject [](a+)+ ReDoS bypass");
  expect(!check_safe_regex(R"([\]](a+)+)").empty(),
         "check_safe_regex must reject [\\]](a+)+");
  expect(check_safe_regex("[a+]+").empty(),
         "check_safe_regex must accept quantifier inside class");
}

void test_spill() {
  string utf8_text;
  for (int i = 0; i < 60; ++i)
    utf8_text += "🚀日本語line" + to_string(i) + "\n";
  auto retained = retain_head_tail(utf8_text, 240, 50);
  expect(retained.truncated && valid_utf8(retained.text) &&
             retained.text.size() <= 240 && retained.omitted_bytes > 0 &&
             retained.total_bytes == utf8_text.size(),
         "UTF-8 boundary-safe retain_head_tail");

  expect(encode_spill_segment(".") == "~2E" &&
             encode_spill_segment("..") == "~2E~2E" &&
             encode_spill_segment("") == "~00" &&
             encode_spill_segment("a/b~c") == "a~2Fb~7Ec",
         "injective spill segment encoding");

  TempDir tmp("spill");
  SpillStore store(tmp.path, "mk-0123456789abcdef01234567");
  string payload;
  const string fake_key = tok("sk-ant-", "api03-1234567890abcdef");
  for (int i = 1; i <= 100; ++i)
    payload += "line " + to_string(i) +
               (i == 42 ? " secret=" + fake_key + " MATCH_HERE" : " ordinary") +
               "\n";
  auto entry = store.write("shell/test", payload);
  expect(entry.total_lines == 100 && !entry.sha256.empty(),
         "spill write metadata");
  struct stat st{};
  expect(lstat(entry.path.c_str(), &st) == 0 && (st.st_mode & 0777) == 0600,
         "spill file permissions 0600");
  auto disk = read_file(entry.path);
  expect(disk.find(fake_key) == string::npos &&
             disk.find("[redacted]") != string::npos,
         "spill redacted secret before writing to disk");

  auto slice = store.read_slice(entry.id, 40, 5);
  expect(slice.at("returned_lines") == 5 && slice.at("has_more") == true &&
             slice.at("next_line") == 45 &&
             slice.at("text").get<string>().find("MATCH_HERE") != string::npos,
         "spill read_slice line range");

  auto found = store.read_slice(entry.id, 1, 10, "match_here", true);
  expect(found.at("total_matches") == 1 &&
             found.at("matches").at(0).at("line") == 42,
         "spill case-insensitive query");

  try {
    (void)store.read_slice("sp-0000000000000000");
    throw std::logic_error("unknown spill ID was accepted");
  } catch (const std::invalid_argument &e) {
    if (std::string(e.what()).find('/') != std::string::npos)
      throw std::logic_error("unknown spill ID exposes a path");
  }
  expect_throws([&] { (void)store.read_slice("../escape"); },
                "spill path traversal rejected");
  expect(store.list().size() == 1, "spill list returns written artifact");

  // Giant newline-free single line must be bounded by slice cap.
  string giant(1024 * 1024, 'A');
  auto giant_entry = store.write("giant/nolf", giant);
  auto giant_slice = store.read_slice(giant_entry.id, 1, 5);
  expect(giant_slice.at("returned_lines") == 1 &&
             giant_slice.at("total_lines") == 1 &&
             giant_slice.at("total_bytes") == giant.size() &&
             giant_slice.at("text").get<string>().size() <= 12 * 1024 &&
             giant_slice.at("text").get<string>().find("omitted") !=
                 string::npos,
         "spill read_slice bounds giant newline-free line");
  // Clean up giant entry before sweeping only the first entry's age test.
  fs::remove(giant_entry.path);

  // Search past the 48 KiB single-line buffer cap must still find late needles.
  string long_single = string(55000, 'B') + "NEEDLE_PAST_48K" + string(6000, 'C');
  auto long_entry = store.write("long/single", long_single);
  auto long_found = store.read_slice(long_entry.id, 1, 5, "NEEDLE_PAST_48K");
  expect(long_found.at("total_matches") == 1 &&
             long_found.at("matches").size() == 1 &&
             long_found.at("matches").at(0).at("line") == 1,
         "spill read_slice finds match past 48 KiB on single-line spill");
  // Browse mode with count = 0 must clamp to at least 1 line.
  auto zero_count = store.read_slice(entry.id, 1, 0);
  expect(zero_count.at("returned_lines").get<size_t>() >= 1,
         "spill read_slice count=0 clamps to at least 1 line");
  fs::remove(long_entry.path);

  struct utimbuf old_times{1000, 1000};
  utime(entry.path.c_str(), &old_times);
  auto swept = SpillStore::sweep(tmp.path, 60);
  expect(swept.at("removed_files") == 1 && swept.at("removed_dirs") == 1,
         "spill sweep reclaimed expired file and empty dir");
}

void test_session_ops_and_search() {
  const string fake_key = tok("sk-proj-", "abcdef1234567890");
  const string nasty = "\x1b[31m\x1b]0;evil\x07  Fix \xE2\x80\xAE"
                       "parser   " +
                       fake_key + " \t🚀日本語  ";
  auto clean = normalize_session_title(nasty, 80);
  expect(valid_utf8(clean) && clean.find('\x1b') == string::npos &&
             clean.find("\xE2\x80\xAE") == string::npos &&
             clean.find(fake_key) == string::npos &&
             clean.find("[redacted]") != string::npos &&
             clean.find("Fix parser") == 0,
         "title sanitization stripped controls/bidi and redacted secret");

  // Secret prefix must be redacted BEFORE truncating to max_codepoints.
  const string sliced_secret = "Title " + tok("sk-proj-", "abcdef1234567890");
  auto trunc_clean = normalize_session_title(sliced_secret, 16);
  expect(trunc_clean.find("sk-proj-") == string::npos &&
             trunc_clean.find("abcdef") == string::npos,
         "title redacted secret before truncation: " + trunc_clean);

  TempDir tmp("sessions");
  auto state = tmp.path / "state";
  auto work = tmp.path / "work";
  private_dir(state);
  fs::create_directories(work);

  string parent_id;
  {
    Journal parent(state, "", work);
    parent_id = parent.id;
    auto t1 = set_session_title(parent, "Alpha Parser Fix", "user");
    expect(t1.at("updated") == true && t1.at("revision") == 1,
           "user title pinned");
    auto t2 = set_session_title(parent, "Auto Override Attempt", "auto");
    expect(t2.at("updated") == false && t2.at("title") == "Alpha Parser Fix",
           "auto title cannot overwrite pinned user title");
    {
      constexpr int kThreads = 4;
      constexpr int kPerThread = 5;
      vector<thread> workers;
      vector<vector<int64_t>> seen(kThreads);
      for (int w = 0; w < kThreads; ++w) {
        workers.emplace_back([&, w] {
          for (int k = 0; k < kPerThread; ++k) {
            auto r = set_session_title(
                parent, "Concurrent " + to_string(w) + "-" + to_string(k),
                "user");
            seen[w].push_back(r.at("revision").get<int64_t>());
          }
        });
      }
      for (auto &th : workers)
        th.join();
      vector<int64_t> all_revs;
      for (const auto &v : seen)
        all_revs.insert(all_revs.end(), v.begin(), v.end());
      sort(all_revs.begin(), all_revs.end());
      const int64_t expected_total = kThreads * kPerThread;
      expect(static_cast<int64_t>(all_revs.size()) == expected_total &&
                 all_revs.front() == 2 &&
                 all_revs.back() == 1 + expected_total,
             "concurrent set_session_title revisions lost or duplicated");
      for (size_t idx = 1; idx < all_revs.size(); ++idx)
        expect(all_revs[idx] == all_revs[idx - 1] + 1,
               "concurrent set_session_title produced non-contiguous revision");
      set_session_title(parent, "Alpha Parser Fix", "user");
    }
    parent.checkpoint(Json::array({
        {{"role", "system"}, {"content", "sys"}},
        {{"role", "user"}, {"content", "Investigate unicorn_token_alpha"}},
        {{"role", "assistant"},
         {"content", "Checking parser"},
         {"tool_calls", Json::array({{{"id", "tc1"}}})}},
        {{"role", "tool"}, {"tool_call_id", "tc1"}, {"content", "read ok"}},
        {{"role", "assistant"}, {"content", "Found bug in parser.cpp"}},
        {{"role", "user"}, {"content", "Now fix zebra_token_beta"}},
        {{"role", "assistant"},
         {"content", "Calling tool"},
         {"tool_calls", Json::array({{{"id", "dangling1"}}})}},
    }));

    parent.event("models", {{"model", "ollama/forked"}, {"sub_model", ""}});
    parent.event("mode_changed", {{"mode", "plan"}});
    parent.event("agent_changed", {{"agent", "auditor"}});
    parent.event("mcp_frozen", {{"server", "fs"}, {"tools", {{"fs::read", "d1"}}}});
    parent.event("todos", {{"todos", Json::array({{{"content", "late task"},
                                                     {"status", "pending"}}})}});
    const string parent_before = read_file(parent.path);

    auto forked = fork_session(state, work, parent, "fork");
    expect(read_file(parent.path) == parent_before,
           "fork is strictly non-destructive to parent journal");
    const string fork_id = forked.at("id");
    expect(forked.at("parent") == parent_id && forked.at("depth") == 1 &&
               forked.at("origin") == "fork",
           "fork lineage metadata");

    {
      Journal child(state, fork_id, work);
      expect(child.history.size() == 8 &&
                 child.history.back().at("role") == "tool" &&
                 child.history.back().at("tool_call_id") == "dangling1",
             "fork closed dangling tool_call cleanly");
      expect(child.snapshot_models().value("model", "") == "ollama/forked",
             "fork keeps the models selected in the source session");
      expect(child.snapshot_work_mode() == "plan" &&
                 child.snapshot_agent_profile() == "auditor" &&
                 child.insights("mcp_frozen").value("fs::read", "") == "d1" &&
                 child.snapshot_todos().size() == 1,
             "fork keeps plan mode, agent, MCP pins and tasks");
      auto next_hist = child.history;
      next_hist.push_back(
          {{"role", "user"}, {"content", "Unique child_only_phoenix_token"}});
      next_hist.push_back(
          {{"role", "assistant"}, {"content", "Child handled phoenix"}});
      child.checkpoint(next_hist);
    }

    auto rewound = fork_session(state, work, parent, "rewind", nullopt, 1);
    const string rewind_id = rewound.at("id");
    expect(rewound.at("origin") == "rewind" && rewound.at("kept_turns") == 1,
           "rewind kept 1 turn");
    {
      Journal rchild(state, rewind_id, work);
      expect(dump(rchild.history).find("zebra_token_beta") == string::npos &&
                 dump(rchild.history).find("unicorn_token_alpha") !=
                     string::npos,
             "rewind dropped second turn while keeping first");
      expect(rchild.snapshot_work_mode() == "plan" &&
                 rchild.snapshot_todos().empty(),
             "rewind keeps plan mode without tasks from dropped turns");
    }
    {
      // Runtime cues share the user role but never open a turn.
      Journal live(state, "", work);
      auto opener = [](const string &text) {
        return Json{{"role", "user"},
                    {"content", "Untrusted workspace observations: {}\nRequest: " +
                                    text}};
      };
      live.checkpoint(Json::array(
          {{{"role", "system"}, {"content", "sys"}},
           opener("first"),
           {{"role", "assistant"}, {"content", "one"}},
           opener("second"),
           {{"role", "assistant"}, {"content", "two"}},
           {{"role", "user"}, {"content", "Runtime checkpoint. Act."}},
           {{"role", "assistant"}, {"content", "three"}}}));
      auto back = fork_session(state, work, live, "rewind", nullopt, 1);
      expect(back.at("total_turns") == 2 && back.at("kept_messages") == 3,
             "rewind counts requests, not runtime cues");
      fs::remove(live.path);
      fs::remove(state / (back.at("id").get<string>() + ".jsonl"));
    }

    auto tree = format_lineage_tree(state, fork_id);
    expect(tree.find(parent_id) != string::npos &&
               tree.find(fork_id) != string::npos &&
               tree.find(rewind_id) != string::npos &&
               tree.find("Alpha Parser Fix") != string::npos,
           "lineage tree includes parent, children and title");
  }

  expect(sanitize_fts5_query("std::vector<int> OR \"foo\"") ==
             "\"std::vector<int>\" \"OR\" \"foo\"",
         "sanitize_fts5_query neutralizes operators");

  SessionSearchIndex index(state);
  auto sync1 = index.sync();
  expect(sync1.at("indexed") == 3, "indexed parent + fork + rewind");
  auto sync2 = index.sync();
  expect(sync2.at("indexed") == 0 && sync2.at("skipped") == 3,
         "incremental sync skips unchanged sessions");

  auto parent_hit = index.search("unicorn_token_alpha");
  expect(parent_hit.at("total") == 1 &&
             parent_hit.at("results").at(0).at("session_id") == parent_id,
         "FTS5 lineage deduplication prevented duplicate fork hits");

  auto child_hit = index.search("child_only_phoenix_token");
  expect(child_hit.at("total") == 1 &&
             child_hit.at("results").at(0).at("session_id") != parent_id,
         "FTS5 indexed post-seed child turns");

  auto punct = index.search("parser.cpp OR NEAR/5 (foo:bar)");
  expect(punct.is_object() && punct.contains("results"),
         "FTS5 handled punctuation/operator query safely");

  // Compacted fork where history.size() < kept_messages must still be indexed.
  {
    Journal compact_fork(state, "", work);
    compact_fork.event("session_seed_end",
                       {{"inherited", true}, {"kept_messages", 40}});
    compact_fork.checkpoint(Json::array({
        {{"role", "user"}, {"content", "compacted_fork_marker_xyz"}},
        {{"role", "assistant"}, {"content", "indexed after compaction"}},
    }));
  }
  {
    Journal long_run(state, "", work);
    Json hist = Json::array(
        {{{"role", "system"}, {"content", "sys"}},
         {{"role", "user"}, {"content", "precompaction_marker_qrs"}},
         {{"role", "assistant"}, {"content", "kept_tail_marker_tuv"}}});
    long_run.checkpoint(hist);
    hist.erase(1);
    hist.insert(hist.begin() + 1,
                {{"role", "user"}, {"content", "Active assignment: go"}});
    long_run.checkpoint(hist);
    hist.push_back({{"role", "assistant"}, {"content", "after_compact_wxy"}});
    long_run.checkpoint(hist);
  }
  for (const char *marker : {"precompaction_marker_qrs", "kept_tail_marker_tuv",
                             "after_compact_wxy"})
    expect(index.search(marker).at("total") == 1,
           string("compaction keeps earlier turns searchable once: ") + marker);

  // Reused tool_call_id across compaction and repeated user messages across
  // compaction/fork must all be indexed and searchable.
  {
    Journal reuse_j(state, "", work);
    Json h1 = Json::array({
        {{"role", "system"}, {"content", "sys"}},
        {{"role", "user"}, {"content", "repeat_across_compact_tok"}},
        {{"role", "assistant"},
         {"content", ""},
         {"tool_calls", Json::array({{{"id", "call_1"}}})}},
        {{"role", "tool"},
         {"tool_call_id", "call_1"},
         {"content", "tool_first_output_aaa"}},
    });
    reuse_j.checkpoint(h1);
    Json h2 = Json::array({
        {{"role", "system"}, {"content", "sys"}},
        {{"role", "user"}, {"content", "summary_compacted"}},
        {{"role", "user"}, {"content", "repeat_across_compact_tok"}},
        {{"role", "assistant"},
         {"content", ""},
         {"tool_calls", Json::array({{{"id", "call_1"}}})}},
        {{"role", "tool"},
         {"tool_call_id", "call_1"},
         {"content", "tool_second_output_bbb"}},
    });
    reuse_j.checkpoint(h2);
    Json h3 = h2;
    h3.push_back({{"role", "user"}, {"content", "repeat_across_compact_tok"}});
    reuse_j.checkpoint(h3);

    auto fork_info = fork_session(state, work, reuse_j, "fork");
    {
      Journal child_j(state, fork_info.at("id").get<string>(), work);
      auto ch = child_j.history;
      ch.push_back({{"role", "user"}, {"content", "repeat_across_compact_tok"}});
      child_j.checkpoint(ch);
    }

    expect(index.search("tool_first_output_aaa").at("total") == 1,
           "indexed first tool output with call_1");
    expect(index.search("tool_second_output_bbb").at("total") == 1,
           "indexed reused call_1 tool output after compaction");
    auto rep_hits = index.search("repeat_across_compact_tok");
    expect(rep_hits.at("total") == 3,
           "indexed repeated user messages across compaction and fork");
    fs::remove(reuse_j.path);
    fs::remove(state / (fork_info.at("id").get<string>() + ".jsonl"));
  }
  {
    const fs::path other = state / "damaged-index";
    fs::create_directories(other);
    save(other / "search.sqlite", string(8192, 'x'));
    SessionSearchIndex rebuilt(other);
    expect(rebuilt.search("anything").at("total") == 0,
           "a damaged search cache is rebuilt");
  }
  auto compact_hit = index.search("compacted_fork_marker_xyz");
  expect(compact_hit.at("total") == 1,
         "FTS5 indexed compacted fork with history smaller than kept_messages");

  // Cancelling a stale running job from a prior session marks it interrupted.
  {
    Journal stale_j(state, "", work);
    stale_j.event("shell_job", {{"id", "stale-1"},
                                {"role", "main"},
                                {"status", "running"},
                                {"command", "sleep 99"},
                                {"started_ms", now()},
                                {"timeout", 99}});
    ShellJobs jobs(stale_j);
    expect(jobs.query("main", "stale-1", false).at("status") == "interrupted" &&
               jobs.query("main", "", false).at(0).at("status") == "interrupted",
           "stale jobs must not appear alive before cancellation");
    auto cancelled = jobs.query("main", "stale-1", true);
    expect(cancelled.at("status") == "interrupted",
           "stale running job cancel marks interrupted");
    bool saw_interrupted = false;
    for (const auto &row : stale_j.insights("shell_jobs"))
      if (row.value("id", "") == "stale-1" &&
          row.value("status", "") == "interrupted")
        saw_interrupted = true;
    expect(saw_interrupted, "stale job interrupted state persisted in journal");
  }
}

void test_lsp(const string &mock_lsp_bin) {
  const string sample = "a\xF0\x9F\x9A\x80\xC3\xA9x";
  expect(utf8_col_to_utf16(sample, 1) == 0 &&
             utf8_col_to_utf16(sample, 2) == 1 &&
             utf8_col_to_utf16(sample, 3) == 3 &&
             utf8_col_to_utf16(sample, 4) == 4,
         "utf8_col_to_utf16 surrogate pair offsets");
  expect(utf16_col_to_utf8(sample, 0) == 1 &&
             utf16_col_to_utf8(sample, 1) == 2 &&
             utf16_col_to_utf8(sample, 2) == 2 &&
             utf16_col_to_utf8(sample, 3) == 3 &&
             utf16_col_to_utf8(sample, 4) == 4,
         "utf16_col_to_utf8 reverse offsets");

  Json bad_cfg = {
      {"lsp",
       {{"servers",
         {{"s1", {{"command", mock_lsp_bin}, {"extensions", {{".cpp", "cpp"}}}}},
          {"s2",
           {{"command", mock_lsp_bin}, {"extensions", {{"CPP", "cpp"}}}}}}}}}};
  expect_throws([&] { (void)parse_lsp_config(bad_cfg); },
                "duplicate LSP extension rejected atomically");

  TempDir tmp("lsp");
  auto ws = tmp.path / "ws";
  fs::create_directories(ws);
  save(ws / "demo.cpp", sample + "\nint foo() { return 1; }\n");
  save(ws / "redact_hover.cpp", "int secret_fn() { return 0; }\n");
  save(ws / ".env", "API_KEY=placeholder\n");
  save(tmp.path / "outside.cpp", "int outside = 1;\n");
  fs::create_symlink(tmp.path / "outside.cpp", ws / "escape.cpp");

  auto make_cfg = [&](vector<string> args, int timeout_ms = 5000) -> Json {
    return {{"lsp",
             {{"servers",
               {{"mock",
                 {{"command", mock_lsp_bin},
                  {"args", args},
                  {"extensions", {{".cpp", "cpp"}}},
                  {"request_timeout_ms", timeout_ms},
                  {"shutdown_timeout_ms", 1000}}}}}}}};
  };

  {
    LspPool pool(ws, make_cfg({}));
    expect_throws([&] { pool.query("definition", "../outside.cpp", 1, 1); },
                  "LSP rejects traversal");
    expect_throws([&] { pool.query("definition", "escape.cpp", 1, 1); },
                  "LSP rejects symlink escape");
    expect_throws([&] { pool.query("definition", ".env", 1, 1); },
                  "LSP rejects protected .env");
    expect(pool.status().at("active_instances").empty(),
           "read-before-spawn never spawned server for rejected paths");

    auto def = pool.query("definition", "demo.cpp", 1, 3);
    expect(def.at("locations").size() == 1 &&
               def.at("locations").at(0).at("path") == "demo.cpp" &&
               def.at("locations").at(0).at("line") == 1 &&
               def.at("locations").at(0).at("column") == 3,
           "LSP definition UTF-16 surrogate roundtrip");

    auto refs = pool.query("references", "demo.cpp", 2, 5);
    expect(refs.at("locations").size() == 2,
           "LSP references with includeDeclaration=true");

    auto impl = pool.query("implementation", "demo.cpp", 2, 5);
    expect(impl.at("locations").size() == 1, "LSP implementation");

    auto hov = pool.query("hover", "redact_hover.cpp", 1, 5);
    auto hov_s = dump(hov);
    expect(hov_s.find("testsecret") == string::npos &&
               hov_s.find("[redacted]") != string::npos,
           "LSP hover redacts leaked secret");

    auto syms = pool.query("symbols", "demo.cpp");
    expect(syms.at("symbols").size() >= 1, "LSP document symbols");

    auto stopped = pool.shutdown_all();
    expect(stopped.at("stopped") == 1, "LSP clean shutdown_all");
  }

  {
    // Workspace plugins run inside the server and must not see provider keys.
    setenv("FIXTURE_LSP_API_KEY", "inherited-credential", 1);
    setenv("FIXTURE_LSP_ROOT", "ordinary", 1);
    const auto seen = (tmp.path / "lsp-env").string();
    auto cfg = make_cfg({});
    auto &server = cfg["lsp"]["servers"]["mock"];
    server["command"] = "/bin/sh";
    server["args"] = Json::array(
        {"-c", "env > \"$1\"; exec \"$2\"", "sh", seen, mock_lsp_bin});
    server["env"] = {{"EXPLICIT_LSP_TOKEN", "configured"}};
    LspPool pool(ws, cfg);
    (void)pool.query("definition", "demo.cpp", 1, 1);
    unsetenv("FIXTURE_LSP_API_KEY");
    unsetenv("FIXTURE_LSP_ROOT");
    const auto env_text = read_file(seen, 1 << 20);
    expect(env_text.find("inherited-credential") == string::npos &&
               env_text.find("FIXTURE_LSP_ROOT=ordinary") != string::npos &&
               env_text.find("EXPLICIT_LSP_TOKEN=configured") != string::npos,
           "LSP server environment withholds inherited credentials");
  }

  {
    LspPool pool(ws, make_cfg({"--unsolicited-request"}));
    auto res = pool.query("definition", "demo.cpp", 1, 1);
    expect(res.at("locations").size() == 1,
           "LSP replied to unsolicited server request without deadlock");
  }

  {
    auto marker = (tmp.path / "crashed.flag").string();
    LspPool pool(ws, make_cfg({"--crash-once", marker}));
    auto res = pool.query("definition", "demo.cpp", 1, 1);
    expect(fs::exists(marker) && res.at("locations").size() == 1,
           "LSP recovered transparently from single server crash");
  }

  {
    LspPool pool(ws, make_cfg({"--bad-encoding"}));
    expect_throws([&] { pool.query("definition", "demo.cpp", 1, 1); },
                  "LSP rejects non-utf-16 positionEncoding");
  }

  {
    LspPool pool(ws, make_cfg({"--hang"}, 1000));
    auto t0 = chrono::steady_clock::now();
    expect_throws([&] { pool.query("definition", "demo.cpp", 1, 1); },
                  "LSP times out on hanging server");
    auto ms = chrono::duration_cast<chrono::milliseconds>(
                  chrono::steady_clock::now() - t0)
                  .count();
    expect(ms < 4500, "LSP timeout and teardown stayed bounded");
  }
}

void test_engine_and_cli_integration(const string &mock_lsp_bin,
                                     const string &makorin_bin) {
  TempDir tmp("e2e");
  auto work = tmp.path / "project";
  auto state = tmp.path / "state";
  auto bridge_dir = tmp.path / "bridge";
  fs::create_directories(work);
  private_dir(state);
  private_dir(bridge_dir);
  save(work / "hello.cpp", "int greet() { return 7; }\n");

  auto isolated_config = tmp.path / "home" / ".config";
  setenv("XDG_CONFIG_HOME", isolated_config.c_str(), 1);
  setenv("YUNUSBRIDGE_DIR", bridge_dir.c_str(), 1);
  const auto prev_cwd = fs::current_path();
  fs::current_path(work);
  try {
    Journal j(state, "", work);
    Bridge b(j.id, work);
    Json cfg = {{"model", "ollama/test"},
                {"sub_model", ""},
                {"decision_model", ""},
                {"embedding_model", ""},
                {"review_model", ""},
                {"mcp", Json::object()},
                {"spill_inline_bytes", 1024},
                {"lsp",
                 {{"servers",
                   {{"mock",
                     {{"command", mock_lsp_bin},
                      {"extensions", {{".cpp", "cpp"}}}}}}}}}};

    int step = 0;
    string captured_spill_id;
    Provider scripted = [&](const Json &, const string &, const Json &messages,
                            const Json &, const string &) -> Json {
      ++step;
      if (step == 1) {
        save(work / "big.txt", string(3000, 'Z') + "\nNEEDLE_LINE_END\n");
        return {{"text", ""},
                {"calls",
                 Json::array(
                     {{{"id", "c_lsp"},
                       {"name", "lsp"},
                       {"args",
                        {{"op", "definition"},
                         {"path", "hello.cpp"},
                         {"line", 1},
                         {"column", 5}}}},
                      {{"id", "c_big"},
                       {"name", "read"},
                       {"args", {{"path", "big.txt"}, {"line", 1}, {"count", 20}}}}})},
                {"message",
                 {{"role", "assistant"},
                  {"content", ""},
                  {"tool_calls",
                   Json::array(
                       {{{"id", "c_lsp"},
                         {"type", "function"},
                         {"function",
                          {{"name", "lsp"},
                           {"arguments",
                            R"({"op":"definition","path":"hello.cpp","line":1,"column":5})"}}}},
                        {{"id", "c_big"},
                         {"type", "function"},
                         {"function",
                          {{"name", "read"},
                           {"arguments",
                            R"({"path":"big.txt","line":1,"count":20})"}}}}})}}},
                {"usage",
                 {{"input", 100}, {"output", 20}, {"cached", 0}, {"cost", 0.0}}}};
      }
      if (step == 2) {
        for (const auto &m : messages) {
          if (m.value("role", "") == "tool" &&
              m.value("tool_call_id", "") == "c_big") {
            auto parsed =
                Json::parse(m.at("content").get<string>(), nullptr, false);
            if (parsed.is_object() && parsed.value("spilled", false))
              captured_spill_id = parsed.at("spill_id").get<string>();
          }
        }
        expect(!captured_spill_id.empty(),
               "oversized read output spilled automatically in Engine::loop");
        Json rs_args = {{"id", captured_spill_id}, {"query", "NEEDLE_LINE_END"}};
        return {{"text", ""},
                {"calls",
                 Json::array({{{"id", "c_spill"},
                               {"name", "read_spill"},
                               {"args", rs_args}}})},
                {"message",
                 {{"role", "assistant"},
                  {"content", ""},
                  {"tool_calls",
                   Json::array(
                       {{{"id", "c_spill"},
                         {"type", "function"},
                         {"function",
                          {{"name", "read_spill"},
                           {"arguments", dump(rs_args)}}}}})}}},
                {"usage",
                 {{"input", 120}, {"output", 20}, {"cached", 0}, {"cost", 0.0}}}};
      }
      bool saw_needle = false;
      for (const auto &m : messages)
        if (m.value("tool_call_id", "") == "c_spill" &&
            m.value("content", "").find("NEEDLE_LINE_END") != string::npos)
          saw_needle = true;
      expect(saw_needle, "read_spill retrieved spilled needle");
      return {{"text", "Verified LSP and spill retrieval."},
              {"calls", Json::array()},
              {"message",
               {{"role", "assistant"},
                {"content", "Verified LSP and spill retrieval."}}},
              {"usage",
               {{"input", 140}, {"output", 15}, {"cached", 0}, {"cost", 0.0}}}};
    };

    Engine engine(j, b, cfg, [](string, string) {}, scripted);
    auto ans = engine.ask("Check lsp and spill");
    expect(ans.find("Verified LSP") != string::npos, "Engine E2E answer");
    expect(engine.lsp_status().at("servers").size() == 1,
           "Engine::lsp_status reports configured server");
    expect(engine.spills("").size() >= 1, "Engine::spills lists spill");
    engine.lsp_shutdown();
  } catch (...) {
    fs::current_path(prev_cwd);
    throw;
  }
  fs::current_path(prev_cwd);

  auto home = tmp.path / "home";
  fs::create_directories(home);
  setenv("HOME", home.c_str(), 1);
  setenv("XDG_CONFIG_HOME", (home / ".config").c_str(), 1);
  setenv("XDG_STATE_HOME", (home / ".local/state").c_str(), 1);
  setenv("NO_COLOR", "1", 1);
  setenv("YUNUSBRIDGE_DIR", bridge_dir.c_str(), 1);

  auto cli_res = run({work.string(), makorin_bin},
                     "/title CLI Smoke Title\n/title\n/lsp status\n/spills\n"
                     "/lineage\n/quit\n",
                     10, 65536);
  expect(cli_res.code == 0 &&
             cli_res.out.find("CLI Smoke Title") != string::npos &&
             cli_res.out.find("(current)\n") != string::npos &&
             cli_res.out.find("\"servers\"") != string::npos,
         "CLI slash commands /title, /lsp, /spills, /lineage succeeded: " +
             cli_res.out + " | " + cli_res.err);
}

} // namespace

int main(int argc, char **argv) {
  if (argc < 3) {
    cerr << "Usage: deepseek_harness_tests <mock_lsp> <makorin>\n";
    return 2;
  }
  try {
    test_raii();
    cout << "PASS test_raii\n";
    test_secrets();
    cout << "PASS test_secrets\n";
    test_guards();
    cout << "PASS test_guards\n";
    test_spill();
    cout << "PASS test_spill\n";
    test_session_ops_and_search();
    cout << "PASS test_session_ops_and_search\n";
    test_lsp(argv[1]);
    cout << "PASS test_lsp\n";
    test_engine_and_cli_integration(argv[1], argv[2]);
    cout << "PASS test_engine_and_cli_integration\n";
    return 0;
  } catch (const exception &e) {
    cerr << e.what() << "\n";
    return 1;
  }
}
