#pragma once
#include "state.hpp"
#include <future>
#include <stop_token>

namespace mk {
// The originating loop owns the futures. Only cancellation and observation
// cross that boundary, never the worker's authority to apply edits.
class ShellJobs {
  std::mutex lock;
  std::map<std::string, std::shared_ptr<RunMonitor>> active;
  Journal &journal;

public:
  explicit ShellJobs(Journal &j) : journal(j) {}
  std::future<Json> start(const fs::path &root, const std::string &role,
                          const std::string &id, std::string command,
                          int seconds);
  Json query(const std::string &role, const std::string &id, bool cancel);
  bool cancel(const std::string &id);
};
} // namespace mk
