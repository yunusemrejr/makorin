#include "accounting.hpp"
#include <cmath>
#include <ctime>
namespace mk {
using namespace std;
namespace {
bool amount(const Json &v) {
  return v.is_number() && isfinite(v.get<double>()) && v.get<double>() >= 0;
}
bool subscription(const string &m) {
  return m.starts_with("chatgpt/") || m.starts_with("gemini/");
}
Json rates(const Json &cfg, const string &model) {
  if (!cfg.contains("rates") || !cfg.at("rates").contains(model))
    return Json::object();
  auto r = cfg.at("rates").at(model);
  if (r.contains("peak_multiplier")) {
    time_t stamp = time(nullptr);
    tm utc{};
    gmtime_r(&stamp, &utc);
    if (utc.tm_wday >= 1 && utc.tm_wday <= 5 &&
        ((utc.tm_hour >= 1 && utc.tm_hour < 4) ||
         (utc.tm_hour >= 6 && utc.tm_hour < 10)))
      for (auto k : {"input", "cached", "output"})
        if (r.contains(k))
          r[k] = r.at(k).get<double>() * r.at("peak_multiplier").get<double>();
  }
  return r;
}
} // namespace
void validate_settings(const Json &c) {
  auto e = c.value("effort", "auto");
  if (e != "auto" && e != "low" && e != "medium" && e != "high")
    throw invalid_argument("Invalid effort. Choose auto, low, medium or high.");
  if (c.contains("budget_usd") && !amount(c.at("budget_usd")))
    throw invalid_argument("budget_usd must be finite and nonnegative");
  auto policy = c.value("unpriced_policy", "serialize");
  if (policy != "warn" && policy != "serialize" && policy != "stop")
    throw invalid_argument("unpriced_policy must be warn, serialize or stop");
  for (auto key : {"max_output_tokens", "context_bytes", "max_rounds"})
    if (c.contains(key) && (!c.at(key).is_number_integer() || c.at(key) <= 0 ||
                            c.at(key) > 4000000))
      throw invalid_argument(string(key) +
                             " must be a positive bounded integer");
  if (!c.contains("rates"))
    return;
  if (!c.at("rates").is_object())
    throw invalid_argument("rates must be an object");
  for (auto &[id, r] : c.at("rates").items()) {
    if (!r.is_object() || !r.contains("input"))
      throw invalid_argument("Missing input rate for " + id);
    for (auto k : {"input", "output", "cached", "peak_multiplier"})
      if (r.contains(k) && !amount(r.at(k)))
        throw invalid_argument("Invalid " + string(k) + " rate for " + id);
    for (auto k : {"model", "decision_model", "sub_model", "review_model"})
      if (c.value(k, "") == id && !r.contains("output"))
        throw invalid_argument("Missing output rate for " + id);
  }
}
Json receipt(const Json &cfg, const string &model, Json u, bool embedding) {
  if (!u.is_object())
    u = Json::object();
  u.erase("estimated_usd");
  u.erase("invalid_fields");
  u.erase("reserved_unknown_usd");
  for (auto key : {"input", "output", "cached", "cost"}) {
    if (!amount(u[key])) {
      if (!u[key].is_null())
        u["invalid_fields"].push_back(key);
      u[key] = nullptr;
    }
  }
  if (u["cached"].is_number() &&
      (!u["input"].is_number() || u["cached"] > u["input"])) {
    u["invalid_fields"].push_back("cached");
    u["cached"] = nullptr;
  }
  u.erase("estimated_savings_usd");
  if (u["cached"].is_number() && !subscription(model)) {
    auto r = rates(cfg,model);
    if (r.contains("input") && r.contains("cached")) {
      double savings = (r["input"].get<double>() - r["cached"].get<double>()) * u["cached"].get<double>() / 1e6;
      if (isfinite(savings)) u["estimated_savings_usd"] = savings;
    }
  }
  if (u["cost"].is_number() || !u["input"].is_number() || subscription(model) ||
      (!embedding && !u["output"].is_number()))
    return u;
  try {
    auto r = rates(cfg, model);
    if (r.empty())
      return u;
    double in = u["input"],
           cached = u["cached"].is_number() ? u["cached"].get<double>() : 0;
    double input = r.at("input");
    double estimate =
        ((in - cached) * input + cached * r.value("cached", input) +
         (embedding
              ? 0
              : u["output"].get<double>() * r.at("output").get<double>())) /
        1e6;
    if (isfinite(estimate) && estimate >= 0)
      u["estimated_usd"] = estimate;
    else
      u["pricing_error"] = "Invalid estimate";
  } catch (const Json::exception &) {
    u["pricing_error"] = "Incomplete rates";
  }
  return u;
}
Admission::Ticket::~Ticket() {
  lock_guard guard(owner.mutex);
  owner.reserved -= amount;
  if (!--owner.active) {
    owner.reserved = 0;
    owner.exclusive = false;
  }
  owner.changed.notify_all();
}
Admission::Ticket Admission::enter(const Json &cfg, Journal &log,
                                   const string &model, size_t bytes,
                                   bool embedding) {
  double limit = cfg.value("budget_usd", 0.);
  if (cfg.contains("budget_usd") && limit == 0)
    throw runtime_error("Session budget is zero. No model calls admitted.");
  auto price = rates(cfg, model);
  bool prepaid = subscription(model);
  bool known = price.contains("input") &&
               (embedding || (price.contains("output") &&
                              cfg.contains("max_output_tokens")));
  if (!embedding && !price.empty() && !price.contains("output"))
    throw invalid_argument("Missing output rate for " + model);
  auto policy = cfg.value("unpriced_policy", "serialize");
  double hold = 0;
  bool serial = false;
  if (limit > 0 && !prepaid) {
    if (known) {
      double input = price.at("input");
      hold = (bytes * max(input, price.value("cached", input)) +
              (embedding ? 0.
                         : price.at("output").get<double>() *
                               cfg.at("max_output_tokens").get<double>())) /
             1e6;
    } else {
      if (policy == "stop")
        throw runtime_error("No bounded price for " + model);
      serial = policy == "serialize";
    }
  }
  unique_lock guard(mutex);
  if (limit > 0) {
    while (true) {
      if (interrupted)
        throw runtime_error("Cancelled");
      auto totals = log.stats();
      if (policy == "stop" && (totals.value("unpriced_requests", 0.) > 0 ||
                               totals.value("unpriced", 0.) > 0))
        throw runtime_error(
            "An earlier request has unknown cost. Inspect /usage before "
            "continuing with a different budget policy.");
      double spent = totals.value("reserved_unknown_usd", 0.) +
                     totals.value("cost", 0.) +
                     totals.value("estimated_usd", 0.);
      if (spent >= limit || spent + hold > limit)
        throw runtime_error("Reported session budget reached or reservation "
                            "exceeds remaining budget");
      if (!exclusive && (!serial || !active) &&
          spent + reserved + hold <= limit)
        break;
      changed.wait_for(guard, chrono::milliseconds(100));
    }
    log.event("admission", {{"model", model},
                            {"reserved_usd", hold},
                            {"priced", known},
                            {"subscription", prepaid},
                            {"serialized", serial},
                            {"policy", policy}});
  }
  ++active;
  reserved += hold;
  exclusive = serial;
  return Ticket(*this, hold);
}
} // namespace mk
