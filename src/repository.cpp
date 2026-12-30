#include "repository.hpp"
#include "protected.hpp"
#include <map>
#include <regex>
#include <sstream>
namespace mk {
namespace {
using namespace std;
using Args = vector<string>;
Args local_git(const fs::path &root) {
  return {
      "/usr/bin/git",         "--no-pager", "--no-optional-locks",      "-c",
      "core.fsmonitor=false", "-c",         "core.hooksPath=/dev/null", "-C",
      root.string()};
}
Result remote_tip(const string &url, const string &ref) {
  // Never run a repository's transport, rewrite, credential helper or SSH
  // command. Resolve only the existing GitHub origin from a neutral cwd.
  Args args{"/",
            "/usr/bin/env",
            "-i",
            "PATH=/usr/bin:/bin",
            "HOME=" + env("HOME"),
            "GIT_CONFIG_NOSYSTEM=1",
            "GIT_CONFIG_GLOBAL=/dev/null",
            "GIT_TERMINAL_PROMPT=0",
            "GIT_SSH_COMMAND=/usr/bin/ssh -o BatchMode=yes -o "
            "StrictHostKeyChecking=yes -o ConnectTimeout=8",
            "SSH_AUTH_SOCK=" + env("SSH_AUTH_SOCK"),
            "/usr/bin/git",
            "-c",
            "http.followRedirects=false",
            "ls-remote",
            "--exit-code",
            "--refs",
            "--",
            url,
            ref};
  return run(args, "", 15, 8192);
}
} // namespace
Json verify_repository(const fs::path &root, const RefLookup &lookup) {
  auto git = [&](Args flags) {
    auto command = local_git(root);
    command.insert(command.end(), flags.begin(), flags.end());
    return run(command, "", 15, 65536);
  };
  auto snapshot = [&] {
    return git({"status", "--porcelain=v2", "--branch", "-z",
                "--untracked-files=normal", "--ignore-submodules=none"});
  };
  Json result = {{"code", 1},
                 {"verified", false},
                 {"remote_head", nullptr},
                 {"head_matches", nullptr},
                 {"checked_ms", now()}};
  auto fail = [&](string reason) {
    result["stderr"] = reason;
    return result;
  };
  auto tree = snapshot();
  if (tree.code || tree.err.find("[output truncated]") != string::npos)
    return fail("Cannot read complete local Git status");
  string head, branch;
  bool clean = true;
  istringstream lines(tree.out);
  for (string line; getline(lines, line, '\0');) {
    if (line.starts_with("# branch.oid "))
      head = line.substr(13);
    else if (line.starts_with("# branch.head "))
      branch = line.substr(14);
    else if (!line.starts_with("# ")) {
      clean = false;
      break;
    }
  }
  result["worktree_clean"] = clean;
  if (head.empty() || head == "(initial)" || branch.empty() ||
      branch == "(detached)" || !valid_utf8(branch) || redact(branch) != branch)
    return fail("Need a named branch with a commit");
  result["local_head"] = head;
  result["branch"] = branch;
  auto origin = [&] {
    return git({"config", "--get-all", "remote.origin.url"});
  };
  auto address = origin();
  auto url = address.out;
  if (url.ends_with('\n'))
    url.pop_back();
  static const regex github(
      R"(^(git@github\.com:|https://github\.com/|ssh://git@github\.com/)([A-Za-z0-9-]{1,100}/[A-Za-z0-9_-][A-Za-z0-9._-]{0,103})$)");
  smatch match;
  if (address.code || !regex_match(url, match, github) || redact(url) != url)
    return fail("Verification needs a single GitHub origin without embedded "
                "credentials");
  string project = match[2];
  if (project.ends_with(".git"))
    project.resize(project.size() - 4);
  result["repository"] = project;
  string ref = "refs/heads/" + branch;
  auto remote = lookup(url, ref);
  if (remote.code)
    return fail(remote.code == 2 ? "Branch missing on GitHub"
                                 : "GitHub lookup failed. Check origin, "
                                   "connectivity and Git authentication.");
  auto oid = remote.out.substr(0, head.size());
  if (oid.size() != head.size() ||
      oid.find_first_not_of("0123456789abcdef") != string::npos ||
      remote.out != oid + "\t" + ref + "\n")
    return fail("Unexpected GitHub ref response");
  auto after = snapshot(), address_after = origin();
  if (after.code || after.out != tree.out || address_after.code ||
      address_after.out != address.out)
    return fail("Checkout or origin changed during verification. Run git "
                "verify again.");
  result["remote_head"] = oid;
  result["head_matches"] = oid == head;
  result["verified"] = clean && oid == head;
  result["checked_ms"] = now();
  result["code"] = 0;
  return result;
}
Json repository(const fs::path &root, const std::string &view,
                const std::string &path) {
  using Args = std::vector<std::string>;
  const bool patch = view == "patch" || view == "staged-patch";
  const bool stat = view == "diff" || view == "staged";
  if (!path.empty()) {
    fs::path p(path);
    if ((!patch && !stat) || p.is_absolute() || p.lexically_normal() != p ||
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
  if (view == "verify")
    return verify_repository(root, remote_tip);
  auto it = views.find(view);
  if (!patch && it == views.end())
    throw std::invalid_argument("Unknown repository view");
  Args argv = local_git(root);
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
          redact(file) != file || (!path.empty() && file != path && !file.starts_with(path+"/")))
        continue;
      if (count++ == 32) {
        truncated = true;
        break;
      }
      command.push_back(":(literal)" + file);
    }
    if (!count)
      return {{"code", 0},
              {"stdout", ""},
              {"stderr", ""},
              {"summary", "No visible patch for this selection"}};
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
  if (stat && !path.empty())
    argv.insert(argv.end(), {"--", ":(literal)" + path});
  auto r = run(argv, "", 15, 65536);
  Json result = {
      {"code", r.code}, {"stdout", redact(r.out)}, {"stderr", redact(r.err)}};
  if (stat && !r.code && r.out.empty())
    result["summary"] =
        view == "diff" ? "No unstaged tracked changes" : "No staged changes";
  return result;
}
} // namespace mk
