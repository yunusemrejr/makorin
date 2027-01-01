#pragma once
#include "runtime.hpp"
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace mk {

// Canonical tool-exclusion predicate shared by tool_specs(), prompt assembly,
// and Engine::tool() defense-in-depth enforcement:
// - glob pattern when `pattern` contains '*' (linear-time, no backtracking)
// - exact tool name match
// - `__`-delimited namespace prefix (e.g. "mcp__git" matches "mcp__git__list",
//   while "write" does NOT match "todo_write").
bool tool_excluded(std::string_view pattern, std::string_view tool_name) noexcept;

bool any_tool_excluded(const std::vector<std::string> &patterns,
                       std::string_view tool_name) noexcept;

struct Frontmatter {
  std::string name;
  std::string description;
  std::vector<std::string> exclude_tools;
  std::string body;
};

// Parse optional leading YAML frontmatter (`--- ... ---`) for name, description,
// and exclude_tools (supports block `- item` lists and inline `[a, b]` lists).
Frontmatter parse_frontmatter(std::string_view text);

struct AgentProfile {
  std::string name;
  std::string description;
  std::vector<std::string> exclude_tools;
  std::string prompt;
  std::string origin; // "user" or "workspace"
  fs::path source;
};

// Discover custom agent profiles (`*.md`) from configured `agent_paths`,
// `<config_dir>/agents/`, and `<workspace>/.makorin/agents/`.
// Earlier directories win; `"default"` is reserved and never shadowed.
// Profiles can only narrow tools via `exclude_tools`, never grant permissions.
std::map<std::string, AgentProfile> discover_agents(const Json &config,
                                                    const fs::path &root);

struct CustomCommand {
  std::string name; // without leading '/'
  std::string description;
  std::string body;
  std::string origin; // "user" or "workspace"
  fs::path source;
};

// Discover custom markdown slash commands (`*.md`) from configured
// `command_paths`, `<config_dir>/commands/`, and `<workspace>/.makorin/commands/`.
// Built-in command names in `reserved_commands` are never shadowed.
std::map<std::string, CustomCommand>
discover_custom_commands(const Json &config, const fs::path &root,
                         const std::vector<std::string> &reserved_commands);

// Single-pass substitution of `$ARGUMENTS` and `${path}` (canonical workspace
// path) so substituted argument text is never recursively re-expanded.
std::string expand_command_template(std::string_view body,
                                    std::string_view arguments,
                                    const fs::path &root);

// Discover project guidance by walking upward from `root` to the enclosing Git
// repository top-level (bounded, symlink-safe, regular non-symlink AGENTS.md
// files, nearest-first), plus regular non-symlink files in `config["context_paths"]`.
// Clipped cleanly to `max_bytes` with an omission notice.
std::string discover_project_guidance(const Json &config, const fs::path &root,
                                      size_t max_bytes = 12000);

// Validate and normalize a structured todo list submitted by `todo_write`.
// Returns {"ok": true, "todos": [...], "counts": {...}} or {"ok": false, "error": ...}.
Json validate_todos(const Json &input);

// Merge an update into the saved list. Assign stable IDs, carry unfinished tasks
// the update omitted, and check dependencies. Same result shape as
// validate_todos, plus "carried" and "note" when tasks were kept.
Json reconcile_todos(const Json &previous, const Json &input);

// Return tasks whose `basis` cites a disproved claim to pending.
Json reopen_todos(Json todos, const std::set<std::string> &disproved,
                  Json &reopened);

// One bounded line of tasks still owed, or "" when none are.
std::string open_todos(const Json &todos);

// Human-readable rendering for `/todos` and compact summary for TUI/compaction.
std::string format_todos(const Json &todos);
std::string todo_badge(const Json &todos);

} // namespace mk
