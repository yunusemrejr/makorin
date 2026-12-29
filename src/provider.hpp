#pragma once
#include <nlohmann/json.hpp>
#include <string>
namespace mk {
using Json = nlohmann::json;
Json complete(const Json &config, const std::string &model,
              const Json &messages, const Json &tools,
              const std::string &effort);
Json embed(const Json &config, const std::string &model, const Json &texts);
Json capabilities(const Json &config, const std::string &model);
namespace provider_detail {
Json parse_completion(const Json &response);
Json parse_embeddings(const Json &response, std::size_t count);
} // namespace provider_detail
} // namespace mk
