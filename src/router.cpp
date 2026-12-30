#include "router.hpp"
#include "catalog.hpp"
#include "engine.hpp"
#include "index.hpp"
#include "ranking.hpp"
#include "repository.hpp"
#include "supervision.hpp"
#include <algorithm>
#include <cmath>
#include <regex>
#include <sstream>
namespace mk {
using namespace std;
Json route_plan(const string &text, const Json &signals, bool entering,
                const Json &predictions) {
  string s = text;
  transform(s.begin(), s.end(), s.begin(),
            [](unsigned char c) { return tolower(c); });
  // Only fixed public topics leave the request. A path, transcript or model
  // suggestion must never become an automatic remote search query.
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
      R"(\b(browser|render|screenshot|website|visual|layout|chrome)\b)");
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
  static const regex r_notes(
      R"(\b(standards|preferences|conventions|style|rules|usual|owner)\b)");
  static const regex r_search(
      R"(\b(architecture|explore|dependencies|codebase|symbols|where|repository)\b)");
  static const regex r_git(
      R"(\b(git|github|gh|diff|changes|commit|regressions?|patch)\b)");
  static const regex r_mcp(
      R"(\b(mcp|integration|external|api|capabilities)\b)");
  auto has = [&](const regex &re) { return regex_search(s, re); };
  bool task = has(r_task);
  bool browser = has(r_browser);
  bool failure = has(r_failure);
  bool history = has(r_history);
  bool design = has(r_design);
  if ((entering && task) || failure || history)
    add("yuncontext", "yuncontext", "project history", "", 1.0);
  if (has(r_wiki) || failure)
    add("yunwiki", "yunwiki", failure ? "debugging" : "software engineering",
        "", .88);
  if (task || browser || failure)
    add("yunskills", "skills",
        browser   ? "browser verification"
        : failure ? "debugging"
                  : "software engineering",
        "suggest", .78);
  if (has(r_components))
    add("yuncomponents", "yuncomponents", "implementation patterns", "search",
        .89);
  if (design || failure)
    add("yunpowers", "yunpowers",
        design ? "design alternatives" : "software debugging", "", .9);
  if (has(r_notes))
    add("yunusnotes", "notes", "engineering standards", "suggest", 1);
  if (browser)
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
                     Mcp &client, const string &prompt) {
  Json findings = Json::array();
  if (!cfg.value("auto_retrieval", true))
    return findings;
  auto signals = log.insights("signals");
  auto category = log.insights("category");
  auto history = log.insights("prefetch");
  auto predictions = history.is_object() && category.is_string()
                         ? history.value(category.get<string>(), Json::object())
                         : Json::object();
  auto recovering = log.insights("recovering");
  auto plan = route_plan(
      prompt, signals, log.history.empty() || recovering == true, predictions);
  if (plan.empty())
    return findings;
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
  auto catalog = capability_index(log.dir, cfg, tool_specs(false),
                                  skill_catalog(root), signals, prompt);
  Json picks = Json::array(), options = Json::array();
  for (auto &match : rank_capabilities(catalog, prompt, 5)) {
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
    if (interrupted)
      break;
    string server = item["server"], tool = item["tool"],
           action = item["action"], topic = item["topic"];
    Json args = Json::object();
    if (server != "native") {
      if (!servers.contains(server))
        continue;
      auto &policy = servers.at(server);
      if (!policy.value("auto_retrieval", true) ||
          !policy.contains("command") || policy.contains("url"))
        continue;
      auto reads = policy.value("read_tools", vector<string>{});
      auto actions = policy.value("read_actions", Json::object())
                         .value(tool, vector<string>{});
      if (find(reads.begin(), reads.end(), tool) == reads.end() &&
          (action.empty() ||
           find(actions.begin(), actions.end(), action) == actions.end()))
        continue;
      if (!action.empty())
        args["action"] = action;
      if (server != "yunuschrome") {
        args[tool == "skills" || tool == "notes" ? "query" : "q"] = topic;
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
      } else
        result = client.call(server, tool, args);
      if (result.is_object() &&
          (result.contains("error") || result.value("isError", false)))
        throw runtime_error("lookup returned an error");
      item["stage"] = "retrieved";
      auto sample = redact(clipped(dump(result), 520));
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
