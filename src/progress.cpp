#include "progress.hpp"
#include "supervision.hpp"
#include <algorithm>
#include <cctype>
#include <cmath>
#include <sstream>

namespace mk {
using namespace std;
namespace {
struct Spend {
  double reported = 0, estimate = 0;
  size_t unknown = 0, subscription = 0;
  void add(const Json &row) {
    reported += row.value("cost", 0.);
    estimate += row.value("estimated_usd", 0.);
    unknown += row.value("unpriced", 0.) + row.value("unpriced_requests", 0.);
    subscription += row.value("subscription_calls", 0.);
  }
  string label() const {
    ostringstream out;
    bool wrote = false;
    if (reported || (!estimate && !unknown && !subscription)) {
      out << '$' << reported;
      wrote = true;
    }
    if (estimate) {
      out << (wrote ? " + ~$" : "~$") << estimate;
      wrote = true;
    }
    if (unknown) {
      if (wrote)
        out << ' ';
      out << '(' << unknown << " unpriced)";
      wrote = true;
    }
    if (subscription) {
      if (wrote)
        out << ' ';
      out << '(' << subscription << " subscription)";
    }
    return out.str();
  }
};
string fold_query(string value) {
  for (char &c : value)
    if (c == '+')
      c = ' ';
  value = lower_ascii(value);
  string out;
  bool gap = false;
  for (unsigned char c : value) {
    if (c <= ' ') {
      gap = !out.empty();
      continue;
    }
    if (gap) {
      out.push_back(' ');
      gap = false;
    }
    out.push_back(static_cast<char>(c));
  }
  if (out.size() > 80)
    out.resize(80);
  return out;
}
void add_subject(vector<string> &subjects, const string &key) {
  if (!key.empty() && find(subjects.begin(), subjects.end(), key) == subjects.end())
    subjects.push_back(key);
}
void add_queries(const string &text, vector<string> &subjects, bool &saw_query) {
  auto lower = lower_ascii(text);
  for (string marker : {"query=", "q="}) {
    for (size_t pos = 0; (pos = lower.find(marker, pos)) != string::npos;) {
      if (marker == "q=" && pos > 0) {
        unsigned char prev = static_cast<unsigned char>(lower[pos - 1]);
        if (isalnum(prev) || prev == '_') {
          pos += marker.size();
          continue;
        }
      }
      size_t start = pos + marker.size();
      size_t end = start;
      while (end < text.size() && string("&\"'\n )>").find(text[end]) == string::npos)
        ++end;
      auto value = fold_query(text.substr(start, end - start));
      if (!value.empty()) {
        add_subject(subjects, "q:" + value);
        saw_query = true;
      }
      pos = end;
    }
  }
  for (size_t pos = 0; (pos = lower.find("http", pos)) != string::npos;) {
    bool https = lower.compare(pos, 8, "https://") == 0;
    bool http = lower.compare(pos, 7, "http://") == 0;
    if (!https && !http) {
      pos += 4;
      continue;
    }
    size_t start = pos;
    size_t end = start;
    while (end < text.size() && !isspace(static_cast<unsigned char>(text[end])) &&
           string("\"')>").find(text[end]) == string::npos)
      ++end;
    if (!saw_query) {
      auto url = lower.substr(start, end - start);
      auto host = url.find("://");
      if (host != string::npos) {
        host += 3;
        auto cut = url.find_first_of("?#", host);
        auto path = url.substr(host, cut == string::npos ? string::npos : cut - host);
        if (!path.empty() && path.find('@') == string::npos)
          add_subject(subjects, "url:" + path);
      }
    }
    pos = end;
  }
}
void walk_text(const Json &value, vector<string> &subjects, bool &saw_query) {
  if (value.is_string())
    add_queries(value.get_ref<const string &>(), subjects, saw_query);
  else if (value.is_object() || value.is_array())
    for (const auto &child : value)
      walk_text(child, subjects, saw_query);
}
} // namespace

string ResearchGate::advice() {
  return "Stop researching and apply the evidence already gathered";
}
string ResearchGate::admit(const vector<string> &subjects) const {
  for (const auto &subject : subjects)
    if (dry.contains(subject) || closed.contains(subject))
      return "Research paused. Triggered by automatic research throttle: "
             "this subject was already investigated without new evidence. "
             "Apply the evidence already gathered or edit the local files. "
             "Do not dispatch this research again.";
  return {};
}
void ResearchGate::note(const vector<string> &subjects, bool fresh) {
  for (const auto &subject : subjects) {
    if (fresh) {
      dry.erase(subject);
      closed.erase(subject);
    } else
      dry.insert(subject);
  }
}
void ResearchGate::settle(const vector<string> &subjects) {
  for (const auto &subject : subjects)
    closed.insert(subject);
}
void ResearchGate::applied() {
  dry.clear();
  closed.clear();
}
vector<string> research_subjects(const string &tool, const Json &args) {
  vector<string> subjects;
  if (!args.is_object())
    return subjects;
  if (tool != "parallel" && !research_observation(tool, args))
    return subjects;
  bool saw_query = false;
  if (tool == "parallel" && args.contains("tasks") && args.at("tasks").is_array()) {
    for (const auto &task : args.at("tasks")) {
      string text;
      if (task.is_string())
        text = task.get<string>();
      else if (task.is_object() && task.contains("task") && task.at("task").is_string())
        text = task.at("task").get<string>();
      auto before = subjects.size();
      add_queries(text, subjects, saw_query);
      if (subjects.size() == before && !trim(text).empty()) {
        auto folded = lower_ascii(trim(text));
        if (folded.size() > 160)
          folded.resize(160);
        add_subject(subjects, "task:" + folded);
      }
    }
    return subjects;
  }
  walk_text(args, subjects, saw_query);
  if (subjects.empty() && (tool == "web_search" || tool == "search") &&
      args.contains("query") && args.at("query").is_string()) {
    auto value = fold_query(args.at("query").get<string>());
    if (!value.empty())
      add_subject(subjects, "q:" + value);
  }
  if (subjects.empty() && tool == "mcp_call") {
    auto field = [](const Json &obj, const char *key) {
      return obj.contains(key) && obj.at(key).is_string() ? obj.at(key).get<string>()
                                                         : string{};
    };
    string action, tab;
    if (args.contains("args") && args.at("args").is_object()) {
      action = field(args.at("args"), "action");
      tab = field(args.at("args"), "tab");
    }
    add_subject(subjects, "mcp:" + field(args, "server") + "/" +
                              field(args, "tool") + "/" + action +
                              (tab.empty() ? "" : "/" + tab));
  }
  return subjects;
}

// Keep the original receipt intact in storage. Annotate only the model's
// copy, without splitting a tool-call group or changing the cached prefix.
void append_runtime_advice(Json &message, const string &advice) {
  auto &body = message.at("content").get_ref<string &>();
  auto data = Json::parse(body, nullptr, false);
  Json &target = data.is_array() && !data.empty() ? data.front() : data;
  // Directive acknowledgement checks for the exact delivered body.
  if (target.is_object() && !target.contains("volatile") &&
      (target.contains("receipt_id") || target.contains("batch_receipt_id"))) {
    target["runtime_advice"] = advice;
    body = dump(data);
  } else {
    body = "Runtime observation: " + advice + "\nTool result:\n" + body;
  }
}

// The cadence is local to this loop. The amounts include other workers,
// independent reviews, late pricing and earlier attempts in this session.
string ProgressWatch::spending(const Journal &log, const Json &calls,
                               const Json &usage, double limit, bool stalled) {
  bool team = false;
  for (const auto &call : calls) {
    team |= call.at("name") == "parallel";
    const auto &a = call.at("args");
    if (call.at("name") == "mcp_call" && a.is_object() &&
        a.contains("server") && a.at("server") == "yunuschrome" &&
        a.contains("args") && a.at("args").is_object() &&
        a.at("args").contains("action") && a.at("args").at("action") == "eval")
      ++browser_scripts;
  }
  for (auto key : {"cost", "estimated_usd"})
    if (usage.contains(key) && usage.at(key).is_number()) {
      interval_cost += usage.at(key).get<double>();
      break;
    }
  ++since_update;
  const double step = limit > 0 ? min(.05, limit / 10) : .05;
  if (!team && !stalled && since_update < 8 && browser_scripts < 4 &&
      interval_cost < step)
    return {};
  const auto stats = log.stats();
  Spend total;
  total.add(stats);
  map<string, Spend> roles;
  if (stats.contains("by_model"))
    for (const auto &model : stats.at("by_model"))
      for (const auto &[role, row] : model.items())
        roles[role.starts_with("worker-") ? "workers" : role].add(row);
  string note = "Session spend " + total.label();
  for (const auto &[role, part] : roles)
    note += ", " + role + " " + part.label();
  if (limit > 0) {
    ostringstream cap;
    cap << ". Limit $" << limit;
    note += cap.str();
    if (total.reported + total.estimate >= limit * .8)
      note += ". Near the limit. Prioritize open requirements and verification";
  }
  if (browser_scripts >= 4)
    note += ". Repeated browser scripts require reviews. Reuse results or "
            "use plain reads when sufficient. " +
            ResearchGate::advice();
  if (team)
    note += ". Check handoffs before delegating again. Change failed methods";
  if (browser_scripts >= 4)
    note += ". Keep progress in English.";
  else
    note += ". Continue only for a specific gap or required check. Keep "
            "progress in English.";
  // The repeat count is the evidence. Clearing it here made the warning a loop.
  since_update = 0;
  interval_cost = 0;
  return note;
}
void ProgressWatch::reset_for_correction() {
  auto scripts = browser_scripts;
  *this = ProgressWatch{};
  browser_scripts = scripts;
}

bool ProgressWatch::observe(const string &tool, const Json &result,
                            const Json &basis) {
  if (basis.value("classification", "") == "assumed" || tool == "shell_job" ||
      tool == "resources" || basis.value("status", "") == "failed" ||
      basis.value("status", "") == "superseded")
    return false;
  if (result.is_object() &&
      ((tool == "read" && result.contains("count") && result["count"] == 0) ||
       (tool == "inspect" && result.contains("results") &&
        result["results"].empty())))
    return false;
  auto value = result;
  if (value.is_object()) {
    for (auto field : {"elapsed_ms", "checked_ms", "time_ms", "receipt_id"})
      value.erase(field);
  }
  auto fingerprint = hash<string>{}(tool + '\0' + dump(value));
  if (find(seen.begin(), seen.end(), fingerprint) != seen.end())
    return false;
  seen.push_back(fingerprint);
  if (seen.size() > 64)
    seen.pop_front();
  return true;
}
Json ProgressWatch::finish(bool fresh, bool waiting, unsigned long version,
                           size_t fulfilled, const Json &usage) {
  bool changed = version != revision || fulfilled > satisfied;
  revision = version;
  satisfied = fulfilled;
  if (fresh || changed || waiting) {
    bool resumed = quiet >= 2;
    quiet = tokens = metered = 0;
    estimates = 0;
    spend = estimated = 0;
    return resumed ? Json{{"action", waiting ? "waiting" : "progress resumed"}}
                   : Json(nullptr);
  }
  ++quiet;
  for (auto field : {"input", "output"})
    if (usage.contains(field) && usage[field].is_number_integer() &&
        usage[field] >= 0)
      tokens += usage[field].get<size_t>();
  for (auto key : {"cost", "estimated_usd"}) {
    if (!usage.contains(key) || !usage[key].is_number())
      continue;
    const double amount = usage[key];
    if (!isfinite(amount) || amount < 0)
      continue;
    if (string_view(key) == "cost") {
      ++metered;
      spend += amount;
    } else {
      ++estimates;
      estimated += amount;
    }
    break;
  }
  if (quiet != 2 && (quiet < 5 || quiet % 5 != 0))
    return nullptr;
  return {{"action", quiet == 2 ? "change approach" : "reassess blockers"},
          {"rounds_without_new_evidence", quiet},
          {"fulfilled", fulfilled},
          {"reported_tokens", tokens},
          {"priced_rounds", metered + estimates},
          {"estimated_usd", estimates ? Json(estimated) : Json(nullptr)},
          {"reported_usd", metered ? Json(spend) : Json(nullptr)}};
}
} // namespace mk
