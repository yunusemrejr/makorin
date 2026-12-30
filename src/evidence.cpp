#include "evidence.hpp"
#include <algorithm>
#include <iomanip>
#include <sstream>
namespace mk {
using namespace std;

Json tool_outcome(const string &tool, const Json &args, const Json &result) {
  Json o = {{"status", "ok"}};
  if (tool == "parallel" && result.is_array()) {
    int failed = 0, required = 0;
    for (auto &child : result)
      if (child.contains("error")) {
        ++failed;
        if (child.value("required", true))
          ++required;
      }
    o["child_failures"] = failed;
    o["children"] = result.size();
    if (failed) {
      o["status"] = required ? "partial" : "optional_failure";
      o["reason"] = to_string(failed) + " worker assignment(s) failed";
    }
    return o;
  }
  if (!result.is_object())
    return o;
  if (result.contains("applied"))
    o["applied"] = result["applied"];
  bool bad = result.contains("error") ||
             result.value("isError", Json(false)) == true ||
             result.value("ok", Json(true)) == false;
  if ((tool == "shell" || tool == "git") && result.contains("code")) {
    auto code = result.at("code");
    o["code"] = code;
    auto expected = tool == "shell" && args.is_object()
                        ? args.value("expected_exit", Json(0))
                        : Json(0);
    if (code != expected)
      bad = true;
    else if (code != 0)
      o["expected_failure"] = true;
  }
  if (bad) {
    o["status"] = result.contains("applied") && !result.at("applied").empty()
                      ? "partial"
                      : "failed";
    o["reason"] =
        clipped(result.contains("error")  ? dump(result.at("error"))
                : result.contains("code") ? "exit " + dump(result.at("code"))
                                          : "operation unsuccessful",
                400);
  }
  return o;
}

Json Evidence::snapshot() const {
  return {{"revision", revision},
          {"unchecked", unchecked},
          {"failures", failures},
          {"checks", checks},
          {"effects", effects}};
}
void Evidence::save() { journal.event("evidence", snapshot()); }
void Evidence::reset(const Json &recovery) {
  lock_guard guard(mutex);
  auto saved = recovery.value("evidence", Json::object());
  if (!saved.is_object())
    saved = Json::object();
  revision = saved.value("revision", 0UL);
  failures = saved.value("failures", Json::object());
  effects = saved.value("effects", Json::array());
  checks = Json::array();
  // A different process may have written files since the last receipt.
  unchecked = recovery.value("paths", set<string>{});
  if (!unchecked.empty())
    ++revision;
  path_versions.clear();
  for (auto &path : unchecked)
    path_versions[path] = revision;
  if (recovery.value("uncertain", false)) {
    failures["recovery"] = {
        {"tool", "recovery"},
        {"signature", ""},
        {"reason", "Reconcile uncertain effects, then resolve receipt recovery "
                   "with the observed result."},
        {"revision", revision}};
  }
}
void Evidence::changed(const Json &paths) {
  if (paths.empty())
    return;
  lock_guard guard(mutex);
  ++revision;
  for (const auto &p : paths) {
    auto path = p.get<string>();
    unchecked.insert(path);
    path_versions[path] = revision;
  }
  save();
}
void Evidence::invalidate(const set<string> &paths) {
  lock_guard guard(mutex);
  ++revision;
  unchecked.insert(paths.begin(), paths.end());
  for (auto &path : paths)
    path_versions[path] = revision;
  save();
}
unsigned long Evidence::version(const set<string> &scope) const {
  lock_guard guard(mutex);
  if (scope.empty())
    return revision;
  unsigned long latest = 0;
  for (auto &path : scope)
    if (auto it = path_versions.find(path); it != path_versions.end())
      latest = max(latest, it->second);
  return latest;
}
Json Evidence::state() const {
  lock_guard guard(mutex);
  return snapshot();
}
bool Evidence::missing() const {
  lock_guard guard(mutex);
  return !unchecked.empty() || !failures.empty();
}
string Evidence::reason() const {
  lock_guard guard(mutex);
  string result;
  if (!unchecked.empty())
    result = "missing checks for " + dump(unchecked);
  for (auto &[id, f] : failures.items()) {
    if (!result.empty())
      result += ". ";
    result += f.at("tool").get<string>() + " " + id + " – " +
              f.at("reason").get<string>();
  }
  return clipped(result, 1400);
}
bool Evidence::claim(const string &key) {
  lock_guard guard(mutex);
  if (find(effects.begin(), effects.end(), key) != effects.end())
    return false;
  effects.push_back(key);
  save();
  return true;
}
void Evidence::resolve(const string &id, const string &explanation) {
  lock_guard guard(mutex);
  if (!failures.contains(id) || trim(explanation).empty())
    throw invalid_argument("Use an open failure ID and explain the resolution");
  journal.event(
      "resolution",
      {{"id", id}, {"explanation", explanation}, {"revision", revision}});
  failures.erase(id);
  save();
}

namespace {
// Older clients supply just the command. Accept simple file assertions only
// when the actual target is one of the paths awaiting verification.
set<string> checked_paths(const Json &args, const set<string> &pending) {
  if (!args.contains("command") || !args.at("command").is_string())
    return {};
  auto cmd = trim(args.at("command"));
  if (cmd.find_first_of(";&|\n`$<>") != string::npos)
    return {};
  istringstream input(cmd);
  vector<string> words;
  for (string part; input >> quoted(part);)
    words.push_back(part);
  if (words.empty())
    return {};
  string program = fs::path(words.front()).filename();
  auto target = words.back();
  if (target.starts_with("./"))
    target.erase(0, 2);
  if (program == "test" || program == "grep" || program == "cmp" ||
      program == "diff") {
    if (!pending.contains(target) || words.size() < 3)
      return {};
    if (program == "test") {
      static const set<string> predicates = {"-s", "-e", "-f",
                                             "-d", "-x", "-r"};
      if (words.size() != 3 || !predicates.contains(words[1]))
        return {};
    } else if (program == "grep") {
      size_t pattern = 1;
      while (pattern < words.size() && words[pattern].starts_with("-")) {
        auto &flag = words[pattern++];
        if (flag.size() < 2 ||
            flag.find_first_not_of("qixnEFw", 1) != string::npos)
          return {};
      }
      if (pattern + 2 != words.size() || words[pattern].empty() ||
          target.starts_with("-"))
        return {};
    } else if (words.size() != 3 ||
               fs::path(words[1]).lexically_normal() ==
                   fs::path(target).lexically_normal() ||
               words[1].starts_with("-") || target.starts_with("-"))
      return {};
    return {target};
  }
  if (!args.contains("checks"))
    return {};
  // Match the runner's operation, never an incidental argument to a program.
  auto script = [](const string &s) {
    auto stem = fs::path(s).filename().string();
    return stem.starts_with("test_") || stem.ends_with("_test") ||
           stem.ends_with("_tests") || stem.starts_with("check.") ||
           stem.starts_with("test.") || stem.starts_with("verify.");
  };
  auto arg = [&](size_t i) -> string {
    return i < words.size() ? words[i] : "";
  };
  auto op = arg(1);
  bool runner = program == "ctest" || program == "pytest" || script(program);
  if (program == "python3" || program == "python")
    runner = script(op) ||
             (op == "-m" && (arg(2) == "pytest" || arg(2) == "unittest"));
  else if (program == "bash" || program == "sh" || program == "node")
    runner = script(op) || (program == "node" && op == "--test");
  else if (program == "npm" || program == "pnpm" || program == "yarn" ||
           program == "bun") {
    auto task = op == "run" ? arg(2) : op;
    runner = task == "test" || task == "lint" || task == "check" ||
             task.starts_with("test:");
  } else if (program == "cargo" || program == "go" || program == "make" ||
             program == "ninja" || program == "gradle" || program == "mvn" ||
             program == "dotnet")
    runner = op == "test" || op == "check" || op == "verify" ||
             (program == "go" && op == "vet") ||
             (program == "cargo" && op == "clippy");
  else if (program == "gcc" || program == "g++" || program == "clang" ||
           program == "clang++")
    runner = op == "-fsyntax-only";
  else if (program == "tsc")
    runner = op == "--noEmit";
  else if (program == "ruff")
    runner = op == "check";
  else if (program == "clang-format")
    runner = op == "--dry-run" &&
             find(words.begin(), words.end(), "--Werror") != words.end();
  if (!runner)
    return {};
  if (any_of(words.begin() + 1, words.end(), [](const string &w) {
        return w == "--help" || w == "--version" || w == "--list" ||
               w == "-N" || w == "--collect-only";
      }))
    return {};
  set<string> paths;
  for (auto &p : args.at("checks"))
    if (p.is_string() && pending.contains(p.get<string>()))
      paths.insert(p.get<string>());
  return paths;
}
} // namespace
void Evidence::record(const string &id, const string &role, const string &tool,
                      const Json &args, const Json &outcome,
                      unsigned long started) {
  lock_guard guard(mutex);
  bool failed =
      outcome.at("status") == "failed" || outcome.at("status") == "partial";
  bool main = role == "main";
  bool relevant = tool == "shell" || tool == "git" || tool == "parallel" ||
                  tool == "edit" || tool == "mcp_call" || tool == "send_peer";
  // A denied worker proposal is not itself a failed parent assignment.
  if (!main && !outcome.contains("applied"))
    return;
  if (!relevant || outcome.at("status") == "superseded")
    return;
  auto identity = args;
  if (identity.is_object())
    identity.erase("rationale");
  auto signature = redact(tool + ":" + dump(identity));
  bool modified = false;
  if (failed) {
    failures[id] = {{"tool", tool},
                    {"reason", outcome.value("reason", "failed")},
                    {"signature", signature},
                    {"revision", revision}};
    modified = true;
  } else {
    for (auto it = failures.begin(); it != failures.end();) {
      if (it.value()["signature"] == signature) {
        journal.event("resolution", {{"id", it.key()}, {"rerun", id}});
        it = failures.erase(it);
        modified = true;
      } else
        ++it;
    }
  }
  if (main && tool == "shell" && !outcome.contains("applied") &&
      args.is_object()) {
    auto paths = checked_paths(args, unchecked);
    if (!paths.empty() || failed || args.contains("checks")) {
      bool pass = !failed && started == revision && !paths.empty() &&
                  !outcome.value("expected_failure", false);
      Json check = {{"id", id},
                    {"revision", started},
                    {"scope", paths},
                    {"passed", pass},
                    {"code", outcome.value("code", Json(nullptr))}};
      journal.event("check", check);
      if (pass)
        for (auto &p : paths)
          unchecked.erase(p);
      checks.push_back(check);
      if (checks.size() > 12)
        checks.erase(checks.begin());
      modified = true;
    }
  }
  if (modified)
    save();
}
} // namespace mk
