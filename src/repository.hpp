#pragma once
#include "runtime.hpp"
namespace mk {
// Query the real checkout without executing repository-supplied pager, diff,
// textconv or filesystem monitor commands.
Json repository(const fs::path &root, const std::string &view,
                const std::string &path = "");
} // namespace mk
