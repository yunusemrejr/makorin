#pragma once
#include "runtime.hpp"
namespace mk {
Json diagnostics(const Json &shell_result);
Json git_changes(const fs::path &root, const Json &args);
} // namespace mk
