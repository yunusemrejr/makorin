#include "repository.hpp"
#include "actions.hpp"
#include "protected.hpp"
#include "state.hpp"
#include <map>
#include <regex>
#include <set>
#include <sstream>
#include <unistd.h>
namespace mk {
namespace {
using namespace std;
using Args = vector<string>;
Args local_git(const fs::path &root) {
  return {
      "/usr/bin/git",         "--no-pager", "--no-optional-locks",      "-c",
      "core.fsmonitor=false", "-c",         "core.hooksPath=/dev/null", "-c",
      "core.quotePath=false", "-C",         root.string()};
}
string checked_git(const fs::path &root, Args flags) {
  auto command = local_git(root);
  command.insert(command.end(), flags.begin(), flags.end());
  auto result = run(command, "", 30, 2 * 1024 * 1024);
  if (result.code || result.err.find("[output truncated]") != string::npos)
    throw runtime_error("Git " + flags.front() +
                        " failed: " + redact(result.err));
  return result.out;
}
bool matches_blob_mode(const string &entry, const Json &file) {
  if (!file.contains("recovered_mode"))
    return entry.starts_with("100644 blob ") ||
           entry.starts_with("100755 blob ");
  return entry.starts_with((file.at("recovered_mode").get<unsigned>() & 0100)
                               ? "100755 blob "
                               : "100644 blob ");
}
Args transport() {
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
            "http.followRedirects=false"};
  return args;
}
Result remote_tip(const string &url, const string &ref) {
  auto args = transport();
  args.insert(args.end(),
              {"ls-remote", "--exit-code", "--refs", "--", url, ref});
  return run(args, "", 15, 8192);
}
} // namespace
Result push_tip(const fs::path &root, const string &url, const string &ref,
                const string &oid) {
  // Use only the local object store. The checkout's remote configuration,
  // URL rewrites and push defaults cannot change the approved destination.
  string path = "/tmp/makorin-push-XXXXXX";
  if (!mkdtemp(path.data()))
    throw runtime_error("Cannot create isolated Git transport");
  struct Cleanup {
    fs::path path;
    ~Cleanup() {
      error_code ec;
      fs::remove_all(path, ec);
    }
  } cleanup{path};
  auto args = transport();
  args.insert(args.end(), {"init", "-q", "--bare", "--template=", path});
  auto init = run(args, "", 10, 8192);
  if (init.code)
    return init;
  args = transport();
  auto git = find(args.begin(), args.end(), "/usr/bin/git");
  args.insert(git, "GIT_OBJECT_DIRECTORY=" + (root / ".git/objects").string());
  args.insert(args.end(),
              {"--git-dir=" + path, "push", "--porcelain", "--no-follow-tags",
               "--recurse-submodules=no", "--", url, oid + ":" + ref});
  return run(args, "", 90, 8192);
}
bool is_git_workspace(const fs::path &root) {
  if (root.empty())
    return false;
  std::error_code ec;
  fs::path cur = root.is_absolute() ? root : fs::absolute(root, ec);
  if (ec)
    cur = root;
  cur = cur.lexically_normal();
  while (!cur.empty()) {
    std::error_code dot_ec;
    const auto st = fs::symlink_status(cur / ".git", dot_ec);
    if (!dot_ec) {
      if (fs::is_directory(st) || fs::is_regular_file(st))
        return true;
      if (fs::is_symlink(st)) {
        std::error_code target_ec;
        const auto target = fs::status(cur / ".git", target_ec);
        if (!target_ec &&
            (fs::is_directory(target) || fs::is_regular_file(target)))
          return true;
      }
    }
    const auto parent = cur.parent_path();
    if (parent == cur)
      break;
    cur = parent;
  }
  return false;
}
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
// Walk a single session backwards for each selected file. The endpoints
// must be the current worktree and HEAD, with no gap between saved edits.
Json recover_repository_edits(const fs::path &root, const fs::path &state,
                              const set<string> &paths) {
  if (paths.empty() || paths.size() > 32)
    throw invalid_argument("Select 1 to 32 tracked files to recover");
  auto git = [&](Args flags) { return checked_git(root, std::move(flags)); };
  if (!git({"diff", "--cached", "--name-only", "-z", "--"}).empty())
    throw runtime_error("Staged changes present. Preserve the index and use "
                        "the project's Git workflow");
  auto history = recent_edits(state, paths);
  Json recovered = Json::object();
  size_t remaining = 256;
  for (const auto &path : paths) {
    auto stamp = workspace_stamp(root, path);
    if (!stamp.is_array() || protected_path(path) || safe(path) != path ||
        redact(path) != path || path.find_first_of("\r\n") != string::npos)
      throw invalid_argument("Need an ordinary, unprotected tracked file");
    const auto current = read_workspace_text(root, path);
    auto entry = git({"ls-tree", "-z", "HEAD", "--", ":(literal)" + path});
    auto mode = stamp.at(3).get<unsigned>() & 0777;
    if (!entry.starts_with((mode & 0100) ? "100755 blob " : "100644 blob "))
      throw runtime_error("Missing tracked file or changed mode: " + path);
    auto original = git({"cat-file", "blob", "HEAD:" + path});
    if (original == current || redact(current) != current)
      throw runtime_error("No eligible working tree change in " + path);
    for (const auto &session : history) {
      if (!session.contains(path))
        continue;
      const auto &chain = session.at(path);
      string expected = current;
      for (auto it = chain.rbegin(); it != chain.rend(); ++it) {
        if (remaining == 0)
          throw runtime_error(
              "Too many snapshots. Resume the original request");
        --remaining;
        auto saved = load_edit(root, state / "snapshots", *it);
        const auto &files = saved.at("files");
        auto file = find_if(files.begin(), files.end(), [&](const auto &f) {
          return f.at("path") == path;
        });
        if (file == files.end() || file->at("after") != expected ||
            file->at("mode") != mode || file->at("existed") != true)
          break;
        expected = file->at("content");
        if (expected == original) {
          recovered[path] = {{"first", *it}, {"latest", chain.back()}};
          break;
        }
      }
      if (recovered.contains(path))
        break;
    }
    if (!recovered.contains(path))
      throw runtime_error("No complete Makorin edit history from HEAD to " +
                          path +
                          ". Preserve existing work. Do not retry or "
                          "rewrite the file to claim it");
  }
  return recovered;
}

// Rebuild the proposal from durable records, including every later edit.
// A partial replacement after an outside write must not import that write.
Json publication_files(const fs::path &root, const fs::path &snapshots,
                       const Json &request) {
  Json files = Json::object();
  auto entry = [&](const string &snapshot, const string &path) {
    auto saved = load_edit(root, snapshots, snapshot);
    for (auto &file : saved.at("files"))
      if (file.at("path") == path)
        return file;
    throw runtime_error("Missing snapshot entry for " + path);
  };
  if (request.contains("recovered"))
    for (const auto &[path, refs] : request.at("recovered").items()) {
      auto first = entry(refs.at("first"), path);
      auto latest = entry(refs.at("latest"), path);
      files[path] = {{"before", first.at("content")},
                     {"after", latest.at("after")},
                     {"recovered_mode", first.at("mode")}};
    }
  for (const auto &edit : request.at("edits")) {
    if (edit.at("applied").empty())
      continue;
    auto saved = load_edit(root, snapshots, edit.at("snapshot"));
    for (const auto &name : edit.at("applied")) {
      const auto &path = name.get_ref<const string &>();
      const auto &batch = saved.at("files");
      auto file = find_if(batch.begin(), batch.end(), [&](const auto &item) {
        return item.at("path") == path;
      });
      if (file == batch.end())
        throw runtime_error("Missing snapshot entry for " + path);
      Json before =
          file->at("existed") == true ? file->at("content") : Json(nullptr);
      auto &proposal = files[path];
      if (proposal.is_null())
        proposal["before"] = before;
      else if (proposal.at("after") != before ||
               (proposal.contains("recovered_mode") && !before.is_null() &&
                proposal.at("recovered_mode") != file->at("mode")))
        throw runtime_error("Outside changes between saved edits in " + path +
                            ". Inspect the patch before publication");
      proposal["after"] = file->at("after");
    }
  }
  return files;
}

Json publish_repository(const fs::path &root, const Json &files,
                        const string &subject, const PublishGate &approve,
                        const PublishGate &committed, const Json &prior,
                        const RefLookup &lookup, const PushRef &push) {
  if (!files.is_object() || files.empty() || files.size() > 100 ||
      trim(subject).empty() || subject.size() > 200 ||
      safe(subject) != subject ||
      subject.find_first_of("\r\n") != string::npos ||
      redact(subject) != subject)
    throw invalid_argument(
        "Need saved changes and a single-line commit subject");
  if (!fs::is_directory(root / ".git") || fs::is_symlink(root / ".git") ||
      fs::is_symlink(root / ".git/objects"))
    throw runtime_error("Publish from a regular checkout root");
  for (auto key : {"GIT_DIR", "GIT_WORK_TREE", "GIT_INDEX_FILE",
                   "GIT_OBJECT_DIRECTORY", "GIT_COMMON_DIR", "GIT_NAMESPACE",
                   "GIT_CONFIG_PARAMETERS", "GIT_CONFIG_COUNT"})
    if (!env(key).empty())
      throw runtime_error(
          "Publishing requires a regular Git environment. Check " +
          string(key));
  auto git = [&](Args flags) { return checked_git(root, std::move(flags)); };
  for (auto name : {"MERGE_HEAD", "CHERRY_PICK_HEAD", "REVERT_HEAD",
                    "rebase-apply", "rebase-merge", "sequencer", "index.lock"})
    if (fs::exists(root / ".git" / name))
      throw runtime_error("Git operation in progress: " + string(name));
  // Refuse projects with commit/push hooks instead of running or skipping them.
  for (auto name : {"pre-commit", "prepare-commit-msg", "commit-msg",
                    "post-commit", "pre-push"})
    if (access((root / ".git/hooks" / name).c_str(), X_OK) == 0)
      throw runtime_error(
          "Use the project's Git workflow for configured hooks");
  auto custom =
      run({"/usr/bin/git", "-C", root.string(), "config", "--get-regexp",
           "^(core\\.hookspath|remote\\.origin\\.pushurl|commit\\.gpgsign)$"},
          "", 10, 1024);
  if (custom.code != 1)
    throw runtime_error("Use the project's Git workflow for custom hooks, "
                        "signing or push URLs");
  string url;
  auto verify = [&] {
    return verify_repository(root,
                             [&](const string &address, const string &ref) {
                               if (url.empty())
                                 url = address;
                               if (address != url)
                                 return Result{1, "", "Origin changed"};
                               return (lookup ? lookup : remote_tip)(url, ref);
                             });
  };
  auto before = verify();
  if (before.at("code") != 0)
    throw runtime_error(before.at("stderr"));
  const string branch = before.at("branch"), ref = "refs/heads/" + branch,
               head = before.at("local_head"),
               project = before.at("repository");
  if (url.starts_with("https://"))
    throw runtime_error(
        "GitHub publication requires an SSH origin. No local commit made");
  bool resume = prior.is_object() && prior.value("commit", "") == head &&
                prior.value("repository", "") == project &&
                prior.value("branch", "") == branch;
  bool reconciled = resume && before.at("head_matches") == true;
  if (!reconciled &&
      before.at("remote_head") != (resume ? prior.at("parent") : Json(head)))
    throw runtime_error("Local and GitHub history differ. Integrate or inspect "
                        "existing commits first");
  Args paths, created;
  auto validate = [&] {
    if (trim(git({"symbolic-ref", "HEAD"})) != ref ||
        trim(git({"rev-parse", "HEAD"})) != head ||
        trim(git({"config", "--get-all", "remote.origin.url"})) != url ||
        !git({"diff", "--cached", "--name-only", "-z", "--"}).empty())
      throw runtime_error(
          "Checkout, staging area or origin changed. Inspect git status");
    for (auto &[path, file] : files.items()) {
      if (git({"check-attr", "-z", "filter", "--", path}) !=
          path + "\0filter\0unspecified\0"s)
        throw runtime_error(
            "Use the project's Git workflow for filtered files");
      auto stamp = workspace_stamp(root, path);
      const auto &after = file.at("after");
      if (file.contains("recovered_mode") && !after.is_null() &&
          (!stamp.is_array() ||
           (stamp.at(3).get<unsigned>() & 0777) != file.at("recovered_mode")))
        throw runtime_error("Recovered file mode changed: " + path);
      if (stamp.is_null() || protected_path(path) || safe(path) != path ||
          path.find_first_of("\r\n") != string::npos || redact(path) != path ||
          (stamp == false) != after.is_null() ||
          (!after.is_null() &&
           (read_workspace_text(root, path) !=
                after.get_ref<const string &>() ||
            redact(after) != after.get_ref<const string &>())))
        throw runtime_error("Unverified or protected publish path: " + path);
      auto entry = git({"ls-tree", "-z", head, "--", ":(literal)" + path});
      auto &expected = resume ? after : file.at("before");
      if (entry.empty() != expected.is_null() ||
          (!entry.empty() && (!matches_blob_mode(entry, file) ||
                              git({"cat-file", "blob", head + ":" + path}) !=
                                  expected.get_ref<const string &>())))
        throw runtime_error("Existing local changes in " + path +
                            " are outside this request");
    }
  };
  validate();
  if (reconciled) {
    before["published"] = true;
    before["reconciled"] = true;
    return before;
  }
  for (auto &[path, file] : files.items()) {
    paths.push_back(":(literal)" + path);
    if (file.at("before").is_null() && !file.at("after").is_null())
      created.push_back(paths.back());
  }
  Json plan = {{"repository", project},
               {"branch", branch},
               {"subject", subject},
               {"parent", before.at("remote_head")},
               {"paths", Json::array()}};
  for (auto &[path, file] : files.items()) {
    plan["paths"].push_back(path);
    if (file.contains("recovered_mode"))
      plan["recovered"].push_back(path);
  }
  if (resume)
    plan["commit"] = head;
  approve(plan);
  validate();
  string oid = head;
  if (!resume) {
    git({"var", "GIT_AUTHOR_IDENT"});
    git({"var", "GIT_COMMITTER_IDENT"});
    if (!created.empty()) {
      auto add_args = created;
      add_args.insert(add_args.begin(), {"add", "--intent-to-add", "--"});
      git(add_args);
    }
    try {
      paths.insert(paths.begin(), {"commit", "--only", "-m", subject, "--"});
      git(paths);
    } catch (...) {
      if (!created.empty()) {
        try {
          auto reset_args = created;
          reset_args.insert(reset_args.begin(), {"reset", "-q", "--"});
          git(reset_args);
        } catch (...) {
        }
      }
      throw;
    }
    oid = trim(git({"rev-parse", "HEAD"}));
    if (git({"rev-list", "--parents", "-1", oid}) != oid + " " + head + "\n")
      throw runtime_error(
          "Unexpected commit ancestry. Inspect local HEAD before publishing");
    plan["commit"] = oid;
    committed(plan);
  }
  auto diff = git({"diff-tree", "--no-commit-id", "--name-only", "--no-renames",
                   "-r", "-z", plan.at("parent"), oid});
  istringstream names(diff);
  for (string name; getline(names, name, '\0');)
    if (!files.contains(name))
      throw runtime_error("Commit contains another path. Push stopped");
  for (auto &[path, file] : files.items()) {
    auto entry = git({"ls-tree", "-z", oid, "--", ":(literal)" + path});
    if (entry.empty() != file.at("after").is_null() ||
        (!entry.empty() && (!matches_blob_mode(entry, file) ||
                            git({"cat-file", "blob", oid + ":" + path}) !=
                                file.at("after").get_ref<const string &>())))
      throw runtime_error("Commit differs from verified content. Push stopped");
  }
  if (trim(git({"symbolic-ref", "HEAD"})) != ref ||
      trim(git({"rev-parse", "HEAD"})) != oid ||
      trim(git({"config", "--get-all", "remote.origin.url"})) != url)
    throw runtime_error("Branch, commit or origin changed. Push stopped");
  auto sent = (push ? push : push_tip)(root, url, ref, oid);
  auto after = verify();
  after["commit"] = oid;
  after["published"] =
      after.at("code") == 0 && after.at("head_matches") == true &&
      after.at("branch") == branch && after.at("repository") == project &&
      after.at("local_head") == oid;
  if (after["published"] != true) {
    after["code"] = 1;
    after["stderr"] =
        "Local commit " + oid + ". Delivery unverified. " +
        (sent.code
             ? redact(sent.err)
             : after.value("stderr", "Check live branch and working tree"));
  }
  return after;
}

Json repository(const fs::path &root, const std::string &view,
                const std::string &raw_path) {
  using Args = std::vector<std::string>;
  const bool patch = view == "patch" || view == "staged-patch";
  const bool stat = view == "diff" || view == "staged";
  std::string path = raw_path;
  if (!path.empty()) {
    if (path.find('\0') != std::string::npos || !valid_utf8(path) ||
        redact(path) != path)
      throw std::invalid_argument("Invalid or protected repository path");
    while (path.size() > 1 && path.back() == '/')
      path.pop_back();
    fs::path p(path);
    if ((!patch && !stat) || path == "/" || p.is_absolute() ||
        p.lexically_normal() != p || protected_path(p))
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
    constexpr size_t patch_limit = 65536;
    auto result = run(command, "", 15, patch_limit);
    if (result.err.find("[output truncated]") != std::string::npos) {
      if (result.out.size() >= patch_limit) {
        // Redaction needs complete lines, including the token at the byte limit.
        auto newline = result.out.rfind('\n');
        result.out.resize(newline == std::string::npos ? 0 : newline + 1);
      }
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
