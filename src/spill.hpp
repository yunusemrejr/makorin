#pragma once
#include "runtime.hpp"
#include "state.hpp"
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>

namespace mk {

struct RetainedText {
  std::string text;
  std::size_t total_bytes = 0;
  std::size_t omitted_bytes = 0;
  bool truncated = false;
};

// Bounds text to <= max_bytes preserving head + tail with an omission marker,
// never splitting multi-byte UTF-8 sequences.
[[nodiscard]] RetainedText retain_head_tail(std::string_view text,
                                            std::size_t max_bytes,
                                            std::size_t head_ratio_pct = 50);

// Injective path-segment encoding: keeps [A-Za-z0-9._-], encodes '~' and all
// other bytes as ~XX uppercase hex, and escapes ".", "..", and empty string.
// Truncates raw input at a UTF-8 boundary before encoding if > 48 bytes.
[[nodiscard]] std::string encode_spill_segment(std::string_view raw);

struct SpillEntry {
  std::string id;
  fs::path path;
  std::size_t total_bytes = 0;
  std::size_t total_lines = 0;
  std::string sha256;
};

// Stores redacted tool output spills under
// <state_dir>/spills/session-<sha256(session_id)[:12]>/ with strict owner/mode
// and symlink checks.
class SpillStore {
  fs::path dir_;

public:
  SpillStore(const fs::path &state_dir, std::string session_id);

  SpillEntry write(std::string_view tag, std::string_view content);

  [[nodiscard]] Json read_slice(std::string_view spill_id,
                                std::size_t start_line = 1,
                                std::size_t count = 80,
                                std::string_view query = {},
                                bool ignore_case = true) const;

  // Returns [{id, bytes, lines, mtime}, ...] sorted newest first (epoch ms).
  [[nodiscard]] Json list() const;

  static Json sweep(const fs::path &state_dir, long long max_age_seconds);
};

// Redacts text first; spills via SpillStore when size > inline_limit_bytes.
[[nodiscard]] std::optional<Json>
maybe_spill_output(const Journal &log, std::string_view tool_name,
                   std::string_view text,
                   std::size_t inline_limit_bytes = 18000);

} // namespace mk
