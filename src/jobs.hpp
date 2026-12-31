#pragma once
#include "state.hpp"
#include <chrono>
#include <condition_variable>
#include <future>
#include <stop_token>

namespace mk {
// The originating loop owns the futures. Only cancellation and observation
// cross that boundary, never the worker's authority to apply edits.
class ShellJobs {
  struct Active {
    std::shared_ptr<RunMonitor> monitor;
    std::chrono::steady_clock::time_point started;
  };
  std::mutex lock;
  std::condition_variable finished;
  size_t in_flight = 0;
  std::map<std::string, Active> active;
  Journal &journal;

public:
  explicit ShellJobs(Journal &j) : journal(j) {}
  ~ShellJobs() noexcept;
  std::future<Json> start(const fs::path &root, const std::string &role,
                          const std::string &id, std::string command,
                          int seconds);
  Json query(const std::string &role, const std::string &id, bool cancel);
  bool cancel(const std::string &id);
};
} // namespace mk
