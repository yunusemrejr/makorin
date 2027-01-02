#include "profiles.hpp"
#include "raii.hpp"
#include "protected.hpp"
#include "state.hpp"
#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <functional>
#include <set>
#include <sys/stat.h>
#include <unistd.h>

namespace mk {
namespace {

constexpr size_t kMaxProfileBytes = 64 * 1024;
constexpr size_t kMaxNameLen = 64;
constexpr int kMaxGitWalkDepth = 16;
constexpr size_t kMaxTodoItems = 100;
constexpr size_t kMaxTodoTextBytes = 512;
constexpr std::string_view kGuidanceTruncNotice =
    "\n[... project guidance truncated]";

std::string_view trim_view(std::string_view sv) noexcept {
  while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t' ||
                         sv.front() == '\r' || sv.front() == '\n')) {
    sv.remove_prefix(1);
  }
  while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t' ||
                         sv.back() == '\r' || sv.back() == '\n')) {
    sv.remove_suffix(1);
  }
  return sv;
}

std::string unquote_view(std::string_view sv) {
  sv = trim_view(sv);
  if (sv.size() >= 2 && ((sv.front() == '\'' && sv.back() == '\'') ||
                         (sv.front() == '"' && sv.back() == '"'))) {
    sv.remove_prefix(1);
    sv.remove_suffix(1);
  }
  return std::string(sv);
}

bool is_valid_name(std::string_view name) noexcept {
  if (name.empty() || name.size() > kMaxNameLen)
    return false;
  for (unsigned char c : name) {
    if (!std::isalnum(c) && c != '_' && c != '-')
      return false;
  }
  return true;
}

std::string_view strip_leading_slash(std::string_view name) noexcept {
  if (!name.empty() && name.front() == '/')
    name.remove_prefix(1);
  return name;
}

bool has_extension_ci(const fs::path &p, std::string_view ext1,
                      std::string_view ext2 = {}) {
  std::string ext = lower_ascii(p.extension().string());
  return ext == ext1 || (!ext2.empty() && ext == ext2);
}

bool has_user_config_base() {
  return !env("XDG_CONFIG_HOME").empty() || !env("HOME").empty();
}

fs::path expand_tilde(std::string_view raw) {
  if (raw == "~") {
    std::string home = env("HOME");
    return home.empty() ? fs::path{} : fs::path(home);
  }
  if (raw.size() >= 2 && raw[0] == '~' && raw[1] == '/') {
    std::string home = env("HOME");
    if (home.empty())
      return {};
    return fs::path(home) / fs::path(raw.substr(2));
  }
  return fs::path(raw);
}

std::vector<fs::path> expand_path_list(const Json &config, const char *key) {
  std::vector<fs::path> out;
  if (!config.is_object() || !config.contains(key) || config[key].is_null())
    return out;
  auto push_entry = [&](const Json &item) {
    if (!item.is_string())
      return;
    std::string_view s = trim_view(item.get_ref<const std::string &>());
    if (s.empty())
      return;
    fs::path p = expand_tilde(s);
    if (!p.empty())
      out.push_back(std::move(p));
  };
  const auto &v = config[key];
  if (v.is_string()) {
    push_entry(v);
  } else if (v.is_array()) {
    for (const auto &item : v)
      push_entry(item);
  }
  return out;
}

bool is_regular_nosymlink(const fs::path &p) noexcept {
  struct stat st{};
  return ::lstat(p.c_str(), &st) == 0 && S_ISREG(st.st_mode);
}

std::optional<std::string> read_regular_capped(const fs::path &p,
                                               size_t max_bytes,
                                               bool *truncated = nullptr) {
  if (truncated)
    *truncated = false;
  if (!is_regular_nosymlink(p))
    return std::nullopt;
  UniqueFd fd(::open(p.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC));
  if (!fd)
    return std::nullopt;
  struct stat st{};
  if (::fstat(fd.get(), &st) != 0 || !S_ISREG(st.st_mode))
    return std::nullopt;

  std::string out;
  if (st.st_size > 0)
    out.reserve(std::min(static_cast<size_t>(st.st_size), max_bytes));

  char buf[8192];
  while (out.size() < max_bytes) {
    size_t want = std::min(sizeof(buf), max_bytes - out.size());
    ssize_t n = ::read(fd.get(), buf, want);
    if (n > 0) {
      out.append(buf, static_cast<size_t>(n));
    } else if (n == 0) {
      return out;
    } else if (errno == EINTR) {
      continue;
    } else {
      return std::nullopt;
    }
  }
  // Probe one extra byte so callers know whether the file exceeded max_bytes.
  if (truncated) {
    char probe = 0;
    while (true) {
      ssize_t n = ::read(fd.get(), &probe, 1);
      if (n > 0) {
        *truncated = true;
        break;
      }
      if (n == 0)
        break;
      if (errno != EINTR)
        break;
    }
  }
  return out;
}

std::vector<fs::path> list_sorted_regular_files(const fs::path &dir,
                                                std::string_view ext1,
                                                std::string_view ext2 = {}) {
  std::vector<fs::path> files;
  std::error_code ec;
  if (dir.empty() || !fs::is_directory(dir, ec) || ec)
    return files;
  for (const auto &entry : fs::directory_iterator(
           dir, fs::directory_options::skip_permission_denied, ec)) {
    if (ec)
      break;
    const fs::path &p = entry.path();
    if (!has_extension_ci(p, ext1, ext2))
      continue;
    if (!is_regular_nosymlink(p))
      continue;
    files.push_back(p);
  }
  std::sort(files.begin(), files.end(), [](const fs::path &a, const fs::path &b) {
    return a.filename().string() < b.filename().string();
  });
  return files;
}

void parse_inline_list(std::string_view val, std::vector<std::string> &out) {
  if (val.size() < 2 || val.front() != '[' || val.back() != ']')
    return;
  val.remove_prefix(1);
  val.remove_suffix(1);
  size_t i = 0;
  while (i < val.size()) {
    while (i < val.size() && (val[i] == ' ' || val[i] == '\t' || val[i] == ','))
      ++i;
    if (i >= val.size())
      break;
    char quote = 0;
    std::string item;
    if (val[i] == '\'' || val[i] == '"') {
      quote = val[i++];
      while (i < val.size() && val[i] != quote)
        item.push_back(val[i++]);
      if (i < val.size())
        ++i;
      while (i < val.size() && val[i] != ',')
        ++i;
    } else {
      size_t start = i;
      while (i < val.size() && val[i] != ',')
        ++i;
      item = std::string(trim_view(val.substr(start, i - start)));
    }
    if (!item.empty())
      out.push_back(std::move(item));
  }
}

bool match_delimiter_line(std::string_view text, size_t start,
                          size_t &after_line) noexcept {
  if (start + 3 > text.size() || text.substr(start, 3) != "---")
    return false;
  size_t pos = start + 3;
  while (pos < text.size() && (text[pos] == ' ' || text[pos] == '\t'))
    ++pos;
  if (pos == text.size()) {
    after_line = pos;
    return true;
  }
  if (text[pos] == '\n') {
    after_line = pos + 1;
    return true;
  }
  if (text[pos] == '\r' && pos + 1 < text.size() && text[pos + 1] == '\n') {
    after_line = pos + 2;
    return true;
  }
  return false;
}

size_t utf8_safe_clip_len(std::string_view s, size_t limit) noexcept {
  if (s.size() <= limit)
    return s.size();
  size_t cut = limit;
  // Walk back past UTF-8 continuation bytes so clipping never splits a codepoint.
  while (cut > 0 && (static_cast<unsigned char>(s[cut]) & 0xC0) == 0x80)
    --cut;
  return cut;
}

bool is_contained_in(const fs::path &candidate, const fs::path &base) {
  fs::path rel = candidate.lexically_relative(base);
  if (rel.empty())
    return false;
  std::string s = rel.generic_string();
  if (s == "..")
    return false;
  return s.rfind("../", 0) != 0 && !rel.is_absolute();
}

std::optional<fs::path> find_git_root(const fs::path &can_root) {
  fs::path cur = can_root;
  for (int depth = 0; depth < kMaxGitWalkDepth; ++depth) {
    struct stat st{};
    fs::path dot_git = cur / ".git";
    if (::lstat(dot_git.c_str(), &st) == 0 &&
        (S_ISDIR(st.st_mode) || S_ISREG(st.st_mode))) {
      return cur;
    }
    fs::path parent = cur.parent_path();
    if (parent == cur)
      break;
    cur = std::move(parent);
  }
  return std::nullopt;
}

struct DirCandidate {
  fs::path dir;
  std::string origin;
};

std::vector<DirCandidate> candidate_dirs(const Json &config,
                                         const fs::path &root,
                                         const char *config_key,
                                         const char *subdir_name) {
  std::vector<DirCandidate> out;
  for (auto &p : expand_path_list(config, config_key))
    out.push_back({std::move(p), "user"});
  if (has_user_config_base()) {
    fs::path cfg_parent = config_path().parent_path();
    if (!cfg_parent.empty())
      out.push_back({cfg_parent / subdir_name, "user"});
  }
  if (!root.empty())
    out.push_back({root / ".makorin" / subdir_name, "workspace"});
  return out;
}

const Json *extract_todo_array(const Json &input) noexcept {
  if (input.is_array())
    return &input;
  if (input.is_object()) {
    auto it = input.find("todos");
    if (it != input.end() && it->is_array())
      return &(*it);
  }
  return nullptr;
}

bool is_sensitive_context_path(const fs::path &p) {
  std::string previous;
  for (const auto &part : p) {
    std::string current = lower_ascii(part.string());
    if (current != ".config" &&
        (protected_component(current) ||
         (previous == ".local" && current == "state"))) {
      return true;
    }
    previous = std::move(current);
  }
  return false;
}

bool valid_todo_status(std::string_view s) noexcept {
  return s == "pending" || s == "in_progress" || s == "completed" ||
         s == "blocked" || s == "failed" || s == "superseded";
}

bool open_todo_status(std::string_view s) noexcept {
  return s != "completed" && s != "superseded";
}

bool valid_todo_id(std::string_view id) noexcept {
  return !id.empty() && id.size() <= 32 &&
         std::all_of(id.begin(), id.end(), [](unsigned char c) {
           return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                  (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.';
         });
}

// Copy a short optional string or ID list. Returns an error, or "".
std::string copy_todo_detail(const Json &item, Json &norm) {
  for (const char *key : {"reason", "evidence", "request_id"}) {
    auto it = item.find(key);
    if (it == item.end() || it->is_null())
      continue;
    if (!it->is_string() || !valid_utf8(it->get_ref<const std::string &>()) ||
        it->get_ref<const std::string &>().size() > kMaxTodoTextBytes)
      return std::string(".") + key + " must be UTF-8 text of at most " +
             std::to_string(kMaxTodoTextBytes) + " bytes";
    if (!trim_view(it->get_ref<const std::string &>()).empty())
      norm[key] = *it;
  }
  if (auto it = item.find("id"); it != item.end() && !it->is_null()) {
    if (!it->is_string() || !valid_todo_id(it->get_ref<const std::string &>()))
      return ".id must be 1 to 32 letters, digits, '.', '_' or '-'";
    norm["id"] = *it;
  }
  for (const char *key : {"depends_on", "basis"}) {
    auto it = item.find(key);
    if (it == item.end() || it->is_null())
      continue;
    if (!it->is_array() || it->size() > 16 ||
        !std::all_of(it->begin(), it->end(), [](const Json &ref) {
          return ref.is_string() &&
                 valid_todo_id(ref.get_ref<const std::string &>());
        }))
      return std::string(".") + key + " must be an array of at most 16 IDs";
    if (!it->empty())
      norm[key] = *it;
  }
  return {};
}

} // namespace

bool tool_excluded(std::string_view pattern,
                   std::string_view tool_name) noexcept {
  if (pattern.empty())
    return false;
  if (pattern.find('*') != std::string_view::npos) {
    // Two-pointer wildcard match (no regex or exponential backtracking).
    size_t pi = 0, ti = 0;
    size_t star_p = std::string_view::npos, star_t = 0;
    while (ti < tool_name.size()) {
      if (pi < pattern.size() && pattern[pi] == tool_name[ti]) {
        ++pi;
        ++ti;
      } else if (pi < pattern.size() && pattern[pi] == '*') {
        star_p = pi++;
        star_t = ti;
      } else if (star_p != std::string_view::npos) {
        pi = star_p + 1;
        ti = ++star_t;
      } else {
        return false;
      }
    }
    while (pi < pattern.size() && pattern[pi] == '*')
      ++pi;
    return pi == pattern.size();
  }
  if (tool_name == pattern)
    return true;
  return tool_name.size() >= pattern.size() + 2 &&
         tool_name.substr(0, pattern.size()) == pattern &&
         tool_name.substr(pattern.size(), 2) == "__";
}

bool any_tool_excluded(const std::vector<std::string> &patterns,
                       std::string_view tool_name) noexcept {
  for (const auto &p : patterns) {
    if (tool_excluded(p, tool_name))
      return true;
  }
  return false;
}

Frontmatter parse_frontmatter(std::string_view text) {
  Frontmatter fm;
  size_t pos = 0;
  if (!match_delimiter_line(text, 0, pos)) {
    fm.body = std::string(text);
    return fm;
  }

  size_t fm_start = pos;
  size_t close_start = std::string_view::npos;
  size_t body_start = text.size();
  while (pos < text.size()) {
    size_t after = 0;
    if (match_delimiter_line(text, pos, after)) {
      close_start = pos;
      body_start = after;
      break;
    }
    size_t nl = text.find('\n', pos);
    if (nl == std::string_view::npos)
      break;
    pos = nl + 1;
  }

  if (close_start == std::string_view::npos) {
    fm.body = std::string(text);
    return fm;
  }

  std::string_view header = text.substr(fm_start, close_start - fm_start);
  bool in_exclude_list = false;
  size_t cursor = 0;
  while (cursor < header.size()) {
    size_t nl = header.find('\n', cursor);
    std::string_view line =
        nl == std::string_view::npos
            ? header.substr(cursor)
            : header.substr(cursor, nl - cursor);
    cursor = nl == std::string_view::npos ? header.size() : nl + 1;
    if (!line.empty() && line.back() == '\r')
      line.remove_suffix(1);

    std::string_view trimmed = trim_view(line);
    if (trimmed.empty() || trimmed.front() == '#')
      continue;

    if (in_exclude_list &&
        (trimmed.size() >= 2 && trimmed[0] == '-' &&
         (trimmed[1] == ' ' || trimmed[1] == '\t'))) {
      std::string item = unquote_view(trimmed.substr(2));
      if (!item.empty())
        fm.exclude_tools.push_back(std::move(item));
      continue;
    }

    in_exclude_list = false;
    size_t colon = line.find(':');
    if (colon == std::string_view::npos)
      continue;
    std::string_view key = trim_view(line.substr(0, colon));
    std::string_view val = trim_view(line.substr(colon + 1));

    if (key == "name") {
      fm.name = unquote_view(val);
    } else if (key == "description") {
      fm.description = unquote_view(val);
    } else if (key == "exclude_tools") {
      if (val.empty()) {
        in_exclude_list = true;
      } else if (val.front() == '[' && val.back() == ']') {
        parse_inline_list(val, fm.exclude_tools);
      } else {
        std::string item = unquote_view(val);
        if (!item.empty())
          fm.exclude_tools.push_back(std::move(item));
      }
    }
  }

  fm.body = std::string(text.substr(body_start));
  return fm;
}

std::map<std::string, AgentProfile> discover_agents(const Json &config,
                                                    const fs::path &root) {
  std::map<std::string, AgentProfile> out;
  for (const auto &cand :
       candidate_dirs(config, root, "agent_paths", "agents")) {
    for (const auto &p : list_sorted_regular_files(cand.dir, ".md")) {
      bool truncated = false;
      auto content = read_regular_capped(p, kMaxProfileBytes, &truncated);
      if (!content || truncated || !valid_utf8(*content))
        continue;
      Frontmatter fm = parse_frontmatter(*content);
      std::string name = fm.name.empty() ? p.stem().string() : fm.name;
      if (name == "default" || !is_valid_name(name))
        continue;
      if (out.contains(name))
        continue;
      out.emplace(name, AgentProfile{name, std::move(fm.description),
                                     std::move(fm.exclude_tools),
                                     std::move(fm.body), cand.origin, p});
    }
  }
  return out;
}

std::map<std::string, CustomCommand>
discover_custom_commands(const Json &config, const fs::path &root,
                         const std::vector<std::string> &reserved_commands) {
  std::set<std::string> reserved;
  for (const auto &cmd : reserved_commands) {
    std::string_view stripped = strip_leading_slash(trim_view(cmd));
    if (!stripped.empty())
      reserved.emplace(stripped);
  }

  std::map<std::string, CustomCommand> out;
  for (const auto &cand :
       candidate_dirs(config, root, "command_paths", "commands")) {
    for (const auto &p : list_sorted_regular_files(cand.dir, ".md")) {
      bool truncated = false;
      auto content = read_regular_capped(p, kMaxProfileBytes, &truncated);
      if (!content || truncated || !valid_utf8(*content))
        continue;
      Frontmatter fm = parse_frontmatter(*content);
      std::string raw_name = fm.name.empty() ? p.stem().string() : fm.name;
      std::string name(strip_leading_slash(raw_name));
      if (!is_valid_name(name))
        continue;
      if (reserved.contains(name) || out.contains(name))
        continue;
      out.emplace(name, CustomCommand{name, std::move(fm.description),
                                      std::move(fm.body), cand.origin, p});
    }
  }
  return out;
}

std::string expand_command_template(std::string_view body,
                                    std::string_view arguments,
                                    const fs::path &root) {
  std::error_code ec;
  fs::path can = fs::weakly_canonical(root, ec);
  std::string ws_path = ec ? root.string() : can.string();

  std::string out;
  out.reserve(body.size());
  for (size_t i = 0; i < body.size();) {
    std::string_view rem = body.substr(i);
    if (rem.starts_with("$ARGUMENTS")) {
      out.append(arguments);
      i += 10;
    } else if (rem.starts_with("${path}")) {
      out.append(ws_path);
      i += 7;
    } else {
      out.push_back(body[i]);
      ++i;
    }
  }
  return out;
}

std::string discover_project_guidance(const Json &config, const fs::path &root,
                                      size_t max_bytes) {
  if (max_bytes == 0)
    return {};

  std::error_code ec;
  fs::path can_root = fs::weakly_canonical(root, ec);
  if (ec || can_root.empty())
    can_root = root.lexically_normal();

  std::string out;
  bool clipped_any = false;
  std::set<fs::path> seen;

  auto append_file = [&](const fs::path &file, const fs::path &rel_check,
                         const std::string &label) {
    if (clipped_any)
      return;
    if (protected_path(rel_check))
      return;
    std::error_code cec;
    fs::path can_file = fs::canonical(file, cec);
    if (cec || !seen.insert(can_file).second)
      return;

    size_t remaining = out.size() < max_bytes ? max_bytes - out.size() : 0;
    if (remaining == 0) {
      clipped_any = true;
      return;
    }
    bool file_truncated = false;
    auto content = read_regular_capped(file, remaining + 1, &file_truncated);
    if (!content || content->empty())
      return;
    if (file_truncated) {
      clipped_any = true;
      // Avoid failing valid_utf8() on a codepoint split at the read cap.
      content->resize(utf8_safe_clip_len(*content, remaining));
    }
    if (content->empty() || !valid_utf8(*content))
      return;

    std::string block;
    block.reserve(label.size() + content->size() + 16);
    block += "In file `";
    block += label;
    block += "`:\n";
    block += *content;
    if (block.back() != '\n')
      block.push_back('\n');

    if (out.size() + block.size() > max_bytes) {
      clipped_any = true;
      size_t room = max_bytes > out.size() ? max_bytes - out.size() : 0;
      size_t keep = utf8_safe_clip_len(block, room);
      out.append(block, 0, keep);
    } else {
      out += block;
    }
  };

  auto git_root = find_git_root(can_root);
  fs::path stop_at = git_root.value_or(can_root);
  fs::path cur = can_root;
  for (int depth = 0; depth < kMaxGitWalkDepth; ++depth) {
    if (!is_contained_in(cur, stop_at))
      break;
    fs::path candidate = cur / "AGENTS.md";
    if (is_regular_nosymlink(candidate)) {
      fs::path rel = candidate.lexically_relative(stop_at);
      append_file(candidate, rel, rel.generic_string());
    }
    if (cur == stop_at)
      break;
    fs::path parent = cur.parent_path();
    if (parent == cur)
      break;
    cur = std::move(parent);
  }

  for (const auto &entry : expand_path_list(config, "context_paths")) {
    if (is_sensitive_context_path(entry))
      continue;
    std::error_code dec;
    fs::path can_entry = fs::weakly_canonical(entry, dec);
    if (!dec && is_sensitive_context_path(can_entry))
      continue;
    dec.clear();
    if (fs::is_directory(entry, dec) && !dec) {
      for (const auto &f : list_sorted_regular_files(entry, ".md", ".txt")) {
        if (is_sensitive_context_path(f))
          continue;
        fs::path rel = f.lexically_relative(entry);
        append_file(f, rel, f.string());
      }
    } else if (has_extension_ci(entry, ".md", ".txt") &&
               is_regular_nosymlink(entry)) {
      append_file(entry, entry.filename(), entry.string());
    }
  }

  if (clipped_any) {
    if (max_bytes <= kGuidanceTruncNotice.size())
      return std::string(kGuidanceTruncNotice.substr(0, max_bytes));
    size_t target = max_bytes - kGuidanceTruncNotice.size();
    size_t keep = utf8_safe_clip_len(out, target);
    out.resize(keep);
    out += kGuidanceTruncNotice;
  }
  return out;
}

Json validate_todos(const Json &input) {
  const Json *arr = extract_todo_array(input);
  if (!arr) {
    return {{"ok", false},
            {"error", "todos must be an array or an object with a 'todos' array"}};
  }
  if (arr->size() > kMaxTodoItems) {
    return {{"ok", false},
            {"error", "too many todos (maximum is " +
                          std::to_string(kMaxTodoItems) + ")"}};
  }

  Json normalized = Json::array();
  size_t pending = 0, in_progress = 0, completed = 0;
  std::map<std::string, size_t> closed;

  for (size_t i = 0; i < arr->size(); ++i) {
    const auto &item = (*arr)[i];
    std::string where = "todos[" + std::to_string(i) + "]";
    if (!item.is_object())
      return {{"ok", false}, {"error", where + " must be an object"}};

    auto cit = item.find("content");
    if (cit == item.end() || !cit->is_string())
      return {{"ok", false}, {"error", where + ".content must be a string"}};
    const std::string &content = cit->get_ref<const std::string &>();
    if (!valid_utf8(content))
      return {{"ok", false},
              {"error", where + ".content must be valid UTF-8"}};
    if (trim_view(content).empty())
      return {{"ok", false}, {"error", where + ".content must be non-empty"}};
    if (content.size() > kMaxTodoTextBytes) {
      return {{"ok", false},
              {"error", where + ".content exceeds " +
                            std::to_string(kMaxTodoTextBytes) + " bytes"}};
    }

    auto sit = item.find("status");
    if (sit == item.end() || !sit->is_string())
      return {{"ok", false}, {"error", where + ".status must be a string"}};
    const std::string &status = sit->get_ref<const std::string &>();
    if (!valid_todo_status(status)) {
      return {{"ok", false},
              {"error", where + ".status must be pending, in_progress, "
                                "completed, blocked, failed, or superseded"}};
    }
    if (status == "pending")
      ++pending;
    else if (status == "in_progress")
      ++in_progress;
    else if (status == "completed")
      ++completed;
    else
      ++closed[status];

    Json norm = {{"content", content}, {"status", status}};
    if (auto error = copy_todo_detail(item, norm); !error.empty())
      return {{"ok", false}, {"error", where + error}};
    if ((status == "blocked" || status == "failed" || status == "superseded") &&
        !norm.contains("reason"))
      return {{"ok", false},
              {"error", where + ".reason must explain a " + status + " task"}};
    const Json *af = nullptr;
    if (auto it = item.find("active_form"); it != item.end() && !it->is_null())
      af = &(*it);
    else if (auto it2 = item.find("activeForm");
             it2 != item.end() && !it2->is_null())
      af = &(*it2);
    if (af) {
      if (!af->is_string()) {
        return {{"ok", false},
                {"error", where + ".active_form must be a string"}};
      }
      const std::string &active_form = af->get_ref<const std::string &>();
      if (!valid_utf8(active_form)) {
        return {{"ok", false},
                {"error", where + ".active_form must be valid UTF-8"}};
      }
      if (active_form.size() > kMaxTodoTextBytes) {
        return {{"ok", false},
                {"error", where + ".active_form exceeds " +
                              std::to_string(kMaxTodoTextBytes) + " bytes"}};
      }
      if (!active_form.empty())
        norm["active_form"] = active_form;
    }

    normalized.push_back(std::move(norm));
  }

  Json counts = {{"total", normalized.size()},
                 {"pending", pending},
                 {"in_progress", in_progress},
                 {"completed", completed}};
  for (const auto &[status, count] : closed)
    counts[status] = count;
  return {{"ok", true},
          {"todos", std::move(normalized)},
          {"counts", std::move(counts)}};
}

Json reconcile_todos(const Json &previous, const Json &input) {
  auto checked = validate_todos(input);
  if (!checked.value("ok", false))
    return checked;
  auto fail = [](std::string error) {
    return Json{{"ok", false}, {"error", std::move(error)}};
  };
  Json next = std::move(checked.at("todos"));
  const Json empty = Json::array();
  const Json *old = extract_todo_array(previous);
  if (!old)
    old = &empty;

  // Keep an existing task's ID when the agent repeats only its wording.
  std::set<std::string> taken;
  unsigned long serial = 0;
  for (const auto *list : {old, static_cast<const Json *>(&next)})
    for (const auto &task : *list) {
      if (!task.is_object())
        continue;
      auto id = task.value("id", "");
      if (id.size() > 1 && id.size() < 10 && id[0] == 't' &&
          id.find_first_not_of("0123456789", 1) == std::string::npos)
        serial = std::max(serial, std::stoul(id.substr(1)));
    }
  for (const auto &task : next)
    if (task.contains("id") && !taken.insert(task.value("id", "")).second)
      return fail("Duplicate task ID: " + task.value("id", ""));
  for (auto &task : next) {
    if (task.contains("id"))
      continue;
    std::string id;
    for (const auto &prior : *old) {
      if (!prior.is_object() ||
          prior.value("content", "") != task.value("content", ""))
        continue;
      const std::string pid = prior.value("id", "");
      if (pid.empty() || taken.contains(pid))
        continue;
      if (open_todo_status(prior.value("status", "pending"))) {
        id = pid;
        break;
      }
      if (id.empty())
        id = pid;
    }
    if (id.empty())
      id = "t" + std::to_string(++serial);
    taken.insert(id);
    task["id"] = id;
  }
  // A status change need not repeat its links. An explicit empty list clears
  // them.
  const Json &rows = *extract_todo_array(input);
  for (size_t i = 0; i < next.size(); ++i)
    for (const auto &prior : *old)
      if (prior.is_object() &&
          prior.value("id", "") == next[i].value("id", ""))
        for (const char *key : {"depends_on", "basis", "request_id"})
          if (!rows[i].contains(key) && prior.contains(key))
            next[i][key] = prior.at(key);
  // An omitted task is still owed. Only an explicit status retires it.
  Json carried = Json::array();
  for (const auto &prior : *old) {
    if (!prior.is_object() ||
        !open_todo_status(prior.value("status", "pending")))
      continue;
    Json kept = prior;
    if (!kept.contains("id"))
      kept["id"] = "t" + std::to_string(++serial);
    // A list saved before tasks had IDs can still match by wording.
    if (taken.contains(kept.value("id", "")) ||
        std::any_of(next.begin(), next.end(), [&](const Json &task) {
          return !prior.contains("id") &&
                 task.value("content", "") == prior.value("content", "");
        }))
      continue;
    if (kept.value("status", "") == "in_progress")
      kept["status"] = "pending";
    taken.insert(kept.value("id", ""));
    carried.push_back(kept.at("id"));
    next.push_back(std::move(kept));
  }
  // Keep finished tasks that a listed task still depends on.
  std::map<std::string, size_t> known;
  for (size_t i = 0; i < next.size(); ++i)
    known[next[i].at("id").get<std::string>()] = i;
  auto task_status = [](const Json &t) -> std::string_view {
    auto it = t.find("status");
    return (it != t.end() && it->is_string())
               ? std::string_view(it->get_ref<const std::string &>())
               : std::string_view("pending");
  };
  for (size_t i = 0; i < next.size() && next.size() <= kMaxTodoItems; ++i) {
    auto deps_it = next[i].find("depends_on");
    if (deps_it == next[i].end() || !deps_it->is_array())
      continue;
    const Json deps = *deps_it;
    for (const auto &ref : deps) {
      if (!ref.is_string())
        continue;
      const std::string dep_id = ref.get<std::string>();
      for (const auto &prior : *old)
        if (prior.is_object() && !known.contains(dep_id) &&
            prior.value("id", "") == dep_id) {
          known[dep_id] = next.size();
          next.push_back(prior);
        }
    }
  }
  if (next.size() > kMaxTodoItems)
    return fail("Unfinished tasks omitted from this update would exceed " +
                std::to_string(kMaxTodoItems) +
                " tasks. Supersede or complete earlier ones first.");

  std::map<std::string, int> visit;
  std::function<std::string(const Json &)> walk =
      [&](const Json &task) -> std::string {
    const auto id = task.at("id").get<std::string>();
    if (visit[id] == 2)
      return {};
    if (visit[id] == 1)
      return "Task dependencies form a cycle at " + id;
    visit[id] = 1;
    auto deps_it = task.find("depends_on");
    if (deps_it != task.end() && deps_it->is_array()) {
      for (const auto &ref : *deps_it) {
        if (!ref.is_string())
          continue;
        const std::string dep_id = ref.get<std::string>();
        auto found = known.find(dep_id);
        if (found == known.end())
          return "Unknown dependency of " + id + ": " + dep_id;
        const Json &needed = next[found->second];
        if (task_status(task) == "completed" &&
            open_todo_status(task_status(needed)))
          return "Task " + id + " cannot complete before its dependency " +
                 dep_id;
        if (auto error = walk(needed); !error.empty())
          return error;
      }
    }
    visit[id] = 2;
    return {};
  };
  for (const auto &task : next)
    if (auto error = walk(task); !error.empty())
      return fail(error);

  auto result = validate_todos(next);
  if (result.value("ok", false) && !carried.empty()) {
    result["carried"] = std::move(carried);
    result["note"] = "Unfinished tasks missing from this update were kept. "
                     "Complete them, or mark them superseded with a reason.";
  }
  return result;
}

Json reopen_todos(Json todos, const std::set<std::string> &disproved,
                  Json &reopened) {
  reopened = Json::array();
  if (!todos.is_array())
    return todos;
  for (auto &task : todos) {
    if (!task.is_object() || task.value("status", "") == "superseded")
      continue;
    auto basis_it = task.find("basis");
    if (basis_it == task.end() || !basis_it->is_array())
      continue;
    for (const auto &ref : *basis_it)
      if (ref.is_string() && disproved.contains(ref.get<std::string>())) {
        task["status"] = "pending";
        task["reason"] = "Basis " + ref.get<std::string>() +
                         " no longer holds. Recheck this task.";
        task.erase("evidence");
        reopened.push_back(task.value("id", task.value("content", "")));
        break;
      }
  }
  return todos;
}

static bool settled_blocked_todo(const Json &task) {
  if (!task.is_object() || task.value("status", "") != "blocked")
    return false;
  auto it = task.find("reason");
  return it != task.end() && it->is_string() &&
         !trim(it->get<std::string>()).empty();
}

std::string open_todos(const Json &todos) {
  const Json *arr = extract_todo_array(todos);
  std::string out;
  if (arr)
    for (const auto &task : *arr)
      if (task.is_object() &&
          open_todo_status(task.value("status", "pending")) &&
          !settled_blocked_todo(task)) {
        if (!out.empty())
          out += "; ";
        out += task.value("id", "") + " " + task.value("status", "pending") +
               ": " + clipped(task.value("content", ""), 120);
        if (task.contains("reason"))
          out += " (" + clipped(task.value("reason", ""), 120) + ")";
      }
  return clipped(out, 1000);
}

std::string todo_badge(const Json &todos) {
  const Json *arr = extract_todo_array(todos);
  if (!arr || arr->empty())
    return {};
  size_t total = 0, completed = 0, stuck = 0;
  for (const auto &item : *arr) {
    if (!item.is_object())
      continue;
    const auto status = item.value("status", "");
    if (status == "superseded")
      continue;
    ++total;
    if (status == "completed")
      ++completed;
    else if (status == "blocked" || status == "failed")
      ++stuck;
  }
  if (total == 0)
    return {};
  return std::to_string(completed) + "/" + std::to_string(total) + " tasks" +
         (stuck ? " · " + std::to_string(stuck) + " stuck" : "");
}

std::string format_todos(const Json &todos) {
  const Json *arr = extract_todo_array(todos);
  if (!arr || arr->empty())
    return "No tasks.";
  std::string out = todo_badge(*arr);
  for (const auto &item : *arr) {
    if (!item.is_object())
      continue;
    std::string status = item.value("status", "pending");
    std::string content = item.value("content", "");
    std::string active = item.value("active_form", item.value("activeForm", ""));
    const char *mark = status == "completed" ? "[x] "
                       : status == "in_progress" ? "[~] "
                       : status == "blocked"     ? "[!] "
                       : status == "failed"      ? "[×] "
                       : status == "superseded"  ? "[-] "
                                                 : "[ ] ";
    if (!out.empty())
      out.push_back('\n');
    out += mark;
    if (auto id = item.value("id", ""); !id.empty())
      out += id + " ";
    out += content;
    if (status == "in_progress" && !active.empty()) {
      out += " (";
      out += active;
      out.push_back(')');
    }
    if (item.contains("depends_on") && status != "completed" &&
        item["depends_on"].is_array()) {
      out += " · after";
      for (const auto &ref : item["depends_on"])
        out += " " + (ref.is_string() ? ref.get<std::string>() : ref.dump());
    }
    for (const char *key : {"reason", "evidence"})
      if (auto detail = item.value(key, ""); !detail.empty())
        out += " · " + detail;
  }
  return out.empty() ? "No tasks." : out;
}

} // namespace mk
