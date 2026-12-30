#pragma once
#include "runtime.hpp"
#include <functional>
namespace mk {
using RefLookup =
    std::function<Result(const std::string &, const std::string &)>;
Json verify_repository(const fs::path &root, const RefLookup &lookup);
// Query the real checkout without executing repository-supplied pager, diff,
// textconv or filesystem monitor commands.
Json repository(const fs::path &root, const std::string &view,
                const std::string &path = "");
} // namespace mk
