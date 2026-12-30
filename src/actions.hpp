#pragma once
#include "runtime.hpp"
#include <functional>
#include <set>
namespace mk {
// Internal entry point mounted in the disposable namespace by shell().
int capture_outputs(int argc, char **argv);
// With outputs, capture exact replacement proposals. Only edit_workspace
// publishes an approved proposal to the actual checkout.
Json shell(const fs::path &root, const std::string &command, int timeout,
           const std::vector<std::string> &outputs = {});
Json read_workspace(const fs::path &root, const std::string &path, int line,
                    int count);
// File identity and change times for short-lived verification only.
Json workspace_stamp(const fs::path &root, const std::string &path);
bool requires_review(const Json &changes, std::set<std::string> paths = {});
Json edit_workspace(const fs::path &root, const fs::path &state,
                    const Json &changes, bool reviewed,
                    const std::function<void(const std::string &, const Json &)> &record = {});
Json reconcile_edit(const fs::path &root, const fs::path &state,
                    const std::string &snapshot);
} // namespace mk
