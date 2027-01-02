#include "diagnostics.hpp"
#include "protected.hpp"
#include <algorithm>
#include <map>
#include <regex>
#include <sstream>
#include <sys/stat.h>

namespace mk {
namespace {
using namespace std;
string output_field(const Json &j, const char *a, const char *b) {
  if (j.contains(a) && j[a].is_string())
    return j[a].get<string>();
  if (j.contains(b) && j[b].is_string())
    return j[b].get<string>();
  return {};
}
bool allowed(const string &s) {
  fs::path p(s);
  if (s.empty() || p.is_absolute() || p.lexically_normal() != p ||
      !valid_utf8(s) || redact(s) != s || protected_path(p))
    return false;
  for (const auto &part : p)
    if (part == "." || part == "..")
      return false;
  return true;
}
string stamp(const fs::path &p) {
  struct stat st{};
  if (lstat(p.c_str(), &st))
    return "missing";
  return to_string(st.st_mode) + ":" + to_string(st.st_size) + ":" +
         to_string(st.st_mtim.tv_sec) + ":" + to_string(st.st_mtim.tv_nsec) +
         ":" + to_string(st.st_ctim.tv_sec) + ":" +
         to_string(st.st_ctim.tv_nsec);
}
fs::path git_index_path(const fs::path &root) {
  auto dot_git = root / ".git";
  struct stat st{};
  if (lstat(dot_git.c_str(), &st))
    return dot_git / "index";
  if (S_ISDIR(st.st_mode))
    return dot_git / "index";
  if (S_ISREG(st.st_mode)) {
    try {
      auto text = trim(read_file(dot_git, 4096));
      constexpr string_view prefix = "gitdir:";
      if (text.size() > prefix.size() &&
          text.compare(0, prefix.size(), prefix) == 0) {
        auto dir = fs::path(trim(text.substr(prefix.size())));
        if (dir.is_relative())
          dir = (root / dir).lexically_normal();
        return dir / "index";
      }
    } catch (const exception &) {
    }
  }
  return dot_git / "index";
}
size_t utf8_floor(string_view s, size_t max_bytes) noexcept {
  if (s.size() <= max_bytes)
    return s.size();
  size_t n = max_bytes;
  while (n > 0 && (static_cast<unsigned char>(s[n]) & 0xC0) == 0x80)
    --n;
  return n;
}
} // namespace
Json diagnostics(const Json &input) {
  if (!input.is_object())
    throw invalid_argument("Expected shell result object");
  string out = output_field(input, "stdout", "out"),
         err = output_field(input, "stderr", "err");
  bool has_code = input.contains("code") && input["code"].is_number_integer();
  int code = has_code ? input["code"].get<int>() : 0;
  bool partial = out.size() > 1024 * 1024 || err.size() > 1024 * 1024 ||
                 out.find("[output truncated]") != string::npos ||
                 err.find("[output truncated]") != string::npos;
  out.resize(utf8_floor(out, size_t(1024 * 1024)));
  err.resize(utf8_floor(err, size_t(1024 * 1024)));
  Json records = Json::array(), tests = {{"status", "unknown"},
                                         {"total", nullptr},
                                         {"passed", nullptr},
                                         {"failed", nullptr},
                                         {"skipped", nullptr}};
  optional<long long> total, passed, failed, skipped;
  bool outcome = false;
  long long ctest_skipped = 0;
  // Only line-anchored runner summaries count. A passing command with no
  // recognized summary remains unknown instead of becoming a claimed pass.
  static const regex tap(R"(^(?:# |ℹ )(tests|pass|fail|skipped|todo) ([0-9]{1,9})$)");
  static const regex rust(
      R"(^test result: (?:ok|FAILED)\. ([0-9]{1,9}) passed; ([0-9]{1,9}) failed; ([0-9]{1,9}) ignored;.*$)");
  static const regex quiet(
      R"(^([0-9]{1,9} (?:passed|failed|skipped|xfailed|xpassed|errors?).* in [0-9.]+s)$)");
  bool rust_summary = false;
  static const regex all_passed(R"(^All ([0-9]{1,9}) tests passed\.$)");
  static const regex unittest(R"(^Ran ([0-9]{1,9}) tests? in .*$)");
  // Banners are parsed by hand. A regex with "=" on both sides backtracks in
  // cubic time on a separator line and hung the turn on ordinary output.
  auto banner = [](const string &line) -> string {
    if (line.size() < 4 || !line.starts_with("==") || !line.ends_with("=="))
      return {};
    const auto first = line.find_first_not_of('=');
    return first == string::npos
               ? string{}
               : trim(line.substr(first, line.find_last_not_of('=') - first + 1));
  };
  static const regex count(
      R"(([0-9]{1,9}) (passed|failed|skipped|xfailed|xpassed|errors?))");
  static const regex ctest(
      R"(^([0-9]{1,9})% tests passed, ([0-9]{1,9}) tests failed out of ([0-9]{1,9}).*$)");
  static const regex unittest_ok(R"(^OK(?: \(skipped=([0-9]{1,9})\))?$)");
  static const regex unittest_failed(R"(^FAILED \((.*)\)$)");
  static const regex compiler(
      R"(^(.+?):([0-9]{1,9})(?::([0-9]{1,9}))?:\s*(fatal error|error|warning|note):\s*(.*)$)");
  auto parse = [&](const string &source) {
    istringstream lines(source);
    string line;
    while (getline(lines, line)) {
      if (!line.empty() && line.back() == '\r')
        line.pop_back();
      if (line.size() > 4096) {
        line.resize(utf8_floor(line, 4096));
        partial = true;
      }
      smatch m;
      if (regex_match(line, m, compiler)) {
        if (records.size() >= 100)
          partial = true;
        else {
          string path = m[1];
          if (path.starts_with("/work/"))
            path.erase(0, 6);
          while (path.starts_with("./"))
            path.erase(0, 2);
          if (!allowed(path))
            path = "[hidden]";
          records.push_back(
              {{"path", path},
               {"line", stoll(m[2])},
               {"column", m[3].matched ? Json(stoll(m[3])) : Json(nullptr)},
               {"severity", string(m[4])},
               {"message", redact(string(m[5]))}});
        }
      }
      if (line.find("***Skipped") != string::npos)
        ++ctest_skipped;
      if (regex_match(line, m, tap)) {
        auto n = stoll(m[2]);
        if (m[1] == "tests")
          total = n;
        if (m[1] == "pass")
          passed = n;
        if (m[1] == "fail")
          failed = n;
        if (m[1] == "skipped" || m[1] == "todo")
          skipped = skipped.value_or(0) + n;
        outcome = passed.has_value() && failed.has_value();
      } else if (regex_match(line, m, all_passed)) {
        auto n = stoll(m[1]);
        passed = passed.value_or(0) + n;
        failed = failed.value_or(0);
        skipped = skipped.value_or(0);
        total = total.value_or(0) + n;
        outcome = true;
      } else if (regex_match(line, m, rust)) {
        if (!rust_summary) {
          passed = failed = skipped = 0;
          rust_summary = true;
        }
        *passed += stoll(m[1]);
        *failed += stoll(m[2]);
        *skipped += stoll(m[3]);
        total = *passed + *failed + *skipped;
        outcome = true;
      } else if (line.ends_with("[no test files]") ||
                 line.ends_with("[no tests to run]") ||
                 line.starts_with("no tests ran in ")) {
        if (!total)
          total = 0;
      } else if (line.starts_with("ok  ") || line.starts_with("ok\t")) {
        if (line.find('\t') != string::npos) {
          outcome = true;
          passed = passed.value_or(0) + 1;
          total = total.value_or(0) + 1;
        }
      } else if (line.starts_with("FAIL\t")) {
        outcome = true;
        failed = failed.value_or(0) + 1;
        total = total.value_or(0) + 1;
      } else if (regex_match(line, m, unittest_ok)) {
        if (!failed || *failed == 0) {
          outcome = true;
          skipped = m[1].matched ? stoll(m[1]) : 0;
          if (total) {
            failed = 0;
            passed = max(0LL, *total - *skipped);
          }
        }
      } else if (regex_match(line, m, unittest_failed)) {
        outcome = true;
        string details = m[1];
        static const regex detail_count(
            R"((failures|errors|skipped)=([0-9]{1,9}))");
        long long f = 0, s = 0;
        bool parsed_fail = false;
        for (sregex_iterator it(details.begin(), details.end(), detail_count),
             end;
             it != end; ++it) {
          long long n = stoll((*it)[2]);
          if ((*it)[1] == "skipped")
            s += n;
          else {
            f += n;
            parsed_fail = true;
          }
        }
        failed = parsed_fail ? f : 1;
        if (s > 0)
          skipped = s;
        if (total)
          passed = max(0LL, *total - *failed - skipped.value_or(0));
      } else if (regex_match(line, m, unittest))
        total = stoll(m[1]);
      else if (regex_match(line, m, ctest)) {
        total = stoll(m[3]);
        failed = stoll(m[2]);
        skipped = ctest_skipped;
        passed = max(0LL, *total - *failed - *skipped);
        outcome = true;
      } else if (string summary = banner(line);
                 !summary.empty() || regex_match(line, m, quiet)) {
        if (summary.empty())
          summary = m[1];
        bool found = false;
        long long p = 0, f = 0, s = 0;
        for (sregex_iterator it(summary.begin(), summary.end(), count), end;
             it != end; ++it) {
          long long n = stoll((*it)[1]);
          string type = (*it)[2];
          if (type == "passed" || type == "xpassed")
            p += n;
          else if (type == "skipped" || type == "xfailed")
            s += n;
          else
            f += n;
          found = true;
        }
        if (found) {
          passed = passed.value_or(0) + p;
          failed = failed.value_or(0) + f;
          skipped = skipped.value_or(0) + s;
          total = total.value_or(0) + p + f + s;
          outcome = true;
        }
      }
    }
  };
  parse(out);
  parse(err);
  if (total)
    tests["total"] = *total;
  if (passed)
    tests["passed"] = *passed;
  if (failed)
    tests["failed"] = *failed;
  if (skipped)
    tests["skipped"] = *skipped;
  if (failed && *failed > 0)
    tests["status"] = "failed";
  else if (partial)
    tests["status"] = "partial";
  else if (total && *total == 0)
    tests["status"] = "zero_tests";
  else if (total && ((skipped && *skipped == *total) ||
                     (passed && !*passed && failed && !*failed)))
    tests["status"] = "all_skipped";
  else if (total && has_code && code != 0)
    tests["status"] = "failed";
  else if (total && has_code && code == 0 && outcome && passed && *passed > 0)
    tests["status"] = "passed";
  return {{"code", has_code ? Json(code) : Json(nullptr)},
          {"partial", partial},
          {"diagnostics", records},
          {"tests", tests}};
}
Json git_changes(const fs::path &root, const Json &args) {
  if (!args.is_object())
    throw invalid_argument("Expected Git inspection options");
  size_t limit = 100;
  if (args.contains("limit")) {
    if (!args["limit"].is_number_unsigned() &&
        !args["limit"].is_number_integer())
      throw invalid_argument("Invalid limit");
    auto n = args["limit"].get<long long>();
    if (n < 1 || n > 1000)
      throw invalid_argument("Invalid limit");
    limit = size_t(n);
  }
  struct stat root_stat{};
  if (stat(root.c_str(), &root_stat) || !S_ISDIR(root_stat.st_mode))
    throw invalid_argument("Invalid Git root");
  string root_id =
      to_string(root_stat.st_dev) + ":" + to_string(root_stat.st_ino);
  map<string, string> previous, current;
  if (args.contains("cursor") && !args["cursor"].is_null()) {
    const auto &cursor = args["cursor"];
    if (!cursor.is_object() || cursor.value("version", 0) != 1 ||
        cursor.value("root", "") != root_id || !cursor.contains("entries") ||
        !cursor["entries"].is_object() || cursor["entries"].size() > 50000)
      throw invalid_argument("Invalid Git cursor");
    for (auto it = cursor["entries"].begin(); it != cursor["entries"].end();
         ++it) {
      if (!allowed(it.key()) || !it.value().is_string() ||
          it.value().get<string>().size() > 512)
        throw invalid_argument("Invalid Git cursor entry");
      previous[it.key()] = it.value().get<string>();
    }
  }
  auto run_result =
      run({"/usr/bin/git", "--no-pager", "--no-optional-locks", "-c",
           "core.fsmonitor=false", "-c", "core.hooksPath=/dev/null", "-C",
           root.string(), "status", "--porcelain=v1", "-z", "--no-renames",
           "--untracked-files=all", "--ignore-submodules=all"},
          "", 15, 2 * 1024 * 1024);
  bool truncated = run_result.err.find("[output truncated]") != string::npos;
  if (run_result.code || truncated) {
    const auto message =
        truncated ? string("Git status exceeded the inspection limit")
                  : redact(run_result.err);
    return {{"code", run_result.code ? run_result.code : 1},
            {"partial", true},
            {"error", message},
            {"stderr", message},
            {"changes", Json::array()},
            {"cursor", args.value("cursor", Json(nullptr))}};
  }
  const auto index_stamp = stamp(git_index_path(root));
  size_t start = 0;
  while (start < run_result.out.size()) {
    auto end = run_result.out.find('\0', start);
    if (end == string::npos)
      throw runtime_error("Incomplete Git status");
    auto line = run_result.out.substr(start, end - start);
    start = end + 1;
    if (line.size() < 4 || line[2] != ' ')
      throw runtime_error("Invalid Git status");
    string path = line.substr(3);
    if (!allowed(path))
      continue;
    string value = line.substr(0, 2) + "|" + stamp(root / path);
    if (line[0] != ' ' && line[0] != '?')
      value += "|index:" + index_stamp;
    current[path] = value;
    if (current.size() > 50000)
      throw length_error("Git status exceeds cursor limit");
  }
  Json changes = Json::array();
  auto next = previous;
  bool more = false;
  for (const auto &[path, value] : current) {
    auto old = previous.find(path);
    if (old != previous.end() && old->second == value)
      continue;
    if (changes.size() == limit) {
      more = true;
      continue;
    }
    changes.push_back(
        {{"path", path},
         {"status", value.substr(0, 2)},
         {"change", old == previous.end() ? "added" : "updated"}});
    next[path] = value;
  }
  for (const auto &[path, value] : previous)
    if (!current.contains(path)) {
      if (changes.size() == limit) {
        more = true;
        continue;
      }
      changes.push_back(
          {{"path", path}, {"status", "  "}, {"change", "cleared"}});
      next.erase(path);
    }
  Json entries = Json::object();
  for (const auto &[path, value] : next)
    entries[path] = value;
  return {
      {"code", 0},
      {"partial", more},
      {"changes", changes},
      {"cursor", {{"version", 1}, {"root", root_id}, {"entries", entries}}}};
}
} // namespace mk
