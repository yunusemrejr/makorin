#pragma once
#include "runtime.hpp"
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>

namespace mk {

std::size_t parse_token_count(std::string_view text);

struct AutocompactClamp {
  std::size_t tokens = 0;
  std::string note;
};

AutocompactClamp clamp_autocompact(std::size_t requested, std::size_t window,
                                   std::size_t max_output,
                                   std::string_view model);

std::size_t effective_autocompact(
    const Json &config, std::string_view model, std::size_t window,
    std::size_t max_output, std::size_t default_tokens,
    std::optional<std::size_t> cli_override = std::nullopt);

std::string save_autocompact(std::string_view model,
                             std::optional<std::size_t> requested,
                             std::size_t window, std::size_t max_output);

struct ContextSnapshot {
  std::string model, session_id;
  std::size_t window = 0, compact_at = 0, last_input_tokens = 0;
  std::size_t system_bytes = 0;
  std::size_t local_tools_bytes = 0, local_tools_count = 0;
  std::size_t mcp_tools_bytes = 0, mcp_tools_count = 0;
  std::size_t conversation_bytes = 0, conversation_messages = 0;
};

std::string format_context_report(const ContextSnapshot &snap);

} // namespace mk
