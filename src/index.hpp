#pragma once
#include <filesystem>
#include <nlohmann/json.hpp>
#include <string>
namespace mk {
using Json = nlohmann::json;
Json index(const Json &config, const std::filesystem::path &root,
           const std::filesystem::path &state, const std::string &query,
           int limit, bool semantic, const std::string &scope = {});
} // namespace mk
