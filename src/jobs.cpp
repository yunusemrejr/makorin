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
  {
    lock_guard guard(lock);
    if (active.contains(id))
      throw invalid_argument("Background shell ID already active");
    if (active.size() >= 4)
      throw runtime_error("Four background shells are running. Check shell_job "
                          "before starting another.");
    active.emplace(id, Active{monitor, started_mono});
    ++in_flight;
  }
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
    {
      lock_guard guard(lock);
      active.erase(id);
      if (in_flight > 0)
        --in_flight;
      finished.notify_all();
    }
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
  auto rows = journal.insights("shell_jobs");
  Json visible = Json::array();
  for (auto &row : rows) {
    if (!row.is_object())
      continue;
    string row_role =
        row.contains("role") && row["role"].is_string()
            ? row["role"].get<string>()
            : "";
    if (role != "main" && row_role != role)
      continue;
    string row_id =
        row.contains("id") && row["id"].is_string() ? row["id"].get<string>()
                                                    : "";
    string row_status =
        row.contains("status") && row["status"].is_string()
            ? row["status"].get<string>()
            : "";
    if (row_status == "running") {
      bool monotonic = false;
      {
        lock_guard guard(lock);
        if (auto it = active.find(row_id); it != active.end()) {
          long long elapsed = chrono::duration_cast<chrono::milliseconds>(
                                  chrono::steady_clock::now() - it->second.started)
                                  .count();
          row["elapsed_ms"] = max(0LL, elapsed);
          monotonic = true;
        }
      }
      if (!monotonic && row.contains("started_ms") &&
          row["started_ms"].is_number_integer())
        row["elapsed_ms"] =
            max(0LL, now() - row["started_ms"].get<long long>());
    }
    if (!id.empty() && row_id == id) {
      if (stop && row_status == "running") {
        if (!cancel(id)) {
          auto refreshed = journal.insights("shell_jobs");
          bool still_running = false;
          Json prev_elapsed =
              row.contains("elapsed_ms") ? row["elapsed_ms"] : Json();
          for (auto &fresh : refreshed) {
            if (!fresh.is_object())
              continue;
            string fresh_id =
                fresh.contains("id") && fresh["id"].is_string()
                    ? fresh["id"].get<string>()
                    : "";
            if (fresh_id != id)
              continue;
            string fresh_role =
                fresh.contains("role") && fresh["role"].is_string()
                    ? fresh["role"].get<string>()
                    : "";
            if (role != "main" && fresh_role != role)
              throw invalid_argument("Unknown background shell ID");
            string fresh_status =
                fresh.contains("status") && fresh["status"].is_string()
                    ? fresh["status"].get<string>()
                    : "";
            if (fresh_status != "running")
              return fresh;
            still_running = true;
            row = std::move(fresh);
            if (!prev_elapsed.is_null())
              row["elapsed_ms"] = prev_elapsed;
            break;
          }
          if (!still_running)
            throw invalid_argument("Unknown background shell ID");
          bool is_active = false;
          {
            lock_guard guard(lock);
            is_active = active.contains(id);
          }
          if (!is_active) {
            journal.event("shell_job",
                          {{"id", id}, {"status", "interrupted"}});
            row["status"] = "interrupted";
            return row;
          }
        } else {
          row["status"] = "cancelling";
        }
      }
      {
        lock_guard guard(lock);
        if (auto it = active.find(id); it != active.end()) {
          lock_guard tail_guard(it->second.monitor->lock);
          row["output"] = clipped(redact(safe(it->second.monitor->tail)), 1200);
          if (it->second.monitor->stop.stop_requested())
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
