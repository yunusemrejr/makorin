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
           const std::vector<std::string> &outputs = {},
           RunMonitor *monitor = nullptr);
// Scratch probes and one-off verifier scripts are not the page the user asked
// to change. Refuse them before anything is published.
bool persistence_probe(const std::string &path);
Json regression_control(const fs::path &root, const fs::path &state,
                        const std::string &snapshot, const std::string &path,
                        const std::string &command, int timeout,
                        const std::string &latest_snapshot = {});
std::string read_workspace_text(const fs::path &root, const std::string &path);
Json read_workspace(const fs::path &root, const std::string &path, int line,
                    int count);
// false means absent (a verifiable deletion), null means uninspectable.
// Compare metadata arrays only within a live check. They are not content IDs.
Json workspace_stamp(const fs::path &root, const std::string &path);
bool requires_review(const Json &changes, std::set<std::string> paths = {});
// Each rename or removal is visible separately. On a partial batch, applied
// still lists published paths, including any whose directory sync failed.
// The record callback persists the intent before the first publication.
Json edit_workspace(const fs::path &root, const fs::path &state,
                    const Json &changes, bool reviewed,
                    const std::function<void(const std::string &, const Json &)> &record = {},
                    const std::function<void()> &before_publish = {});
// Compare saved and current states without restoring any files. A match is
// evidence of the current contents, not of which process wrote them.
Json load_edit(const fs::path &root, const fs::path &state,
               const std::string &snapshot);
Json reconcile_edit(const fs::path &root, const fs::path &state,
                    const std::string &snapshot);
} // namespace mk
