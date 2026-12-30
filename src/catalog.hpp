#pragma once
#include "runtime.hpp"
namespace mk {
Json capability_index(const fs::path &state, const Json &config,
                      const Json &native, const Json &skills,
                      const Json &signals, std::string_view task = {});
Json remember_schema(const fs::path &state, const Json &config,
                     const std::string &server, const Json &list);
} // namespace mk
