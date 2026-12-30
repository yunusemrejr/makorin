#pragma once
#include "state.hpp"
#include <map>

namespace mk {
Json tool_outcome(const std::string &tool, const Json &args,
                  const Json &result);
class Evidence {
  Journal &journal;
  mutable std::mutex mutex;
  unsigned long revision = 0;
  std::map<std::string, unsigned long> path_versions;
  std::set<std::string> unchecked;
  Json failures, checks, effects;
  Json snapshot() const;
  void save();

public:
  explicit Evidence(Journal &j) : journal(j) { reset(Json::object()); }
  void reset(const Json &recovery);
  void changed(const Json &paths);
  void invalidate(const std::set<std::string> &paths);
  unsigned long version(const std::set<std::string> &scope = {}) const;
  Json state() const;
  bool missing() const;
  std::string reason() const;
  void record(const std::string &id, const std::string &role,
              const std::string &tool, const Json &args, const Json &outcome,
              unsigned long started);
  void resolve(const std::string &id, const std::string &explanation);
  bool claim(const std::string &key);
};
} // namespace mk
