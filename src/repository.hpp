#pragma once
#include "runtime.hpp"
#include <functional>
#include <set>
namespace mk {
using RefLookup =
    std::function<Result(const std::string &, const std::string &)>;
bool is_git_workspace(const fs::path &root);
Json verify_repository(const fs::path &root, const RefLookup &lookup);
// Query the real checkout without executing repository-supplied pager, diff,
// textconv or filesystem monitor commands.
Json repository(const fs::path &root, const std::string &view,
                const std::string &path = "");
Json recover_repository_edits(const fs::path &root, const fs::path &state,
                              const std::set<std::string> &paths);
// The publisher supplies the validated origin and full ref.
Result push_tip(const fs::path &, const std::string &, const std::string &,
                const std::string &);
using PushRef = std::function<Result(const fs::path &, const std::string &,
                                     const std::string &, const std::string &)>;
using PublishGate = std::function<void(const Json &)>;
Json publication_files(const fs::path &root, const fs::path &snapshots,
                       const Json &request);
// Each entry carries the original and intended contents from edit snapshots.
// The gate must approve this exact checkout before any local or remote write.
Json publish_repository(const fs::path &root, const Json &files,
                        const std::string &subject, const PublishGate &approve,
                        const PublishGate &committed, const Json &prior = {},
                        const RefLookup &lookup = {}, const PushRef &push = {});
} // namespace mk
