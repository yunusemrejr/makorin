#pragma once
#include "runtime.hpp"
#include <cstddef>
#include <string>
#include <vector>

namespace mk {

enum class ExecutionMode { yolo, confirm, human };

ExecutionMode parse_execution_mode(const std::string &s);
std::string execution_mode_name(ExecutionMode m);

void validate_whitelist_actions(const Json &value);
bool action_whitelisted(const std::string &command,
                        const std::vector<std::string> &patterns);

struct ConfirmDecision {
  enum class Kind { approve, reject, switch_yolo, switch_human };
  Kind kind = Kind::approve;
  std::string reason;
};

ConfirmDecision parse_confirm_reply(const std::string &reply);

bool stdin_is_interactive();

void pad_unexecuted_tool_calls(
    Json &messages, const Json &calls, size_t start_index,
    const std::string &reason,
    const std::string &interrupt_type = "UserRejection");

Json format_human_command_message(const std::string &command);
Json format_human_observation_message(const std::string &command,
                                      const Json &shell_result);

} // namespace mk
