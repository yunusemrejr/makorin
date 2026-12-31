#pragma once
#include "runtime.hpp"
#include <atomic>
#include <optional>
#include <string>
#include <vector>

namespace mk {

enum class WorkMode { build, plan };

std::string work_mode_name(WorkMode mode);
WorkMode parse_work_mode(const std::string &name);

class PlanSession {
public:
  PlanSession(fs::path state_dir, std::string session_id);

  WorkMode mode() const { return current.load(std::memory_order_acquire); }
  bool is_plan() const {
    return current.load(std::memory_order_acquire) == WorkMode::plan;
  }
  const fs::path &plan_path() const { return file; }

  // Switching to plan mode creates/truncates the canonical per-session plan file
  // inside Makorin's private state dir and queues one-shot plan-mode instructions.
  void enter_plan();

  // Switching to build mode preserves the written plan file and queues a
  // one-shot build-switch reminder.
  void enter_build();

  // Restores mode during journal replay without truncating any existing plan file.
  void restore(WorkMode mode);

  // Returns and clears pending mode-transition reminders (injected once).
  std::vector<std::string> consume_reminders();

  // Reminder injected into read-only worker subagents spawned during Plan mode.
  std::string subagent_reminder() const;

  // Read or write the canonical session plan file safely (O_NOFOLLOW, mode 0600,
  // UTF-8 validated, <= 256 KiB).
  Json read_plan() const;
  Json write_plan(const std::string &content, bool append = false);

  // Default-deny capability policy when in Plan mode.
  // Returns std::nullopt if permitted, or an explicit error string if blocked.
  std::optional<std::string> check_tool_allowed(const std::string &tool_name,
                                                const Json &args,
                                                bool is_worker) const;

private:
  fs::path plans_dir;
  fs::path file;
  std::atomic<WorkMode> current{WorkMode::build};
  mutable std::mutex reminder_lock_;
  std::vector<std::string> pending_reminders;

  void ensure_plan_file(bool truncate);
};

} // namespace mk
