#include "commands.hpp"
#include "directives.hpp"
#include "engine.hpp"
#include "index.hpp"
#include "provider.hpp"
#include "profiles.hpp"
#include "spill.hpp"
#include <algorithm>
#include <cctype>
#include <iomanip>
#include <iterator>
#include <sstream>

namespace mk {
using namespace std;
namespace {
struct Command {
  string name, args, description, role = {};
  bool text() const {
    return args == "TEXT" || args == "[TEXT]" || args == "TASK" ||
           args == "COMMAND";
  }
};
const Command commands[] = {
    {"/goal", "TASK", "Run, inspect, resume or clear a reviewed goal"},
    {"/model", "[PROVIDER/ID]", "Inspect or switch the main model", "Main"},
    {"/sub-model", "[MODEL|off]", "Choose a worker model", "Workers"},
    {"/decision-model", "[MODEL|off]", "Select OpenRouter decision models",
     "Decisions"},
    {"/embedding-model", "[MODEL|off]", "Choose a model for semantic search",
     "Embeddings"},
    {"/review-model", "[MODEL|off]", "Review consequential actions", "Review"},
    {"/models", "[ROLE]", "See all five model choices and change a role"},
    {"/models-refresh", "[PROVIDER]", "Refresh available models"},
    {"/capabilities", "[MODEL]", "Inspect model and media support"},
    {"/cache", "", "Show measured hits, estimated savings and prefix changes"},
    {"/context", "", "Inspect context window usage, threshold and breakdown"},
    {"/compact", "", "Compact the active conversation now"},
    {"/autocompact", "[TOKENS|default]",
     "Show or set per-model auto-compaction threshold"},
    {"/knowledge", "[TEXT]", "Trace evidence and inferences"},
    {"/intelligence", "", "Inspect model intelligence"},
    {"/decisions", "", "Inspect routing decisions"},
    {"/evidence", "", "Inspect recorded evidence"},
    {"/requirements", "", "Inspect tracked requirements"},
    {"/graph", "", "Inspect the evidence graph"},
    {"/agents", "[reports]", "Inspect session agents, models and calls"},
    {"/agent", "[NAME]",
     "List or switch custom agent profile (`default` restores built-in)", ""},
    {"/plan", "", "Enter read-only Plan mode and open the session plan file",
     ""},
    {"/build", "", "Exit Plan mode and return to Build mode", ""},
    {"/hooks", "", "Inspect configured lifecycle hooks and recent hook runs",
     ""},
    {"/todos", "", "Show the structured task checklist for this session", ""},
    {"/summary", "", "Summarize this session’s progress concisely", ""},
    {"/jobs", "[ID | cancel ID]", "List, inspect or cancel background shells"},
    {"/tools", "[QUERY]", "Inspect available tools"},
    {"/retrieval", "", "Inspect retrieval"},
    {"/health", "", "Inspect session health"},
    {"/why", "[TEXT]", "Explain a decision"},
    {"/verify", "[LEVEL]", "Set minimum check strength"},
    {"/mode", "[yolo|confirm|human]", "Inspect or switch shell execution mode"},
    {"/approve", "", "Run the shell actions awaiting confirmation"},
    {"/reject", "[TEXT]", "Decline the shell actions awaiting confirmation"},
    {"/yolo", "", "Run awaiting shell actions and stop asking"},
    {"/human", "", "Decline awaiting shell actions and take over the shell"},
    {"/sh", "COMMAND", "Run a sandboxed command and record it in history"},
    {"/effort", "[LEVEL]", "Show or set reasoning effort for next requests"},
    {"/learning", "[TEXT]", "Inspect routing outcomes"},
    {"/compare", "ID ID", "Compare models and available evidence"},
    {"/favorite", "[ID]", "List or toggle favorite models"},
    {"/profile", "[save|load NAME]", "Save or load model settings"},
    {"/usage", "", "See tokens and cost by model and role"},
    {"/quota", "", "Refresh subscription windows"},
    {"/resources", "", "Inspect CPU, memory and disk"},
    {"/cleanup", "", "Inspect possible leftovers"},
    {"/git", "[VIEW]", "Inspect the working tree and commits"},
    {"/index", "[--in DIR] [Q]", "Map folders or search files locally"},
    {"/semantic", "[--offset N] [--in DIR] Q",
     "Send matching excerpts to the embedding model"},
    {"/skills", "[NAME[@VARIANT]]", "List skill origins or read a variant"},
    {"/directives", "[reload | NAME]",
     "List, reload or read Markdown directives from config/directives"},
    {"/mcp", "[SERVER]", "List servers or inspect tool schemas"},
    {"/lsp", "[status|shutdown]", "Inspect configured LSP servers or stop them"},
    {"/spills", "[ID | sweep]", "List, read or sweep spilled tool outputs"},
    {"/peers", "", "Find live collaborators"},
    {"/inbox", "", "Collect messages from collaborators"},
    {"/notes", "[TEXT]", "Read or search workspace notes"},
    {"/note", "TEXT", "Record a workspace note"},
    {"/dream", "", "Review and tidy project memory files"},
    {"/history", "[TEXT]", "Search recent workspace journals"},
    {"/search-sessions", "QUERY",
     "Full-text search across workspace sessions"},
    {"/export", "PATH",
     "Save a private JSONL or .traj.json copy without overwriting"},
    {"/title", "[TEXT]", "Show or pin a sanitized session title"},
    {"/fork", "[TURNS]", "Fork this session non-destructively at a turn boundary"},
    {"/rewind", "[N]", "Rewind N user turns into a new child session"},
    {"/lineage", "", "Show workspace session fork and rewind tree"},
    {"/session", "", "Show the resume command"},
    {"/new", "[MODEL]", "Start a fresh session, optionally switching model"},
    {"/sessions", "", "List sessions in this workspace"},
    {"/resume", "[ID]", "Find and reopen a saved workspace session"},
    {"/retry", "[ID] [resume|restart|abandon]",
     "Resolve an unfinished request"},
    {"/help", "[COMMAND]", "Show command usage or model choices"},
    {"/quit", "", "Close the session"},
    {"/exit", "", "Close the session (alias for /quit)"}};

const Command *lookup(const string &name) {
  for (const auto &cmd : commands)
    if (cmd.name == name)
      return &cmd;
  return nullptr;
}
bool printable(const string &s) {
  return !s.empty() && s.size() <= 4096 && trim(s) == s &&
         s.find_first_of("\r\n\t") == string::npos && safe(s) == s &&
         redact(s) == s && valid_utf8(s);
}
void filter(Menu &menu, const vector<Choice> &all, const string &query,
            bool command = false, bool details = false) {
  const string q = lower_ascii(query);
  vector<Choice> other;
  for (const auto &item : all) {
    auto name = lower_ascii(item.name);
    if (command)
      name.erase(0, 1);
    if (item.name == query ||
        (command && string_view(item.name).substr(1) == query))
      menu.items.insert(menu.items.begin(), item);
    else if (name.starts_with(q))
      menu.items.push_back(item);
    else if (name.find(q) != string::npos)
      other.push_back(item);
  }
  menu.items.insert(menu.items.end(), other.begin(), other.end());
  if (menu.items.empty() && !command && q.size() >= 2) {
    vector<pair<size_t, Choice>> fuzzy;
    for (const auto &item : all) {
      if (item.edit)
        continue;
      auto name = lower_ascii(item.name);
      size_t pos = 0, first = string::npos, last = 0;
      for (char ch : q) {
        if (isspace(static_cast<unsigned char>(ch)))
          continue;
        auto at = name.find(ch, pos);
        if (at == string::npos) {
          first = string::npos;
          break;
        }
        if (first == string::npos)
          first = at;
        last = at;
        pos = at + 1;
      }
      if (first != string::npos)
        fuzzy.push_back({last - first, item});
    }
    stable_sort(fuzzy.begin(), fuzzy.end(),
                [](const auto &a, const auto &b) { return a.first < b.first; });
    for (const auto &item : fuzzy)
      menu.items.push_back(item.second);
  }
  if (menu.items.empty() && (command || details))
    for (const auto &item : all)
      if (lower_ascii(item.detail).find(q) != string::npos)
        menu.items.push_back(item);
}
} // namespace

vector<string> builtin_command_names() {
  vector<string> names;
  names.reserve(std::size(commands));
  for (const auto &cmd : commands)
    names.push_back(cmd.name);
  return names;
}

string command_help(const string &command) {
  ostringstream out;
  if (!command.empty()) {
    auto spec = lookup(command);
    if (!spec)
      throw invalid_argument("Unknown command. Try /help");
    out << spec->name;
    if (!spec->args.empty())
      out << " " << spec->args;
    out << "\n  " << spec->description;
    return out.str();
  }
  out << "Makorin   /   workspace commands\n\n";
  size_t col = 0;
  for (const auto &cmd : commands)
    col = max(col, cmd.name.size() + 1 + cmd.args.size());
  col += 3;
  for (const auto &cmd : commands)
    out << "  " << left << setw(int(col)) << (cmd.name + " " + cmd.args)
        << cmd.description << "\n";
  out << R"(
Use /resume to find sessions by request, date or ID.
Type / to search. Use ↑↓ to move, Tab to fill, Enter to choose, Esc to dismiss.
Use /models to see all roles. Choices carry over to new sessions.
Use off to clear an optional model. Ctrl-C cancels work. Ctrl-D exits.
Model lists refresh in the background. /models-refresh all reloads active providers.
During work, /model changes the next main request. /agents, /jobs and /usage show live details.
Ctrl-] opens a correction. Enter queues it, Esc discards it.
/retry list shows unfinished requests.
makorin sessions   |   makorin resume ID   |   makorin -p "task"   |   makorin -p - < FILE
makorin inspect TARGET [--step N] [--summary] [--json] [--no-reasoning]
Global options: --config SPEC  --set KEY.PATH=VALUE  -o/--output FILE.traj.json  --mode yolo|confirm|human  --yolo  --wall-time SEC  --cost-limit USD  --text-actions
makorin serve [--resume ID] [--max-rounds N] [--timeout SECONDS] [--answer-timeout SECONDS]
makorin -c | --continue   |   makorin -r | --resume ID   |   makorin --goal TASK
makorin --verify CMD   |   makorin --max-turns N   |   makorin --budget USD   |   makorin --json
makorin --model PROVIDER/ID   |   makorin --effort LEVEL   |   makorin --autocompact TOKENS   |   makorin --allow RULE
makorin --constitution   |   makorin --delivery-guide
makorin --slop-guide   |   makorin --harness-guide   |   makorin --engineering-guide
makorin doctor     |   makorin --version  |   makorin --help)";
  return out.str();
}
Json model_comparison(const Json &config, const Json &inventory,
                      const vector<string> &models) {
  if (models.size() < compare_min || models.size() > compare_max)
    throw invalid_argument("Compare between two and six models");
  Json result = Json::array();
  Json with_inventory = config;
  with_inventory["_session_inventory"] = inventory;
  for (const auto &id : models) {
    auto caps = capabilities(with_inventory, id);
    const string provider = caps.at("provider");
    const string model = caps.at("model");
    Json meta = Json::object();
    string provenance = "unknown";
    if (inventory.is_object() && inventory.contains(provider) &&
        inventory[provider].is_object()) {
      const auto &entry = inventory[provider];
      if (entry.contains("metadata") && entry["metadata"].is_object() &&
          entry["metadata"].contains(id)) {
        meta = entry["metadata"][id];
        provenance = entry.contains("error") ? "last_known" : "verified";
      }
    }
    if (!meta.is_object())
      meta = Json::object();
    auto reported = [&](const string &field) -> Json {
      return {{"value", meta.value(field, Json(nullptr))},
              {"evidence", meta.contains(field) ? provenance : "unknown"},
              {"basis",
               meta.contains(field)
                   ? "provider-reported metadata; not a runtime capability test"
                   : "not reported"}};
    };
    Json row = {
        {"id", id},
        {"context", reported("context")},
        {"max_output", reported("max_output")},
        {"pricing_usd_per_token", reported("pricing_usd_per_token")},
        {"reasoning", reported("reasoning")},
        {"reasoning_levels", reported("reasoning_levels")},
        {"input_modalities", reported("input_modalities")},
        {"output_modalities", reported("output_modalities")},
        {"subscription_access", {{"value", nullptr}, {"evidence", "unknown"}}},
        {"subscription_route", caps.at("subscription")}};
    Json configured_model = Json::object();
    const auto providers = config.value("providers", Json::object());
    if (providers.is_object() && providers.contains(provider) &&
        providers[provider].is_object()) {
      auto configured = providers[provider].value("models", Json::object());
      if (configured.is_object() && configured.contains(model) &&
          configured[model].is_object()) {
        configured_model = configured[model];
        if (configured_model.contains("context"))
          row["context"] = {{"value", configured_model["context"]},
                            {"evidence", "configured"}};
      }
    }
    auto info = adapter_info(config, id, config.value("effort", "auto"));
    row["effort"] = {
        {"requested", config.value("effort", "auto")},
        {"transmitted", info.at("transmitted_effort")},
        {"adapter", info.at("adapter")},
        {"note",
         config.value("effort", "auto") == "auto"
             ? "selected per request; inspect receipts for actual effort"
             : "adapter behavior; provider support is not verified"}};
    Json fits = Json::object();
    auto kind = meta.value("kind", string());
    fits["embedding"] =
        kind == "embedding" ? Json{{"value", true}, {"evidence", provenance}}
        : kind == "chat" || native_decision(id)
            ? Json{{"value", false},
                   {"evidence", kind == "chat" ? provenance : "inferred"}}
            : Json{{"value", nullptr}, {"evidence", "unknown"}};
    fits["decision"] = {{"value", decision_model(id)}, {"evidence", "adapter"}};
    fits["main"] =
        kind == "chat" ? Json{{"value", true}, {"evidence", provenance}}
        : kind == "embedding" || native_decision(id)
            ? Json{{"value", false},
                   {"evidence", kind == "embedding" ? provenance : "inferred"}}
            : Json{{"value", nullptr}, {"evidence", "unknown"}};
    if (configured_model.contains("chat") &&
        configured_model["chat"].is_boolean())
      fits["main"] = {{"value", caps["chat"]}, {"evidence", "configured"}};
    fits["worker"] = fits["main"];
    fits["review"] = fits["main"];
    row["role_fit"] = fits;
    row["role_fit_basis"] = "Routing eligibility based on advertised endpoint "
                            "type, not measured quality.";
    row["tools"] = configured_model.contains("tools")
                       ? Json{{"value", configured_model["tools"]},
                              {"evidence", "configured"}}
                       : reported("tools");
    Json stats = config.value("_model_stats", Json::object());
    double elapsed = 0;
    long long samples = 0, successes = 0, errors = 0;
    if (stats.is_object() && stats.contains(id) && stats[id].is_object())
      for (const auto &bucket : stats[id])
        if (bucket.is_object()) {
          auto nonnegative = [&](const char *key) -> double {
            return bucket.contains(key) && bucket[key].is_number() &&
                           bucket[key].get<double>() >= 0
                       ? bucket[key].get<double>()
                       : 0;
          };
          elapsed += nonnegative("elapsed_ms");
          samples += static_cast<long long>(nonnegative("elapsed_samples"));
          successes += static_cast<long long>(nonnegative("successes"));
          errors += static_cast<long long>(nonnegative("errors"));
        }
    row["observed"] = {
        {"latency_mean_ms", samples ? Json(elapsed / samples) : Json(nullptr)},
        {"latency_samples", samples},
        {"successes", successes},
        {"errors", errors},
        {"success_rate", successes + errors
                             ? Json(double(successes) / (successes + errors))
                             : Json(nullptr)}};
    if (caps.at("subscription") == true && successes > 0)
      row["subscription_access"] = {
          {"value", true},
          {"evidence", "observed in this session"},
          {"basis",
           "Earlier successful completion. Current quota may differ."}};
    auto quota = config.value("_quota", Json::object());
    row["quota"] =
        quota.is_object() && quota.value("provider", string()) == provider
            ? quota
            : Json(nullptr);
    result.push_back(std::move(row));
  }
  return result;
}

string model_key(const string &cmd) {
  auto spec = lookup(cmd);
  if (!spec || spec->role.empty())
    return {};
  auto key = cmd.substr(1);
  replace(key.begin(), key.end(), '-', '_');
  return key;
}
bool model_picker(const string &cmd) {
  return !model_key(cmd).empty() || cmd == "/capabilities" ||
         cmd == "/compare" || cmd == "/favorite" || cmd == "/new";
}
string model_label(const string &key) {
  auto cmd = "/" + key;
  replace(cmd.begin(), cmd.end(), '_', '-');
  auto spec = lookup(cmd);
  return spec ? spec->role : "";
}
string model_selection(const Json &config, const string &key) {
  const string choice = config.at(key);
  if (!choice.empty())
    return choice;
  return key == "sub_model" || key == "review_model" ? "inherit main" : "off";
}

vector<Choice> Commands::options(const string &cmd) const {
  vector<Choice> out;
  set<string> seen;
  auto add = [&](string name, string detail, bool edit = false) {
    if (printable(name) && seen.insert(name).second)
      out.push_back({name, detail, cmd + " " + name, edit});
  };
  const auto key = model_key(cmd);
  if (model_picker(cmd)) {
    const bool embedding = key == "embedding_model";
    auto model = [&](const string &id, const string &source) {
      if (id.empty() || seen.contains(id) ||
          id.find_first_of("<>") != string::npos)
        return;
      try {
        auto caps = capabilities(config, id);
        const string provider = caps.at("provider");
        auto found = inventory.find(provider);
        bool live = false;
        string kind;
        if (found != inventory.end() && found->contains("metadata") &&
            found->at("metadata").contains(id)) {
          live = true;
          const auto &meta = found->at("metadata").at(id);
          kind = meta.value("kind", "");
          if (caps.at("context").is_null() && meta.contains("context"))
            caps["context"] = meta.at("context");
        } else if (found != inventory.end() && found->contains("ids") &&
                   !found->contains("metadata")) {
          const auto &ids = found->at("ids");
          live = find(ids.begin(), ids.end(), id) != ids.end();
        }
        bool decision = native_decision(id);
        const string saved_decision = config.value("decision_model", "");
        auto found_or = inventory.find("openrouter");
        const bool openrouter_confirmed =
            found_or != inventory.end() && found_or->contains("metadata") &&
            !found_or->contains("error") && !found_or->contains("loading");
        const bool is_saved_decision =
            key == "decision_model" && !saved_decision.empty() &&
            id == saved_decision && source == "current" && !openrouter_confirmed;
        if (key == "decision_model" &&
            (!decision_model(id) ||
             ((!live || kind != "decision") && !is_saved_decision)))
          return;
        // A manually configured embedding endpoint may have no discovery
        // metadata. Keep it out of chat suggestions until chat is confirmed.
        if (!key.empty() && !embedding &&
            id == config.value("embedding_model", "") &&
            id != config.value(key, "") && caps.at("chat") != true &&
            kind != "chat")
          return;
        if (embedding && (!supports_embeddings(caps) || kind == "chat"))
          return;
        if (!embedding && !key.empty() &&
            (kind == "embedding" || caps.at("chat") == false) &&
            !(key == "decision_model" && decision))
          return;
        auto contains_id = [&](const char *field) {
          if (!config.contains(field) || !config[field].is_array())
            return false;
          const auto &items = config[field];
          return find(items.begin(), items.end(), Json(id)) != items.end();
        };
        string detail = source;
        if (decision)
          detail =
              "decision only" + (source == "current" ? " · current"s : ""s);
        if (kind == "embedding")
          detail = "embedding" + (source == "current" ? " · current"s : ""s);
        if (live) {
          if (found->contains("error"))
            detail += " · last known";
          else if (source == "inventory" && !decision && kind != "embedding")
            detail = caps.at("subscription") == true
                         ? "subscription route · listed"
                         : "provider";
          else
            detail += " · listed";
          if (is_saved_decision && kind != "decision")
            detail += " · unavailable";
        } else if (is_saved_decision) {
          auto found_or = inventory.find("openrouter");
          bool confirmed =
              found_or != inventory.end() && found_or->contains("metadata") &&
              !found_or->contains("error") && !found_or->contains("loading");
          detail += confirmed ? " · unavailable" : " · unverified";
        }
        if (caps.at("context").is_number())
          detail += " · " + caps.at("context").dump() + " ctx";
        if (key.empty() && caps.at("chat") == false)
          detail += " · chat disabled";
        if (embedding && kind != "embedding" && caps.at("embeddings").is_null())
          detail += " · embeddings unknown";
        if (contains_id("favorites") && source != "favorite")
          detail += " · favorite";
        if (contains_id("_recent_models") && source != "recent")
          detail += " · recent";
        if (live && found->contains("metadata")) {
          const auto &meta = found->at("metadata").at(id);
          if (meta.contains("max_output"))
            detail += " · " + meta.at("max_output").dump() + " max output";
          if (meta.value("reasoning", false))
            detail += " · reasoning reported";
          if (meta.contains("pricing_usd_per_token") &&
              meta["pricing_usd_per_token"].is_object()) {
            const auto &price = meta["pricing_usd_per_token"];
            if (price.contains("prompt") && price.contains("completion") &&
                price["prompt"].is_number() &&
                price["completion"].is_number()) {
              auto format_rate = [](double rate) {
                ostringstream r;
                r << fixed
                  << setprecision(rate > 0 && rate < 0.01 ? 6
                                  : rate < 1              ? 4
                                                          : 2)
                  << rate;
                auto out = r.str();
                if (out.find('.') != string::npos) {
                  while (out.size() > 1 && out.back() == '0')
                    out.pop_back();
                  if (out.back() == '.')
                    out.pop_back();
                }
                return out;
              };
              detail +=
                  " · $" +
                  format_rate(price["prompt"].get<double>() * 1000000) + "/$" +
                  format_rate(price["completion"].get<double>() * 1000000) +
                  " per 1M in/out";
            }
          }
        }
        add(id, detail);
      } catch (const exception &) {
        // An invalid favorite must not prevent choosing a working route.
      }
    };
    const string current = config.at(key.empty() ? "model" : key);
    model(current, "current");
    if (!key.empty() && key != "model") {
      string detail =
          (current.empty() ? "current · "s : ""s) +
          (key == "sub_model" || key == "review_model" ? "inherit main"
                                                       : "disable");
      if (key == "decision_model") {
        auto found = inventory.find("openrouter");
        bool confirmed =
            found != inventory.end() && found->contains("metadata") &&
            !found->contains("error") && !found->contains("loading");
        bool saved_confirmed_live =
            confirmed && !current.empty() &&
            found->at("metadata").contains(current) &&
            found->at("metadata").at(current).value("kind", "") == "decision";
        if (!current.empty() && !saved_confirmed_live)
          detail += confirmed ? " · saved selection unavailable"
                              : " · saved selection unverified";
        else if (current.empty() &&
                 (!confirmed ||
                  none_of(found->at("metadata").begin(),
                          found->at("metadata").end(), [](const Json &m) {
                            return m.value("kind", "") == "decision";
                          })))
          detail += confirmed ? " · no compatible models available"
                              : " · inventory unverified";
      }
      add("off", detail);
    }
    if (key == "decision_model")
      for (const auto &[provider, row] : inventory.items())
        if (row.contains("ids"))
          for (const auto &id : row.at("ids"))
            if (native_decision(id))
              model(id, "inventory");
    for (const char *field : {"favorites", "_recent_models"})
      if (config.contains(field) && config.at(field).is_array())
        for (const auto &id : config.at(field))
          if (id.is_string())
            model(id, string(field) == "favorites" ? "favorite" : "recent");
    for (const auto &spec : commands)
      if (!spec.role.empty()) {
        auto other_key = model_key(spec.name);
        if (!key.empty() && key != "embedding_model" &&
            other_key == "embedding_model")
          continue;
        model(config.at(other_key), spec.role);
      }
    if (config.contains("providers"))
      for (const auto &[name, p] : config.at("providers").items())
        if (p.contains("models") && p.at("models").is_object())
          for (const auto &[id, data] : p.at("models").items())
            model(name + "/" + id, "configured");
    for (const auto &[provider, result] : inventory.items())
      if (result.contains("ids"))
        for (const auto &id : result.at("ids"))
          model(id, "inventory");
    for (const auto &id :
         {"chatgpt/default", "gemini/default", "grok/grok-4.7", "deepseek/deepseek-flash"})
      model(id, "preset · access unverified");
    auto prefix = [&](const string &name) {
      if (key == "decision_model" && name != "openrouter")
        return;
      if (embedding &&
          (name == "chatgpt" || name == "gemini" || name == "grok" || name == "deepseek"))
        return;
      add(name + "/", "type a model ID", true);
    };
    if (config.contains("providers"))
      for (const auto &[name, p] : config.at("providers").items())
        prefix(name);
    for (auto name : {"ollama", "lmstudio", "llamacpp", "openrouter",
                      "orcarouter", "antseed", "chatgpt", "gemini", "grok", "deepseek"})
      prefix(name);
  } else if (cmd == "/models") {
    for (const auto &spec : commands) {
      if (spec.role.empty())
        continue;
      auto key = model_key(spec.name);
      out.push_back({spec.role, redact(model_selection(config, key)),
                     spec.name + " ", true});
    }
  } else if (cmd == "/goal") {
    add("status", "Inspect the active reviewed goal");
    add("resume", "Continue a paused or incomplete goal");
    add("clear", "Clear the active goal from this session");
  } else if (cmd == "/verify") {
    add("auto", "Choose a minimum for each artifact");
    add("existence", "Check that the artifact exists");
    add("structural", "Validate syntax or format");
    add("functional", "Test expected behavior");
    add("behavioral", "Exercise edge cases");
    add("integration", "Test with surrounding systems");
    add("requirement", "Verify the requested outcome");
  } else if (cmd == "/effort") {
    add("auto", "Select reasoning effort per request");
    add("low", "Fast, light reasoning");
    add("medium", "Balanced reasoning");
    add("high", "Deep reasoning");
    add("xhigh", "Extra-high reasoning where supported");
    add("max", "Maximum reasoning where supported");
  } else if (cmd == "/autocompact") {
    add("default", "Use the default per-model threshold");
    add("100k", "Auto-compact at 100k tokens");
    add("200k", "Auto-compact at 200k tokens");
    add("250k", "Auto-compact at 250k tokens");
    add("400k", "Auto-compact at 400k tokens");
    add("1M", "Auto-compact at 1M tokens");
  } else if (cmd == "/profile") {
    out.push_back(
        {"save", "Save current model settings", "/profile save ", true});
    out.push_back({"load", "Choose saved settings", "/profile load ", true});
    for (const auto &id : config.value("_profile_names", vector<string>{}))
      if (printable(id) && id.size() <= 64 && redact(id) == id)
        add("load " + id, "Restore saved settings");
  } else if (cmd == "/tools") {
    for (const auto &spec : tool_specs(false)) {
      const auto &fn = spec.at("function");
      add(fn.at("name"), clipped(fn.at("description"), 110));
    }
  } else if (cmd == "/models-refresh") {
    add("all", "refresh active providers");
    for (const auto &provider : inventory_providers(config)) {
      auto it = inventory.find(provider);
      string hint = "fetch model list";
      if (it != inventory.end()) {
        if (it->contains("error"))
          hint = it->at("error");
        else if (it->contains("ids"))
          hint = to_string(it->at("ids").size()) + " models · " +
                 it->at("refreshed").get<string>();
      }
      add(provider, hint);
    }
  } else if (cmd == "/agents") {
    add("reports", "Recent worker handoffs");
  } else if (cmd == "/agent") {
    add("default", "Built-in Makorin agent");
    try {
      for (const auto &[name, profile] :
           discover_agents(config, fs::current_path())) {
        string detail = profile.description.empty()
                            ? "custom · " + profile.origin
                            : profile.description + " · " + profile.origin;
        add(name, clipped(detail, 110));
      }
    } catch (const exception &) {
      // Unreadable custom agent directories must not break /agent completion.
    }
  } else if (cmd == "/git") {
    add("status", "Working tree and branch");
    add("branches", "Local branches and tips");
    add("verify",
        "Compare local HEAD and clean state with the live GitHub origin");
    add("log", "Last 15 commits");
    add("diff", "Unstaged change statistics");
    add("staged", "Staged change statistics");
    add("patch", "Unstaged patch · optional file");
    add("staged-patch", "Staged patch · optional file");
  } else if (cmd == "/mcp") {
    if (config.contains("mcp") && config["mcp"].is_object()) {
      for (const auto &[name, server] : config["mcp"].items())
        add(name, "inspect tools");
    }
  } else if (cmd == "/skills") {
    for (const auto &skill : skill_catalog(fs::current_path())) {
      string name = skill.at("name");
      auto shadowed = skill.at("shadowed").size();
      add(name,
          shadowed ? to_string(shadowed + 1) + " sources" : "read SKILL.md");
      for (size_t i = 0; i < shadowed; ++i) {
        fs::path origin = skill.at("shadowed").at(i).get<string>();
        auto location = origin.parent_path().parent_path().parent_path();
        add(name + "@" + to_string(i + 2),
            redact(location.filename().string()) + " · alternate source");
      }
    }
  } else if (cmd == "/directives") {
    add("reload", "Refresh directives from disk");
    try {
      auto bundle = load_directives(config, false, true);
      for (const auto &f : bundle.active_files)
        add(f.display_name, clipped(f.summary, 110));
    } catch (const exception &) {
      // Unreadable directives must not break /directives completion.
    }
  } else if (cmd == "/resume" && journal) {
    for (const auto &row : session_previews(journal->dir)) {
      if (row.id == session)
        continue;
      string label = row.request.empty() ? "Untitled session" : row.request;
      if (row.pending)
        label = "Unfinished · " + label;
      out.push_back(
          {label, row.id.substr(0, 10) + "  " + row.date, cmd + " " + row.id});
    }
  } else if (cmd == "/retry") {
    add("list", "show unfinished requests");
    if (journal)
      for (const auto &request : journal->pending_requests()) {
        string id = request.at("id");
        string detail = clipped(redact(request.at("text")), 120);
        out.push_back({id, detail, cmd + " " + id + " ", true});
      }
  } else if (cmd == "/help") {
    for (const auto &spec : commands)
      add(spec.name, spec.description);
  } else if (cmd == "/index" || cmd == "/semantic") {
    if (cmd == "/semantic")
      out.push_back(
          {"--offset", "Continue a semantic page", cmd + " --offset ", true});
    out.push_back({"--in", "Limit search to a folder", cmd + " --in ", true});
    for (auto &path : search_directories(fs::current_path())) {
      if (!printable(path))
        continue;
      ostringstream line;
      line << cmd << " --in " << quoted(path) << " ";
      out.push_back({"--in " + path, "search here", line.str(), true});
    }
  } else if (cmd == "/mode") {
    add("yolo", "Run sandboxed shell actions without prompting");
    add("confirm", "Prompt before non-whitelisted shell actions");
    add("human", "Execute your commands in the sandbox into history");
  } else if (cmd == "/export") {
    add(session + ".jsonl", "session file", true);
    add(session + ".traj.json", "Canonical mini-swe-agent-1.1 trajectory",
        true);
    add("~/", "home directory", true);
  } else if (cmd == "/lsp") {
    add("status", "show configured and running LSP servers");
    add("shutdown", "stop all running LSP servers");
  } else if (cmd == "/spills") {
    add("sweep", "remove expired spill artifacts");
    if (journal) {
      try {
        for (const auto &entry : SpillStore(journal->dir, journal->id).list()) {
          if (entry.is_object() && entry.contains("id") &&
              entry["id"].is_string()) {
            auto id = entry["id"].get<string>();
            auto detail = to_string(entry.value("lines", 0ULL)) + " lines · " +
                          to_string(entry.value("bytes", 0ULL)) + " bytes";
            add(id, detail);
          }
        }
      } catch (const exception &) {
      }
    }
  }
  return out;
}

vector<string> inventory_providers(const Json &config, bool active_only) {
  set<string> names;
  if (active_only)
    names.insert("grok");
  else
    names = {"chatgpt", "gemini", "grok",   "deepseek", "openrouter", "orcarouter",
             "ollama",  "lmstudio", "llamacpp", "antseed"};
  for (auto key : {"model", "decision_model", "review_model", "sub_model",
                   "embedding_model"}) {
    auto model = config.value(key, "");
    if (auto p = model.find('/'); p != string::npos)
      names.insert(model.substr(0, p));
  }
  if (config.contains("providers"))
    for (const auto &[name, p] : config.at("providers").items()) {
      if (!printable(name) || name.find_first_of(" /") != string::npos)
        continue;
      if (active_only && p.is_object() && p.value("discovery", true) == false)
        names.erase(name);
      else
        names.insert(name);
    }
  return {names.begin(), names.end()};
}

Json Commands::model_catalog(const string &cmd) const {
  Json rows = Json::array();
  for (const auto &choice : options(cmd))
    rows.push_back({{"id", choice.name},
                    {"detail", choice.detail},
                    {"selectable", !choice.edit}});
  return rows;
}

Menu Commands::preview(const string &line) {
  Menu menu;
  if (!line.starts_with("/") || line.find_first_of("\r\n\t") != string::npos)
    return menu;
  auto pos = line.find(' ');
  auto name = line.substr(0, pos);
  auto spec = lookup(name);
  if (pos == string::npos && (!spec || spec->args.empty() || spec->text())) {
    menu.title = "Commands";
    menu.label_width = 16;
    static const auto builtins = [] {
      vector<Choice> items;
      for (const auto &cmd : commands)
        items.push_back({cmd.name, cmd.description,
                         cmd.name + (cmd.args.empty() ? "" : " "),
                         !cmd.args.empty()});
      return items;
    }();
    vector<Choice> all = builtins;
    constexpr const char *kCustomKey = "!custom_commands";
    if (!cache.contains(kCustomKey)) {
      vector<Choice> custom_items;
      try {
        for (const auto &[cname, custom] : discover_custom_commands(
                 config, fs::current_path(), builtin_command_names())) {
          string full = "/" + cname;
          bool takes_args = custom.body.find("$ARGUMENTS") != string::npos;
          string detail = custom.description.empty()
                              ? "custom command · " + custom.origin
                              : custom.description;
          custom_items.push_back({full, clipped(detail, 110),
                                  full + (takes_args ? " " : ""), takes_args});
        }
      } catch (const exception &) {
        // Unreadable custom command directories must not break `/` browsing.
      }
      cache[kCustomKey] = std::move(custom_items);
    }
    const auto &custom_items = cache.at(kCustomKey);
    all.insert(all.end(), custom_items.begin(), custom_items.end());
    filter(menu, all, line.substr(1), true);
    if (menu.items.empty())
      menu.title = "No matching command";
    if (!spec || spec->args == "TASK" || spec->args == "TEXT")
      menu.enter = Enter::select;
    return menu;
  }
  if (!spec || spec->args.empty())
    return menu;
  auto query = pos == string::npos ? "" : trim(line.substr(pos + 1));
  menu.title = name + " " + spec->args;
  if (spec->text()) {
    if (name == "/goal") {
      if (!cache.contains(name))
        cache[name] = options(name);
      const string q = lower_ascii(query);
      bool exact = false;
      for (const auto &item : cache.at(name)) {
        const auto item_lower = lower_ascii(item.name);
        if (item_lower.starts_with(q)) {
          menu.items.push_back(item);
          if (item_lower == q)
            exact = true;
        }
      }
      if (query.empty()) {
        menu.title += "   " + spec->description;
        return menu;
      }
      if (menu.items.empty())
        return {};
      menu.enter = exact ? Enter::submit : Enter::select;
      return menu;
    }
    if (!query.empty())
      return {};
    menu.title += "   " + spec->description;
    return menu;
  }
  menu.bare_options = pos == string::npos;
  const bool picking = model_picker(name);
  if (picking) {
    menu.model_choices = true;
    menu.label_width = 24;
  }
  if (name == "/models") {
    menu.title = "Model settings";
    menu.role_choices = true;
    menu.label_width = 10;
    menu.enter = query.empty() ? Enter::submit : Enter::select;
    filter(menu, options(name), query, false, true);
    if (menu.items.empty()) {
      menu.title = "No role found · try Main or Workers";
      menu.keep_filter = true;
    }
    return menu;
  }
  if (name == "/git" || name == "/mode")
    menu.label_width = 8;
  if (name == "/jobs" && journal) {
    auto rows = journal->insights("shell_jobs");
    bool stop = query == "cancel" || query.starts_with("cancel ");
    menu.title = stop ? "Cancel a running shell · Tab fills ID"
                      : "Background shells · /jobs cancel ID";
    menu.label_width = 13;
    if (stop)
      query = trim(query.substr(6));
    for (auto it = rows.rbegin(); it != rows.rend(); ++it) {
      auto id = it->value("id", "");
      if (!id.starts_with(query) || (stop && it->at("status") != "running"))
        continue;
      auto detail = it->value("status", "") + "  " + it->value("role", "") +
                    "  " + it->value("command", "");
      menu.items.push_back(
          {id, detail, (stop ? "/jobs cancel " : "/jobs ") + id});
    }
    // Never infer a cancellation target from an incomplete ID on Enter.
    return menu;
  }
  if (!spec->role.empty()) {
    auto key = model_key(name);
    menu.current = model_selection(config, key);
    menu.title = key == "model"
                     ? "Main model"
                     : spec->role + "  " + redact(model_selection(config, key));
    if (query.empty())
      menu.enter = menu.bare_options ? Enter::expand : Enter::select;
  }
  if (!cache.contains(name)) {
    try {
      cache[name] = options(name);
    } catch (const exception &e) {
      menu.title = "Cannot list options  " + redact(e.what());
      return menu;
    }
  }
  if (name == "/git" &&
      (query == "approve" || query.starts_with("approve ") ||
       query == "decline" || query.starts_with("decline ") ||
       query.starts_with("patch ") || query.starts_with("staged-patch ") ||
       query.starts_with("diff ") || query.starts_with("staged ")))
    return {};
  if (name == "/retry" && pos != string::npos) {
    auto split = query.find(' ');
    string id = query.substr(0, split);
    auto &known = cache.at(name);
    if (any_of(known.begin(), known.end(),
               [&](const Choice &choice) {
                 return choice.edit && choice.name == id;
               }) &&
        (split != string::npos || line.ends_with(' '))) {
      string action =
          split == string::npos ? "" : trim(query.substr(split + 1));
      string prefix = name + " " + id + " ";
      menu.title = "Recovery for " + id;
      vector<Choice> actions = {
          {"resume", "Continue with the saved evidence", prefix + "resume"},
          {"restart", "Start the request again", prefix + "restart"},
          {"abandon", "Close this unfinished request", prefix + "abandon",
           true}};
      filter(menu, actions, action);
      if (!action.empty() && action != "abandon")
        menu.enter = Enter::select;
      return menu;
    }
    if (any_of(known.begin(), known.end(), [&](const Choice &choice) {
          return choice.edit && choice.name == query;
        })) {
      filter(menu, known, query);
      return menu;
    }
  }
  if (name == "/resume") {
    menu.title = "Saved sessions";
    if (query.empty())
      menu.enter = Enter::expand;
    menu.detail_width = 28;
    const bool full_id = session_id(query);
    const string needle = lower_ascii(query);
    for (const auto &choice : cache.at(name)) {
      if (choice.line == "/resume " + query) {
        menu.items = {choice};
        return menu;
      }
      if (!full_id &&
          (lower_ascii(choice.name).find(needle) != string::npos ||
           lower_ascii(choice.detail).find(needle) != string::npos ||
           choice.line.find(needle, name.size() + 1) != string::npos))
        menu.items.push_back(choice);
    }
    if (!query.empty() && !full_id)
      menu.enter = Enter::select;
    if (menu.items.empty())
      menu.title = query.empty() ? "No other sessions in this workspace"
                                 : "No matching session";
    return menu;
  }
  if (name == "/profile" && (query.starts_with("save ") ||
                             (query == "save" && line.ends_with(' ')))) {
    menu.title = "Save model settings · type a profile name";
    return menu;
  }
  string prior;
  if (name == "/compare") {
    auto last = line.rfind(' ');
    if (last != string::npos && last > name.size()) {
      prior = trim(line.substr(name.size(), last - name.size()));
      if (!prior.empty())
        prior += " ";
      query = line.substr(last + 1);
    }
    if (count(prior.begin(), prior.end(), ' ') >=
        static_cast<ptrdiff_t>(compare_max))
      return {};
    menu.title = "Compare models · choose two to six";
  }
  filter(menu, cache.at(name), query, false,
         name == "/retry" || name == "/help" || picking || name == "/tools");
  // A status explanation for disabling a role is not a model match.
  if (picking && string_view("off").find(lower_ascii(query)) == string_view::npos)
    erase_if(menu.items, [](const Choice &choice) { return choice.name == "off"; });
  bool free_text = name == "/index" || name == "/semantic" ||
                   name == "/export" || name == "/tools";
  bool model_id = picking && query.find('/') != string::npos;
  if (picking && !model_id && menu.items.empty() &&
      query.find(' ') != string::npos) {
    istringstream words(lower_ascii(query));
    vector<string> terms;
    for (string word; words >> word;)
      terms.push_back(word);
    for (const auto &choice : cache.at(name)) {
      auto text = lower_ascii(choice.name);
      if (!choice.edit &&
          all_of(terms.begin(), terms.end(), [&](const string &term) {
            return text.find(term) != string::npos;
          }))
        menu.items.push_back(choice);
    }
  }
  if (model_id) {
    auto slash = query.find('/');
    auto provider = lower_ascii(query.substr(0, slash + 1)),
         term = lower_ascii(query.substr(slash + 1));
    // "ollama/foo" scopes to Ollama, but "qwen/qwen3" can be part
    // of a longer route. Only accept literal matches for a nested ID.
    const auto &choices = cache.at(name);
    bool scoped = any_of(choices.begin(), choices.end(), [&](const Choice &c) {
      return lower_ascii(c.name).starts_with(provider);
    });
    auto needle = lower_ascii(query);
    erase_if(menu.items, [&](const Choice &choice) {
      auto id = lower_ascii(choice.name);
      return scoped ? !id.starts_with(provider)
                    : id.find(needle) == string::npos;
    });
    if (!scoped && !menu.items.empty())
      menu.enter = Enter::select;
    bool shorthand = (provider == "gemini/" || provider == "chatgpt/" || provider == "grok/") &&
                     !term.empty() && term != "default" &&
                     !term.starts_with("gemini-") && !term.starts_with("grok-") &&
                     !term.starts_with("claude-") && !term.starts_with("gpt-");
    if (shorthand && !any_of(menu.items.begin(), menu.items.end(),
                             [&](const Choice &c) { return c.name == query; }))
      menu.enter = Enter::select;
    if (menu.items.empty() && !term.empty()) {
      for (auto &choice : cache.at(name)) {
        auto id = lower_ascii(choice.name);
        if (id.starts_with(provider) && !choice.edit &&
            id.find(term, provider.size()) != string::npos)
          menu.items.push_back(choice);
      }
    }
  }
  if (picking)
    stable_partition(menu.items.begin(), menu.items.end(),
                     [](const Choice &item) { return !item.edit; });
  if (name == "/compare") {
    for (auto &item : menu.items) {
      item.line = name + " " + prior + item.name;
      if (prior.empty() && !item.edit) {
        item.line += " ";
        item.edit = true;
      }
    }
    if (prior.empty() ||
        (query.empty() && count(prior.begin(), prior.end(), ' ') == 1))
      menu.enter = Enter::select;
  }
  if (!query.empty() && !free_text && !model_id)
    menu.enter = Enter::select;
  if (query.empty() && (name == "/export" || name == "/semantic"))
    menu.enter = Enter::select;
  // An unquoted scope followed by text is already a complete search.
  // Only Tab or explicit navigation may replace it with a folder name.
  if ((name == "/index" || name == "/semantic") && query.starts_with("--in ") &&
      query.find(' ', 5) != string::npos)
    return {};
  if (menu.items.empty()) {
    if (free_text)
      return query.empty() ? menu : Menu{};
    if (!picking)
      menu.title =
          query.empty() ? "No options available" : "No matching option";
    else
      menu.title = query.find('/') == string::npos
                       ? "No match · type provider/model"
                       : "Enter to use this model ID";
  }
  if (picking) {
    int loading = 0, errors = 0;
    for (auto &[provider, entry] : inventory.items()) {
      loading += entry.contains("loading");
      errors += entry.contains("error");
    }
    auto provider_prefix =
        model_id ? lower_ascii(query.substr(0, query.find('/'))) : string{};
    bool provider_loading =
        model_id && inventory.contains(provider_prefix) &&
        inventory.at(provider_prefix).contains("loading");
    if (menu.enter == Enter::select && menu.items.empty()) {
      menu.waiting_for_match = loading && (!model_id || provider_loading);
      if (model_id) {
        bool subscription = false;
        try {
          subscription = capabilities(config, query).value("subscription", false);
        } catch (const exception &) {
        }
        menu.title = subscription ? "No matching subscription model"
                                  : "No matching model";
      }
    }
    if (!spec->role.empty() && menu.items.empty() && !model_id &&
        !query.empty())
      menu.keep_filter = true;
    if (loading)
      menu.title = (menu.items.empty() && (!model_id || provider_loading))
                       ? "Fetching models…"
                       : menu.title + " · refreshing";
    else if (errors)
      menu.title +=
          " · " + to_string(errors) + " unavailable · /models-refresh";
  }
  return menu;
}
} // namespace mk
