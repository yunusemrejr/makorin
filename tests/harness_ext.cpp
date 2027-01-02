#include "accounting.hpp"
#include "actions.hpp"
#include "context.hpp"
#include "diffapply.hpp"
#include "engine.hpp"
#include "hooks.hpp"
#include "loopback.hpp"
#include "plan.hpp"
#include "profiles.hpp"
#include "provider.hpp"
#include "raii.hpp"
#include "repository.hpp"
#include "runtime.hpp"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <optional>
#include <set>
#include <signal.h>
#include <source_location>
#include <stdexcept>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {
namespace fs = std::filesystem;
using mk::Json;

void check(bool ok, std::string_view msg,
           std::source_location where = std::source_location::current()) {
  if (!ok) {
    throw std::runtime_error(std::string(msg) + " (line " +
                             std::to_string(where.line()) + ")");
  }
}

template <class F>
void expect_throw(F &&fn, const std::string &substr = {},
                  std::source_location where = std::source_location::current()) {
  try {
    fn();
  } catch (const std::exception &e) {
    if (!substr.empty() &&
        std::string(e.what()).find(substr) == std::string::npos) {
      throw std::runtime_error(
          "expected exception containing '" + substr + "', got '" + e.what() +
          "' (line " + std::to_string(where.line()) + ")");
    }
    return;
  }
  throw std::runtime_error("expected exception (line " +
                           std::to_string(where.line()) + ")");
}

void write_text(const fs::path &p, const std::string &data,
                mode_t mode = 0644) {
  if (p.has_parent_path())
    fs::create_directories(p.parent_path());
  std::ofstream out(p, std::ios::binary | std::ios::trunc);
  if (!out)
    throw std::runtime_error("cannot write fixture file: " + p.string());
  out.write(data.data(), static_cast<std::streamsize>(data.size()));
  out.close();
  ::chmod(p.c_str(), mode);
}

std::string read_text(const fs::path &p) {
  std::ifstream in(p, std::ios::binary);
  if (!in)
    return {};
  return {std::istreambuf_iterator<char>(in),
          std::istreambuf_iterator<char>()};
}

bool env_contains(const std::vector<std::string> &env, const std::string &key,
                  std::string *val_out = nullptr) {
  const std::string prefix = key + "=";
  for (const auto &e : env) {
    if (e.starts_with(prefix)) {
      if (val_out)
        *val_out = e.substr(prefix.size());
      return true;
    }
  }
  return false;
}

struct ScopedEnvVar {
  std::string name;
  std::optional<std::string> old;
  explicit ScopedEnvVar(const char *k, const char *v) : name(k) {
    if (const char *cur = std::getenv(k))
      old = cur;
    if (v)
      ::setenv(k, v, 1);
    else
      ::unsetenv(k);
  }
  ~ScopedEnvVar() {
    if (old)
      ::setenv(name.c_str(), old->c_str(), 1);
    else
      ::unsetenv(name.c_str());
  }
  ScopedEnvVar(const ScopedEnvVar &) = delete;
  ScopedEnvVar &operator=(const ScopedEnvVar &) = delete;
};

struct TempWorkspace {
  fs::path old_cwd = fs::current_path();
  fs::path dir;
  fs::path root;
  fs::path state;
  std::vector<std::pair<std::string, std::optional<std::string>>> old_env;

  explicit TempWorkspace(const char *prefix = "/tmp/makorin-ext-XXXXXX") {
    std::string tmpl = prefix;
    if (!::mkdtemp(tmpl.data()))
      throw std::runtime_error("mkdtemp failed");
    dir = fs::canonical(tmpl);
    for (const char *k : {"HOME", "XDG_CONFIG_HOME", "XDG_STATE_HOME",
                          "XDG_RUNTIME_DIR", "YUNUSBRIDGE_DIR"}) {
      const char *p = std::getenv(k);
      old_env.emplace_back(k, p ? std::optional<std::string>(p) : std::nullopt);
      fs::path sub = dir / k;
      fs::create_directories(sub);
      ::setenv(k, sub.c_str(), 1);
    }
    root = dir / "root";
    state = dir / "state";
    fs::create_directories(root);
    fs::create_directories(state);
    fs::current_path(root);
  }
  ~TempWorkspace() {
    mk::interrupted = 0;
    std::error_code ec;
    fs::current_path(old_cwd, ec);
    for (const auto &[k, v] : old_env) {
      if (v)
        ::setenv(k.c_str(), v->c_str(), 1);
      else
        ::unsetenv(k.c_str());
    }
    fs::remove_all(dir, ec);
  }
  TempWorkspace(const TempWorkspace &) = delete;
  TempWorkspace &operator=(const TempWorkspace &) = delete;
};

Json make_answer(const std::string &text) {
  return {{"text", text},
          {"message", {{"role", "assistant"}, {"content", text}}},
          {"calls", Json::array()},
          {"usage",
           {{"input", 100}, {"output", 10}, {"cached", 20}, {"cost", 0.01}}}};
}

Json make_call(const std::string &id, const std::string &name, Json args) {
  return {{"id", id}, {"name", name}, {"args", std::move(args)}};
}

Json make_calls(Json c) {
  Json wire = Json::array();
  for (const auto &x : c) {
    wire.push_back(
        {{"id", x["id"]},
         {"type", "function"},
         {"function",
          {{"name", x["name"]}, {"arguments", x["args"].dump()}}}});
  }
  Json r = make_answer("");
  r["calls"] = std::move(c);
  r["message"] = {
      {"role", "assistant"}, {"content", nullptr}, {"tool_calls", wire}};
  return r;
}

Json base_config() {
  return {{"model", "chatgpt/default"},
          {"sub_model", "deepseek/deepseek-chat"},
          {"review_model", "gemini/default"},
          {"decision_model", ""},
          {"embedding_model", ""},
          {"mcp", Json::object()},
          {"effort", "high"},
          {"context_bytes", 30000}};
}

void init_git_repo(const fs::path &dir) {
  auto git = [&](std::vector<std::string> args) {
    args.insert(args.begin(), {"/usr/bin/git", "-C", dir.string()});
    auto r = mk::run(args, "", 10, 65536);
    if (r.code != 0)
      throw std::runtime_error("git fixture failed: " + r.err);
  };
  git({"init", "-q"});
  git({"config", "user.name", "Test"});
  git({"config", "user.email", "test@example.invalid"});
}

void test_hooks_unit_and_subprocess(const fs::path &root) {
  // Pattern matching
  check(mk::match_hook_pattern("edit", "edit"), "exact match");
  check(!mk::match_hook_pattern("edit", "edit2"), "exact mismatch");
  check(mk::match_hook_pattern("edit|shell", "shell"), "alternation match");
  check(mk::match_hook_pattern("^(edit|shell)$", "edit"), "anchored group");
  check(!mk::match_hook_pattern("^(edit|shell)$", "editor"),
        "anchored group rejects suffix");
  check(mk::match_hook_pattern("mcp__git__.*", "mcp__git__list"),
        "regex .* wildcard");
  check(mk::match_hook_pattern("re?d", "read"), "single char wildcard ?");
  check(mk::match_hook_pattern("mcp__*", "mcp__fs__read"), "glob * wildcard");

  // ReDoS resistance: pathological repeating wildcard pattern finishes rapidly.
  std::string evil = std::string(30, '*') + "x";
  std::string input(1000, 'a');
  auto t0 = std::chrono::steady_clock::now();
  check(!mk::match_hook_pattern(evil, input), "evil pattern must not match");
  auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - t0)
                        .count();
  check(elapsed_ms < 500, "match_hook_pattern ReDoS check exceeded 500ms");

  // parse_hooks: all 4 events, string + argv, _comment/_examples ignored
  Json valid = {
      {"_comment", "ignored"},
      {"_examples", Json::array({1, 2})},
      {"tool.before",
       Json::array({{{"command", "exit 0"},
                     {"matcher", "edit|shell"},
                     {"timeout", 5},
                     {"fail_closed", true},
                     {"env_passthrough", Json::array({"CUSTOM_ALLOWED"})},
                     {"_note", "ignored"}}})},
      {"tool.after",
       Json::array({{{"command", Json::array({"/bin/sh", "-c", "exit 0"})}}})},
      {"agent.start", Json::array({{{"command", "echo hi"}}})},
      {"agent.end", Json::array({{{"command", "true"}}})},
  };
  auto defs = mk::parse_hooks(valid);
  check(defs.size() == 4, "parse_hooks expected 4 definitions");

  // Strict validation failures
  for (const char *matcher : {"edit(_file)?", "[es]dit", "edit||shell", "mcp_+"})
    expect_throw([&] {
      mk::parse_hooks({{"tool.before",
                        Json::array({{{"command", "true"}, {"matcher", matcher}}})}});
    }, "matcher");
  expect_throw([] { mk::parse_hooks({{"bad.event", Json::array()}}); },
               "unknown event");
  expect_throw([] {
    mk::parse_hooks(
        {{"tool.before", Json::array({{{"command", "true"}, {"bogus", 1}}})}});
  },
               "unknown key");
  expect_throw([] {
    mk::parse_hooks(
        {{"tool.before", Json::array({{{"command", "true"}, {"timeout", 0}}})}});
  });
  expect_throw([] {
    mk::parse_hooks({{"tool.before",
                      Json::array({{{"command", "true"}, {"timeout", -5}}})}});
  });
  expect_throw([] {
    mk::parse_hooks({{"tool.before",
                      Json::array({{{"command", "true"}, {"timeout", true}}})}});
  });
  expect_throw([] {
    mk::parse_hooks({{"agent.start",
                      Json::array({{{"command", "true"}, {"matcher", "x"}}})}});
  },
               "matcher");
  expect_throw([] {
    mk::parse_hooks(
        {{"tool.after",
          Json::array({{{"command", "true"}, {"fail_closed", true}}})}});
  },
               "fail_closed");
  expect_throw([] {
    mk::parse_hooks(
        {{"tool.before",
          Json::array({{{"command", "true"},
                        {"env_passthrough", Json::array({"LD_PRELOAD"})}}})}});
  },
               "LD_PRELOAD");
  expect_throw([] {
    mk::parse_hooks(
        {{"tool.before",
          Json::array({{{"command", "true"},
                        {"env_passthrough", Json::array({"BASH_ENV"})}}})}});
  },
               "BASH_ENV");

  // scrubbed_hook_env
  {
    ScopedEnvVar g1("OPENAI_API_KEY", "sk-super-secret-value");
    ScopedEnvVar g2("TEST_SECRET_TOKEN", "tok-very-secret");
    ScopedEnvVar g3("LD_PRELOAD", "/tmp/evil.so");
    ScopedEnvVar g4("BASH_ENV", "/tmp/evil.sh");
    ScopedEnvVar g5("CUSTOM_PASS_TOKEN", "allowed-value");
    ScopedEnvVar g6("SHELLOPTS", "xtrace");
    ScopedEnvVar g7("GLIBC_TUNABLES", "glibc.malloc.check=1");
    auto env = mk::scrubbed_hook_env(
        {"CUSTOM_PASS_TOKEN", "LD_PRELOAD", "SHELLOPTS", "GLIBC_TUNABLES"});
    check(!env_contains(env, "OPENAI_API_KEY"), "OPENAI_API_KEY leaked");
    check(!env_contains(env, "TEST_SECRET_TOKEN"), "TEST_SECRET_TOKEN leaked");
    check(!env_contains(env, "LD_PRELOAD"), "LD_PRELOAD leaked");
    check(!env_contains(env, "BASH_ENV"), "BASH_ENV leaked");
    check(!env_contains(env, "SHELLOPTS"), "SHELLOPTS leaked");
    check(!env_contains(env, "GLIBC_TUNABLES"), "GLIBC_TUNABLES leaked");
    std::string val;
    check(env_contains(env, "CUSTOM_PASS_TOKEN", &val) &&
              val == "allowed-value",
          "explicit env_passthrough variable missing");
  }

  // Real subprocesses via HookRunner
  {
    mk::HookRunner path_runner(
        mk::parse_hooks({{"tool.before",
                          Json::array({{{"command",
                                         Json::array({"sh", "-c", "exit 0"})}}})}}),
        root);
    check(!path_runner.before_tool("read", Json::object(), "c0", false, "s1")
               .has_value(),
          "HookRunner must resolve PATH command (sh) via execve");
  }
  {
    mk::HookRunner allow_runner(
        mk::parse_hooks(
            {{"tool.before", Json::array({{{"command", "exit 0"}}})}}),
        root);
    check(!allow_runner.before_tool("read", Json::object(), "c1", false, "s1")
               .has_value(),
          "tool.before exit 0 must allow");
  }
  {
    mk::HookRunner block_runner(
        mk::parse_hooks({{"tool.before",
                          Json::array({{{"command", "echo denied >&2; exit 2"}}})}}),
        root);
    auto reason =
        block_runner.before_tool("edit", Json::object(), "c2", false, "s1");
    check(reason.has_value() && reason->find("denied") != std::string::npos,
          "tool.before exit 2 must block with stderr");
  }
  {
    mk::HookRunner fail_open(
        mk::parse_hooks(
            {{"tool.before", Json::array({{{"command", "exit 1"}}})}}),
        root);
    check(!fail_open.before_tool("edit", Json::object(), "c3", false, "s1")
               .has_value(),
          "tool.before exit 1 defaults to allow");

    mk::HookRunner fail_closed(
        mk::parse_hooks({{"tool.before",
                          Json::array({{{"command", "exit 1"},
                                        {"fail_closed", true}}})}}),
        root);
    auto reason =
        fail_closed.before_tool("edit", Json::object(), "c4", false, "s1");
    check(reason.has_value(), "tool.before exit 1 with fail_closed must block");
  }
  // A container without an init that reaps orphans keeps killed ones as zombies.
  auto process_ended = [](pid_t pid, int tries) {
    for (; tries > 0; --tries) {
      std::ifstream stat("/proc/" + std::to_string(pid) + "/stat");
      std::string line;
      if (!std::getline(stat, line) || line.find(") Z") != std::string::npos)
        return true;
      ::usleep(50000);
    }
    return false;
  };
  {
    // Short timeout kills spawned child process group and blocks fail_closed.
    fs::path pidfile = root / "hook_child.pid";
    std::string cmd = "sh -c 'sleep 30 & echo $! > \"" + pidfile.string() +
                      "\"; wait'";
    mk::HookRunner timeout_runner(
        mk::parse_hooks({{"tool.before",
                          Json::array({{{"command", cmd},
                                        {"timeout", 0.3},
                                        {"fail_closed", true}}})}}),
        root);
    auto reason =
        timeout_runner.before_tool("shell", Json::object(), "c5", false, "s1");
    check(reason.has_value() &&
              reason->find("timed out") != std::string::npos,
          "tool.before timeout must block with fail_closed");
    std::string pid_str = read_text(pidfile);
    if (!pid_str.empty()) {
      pid_t child_pid = static_cast<pid_t>(std::stol(pid_str));
      check(process_ended(child_pid, 15),
            "timeout hook must kill process group");
    }
  }
  {
    // A descendant that ignores SIGTERM must not outlive its hook.
    fs::path pidfile = root / "hook_stubborn.pid";
    std::string cmd = "sh -c 'trap \"\" TERM; echo $$ > \"" + pidfile.string() +
                      "\"; while :; do sleep 1; done' & wait";
    mk::HookRunner stubborn(
        mk::parse_hooks({{"tool.before", Json::array({{{"command", cmd},
                                                       {"timeout", 0.5}}})}}),
        root);
    (void)stubborn.before_tool("shell", Json::object(), "c5b", false, "s1");
    const auto pid_str = read_text(pidfile);
    check(!pid_str.empty(), "stubborn hook child must start");
    const auto child_pid = static_cast<pid_t>(std::stol(pid_str));
    const bool dead = process_ended(child_pid, 20);
    if (!dead)
      ::kill(child_pid, SIGKILL);
    check(dead, "timed-out hook left a SIGTERM-resistant descendant");
  }
  {
    // A descendant must be killed even when the hook leader exits normally.
    fs::path pidfile = root / "hook_orphan.pid";
    std::string cmd =
        "sh -c 'trap \"\" TERM; echo $$ > \"" + pidfile.string() +
        "\"; while :; do sleep 1; done' </dev/null >/dev/null 2>&1 & "
        "while [ ! -s \"" + pidfile.string() + "\" ]; do sleep 0.01; done; "
        "exit 0";
    mk::HookRunner orphan(
        mk::parse_hooks({{"tool.before", Json::array({{{"command", cmd},
                                                       {"timeout", 5}}})}}),
        root);
    check(!orphan.before_tool("shell", Json::object(), "c5d", false, "s1")
               .has_value(),
          "normal-exit hook with background child must allow");
    const auto pid_str = read_text(pidfile);
    check(!pid_str.empty(), "normal-exit hook child must start");
    const auto child_pid = static_cast<pid_t>(std::stol(pid_str));
    const bool dead = process_ended(child_pid, 20);
    if (!dead)
      ::kill(child_pid, SIGKILL);
    check(dead, "normal-exit hook left a descendant running");
  }
  {
    // Children regain the default SIGPIPE action that Makorin itself ignores.
    const auto previous = ::signal(SIGPIPE, SIG_IGN);
    const std::string loop = "while :; do echo x; done | head -1";
    mk::HookRunner piped(
        mk::parse_hooks({{"tool.before", Json::array({{{"command", loop},
                                                       {"timeout", 3},
                                                       {"fail_closed", true}}})}}),
        root);
    const auto blocked =
        piped.before_tool("shell", Json::object(), "c5c", false, "s1");
    const auto direct = mk::run({"/bin/sh", "-c", loop}, "", 3, 4096);
    ::signal(SIGPIPE, previous);
    check(!blocked.has_value(), "hook pipeline must end on a closed pipe");
    check(direct.code == 0 && direct.out == "x\n",
          "command pipeline must end on a closed pipe");
  }
  {
    // Cancel callback interrupts running hook and blocks.
    std::atomic<int> polls{0};
    mk::HookRunner cancel_runner(
        mk::parse_hooks({{"tool.before",
                          Json::array({{{"command", "sleep 10"},
                                        {"timeout", 10}}})}}),
        root);
    auto reason = cancel_runner.before_tool(
        "shell", Json::object(), "c6", false, "s1",
        [&] { return ++polls >= 2; });
    check(reason.has_value() &&
              reason->find("interrupted") != std::string::npos,
          "cancelled tool.before hook must block");
  }
  {
    // tool.after exit 2 feedback vs exit 0 empty.
    mk::HookRunner after_fb(
        mk::parse_hooks(
            {{"tool.after",
              Json::array({{{"command", "echo check-lint >&2; exit 2"}}})}}),
        root);
    auto fb = after_fb.after_tool("edit", Json::object(), "c7", false, "ok",
                                  true, "s1");
    check(fb.find("[tool.after hook feedback") != std::string::npos &&
              fb.find("check-lint") != std::string::npos,
          "tool.after exit 2 must return feedback with stderr");

    mk::HookRunner after_ok(
        mk::parse_hooks(
            {{"tool.after", Json::array({{{"command", "exit 0"}}})}}),
        root);
    check(after_ok
              .after_tool("edit", Json::object(), "c8", false, "ok", true, "s1")
              .empty(),
          "tool.after exit 0 must return empty feedback");
  }
  {
    // agent.start stdout context + >64 KiB cap without deadlock.
    mk::HookRunner start_ok(
        mk::parse_hooks(
            {{"agent.start", Json::array({{{"command", "echo start-ctx"}}})}}),
        root);
    check(start_ok.agent_start("hi", "s1") == "start-ctx",
          "agent.start exit 0 must return stdout");

    mk::HookRunner start_big(
        mk::parse_hooks(
            {{"agent.start",
              Json::array({{{"command",
                             "head -c 131072 /dev/zero | tr '\\0' 'X'"},
                            {"timeout", 5}}})}}),
        root);
    auto big = start_big.agent_start("hi", "s1");
    check(!big.empty() && big.size() <= 9000,
          "agent.start >64 KiB output must be drained and capped");
  }
  {
    // agent.end runs async and writes marker verified after drain().
    fs::path marker = root / "agent_end.marker";
    mk::HookRunner end_runner(
        mk::parse_hooks(
            {{"agent.end",
              Json::array({{{"command",
                             "cat > \"" + marker.string() + "\""}}})}}),
        root);
    end_runner.agent_end("prompt", "answer", "done", "s1");
    end_runner.drain();
    auto text = read_text(marker);
    check(text.find("\"status\":\"done\"") != std::string::npos,
          "agent.end marker missing after drain()");
  }
}

void test_plan_session(const fs::path &state) {
  mk::PlanSession ps(state, "mk-plan-test");
  ps.enter_plan();
  check(ps.is_plan(), "PlanSession should be in plan mode");
  struct stat dir_st{}, file_st{};
  check(::stat(ps.plan_path().parent_path().c_str(), &dir_st) == 0 &&
            (dir_st.st_mode & 0777) == 0700,
        "plans dir must have 0700 mode");
  check(::stat(ps.plan_path().c_str(), &file_st) == 0 &&
            (file_st.st_mode & 0777) == 0600,
        "plan file must have 0600 mode");

  // Default-deny policy checks
  for (const char *blocked_tool : {"edit", "mcp_call", "note", "send_peer"}) {
    check(ps.check_tool_allowed(blocked_tool, Json::object(), false).has_value(),
          "plan mode must block mutating tool");
  }
  check(ps.check_tool_allowed("shell", {{"outputs", Json::array({"a.txt"})}},
                              false)
            .has_value(),
        "plan mode must block shell with outputs");
  check(ps.check_tool_allowed("git", {{"view", "publish"}}, false).has_value(),
        "plan mode must block git publish");
  check(ps.check_tool_allowed("git", {{"view", "recover"}}, false).has_value(),
        "plan mode must block git recover");
  check(ps.check_tool_allowed(
              "parallel",
              {{"tasks", Json::array({{{"scope", Json::array({"x.cpp"})}}})}},
              false)
            .has_value(),
        "plan mode must block parallel with non-empty scope");

  for (const char *allowed_tool :
       {"read", "inspect", "search", "plan_file", "plan_exit", "todo_write"}) {
    check(!ps.check_tool_allowed(allowed_tool, Json::object(), false)
               .has_value(),
          "plan mode must allow read-only/plan tool");
  }
  check(!ps.check_tool_allowed("git", {{"view", "status"}}, false).has_value(),
        "plan mode must allow git status");
  check(!ps.check_tool_allowed("shell", {{"command", "ls"}}, false).has_value(),
        "plan mode must allow shell without outputs");
  check(!ps.check_tool_allowed(
               "parallel",
               {{"tasks", Json::array({{{"scope", Json::array()}}})}}, false)
             .has_value(),
        "plan mode must allow parallel with empty scope");

  // O_NOFOLLOW rejects symlink swap on plan path
  fs::path victim = state / "victim.md";
  write_text(victim, "secret");
  fs::remove(ps.plan_path());
  fs::create_symlink(victim, ps.plan_path());
  auto bad_write = ps.write_plan("overwrite attempt");
  check(!bad_write.value("ok", true), "write_plan must reject symlink target");
  auto bad_read = ps.read_plan();
  check(!bad_read.value("ok", true), "read_plan must reject symlink target");
  check(read_text(victim) == "secret", "symlink victim must stay untouched");
  // O_NONBLOCK prevents blocking when a FIFO occupies the plan path.
  fs::remove(ps.plan_path());
  check(::mkfifo(ps.plan_path().c_str(), 0600) == 0,
        "mkfifo at plan path failed");
  auto fifo_read = ps.read_plan();
  check(!fifo_read.value("ok", true) &&
            fifo_read.value("error", "").find("not a regular file") !=
                std::string::npos,
        "read_plan must reject FIFO without blocking");
  auto fifo_write = ps.write_plan("should fail");
  check(!fifo_write.value("ok", true),
        "write_plan must reject FIFO target");
  fs::remove(ps.plan_path());
}

void test_profiles_commands_guidance_todos(const fs::path &dir) {
  // tool_excluded
  check(mk::tool_excluded("edit", "edit"), "exact tool_excluded");
  check(mk::tool_excluded("mcp__git__*", "mcp__git__list"),
        "glob tool_excluded");
  check(mk::tool_excluded("mcp__git", "mcp__git__list"),
        "__-delimited prefix tool_excluded");
  check(!mk::tool_excluded("write", "todo_write"),
        "write must not match todo_write");

  // parse_frontmatter: block list + inline list, LF & CRLF
  auto fm_block = mk::parse_frontmatter(
      "---\nname: reviewer\ndescription: \"Read only\"\nexclude_tools:\n"
      "  - edit\n  - 'mcp__git__*'\n---\nBody line 1\nBody line 2\n");
  check(fm_block.name == "reviewer" && fm_block.description == "Read only" &&
            fm_block.exclude_tools ==
                std::vector<std::string>({"edit", "mcp__git__*"}) &&
            fm_block.body == "Body line 1\nBody line 2\n",
        "parse_frontmatter block list LF");

  auto fm_inline = mk::parse_frontmatter(
      "---\r\nname: fast\r\nexclude_tools: [edit, \"note\"]\r\n---\r\nHello\r\n");
  check(fm_inline.name == "fast" &&
            fm_inline.exclude_tools == std::vector<std::string>({"edit", "note"}) &&
            fm_inline.body == "Hello\r\n",
        "parse_frontmatter inline list CRLF");

  // discover_agents: precedence agent_paths > workspace .makorin/agents,
  // "default" reserved, symlink skipped.
  fs::path ws = dir / "ws_prof";
  fs::path cfg_agents = dir / "cfg_agents";
  fs::create_directories(ws / ".makorin/agents");
  fs::create_directories(cfg_agents);
  write_text(cfg_agents / "helper.md",
             "---\nname: helper\ndescription: from-config\n---\nCFG");
  write_text(ws / ".makorin/agents/helper.md",
             "---\nname: helper\ndescription: from-ws\n---\nWS");
  write_text(ws / ".makorin/agents/default.md",
             "---\nname: default\n---\nNOPE");
  fs::path outside = dir / "outside_agent.md";
  write_text(outside, "---\nname: linked\n---\nBAD");
  fs::create_symlink(outside, ws / ".makorin/agents/linked.md");
  Json pcfg = {{"agent_paths", Json::array({cfg_agents.string()})}};
  auto agents = mk::discover_agents(pcfg, ws);
  check(agents.count("helper") == 1 && agents.at("helper").prompt == "CFG" &&
            agents.at("helper").origin == "user",
        "agent_paths precedence");
  check(agents.count("default") == 0, "default agent must be reserved");
  check(agents.count("linked") == 0, "symlinked agent must be skipped");

  // discover_custom_commands + expand_command_template (single-pass)
  fs::create_directories(ws / ".makorin/commands");
  write_text(ws / ".makorin/commands/plan.md",
             "---\nname: plan\n---\nSHADOW");
  write_text(ws / ".makorin/commands/audit.md",
             "---\nname: audit\ndescription: Run audit\n---\n"
             "Dir=${path} Arg=$ARGUMENTS");
  auto cmds = mk::discover_custom_commands(Json::object(), ws, {"/plan"});
  check(cmds.count("plan") == 0, "reserved command must not be shadowed");
  check(cmds.count("audit") == 1, "custom command missing");
  auto expanded =
      mk::expand_command_template(cmds.at("audit").body, "literal ${path}", ws);
  auto can_ws = fs::weakly_canonical(ws).string();
  check(expanded == "Dir=" + can_ws + " Arg=literal ${path}",
        "expand_command_template must substitute single-pass only");

  // discover_project_guidance: upward walk stopping at git root, ignores symlink
  fs::path repo = dir / "guidance_repo";
  fs::path sub = repo / "a/b";
  fs::create_directories(sub);
  init_git_repo(repo);
  write_text(dir / "AGENTS.md", "OUTSIDE_REPO_MARKER");
  write_text(repo / "AGENTS.md", "PARENT_AGENTS_MARKER");
  write_text(repo / "a/AGENTS.md", "MIDDLE_AGENTS_MARKER");
  fs::path sym_target = dir / "sym_agents.md";
  write_text(sym_target, "SYMLINK_AGENTS_MARKER");
  fs::create_symlink(sym_target, sub / "AGENTS.md");
  fs::path extra_ctx = dir / "extra_ctx.md";
  write_text(extra_ctx, "EXTRA_CTX_MARKER");
  auto g = mk::discover_project_guidance(
      {{"context_paths", Json::array({extra_ctx.string()})}}, sub, 12000);
  auto p_mid = g.find("MIDDLE_AGENTS_MARKER");
  auto p_par = g.find("PARENT_AGENTS_MARKER");
  check(p_mid != std::string::npos && p_par != std::string::npos &&
            p_mid < p_par,
        "child AGENTS.md must appear before parent AGENTS.md");
  check(g.find("OUTSIDE_REPO_MARKER") == std::string::npos,
        "guidance walk must stop at git root");
  check(g.find("SYMLINK_AGENTS_MARKER") == std::string::npos,
        "symlinked AGENTS.md must be ignored");
  check(g.find("EXTRA_CTX_MARKER") != std::string::npos,
        "context_paths file missing");
  fs::path ssh_ctx = dir / ".ssh/notes.md";
  fs::path aws_ctx = dir / ".aws/config.txt";
  write_text(ssh_ctx, "SSH_SECRET_MARKER");
  write_text(aws_ctx, "AWS_SECRET_MARKER");
  auto g_sens = mk::discover_project_guidance(
      {{"context_paths", Json::array({ssh_ctx.string(), aws_ctx.string()})}},
      sub, 12000);
  check(g_sens.find("SSH_SECRET_MARKER") == std::string::npos,
        "discover_project_guidance must reject .ssh context_paths");
  check(g_sens.find("AWS_SECRET_MARKER") == std::string::npos,
        "discover_project_guidance must reject .aws context_paths");
  auto clipped = mk::discover_project_guidance(
      {{"context_paths", Json::array({extra_ctx.string()})}}, sub, 60);
  check(clipped.size() <= 60 &&
            clipped.find("truncated") != std::string::npos,
        "guidance clipping to max_bytes failed");

  // validate_todos / format_todos / todo_badge
  auto vt = mk::validate_todos(
      {{"todos",
        Json::array({{{"content", "Write tests"},
                      {"status", "in_progress"},
                      {"activeForm", "Writing tests"}},
                     {{"content", "Run checks"}, {"status", "completed"}}})}});
  check(vt.value("ok", false), "valid todos rejected");
  const auto &norm = vt.at("todos");
  check(norm[0].value("active_form", "") == "Writing tests" &&
            !norm[0].contains("activeForm"),
        "activeForm must normalize to active_form");
  check(mk::todo_badge(norm) == "1/2 tasks", "todo_badge mismatch");
  auto fmt = mk::format_todos(norm);
  check(fmt.find("[~] Write tests (Writing tests)") != std::string::npos &&
            fmt.find("[x] Run checks") != std::string::npos,
        "format_todos mismatch");
  // Omitted work stays owed until a status retires it.
  const Json first = mk::reconcile_todos(
      Json::array(),
      Json::array({{{"content", "Parse"}, {"status", "in_progress"}},
                   {{"content", "Test"},
                    {"status", "pending"},
                    {"depends_on", {"t1"}}}}));
  check(first.value("ok", false) && first["todos"][0]["id"] == "t1" &&
            first["todos"][1]["id"] == "t2",
        "new tasks need stable IDs");
  auto kept = mk::reconcile_todos(
      first["todos"],
      Json::array({{{"content", "Document"}, {"status", "pending"}}}));
  check(kept["todos"].size() == 3 && kept["carried"] == Json({"t1", "t2"}) &&
            kept["todos"][0]["id"] == "t3" &&
            kept["todos"][1]["status"] == "pending",
        "an update dropped unfinished tasks");
  auto early = mk::reconcile_todos(
      first["todos"],
      Json::array({{{"content", "Test"}, {"status", "completed"}}}));
  check(!early.value("ok", true) &&
            early.value("error", "").find("t2 cannot complete before") !=
                std::string::npos,
        "a task completed before its dependency");
  check(mk::reconcile_todos(
            first["todos"],
            Json::array({{{"id", "t2"}, {"content", "Test"},
                          {"status", "completed"},
                          {"depends_on", Json::array()}}}))
            .value("ok", false),
        "an empty list must clear a dependency");
  auto finished = mk::reconcile_todos(
      first["todos"],
      Json::array({{{"id", "t1"}, {"content", "Parse all"}, {"status", "completed"}, {"evidence", "abc"}},
                   {{"content", "Test"}, {"status", "pending"}, {"depends_on", {"t1"}}}}));
  auto later = mk::reconcile_todos(
      finished["todos"],
      Json::array({{{"content", "Test"}, {"status", "completed"}, {"depends_on", {"t1"}}}}));
  check(later.value("ok", false) && later["todos"].size() == 2 &&
            mk::open_todos(later["todos"]).empty(),
        "a finished dependency must survive while it is referenced");
  check(mk::reconcile_todos(
            later["todos"],
            Json::array({{{"content", "Next"}, {"status", "pending"}}}))["todos"]
                .size() == 1,
        "finished tasks should leave when omitted");
  check(!mk::reconcile_todos(Json::array(), Json::array({{{"content", "x"}, {"status", "blocked"}}})).value("ok", true) &&
            !mk::reconcile_todos(Json::array(), Json::array({{{"id", "a"}, {"content", "x"}, {"status", "pending"}, {"depends_on", {"b"}}},
                                                            {{"id", "b"}, {"content", "y"}, {"status", "pending"}, {"depends_on", {"a"}}}})).value("ok", true) &&
            !mk::reconcile_todos(Json::array(), Json::array({{{"content", "x"}, {"status", "pending"}, {"depends_on", {"zz"}}}})).value("ok", true),
        "missing reason, cycle or unknown dependency accepted");
  // A list journaled before tasks had IDs keeps matching by wording.
  const Json legacy = Json::array({{{"content", "Old"}, {"status", "pending"}}});
  check(mk::reconcile_todos(legacy, Json::array({{{"content", "Old"}, {"status", "completed"}}}))["todos"].size() == 1 &&
            mk::reconcile_todos(legacy, Json::array({{{"content", "New"}, {"status", "pending"}}}))["todos"].size() == 2,
        "legacy tasks were duplicated or lost");
  Json stuck = Json::array({{{"id", "t1"}, {"content", "Ship"}, {"status", "completed"}, {"basis", {"c1"}}},
                            {{"id", "t2"}, {"content", "Wait"}, {"status", "blocked"}, {"reason", "no key"}},
                            {{"id", "t3"}, {"content", "Gone"}, {"status", "superseded"}, {"reason", "dup"}}});
  check(mk::todo_badge(stuck) == "1/2 tasks · 1 stuck", "stuck badge mismatch");
  Json reopened;
  stuck = mk::reopen_todos(stuck, {"c1"}, reopened);
  check(reopened == Json({"t1"}) && stuck[0]["status"] == "pending",
        "a disproved basis must reopen its task");

  // Duplicate content without ID prefers the open task over a completed one.
  {
    const Json dup_open_first = Json::array(
        {{{"id", "t1"}, {"content", "Dup"}, {"status", "pending"}},
         {{"id", "t2"}, {"content", "Dup"}, {"status", "completed"}}});
    auto r1 = mk::reconcile_todos(
        dup_open_first,
        Json::array({{{"content", "Dup"}, {"status", "in_progress"}}}));
    check(r1.value("ok", false) && r1["todos"].size() == 1 &&
              r1["todos"][0]["id"] == "t1",
          "duplicate content must match open t1 instead of completed t2");

    const Json dup_closed_first = Json::array(
        {{{"id", "t1"}, {"content", "Dup"}, {"status", "completed"}},
         {{"id", "t2"}, {"content", "Dup"}, {"status", "pending"}}});
    auto r2 = mk::reconcile_todos(
        dup_closed_first,
        Json::array({{{"content", "Dup"}, {"status", "in_progress"}}}));
    check(r2.value("ok", false) && r2["todos"].size() == 1 &&
              r2["todos"][0]["id"] == "t2",
          "duplicate content must prefer open t2 over earlier completed t1");
  }
  // Pulled-in prior task missing "status" must not throw.
  {
    const Json malformed_prior =
        Json::array({{{"id", "t9"}, {"content", "Legacy"}}});
    auto res = mk::reconcile_todos(
        malformed_prior,
        Json::array({{{"id", "t1"},
                      {"content", "Child"},
                      {"status", "completed"},
                      {"depends_on", {"t9"}}}}));
    check(!res.value("ok", true),
          "pulled-in legacy prior without status must fail cleanly");
  }
  // Non-array basis in reopen_todos must not throw.
  {
    Json bad_basis = Json::array(
        {{{"id", "t1"}, {"content", "Str"}, {"status", "completed"}, {"basis", "c1"}},
         {{"id", "t2"}, {"content", "Num"}, {"status", "completed"}, {"basis", 42}},
         {{"id", "t3"}, {"content", "Obj"}, {"status", "completed"}, {"basis", {{"a", "c1"}}}}});
    Json bad_reopened;
    auto out = mk::reopen_todos(bad_basis, {"c1"}, bad_reopened);
    check(bad_reopened.empty() && out.size() == 3 &&
              out[0]["status"] == "completed",
          "reopen_todos must ignore non-array basis fields safely");
  }

  // Non-object entries in previous todos must be ignored without throwing.
  {
    const Json mixed_prior = Json::array(
        {"bad", 42, nullptr,
         {{"id", "t7"}, {"content", "Keep me"}, {"status", "pending"}}});
    auto res = mk::reconcile_todos(
        mixed_prior,
        Json::array({{{"content", "New"}, {"status", "pending"}}}));
    check(res.value("ok", false) && res["todos"].size() == 2,
          "reconcile_todos must ignore non-object previous entries");
  }

  check(!mk::validate_todos(
             Json::array({{{"content", "x"}, {"status", "bogus"}}}))
             .value("ok", true),
        "invalid todo status accepted");
  check(!mk::validate_todos(
             Json::array({{{"content", "   "}, {"status", "pending"}}}))
             .value("ok", true),
        "empty todo content accepted");
}

void test_diffapply(const fs::path &dir) {
  // Fence stripping + --- content line inside hunk
  auto fenced = mk::apply_unified_diff_text(
      "alpha\n---\nomega\n",
      "```diff\n"
      "--- a/f.txt\n"
      "+++ b/f.txt\n"
      "@@ -1,3 +1,3 @@\n"
      " alpha\n"
      "----\n"
      "+===\n"
      " omega\n"
      "```\n");
  check(fenced.ok && fenced.result == "alpha\n===\nomega\n",
        "fenced diff with --- content line failed");

  // FUZZ=3 context mismatch allowed; removed '-' line mismatch rejected
  auto fuzzy = mk::apply_unified_diff_text(
      "c1\nc2\nold\nc3\nc4\n",
      "@@ -1,5 +1,5 @@\n"
      " c1\n"
      " WRONG_CTX\n"
      "-old\n"
      "+new\n"
      " c3\n"
      " c4\n",
      3);
  check(fuzzy.ok && fuzzy.result == "c1\nc2\nnew\nc3\nc4\n",
        "FUZZ=3 context mismatch should succeed");

  auto bad_del = mk::apply_unified_diff_text(
      "a\nb\nc\n",
      "@@ -1,3 +1,3 @@\n"
      " a\n"
      "-wrong_removed\n"
      "+new\n"
      " c\n");
  check(!bad_del.ok, "removed '-' line mismatch must be rejected");

  // Drifted line numbers uniquely anchored vs ambiguous drift rejected
  std::string drifted_src = "h1\nh2\nh3\nh4\nh5\nh6\nh7\nh8\ntarget_old\ntail\n";
  auto drifted = mk::apply_unified_diff_text(
      drifted_src,
      "@@ -1,2 +1,2 @@\n"
      "-target_old\n"
      "+target_new\n"
      " tail\n");
  check(drifted.ok &&
            drifted.result.find("target_new\ntail\n") != std::string::npos,
        "unique drifted hunk should apply");

  auto ambig = mk::apply_unified_diff_text(
      "x1\ndup\nx2\nx3\nx4\nx5\nx6\nx7\nx8\ndup\nx9\n",
      "@@ -6,1 +6,1 @@\n"
      "-dup\n"
      "+changed\n");
  check(!ambig.ok, "ambiguous drifted hunk must be rejected");

  // Overlapping hunks rejected
  auto overlap = mk::apply_unified_diff_text(
      "1\n2\n3\n4\n5\n",
      "@@ -1,3 +1,3 @@\n"
      " 1\n"
      "-2\n"
      "+B\n"
      " 3\n"
      "@@ -2,3 +2,3 @@\n"
      " 2\n"
      "-3\n"
      "+C\n"
      " 4\n");
  check(!overlap.ok, "overlapping hunks must be rejected");

  // CRLF and '\ No newline at end of file' preserved
  auto crlf = mk::apply_unified_diff_text(
      "one\r\ntwo\r\nthree",
      "@@ -1,3 +1,3 @@\n"
      " one\r\n"
      "-two\r\n"
      "+TWO\r\n"
      " three\r\n"
      "\\ No newline at end of file\r\n");
  check(crlf.ok && crlf.result == "one\r\nTWO\r\nthree",
        "CRLF and no-trailing-newline must be preserved");

  // Multi-file diff + --- /dev/null new file creation + security containment
  fs::path ws = dir / "diff_ws";
  fs::create_directories(ws / ".git");
  write_text(ws / "a.txt", "hello\n");
  write_text(ws / ".env", "SECRET=1\n");
  write_text(ws / ".git/config", "[core]\n");
  fs::path outside = dir / "outside_target.txt";
  write_text(outside, "outside\n");
  fs::create_symlink(outside, ws / "sym.txt");

  auto multi = mk::build_diff_changes(
      ws,
      "--- a/a.txt\n"
      "+++ b/a.txt\n"
      "@@ -1,1 +1,1 @@\n"
      "-hello\n"
      "+world\n"
      "--- /dev/null\n"
      "+++ b/created.txt\n"
      "@@ -0,0 +1,1 @@\n"
      "+new file\n");
  check(multi.ok && multi.files == 2 && multi.changes.size() == 2 &&
            multi.changes[1].value("create", false),
        "multi-file diff with /dev/null creation failed");

  check(!mk::build_diff_changes(
             ws, "--- a/../outside_target.txt\n+++ b/../outside_target.txt\n"
                 "@@ -1,1 +1,1 @@\n-outside\n+pwn\n")
             .ok,
        "../ escape must be rejected");
  check(!mk::build_diff_changes(
             ws, "--- a/" + outside.string() + "\n+++ b/" + outside.string() +
                     "\n@@ -1,1 +1,1 @@\n-outside\n+pwn\n")
             .ok,
        "outside-root absolute path must be rejected");
  check(!mk::build_diff_changes(
             ws, "--- a/.env\n+++ b/.env\n@@ -1,1 +1,1 @@\n-SECRET=1\n+X=2\n")
             .ok,
        ".env protected path must be rejected");
  check(!mk::build_diff_changes(
             ws, "--- a/.git/config\n+++ b/.git/config\n"
                 "@@ -1,1 +1,1 @@\n-[core]\n+[x]\n")
             .ok,
        ".git/config protected path must be rejected");
  check(!mk::build_diff_changes(
             ws, "--- a/sym.txt\n+++ b/sym.txt\n"
                 "@@ -1,1 +1,1 @@\n-outside\n+pwn\n")
             .ok,
        "symlink target must be rejected");
  auto append_nl = mk::apply_unified_diff_text(
      "a\nb", "@@ -1,2 +1,3 @@\n a\n b\n+c\n");
  check(append_nl.ok && append_nl.result == "a\nb\nc\n",
        "appending after line without trailing newline must preserve newline");
  auto apply = [](const std::string &text, const std::string &diff) {
    auto r = mk::apply_unified_diff_text(text, diff);
    return r.ok ? r.result : "error: " + r.error;
  };
  // Exact context a few lines away outranks fuzz at the stated line.
  check(apply("a\nb\nc\nd\ne\nf\ng\nkey\nz\n",
              "@@ -2,1 +2,2 @@\n key\n+added\n") ==
            "a\nb\nc\nd\ne\nf\ng\nkey\nadded\nz\n",
        "context insertion landed on unrelated lines");
  check(apply("a\nb\nc\n", "@@ -2,1 +2,2 @@\n absent\n+added\n")
            .starts_with("error"),
        "insertion applied without any matching context");
  // git diff -U0: a zero-length old range inserts after the named line.
  check(apply("a\nb\nc\n", "@@ -2,0 +3,1 @@\n+x\n") == "a\nb\nx\nc\n" &&
            apply("a\nb", "@@ -2,0 +3,1 @@\n+x\n") == "a\nb\nx\n" &&
            apply("a\n", "@@ -0,0 +1,1 @@\n+x\n") == "x\na\n",
        "zero-context insertion used the wrong line");
  check(apply("a\nb\n", "@@ -1,2 +1,2 @@\n-a\n+A\n b\n\n\n") == "A\nb\n",
        "blank lines after a complete hunk became context");
  check(apply("a\nb\n", "@@ -1,2 +1,4 @@\n a\n+x\ny\n+z\n b\n")
            .starts_with("error: Diff line 4"),
        "unprefixed hunk line was dropped silently");
  check(apply("10%\r20%\nend\n",
              "@@ -1,2 +1,2 @@\n-10%\r20%\n+done\n end\n") == "done\nend\n",
        "bare CR inside a line split it");
  check(apply("a\nb\n",
              "@@ -1 +1 @@\n-a\n+A\n\\ No newline at end of file\n") ==
            "A\nb\n",
        "misplaced no-newline marker joined two lines");
  write_text(ws / "caf\u00e9.txt", "old\n");
  auto quoted = mk::build_diff_changes(
      ws, "--- \"a/caf\\303\\251.txt\"\n+++ \"b/caf\\303\\251.txt\"\n"
          "@@ -1 +1 @@\n-old\n+new\n");
  check(quoted.ok && quoted.changes[0].at("path") == "caf\u00e9.txt",
        "git-quoted UTF-8 path was not decoded: " + quoted.error);
  write_text(ws / "existing.txt", "keep\n");
  check(!mk::build_diff_changes(
             ws, "--- a/missing.txt\n+++ b/missing.txt\n@@ -1 +1 @@\n-x\n+y\n",
             "existing.txt")
             .ok,
        "missing diff target must not misroute to fallback existing.txt");

  // Embedded NUL in quoted octal \000 and raw header paths must be rejected.
  check(!mk::build_diff_changes(
             ws,
             "--- \"a/a.txt\\000evil\"\n+++ \"b/a.txt\\000evil\"\n"
             "@@ -1 +1 @@\n-hello\n+pwn\n")
             .ok,
        "octal \\000 in quoted diff header must be rejected");
  {
    std::string raw_nul = "--- a/a.txt";
    raw_nul.push_back('\0');
    raw_nul += "evil\n+++ b/a.txt";
    raw_nul.push_back('\0');
    raw_nul += "evil\n@@ -1 +1 @@\n-hello\n+pwn\n";
    check(!mk::build_diff_changes(ws, raw_nul).ok,
          "raw embedded NUL in diff header must be rejected");
  }
  // Normalized fallback_path prevents "./a.txt" vs "a.txt" duplicate bypass.
  auto dup_rel = mk::build_diff_changes(
      ws,
      "@@ -1 +1 @@\n-hello\n+one\n"
      "--- a/a.txt\n+++ b/a.txt\n@@ -1 +1 @@\n-hello\n+two\n",
      "./a.txt");
  check(!dup_rel.ok &&
            dup_rel.error.find("Duplicate file section") != std::string::npos,
        "fallback ./a.txt must collide with normalized a.txt section");
  auto dup_abs = mk::build_diff_changes(
      ws,
      "@@ -1 +1 @@\n-hello\n+one\n"
      "--- a/a.txt\n+++ b/a.txt\n@@ -1 +1 @@\n-hello\n+two\n",
      (ws / "a.txt").string());
  // E2E: build_diff_changes() -> edit_workspace() for create, empty edit,
  // non-empty edit, and TOCTOU rejection.
  {
    fs::path diff_state = dir / "diff_state";
    fs::create_directories(diff_state);
    write_text(ws / "empty.txt", "");

    auto e2e = mk::build_diff_changes(
        ws,
        "--- /dev/null\n"
        "+++ b/e2e_created.txt\n"
        "@@ -0,0 +1,1 @@\n"
        "+created body\n"
        "--- a/empty.txt\n"
        "+++ b/empty.txt\n"
        "@@ -0,0 +1,1 @@\n"
        "+filled\n"
        "--- a/a.txt\n"
        "+++ b/a.txt\n"
        "@@ -1,1 +1,1 @@\n"
        "-hello\n"
        "+world\n");
    check(e2e.ok && e2e.files == 3 && e2e.changes.size() == 3,
          "e2e build_diff_changes failed: " + e2e.error);
    check(e2e.changes[0].value("before", "missing") == "" &&
              e2e.changes[0].value("whole_file", false) &&
              e2e.changes[0].value("create", false),
          "create change must include empty before, whole_file, and create");
    check(e2e.changes[1].value("before", "missing") == "" &&
              e2e.changes[1].value("whole_file", false) &&
              e2e.changes[1].value("expect_empty", false),
          "empty file change must include empty before, whole_file, and "
          "expect_empty");
    check(e2e.changes[2].value("before", "") == "hello\n" &&
              e2e.changes[2].value("whole_file", false),
          "non-empty file change must include before and whole_file");

    auto applied = mk::edit_workspace(ws, diff_state, e2e.changes, true);
    check(applied.value("ok", false),
          "edit_workspace rejected build_diff_changes output: " +
              applied.value("error", ""));
    check(read_text(ws / "e2e_created.txt") == "created body\n" &&
              read_text(ws / "empty.txt") == "filled\n" &&
              read_text(ws / "a.txt") == "world\n",
          "e2e diff edit contents mismatch");

    // TOCTOU rejection: modify file after build_diff_changes()
    auto stale = mk::build_diff_changes(
        ws, "--- a/a.txt\n+++ b/a.txt\n@@ -1,1 +1,1 @@\n-world\n+next\n");
    check(stale.ok, "stale diff preparation failed");
    write_text(ws / "a.txt", "concurrent edit\n");
    bool toctou_rejected = false;
    try {
      auto rejected = mk::edit_workspace(ws, diff_state, stale.changes, true);
      toctou_rejected = !rejected.value("ok", true) &&
                        rejected.value("error", "").find("changed") !=
                            std::string::npos;
    } catch (const std::exception &e) {
      toctou_rejected =
          std::string(e.what()).find("changed") != std::string::npos;
    }
    check(toctou_rejected, "edit_workspace must reject TOCTOU-modified file");
    check(read_text(ws / "a.txt") == "concurrent edit\n",
          "TOCTOU-modified file must remain untouched");
  }
}

void test_context_and_provider(const fs::path &dir) {
  // CJK-aware token_estimate (~0.5 tokens/CJK char)
  std::string cjk;
  for (int i = 0; i < 40; ++i)
    cjk += "\xe4\xb8\xad"; // U+4E2D
  size_t est = mk::token_estimate("ollama/local", cjk, Json::object());
  check(est >= 18 && est <= 24, "CJK token_estimate should be ~0.5/char");

  // useful_context() must slice multi-byte UTF-8 on valid codepoint boundaries
  // for both correction excerpts (800 bytes) and middle tool excerpts (440 bytes).
  {
    std::string correction =
        "Correction to the active request: \xc4\x9f\xc3\xbc\xc5\x9f\xc4\xb1"
        "\xc3\xb6\xc3\xa7\xf0\x9f\x98\x80x"; // 51 bytes -> byte 800 hits mid-CJK
    for (int i = 0; i < 300; ++i)
      correction += "\xe4\xb8\xad"; // 3 bytes each (total 951 bytes)
    std::string tool_text;
    for (int i = 0; i < 250; ++i)
      tool_text += "\xe4\xb8\xad"; // 750 bytes -> from=155, end=595 hit mid-CJK
    Json msgs = Json::array(
        {{{"role", "system"}, {"content", "sys"}},
         {{"role", "user"}, {"content", correction}},
         {{"role", "tool"}, {"content", tool_text}}});
    std::string out = mk::useful_context(msgs, msgs.size(), 4096);
    check(mk::valid_utf8(out),
          "useful_context sliced mid-UTF-8 codepoint");
    check(out.find("Correction to the active request:") != std::string::npos &&
              out.find("\xe4\xb8\xad") != std::string::npos,
          "useful_context dropped UTF-8 correction or tool excerpt");
  }

  // TokenCalibrator: updates ratio, clamps [0.5, 3.0], resets on model switch
  mk::TokenCalibrator cal;
  cal.note_estimate("m1", 100);
  cal.observe_actual("m1", 200);
  check(cal.calibrate(100) == 200, "calibrator should scale by 2.0");
  cal.observe_actual("m1", 1000);
  check(cal.calibrate(100) == 300, "calibrator must clamp high at 3.0");
  cal.observe_actual("m1", 10);
  check(cal.calibrate(100) == 50, "calibrator must clamp low at 0.5");
  cal.note_estimate("m2", 100);
  check(cal.calibrate(100) == 100, "calibrator must reset on model switch");

  // Loopback HTTP server for 401 auth_file refresh (rotated token retries ONCE)
  fs::path auth_file = dir / "auth.json";
  write_text(auth_file, R"({"token":"old-token"})", 0600);
  std::atomic<int> req_num{0};
  std::mutex hdr_mu;
  std::vector<std::string> seen_auth;
  mk_fixture::Loopback srv([&](const std::string &req) -> mk_fixture::HttpReply {
    int n = ++req_num;
    {
      std::lock_guard<std::mutex> lk(hdr_mu);
      auto p = req.find("Authorization: ");
      if (p != std::string::npos) {
        auto end = req.find("\r\n", p);
        seen_auth.push_back(req.substr(p + 15, end - (p + 15)));
      }
    }
    if (n == 1) {
      write_text(auth_file, R"({"token":"new-token"})", 0600);
      return {401, R"({"error":{"message":"token expired"}})",
              "Content-Type: application/json\r\n"};
    }
    return {200,
            R"({"choices":[{"finish_reason":"stop","message":{"role":"assistant","content":"refreshed-ok"}}],"usage":{"prompt_tokens":10,"completion_tokens":2}})",
            "Content-Type: application/json\r\n"};
  });
  Json cfg = {{"providers",
               {{"ollama",
                 {{"base_url", srv.endpoint() + "v1"},
                  {"auth_file", auth_file.string()},
                  {"auth_pointer", "/token"}}}}}};
  auto ok = mk::complete(
      cfg, "ollama/local",
      Json::array({{{"role", "user"}, {"content", "hi"}}}), Json::array(), "");
  check(ok.value("text", "") == "refreshed-ok" && req_num == 2,
        "401 auth_file rotation must retry once and succeed");
  check(seen_auth.size() == 2 && seen_auth[0] == "Bearer old-token" &&
            seen_auth[1] == "Bearer new-token",
        "auth_file retry must send rotated Bearer token");

  // Unchanged token fails immediately without looping
  std::atomic<int> stale_reqs{0};
  mk_fixture::Loopback stale_srv([&](const std::string &) -> mk_fixture::HttpReply {
    ++stale_reqs;
    return {401, R"({"error":{"message":"bad token"}})",
            "Content-Type: application/json\r\n"};
  });
  Json stale_cfg = {{"providers",
                     {{"ollama",
                       {{"base_url", stale_srv.endpoint() + "v1"},
                        {"auth_file", auth_file.string()},
                        {"auth_pointer", "/token"}}}}}};
  expect_throw([&] {
    mk::complete(stale_cfg, "ollama/local",
                 Json::array({{{"role", "user"}, {"content", "hi"}}}),
                 Json::array(), "");
  },
               "401");
  check(stale_reqs == 1, "unchanged auth_file token must not retry");

  // parse_completion: reasoning preservation/stripping + truncation hint
  Json raw_rc = {
      {"choices",
       Json::array({{{"finish_reason", "stop"},
                     {"message",
                      {{"role", "assistant"},
                       {"content", "done"},
                       {"reasoning_content", "thought-1"}}}}})},
      {"usage", {{"prompt_tokens", 10}, {"completion_tokens", 2}}}};
  auto stripped_rc = mk::provider_detail::parse_completion(raw_rc, false);
  check(!stripped_rc.at("message").contains("reasoning_content"),
        "parse_completion(false) must strip reasoning_content");
  auto kept_rc = mk::provider_detail::parse_completion(raw_rc, true);
  check(kept_rc.at("message").value("reasoning_content", "") == "thought-1",
        "parse_completion(true) must preserve reasoning_content");

  Json raw_r = {
      {"choices",
       Json::array({{{"finish_reason", "stop"},
                     {"message",
                      {{"role", "assistant"},
                       {"content", "done"},
                       {"reasoning", "thought-2"}}}}})},
      {"usage", {{"prompt_tokens", 10}, {"completion_tokens", 2}}}};
  auto stripped_r = mk::provider_detail::parse_completion(raw_r, false);
  check(!stripped_r.at("message").contains("reasoning"),
        "parse_completion(false) must strip reasoning");
  auto kept_r = mk::provider_detail::parse_completion(raw_r, true);
  check(kept_r.at("message").value("reasoning", "") == "thought-2",
        "parse_completion(true) must preserve reasoning");

  Json bad_args = {
      {"choices",
       Json::array({{{"finish_reason", "tool_calls"},
                     {"message",
                      {{"role", "assistant"},
                       {"content", nullptr},
                       {"tool_calls",
                        Json::array({{{"id", "c1"},
                                      {"type", "function"},
                                      {"function",
                                       {{"name", "edit"},
                                        {"arguments", "{\"cut\":"}}}}})}}}}})},
      {"usage", {{"prompt_tokens", 5}, {"completion_tokens", 1}}}};
  expect_throw([&] { mk::provider_detail::parse_completion(bad_args, false); },
               "truncated");

  // request_size / complete for reasoning_replay across DeepSeek, GLM, Qwen
  Json hist = Json::array(
      {{{"role", "user"}, {"content", "go"}},
       {{"role", "assistant"},
        {"content", "step"},
        {"reasoning_content", std::string(120, 'R')}}});
  Json dummy_tool = Json::array(
      {{{"type", "function"},
        {"function",
         {{"name", "read"},
          {"description", "r"},
          {"parameters", {{"type", "object"}, {"properties", Json::object()}}}}}}});

  std::mutex body_mu;
  std::vector<Json> bodies;
  mk_fixture::Loopback replay_srv([&](const std::string &req) -> mk_fixture::HttpReply {
    auto pos = req.find("\r\n\r\n");
    if (pos != std::string::npos) {
      std::lock_guard<std::mutex> lk(body_mu);
      bodies.push_back(Json::parse(req.substr(pos + 4)));
    }
    return {200,
            R"({"choices":[{"finish_reason":"stop","message":{"role":"assistant","content":"ok","reasoning_content":"next"}}],"usage":{"prompt_tokens":5,"completion_tokens":2}})",
            "Content-Type: application/json\r\n"};
  });
  Json replay_off = {{"providers",
                      {{"ollama", {{"base_url", replay_srv.endpoint() + "v1"}}}}},
                     {"reasoning_replay", false}};
  Json replay_on = {{"providers",
                     {{"ollama", {{"base_url", replay_srv.endpoint() + "v1"}}}}},
                    {"reasoning_replay", true}};
  check(mk::request_size(replay_on, "ollama/deepseek-chat", hist, dummy_tool,
                         "") >
            mk::request_size(replay_off, "ollama/deepseek-chat", hist,
                             dummy_tool, ""),
        "request_size must reflect reasoning_replay");
  auto r_off = mk::complete(replay_off, "ollama/deepseek-chat", hist,
                            dummy_tool, "");
  auto r_on_ds_tools = mk::complete(replay_on, "ollama/deepseek-chat", hist,
                                    dummy_tool, "");
  auto r_on_ds_notools = mk::complete(replay_on, "ollama/deepseek-chat", hist,
                                      Json::array(), "");
  mk::complete(replay_on, "ollama/z-ai/glm-4.5", hist, dummy_tool, "");
  mk::complete(replay_on, "ollama/qwen/qwen3-coder", hist, dummy_tool, "");
  check(!r_off.at("message").contains("reasoning_content") &&
            r_on_ds_tools.at("message").contains("reasoning_content") &&
            r_on_ds_notools.at("message").contains("reasoning_content"),
        "complete must honor reasoning_replay when parsing response");
  check(bodies.size() == 5, "expected 5 replay requests");
  check(!bodies[0]["messages"][1].contains("reasoning_content"),
        "reasoning_replay:false must strip outbound reasoning_content");
  check(bodies[1]["messages"][1].contains("reasoning_content"),
        "DeepSeek with tools must echo reasoning_content");
  check(!bodies[2]["messages"][1].contains("reasoning_content"),
        "DeepSeek without tools must strip reasoning_content");
  check(bodies[3].contains("thinking") &&
            bodies[3]["thinking"].value("clear_thinking", true) == false,
        "GLM with reasoning_replay must set clear_thinking=false");
  check(bodies[4].value("preserve_thinking", false) == true,
        "Qwen with reasoning_replay must set preserve_thinking=true");

  // ScopedCancelFlag sets transport_cancelled() without touching mk::interrupted.
  mk::interrupted = 0;
  std::atomic<bool> local_cancel{false};
  check(!mk::transport_cancelled(), "transport_cancelled must start false");
  {
    mk::ScopedCancelFlag guard(&local_cancel);
    check(!mk::transport_cancelled(),
          "unset ScopedCancelFlag must leave transport_cancelled false");
    local_cancel.store(true);
    check(mk::transport_cancelled() && mk::interrupted == 0,
          "ScopedCancelFlag must cancel transport without touching mk::interrupted");
  }
  check(!mk::transport_cancelled(),
        "ScopedCancelFlag must restore prior cancel flag on exit");
}

void test_chunk1_foundations(const fs::path &state, const fs::path &root) {
  // 1. UniqueFd::valid() and move construction
  {
    mk::UniqueFd empty;
    check(!empty.valid() && !static_cast<bool>(empty),
          "default UniqueFd must be invalid");
    int fds[2] = {-1, -1};
    check(::pipe2(fds, O_CLOEXEC) == 0, "pipe2 failed in UniqueFd test");
    mk::UniqueFd r(fds[0]), w(fds[1]);
    check(r.valid() && w.valid(), "pipe UniqueFds must be valid");
    mk::UniqueFd r2(std::move(r));
    check(!r.valid() && r2.valid(), "moved-from UniqueFd must be invalid");
  }

  // 2. ensure_fd_above_stdio (both UniqueFd& and int& overloads)
  {
    const int saved_stdin = ::fcntl(STDIN_FILENO, F_DUPFD_CLOEXEC, 3);
    if (saved_stdin < 0 && errno != EBADF)
      throw std::system_error(errno, std::generic_category(), "save stdin");
    struct RestoreStdin {
      int saved;
      ~RestoreStdin() noexcept {
        if (saved >= 0) {
          ::dup2(saved, STDIN_FILENO);
          ::close(saved);
        } else {
          ::close(STDIN_FILENO);
        }
      }
    } restore{saved_stdin};

    // Place a pipe end on fd 0 and verify ensure_fd_above_stdio(UniqueFd&) moves it >= 3.
    int p1[2] = {-1, -1};
    check(::pipe2(p1, O_CLOEXEC) == 0, "pipe2 failed");
    mk::UniqueFd w1(p1[1]);
    check(::dup2(p1[0], STDIN_FILENO) == STDIN_FILENO, "dup2 to fd 0 failed");
    if (p1[0] != STDIN_FILENO)
      ::close(p1[0]);
    mk::UniqueFd target_fd(STDIN_FILENO);
    mk::ensure_fd_above_stdio(target_fd);
    check(target_fd.valid() && target_fd.get() >= 3,
          "ensure_fd_above_stdio(UniqueFd&) must relocate fd >= 3");
    const int cloexec = ::fcntl(target_fd.get(), F_GETFD);
    check(cloexec >= 0 && (cloexec & FD_CLOEXEC) != 0,
          "ensure_fd_above_stdio(UniqueFd&) must set FD_CLOEXEC");
    const char ping = 'Z';
    check(::write(w1.get(), &ping, 1) == 1, "write to pipe failed");
    char pong = 0;
    check(::read(target_fd.get(), &pong, 1) == 1 && pong == 'Z',
          "relocated UniqueFd must remain connected to the pipe");

    // Repeat for raw int& overload.
    int p2[2] = {-1, -1};
    check(::pipe2(p2, O_CLOEXEC) == 0, "pipe2 failed");
    mk::UniqueFd w2(p2[1]);
    check(::dup2(p2[0], STDIN_FILENO) == STDIN_FILENO, "dup2 to fd 0 failed");
    if (p2[0] != STDIN_FILENO)
      ::close(p2[0]);
    int raw = STDIN_FILENO;
    mk::ensure_fd_above_stdio(raw);
    mk::UniqueFd raw_guard(raw);
    check(raw_guard.valid() && raw_guard.get() >= 3,
          "ensure_fd_above_stdio(int&) must relocate fd >= 3");
    check(::write(w2.get(), &ping, 1) == 1, "write to pipe 2 failed");
    pong = 0;
    check(::read(raw_guard.get(), &pong, 1) == 1 && pong == 'Z',
          "relocated int fd must remain connected to the pipe");

    // Already >= 3 must be unchanged.
    const int before = raw_guard.get();
    mk::ensure_fd_above_stdio(raw_guard);
    check(raw_guard.get() == before,
          "ensure_fd_above_stdio must leave fd >= 3 untouched");
  }

  // 3. mk::lower_ascii and mk::sha256_hex
  {
    check(mk::lower_ascii("HeLLo_123! \xC3\x9C") == "hello_123! \xC3\x9C",
          "lower_ascii must fold only ASCII A-Z");
    check(mk::lower_ascii("") == "", "lower_ascii empty string");
    check(mk::sha256_hex("") ==
              "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855",
          "sha256_hex empty vector mismatch");
    check(mk::sha256_hex("abc") ==
              "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad",
          "sha256_hex 'abc' vector mismatch");
  }

  // 4. ScopedCancelFlag cancels run() and Admission::enter() without global interrupted
  {
    check(mk::interrupted == 0, "interrupted must be 0 before cancel test");
    std::atomic<bool> cancel_flag{true};
    {
      mk::ScopedCancelFlag guard(&cancel_flag);
      auto r = mk::run({"/bin/sleep", "5"}, "", 10, 4096);
      check(r.end == mk::Result::cancelled && r.code == 130,
            "run() must return cancelled/130 when ScopedCancelFlag is set");
      check(mk::interrupted == 0,
            "ScopedCancelFlag cancel of run() must not set global interrupted");

      mk::Journal j(state, "", root);
      mk::Admission admission;
      Json cfg = {{"budget_usd", 1.0}, {"max_output_tokens", 100}};
      expect_throw(
          [&] {
            (void)admission.enter(cfg, j, "openai/gpt-4o-mini", 1024);
          },
          "Cancelled");
      check(mk::interrupted == 0,
            "ScopedCancelFlag cancel of Admission::enter() must not set global interrupted");
    }
    check(!mk::transport_cancelled(),
          "transport_cancelled() must be false after ScopedCancelFlag exits");
  }

  // 5. PlanSession concurrent reminder/mode access
  {
    mk::PlanSession ps(state, "concurrent-plan");
    std::atomic<bool> stop{false};
    std::thread t1([&] {
      for (int i = 0; i < 60; ++i) {
        if (i % 2 == 0)
          ps.enter_plan();
        else
          ps.enter_build();
      }
      stop.store(true, std::memory_order_release);
    });
    std::thread t2([&] {
      while (!stop.load(std::memory_order_acquire)) {
        (void)ps.consume_reminders();
        (void)ps.mode();
      }
    });
    std::thread t3([&] {
      for (int i = 0; i < 60; ++i) {
        ps.restore(i % 2 == 0 ? mk::WorkMode::plan : mk::WorkMode::build);
        (void)ps.consume_reminders();
      }
    });
    t1.join();
    t2.join();
    t3.join();
  }

  // 6. Journal concurrent event() + snapshot_*() access
  {
    mk::Journal j(state, "", root);
    std::atomic<bool> stop{false};
    std::atomic<bool> saw_error{false};
    std::thread writer([&] {
      try {
        for (int i = 0; i < 80; ++i) {
          j.event("models", {{"model", "test/m" + std::to_string(i)}});
          j.event("mode_changed", {{"mode", (i % 2 == 0) ? "plan" : "build"}});
          j.event("agent_changed", {{"agent", (i % 2 == 0) ? "reviewer" : "default"}});
        }
      } catch (...) {
        saw_error.store(true, std::memory_order_release);
      }
      stop.store(true, std::memory_order_release);
    });
    std::thread reader([&] {
      try {
        while (!stop.load(std::memory_order_acquire)) {
          (void)j.snapshot_history();
          (void)j.snapshot_models();
          (void)j.snapshot_pending();
          (void)j.snapshot_pending_goal();
          (void)j.snapshot_work_mode();
          (void)j.snapshot_agent_profile();
          (void)j.snapshot_todos();
          (void)j.snapshot_files();
        }
      } catch (...) {
        saw_error.store(true, std::memory_order_release);
      }
    });
    writer.join();
    reader.join();
    check(!saw_error.load(std::memory_order_acquire),
          "concurrent Journal event() and snapshot_*() must not throw");
    check(j.snapshot_models().value("model", "") == "test/m79",
          "Journal snapshot_models() must reflect final update");
    check(j.snapshot_work_mode() == "build",
          "Journal snapshot_work_mode() must reflect final update");
    check(j.snapshot_agent_profile() == "default",
          "Journal snapshot_agent_profile() must reflect final update");
  }
}

} // namespace

void test_harness_ext_core() {
  TempWorkspace env;
  test_hooks_unit_and_subprocess(env.root);
  test_plan_session(env.state);
  test_profiles_commands_guidance_todos(env.dir);
  test_diffapply(env.dir);
  test_context_and_provider(env.dir);
  test_chunk1_foundations(env.state, env.root);
}

void test_harness_ext_turns() {
  TempWorkspace env;
  init_git_repo(env.root);
  write_text(env.root / "target.txt", "before line\nsecond line\n");
  write_text(env.root / "other.txt", "other content\n");

  // 1. Plan / Build mode end-to-end + persistence + worker delegation
  {
    std::string sid;
    {
      mk::Journal j(env.state, "", env.root);
      sid = j.id;
      mk::Bridge b(j.id, env.root);
      int round = 0;
      std::string edit_blocked_reply;
      mk::Engine engine(
          j, b, base_config(), [](auto, auto) {},
          [&](const Json &, const std::string &, const Json &msgs, const Json &,
              const std::string &) {
            ++round;
            if (round == 1)
              return make_calls(Json::array({make_call(
                  "p1", "edit",
                  {{"changes",
                    Json::array({{{"path", "target.txt"},
                                  {"before", "before line\n"},
                                  {"after", "after\n"}}})},
                   {"rationale", "test block"}})}));
            if (round == 2) {
              edit_blocked_reply = msgs.back().value("content", "");
              return make_calls(Json::array({make_call(
                  "p2", "plan_file",
                  {{"action", "write"}, {"content", "# Plan\n1. Update target"}})}));
            }
            if (round == 3)
              return make_calls(
                  Json::array({make_call("p3", "plan_exit", Json::object())}));
            return make_answer("stayed in plan");
          });
      engine.set_work_mode(mk::WorkMode::plan);
      check(engine.work_mode() == mk::WorkMode::plan, "expected plan mode");
      check(read_text(j.path).find("\"mode_changed\"") != std::string::npos,
            "mode_changed must be logged in journal");
      engine.ask("try editing in plan mode");
      check(edit_blocked_reply.find("Plan mode") != std::string::npos,
            "edit in plan mode must be rejected");
      check(read_text(env.root / "target.txt").starts_with("before line"),
            "plan mode must not modify target.txt");
      check(engine.work_mode() == mk::WorkMode::plan,
            "plan_exit without handler must refuse self-elevation");
    }

    // Reopen Journal + new Engine: restores Plan mode, worker delegation check,
    // then approving plan_exit unlocks edit.
    {
      mk::Journal j(env.state, sid, env.root);
      check(j.work_mode == "plan", "reopened journal must restore plan mode");
      mk::Bridge b(j.id, env.root);
      int main_round = 0;
      std::atomic<bool> saw_subagent_reminder{false};
      std::string bad_worker_reply;
      mk::Engine engine(
          j, b, base_config(), [](auto, auto) {},
          [&](const Json &, const std::string &model, const Json &msgs,
              const Json &, const std::string &) {
            if (model == "deepseek/deepseek-chat") {
              std::string all = msgs.dump();
              if (all.find("Plan mode is active. This worker is strictly read-only") !=
                  std::string::npos)
                saw_subagent_reminder = true;
              return make_answer("worker findings");
            }
            ++main_round;
            if (main_round == 1)
              return make_calls(Json::array({make_call(
                  "w1", "parallel",
                  {{"tasks",
                    Json::array({{{"task", "edit target"},
                                  {"scope", Json::array({"target.txt"})}}})}})}));
            if (main_round == 2) {
              bad_worker_reply = msgs.back().value("content", "");
              return make_calls(Json::array({make_call(
                  "w2", "parallel",
                  {{"tasks",
                    Json::array({{{"task", "inspect target"},
                                  {"scope", Json::array()}}})}})}));
            }
            if (main_round == 3)
              return make_calls(
                  Json::array({make_call("p4", "plan_exit", Json::object())}));
            if (main_round == 4)
              return make_calls(Json::array({make_call(
                  "e1", "edit",
                  {{"diff", "--- a/target.txt\n+++ b/target.txt\n"
                            "@@ -1,2 +1,2 @@\n-before line\n+after line\n second line\n"},
                   {"rationale", "apply approved plan diff"}})}));
            return make_answer("plan executed");
          });
      check(engine.work_mode() == mk::WorkMode::plan,
            "new Engine must restore Plan mode from Journal");
      bool exit_called = false;
      engine.plan_exit_handler = [&](const std::string &summary) {
        exit_called = summary.find("Update target") != std::string::npos;
        return true;
      };
      engine.ask("delegate and execute plan");
      check(bad_worker_reply.find("read-only") != std::string::npos,
            "worker delegation with non-empty scope must be rejected in plan mode");
      check(saw_subagent_reminder.load(),
            "read-only worker in plan mode must receive subagent_reminder");
      check(exit_called && engine.work_mode() == mk::WorkMode::build,
            "approving plan_exit must switch to Build mode");
      check(read_text(env.root / "target.txt") == "after line\nsecond line\n",
            "edit with diff after plan_exit must update target.txt");
      check(read_text(j.path).find("\"edit_intent\"") != std::string::npos,
            "diff edit must record edit_intent snapshot in journal");
    }
  }

  // 2. todo_write persistence, replay, and retention across Engine::compact
  {
    std::string sid;
    std::string big_lines;
    for (int i = 0; i < 120; ++i)
      big_lines += "line-" + std::to_string(i) + "-" + std::string(60, 'B') + "\n";
    write_text(env.root / "big.txt", big_lines);
    {
      mk::Journal j(env.state, "", env.root);
      sid = j.id;
      mk::Bridge b(j.id, env.root);
      int round = 0;
      bool saw_todos_after_compact = false;
      Json cfg = base_config();
      cfg["context_bytes"] = 26000;
      mk::Engine engine(
          j, b, cfg, [](auto, auto) {},
          [&](const Json &, const std::string &, const Json &msgs, const Json &,
              const std::string &) {
            ++round;
            if (round == 1)
              return make_calls(Json::array({make_call(
                  "t1", "todo_write",
                  {{"todos",
                    Json::array({{{"content", "Keep me across compact"},
                                  {"status", "in_progress"},
                                  {"activeForm", "Keeping"}}})}})}));
            if (round == 2) {
              Json r = make_calls(Json::array({make_call(
                  "r1", "read",
                  {{"path", "big.txt"}, {"line", 1}, {"count", 120}})}));
              r["message"]["content"] = std::string(3000, 'A');
              return r;
            }
            if (round == 3) {
              for (const auto &msg : msgs) {
                if (msg.value("role", "") != "user" || !msg.contains("content") ||
                    !msg["content"].is_string())
                  continue;
                const std::string summary_msg = msg["content"].get<std::string>();
                if (summary_msg.find("Current evidence:") != std::string::npos &&
                    summary_msg.find("Keep me across compact") !=
                        std::string::npos) {
                  saw_todos_after_compact = true;
                  break;
                }
              }
              return make_answer("compacted ok");
            }
            return make_answer("done");
          });
      engine.ask("track todos and compact");
      check(engine.current_todos().size() == 1, "todo_write must store todos");
      check(read_text(j.path).find("\"todos\"") != std::string::npos,
            "todo_write must persist todos event");
      check(saw_todos_after_compact,
            "Engine::compact must retain active todos");
    }
    mk::Journal reopened(env.state, sid, env.root);
    check(reopened.todos.size() == 1 &&
              reopened.todos[0].value("content", "") ==
                  "Keep me across compact",
          "reopened journal must replay todos");
  }

  // 2b. Completion reconciles the list, and a disproved claim reopens its task.
  {
    mk::Journal j(env.state, "", env.root);
    mk::Bridge b(j.id, env.root);
    int round = 0;
    std::string claim, replacement, seen;
    auto task = [&](const char *status) {
      return Json{{"todos", Json::array({{{"content", "Tune the cache"},
                                          {"status", status},
                                          {"basis", {claim}},
                                          {"evidence", "measured"}}})}};
    };
    mk::Engine engine(
        j, b, base_config(), [](auto, auto) {},
        [&](const Json &, const std::string &, const Json &msgs, const Json &,
            const std::string &) {
          const auto last = msgs.back().value("content", "");
          switch (++round) {
          case 1:
            return make_calls(Json::array({make_call(
                "k1", "knowledge",
                {{"text", "The cache is cold"}, {"classification", "assumed"}})}));
          case 2:
            claim = Json::parse(last).at("id").get<std::string>();
            return make_calls(
                Json::array({make_call("t1", "todo_write", task("completed"))}));
          case 3:
            return make_calls(Json::array({make_call(
                "k2", "knowledge",
                {{"text", "The cache is warm"},
                 {"classification", "assumed"},
                 {"supersedes", claim}})}));
          case 4:
            replacement = last;
            return make_answer("The cache is tuned.");
          case 5:
            seen = last;
            claim = Json::parse(replacement).at("id").get<std::string>();
            return make_calls(
                Json::array({make_call("t2", "todo_write", task("completed"))}));
          default:
            seen += mk::dump(msgs);
            return make_answer("The cache is tuned.");
          }
        });
    engine.ask("Explain the cache");
    check(Json::parse(replacement).value("reopened_tasks", Json()) ==
              Json({"t1"}),
          "superseding a claim must reopen the task based on it");
    check(round == 6 && seen.find("Task check.") == 0 &&
              seen.find("t1 pending: Tune the cache") != std::string::npos,
          "an open task must be reconciled once before the answer");
    check(!engine.incomplete() &&
              engine.current_todos()[0]["status"] == "completed",
          "settled tasks must allow completion");
    seen.clear();
    engine.ask("Explain it again");
    check(round == 7 && seen.find("contradicted by claim") != std::string::npos,
          "a later turn must see the revised claim without another task check");
  }
  {
    mk::Journal j(env.state, "", env.root);
    mk::Bridge b(j.id, env.root);
    int round = 0;
    mk::Engine engine(
        j, b, base_config(), [](auto, auto) {},
        [&](const Json &, const std::string &, const Json &, const Json &,
            const std::string &) {
          if (++round == 1)
            return make_calls(Json::array({make_call(
                "t1", "todo_write",
                {{"todos", Json::array({{{"content", "Ask the owner"},
                                         {"status", "blocked"},
                                         {"reason", "no access"}}})}})}));
          return make_answer("The greeting is friendly.");
        });
    auto text = engine.ask("Summarize the greeting", true);
    check(engine.incomplete() && text.find("t1 blocked: Ask the owner") !=
                                     std::string::npos,
          "a goal must not complete over an open task");
  }

  {
    mk::Journal j(env.state, "", env.root);
    auto claim = [&](const char *id, std::set<std::string> sources,
                     const char *supersedes) {
      j.event("claim", {{"id", id}, {"classification", "derived"},
                        {"text", id}, {"sources", sources},
                        {"role", "main"}, {"supersedes", supersedes}});
    };
    claim("base", {}, "");
    claim("built", {"base"}, "");
    claim("apart", {}, "");
    claim("fresh", {}, "base");
    std::map<std::string, std::string> held;
    for (const auto &fact : j.knowledge(env.root))
      held[fact.at("id").get<std::string>()] =
          fact.at("classification").get<std::string>();
    check(held["base"] == "contradicted" && held["built"] == "unknown" &&
              held["apart"] == "derived" && held["fresh"] == "derived",
          "a revision must reach dependent claims and no others");
  }

  // 3. Custom agent profile excluding edit: omitted from tool_specs + rejected
  {
    write_text(env.root / ".makorin/agents/readonly.md",
               "---\nname: readonly\ndescription: No edits\n"
               "exclude_tools:\n  - edit\n---\nStay read-only.\n");
    auto specs = mk::tool_specs(false, false, {"edit"});
    bool found_edit_spec = false;
    for (const auto &s : specs) {
      if (s.at("function").value("name", "") == "edit")
        found_edit_spec = true;
    }
    check(!found_edit_spec, "tool_specs must omit excluded edit");

    mk::Journal j(env.state, "", env.root);
    mk::Bridge b(j.id, env.root);
    int round = 0;
    bool provider_saw_edit = false;
    std::string excluded_reply;
    mk::Engine engine(
        j, b, base_config(), [](auto, auto) {},
        [&](const Json &, const std::string &, const Json &msgs,
            const Json &tools, const std::string &) {
          ++round;
          if (round == 1) {
            for (const auto &t : tools) {
              if (t.at("function").value("name", "") == "edit")
                provider_saw_edit = true;
            }
            return make_calls(Json::array({make_call(
                "x1", "edit",
                {{"changes",
                  Json::array({{{"path", "other.txt"},
                                {"before", "other content\n"},
                                {"after", "nope\n"}}})},
                 {"rationale", "should be rejected"}})}));
          }
          excluded_reply = msgs.back().value("content", "");
          return make_answer("blocked");
        });
    auto res = engine.set_agent("readonly");
    check(res.value("ok", false), "set_agent(readonly) failed");
    engine.ask("try excluded edit");
    check(!provider_saw_edit,
          "provider tools must omit edit for readonly profile");
    check(excluded_reply.find("excluded") != std::string::npos,
          "direct excluded edit call must be rejected defense-in-depth");
  }

  // 4. Concurrent read-only tool dispatch + tool.after hook + strict order
  {
    mk::Journal j(env.state, "", env.root);
    mk::Bridge b(j.id, env.root);
    Json cfg = base_config();
    cfg["hooks"] = {
        {"tool.after",
         Json::array({{{"command", "echo parallel-fb >&2; exit 2"}}})}};
    int round = 0;
    std::vector<std::string> tool_msg_ids;
    std::vector<std::string> tool_msg_bodies;
    mk::Engine engine(
        j, b, cfg, [](auto, auto) {},
        [&](const Json &, const std::string &, const Json &msgs, const Json &,
            const std::string &) {
          ++round;
          if (round == 1) {
            return make_calls(Json::array(
                {make_call("c1", "read", {{"path", "target.txt"}}),
                 make_call("c2", "read", {{"path", "other.txt"}}),
                 make_call("c3", "git_changes", Json::object()),
                 make_call("c4", "resources", Json::object())}));
          }
          for (const auto &m : msgs) {
            if (m.value("role", "") == "tool") {
              tool_msg_ids.push_back(m.value("tool_call_id", ""));
              tool_msg_bodies.push_back(m.value("content", ""));
            }
          }
          return make_answer("parallel done");
        });
    engine.ask("run 4 read-only calls concurrently");
    check(tool_msg_ids ==
              std::vector<std::string>({"c1", "c2", "c3", "c4"}),
          "concurrent read-only tool messages must preserve original order");
    for (const auto &body : tool_msg_bodies) {
      check(body.find("\"status\":\"ok\"") != std::string::npos ||
                body.find("\"status\": \"ok\"") != std::string::npos,
            "all 4 concurrent read-only calls must succeed");
      check(body.find("parallel-fb") != std::string::npos,
            "tool.after hook feedback must attach to concurrent calls");
    }
    // Verify journal tool receipt call IDs appear strictly in order c1..c4.
    std::string jtext = read_text(j.path);
    std::vector<size_t> positions;
    for (const char *id : {"\"id\":\"c1\"", "\"id\":\"c2\"", "\"id\":\"c3\"",
                           "\"id\":\"c4\""}) {
      auto pos = jtext.find(id);
      check(pos != std::string::npos, "missing journal call id");
      positions.push_back(pos);
    }
    check(positions[0] < positions[1] && positions[1] < positions[2] &&
              positions[2] < positions[3],
          "journal receipts for concurrent calls must stay ordered c1..c4");
  }

  // 4b. Mistyped and null optional arguments fail or default per call.
  {
    mk::Journal j(env.state, "", env.root);
    mk::Bridge b(j.id, env.root);
    Json cfg = base_config();
    cfg["execution_mode"] = "confirm";
    cfg["whitelist_actions"] = Json::array({"true"});
    int round = 0;
    std::map<std::string, std::string> bodies;
    mk::Engine engine(
        j, b, cfg, [](auto, auto) {},
        [&](const Json &, const std::string &, const Json &msgs, const Json &,
            const std::string &) {
          if (++round == 1)
            return make_calls(Json::array(
                {make_call("n1", "git", {{"view", 7}}),
                 make_call("n2", "skills", {{"name", nullptr}})}));
          if (round == 2)
            return make_calls(Json::array({make_call(
                "n3", "read", {{"path", "target.txt"}, {"poll_seconds", nullptr}})}));
          if (round == 3)
            return make_calls(Json::array({make_call(
                "n4", "shell", {{"command", "true"}, {"expected_exit", nullptr},
                                {"outputs", nullptr}})}));
          if (round == 4)
            return make_calls(
                Json::array({make_call("n5", "shell", {{"command", 5}})}));
          for (const auto &m : msgs)
            if (m.value("role", "") == "tool")
              bodies[m.value("tool_call_id", "")] = m.value("content", "");
          return make_answer("done");
        });
    engine.confirm_actions = [](const Json &) {
      return mk::ConfirmDecision{mk::ConfirmDecision::Kind::approve, ""};
    };
    engine.ask("send mistyped tool arguments");
    for (const char *id : {"n2", "n3", "n4"})
      check(bodies[id].find("\"error\"") == std::string::npos,
            "null optional argument was rejected");
    for (const char *id : {"n1", "n5"})
      check(bodies[id].find("\"error\"") != std::string::npos,
            "mistyped argument did not fail its own call");
  }

  // 5. ask_user optional return + validation before ask_handler
  {
    mk::Journal j(env.state, "", env.root);
    mk::Bridge b(j.id, env.root);
    int round = 0;
    bool handler_called_oversized = false;
    std::string unanswered_reply;
    std::string oversized_reply;
    mk::Engine engine(
        j, b, base_config(), [](auto, auto) {},
        [&](const Json &, const std::string &, const Json &msgs, const Json &,
            const std::string &) {
          ++round;
          if (round == 1) {
            return make_calls(Json::array({make_call(
                "au1", "ask_user",
                {{"question", "Pick one?"}, {"default", "alpha"}})}));
          }
          if (round == 2) {
            unanswered_reply = msgs.back().value("content", "");
            return make_calls(Json::array({make_call(
                "au2", "ask_user",
                {{"question", std::string(501, 'q')},
                 {"default", "alpha"}})}));
          }
          oversized_reply = msgs.back().value("content", "");
          return make_answer("ask done");
        });
    engine.ask_handler = [&](const std::string &q,
                             const Json &) -> std::optional<std::string> {
      if (q.size() > 500)
        handler_called_oversized = true;
      return std::nullopt;
    };
    engine.ask("exercise ask_user nullopt and validation");
    auto parsed = Json::parse(unanswered_reply, nullptr, false);
    const Json &payload =
        (parsed.is_object() && parsed.contains("result") &&
         parsed["result"].is_object())
            ? parsed["result"]
            : parsed;
    check(payload.is_object() && payload.contains("answered") &&
              payload["answered"] == false &&
              payload.value("default", "") == "alpha",
          "ask_user nullopt handler must report answered == false");
    check(!handler_called_oversized,
          "ask_user must reject oversized (>500 char) question before ask_handler");
    check(oversized_reply.find("short public preference") != std::string::npos ||
              oversized_reply.find("error") != std::string::npos,
          "ask_user oversized question must return validation error");
  }

  // 6. Plan mode policy choke point blocks bg shell(outputs), git publish/recover,
  //    and contrast before dispatch and without running hooks.
  {
    const auto hook_marker = env.root / "policy_hook_ran";
    Json cfg = base_config();
    cfg["hooks"] = {
        {"tool.before",
         Json::array({{{"command", "echo before >> policy_hook_ran"}}})},
        {"tool.after",
         Json::array({{{"command", "echo after >> policy_hook_ran"}}})}};
    mk::Journal j(env.state, "", env.root);
    mk::Bridge b(j.id, env.root);
    int round = 0;
    std::vector<std::string> replies;
    mk::Engine engine(
        j, b, cfg, [](auto, auto) {},
        [&](const Json &, const std::string &, const Json &msgs, const Json &,
            const std::string &) {
          ++round;
          if (round == 1)
            return make_calls(Json::array({make_call(
                "pm1", "shell",
                {{"command", "echo hi"},
                 {"background", true},
                 {"outputs", Json::array({"gen.txt"})},
                 {"rationale", "blocked in plan"}})}));
          if (round == 2) {
            replies.push_back(msgs.back().value("content", ""));
            return make_calls(Json::array(
                {make_call("pm2", "git", {{"view", "publish"}})}));
          }
          if (round == 3) {
            replies.push_back(msgs.back().value("content", ""));
            return make_calls(Json::array(
                {make_call("pm3", "git", {{"view", "recover"}})}));
          }
          if (round == 4) {
            replies.push_back(msgs.back().value("content", ""));
            return make_calls(Json::array({make_call(
                "pm4", "contrast",
                {{"a", "echo a"}, {"b", "echo b"}})}));
          }
          replies.push_back(msgs.back().value("content", ""));
          return make_answer("plan policy checked");
        });
    engine.set_work_mode(mk::WorkMode::plan);
    engine.ask("verify plan policy choke point");
    check(replies.size() == 4, "expected 4 policy replies");
    for (const auto &r : replies) {
      check(r.find("Plan mode") != std::string::npos,
            "plan mode choke point must reject call: " + r);
      check(r.find("Use foreground shell") == std::string::npos,
            "bg shell(outputs) must be blocked by policy before bg handler");
    }
    check(!mk::fs::exists(hook_marker),
          "hooks must not run on plan-mode policy-blocked calls");
  }

  // 7. Agent profile exclude_tools blocks contrast, bg shell, and git publish
  //    in Engine::loop() without running hooks.
  {
    write_text(env.root / ".makorin/agents/nopolicy.md",
               "---\nname: nopolicy\ndescription: Block shell/git/contrast\n"
               "exclude_tools:\n  - contrast\n  - shell\n  - git\n---\n"
               "Restricted profile.\n");
    const auto hook_marker = env.root / "excl_hook_ran";
    Json cfg = base_config();
    cfg["hooks"] = {
        {"tool.before",
         Json::array({{{"command", "echo before >> excl_hook_ran"}}})},
        {"tool.after",
         Json::array({{{"command", "echo after >> excl_hook_ran"}}})}};
    mk::Journal j(env.state, "", env.root);
    mk::Bridge b(j.id, env.root);
    int round = 0;
    std::vector<std::string> replies;
    mk::Engine engine(
        j, b, cfg, [](auto, auto) {},
        [&](const Json &, const std::string &, const Json &msgs, const Json &,
            const std::string &) {
          ++round;
          if (round == 1)
            return make_calls(Json::array(
                {make_call("ex1", "contrast", Json::object())}));
          if (round == 2) {
            replies.push_back(msgs.back().value("content", ""));
            return make_calls(Json::array({make_call(
                "ex2", "shell",
                {{"command", "echo hi"}, {"background", true}})}));
          }
          if (round == 3) {
            replies.push_back(msgs.back().value("content", ""));
            return make_calls(Json::array(
                {make_call("ex3", "git", {{"view", "publish"}})}));
          }
          replies.push_back(msgs.back().value("content", ""));
          return make_answer("exclude policy checked");
        });
    auto res = engine.set_agent("nopolicy");
    check(res.value("ok", false), "set_agent(nopolicy) failed");
    engine.ask("verify exclude_tools choke point");
    check(replies.size() == 3, "expected 3 exclude_tools replies");
    for (const auto &r : replies) {
      check(r.find("excluded by active agent profile 'nopolicy'") !=
                std::string::npos,
            "exclude_tools must block loop-dispatched tool: " + r);
    }
    check(!mk::fs::exists(hook_marker),
          "hooks must not run on exclude_tools policy-blocked calls");
  }

  // 8. shell(outputs=[...]) invokes edit tool.before hook and blocks on exit 2.
  {
    const auto seen_file = env.root / "hook_edit_seen.json";
    const auto gen_file = env.root / "gen_hook_out.txt";
    Json cfg = base_config();
    cfg["hooks"] = {
        {"tool.before",
         Json::array({{{"matcher", "edit"},
                       {"command", "cat > hook_edit_seen.json; "
                                   "echo blocked-edit-hook >&2; exit 2"}}})}};
    mk::Journal j(env.state, "", env.root);
    mk::Bridge b(j.id, env.root);
    int round = 0;
    std::string shell_reply;
    mk::Engine engine(
        j, b, cfg, [](auto, auto) {},
        [&](const Json &, const std::string &, const Json &msgs, const Json &,
            const std::string &) {
          ++round;
          if (round == 1)
            return make_calls(Json::array({make_call(
                "so1", "shell",
                {{"command", "echo generated > gen_hook_out.txt"},
                 {"outputs", Json::array({"gen_hook_out.txt"})},
                 {"rationale", "verify edit hook"}})}));
          shell_reply = msgs.back().value("content", "");
          return make_answer("shell outputs hook checked");
        });
    engine.ask("run shell with outputs under edit hook");
    check(shell_reply.find("blocked_by_hook") != std::string::npos &&
              shell_reply.find("blocked-edit-hook") != std::string::npos,
          "shell(outputs) must be blocked by edit tool.before hook: " +
              shell_reply);
    check(mk::fs::exists(seen_file) &&
              read_text(seen_file).find("\"tool_name\":\"edit\"") !=
                  std::string::npos,
          "edit tool.before hook must receive edit event from shell(outputs)");
    check(!mk::fs::exists(gen_file),
          "blocked shell(outputs) must not write output to host workspace");
  }

  // 9. confirm mode blocks unwhitelisted shell in delegated workers while
  //    allowing whitelisted shell commands.
  {
    Json cfg = base_config();
    cfg["execution_mode"] = "confirm";
    cfg["whitelist_actions"] = Json::array({"^echo allowed$"});
    mk::Journal j(env.state, "", env.root);
    mk::Bridge b(j.id, env.root);
    int main_round = 0;
    std::atomic<int> blocked_worker_round{0}, allowed_worker_round{0};
    std::string worker_blocked_reply, worker_allowed_reply;
    std::string parallel_reply;
    mk::Engine engine(
        j, b, cfg, [](auto, auto) {},
        [&](const Json &, const std::string &model, const Json &msgs,
            const Json &, const std::string &) {
          if (model == "deepseek/deepseek-chat") {
            const std::string all = msgs.dump();
            if (all.find("run blocked shell") != std::string::npos) {
              int r = ++blocked_worker_round;
              if (r == 1)
                return make_calls(Json::array({make_call(
                    "ws1", "shell", {{"command", "echo forbidden"}})}));
              worker_blocked_reply = msgs.back().value("content", "");
              return make_answer("blocked ok");
            }
            int r = ++allowed_worker_round;
            if (r == 1)
              return make_calls(Json::array({make_call(
                  "ws2", "shell", {{"command", "echo allowed"}})}));
            worker_allowed_reply = msgs.back().value("content", "");
            return make_answer("allowed ok");
          }
          ++main_round;
          if (main_round == 1)
            return make_calls(Json::array({make_call(
                "p1", "parallel",
                {{"tasks",
                  Json::array(
                      {{{"id", "blk"}, {"task", "run blocked shell"}},
                       {{"id", "alw"}, {"task", "run allowed shell"}}})}})}));
          parallel_reply = msgs.back().value("content", "");
          return make_answer("confirm workers checked");
        });
    engine.ask("delegate shell commands under confirm mode");
    check(worker_blocked_reply.find(
              "Confirm mode blocks unwhitelisted shell commands from workers") !=
              std::string::npos,
          "unwhitelisted worker shell must be blocked in confirm mode: " +
              worker_blocked_reply);
    check(worker_allowed_reply.find("allowed") != std::string::npos &&
              worker_allowed_reply.find("Confirm mode blocks") ==
                  std::string::npos,
          "whitelisted worker shell must run in confirm mode: " +
              worker_allowed_reply);
    check(read_text(j.path).find("worker_shell_blocked") != std::string::npos,
          "supervision worker_shell_blocked event must be logged");
    (void)parallel_reply;
  }

  // 10. Hook payloads are redacted for tool.before, tool.after, agent.start,
  //     and agent.end.
  {
    const std::string secret = std::string("ghp_") + std::string(32, '7') + "kQ";
    write_text(env.root / "secret_note.txt", "token=" + secret + "\n");
    const auto log_file = env.root / "hook_payloads.log";
    if (mk::fs::exists(log_file))
      mk::fs::remove(log_file);
    Json cfg = base_config();
    cfg["hooks"] = {
        {"tool.before",
         Json::array({{{"command", "cat >> hook_payloads.log; echo >> hook_payloads.log"}}})},
        {"tool.after",
         Json::array({{{"command", "cat >> hook_payloads.log; echo >> hook_payloads.log"}}})},
        {"agent.start",
         Json::array({{{"command", "cat >> hook_payloads.log; echo >> hook_payloads.log"}}})},
        {"agent.end",
         Json::array({{{"command", "cat >> hook_payloads.log; echo >> hook_payloads.log"}}})}};
    {
      mk::Journal j(env.state, "", env.root);
      mk::Bridge b(j.id, env.root);
      int round = 0;
      mk::Engine engine(
          j, b, cfg, [](auto, auto) {},
          [&](const Json &, const std::string &, const Json &, const Json &,
              const std::string &) {
            ++round;
            if (round == 1)
              return make_calls(Json::array({make_call(
                  "rd1", "read", {{"path", "secret_note.txt"}})}));
            return make_answer("saw " + secret);
          });
      engine.ask("inspect secret " + secret);
    }
    check(mk::fs::exists(log_file), "hook_payloads.log was not created");
    const std::string payloads = read_text(log_file);
    check(payloads.find(secret) == std::string::npos,
          "hook payloads leaked raw secret token");
    check(payloads.find("[redacted]") != std::string::npos,
          "hook payloads must contain [redacted]");
    check(payloads.find("\"tool.after\"") != std::string::npos &&
              payloads.find("\"agent.start\"") != std::string::npos &&
              payloads.find("\"agent.end\"") != std::string::npos,
          "expected tool.after, agent.start, and agent.end payloads");
  }
}
