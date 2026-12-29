#pragma once
#include "runtime.hpp"
#include <mutex>
#include <set>
namespace mk {
Json resources();
Json configuration();
fs::path config_path();
fs::path workspace_state(const fs::path &root);
Json sessions(const fs::path &state);
std::string dump(const Json &j, int indent = -1);
std::string clipped(std::string text, size_t n);
class Journal {
  int fd = -1;
  mutable std::mutex lock;
  Json totals = Json::object();
  void fold(const Json &entry);

public:
  const fs::path dir;
  const std::string id;
  const fs::path path;
  Json history = Json::array(), models = Json::object();
  std::string pending;
  bool pending_goal = false;
  std::set<std::string> files;
  Journal(fs::path state, std::string session, const fs::path &root);
  ~Journal();
  void event(std::string type, Json data);
  Json stats() const;
  void export_log(const fs::path &destination) const;
  std::string recall(const std::string &query, size_t limit = 6000) const;
};
} // namespace mk
