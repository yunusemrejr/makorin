#include "diagnostics.hpp"
#include <stdexcept>
#include <unistd.h>
using namespace mk;
using namespace std;
namespace {
struct Temp {
  string path = "/tmp/makorin-diagnostic-XXXXXX";
  Temp() {
    if (!mkdtemp(path.data()))
      throw runtime_error("diagnostic temp directory");
  }
  ~Temp() {
    error_code ec;
    fs::remove_all(path, ec);
  }
};
void require(bool ok, const char *message) {
  if (!ok)
    throw runtime_error(message);
}
} // namespace
void test_diagnostics() {
  // A long separator line must not stall the turn that printed it.
  auto separators = diagnostics(
      {{"code", 0},
       {"stdout", std::string(4000, '=') + "x\n====\n" +
                      std::string(80, '=') + "\n=== 3 passed in 0.1s ===\n"}});
  require(separators["tests"]["status"] == "passed" &&
              separators["tests"]["total"] == 3,
          "separator lines changed the pytest summary");
  auto make_summary =
      diagnostics({{"code", 0},
                   {"stdout", "All 12 tests passed.\nAll 12 tests passed.\n"}});
  require(make_summary["tests"]["status"] == "passed" &&
              make_summary["tests"]["total"] == 24,
          "Make suite summaries not counted");
  require(
      diagnostics({{"code", 0},
                   {"stdout", "All 0 tests passed.\n"}})["tests"]["status"] ==
          "zero_tests",
      "empty Make suite accepted");
  require(
      diagnostics({{"code", 1},
                   {"stdout", "All 12 tests passed.\n"}})["tests"]["status"] ==
          "failed",
      "failed Make command accepted");
  require(diagnostics({{"code", 0},
                       {"stdout",
                        "prefix All 12 tests passed.\n"}})["tests"]["status"] ==
              "unknown",
          "unanchored Make summary accepted");
  for (const char *line :
       {"# tests 0\n# pass 0\n# fail 0\n",
        "test result: ok. 0 passed; 0 failed; 0 ignored; 0 measured",
        "?  example.org/app  [no test files]"})
    require(diagnostics({{"code", 0}, {"stdout", line}})["tests"]["status"] ==
                "zero_tests",
            "empty runner summary accepted");
  require(diagnostics(
              {{"code", 0},
               {"stdout",
                "# tests 2\n# pass 0\n# fail 0\n# skipped 2\n"}})["tests"]
                                                                 ["status"] ==
              "all_skipped",
          "skipped Node suite accepted");
  require(
      diagnostics(
          {{"code", 0},
           {"stdout",
            "test result: ok. 1 passed; 0 failed; 0 ignored; 0 measured\ntest "
            "result: ok. 0 passed; 0 failed; 0 ignored; 0 measured"}})
              ["tests"]["status"] == "passed",
      "empty doc tests erased an earlier suite");
  auto zero =
      diagnostics({{"code", 0}, {"stderr", "Ran 0 tests in 0.001s\n\nOK\n"}});
  require(zero["tests"]["status"] == "zero_tests",
          "Zero tests marked successful");
  auto skipped = diagnostics(
      {{"code", 0}, {"stdout", "Ran 3 tests in 0.01s\nOK (skipped=3)\n"}});
  require(skipped["tests"]["status"] == "all_skipped",
          "All skipped tests marked successful");
  auto passing = diagnostics(
      {{"code", 0}, {"stdout", "===== 2 passed, 1 skipped in 0.10s =====\n"}});
  require(passing["tests"]["status"] == "passed" &&
              passing["tests"]["total"] == 3 &&
              passing["tests"]["skipped"] == 1,
          "Test counts incorrect");
  auto unknown = diagnostics({{"code", 0}, {"stdout", "no tests reported\n"}});
  require(unknown["tests"]["status"] == "unknown",
          "Unknown tests marked successful");
  auto partial = diagnostics(
      {{"code", 0}, {"stdout", "Ran 1 test in 0.1s\nOK\n[output truncated]"}});
  require(partial["tests"]["status"] == "partial",
          "Truncated result marked successful");
  auto compile = diagnostics(
      {{"code", 1},
       {"stderr",
        "main.cpp:12:4: error: bad expression\n.env:1: error: secret\n"}});
  require(compile["diagnostics"].size() == 2 &&
              compile["diagnostics"][0]["line"] == 12 &&
              compile["diagnostics"][1]["path"] == "[hidden]",
          "Compiler diagnostics or path protection failed");
  Temp temp;
  auto init = run({"/usr/bin/git", "init", "-q", temp.path}, "", 5, 4096);
  require(init.code == 0, "Cannot create Git fixture");
  save(fs::path(temp.path) / "a.txt", "a");
  save(fs::path(temp.path) / ".env", "private");
  auto first = git_changes(temp.path, {{"limit", 1}});
  require(first["code"] == 0 && first["changes"].size() == 1 &&
              first["changes"][0]["path"] == "a.txt",
          "Git inventory includes protected path or missed file");
  auto stable = git_changes(temp.path, {{"cursor", first["cursor"]}});
  require(stable["changes"].empty(), "Unchanged Git cursor produced changes");
  save(fs::path(temp.path) / "a.txt", "a longer edit", true);
  auto changed = git_changes(temp.path, {{"cursor", first["cursor"]}});
  require(changed["changes"].size() == 1 &&
              changed["changes"][0]["change"] == "updated",
          "Git cursor missed edit");
  fs::remove(fs::path(temp.path) / "a.txt");
  auto cleared = git_changes(temp.path, {{"cursor", changed["cursor"]}});
  require(cleared["changes"].size() == 1 &&
              cleared["changes"][0]["change"] == "cleared",
          "Git cursor missed cleared status");
  save(fs::path(temp.path) / "b.txt", "b");
  save(fs::path(temp.path) / "c.txt", "c");
  auto page1 =
      git_changes(temp.path, {{"cursor", cleared["cursor"]}, {"limit", 1}});
  auto page2 =
      git_changes(temp.path, {{"cursor", page1["cursor"]}, {"limit", 1}});
  require(page1["partial"] == true && page1["changes"].size() == 1 &&
              page2["partial"] == false && page2["changes"].size() == 1 &&
              page1["changes"][0]["path"] != page2["changes"][0]["path"],
          "Git cursor skipped or repeated paginated changes");
  auto crlf_make =
      diagnostics({{"code", 0}, {"stdout", "All 4 tests passed.\r\n"}});
  require(crlf_make["tests"]["status"] == "passed" &&
              crlf_make["tests"]["total"] == 4,
          "CRLF Make summary not recognized");
  auto crlf_rust = diagnostics(
      {{"code", 0},
       {"stdout", "test result: ok. 2 passed; 0 failed; 0 ignored;\r\n"}});
  require(crlf_rust["tests"]["status"] == "passed" &&
              crlf_rust["tests"]["passed"] == 2,
          "CRLF Rust summary not recognized");
  auto unittest_fail = diagnostics(
      {{"code", 1},
       {"stderr",
        "Ran 6 tests in 0.1s\nFAILED (failures=2, errors=1, skipped=1)\n"}});
  require(unittest_fail["tests"]["status"] == "failed" &&
              unittest_fail["tests"]["failed"] == 3 &&
              unittest_fail["tests"]["skipped"] == 1 &&
              unittest_fail["tests"]["passed"] == 2,
          "Python unittest failure counts incorrect");
  // Truncated output or >100 warnings must never mask real test failures.
  auto partial_fail = diagnostics(
      {{"code", 1},
       {"stdout",
        string(4200, 'x') + "\n=== 1 failed, 2 passed in 0.2s ===\n"}});
  require(partial_fail["partial"] == true &&
              partial_fail["tests"]["status"] == "failed" &&
              partial_fail["tests"]["failed"] == 1,
          "Partial output masked test failure");
  // Go package failures must be counted alongside passes.
  auto go_mixed = diagnostics(
      {{"code", 1},
       {"stdout",
        "ok  \texample.org/a\t0.01s\nFAIL\texample.org/b\t0.02s\n"}});
  require(go_mixed["tests"]["status"] == "failed" &&
              go_mixed["tests"]["passed"] == 1 &&
              go_mixed["tests"]["failed"] == 1 &&
              go_mixed["tests"]["total"] == 2,
          "Go package FAIL line not counted");
  // Linked git worktrees store their index under the gitdir file target.
  Temp wt_parent;
  auto wt_path = fs::path(wt_parent.path) / "wt";
  save(fs::path(temp.path) / "tracked.txt", "v1\n");
  require(run({"/usr/bin/git", "-C", temp.path, "add", "tracked.txt"}, "", 5,
              4096)
                  .code == 0 &&
              run({"/usr/bin/git", "-C", temp.path, "-c", "user.name=Fixture",
                   "-c", "user.email=fixture", "commit", "-q", "-m", "init"},
                  "", 5, 4096)
                  .code == 0 &&
              run({"/usr/bin/git", "-C", temp.path, "worktree", "add", "-q",
                   "-b", "wt-branch", wt_path.string()},
                  "", 5, 4096)
                  .code == 0,
          "Cannot create git worktree fixture");
  save(wt_path / "tracked.txt", "v2\n", true);
  require(run({"/usr/bin/git", "-C", wt_path.string(), "add", "tracked.txt"},
              "", 5, 4096)
              .code == 0,
          "Cannot stage edit in worktree");
  auto wt_first = git_changes(wt_path, Json::object());
  auto wt_entry = wt_first["cursor"]["entries"].value("tracked.txt", string());
  require(wt_first["code"] == 0 &&
              wt_entry.find("|index:missing") == string::npos &&
              wt_entry.find("|index:") != string::npos,
          "Worktree git_changes failed to stamp real index");
  // Sandbox /work/ and leading ./ prefixes must normalize without exposing .. or secrets.
  auto sandbox = diagnostics(
      {{"code", 1},
       {"stderr",
        "/work/src/main.cpp:4:2: error: boom\n"
        "./src/util.cpp:9:1: warning: unused\n"
        "/work/../.env:1: error: secret\n"}});
  require(sandbox["diagnostics"].size() == 3 &&
              sandbox["diagnostics"][0]["path"] == "src/main.cpp" &&
              sandbox["diagnostics"][1]["path"] == "src/util.cpp" &&
              sandbox["diagnostics"][2]["path"] == "[hidden]",
          "Sandbox /work/ or ./ diagnostic normalization failed");
  // Multi-suite pytest/quiet summaries accumulate rather than overwriting.
  auto multi_pytest = diagnostics(
      {{"code", 1},
       {"stdout",
        "=== 2 passed in 0.1s ===\n"
        "=== 1 failed, 3 passed, 1 skipped in 0.2s ===\n"}});
  require(multi_pytest["tests"]["status"] == "failed" &&
              multi_pytest["tests"]["total"] == 7 &&
              multi_pytest["tests"]["passed"] == 5 &&
              multi_pytest["tests"]["failed"] == 1 &&
              multi_pytest["tests"]["skipped"] == 1,
          "Multi-suite pytest summaries overwrote earlier counts");
  // Standalone OK line must never reset an existing failed count to passed.
  auto fail_then_ok = diagnostics(
      {{"code", 0},
       {"stderr", "Ran 3 tests in 0.1s\nFAILED (failures=2)\nOK\n"}});
  require(fail_then_ok["tests"]["status"] == "failed" &&
              fail_then_ok["tests"]["failed"] == 2,
          "Standalone OK line reset failed unittest count");
  // Line truncation at 4096 bytes must back up to a valid UTF-8 boundary.
  string utf8_err = "a.cpp:1:1: error: ";
  utf8_err += string(4095 - utf8_err.size(), 'x');
  utf8_err += "\xc3\xa9tail\n";
  auto utf8_diag = diagnostics({{"code", 1}, {"stderr", utf8_err}});
  require(utf8_diag["partial"] == true &&
              utf8_diag["diagnostics"].size() == 1 &&
              valid_utf8(utf8_diag["diagnostics"][0]["message"].get<string>()),
          "Diagnostic line truncation split a UTF-8 character");
}
