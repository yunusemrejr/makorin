#include "jobs.hpp"
#include "actions.hpp"
#include <algorithm>
namespace mk {
using namespace std;

ShellJobs::~ShellJobs() noexcept {
  try {
    vector<shared_ptr<RunMonitor>> monitors;
    {
      lock_guard guard(lock);
      monitors.reserve(active.size());
      for (const auto &[_, entry] : active)
        monitors.push_back(entry.monitor);
    }
    for (const auto &monitor : monitors)
      monitor->stop.request_stop();
    unique_lock guard(lock);
    finished.wait(guard, [this] { return in_flight == 0; });
  } catch (...) {
  }
}

future<Json> ShellJobs::start(const fs::path &root, const string &role,
                              const string &id, string command, int seconds) {
  auto monitor = make_shared<RunMonitor>();
  auto started = now();
  auto started_mono = chrono::steady_clock::now();
  // Keep an ID's owner and running receipt visible as one transition.
  lock_guard registration(lock);
  if (active.contains(id))
    throw invalid_argument("Background shell ID already active");
  if (active.size() >= 4)
    throw runtime_error("Four background shells are running. Check shell_job "
                        "before starting another.");
  active.emplace(id, Active{monitor, started_mono});
  ++in_flight;
  try {
    journal.event("shell_job", {{"id", id},
                                {"role", role},
                                {"status", "running"},
                                {"command", clipped(command, 160)},
                                {"started_ms", started},
                                {"timeout", seconds}});
    return async(launch::async, [this, root, command = std::move(command),
                                 seconds, id, started_mono, monitor] {
      struct Guard {
        ShellJobs *self;
        string job_id;
        ~Guard() {
          lock_guard guard(self->lock);
          self->active.erase(job_id);
          if (self->in_flight > 0)
            --self->in_flight;
          self->finished.notify_all();
        }
      } in_flight_guard{this, id};
      Json result;
      try {
        result = shell(root, command, seconds, {}, monitor.get());
      } catch (const exception &e) {
        result = {{"error", e.what()}};
      }
      int code = result.value("code", -1);
      long long elapsed = chrono::duration_cast<chrono::milliseconds>(
                              chrono::steady_clock::now() - started_mono)
                              .count();
      Json receipt = {
          {"id", id},
          {"elapsed_ms", max(0LL, elapsed)},
          {"status",
           result.value("termination", code == 0 ? "exited" : "failed")}};
      if (code >= 0)
        receipt["code"] = code;
      receipt["output"] = clipped(redact(dump(result)), 900);
      // Emit completion event before releasing `id` in Guard::~Guard() so a
      // concurrent start() cannot reuse `id` and have its running entry
      // overwritten by this job's receipt.
      journal.event("shell_job", std::move(receipt));
      return result;
    });
  } catch (...) {
    active.erase(id);
    --in_flight;
    finished.notify_all();
    journal.event("shell_job", {{"id", id},
                                {"role", role},
                                {"started_ms", started},
                                {"status", "launch failed"}});
    throw;
  }
}

bool ShellJobs::cancel(const string &id) {
  lock_guard guard(lock);
  if (auto it = active.find(id); it != active.end())
    return it->second.monitor->stop.request_stop();
  return false;
}

Json ShellJobs::query(const string &role, const string &id, bool stop) {
  // A finished job publishes its receipt before leaving active. Pin the
  // registration while matching the journal owner to the live monitor so a
  // reused ID cannot expose another worker's output or stop its process.
  lock_guard guard(lock);
  auto rows = journal.insights("shell_jobs");
  Json visible = Json::array();
  for (auto &row : rows) {
    if (!row.is_object() || !row.contains("id") || !row["id"].is_string())
      continue;
    if (role != "main" && (!row.contains("role") || row["role"] != role))
      continue;
    const auto &key = row.at("id").get_ref<const string &>();
    if (!id.empty() && key != id)
      continue;
    if (row.contains("status") && row["status"] == "running") {
      auto it = active.find(key);
      if (it == active.end()) {
        row["status"] = "interrupted";
        if (stop && !id.empty())
          journal.event("shell_job", {{"id", key}, {"status", "interrupted"}});
      } else {
        const auto &job = it->second;
        auto elapsed = chrono::steady_clock::now() - job.started;
        row["elapsed_ms"] = chrono::duration_cast<chrono::milliseconds>(elapsed).count();
        if (stop && !id.empty())
          job.monitor->stop.request_stop();
        if (job.monitor->stop.stop_requested())
          row["status"] = "cancelling";
        if (!id.empty()) {
          lock_guard tail_guard(job.monitor->lock);
          row["output"] = clipped(redact(safe(job.monitor->tail)), 1200);
        }
      }
    }
    if (!id.empty())
      return row;
    row.erase("output");
    visible.push_back(std::move(row));
  }
  if (!id.empty() || stop)
    throw invalid_argument("Unknown background shell ID");
  return visible;
}
} // namespace mk
