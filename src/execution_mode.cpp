#include "execution_mode.hpp"
#include "guards.hpp"
#include "state.hpp"
#include <memory>
#include <mutex>
#include <regex>
#include <sstream>
#include <stdexcept>
#include <string_view>
#include <unistd.h>
#include <unordered_map>
#include <vector>

namespace mk {
namespace {

constexpr size_t kMaxWhitelistPatterns = 256;
constexpr size_t kMaxWhitelistPatternLength = 512;
constexpr size_t kMaxObservationBytes = 16000;

std::string extract_string_field(const Json &obj,
                                 std::initializer_list<const char *> keys) {
  for (const char *key : keys) {
    auto it = obj.find(key);
    if (it != obj.end() && it->is_string())
      return it->get<std::string>();
  }
  return {};
}

bool match_cached_pattern(const std::string &command,
                          const std::string &pattern) {
  if (pattern.empty() || pattern.size() > kMaxWhitelistPatternLength ||
      !check_safe_regex(pattern).empty())
    return false;
  static std::mutex cache_mutex;
  static std::unordered_map<std::string, std::shared_ptr<const std::regex>>
      cache;
  std::shared_ptr<const std::regex> rx;
  {
    std::lock_guard<std::mutex> guard(cache_mutex);
    if (auto it = cache.find(pattern); it != cache.end())
      rx = it->second;
  }
  if (!rx) {
    try {
      // The default executor recurses per character and overflows the stack on
      // a long command. The polynomial one needs neither stack nor backtracking.
      // Only its boolean result is used, so match preference does not matter.
      rx = std::make_shared<const std::regex>(
          pattern,
          std::regex::ECMAScript | std::regex_constants::__polynomial);
    } catch (const std::regex_error &) {
      return false;
    }
    std::lock_guard<std::mutex> guard(cache_mutex);
    if (auto it = cache.find(pattern); it != cache.end()) {
      rx = it->second;
    } else {
      if (cache.size() >= kMaxWhitelistPatterns)
        cache.clear();
      cache.emplace(pattern, rx);
    }
  }
  try {
    return std::regex_search(command, *rx,
                             std::regex_constants::match_continuous);
  } catch (const std::regex_error &) {
    return false;
  }
}

} // namespace

ExecutionMode parse_execution_mode(const std::string &s) {
  const std::string trimmed = trim(s);
  if (trimmed.empty() || trimmed == "yolo")
    return ExecutionMode::yolo;
  if (trimmed == "confirm")
    return ExecutionMode::confirm;
  if (trimmed == "human")
    return ExecutionMode::human;
  throw std::invalid_argument(
      "Invalid execution mode '" + safe(trimmed) +
      "'; expected yolo, confirm, or human");
}

std::string execution_mode_name(ExecutionMode m) {
  switch (m) {
  case ExecutionMode::yolo:
    return "yolo";
  case ExecutionMode::confirm:
    return "confirm";
  case ExecutionMode::human:
    return "human";
  }
  throw std::invalid_argument("Unknown execution mode");
}

void validate_whitelist_actions(const Json &value) {
  if (!value.is_array())
    throw std::invalid_argument("whitelist_actions must be an array of strings");
  if (value.size() > kMaxWhitelistPatterns)
    throw std::invalid_argument("whitelist_actions exceeds maximum of " +
                                std::to_string(kMaxWhitelistPatterns) +
                                " patterns");
  for (size_t i = 0; i < value.size(); ++i) {
    const auto &entry = value[i];
    if (!entry.is_string())
      throw std::invalid_argument("whitelist_actions[" + std::to_string(i) +
                                  "] must be a string");
    const std::string pattern = entry.get<std::string>();
    if (pattern.empty())
      throw std::invalid_argument("whitelist_actions[" + std::to_string(i) +
                                  "] must not be empty");
    if (pattern.size() > kMaxWhitelistPatternLength)
      throw std::invalid_argument("whitelist_actions[" + std::to_string(i) +
                                  "] exceeds maximum length of " +
                                  std::to_string(kMaxWhitelistPatternLength) +
                                  " characters");
    if (const std::string unsafe = check_safe_regex(pattern); !unsafe.empty())
      throw std::invalid_argument("whitelist_actions[" + std::to_string(i) +
                                  "] rejected unsafe regex: " + unsafe);
    try {
      (void)std::regex(pattern, std::regex::ECMAScript);
    } catch (const std::regex_error &e) {
      throw std::invalid_argument("whitelist_actions[" + std::to_string(i) +
                                  "] is not a valid ECMAScript regex: " +
                                  e.what());
    }
  }
}

bool action_whitelisted(const std::string &command,
                        const std::vector<std::string> &patterns) {
  for (const auto &pattern : patterns) {
    if (match_cached_pattern(command, pattern))
      return true;
  }
  return false;
}

ConfirmDecision parse_confirm_reply(const std::string &reply) {
  const std::string trimmed = trim(reply);
  if (trimmed.empty() || trimmed == "/approve")
    return {ConfirmDecision::Kind::approve, ""};
  if (trimmed == "/y" || trimmed == "/yolo")
    return {ConfirmDecision::Kind::switch_yolo, ""};
  if (trimmed == "/u" || trimmed == "/human")
    return {ConfirmDecision::Kind::switch_human,
            "Commands not executed. Switching to human mode."};
  if (trimmed == "/reject")
    return {ConfirmDecision::Kind::reject,
            "Commands not executed. The user rejected your commands with the "
            "following message: Rejected by user."};
  std::string message = trimmed;
  if (trimmed.starts_with("/reject ")) {
    message = trim(trimmed.substr(std::string_view("/reject ").size()));
    if (message.empty())
      message = "Rejected by user.";
  }
  return {ConfirmDecision::Kind::reject,
          "Commands not executed. The user rejected your commands with the "
          "following message: " +
              message};
}

bool stdin_is_interactive() { return isatty(STDIN_FILENO) != 0; }

void pad_unexecuted_tool_calls(Json &messages, const Json &calls,
                               size_t start_index, const std::string &reason,
                               const std::string &interrupt_type) {
  if (!messages.is_array())
    throw std::invalid_argument("messages must be a JSON array");
  if (!calls.is_array())
    throw std::invalid_argument("calls must be a JSON array");
  for (size_t i = start_index; i < calls.size(); ++i) {
    const auto &call = calls[i];
    if (!call.is_object() || !call.contains("id") ||
        !call.at("id").is_string() ||
        call.at("id").get_ref<const std::string &>().empty())
      throw std::invalid_argument("Tool call at index " + std::to_string(i) +
                                  " is missing a valid string id");
    const Json payload = {
        {"status", "not_executed"},
        {"interrupt_type", interrupt_type},
        {"exception_info", reason},
    };
    messages.push_back({
        {"role", "tool"},
        {"tool_call_id", call.at("id")},
        {"content", dump(payload)},
    });
  }
}

Json format_human_command_message(const std::string &command) {
  return {{"role", "user"},
          {"content", "User command:\n```bash\n" + redact(command) + "\n```"}};
}

Json format_human_observation_message(const std::string &command,
                                      const Json &shell_result) {
  std::ostringstream out;
  out << "User command executed:\n```bash\n" << redact(command) << "\n```\n";

  if (shell_result.is_object()) {
    for (const char *code_key : {"code", "returncode", "exit_code"}) {
      auto it = shell_result.find(code_key);
      if (it != shell_result.end() && it->is_number_integer()) {
        out << "<returncode>" << it->get<long long>() << "</returncode>\n";
        break;
      }
    }
    std::string stdout_text =
        extract_string_field(shell_result, {"out", "stdout", "output"});
    std::string stderr_text =
        extract_string_field(shell_result, {"err", "stderr"});
    if (!stdout_text.empty()) {
      out << "<stdout>\n"
          << clipped(redact(stdout_text), kMaxObservationBytes)
          << "\n</stdout>\n";
    }
    if (!stderr_text.empty()) {
      out << "<stderr>\n"
          << clipped(redact(stderr_text), kMaxObservationBytes)
          << "\n</stderr>\n";
    }
    if (stdout_text.empty() && stderr_text.empty() &&
        shell_result.contains("error") && shell_result["error"].is_string()) {
      out << "<error>\n"
          << clipped(redact(shell_result["error"].get<std::string>()),
                     kMaxObservationBytes)
          << "\n</error>\n";
    }
  } else if (!shell_result.is_null()) {
    out << "<output>\n"
        << clipped(redact(shell_result.is_string()
                              ? shell_result.get<std::string>()
                              : dump(shell_result)),
                   kMaxObservationBytes)
        << "\n</output>\n";
  }

  return {{"role", "user"}, {"content", out.str()}};
}

} // namespace mk
