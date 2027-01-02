#include "router.hpp"
#include "catalog.hpp"
#include "engine.hpp"
#include "index.hpp"
#include "mcp.hpp"
#include "quality.hpp"
#include "ranking.hpp"
#include "repository.hpp"
#include "supervision.hpp"
#include <algorithm>
#include <cmath>
#include <regex>
#include <set>
#include <sstream>
namespace mk {
using namespace std;
ResearchPolicy research_policy(const string &text, ResearchPolicy prior) {
  static const regex policy(
      R"(\b(work offline|offline only|offline-only|without (?:the )?(?:internet|web)(?: access)?|no (?:internet|web (?:access|research|search))|(?:do not|don't|dont|never) (?:browse|search the web|use the internet)|use only local sources)\b)",
      regex::icase);
  // Bind a plain stop to an instruction, not e.g. "how do I stop searching?"
  static const regex stop_search(
      R"((?:^|\b(?:please|can you|could you|just) |, )(?:stop (?:searching|researching|browsing)|no more (?:search(?:es|ing)?|research|browsing)|(?:do not|don't|dont) (?:search|research)(?: any more| anymore)?)(?=$|[, ]+(?:and|more|now|please|the web|online|just|apply|edit|start|use|for|anymore|any more)\b))",
      regex::icase);
  static const regex negation_prefix(
      R"((?:^|[\s,:(])(?:do not|don't|dont|never|not|stop)\s+(?:work(?:ing)?\s+)?$)",
      regex::icase);
  // Only an explicit grant starting a sentence/clause supersedes a ban.
  static const regex grant(
      R"(^\s*(?:(?:correction:|ok,|okay,|actually,)\s*)?(?:you may (?:now )?(?:use the web|browse|search the web)|web research is (?:now )?allowed|work online|(?:do not|don't|dont|stop)\s+work(?:ing)?\s+offline)\b)",
      regex::icase);
  istringstream lines(text);
  for (string line; getline(lines, line);) {
    constexpr string_view prefix = follow_up_prefix;
    if (line.starts_with(prefix))
      line.erase(0, prefix.size());
    if (apply_followup(line))
      prior.stopped = true;
    size_t pos = 0;
    while (pos <= line.size()) {
      auto end = line.find_first_of(".!?;", pos);
      string clause =
          line.substr(pos, end == string::npos ? line.size() - pos : end - pos);
      clause = trim(clause);
      if (regex_search(clause, grant)) {
        prior = {};
      } else {
        if (regex_search(clause, stop_search))
          prior.stopped = true;
        for (sregex_iterator it(clause.begin(), clause.end(), policy), stop;
             it != stop; ++it) {
          string before = clause.substr(0, size_t((*it).position()));
          if (!regex_search(before, negation_prefix))
            prior.offline = true;
        }
      }
      if (end == string::npos)
        break;
      pos = end + 1;
    }
  }
  return prior;
}
bool offline_research(const string &text, bool inherited) {
  auto policy = research_policy(text, {inherited, false});
  return policy.offline || policy.stopped;
}
bool local_reference(const Json &cfg, const string &server) {
  static const set<string> local{"yuncontext", "yunwiki",       "yunskills",
                                 "yunusnotes", "yuncomponents", "yunpowers", "yunreadyuse"};
  return local.contains(server) && cfg.contains("mcp") &&
         cfg.at("mcp").contains(server) &&
         cfg.at("mcp").at(server).contains("command") &&
         !cfg.at("mcp").at(server).contains("url") &&
         (!cfg.contains("web_search") ||
          cfg.at("web_search").value("server", "") != server);
}
Json route_plan(const string &text, const Json &signals, bool entering,
                const Json &predictions, bool inherited) {
  string s = text;
  transform(s.begin(), s.end(), s.begin(),
            [](unsigned char c) { return tolower(c); });
  // Only curated public software-engineering terms or fixed category topics
  // leave the request. Private codenames, customer names, paths, URLs,
  // transcripts or secrets can never be forwarded.
  auto public_topic = [&](const string &fallback) {
    static const set<string> allowed{
        "accessibility", "agent",       "algorithm",   "animation",
        "ansi",          "api",         "architecture","async",
        "audio",         "auth",        "authentication","authorization",
        "backoff",       "benchmark",   "browser",     "bubblewrap",
        "budget",        "cache",       "caching",     "canvas",
        "cgroup",        "chart",       "checkpoint",  "clang",
        "cli",           "cmake",       "color",       "compaction",
        "compiler",      "concurrency", "container",   "contrast",
        "copywriting",   "cpp",         "crash",       "css",
        "database",      "deadlock",    "debugging",   "design",
        "desktop",       "dialog",      "docker",      "documentation",
        "embedding",     "encryption",  "error",       "focus",
        "form",          "fuzzing",     "gcc",         "git",
        "github",        "golang",      "graphql",     "grpc",
        "harness",       "html",        "http",        "https",
        "idempotency",   "index",       "javascript",  "journal",
        "keyboard",      "kubernetes",  "latency",     "layout",
        "leak",          "linux",       "llm",         "lock",
        "logging",       "mcp",         "memory",      "metrics",
        "migration",     "mock",        "modal",       "motion",
        "mutex",         "navigation",  "network",     "nextjs",
        "ninja",         "node",        "oauth",       "ocr",
        "overflow",      "parser",      "pdf",         "performance",
        "postgres",      "pricing",     "profiling",   "prompt",
        "property",      "pty",         "python",      "quota",
        "race",          "react",       "readme",      "refactor",
        "regression",    "replay",      "responsive",  "rest",
        "retry",         "routing",     "rust",        "sandbox",
        "schema",        "screenshot",  "search",      "seccomp",
        "security",      "semantic",    "seo",         "sql",
        "sqlite",        "sse",         "ssl",         "svelte",
        "svg",           "systemd",     "table",       "telemetry",
        "terminal",      "testing",     "thread",      "threads",
        "threejs",       "throughput",  "timeout",     "tls",
        "tracing",       "tui",         "typescript",  "typography",
        "unicode",       "vector",      "video",       "vue",
        "wasm",          "webgl",       "websocket"};
    vector<string> keywords;
    set<string> seen;
    string token;
    auto flush = [&] {
      if (allowed.contains(token) && seen.insert(token).second &&
          keywords.size() < 4)
        keywords.push_back(token);
      token.clear();
    };
    bool in_skip = false;
    for (unsigned char c : s) {
      if (c == '/' || c == '\\' || c == ':' || c == '@' || c == '$' ||
          c == '.' || c == '_' || c == '=' || c == '?') {
        in_skip = true;
        token.clear();
      } else if (isspace(c) || c == ',' || c == ';' || c == '(' || c == ')' ||
                 c == '[' || c == ']' || c == '"' || c == '\'' || c == '!') {
        if (!in_skip)
          flush();
        in_skip = false;
        token.clear();
      } else if (!in_skip) {
        if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-')
          token += char(c);
        else {
          in_skip = true;
          token.clear();
        }
      }
    }
    if (!in_skip)
      flush();
    if (keywords.empty())
      return fallback;
    string out;
    for (size_t i = 0; i < keywords.size(); ++i) {
      if (i)
        out += ' ';
      out += keywords[i];
    }
    return out;
  };
  Json plan = Json::array();
  auto add = [&](string server, string tool, string topic, string action,
                 double benefit) {
    auto history = signals.is_object() ? signals.value(server, Json::object())
                                       : Json::object();
    double p = history.value("posterior", .5),
           gain = history.value("information_gain", .0833);
    double utility = benefit * (.6 + p) + gain - .1;
    Json candidate = {{"server", server},
                      {"tool", tool},
                      {"topic", topic},
                      {"action", action}};
    auto route = server + "/" + tool;
    if (predictions.contains(route)) {
      auto &sample = predictions.at(route);
      double n = sample.value("samples", 0.);
      if (n >= 3) {
        double weight = n / (n + 4.);
        double yield = sample.value("utility", .5);
        utility *= 1. + weight * (2. * yield - 1.);
        candidate["prior_uses"] = sample.value("successes", 0.);
        candidate["prior_attempts"] = n;
        candidate["mean_ms"] = sample.value("mean_ms", 0.);
        if (sample.value("cooldown", false))
          candidate["defer"] = true;
      }
    }
    candidate["utility"] = utility;
    if (utility > 0)
      plan.push_back(std::move(candidate));
  };
  static const regex r_task(
      R"(\b(project|repo|codebase|code|file|implement|fix|build|tests?|debug|review|investigate|refactor|patch|workspace)\b)");
  static const regex r_browser(
      R"(\b(browser|render|screenshot|website|visual|layout|chrome|iframe|web page|web form|desktop automation|window focus|clipboard|active tab)\b)");
  static const regex r_failure(
      R"(\b(errors?|bugs?|broken|fails?|crash(es)?|regressions?|debug)\b)");
  static const regex r_history(
      R"(\b(history|previous|earlier|before|last time|recurring|yesterday)\b)");
  static const regex r_design(
      R"(\b(design|alternative|compare|creative|choose|evaluate|redesign)\b)");
  static const regex r_wiki(
      R"(\b(technical|algorithm|uncertain|unfamiliar|explain|theory|unknown)\b)");
  static const regex r_components(
      R"(\b(component|reuse|template|example|algorithm|widget|design)\b)");
  static const regex r_scripts(
      R"(\b(one-off|scripts?|compare (?:the |two |these )?(?:files?|folders?|directories)|duplicates?|csv|jsonl|checksums?)\b)");
  static const regex r_notes(
      R"(\b(standards|preferences|conventions|style|rules|usual|owner)\b)");
  static const regex r_search(
      R"(\b(architecture|explore|dependencies|codebase|symbols|where|repository)\b)");
  static const regex r_git(
      R"(\b(git|github|gh|diff|changes|commit|regressions?|patch)\b)");
  static const regex r_mcp(
      R"(\b(mcp|integration|external|api|capabilities)\b)");
  auto has = [&](const regex &re) { return regex_search(s, re); };
  bool project = project_build(s);
  bool task = project || has(r_task);
  bool browser = has(r_browser);
  bool failure = has(r_failure);
  bool history = has(r_history);
  bool design = project || has(r_design);
  if ((entering && task) || failure || history)
    add("yuncontext", "yuncontext", public_topic("project history"), "", 1.0);
  if (has(r_wiki) || failure)
    add("yunwiki", "yunwiki",
        public_topic(failure ? "debugging" : "software engineering"), "", .88);
  if (task || browser || failure || design)
    add("yunskills", "skills",
        public_topic(browser   ? "browser verification"
                     : failure ? "debugging"
                               : "software engineering"),
        "suggest", .78);
  if (has(r_components) || project || has(r_design))
    add("yuncomponents", "yuncomponents",
        public_topic("implementation patterns"), "search", .89);
  if (has(r_scripts))
    add("yunreadyuse", "yunreadyuse",
        s.find("compare") != string::npos ? "compare files" : "data checks",
        "search", .8);
  if (design || failure)
    add("yunpowers", "yunpowers",
        public_topic(design ? "design alternatives" : "software debugging"), "",
        .9);
  if (has(r_notes) || project || has(r_design))
    add("yunusnotes", "notes", public_topic("engineering standards"), "suggest",
        1);
  if (browser && !offline_research(text, inherited))
    add("yunuschrome", "chrome", "browser verification", "help", 1);
  if (has(r_search))
    add("native", "search", "workspace files", "", 1);
  if (has(r_git))
    add("native", "git", "working tree", "", 1);
  if (has(r_mcp))
    add("native", "mcp_list", "configured servers", "", .95);
  stable_sort(plan.begin(), plan.end(), [](auto &a, auto &b) {
    return a.at("utility") > b.at("utility");
  });
  return plan;
}
Json route_retrieval(const Json &cfg, const fs::path &root, Journal &log,
                     Mcp &client, const string &prompt,
                     const function<void()> &before_lookup) {
  Json findings = Json::array();
  if (!cfg.value("auto_retrieval", true) ||
      log.insights("research_stopped") == true)
    return findings;
  const bool inherited_offline = log.insights("offline_research") == true;
  const bool offline = offline_research(prompt, inherited_offline);
  auto signals = log.insights("signals");
  auto category = log.insights("category");
  auto history = log.insights("prefetch");
  auto predictions = history.is_object() && category.is_string()
                         ? history.value(category.get<string>(), Json::object())
                         : Json::object();
  auto recovering = log.insights("recovering");
  auto plan = route_plan(
      prompt, signals, log.snapshot_history().empty() || recovering == true,
      predictions, inherited_offline);
  auto request = log.insights("request_id");
  auto previous = log.insights("retrieval");
  auto servers = cfg.contains("mcp") && cfg["mcp"].is_object() ? cfg["mcp"]
                                                               : Json::object();
  // Relevant candidates are still selected individually; a larger budget does
  // not introduce unrelated calls. Explicit limits always take precedence.
  auto flag = cfg.value("retrieval_limit", 5);
  int remaining = clamp(flag, 0, 5);
  if (!remaining)
    return findings;
  string lower = prompt;
  transform(lower.begin(), lower.end(), lower.begin(),
            [](unsigned char c) { return char(tolower(c)); });
  static const regex skill_intent(R"(\b(skill|skills)\b)");
  // Bind negation to its immediate object. A prohibition on modifying files
  // must not suppress a separate request for a skill in another clause.
  static const regex exclusions(
      R"(\b(no|without|avoid|skip|disable|never|don't|do not|dont)\s+(?:(?:use|using|call|calling|query|querying|search|searching|hit|hitting|run|running|open|opening|read|reading|load|consult|invoke)\s+)?(?:(?:any|the|local)\s+)*\$?([a-z0-9_-]+))");
  const bool mentions_skills = regex_search(lower, skill_intent);
  if (plan.empty() && !mentions_skills && lower.find('$') == string::npos)
    return findings;
  set<string> excluded;
  bool no_skills = false;
  static const regex chained_exclusion(
      R"(^(?:\s*,\s*(?:(?:and|or)\s+)?|\s+(?:and|or)\s+)(?:(?:any|the|local)\s+)*\$?([a-z0-9_-]+))");
  auto add_exclusion = [&](const string &object) {
    if (object == "skill" || object == "skills")
      no_skills = true;
    else
      excluded.insert(object);
  };
  for (sregex_iterator it(lower.begin(), lower.end(), exclusions), end;
       it != end; ++it) {
    add_exclusion((*it)[2].str());
    auto pos = (*it)[0].second;
    smatch next;
    while (pos != lower.cend() &&
           regex_search(pos, lower.cend(), next, chained_exclusion)) {
      add_exclusion(next[1].str());
      pos = next[0].second;
    }
  }
  auto installed = skill_catalog(root);
  Json direct = Json::array();
  if (!no_skills && (mentions_skills || lower.find('$') != string::npos)) {
    for (const auto &skill : installed) {
      string name = skill.at("name");
      string label = name;
      transform(label.begin(), label.end(), label.begin(),
                [](unsigned char c) { return char(tolower(c)); });
      if (excluded.contains(label))
        continue;
      auto pos = lower.find(label);
      while (pos != string::npos) {
        auto word = [](unsigned char c) {
          return isalnum(c) || c == '_' || c == '-';
        };
        bool left = pos == 0 || !word(lower[pos - 1]);
        bool right = pos + label.size() == lower.size() ||
                     !word(lower[pos + label.size()]);
        if (left && right &&
            (mentions_skills || (pos && lower[pos - 1] == '$'))) {
          direct.push_back({{"name", name},
                            {"tool", "skills"},
                            {"arguments", {{"name", name}}}});
          break;
        }
        pos = lower.find(label, pos + 1);
      }
      if (direct.size() == size_t(remaining))
        break;
    }
  }
  if (plan.empty() && direct.empty())
    return findings;
  if (!direct.empty())
    findings.push_back({{"local_skills", direct}});
  if (plan.empty())
    return findings;
  auto catalog = capability_index(log.dir, cfg, tool_specs(false), installed,
                                  signals, prompt);
  Json permitted = Json::array();
  for (const auto &row : catalog) {
    auto kind = row.value("kind", "");
    if (offline && row.value("name", "") == "web_search")
      continue;
    if (kind == "skill") {
      string name = row.value("name", "");
      transform(name.begin(), name.end(), name.begin(),
                [](unsigned char c) { return char(tolower(c)); });
      if (no_skills || excluded.contains(name))
        continue;
    }
    if (kind == "mcp") {
      auto source = row.value("source", "");
      if (excluded.contains(source) ||
          (offline && !local_reference(cfg, source)) ||
          !servers.contains(source) ||
          !servers[source].value("auto_retrieval", true) ||
          row.value("limitations", "") == "Schema not discovered or expired")
        continue;
    }
    permitted.push_back(row);
  }
  Json picks = Json::array(), options = Json::array();
  for (auto &match : rank_capabilities(permitted, prompt, 5)) {
    auto cost = match.value("cost", Json(nullptr));
    options.push_back(
        {{"name", match.at("name")},
         {"benefit", 1. - .12 * options.size()},
         {"cost", cost.is_number() ? cost.get<double>() * .1 : 0.}});
  }
  auto outcomes = log.insights("outcomes");
  auto prior = outcomes.is_object() && category.is_string()
                   ? outcomes.value(category.get<string>(), Json::object())
                   : Json::object();
  auto ranked = strategy(prior, options);
  for (auto &pick : ranked)
    picks.push_back(pick.at("name"));
  if (!picks.empty()) {
    findings.push_back({{"available", picks}});
    log.event("routing", {{"stage", "recommended"},
                          {"category", category},
                          {"candidates", ranked}});
  }
  // Keep the best native lookup in rank order. Let relevant guidance
  // precede additional inventory scans, which can fill any spare slots.
  auto first_native = find_if(plan.begin(), plan.end(), [](const Json &item) {
    return item.at("server") == "native";
  });
  if (first_native != plan.end())
    stable_partition(next(first_native), plan.end(), [](const Json &item) {
      return item.at("server") != "native";
    });
  for (auto item : plan) {
    if (before_lookup)
      before_lookup();
    if (interrupted)
      break;
    string server = item["server"], tool = item["tool"],
           action = item["action"], topic = item["topic"];
    Json args = Json::object();
    if (server != "native") {
      if ((offline && !local_reference(cfg, server)) ||
          excluded.contains(server) || (server == "yunskills" && no_skills))
        continue;
      if (!servers.contains(server))
        continue;
      auto &policy = servers.at(server);
      if (!policy.value("auto_retrieval", true) ||
          !policy.contains("command") || policy.contains("url"))
        continue;
      auto reads = policy.value("read_tools", vector<string>{});
      auto cls = effective_mcp_action_classifications(server, tool,
                                                      Json::object(), policy);
      vector<string> actions;
      if (cls.is_object() && cls.contains("read_only") &&
          cls["read_only"].is_array())
        for (const auto &a : cls["read_only"])
          if (a.is_string())
            actions.push_back(a.get<string>());
      if (find(reads.begin(), reads.end(), tool) == reads.end() &&
          (action.empty() ||
           find(actions.begin(), actions.end(), action) == actions.end()))
        continue;
      if (!action.empty())
        args["action"] = action;
      if (server != "yunuschrome") {
        args[tool == "skills" || tool == "notes" ? "query" : "q"] = topic;
        // The script catalog is always local and has no mode argument.
        if (server != "yunreadyuse")
          args["mode"] = "local";
        if (server == "yuncontext")
          args["cwd"] = root.string();
        else
          args["limit"] = 2;
      }
    }
    if (server != "native" && recovering == true && request.is_string() &&
        !request.get<string>().empty() && previous.is_array()) {
      auto found = find_if(previous.rbegin(), previous.rend(), [&](auto &row) {
        return row.is_object() &&
               row.value("request_id", "") == request.get<string>() &&
               row.value("server", "") == server &&
               row.value("tool", "") == tool &&
               row.value("topic", "") == topic && row.contains("excerpt") &&
               row["excerpt"].is_string() && row.contains("id") &&
               row["id"].is_string() && row.value("stage", "") != "failed";
      });
      if (found != previous.rend()) {
        Json reused = {{"receipt", (*found)["id"]},
                       {"source", server + "/" + tool},
                       {"excerpt", (*found)["excerpt"]},
                       {"reused", true}};
        if (found->contains("followup"))
          reused["followup"] = (*found)["followup"];
        findings.push_back(std::move(reused));
        continue;
      }
    }
    if (server == "native" && tool == "git" && !is_git_workspace(root))
      continue;
    if (!remaining)
      continue;
    if (item.value("defer", false)) {
      log.event("routing",
                {{"stage", "deferred"},
                 {"route", server + "/" + tool},
                 {"reason", "Three consecutive automatic lookup failures"}});
      continue;
    }
    --remaining;
    auto start = now();
    item["stage"] = "attempted";
    item["id"] = random_id(6);
    try {
      Json result;
      if (server == "native") {
        if (tool == "git")
          result = repository(root, "status", "");
        else if (tool == "search")
          result = mk::index(cfg, root, log.dir, "", 4, false);
        else
          result = Json::array();
        if (tool == "mcp_list")
          for (auto &[name, _] : servers.items())
            result.push_back(name);
      } else {
        result = client.call(server, tool, args, [&] {
          if (before_lookup)
            before_lookup();
          log.event("mcp_dispatch", {{"role", "main"},
                                     {"id", item["id"]},
                                     {"source", "routing"},
                                     {"server", server},
                                     {"tool", tool}});
        });
      }
      if (result.is_object() &&
          (result.contains("error") || result.value("isError", false)))
        throw runtime_error("lookup returned an error");
      item["stage"] = "retrieved";
      auto sample = redact(clipped(dump(result), 1400));
      findings.push_back({{"receipt", item["id"]},
                          {"source", server + "/" + tool},
                          {"excerpt", sample}});
      const char *followup = nullptr;
      if (server == "yuncontext")
        followup = "Read a relevant result with ref and the same cwd; verify "
                   "it against current files.";
      else if (server == "yunwiki")
        followup = "Read a relevant hit with ref=slug#section and mode=local.";
      else if (server == "yunskills")
        followup = "Read a relevant guide with action=show, name=<hit> and "
                   "mode=local.";
      else if (server == "yunusnotes")
        followup = "Read a relevant section with action=show, query=<section_id> and mode=local.";
      else if (server == "yunpowers")
        followup = "Read a relevant example with its numeric ref and mode=local.";
      else if (server == "yuncomponents")
        followup = "Read a relevant example with action=get and ref=<id>; verify its version.";
      else if (server == "yunreadyuse")
        followup = "Inspect a relevant script with action=describe and "
                   "name=<hit>, then use action=run with an absolute "
                   "workspace cwd.";
      else if (server == "yunuschrome")
        followup = "Inspect tabs. Keep the task tab ID and check its origin "
                   "and frame. "
                   "Refresh after a switch or timeout and verify the "
                   "destination before retrying. "
                   "For desktop input confirm focus before acting and yield on "
                   "interference.";
      if (followup) {
        findings.back()["followup"] = followup;
        item["followup"] = followup;
      }
      item["excerpt"] = sample;
    } catch (const exception &e) {
      item["stage"] = "failed";
      item["reason"] = clipped(redact(e.what()), 180);
    }
    item["elapsed_ms"] = max(0LL, now() - start);
    log.event("routing", item);
  }
  return findings;
}
Json strategy(const Json &prior, const Json &evidence) {
  // UCB exploration is limited to local investigations. It never selects
  // a provider or exceeds a user-selected spending/permission boundary.
  Json ranked = Json::array();
  double total = 1;
  if (prior.is_object()) {
    for (auto &s : prior) {
      if (s.is_object() && s.contains("samples") && s["samples"].is_number()) {
        double n = s["samples"].get<double>();
        if (isfinite(n))
          total += max(0., n);
      }
    }
  }
  for (auto &option : evidence) {
    if (!option.is_object() || !option.contains("name") ||
        !option["name"].is_string())
      continue;
    string name = option.at("name");
    auto stats = prior.is_object() && prior.contains(name) &&
                         prior.at(name).is_object()
                     ? prior.at(name)
                     : Json::object();
    double n = stats.contains("samples") && stats["samples"].is_number()
                   ? stats["samples"].get<double>()
                   : 0.;
    if (!isfinite(n))
      n = 0.;
    n = max(0., n);
    double p = stats.contains("posterior") && stats["posterior"].is_number()
                   ? stats["posterior"].get<double>()
                   : .5;
    if (!isfinite(p))
      p = .5;
    double benefit =
        option.contains("benefit") && option["benefit"].is_number()
            ? option["benefit"].get<double>()
            : 1.;
    if (!isfinite(benefit))
      benefit = 1.;
    double cost = option.contains("cost") && option["cost"].is_number()
                      ? option["cost"].get<double>()
                      : 0.;
    if (!isfinite(cost))
      cost = 0.;
    double utility = benefit * p - cost + sqrt(2 * log(total) / (n + 1));
    ranked.push_back({{"name", name},
                      {"utility", utility},
                      {"observations", n},
                      {"posterior", p}});
  }
  stable_sort(ranked.begin(), ranked.end(),
              [](auto &a, auto &b) { return a["utility"] > b["utility"]; });
  return ranked;
}
} // namespace mk
