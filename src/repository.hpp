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
// The publisher supplies the validated origin and full ref.
Result push_tip(const fs::path &, const std::string &, const std::string &,
                const std::string &);
using PushRef = std::function<Result(const fs::path &, const std::string &,
                                     const std::string &, const std::string &)>;
using PublishGate = std::function<void(const Json &)>;
// Each entry carries the original and intended contents from edit snapshots.
// The gate must approve this exact checkout before any local or remote write.
Json publish_repository(const fs::path &root, const Json &files,
                        const std::string &subject, const PublishGate &approve,
                        const PublishGate &committed, const Json &prior = {},
                        const RefLookup &lookup = {}, const PushRef &push = {});
} // namespace mk
