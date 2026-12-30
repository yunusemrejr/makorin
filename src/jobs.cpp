#include "jobs.hpp"
#include "actions.hpp"
#include <algorithm>
namespace mk {
using namespace std;

future<Json> ShellJobs::start(const fs::path &root, const string &role,
                              const string &id, string command, int seconds) {
  lock_guard guard(lock);
  if (active.size() >= 4)
    throw runtime_error("Four background shells are running. Check shell_job "
                        "before starting another.");
  auto monitor = make_shared<RunMonitor>();
  active.emplace(id, monitor);
  auto started = now();
  try {
    journal.event("shell_job", {{"id", id},
                                {"role", role},
                                {"status", "running"},
                                {"command", clipped(command, 160)},
                                {"started_ms", started},
                                {"timeout", seconds}});
    return async(launch::async, [this, root, command = std::move(command),
                                 seconds, id, started, monitor] {
      Json result;
      try {
        result = shell(root, command, seconds, {}, monitor.get());
      } catch (const exception &e) {
        result = {{"error", e.what()}};
      }
      int code = result.value("code", -1);
      Json receipt = {
          {"id", id},
          {"elapsed_ms", max(0LL, now() - started)},
          {"status",
           result.value("termination", code == 0 ? "exited" : "failed")}};
      if (code >= 0)
        receipt["code"] = code;
      receipt["output"] = clipped(redact(dump(result)), 900);
      lock_guard guard(lock);
      active.erase(id);
      journal.event("shell_job", std::move(receipt));
      return result;
    });
  } catch (...) {
    active.erase(id);
    journal.event("shell_job", {{"id", id}, {"status", "launch failed"}});
    throw;
  }
}

bool ShellJobs::cancel(const string &id) {
  lock_guard guard(lock);
  if (auto it = active.find(id); it != active.end())
    return it->second->stop.request_stop();
  return false;
}

Json ShellJobs::query(const string &role, const string &id, bool stop) {
  auto rows = journal.insights("shell_jobs");
  Json visible = Json::array();
  for (auto &row : rows) {
    if (role != "main" && row.at("role") != role)
      continue;
    if (row.at("status") == "running")
      row["elapsed_ms"] =
          max(0LL, now() - row.at("started_ms").get<long long>());
    if (row.at("id") == id) {
      if (stop && row.at("status") == "running") {
        if (!cancel(id))
          return query(role, id, false);
        row["status"] = "cancelling";
      }
      {
        lock_guard guard(lock);
        if (auto it = active.find(id); it != active.end()) {
          lock_guard tail_guard(it->second->lock);
          row["output"] = clipped(redact(safe(it->second->tail)), 1200);
          if (it->second->stop.stop_requested())
            row["status"] = "cancelling";
        }
      }
      return row;
    }
    row.erase("output");
    visible.push_back(std::move(row));
  }
  if (!id.empty() || stop)
    throw invalid_argument("Unknown background shell ID");
  return visible;
}
} // namespace mk
