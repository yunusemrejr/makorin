#include "repository.hpp"
#include "protected.hpp"
#include <map>
namespace mk {
Json repository(const fs::path &root, const std::string &view,
                const std::string &path) {
  using Args = std::vector<std::string>;
  const bool patch = view == "patch" || view == "staged-patch";
  if (!path.empty()) {
    fs::path p(path);
    if (!patch || p.is_absolute() || p.lexically_normal() != p ||
        path.find('\0') != std::string::npos || !valid_utf8(path) ||
        redact(path) != path || protected_path(p))
      throw std::invalid_argument("Invalid or protected repository path");
    for (const auto &part : p)
      if (part == "." || part == "..")
        throw std::invalid_argument("Invalid or protected repository path");
  }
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
  if (!patch && it == views.end())
    throw std::invalid_argument("Unknown repository view");
  Args argv = {
      "/usr/bin/git",         "--no-pager", "--no-optional-locks",      "-c",
      "core.fsmonitor=false", "-c",         "core.hooksPath=/dev/null", "-C",
      root.string()};
  if (patch) {
    // Enumerate paths first, so protected files are never passed to a patch
    // command. Disabling rename detection prevents a protected old name from
    // being folded into an otherwise allowed file's patch.
    Args diff = {"diff",         "--no-ext-diff",           "--no-textconv",
                 "--no-renames", "--ignore-submodules=all", "--relative"};
    if (view == "staged-patch")
      diff.push_back("--cached");
    auto listing = argv;
    listing.insert(listing.end(), diff.begin(), diff.end());
    listing.insert(listing.end(), {"--name-only", "-z", "--"});
    if (!path.empty())
      listing.push_back(":(literal)" + path);
    auto files = run(listing, "", 15, 65536);
    if (files.code != 0 ||
        files.err.find("[output truncated]") != std::string::npos)
      return {{"code", files.code ? files.code : 1},
              {"stdout", ""},
              {"stderr", redact(files.err)}};
    auto command = argv;
    command.insert(command.end(), diff.begin(), diff.end());
    command.insert(command.end(), {"--no-color", "--"});
    size_t start = 0, count = 0;
    bool truncated = false;
    while (start < files.out.size()) {
      auto end = files.out.find('\0', start);
      if (end == std::string::npos)
        throw std::runtime_error("Incomplete Git file listing");
      auto file = files.out.substr(start, end - start);
      start = end + 1;
      if (file.empty() || protected_path(fs::path(file)) || !valid_utf8(file) ||
          redact(file) != file || (!path.empty() && file != path))
        continue;
      if (count++ == 32) {
        truncated = true;
        break;
      }
      command.push_back(":(literal)" + file);
    }
    if (!count)
      return {{"code", 0}, {"stdout", ""}, {"stderr", ""}};
    auto result = run(command, "", 15, 65536);
    if (result.err.find("[output truncated]") != std::string::npos) {
      // Redaction needs complete lines, including the token at the byte limit.
      auto newline = result.out.rfind('\n');
      result.out.resize(newline == std::string::npos ? 0 : newline + 1);
      truncated = true;
    }
    if (!valid_utf8(result.out))
      return {{"code", 1},
              {"stdout", ""},
              {"stderr",
               "Patch contains invalid UTF-8. Request a specific text file."}};
    if (truncated)
      result.err += "\n[patch output truncated; request a specific path]";
    return {{"code", result.code},
            {"stdout", redact(result.out)},
            {"stderr", redact(result.err)}};
  }
  argv.insert(argv.end(), it->second.begin(), it->second.end());
  auto r = run(argv, "", 15, 65536);
  return {
      {"code", r.code}, {"stdout", redact(r.out)}, {"stderr", redact(r.err)}};
}
} // namespace mk
