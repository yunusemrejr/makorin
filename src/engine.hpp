#pragma once
#include "accounting.hpp"
#include "bridge.hpp"
#include "context.hpp"
#include "directives.hpp"
#include "evidence.hpp"
#include "execution_mode.hpp"
#include "hooks.hpp"
#include "jobs.hpp"
#include "mcp.hpp"
#include "plan.hpp"
#include "profiles.hpp"
#include <atomic>
#include <functional>
#include <list>
#include <memory>
#include <optional>
#include <vector>
namespace mk {
class LspPool;
using Report = std::function<void(std::string, std::string)>;
using Provider =
    std::function<Json(const Json &, const std::string &, const Json &,
                       const Json &, const std::string &)>;

struct TurnLimits {
  int max_rounds = 0;       // <= 0 keeps configured/default allowance
  double timeout_sec = 0.0; // <= 0 disables wall-clock cooperative limit
};

class Engine {
  Journal &log;
  ShellJobs jobs{log};
  Bridge &bridge;
  fs::path root;
  Report report;
  Provider provider;
  mutable std::mutex directives_lock;
  mutable std::shared_ptr<const DirectivesBundle> directives_cache;
  std::shared_ptr<const DirectivesBundle>
  refresh_directives(bool refresh_computer = false) const;
  std::mutex bridge_lock, edit_lock, steering_lock, prefix_lock;
  mutable std::mutex state_lock, tab_lock;
  std::map<std::string, std::map<std::string, std::string>> role_owned_tabs;
  std::map<std::string, std::string> output_sources;
  std::atomic<int> web_search_bot_blocks = 0;
  std::atomic<int> evidence_reads_while_paused = 0;
  static constexpr int kMaxEvidenceReadsWhilePaused = 16;
  bool has_git = false;
  bool standalone_answer_turn = false;
  std::atomic<int> workers = 0;
  std::atomic<bool> accepting = false;
  std::atomic<bool> turn_cancelled = false;
  bool unfinished = false;
  std::string unresolved;
  std::string last_exit_status;
  std::string last_submission;
  std::string failure_code;
  void save_configured_trajectory(const std::string &status = {},
                                  const std::string &sub = {}) const;
  std::map<std::string, Json> advice_cache;
  Json advise(const std::string &phase, const Json &signals);
  std::vector<std::string> corrections, unread;
  std::string follow_up;    // New text joining the goal being resumed.
  bool continuing = false;  // The user asked to go on, not to inspect.
  Json pending_models;
  bool apply_models();
  Json instructions(const std::string &model, const DirectivesBundle &rules) const;
  std::set<std::string> changed, uncertain_targets, session_created_files;
  std::map<std::string, std::string> latest_edits, first_edits;
  std::string demand, effort, project_guidance, turn_id, effort_reason;
  Admission admission;
  Evidence proof;
  std::unique_ptr<Mcp> client;
  Json client_settings;
  mutable std::unique_ptr<LspPool> lsp_pool;
  LspPool &lsp();
  std::map<std::string, std::string> prefixes;
  std::list<std::string> prefix_lru;
  std::unique_ptr<HookRunner> hook_runner;
  std::unique_ptr<PlanSession> plan_session;
  std::string agent_name = "default";
  std::optional<AgentProfile> active_profile;
  Json todos = Json::array();
  std::mutex todos_lock; // Orders read-modify-write updates of the list.
  std::atomic<bool> todos_touched = false;
  void save_todos(const Json &next);
  TokenCalibrator calibrator;
  TurnLimits turn_limits{};
  long long turn_deadline_ms = 0;
  // Written before any worker starts.
  std::chrono::steady_clock::time_point turn_started;
  bool is_cancelled() const noexcept;
  void reload_hooks();
  void emit_sink(const std::string &kind, const Json &data) const;
  std::size_t last_context_tokens = 0, compact_failed_at = 0;
  std::optional<std::size_t> autocompact_override;
  std::string effort_override, goal_verify_cmd;
  int goal_max_turns_override = 0;
  double goal_budget_override = 0.0;
  std::vector<std::string> allow_prefixes, project_mcp_warnings;
  Json project_mcp_servers = Json::object();
  Json effective_mcp_cached = Json::object();
  std::string pending_goal_off;
  std::string goal_claim_evidence, verified_cmd_evidence;
  bool active_goal_turn = false;
  mutable std::mutex mcp_schema_lock;
  std::set<std::string> drifted_mcp_tools, checked_mcp_servers;
  std::map<std::string, std::pair<std::size_t, std::size_t>>
      cached_mcp_per_server;
  std::size_t cached_mcp_tools_bytes = 0, cached_mcp_tools_count = 0;
  void refresh_effective_mcp();
  const Json &effective_mcp() const;
  void record_mcp_list_and_check_frozen(const std::string &server,
                                        const Json &listed);
  Json infer(std::string role, std::string model, const Json &messages,
             const Json &tools, std::string level);
  Json infer_once(const std::string &role, const std::string &model,
                  const Json &messages, const Json &tools,
                  const std::string &level, const std::string &inference,
                  unsigned attempt);
  bool actor_tab_is_local(const std::string &role,
                          const std::string &tab) const;
  bool is_local_browser_call(const std::string &role, const std::string &name,
                             const Json &args) const;
  std::optional<std::string> check_tool_policy(const std::string &name,
                                               const Json &args,
                                               bool is_worker,
                                               const std::string &role = "main") const;
  Json tool(Mcp &mcp, const std::string &role, const std::string &name,
            const Json &args, const std::string &assignment,
            bool worker_check = false, const std::string &operation = {},
            uint64_t epoch = 0, uint64_t start_epoch = 0,
            std::string *directive_digest = nullptr);
  struct WorkerLimits {
    int batch, turn, concurrency;
  };
  WorkerLimits worker_limits() const;
  Json delegate(const Json &tasks);
  bool review(const std::string &name, const Json &args,
              const std::string &role, const std::string &assignment);
  Json review_opinion(const std::string &model, Json messages);
  Json goal_review(unsigned pass, unsigned long revision);
  std::string loop(std::string role, std::string model, Json &messages,
                   bool goal, const Json &job = Json::object());
  bool compact(Json &messages, size_t budget, const std::string &assignment,
               bool main, bool force = false, bool emit_compact = true);
  std::string run_turn(const std::string &prompt, bool goal, Json recovery);
  bool apply_steering(Json &messages, bool closing = false);
  void check_correction();
  bool is_user_mcp_server(const std::string &server) const;
  std::map<std::string, std::string>
  owned_tabs_for(const std::string &role) const;
  bool actor_owns_browser_tab(const std::string &role,
                              const std::string &tab) const;
  Mcp &connection();

public:
  // Provided only by a live terminal. Models cannot manufacture approval.
  std::function<bool(const Json &, const std::function<void()> &)>
      approve_publish;
  // Provided only by a live terminal for confirm-mode shell gating.
  std::function<ConfirmDecision(const Json &)> confirm_actions;
  // Optional interactive handlers (used by `makorin serve` and interactive TUI).
  std::function<std::optional<std::string>(const std::string &question,
                                           const Json &options)>
      ask_handler;
  std::function<bool(const std::string &plan_summary)> plan_exit_handler;
  // Optional structured observer for streaming runtime hosts (`makorin serve`).
  std::function<void(const std::string &kind, const Json &data)> event_sink;
  Json config;
  Engine(Journal &j, Bridge &b, Json c, Report r, Provider p = {});
  ~Engine() noexcept;
  std::string ask(const std::string &prompt, bool goal = false);
  std::string retry(std::string argument);
  // True for an MCP call that only observes and so needs no reviewer.
  bool mcp_read_only(const std::string &server, const std::string &tool,
                     const Json &args) const;
  // Messages accepted by a turn that stopped before reading them.
  std::vector<std::string> take_unread();
  Json run_human_command(const std::string &command);
  bool incomplete() const noexcept { return unfinished; }
  const std::string &exit_status() const noexcept { return last_exit_status; }
  const std::string &submission() const noexcept { return last_submission; }
  std::string last_error_code() const { return failure_code; }
  void configure(const Json &settings);
  void queue_models(const Json &settings);
  void set_turn_limits(TurnLimits limits) { turn_limits = limits; }
  void cancel_active() noexcept { turn_cancelled.store(true); }
  void clear_cancel() noexcept { turn_cancelled.store(false); }
  WorkMode work_mode() const;
  void set_work_mode(WorkMode mode);
  const PlanSession &plan() const { return *plan_session; }
  std::string active_agent() const {
    std::lock_guard<std::mutex> lk(state_lock);
    return agent_name;
  }
  Json set_agent(const std::string &name);
  Json available_agents() const;
  Json hook_summary() const;
  Json current_todos() const {
    std::lock_guard<std::mutex> lk(state_lock);
    return todos;
  }
  std::string summarize_session();
  bool steer(const std::string &text);
  bool accepting_steering() const { return accepting; }
  Json inspect(const std::string &name, const Json &args);
  Json shell_jobs(const std::string &args);
  Json lsp_status() const;
  Json lsp_shutdown();
  Json directives_command(const std::string &arg);
  Json spills(const std::string &args) const;
  Json leftovers();
  std::string context_report();
  Json compact_now();
  Json goal_status() const;
  void clear_goal();
  std::string resume_goal();
  std::string dream();
  void set_effort_override(std::string level);
  std::string current_effort() const;
  void set_autocompact_override(std::optional<std::size_t> tokens);
  std::size_t active_autocompact_tokens() const;
  void set_goal_options(std::string verify_cmd, int max_turns,
                        double budget_usd);
  void set_allow_prefixes(std::vector<std::string> prefixes);
  void set_project_mcp(Json servers, std::vector<std::string> warnings);
};
Json tool_specs(bool worker, bool include_lsp = false,
                const std::vector<std::string> &excluded_tools = {});
Json skills(const fs::path &root, const std::string &name);
Json skill_catalog(const fs::path &root);
} // namespace mk
