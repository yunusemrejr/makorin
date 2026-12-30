#pragma once
#include <filesystem>
#include <nlohmann/json.hpp>
#include <string>
#include <vector>
namespace mk {
using Json = nlohmann::json;
std::vector<std::string> search_directories(const std::filesystem::path &root);
// Scope is a literal directory relative to root. Returned paths stay relative
// to root. The SQLite manifest can be replaced by another scope, so callers
// must use the returned results for this scan. Semantic queries may send text
// to the configured embedding provider on a cache miss.
Json index(const Json &config, const std::filesystem::path &root,
           const std::filesystem::path &state, const std::string &query,
           int limit, bool semantic, const std::string &scope = {});
} // namespace mk
