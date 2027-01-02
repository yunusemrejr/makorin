#pragma once
#include "state.hpp"
namespace mk {
bool goal_is_active(const Json &goal) noexcept;
bool goal_is_paused(const Json &goal) noexcept;
bool has_goal_record(const Json &goal) noexcept;
std::string blocked_todos(const Json &todos);
void supervise(Json &monitor, const Json &entry);
inline constexpr char follow_up_prefix[] =
    "Latest message from the user. It takes precedence over earlier "
    "instructions: ";
bool is_local_browser_url(std::string_view url);
bool is_browser_meta_action(std::string_view action);
bool research_mcp(const std::string &server, const std::string &tool,
                  const std::string &action);
// Web, browser, history and network shells. File reads are not research.
bool research_observation(const std::string &tool, const Json &args);
// Non-English instructions outside quotations. Page text inside quotes stays.
bool working_language_rejected(const std::string &text);
// Round limit, unresolved browser call, or a deliverable that was never written.
bool external_worker_failure(const std::string &error);
// Empty when this required worker may start. Otherwise the refusal text.
std::string blocked_worker_reason(const Json &monitor, const std::string &id,
                                  const std::string &task);
bool apply_followup(const std::string &text);
bool implementation_target(const Json &requirement, const std::string &path);
bool continuation_prompt(const std::string &text);
// True when the user asks for subagents in so many words.
bool delegation_requested(const std::string &text);
Json requirements(const std::string &prompt);
// Recorded claims, newest first and bounded, with the reason any one fell.
Json beliefs(const Json &facts);
std::string completion_gap(const Json &monitor, const std::string &answer);
Json update_signal(Json previous, bool success);
Json tool_basis(const std::string &tool, const Json &args, const Json &before,
                const Json &result, const Json &outcome);
// Goal, corrections and verified findings that compaction and retry must keep.
std::string durable_constraints(const Journal &log);
} // namespace mk
