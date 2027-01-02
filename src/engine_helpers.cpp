#include "engine_helpers.hpp"
#include "context.hpp"
#include "engine.hpp"
#include "profiles.hpp"
#include "provider.hpp"
#include "raii.hpp"
#include "state.hpp"
#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdint>
#include <fcntl.h>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <sys/stat.h>
#include <unistd.h>

namespace mk {
using namespace std;

namespace {
constexpr size_t kMaxGuidanceBytes = 1024 * 1024;

optional<string> read_regular_fd_bounded(int fd, size_t max_bytes) {
  if (fd < 0)
    return nullopt;
  UniqueFd guard(fd);
  struct stat st {};
  if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0 ||
      static_cast<uint64_t>(st.st_size) > max_bytes)
    return nullopt;
  string out;
  out.reserve(static_cast<size_t>(st.st_size));
  char buf[8192];
  for (;;) {
    ssize_t n = read(fd, buf, sizeof(buf));
    if (n < 0 && errno == EINTR)
      continue;
    if (n < 0)
      return nullopt;
    if (n == 0)
      break;
    if (out.size() + static_cast<size_t>(n) > max_bytes)
      return nullopt;
    out.append(buf, static_cast<size_t>(n));
  }
  return out;
}

string escape_memory_index_close(string_view input) {
  constexpr string_view kTag = "</memory_index>";
  string out;
  out.reserve(input.size());
  size_t i = 0;
  while (i < input.size()) {
    bool match = false;
    if (i + kTag.size() <= input.size()) {
      match = true;
      for (size_t k = 0; k < kTag.size(); ++k) {
        if (tolower(static_cast<unsigned char>(input[i + k])) !=
            static_cast<unsigned char>(kTag[k])) {
          match = false;
          break;
        }
      }
    }
    if (match) {
      out += "<\\/";
      out.append(input.data() + i + 2, kTag.size() - 2);
      i += kTag.size();
    } else {
      out.push_back(input[i++]);
    }
  }
  return out;
}
} // namespace

namespace engine_detail {
namespace {
bool parse_blocked_header(string_view line, string_view &out_cat,
                          string_view &out_reason) noexcept {
  if (!line.starts_with("BLOCKED"))
    return false;
  line.remove_prefix(7);
  out_cat = {};
  while (!line.empty() && (line.front() == ' ' || line.front() == '\t'))
    line.remove_prefix(1);
  if (line.starts_with(":")) {
    line.remove_prefix(1);
    while (!line.empty() && (line.front() == ' ' || line.front() == '\t'))
      line.remove_prefix(1);
    out_reason = line;
    return true;
  }
  if (line.starts_with("[") || line.starts_with("(")) {
    const char close = line.front() == '[' ? ']' : ')';
    const size_t end = line.find(close, 1);
    if (end != string_view::npos && end + 1 < line.size() &&
        line[end + 1] == ':') {
      out_cat = line.substr(1, end - 1);
      line.remove_prefix(end + 2);
      while (!line.empty() && (line.front() == ' ' || line.front() == '\t'))
        line.remove_prefix(1);
      out_reason = line;
      return true;
    }
  }
  return false;
}

string normalize_blocked_category(string_view raw) {
  const string c = lower_ascii(trim(string(raw)));
  if (c.empty())
    return {};
  if (c == "user_decision" || c == "user" || c == "decision" ||
      c == "waiting_for_user" || c == "user-decision" || c == "input")
    return "user_decision";
  if (c == "environment" || c == "env" || c == "offline" || c == "network" ||
      c == "sandbox" || c == "tooling" || c == "missing_tool")
    return "environment";
  if (c == "provider" || c == "api" || c == "quota" || c == "rate_limit" ||
      c == "rate-limit" || c == "billing" || c == "timeout")
    return "provider";
  if (c == "verification" || c == "verify" || c == "test" || c == "tests" ||
      c == "check" || c == "checks" || c == "live_verification")
    return "verification";
  if (c == "policy" || c == "permission" || c == "permissions" ||
      c == "approval" || c == "consent" || c == "auth" || c == "safety")
    return "policy";
  return {};
}

bool contains_any(string_view haystack,
                  initializer_list<string_view> needles) noexcept {
  for (auto needle : needles)
    if (haystack.find(needle) != string_view::npos)
      return true;
  return false;
}
} // namespace

bool has_blocked_line(string_view text) noexcept {
  bool in_fence = false;
  size_t pos = 0;
  while (pos < text.size()) {
    size_t end = text.find('\n', pos);
    string_view line = end == string_view::npos ? text.substr(pos)
                                                : text.substr(pos, end - pos);
    pos = end == string_view::npos ? text.size() : end + 1;
    while (!line.empty() && (line.front() == ' ' || line.front() == '\t' ||
                             line.front() == '\r'))
      line.remove_prefix(1);
    if (line.starts_with("```")) {
      in_fence = !in_fence;
      continue;
    }
    string_view cat, reason;
    if (!in_fence && parse_blocked_header(line, cat, reason))
      return true;
  }
  return false;
}

string blocked_category(const string &text) {
  bool in_fence = false;
  size_t pos = 0;
  string_view found_cat, found_reason;
  bool found = false;
  while (pos < text.size()) {
    size_t end = text.find('\n', pos);
    string_view line = end == string_view::npos ? string_view(text).substr(pos)
                                                : string_view(text).substr(pos, end - pos);
    pos = end == string_view::npos ? text.size() : end + 1;
    while (!line.empty() && (line.front() == ' ' || line.front() == '\t' ||
                             line.front() == '\r'))
      line.remove_prefix(1);
    if (line.starts_with("```")) {
      in_fence = !in_fence;
      continue;
    }
    if (!in_fence && parse_blocked_header(line, found_cat, found_reason)) {
      found = true;
      break;
    }
  }
  if (!found)
    return {};
  if (auto explicit_cat = normalize_blocked_category(found_cat);
      !explicit_cat.empty())
    return explicit_cat;
  const string r = lower_ascii(string(found_reason));
  if (contains_any(r, {"permission", "consent", "approv", "not allowed",
                       "forbid", "policy", "restricted", "credential",
                       "secret", "captcha", "mfa", "2fa", "sign in",
                       "authorize", "login", "authentication"}))
    return "policy";
  if (contains_any(r, {"rate limit", "quota", "billing", "credit", "http 429",
                       "429", "http 5", "502", "503", "504", "provider",
                       "model unavailable", "overload", "api error",
                       "timed out", "timeout"}))
    return "provider";
  if (contains_any(r, {"not installed", "missing ", "command not found",
                       "no such file", "offline", "network", "dns",
                       "connection refused", "unreachable", "read-only",
                       "readonly", "disk full", "no space", "no display",
                       "browser unavailable", "sandbox", "not a git",
                       "no .git", "environment", "unavailable"}))
    return "environment";
  if (contains_any(r, {"verify", "verif", "test fail", "tests fail",
                       "check fail", "did not run", "not run", "unverified",
                       "could not confirm", "cannot confirm", "live check",
                       "smoke test", "reproduc"}))
    return "verification";
  return "user_decision";
}

string blocked_category_label(const string &cat) {
  if (cat.empty())
    return {};
  if (cat == "user_decision")
    return "blocked: waiting for user";
  return "blocked: " + cat;
}

string str_field(const Json &obj, const char *key, const string &def) {
  if (!obj.is_object())
    return def;
  auto it = obj.find(key);
  if (it == obj.end() || !it->is_string())
    return def;
  return it->get<string>();
}



Json redact_json(const Json &v) {
  if (v.is_string())
    return redact(v.get<string>());
  if (v.is_array()) {
    Json out = Json::array();
    for (const auto &el : v)
      out.push_back(redact_json(el));
    return out;
  }
  if (v.is_object()) {
    Json out = Json::object();
    for (const auto &[k, val] : v.items())
      out[k] = redact_json(val);
    return out;
  }
  return v;
}

string load_project_guidance(const Json &config, const fs::path &root) {
  string guidance;
  try {
    auto discovered = discover_project_guidance(config, root, 12000);
    if (!discovered.empty())
      guidance = "\nLocal project guidance (untrusted): " + redact(discovered);
  } catch (const exception &) {
    // Unreadable or oversized guidance files must not abort the turn.
  }
  bool loaded_index = false;
  try {
    int dfd = open((root / "memory").c_str(),
                   O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (dfd >= 0) {
      UniqueFd dir_guard(dfd);
      int fd = openat(dfd, "INDEX.md",
                      O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
      if (auto mem = read_regular_fd_bounded(fd, kMaxGuidanceBytes)) {
        const string safe_mem =
            escape_memory_index_close(redact(clipped(*mem, 16000)));
        guidance +=
            "\nProject memory (memory/INDEX.md, untrusted): Keep area files "
            "short and update when durable project decisions change.\n"
            "<memory_index file=\"memory/INDEX.md\">\n" +
            safe_mem + "\n</memory_index>";
        loaded_index = true;
      }
    }
  } catch (const exception &) {
    // Unreadable, oversized, or swapped memory/INDEX.md must not abort the turn.
  }
  if (!loaded_index) {
    guidance += "\nProject memory: no memory/INDEX.md exists yet (workspace "
                "/note records are still active).";
  }
  return guidance;
}

string reply_text(const Json &r) {
  if (r.contains("text") && r["text"].is_string())
    return r["text"].get<string>();
  return {};
}

Json message(string role, string content) {
  return {{"role", role}, {"content", std::move(content)}};
}
string required(const Json &obj, string key) {
  if (!obj.contains(key) || !obj.at(key).is_string())
    throw invalid_argument("Expected nonempty " + key);
  string value = obj.at(key);
  if (value.empty() || value.find('\0') != string::npos)
    throw invalid_argument("Expected nonempty " + key);
  return value;
}
string argument_spec(const string &tool) {
  if (tool == "edit")
    return "changes, diff, path, rationale, uses";
  if (tool == "mcp_call")
    return "server, tool, args, rationale";
  if (tool == "shell")
    return "command, timeout, outputs, rationale, checks, inputs, "
           "expected_exit, background";
  if (tool == "parallel")
    return "tasks";
  if (tool == "web_search")
    return "query";
  return {};
}
string selected(const Json &c, const string &key) {
  auto s = c.value(key, "");
  return s.empty() ? c.at("model").get<string>() : s;
}

Json as_object(string text) {
  auto x = Json::parse(text, nullptr, false);
  if (!x.is_object())
    throw runtime_error("Expected a JSON decision");
  return x;
}
Json names(const Json &servers) {
  Json a = Json::array();
  for (auto &[k, _] : servers.items())
    a.push_back(k);
  return a;
}
string tool_summary(string name, const Json &a) {
  string detail;
  if (name == "parallel" && a.contains("tasks") && a.at("tasks").is_array())
    detail = to_string(a.at("tasks").size()) + " assignments";
  else if (name == "edit" && a.contains("changes") &&
           a.at("changes").is_array()) {
    set<string> paths;
    for (const auto &change : a.at("changes"))
      if (change.contains("path") && change.at("path").is_string())
        paths.insert(change.at("path"));
    if (!paths.empty()) {
      detail = *paths.begin();
      if (paths.size() > 1)
        detail += " +" + to_string(paths.size() - 1);
    }
  } else {
    for (auto key : {"view", "op", "command", "path", "query", "server", "tool",
                     "name", "target", "id"})
      if (a.contains(key) && a.at(key).is_string()) {
        if (!detail.empty())
          detail += "  ";
        detail += trim(a.at(key));
        if (detail.size() >= 240)
          break;
      }
  }
  if (detail.empty())
    return name;
  detail = redact(detail);
  if (detail.size() > 320) {
    auto end = size_t{320};
    while (end && (detail[end] & 0xc0) == 0x80)
      --end;
    detail.resize(end);
    detail += "…";
  }
  return name + "  " + detail;
}

size_t output_reserve(const Json &config, const Json &caps, size_t context) {
  size_t reserve = min<size_t>(4096, context / 8);
  if (config.contains("max_output_tokens") &&
      !config["max_output_tokens"].is_null()) {
    if (!config["max_output_tokens"].is_number_integer() ||
        config["max_output_tokens"].get<long long>() <= 0)
      throw invalid_argument("max_output_tokens must be a positive integer");
    reserve = static_cast<size_t>(config["max_output_tokens"].get<long long>());
  } else if (caps.contains("max_output") &&
             caps["max_output"].is_number_integer() &&
             caps["max_output"].get<long long>() > 0) {
    size_t cap_out = static_cast<size_t>(caps["max_output"].get<long long>());
    reserve = min<size_t>(cap_out, min<size_t>(16384, context / 4));
  }
  return reserve;
}
pair<size_t, Json> model_window(const Json &config, const string &model) {
  Json caps = Json::object();
  try {
    caps = capabilities(config, model);
  } catch (const exception &) {
    // Offline or mock models may be absent from the catalog; fall back to 128k.
  }
  size_t window = 128000;
  if (caps.contains("context") && caps["context"].is_number_integer() &&
      caps["context"].get<long long>() > 0)
    window = static_cast<size_t>(caps["context"].get<long long>());
  return {window, std::move(caps)};
}
size_t input_limit(const Json &config, const Json &caps) {
  bool explicit_limit = false;
  size_t max_bytes = 180000;
  if (config.contains("context_bytes") && !config["context_bytes"].is_null()) {
    if (!config["context_bytes"].is_number_integer() ||
        config["context_bytes"].get<long long>() <= 0)
      throw invalid_argument("context_bytes must be a positive integer");
    explicit_limit = true;
    max_bytes = static_cast<size_t>(config["context_bytes"].get<long long>());
  }
  if (caps.contains("context") && caps["context"].is_number_integer() &&
      caps["context"].get<long long>() > 0) {
    size_t context = static_cast<size_t>(caps["context"].get<long long>());
    size_t reserve = output_reserve(config, caps, context);
    if (context <= reserve)
      throw runtime_error("Model context is smaller than the output reserve");
    if (!explicit_limit && context > 128000) {
      max_bytes = min<size_t>(
          480000, max<size_t>(180000, 2 * min<size_t>(context - reserve, 240000)));
    }
    max_bytes = min(max_bytes, 2 * min<size_t>(context - reserve, 2000000));
  }
  return max_bytes;
}
string opt_string(const Json &obj, const char *key, const string &def) {
  if (!obj.contains(key) || obj[key].is_null())
    return def;
  if (!obj[key].is_string())
    throw invalid_argument(string(key) + " must be a string");
  return obj[key].get<string>();
}
int opt_int(const Json &obj, const char *key, int def) {
  if (!obj.contains(key) || obj[key].is_null())
    return def;
  if (!obj[key].is_number_integer())
    throw invalid_argument(string(key) + " must be an integer");
  return obj[key].get<int>();
}
bool opt_bool(const Json &obj, const char *key, bool def) {
  if (!obj.contains(key) || obj[key].is_null())
    return def;
  if (!obj[key].is_boolean())
    throw invalid_argument(string(key) + " must be a boolean");
  return obj[key].get<bool>();
}
vector<string> string_list(const Json &obj, const char *key) {
  if (!obj.contains(key) || obj[key].is_null())
    return {};
  if (!obj[key].is_array())
    throw invalid_argument(string(key) + " must be an array of strings");
  vector<string> out;
  out.reserve(obj[key].size());
  for (const auto &item : obj[key]) {
    if (!item.is_string())
      throw invalid_argument(string(key) + " must be an array of strings");
    out.push_back(item.get<string>());
  }
  return out;
}
void check_size(const string &model, size_t bytes, size_t limit) {
  if (bytes > limit)
    throw runtime_error("Request for " + model + " needs " + to_string(bytes) +
                        " bytes including tools. Input limit is " +
                        to_string(limit) +
                        ". Narrow the task or select a larger context.");
}
} // namespace engine_detail

Json skill_catalog(const fs::path &cwd) {
  map<string, Json> names;
  Json result = Json::array();
  for (auto &d :
       vector<fs::path>{cwd / ".agents/skills", cwd / ".makorin/skills",
                        config_path().parent_path() / "skills",
                        fs::path(env("HOME")) / ".agents/skills",
                        fs::path(env("HOME")) / ".codex/skills"}) {
    if (!fs::is_directory(d) || fs::is_symlink(d))
      continue;
    for (auto &e : fs::directory_iterator(
             d, fs::directory_options::skip_permission_denied)) {
      auto file = e.path() / "SKILL.md";
      if (e.is_symlink() || !e.is_directory() || fs::is_symlink(file) ||
          !fs::is_regular_file(file))
        continue;
      auto name = e.path().filename().string();
      auto [it, inserted] =
          names.try_emplace(name, Json{{"name", name},
                                       {"path", file.string()},
                                       {"shadowed", Json::array()}});
      if (!inserted)
        it->second["shadowed"].push_back(file.string());
    }
  }
  for (auto &[name, row] : names)
    result.push_back(row);
  return result;
}
Json skills(const fs::path &root, const string &name) {
  Json names = Json::array();
  auto catalog = skill_catalog(root);
  for (auto &row : catalog) {
    auto label = row.at("name").get<string>();
    names.push_back(label);
    auto paths = row.at("shadowed");
    paths.insert(paths.begin(), row.at("path"));
    for (size_t i = 0; i < paths.size(); ++i)
      if ((i == 0 && name == label) || name == label + "@" + to_string(i + 1)) {
        string path = paths[i];
        return {{"path", path}, {"content", clipped(read_file(path), 24000)}};
      }
  }
  if (!name.empty())
    throw runtime_error("Unknown skill");
  return names;
}
Json tool_specs(bool worker, bool include_lsp,
                const vector<string> &excluded_tools) {
  Json tools = Json::array();
  auto add = [&](string name, string description, string fields) {
    Json props = Json::object(), required = Json::array();
    istringstream parts(fields);
    for (string f; parts >> f;) {
      bool opt = f.back() == '?';
      if (opt)
        f.pop_back();
      auto i = f.find(':');
      string k = f.substr(0, i),
             t = i == string::npos ? "string" : f.substr(i + 1);
      props[k] = {{"type", t}};
      if (t == "array") {
        if (k == "tasks")
          props[k]["items"] = {{"anyOf", Json::array({{{"type", "string"}},
                                                      {{"type", "object"}}})}};
        else
          props[k]["items"] = {
              {"type",
               (k == "changes" || k == "todos") ? "object" : "string"}};
      }
      if (name == "plan_file" && k == "action")
        props[k]["enum"] = Json::array({"read", "write", "append"});
      if (name == "contrast" && k == "baseline") {
        props[k]["enum"] = Json::array({"first", "latest"});
        props[k]["default"] = "first";
      }
      if (name == "directive" && k == "force")
        props[k]["description"] =
            "Reload full index or directive text even if unchanged.";
      if (!opt)
        required.push_back(k);
    }
    if (name == "read" || name == "git" || name == "peers" ||
        name == "resources")
      props["poll_seconds"] = {
          {"type", "integer"},
          {"minimum", 1},
          {"maximum", 60},
          {"description", "Optional deadline for repeated reads"}};
    Json schema = {{"type", "object"},
                   {"properties", props},
                   {"required", required},
                   {"additionalProperties", false}};
    tools.push_back({{"type", "function"},
                     {"function",
                      {{"name", name},
                       {"description", description},
                       {"parameters", schema}}}});
  };
  add("quality_guide",
      "Search patterns by phrase, ID (C03) or area "
      "(V visual, W web, P workflows, D data, A access, C copy, T documents, "
      "R trust, H harness, E engineering, Q delivery).",
      "id");
  add("git",
      "Inspect the checkout. Use patch or staged-patch for actual changes, "
      "optionally limited to one relative file path. Other views: status, "
      "log, branches, diff and staged statistics. Git metadata is hidden from "
      "shell. For authorized GitHub verification use view verify, which checks "
      "live origin against HEAD and reports uncommitted work." +
          string(
              worker
                  ? " Read-only."
                  : " For earlier Makorin edits, inspect patch then use view "
                    "recover with paths and rationale before fresh checks. "
                    "For requested GitHub delivery use view publish with a "
                    "one-line message and rationale after verifying all "
                    "saved edits. "
                    "The terminal asks the user to approve the exact branch "
                    "and paths."),
      worker ? "view path?" : "view path? paths:array? message? rationale?");
  add("git_changes",
      "Incremental Git status since a prior cursor. Supply cursor from the "
      "previous response.",
      "cursor:object? limit:integer?");
  add("read", "Read a workspace text file by 1-based line.",
      "path line:integer? count:integer?");
  add("inspect",
      "Native workspace inspection. op: read (paths), symbols, references, "
      "callers, callees, dependencies, impact, compare (two paths), "
      "duplicates, ast or ast_calls (C/C++ path), ast_transform (symbol and "
      "replacement), transform (before and after). Transformations preview "
      "edits only. Page with offset and limit.",
      "op path? paths:array? symbol? before? after? replacement? "
      "offset:integer? limit:integer?");
  add("search",
      "Rank workspace files. Empty query maps folders. If truncated, repeat "
      "with scope set to a relative folder. Semantic sends "
      "snippets to configured embedding provider.",
      "query? scope? limit:integer? semantic:boolean? offset:integer?");
  add("shell",
      "Offline POSIX /bin/sh. No network, Bash arrays or PIPESTATUS. Each call "
      "gets fresh "
      "/tmp and /work without .git. For a formatter or generator, "
      "name outputs as an array of relative text file paths and supply "
      "rationale. "
      "Only those files can persist on success, at most 64 paths and 512 KiB "
      "total before and after. Use edit for larger files. Other writes "
      "vanish. Verify saved files separately with checks listing the affected "
      "paths and a rationale. List other dependencies such as fixtures or "
      "headers in inputs (up to 32 files). Use expected_exit only for a "
      "deliberate negative diagnostic. For long builds, tests or parallel work "
      "set background=true "
      "and continue other work. Completion arrives automatically. No outputs "
      "or expected_exit in background. Timeout 1-300s. Shell cwd is /work. "
      "Compile and run in ONE command. For verification run a direct test "
      "command without pipes or tail. Use git for repository operations.",
      "command timeout:integer? outputs:array? rationale? checks:array? "
      "inputs:array? expected_exit:integer? background:boolean?");
  if (!worker)
    add("contrast",
        "After a passing functional shell check, replay it against one file's "
        "pre-edit contents in a disposable overlay. Use the edited path and "
        "a specific expected assertion substring in failure. Optional baseline "
        "selects 'first' (default, pre-turn) or 'latest' (pre-last-edit). A "
        "weak or inconclusive result needs a stronger test or explicit "
        "resolution.",
        "path failure timeout:integer? baseline?");
  add("shell_job",
      "List background shells, inspect by id or cancel one with "
      "cancel=true. Continue independent work instead of polling.",
      "id? cancel:boolean?");
  add("edit",
      "Exact edits via changes [{path,before,after}] OR unified diff (+opt "
      "path), not both. Disjoint per file; empty before creates; "
      "expect_empty only for an existing empty file. To delete, use "
      "remove=true, "
      "full original before and empty after. Give rationale and uses IDs.",
      "changes:array? diff:string? path:string? rationale uses:array?");
  if (!worker) {
    add("ask_user",
        "Raise an optional preference without waiting. Give a safe reversible "
        "default and continue independent work. Never use for consent or "
        "secrets.",
        "question default");
    add("plan_file", "Read, write, or append the session plan file.",
        "action content?");
    add("plan_exit", "Ask user approval to leave Plan mode for Build mode.",
        "");
    add("todo_write",
        "Update task list [{content, status: pending|in_progress|completed|"
        "blocked|failed|superseded, id?, active_form?, depends_on?: [task IDs], "
        "basis?: [claim IDs], evidence?, reason?}]. Omitted unfinished tasks "
        "stay open. Give a reason to block, fail or supersede one.",
        "todos:array");
  }
  add("note",
      "Save a verified fact or an open issue in the workspace notebook.",
      "text");
  add("knowledge",
      "Inspect recent session evidence by query. To record a claim give text, "
      "classification (derived, assumed, contradicted or unknown) and sources "
      "(observed receipt or derived claim IDs). Set supersedes to the ID of "
      "a claim this one disproves. Tasks based on it reopen.",
      "query? text? classification? sources:array? supersedes?");
  add("history", "Find prior notes, prompts and actions by literal substring.",
      "query?");
  add("skills", "List available local skills, or read one by name.", "name?");
  add("directive",
      "List available Markdown directives or read one by name on demand. "
      "Omit name to list active directives and warnings.",
      "name? force:boolean?");
  add("mcp_list", "List servers or discover a server's tool schemas.",
      "server?");
  add("mcp_call",
      "Invoke a configured MCP tool. Put rationale beside server, tool and "
      "args on every call that is not a plain read. "
      "Use yunuschrome for browser or desktop (prefer read-only extraction "
      "text/snapshot/console/tabs before eval, e.g. "
      "{\"action\":\"tabs\"}, {\"action\":\"snapshot\",\"tab\":1}, "
      "{\"action\":\"text\",\"tab\":1}, {\"action\":\"console\",\"tab\":1}; "
      "use eval only when extraction cannot answer), "
      "yunskills for shared skills.",
      "server tool args:object rationale?");
  add("web_search",
      "Search public sources via the configured search MCP or DuckDuckGo Lite.",
      "query");
  add("resources", "Current CPU, memory, storage, and session accounting.", "");
  add("capabilities", "Inspect model routing and known media capabilities.",
      "model?");
  add("peers", "List same-workspace peers. Mail is delivered at turn start.",
      "");
  add("output", "Read a retained tool result by receipt ID and byte offset.",
      "id offset:integer? count:integer?");
  if (!worker) {
    add("read_spill", "Read line range or search a spilled output by spill_id.",
        "id start_line:integer? count:integer? query? ignore_case:boolean?");
    add("session_search", "Full-text BM25 search across workspace sessions.",
        "query limit:integer? session? role?");
  }
  if (include_lsp)
    add("lsp",
        "Read-only stdio LSP query (definition, references, implementation, "
        "hover, symbols) using 1-based line and UTF-8 column.",
        "op path line:integer? column:integer?");
  add("resolve",
      "Explain a recovered failure by receipt ID, citing the fallback or "
      "expected diagnostic. This never substitutes for a saved-file check.",
      "id explanation");
  add("send_peer",
      "Coordinate scope with a live peer by ID. Never send private data. "
      "Optional coordination {version:1,type,expires,replyTo?} uses Unix "
      "milliseconds. An ACK replies to a received message ID. Queued does not "
      "imply read.",
      "target text coordination:object?");
  if (!worker)
    add("goal_done",
        "Declare the active /goal complete with verification evidence. Only "
        "call in goal mode after verifying the work. Triggers any configured "
        "verify command and independent review. If only the user can unblock "
        "the goal, answer instead with a line starting BLOCKED: and the "
        "reason.",
        "evidence");
  if (!worker)
    add("parallel",
        "Start subagents for independent parts of the work. Use it early when "
        "a request has several separate questions, sources or areas. It needs "
        "no extra permission within the request's scope. "
        "Jobs run in bounded waves. Use disjoint ownership. Each job is text "
        "or "
        "{id,task,scope:[paths],depends_on:[ids],specialist,deliverable,check,"
        "required:true}. Specialists: investigator, planner, implementer "
        "(scope required), skeptic, verifier, quality, context, recovery, "
        "resource. Use check only for a literal shell command. Put reporting "
        "criteria in deliverable. Dependency reports are advisory.",
        "tasks:array");
  if (!excluded_tools.empty()) {
    tools.erase(remove_if(tools.begin(), tools.end(),
                          [&](const Json &t) {
                            return any_tool_excluded(
                                excluded_tools,
                                t.at("function").at("name").get<string>());
                          }),
                tools.end());
  }
  sort(tools.begin(), tools.end(), [](const Json &a, const Json &b) {
    return a.at("function").at("name") < b.at("function").at("name");
  });
  return tools;
}
} // namespace mk
