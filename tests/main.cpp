#include "actions.hpp"
#include "antigravity.hpp"
#include "state.hpp"
#include "terminal.hpp"
#include <fstream>
#include <iostream>
#include <sys/stat.h>
#include <unistd.h>
using namespace mk;
using namespace std;
void test_provider(), test_engine(), test_actions(), test_mcp(), test_index(),
    test_bridge(), test_web();
int fixture_cli(int, char **), fixture_mcp();
namespace {
void expect(bool v, const char *what) {
  if (!v)
    throw runtime_error(what);
}
template <class F> void rejects(F f) {
  try {
    f();
  } catch (const exception &) {
    return;
  }
  throw runtime_error("Expected rejection");
}
void journal() {
  string name = "/tmp/makorin-tests-XXXXXX";
  if (!mkdtemp(name.data()))
    throw runtime_error("mkdtemp failed");
  fs::path dir = name;
  struct Cleanup {
    fs::path p;
    ~Cleanup() {
      error_code e;
      fs::remove_all(p, e);
    }
  } temp{dir};
  string id;
  Json before;
  {
    Journal j(dir, "", dir);
    id = j.id;
    rejects([&] { Journal duplicate(dir, id, dir); });
    j.event("models", {{"model", "chatgpt/default"}});
    j.event(
        "usage",
        {{"model", "chatgpt/default"},
         {"role", "main"},
         {"usage",
          {{"input", 100}, {"cached", 70}, {"output", 5}, {"cost", nullptr}}}});
    j.event("models", {{"model", "ollama/local"}});
    j.event("usage",
            {{"model", "ollama/local"},
             {"role", "main"},
             {"usage",
              {{"input", 110}, {"cached", 55}, {"output", 10}, {"cost", 0}}}});
    j.event("checkpoint",
            {{"messages",
              Json::array({{{"role", "user"}, {"content", "older"}}})}});
    j.event("note",
            {{"text", "sk-abcdefghijklmnop"}, {"password", "fixture-only"}});
    j.event("prompt", {{"text", "keep pending"}, {"goal", true}});
    before = j.stats();
    expect(before["cached"] == 125 && before["rounds"] == 2 &&
               before["subscription_calls"] == 1 && before["cost_unknown"] == 1,
           "usage fold");
    expect(usage_table(before).find("ollama/local") != string::npos,
           "usage by model");
    j.export_log(dir / "copy");
    rejects([&] { j.export_log(dir / "copy"); });
    auto copy = read_file(dir / "copy");
    expect(copy.find("fixture-only") == string::npos &&
               copy.find("abcdefghijklmnop") == string::npos,
           "secret leak");
    struct stat st{};
    expect(stat((dir / "copy").c_str(), &st) == 0 && (st.st_mode & 077) == 0,
           "unsafe export");
    ofstream(j.path, ios::app) << "{\"torn";
  }
  {
    Journal resumed(dir, id, dir);
    expect(resumed.pending_goal && resumed.pending == "keep pending" &&
               resumed.history.at(0).at("content") == "older" &&
               resumed.models.at("model") == "ollama/local",
           "resume state");
    expect(resumed.stats() == before, "resume changed totals");
    expect(read_file(resumed.path).find("\"torn") == string::npos,
           "tail recovery");
  }
  rejects([&] { Journal mismatch(dir, id, dir / "other"); });
  rejects([&] { Journal escape(dir, "../untrusted", dir); });
}
void runtime() {
  auto x = run({"sh", "-c", "printf err >&2; cat; exit 7"}, string(140000, 'A'),
               3, 512);
  expect(x.code == 7 && x.out.size() == 512 && x.err.starts_with("err") &&
             x.err.find("truncated") != string::npos,
         "bounded pipe multiplexing");
  expect(redact("Bearer " + string(100000, 'A')) == "[redacted]",
         "long token redaction");
  expect(redact("task-scheduler=sk-abcdefghijklmnop") ==
             "task-scheduler=[redacted]",
         "redaction corrupted source");
  auto timeout = run({"sleep", "4"}, "", 1, 8);
  expect(timeout.code == 124, "timeout");
  expect(safe("\033[2J").front() != '\033', "terminal escape");
  auto agy = agy_response({{"status", "SUCCESS"},
                           {"response", R"({"text":"ok","calls":[]})"},
                           {"usage",
                            {{"input_tokens", 21},
                             {"cache_read_tokens", 5},
                             {"output_tokens", 1}}}});
  expect(agy["text"] == "ok" && agy["usage"]["cached"] == 5, "agy receipt");
  rejects([] { agy_response({{"status", "ERROR"}}); });
  expect(resources().at("disk_total_mib") > 0, "disk metrics");
}
} // namespace
int main(int argc, char **argv) {
  if (argc > 1 && std::string_view(argv[0]) == "/makorin-capture")
    return mk::capture_outputs(argc, argv);
  signal(SIGPIPE, SIG_IGN);
  if (argc > 1) {
    string mode = argv[1];
    if (mode == "--fixture-mcp")
      return fixture_mcp();
    return fixture_cli(argc, argv);
  }
  try {
    for (auto [name, fn] :
         vector<pair<string, void (*)()>>{{"journal", journal},
                                          {"runtime", runtime},
                                          {"providers", test_provider},
                                          {"engine", test_engine},
                                          {"actions", test_actions},
                                          {"mcp", test_mcp},
                                          {"index", test_index},
                                          {"bridge", test_bridge},
                                          {"web", test_web}}) {
      cout << name << flush;
      fn();
      cout << "  passed\n";
    }
  } catch (const exception &e) {
    cerr << "  FAILED  " << e.what() << "\n";
    return 1;
  }
}
