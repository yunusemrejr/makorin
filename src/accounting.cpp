#include "accounting.hpp"
#include "execution_mode.hpp"
#include "lsp.hpp"
#include "provider.hpp"
#include "text_actions.hpp"
#include <cmath>
#include <ctime>
#include <optional>
namespace mk {
using namespace std;
namespace {
constexpr unsigned long long kMinAutocompactTokens = 10000ULL;
bool amount(const Json &v) {
  return v.is_number() && isfinite(v.get<double>()) && v.get<double>() >= 0;
}
optional<unsigned long long> positive_int(const Json &v) {
  if (!v.is_number_integer())
    return nullopt;
  if (v.is_number_unsigned()) {
    const auto u = v.get<unsigned long long>();
    return u > 0 ? optional<unsigned long long>(u) : nullopt;
  }
  const auto s = v.get<long long>();
  return s > 0 ? optional<unsigned long long>(static_cast<unsigned long long>(s))
               : nullopt;
}
bool subscription(const string &m) {
  return m.starts_with("chatgpt/") || m.starts_with("gemini/") || m.starts_with("grok/");
}
optional<unsigned long long> catalog_max_output(const Json &cfg,
                                                const string &model) {
  if (!cfg.is_object())
    return nullopt;
  try {
    const Json caps = capabilities(cfg, model);
    if (caps.is_object() && caps.contains("max_output")) {
      if (auto cap = positive_int(caps["max_output"]))
        return cap;
    }
  } catch (const exception &) {
    // Unroutable or mock models may fail capabilities(); check inventory below.
  }
  const auto slash = model.find('/');
  if (slash != string::npos && cfg.contains("_session_inventory") &&
      cfg["_session_inventory"].is_object()) {
    const string provider = model.substr(0, slash);
    const auto &inv = cfg["_session_inventory"];
    if (inv.contains(provider) && inv[provider].is_object() &&
        inv[provider].contains("metadata") &&
        inv[provider]["metadata"].is_object() &&
        inv[provider]["metadata"].contains(model) &&
        inv[provider]["metadata"][model].is_object()) {
      const auto &meta = inv[provider]["metadata"][model];
      for (const char *field : {"max_output", "max_output_tokens"}) {
        if (meta.contains(field)) {
          if (auto cap = positive_int(meta[field]))
            return cap;
        }
      }
    }
  }
  return nullopt;
}
Json rates(const Json &cfg, const string &model, bool embedding) {
  if (!cfg.is_object())
    return Json::object();
  if (cfg.contains("rates") && cfg["rates"].is_object() &&
      cfg["rates"].contains(model) && cfg["rates"][model].is_object()) {
    auto r = cfg["rates"][model];
    if (r.contains("peak_multiplier") && amount(r["peak_multiplier"])) {
      time_t stamp = time(nullptr);
      tm utc{};
      gmtime_r(&stamp, &utc);
      if (utc.tm_wday >= 1 && utc.tm_wday <= 5 &&
          ((utc.tm_hour >= 1 && utc.tm_hour < 4) ||
           (utc.tm_hour >= 6 && utc.tm_hour < 10))) {
        double mult = r["peak_multiplier"].get<double>();
        for (auto k : {"input", "cached", "cache_write", "output"})
          if (r.contains(k) && amount(r[k]))
            r[k] = r[k].get<double>() * mult;
      }
    }
    return r;
  }
  auto slash = model.find('/');
  if (slash != string::npos && cfg.contains("_session_inventory") &&
      cfg["_session_inventory"].is_object()) {
    const string provider = model.substr(0, slash);
    const auto &inv = cfg["_session_inventory"];
    if (inv.contains(provider) && inv[provider].is_object()) {
      const auto &entry = inv[provider];
      if (entry.contains("metadata") && entry["metadata"].is_object() &&
          entry["metadata"].contains(model) &&
          entry["metadata"][model].is_object()) {
        const auto &meta = entry["metadata"][model];
        if (meta.contains("pricing_usd_per_token") &&
            meta["pricing_usd_per_token"].is_object()) {
          const auto &p = meta["pricing_usd_per_token"];
          Json r = Json::object();
          auto scaled = [&](const char *field, const char *dest) {
            if (!p.contains(field) || !amount(p[field]))
              return;
            double v = p[field].get<double>() * 1e6;
            if (isfinite(v) && v >= 0)
              r[dest] = v;
          };
          scaled("prompt", "input");
          scaled("completion", "output");
          if (p.contains("input_cache_read") && amount(p["input_cache_read"]))
            scaled("input_cache_read", "cached");
          else
            scaled("cached_input", "cached");
          scaled("input_cache_write", "cache_write");
          if (r.contains("input") && (embedding || r.contains("output")))
            return r;
        }
      }
    }
  }
  return Json::object();
}
} // namespace
void validate_settings(const Json &c) {
  if (!c.is_object())
    throw invalid_argument("Settings must be an object");
  auto e = c.contains("effort") ? (c["effort"].is_string()
                                       ? c["effort"].get<string>()
                                       : string())
                                : string("auto");
  if (e != "auto" && e != "low" && e != "medium" && e != "high" &&
      e != "xhigh" && e != "max")
    throw invalid_argument(
        "Invalid effort. Choose auto, low, medium, high, xhigh or max.");
  if (c.contains("budget_usd") && !amount(c.at("budget_usd")))
    throw invalid_argument("budget_usd must be finite and nonnegative");
  auto policy = c.contains("unpriced_policy")
                    ? (c["unpriced_policy"].is_string()
                           ? c["unpriced_policy"].get<string>()
                           : string())
                    : string("serialize");
  if (policy != "warn" && policy != "serialize" && policy != "stop")
    throw invalid_argument("unpriced_policy must be warn, serialize or stop");
  for (auto key : {"max_output_tokens", "context_bytes", "max_rounds"})
    if (c.contains(key) && (!c.at(key).is_number_integer() || c.at(key) <= 0 ||
                            c.at(key) > 4000000))
      throw invalid_argument(string(key) +
                             " must be a positive bounded integer");
  if (c.contains("autocompact")) {
    if (!c.at("autocompact").is_object())
      throw invalid_argument("autocompact must be an object");
    for (const auto &[model_key, val] : c.at("autocompact").items()) {
      if (trim(model_key).empty())
        throw invalid_argument("autocompact model keys must be nonempty");
      auto tokens = positive_int(val);
      if (!tokens.has_value() || *tokens < kMinAutocompactTokens)
        throw invalid_argument("autocompact value for " + model_key +
                               " must be an integer >= 10000");
    }
  }
  if (c.contains("spill_inline_bytes") && !c.at("spill_inline_bytes").is_null()) {
    if (!c.at("spill_inline_bytes").is_number_integer() ||
        c.at("spill_inline_bytes").get<long long>() < 1024 ||
        c.at("spill_inline_bytes").get<long long>() > 262144)
      throw invalid_argument(
          "spill_inline_bytes must be an integer between 1024 and 262144");
  }
  if (c.contains("lsp") && !c.at("lsp").is_null())
    (void)parse_lsp_config(c);
  if (c.contains("wall_time_limit_seconds") &&
      (!c.at("wall_time_limit_seconds").is_number_integer() ||
       c.at("wall_time_limit_seconds") < 0 ||
       c.at("wall_time_limit_seconds") > 86400))
    throw invalid_argument(
        "wall_time_limit_seconds must be an integer between 0 and 86400");
  if (c.contains("cost_limit_usd") && !amount(c.at("cost_limit_usd")))
    throw invalid_argument("cost_limit_usd must be finite and nonnegative");
  if (c.contains("max_consecutive_format_errors") &&
      (!c.at("max_consecutive_format_errors").is_number_integer() ||
       c.at("max_consecutive_format_errors") < 0 ||
       c.at("max_consecutive_format_errors") > 100))
    throw invalid_argument(
        "max_consecutive_format_errors must be an integer between 0 and 100");
  if (c.contains("execution_mode")) {
    if (!c.at("execution_mode").is_string())
      throw invalid_argument("execution_mode must be yolo, confirm or human");
    (void)parse_execution_mode(c.at("execution_mode").get<string>());
  }
  if (c.contains("whitelist_actions"))
    validate_whitelist_actions(c.at("whitelist_actions"));
  if (c.contains("action_mode")) {
    if (!c.at("action_mode").is_string())
      throw invalid_argument("action_mode must be tools, text or auto");
    (void)parse_action_mode(c.at("action_mode").get<string>());
  }
  if (c.contains("action_regex")) {
    if (!c.at("action_regex").is_string())
      throw invalid_argument("action_regex must be a string");
    validate_action_regex(c.at("action_regex").get<string>());
  }
  if (c.contains("cache_control")) {
    if (!c.at("cache_control").is_string())
      throw invalid_argument("cache_control must be auto, default_end or off");
    const auto &cc = c.at("cache_control").get_ref<const string &>();
    if (cc != "auto" && cc != "default_end" && cc != "off")
      throw invalid_argument("cache_control must be auto, default_end or off");
  }
  if (c.contains("trajectory_output")) {
    if (!c.at("trajectory_output").is_string())
      throw invalid_argument("trajectory_output must be a path string");
    const auto &p = c.at("trajectory_output").get_ref<const string &>();
    if (p.find('\0') != string::npos)
      throw invalid_argument("trajectory_output contains NUL byte");
  }
  if (c.contains("directives_mode")) {
    if (!c.at("directives_mode").is_string())
      throw invalid_argument("directives_mode must be 'index' or 'inline'");
    const auto &dm = c.at("directives_mode").get_ref<const string &>();
    if (dm != "index" && dm != "inline")
      throw invalid_argument("directives_mode must be 'index' or 'inline'");
  }
  if (c.contains("always_include_default_directives") &&
      !c.at("always_include_default_directives").is_boolean()) {
    throw invalid_argument(
        "always_include_default_directives must be a boolean");
  }
  if (c.contains("directives_dirs")) {
    const auto &dd = c.at("directives_dirs");
    if (!dd.is_array())
      throw invalid_argument("directives_dirs must be an array of strings");
    if (dd.size() > 32)
      throw invalid_argument("directives_dirs supports at most 32 entries");
    for (const auto &entry : dd) {
      if (!entry.is_string() || trim(entry.get<string>()).empty() ||
          entry.get_ref<const string &>().find('\0') != string::npos)
        throw invalid_argument(
            "directives_dirs entries must be nonempty strings without NUL");
    }
  }
  if (!c.contains("rates"))
    return;
  if (!c.at("rates").is_object())
    throw invalid_argument("rates must be an object");
  for (auto &[id, r] : c.at("rates").items()) {
    if (!r.is_object() || !r.contains("input"))
      throw invalid_argument("Missing input rate for " + id);
    for (auto k :
         {"input", "output", "cached", "cache_write", "peak_multiplier"})
      if (r.contains(k) && !amount(r.at(k)))
        throw invalid_argument("Invalid " + string(k) + " rate for " + id);
    for (auto k : {"model", "decision_model", "sub_model", "review_model"})
      if (c.contains(k) && c[k].is_string() && c[k] == id &&
          !r.contains("output"))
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
  if (u.contains("cache_write")) {
    if (!amount(u["cache_write"])) {
      if (!u["cache_write"].is_null())
        u["invalid_fields"].push_back("cache_write");
      u["cache_write"] = nullptr;
    } else if (!u["input"].is_number() ||
               u["cache_write"].get<double>() >
                   u["input"].get<double>() -
                       (u["cached"].is_number() ? u["cached"].get<double>()
                                                : 0.0)) {
      u["invalid_fields"].push_back("cache_write");
      u["cache_write"] = nullptr;
    }
  }
  u.erase("estimated_savings_usd");
  if (u["cached"].is_number() && !subscription(model)) {
    auto r = rates(cfg, model, embedding);
    if (r.contains("input") && amount(r["input"]) && r.contains("cached") &&
        amount(r["cached"])) {
      double savings = (r["input"].get<double>() - r["cached"].get<double>()) *
                       u["cached"].get<double>() / 1e6;
      if (isfinite(savings))
        u["estimated_savings_usd"] = savings;
    }
  }
  if (u["cost"].is_number() || !u["input"].is_number() || subscription(model) ||
      (!embedding && !u["output"].is_number()))
    return u;
  try {
    auto r = rates(cfg, model, embedding);
    if (r.empty() || !r.contains("input") || !amount(r["input"]))
      return u;
    double in = u["input"],
           cached = u["cached"].is_number() ? u["cached"].get<double>() : 0;
    double cache_write =
        u.contains("cache_write") && u["cache_write"].is_number()
            ? u["cache_write"].get<double>()
            : 0;
    double input = r["input"].get<double>();
    double cached_rate =
        r.contains("cached") && amount(r["cached"]) ? r["cached"].get<double>()
                                                    : input;
    double cache_write_rate =
        r.contains("cache_write") && amount(r["cache_write"])
            ? r["cache_write"].get<double>()
            : input;
    double output_rate = 0;
    if (!embedding) {
      if (!r.contains("output") || !amount(r["output"])) {
        u["pricing_error"] = "Incomplete rates";
        return u;
      }
      output_rate = r["output"].get<double>();
    }
    double ordinary_in = in - cached - cache_write;
    double estimate =
        (ordinary_in * input + cached * cached_rate +
         cache_write * cache_write_rate +
         (embedding ? 0 : u["output"].get<double>() * output_rate)) /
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
  if (cfg.is_object() && cfg.contains("budget_usd") &&
      !amount(cfg["budget_usd"]))
    throw invalid_argument("budget_usd must be finite and nonnegative");
  double limit = cfg.is_object() && cfg.contains("budget_usd")
                     ? cfg["budget_usd"].get<double>()
                     : 0.;
  if (cfg.is_object() && cfg.contains("budget_usd") && limit == 0)
    throw runtime_error("Session budget is zero. No model calls admitted.");
  if (log.insights("spend_stopped") == true) {
    auto totals = log.stats();
    auto unknown = static_cast<long long>(totals.value("unpriced", 0.) +
                                          totals.value("unpriced_requests", 0.));
    throw runtime_error(
        "Spend stopped after a user objection (" + to_string(unknown) +
        " unpriced). Waiting until the user allows more spending.");
  }
  optional<unsigned long long> max_output;
  if (cfg.is_object() && cfg.contains("max_output_tokens")) {
    max_output = positive_int(cfg["max_output_tokens"]);
    if (!max_output.has_value())
      throw invalid_argument("max_output_tokens must be a positive integer");
  }
  auto price = rates(cfg, model, embedding);
  bool prepaid = subscription(model);
  if (!embedding && !price.empty() &&
      (!price.contains("output") || !amount(price["output"])))
    throw invalid_argument("Missing output rate for " + model);
  if (!embedding && limit > 0 && !prepaid && !max_output.has_value() &&
      price.contains("input") && amount(price["input"]) &&
      price.contains("output") && amount(price["output"])) {
    max_output = catalog_max_output(cfg, model);
  }
  bool known = price.contains("input") && amount(price["input"]) &&
               (embedding || (price.contains("output") &&
                              amount(price["output"]) &&
                              max_output.has_value()));
  auto policy = cfg.is_object() && cfg.contains("unpriced_policy") &&
                        cfg["unpriced_policy"].is_string()
                    ? cfg["unpriced_policy"].get<string>()
                    : string("serialize");
  double hold = 0;
  bool serial = false;
  if (limit > 0 && !prepaid) {
    if (known) {
      double input = price["input"].get<double>();
      double cached_rate = price.contains("cached") && amount(price["cached"])
                               ? price["cached"].get<double>()
                               : input;
      double cache_write_rate =
          price.contains("cache_write") && amount(price["cache_write"])
              ? price["cache_write"].get<double>()
              : input;
      hold = (bytes * max({input, cached_rate, cache_write_rate}) +
              (embedding ? 0.
                         : price["output"].get<double>() *
                               static_cast<double>(*max_output))) /
             1e6;
      if (!isfinite(hold) || hold < 0)
        throw runtime_error("Computed budget reservation is invalid");
    } else {
      if (policy == "stop")
        throw runtime_error("No bounded price for " + model);
      serial = policy == "serialize";
    }
  }
  unique_lock guard(mutex);
  if (limit > 0) {
    while (true) {
      if (transport_cancelled())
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
      if (spent >= limit || spent + hold > limit) {
        auto unknown = static_cast<long long>(
            totals.value("unpriced", 0.) + totals.value("unpriced_requests", 0.));
        throw runtime_error(
            "Reported session budget reached or reservation exceeds remaining "
            "budget (" +
            to_string(unknown) + " unpriced)");
      }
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
