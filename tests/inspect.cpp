#include "inspect.hpp"
#include "state.hpp"
#include <chrono>
#include <stdexcept>
#include <unistd.h>
namespace {
void check(bool value, const char *message) {
  if (!value)
    throw std::runtime_error(message);
}
template <class F> void rejects(F f) {
  try {
    f();
  } catch (const std::exception &) {
    return;
  }
  throw std::runtime_error("inspection accepted unsafe input");
}
} // namespace
void test_inspect() {
  char pattern[] = "/tmp/makorin-inspect-XXXXXX";
  char *base = mkdtemp(pattern);
  if (!base)
    throw std::runtime_error("mkdtemp failed");
  mk::fs::path root(base);
  try {
    mk::save(root / "one.c", "static int helper(int x) { return x; }\nint "
                             "caller(void) { return helper(1); }\n");
    mk::save(root / "copy.c", "static int helper(int x) { return x; }\nint "
                              "caller(void) { return helper(1); }\n");
    mk::save(root / ".env", "private");
    mk::fs::create_symlink(".env", root / "link.c");
    // The first byte of ş lands exactly at the 500-byte preview limit.
    mk::save(root / "unicode.cpp",
             "check " + std::string(493, ' ') + "şekil\ncheck\n");
    mk::Json query = {{"op", "references"},
                      {"path", "unicode.cpp"},
                      {"symbol", "check"},
                      {"limit", 1}};
    auto first = mk::inspect_code(root, query);
    check(first.at("next_offset") == 1 && first.at("truncated") == true &&
              first.at("results").at(0).at("line") == 1 &&
              mk::valid_utf8(first.at("results").at(0).at("text")) &&
              mk::Json::parse(first.dump()) == first,
          "inspection split a UTF-8 character at the preview limit");
    query["offset"] = first.at("next_offset");
    auto last = mk::inspect_code(root, query);
    check(last.at("next_offset").is_null() && last.at("truncated") == false &&
              last.at("results").at(0).at("line") == 2,
          "inspection skipped a line after a clipped preview");
    auto read = mk::inspect_code(
        root, {{"op", "read"}, {"paths", {"one.c", "copy.c"}}, {"limit", 1}});
    check(read["results"].size() == 1 && read["truncated"] == true &&
              read["next_offset"] == 1,
          "batch pagination failed");
    check(mk::inspect_code(root, {{"op", "duplicates"},
                                  {"paths", {"one.c", "copy.c"}}})["results"]
                  .size() == 1,
          "duplicates missing");
    check(mk::inspect_code(root, {{"op", "references"},
                                  {"symbol", "helper"},
                                  {"paths", {"one.c"}}})["results"]
                  .size() == 2,
          "references missing");
    auto preview = mk::inspect_code(root, {{"op", "transform"},
                                           {"path", "one.c"},
                                           {"before", "helper(1)"},
                                           {"after", "helper(2)"}});
    check(preview["results"].size() == 1, "literal preview missing");
    rejects(
        [&] { mk::inspect_code(root, {{"op", "read"}, {"path", ".env"}}); });
    rejects(
        [&] { mk::inspect_code(root, {{"op", "read"}, {"path", "link.c"}}); });
    rejects([&] {
      mk::inspect_code(root, {{"op", "transform"},
                              {"path", "one.c"},
                              {"before", "helper"},
                              {"after", "x"}});
    });
    auto graph =
        mk::inspect_code(root, {{"op", "ast_calls"}, {"path", "one.c"}});
    check(graph["results"].size() == 1 &&
              graph["results"][0]["caller"] == "caller" &&
              graph["results"][0]["callee"] == "helper",
          "AST call graph incorrect");
    auto rename = mk::inspect_code(root, {{"op", "ast_transform"},
                                          {"path", "one.c"},
                                          {"symbol", "helper"},
                                          {"replacement", "compute"}});
    check(rename["results"].size() == 1 &&
              rename["results"][0]["occurrences"] == 2 &&
              rename["results"][0]["after"].get<std::string>().find(
                  "compute(1)") != std::string::npos,
          "AST rename preview incorrect");
    rejects([&] {
      mk::inspect_code(root, {{"op", "ast_transform"},
                              {"path", "one.c"},
                              {"symbol", "caller"},
                              {"replacement", "other"}});
    });
    check(mk::read_file(root / "one.c").find("helper(1)") != std::string::npos,
          "preview changed workspace");
    // Adversarial ReDoS regression: 12,000-byte repeated token line with no '{'.
    std::string hostile;
    hostile.reserve(12100);
    while (hostile.size() < 12000)
      hostile += "int a ";
    hostile += "\nstatic inline int real_symbol(int x) { return x; }\n";
    mk::save(root / "redos.cpp", hostile);
    auto t0 = std::chrono::steady_clock::now();
    auto syms =
        mk::inspect_code(root, {{"op", "symbols"}, {"path", "redos.cpp"}});
    auto elapsed = std::chrono::steady_clock::now() - t0;
    check(elapsed < std::chrono::seconds(1),
          "symbols scan took too long on adversarial line");
    check(syms["results"].size() == 1 &&
              syms["results"][0]["name"] == "real_symbol",
          "symbols scan missed real_symbol after adversarial line");
    // >10,000-byte line skipped before regex matching without stalling.
    std::string long_call = std::string(11000, ' ') + "skip_me()\nreal_call()\n";
    mk::save(root / "long_regex.cpp", long_call);
    auto t1 = std::chrono::steady_clock::now();
    auto long_callees = mk::inspect_code(
        root, {{"op", "callees"}, {"path", "long_regex.cpp"}});
    auto elapsed_call = std::chrono::steady_clock::now() - t1;
    check(elapsed_call < std::chrono::seconds(1),
          "callees scan took too long on >10,000-byte line");
    check(long_callees["results"].size() == 1 &&
              long_callees["results"][0]["name"] == "real_call" &&
              long_callees["results"][0]["line"] == 2,
          "callees scan did not skip >10,000-byte line");
    // Python file with 12,000-byte lines is reported once in skipped.
    std::string long_py = "x = '" + std::string(12000, 'a') + "'\n" +
                          "y = '" + std::string(12000, 'b') + "'\n" +
                          "def real_py_fn():\n    return 1\n";
    mk::save(root / "long_py.py", long_py);
    auto py_syms =
        mk::inspect_code(root, {{"op", "symbols"}, {"path", "long_py.py"}});
    check(py_syms.contains("skipped") && py_syms["skipped_files"] == 1 &&
              py_syms["skipped"][0].get<std::string>().find("long_py.py") !=
                  std::string::npos,
          "Python file with 12,000-byte line was not reported once in skipped");
    check(py_syms["results"].size() == 1 &&
              py_syms["results"][0]["name"] == "real_py_fn",
          "symbols scan missed real_py_fn after 12,000-byte line");
    // Missing/wrong-type argument validation throws invalid_argument.
    for (const mk::Json &bad : std::vector<mk::Json>{
             mk::Json::object(),
             {{"op", 123}},
             {{"op", "read"}, {"path", 42}},
             {{"op", "read"}, {"paths", {123}}},
             {{"op", "transform"}, {"path", "one.c"}, {"before", 1}, {"after", "x"}},
             {{"op", "references"}, {"path", "one.c"}, {"symbol", 99}}}) {
      bool invalid = false;
      try {
        (void)mk::inspect_code(root, bad);
      } catch (const std::invalid_argument &) {
        invalid = true;
      }
      check(invalid, "bad inspect input did not throw invalid_argument");
    }
    // Default walk prunes .git, node_modules, build, target; explicit paths allowed.
    mk::fs::create_directories(root / "node_modules");
    mk::save(root / "node_modules" / "skip.js", "function hidden() {}\n");
    mk::fs::create_directories(root / "build");
    mk::save(root / "build" / "gen.cpp", "int generated() { return 0; }\n");
    auto default_syms = mk::inspect_code(root, {{"op", "symbols"}});
    for (const auto &row : default_syms["results"]) {
      const auto p = row["path"].get<std::string>();
      check(!p.starts_with("node_modules/") && !p.starts_with("build/"),
            "default walk did not prune node_modules/build");
    }
    auto explicit_syms = mk::inspect_code(
        root, {{"op", "symbols"}, {"paths", {"build/gen.cpp"}}});
    check(explicit_syms["results"].size() == 1 &&
              explicit_syms["results"][0]["name"] == "generated",
          "explicit path inside build/ was pruned");
    // callees must return ALL calls on a single line.
    mk::save(root / "multi_call.c", "int f(void) { return foo(bar(1)); }\n");
    auto callees = mk::inspect_code(
        root, {{"op", "callees"}, {"path", "multi_call.c"}});
    bool saw_foo = false, saw_bar = false;
    for (const auto &row : callees["results"]) {
      if (row.value("name", "") == "foo")
        saw_foo = true;
      if (row.value("name", "") == "bar")
        saw_bar = true;
    }
    check(saw_foo && saw_bar, "callees missed multiple calls on one line");
    // One unreadable or minified file must not disable a workspace survey.
    mk::save(root / "bundle.js", "var survey_symbol;" + std::string(20000, 'x'));
    mk::save(root / "huge.js", std::string(1024 * 1024 + 1, 'y'));
    mk::save(root / "latin.py", "survey_symbol = '\xe9'\n");
    auto survey = mk::inspect_code(
        root, {{"op", "references"}, {"symbol", "survey_symbol"}});
    check(survey["results"].size() == 1 && survey["skipped_files"] == 2 &&
              survey["skipped"] == mk::Json::array({"huge.js", "bundle.js"}),
          "workspace survey failed on a generated file");
    rejects([&] {
      mk::inspect_code(root, {{"op", "references"},
                              {"symbol", "survey_symbol"},
                              {"path", "huge.js"}});
    });
    // ast with symbol uses -ast-dump-filter so headers stay under 128 KiB cap.
    mk::save(root / "with_header.c",
             "#include <stdio.h>\nint my_filtered_fn(int x) { return x; }\n");
    auto filtered_ast = mk::inspect_code(
        root, {{"op", "ast"},
               {"path", "with_header.c"},
               {"symbol", "my_filtered_fn"}});
    check(filtered_ast["results"].size() == 1 &&
              filtered_ast["results"][0]["name"] == "my_filtered_fn",
          "filtered AST lookup with <stdio.h> failed");
  } catch (...) {
    mk::fs::remove_all(root);
    throw;
  }
  mk::fs::remove_all(root);
}
