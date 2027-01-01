#pragma once
#include "state.hpp"
namespace mk {
bool goal_is_active(const Json &goal) noexcept;
void supervise(Json &monitor, const Json &entry);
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
} // namespace mk
