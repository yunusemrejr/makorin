#include "commands.hpp"
#include "engine.hpp"
#include "index.hpp"
#include "provider.hpp"
#include <algorithm>
#include <cctype>
#include <iomanip>
#include <sstream>

namespace mk {
using namespace std;
namespace {
struct Command {
  string name, args, description, role = {};
  bool text() const {
    return args == "TEXT" || args == "[TEXT]" || args == "TASK";
  }
};
const Command commands[] = {
    {"/goal", "TASK", "Run a task with a second evidence pass"},
    {"/model", "[PROVIDER/ID]", "Inspect or switch the main model", "Main"},
    {"/sub-model", "[MODEL|off]", "Choose a worker model", "Workers"},
    {"/decision-model", "[MODEL|off]", "Classify effort and long output",
     "Decisions"},
    {"/embedding-model", "[MODEL|off]", "Choose a model for semantic search",
     "Embeddings"},
    {"/review-model", "[MODEL|off]", "Review consequential actions", "Review"},
    {"/models-refresh", "[PROVIDER]", "Refresh available models"},
    {"/capabilities", "[MODEL]", "Inspect model and media support"},
    {"/usage", "", "See tokens and cost by model and role"},
    {"/quota", "", "Refresh subscription windows"},
    {"/resources", "", "Inspect CPU, memory and disk"},
    {"/cleanup", "", "Inspect possible leftovers"},
    {"/git", "[VIEW]", "Inspect the working tree and commits"},
    {"/index", "[--in DIR] [Q]", "Map folders or search files locally"},
    {"/semantic", "[--in DIR] Q",
     "Send matching excerpts to the embedding model"},
    {"/skills", "[NAME[@VARIANT]]", "List skill origins or read a variant"},
    {"/mcp", "[SERVER]", "List servers or inspect tool schemas"},
    {"/peers", "", "Find live collaborators"},
    {"/inbox", "", "Collect messages from collaborators"},
    {"/notes", "[TEXT]", "Read or search workspace notes"},
    {"/note", "TEXT", "Record a workspace note"},
    {"/history", "[TEXT]", "Search recent workspace journals"},
    {"/export", "PATH", "Save a private JSONL copy without overwriting"},
    {"/session", "", "Show the resume command"},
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
string lower(string s) {
  for (auto &ch : s)
    ch = char(tolower(static_cast<unsigned char>(ch)));
  return s;
}
bool printable(const string &s) {
  return !s.empty() && s.size() <= 4096 && trim(s) == s &&
         s.find_first_of("\r\n\t") == string::npos && safe(s) == s &&
         redact(s) == s && valid_utf8(s);
}
void filter(Menu &menu, const vector<Choice> &all, const string &query,
            bool command = false, bool details = false) {
  const string q = lower(query);
  vector<Choice> other;
  for (const auto &item : all) {
    auto name = lower(item.name);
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
  if (menu.items.empty() && (command || details))
    for (const auto &item : all)
      if (lower(item.detail).find(q) != string::npos)
        menu.items.push_back(item);
}
} // namespace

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
  for (const auto &cmd : commands)
    out << "  " << left << setw(31) << (cmd.name + " " + cmd.args)
        << cmd.description << "\n";
  out << R"(
Use /resume to find sessions by request, date or ID.
Type / to search. Use ↑↓ to move, Tab to fill, Enter to choose, Esc to dismiss.
Use off to clear an optional model. Ctrl-C cancels work. Ctrl-D exits.
Model lists refresh in the background. /models-refresh all reloads active providers.
During work, Ctrl-] opens a correction. Enter queues it, Esc discards it.
/retry list shows unfinished requests.
makorin sessions   |   makorin resume ID   |   makorin -p "task"
makorin doctor     |   makorin --version  |   makorin --help)";
  return out.str();
}
string model_key(const string &cmd) {
  auto spec = lookup(cmd);
  if (!spec || spec->role.empty())
    return {};
  auto key = cmd.substr(1);
  replace(key.begin(), key.end(), '-', '_');
  return key;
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
  if (!key.empty() || cmd == "/capabilities") {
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
        if (embedding && (!supports_embeddings(caps) || kind == "chat"))
          return;
        if (!embedding && cmd != "/capabilities" &&
            (kind == "embedding" || caps.at("chat") == false) &&
            !(key == "decision_model" && decision))
          return;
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
            detail =
                caps.at("subscription") == true ? "subscription" : "provider";
          else
            detail += " · listed";
        }
        if (caps.at("context").is_number())
          detail += " · " + caps.at("context").dump() + " ctx";
        if (cmd == "/capabilities" && caps.at("chat") == false)
          detail += " · chat disabled";
        if (embedding && kind != "embedding" && caps.at("embeddings").is_null())
          detail += " · embeddings unknown";
        add(id, detail);
      } catch (const exception &) {
        // An invalid favorite must not prevent choosing a working route.
      }
    };
    const string current = config.at(key.empty() ? "model" : key);
    model(current, "current");
    if (!key.empty() && key != "model")
      add("off",
          (current.empty() ? "current · "s : ""s) +
              (key == "sub_model" || key == "review_model" ? "inherit main"
                                                           : "disable"));
    if (key == "decision_model")
      for (const auto &[provider, row] : inventory.items())
        if (row.contains("ids"))
          for (const auto &id : row.at("ids"))
            if (native_decision(id))
              model(id, "inventory");
    for (const auto &spec : commands)
      if (!spec.role.empty())
        model(config.at(model_key(spec.name)), spec.role);
    if (config.contains("favorites") && config.at("favorites").is_array())
      for (const auto &id : config.at("favorites"))
        if (id.is_string())
          model(id, "favorite");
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
         {"chatgpt/default", "gemini/default", "deepseek/deepseek-flash"})
      model(id, "preset · access unverified");
    auto prefix = [&](const string &name) {
      if (embedding &&
          (name == "chatgpt" || name == "gemini" || name == "deepseek"))
        return;
      add(name + "/", "type a model ID", true);
    };
    if (config.contains("providers"))
      for (const auto &[name, p] : config.at("providers").items())
        prefix(name);
    for (auto name : {"ollama", "lmstudio", "llamacpp", "openrouter",
                      "orcarouter", "antseed", "chatgpt", "gemini", "deepseek"})
      prefix(name);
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
  } else if (cmd == "/git") {
    add("status", "Working tree and branch");
    add("branches", "Local branches and tips");
    add("log", "Last 15 commits");
    add("diff", "Unstaged change statistics");
    add("staged", "Staged change statistics");
    add("patch", "Unstaged patch · optional file");
    add("staged-patch", "Staged patch · optional file");
  } else if (cmd == "/mcp") {
    for (const auto &[name, server] : config.at("mcp").items())
      add(name, "inspect tools");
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
    out.push_back({"--in", "Limit search to a folder", cmd + " --in ", true});
    for (auto &path : search_directories(fs::current_path())) {
      if (!printable(path))
        continue;
      ostringstream line;
      line << cmd << " --in " << quoted(path) << " ";
      out.push_back({"--in " + path, "search here", line.str(), true});
    }
  } else if (cmd == "/export") {
    add(session + ".jsonl", "session file", true);
    add("~/", "home directory", true);
  }
  return out;
}

vector<string> inventory_providers(const Json &config, bool active_only) {
  set<string> names;
  if (!active_only)
    names = {"chatgpt", "gemini",   "deepseek", "openrouter", "orcarouter",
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
    static const auto all = [] {
      vector<Choice> items;
      for (const auto &cmd : commands)
        items.push_back({cmd.name, cmd.description,
                         cmd.name + (cmd.args.empty() ? "" : " "),
                         !cmd.args.empty()});
      return items;
    }();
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
    if (!query.empty())
      return {};
    menu.title += "   " + spec->description;
    return menu;
  }
  menu.bare_options = pos == string::npos;
  if (!spec->role.empty() || name == "/capabilities")
    menu.label_width = 24;
  if (name == "/git")
    menu.label_width = 8;
  if (!spec->role.empty()) {
    auto key = model_key(name);
    menu.title = key == "model"
                     ? "Main model"
                     : spec->role + "  " + redact(model_selection(config, key));
    if (query.empty())
      menu.enter = Enter::expand;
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
      (query.starts_with("patch ") || query.starts_with("staged-patch ")))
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
    const string needle = lower(query);
    for (const auto &choice : cache.at(name)) {
      if (choice.line == "/resume " + query) {
        menu.items = {choice};
        return menu;
      }
      if (!full_id &&
          (lower(choice.name).find(needle) != string::npos ||
           lower(choice.detail).find(needle) != string::npos ||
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
  filter(menu, cache.at(name), query, false,
         name == "/retry" || name == "/help" || !spec->role.empty() ||
             name == "/capabilities");
  bool free_text = name == "/index" || name == "/semantic" || name == "/export";
  bool model_id = (!spec->role.empty() || name == "/capabilities") &&
                  query.find('/') != string::npos;
  bool model_picker = !spec->role.empty() || name == "/capabilities";
  if (model_picker && !model_id && menu.items.empty() &&
      query.find(' ') != string::npos) {
    istringstream words(lower(query));
    vector<string> terms;
    for (string word; words >> word;)
      terms.push_back(word);
    for (const auto &choice : cache.at(name)) {
      auto text = lower(choice.name);
      if (!choice.edit &&
          all_of(terms.begin(), terms.end(), [&](const string &term) {
            return text.find(term) != string::npos;
          }))
        menu.items.push_back(choice);
    }
  }
  if (model_id) {
    auto slash = query.find('/');
    auto provider = lower(query.substr(0, slash + 1)),
         term = lower(query.substr(slash + 1));
    bool shorthand = (provider == "gemini/" || provider == "chatgpt/") &&
                     !term.empty() && term != "default" &&
                     !term.starts_with("gemini-") &&
                     !term.starts_with("claude-") && !term.starts_with("gpt-");
    if (shorthand)
      menu.enter = Enter::select;
    if (menu.items.empty() && !term.empty()) {
      for (auto &choice : cache.at(name)) {
        auto id = lower(choice.name);
        if (id.starts_with(provider) && !choice.edit &&
            id.find(term, provider.size()) != string::npos)
          menu.items.push_back(choice);
      }
    }
  }
  if (!spec->role.empty() || name == "/capabilities")
    stable_partition(menu.items.begin(), menu.items.end(),
                     [](const Choice &item) { return !item.edit; });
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
    if (name == "/skills" || name == "/mcp" || name == "/git" ||
        name == "/retry" || name == "/models-refresh" || name == "/help")
      menu.title =
          query.empty() ? "No options available" : "No matching option";
    else
      menu.title = query.find('/') == string::npos
                       ? "No match · type provider/model"
                       : "Enter to use this model ID";
  }
  if (!spec->role.empty() || name == "/capabilities") {
    int loading = 0, errors = 0;
    for (auto &[provider, entry] : inventory.items()) {
      loading += entry.contains("loading");
      errors += entry.contains("error");
    }
    if (menu.enter == Enter::select && menu.items.empty()) {
      menu.waiting_for_match =
          loading &&
          (!model_id || (inventory.contains(query.substr(0, query.find('/'))) &&
                         inventory.at(query.substr(0, query.find('/')))
                             .contains("loading")));
      if (model_id)
        menu.title = "No matching subscription model";
    }
    if (loading)
      menu.title = menu.items.empty() ? "Fetching models…"
                                      : menu.title + " · refreshing";
    else if (errors)
      menu.title +=
          " · " + to_string(errors) + " unavailable · /models-refresh";
  }
  return menu;
}
} // namespace mk
