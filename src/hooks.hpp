#pragma once
#include "runtime.hpp"
#include <atomic>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace mk {

enum class HookEvent { tool_before, tool_after, agent_start, agent_end };

struct HookDef {
  HookEvent event = HookEvent::tool_before;
  std::string command;
  std::vector<std::string> argv;
  std::string matcher;
  double timeout = 30.0;
  bool fail_closed = false;
  std::vector<std::string> env_passthrough;

  bool matches(const std::string &tool_name) const;
  std::string label() const;
};

// Linear-time wildcard/alternation matcher (no std::regex ReDoS).
// Supports exact match, `|` alternatives, optional `^`/`$` anchors, `.*`, `*`, `?`.
bool match_hook_pattern(const std::string &pattern, const std::string &name);

// Parse and strictly validate config["hooks"]. Throws std::runtime_error on invalid
// definitions so a misconfigured security guard is never silently dropped.
// Keys beginning with '_' are ignored as documentation/examples.
std::vector<HookDef> parse_hooks(const Json &section);

// Scrub secret-looking and dangerous loader/shell environment variables, keeping
// explicitly allowed passthrough variables (loader/shell vars can never pass through).
std::vector<std::string> scrubbed_hook_env(
    const std::vector<std::string> &passthrough,
    const std::vector<std::pair<std::string, std::string>> &extra = {});

std::string hook_event_name(HookEvent ev);

class HookRunner {
public:
  using CancelCheck = std::function<bool()>;
  using LogFn = std::function<void(const std::string &, const std::string &)>;

  HookRunner(std::vector<HookDef> hooks, fs::path project_root, LogFn log = {});
  ~HookRunner();

  HookRunner(const HookRunner &) = delete;
  HookRunner &operator=(const HookRunner &) = delete;

  void reconfigure(std::vector<HookDef> hooks);
  bool empty() const;
  Json summary() const;

  // Returns block reason if a tool.before hook exits 2, or fails/times out with
  // fail_closed=true, or is cancelled while running. Never throws.
  std::optional<std::string> before_tool(const std::string &tool_name,
                                         const Json &tool_args,
                                         const std::string &call_id,
                                         bool is_worker,
                                         const std::string &session_id,
                                         const CancelCheck &cancelled = {});

  // Runs tool.after hooks. Exit 2 appends stderr as `[tool.after hook feedback]`
  // to the returned feedback string (empty string if no hook gave feedback).
  std::string after_tool(const std::string &tool_name, const Json &tool_args,
                         const std::string &call_id, bool is_worker,
                         const std::string &result_text, bool ok,
                         const std::string &session_id,
                         const CancelCheck &cancelled = {});

  // Runs agent.start hooks. Exit 0 stdout segments are joined (capped) as
  // untrusted turn context. Never throws.
  std::string agent_start(const std::string &prompt,
                          const std::string &session_id,
                          const CancelCheck &cancelled = {});

  // Runs agent.end hooks asynchronously on a tracked thread (joined on destruction).
  // Status should be one of: "done", "unverified", "error", "cancelled".
  void agent_end(const std::string &prompt, const std::string &answer,
                 const std::string &status, const std::string &session_id);

  // Wait for any in-flight agent.end notification threads (useful in tests/shutdown).
  void drain();

private:
  struct RunResult {
    bool completed = false;
    int exit_code = -1;
    std::string stdout_text;
    std::string stderr_text;
    std::string error;
    bool cancelled = false;
  };

  RunResult exec_hook(const HookDef &hook, const Json &payload,
                      const CancelCheck &cancelled,
                      bool ignore_interrupt = false) const;
  void note_event(const std::string &event, const std::string &label,
                  const std::string &outcome, const std::string &detail = {});
  void emit_log(const std::string &who, const std::string &msg) const;

  struct BgTask {
    std::thread thread;
    std::shared_ptr<std::atomic<bool>> done;
  };

  mutable std::mutex mu;
  std::vector<HookDef> defs;
  fs::path root;
  LogFn logger;
  std::vector<Json> recent;

  std::mutex bg_mu;
  std::condition_variable bg_cv;
  std::vector<BgTask> bg_tasks;
};

} // namespace mk
