#pragma once
#include "runtime.hpp"
#include <array>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace mk {

// Deterministic deep key-sorted canonical JSON serialization using mk::dump().
[[nodiscard]] std::string canonical_json(const Json &value);

// O(N) prefix-sum tool-pairing scan over messages[1..N-1] (index 0 is system).
// Index i is a balanced cut point iff no tool call opened in [1, i) remains
// unmatched before i. Always includes messages.size().
[[nodiscard]] std::vector<std::size_t>
balanced_cut_points(const Json &messages);

// Returns the earliest balanced cut point i >= 1 whose serialized array tail
// messages[i..N-1] fits within max_bytes. Falls back to the last balanced cut
// point < messages.size() (or messages.size() if none).
[[nodiscard]] std::size_t select_balanced_tail(const Json &messages,
                                               std::size_t max_bytes);

// Returns a copy of messages with synthetic tool results appended for any
// unmatched tool_calls IDs remaining open at the end, in declaration order.
[[nodiscard]] Json close_dangling_tool_calls(const Json &messages,
                                             std::string_view reason);

// Tracks consecutive identical (tool, canonical_json(args)) calls and emits
// graduated advisories at configured streak thresholds.
class RepeatToolGuard {
  std::array<std::size_t, 3> thresholds_;
  std::string last_tool_;
  std::string last_args_canonical_;
  std::size_t streak_ = 0;

public:
  explicit RepeatToolGuard(
      std::array<std::size_t, 3> thresholds = {3, 5, 8}) noexcept;

  void reset() noexcept;

  [[nodiscard]] std::optional<std::string> observe(std::string_view tool,
                                                   const Json &args,
                                                   bool succeeded);
};

// Structural ReDoS guard: rejects nested quantifiers, repeating alternations,
// deep group nesting, and excessive quantifier counts before std::regex compile.
// Returns an empty string when safe, or an error reason when unsafe.
[[nodiscard]] std::string check_safe_regex(std::string_view pattern);

} // namespace mk
