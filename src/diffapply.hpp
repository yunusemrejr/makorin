#pragma once
#include "runtime.hpp"
#include <string>

namespace mk {

struct DiffApplyResult {
  bool ok = false;
  std::string error;
  // Ready-to-publish Makorin edit_workspace change specs: [{"path", "before", "after"}].
  Json changes = Json::array();
  int files = 0;
  int hunks = 0;
};

struct TextDiffResult {
  bool ok = false;
  std::string error;
  std::string result;
  int hunks_applied = 0;
};

// Apply a single-file unified diff (starting with @@ hunks or ---/+++ headers)
// to `original_text` in memory. Removed '-' lines must match strictly; up to
// `fuzz` (default 3) context lines may mismatch within +/-fuzz of old_start.
// Exact matches win first: near old_start, then a unique one anywhere. Preserves
// the original file's line endings and trailing-newline state.
TextDiffResult apply_unified_diff_text(const std::string &original_text,
                                       const std::string &diff_text,
                                       int fuzz = 3);

// Parse a single- or multi-file unified diff, validate every target path against
// workspace containment, symlinks, and protected_path, apply all hunks in memory
// (all-or-nothing), and emit standard `edit_workspace` change entries so edits
// inherit Makorin's snapshot, review, readback, and evidence guarantees.
DiffApplyResult build_diff_changes(const fs::path &root,
                                   const std::string &diff_text,
                                   const std::string &fallback_path = {},
                                   int fuzz = 3);

} // namespace mk
