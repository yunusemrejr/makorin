#pragma once
#include "runtime.hpp"
#include <cstddef>
#include <string>
namespace mk {
// Returns copies of matching capability objects with a fused relevance score.
Json rank_capabilities(const Json &candidates, const std::string &query,
                       size_t limit);
} // namespace mk
