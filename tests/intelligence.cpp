#include "actions.hpp"
#include "context.hpp"
#include "engine.hpp"
#include "router.hpp"
#include "supervision.hpp"
#include <fstream>
#include <stdexcept>
#include <unistd.h>
namespace {
using namespace mk;
void expect(bool value, const char *reason) {
  if (!value)
    throw std::runtime_error(reason);
}
} // namespace
void test_intelligence() {
  using namespace mk;
  using namespace std;
  auto summary = prefix_change("one\ntwo", "one\nthree");
  expect(summary["first_difference"] == 5, "incorrect first differing byte");
  auto cached = receipt(
      {{"rates", {{"p/m", {{"input", 3.}, {"cached", 1.}, {"output", 5.}}}}}},
      "p/m", {{"input", 1000}, {"cached", 500}, {"cost", .1}});
  expect(cached.at("estimated_savings_usd") == .001,
         "cache savings ignored input rate difference");
  expect(cache_stats(
             {{"by_model", {{"x", {{"main", {{"cache_incomplete", 3}}}}}}}})
             .at(0)["hit_percent"]
             .is_null(),
         "missing cache telemetry became a miss");
  auto m = Json::array({{{"role", "system"}, {"content", "rules"}}});
  for (size_t i = 1; i <= 50; ++i)
    m.push_back(
        {{"role", "user"},
         {"content", i == 25 ? "Correction: retain important middle requirement"
                             : to_string(i) + string(410, 'x')}});
  expect(useful_context(m, m.size(), 500).find("middle requirement") !=
             string::npos,
         "weighted compaction lost correction");
  expect(route_plan("hello", Json::object(), true).empty(),
         "greeting incurred discovery");
  auto routes = dump(
      route_plan("review git changes and debug browser rendering standards",
                 Json::object(), true));
  for (auto name : {"yuncontext", "yunwiki", "yunskills", "yunusnotes",
                    "yunuschrome", "git"})
    expect(routes.find(name) != string::npos,
           "missing native retrieval trigger");
  Json rate = Json::object();
  for (int i = 0; i < 20; ++i)
    rate = update_signal(rate, true);
  expect(rate["posterior"] > .9 && rate["deteriorating"] == false,
         "posterior control failed");
  for (int i = 0; i < 5; ++i)
    rate = update_signal(rate, false);
  expect(rate["deteriorating"] == true && rate["change_point"] == true,
         "missed sustained failure");
  auto candidates = Json::array({{{"name", "cheap"}, {"cost", .01}},
                                 {{"name", "expensive"}, {"cost", 1.}}});
  expect(strategy(Json::object(), candidates).at(0)["name"] == "cheap",
         "equal evidence ignored cost");
  auto pasted = requirements("fix " + string(65536, 'x') + string(65536, ' ') +
                             "src/main.test.cpp without changing api.cpp");
  expect(pasted.size() == 1 && pasted[0]["deliverable"] == "implement" &&
             pasted[0]["targets"] == Json::array({"src/main.test.cpp"}),
         "large paste lost its downstream file target");
  auto r = requirements("Fix lib.cpp and run tests then push to github");
  expect(r.size() == 3 && r.at(0)["deliverable"] == "implement" &&
             r.at(1)["deliverable"] == "test" &&
             r.at(2)["depends_on"] == Json::array({"R1", "R2"}),
         "missing explicit demands");
  expect(check_level("test -s src.cpp") == "existence" &&
             check_level("g++ -fsyntax-only src.cpp") == "structural" &&
             check_level("pytest -q") == "functional",
         "check strength conflated");
  for (auto command : {"tsc --noEmit", "go vet ./...", "cargo clippy"})
    expect(check_level(command) == "structural",
           "static analysis counted as a test suite");
  expect(requirements(
             "Fix parser.cpp without changing the API")[0]["deliverable"] ==
             "implement",
         "constraint hid requested edit");
  expect(requirements("Do not fix parser.cpp")[0]["deliverable"] != "implement",
         "negated fix was required");
  expect(check_level("npm test --if-present") == "unknown",
         "optional absent script accepted");
  expect(
      requirements("Fix parser.cpp without changing api.cpp")[0]["targets"] ==
          Json::array({"parser.cpp"}),
      "constraint file became a required edit");
  auto exclusion = requirements("Do not edit api.cpp, build.gradle").at(0);
  expect(exclusion["targets"].empty() &&
             exclusion["deliverable"] != "implement" &&
             requirements("Inspect build.gradle")[0]["deliverable"] ==
                 "investigate",
         "filename interpreted as an action");
  for (auto instruction : {"Do not edit api.cpp, test.cpp but fix parser.cpp",
                           "Without changing api.cpp, update parser.cpp",
                           "Do not edit api.cpp, ui.cpp but fix parser.cpp"}) {
    auto row = requirements(instruction).at(0);
    expect(row["deliverable"] == "implement" &&
               row["targets"] == Json::array({"parser.cpp"}),
           "leading constraint erased the implementation demand");
  }
  {
    Json git_view = {{"requirements", Json::array()},
                     {"receipts", Json::array()}};
    string claim =
        "Not re-verified here: GitHub remote state and local git diff, since "
        "the shell runs in an offline overlay without .git";
    expect(completion_gap(git_view, claim).find("git view verify") !=
               string::npos,
           "offline shell mistaken for unavailable Git inspection");
    git_view["receipts"].push_back(
        tool_basis("git", {{"view", "verify"}}, Json::object(),
                   {{"verified", false}, {"remote_head", nullptr}},
                   {{"status", "failed"}}));
    expect(completion_gap(git_view, claim).empty() &&
               !git_view.at("receipts")[0].contains("delivered"),
           "actual Git lookup failure retried or mistaken for delivery");
  }
  Json view = Json::object();
  auto record = [&](string type, Json data) {
    supervise(view, {{"type", type}, {"data", data}});
  };
  record("prompt", {{"text", "Fix first.cpp\nFix second.cpp"}});
  for (string path : {"first.cpp", "second.cpp"}) {
    auto id = "check-" + path;
    record("tool",
           {{"id", "edit-" + path},
            {"role", "main"},
            {"tool", "edit"},
            {"basis", {{"status", "ok"}, {"applied", Json::array({path})}}}});
    if (path == "second.cpp")
      expect(view["requirements"][0]["status"] == "verified" &&
                 view["requirements"][0]["receipts"].size() == 2,
             "unrelated edit claimed the first file");
    record("check",
           {{"id", id}, {"passed", true}, {"scope", Json::array({path})}});
    record("tool", {{"id", id},
                    {"role", "main"},
                    {"tool", "shell"},
                    {"basis", {{"status", "ok"}, {"exit", 0}}}});
    if (path == "first.cpp")
      expect(view["requirements"][1]["status"] == "planned" &&
                 !completion_gap(view, "Done").empty(),
             "first file satisfied both requirements");
  }
  expect(completion_gap(view, "Done").empty(), "second file check was lost");
  record("steering_applied", {{"text", "Also add a test file and run tests"}});
  expect(view["requirements"].size() == 4 &&
             view["requirements"][0]["status"] == "implemented" &&
             view["requirements"][3]["depends_on"] ==
                 Json::array({"R1", "R2", "R3"}),
         "steering lost existing work or linked the wrong requirement");
  auto delivery = [&](string op, string target) {
    record("tool", {{"id", random_id(4)},
                    {"role", "main"},
                    {"tool", "mcp_call"},
                    {"basis",
                     {{"classification", "retrieved"},
                      {"status", "ok"},
                      {"delivered", true},
                      {"delivery_action", op},
                      {"destination", target}}}});
  };
  record("prompt", {{"text", "Push to GitHub and deploy to production"}});
  delivery("deploy", "production");
  expect(view["requirements"][1]["status"] != "delivered",
         "deployment preceded prerequisite");
  delivery("push", "github");
  delivery("deploy", "staging");
  expect(view["requirements"][0]["status"] == "delivered" &&
             view["requirements"][1]["status"] != "delivered",
         "cross-destination delivery accepted");
  delivery("deploy", "production");
  expect(completion_gap(view, "I deployed to production").empty(),
         "confirmed delivery rejected");
  expect(!completion_gap(view, "I uploaded to github").empty(),
         "unrelated external claim accepted");
  record("tool",
         {{"id", "later"},
          {"role", "main"},
          {"tool", "edit"},
          {"basis",
           {{"status", "ok"}, {"applied", Json::array({"parser.cpp"})}}}});
  expect(!completion_gap(view, "I deployed to production").empty() &&
             view["requirements"][1]["status"] != "delivered",
         "delivery of stale revision accepted");
  record("prompt", {{"text", "Fix parser.cpp and run tests"}});
  record("tool",
         {{"id", "early"},
          {"role", "main"},
          {"tool", "shell"},
          {"basis", {{"status", "ok"}, {"exit", 0}, {"tested", true}}}});
  expect(view["requirements"][1]["status"] != "verified",
         "test ran before required change");
  record("prompt", {{"text", "Fix parser.cpp without changing the API"}});
  record("routing", {{"id", "source"},
                     {"server", "yunwiki"},
                     {"tool", "yunwiki"},
                     {"stage", "retrieved"}});
  record("tool", {{"id", "edit"},
                  {"role", "main"},
                  {"tool", "edit"},
                  {"basis",
                   {{"status", "ok"},
                    {"uses", Json::array({"source"})},
                    {"applied", Json::array({"parser.cpp"})}}}});
  for (auto id : {"before", "after"}) {
    if (string(id) == "after")
      record("steering_applied", {{"text", "Recheck only"}});
    expect(view["requirements"][0]["status"] == "implemented",
           "steering erased existing implementation");
    record(
        "check",
        {{"id", id}, {"passed", true}, {"scope", Json::array({"parser.cpp"})}});
    record("tool", {{"id", id},
                    {"role", "main"},
                    {"tool", "shell"},
                    {"basis", {{"status", "ok"}, {"exit", 0}}}});
    expect(view["requirements"][0]["status"] == "verified",
           "could not recheck after steering");
  }
  record("turn_outcome", {{"status", "complete"}});
  expect(view["retrieval"].back()["stage"] == "verified_association",
         "cited source was not linked to verified work");
  char tmp[] = "/tmp/makorin-signals-XXXXXX";
  if (!mkdtemp(tmp))
    throw runtime_error("create signals fixture");
  fs::path root = tmp;
  struct Cleanup {
    fs::path root;
    ~Cleanup() {
      error_code ec;
      fs::remove_all(root, ec);
    }
  } cleanup{root};
  auto state = root / "state";
  private_dir(state);
  string id;
  string body = string(6000, 'a') + "ş";
  save(root / "file.txt", "original");
  {
    Journal j(state, "", root);
    id = j.id;
    retain_result(j, "first", body, false);
    retain_result(j, "second", body, true);
    j.event("prompt", {{"id", "spec"}, {"text", "inspect file.txt"}});
    auto stamp = workspace_stamp(root, "file.txt");
    j.event("tool", {{"id", "read1"},
                     {"tool", "read"},
                     {"role", "main"},
                     {"basis",
                      {{"status", "ok"},
                       {"classification", "observed"},
                       {"path", "file.txt"},
                       {"stamps", {{"file.txt", stamp}}}}}});
    j.event("claim", {{"id", "derived1"},
                      {"classification", "derived"},
                      {"text", "conclusion"},
                      {"sources", Json::array({"read1"})}});
    expect(j.knowledge(root, "conclusion").at(0)["classification"] == "derived",
           "valid inference lost its source");
    expect(j.insights("requirements")[0]["status"] == "verified",
           "read did not satisfy inspect request");
    expect(j.dashboard().contains("tools"), "session panel lost tools");
  }
  {
    Journal j(state, id, root);
    expect(fetch_result(j, "first") == body &&
               fetch_result(j, "second") == body,
           "cross-turn or deduplicated receipt missing");
    save(root / "file.txt", "new", true);
    auto facts = j.knowledge(root);
    expect(facts.size() == 2 && facts[0]["classification"] == "unknown" &&
               facts[1]["classification"] == "unknown",
           "stale derived claim survived restart");
    bool missing = false;
    try {
      fetch_result(j, "invalid");
    } catch (const exception &) {
      missing = true;
    }
    expect(missing, "unknown receipt returned content");
  }
}
