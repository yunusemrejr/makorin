#pragma once
#include "state.hpp"
#include <map>
#include <memory>

namespace mk {
int strength(const std::string &level);
std::string check_level(const std::string &command);
Json tool_outcome(const std::string &tool, const Json &args,
                  const Json &result);
std::string verification_command(const std::string &command);
bool valid_worker_check(const std::string &command, const Json &outcome);
bool inputs_current(const fs::path &root, const Json &stamps);
class Evidence {
  Journal &journal;
  const fs::path root;
  std::map<std::string, std::shared_ptr<const Json>> verified;
  void revalidate_locked();
  void invalidate_locked(const std::set<std::string> &paths);
  mutable std::mutex mutex;
  unsigned long revision = 0;
  std::map<std::string, unsigned long> path_versions;
  std::set<std::string> unchecked;
  Json failures, checks, effects, rules;
  std::string minimum;
  // Effects already in the journal since the last reset. The list only grows,
  // so later events append to it instead of repeating it.
  std::optional<size_t> saved_effects;
  // Last saved failures map since reset; subsequent events store only deltas.
  std::optional<Json> saved_failures;
  Json snapshot() const;
  void save();

public:
  explicit Evidence(Journal &j) : journal(j), root(fs::current_path()) {
    reset(Json::object());
  }
  void reset(const Json &recovery, const Json &settings = Json::object());
  std::string required_level(const std::string &path) const;
  void changed(const Json &paths);
  void invalidate(const std::set<std::string> &paths);
  unsigned long version(const std::set<std::string> &scope = {}) const;
  Json state() const;
  bool missing() const;
  std::string reason(bool publishing = false) const;
  std::string brief() const;
  Json start_check(const Json &args) const;
  Json baseline(const std::string &path) const;
  void revalidate();
  void record(const std::string &id, const std::string &role,
              const std::string &tool, const Json &args, const Json &outcome,
              unsigned long started, const Json &before);
  void resolve(const std::string &id, const std::string &explanation);
  bool has_failure(const std::string &id) const;
  bool claimed(const std::string &key) const;
  bool claimed_mcp(unsigned long rev, uint64_t epoch, uint64_t start_epoch,
                   const std::string &payload) const;
  uint64_t max_mcp_epoch() const;
  bool claim(const std::string &key);
};
} // namespace mk
