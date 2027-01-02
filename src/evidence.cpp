#include "evidence.hpp"
#include "actions.hpp"
#include <algorithm>
namespace mk {
using namespace std;

namespace {
vector<string> literal_words(const string &cmd) {
  // Parse only literal words. Accept quoted paths and escaped spaces, and
  // decline to infer scope from shell expansion or compound commands.
  vector<string> words;
  string word;
  char quote = 0;
  bool have = false;
  for (size_t i = 0; i < cmd.size(); ++i) {
    char c = cmd[i];
    if (c == '\n' || c == '\r')
      return {};
    if (quote && c == quote) {
      quote = 0;
      continue;
    }
    if (!quote && (c == '\'' || c == '"')) {
      quote = c;
      have = true;
      continue;
    }
    if (!quote && (c == ' ' || c == '\t')) {
      if (have)
        words.push_back(word);
      have = false;
      word.clear();
      continue;
    }
    if (c == '\\' && quote != '\'') {
      if (++i == cmd.size())
        return {};
      if (quote == '"' &&
          string_view("$`\\\"").find(cmd[i]) == string_view::npos)
        word += '\\';
      c = cmd[i];
    } else if ((quote != '\'' && (c == '$' || c == '`')) ||
               (!quote &&
                string_view(";&|<>*?[]()#~").find(c) != string_view::npos))
      return {};
    word += c;
    have = true;
  }
  if (quote)
    return {};
  if (have)
    words.push_back(word);
  return words;
}

// Parse either a single literal command, a fail-fast `&&` build+test chain,
// or the existing `set -e` multi-line Make test pair.
struct ParsedCommand {
  vector<string> words;
  bool compiled_test_target = false;
  bool and_chain = false;
  vector<vector<string>> check_segments;
};

bool is_test_script_name(const string &s) {
  auto stem = fs::path(s).filename().string();
  return stem.starts_with("test_") || stem.ends_with("_test") ||
         stem.ends_with("_tests") || stem.starts_with("check.") ||
         stem.starts_with("check_") || stem.starts_with("test.") ||
         stem.starts_with("verify.") || stem.starts_with("verify_") ||
         stem.find(".test.") != string::npos ||
         stem.find("_test.") != string::npos ||
         stem.find(".spec.") != string::npos;
}

bool is_compiled_test_name(const string &s) {
  auto stem = fs::path(s).filename().string();
  if (stem.empty())
    return false;
  return stem.starts_with("test") || stem.ends_with("test") ||
         stem.ends_with("tests") || stem.starts_with("check") ||
         stem.starts_with("verify");
}

bool preview_only(const vector<string> &words);

bool split_and_chain(const string &cmd, vector<vector<string>> &segments) {
  segments.clear();
  if (cmd.find('\n') != string::npos || cmd.find('\r') != string::npos)
    return false;
  size_t start = 0;
  char quote = 0;
  for (size_t i = 0; i < cmd.size(); ++i) {
    char c = cmd[i];
    if (quote && c == quote) {
      quote = 0;
      continue;
    }
    if (!quote && (c == '\'' || c == '"')) {
      quote = c;
      continue;
    }
    if (c == '\\' && quote != '\'') {
      if (++i == cmd.size())
        return false;
      continue;
    }
    if (!quote && c == '&') {
      if (i + 1 >= cmd.size() || cmd[i + 1] != '&')
        return false;
      auto part = literal_words(cmd.substr(start, i - start));
      if (part.empty())
        return false;
      segments.push_back(std::move(part));
      start = i + 2;
      ++i;
    }
  }
  if (quote || segments.empty())
    return false;
  auto last = literal_words(cmd.substr(start));
  if (last.empty())
    return false;
  segments.push_back(std::move(last));
  return true;
}

bool safe_rel_or_tmp_path(const string &p, bool allow_tmp, bool allow_work) {
  if (p.empty() || p.starts_with("-"))
    return false;
  if (allow_work && p == "/work")
    return true;
  if (allow_tmp && (p == "/tmp" || p.starts_with("/tmp/"))) {
    auto norm = fs::path(p).lexically_normal().generic_string();
    return norm == "/tmp" || norm.starts_with("/tmp/");
  }
  if (p.starts_with("/"))
    return false;
  auto norm = fs::path(p).lexically_normal().generic_string();
  return !norm.starts_with("..");
}

bool allowed_build_prefix(const vector<string> &words,
                          set<string> &produced_bins) {
  if (words.empty() || preview_only(words))
    return false;
  for (const auto &w : words) {
    // Disallow shell env assignments like PATH=... or LD_PRELOAD=...
    if (!w.starts_with("-") && w.find('=') != string::npos) {
      auto eq = w.find('=');
      auto lhs = w.substr(0, eq);
      bool ident = !lhs.empty() &&
                   all_of(lhs.begin(), lhs.end(), [](unsigned char c) {
                     return isalnum(c) || c == '_';
                   });
      if (ident)
        return false;
    }
  }
  const string prog = fs::path(words.front()).filename().string();
  if (prog == "cd")
    return words.size() == 2 && safe_rel_or_tmp_path(words[1], false, true);
  if (prog == "mkdir") {
    bool any_dir = false;
    for (size_t i = 1; i < words.size(); ++i) {
      if (words[i] == "-p")
        continue;
      if (!safe_rel_or_tmp_path(words[i], true, false))
        return false;
      any_dir = true;
    }
    return any_dir;
  }
  if (prog == "cmake") {
    for (size_t i = 1; i < words.size(); ++i)
      if (words[i] == "-P" || words[i] == "-E")
        return false;
    return words.size() >= 2;
  }
  if (prog == "make" || prog == "ninja")
    return true;
  if (prog == "gcc" || prog == "g++" || prog == "clang" || prog == "clang++" ||
      prog == "cc" || prog == "c++" || prog == "rustc") {
    bool has_out = false;
    for (size_t i = 1; i < words.size(); ++i) {
      if (words[i] == "-o" && i + 1 < words.size()) {
        const auto &out = words[++i];
        if (!safe_rel_or_tmp_path(out, true, false))
          return false;
        produced_bins.insert(out);
        has_out = true;
      } else if (words[i].starts_with("-o") && words[i].size() > 2) {
        auto out = words[i].substr(2);
        if (!safe_rel_or_tmp_path(out, true, false))
          return false;
        produced_bins.insert(std::move(out));
        has_out = true;
      }
    }
    if (!has_out)
      produced_bins.insert("a.out");
    return words.size() >= 2;
  }
  if (prog == "cargo")
    return words.size() >= 2 && (words[1] == "build" || words[1] == "check");
  if (prog == "go")
    return words.size() >= 2 && words[1] == "build";
  if (prog == "tsc")
    return true;
  if (prog == "npm" || prog == "pnpm" || prog == "yarn" || prog == "bun") {
    string op = words.size() > 1 ? words[1] : "";
    string task = op == "run" ? (words.size() > 2 ? words[2] : "") : op;
    return task == "build";
  }
  return false;
}

bool safe_tmp_heredoc_path(string_view raw) {
  if (raw.size() >= 2 && raw.front() == '\'' && raw.back() == '\'') {
    raw.remove_prefix(1);
    raw.remove_suffix(1);
  }
  if (!raw.starts_with("/tmp/") || raw.size() <= 5 || raw.back() == '/')
    return false;
  if (raw.find("..") != string_view::npos ||
      raw.find("//") != string_view::npos)
    return false;
  for (unsigned char c : raw)
    if (!isalnum(c) && c != '.' && c != '_' && c != '-' && c != '/')
      return false;
  return true;
}

bool parse_tmp_heredoc_header(const string &line, string &delim) {
  // Accept strictly single-quoted heredoc creation under /tmp/ so the shell
  // performs no command substitution or workspace writes:
  //   cat > /tmp/<safe> <<'DELIM'
  //   cat >/tmp/<safe> <<'DELIM'
  //   cat <<'DELIM' > /tmp/<safe>
  //   cat <<'DELIM' >/tmp/<safe>
  vector<string> toks;
  string cur;
  for (char c : line) {
    if (c == ' ' || c == '\t') {
      if (!cur.empty()) {
        toks.push_back(std::move(cur));
        cur.clear();
      }
    } else if (string_view(";&|$`()*?[]#~\\\"").find(c) != string_view::npos) {
      return false;
    } else {
      cur.push_back(c);
    }
  }
  if (!cur.empty())
    toks.push_back(std::move(cur));
  if (toks.size() < 3 || toks.size() > 4 || toks[0] != "cat")
    return false;
  string dest, hdoc;
  if (toks.size() == 4) {
    if (toks[1] == ">") {
      dest = toks[2];
      hdoc = toks[3];
    } else if (toks[2] == ">") {
      hdoc = toks[1];
      dest = toks[3];
    } else {
      return false;
    }
  } else {
    if (toks[1].starts_with(">") && toks[1].size() > 1) {
      dest = toks[1].substr(1);
      hdoc = toks[2];
    } else if (toks[2].starts_with(">") && toks[2].size() > 1) {
      hdoc = toks[1];
      dest = toks[2].substr(1);
    } else {
      return false;
    }
  }
  if (!safe_tmp_heredoc_path(dest))
    return false;
  if (hdoc.size() < 5 || !hdoc.starts_with("<<'") || hdoc.back() != '\'')
    return false;
  auto tag = hdoc.substr(3, hdoc.size() - 4);
  if (tag.empty() || tag.size() > 64)
    return false;
  for (unsigned char c : tag)
    if (!isalnum(c) && c != '_' && c != '-')
      return false;
  delim = std::move(tag);
  return true;
}

ParsedCommand parse_check_command(const string &cmd);
string check_level_single(const vector<string> &words, bool and_chain,
                          bool compiled_test_target);

ParsedCommand parse_tmp_heredoc_check(const string &cmd) {
  if (cmd.find('\r') != string::npos)
    return {};
  vector<string> lines;
  for (size_t pos = 0;;) {
    auto nl = cmd.find('\n', pos);
    if (nl == string::npos) {
      lines.push_back(cmd.substr(pos));
      break;
    }
    lines.push_back(cmd.substr(pos, nl - pos));
    pos = nl + 1;
  }
  size_t i = 0;
  auto skip_blank = [&] {
    while (i < lines.size() && trim(lines[i]).empty())
      ++i;
  };
  skip_blank();
  if (i < lines.size()) {
    auto w = literal_words(lines[i]);
    if (w == vector<string>{"set", "-e"} || w == vector<string>{"set", "-eu"} ||
        w == vector<string>{"set", "-euo", "pipefail"})
      ++i;
  }
  int heredocs = 0;
  while (heredocs < 4) {
    skip_blank();
    if (i >= lines.size())
      return {};
    string delim;
    if (!parse_tmp_heredoc_header(lines[i], delim))
      break;
    ++i;
    bool closed = false;
    while (i < lines.size()) {
      if (lines[i] == delim) {
        closed = true;
        ++i;
        break;
      }
      ++i;
    }
    if (!closed)
      return {};
    ++heredocs;
  }
  if (heredocs == 0)
    return {};
  skip_blank();
  if (i >= lines.size())
    return {};
  const string runner_line = lines[i++];
  skip_blank();
  if (i < lines.size())
    return {};
  auto parsed = parse_check_command(runner_line);
  if (!parsed.check_segments.empty()) {
    for (const auto &seg : parsed.check_segments)
      if (check_level_single(seg, false, false) != "functional")
        return {};
    return parsed;
  }
  if (parsed.words.empty() ||
      check_level_single(parsed.words, parsed.and_chain,
                         parsed.compiled_test_target) != "functional")
    return {};
  return parsed;
}

ParsedCommand parse_check_command(const string &cmd) {
  if (cmd.find('\n') == string::npos) {
    auto single = literal_words(cmd);
    if (!single.empty())
      return {std::move(single), false, false, {}};
    vector<vector<string>> segments;
    if (!split_and_chain(cmd, segments) || segments.size() < 2)
      return {};
    set<string> produced_bins;
    bool all_build_prefix = true;
    for (size_t i = 0; i + 1 < segments.size(); ++i)
      if (!allowed_build_prefix(segments[i], produced_bins)) {
        all_build_prefix = false;
        break;
      }
    if (all_build_prefix) {
      auto last = std::move(segments.back());
      if (preview_only(last))
        return {};
      auto bin = last.front();
      auto strip_dot = [](string s) {
        return s.starts_with("./") ? s.substr(2) : s;
      };
      bool compiled_match = any_of(
          produced_bins.begin(), produced_bins.end(), [&](const string &b) {
            return (b == bin || strip_dot(b) == strip_dot(bin)) &&
                   is_compiled_test_name(bin);
          });
      return {std::move(last), compiled_match, true, {}};
    }
    // Also recognize a strict `&&` chain of standalone checks (for example,
    // `node --check a.js && node --check b.js`). Every segment must be a
    // recognized non-preview check; checked_paths/check_level validate each.
    for (const auto &seg : segments)
      if (seg.empty() || preview_only(seg))
        return {};
    return {segments.back(), false, true, std::move(segments)};
  }
  if (auto hdoc = parse_tmp_heredoc_check(cmd);
      !hdoc.words.empty() || !hdoc.check_segments.empty())
    return hdoc;
  size_t start = 0, count = 0;
  bool first = true;
  while (start < cmd.size()) {
    auto end = cmd.find('\n', start);
    auto words = literal_words(cmd.substr(start, end - start));
    if (first) {
      if (words != vector<string>{"set", "-e"})
        return {};
      first = false;
    } else {
      if (words.size() == 3 && words[1] == "-s")
        words.erase(words.begin() + 1);
      if (words.size() != 2 || words[0] != "make" ||
          (words[1] != "test" && words[1] != "asan-test"))
        return {};
      ++count;
    }
    if (end == string::npos)
      break;
    start = end + 1;
  }
  return count >= 2 ? ParsedCommand{{"make", "test"}, false, false, {}}
                    : ParsedCommand{};
}

bool preview_only(const vector<string> &words) {
  if (words.empty())
    return true;
  string program = fs::path(words.front()).filename();
  if (program == "test")
    return false;
  if (program == "grep" || program == "cmp" || program == "diff") {
    for (size_t i = 1; i < words.size() && words[i] != "--"; ++i)
      if (words[i] == "--help" || words[i] == "--version" || words[i] == "-V")
        return true;
    return false;
  }
  if (program == "true" || program == "echo" || program == "printf" ||
      program == ":")
    return true;
  if (program == "ctest" && any_of(words.begin() + 1, words.end(), [](auto &w) {
        return w.starts_with("--show-only") || w == "-N" ||
               w == "--no-tests=ignore" || w == "--print-labels" ||
               w == "--list-presets";
      }))
    return true;
  if (program == "make" || program == "ninja") {
    for (size_t i = 1; i < words.size(); ++i) {
      auto &w = words[i];
      if (w == "--just-print" || w == "--recon" || w == "--question" ||
          w == "--touch" || w == "--ignore-errors")
        return true;
      if (!w.starts_with("-") || w.starts_with("--"))
        continue;
      for (size_t j = 1; j < w.size(); ++j) {
        if (string_view("nqti").find(w[j]) != string_view::npos)
          return true;
        if (string_view("CfIWo").find(w[j]) != string_view::npos) {
          if (j + 1 == w.size())
            ++i;
          break;
        }
      }
    }
  }
  if (any_of(words.begin() + 1, words.end(), [&](const string &w) {
        return w == "--help" || w == "-h" ||
               (w == "--dry-run" && program != "clang-format") ||
               w.starts_with("--if-present") || w == "--passWithNoTests" ||
               w == "--no-run" || w == "--list-tests" || w == "--version" ||
               w == "--list" || w == "-N" || w == "--collect-only";
      }))
    return true;
  return false;
}
} // namespace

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
  if ((tool == "shell" || tool == "git" || tool == "git_changes") &&
      result.contains("code")) {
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
  if (tool == "shell" && args.contains("command") &&
      args.at("command").is_string() && result.contains("stderr") &&
      !result.at("stderr").empty()) {
    auto words = literal_words(args.at("command"));
    if (words.size() >= 3 &&
        (words[0] == "python" || words[0] == "python3" ||
         words[0] == "/usr/bin/python3") &&
        words[1] == "-m" && words[2] == "unittest" &&
        result.at("stderr").get_ref<const string &>().find("Ran 0 tests in ") !=
            string::npos)
      o["empty_suite"] = true;
  }
  if (bad) {
    o["status"] = result.contains("applied") && !result.at("applied").empty()
                      ? "partial"
                      : "failed";
    string detail;
    if (result.contains("error"))
      detail = dump(result.at("error"));
    else if (result.contains("code"))
      detail = "exit " + dump(result.at("code"));
    else if (result.value("isError", Json(false)) == true &&
             result.contains("content") && result["content"].is_array()) {
      for (const auto &item : result["content"]) {
        if (item.is_object() && item.contains("text") &&
            item["text"].is_string()) {
          auto t = trim(redact(item["text"].get<string>()));
          if (!t.empty()) {
            auto nl = t.find('\n');
            detail = nl == string::npos ? t : trim(t.substr(0, nl));
            break;
          }
        }
      }
    }
    if (detail.empty())
      detail = "operation unsuccessful";
    o["reason"] = clipped(detail, 400);
  }
  return o;
}

string verification_command(const string &command) {
  auto parsed = parse_check_command(command);
  auto &words = parsed.words;
  if (!words.empty() && fs::path(words.front()).filename() == "ctest" &&
      none_of(words.begin() + 1, words.end(),
              [](const string &w) { return w.starts_with("--no-tests="); }))
    return command + " --no-tests=error";
  return command;
}

bool valid_worker_check(const string &command, const Json &outcome) {
  auto parsed = parse_check_command(command);
  return outcome.at("status") == "ok" && outcome.value("code", -1) == 0 &&
         !outcome.contains("applied") && !outcome.value("empty_suite", false) &&
         !outcome.value("unconfirmed_suite", false) &&
         !preview_only(parsed.words);
}

int strength(const string &level) {
  static const vector<string> levels = {"existence",   "structural",
                                        "functional",  "behavioral",
                                        "integration", "requirement"};
  auto it = find(levels.begin(), levels.end(), level);
  if (it == levels.end())
    throw invalid_argument("Expected existence, structural, functional, "
                           "behavioral, integration or requirement");
  return int(it - levels.begin());
}
Json Evidence::snapshot() const {
  return {{"revision", revision},
          {"unchecked", unchecked},
          {"failures", failures},
          {"checks", checks},
          {"effects", effects}};
}
void Evidence::save() {
  auto data = snapshot();
  auto visible = Json::object();
  if (data.contains("failures") && data.at("failures").is_object()) {
    for (auto it = data.at("failures").begin(); it != data.at("failures").end();
         ++it)
      if (!it.value().value("exploratory", false))
        visible[it.key()] = it.value();
  }
  data["failures"] = visible;
  if (saved_effects) {
    data.erase("effects");
    if (effects.size() > *saved_effects)
      data["effects_added"] =
          Json(effects.begin() + long(*saved_effects), effects.end());
  }
  if (saved_failures) {
    data.erase("failures");
    Json added = Json::object();
    for (const auto &[id, val] : visible.items()) {
      if (!saved_failures->contains(id) || saved_failures->at(id) != val)
        added[id] = val;
    }
    Json removed = Json::array();
    for (const auto &[id, _] : saved_failures->items()) {
      if (!visible.contains(id))
        removed.push_back(id);
    }
    if (!added.empty())
      data["failures_added"] = std::move(added);
    if (!removed.empty())
      data["failures_removed"] = std::move(removed);
  }
  journal.event("evidence", data);
  saved_effects = effects.size();
  saved_failures = std::move(visible);
}
void Evidence::reset(const Json &recovery, const Json &settings) {
  lock_guard guard(mutex);
  minimum = settings.value("minimum_verification", "auto");
  if (minimum != "auto")
    strength(minimum);
  rules = settings.value("verification_commands", Json::object());
  if (!rules.is_object())
    throw invalid_argument("Expected verification_commands object");
  for (auto &value : rules)
    strength(value.get<string>());
  auto saved = recovery.value("evidence", Json::object());
  if (!saved.is_object())
    saved = Json::object();
  revision = saved.value("revision", 0UL);
  failures = saved.value("failures", Json::object());
  effects = saved.value("effects", Json::array());
  saved_effects.reset();
  saved_failures.reset();
  checks = Json::array();
  // A different process may have written files since the last receipt.
  unchecked = recovery.value("paths", set<string>{});
  if (!unchecked.empty())
    ++revision;
  path_versions.clear();
  verified.clear();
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
// Verification policy is fixed by reset() before any workers start.
string Evidence::required_level(const string &path) const {
  static const set<string> code = {".cpp",  ".cc", ".c",   ".h",  ".hpp",
                                   ".py",   ".rs", ".js",  ".ts", ".go",
                                   ".java", ".sh", ".tsx", ".jsx"};
  return minimum == "auto" ? (code.contains(fs::path(path).extension().string())
                                  ? "functional"
                                  : "existence")
                           : minimum;
}

void Evidence::changed(const Json &paths) {
  if (paths.empty())
    return;
  lock_guard guard(mutex);
  revalidate_locked();
  ++revision;
  for (const auto &p : paths) {
    auto path = p.get<string>();
    unchecked.insert(path);
    verified.erase(path);
    path_versions[path] = revision;
  }
  save();
}
void Evidence::invalidate(const set<string> &paths) {
  lock_guard guard(mutex);
  for (auto &check : checks)
    for (auto &path : check.at("scope"))
      if (paths.contains(path.get<string>()))
        check["passed"] = false;
  invalidate_locked(paths);
}
void Evidence::invalidate_locked(const set<string> &paths) {
  ++revision;
  unchecked.insert(paths.begin(), paths.end());
  for (auto &path : paths) {
    verified.erase(path);
    path_versions[path] = revision;
  }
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
  if (!unchecked.empty())
    return true;
  for (const auto &failure : failures)
    if (!failure.value("exploratory", false))
      return true;
  return false;
}
string Evidence::reason(bool publishing) const {
  lock_guard guard(mutex);
  string result;
  if (!unchecked.empty())
    result = "missing checks for " + dump(unchecked);
  for (auto &[id, f] : failures.items()) {
    if (f.value("exploratory", false))
      continue;
    if (publishing && f.value("signature", "") == "git:publish")
      continue;
    if (!result.empty())
      result += ". ";
    result += f.at("tool").get<string>() + " " + id + " – " +
              f.at("reason").get<string>();
  }
  return clipped(result, 1400);
}
string Evidence::brief() const {
  lock_guard guard(mutex);
  string text;
  if (!unchecked.empty()) {
    text = "Check " + *unchecked.begin();
    if (unchecked.size() > 1)
      text += " and " + to_string(unchecked.size() - 1) + " more";
    text += ".";
  }
  map<string, int> counts;
  const Json *only = nullptr;
  string only_id;
  for (auto it = failures.begin(); it != failures.end(); ++it) {
    if (it.value().value("exploratory", false))
      continue;
    ++counts[it.value().at("tool").get<string>()];
    only = &it.value();
    only_id = it.key();
  }
  int gating = 0;
  for (const auto &count : counts)
    gating += count.second;
  if (!gating)
    return text;
  if (!text.empty())
    text += " ";
  if (gating == 1 && only) {
    return text + only->at("tool").get<string>() + " " + only_id + " – " +
           only->at("reason").get<string>();
  }
  if (counts.size() == 1 && counts.contains("shell"))
    return text + to_string(gating) +
           " shell commands failed. See /history for details.";
  text += to_string(gating) + " unresolved operations (";
  for (const auto &[tool, count] : counts) {
    if (text.back() != '(')
      text += ", ";
    text += to_string(count) + " " + tool;
  }
  return text + ").";
}
bool Evidence::has_failure(const string &id) const {
  lock_guard guard(mutex);
  return failures.contains(id);
}
bool Evidence::claimed(const string &key) const {
  lock_guard guard(mutex);
  return find(effects.begin(), effects.end(), key) != effects.end();
}
bool Evidence::claimed_mcp(unsigned long rev, uint64_t epoch,
                           uint64_t start_epoch,
                           const string &payload) const {
  lock_guard guard(mutex);
  const string exact =
      "mcp:" + to_string(rev) + ":" + to_string(epoch) + ":" + payload;
  const string legacy = "mcp:" + payload;
  const string rev_prefix = "mcp:" + to_string(rev) + ":";
  const string suffix = ":" + payload;
  for (const auto &entry : effects) {
    if (!entry.is_string())
      continue;
    const auto &s = entry.get_ref<const string &>();
    if (s == exact)
      return true;
    if (epoch == start_epoch) {
      if (rev == 0 && s == legacy)
        return true;
      // Before any fresh post-retry observation, block replay of any action
      // claimed at this revision in a prior attempt regardless of its epoch.
      if (s.starts_with(rev_prefix) && s.size() > rev_prefix.size() + suffix.size() &&
          s.ends_with(suffix)) {
        auto mid = s.substr(rev_prefix.size(),
                            s.size() - rev_prefix.size() - suffix.size());
        if (!mid.empty() &&
            all_of(mid.begin(), mid.end(),
                   [](unsigned char ch) { return isdigit(ch) != 0; }))
          return true;
      }
    }
  }
  return false;
}
uint64_t Evidence::max_mcp_epoch() const {
  lock_guard guard(mutex);
  uint64_t best = 0;
  for (const auto &entry : effects) {
    if (!entry.is_string())
      continue;
    const auto &s = entry.get_ref<const string &>();
    if (!s.starts_with("mcp:"))
      continue;
    auto c1 = s.find(':', 4);
    if (c1 == string::npos)
      continue;
    auto c2 = s.find(':', c1 + 1);
    if (c2 == string::npos || c2 <= c1 + 1)
      continue;
    auto rev_str = s.substr(4, c1 - 4);
    auto ep_str = s.substr(c1 + 1, c2 - c1 - 1);
    if (rev_str.empty() || ep_str.empty() ||
        !all_of(rev_str.begin(), rev_str.end(),
                [](unsigned char ch) { return isdigit(ch) != 0; }) ||
        !all_of(ep_str.begin(), ep_str.end(),
                [](unsigned char ch) { return isdigit(ch) != 0; }))
      continue;
    try {
      best = max(best, static_cast<uint64_t>(stoull(ep_str)));
    } catch (...) {
    }
  }
  return best;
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
  if (trim(explanation).empty())
    throw invalid_argument("Use an open failure ID and explain the resolution");
  if (!failures.contains(id)) {
    if (failures.empty())
      throw invalid_argument(
          "Use an open failure ID and explain the resolution. No open failures "
          "remain.");
    string open;
    for (const auto &[fid, f] : failures.items()) {
      if (!open.empty())
        open += ", ";
      open += fid + " (" + f.value("tool", "?") + ")";
    }
    throw invalid_argument(
        "Use an open failure ID and explain the resolution. Open failure IDs: " +
        open);
  }
  const auto &failure = failures.at(id);
  if (failure.value("before_missing", false))
    throw invalid_argument(
        "A failed edit whose before-text is missing stays unapplied. Prose "
        "cannot clear it.");
  if (failure.value("blocks_completion", false)) {
    bool covered = false;
    for (const auto &check : checks) {
      if (!check.value("passed", false) ||
          check.value("level", "") == "unknown")
        continue;
      if (check.contains("scope") && check.at("scope").is_array() &&
          !check.at("scope").empty())
        covered = true;
    }
    if (!covered)
      throw invalid_argument(
          "A prose explanation is not a passing check of the saved files.");
  }
  journal.event(
      "resolution",
      {{"id", id}, {"explanation", explanation}, {"revision", revision}});
  failures.erase(id);
  save();
}

namespace {
set<string> checked_paths_single(const vector<string> &words, bool and_chain,
                                 bool compiled_test_target, const Json &args,
                                 const set<string> &pending) {
  if (words.empty())
    return {};
  string program = fs::path(words.front()).filename();
  auto target = words.back();
  if (target.starts_with("./"))
    target.erase(0, 2);
  if (!and_chain &&
      (program == "test" || program == "grep" || program == "cmp" ||
       program == "diff")) {
    if (!pending.contains(target) || words.size() < 3)
      return {};
    if (program == "test") {
      static const set<string> predicates = {"-s", "-e", "-f",
                                             "-d", "-x", "-r"};
      bool absent = words.size() == 4 && words[1] == "!" &&
                    (words[2] == "-e" || words[2] == "-f" || words[2] == "-d");
      if (!absent && (words.size() != 3 || !predicates.contains(words[1])))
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
  auto arg = [&](size_t i) -> string {
    return i < words.size() ? words[i] : "";
  };
  auto op = arg(1);
  if (program == "make" && op == "-s")
    op = arg(2);
  const bool py_compile =
      (program == "python3" || program == "python") && op == "-m" &&
      arg(2) == "py_compile";
  const bool node_check =
      program == "node" && (op == "--check" || op == "-c");
  bool runner = compiled_test_target || program == "ctest" ||
                program == "pytest" || is_test_script_name(program);
  if (program == "python3" || program == "python")
    runner = is_test_script_name(op) ||
             (op == "-m" && (arg(2) == "pytest" || arg(2) == "unittest")) ||
             py_compile;
  else if (program == "bash" || program == "sh" || program == "node")
    runner = is_test_script_name(op) ||
             (program == "node" && (op == "--test" || node_check));
  else if (program == "npm" || program == "pnpm" || program == "yarn" ||
           program == "bun") {
    auto task = op == "run" ? arg(2) : op;
    runner = task == "test" || task == "lint" || task == "check" ||
             task.starts_with("test:");
  } else if (program == "cargo" || program == "go" || program == "make" ||
             program == "ninja" || program == "gradle" || program == "mvn" ||
             program == "dotnet")
    runner = op == "test" || op == "check" || op == "verify" ||
             (program == "make" && op == "asan-test") ||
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
  const bool direct = op == "-fsyntax-only" || program == "clang-format" ||
                      node_check || py_compile;
  if (preview_only(words))
    return {};
  set<string> operands;
  if (direct) {
    if (node_check || py_compile) {
      const size_t start_idx = py_compile ? 3 : 2;
      for (size_t i = start_idx; i < words.size(); ++i) {
        const auto &w = words[i];
        if (w == "--")
          continue;
        if (w.starts_with("-"))
          return {};
        auto path = fs::path(w).lexically_normal();
        auto ext = path.extension().string();
        if (node_check) {
          if (ext != ".js" && ext != ".mjs" && ext != ".cjs")
            continue;
        } else {
          if (ext != ".py")
            continue;
        }
        operands.insert(path.generic_string());
      }
    } else {
      // An include directory, macro definition or output is not a checked file.
      static const set<string> takes_value = {
          "-I",         "-D",        "-U",
          "-isystem",   "-include",  "-imacros",
          "-iquote",    "-x",        "-o",
          "-MF",        "-MT",       "-MQ",
          "-target",    "-Xclang",   "-isysroot",
          "-idirafter", "--sysroot", "--assume-filename",
          "--style",    "--lines"};
      for (size_t i = 1; i < words.size(); ++i) {
        auto &w = words[i];
        if (takes_value.contains(w)) {
          ++i;
          continue;
        }
        if (w.starts_with("-")) {
          if (w == "-fsyntax-only" || w == "--dry-run" || w == "--Werror" ||
              w.starts_with("-std=") || w.starts_with("-I") ||
              w.starts_with("-D") || w.starts_with("-U") || w.starts_with("-W") ||
              w.starts_with("--style=") || w == "-pthread" || w == "-pedantic")
            continue;
          return {};
        }
        auto path = fs::path(w).lexically_normal();
        if (program != "clang-format") {
          static const set<string> sources = {
              ".c",  ".cc",  ".C",   ".cpp", ".cxx", ".c++", ".h",
              ".hh", ".hpp", ".hxx", ".m",   ".mm",  ".i",   ".ii"};
          if (!sources.contains(path.extension().string()))
            continue;
        }
        operands.insert(path.generic_string());
      }
    }
  }
  set<string> paths;
  for (auto &p : args.at("checks")) {
    if (!p.is_string())
      continue;
    const auto &path = p.get_ref<const string &>();
    if (pending.contains(path) && (!direct || operands.contains(path)))
      paths.insert(path);
  }
  return paths;
}
string check_level_single(const vector<string> &words, bool and_chain,
                          bool compiled_test_target) {
  if (words.empty() || preview_only(words))
    return "unknown";
  string p = fs::path(words.front()).filename();
  auto arg = [&](size_t i) -> string {
    return i < words.size() ? words[i] : "";
  };
  auto op = arg(1);
  if (p == "make" && op == "-s")
    op = arg(2);
  if (!and_chain && p == "test") {
    static const set<string> predicates = {"-s", "-e", "-f", "-d", "-x", "-r"};
    bool absent = words.size() == 4 && words[1] == "!" &&
                  (words[2] == "-e" || words[2] == "-f" || words[2] == "-d");
    return (absent || (words.size() == 3 && predicates.contains(words[1])))
               ? "existence"
               : "unknown";
  }
  const bool pkg_runner =
      p == "npm" || p == "pnpm" || p == "yarn" || p == "bun";
  const string pkg_task = op == "run" ? arg(2) : op;
  const bool compiler =
      p == "gcc" || p == "g++" || p == "clang" || p == "clang++";
  const bool py = p == "python3" || p == "python";
  const bool node_syntax =
      p == "node" && (op == "--check" || op == "-c") && words.size() >= 3;
  const bool py_syntax = py && op == "-m" && arg(2) == "py_compile" &&
                         words.size() >= 4;
  if (node_syntax || py_syntax) {
    const size_t start_i = py_syntax ? 3 : 2;
    for (size_t i = start_i; i < words.size(); ++i)
      if (words[i] != "--" && words[i].starts_with("-"))
        return "unknown";
    return "structural";
  }
  const bool structural =
      (p == "tsc" &&
       (op == "--noEmit" ||
        find(words.begin(), words.end(), "--noEmit") != words.end())) ||
      (p == "ruff" && op == "check") || (p == "go" && op == "vet") ||
      (p == "cargo" && (op == "clippy" || op == "check")) ||
      (p == "make" && op == "check") ||
      (pkg_runner && (pkg_task == "check" || pkg_task == "lint")) ||
      p == "grep" || p == "cmp" || p == "diff" || p == "clang-format" ||
      (compiler &&
       find(words.begin(), words.end(), "-fsyntax-only") != words.end());
  if (!and_chain && structural)
    return "structural";
  return checked_paths_single(words, and_chain, compiled_test_target,
                              Json{{"checks", Json::array({"_"})}},
                              set<string>{"_"})
                 .empty()
             ? "unknown"
             : "functional";
}
// Older clients supply just the command. Accept simple file assertions only
// when the actual target is one of the paths awaiting verification.
set<string> checked_paths(const Json &args, const set<string> &pending) {
  if (!args.contains("command") || !args.at("command").is_string())
    return {};
  auto cmd = trim(args.at("command"));
  auto parsed = parse_check_command(cmd);
  if (!parsed.check_segments.empty()) {
    set<string> total;
    for (const auto &seg : parsed.check_segments) {
      if (check_level_single(seg, false, false) == "unknown")
        return {};
      auto part = checked_paths_single(seg, false, false, args, pending);
      if (part.empty())
        return {};
      total.insert(part.begin(), part.end());
    }
    return total;
  }
  return checked_paths_single(parsed.words, parsed.and_chain,
                              parsed.compiled_test_target, args, pending);
}
} // namespace
string check_level(const string &cmd) {
  auto parsed = parse_check_command(cmd);
  if (!parsed.check_segments.empty()) {
    string weakest;
    for (const auto &seg : parsed.check_segments) {
      auto lv = check_level_single(seg, false, false);
      if (lv == "unknown")
        return "unknown";
      if (weakest.empty() || strength(lv) < strength(weakest))
        weakest = lv;
    }
    return weakest.empty() ? "unknown" : weakest;
  }
  return check_level_single(parsed.words, parsed.and_chain,
                            parsed.compiled_test_target);
}
bool inputs_current(const fs::path &root, const Json &stamps) {
  for (auto &[path, stamp] : stamps.items())
    if (stamp.is_null() || workspace_stamp(root, path) != stamp)
      return false;
  return true;
}

Json Evidence::start_check(const Json &args) const {
  lock_guard guard(mutex);
  Json before = Json::object();
  if (!args.is_object() || !args.contains("command") ||
      !args["command"].is_string() ||
      (args.contains("outputs") && !args["outputs"].empty()))
    return before;
  auto pending = unchecked;
  for (auto &[path, _] : verified)
    pending.insert(path);
  if (args.contains("checks") && !args["checks"].is_null()) {
    if (!args["checks"].is_array() || args["checks"].size() > 100)
      throw invalid_argument("List up to 100 files covered by the check");
    for (auto &path : args["checks"]) {
      if (!path.is_string())
        throw invalid_argument("Each entry in checks must be a string");
      pending.insert(path.get<string>());
    }
  }
  for (auto &path : checked_paths(args, pending))
    before[path] = workspace_stamp(root, path);
  vector<string> inputs;
  if (args.contains("inputs") && !args["inputs"].is_null()) {
    if (!args["inputs"].is_array())
      throw invalid_argument("inputs must be an array of strings");
    for (const auto &item : args["inputs"]) {
      if (!item.is_string())
        throw invalid_argument("Each entry in inputs must be a string");
      inputs.push_back(item.get<string>());
    }
  }
  if (inputs.size() > 32)
    throw invalid_argument("Use up to 32 relative check inputs");
  for (auto &path : inputs) {
    if (path.starts_with("/") || path.starts_with("~"))
      throw invalid_argument(
          "shell inputs declare workspace-relative files to watch for "
          "staleness; they do not mount host paths: " +
          path);
    auto stamp = workspace_stamp(root, path);
    if (!stamp.is_array())
      throw invalid_argument("Missing or unreadable check input: " + path);
    before[path] = stamp;
  }
  auto cmd = args.at("command").get<string>();
  if (check_level(cmd) == "functional") {
    // Track explicit local runner scripts and conventional manifests even
    // when the model omitted them. Never follow links or walk a file tree.
    auto words = parse_check_command(cmd).words;
    for (size_t i = 0; i < min<size_t>(words.size(), 2); ++i) {
      auto path = fs::path(words[i]).lexically_normal();
      if (path.is_absolute() || words[i].starts_with("-"))
        continue;
      auto stamp = workspace_stamp(root, path);
      if (stamp.is_array())
        before[path.string()] = stamp;
    }
    for (auto path :
         {"CMakeLists.txt", "Makefile", "Cargo.toml", "Cargo.lock",
          "package.json", "package-lock.json", "pnpm-lock.yaml", "yarn.lock",
          "pyproject.toml", "requirements.txt", "go.mod", "go.sum"}) {
      auto stamp = workspace_stamp(root, path);
      if (!stamp.is_null())
        before[path] = stamp;
    }
  }
  return before;
}
Json Evidence::baseline(const string &path) const {
  lock_guard guard(mutex);
  auto it = verified.find(path);
  if (it == verified.end())
    throw invalid_argument(
        "Run a current passing functional check covering this path first: no "
        "passing check recorded for " +
        path);
  if (check_level(it->second->at("command")) != "functional")
    throw invalid_argument(
        "Run a current passing functional check covering this path first: last "
        "passing check was not a functional test command");
  if (!inputs_current(root, it->second->at("stamps")))
    throw invalid_argument(
        "Run a current passing functional check covering this path first: test "
        "inputs changed after the last passing check");
  return *it->second;
}
void Evidence::revalidate() {
  lock_guard guard(mutex);
  revalidate_locked();
}
void Evidence::revalidate_locked() {
  set<string> stale, ids, inputs;
  map<string, Json> current;
  set<string> inspected;
  for (auto &[path, check] : verified) {
    auto id = check->at("id").get<string>();
    if (inspected.insert(id).second)
      for (auto &[input, stamp] : check->at("stamps").items()) {
        if (!current.contains(input))
          current[input] = workspace_stamp(root, input);
        if (current[input] != stamp) {
          ids.insert(id);
          inputs.insert(input);
        }
      }
    if (ids.contains(id))
      stale.insert(path);
  }
  if (stale.empty())
    return;
  for (auto &check : checks)
    if (ids.contains(check.at("id").get<string>()))
      check["passed"] = false;
  journal.event("check_invalidated",
                {{"paths", stale},
                 {"ids", ids},
                 {"inputs", inputs},
                 {"reason", "Check inputs changed after verification"}});
  invalidate_locked(stale);
}
bool exploratory_shell(const string &tool, const Json &args, const Json &before) {
  if (tool != "shell" || !before.empty() || !args.is_object())
    return false;
  if (args.contains("checks") || args.contains("expected_exit"))
    return false;
  if (args.contains("outputs") && !args.at("outputs").empty())
    return false;
  // A background job the user is waiting on is a check, not a disposable probe.
  if (args.value("background", false) == true)
    return false;
  if (!args.contains("command") || !args.at("command").is_string())
    return false;
  // A text-mode fence is the submitted step. An undeclared tool probe is not
  // verification debt: unknown level, no checks, no covered paths.
  if (args.contains("submitted") && args.at("submitted") == true)
    return false;
  // Unknown level with no declared check is a probe. Do not special-case
  // the command text: `false` and `exit N` are unknown, not verification.
  return check_level(args.at("command").get<string>()) == "unknown";
}
void Evidence::record(const string &id, const string &role, const string &tool,
                      const Json &args, const Json &outcome,
                      unsigned long started, const Json &before) {
  lock_guard guard(mutex);
  bool failed =
      outcome.at("status") == "failed" || outcome.at("status") == "partial";
  bool explore = exploratory_shell(tool, args, before);
  bool main = role == "main";
  bool relevant = tool == "contrast" || tool == "shell" || tool == "git" ||
                  tool == "parallel" || tool == "edit" || tool == "mcp_call" ||
                  tool == "send_peer";
  // A denied worker proposal is not itself a failed parent assignment.
  if (!main && !outcome.contains("applied"))
    return;
  if (!relevant || outcome.at("status") == "superseded")
    return;
  auto identity = args;
  if (identity.is_object())
    identity.erase("rationale");
  if (tool == "shell" && identity.is_object())
    identity.erase("background");
  auto signature = tool == "git" && args.is_object() && args.contains("view") &&
                           args["view"] == "publish"
                       ? string("git:publish")
                       : tool + ":" + sha256_hex(redact(dump(identity)));
  bool modified = false;
  auto extract_targets = [&](const string &t, const Json &a) {
    set<string> out;
    if (!a.is_object())
      return out;
    if (t == "edit") {
      if (a.contains("changes") && a["changes"].is_array()) {
        for (const auto &c : a["changes"])
          if (c.is_object() && c.contains("path") && c["path"].is_string())
            out.insert(fs::path(c["path"].get<string>())
                           .lexically_normal()
                           .generic_string());
      } else if (a.contains("path") && a["path"].is_string()) {
        out.insert(fs::path(a["path"].get<string>())
                       .lexically_normal()
                       .generic_string());
      }
    } else if (t == "shell" && a.contains("checks") && a["checks"].is_array()) {
      for (const auto &p : a["checks"])
        if (p.is_string())
          out.insert(fs::path(p.get<string>())
                         .lexically_normal()
                         .generic_string());
    }
    return out;
  };
  // A probe with no declared check is not verification debt. Store it so a
  // wrong resolve id can name it, and mark it exploratory so missing() and
  // the journal snapshot skip it. A background job and a declared check stay
  // ordinary debt.
  if (failed) {
    const string raw_reason = outcome.value("reason", "failed");
    Json row = {{"tool", tool},
                {"reason", clipped(raw_reason, 512)},
                {"signature", signature},
                {"revision", revision}};
    auto targets = extract_targets(tool, args);
    if (!targets.empty())
      row["targets"] = Json(targets);
    if (raw_reason.find("before text missing") != string::npos)
      row["before_missing"] = true;
    bool declared = tool == "shell" && args.is_object() &&
                    args.contains("checks") && args.at("checks").is_array() &&
                    !args.at("checks").empty();
    if (tool == "edit" || declared)
      row["blocks_completion"] = true;
    if (explore)
      row["exploratory"] = true;
    failures[id] = std::move(row);
    modified = true;
  } else {
    set<string> applied_set;
    if ((tool == "edit" || tool == "shell") && outcome.contains("applied") &&
        outcome["applied"].is_array()) {
      for (const auto &p : outcome["applied"])
        if (p.is_string())
          applied_set.insert(fs::path(p.get<string>())
                                 .lexically_normal()
                                 .generic_string());
    }
    for (auto it = failures.begin(); it != failures.end();) {
      bool clear = it.value()["signature"] == signature;
      if (!clear && (tool == "edit" || tool == "shell") &&
          !applied_set.empty() && it.value().value("tool", "") == "edit" &&
          it.value().contains("targets") && it.value()["targets"].is_array() &&
          !it.value()["targets"].empty()) {
        const auto &ft = it.value()["targets"];
        clear = all_of(ft.begin(), ft.end(), [&](const Json &p) {
          return p.is_string() && applied_set.contains(p.get<string>());
        });
      }
      if (clear) {
        journal.event("resolution", {{"id", it.key()}, {"rerun", id}});
        it = failures.erase(it);
        modified = true;
      } else
        ++it;
    }
  }
  if (main && tool == "shell" && !outcome.contains("applied") &&
      args.is_object()) {
    auto pending = unchecked;
    for (auto &[path, _] : verified)
      pending.insert(path);
    if (args.contains("checks") && args["checks"].is_array()) {
      for (const auto &path : args["checks"])
        if (path.is_string()) {
          const auto &p = path.get_ref<const string &>();
          if (before.contains(p) && before.at(p).is_array())
            pending.insert(p);
        }
    }
    auto paths = checked_paths(args, pending);
    if (!inputs_current(root, before))
      paths.clear();
    erase_if(paths, [&](const string &p) { return !before.contains(p); });
    auto cmd = args.contains("command") && args.at("command").is_string()
                   ? args.at("command").get<string>()
                   : "";
    auto level = check_level(cmd);
    if (level == "functional" && rules.contains(cmd))
      level = rules.at(cmd);
    if (!before.empty() || (failed && !explore) || args.contains("checks") ||
        level == "functional") {
      set<string> sufficient;
      Json needs = Json::object();
      for (auto &p : paths) {
        auto needed = required_level(p);
        if (level != "unknown" && strength(level) >= strength(needed))
          sufficient.insert(p);
        else
          needs[p] = needed;
      }
      if (failed) {
        for (auto &p : paths)
          if (verified.erase(p)) {
            unchecked.insert(p);
            path_versions[p] = ++revision;
          }
      }
      bool execution_ok = !failed && outcome.value("code", -1) == 0 &&
                          !outcome.value("expected_failure", false) &&
                          !outcome.value("empty_suite", false) &&
                          !outcome.value("unconfirmed_suite", false);
      bool pass = execution_ok && started == revision && !sufficient.empty();
      string coverage_note;
      if (execution_ok && !pass) {
        if (started != revision)
          coverage_note = "workspace changed while check was running";
        else if (sufficient.empty())
          coverage_note = needs.empty()
                              ? "check did not cover any tracked target path"
                              : "check level '" + level +
                                    "' is insufficient for target path(s)";
      }
      Json check = {{"id", id},
                    {"revision", started},
                    {"scope", sufficient},
                    {"covered_paths", execution_ok ? sufficient : set<string>{}},
                    {"requires", needs},
                    {"level", level},
                    {"command", clipped(cmd, 300)},
                    {"execution_ok", execution_ok},
                    {"accepted_as_evidence", pass},
                    {"coverage_note", coverage_note},
                    {"passed", pass},
                    {"code", outcome.value("code", Json(nullptr))}};
      journal.event("check", check);
      if (pass) {
        auto baseline = make_shared<const Json>(
            Json{{"id", id}, {"stamps", before}, {"command", cmd}});
        for (auto &p : sufficient) {
          unchecked.erase(p);
          verified[p] = baseline;
        }
        for (auto fit = failures.begin(); fit != failures.end();) {
          if (fit.value().value("tool", "") == "shell" &&
              fit.value().contains("targets") &&
              fit.value()["targets"].is_array() &&
              !fit.value()["targets"].empty()) {
            const auto &ft = fit.value()["targets"];
            if (all_of(ft.begin(), ft.end(), [&](const Json &p) {
                  return p.is_string() && sufficient.contains(p.get<string>());
                })) {
              journal.event("resolution", {{"id", fit.key()}, {"rerun", id}});
              fit = failures.erase(fit);
              continue;
            }
          }
          ++fit;
        }
      }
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
