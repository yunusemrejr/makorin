#include "hooks.hpp"
#include "raii.hpp"
#include "state.hpp"
#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstring>
#include <fcntl.h>
#include <map>
#include <poll.h>
#include <set>
#include <stdexcept>
#include <string_view>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

namespace mk {
namespace {

constexpr size_t kMaxCaptureBytes = 64 * 1024;
constexpr size_t kMaxModelTextChars = 8000;
constexpr double kDefaultTimeoutSec = 30.0;
constexpr int kBlockExitCode = 2;
constexpr int kPollIntervalMs = 100;
constexpr int kTermGraceMs = 500;
constexpr int kDrainAfterExitMs = 250;

std::string upper_ascii(std::string_view s) {
  std::string out;
  out.reserve(s.size());
  for (char c : s)
    out.push_back(static_cast<char>(std::toupper(static_cast<unsigned char>(c))));
  return out;
}

bool glob_match_linear(std::string_view pat, std::string_view text) noexcept {
  // Two-pointer O(n*m) worst-case wildcard matcher: '*' matches 0+, '?' matches 1.
  size_t pi = 0, ti = 0;
  size_t star_p = std::string_view::npos, star_t = 0;
  while (ti < text.size()) {
    if (pi < pat.size() && (pat[pi] == '?' || pat[pi] == text[ti])) {
      ++pi;
      ++ti;
    } else if (pi < pat.size() && pat[pi] == '*') {
      star_p = pi++;
      star_t = ti;
    } else if (star_p != std::string_view::npos) {
      pi = star_p + 1;
      ti = ++star_t;
    } else {
      return false;
    }
  }
  while (pi < pat.size() && pat[pi] == '*')
    ++pi;
  return pi == pat.size();
}

std::string normalize_matcher_alt(std::string_view alt) {
  // Strip optional regex anchors ^ and $ and map regex `.*` to `*`, `.+` to `?*`.
  if (!alt.empty() && alt.front() == '^')
    alt.remove_prefix(1);
  if (!alt.empty() && alt.back() == '$')
    alt.remove_suffix(1);
  std::string out;
  out.reserve(alt.size());
  for (size_t i = 0; i < alt.size(); ++i) {
    if (alt[i] == '\\' && i + 1 < alt.size()) {
      out.push_back(alt[++i]);
      continue;
    }
    if (alt[i] == '.' && i + 1 < alt.size() && alt[i + 1] == '*') {
      out.push_back('*');
      ++i;
      continue;
    }
    if (alt[i] == '.' && i + 1 < alt.size() && alt[i + 1] == '+') {
      out.push_back('?');
      out.push_back('*');
      ++i;
      continue;
    }
    out.push_back(alt[i]);
  }
  return out;
}

bool is_forbidden_loader_var(std::string_view key) {
  auto up = upper_ascii(key);
  if (up.starts_with("LD_") || up.starts_with("DYLD_") ||
      up.starts_with("BASH_FUNC_"))
    return true;
  static const std::set<std::string> kBlocked = {
      "BASH_ENV",             "ENV",                 "CDPATH",
      "IFS",                  "PROMPT_COMMAND",      "ZDOTDIR",
      "GCONV_PATH",           "HOSTALIASES",         "LOCPATH",
      "NLSPATH",              "PYTHONSTARTUP",       "PYTHONPATH",
      "PYTHONHOME",           "PYTHONUSERBASE",      "NODE_OPTIONS",
      "PERL5OPT",             "PERL5LIB",            "RUBYOPT",
      "RUBYLIB",              "SHELLOPTS",           "BASHOPTS",
      "GLIBC_TUNABLES",       "JAVA_TOOL_OPTIONS",   "_JAVA_OPTIONS",
      "JDK_JAVA_OPTIONS",     "DOTNET_STARTUP_HOOKS"};
  return kBlocked.count(up) > 0;
}

bool is_secret_like_var(std::string_view key) {
  auto up = upper_ascii(key);
  static const std::string_view kSubstrings[] = {
      "KEY", "TOKEN", "SECRET", "PASSWORD", "PASSWD", "CREDENTIAL",
      "AUTH", "COOKIE", "PRIVATE", "BEARER", "JWT", "OPENAI",
      "ANTHROPIC", "OPENROUTER", "GEMINI", "GOOGLE_API", "AWS_ACCESS",
      "AWS_SECRET", "AWS_SESSION", "GH_TOKEN", "GITHUB_TOKEN",
      "NPM_TOKEN", "PYPI_TOKEN", "HF_TOKEN", "SLACK_TOKEN"};
  for (std::string_view sub : kSubstrings) {
    if (up.find(sub) != std::string::npos)
      return true;
  }
  return false;
}

bool is_trivial_flag_value(std::string_view val) {
  auto lo = lower_ascii(trim(std::string(val)));
  return lo.empty() || lo == "0" || lo == "1" || lo == "true" ||
         lo == "false" || lo == "yes" || lo == "no" || lo == "on" ||
         lo == "off";
}

std::string clip_model_text(std::string s) {
  s = trim(safe(std::move(s)));
  if (s.size() <= kMaxModelTextChars)
    return s;
  return clipped(std::move(s), kMaxModelTextChars);
}

void set_nonblocking(int fd) {
  int flags = ::fcntl(fd, F_GETFL, 0);
  if (flags >= 0)
    ::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

void close_fds_from_3() {
#ifdef SYS_close_range
  if (::syscall(SYS_close_range, 3U, ~0U, 0U) == 0)
    return;
#endif
  long max_fd = ::sysconf(_SC_OPEN_MAX);
  if (max_fd < 0 || max_fd > 4096)
    max_fd = 4096;
  for (int fd = 3; fd < static_cast<int>(max_fd); ++fd)
    ::close(fd);
}

std::string resolve_executable(const std::string &prog,
                               const std::vector<std::string> &env_storage) {
  if (prog.empty())
    return {};
  if (prog.find('/') != std::string::npos)
    return prog;
  std::string path_env;
  for (const auto &entry : env_storage) {
    if (entry.size() >= 5 && entry.compare(0, 5, "PATH=") == 0) {
      path_env = entry.substr(5);
      break;
    }
  }
  if (path_env.empty())
    path_env = "/usr/bin:/bin";
  size_t start = 0;
  while (start <= path_env.size()) {
    size_t colon = path_env.find(':', start);
    std::string dir = colon == std::string::npos
                          ? path_env.substr(start)
                          : path_env.substr(start, colon - start);
    if (!dir.empty()) {
      std::string cand = (dir.back() == '/') ? (dir + prog) : (dir + "/" + prog);
      struct stat st{};
      if (::stat(cand.c_str(), &st) == 0 && S_ISREG(st.st_mode) &&
          ::access(cand.c_str(), X_OK) == 0) {
        return cand;
      }
    }
    if (colon == std::string::npos)
      break;
    start = colon + 1;
  }
  return {};
}

bool make_pipe_cloexec(UniqueFd &r, UniqueFd &w) noexcept {
  int fds[2] = {-1, -1};
  if (::pipe2(fds, O_CLOEXEC) != 0)
    return false;
  r.reset(fds[0]);
  w.reset(fds[1]);
  return true;
}

bool parse_event_name(std::string_view s, HookEvent &out) noexcept {
  if (s == "tool.before") {
    out = HookEvent::tool_before;
    return true;
  }
  if (s == "tool.after") {
    out = HookEvent::tool_after;
    return true;
  }
  if (s == "agent.start") {
    out = HookEvent::agent_start;
    return true;
  }
  if (s == "agent.end") {
    out = HookEvent::agent_end;
    return true;
  }
  return false;
}

} // namespace

std::string hook_event_name(HookEvent ev) {
  switch (ev) {
  case HookEvent::tool_before:
    return "tool.before";
  case HookEvent::tool_after:
    return "tool.after";
  case HookEvent::agent_start:
    return "agent.start";
  case HookEvent::agent_end:
    return "agent.end";
  }
  return "unknown";
}

static std::vector<std::string>
matcher_alternatives(const std::string &pattern) {
  std::vector<std::string> alternatives;
  // Support outer grouping like ^(edit|shell)$ cleanly.
  std::string pat = pattern;
  if (pat.size() >= 2 && pat.front() == '^')
    pat.erase(pat.begin());
  if (!pat.empty() && pat.back() == '$')
    pat.pop_back();
  if (pat.size() >= 2 && pat.front() == '(' && pat.back() == ')') {
    int depth = 0;
    bool wraps = true;
    for (size_t i = 0; i + 1 < pat.size(); ++i) {
      if (pat[i] == '(')
        ++depth;
      else if (pat[i] == ')')
        --depth;
      if (depth == 0) {
        wraps = false;
        break;
      }
    }
    if (wraps)
      pat = pat.substr(1, pat.size() - 2);
  }
  size_t start = 0;
  while (start <= pat.size()) {
    size_t bar = pat.find('|', start);
    std::string alt = bar == std::string::npos ? pat.substr(start)
                                               : pat.substr(start, bar - start);
    alternatives.push_back(normalize_matcher_alt(std::move(alt)));
    if (bar == std::string::npos)
      break;
    start = bar + 1;
  }
  return alternatives;
}

bool match_hook_pattern(const std::string &pattern, const std::string &name) {
  if (pattern.empty())
    return true;
  const auto alternatives = matcher_alternatives(pattern);
  return std::any_of(alternatives.begin(), alternatives.end(),
                     [&](const auto &alt) { return glob_match_linear(alt, name); });
}

bool HookDef::matches(const std::string &tool_name) const {
  return matcher.empty() || match_hook_pattern(matcher, tool_name);
}

std::string HookDef::label() const {
  std::string cmd = !argv.empty() ? argv.front() : command;
  // Skip leading VAR=value env prefixes for display.
  size_t pos = 0;
  while (pos < cmd.size()) {
    while (pos < cmd.size() && std::isspace(static_cast<unsigned char>(cmd[pos])))
      ++pos;
    size_t end = pos;
    while (end < cmd.size() && !std::isspace(static_cast<unsigned char>(cmd[end])))
      ++end;
    std::string tok = cmd.substr(pos, end - pos);
    auto eq = tok.find('=');
    if (eq != std::string::npos && eq > 0 && tok.find('/') == std::string::npos) {
      pos = end;
      continue;
    }
    if (!tok.empty()) {
      auto slash = tok.find_last_of('/');
      return slash == std::string::npos ? tok : tok.substr(slash + 1);
    }
    break;
  }
  return "hook";
}

std::vector<HookDef> parse_hooks(const Json &section) {
  std::vector<HookDef> hooks;
  if (section.is_null())
    return hooks;
  if (!section.is_object())
    throw std::runtime_error("hooks: must be a JSON object");

  static const std::set<std::string> kAllowedKeys = {
      "command", "matcher", "timeout", "fail_closed", "env_passthrough"};

  for (const auto &[event_key, entries] : section.items()) {
    if (!event_key.empty() && event_key[0] == '_')
      continue;
    HookEvent ev;
    if (!parse_event_name(event_key, ev)) {
      throw std::runtime_error(
          "hooks: unknown event '" + event_key +
          "' (expected tool.before, tool.after, agent.start, or agent.end)");
    }
    if (!entries.is_array())
      throw std::runtime_error("hooks." + event_key + ": must be a list");

    for (size_t i = 0; i < entries.size(); ++i) {
      const auto &e = entries[i];
      std::string where = "hooks." + event_key + "[" + std::to_string(i) + "]";
      if (!e.is_object())
        throw std::runtime_error(where + ": must be an object");
      for (const auto &[k, _] : e.items()) {
        if (!k.empty() && k[0] == '_')
          continue;
        if (!kAllowedKeys.count(k))
          throw std::runtime_error(where + ": unknown key '" + k + "'");
      }

      HookDef def;
      def.event = ev;
      if (!e.contains("command"))
        throw std::runtime_error(where + ": missing required 'command'");
      if (e["command"].is_string()) {
        def.command = trim(e["command"].get<std::string>());
        if (def.command.empty())
          throw std::runtime_error(where + ": 'command' must be non-empty");
      } else if (e["command"].is_array() && !e["command"].empty()) {
        for (const auto &arg : e["command"]) {
          if (!arg.is_string())
            throw std::runtime_error(where + ": 'command' array elements must be strings");
          def.argv.push_back(arg.get<std::string>());
        }
        if (trim(def.argv.front()).empty())
          throw std::runtime_error(where + ": 'command'[0] must be non-empty");
      } else {
        throw std::runtime_error(
            where + ": 'command' must be a non-empty string or argv array");
      }

      bool is_tool_ev = (ev == HookEvent::tool_before || ev == HookEvent::tool_after);
      if (e.contains("matcher") && !e["matcher"].is_null()) {
        if (!is_tool_ev)
          throw std::runtime_error(where + ": 'matcher' is only valid for tool events");
        if (!e["matcher"].is_string() || e["matcher"].get<std::string>().empty())
          throw std::runtime_error(where + ": 'matcher' must be a non-empty string");
        def.matcher = e["matcher"].get<std::string>();
        if (def.matcher.size() > 256)
          throw std::runtime_error(where + ": 'matcher' exceeds 256 characters");
        // An unsupported pattern would load and then never match, so a hook
        // meant to block a tool would silently allow it.
        for (const auto &alt : matcher_alternatives(def.matcher))
          if (alt.empty() ||
              alt.find_first_of("()[]{}\\^$+ ") != std::string::npos)
            throw std::runtime_error(
                where + ": 'matcher' supports names, '|', '.*', '.+', '*', '?' "
                        "and outer anchors, not " + def.matcher);
      }

      if (e.contains("timeout") && !e["timeout"].is_null()) {
        if (!e["timeout"].is_number() || e["timeout"].is_boolean())
          throw std::runtime_error(where + ": 'timeout' must be a positive number");
        double t = e["timeout"].get<double>();
        if (!std::isfinite(t) || t <= 0.0 || t > 600.0)
          throw std::runtime_error(where + ": 'timeout' must be in (0, 600]");
        def.timeout = t;
      } else {
        def.timeout = kDefaultTimeoutSec;
      }

      if (e.contains("fail_closed") && !e["fail_closed"].is_null()) {
        if (!e["fail_closed"].is_boolean())
          throw std::runtime_error(where + ": 'fail_closed' must be a boolean");
        def.fail_closed = e["fail_closed"].get<bool>();
        if (def.fail_closed && ev != HookEvent::tool_before)
          throw std::runtime_error(where + ": 'fail_closed' is only valid for tool.before");
      }

      if (e.contains("env_passthrough") && !e["env_passthrough"].is_null()) {
        if (!e["env_passthrough"].is_array())
          throw std::runtime_error(where + ": 'env_passthrough' must be a list of variable names");
        for (const auto &v : e["env_passthrough"]) {
          if (!v.is_string() || trim(v.get<std::string>()).empty())
            throw std::runtime_error(where + ": 'env_passthrough' entries must be non-empty strings");
          std::string name = trim(v.get<std::string>());
          if (is_forbidden_loader_var(name))
            throw std::runtime_error(where + ": 'env_passthrough' cannot pass loader/shell var '" + name + "'");
          def.env_passthrough.push_back(std::move(name));
        }
      }
      hooks.push_back(std::move(def));
    }
  }
  return hooks;
}

std::vector<std::string> scrubbed_hook_env(
    const std::vector<std::string> &passthrough,
    const std::vector<std::pair<std::string, std::string>> &extra) {
  std::set<std::string> allowed(passthrough.begin(), passthrough.end());
  std::map<std::string, std::string> env_map;
  if (environ) {
    for (char **p = environ; *p; ++p) {
      std::string entry(*p);
      auto eq = entry.find('=');
      if (eq == std::string::npos || eq == 0)
        continue;
      std::string key = entry.substr(0, eq);
      std::string val = entry.substr(eq + 1);
      if (is_forbidden_loader_var(key))
        continue;
      if (is_secret_like_var(key) && !allowed.count(key) &&
          !is_trivial_flag_value(val)) {
        continue;
      }
      env_map[key] = val;
    }
  }
  for (const auto &[k, v] : extra) {
    if (!is_forbidden_loader_var(k))
      env_map[k] = v;
  }
  std::vector<std::string> out;
  out.reserve(env_map.size());
  for (const auto &[k, v] : env_map)
    out.push_back(k + "=" + v);
  return out;
}

HookRunner::HookRunner(std::vector<HookDef> hooks, fs::path project_root,
                       LogFn log)
    : defs(std::move(hooks)), root(std::move(project_root)),
      logger(std::move(log)) {}

HookRunner::~HookRunner() { drain(); }

void HookRunner::reconfigure(std::vector<HookDef> hooks) {
  std::lock_guard<std::mutex> lk(mu);
  defs = std::move(hooks);
}

bool HookRunner::empty() const {
  std::lock_guard<std::mutex> lk(mu);
  return defs.empty();
}

Json HookRunner::summary() const {
  std::lock_guard<std::mutex> lk(mu);
  Json configured = Json::array();
  for (const auto &h : defs) {
    configured.push_back({{"event", hook_event_name(h.event)},
                          {"label", h.label()},
                          {"matcher", h.matcher.empty() ? Json(nullptr) : Json(h.matcher)},
                          {"timeout", h.timeout},
                          {"fail_closed", h.fail_closed},
                          {"argv_mode", !h.argv.empty()}});
  }
  Json events = Json::array();
  for (const auto &r : recent)
    events.push_back(r);
  return {{"count", defs.size()}, {"hooks", configured}, {"recent", events}};
}

void HookRunner::note_event(const std::string &event, const std::string &label,
                            const std::string &outcome,
                            const std::string &detail) {
  std::lock_guard<std::mutex> lk(mu);
  if (recent.size() >= 64)
    recent.erase(recent.begin());
  recent.push_back({{"at", now()},
                    {"event", event},
                    {"hook", label},
                    {"outcome", outcome},
                    {"detail", clipped(detail, 240)}});
}

void HookRunner::emit_log(const std::string &who,
                          const std::string &msg) const {
  if (logger) {
    try {
      logger(who, msg);
    } catch (...) {
      // A failing log sink must never abort hook execution or corrupt TUI output.
    }
  }
}

HookRunner::RunResult HookRunner::exec_hook(const HookDef &hook,
                                            const Json &payload,
                                            const CancelCheck &cancelled,
                                            bool ignore_interrupt) const {
  RunResult res;
  std::string input;
  try {
    input = payload.dump(-1, ' ', false, Json::error_handler_t::replace);
  } catch (const std::exception &e) {
    res.error = std::string("payload serialization failed: ") + e.what();
    return res;
  }

  std::vector<std::string> argv_storage;
  if (!hook.argv.empty()) {
    argv_storage = hook.argv;
  } else {
    argv_storage = {"/bin/sh", "-c", hook.command};
  }
  std::vector<char *> argv_ptrs;
  argv_ptrs.reserve(argv_storage.size() + 1);
  for (auto &a : argv_storage)
    argv_ptrs.push_back(a.data());
  argv_ptrs.push_back(nullptr);

  std::string root_str = root.string();
  auto env_storage = scrubbed_hook_env(
      hook.env_passthrough,
      {{"MAKORIN_HOOK_EVENT", hook_event_name(hook.event)},
       {"MAKORIN_PROJECT_DIR", root_str}});
  std::string resolved_exe = resolve_executable(argv_storage[0], env_storage);
  if (resolved_exe.empty()) {
    res.error = "command not found in PATH: " + argv_storage[0];
    return res;
  }
  std::vector<char *> env_ptrs;
  env_ptrs.reserve(env_storage.size() + 1);
  for (auto &e : env_storage)
    env_ptrs.push_back(e.data());
  env_ptrs.push_back(nullptr);

  UniqueFd in_r, in_w, out_r, out_w, err_r, err_w;
  if (!make_pipe_cloexec(in_r, in_w) || !make_pipe_cloexec(out_r, out_w) ||
      !make_pipe_cloexec(err_r, err_w)) {
    res.error = std::string("pipe2 failed: ") + std::strerror(errno);
    return res;
  }

  ensure_fd_above_stdio(in_r);
  ensure_fd_above_stdio(out_w);
  ensure_fd_above_stdio(err_w);

  bool has_cwd = false;
  std::error_code ec;
  if (!root_str.empty() && fs::is_directory(root, ec))
    has_cwd = true;

  pid_t pid = ::fork();
  if (pid < 0) {
    res.error = std::string("fork failed: ") + std::strerror(errno);
    return res;
  }

  if (pid == 0) {
    // Async-signal-safe child setup: no heap allocations.
    ::setsid();
    ::signal(SIGPIPE, SIG_DFL); // Makorin ignores it, pipelines rely on it.
    ::dup2(in_r.get(), STDIN_FILENO);
    ::dup2(out_w.get(), STDOUT_FILENO);
    ::dup2(err_w.get(), STDERR_FILENO);
    close_fds_from_3();
    if (has_cwd) {
      if (::chdir(root_str.c_str()) != 0)
        _exit(126);
    }
    ::execve(resolved_exe.c_str(), argv_ptrs.data(), env_ptrs.data());
    _exit(127);
  }

  in_r.reset();
  out_w.reset();
  err_w.reset();

  set_nonblocking(in_w.get());
  set_nonblocking(out_r.get());
  set_nonblocking(err_r.get());

  size_t in_off = 0;
  if (input.empty())
    in_w.reset();

  bool out_dropped = false, err_dropped = false;
  auto deadline = std::chrono::steady_clock::now() +
                  std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                      std::chrono::duration<double>(hook.timeout));
  bool exited = false;
  int raw_status = 0;
  std::chrono::steady_clock::time_point exit_at{};

  auto is_cancelled = [&]() -> bool {
    if ((!ignore_interrupt && interrupted) || stopping)
      return true;
    return cancelled && cancelled();
  };

  // Reserve the PGID with WNOWAIT and kill surviving descendants before final
  // reap, whether the leader exited normally or was stopped.
  auto try_reap_group = [&](bool force_on_error) -> bool {
    if (exited)
      return true;
    siginfo_t info{};
    if (::waitid(P_PID, static_cast<id_t>(pid), &info,
                 WEXITED | WNOHANG | WNOWAIT) == 0) {
      if (info.si_pid != pid)
        return false;
      ::kill(-pid, SIGKILL);
    } else if (errno == EINTR || !force_on_error) {
      return false;
    }
    while (::waitpid(pid, &raw_status, 0) < 0 && errno == EINTR) {
    }
    return exited = true;
  };

  auto stop_process_group = [&]() {
    if (exited)
      return;
    auto send_sig = [&](int sig) {
      if (::kill(-pid, sig) < 0 && errno == ESRCH)
        ::kill(pid, sig);
    };
    send_sig(SIGTERM);
    auto grace_end = std::chrono::steady_clock::now() +
                     std::chrono::milliseconds(kTermGraceMs);
    while (std::chrono::steady_clock::now() < grace_end) {
      if (try_reap_group(true))
        return;
      ::usleep(20000);
    }
    send_sig(SIGKILL);
    for (int i = 0; i < 50; ++i) {
      if (try_reap_group(true))
        return;
      ::usleep(20000);
    }
  };

  char buf[8192];
  while (true) {
    if (!exited && try_reap_group(false))
      exit_at = std::chrono::steady_clock::now();

    if (!exited && is_cancelled()) {
      res.cancelled = true;
      res.error = "cancelled";
      stop_process_group();
      break;
    }

    if (!exited && std::chrono::steady_clock::now() >= deadline) {
      res.error = "timed out after " + std::to_string(static_cast<int>(hook.timeout)) + "s";
      stop_process_group();
      break;
    }

    if (exited && !out_r && !err_r)
      break;

    if (exited && std::chrono::steady_clock::now() - exit_at >=
                      std::chrono::milliseconds(kDrainAfterExitMs)) {
      break;
    }

    struct pollfd fds[3];
    int nfds = 0;
    int idx_in = -1, idx_out = -1, idx_err = -1;
    if (in_w) {
      idx_in = nfds;
      fds[nfds++] = {in_w.get(), POLLOUT, 0};
    }
    if (out_r) {
      idx_out = nfds;
      fds[nfds++] = {out_r.get(), POLLIN, 0};
    }
    if (err_r) {
      idx_err = nfds;
      fds[nfds++] = {err_r.get(), POLLIN, 0};
    }

    if (nfds == 0) {
      if (exited)
        break;
      ::usleep(20000);
      continue;
    }

    int pr = ::poll(fds, static_cast<nfds_t>(nfds), kPollIntervalMs);
    if (pr < 0) {
      if (errno == EINTR)
        continue;
      res.error = std::string("poll failed: ") + std::strerror(errno);
      stop_process_group();
      break;
    }
    if (pr == 0)
      continue;

    if (idx_in >= 0 && (fds[idx_in].revents & (POLLOUT | POLLERR | POLLHUP))) {
      if (fds[idx_in].revents & (POLLERR | POLLHUP)) {
        in_w.reset();
      } else {
        ssize_t w = ::write(in_w.get(), input.data() + in_off,
                            input.size() - in_off);
        if (w > 0) {
          in_off += static_cast<size_t>(w);
          if (in_off >= input.size())
            in_w.reset();
        } else if (w < 0 && errno != EAGAIN && errno != EWOULDBLOCK &&
                   errno != EINTR) {
          in_w.reset();
        }
      }
    }

    auto drain_stream = [&](UniqueFd &fd, std::string &dst, bool &dropped,
                            short revents) {
      if (!(revents & (POLLIN | POLLHUP | POLLERR)))
        return;
      while (true) {
        ssize_t n = ::read(fd.get(), buf, sizeof(buf));
        if (n > 0) {
          size_t un = static_cast<size_t>(n);
          if (dst.size() < kMaxCaptureBytes) {
            size_t take = std::min(un, kMaxCaptureBytes - dst.size());
            dst.append(buf, take);
            if (take < un)
              dropped = true;
          } else {
            dropped = true;
          }
        } else if (n == 0) {
          fd.reset();
          break;
        } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
          break;
        } else if (errno == EINTR) {
          continue;
        } else {
          fd.reset();
          break;
        }
      }
    };

    if (idx_out >= 0)
      drain_stream(out_r, res.stdout_text, out_dropped, fds[idx_out].revents);
    if (idx_err >= 0)
      drain_stream(err_r, res.stderr_text, err_dropped, fds[idx_err].revents);
  }

  if (!exited)
    stop_process_group();

  if (out_dropped)
    res.stdout_text += "\n... [output beyond 64 KiB capture limit discarded]";
  if (err_dropped)
    res.stderr_text += "\n... [output beyond 64 KiB capture limit discarded]";

  if (res.error.empty() && exited) {
    res.completed = true;
    if (WIFEXITED(raw_status))
      res.exit_code = WEXITSTATUS(raw_status);
    else if (WIFSIGNALED(raw_status))
      res.exit_code = 128 + WTERMSIG(raw_status);
    else
      res.exit_code = -1;
  }
  return res;
}

std::optional<std::string> HookRunner::before_tool(
    const std::string &tool_name, const Json &tool_args,
    const std::string &call_id, bool is_worker, const std::string &session_id,
    const CancelCheck &cancelled) {
  std::vector<HookDef> matching;
  {
    std::lock_guard<std::mutex> lk(mu);
    for (const auto &h : defs) {
      if (h.event == HookEvent::tool_before && h.matches(tool_name))
        matching.push_back(h);
    }
  }
  if (matching.empty())
    return std::nullopt;

  Json payload = {{"event", "tool.before"},
                  {"tool_name", tool_name},
                  {"tool_args", tool_args},
                  {"call_id", call_id},
                  {"is_worker", is_worker},
                  {"session_id", session_id},
                  {"workspace", root.string()}};

  for (const auto &h : matching) {
    try {
      auto r = exec_hook(h, payload, cancelled);
      if (r.cancelled) {
        note_event("tool.before", h.label(), "cancelled", tool_name);
        return "Blocked by interrupted tool.before hook (" + h.label() + ")";
      }
      if (!r.completed) {
        emit_log("hook", "tool.before " + h.label() + " failed: " + r.error);
        note_event("tool.before", h.label(), h.fail_closed ? "blocked" : "error",
                   r.error);
        if (h.fail_closed) {
          return "Blocked by fail_closed tool.before hook (" + h.label() +
                 "): " + r.error;
        }
        continue;
      }
      if (r.exit_code == kBlockExitCode) {
        std::string reason = clip_model_text(r.stderr_text);
        if (reason.empty())
          reason = "Blocked by tool.before hook (" + h.label() + ")";
        note_event("tool.before", h.label(), "blocked", reason);
        return reason;
      }
      if (r.exit_code != 0) {
        std::string detail = "exit " + std::to_string(r.exit_code);
        emit_log("hook", "tool.before " + h.label() + " returned " + detail);
        note_event("tool.before", h.label(), h.fail_closed ? "blocked" : "error",
                   detail);
        if (h.fail_closed) {
          return "Blocked by fail_closed tool.before hook (" + h.label() +
                 "): exited " + std::to_string(r.exit_code);
        }
        continue;
      }
      note_event("tool.before", h.label(), "allow", tool_name);
    } catch (const std::exception &e) {
      emit_log("hook", "tool.before " + h.label() + " exception: " + e.what());
      note_event("tool.before", h.label(), h.fail_closed ? "blocked" : "error",
                 e.what());
      if (h.fail_closed)
        return "Blocked by fail_closed tool.before hook (" + h.label() + ")";
    } catch (...) {
      emit_log("hook", "tool.before " + h.label() + " unknown exception");
      note_event("tool.before", h.label(), h.fail_closed ? "blocked" : "error",
                 "unknown exception");
      if (h.fail_closed)
        return "Blocked by fail_closed tool.before hook (" + h.label() + ")";
    }
  }
  return std::nullopt;
}

std::string HookRunner::after_tool(const std::string &tool_name,
                                   const Json &tool_args,
                                   const std::string &call_id, bool is_worker,
                                   const std::string &result_text, bool ok,
                                   const std::string &session_id,
                                   const CancelCheck &cancelled) {
  std::vector<HookDef> matching;
  {
    std::lock_guard<std::mutex> lk(mu);
    for (const auto &h : defs) {
      if (h.event == HookEvent::tool_after && h.matches(tool_name))
        matching.push_back(h);
    }
  }
  if (matching.empty())
    return {};

  Json payload = {{"event", "tool.after"},
                  {"tool_name", tool_name},
                  {"tool_args", tool_args},
                  {"call_id", call_id},
                  {"is_worker", is_worker},
                  {"ok", ok},
                  {"result", clipped(result_text, kMaxCaptureBytes)},
                  {"session_id", session_id},
                  {"workspace", root.string()}};

  std::string feedback;
  for (const auto &h : matching) {
    if ((cancelled && cancelled()) || interrupted || stopping)
      break;
    try {
      auto r = exec_hook(h, payload, cancelled);
      if (r.cancelled) {
        note_event("tool.after", h.label(), "cancelled", tool_name);
        break;
      }
      if (!r.completed) {
        emit_log("hook", "tool.after " + h.label() + " failed: " + r.error);
        note_event("tool.after", h.label(), "error", r.error);
        continue;
      }
      if (r.exit_code == kBlockExitCode) {
        std::string fb = clip_model_text(r.stderr_text);
        if (!fb.empty()) {
          if (!feedback.empty())
            feedback += "\n";
          feedback += "[tool.after hook feedback (" + h.label() + ")]\n" + fb;
        }
        note_event("tool.after", h.label(), "feedback", fb);
      } else if (r.exit_code != 0) {
        std::string detail = "exit " + std::to_string(r.exit_code);
        emit_log("hook", "tool.after " + h.label() + " returned " + detail);
        note_event("tool.after", h.label(), "error", detail);
      } else {
        note_event("tool.after", h.label(), "ok", tool_name);
      }
    } catch (const std::exception &e) {
      emit_log("hook", "tool.after " + h.label() + " exception: " + e.what());
      note_event("tool.after", h.label(), "error", e.what());
    } catch (...) {
      emit_log("hook", "tool.after " + h.label() + " unknown exception");
      note_event("tool.after", h.label(), "error", "unknown exception");
    }
  }
  return clip_model_text(std::move(feedback));
}

std::string HookRunner::agent_start(const std::string &prompt,
                                    const std::string &session_id,
                                    const CancelCheck &cancelled) {
  std::vector<HookDef> matching;
  {
    std::lock_guard<std::mutex> lk(mu);
    for (const auto &h : defs) {
      if (h.event == HookEvent::agent_start)
        matching.push_back(h);
    }
  }
  if (matching.empty())
    return {};

  Json payload = {{"event", "agent.start"},
                  {"text", clipped(redact(prompt), kMaxCaptureBytes)},
                  {"session_id", session_id},
                  {"workspace", root.string()}};

  std::string combined;
  for (const auto &h : matching) {
    if ((cancelled && cancelled()) || interrupted || stopping)
      break;
    try {
      auto r = exec_hook(h, payload, cancelled);
      if (r.cancelled) {
        note_event("agent.start", h.label(), "cancelled");
        break;
      }
      if (!r.completed) {
        emit_log("hook", "agent.start " + h.label() + " failed: " + r.error);
        note_event("agent.start", h.label(), "error", r.error);
        continue;
      }
      if (r.exit_code == 0) {
        std::string out = clip_model_text(r.stdout_text);
        if (!out.empty()) {
          if (!combined.empty())
            combined += "\n\n";
          combined += out;
        }
        note_event("agent.start", h.label(), "ok", out);
      } else {
        std::string detail = "exit " + std::to_string(r.exit_code);
        emit_log("hook", "agent.start " + h.label() + " returned " + detail);
        note_event("agent.start", h.label(), "error", detail);
      }
    } catch (const std::exception &e) {
      emit_log("hook", "agent.start " + h.label() + " exception: " + e.what());
      note_event("agent.start", h.label(), "error", e.what());
    } catch (...) {
      emit_log("hook", "agent.start " + h.label() + " unknown exception");
      note_event("agent.start", h.label(), "error", "unknown exception");
    }
  }
  return clip_model_text(std::move(combined));
}

void HookRunner::agent_end(const std::string &prompt,
                           const std::string &answer,
                           const std::string &status,
                           const std::string &session_id) {
  std::vector<HookDef> matching;
  {
    std::lock_guard<std::mutex> lk(mu);
    for (const auto &h : defs) {
      if (h.event == HookEvent::agent_end)
        matching.push_back(h);
    }
  }
  if (matching.empty())
    return;

  Json payload = {{"event", "agent.end"},
                  {"text", clipped(redact(prompt), kMaxCaptureBytes)},
                  {"answer", clipped(redact(answer), kMaxCaptureBytes)},
                  {"status", status},
                  {"session_id", session_id},
                  {"workspace", root.string()}};

  std::vector<std::thread> to_join;
  auto join_finished = [&]() noexcept {
    for (auto &t : to_join) {
      if (t.joinable())
        t.join();
    }
    to_join.clear();
  };
  {
    std::unique_lock<std::mutex> lk(bg_mu);
    auto collect_done = [&]() {
      auto it = bg_tasks.begin();
      while (it != bg_tasks.end()) {
        if (it->done->load(std::memory_order_acquire)) {
          to_join.push_back(std::move(it->thread));
          it = bg_tasks.erase(it);
        } else {
          ++it;
        }
      }
    };
    collect_done();
    while (bg_tasks.size() >= 8) {
      bg_cv.wait(lk, [&]() {
        return bg_tasks.size() < 8 ||
               std::any_of(bg_tasks.begin(), bg_tasks.end(),
                           [](const BgTask &t) {
                             return t.done->load(std::memory_order_acquire);
                           });
      });
      collect_done();
    }
    auto done = std::make_shared<std::atomic<bool>>(false);
    std::thread worker;
    try {
      bg_tasks.reserve(bg_tasks.size() + 1);
      worker = std::thread([this, done, matching = std::move(matching),
                            payload = std::move(payload)]() {
        struct DoneGuard {
          HookRunner *self;
          std::shared_ptr<std::atomic<bool>> done;
          ~DoneGuard() noexcept {
            std::lock_guard<std::mutex> lk(self->bg_mu);
            done->store(true, std::memory_order_release);
            self->bg_cv.notify_all();
          }
        } done_guard{this, done};
        for (const auto &h : matching) {
          try {
            // agent.end is notification-only and ignores interactive Ctrl-C.
            auto r = exec_hook(h, payload, []() { return false; },
                               /*ignore_interrupt=*/true);
            if (!r.completed) {
              emit_log("hook", "agent.end " + h.label() + " failed: " + r.error);
              note_event("agent.end", h.label(), "error", r.error);
            } else if (r.exit_code != 0) {
              std::string detail = "exit " + std::to_string(r.exit_code);
              emit_log("hook",
                       "agent.end " + h.label() + " returned " + detail);
              note_event("agent.end", h.label(), "error", detail);
            } else {
              note_event("agent.end", h.label(), "ok");
            }
          } catch (const std::exception &e) {
            emit_log("hook",
                     "agent.end " + h.label() + " exception: " + e.what());
            note_event("agent.end", h.label(), "error", e.what());
          } catch (...) {
            emit_log("hook", "agent.end " + h.label() + " unknown exception");
            note_event("agent.end", h.label(), "error", "unknown exception");
          }
        }
      });
      bg_tasks.push_back(BgTask{std::move(worker), std::move(done)});
    } catch (...) {
      lk.unlock();
      if (worker.joinable())
        worker.join();
      join_finished();
      throw;
    }
  }
  join_finished();
}

void HookRunner::drain() {
  std::vector<BgTask> to_join;
  {
    std::lock_guard<std::mutex> lk(bg_mu);
    to_join.swap(bg_tasks);
    bg_cv.notify_all();
  }
  for (auto &t : to_join) {
    if (t.thread.joinable())
      t.thread.join();
  }
}

} // namespace mk
