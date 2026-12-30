#pragma once
#include "state.hpp"
namespace mk {
size_t token_estimate(const std::string &model, const std::string &text,
                      const Json &config);
std::string useful_context(const Json &messages, size_t end, size_t bytes);
Json prefix_change(const std::string &previous, const std::string &current);
Json cache_stats(const Json &stats);
void retain_result(const Journal &log, const std::string &id,
                   const std::string &redacted, bool important);
std::string fetch_result(const Journal &log, const std::string &id);
} // namespace mk
