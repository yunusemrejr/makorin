#include "config_overlay.hpp"
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <utility>

namespace mk {
namespace {
constexpr size_t kMaxKeySegments = 16;
constexpr size_t kMaxConfigFileBytes = 1024 * 1024;

bool has_control_char(std::string_view s) {
  for (char ch : s) {
    auto c = static_cast<unsigned char>(ch);
    if (c < 0x20 || c == 0x7f)
      return true;
  }
  return false;
}

bool is_regular_file_safe(const fs::path &p) {
  std::error_code ec;
  const fs::file_status st = fs::symlink_status(p, ec);
  return !ec && fs::is_regular_file(st);
}

bool has_parent_traversal(const fs::path &p) {
  for (const auto &part : p) {
    if (part == "..")
      return true;
  }
  return false;
}

void merge_in_place(Json &base, const Json &overlay) {
  if (!base.is_object() || !overlay.is_object()) {
    base = overlay;
    return;
  }
  for (auto it = overlay.begin(); it != overlay.end(); ++it) {
    auto existing = base.find(it.key());
    if (existing != base.end() && existing->is_object() &&
        it.value().is_object()) {
      merge_in_place(*existing, it.value());
    } else {
      base[it.key()] = it.value();
    }
  }
}
} // namespace

Json recursive_merge(const Json &base, const Json &overlay) {
  if (!base.is_object() || !overlay.is_object())
    return overlay;
  Json merged = base;
  merge_in_place(merged, overlay);
  return merged;
}

Json parse_config_kv(const std::string &spec) {
  size_t eq = spec.find('=');
  if (eq == std::string::npos)
    throw std::invalid_argument("Config override missing '=': " + redact(spec));

  std::string_view key(spec.data(), eq);
  if (key.empty())
    throw std::invalid_argument("Config override has empty key: " +
                                redact(spec));

  std::vector<std::string> segments;
  std::string seg;
  for (size_t i = 0; i <= key.size(); ++i) {
    if (i == key.size() || key[i] == '.') {
      if (seg.empty())
        throw std::invalid_argument(
            "Config override has empty key path segment: " + redact(spec));
      if (has_control_char(seg))
        throw std::invalid_argument(
            "Config override key segment contains control character: " +
            redact(spec));
      segments.push_back(std::move(seg));
      seg.clear();
      if (segments.size() > kMaxKeySegments)
        throw std::invalid_argument(
            "Config override key exceeds maximum of 16 segments: " +
            redact(spec));
      continue;
    }
    if (key[i] == '\\' && i + 1 < key.size() &&
        (key[i + 1] == '.' || key[i + 1] == '\\')) {
      seg.push_back(key[++i]);
    } else {
      seg.push_back(key[i]);
    }
  }

  std::string raw_value = spec.substr(eq + 1);
  Json value = Json::parse(raw_value, nullptr, false);
  if (value.is_discarded())
    value = std::move(raw_value);

  for (size_t i = segments.size(); i-- > 0;) {
    Json node = Json::object();
    node[segments[i]] = std::move(value);
    value = std::move(node);
  }
  return value;
}

fs::path resolve_config_file(const std::string &spec,
                             const fs::path &config_dir) {
  if (spec.empty() || spec.find('\0') != std::string::npos)
    throw std::invalid_argument("Invalid config file spec");

  const bool has_json_suffix = spec.ends_with(".json");
  std::vector<fs::path> searched;
  searched.reserve(6);

  auto try_candidate = [&](const fs::path &candidate) -> bool {
    searched.push_back(candidate);
    std::error_code ec;
    const fs::file_status st = fs::symlink_status(candidate, ec);
    if (!ec && fs::is_symlink(st))
      throw std::invalid_argument("Refusing symlink config file: " +
                                  redact(candidate.string()));
    return !ec && fs::is_regular_file(st);
  };

  fs::path exact(spec);
  if (try_candidate(exact))
    return exact;

  if (!has_json_suffix) {
    fs::path exact_json(spec + ".json");
    if (try_candidate(exact_json))
      return exact_json;
  }

  if (!exact.is_absolute() && !config_dir.empty()) {
    if (has_parent_traversal(exact))
      throw std::invalid_argument(
          "Path traversal ('..') is not allowed in relative config preset: " +
          redact(spec));

    fs::path preset = config_dir / "presets" / exact;
    if (try_candidate(preset))
      return preset;
    if (!has_json_suffix) {
      fs::path preset_json = config_dir / "presets" / (spec + ".json");
      if (try_candidate(preset_json))
        return preset_json;
    }

    fs::path in_dir = config_dir / exact;
    if (try_candidate(in_dir))
      return in_dir;
    if (!has_json_suffix) {
      fs::path in_dir_json = config_dir / (spec + ".json");
      if (try_candidate(in_dir_json))
        return in_dir_json;
    }
  }

  std::string message = "Config file not found for '" + redact(spec) +
                        "'. Searched:";
  for (const auto &p : searched) {
    message += ' ';
    message += redact(p.string());
  }
  throw std::invalid_argument(std::move(message));
}

Json load_config_spec(const std::string &spec, const fs::path &config_dir) {
  if (spec.find('=') != std::string::npos &&
      !is_regular_file_safe(fs::path(spec)))
    return parse_config_kv(spec);

  fs::path path = resolve_config_file(spec, config_dir);
  std::string contents = read_file(path, kMaxConfigFileBytes);
  Json parsed;
  try {
    parsed = Json::parse(contents);
  } catch (const Json::parse_error &e) {
    throw std::invalid_argument("Invalid JSON in config file '" +
                                redact(path.string()) + "': " +
                                redact(e.what()));
  }
  if (!parsed.is_object())
    throw std::invalid_argument("Config file must contain a JSON object: " +
                                redact(path.string()));
  return parsed;
}

Json apply_config_overlays(Json base, const std::vector<std::string> &specs,
                           const fs::path &config_dir) {
  for (const auto &spec : specs)
    merge_in_place(base, load_config_spec(spec, config_dir));
  return base;
}
} // namespace mk
