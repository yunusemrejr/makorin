#pragma once
#include "runtime.hpp"
namespace mk {
Json shell(const fs::path &root, const std::string &command, int timeout);
Json read_workspace(const fs::path &root, const std::string &path, int line,
                    int count);
bool requires_review(const Json &changes);
Json edit_workspace(const fs::path &root, const fs::path &state,
                    const Json &changes, bool reviewed);
} // namespace mk
