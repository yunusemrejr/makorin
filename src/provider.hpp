#pragma once
#include <nlohmann/json.hpp>
#include <stdexcept>
#include <string>
namespace mk {
using Json = nlohmann::json;
// A provider can bill a response that fails tool validation. Keep its
// accounting separate from execution so the next budget check sees the cost.
struct ReceiptError : std::runtime_error {
  Json receipt;
  ReceiptError(const std::string &message, const Json &usage)
      : std::runtime_error(message), receipt(usage) {}
};
bool native_decision(const std::string &model);
Json model_inventory(const Json &config, const std::string &provider);
Json discover_models(const Json &config, const std::string &provider);
std::size_t request_size(const Json &config, const std::string &model,
                         const Json &messages, const Json &tools,
                         const std::string &effort);
Json adapter_info(const Json &config, const std::string &model,
                  const std::string &effort);
Json complete(const Json &config, const std::string &model,
              const Json &messages, const Json &tools,
              const std::string &effort);
bool supports_embeddings(const Json &caps);
void begin_embedding(std::size_t bytes);
Json embed(const Json &config, const std::string &model, const Json &texts);
Json capabilities(const Json &config, const std::string &model);
namespace provider_detail {
Json parse_completion(const Json &response);
Json parse_embeddings(const Json &response, std::size_t count);
} // namespace provider_detail
} // namespace mk
