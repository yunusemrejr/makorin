#include "actions.hpp"
#include "context.hpp"
#include "engine.hpp"
#include "progress.hpp"
#include "quality.hpp"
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
  {
    ProgressWatch budget;
    expect(!budget.observe("mcp_call", {{"error", "tab in use"}},
                           {{"status", "failed"}}),
           "failed tool was counted as fresh evidence");
    budget.finish(false, false, 0, 0, {{"estimated_usd", .035}});
    auto stalled = budget.finish(false, false, 0, 0, {{"cost", .01}});
    expect(stalled.at("reported_usd") == .01 &&
               stalled.at("estimated_usd") == .035 &&
               stalled.at("priced_rounds") == 2,
           "estimated rounds lost or counted as reported charges");
    ProgressWatch watch;
    Json usage = {{"input", 97}, {"output", 3}, {"cost", .012}};
    Json data = {{"stdout", "same"}, {"elapsed_ms", 7}};
    expect(watch.observe("shell", data, Json::object()),
           "first sample ignored");
    data["elapsed_ms"] = 10;
    expect(!watch.observe("shell", data, Json::object()),
           "latency became progress");
    for (int i = 0; i < 6; ++i)
      expect(watch.finish(false, true, 1, 0, usage).is_null(),
             "healthy wait marked stalled");
    expect(watch.finish(false, false, 1, 0, usage).is_null(),
           "early stall warning");
    auto signal = watch.finish(false, false, 1, 0, usage);
    expect(signal.at("reported_tokens") == 200 &&
               signal.at("priced_rounds") == 2 &&
               signal.at("reported_usd") == .024,
           "stalled interval accounting");
    expect(watch.finish(false, false, 1, 1, usage)["action"] ==
               "progress resumed",
           "newly satisfied requirement did not reset the detector");
    watch.finish(false, false, 1, 1, Json::object());
    expect(watch.finish(false, false, 1, 1, Json::object())
               .at("reported_usd")
               .is_null(),
           "unpriced calls reported as free");
    expect(watch.finish(true, false, 1, 1, usage)["action"] ==
               "progress resumed",
           "novel result did not reset stalled work");
  }
  {
    Json learned = Json::object();
    auto emit = [&](string type, Json data) {
      supervise(learned, {{"type", type}, {"data", data}});
    };
    emit("prompt", {{"text", "Debug an error"}});
    emit("assignment", {{"role", "worker-test"},
                        {"specialist", "skeptic"},
                        {"id", "counterexample"}});
    emit("request", {{"role", "worker-test"}, {"model", "local"}});
    emit("usage",
         {{"role", "worker-test"}, {"usage", {{"cost", .02}, {"input", 10}}}});
    emit("assignment_outcome", {{"role", "worker-test"},
                                {"status", "failed"},
                                {"error", "Antigravity failed (exit 130)"}});
    auto cancelled = learned.at("specialists").at("local").at("skeptic");
    expect(!cancelled.contains("samples") && cancelled["interruptions"] == 1 &&
               cancelled["reported_usd"] == .02 && cancelled["requests"] == 1,
           "interruption penalized the worker or discarded costs");
    for (int i = 0; i < 4; ++i) {
      emit("prompt", {{"text", "Debug an error"}});
      emit("routing", {{"server", "yuncontext"},
                       {"tool", "yuncontext"},
                       {"id", "history"},
                       {"stage", "retrieved"},
                       {"elapsed_ms", 2000}});
      emit("routing", {{"server", "yunwiki"},
                       {"tool", "yunwiki"},
                       {"id", "wiki"},
                       {"stage", "retrieved"},
                       {"elapsed_ms", 50}});
      emit("tool", {{"id", "opened"},
                    {"tool", "mcp_call"},
                    {"role", "main"},
                    {"basis",
                     {{"source", "yunwiki"},
                      {"operation", "yunwiki"},
                      {"status", "ok"}}}});
      emit("turn_outcome", {{"status", "complete"}});
    }
    auto rates = learned.at("prefetch").front();
    expect(rates.at("yunwiki/yunwiki").at("successes") == 4 &&
               rates.at("yuncontext/yuncontext").at("successes") == 0,
           "uncited retrieval received credit for returning");
    auto plan = route_plan("Debug an error", Json::object(), true, rates);
    expect(plan.front().at("server") == "yunwiki" &&
               route_plan("hello", Json::object(), true, rates).empty(),
           "prior useful retrieval did not reorder eligible sources");
    emit("prompt", {{"text", "Debug an error"}});
    emit("routing", {{"server", "yunwiki"},
                     {"tool", "yunwiki"},
                     {"id", "bad"},
                     {"stage", "failed"},
                     {"elapsed_ms", 50}});
    emit("turn_outcome", {{"status", "complete"}});
    auto after = learned.at("prefetch").front().at("yunwiki/yunwiki");
    expect(after["samples"] == 5 && after["successes"] == 4,
           "failed prediction credited");
    for (int i = 0; i < 2; ++i) {
      emit("prompt", {{"text", "Debug an error"}});
      emit("routing", {{"server", "yunwiki"},
                       {"tool", "yunwiki"},
                       {"id", "bad"},
                       {"stage", "failed"}});
      emit("turn_outcome", {{"status", "complete"}});
    }
    auto deferred = [&] {
      auto order = route_plan("Debug an error", Json::object(), true,
                              learned.at("prefetch").front());
      return any_of(order.begin(), order.end(), [](auto &r) {
        return r["server"] == "yunwiki" && r.value("defer", false);
      });
    };
    expect(deferred(), "three consecutive lookup failures did not defer");
    emit("routing", {{"stage", "deferred"}, {"route", "yunwiki/yunwiki"}});
    expect(!deferred() &&
               learned["prefetch"].front()["yunwiki/yunwiki"]["samples"] == 7,
           "deferred lookup became a call or permanently disabled a source");
  }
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
  auto paired = cache_stats({{"by_model", {{"x", {{"main", {
      {"cache_input", 300}, {"cache_hits", 275}, {"cache_incomplete", 1},
      {"input", 800}}}, {"review", {{"cache_incomplete", 1}}}}}}}});
  expect(paired.at(0)["uncached_tokens"] == 25 &&
             paired.at(1)["uncached_tokens"].is_null(),
         "unpaired usage was counted as uncached input");
  auto m = Json::array({{{"role", "system"}, {"content", "rules"}}});
  for (size_t i = 1; i <= 50; ++i)
    m.push_back(
        {{"role", "user"},
         {"content", i == 25 ? "Correction: retain important middle requirement"
                             : to_string(i) + string(410, 'x')}});
  expect(useful_context(m, m.size(), 500).find("middle requirement") !=
             string::npos,
         "weighted compaction lost correction");
  expect(requirements(
             "Update the comparison list. Which offers fit? Reorder "
             "the entries in the HTML by average score.")[0]["deliverable"] ==
             "implement",
         "HTML update was treated as a prose answer");
  expect(requirements("Explain how to update the HTML")[0]["deliverable"] !=
                 "implement" &&
             requirements("Write an HTML snippet in your reply without "
                          "editing files")[0]["deliverable"] == "answer",
         "an explanation or inline example required a workspace edit");
  expect(offline_research("Can you PLEASE STOP SEARCHING MORE and apply "
                          "your changes to the HTML?") &&
             offline_research("No more research. Finish the update.") &&
             !offline_research("Don't stop searching for sources.") &&
             !offline_research("How do I stop searching on the website?") &&
             !offline_research("Stop searching. You may now browse."),
         "search stop, negation or later grant ignored");
  auto combined = research_policy("Stop searching and work offline.", {});
  expect(combined.offline && combined.stopped &&
             research_policy("Do not search the web.", {}).offline &&
             !research_policy("Stop searching.", {}).offline,
         "a search stop masked an offline restriction or added one");
  {
    Json held = Json::object();
    auto note = [&](const string &type, Json data) {
      supervise(held, {{"type", type}, {"data", std::move(data)}});
    };
    const string original =
        "Update the laptop list in the HTML by average score.";
    note("prompt",
         {{"text", original}, {"goal", true}, {"goal_start", true}});
    note("steering_applied",
         {{"text", "for the love of god can you PLEASE STOP SEARCHING MORE "
                   "and apply your stuff to the html and stop?"}});
    expect(held["research_stopped"] == true, "stop phrase was not stored");
    auto calls = held.value("research_calls", 0);
    note("tool", {{"id", "h1"},
                  {"role", "main"},
                  {"tool", "history"},
                  {"basis", {{"status", "ok"}}}});
    note("tool", {{"id", "b1"},
                  {"role", "worker-a"},
                  {"tool", "mcp_call"},
                  {"basis",
                   {{"status", "ok"},
                    {"source", "yunuschrome"},
                    {"operation", "chrome"},
                    {"action", "eval"}}}});
    expect(held["research_calls"] == calls + 2,
           "history and a worker browser call did not share one count");
    note("tool", {{"id", "s1"},
                  {"role", "main"},
                  {"tool", "shell"},
                  {"basis", {{"status", "failed"}}}});
    note("tool", {{"id", "r1"},
                  {"role", "main"},
                  {"tool", "resolve"},
                  {"basis", {{"status", "ok"}}}});
    note("prompt", {{"text", original},
                    {"goal", true},
                    {"goal_start", false},
                    {"retry", true}});
    expect(held["research_stopped"] == true &&
               held["research_calls"] == calls + 2,
           "replaying the original goal cleared the stop or the count");
    note("prompt", {{"text", "JUST FRICKING APPLY"},
                    {"goal", true},
                    {"goal_start", false}});
    expect(held["research_stopped"] == true,
           "JUST FRICKING APPLY cleared the search stop");
    note("assignment", {{"role", "worker-a"},
                        {"id", "asus"},
                        {"task", "Find ASUS prices on Akakce"},
                        {"model", "m"},
                        {"specialist", "investigator"}});
    note("assignment_outcome",
         {{"role", "worker-a"},
          {"id", "asus"},
          {"required", true},
          {"status", "failed"},
          {"error", "Round limit reached (16). unresolved failed operations. "
                    "deliverable not written"}});
    expect(!blocked_worker_reason(held, "asus", "Find ASUS prices on Akakce")
                .empty(),
           "a required worker could be started again after the same failure");
    expect(!working_language_rejected(
               "Compute from /tmp/seçenekleri/fiyatları/data.js and report counts") &&
               !working_language_rejected("Read (./çalışma/ürün.js)") &&
               working_language_rejected("Read /tmp/ürün.js, listeyi güncelle") &&
               working_language_rejected("Listeyi sırala /tmp/ürün.js"),
           "localized paths must not determine the language of a handoff");
    expect(working_language_rejected(
               "Listeyi g\u00fcncelle ve fiyatlar\u0131 s\u0131rala") &&
               working_language_rejected("Don't g\u00fcncelle the list") &&
               !working_language_rejected(
                   "Set the title to \"37 Stokta g\u00fcncelle\"") &&
               !working_language_rejected("Save the requested ranking"),
           "Turkish instruction was accepted or quoted page text was rejected");
    expect(research_observation(
               "mcp_call",
               {{"server", "yunuschrome"},
                {"tool", "chrome"},
                {"args", {{"action", "eval"}}}}) &&
               research_observation(
                   "mcp_call",
                   {{"server", "yunuschrome"},
                    {"tool", "chrome"},
                    {"args", {{"action", "open"}}}}) &&
               research_observation(
                   "mcp_call",
                   {{"server", "yunuschrome"},
                    {"tool", "chrome"},
                    {"args", {{"action", "go"}}}}) &&
               !research_observation("read", {{"path", "index.html"}}),
           "browser actions were not treated as research");
    expect(persistence_probe("probe_persist.txt") &&
               persistence_probe("assets/images/models/test.txt") &&
               persistence_probe("verify_regression.js") &&
               !persistence_probe("index.html") &&
               !persistence_probe("health_probe.cpp") &&
               !persistence_probe("src/probe.cpp"),
           "probe paths were not recognized");
    note("steering_applied", {{"text", "you spent so much already"}});
    expect(held["spend_stopped"] == true, "a spend objection was ignored");
    note("steering_applied", {{"text", "you may spend"}});
    expect(held["spend_stopped"] == false, "permission to spend was ignored");
  }
  {
    Json held = Json::object();
    auto note = [&](const string &type, Json data) {
      supervise(held, {{"type", type}, {"data", std::move(data)}});
    };
    const string original =
        "Update index.html. You may now browse for prices.";
    note("prompt",
         {{"text", original}, {"goal", true}, {"goal_start", true}});
    note("steering_applied",
         {{"text", "PLEASE STOP SEARCHING MORE and apply the HTML"}});
    expect(held["research_stopped"] == true,
           "stop before a granting replay was not stored");
    note("prompt", {{"text", original},
                    {"goal", true},
                    {"goal_start", false},
                    {"retry", true}});
    expect(held["research_stopped"] == true,
           "retry of a goal that grants browsing cleared the search stop");
    note("steering_applied", {{"text", "you may now browse"}});
    expect(held["research_stopped"] == false,
           "you may now browse did not lift the search stop");
  }
  Json restrictions = Json::object();
  auto instruct = [&](const string &kind, const Json &data) {
    supervise(restrictions, {{"type", kind}, {"data", data}});
  };
  instruct("prompt",
           {{"text", "Work offline."}, {"goal", true}, {"goal_start", true}});
  instruct(
      "prompt",
      {{"text", "Check references."}, {"goal", true}, {"goal_start", false}});
  expect(restrictions["offline_research"] == true,
         "Goal follow-up lost offline constraint");
  instruct("steering_applied", {{"text", "You may now use the web."}});
  expect(restrictions["offline_research"] == false &&
             !offline_research("Work offline.\n\nYou may now use the web.") &&
             offline_research(
                 "Work offline.\nDo not say you may now use the web."),
         "Research policy lost an explicit correction");
  auto source = tool_basis(
      "mcp_call",
      {{"server", "yunuschrome"},
       {"tool", "chrome"},
       {"args",
        {{"action", "open"}, {"url", "https://example.org/private?secret=1"}}}},
      {}, {}, {{"status", "ok"}});
  expect(source.at("action") == "open" &&
             source.at("requested_origin") == "https://example.org" &&
             source.dump().find("private") == string::npos,
         "Review must separate requested origin from private paths");
  auto app = route_plan("Build an app", Json::object(), true);
  for (auto source :
       {"yuncontext", "yunskills", "yuncomponents", "yunpowers", "yunusnotes"})
    expect(any_of(app.begin(), app.end(),
                  [&](auto &r) { return r["server"] == source; }),
           "Fresh application work missed a relevant source");
  expect(
      offline_research("Work offline. Redesign our website.") &&
          !offline_research("Fix offline mode. Check the website.") &&
          route_plan("Check the active tab", Json::object(), true)
                  .dump()
                  .find("yunuschrome") != string::npos &&
          route_plan("Do not browse. Check the website.", Json::object(), true)
                  .dump()
                  .find("yunuschrome") == string::npos,
      "Browser routing lost the research boundary");
  expect(route_plan("hello", Json::object(), true).empty(),
         "greeting incurred discovery");
  auto routes = dump(
      route_plan("review git changes and debug browser rendering standards",
                 Json::object(), true));
  for (auto name : {"yuncontext", "yunwiki", "yunskills", "yunusnotes",
                    "yunuschrome", "git"})
    expect(routes.find(name) != string::npos,
           "missing native retrieval trigger");
  for (const auto &request : {"Fix bugs in the project and update github",
                              "Investigate crashes and deliver with gh",
                              "Debug a crash and commit changes"}) {
    auto planned = route_plan(request, Json::object(), true);
    for (const auto &name :
         {"yuncontext", "yunwiki", "yunskills", "yunpowers", "git"})
      expect(any_of(planned.begin(), planned.end(),
                    [&](const auto &item) {
                      return item["server"] == name || item["tool"] == name;
                    }),
             "plural failure or delivery context lost a relevant route");
  }
  expect(route_plan("Tell me about ladybugs", Json::object(), true).empty() &&
             route_plan("Hello again", Json::object(), true).empty(),
         "substring triggered unrelated discovery");
  {
    auto scripts = route_plan("Write a script to compare files a and b",
                              Json::object(), true);
    expect(any_of(scripts.begin(), scripts.end(),
                  [](const auto &item) {
                    return item["server"] == "yunreadyuse" &&
                           item["action"] == "search" &&
                           item["topic"] == "compare files";
                  }),
           "one-off script request missed the script catalog");
    expect(dump(app).find("yunreadyuse") == string::npos,
           "unrelated work searched the script catalog");
  }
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
  for (auto command : {"tsc --noEmit", "go vet ./...", "cargo clippy",
                       "cargo check", "make check", "make -s check",
                       "npm run lint", "pnpm check", "ruff check src",
                       "node --check app.js", "python3 -m py_compile app.py"})
    expect(check_level(command) == "structural",
           "static analysis counted as a test suite");
  for (auto spoof : {"echo check", "cat lint", "ls check", "echo lint",
                     "python3 -m foo check"})
    expect(check_level(spoof) == "unknown",
           "non-runner command spoofed structural check level");
  expect(requirements(
             "Fix parser.cpp without changing the API")[0]["deliverable"] ==
             "implement",
         "constraint hid requested edit");
  expect(requirements("Do not fix parser.cpp")[0]["deliverable"] != "implement",
         "negated fix was required");
  for (auto request :
       {"Work offline. Refactor this C++20 snippet. Return the replacement "
        "source in your answer, without editing files.",
        "Refactor this C++ snippet.\nReturn the replacement source in your "
        "answer, without editing files.",
        "Fix this code in your reply. Do not change any files."})
    expect(requirements(request)[0]["deliverable"] == "answer",
           "inline source required a workspace change");
  for (auto request :
       {"Refactor src/main.cpp without editing tests",
        "Modify main.cpp and include the code in your answer",
        "Refactor the Makefile on disk, then describe in your answer a "
        "verification method that works without editing files.",
        "Fix Dockerfile and return a summary in your answer, without editing "
        "files.",
        "Refactor this snippet in parser.cpp in your reply, without editing "
        "files.",
        "Fix the function in your reply without editing files in vendor",
        "Fix the code and mention the tests in your answer"})
    expect(requirements(request)[0]["deliverable"] == "implement",
           "an answer constraint hid a requested edit");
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
  record("prompt", {{"text", "Update the list in the HTML using ratings.csv"}});
  expect(view["requirements"][0].value("artifact", "") == "html",
         "input data mistaken for the page being edited");
  auto observe = [&](string role, string tool, Json basis) {
    record("tool", {{"id", random_id(4)},
                    {"role", role},
                    {"tool", tool},
                    {"basis", basis}});
  };
  observe("main", "shell", {{"status", "failed"}});
  for (int n = 0; n < 16; ++n)
    observe(n % 2 ? "main" : "worker-test", "mcp_call",
            {{"source", "yunuschrome"},
             {"operation", "chrome"},
             {"action", n % 2 ? "eval" : "open"},
             {"status", "ok"}});
  expect(view["edit_focus"] == true && view["research_calls"] == 16,
         "a failure or worker lookup bypassed the shared research guard");
  observe("main", "shell",
          {{"status", "ok"}, {"applied", Json::array({"probe.txt"})}});
  expect(view["edit_focus"] == true && !completion_gap(view, "Done").empty(),
         "unrelated generated file counted as requested HTML");
  observe("worker-test", "edit",
          {{"status", "ok"}, {"applied", Json::array({"public/home.html"})}});
  expect(view["edit_focus"] == false && !completion_gap(view, "Done").empty(),
         "saved page did not reopen checks or verified itself");
  record("prompt", {{"text", "Update the HTML rendered by our PHP template"}});
  expect(implementation_target(view["requirements"][0], "views/home.php"),
         "generated HTML required an unrelated static file");
  for (auto status : {"partial", "failed"})
    observe("main", "parallel", {{"status", status}});
  expect(view["edit_focus"] == true, "failed batches permitted another survey");
  record("prompt", {{"text", "Summarize these sources"}});
  for (int n = 0; n < 35; ++n)
    observe("main", "web_search", {{"status", "ok"}});
  expect(view["edit_focus"] == false, "research alone required an edit");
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
                 completion_gap(view, "Done").find("No verified change for R2") !=
                     string::npos,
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
  for (auto request :
       {"Fix bugs in the project. When done update locally and on github repo",
        "Fix the repo and update local and gh repo",
        "fix all bugs and apply locally and on ghrepo",
        "fix this and apply locally and gh repo",
        "Update parser.cpp and push to origin"}) {
    record("prompt", {{"text", request}});
    expect(view["requirements"].size() == 2 &&
               view["requirements"][0]["deliverable"] == "implement" &&
               view["requirements"][1]["deliverable"] == "deliver" &&
               view["requirements"][1]["depends_on"] == Json::array({"R1"}),
           "GitHub delivery missing from a combined request");
    record("tool", {{"id", "verify"},
                    {"role", "main"},
                    {"tool", "git"},
                    {"basis",
                     {{"tool", "git"},
                      {"view", "verify"},
                      {"status", "ok"},
                      {"verified", false}}}});
    expect(!completion_gap(view, "Blocked: pushing to GitHub.").empty(),
           "Git verification was treated as a push");
  }
  for (auto text :
       {"Explain how to update the GitHub repo", "Do not push to GitHub",
        "Fix parser.cpp without updating GitHub", "Review GitHub issues",
        "Apply the GitHub Actions workflow", "Apply locally without GitHub",
        "Apply GitHub API settings", "Update GitHub Actions",
        "Update the GitHub integration"}) {
    for (auto &row : requirements(text))
      expect(row["deliverable"] != "deliver", "invented a GitHub delivery");
  }
  record("prompt",
         {{"text", "Apply locally and on ghrepo without touching docs"}});
  delivery("push", "github");
  expect(view["requirements"][0]["status"] == "delivered",
         "an exclusion hid the confirmed GitHub delivery");
  record("prompt", {{"text", "Push to GitHub"}});
  for (bool matches : {false, true}) {
    auto basis = tool_basis("git", {{"view", "publish"}}, nullptr,
                            {{"published", true},
                             {"head_matches", matches},
                             {"worktree_clean", false},
                             {"verified", false}},
                            {{"status", "ok"}});
    record("tool", {{"id", random_id(4)},
                    {"role", "main"},
                    {"tool", "git"},
                    {"basis", basis}});
    expect(completion_gap(view, "I published to GitHub.").empty() == matches,
           "Git delivery requires confirmation of the remote head");
  }
  record(
      "tool",
      {{"id", "edit-again"},
       {"role", "main"},
       {"tool", "edit"},
       {"basis", {{"status", "ok"}, {"applied", Json::array({"later.cpp"})}}}});
  expect(!completion_gap(view, "I pushed to GitHub.").empty(),
         "a later edit kept stale GitHub delivery credit");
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
    if (string(id) == "after") {
      record("steering_applied", {{"text", "Recheck only"}});
      expect(!view.at("checks_ok").get<bool>() &&
                 view["checks"]["before"]["passed"] == false &&
                 view["retrieval"].back()["stage"] == "used" &&
                 view["receipts"].back()["tested"] == false,
             "correction retained earlier proof or verified source credit");
    }
    expect(view["requirements"][0]["status"] == "implemented",
           "steering erased existing implementation");
    record(
        "check",
        {{"id", id}, {"passed", true}, {"scope", Json::array({"parser.cpp"})}});
    record("tool",
           {{"id", id},
            {"role", "main"},
            {"tool", "shell"},
            {"basis", {{"status", "ok"}, {"exit", 0}, {"tested", true}}}});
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
  {
    Json servers = Json::object();
    for (auto name : {"yuncontext", "yunwiki", "yunskills", "yunpowers"}) {
      auto &server = servers[name];
      server = {{"command", "/proc/self/exe"},
                {"args", Json::array({"--fixture-mcp"})},
                {"env",
                 {{"MCP_FIXTURE_MODE", "retrieval"},
                  {"MCP_TEST", "fixture guidance"}}}};
      if (string(name) == "yunskills")
        server["read_actions"]["skills"] = Json::array({"suggest"});
      else
        server["read_tools"] = Json::array({name});
    }
    Json cfg = {{"mcp", servers}};
    Mcp client(servers);
    fs::create_directories(root / ".agents/skills/fixture-explainer");
    save(root / ".agents/skills/fixture-explainer/SKILL.md",
         "private fixture content");
    fs::create_directories(root / ".agents/skills/fixture-browser");
    save(root / ".agents/skills/fixture-browser/SKILL.md", "browser fixture");
    {
      Journal direct_j(state, "", root);
      auto found = route_retrieval(cfg, root, direct_j, client,
                                   "Please use $fixture-explainer");
      expect(found.size() == 1 &&
                 found[0]["local_skills"][0]["name"] == "fixture-explainer" &&
                 found[0]["local_skills"][0]["tool"] == "skills" &&
                 found[0]["local_skills"][0]["arguments"]["name"] ==
                     "fixture-explainer" &&
                 dump(found).find("private fixture content") == string::npos,
             "direct installed skill was not operationally discoverable");
      expect(route_retrieval(cfg, root, direct_j, client,
                             "Don't use the fixture-explainer skill")
                 .empty(),
             "explicit skill opt-out was ignored");
      expect(route_retrieval(cfg, root, direct_j, client,
                             "Don't use $fixture-explainer")
                 .empty(),
             "tagged skill opt-out was ignored");
      expect(route_retrieval(cfg, root, direct_j, client,
                             "Please use $fixture-explainer-missing")
                 .empty(),
             "partial or absent skill was suggested");
      auto has_direct = [](const Json &rows, const string &name) {
        for (const auto &row : rows)
          if (row.contains("local_skills"))
            for (const auto &skill : row["local_skills"])
              if (skill.value("name", "") == name)
                return true;
        return false;
      };
      auto unrelated =
          route_retrieval(cfg, root, direct_j, client,
                          "Do not modify files; use $fixture-explainer.");
      expect(has_direct(unrelated, "fixture-explainer"),
             "unrelated negation suppressed a requested skill");
      auto mixed_skills =
          route_retrieval(cfg, root, direct_j, client,
                          "Use $fixture-explainer, skip $fixture-browser.");
      expect(has_direct(mixed_skills, "fixture-explainer") &&
                 !has_direct(mixed_skills, "fixture-browser"),
             "named skill exclusion suppressed another skill");
      for (const auto &row : mixed_skills)
        if (row.contains("available"))
          for (const auto &name : row["available"])
            expect(name != "fixture-browser", "excluded skill was recommended");
      auto global_exclusion =
          route_retrieval(cfg, root, direct_j, client,
                          "Without skills, use $fixture-explainer.");
      expect(!has_direct(global_exclusion, "fixture-explainer"),
             "global skill exclusion was ignored");
      cfg["auto_retrieval"] = false;
      expect(route_retrieval(cfg, root, direct_j, client,
                             "Please use $fixture-explainer")
                 .empty(),
             "global retrieval opt-out was ignored");
      cfg.erase("auto_retrieval");
    }
    string request = "Investigate crashes and fix bugs in MCP";
    string sid;
    {
      Journal j(state, "", root);
      sid = j.id;
      j.event("prompt", {{"id", "initial"}, {"text", request}});
      auto found = route_retrieval(cfg, root, j, client, request);
      expect(count_if(found.begin(), found.end(),
                      [](const Json &row) {
                        return row.contains("receipt") &&
                               row.contains("followup") &&
                               row.at("excerpt").get<string>().find(
                                   "fixture guidance") != string::npos;
                      }) == 4,
             "default retrieval starved a relevant service");
    }
    Journal j(state, sid, root);
    j.event("prompt", {{"id", "initial"}, {"text", request}, {"retry", true}});
    cfg["retrieval_limit"] = 1;
    cfg["mcp"]["yunskills"].erase("read_actions");
    auto prior = route_retrieval(cfg, root, j, client, request);
    expect(count_if(prior.begin(), prior.end(),
                    [](const Json &row) {
                      return row.value("reused", false);
                    }) == 3 &&
               j.dashboard()["yun"]["yunwiki"] == 1 &&
               dump(prior).find("native/mcp_list") != string::npos,
           "retry repeated lookups or reused a revoked source");
    j.event("prompt", {{"id", "other"}, {"text", request}, {"retry", true}});
    cfg["retrieval_limit"] = 1;
    auto limited = route_retrieval(cfg, root, j, client, request);
    expect(count_if(limited.begin(), limited.end(),
                    [](const Json &row) {
                      return row.contains("receipt") &&
                             !row.value("reused", false);
                    }) == 1 &&
               dump(limited).find("reused") == string::npos,
           "retry crossed requests or ignored its lookup cap");
    cfg["retrieval_limit"] = 5;
    cfg["mcp"] = servers;
    string mixed = "Fix a codebase regression and review project rules for MCP integration";
    j.event("prompt", {{"id", "mixed"}, {"text", mixed}});
    auto sources = route_retrieval(cfg, root, j, client, mixed);
    expect(count_if(sources.begin(), sources.end(), [](const Json &row) {
             return row.value("source", "").starts_with("yun");
           }) == 4, "native scans crowded out debugging guidance");
    cfg["retrieval_limit"] = 0;
    expect(route_retrieval(cfg, root, j, client, request).empty(),
           "zero retrieval cap allowed lookups");
  }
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

  // Regression: offline negation, non-goal offline persistence, combined GitHub
  // dependency deduplication, multi-target exclusions, and ProgressWatch bounds.
  expect(!offline_research("Do not work offline. Search the web.") &&
             !offline_research("Work offline.\n\nDo not work offline."),
         "negated offline instruction falsely enabled offline mode");
  {
    Journal j(state, "", root);
    j.event("prompt", {{"id", "p1"}, {"text", "Work offline. Inspect src/a.cpp"}});
    expect(j.insights("offline_research") == true,
           "turn 1 offline policy not recorded");
    j.event("prompt", {{"id", "p2"}, {"text", "Now check src/b.cpp"}});
    expect(j.insights("offline_research") == true,
           "non-goal follow-up dropped offline policy");
    j.event("prompt", {{"id", "p3"}, {"text", "Work online now."}});
    expect(j.insights("offline_research") == false,
           "explicit online grant did not clear offline policy");
  }
  {
    auto reqs =
        requirements("Fix src/a.cpp.\nPatch src/b.cpp and push to GitHub");
    expect(reqs.size() == 3 && reqs.back()["operation"] == "push" &&
               reqs.back()["depends_on"] == Json::array({"R1", "R2"}),
           "combined GitHub requirement missing or duplicated depends_on");
  }
  {
    ProgressWatch w;
    expect(w.observe("ab", "c", {{"classification", "observed"}}) &&
               w.observe("a", "bc", {{"classification", "observed"}}),
           "ProgressWatch fingerprint collided across tool/payload boundary");
    Json bad_usage = {{"input", 10}, {"output", 5},
                      {"cost", -1.0}};
    expect(w.finish(false, false, 0, 0, bad_usage).is_null(),
           "unexpected stall on round 1");
    auto r2 = w.finish(false, false, 0, 0,
                       {{"input", 10},
                        {"output", 5},
                        {"cost", numeric_limits<double>::quiet_NaN()}});
    expect(r2.is_object() && r2["action"] == "change approach" &&
               r2["priced_rounds"] == 0 && r2["reported_usd"].is_null(),
           "negative or NaN cost polluted ProgressWatch");
    for (int round = 3; round <= 9; ++round)
      (void)w.finish(false, false, 0, 0, Json::object());
    auto r10 = w.finish(false, false, 0, 0, Json::object());
    expect(r10.is_object() && r10["action"] == "reassess blockers" &&
               r10["rounds_without_new_evidence"] == 10,
           "ProgressWatch stopped nudging after quiet round 5");
  }
  {
    Journal j(state, "", root);
    Json cfg = {
        {"auto_retrieval", true},
        {"mcp",
         {{"yunwiki",
           {{"command", "/bin/true"},
            {"read_tools", Json::array({"yunwiki"})}}},
          {"yunskills",
           {{"command", "/bin/true"},
            {"read_actions",
             {{"skills", Json::array({"suggest"})}}}}}}}};
    Mcp client(cfg["mcp"]);
    auto res = route_retrieval(
        cfg, root, j, client,
        "Debug this bug, skip yunwiki and yunskills for this check");
    for (const auto &row : res) {
      auto src = row.value("source", "");
      expect(src != "yunwiki/yunwiki" && src != "yunskills/skills",
             "multi-target exclusion missed second server");
    }
    auto res2 = route_retrieval(
        cfg, root, j, client,
        "Debug this parser error without calling yunwiki and skip querying yunskills");
    for (const auto &row : res2) {
      auto src = row.value("source", "");
      expect(src != "yunwiki/yunwiki" && src != "yunskills/skills",
             "expanded verb exclusion missed yunwiki/yunskills");
    }
  }
  // Regression: offline_research clause scoping, inherited route_plan, and
  // sanitized public keyword topics.
  expect(offline_research("Work offline. Do not say you are not offline.") &&
             offline_research("Work offline, not offline-only.") &&
             !offline_research("Work offline. You may now browse the web.") &&
             offline_research(
                 "Work offline.\nDo not say you may now browse the web."),
         "offline_research clause negation/grant scoping failed");
  expect(route_plan("Check the active tab", Json::object(), true,
                    Json::object(), true)
                 .dump()
                 .find("yunuschrome") == string::npos,
         "route_plan ignored inherited offline flag");
  {
    auto kw = route_plan("Debug memory leak parser error", Json::object(), true);
    bool saw_kw = false;
    for (const auto &item : kw)
      if (item["server"] == "yunwiki")
        saw_kw = item["topic"].get<string>().find("memory") != string::npos &&
                 item["topic"].get<string>().find("leak") != string::npos;
    expect(saw_kw, "route_plan did not extract sanitized public keywords");
    auto sanitized =
        route_plan("Debug AcmeCorp ProjectZephyr https://example.com/secret src/a.cpp sk-ABCD1234",
                   Json::object(), true);
    for (const auto &item : sanitized) {
      auto t = item["topic"].get<string>();
      expect(t.find("acmecorp") == string::npos &&
                 t.find("projectzephyr") == string::npos &&
                 t.find("example") == string::npos &&
                 t.find("secret") == string::npos &&
                 t.find("src/") == string::npos &&
                 t.find("ABCD") == string::npos,
             "route_plan leaked private codename, URL, path, or secret into topic");
    }
  }

  // Local browser URLs, browser meta actions, research_calls, receipts, and
  // Spend::label() spacing.
  expect(is_local_browser_url("file:///a/index.html") &&
             is_local_browser_url("http://localhost:8080/p") &&
             is_local_browser_url("http://127.0.0.1/") &&
             is_local_browser_url("https://[::1]:8443/"),
         "is_local_browser_url rejected valid local URL");
  expect(!is_local_browser_url("https://localhost.evil.com/") &&
             !is_local_browser_url("http://localhost@evil.com/") &&
             !is_local_browser_url("https://127.0.0.1.evil.com/") &&
             !is_local_browser_url("https://example.com/"),
         "is_local_browser_url accepted non-local or spoofed URL");
  for (const char *meta : {"help", "status", "tabs", "close"})
    expect(is_browser_meta_action(meta),
           "is_browser_meta_action rejected meta action");
  for (const char *act : {"open", "eval", "go", "text", "click"})
    expect(!is_browser_meta_action(act),
           "is_browser_meta_action accepted non-meta action");
  auto chrome_call = [](const string &action, const string &url = "") {
    Json sub = {{"action", action}};
    if (!url.empty())
      sub["url"] = url;
    return Json{{"server", "yunuschrome"}, {"tool", "chrome"}, {"args", sub}};
  };
  for (const char *meta : {"tabs", "help", "status", "close"})
    expect(!research_observation("mcp_call", chrome_call(meta)),
           "research_observation flagged yunuschrome meta action");
  expect(!research_observation("mcp_call",
                               chrome_call("open", "file:///a/index.html")) &&
             !research_observation("mcp_call",
                                   chrome_call("open", "http://localhost:8080/p")),
         "research_observation flagged local yunuschrome URL");
  expect(research_observation("mcp_call",
                              chrome_call("open", "https://example.com/")) &&
             research_observation("mcp_call", chrome_call("eval")) &&
             research_observation("mcp_call", chrome_call("open")),
         "research_observation dropped external or un-anchored browser call");
  {
    auto db = tool_basis("directive", {{"name", "engineering"}}, Json::object(),
                         {{"ok", true}}, {{"status", "ok"}});
    expect(db.value("name", "") == "engineering",
           "tool_basis did not record directive name");
    auto lb = tool_basis("mcp_call",
                         chrome_call("open", "file:///a/index.html"),
                         Json::object(), {{"ok", true}}, {{"status", "ok"}});
    expect(lb.value("local_target", false) == true,
           "tool_basis did not mark local yunuschrome URL as local_target");
  }
  {
    Journal j(state, "", root);
    j.event("prompt", {{"id", "rc"}, {"text", "Fix app.js"}});
    auto before_rc = j.insights("research_calls").get<int>();
    j.event("tool", {{"id", "ws_fail"},
                     {"tool", "web_search"},
                     {"role", "main"},
                     {"basis", {{"status", "failed"}}}});
    j.event("tool", {{"id", "out1"},
                     {"tool", "output"},
                     {"role", "main"},
                     {"basis", {{"status", "ok"}}}});
    j.event("tool", {{"id", "sp1"},
                     {"tool", "read_spill"},
                     {"role", "main"},
                     {"basis", {{"status", "ok"}}}});
    j.event("tool", {{"id", "mc_local"},
                     {"tool", "mcp_call"},
                     {"role", "main"},
                     {"basis",
                      {{"status", "ok"},
                       {"source", "yunuschrome"},
                       {"operation", "chrome"},
                       {"action", "open"},
                       {"local_target", true}}}});
    expect(j.insights("research_calls").get<int>() == before_rc &&
               j.insights("recall_without_edit").get<int>() == 2,
           "non-research calls incremented research_calls or missed recall_without_edit");
    j.event("tool", {{"id", "ws_ok"},
                     {"tool", "web_search"},
                     {"role", "main"},
                     {"basis", {{"status", "ok"}}}});
    expect(j.insights("research_calls").get<int>() == before_rc + 1,
           "successful web_search did not increment research_calls");
    for (int k = 0; k < 60; ++k) {
      string rid = "r" + to_string(k);
      j.event("tool", {{"id", rid},
                       {"tool", "read"},
                       {"role", "main"},
                       {"basis", {{"status", "ok"}, {"path", "f.txt"}}}});
    }
    expect(j.insights("receipts").size() >= 60 &&
               j.insights("retrieval").size() >= 60,
           "receipts or retrieval truncated below 60 entries");
    // Spend::label() spacing: single space before "(1 subscription)".
    j.event("usage", {{"model", "chatgpt/default"},
                      {"role", "main"},
                      {"usage",
                       {{"input", 10}, {"output", 2}, {"cost", nullptr}}}});
    ProgressWatch pw;
    auto spend_note = pw.spending(j, Json::array(), Json::object(), 0, true);
    expect(spend_note.find("main (1 subscription)") != string::npos &&
               spend_note.find("main  (1 subscription)") == string::npos,
           ("Spend::label() spacing wrong: " + spend_note).c_str());
  }

  // guide_lookup alias/category suggestions for UI01 and UX01.
  {
    auto lookup_err = [](const string &q) {
      try {
        (void)guide_lookup(q);
        return string{};
      } catch (const invalid_argument &e) {
        return string(e.what());
      }
    };
    const auto ui01 = lookup_err("UI01");
    expect(ui01.find("UI01") != string::npos &&
               ui01.find("Closest Makorin aliases:") != string::npos &&
               ui01.find("V01") != string::npos &&
               ui01.find("W01") != string::npos &&
               ui01.find("Q05") != string::npos &&
               ui01.find("Valid prefixes:") != string::npos,
           ("guide_lookup(UI01) missing alias/category suggestions: " + ui01)
               .c_str());
    const auto ux01 = lookup_err("UX01");
    expect(ux01.find("UX01") != string::npos &&
               ux01.find("Closest Makorin aliases:") != string::npos &&
               ux01.find("P02") != string::npos &&
               ux01.find("A11") != string::npos &&
               ux01.find("D02") != string::npos &&
               ux01.find("Valid prefixes:") != string::npos,
           ("guide_lookup(UX01) missing alias/category suggestions: " + ux01)
               .c_str());
  }
}
