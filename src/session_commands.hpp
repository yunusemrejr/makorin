#pragma once
#include "cli_options.hpp"
#include "engine.hpp"
#include "terminal.hpp"
#include <deque>
#include <filesystem>
#include <functional>
#include <future>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace mk {

enum class SessionCommandAction {
  handled,
  quit,
  switch_session,
};

struct SessionCommandResult {
  SessionCommandAction action = SessionCommandAction::handled;
  std::string headless_answer;
  bool error = false;
  std::string error_message;
};

struct SessionCommandContext {
  Journal &journal;
  Engine &engine;
  Bridge &bridge;
  Terminal &term;
  Json &config;
  const Json &base_config;
  Json &prefs;
  const fs::path &root;
  const fs::path &state;
  const fs::path &preferences;
  const CliOptions &opts;
  bool once;
  bool interactive;
  bool json_mode;
  int &exit_code;
  std::unique_ptr<Journal> &next_session;
  const Json &inventory;
  const Json &quota_current;
  std::function<void(const Json &, bool)> remember;
  std::function<bool(const std::function<void(Json &)> &, bool)> persist;
  std::function<void(const std::string &, const std::string &, bool)>
      select_model;
  std::function<void(const std::string &)> check_decision_inventory;
  std::function<void(const std::string &)> resolve_model;
  std::function<bool(bool)> browse_catalog;
  std::function<Json(const std::string &)> refresh_inventory;
  std::function<Json()> read_quota;
  std::function<void()> on_selection_changed;
  std::function<Json(const std::string &, const Json &)> inspect;
  std::function<std::string(std::function<std::string()>)> run_turn;
  std::function<void(const std::string &)> resolve_git_approval;
  std::function<void(const std::string &)> resolve_plan_approval;
  std::function<bool(const ConfirmDecision &)> resolve_confirm;
};

std::string json_str(const Json &obj, const char *key,
                     const std::string &fallback = {});
Json models(const Json &c);
Json read_settings(const fs::path &path);
// Each writer merges just the roles the user selected so concurrent terminals
// sharing defaults do not clobber each other's unrelated selections.
bool update_settings(const fs::path &path,
                     const std::function<void(Json &)> &change,
                     bool nonblocking = false);
std::string format_pending_shell_actions(const Json &pending_shell);
bool model_has_known_pricing(const Json &cfg, const std::string &model);

// All role pickers in a session share a provider's in-flight request. Only
// the foreground loop publishes completed snapshots to the editor.
class Catalog {
  const Json &config;
  std::map<std::string, std::future<Json>> jobs;
  std::deque<std::string> queue;
  std::map<std::string, long long> expires;
  long long next_refresh = 0;
  bool dirty = false;
  void start();
  void schedule(const std::string &name);
  void collect(bool wait);

public:
  Json &inventory;
  explicit Catalog(Json &cfg);
  void changed_selection();
  void resolve(const std::string &model);
  // Loads prices and context sizes for the selected router models. Returns
  // after max_wait_ms at the latest and keeps loading in the background.
  void prepare(int max_wait_ms);
  // Collects finished loads. True when the inventory changed.
  bool poll();
  bool browse(bool wait = false);
  Json refresh(const std::string &name);
};

// Estimates earlier calls that ran before their model's price was known.
void price_usage(const Json &config, Journal &journal);

class QuotaRefresh {
  struct Job {
    unsigned generation;
    std::future<Json> result;
  };
  std::vector<Job> jobs;
  unsigned generation = 1;
  bool requested = false;
  const Json &config;
  Journal &journal;

public:
  Json current = Json::object();
  QuotaRefresh(const Json &cfg, Journal &log);
  void selection_changed();
  void poll();
  void request();
  Json read();
};

bool handle_active_turn_command(SessionCommandContext &ctx,
                                const std::string &cmd,
                                const std::string &arg);
SessionCommandResult handle_session_command(SessionCommandContext &ctx,
                                            const std::string &line);

} // namespace mk
