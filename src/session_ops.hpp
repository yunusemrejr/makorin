#pragma once
#include "state.hpp"
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>

namespace mk {

// Strips ANSI/C0/C1/bidi controls, collapses whitespace, truncates cleanly at
// max_codepoints UTF-8 scalar values, and redacts secrets.
[[nodiscard]] std::string normalize_session_title(std::string_view raw,
                                                  std::size_t max_codepoints = 80);

// Appends a session_title event unless source is "auto" and the current title
// is pinned with source "user".
Json set_session_title(Journal &log, std::string_view raw_title,
                       std::string_view source = "user");

// Non-destructively creates a new session JSONL seeded from source.history.
// origin must be "fork" or "rewind".
Json fork_session(const fs::path &state_dir, const fs::path &root,
                  const Journal &source, std::string_view origin = "fork",
                  std::optional<std::size_t> keep_user_turns = std::nullopt,
                  std::size_t rewind_turns = 0);

// Scans valid session JSONL files in state_dir and returns lineage metadata.
[[nodiscard]] Json session_lineage_info(const fs::path &state_dir);

// Formats a readable parent-to-child indented lineage tree for display.
[[nodiscard]] std::string
format_lineage_tree(const fs::path &state_dir,
                    std::string_view current_session = {});

} // namespace mk
