#include "supervision.hpp"
#include "actions.hpp"
#include "quality.hpp"
#include "router.hpp"
#include <algorithm>
#include <cmath>
#include <regex>
#include <set>
#include <sstream>
namespace mk {
using namespace std;
namespace {
void push(Json &list, Json value, size_t limit = 48) {
  list.push_back(std::move(value));
  if (list.size() > limit)
    list.erase(list.begin());
}
bool matches(const string &s, const regex &pattern) {
  return regex_search(s, pattern);
}
// libstdc++'s regex executor recurses per matched byte. Scan arbitrary
// pasted tokens iteratively, including paths with multiple dots.
Json file_targets(string &text) {
  Json targets = Json::array();
  set<string> seen;
  auto component = [](unsigned char c) {
    return isalnum(c) || c == '-' || c == '_';
  };
  for (size_t i = 0; i < text.size();) {
    if (!component(text[i]) && text[i] != '/') {
      ++i;
      continue;
    }
    size_t start = i, dot = string::npos;
    while (i < text.size()) {
      if (text[i] == '.' && i + 1 < text.size() && component(text[i + 1]))
        dot = i;
      else if (!component(text[i]) && text[i] != '/')
        break;
      if (text[i] == '/')
        dot = string::npos;
      ++i;
    }
    if (dot == string::npos || i - dot > 9 || text[dot - 1] == '/' ||
        i - start > 4096)
      continue;
    auto target = text.substr(start, i - start);
    // An action-like filename (build.gradle, test.cpp) is not a verb.
    fill(text.begin() + start, text.begin() + i, ' ');
    if (seen.insert(target).second)
      targets.push_back(target);
  }
  return targets;
}
bool html_destination(const string &text) {
  static const regex destination(
      R"(\b(?:in|to|on|inside|edit|update|change|modify|patch|fix|rewrite|reorder) (?:the |our |my |this |existing )?html\b)",
      regex::icase);
  return matches(text, destination);
}
string kind(const string &text, bool has_file) {
  static const regex inspect(
      R"(\b(look at|inspect|audit|review|trace|explain|find|where|why|what|how)\b)");
  static const regex change(
      R"(\b(implement|fix|edit|modify|patch|refactor|create|write|replace|update|add|delete|remove|rename|repair|build)\b)");
  static const regex code(
      R"(\b(repository|repo|checkout|project|codebase|workspace|file|function|bug|implementation|tests|diff|source|module|branch|code|feature|script|binary|fixtures?)\b)");
  static const regex remote(
      R"(\b(push|deploy|publish|upload|release to|send to)\b)");
  static const regex testing(
      R"(\b(run|execute|rerun) (the )?(tests?|suite|checks?|build|command)\b)");
  static const regex optout(
      R"(\b(no changes|only explain|plan only|how (to|do|can|would)|should (i|we))\b)");
  string s = lower_ascii(text);
  if (matches(s, optout))
    return (has_file || matches(s, code)) && matches(s, inspect) ? "investigate"
                                                                 : "answer";
  static const regex direct(
      R"(^(please )?(implement|fix|patch|refactor|modify|edit|rename|repair)\b)");
  static const regex discussion(
      R"(^(?:how|why|what|explain|describe|show me how|give me an example)\b|\b(?:snippet|in your (?:answer|reply|response))\b)");
  static const regex html_change(
      R"(\b(?:apply|change|reorder|rewrite|sort|refresh)\b)");
  if (html_destination(s) && (matches(s, change) || matches(s, html_change)) &&
      !matches(s, discussion) &&
      (!s.ends_with("?") || s.starts_with("can you ") ||
       s.starts_with("could you ") || s.starts_with("please ")))
    return "implement";
  if (matches(s, change) &&
      (has_file || matches(s, code) || matches(s, direct) ||
       project_build(s)) &&
      (!s.ends_with("?") || s.starts_with("can you ") ||
       s.starts_with("could you ")))
    return "implement";
  if (matches(s, remote) && !matches(s, inspect))
    return "deliver";
  if (matches(s, testing))
    return "test";
  if (matches(s, inspect) && (has_file || matches(s, code)))
    return "investigate";
  return "answer";
}
} // namespace
namespace {
// Infer an evidence requirement, never permission to publish.
bool github_update(const string &text) {
  static const regex update(
      R"(\b(?:update|sync|publish|push|apply)(?: +(?:the|it|this|changes|repo|repository|locally|local|and|to|on|in|remote|both|also)){0,9} +(?:github|gh|ghrepo|githubrepo)\b(?! +(?:actions|workflows?|issues?|templates?|pages|integration|api|cli)\b))");
  static const regex discussion(
      R"(\b(?:explain|how|why|should|plan only|no changes|do not|don't|never|without)\b)");
  auto s = lower_ascii(text);
  return matches(s, update) && !matches(s, discussion);
}
pair<string, string> destination(string demand) {
  static const regex delivery(
      R"(\b(push|deploy|publish|upload|release|send)\b(?:\s{1,16}(?:it |this |changes )?(?:to |on |via )?(?:the )?([a-z0-9_./:-]{1,256}))?)");
  smatch m;
  demand = lower_ascii(demand);
  if (github_update(demand))
    return {"push", "github"};
  if (!regex_search(demand, m, delivery))
    return {};
  string target = m[2];
  while (!target.empty() && target.back() == '.')
    target.pop_back();
  return {m[1], target};
}
bool delivered(const Json &row, const string &operation, const string &target) {
  bool github =
      row.value("view", "") == "publish" && row.value("tool", "") == "git";
  if (operation.empty() || !row.value("delivered", false) ||
      (row.value("delivery_action", "") != operation &&
       !(github && operation == "publish")))
    return false;
  auto actual = lower_ascii(row.value("destination", ""));
  return !actual.empty() &&
         (target.empty() || target == actual ||
          (github &&
           (target == "origin" || target == "github.com" || target == "gh" ||
            target == lower_ascii(row.value("branch", "")))));
}
} // namespace
bool implementation_target(const Json &r, const string &path) {
  if (r.at("deliverable") != "implement")
    return false;
  const auto &targets = r.at("targets");
  if (!targets.empty())
    return find(targets.begin(), targets.end(), path) != targets.end();
  if (r.value("artifact", "") == "html") {
    auto ext = lower_ascii(fs::path(path).extension().string());
    return ext == ".html" || ext == ".htm";
  }
  return true;
}
bool apply_followup(const string &text) {
  static const regex apply(
      R"(^(?:please +)?(?:just +)?(?:(?:finally|actually|fricking|freaking|fucking) +)?apply(?: +(?:it|them|this|the changes|your changes))?(?: +now)?[.!]*$)",
      regex::icase);
  return text.size() <= 100 && regex_match(trim(text), apply);
}
bool is_browser_meta_action(string_view action) {
  auto a = lower_ascii(trim(string(action)));
  return a == "help" || a == "status" || a == "tabs" || a == "close";
}
bool is_local_browser_url(string_view url) {
  auto u = lower_ascii(trim(string(url)));
  if (u.starts_with("file://"))
    return true;
  size_t host_start = string::npos;
  if (u.starts_with("http://"))
    host_start = 7;
  else if (u.starts_with("https://"))
    host_start = 8;
  else
    return false;
  auto authority_end = u.find_first_of("/?#", host_start);
  auto authority =
      u.substr(host_start, authority_end == string::npos
                               ? string::npos
                               : authority_end - host_start);
  if (authority.empty() || authority.find('@') != string::npos)
    return false;
  string host;
  if (authority.starts_with("[::1]")) {
    host = "[::1]";
    auto rest = authority.substr(5);
    if (!rest.empty()) {
      if (rest[0] != ':' || rest.size() == 1 ||
          !all_of(rest.begin() + 1, rest.end(),
                  [](unsigned char c) { return isdigit(c) != 0; }))
        return false;
    }
    return true;
  }
  auto colon = authority.find(':');
  if (colon != string::npos) {
    auto port = authority.substr(colon + 1);
    if (port.empty() ||
        !all_of(port.begin(), port.end(),
                [](unsigned char c) { return isdigit(c) != 0; }))
      return false;
    host = authority.substr(0, colon);
  } else {
    host = authority;
  }
  return host == "localhost" || host == "127.0.0.1";
}
bool research_observation(const string &tool, const Json &args) {
  if (tool == "web_search" || tool == "history" || tool == "session_search" ||
      tool == "output" || tool == "read_spill")
    return true;
  if (tool == "search" && args.is_object() &&
      args.value("semantic", false) == true)
    return true;
  if (tool == "mcp_call" && args.is_object()) {
    string action, url;
    if (args.contains("args") && args.at("args").is_object()) {
      const auto &sub = args.at("args");
      if (sub.contains("action") && sub.at("action").is_string())
        action = sub.at("action").get<string>();
      if (sub.contains("url") && sub.at("url").is_string())
        url = sub.at("url").get<string>();
    }
    auto field = [&](const char *key) {
      return args.contains(key) && args.at(key).is_string()
                 ? args.at(key).get<string>()
                 : string{};
    };
    auto server = field("server");
    if (server == "yunuschrome" &&
        (is_browser_meta_action(action) ||
         (!url.empty() && is_local_browser_url(url))))
      return false;
    return research_mcp(server, field("tool"), action);
  }
  if (tool == "shell" && args.is_object() && args.contains("command") &&
      args.at("command").is_string()) {
    auto cmd = args.at("command").get<string>();
    return cmd.find("curl") != string::npos || cmd.find("wget") != string::npos;
  }
  return false;
}
bool working_language_rejected(const string &text) {
  if (text.empty())
    return false;
  string bare;
  bare.reserve(text.size());
  char quote = 0;
  for (size_t i = 0; i < text.size(); ++i) {
    unsigned char c = static_cast<unsigned char>(text[i]);
    if (quote) {
      if (c == static_cast<unsigned char>(quote) && text[i - 1] != '\\')
        quote = 0;
      continue;
    }
    // File paths can contain localized names in otherwise English handoffs.
    // Leave punctuation and the following instruction visible to the check.
    if (i == 0 || isspace(static_cast<unsigned char>(text[i - 1])) ||
        string_view("([{=:").find(text[i - 1]) != string_view::npos) {
      const auto rest = string_view(text).substr(i);
      if (rest.starts_with('/') || rest.starts_with("./") ||
          rest.starts_with("../") || rest.starts_with("~/")) {
        const auto end = text.find_first_of(" \t\r\n,;:()[]{}\"'`", i);
        bare.push_back(' ');
        if (end == string::npos)
          break;
        i = end - 1;
        continue;
      }
    }
    // Don't / it's are contractions, not quotes. Treating ' as a quote hid
    // the rest of the line, including a Turkish instruction.
    auto letter = [](unsigned char ch) {
      return (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z');
    };
    if (c == '\'' && i > 0 && i + 1 < text.size() &&
        letter(static_cast<unsigned char>(text[i - 1])) &&
        letter(static_cast<unsigned char>(text[i + 1])))
      continue;
    if (c == '"' || c == '\'' || c == '`') {
      quote = static_cast<char>(c);
      continue;
    }
    bare.push_back(static_cast<char>(c));
  }
  auto mark = [&](unsigned char a, unsigned char b) {
    string bytes;
    bytes.push_back(static_cast<char>(a));
    bytes.push_back(static_cast<char>(b));
    return bare.find(bytes) != string::npos;
  };
  // ğ Ğ ı İ ş Ş. Quoted page copy was removed above.
  if (mark(0xC4, 0x9F) || mark(0xC4, 0x9E) || mark(0xC4, 0xB1) ||
      mark(0xC4, 0xB0) || mark(0xC5, 0x9F) || mark(0xC5, 0x9E))
    return true;
  static const char *words[] = {"i\u00e7in",     "de\u011fil", "l\u00fctfen",
                                "g\u00fcncelle", "s\u0131rala", "\u00e7\u00fcnk\u00fc",
                                "\u015f\u00f6yle"};
  for (auto word : words)
    if (bare.find(word) != string::npos)
      return true;
  return false;
}
bool external_worker_failure(const string &error) {
  auto text = lower_ascii(error);
  return text.find("round limit reached") != string::npos ||
         text.find("unresolved failed") != string::npos ||
         text.find("unresolved worker") != string::npos ||
         text.find("deliverable not") != string::npos ||
         text.find("not written") != string::npos ||
         text.find("not created") != string::npos;
}
string blocked_worker_reason(const Json &monitor, const string &id,
                             const string &task) {
  auto blocked = monitor.value("blocked_workers", Json::object());
  if (!blocked.is_object())
    return {};
  if (!id.empty() && blocked.contains(id))
    return "Required worker " + id +
           " already failed for the same external reason and was not started "
           "again.";
  auto key = task.size() > 160 ? task.substr(0, 160) : task;
  if (!key.empty() && blocked.contains("task:" + key))
    return "This required worker repeats a task that already failed for the "
           "same external reason. It was not started.";
  return {};
}
bool continuation_prompt(const string &text) {
  static const regex continuation(
      R"(^(?:please +)?(?:go on|continue|resume|keep going|proceed)[.!]?$)",
      regex::icase);
  return regex_match(trim(text), continuation);
}
bool delegation_requested(const string &text) {
  static const regex ask(
      R"(\b(?:use|using|spawn|launch|start|run|dispatch|deploy|delegate|assign|split|with|via|have|let|need|want)\b[^.!?\n]{0,60}\b(?:sub-?\s?agents?|(?:parallel|multiple|your|several|more) (?:agents|workers)|agents in parallel)\b|\b(?:alt|paralel) ajan\w*[^.!?\n]{0,40}\b(?:kullan(?!ma)|başlat(?!ma)|çalıştır(?!ma))\w*)",
      regex::icase);
  static const regex refuse(
      R"(\b(?:do not|don't|dont|never|without|no|stop|avoid|not)\b[^.!?\n]{0,40}\b(?:sub-?\s?agents?|agents|workers)\b)",
      regex::icase);
  bool wanted = false;
  istringstream lines(text);
  // The latest statement wins. Bound each line: this regex engine recurses.
  for (string line; getline(lines, line);) {
    line = clipped(line, 2000);
    if (regex_search(line, refuse))
      wanted = false;
    else if (regex_search(line, ask))
      wanted = true;
  }
  return wanted;
}
Json requirements(const string &prompt) {
  Json out = Json::array();
  istringstream input(prompt);
  for (string line; getline(input, line);) {
    // Fold whitespace before splitting so large runs remain cheap.
    for (char &c : line)
      if (isspace(static_cast<unsigned char>(c)))
        c = ' ';
    line.erase(unique(line.begin(), line.end(),
                      [](char a, char b) { return a == ' ' && b == ' '; }),
               line.end());
    if (trim(line).empty())
      continue;
    static const regex split(
        R"(\s{1,16}(?:and then|then|and)\s{1,16}(?=(?:deploy|push|publish|run|test|fix|edit|update|create|implement|add)\b)|;\s{1,16})",
        regex::icase);
    for (sregex_token_iterator i(line.begin(), line.end(), split, -1), end;
         i != end; ++i) {
      auto text = trim(i->str());
      if (text.empty())
        continue;
      auto id = "R" + to_string(out.size() + 1);
      // An excluded list can itself contain commas. Only resume collecting
      // targets at a new action, in either order relative to the constraint.
      static const regex clause(
          R"(\b(without|except|excluding|do not|don't|never)(?= )|(?:,|\bbut\b) ?(?:please )?(?:implement|fix|edit|modify|patch|refactor|create|write|replace|update|add|delete|remove|rename|repair|build|inspect|review|test|run)(?= ))",
          regex::icase);
      size_t start = 0;
      bool excluded = false;
      string requested;
      for (sregex_iterator it(text.begin(), text.end(), clause), last;
           it != last; ++it) {
        if ((*it)[1].matched && !excluded) {
          requested.append(text, start, it->position() - start);
          excluded = true;
        } else if (!(*it)[1].matched && excluded) {
          requested += " ";
          start = it->position();
          excluded = false;
        }
      }
      if (!excluded)
        requested.append(text, start);
      // A data source is not the destination of a page update.
      static const regex input(R"(\b(?:using|from|based on|according to)\b)",
                               regex::icase);
      smatch source;
      if (regex_search(requested, source, input) &&
          html_destination(source.prefix().str()))
        requested.erase(source.position());
      auto targets = file_targets(requested);
      string type = kind(trim(requested), !targets.empty());
      // A no-write instruction may immediately follow its snippet on a new
      // line. Keep independent edits, including extensionless files, intact.
      static const regex inline_result(
          R"(\bin (?:your|the) (?:reply|answer|response)[.,]? (?:without (?:editing|modifying|changing|writing)|(?:do not|don't) (?:edit|modify|change|write)) (?:any )?files[.!]?$)",
          regex::icase);
      static const regex snippet(
          R"(\b(?:snippet|this code|following code|pasted code|code block)\b)",
          regex::icase);
      if (targets.empty() && matches(text, inline_result)) {
        if (type == "implement" && matches(text, snippet))
          type = "answer";
        else if (type == "answer" && !out.empty() &&
                 out.back()["deliverable"] == "implement" &&
                 out.back()["targets"].empty() &&
                 matches(out.back().at("demand").get_ref<const string &>(),
                         snippet))
          out.back()["deliverable"] = "answer";
      }
      static const regex test_request(R"(^(verify|test)\b)");
      if (type == "answer" && !out.empty() &&
          regex_search(lower_ascii(text), test_request))
        type = "test";
      bool github = github_update(requested);
      bool combined =
          github && type == "implement" &&
          (!targets.empty() ||
           matches(
               lower_ascii(requested),
               regex(
                   R"(\b(?:implement|fix|edit|modify|patch|refactor|create|write|replace|add|delete|remove|rename|repair|build)\b)")));
      if (github && !combined)
        type = "deliver";
      Json deps = Json::array();
      if (type == "deliver" || type == "test")
        for (auto &prior : out)
          if (prior["deliverable"] != "answer")
            deps.push_back(prior["id"]);
      out.push_back({{"id", id},
                     {"demand", clipped(text, 800)},
                     {"deliverable", type},
                     {"depends_on", deps},
                     {"targets", targets},
                     {"status", "planned"},
                     {"receipts", Json::array()}});
      static const regex generated_html(
          R"(\b(?:template|component|rendered|renderer|generate[ds]?|jsx|react|vue|php)\b)",
          regex::icase);
      if (type == "implement" && targets.empty() &&
          html_destination(requested) && !matches(text, generated_html))
        out.back()["artifact"] = "html";
      if (type == "deliver") {
        auto [operation, target] = destination(requested);
        out.back()["operation"] = operation;
        out.back()["destination"] = target;
      }
      if (combined && out.size() < 64) {
        Json gh_deps = Json::array();
        for (auto &prior : out)
          if (prior["deliverable"] != "answer")
            gh_deps.push_back(prior["id"]);
        out.push_back({{"id", "R" + to_string(out.size() + 1)},
                       {"demand", "Push to GitHub"},
                       {"operation", "push"},
                       {"destination", "github"},
                       {"deliverable", "deliver"},
                       {"depends_on", gh_deps},
                       {"targets", Json::array()},
                       {"status", "planned"},
                       {"receipts", Json::array()}});
      }
      if (out.size() == 64) {
        out.back()["status"] = "blocked";
        out.back()["reason"] = "Split this request into smaller groups";
        return out;
      }
    }
  }
  return out;
}
// Beta(1,1) posterior, a recent-rate estimate, and a one-sided sequential
// likelihood ratio for deterioration from 80% to 50% successful attempts.
Json update_signal(Json old, bool success) {
  if (!old.is_object())
    old = Json::object();
  double n = old.value("samples", 0.) + 1,
         good = old.value("successes", 0.) + success;
  double mean = (good + 1) / (n + 2),
         ewma = .2 * success + .8 * old.value("ewma", double(success));
  double llr = max(0., old.value("log_likelihood", 0.) +
                           log(success ? .5 / .8 : .5 / .2));
  double gain = mean * (1 - mean) / (n + 3);
  return {{"samples", n},
          {"successes", good},
          {"posterior", mean},
          {"ewma", ewma},
          {"information_gain", gain},
          {"log_likelihood", llr},
          {"deteriorating", llr >= log(19.)},
          {"change_point", n >= 5 && abs(ewma - mean) > .3},
          {"uncertainty", sqrt(gain)}};
}
Json tool_basis(const string &tool, const Json &args, const Json &before,
                const Json &result, const Json &outcome) {
  Json b = {{"tool", tool},
            {"status", outcome.at("status")},
            {"classification", "observed"}};
  if (tool == "note" || tool == "knowledge" || tool == "resolve")
    b["classification"] = "assumed";
  if (tool == "directive" && args.is_object() && args.contains("name") &&
      args.at("name").is_string()) {
    b["name"] = clipped(args.at("name").get<string>(), 120);
  }
  if (tool == "read" && result.is_object() && result.contains("path")) {
    b["path"] = result.at("path");
    b["line"] = result.at("line");
    b["count"] = result.at("count");
    b["stamps"] = before;
    if (result.contains("content") && result.at("content").is_string())
      b["text"] = clipped(result.at("content").get<string>(), 180);
  } else if (tool == "git" && args.is_object() && args.contains("view") &&
             args.at("view").is_string()) {
    b["view"] = args.at("view");
    if (b["view"] == "recover" && outcome.at("status") == "ok" &&
        result.contains("recovered"))
      b["recovered"] = result.at("recovered");
    if (b["view"] == "publish" && outcome.at("status") == "ok" &&
        result.value("published", false) &&
        result.value("head_matches", false)) {
      b["delivered"] = true;
      b["delivery_action"] = "push";
      b["destination"] = "github";
    }
    for (auto key :
         {"repository", "branch", "local_head", "remote_head", "worktree_clean",
          "head_matches", "verified", "checked_ms", "summary"})
      if (result.contains(key))
        b[key] = result.at(key);
  } else if (tool == "shell" && args.is_object()) {
    b["command"] = clipped(args.value("command", Json()).is_string()
                               ? args.at("command").get<string>()
                               : "",
                           300);
    b["exit"] = outcome.value("code", Json(nullptr));
    b["stamps"] = before;
    if (outcome.contains("expected_failure"))
      b["negative_control"] = true;
  } else if (tool == "contrast" && result.contains("verdict")) {
    for (auto key : {"path", "baseline", "control_exit", "verdict"})
      b[key] = result.at(key);
    b["stamps"] = before;
  } else if (tool == "mcp_call" || tool == "web_search" || tool == "history" ||
             tool == "skills" || tool == "parallel") {
    b["classification"] = "retrieved";
    if (args.is_object() && args.contains("server"))
      b["source"] = args.at("server");
    if (args.is_object() && args.contains("tool"))
      b["operation"] = args.at("tool");
    if (tool == "mcp_call" && args.contains("args") &&
        args["args"].is_object()) {
      const auto &fields = args["args"];
      for (auto key : {"action", "ref", "tab"}) {
        if (!fields.contains(key))
          continue;
        if (fields[key].is_string())
          b[key] = clipped(redact(fields[key].get<string>()), 96);
        else if (fields[key].is_number_integer())
          b[key] = fields[key];
      }
      // Keep only the requested origin. Paths and query strings can be private.
      if (fields.contains("url") && fields["url"].is_string()) {
        auto url = fields["url"].get<string>();
        if (args.value("server", "") == "yunuschrome" &&
            is_local_browser_url(url))
          b["local_target"] = true;
        if (url.starts_with("https://") || url.starts_with("http://")) {
          auto origin =
              url.substr(0, url.find_first_of("/?#", url.find("://") + 3));
          if (origin.find('@') == string::npos)
            b["requested_origin"] = clipped(redact(origin), 180);
        } else if (url.starts_with("file://")) {
          b["requested_origin"] = "file://";
        }
      }
    }
  }
  if (outcome.contains("reason"))
    b["reason"] = outcome.at("reason");
  if (outcome.contains("applied")) {
    b["applied"] = outcome.at("applied");
    if (tool == "edit" && args.contains("uses"))
      b["uses"] = args.at("uses");
  }
  return b;
}
static string worker_status(const Json &d) {
  if (d.contains("error") && d["error"].is_string()) {
    auto error = lower_ascii(d["error"].get<string>());
    if (error == "cancelled" || error == "antigravity cancelled" ||
        error.starts_with("antigravity failed (exit 130)"))
      return "interrupted";
  }
  return d.value("status", "unknown");
}
// Count attempts, including failed requests. Recommendations and tool
// discovery never invoke a Yun service. Replaying the journal uses this path
// too.
static void activity(Json &s, const string &t, const Json &d) {
  auto increment = [](Json &counts, const string &key) {
    if (counts.is_null())
      counts = Json::object();
    counts[key] = counts.value(key, 0ULL) + 1;
  };
  auto dispatch = [&](const Json &a) {
    if (!a.is_object() || !a.contains("server") || !a["server"].is_string())
      return;
    string server = a["server"];
    s["mcp_calls"] = s.value("mcp_calls", 0ULL) + 1;
    if (a.contains("tool") && a["tool"].is_string()) {
      auto tool = clipped(a["tool"], 100);
      auto &counts = s["mcp_tools"];
      if (counts.is_null())
        counts = Json::object();
      auto label = clipped(server, 80) + "/" + tool;
      increment(counts, counts.size() < 128 || counts.contains(label)
                            ? label
                            : "other");
    }
    static const set<string> known{"yuncontext", "yunwiki",       "yunskills",
                                   "yunpowers",  "yuncomponents", "yunreadyuse", "yunusnotes",
                                   "yunuschrome"};
    if (known.contains(server))
      increment(s["yun"], server);
  };
  if (t == "mcp_dispatch")
    dispatch(d);
  if (t == "assignment") {
    const string role = d.at("role");
    auto &team = s["team"];
    auto &order = s["team_order"];
    if (order.size() >= 128) {
      auto old = find_if(order.begin(), order.end(), [&](const Json &key) {
        return team.at(key.get<string>()).at("status") != "running";
      });
      if (old != order.end()) {
        team.erase(old->get<string>());
        order.erase(old);
      }
    }
    order.push_back(role);
    team[role] = s.at("roster").at(role);
    s["workers_used"] = s.value("workers_used", 0ULL) + 1;
  } else if (t == "request" || t == "call" || t == "assignment_outcome") {
    string role = d.value("role", "main");
    if (s.contains("team") && s["team"].contains(role)) {
      auto &agent = s["team"][role];
      if (t == "assignment_outcome") {
        agent["status"] = worker_status(d);
      } else {
        increment(agent, t == "request" ? "calls" : "tools");
        if (t == "request")
          agent["model"] = d.value("model", "");
      }
    }
    if (t == "request" && (role == "main" || role == "decision" ||
                           role == "embedding" || role == "review")) {
      increment(s["requests"], role);
      s["last_models"][role] = d.value("model", "");
    }
  }
  if (t == "shell_job") {
    auto &list = s["shell_jobs"];
    auto row = find_if(list.begin(), list.end(),
                       [&](auto &x) { return x.at("id") == d.at("id"); });
    if (row != list.end()) {
      if (d.value("status", "") == "running")
        *row = d; // A reused ID starts without the previous exit code or tail.
      else
        row->update(d);
    } else {
      if (list.size() >= 24) {
        auto old = find_if(list.begin(), list.end(),
                           [](auto &x) { return x.at("status") != "running"; });
        if (old != list.end())
          list.erase(old);
      }
      list.push_back(d);
    }
  }
  if (t == "resume" && s.contains("facts"))
    for (auto &fact : s["facts"])
      if (fact.value("view", "") == "verify")
        fact["invalidated"] = "earlier session, recheck repository state";
  if (t == "resume" || t == "turn_outcome" || t == "prompt") {
    for (auto key : {"team", "shell_jobs"})
      if (s.contains(key))
        for (auto &row : s[key])
          if (row["status"] == "running")
            row["status"] = "interrupted";
  }
}
// Once a session enters /goal mode, Makorin preserves important priority and
// independent goal review on subsequent turns and resumes until explicitly
// cleared (/goal clear) or a fresh session starts (/new).
bool goal_is_active(const Json &goal) noexcept {
  if (!goal.is_object() || goal.empty())
    return false;
  auto it = goal.find("status");
  if (it == goal.end())
    return true;
  if (!it->is_string())
    return false;
  const auto &status = it->get_ref<const string &>();
  return status.empty() || status == "active";
}

bool goal_is_paused(const Json &goal) noexcept {
  if (!goal.is_object() || goal.empty())
    return false;
  auto it = goal.find("status");
  return it != goal.end() && it->is_string() &&
         it->get_ref<const string &>() == "paused";
}

bool has_goal_record(const Json &goal) noexcept {
  if (!goal.is_object() || goal.empty())
    return false;
  auto it = goal.find("status");
  return it == goal.end() || !it->is_string() ||
         it->get_ref<const string &>() != "cleared";
}

string blocked_todos(const Json &todos) {
  const Json *arr = nullptr;
  if (todos.is_array())
    arr = &todos;
  else if (todos.is_object()) {
    auto it = todos.find("todos");
    if (it != todos.end() && it->is_array())
      arr = &(*it);
  }
  string out;
  if (arr)
    for (const auto &task : *arr) {
      if (!task.is_object() || task.value("status", "") != "blocked")
        continue;
      auto rit = task.find("reason");
      if (rit == task.end() || !rit->is_string() ||
          trim(rit->get<string>()).empty())
        continue;
      if (!out.empty())
        out += "; ";
      out += task.value("id", "") + " blocked: " +
             clipped(task.value("content", ""), 120) + " (" +
             clipped(rit->get<string>(), 120) + ")";
    }
  return clipped(out, 1000);
}

bool research_mcp(const string &server, const string &tool,
                  const string &action) {
  if (server == "yunuschrome" && is_browser_meta_action(action))
    return false;
  static const regex lookup(
      R"((^|[._/-])(search|browse|browser|chrome|web|fetch|research|look[_-]?up)([._/-]|$))",
      regex::icase);
  return server == "yunuschrome" || matches(server, lookup) ||
         matches(tool, lookup) || matches(action, lookup);
}

// Replayed for the whole team. A new query, tab or worker is activity, not
// evidence that the requested change reached the workspace.
static void track_implementation(Json &s, const string &event, const Json &d) {
  if (event == "prompt" || event == "steering_applied") {
    auto text = d.value("text", "");
    // A retry replays the original goal, which does not repeat the stop
    // phrase. Keep the stop that a later correction already established.
    bool inherit_stop =
        event == "steering_applied"
            ? s.value("research_stopped", false)
            : s.value("hold_research_stop", false) ||
                  (d.value("retry", false) &&
                   s.value("research_stopped", false));
    auto policy = research_policy(
        text, {!d.value("goal_start", false) && s.value("offline_research", false),
               inherit_stop});
    // A replayed objective can contain an old grant ("You may now browse").
    // That clause is not a new correction, so it cannot lift a stop added later.
    if (event == "prompt" && inherit_stop) {
      bool objective_replay = d.value("retry", false);
      if (!objective_replay && s.contains("goal") && s.at("goal").is_object()) {
        auto objective = s.at("goal").value("objective", "");
        auto head = objective.substr(0, min(objective.size(), size_t{96}));
        objective_replay = !head.empty() && text.find(head) != string::npos;
      }
      if (objective_replay)
        policy.stopped = true;
    }
    static const regex spend_stop(
        R"(\b(?:spent so much|spending so much|too much already|stop spending|(?:do not|don't|dont) spend)\b)",
        regex::icase);
    static const regex spend_grant(
        R"(\b(?:you may spend|spending is (?:ok|okay|fine|allowed)|continue spending|budget (?:is )?approved)\b)",
        regex::icase);
    if (regex_search(text, spend_grant))
      s["spend_stopped"] = false;
    else if (regex_search(text, spend_stop))
      s["spend_stopped"] = true;
    if (policy.stopped && !s.value("research_stopped", false))
      s["recall_without_edit"] = 0;
    if (!policy.stopped && s.value("research_stopped", false)) {
      s["research_calls"] = 0;
      s["recall_without_edit"] = 0;
      s["blocked_workers"] = Json::object();
    }
    s["offline_research"] = policy.offline;
    s["research_stopped"] = policy.stopped;
  } else if (event == "tool" && d.contains("basis")) {
    const auto &basis = d.at("basis");
    auto tool = d.value("tool", "");
    auto field = [&](const char *key) {
      auto it = basis.find(key);
      return it != basis.end() && it->is_string() ? it->get<string>()
                                                  : string{};
    };
    if (basis.at("status") == "ok" &&
        (tool == "web_search" || tool == "search" || tool == "history" ||
         tool == "session_search" ||
         (tool == "mcp_call" && !basis.value("local_target", false) &&
          research_mcp(field("source"), field("operation"), field("action")))))
      s["research_calls"] = s.value("research_calls", 0) + 1;
    if (basis.at("status") != "superseded" &&
        (tool == "output" || tool == "read_spill" || tool == "session_search" ||
         tool == "history"))
      s["recall_without_edit"] = s.value("recall_without_edit", 0) + 1;
    if (tool == "parallel" &&
        (basis["status"] == "partial" || basis["status"] == "failed"))
      s["failed_batches"] = s.value("failed_batches", 0) + 1;
    if (d.value("role", "") == "main" &&
        (tool == "read" || tool == "inspect" || tool == "shell") &&
        !basis.contains("applied") && !basis.value("tested", false))
      s["inspections"] = s.value("inspections", 0) + 1;
    if (basis.contains("applied"))
      for (const auto &path : basis.at("applied"))
        for (const auto &req : s["requirements"])
          if (req["status"] != "superseded" &&
              implementation_target(req, path)) {
            s["last_matching_edit"] = d.value("id", "");
            s["inspections"] = 0;
            s["research_calls"] = 0;
            s["failed_batches"] = 0;
            s["recall_without_edit"] = 0;
          }
  } else {
    return;
  }
  const auto &requests = s["requirements"];
  bool pending = any_of(requests.begin(), requests.end(), [](const Json &req) {
    return req["deliverable"] == "implement" &&
           (req["status"] == "planned" || req["status"] == "attempted" ||
            req["status"] == "investigated");
  });
  s["awaiting_edit"] = pending;
  s["edit_focus"] = pending && (s.value("research_stopped", false) ||
                                s.value("research_calls", 0) >= 16 ||
                                s.value("inspections", 0) >= 32 ||
                                s.value("failed_batches", 0) >= 2);
}

void supervise(Json &s, const Json &entry) {
  auto t = entry.at("type").get<string>();
  const auto &d = entry.at("data");
  auto time = entry.value("time_ms", 0LL);
  const auto in_goal = [&] {
    return s.contains("goal") && goal_is_active(s.at("goal"));
  };
  if (t == "goal") {
    const auto status = d.value("status", string{});
    if (status == "cleared" || status == "paused")
      s["priority"] = "standard";
  }
  if (t == "retry" && d.value("mode", "") == "restart")
    s.erase("intent");
  if (t == "prompt") {
    bool was_stopped = s.value("research_stopped", false);
    string previous;
    if (s.contains("goal") && s.at("goal").is_object())
      previous = s.at("goal").value("objective", "");
    auto text = d.value("text", "");
    bool replay =
        d.value("retry", false) ||
        (!previous.empty() &&
         text.find(previous.substr(0, min(previous.size(), size_t{96}))) !=
             string::npos);
    bool fresh = d.value("goal_start", !d.value("retry", false)) &&
                 !d.value("retry", false) && !replay && !apply_followup(text);
    s["hold_research_stop"] = was_stopped && !fresh;
    for (auto k : {"agents", "tools", "failures", "checks", "calls"})
      s[k] = Json::object();
    s["decisions"] = Json::array();
    s["receipts"] = Json::array();
    s["progress"] = Json::object();
    // A completed checkpoint clears pending work, never the session priority.
    // Old journals already carry the goal bit on the originating prompt.
    if (d.value("goal", false) &&
        (d.value("goal_start", !d.value("retry", false)) ||
         !in_goal()))
      s["goal"] = {{"id", d.value("id", "")},
                   {"objective", clipped(d.value("text", ""), 480)}};
    else if (in_goal() && !d.value("retry", false))
      push(s["goal"]["updates"],
           {{"kind", "follow-up"}, {"text", clipped(d.value("text", ""), 320)}},
           6);
    if (!was_stopped || fresh) {
      s["research_calls"] = 0;
      s["inspections"] = 0;
      s["failed_batches"] = 0;
      s["recall_without_edit"] = 0;
      s.erase("last_matching_edit");
      if (fresh)
        s["blocked_workers"] = Json::object();
    }
    s["priority"] = in_goal() ? "important" : "standard";
    s["requirements"] = requirements(d.value("text", ""));
    for (auto &r : s["requirements"])
      r["priority"] = s["priority"];
    s["turn"] = entry.value("attempt", 0UL);
    s["category"] =
        s["requirements"].empty()
            ? "answer"
            : s["requirements"].front().value("deliverable", "answer");
    // Keep bounded user context separate from generated reminders. Journal
    // replay reconstructs this even after multiple lossy compactions.
    if (!d.value("retry", false))
      push(s["intent"],
           {{"request", entry.value("request_id", d.value("id", ""))},
            {"text", clipped(d.value("text", ""), 480)}},
           5);
    s["observed_tools"] = Json::object();
    s["predictions"] = Json::object();
    s["request_id"] = entry.value("request_id", d.value("id", ""));
    for (auto &r : s["requirements"])
      for (auto &ref : r["depends_on"])
        push(s["graph"],
             {{"from", r["id"]},
              {"edge", "depends_on"},
              {"to", ref},
              {"request", s["request_id"]}},
             256);
    s["model"] = "";
    s["checks_ok"] = false;
    if (d.value("retry", false))
      s["recovering"] = true;
    else
      s["recovering"] = false;
    s["started_ms"] = time;
    s["run_status"] = "running";
    s["roster"] = Json::object();
    s["role_models"] = Json::object();
    s.erase("ended_ms");
    push(s["history"], "Request " + clipped(d.value("text", ""), 120), 20);
    for (auto &r : s["requirements"])
      push(s["graph"],
           {{"from", entry.value("request_id", "")},
            {"edge", "requires"},
            {"to", r["id"]},
            {"label", r["demand"]}},
           256);
  } else if (t == "steering_applied") {
    push(s["intent"],
         {{"request", s.value("request_id", "")},
          {"correction", clipped(d.value("text", ""), 480)}},
         5);
    if (in_goal())
      push(
          s["goal"]["updates"],
          {{"kind", "correction"}, {"text", clipped(d.value("text", ""), 480)}},
          6);
    for (auto &r : s["requirements"])
      if (r["status"] == "verified") {
        r["status"] =
            r["deliverable"] == "implement" ? "implemented" : "investigated";
        r.erase("checked");
      }
    push(s["graph"],
         {{"from", "correction"},
          {"edge", "revises"},
          {"to", s["turn"]},
          {"label", clipped(d.value("text", ""), 180)}},
         256);
    for (auto r : requirements(d.at("text"))) {
      r["id"] = "R" + to_string(s["requirements"].size() + 1);
      r["priority"] = s["priority"];
      r["depends_on"] = Json::array();
      if (r["deliverable"] == "deliver" || r["deliverable"] == "test")
        for (auto &prior : s["requirements"])
          if (prior["deliverable"] != "answer")
            r["depends_on"].push_back(prior["id"]);
      s["requirements"].push_back(r);
    }
    s["checks_ok"] = false;
    for (auto &check : s["checks"])
      check["passed"] = false;
    for (auto &receipt : s["receipts"])
      if (receipt.contains("tested"))
        receipt["tested"] = false;
    for (auto &hit : s["retrieval"])
      if (hit.value("stage", "") == "checked" && hit["turn"] == s["turn"]) {
        hit["checked"] = Json::object();
        hit["stage"] = "used";
      }
    for (auto &fact : s["facts"])
      if (fact.value("classification", "") == "derived" ||
          fact.value("tested", false) || fact.value("tool", "") == "contrast")
        fact["invalidated"] = "owner correction";
    push(s["history"], "Correction " + clipped(d.value("text", ""), 100), 20);
  } else if ((t == "edit_intent" || t == "edit_result") &&
             d.contains("cycle")) {
    push(s["why"], d.at("cycle"));
    push(s["graph"],
         {{"from", s["request_id"]},
          {"edge", t == "edit_intent" ? "plans" : "reviews"},
          {"to", d["snapshot"]}},
         256);
  } else if (t == "assignment") {
    const string role = d.at("role");
    s["agents"][role] = d;
    for (auto key : {"requests", "priced", "reported_usd", "tokens"})
      s["agents"][role].erase(key);
    // Keep only compact labels for the full turn. Handoffs are separately
    // bounded and can contain long reports, or belong to an earlier turn.
    s["roster"][role] = {{"id", d.value("id", role)},
                         {"specialist", d.value("specialist", "general")},
                         {"model", d.value("model", "")},
                         {"status", "running"}};
    push(s["graph"],
         {{"from", d["id"]}, {"edge", "assigned"}, {"to", d["role"]}}, 256);
  } else if (t == "assignment_outcome") {
    const string role = d.value("role", "");
    if (!role.empty() && s["agents"].contains(role) &&
        s["agents"][role].contains("model") &&
        s["agents"][role]["model"].is_string()) {
      auto &job = s["agents"][role];
      auto &stat = s["specialists"][job.at("model").get<string>()]
                    [job.value("specialist", "general")];
      if (!stat.is_object())
        stat = Json::object();
      auto status = worker_status(d);
      bool interrupted = status == "interrupted" || status == "cancelled";
      auto sample =
          interrupted ? stat : update_signal(stat, status == "fulfilled");
      sample["interruptions"] = stat.value("interruptions", 0) + interrupted;
      for (auto key : {"requests", "priced", "reported_usd", "tokens"})
        sample[key] = stat.value(key, 0.) + job.value(key, 0.);
      stat = std::move(sample);
    }
    if (d.value("required", false) && worker_status(d) == "failed" &&
        external_worker_failure(d.value("error", ""))) {
      auto id = d.value("id", "");
      if (!s.contains("blocked_workers") || !s["blocked_workers"].is_object())
        s["blocked_workers"] = Json::object();
      if (!id.empty())
        s["blocked_workers"][id] = "external";
      if (!role.empty() && s["agents"].contains(role)) {
        auto task = s["agents"][role].value("task", "");
        if (task.size() > 160)
          task.resize(160);
        if (!task.empty())
          s["blocked_workers"]["task:" + task] = "external";
      }
    }
    if (!role.empty() && s.contains("agents") && s["agents"].is_object())
      s["agents"].erase(role);
    // A dependency may be cancelled before it ever starts a worker.
    if (!role.empty() && s.contains("roster") && s["roster"].is_object() &&
        s["roster"].contains(role))
      s["roster"][role]["status"] = worker_status(d);
    push(s["handoffs"], d, 16);
  } else if (t == "call" && d.contains("id") && d.contains("call")) {
    auto id = d.value("id", "");
    if (!id.empty() && d["call"].is_object())
      s["tools"][id] = {
          {"role", d.value("role", "main")},
          {"tool", d["call"].value("name", "")},
          {"preview", d.value("preview", d["call"].value("name", ""))},
          {"started_ms", time}};
  } else if (t == "tool" && d.contains("basis")) {
    string id = d.value("id", ""), tool = d.value("tool", "");
    if (!id.empty() && s.contains("tools") && s["tools"].is_object())
      s["tools"].erase(id);
    Json row = d["basis"];
    row["id"] = id;
    if (!row.contains("tool") && !tool.empty())
      row["tool"] = tool;
    row["time_ms"] = time;
    row["role"] = d.at("role");
    row["turn"] = s["turn"];
    auto ok = row.at("status") == "ok";
    const auto scope =
        row.value("recovered", row.value("applied", Json::array()));
    if (row.value("view", "") == "verify" || !scope.empty())
      for (auto &fact : s["facts"])
        if (fact.value("view", "") == "verify")
          fact["invalidated"] = "recheck repository state";
    if (row.contains("command") && !ok)
      for (auto &old : s["facts"])
        if (old.contains("command") && old["command"] == row["command"] &&
            old["status"] == "ok")
          old["invalidated"] = "contradicted by " + id;
    if (!scope.empty()) {
      for (auto &previous : s["receipts"]) {
        if (previous.contains("delivered"))
          previous["delivered"] = false;
        if (previous.contains("tested"))
          previous["tested"] = false;
      }
      for (auto &r : s["requirements"]) {
        if ((r["deliverable"] == "deliver" || r["deliverable"] == "test") &&
            (r["status"] == "verified" || r["status"] == "delivered")) {
          r["status"] = "planned";
          r["receipts"] = Json::array();
          push(s["graph"],
               {{"from", id}, {"edge", "invalidates"}, {"to", r["id"]}}, 256);
        }
        if (r.contains("checked") && r["checked"].is_object())
          for (auto &path : scope)
            r["checked"].erase(path.get<string>());
      }
      for (auto &hit : s["retrieval"])
        if (hit.value("stage", "") == "checked" &&
            hit.value("turn", Json{}) == s["turn"] &&
            hit.contains("checked") && hit["checked"].is_object())
          for (auto &path : scope)
            if (hit["checked"].erase(path.get<string>()))
              hit["stage"] = "used";
    }
    push(s["facts"], row, 96);
    push(s["receipts"], row, 256);
    s["signals"][tool] = update_signal(s["signals"][tool], ok);
    s["observed_tools"][tool] = true;
    if (ok) {
      auto route = tool == "mcp_call" ? row.value("source", "") + "/" +
                                            row.value("operation", "")
                                      : "native/" + tool;
      if (s["predictions"].contains(route))
        s["predictions"][route]["followed"] = true;
    }
    auto &rate = s["signals"][tool];
    rate["reliability"] = rate["posterior"];
    rate["cost"] = min(1., d.value("elapsed_ms", 0.) / 30000.);
    if (row.contains("applied"))
      for (auto &path : row.at("applied"))
        push(s["graph"], {{"from", id}, {"edge", "modified"}, {"to", path}},
             256);
    push(s["graph"],
         {{"from", id},
          {"edge", ok ? "observed" : "failed"},
          {"to", row.value("path", tool)}},
         256);
    if (row.contains("uses"))
      for (auto &source : row.at("uses"))
        for (auto &hit : s["retrieval"])
          if (hit.value("id", "") == source.get<string>()) {
            hit["stage"] = "used";
            hit["edit"] = id;
            hit["applied"] = row["applied"];
            hit["turn"] = s["turn"];
            hit["checked"] = Json::object();
            push(s["graph"], {{"from", id}, {"edge", "cites"}, {"to", source}},
                 256);
          }
    if (tool == "read" || tool == "search" || tool == "web_search" ||
        tool == "mcp_call" || tool == "skills" || tool == "inspect" ||
        tool == "history")
      push(s["retrieval"], {{"id", id},
                            {"tool", tool},
                            {"stage", ok ? "opened" : "failed"},
                            {"elapsed_ms", d.value("elapsed_ms", 0LL)}},
           256);
    for (auto &r : s["requirements"]) {
      if (r["status"] == "superseded" || r.contains("reason"))
        continue;
      auto what = r.value("deliverable", "");
      bool changed = !scope.empty();
      bool check =
          s["checks"].contains(id) && s["checks"][id].value("passed", false);
      bool inspected = tool == "git" || tool == "read" || tool == "inspect" ||
                       tool == "search";
      bool ran = tool == "shell" && row.contains("exit") && row["exit"] == 0;
      if (what == "answer")
        continue;
      auto &targets = r["targets"];
      if (r.value("artifact", "") == "html") {
        auto includes_html = [&](const Json &paths) {
          return any_of(paths.begin(), paths.end(), [&](const auto &path) {
            return implementation_target(r, path);
          });
        };
        if ((changed && !includes_html(scope)) ||
            (check && !includes_html(s["checks"][id]["scope"])))
          continue;
      }
      if (!targets.empty() && what == "implement") {
        auto covers = [&](const Json &paths, const string &field) {
          bool matched = false;
          for (const auto &path : paths)
            if (find(targets.begin(), targets.end(), path) != targets.end()) {
              r[field][path.get<string>()] = id;
              matched = true;
            }
          return matched && r[field].size() == targets.size();
        };
        if (changed && !covers(scope, "implemented"))
          continue;
        if (check && !covers(s["checks"][id]["scope"], "checked"))
          continue;
      }
      if (what == "investigate" && !targets.empty() && inspected) {
        for (auto &path : targets)
          if (path == row.value("path", ""))
            r["seen"][path.get<string>()] = true;
        if (r.value("seen", Json::object()).size() != targets.size())
          continue;
      }
      if (r["status"] == "planned" && inspected && ok)
        r["status"] = "investigated";
      if (what == "investigate" && inspected && ok)
        r["status"] = "verified";
      else if (what == "implement" && changed)
        r["status"] = "implemented";
      else if (what == "implement" && check &&
               (r["status"] == "implemented" || s.value("recovering", false)))
        r["status"] = "verified";
      else if ((what == "test" && ran && row.value("tested", false)) ||
               (what == "deliver" && ok)) {
        if (what == "deliver") {
          if (!delivered(row, r.value("operation", ""),
                         r.value("destination", "")))
            continue;
        }
        bool ready = true;
        for (auto &ref : r["depends_on"])
          for (auto &prior : s["requirements"])
            if (prior["id"] == ref && prior["status"] != "verified" &&
                prior["status"] != "delivered")
              ready = false;
        if (!ready)
          continue;
        r["status"] = what == "test" ? "verified" : "delivered";
      } else if (!ok && r["status"] == "planned")
        r["status"] = "attempted";
      else
        continue;
      push(r["receipts"], id, 16);
      push(s["graph"], {{"from", r["id"]}, {"edge", "evidence"}, {"to", id}},
           256);
    }
  } else if (t == "claim") {
    auto row = d;
    row["turn"] = s["turn"];
    row["time_ms"] = time;
    if (auto old = d.value("supersedes", ""); !old.empty()) {
      for (auto &fact : s["facts"])
        if (fact.value("id", "") == old)
          fact["invalidated"] = "contradicted by claim " + d.value("id", "");
      push(s["graph"],
           {{"from", row.at("id")}, {"edge", "supersedes"}, {"to", old}}, 256);
    }
    push(s["facts"], row, 96);
    for (auto &src : d.at("sources"))
      push(s["graph"],
           {{"from", row.at("id")}, {"edge", "depends_on"}, {"to", src}}, 256);
  } else if (t == "request") {
    const auto role = d.value("role", "");
    if (s["agents"].contains(role)) {
      auto &job = s["agents"][role];
      // Older assignments record the worker model only on dispatch.
      if (d.contains("model") && d["model"].is_string())
        job["model"] = d["model"];
      job["requests"] = job.value("requests", 0) + 1;
    }
    if (s["roster"].contains(role))
      s["roster"][role]["model"] = d.value("model", "");
    else if (role == "main" || role == "decision" || role == "review")
      s["role_models"][role] = d.value("model", "");
    if (role == "main") {
      s["context"] = d;
      s["model"] = d.value("model", "");
    }
    if (d.value("role", "") == "decision")
      push(s["decisions"], "Evaluating " + d.value("model", "decision"), 8);
  } else if (t == "usage" && s["agents"].contains(d.value("role", ""))) {
    auto &job = s["agents"][d.value("role", "")];
    if (d.contains("usage")) {
      auto &u = d["usage"];
      for (auto key : {"input", "output"})
        if (u.contains(key) && u[key].is_number())
          job["tokens"] = job.value("tokens", 0.) + u[key].get<double>();
      if (u.contains("cost") && u["cost"].is_number()) {
        job["priced"] = job.value("priced", 0) + 1;
        job["reported_usd"] =
            job.value("reported_usd", 0.) + u["cost"].get<double>();
      }
    }
  } else if (t == "usage" && d.value("role", "") == "decision") {
    push(s["decision_log"], d);
    s["decisions"] = Json::array();
  } else if (t == "supervision" || t == "routing" || t == "review") {
    push(s["why"], d);
    if (t == "supervision" && d.value("phase", "") == "progress")
      s["progress"][d.value("role", "main")] = d;
    if (t == "supervision" || t == "review")
      push(s["graph"],
           {{"from", s["request_id"]},
            {"edge", t},
            {"to", d.value("phase", d.value("action", "review"))}},
           256);
    if (t == "routing") {
      auto lookup = d;
      lookup["request_id"] =
          entry.value("request_id", s.value("request_id", ""));
      push(s["retrieval"], std::move(lookup), 256);
      if (d.value("stage", "") == "deferred" && s.contains("category"))
        s["prefetch"][s["category"].get<string>()][d.at("route").get<string>()]
         ["cooldown"] = false;
      if (d.contains("server") && d.at("server").is_string()) {
        auto source = d.at("server").get<string>();
        // Partial or older routing events remain inspectable, but cannot
        // establish a fact, a graph edge or a prediction without a receipt.
        bool linked = d.contains("id") && d.at("id").is_string() &&
                      d.at("id") != "" && d.contains("tool") &&
                      d.at("tool").is_string() && d.at("tool") != "";
        if (linked) {
          auto route = source + "/" + d.at("tool").get<string>();
          s["predictions"][route] = {
              {"id", d.at("id")},
              {"elapsed_ms", d.value("elapsed_ms", 0.)},
              {"returned", d.value("stage", "") == "retrieved"}};
        }
        s["signals"][source] = update_signal(
            s["signals"][source], d.value("stage", "") == "retrieved");
        if (linked && d.value("stage", "") == "retrieved") {
          push(s["facts"], {{"id", d.at("id")},
                            {"source", source},
                            {"tool", d.at("tool")},
                            {"classification", "retrieved"},
                            {"status", "ok"},
                            {"turn", s["turn"]},
                            {"time_ms", time}});
          push(s["graph"],
               {{"from", d.at("id")},
                {"edge", "retrieved_from"},
                {"to", source}},
               256);
        }
      }
    }
  } else if (t == "check_invalidated") {
    auto ids = d.value("ids", set<string>{});
    auto paths = d.value("paths", set<string>{});
    for (auto &[id, check] : s["checks"].items()) {
      if (!d.contains("ids")) {
        for (auto &path : check["scope"])
          if (paths.contains(path.get<string>()))
            ids.insert(id);
      }
      if (ids.contains(id))
        check["passed"] = false;
    }
    s["checks_ok"] = any_of(s["checks"].begin(), s["checks"].end(),
                            [](auto &c) { return c.value("passed", false); });
    for (auto &receipt : s["receipts"])
      if (ids.contains(receipt.at("id").get<string>()))
        receipt["tested"] = false;
    for (auto &r : s["requirements"]) {
      bool stale = false;
      if (r.contains("receipts") && !r["receipts"].empty())
        stale = ids.contains(r["receipts"].back().get<string>());
      if (r.contains("checked") && r["checked"].is_object())
        for (auto &path : paths)
          stale |= r["checked"].erase(path) != 0;
      if (stale && r["status"] == "verified") {
        r["status"] =
            r["deliverable"] == "implement" ? "implemented" : "planned";
        push(s["graph"],
             {{"from", d["paths"]}, {"edge", "invalidates"}, {"to", r["id"]}},
             256);
      }
    }
    for (auto &hit : s["retrieval"])
      if (hit.value("stage", "") == "checked" && hit.contains("checked") &&
          hit["checked"].is_object())
        for (auto &path : paths)
          if (hit["checked"].erase(path))
            hit["stage"] = "used";
    push(s["why"], d);
  } else if (t == "evidence") {
    if (d.contains("failures") && d.at("failures").is_object()) {
      s["failures"] = d.at("failures");
    } else {
      if (!s.contains("failures") || !s.at("failures").is_object())
        s["failures"] = Json::object();
      if (d.contains("failures_added") && d.at("failures_added").is_object())
        for (const auto &[id, val] : d.at("failures_added").items())
          s["failures"][id] = val;
      if (d.contains("failures_removed") &&
          d.at("failures_removed").is_array())
        for (const auto &id : d.at("failures_removed"))
          if (id.is_string())
            s["failures"].erase(id.get_ref<const string &>());
    }
    for (auto &f : s["failures"])
      if (f.is_object())
        f.erase("signature");
    if (!s["failures"].empty())
      push(s["graph"],
           {{"from", s["request_id"]},
            {"edge", "unresolved"},
            {"to", clipped(dump(s["failures"]), 420)}},
           256);
  } else if (t == "check") {
    s["checks"][d.at("id").get<string>()] = d;
    if (d.value("passed", false)) {
      s["checks_ok"] = true;
      for (auto &hit : s["retrieval"])
        if (hit.value("stage", "") == "used" && hit["turn"] == s["turn"]) {
          for (auto &path : hit["applied"])
            if (find(d.at("scope").begin(), d.at("scope").end(), path) !=
                d.at("scope").end())
              hit["checked"][path.get<string>()] = d["id"];
          if (!hit["applied"].empty() &&
              hit["checked"].size() == hit["applied"].size())
            hit["stage"] = "checked";
        }
      for (auto &p : d.at("scope"))
        push(s["graph"],
             {{"from", d["id"]},
              {"edge", "checked"},
              {"to", p},
              {"level", d.value("level", "unknown")}},
             256);
    }
  } else if (t == "resume" && s.value("run_status", "") == "running") {
    s["run_status"] = "interrupted";
    s["ended_ms"] = s.value("last_event_ms", time);
    for (auto &agent : s["roster"])
      if (agent["status"] == "running")
        agent["status"] = "interrupted";
    s["agents"] = s["tools"] = Json::object();
  } else if (t == "turn_outcome") {
    s["run_status"] = d.value("status", "unknown");
    s["ended_ms"] = time;
    for (auto &agent : s["roster"])
      if (agent["status"] == "running")
        agent["status"] = "interrupted";
    if (s.contains("category") &&
        (s.value("checks_ok", false) || d.value("status", "") != "complete")) {
      auto &bucket = s["outcomes"][s["category"].get<string>()];
      bool accepted = d.value("status", "") == "complete";
      for (auto &[tool, _] : s["observed_tools"].items())
        bucket[tool] = update_signal(bucket[tool], accepted);
      for (auto &hit : s["retrieval"])
        if (hit.value("stage", "") == "checked" && hit["turn"] == s["turn"]) {
          hit["stage"] = accepted ? "verified_association" : "unverified";
          auto name = hit.value("server", hit.value("tool", ""));
          if (!name.empty())
            bucket["cited " + name] =
                update_signal(bucket["cited " + name], accepted);
        }
      string name = "model " + s.value("model", "");
      bucket[name] = update_signal(bucket[name], accepted);
      auto &combo =
          bucket[s["observed_tools"].contains("parallel") ? "delegated"
                                                          : "solo"];
      combo = update_signal(combo, accepted);
    }
    // Only count a prediction on an observed turn outcome. A real follow-up
    // or a checked citation is stronger evidence than a successful lookup.
    if (s.contains("category") && d.value("status", "") != "interrupted")
      for (auto &[route, prediction] : s["predictions"].items()) {
        auto &stat = s["prefetch"][s["category"].get<string>()][route];
        bool cited = any_of(
            s["retrieval"].begin(), s["retrieval"].end(), [&](auto &hit) {
              return hit.contains("id") && hit["id"] == prediction["id"] &&
                     hit.value("stage", "") == "verified_association";
            });
        bool used = prediction["returned"] == true &&
                    (cited || prediction.value("followed", false));
        double latency = prediction.at("elapsed_ms").get<double>();
        double old = stat.is_object() ? stat.value("mean_ms", 0.) : 0.;
        int failures =
            prediction["returned"] == true
                ? 0
                : (stat.is_object() ? stat.value("failures", 0) : 0) + 1;
        stat = update_signal(stat, used);
        stat["failures"] = failures;
        stat["cooldown"] = failures >= 3;
        stat["mean_ms"] =
            old + (latency - old) / stat.at("samples").get<double>();
        stat["utility"] = stat.at("posterior").get<double>() /
                          (1. + stat.at("mean_ms").get<double>() / 1000.);
      }
    push(s["history"],
         d.value("status", "") + " " + clipped(d.value("reason", ""), 160), 20);
    for (auto &r : s["requirements"]) {
      if (r["status"] == "superseded")
        continue;
      if (d["status"] != "complete" && r["status"] != "verified" &&
          r["status"] != "delivered")
        r["status"] = "blocked";
      else if (d["status"] == "complete" && r["deliverable"] == "answer")
        r["status"] = "delivered";
    }
    s["agents"] = s["tools"] = Json::object();
    s["decisions"] = Json::array();
  }
  track_implementation(s, t, d);
  activity(s, t, d);
  s["last_event_ms"] = time;
}
Json Journal::dashboard() const {
  lock_guard guard(lock);
  Json view = Json::object();
  for (auto key : {"agents", "tools"}) {
    view[key] = Json::array();
    if (monitor.contains(key))
      for (auto &x : monitor.at(key))
        view[key].push_back(x);
  }
  for (auto key : {"history", "decisions"})
    view[key] = monitor.value(key, Json::array());
  for (auto key : {"context", "failures"})
    view[key] = monitor.value(key, Json::object());
  view["started_ms"] = monitor.value("started_ms", 0LL);
  view["ended_ms"] = monitor.value("ended_ms", 0LL);
  view["goal"] = monitor.contains("goal") && has_goal_record(monitor.at("goal"));
  view["goal_active"] =
      monitor.contains("goal") && goal_is_active(monitor.at("goal"));
  view["work_mode"] = work_mode;
  view["agent_profile"] = agent_profile;
  view["todos"] = todos;
  view["open_requests"] = requests.size();
  view["run_status"] = monitor.value("run_status", "idle");
  if (view["goal"] == true && view["run_status"] == "complete" &&
      any_of(requests.begin(), requests.end(), [](const auto &entry) {
        return entry.second.value("goal", false);
      }))
    view["run_status"] = "unfinished";
  view["role_models"] = monitor.value("role_models", Json::object());
  view["roster"] = monitor.value("roster", Json::object());
  for (auto k : {"team", "yun", "requests", "last_models"})
    view[k] = monitor.value(k, Json::object());
  view["workers_used"] = monitor.value("workers_used", 0ULL);
  view["team_order"] = monitor.value("team_order", Json::array());
  view["services"] = totals.value("services", Json::object());
  view["mcp_calls"] = monitor.value("mcp_calls", 0ULL);
  view["mcp_tools"] = monitor.value("mcp_tools", Json::object());
  for (auto group : {"model_totals", "provider_totals"}) {
    auto &summary = view[group] = Json::object();
    if (totals.contains(group))
      for (const auto &[name, entry] : totals.at(group).items())
        for (auto field : {"rounds", "cost", "estimated_usd", "unpriced",
                           "unpriced_requests", "subscription_calls"})
          if (entry.contains(field))
            summary[name][field] = entry.at(field);
  }
  view["jobs"] = Json::array();
  if (monitor.contains("shell_jobs"))
    for (auto &row : monitor.at("shell_jobs"))
      if (row.at("status") == "running")
        view["jobs"].push_back(row);
  // Avoid copying every model's per-role prefix samples on each redraw.
  view["totals"] = Json::object();
  for (const auto &[key, value] : totals.items())
    if (!value.is_structured())
      view["totals"][key] = value;
  return view;
}
Json Journal::insights(const string &key) const {
  lock_guard guard(lock);
  return monitor.value(key, Json::array());
}
string durable_constraints(const Journal &log) {
  string out;
  auto add = [&](const string &line) {
    if (line.empty() || out.find(line) != string::npos)
      return;
    if (out.size() + line.size() + 1 > 4000)
      return;
    if (!out.empty() && out.back() != '\n')
      out.push_back('\n');
    out += line;
    if (out.back() != '\n')
      out.push_back('\n');
  };
  auto goal = log.insights("goal");
  if (goal.is_object()) {
    auto objective = goal.value("objective", "");
    if (!objective.empty())
      add("Goal: " + objective);
    if (goal.contains("updates") && goal.at("updates").is_array())
      for (const auto &item : goal.at("updates")) {
        if (!item.is_object())
          continue;
        auto text = item.value("text", "");
        if (text.empty())
          continue;
        add(string(item.value("kind", "") == "correction" ? "Correction: "
                                                         : "Follow-up: ") +
            text);
      }
  }
  auto intent = log.insights("intent");
  if (intent.is_array())
    for (const auto &item : intent) {
      if (!item.is_object())
        continue;
      if (item.contains("correction") && item.at("correction").is_string())
        add("Correction: " + item.at("correction").get<string>());
      else if (item.contains("text") && item.at("text").is_string())
        add("Request: " + item.at("text").get<string>());
    }
  Json findings = Json::array();
  auto facts = log.insights("facts");
  if (facts.is_array()) {
    for (size_t i = facts.size(); i-- > 0 && findings.size() < 8;) {
      const auto &fact = facts.at(i);
      if (!fact.is_object() || fact.value("status", "") != "ok" ||
          !fact.value("invalidated", "").empty())
        continue;
      string line;
      if (fact.contains("text") && fact.at("text").is_string())
        line = fact.at("text").get<string>();
      else if (fact.contains("path"))
        line = fact.value("tool", "read") + " " + fact.value("path", "");
      else if (fact.contains("command") && fact.at("command").is_string())
        line = fact.at("command").get<string>();
      if (line.empty())
        continue;
      findings.push_back("Finding: " + clipped(line, 1200));
    }
  }
  for (size_t i = findings.size(); i-- > 0;)
    add(findings.at(i).get<string>());
  if (log.insights("research_stopped") == true)
    add("Research is stopped. Do not search, browse, or delegate research. "
        "Apply the saved edit.");
  if (log.insights("spend_stopped") == true)
    add("Spending is stopped until the user allows more.");
  return out;
}
Json Journal::knowledge(const fs::path &root, const string &query) const {
  auto facts = insights("facts");
  map<string, string> state;
  Json rows = Json::array();
  auto turn = insights("turn");
  for (auto row : facts) {
    auto id = row.at("id").get<string>();
    auto classification = row.value("classification", "unknown");
    string reason = row.value("invalidated", "");
    if (row.contains("stamps")) {
      for (auto &[path, stamp] : row.at("stamps").items())
        if (stamp.is_null() || workspace_stamp(root, path) != stamp) {
          reason = "file changed or unavailable: " + path;
          break;
        }
      row.erase("stamps");
    }
    if (row.value("turn", Json(nullptr)) != turn &&
        row.value("tool", "") != "read" && classification == "observed" &&
        reason.empty())
      reason = "earlier request, recheck before reuse";
    if (classification == "derived") {
      for (auto &source : row.at("sources")) {
        auto key = source.get<string>();
        if (!state.contains(key) ||
            (state.at(key) != "observed" && state.at(key) != "derived")) {
          reason = "source no longer current: " + key;
          break;
        }
      }
    }
    if (!reason.empty()) {
      row["reason"] = reason;
      row["classification"] =
          reason.starts_with("contradicted") ? "contradicted" : "unknown";
    }
    state[id] = row.value("status", "ok") == "ok"
                    ? row.at("classification").get<string>()
                    : "unknown";
    if (query.empty() ||
        lower_ascii(dump(row)).find(lower_ascii(query)) != string::npos)
      rows.push_back(std::move(row));
  }
  reverse(rows.begin(), rows.end());
  return rows;
}
Json beliefs(const Json &facts) {
  Json rows = Json::array();
  size_t room = 1000;
  for (const auto &fact : facts) {
    if (fact.contains("tool") || !fact.contains("text"))
      continue;
    Json row = {{"id", fact.at("id")},
                {"classification", fact.at("classification")},
                {"text", clipped(fact.value("text", ""), 160)}};
    if (fact.contains("reason"))
      row["reason"] = clipped(fact.value("reason", ""), 100);
    const auto bytes = dump(row).size();
    if (bytes > room)
      break;
    room -= bytes;
    rows.push_back(std::move(row));
  }
  return rows;
}
string completion_gap(const Json &view, const string &answer) {
  string gaps;
  for (auto &r : view.at("requirements")) {
    if (r["deliverable"] == "answer" || r["status"] == "superseded" ||
        r["status"] == "verified" || r["status"] == "delivered")
      continue;
    auto type = r.value("deliverable", "");
    gaps += type == "test"        ? "No passing check for "
            : type == "implement" ? "No verified change for "
            : type == "deliver"   ? "No confirmed delivery for "
                                  : "No findings for ";
    gaps += r.value("id", "") + " “" + clipped(r.value("demand", ""), 120) +
            "”. ";
  }
  string text = lower_ascii(answer);
  static const regex claims(
      R"(\b(i (have )?(deployed|published|pushed|uploaded)|successfully (deployed|published|pushed|uploaded)|deployment succeeded)\b)");
  static const regex passed(
      R"(\b(tests? (are |have )?(green|passed|pass)|all checks passed|i ran (the )?tests)\b)");
  bool tests = false;
  for (auto &r : view.at("receipts")) {

    tests |= r.value("tool", "") == "shell" && r.value("status", "") == "ok" &&
             r.value("tested", false);
  }
  static const regex actions(
      R"(\b(pushed|deployed|published|uploaded|sent|deployment succeeded)\b(?:\s{1,16}to\s{1,16}([a-z0-9_./:-]{1,256}))?)");
  if (matches(text, claims))
    for (sregex_iterator it(text.begin(), text.end(), actions), end; it != end;
         ++it) {
      string op = (*it)[1].str(), target = (*it)[2].str();
      if (op == "deployment succeeded")
        op = "deploy";
      else if (op == "sent")
        op = "send";
      else
        op.resize(op.size() - 2);
      while (!target.empty() && target.back() == '.')
        target.pop_back();
      auto &receipts = view.at("receipts");
      if (none_of(receipts.begin(), receipts.end(),
                  [&](auto &r) { return delivered(r, op, target); }))
        gaps +=
            "No confirmed external delivery for " + op + " " + target + ". ";
    }
  static const regex blocked(
      R"(^[ *#_-]{0,32}(?:blocked|incomplete|unverified|partially complete|remaining blocker)[ *#_-]{0,32}(?:[.:]|$))",
      regex::multiline);
  if (matches(text, blocked) && gaps.empty())
    gaps += "The answer reports unfinished work. ";
  if (!tests && matches(text, passed))
    gaps += "No passing test receipt. ";
  static const regex wrote(
      R"(\b(i (have )?(created|edited|modified|updated|fixed|implemented|deleted|renamed) (the |a )?(file|code|function|script|[a-z0-9_-]{1,255}\.[a-z]{1,16}))\b)");
  static const regex unavailable(
      R"(\b(no tools available|tool is unavailable|i (cannot|can't) access (the )?(file|repository|tools))\b)");
  bool edited = false, discovered = false;
  for (auto &r : view.at("receipts")) {
    edited |= r.contains("applied") && !r.at("applied").empty();
    auto tool = r.value("tool", "");
    discovered |= tool == "read" || tool == "search" || tool == "mcp_list" ||
                  tool == "skills" || tool == "inspect" || tool == "git";
  }
  if (!edited && matches(text, wrote))
    gaps += "No matching edit receipt. ";
  // An offline shell cannot establish that the separate Git reader failed.
  static const regex overlay(
      R"((offline (shell|overlay)|without \.git|no \.git|lacks \.git))");
  static const regex skipped_git(
      R"((not (re-)?verified|could(n't| not) (re-)?verify|unable to (re-)?verify|cannot (re-)?verify))");
  if (matches(text, overlay) && matches(text, skipped_git) &&
      (text.find("git diff") != string::npos ||
       text.find("github") != string::npos)) {
    bool attempted = false;
    for (auto &receipt : view.at("receipts"))
      if (receipt.value("tool", "") == "git" &&
          receipt.value("view", "") == "verify")
        attempted = true;
    if (!attempted)
      gaps += "The offline shell does not limit the Git tool. Check the real "
              "checkout with git view diff or status. For authorized GitHub "
              "checks use git view verify. ";
  }
  if (!discovered && matches(text, unavailable))
    gaps += "Check available tools before reporting inability. ";
  return clipped(gaps, 1000);
}
} // namespace mk
