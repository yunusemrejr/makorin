#pragma once
#include "runtime.hpp"
#include <string>
#include <vector>

namespace mk {
// Deep-merges two JSON values: if both are objects, recursively merges every
// key from overlay into a copy of base; otherwise returns overlay.
Json recursive_merge(const Json &base, const Json &overlay);

// Splits spec on the first '=' into a dotted key path (1..16 non-empty
// segments without control characters or NUL) and a value parsed as JSON if
// valid or treated as a raw string otherwise. Returns a nested JSON object.
Json parse_config_kv(const std::string &spec);

// Resolves a config file spec in order:
//   1) exact path spec (if regular file)
//   2) spec + ".json" (if no ".json" suffix and regular file)
//   3) config_dir / "presets" / spec (and with ".json")
//   4) config_dir / spec (and with ".json")
// Rejects '..' traversal components when resolving relative preset names
// inside config_dir. Throws std::invalid_argument listing searched paths.
fs::path resolve_config_file(const std::string &spec,
                             const fs::path &config_dir);

// If spec contains '=', delegates to parse_config_kv; otherwise resolves the
// file, reads up to 1 MiB with read_file, parses JSON, and requires an object.
Json load_config_spec(const std::string &spec, const fs::path &config_dir);

// Applies overlay specs left-to-right onto base via recursive_merge.
Json apply_config_overlays(Json base, const std::vector<std::string> &specs,
                           const fs::path &config_dir);
} // namespace mk
