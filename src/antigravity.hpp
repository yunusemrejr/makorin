#pragma once
#include "runtime.hpp"
namespace mk {
Json antigravity(const Json &config, const std::string &model,
                 const Json &messages, const Json &tools, int timeout);
Json agy_response(const Json &result);
std::string agy_payload(const Json &messages, const Json &tools);
Json quota(const Json &config);
} // namespace mk
