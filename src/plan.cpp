#include "plan.hpp"
#include "raii.hpp"
#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <set>
#include <stdexcept>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>

namespace mk {
namespace {

constexpr size_t kMaxPlanBytes = 256 * 1024;

std::string read_nofollow_file(const fs::path &p, size_t max_bytes) {
  UniqueFd fd(
      ::open(p.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK));
  if (!fd) {
    if (errno == ENOENT)
      return {};
    throw std::runtime_error("Cannot open plan file: " +
                             std::string(std::strerror(errno)));
  }
  struct stat st{};
  if (::fstat(fd.get(), &st) != 0) {
    throw std::runtime_error("Cannot stat plan file: " +
                             std::string(std::strerror(errno)));
  }
  if (!S_ISREG(st.st_mode))
    throw std::runtime_error("Plan path is not a regular file");
  std::string out;
  char buf[8192];
  while (out.size() < max_bytes) {
    size_t want = std::min(sizeof(buf), max_bytes - out.size());
    ssize_t n = ::read(fd.get(), buf, want);
    if (n > 0) {
      out.append(buf, static_cast<size_t>(n));
    } else if (n == 0) {
      break;
    } else if (errno == EINTR) {
      continue;
    } else {
      throw std::runtime_error("Failed reading plan file: " +
                               std::string(std::strerror(errno)));
    }
  }
  return out;
}

void write_nofollow_atomic(const fs::path &dir, const fs::path &target,
                           std::string_view content) {
  private_dir(dir);
  struct stat st{};
  if (::lstat(target.c_str(), &st) == 0 && !S_ISREG(st.st_mode))
    throw std::runtime_error("Refusing non-regular plan target");
  fs::path tmp = dir / (".plan-" + random_id(6) + ".tmp");
  UniqueFd fd(::open(tmp.c_str(),
                     O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC,
                     0600));
  if (!fd) {
    throw std::runtime_error("Cannot create temporary plan file: " +
                             std::string(std::strerror(errno)));
  }
  struct TmpCleanup {
    const fs::path &path;
    bool active = true;
    ~TmpCleanup() noexcept {
      if (active)
        ::unlink(path.c_str());
    }
  } cleanup{tmp};

  size_t off = 0;
  while (off < content.size()) {
    ssize_t w = ::write(fd.get(), content.data() + off, content.size() - off);
    if (w > 0) {
      off += static_cast<size_t>(w);
    } else if (w < 0 && errno == EINTR) {
      continue;
    } else {
      throw std::runtime_error("Failed writing plan file: " +
                               std::string(std::strerror(errno)));
    }
  }
  if (::fsync(fd.get()) != 0 && errno != EINVAL && errno != EROFS) {
    throw std::runtime_error("Failed syncing plan file: " +
                             std::string(std::strerror(errno)));
  }
  fd.reset();
  if (::rename(tmp.c_str(), target.c_str()) != 0) {
    throw std::runtime_error("Failed committing plan file: " +
                             std::string(std::strerror(errno)));
  }
  cleanup.active = false;
  UniqueFd dir_fd(
      ::open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
  if (!dir_fd) {
    throw std::runtime_error("Failed opening plan directory for sync: " +
                             std::string(std::strerror(errno)));
  }
  while (::fsync(dir_fd.get()) != 0) {
    if (errno == EINTR)
      continue;
    if (errno == EINVAL || errno == EROFS)
      break;
    throw std::runtime_error("Failed syncing plan directory: " +
                             std::string(std::strerror(errno)));
  }
}

} // namespace

std::string work_mode_name(WorkMode mode) {
  return mode == WorkMode::plan ? "plan" : "build";
}

WorkMode parse_work_mode(const std::string &name) {
  return trim(name) == "plan" ? WorkMode::plan : WorkMode::build;
}

PlanSession::PlanSession(fs::path state_dir, std::string session_id)
    : plans_dir(std::move(state_dir) / "plans") {
  // Sanitize session_id defensively (session_id() already restricts to hex/prefix).
  std::string safe_id;
  for (char c : session_id) {
    if (std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_')
      safe_id.push_back(c);
  }
  if (safe_id.empty())
    safe_id = "session";
  file = plans_dir / (safe_id + ".md");
}

void PlanSession::ensure_plan_file(bool truncate) {
  private_dir(plans_dir);
  struct stat st{};
  bool exists = (::lstat(file.c_str(), &st) == 0);
  if (exists && !S_ISREG(st.st_mode))
    throw std::runtime_error("Plan file path is not a regular file");
  if (!exists || truncate)
    write_nofollow_atomic(plans_dir, file, "");
}

void PlanSession::enter_plan() {
  std::lock_guard<std::mutex> guard(reminder_lock_);
  ensure_plan_file(true);
  current.store(WorkMode::plan, std::memory_order_release);
  pending_reminders.clear();
  pending_reminders.push_back(
      "<system-reminder>\n"
      "Plan mode is active. The user asked you to plan before making any "
      "workspace edits.\n"
      "- You MUST NOT edit workspace files, emit shell outputs, call external "
      "mutating MCP tools, publish to GitHub, or assign writable worker scopes.\n"
      "- You MAY inspect the codebase with read-only tools (read, inspect, "
      "search, git read views, read-only shell without outputs, read-only "
      "parallel workers with scope:[]).\n"
      "- Build your concrete implementation and verification plan in the "
      "session plan file using `plan_file` (path: " +
      file.string() +
      ").\n"
      "- When the plan is complete and ambiguities are resolved, call "
      "`plan_exit` to request explicit user approval to switch to Build mode. "
      "Do not ask 'is this plan okay?' via ask_user when plan_exit applies.\n"
      "</system-reminder>");
}

void PlanSession::enter_build() {
  std::lock_guard<std::mutex> guard(reminder_lock_);
  current.store(WorkMode::build, std::memory_order_release);
  pending_reminders.clear();
  pending_reminders.push_back(
      "<system-reminder>\n"
      "Plan mode has ended and Build mode is now active. You may now edit "
      "workspace files and run checks to execute the approved plan. You can "
      "re-read the recorded plan via `plan_file` (action: \"read\").\n"
      "</system-reminder>");
}

void PlanSession::restore(WorkMode mode) {
  std::lock_guard<std::mutex> guard(reminder_lock_);
  current.store(mode, std::memory_order_release);
  if (mode == WorkMode::plan) {
    try {
      ensure_plan_file(false);
    } catch (const std::exception &e) {
      pending_reminders.push_back(
          "<system-reminder>\nWarning: failed to restore session plan file (" +
          file.string() + "): " + e.what() + "\n</system-reminder>");
    } catch (...) {
      pending_reminders.push_back(
          "<system-reminder>\nWarning: failed to restore session plan file (" +
          file.string() + "): unknown error\n</system-reminder>");
    }
  }
}

std::vector<std::string> PlanSession::consume_reminders() {
  std::lock_guard<std::mutex> guard(reminder_lock_);
  std::vector<std::string> out;
  out.swap(pending_reminders);
  return out;
}

std::string PlanSession::subagent_reminder() const {
  return "<system-reminder>\n"
         "Plan mode is active. This worker is strictly read-only (scope: []). "
         "Explore and return findings with exact file:line citations without "
         "editing workspace files or proposing mutating actions.\n"
         "</system-reminder>";
}

Json PlanSession::read_plan() const {
  try {
    std::string text = read_nofollow_file(file, kMaxPlanBytes);
    return {{"ok", true},
            {"path", file.string()},
            {"bytes", text.size()},
            {"content", text}};
  } catch (const std::exception &e) {
    return {{"ok", false}, {"error", e.what()}, {"path", file.string()}};
  }
}

Json PlanSession::write_plan(const std::string &content, bool append) {
  if (!valid_utf8(content))
    return {{"ok", false}, {"error", "Plan content must be valid UTF-8"}};
  try {
    std::string next = content;
    if (append) {
      std::string existing = read_nofollow_file(file, kMaxPlanBytes);
      if (!existing.empty() && existing.back() != '\n' && !content.empty() &&
          content.front() != '\n') {
        existing.push_back('\n');
      }
      next = existing + content;
    }
    if (next.size() > kMaxPlanBytes) {
      return {{"ok", false},
              {"error", "Plan file exceeds 256 KiB limit (" +
                            std::to_string(next.size()) + " bytes)"}};
    }
    write_nofollow_atomic(plans_dir, file, next);
    return {{"ok", true},
            {"path", file.string()},
            {"bytes", next.size()},
            {"appended", append}};
  } catch (const std::exception &e) {
    return {{"ok", false}, {"error", e.what()}, {"path", file.string()}};
  }
}

std::optional<std::string> PlanSession::check_tool_allowed(
    const std::string &tool_name, const Json &args, bool is_worker) const {
  if (current.load(std::memory_order_acquire) != WorkMode::plan)
    return std::nullopt;

  // Strict default-deny allowlist for Plan mode.
  static const std::set<std::string> kAlwaysReadOnly = {
      "read",          "inspect",        "search",    "git_changes",
      "history",       "knowledge",      "output",    "skills",
      "directive",     "capabilities",   "resources", "quality_guide",
      "peers",         "web_search",     "mcp_list",  "shell_job",
      "ask_user",      "todo_write",     "lsp",       "read_spill",
      "session_search"};

  if (kAlwaysReadOnly.count(tool_name))
    return std::nullopt;

  if (tool_name == "plan_file" || tool_name == "plan_exit") {
    if (is_worker)
      return "Tool '" + tool_name + "' is only available to the main agent";
    return std::nullopt;
  }

  if (tool_name == "git") {
    static const std::set<std::string> kReadOnlyGitViews = {
        "",      "status", "branch",       "branches", "log",
        "stat",  "stats",  "diff",         "staged",   "patch",
        "staged-patch",    "verify",       "show"};
    if (!args.is_object()) {
      return "Plan mode is active: git arguments must be an object.";
    }
    if (args.contains("action") && !args["action"].is_null()) {
      if (!args["action"].is_string() ||
          !args["action"].get_ref<const std::string &>().empty()) {
        return "Plan mode is active: mutating git actions are blocked until "
               "Build mode is approved.";
      }
    }
    if (args.contains("view") && !args["view"].is_null()) {
      if (!args["view"].is_string() ||
          !kReadOnlyGitViews.count(args["view"].get_ref<const std::string &>())) {
        return "Plan mode is active: only read-only git views are allowed "
               "until Build mode is approved.";
      }
    }
    return std::nullopt;
  }

  if (tool_name == "shell") {
    // Makorin's shell runs inside a disposable offline bwrap overlay and cannot
    // modify host files UNLESS `outputs` is specified.
    if (args.is_object() && args.contains("outputs") &&
        !args["outputs"].is_null()) {
      if (!args["outputs"].is_array() || !args["outputs"].empty()) {
        return "Plan mode is active: shell `outputs` are blocked (workspace is "
               "read-only). Run read-only inspection commands without `outputs`.";
      }
    }
    return std::nullopt;
  }

  if (tool_name == "parallel") {
    if (is_worker)
      return "Workers cannot invoke parallel";
    if (!args.is_object() || !args.contains("tasks") ||
        !args["tasks"].is_array()) {
      return "Plan mode is active: parallel tasks must be a valid read-only array.";
    }
    for (const auto &t : args["tasks"]) {
      if (t.is_object() && t.contains("scope") && !t["scope"].is_null()) {
        if (!t["scope"].is_array() || !t["scope"].empty()) {
          return "Plan mode is active: parallel workers must be read-only "
                 "(omit `scope` or set `scope: []`).";
        }
      }
    }
    return std::nullopt;
  }

  return "Plan mode is active (read-only): tool '" + tool_name +
         "' is blocked until the user approves switching to Build mode via "
         "`plan_exit` or `/build`.";
}

} // namespace mk
