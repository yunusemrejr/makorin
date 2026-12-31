#pragma once
#include "accounting.hpp"
#include "bridge.hpp"
#include "evidence.hpp"
#include "execution_mode.hpp"
#include "jobs.hpp"
#include "mcp.hpp"
#include <atomic>
#include <functional>
#include <list>
namespace mk {
class LspPool;
using Report = std::function<void(std::string, std::string)>;
using Provider =
    std::function<Json(const Json &, const std::string &, const Json &,
                       const Json &, const std::string &)>;
class Engine {
  Journal &log;
  ShellJobs jobs{log};
  Bridge &bridge;
  fs::path root;
  Report report;
  Provider provider;
  std::mutex bridge_lock, edit_lock, steering_lock, prefix_lock;
  std::atomic<int> workers = 0;
  std::atomic<bool> accepting = false;
  bool unfinished = false;
  std::string unresolved;
  std::string last_exit_status;
  std::string last_submission;
  void save_configured_trajectory(const std::string &status = {},
                                  const std::string &sub = {}) const;
  std::map<std::string,Json> advice_cache;
  Json advise(const std::string &phase,const Json &signals);
  std::vector<std::string> corrections;
  Json pending_models;
  bool apply_models();
  Json instructions(const std::string &model) const;
  std::set<std::string> changed, uncertain_targets;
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
  Json infer(std::string role, std::string model, const Json &messages,
             const Json &tools, std::string level);
  Json infer_once(const std::string &role, const std::string &model,
                  const Json &messages, const Json &tools,
                  const std::string &level, const std::string &inference,
                  unsigned attempt);
  Json tool(Mcp &mcp, const std::string &role, const std::string &name,
            const Json &args, const std::string &assignment,
            bool worker_check = false, const std::string &operation = {},
            uint64_t epoch = 0, uint64_t start_epoch = 0);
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
  void compact(Json &messages, size_t budget, const std::string &assignment,
               bool main);
  std::string run_turn(const std::string &prompt, bool goal, Json recovery);
  bool apply_steering(Json &messages, bool closing = false);
  void check_correction();
  Mcp &connection();

public:
  // Provided only by a live terminal. Models cannot manufacture approval.
  std::function<bool(const Json &, const std::function<void()> &)>
      approve_publish;
  // Provided only by a live terminal for confirm-mode shell gating.
  std::function<ConfirmDecision(const Json &)> confirm_actions;
  Json config;
  Engine(Journal &j, Bridge &b, Json c, Report r, Provider p = {});
  ~Engine() noexcept;
  std::string ask(const std::string &prompt, bool goal = false);
  std::string retry(std::string argument);
  Json run_human_command(const std::string &command);
  bool incomplete() const noexcept { return unfinished; }
  const std::string &exit_status() const noexcept { return last_exit_status; }
  const std::string &submission() const noexcept { return last_submission; }
  void configure(const Json &settings);
  void queue_models(const Json &settings);
  bool steer(const std::string &text);
  bool accepting_steering() const { return accepting; }
  Json inspect(const std::string &name, const Json &args);
  Json shell_jobs(const std::string &args);
  Json lsp_status() const;
  Json lsp_shutdown();
  Json spills(const std::string &args) const;
  Json leftovers();
};
Json tool_specs(bool worker, bool include_lsp = true);
Json skills(const fs::path &root, const std::string &name);
Json skill_catalog(const fs::path &root);
} // namespace mk
