#pragma once
#include "runtime.hpp"
namespace mk {
Json antigravity(const Json &config, const std::string &model,
                 const Json &messages, const Json &tools);
Json agy_response(const Json &result);
Json quota(const Json &config);
} // namespace mk
