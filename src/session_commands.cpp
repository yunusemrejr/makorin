#include "session_commands.hpp"
#include "antigravity.hpp"
#include "catalog.hpp"
#include "commands.hpp"
#include "compaction.hpp"
#include "provider.hpp"
#include "ranking.hpp"
#include "session_ops.hpp"
#include "session_search.hpp"
#include "trajectory.hpp"
#include "supervision.hpp"
#include "version.hpp"
#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <ctime>
#include <fcntl.h>
#include <iomanip>
#include <sstream>
#include <stdexcept>
#include <sys/file.h>
#include <thread>
#include <unistd.h>

namespace mk {
using namespace std;

string export_path(const string &path) {
  if (!path.starts_with("~/"))
    return path;
  const auto home = env("HOME");
  if (home.empty())
    throw invalid_argument("HOME is not set");
  return home + path.substr(1);
}

string json_str(const Json &obj, const char *key, const string &fallback) {
  if (!obj.is_object())
    return fallback;
  auto it = obj.find(key);
  if (it == obj.end() || !it->is_string())
    return fallback;
  return it->get<string>();
}

Json models(const Json &c) {
  Json m = Json::object();
  for (auto k : {"model", "sub_model", "decision_model", "review_model",
                 "embedding_model"})
    m[k] = c.at(k);
  return m;
}

Json read_settings(const fs::path &path) {
  if (!fs::exists(path))
    return Json::object();
  auto settings = Json::parse(read_file(path), nullptr, false);
  if (!settings.is_object())
    throw runtime_error("Expected model settings object in " + path.string());
  return settings;
}

bool update_settings(const fs::path &path, const function<void(Json &)> &change,
                     bool nonblocking) {
  auto lock_path = path;
  lock_path.replace_extension(".lock");
  struct Lock {
    int fd;
    ~Lock() {
      if (fd >= 0)
        close(fd);
    }
  } lock{
      open(lock_path.c_str(), O_CREAT | O_CLOEXEC | O_NOFOLLOW | O_RDWR, 0600)};
  if (lock.fd < 0)
    throw runtime_error("Cannot open model preferences lock");
  if (flock(lock.fd, LOCK_EX | (nonblocking ? LOCK_NB : 0))) {
    if (nonblocking && errno == EWOULDBLOCK)
      return false;
    throw runtime_error("Cannot lock model preferences");
  }
  auto latest = read_settings(path);
  change(latest);
  save(path, dump(latest), true);
  return true;
}

string format_pending_shell_actions(const Json &pending_shell) {
  ostringstream out;
  auto describe = [](const Json &item) -> string {
    if (item.is_string())
      return item.get<string>();
    if (!item.is_object())
      return dump(item);
    if (item.contains("command") && item["command"].is_string())
      return item["command"].get<string>();
    auto extract_args = [](const Json &args) -> string {
      if (args.is_object() && args.contains("command") &&
          args["command"].is_string())
        return args["command"].get<string>();
      if (args.is_string()) {
        auto parsed = Json::parse(args.get<string>(), nullptr, false);
        if (parsed.is_object() && parsed.contains("command") &&
            parsed["command"].is_string())
          return parsed["command"].get<string>();
        return args.get<string>();
      }
      return dump(args);
    };
    if (item.contains("args"))
      return extract_args(item["args"]);
    if (item.contains("function") && item["function"].is_object() &&
        item["function"].contains("arguments"))
      return extract_args(item["function"]["arguments"]);
    if (item.contains("arguments"))
      return extract_args(item["arguments"]);
    return dump(item);
  };
  if (pending_shell.is_array()) {
    for (size_t i = 0; i < pending_shell.size(); ++i)
      out << "  [" << (i + 1) << "] " << safe(redact(describe(pending_shell[i])))
          << "\n";
  } else {
    out << "  [1] " << safe(redact(describe(pending_shell))) << "\n";
  }
  return out.str();
}

namespace {

string utc_now() {
  auto t = chrono::system_clock::to_time_t(chrono::system_clock::now());
  tm utc{};
  gmtime_r(&t, &utc);
  ostringstream result;
  result << put_time(&utc, "%Y-%m-%d %H:%M UTC");
  return result.str();
}

bool valid_price(const Json &v) {
  return v.is_number() && isfinite(v.get<double>()) && v.get<double>() >= 0.0;
}

} // namespace

bool model_has_known_pricing(const Json &cfg, const string &model) {
  if (model.starts_with("chatgpt/") || model.starts_with("gemini/") || model.starts_with("grok/"))
    return true;
  if (!cfg.is_object() || model.empty())
    return false;
  if (cfg.contains("rates") && cfg["rates"].is_object() &&
      cfg["rates"].contains(model) && cfg["rates"][model].is_object()) {
    const auto &r = cfg["rates"][model];
    if (r.contains("input") && valid_price(r["input"]) &&
        r.contains("output") && valid_price(r["output"]))
      return true;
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
          if (p.contains("prompt") && valid_price(p["prompt"]) &&
              p.contains("completion") && valid_price(p["completion"]))
            return true;
        }
      }
    }
  }
  return false;
}

Catalog::Catalog(Json &cfg)
    : config(cfg), inventory(cfg["_session_inventory"]) {
  inventory = Json::object();
}

void Catalog::start() {
  while (!queue.empty() && jobs.size() < 6 && !interrupted) {
    auto name = queue.front();
    queue.pop_front();
    jobs.emplace(name, async(launch::async, [name, cfg = config] {
                   try {
                     auto result = model_inventory(cfg, name);
                     result["refreshed"] = utc_now();
                     return result;
                   } catch (const exception &e) {
                     return Json{{"error", safe(redact(e.what()))}};
                   }
                 }));
  }
}

void Catalog::schedule(const string &name) {
  if (jobs.contains(name) ||
      find(queue.begin(), queue.end(), name) != queue.end())
    return;
  queue.push_back(name);
  inventory[name]["loading"] = true;
  dirty = true;
}

void Catalog::collect(bool wait) {
  do {
    start();
    for (auto it = jobs.begin(); it != jobs.end();) {
      if (!wait &&
          it->second.wait_for(chrono::seconds(0)) != future_status::ready) {
        ++it;
        continue;
      }
      auto result = it->second.get();
      auto &old = inventory[it->first];
      if (result.contains("error")) {
        old.erase("loading");
        old["error"] = result.at("error");
        expires[it->first] = now() + 30000;
      } else {
        old = std::move(result);
        expires[it->first] = now() + 300000;
      }
      dirty = true;
      it = jobs.erase(it);
    }
  } while (wait && !interrupted && !queue.empty());
  if (wait && interrupted) {
    for (const auto &name : queue)
      if (inventory.contains(name) && inventory[name].is_object())
        inventory[name].erase("loading");
    queue.clear();
  }
}

void Catalog::changed_selection() { next_refresh = 0; }

void Catalog::resolve(const string &model) {
  auto name = model.substr(0, model.find('/'));
  if (!config.value("live_models", true) ||
      (name != "openrouter" && name != "orcarouter"))
    return;
  auto active = inventory_providers(config, true);
  if (find(active.begin(), active.end(), name) == active.end() ||
      expires[name] > now())
    return;
  schedule(name);
  collect(true);
}

void Catalog::prepare(int max_wait_ms) {
  if (!config.value("live_models", true))
    return;
  set<string> wanted;
  for (auto key : {"model", "sub_model", "review_model", "decision_model"}) {
    const auto model = config.value(key, "");
    const auto name = model.substr(0, model.find('/'));
    if (name == "openrouter" || name == "orcarouter")
      wanted.insert(name);
  }
  const auto active = inventory_providers(config, true);
  erase_if(wanted, [&](const string &name) {
    return find(active.begin(), active.end(), name) == active.end();
  });
  for (const auto &name : wanted)
    // Prices loaded earlier in this session stay usable. Only /models and the
    // picker refresh them.
    if (!inventory.value(name, Json::object()).contains("metadata") &&
        expires[name] <= now())
      schedule(name);
  collect(false);
  const auto deadline = now() + max_wait_ms;
  while (!jobs.empty() && !interrupted && now() < deadline) {
    jobs.begin()->second.wait_for(chrono::milliseconds(50));
    collect(false);
  }
}

bool Catalog::poll() {
  if (jobs.empty() && queue.empty())
    return false;
  const auto before = jobs.size() + queue.size();
  collect(false);
  return jobs.size() + queue.size() != before;
}

void price_usage(const Json &config, Journal &journal) {
  const auto stats = journal.stats();
  if (!stats.is_object() || !stats.contains("by_model") ||
      !stats.at("by_model").is_object())
    return;
  auto safe_num = [](const Json &obj, const char *key) {
    const auto it = obj.find(key);
    return (it != obj.end() && it->is_number()) ? it->get<double>() : 0.;
  };
  for (const auto &[model, roles] : stats.at("by_model").items()) {
    if (!roles.is_object())
      continue;
    for (const auto &[role, bucket] : roles.items()) {
      if (role == "embedding" || !bucket.is_object())
        continue;
      const auto waiting_it = bucket.find("unpriced_tokens");
      if (waiting_it == bucket.end() || !waiting_it->is_object())
        continue;
      const auto &waiting = *waiting_it;
      if (safe_num(waiting, "calls") < 1)
        continue;
      const auto priced =
          receipt(config, model,
                  {{"input", safe_num(waiting, "input")},
                   {"output", safe_num(waiting, "output")},
                   {"cached", safe_num(waiting, "cached")},
                   {"cache_write", safe_num(waiting, "cache_write")}});
      if (priced.contains("estimated_usd"))
        journal.event("usage_priced",
                      {{"model", model},
                       {"role", role},
                       {"tokens", waiting},
                       {"estimated_usd", priced.at("estimated_usd")}});
    }
  }
}

bool Catalog::browse(bool wait) {
  if (config.value("live_models", true) && now() >= next_refresh) {
    next_refresh = now() + 1000;
    for (auto &name : inventory_providers(config, true))
      if (now() >= expires[name])
        schedule(name);
  }
  collect(wait);
  bool changed = dirty;
  dirty = false;
  return changed;
}

Json Catalog::refresh(const string &name) {
  if (name == "all") {
    auto names = inventory_providers(config, true);
    for (const auto &id : names)
      schedule(id);
    collect(true);
    next_refresh = 0;
    Json summary = Json::object();
    for (auto &id : names) {
      auto &row = inventory.at(id);
      summary[id]["models"] = row.contains("ids") ? row["ids"].size() : 0;
      if (row.contains("error"))
        summary[id]["error"] = row["error"];
      if (row.contains("refreshed"))
        summary[id]["refreshed"] = row["refreshed"];
    }
    return summary;
  }
  auto names = inventory_providers(config);
  if (find(names.begin(), names.end(), name) == names.end())
    throw invalid_argument("Unknown provider. See /models-refresh");
  schedule(name);
  collect(true);
  auto row = inventory.at(name);
  if (row.contains("error"))
    throw runtime_error(
        row.at("error").get<string>() +
        (row.contains("ids") ? ". Keeping the previous model list." : ""));
  row.erase("metadata");
  return row;
}

QuotaRefresh::QuotaRefresh(const Json &cfg, Journal &log)
    : config(cfg), journal(log) {}

void QuotaRefresh::selection_changed() {
  ++generation;
  current = Json::object();
  requested = false;
}

void QuotaRefresh::poll() {
  for (auto it = jobs.begin(); it != jobs.end();) {
    if (it->result.wait_for(chrono::seconds(0)) != future_status::ready) {
      ++it;
      continue;
    }
    auto tag = it->generation;
    auto result = it->result.get();
    it = jobs.erase(it);
    if (tag != generation)
      continue;
    result["generation"] = tag;
    result["model"] = config.at("model");
    journal.event("quota", result);
    current = std::move(result);
  }
  if (requested && jobs.size() < 2) {
    jobs.push_back({generation, async(launch::async, [snapshot = config] {
                      try {
                        return quota(snapshot);
                      } catch (const exception &e) {
                        // Quota config errors are non-fatal; surface safely without secrets.
                        return Json{
                            {"status", "unavailable"},
                            {"reason",
                             "invalid quota configuration: " +
                                 safe(redact(e.what()))}};
                      }
                    })});
    requested = false;
  }
}

void QuotaRefresh::request() {
  requested = none_of(jobs.begin(), jobs.end(), [&](const Job &job) {
    return job.generation == generation;
  });
  poll();
}

Json QuotaRefresh::read() {
  current = Json::object();
  request();
  while (current.empty()) {
    if (interrupted)
      throw runtime_error("Quota refresh cancelled");
    this_thread::sleep_for(chrono::milliseconds(15));
    poll();
  }
  return current;
}

namespace {

struct CommandIO {
  SessionCommandContext &ctx;
  string &headless_answer;

  void emit_text(const string &text, bool err_stream = false) const {
    if (ctx.json_mode && !err_stream)
      headless_answer += text;
    else
      ctx.term.print(text, err_stream);
  }

  void show(const Json &value) const {
    emit_text(safe(redact(dump(value, 2))) + "\n");
  }
};

string session_checkpoint(const Journal &journal) {
  return "makorin resume " + journal.id;
}

string agent_summary(const Journal &log) {
  const auto data = log.dashboard();
  ostringstream out;
  out << data.at("agents").size() << " active / " << data.at("workers_used")
      << " used";
  for (auto &role : data.at("team_order")) {
    const auto &agent = data.at("team").at(role.get<string>());
    out << "\n"
        << agent.at("id").get<string>() << " · "
        << agent.at("specialist").get<string>() << "   "
        << agent.at("status").get<string>() << "   "
        << "calls " << agent.value("calls", 0ULL) << "   tools "
        << agent.value("tools", 0ULL) << "   " << json_str(agent, "model")
        << "   " << role.get<string>();
  }
  if (!data.at("team").empty())
    out << "\n/agents reports   Recent worker handoffs";
  return out.str();
}

string job_summary(const Json &result) {
  if (result.empty())
    return "No background shells";
  auto line = [](const Json &job) {
    string s = json_str(job, "id") + "   " + json_str(job, "status");
    if (job.contains("code") && job["code"].is_number_integer())
      s += "  exit " + to_string(job.at("code").get<int>());
    return s + "   " + json_str(job, "role") + "   " +
           to_string(job.value("elapsed_ms", 0LL) / 1000) + "s   " +
           json_str(job, "command");
  };
  if (result.is_object())
    return line(result) + "\n" + json_str(result, "output");
  string rows;
  for (auto it = result.rbegin(); it != result.rend(); ++it)
    rows += (rows.empty() ? "" : "\n"s) + line(*it);
  return rows;
}

string format_human_shell_result(const Json &res) {
  ostringstream out;
  if (!res.is_object()) {
    out << safe(redact(res.is_string() ? res.get<string>() : dump(res)))
        << "\n";
    return out.str();
  }
  for (const char *code_key : {"code", "returncode", "exit_code"}) {
    auto it = res.find(code_key);
    if (it != res.end() && it->is_number_integer()) {
      out << "exit " << it->get<long long>() << "\n";
      break;
    }
  }
  auto field = [&](initializer_list<const char *> keys) -> string {
    for (const char *k : keys) {
      auto it = res.find(k);
      if (it != res.end() && it->is_string())
        return it->get<string>();
    }
    return {};
  };
  string stdout_text = field({"out", "stdout", "output"});
  string stderr_text = field({"err", "stderr"});
  string err_text = field({"error"});
  if (!stdout_text.empty()) {
    out << safe(redact(stdout_text));
    if (stdout_text.back() != '\n')
      out << "\n";
  }
  if (!stderr_text.empty()) {
    out << "stderr:\n" << safe(redact(stderr_text));
    if (stderr_text.back() != '\n')
      out << "\n";
  }
  if (stdout_text.empty() && stderr_text.empty() && !err_text.empty()) {
    out << safe(redact(err_text));
    if (err_text.back() != '\n')
      out << "\n";
  }
  return out.str();
}

string format_agents_summary(const Json &agents, const string &active) {
  if (!agents.is_array())
    return safe(redact(dump(agents, 2)));
  if (agents.empty())
    return "No agents available.";
  ostringstream out;
  for (size_t i = 0; i < agents.size(); ++i) {
    const auto &entry = agents[i];
    if (i)
      out << "\n";
    if (!entry.is_object()) {
      out << safe(redact(dump(entry)));
      continue;
    }
    const string name = entry.value("name", "");
    const bool is_active =
        entry.value("active", false) || (!active.empty() && name == active);
    out << (is_active ? "* " : "  ") << safe(redact(name));
    if (auto origin = entry.value("origin", ""); !origin.empty())
      out << "  [" << safe(redact(origin)) << "]";
    if (entry.contains("exclude_tools") && entry["exclude_tools"].is_array() &&
        !entry["exclude_tools"].empty()) {
      out << "  exclude: ";
      for (size_t j = 0; j < entry["exclude_tools"].size(); ++j) {
        if (j)
          out << ", ";
        out << safe(redact(entry["exclude_tools"][j].is_string()
                               ? entry["exclude_tools"][j].get<string>()
                               : dump(entry["exclude_tools"][j])));
      }
    }
    if (auto desc = entry.value("description", ""); !desc.empty())
      out << "  " << safe(redact(desc));
  }
  return out.str();
}

string format_hooks_summary(const Json &summary) {
  if (!summary.is_object())
    return safe(redact(dump(summary, 2)));
  ostringstream out;
  const size_t count = summary.value("count", size_t{0});
  out << "Hooks: " << count << " configured";
  if (summary.contains("hooks") && summary["hooks"].is_array()) {
    for (const auto &h : summary["hooks"]) {
      if (!h.is_object())
        continue;
      out << "\n  " << safe(redact(h.value("event", ""))) << "  "
          << safe(redact(h.value("label", "")));
      if (h.contains("matcher") && h["matcher"].is_string() &&
          !h["matcher"].get<string>().empty())
        out << "  matcher=" << safe(redact(h["matcher"].get<string>()));
      if (h.contains("timeout") && h["timeout"].is_number())
        out << "  timeout=" << h["timeout"].dump() << "s";
      if (h.value("fail_closed", false))
        out << "  fail_closed";
      if (h.value("argv_mode", false))
        out << "  argv";
    }
  }
  if (summary.contains("recent") && summary["recent"].is_array() &&
      !summary["recent"].empty()) {
    out << "\nRecent hook runs:";
    for (const auto &ev : summary["recent"]) {
      if (!ev.is_object())
        continue;
      out << "\n  " << safe(redact(ev.value("event", ""))) << "  "
          << safe(redact(ev.value("hook", ""))) << "  "
          << safe(redact(ev.value("outcome", "")));
      if (auto detail = ev.value("detail", ""); !detail.empty())
        out << "  " << safe(redact(detail));
    }
  }
  return out.str();
}

string mode_status(const Json &cfg) {
  auto m = parse_execution_mode(cfg.value("execution_mode", "yolo"));
  size_t wl = cfg.contains("whitelist_actions") &&
                      cfg["whitelist_actions"].is_array()
                  ? cfg["whitelist_actions"].size()
                  : 0;
  return execution_mode_name(m) + "  (whitelist: " + to_string(wl) + ")";
}

string role_key(const string &raw) {
  string r = trim(raw);
  for (char &c : r)
    c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
  if (r == "main" || r == "model")
    return "model";
  if (r == "worker" || r == "workers" || r == "sub" || r == "sub_model" ||
      r == "sub-model")
    return "sub_model";
  if (r == "decision" || r == "decisions" || r == "decision_model" ||
      r == "decision-model")
    return "decision_model";
  if (r == "embedding" || r == "embeddings" || r == "embedding_model" ||
      r == "embedding-model")
    return "embedding_model";
  if (r == "review" || r == "review_model" || r == "review-model")
    return "review_model";
  return "";
}

string show_models(const Json &cfg, const string &role = "") {
  ostringstream out;
  if (!role.empty()) {
    auto k = role_key(role);
    if (k.empty())
      throw invalid_argument(
          "Unknown role '" + role +
          "'. Valid roles: main, worker, decision, embedding, review");
    out << left << setw(12) << model_label(k) << model_selection(cfg, k)
        << "\n";
    return out.str();
  }
  for (auto key : {"model", "sub_model", "decision_model", "embedding_model",
                   "review_model"})
    out << left << setw(12) << model_label(key) << model_selection(cfg, key)
        << "\n";
  return out.str();
}

pair<size_t, size_t> autocompact_bounds(const Json &cfg, const string &model) {
  Json caps = Json::object();
  try {
    caps = capabilities(cfg, model);
  } catch (const exception &) {
    // Offline or mock models may be absent from the catalog; fall back to 128k.
  }
  size_t window = 128000;
  if (caps.contains("context") && caps["context"].is_number_integer() &&
      caps["context"].get<long long>() > 0)
    window = static_cast<size_t>(caps["context"].get<long long>());
  size_t reserve = min<size_t>(4096, window / 8);
  if (cfg.contains("max_output_tokens") &&
      cfg["max_output_tokens"].is_number_integer() &&
      cfg["max_output_tokens"].get<long long>() > 0)
    reserve = static_cast<size_t>(cfg["max_output_tokens"].get<long long>());
  else if (caps.contains("max_output") &&
           caps["max_output"].is_number_integer() &&
           caps["max_output"].get<long long>() > 0) {
    size_t cap_out = static_cast<size_t>(caps["max_output"].get<long long>());
    reserve = min<size_t>(cap_out, min<size_t>(16384, window / 4));
  }
  return {window, reserve};
}

// Validate restored session models against base_config (not live mutated cfg)
// so incompatible legacy decision models are cleared before switching.
void validate_restored_session(const Json &base_config,
                               const Journal &candidate) {
  auto restored = base_config;
  restored.update(candidate.snapshot_models());
  if (restored.contains("decision_model") &&
      restored["decision_model"].is_string() &&
      !restored["decision_model"].get<string>().empty() &&
      !decision_model(restored["decision_model"].get<string>()))
    restored["decision_model"] = "";
  validate_settings(restored);
}

bool handle_model_command(SessionCommandContext &ctx, const CommandIO &io,
                          const string &cmd, const string &arg) {
  auto key = model_key(cmd);
  if (!key.empty()) {
    if (!arg.empty())
      ctx.select_model(key, arg, false);
    if (ctx.json_mode)
      io.headless_answer += "  " + model_label(key) + "  " +
                            safe(redact(model_selection(ctx.config, key))) +
                            "\n";
    else
      ctx.term.selection(model_label(key), model_selection(ctx.config, key));
    if (arg.empty() && !ctx.interactive) {
      ctx.browse_catalog(true);
      io.show(Commands(ctx.config, ctx.journal.id, ctx.inventory)
                  .model_catalog(cmd));
    }
    return true;
  }
  if (cmd == "/models") {
    io.emit_text(safe(redact(show_models(ctx.config, arg))));
    return true;
  }
  if (cmd == "/models-refresh") {
    if (arg.empty())
      io.show(inventory_providers(ctx.config));
    else
      io.show(ctx.refresh_inventory(arg));
    return true;
  }
  if (cmd == "/compare") {
    istringstream words(arg);
    vector<string> ids;
    for (string id; words >> id;)
      ids.push_back(id);
    if (ids.size() < compare_min || ids.size() > compare_max)
      throw invalid_argument("/compare requires two to six model IDs");
    ctx.browse_catalog(true);
    io.show(model_comparison(ctx.config, ctx.inventory, ids));
    return true;
  }
  if (cmd == "/favorite") {
    auto favorites = ctx.config.value("favorites", vector<string>{});
    if (!arg.empty()) {
      capabilities(ctx.config, arg);
      ctx.persist(
          [&](Json &latest) {
            favorites = latest.value("favorites", favorites);
            if (!erase(favorites, arg))
              favorites.push_back(arg);
            latest["favorites"] = favorites;
          },
          false);
      ctx.config["favorites"] = favorites;
    }
    io.show(favorites);
    return true;
  }
  if (cmd == "/profile") {
    ctx.prefs = read_settings(ctx.preferences);
    if (arg.empty()) {
      io.show(ctx.prefs.value("profiles", Json::object()));
      return true;
    }
    istringstream words(arg);
    string op, name, extra;
    words >> op >> name;
    if (name.empty() || name.size() > 64 || words >> extra ||
        redact(name) != name)
      throw invalid_argument("/profile save NAME or /profile load NAME");
    if (op == "save") {
      auto profile = models(ctx.config);
      profile["effort"] = ctx.engine.current_effort();
      ctx.persist([&](Json &latest) { latest["profiles"][name] = profile; },
                  false);
    } else if (op == "load") {
      auto profile = ctx.prefs.at("profiles").at(name);
      auto proposed = ctx.config;
      for (auto &[field, value] : profile.items()) {
        if (field != "effort" && !models(ctx.config).contains(field))
          throw invalid_argument("Unsupported profile field");
        if (field != "effort" && !value.get<string>().empty()) {
          auto caps = capabilities(ctx.config, value);
          if (field == "decision_model" &&
              !decision_model(value.get<string>()))
            throw invalid_argument(
                "Incompatible decision model in saved profile");
          if (field == "decision_model") {
            ctx.resolve_model(value.get<string>());
            ctx.check_decision_inventory(value.get<string>());
          }
          if (field == "embedding_model"
                  ? !supports_embeddings(caps)
                  : (caps["chat"] == false && !(field == "decision_model" &&
                                                native_decision(value))))
            throw invalid_argument("Incompatible role in saved profile");
        }
        proposed[field] = value;
      }
      validate_settings(proposed);
      auto persisted = models(proposed);
      if (profile.contains("effort"))
        persisted["effort"] = json_str(proposed, "effort", "auto");
      ctx.remember(persisted, false);
      for (auto &[field, value] : profile.items())
        ctx.config[field] = value;
      ctx.engine.set_effort_override(profile.contains("effort")
                                         ? json_str(ctx.config, "effort", "auto")
                                         : string{});
      auto snapshot = models(ctx.config);
      if (profile.contains("effort"))
        snapshot["effort"] = json_str(ctx.config, "effort", "auto");
      ctx.journal.event("models", snapshot);
      ctx.on_selection_changed();
    } else {
      throw invalid_argument("/profile save NAME or /profile load NAME");
    }
    io.show(ctx.prefs.at("profiles").at(name));
    return true;
  }
  if (cmd == "/capabilities") {
    auto model = arg.empty() ? ctx.config.at("model").get<string>() : arg;
    ctx.resolve_model(model);
    io.show(capabilities(ctx.config, model));
    return true;
  }
  return false;
}

optional<SessionCommandAction>
handle_session_lifecycle_command(SessionCommandContext &ctx,
                                 const CommandIO &io, const string &cmd,
                                 string arg) {
  if (cmd == "/help") {
    string target = arg.empty() || arg.starts_with("/") ? arg : "/" + arg;
    io.emit_text(command_help(target) + "\n");
    if (!model_key(target).empty() || target == "/capabilities") {
      ctx.browse_catalog(true);
      io.show(Commands(ctx.config, ctx.journal.id, ctx.inventory)
                  .model_catalog(target));
    }
    return SessionCommandAction::handled;
  }
  if (cmd == "/sessions" || (cmd == "/resume" && arg.empty())) {
    io.emit_text(session_list(ctx.state));
    return SessionCommandAction::handled;
  }
  if (cmd == "/resume") {
    if (ctx.once)
      throw invalid_argument("Use makorin resume ID to reopen a session");
    if (arg == ctx.journal.id)
      throw invalid_argument("Already in this session");
    // Acquire the destination lock while the current journal is still usable.
    auto candidate = make_unique<Journal>(ctx.state, arg, ctx.root);
    validate_restored_session(ctx.base_config, *candidate);
    ctx.next_session = std::move(candidate);
    return SessionCommandAction::switch_session;
  }
  if (cmd == "/session") {
    io.emit_text(session_checkpoint(ctx.journal) + "\n");
    return SessionCommandAction::handled;
  }
  if (cmd == "/search-sessions") {
    if (arg.empty())
      throw invalid_argument("Use /search-sessions QUERY");
    io.show(SessionSearchIndex(ctx.state).search(arg));
    return SessionCommandAction::handled;
  }
  if (cmd == "/title") {
    if (arg.empty()) {
      auto info = session_lineage_info(ctx.state);
      string current_title;
      for (const auto &row : info)
        if (row.value("id", "") == ctx.journal.id)
          current_title = row.value("title", "");
      io.emit_text(
          (current_title.empty() ? "(untitled)" : safe(current_title)) + "\n");
    } else {
      io.show(set_session_title(ctx.journal, arg, "user"));
    }
    return SessionCommandAction::handled;
  }
  if (cmd == "/lineage") {
    io.emit_text(safe(format_lineage_tree(ctx.state, ctx.journal.id)) + "\n");
    return SessionCommandAction::handled;
  }
  if (cmd == "/fork" || cmd == "/rewind") {
    optional<size_t> keep_turns;
    size_t rewind_n = 0;
    if (!arg.empty()) {
      if (arg.find_first_not_of("0123456789") != string::npos ||
          arg.size() > 9)
        throw invalid_argument(cmd == "/fork" ? "Use /fork [TURNS]"
                                              : "Use /rewind [N]");
      size_t val = stoull(arg);
      if (cmd == "/fork")
        keep_turns = val;
      else
        rewind_n = val;
    }
    auto created =
        fork_session(ctx.state, ctx.root, ctx.journal,
                     cmd == "/fork" ? "fork" : "rewind", keep_turns, rewind_n);
    if (ctx.once) {
      created["resume"] = "makorin resume " + created.at("id").get<string>();
      io.show(created);
      return SessionCommandAction::handled;
    }
    auto new_id = created.at("id").get<string>();
    auto candidate = make_unique<Journal>(ctx.state, new_id, ctx.root);
    validate_restored_session(ctx.base_config, *candidate);
    ctx.term.print((cmd == "/fork" ? "Forked -> " : "Rewound -> ") + new_id +
                   "  (makorin resume " + new_id + ")\n");
    ctx.next_session = std::move(candidate);
    return SessionCommandAction::switch_session;
  }
  if (cmd == "/new") {
    if (ctx.once)
      throw invalid_argument("Use a fresh invocation instead of /new");
    if (!arg.empty()) {
      auto candidate = ctx.config;
      if (arg.find_first_of("<>") != string::npos)
        throw invalid_argument("Replace the placeholder with a model ID");
      if (capabilities(candidate, arg).at("chat") == false)
        throw invalid_argument("This model has chat disabled");
      candidate["model"] = arg;
      validate_settings(candidate);
      ctx.config["model"] = arg;
      ctx.engine.configure(ctx.config);
    }
    auto fresh = make_unique<Journal>(ctx.state, "", ctx.root);
    if (!arg.empty())
      fresh->event("models", models(ctx.config));
    ctx.term.print("New session  " + fresh->id + "\n");
    ctx.next_session = std::move(fresh);
    return SessionCommandAction::switch_session;
  }
  if (cmd == "/export") {
    if (arg.empty())
      throw invalid_argument("/export PATH");
    arg = export_path(arg);
    if (arg.ends_with(".traj.json")) {
      save_trajectory(arg,
                      build_trajectory(ctx.journal, ctx.config, MAKORIN_VERSION,
                                       ctx.engine.exit_status(),
                                       ctx.engine.submission()),
                      false);
    } else {
      ctx.journal.export_log(arg);
    }
    io.emit_text("Saved  " + safe(arg) + "\n");
    return SessionCommandAction::handled;
  }
  return nullopt;
}

bool handle_inspection_command(SessionCommandContext &ctx, const CommandIO &io,
                               const string &cmd, const string &arg) {
  if (cmd == "/knowledge" || cmd == "/evidence") {
    io.show(ctx.journal.knowledge(ctx.root, arg));
    return true;
  }
  if (cmd == "/requirements") {
    io.show(ctx.journal.insights("requirements"));
    return true;
  }
  if (cmd == "/graph") {
    io.show(ctx.journal.insights("graph"));
    return true;
  }
  if (cmd == "/jobs" && ctx.interactive) {
    ctx.term.progress("jobs", job_summary(ctx.engine.shell_jobs(arg)));
    return true;
  }
  if (cmd == "/jobs") {
    io.show(ctx.engine.shell_jobs(arg));
    return true;
  }
  if (cmd == "/agents" && arg == "reports") {
    io.show(ctx.journal.insights("handoffs"));
    return true;
  }
  if (cmd == "/agents" && ctx.interactive) {
    ctx.term.progress("agents", agent_summary(ctx.journal));
    return true;
  }
  if (cmd == "/agents") {
    io.show(Json{{"active", ctx.journal.dashboard()["agents"]},
                 {"roster", ctx.journal.insights("team")},
                 {"handoffs", ctx.journal.insights("handoffs")}});
    return true;
  }
  if (cmd == "/retrieval") {
    io.show(ctx.journal.insights("retrieval"));
    return true;
  }
  if (cmd == "/decisions") {
    io.show(Json{{"advice", ctx.journal.insights("decision_log")},
                 {"actions", ctx.journal.insights("why")}});
    return true;
  }
  if (cmd == "/why" || cmd == "/learning") {
    auto rows = cmd == "/why"
                    ? ctx.journal.insights("why")
                    : Json{{"operations", ctx.journal.insights("signals")},
                           {"outcomes_by_task",
                            ctx.journal.insights("outcomes")},
                           {"prefetch", ctx.journal.insights("prefetch")},
                           {"specialists",
                            ctx.journal.insights("specialists")}};
    if (arg.empty()) {
      io.show(rows);
    } else {
      auto to_low = [](string v) {
        transform(v.begin(), v.end(), v.begin(),
                  [](unsigned char ch) { return char(tolower(ch)); });
        return v;
      };
      string needle = to_low(arg);
      Json matched = rows.is_array() ? Json::array() : Json::object();
      if (rows.is_array()) {
        for (const auto &row : rows)
          if (to_low(dump(row)).find(needle) != string::npos)
            matched.push_back(row);
      } else {
        for (auto &[key, row] : rows.items())
          if (to_low(key).find(needle) != string::npos ||
              to_low(dump(row)).find(needle) != string::npos)
            matched[key] = row;
      }
      if (matched.empty())
        io.emit_text("No matches\n");
      else
        io.show(matched);
    }
    return true;
  }
  if (cmd == "/health") {
    auto stats = ctx.journal.stats();
    io.show(Json{{"progress", ctx.journal.insights("progress")},
                 {"tool_observations", ctx.journal.insights("signals")},
                 {"unresolved", ctx.journal.dashboard()["failures"]},
                 {"pending", ctx.journal.pending_requests().size()},
                 {"tool_failures", stats.value("tool_failures", 0)},
                 {"unpriced", stats.value("unpriced", 0)},
                 {"unpriced_requests", stats.value("unpriced_requests", 0)},
                 {"compactions", stats.value("compactions", 0)}});
    return true;
  }
  if (cmd == "/intelligence") {
    const auto goal_state = ctx.journal.insights("goal");
    io.show(
        Json{{"session",
              goal_is_active(goal_state)   ? "goal"
              : goal_is_paused(goal_state) ? "goal_paused"
                                           : "standard"},
             {"change_review", "plan, read back each batch, verify evidence"},
             {"verification",
              json_str(ctx.config, "minimum_verification", "auto")},
             {"context", "weighted excerpts and paired receipts"},
             {"retrieval", "BM25F + concept aliases, RRF, MMR"},
             {"decision_model", ctx.config.at("decision_model")},
             {"recent", ctx.journal.insights("why")}});
    return true;
  }
  if (cmd == "/tools") {
    auto all = capability_index(ctx.state, ctx.config, tool_specs(false),
                                skill_catalog(ctx.root),
                                ctx.journal.insights("signals"));
    if (arg.empty()) {
      size_t utilities = 0;
      ostringstream listing;
      for (auto &r : all)
        if (r["kind"] == "utility")
          ++utilities;
        else
          listing << safe(json_str(r, "kind") + "  " + json_str(r, "name"))
                  << "\n";
      listing << utilities
              << " installed utilities. Search with /tools NAME\n";
      io.emit_text(listing.str());
    } else {
      io.show(rank_capabilities(all, arg, 12));
    }
    return true;
  }
  if (cmd == "/cache") {
    io.show(cache_stats(ctx.journal.stats()));
    return true;
  }
  if (cmd == "/usage") {
    io.emit_text(safe(usage_table(ctx.journal.stats())));
    auto windows = quota_line(ctx.quota_current);
    if (!windows.empty())
      io.emit_text("  " + windows + "\n");
    return true;
  }
  if (cmd == "/quota") {
    io.show(ctx.read_quota());
    return true;
  }
  if (cmd == "/resources") {
    io.show(resources());
    return true;
  }
  if (cmd == "/cleanup") {
    io.show(ctx.engine.leftovers());
    return true;
  }
  if (cmd == "/mcp") {
    io.show(ctx.inspect("mcp_list",
                        arg.empty() ? Json::object() : Json{{"server", arg}}));
    return true;
  }
  if (cmd == "/lsp") {
    if (arg.empty() || arg == "status")
      io.show(ctx.engine.lsp_status());
    else if (arg == "shutdown")
      io.show(ctx.engine.lsp_shutdown());
    else
      throw invalid_argument("Use /lsp [status|shutdown]");
    return true;
  }
  if (cmd == "/spills") {
    io.show(ctx.engine.spills(arg));
    return true;
  }
  if (cmd == "/peers") {
    io.show(ctx.bridge.peers());
    return true;
  }
  if (cmd == "/inbox") {
    io.show(ctx.journal.mail(ctx.bridge, true));
    return true;
  }
  if (cmd == "/skills") {
    io.show(arg.empty() ? skill_catalog(ctx.root) : skills(ctx.root, arg));
    return true;
  }
  if (cmd == "/directives") {
    auto res = ctx.engine.directives_command(arg);
    if (!res.value("ok", true))
      throw invalid_argument(
          res.value("error", string("Directive command failed")));
    io.emit_text(safe(redact(res.value("text", string{}))) + "\n");
    return true;
  }
  if (cmd == "/note") {
    if (arg.empty())
      throw invalid_argument("/note TEXT");
    ctx.journal.event("note", {{"text", arg}});
    io.emit_text("Recorded\n");
    return true;
  }
  if (cmd == "/history" || cmd == "/notes") {
    io.emit_text(safe(ctx.journal.recall(arg, 6000,
                                         cmd == "/notes" ? Recall::notes
                                                         : Recall::history)) +
                 "\n");
    ctx.term.print("Recent search · last 2 MiB of up to 12 sessions\n", true);
    return true;
  }
  return false;
}

bool handle_workspace_command(SessionCommandContext &ctx, const CommandIO &io,
                              const string &cmd, string arg) {
  if (cmd == "/verify") {
    if (!arg.empty()) {
      if (arg != "auto")
        strength(arg);
      ctx.config["minimum_verification"] = arg;
    }
    io.emit_text("Minimum verification  " +
                 json_str(ctx.config, "minimum_verification", "auto") + "\n");
    return true;
  }
  if (cmd == "/mode") {
    if (arg.empty()) {
      io.emit_text("Execution mode  " + mode_status(ctx.config) + "\n");
    } else {
      auto m = parse_execution_mode(arg);
      ctx.config["execution_mode"] = execution_mode_name(m);
      ctx.engine.configure(ctx.config);
      io.emit_text("Execution mode  " + execution_mode_name(m) + "\n");
    }
    return true;
  }
  if (cmd == "/approve" || cmd == "/reject" || cmd == "/yolo" ||
      cmd == "/human")
    throw invalid_argument("No pending shell confirmation. Use /mode to "
                           "change the execution mode");
  if (cmd == "/sh") {
    if (arg.empty())
      throw invalid_argument("/sh COMMAND");
    ctx.engine.configure(ctx.config);
    auto res = ctx.engine.run_human_command(arg);
    io.emit_text(format_human_shell_result(res));
    return true;
  }
  if (cmd == "/git") {
    auto view = arg.empty() ? "status" : arg;
    auto space = view.find(' ');
    Json params = {{"view", view.substr(0, space)}};
    if (space != string::npos)
      params["path"] = trim(view.substr(space + 1));
    auto result = ctx.inspect("git", params);
    if (ctx.interactive &&
        (params["view"] == "patch" || params["view"] == "staged-patch"))
      io.emit_text(safe(result.at("stdout")) + safe(result.at("stderr")) +
                   "\n");
    else
      io.show(result);
    if (!ctx.interactive && result.value("code", 0))
      ctx.exit_code = interrupted ? 130 : 1;
    return true;
  }
  if (cmd == "/index" || cmd == "/semantic") {
    string scope;
    int offset = 0;
    for (;;) {
      if (cmd == "/semantic" &&
          (arg == "--offset" || arg.starts_with("--offset "))) {
        istringstream parts(arg.size() > 8 ? arg.substr(8) : "");
        string value;
        if (!(parts >> value) || value.size() > 9 ||
            value.find_first_not_of("0123456789") != string::npos)
          throw invalid_argument("Expected --offset NUMBER");
        offset = stoi(value);
        getline(parts, arg, '\0');
        arg = parts.eof() && parts.fail() ? "" : trim(arg);
      } else if (arg == "--in" || arg.starts_with("--in ")) {
        string rest = trim(arg.size() > 4 ? arg.substr(4) : "");
        if (rest.starts_with("\"")) {
          bool escaped = false, closed = false;
          for (size_t i = 1; i < rest.size(); ++i) {
            if (escaped)
              escaped = false;
            else if (rest[i] == '\\')
              escaped = true;
            else if (rest[i] == '"') {
              closed = true;
              break;
            }
          }
          if (!closed)
            throw invalid_argument("Unclosed quote in --in DIR");
        }
        istringstream parts(rest);
        if (!(parts >> quoted(scope)) || scope.empty())
          throw invalid_argument("Expected --in DIR");
        getline(parts, arg, '\0');
        arg = parts.eof() && parts.fail() ? "" : trim(arg);
      } else {
        break;
      }
    }
    if (cmd == "/semantic" && arg.empty())
      throw invalid_argument("Expected a semantic query");
    io.show(ctx.inspect("search", {{"query", arg},
                                   {"scope", scope},
                                   {"offset", offset},
                                   {"semantic", cmd == "/semantic"}}));
    return true;
  }
  if (cmd == "/context") {
    io.emit_text(ctx.engine.context_report() + "\n");
    return true;
  }
  if (cmd == "/compact") {
    auto res = ctx.engine.compact_now();
    if (res.value("compacted", false)) {
      io.emit_text("Compacted " +
                   to_string(res.value("messages_before", 0ULL)) + " -> " +
                   to_string(res.value("messages_after", 0ULL)) +
                   " messages (" + to_string(res.value("before_bytes", 0ULL)) +
                   " -> " + to_string(res.value("after_bytes", 0ULL)) +
                   " bytes)\n");
    } else {
      io.emit_text("Nothing to compact.\n");
    }
    return true;
  }
  if (cmd == "/autocompact") {
    const string active_model = json_str(ctx.config, "model");
    auto [window, reserve] = autocompact_bounds(ctx.config, active_model);
    if (arg.empty()) {
      io.emit_text("Auto-compact at " +
                   to_string(ctx.engine.active_autocompact_tokens()) +
                   " tokens on " + active_model +
                   " · /autocompact 250k, 1M or default\n");
    } else if (arg == "default") {
      save_autocompact(active_model, nullopt, window, reserve);
      if (ctx.config.contains("autocompact") &&
          ctx.config["autocompact"].is_object()) {
        ctx.config["autocompact"].erase(active_model);
        if (ctx.config["autocompact"].empty())
          ctx.config.erase("autocompact");
      }
      ctx.engine.configure(ctx.config);
      ctx.engine.set_autocompact_override(nullopt);
      io.emit_text("Auto-compact reset to default (" +
                   to_string(ctx.engine.active_autocompact_tokens()) +
                   " tokens on " + active_model + ")\n");
    } else {
      auto n = parse_token_count(arg);
      auto note = save_autocompact(active_model, n, window, reserve);
      auto clamped = clamp_autocompact(n, window, reserve, active_model);
      if (!ctx.config.contains("autocompact") ||
          !ctx.config["autocompact"].is_object())
        ctx.config["autocompact"] = Json::object();
      ctx.config["autocompact"][active_model] = clamped.tokens;
      ctx.engine.configure(ctx.config);
      ctx.engine.set_autocompact_override(nullopt);
      if (!note.empty())
        io.emit_text(note + "\n");
      io.emit_text("Auto-compact set to " +
                   to_string(ctx.engine.active_autocompact_tokens()) +
                   " tokens on " + active_model + "\n");
    }
    return true;
  }
  if (cmd == "/effort") {
    if (arg.empty())
      io.emit_text("Effort: " + ctx.engine.current_effort() +
                   " (auto, low, medium, high, xhigh, max)\n");
    else {
      ctx.engine.set_effort_override(arg);
      io.emit_text("Effort set to " + ctx.engine.current_effort() + "\n");
    }
    return true;
  }
  if (cmd == "/dream") {
    io.headless_answer = ctx.run_turn([&] { return ctx.engine.dream(); });
    return true;
  }
  if (cmd == "/plan") {
    if (!arg.empty())
      throw invalid_argument("Usage: /plan");
    ctx.engine.set_work_mode(WorkMode::plan);
    io.emit_text("Mode: plan (read-only)\nPlan file: " +
                 safe(ctx.engine.plan().plan_path().string()) + "\n");
    return true;
  }
  if (cmd == "/build") {
    if (!arg.empty())
      throw invalid_argument("Usage: /build");
    ctx.engine.set_work_mode(WorkMode::build);
    io.emit_text("Mode: build\n");
    return true;
  }
  if (cmd == "/agent") {
    if (arg.empty()) {
      io.emit_text(format_agents_summary(ctx.engine.available_agents(),
                                         ctx.engine.active_agent()) +
                   "\n");
    } else {
      auto result = ctx.engine.set_agent(arg);
      if (result.is_object() && result.contains("error")) {
        io.emit_text("Error: " + safe(redact(result.value("error", ""))) +
                     "\n");
        if (!ctx.interactive)
          ctx.exit_code = 1;
      } else {
        string active_name =
            result.is_object()
                ? result.value("agent", result.value("name", arg))
                : arg;
        io.emit_text("Agent: " + safe(redact(active_name)) + "\n");
        if (result.is_object() && result.contains("exclude_tools") &&
            result["exclude_tools"].is_array() &&
            !result["exclude_tools"].empty())
          io.emit_text("Excluded tools: " +
                       safe(dump(result["exclude_tools"])) + "\n");
      }
    }
    return true;
  }
  if (cmd == "/hooks") {
    if (!arg.empty())
      throw invalid_argument("Usage: /hooks");
    io.emit_text(format_hooks_summary(ctx.engine.hook_summary()) + "\n");
    return true;
  }
  if (cmd == "/todos") {
    if (!arg.empty())
      throw invalid_argument("Usage: /todos");
    auto todos = ctx.engine.current_todos();
    io.emit_text((todo_badge(todos).empty()
                      ? "No tasks recorded."
                      : safe(redact(format_todos(todos)))) +
                 "\n");
    return true;
  }
  return false;
}

void handle_turn_dispatch(SessionCommandContext &ctx, const CommandIO &io,
                          bool forced_goal, const string &cmd,
                          const string &arg, string input) {
  if (!forced_goal && !input.starts_with("/") &&
      parse_execution_mode(ctx.config.value("execution_mode", "yolo")) ==
          ExecutionMode::human) {
    ctx.engine.configure(ctx.config);
    auto res = ctx.engine.run_human_command(input);
    io.emit_text(format_human_shell_result(res));
    return;
  }
  bool goal = forced_goal || cmd == "/goal";
  bool summary = !forced_goal && cmd == "/summary";
  bool goal_resume = false;
  if (!forced_goal && cmd == "/goal") {
    if (arg.empty() || arg == "status") {
      auto gs = ctx.engine.goal_status();
      if (gs.is_object() && json_str(gs, "status") != "cleared")
        io.show(Json{{"goal", gs},
                     {"usage", "/goal TASK | status | resume | clear"}});
      else
        io.emit_text(
            "No active goal. Usage: /goal TASK | status | resume | clear\n");
      return;
    }
    if (arg == "clear") {
      ctx.engine.clear_goal();
      io.emit_text("Goal cleared.\n");
      return;
    }
    if (arg == "resume") {
      auto gs = ctx.engine.goal_status();
      const string gst = json_str(gs, "status");
      if (!gs.is_object() || gst == "cleared" || gst == "done" ||
          trim(json_str(gs, "objective")).empty()) {
        io.emit_text("No paused goal.\n");
        return;
      }
      goal_resume = true;
    } else {
      input = arg;
    }
  } else if (summary) {
    if (!arg.empty())
      throw invalid_argument("Usage: /summary");
  } else if (!forced_goal && cmd != "/retry" && input.starts_with("/")) {
    auto custom = discover_custom_commands(ctx.config, ctx.root,
                                           builtin_command_names());
    auto found = custom.find(cmd.substr(1));
    if (found == custom.end())
      throw invalid_argument("Unknown command. Try /help");
    input = expand_command_template(found->second.body, arg, ctx.root);
  }
  if (summary && !ctx.interactive) {
    ctx.engine.configure(ctx.config);
    ctx.bridge.heartbeat(true);
    string answer = ctx.engine.summarize_session();
    io.headless_answer = answer;
    if (!ctx.json_mode)
      ctx.term.answer(answer);
    if (interrupted)
      ctx.exit_code = 130;
    else if (ctx.engine.incomplete() && ctx.exit_code == 0)
      ctx.exit_code = 2;
    ctx.bridge.heartbeat(false);
    return;
  }
  io.headless_answer = ctx.run_turn([&] {
    if (summary)
      return ctx.engine.summarize_session();
    if (goal_resume)
      return ctx.engine.resume_goal();
    return cmd == "/retry" ? ctx.engine.retry(arg)
                           : ctx.engine.ask(input, goal);
  });
}

} // namespace

bool handle_active_turn_command(SessionCommandContext &ctx, const string &cmd,
                                const string &arg) {
  if (cmd == "/models") {
    ctx.term.progress("models", show_models(ctx.config, arg));
    return true;
  }
  // The journal is append-only, so a running turn can be exported or searched.
  // A trajectory needs the finished turn's exit status.
  if (cmd == "/export" && !arg.empty() && !arg.ends_with(".traj.json")) {
    const auto path = export_path(arg);
    ctx.journal.export_log(path);
    ctx.term.progress("export", "Saved  " + path);
    return true;
  }
  if (cmd == "/history") {
    ctx.term.progress("history", ctx.journal.recall(arg, 6000, Recall::history));
    return true;
  }
  if (cmd == "/git" && (arg == "decline" || arg.starts_with("approve "))) {
    ctx.resolve_git_approval(arg);
    return true;
  }
  if (cmd == "/plan" && (arg == "decline" || arg.starts_with("approve "))) {
    ctx.resolve_plan_approval(arg);
    return true;
  }
  if (cmd == "/plan" && arg.empty()) {
    ctx.term.progress("plan", "Mode: " + work_mode_name(ctx.engine.work_mode()) +
                                  "\nPlan file: " +
                                  safe(ctx.engine.plan().plan_path().string()));
    return true;
  }
  if (cmd == "/build" && arg.empty()) {
    ctx.term.progress("mode",
                      "Mode: " + work_mode_name(ctx.engine.work_mode()) +
                          "\nRun /build after this turn to switch modes.");
    return true;
  }
  if (cmd == "/agent" && arg.empty()) {
    ctx.term.progress("agents",
                      format_agents_summary(ctx.engine.available_agents(),
                                            ctx.engine.active_agent()));
    return true;
  }
  if (cmd == "/hooks" && arg.empty()) {
    ctx.term.progress("hooks", format_hooks_summary(ctx.engine.hook_summary()));
    return true;
  }
  if (cmd == "/todos" && arg.empty()) {
    auto todos = ctx.engine.current_todos();
    ctx.term.progress("todos", todo_badge(todos).empty()
                                   ? "No tasks recorded."
                                   : safe(redact(format_todos(todos))));
    return true;
  }
  if (cmd == "/approve" && (arg.empty() || arg == "confirm")) {
    if (!ctx.resolve_confirm(parse_confirm_reply("")))
      throw invalid_argument("No pending shell confirmation");
    ctx.term.progress("mode", "Approved pending shell action(s)");
    return true;
  }
  if (cmd == "/reject") {
    if (!ctx.resolve_confirm(
            parse_confirm_reply(arg.empty() ? "Rejected by user" : arg)))
      throw invalid_argument("No pending shell confirmation");
    ctx.term.progress("mode", "Rejected pending shell action(s)");
    return true;
  }
  if ((cmd == "/yolo" || cmd == "/human") && arg.empty()) {
    if (!ctx.resolve_confirm(parse_confirm_reply(cmd)))
      throw invalid_argument("No pending shell confirmation");
    const string next_mode = cmd.substr(1);
    ctx.config["execution_mode"] = next_mode;
    ctx.term.progress("mode", "Execution mode  " + next_mode);
    return true;
  }
  if (cmd == "/mode") {
    if (arg.empty()) {
      ctx.term.progress("mode", mode_status(ctx.config));
      return true;
    }
    if ((arg == "yolo" || arg == "human") &&
        ctx.resolve_confirm(parse_confirm_reply("/" + arg))) {
      ctx.config["execution_mode"] = arg;
      ctx.term.progress("mode", "Execution mode  " + arg);
      return true;
    }
    return false;
  }
  auto key = model_key(cmd);
  if (!key.empty() && !arg.empty()) {
    ctx.journal.event("command", {{"name", cmd}, {"argument", arg}});
    ctx.select_model(key, arg, true);
    ctx.term.progress(model_label(key),
                      model_selection(ctx.config, key) + "  ·  next request");
  } else if (cmd == "/usage" && arg.empty()) {
    ctx.term.progress("usage", usage_table(ctx.journal.stats()));
  } else if (cmd == "/agents" && arg.empty()) {
    ctx.term.progress("agents", agent_summary(ctx.journal));
  } else if (cmd == "/agents" && arg == "reports") {
    ctx.term.progress("agents", dump(ctx.journal.insights("handoffs"), 2));
  } else if (cmd == "/jobs") {
    ctx.term.progress("jobs", job_summary(ctx.engine.shell_jobs(arg)));
  } else if (cmd == "/directives") {
    auto res = ctx.engine.directives_command(arg);
    ctx.term.progress("directives",
                      res.value("ok", true)
                          ? res.value("text", string{})
                          : res.value("error", string("Unknown directive")));
  } else if (cmd == "/session" && arg.empty()) {
    ctx.term.progress("session", session_checkpoint(ctx.journal));
  } else if (cmd == "/help") {
    ctx.term.progress(
        "help",
        command_help(arg.empty() || arg.starts_with("/") ? arg : "/" + arg));
  } else {
    return false;
  }
  return true;
}

SessionCommandResult handle_session_command(SessionCommandContext &ctx,
                                            const string &line) {
  SessionCommandResult result;
  string input = trim(line);
  const bool forced_goal = ctx.once && ctx.opts.goal_mode;
  auto pos = input.find_first_of(" \t\n");
  string cmd = forced_goal ? string{} : input.substr(0, pos);
  string arg =
      forced_goal || pos == string::npos ? "" : trim(input.substr(pos + 1));
  if (cmd == "/quit" || cmd == "/exit") {
    result.action = SessionCommandAction::quit;
    return result;
  }
  CommandIO io{ctx, result.headless_answer};
  try {
    if (!forced_goal && input.starts_with("/"))
      ctx.journal.event("command", {{"name", cmd}, {"argument", arg}});
    if (handle_model_command(ctx, io, cmd, arg))
      return result;
    if (auto action = handle_session_lifecycle_command(ctx, io, cmd, arg)) {
      result.action = *action;
      return result;
    }
    if (handle_inspection_command(ctx, io, cmd, arg))
      return result;
    if (handle_workspace_command(ctx, io, cmd, arg))
      return result;
    handle_turn_dispatch(ctx, io, forced_goal, cmd, arg, input);
  } catch (const exception &e) {
    string msg = interrupted
                     ? "Cancelled. Completed actions remain in /history."
                     : redact(e.what());
    result.error = true;
    result.error_message = msg;
    ctx.journal.event("failure", {{"error", msg}});
    if (ctx.json_mode)
      ctx.term.print("error: " + msg + "\n", true);
    else
      ctx.term.progress("error", msg);
    if (!ctx.interactive)
      ctx.exit_code = interrupted ? 130 : 1;
    ctx.bridge.heartbeat(false);
  }
  return result;
}

} // namespace mk
