#include "progress.hpp"
#include <algorithm>
#include <cmath>

namespace mk {
using namespace std;
bool ProgressWatch::observe(const string &tool, const Json &result,
                            const Json &basis) {
  if (basis.value("classification", "") == "assumed" || tool == "shell_job" ||
      tool == "resources" || basis.value("status", "") == "superseded")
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
    spend = 0;
    return resumed ? Json{{"action", waiting ? "waiting" : "progress resumed"}}
                   : Json(nullptr);
  }
  ++quiet;
  for (auto field : {"input", "output"})
    if (usage.contains(field) && usage[field].is_number_integer() &&
        usage[field] >= 0)
      tokens += usage[field].get<size_t>();
  if (usage.contains("cost") && usage["cost"].is_number()) {
    double c = usage["cost"].get<double>();
    if (isfinite(c) && c >= 0.) {
      ++metered;
      spend += c;
    }
  }
  if (quiet != 2 && (quiet < 5 || quiet % 5 != 0))
    return nullptr;
  return {{"action", quiet == 2 ? "change approach" : "reassess blockers"},
          {"rounds_without_new_evidence", quiet},
          {"fulfilled", fulfilled},
          {"reported_tokens", tokens},
          {"priced_rounds", metered},
          {"reported_usd", metered ? Json(spend) : Json(nullptr)}};
}
} // namespace mk
