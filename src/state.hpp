#pragma once
#include "runtime.hpp"
#include <map>
#include <mutex>
#include <set>
#include <vector>
namespace mk {
class Bridge;
Json resources();
Json configuration();
fs::path config_path();
fs::path workspace_state(const fs::path &root);
bool session_id(const std::string &id);
std::string resolve_session_id(const fs::path &state,
                               const std::string &prefix);
Json sessions(const fs::path &state);
Json recent_edits(const fs::path &state, const std::set<std::string> &paths);
struct SessionPreview {
  std::string id, date, request;
  bool pending;
};
std::vector<SessionPreview> session_previews(const fs::path &state);
std::string session_list(const fs::path &state);
enum class Recall { context, notes, history };
std::string dump(const Json &j, int indent = -1);
std::string clipped(std::string text, size_t n);
// A writer holds the session lock for its lifetime. Live appends and startup
// replay both feed fold(), so a new event must have the same effect on either
// path. Read-only session browsing uses session_previews() instead.
class Journal {
  int fd = -1;
  mutable std::mutex lock;
  std::mutex mailbox_lock;
  bool append_failed = false;
  Json monitor = Json::object();
  Json directive_reads = Json::object();
  Json directive_index_state = Json::object();
  Json totals = Json::object();
  std::map<std::string, Json> requests;
  std::map<Json, Json> mail_receipts;
  std::vector<Json> pending_mail_keys;
  std::string active_request;
  size_t attempt = 0;
  void fold(const Json &entry);
  void refresh_pending();
  void append(std::string type, Json data, bool redact_data = true);

public:
  const fs::path dir;
  const std::string id;
  const fs::path path;
  Json history = Json::array(), models = Json::object();
  std::string pending;
  bool pending_goal = false;
  std::string work_mode = "build";
  std::string agent_profile = "default";
  Json todos = Json::array();
  std::set<std::string> files;
  Journal(fs::path state, std::string session, const fs::path &root);
  ~Journal();
  Json snapshot_directive_reads(const std::string &agent = {},
                                const std::string &role = {}) const;
  Json directive_state(const std::string &agent = "main") const;
  Json snapshot_history() const;
  Json snapshot_models() const;
  std::string snapshot_pending() const;
  bool snapshot_pending_goal() const;
  std::string snapshot_work_mode() const;
  std::string snapshot_agent_profile() const;
  Json snapshot_todos() const;
  std::set<std::string> snapshot_files() const;
  void event(std::string type, Json data);
  // The engine owns the conversation. Workers append tool events but never
  // publish a turn before the main thread joins them.
  void checkpoint(const Json &messages, bool complete = true,
                  const Json &mail = Json::array());
  Json pending_requests() const;
  // Receiving records a durable receipt before the bridge drops its copy.
  // Leave acknowledge false for turn input: only a complete checkpoint should
  // consume that mail. Explicit /inbox reads acknowledge immediately.
  Json mail(Bridge &bridge, bool acknowledge = false);
  void mail_processed(const Json &mail);
  Json stats() const;
  Json dashboard() const;
  Json knowledge(const fs::path &root, const std::string &query = "") const;
  Json insights(const std::string &key) const;
  void export_log(const fs::path &destination) const;
  std::string recall(const std::string &query, size_t limit = 6000,
                     Recall scope = Recall::context) const;
};
} // namespace mk
