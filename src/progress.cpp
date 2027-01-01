#include "progress.hpp"
#include <algorithm>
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
    if (reported || (!estimate && !unknown && !subscription))
      out << '$' << reported;
    if (estimate)
      out << (reported ? " + ~$" : "~$") << estimate;
    if (unknown)
      out << " (" << unknown << " unpriced)";
    if (subscription)
      out << " (" << subscription << " subscription)";
    return out.str();
  }
};
} // namespace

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
            "use plain reads when sufficient";
  if (team)
    note += ". Check handoffs before delegating again. Change failed methods";
  note += ". Continue only for a specific gap or required check. Keep progress "
          "in English.";
  since_update = browser_scripts = 0;
  interval_cost = 0;
  return note;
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
