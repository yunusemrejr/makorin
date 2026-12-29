#include "repository.hpp"
#include <map>
namespace mk {
Json repository(const fs::path &root, const std::string &view) {
  using Args = std::vector<std::string>;
  static const std::map<std::string, Args> views{
      {"status",
       {"status", "--porcelain=v2", "--branch", "--untracked-files=normal",
        "--ignore-submodules=all"}},
      {"diff",
       {"diff", "--no-ext-diff", "--no-textconv", "--ignore-submodules=all",
        "--stat"}},
      {"staged",
       {"diff", "--cached", "--no-ext-diff", "--no-textconv",
        "--ignore-submodules=all", "--stat"}},
      {"log", {"log", "--no-show-signature", "-n", "15", "--format=%h %s"}},
      {"branches",
       {"branch", "--list",
        "--format=%(HEAD) %(refname:short) %(objectname:short)"}}};
  auto it = views.find(view);
  if (it == views.end())
    throw std::invalid_argument("Unknown repository view");
  Args argv = {
      "/usr/bin/git",         "--no-pager", "--no-optional-locks",      "-c",
      "core.fsmonitor=false", "-c",         "core.hooksPath=/dev/null", "-C",
      root.string()};
  argv.insert(argv.end(), it->second.begin(), it->second.end());
  auto r = run(argv, "", 15, 65536);
  return {
      {"code", r.code}, {"stdout", redact(r.out)}, {"stderr", redact(r.err)}};
}
} // namespace mk
