#pragma once
#include "runtime.hpp"
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>

namespace mk {
enum class ActionMode { tools, text, auto_mode };

ActionMode parse_action_mode(const std::string &s);
std::string action_mode_name(ActionMode mode);
bool use_text_actions(const Json &config, bool model_supports_tools);
void validate_action_regex(const std::string &pattern);
std::string text_action_instructions(const Json &config);

struct TextActionParseResult {
  bool ok = false;
  Json calls = Json::array();
  std::string format_error;
  size_t actions_found = 0;
};

TextActionParseResult parse_text_actions(const std::string &content,
                                         const Json &config,
                                         const std::string &finish_reason,
                                         uint64_t step_index);

std::optional<std::string> check_text_submission(const Json &shell_result);

std::string format_text_observation(const Json &tool_result,
                                    size_t max_chars = 10000);
} // namespace mk
