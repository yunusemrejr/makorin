#include "session_ops.hpp"
#include "guards.hpp"
#include "raii.hpp"
#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <fcntl.h>
#include <map>
#include <mutex>
#include <stdexcept>
#include <sys/stat.h>
#include <system_error>
#include <unistd.h>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace mk {
namespace {

constexpr bool is_ascii_ws(unsigned char c) noexcept {
  return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' ||
         c == '\f';
}

constexpr bool is_unicode_ws(char32_t cp) noexcept {
  return cp == 0x00A0 || cp == 0x1680 || (cp >= 0x2000 && cp <= 0x200A) ||
         cp == 0x2028 || cp == 0x2029 || cp == 0x202F || cp == 0x205F ||
         cp == 0x3000;
}

constexpr bool is_forbidden_cp(char32_t cp) noexcept {
  return (cp >= 0x0080 && cp <= 0x009F) || cp == 0x200E || cp == 0x200F ||
         (cp >= 0x202A && cp <= 0x202E) || (cp >= 0x2066 && cp <= 0x2069);
}

// Decodes one strict UTF-8 scalar value at raw[pos..]. Returns false on
// invalid/overlong/surrogate/truncated input without advancing pos.
bool decode_utf8(std::string_view raw, std::size_t pos, char32_t &cp,
                 std::size_t &len) noexcept {
  const auto c0 = static_cast<unsigned char>(raw[pos]);
  if (c0 < 0x80) {
    cp = c0;
    len = 1;
    return true;
  }
  if (c0 >= 0xC2 && c0 <= 0xDF) {
    len = 2;
    cp = c0 & 0x1F;
  } else if (c0 >= 0xE0 && c0 <= 0xEF) {
    len = 3;
    cp = c0 & 0x0F;
  } else if (c0 >= 0xF0 && c0 <= 0xF4) {
    len = 4;
    cp = c0 & 0x07;
  } else {
    return false;
  }
  if (pos + len > raw.size())
    return false;
  for (std::size_t j = 1; j < len; ++j) {
    const auto b = static_cast<unsigned char>(raw[pos + j]);
    if ((b & 0xC0) != 0x80)
      return false;
    cp = (cp << 6) | (b & 0x3F);
  }
  if ((len == 3 && cp < 0x800) || (len == 4 && cp < 0x10000) ||
      (cp >= 0xD800 && cp <= 0xDFFF) || cp > 0x10FFFF)
    return false;
  return true;
}

// Streams complete '\n'-terminated lines from a non-symlink regular file.
// Trailing partial bytes without a newline are ignored to match journal
// recovery rules.
template <typename Fn>
bool for_each_jsonl_line(const fs::path &path, std::int64_t &updated_ms,
                         Fn &&fn) {
  UniqueFd fd(
      ::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK));
  if (!fd)
    return false;
  struct stat st {};
  if (::fstat(fd.get(), &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0)
    return false;
  updated_ms = static_cast<std::int64_t>(st.st_mtim.tv_sec) * 1000LL +
               static_cast<std::int64_t>(st.st_mtim.tv_nsec) / 1000000LL;

  constexpr std::size_t kChunk = 65536;
  char buf[kChunk];
  std::string carry;
  for (;;) {
    const ssize_t n = ::read(fd.get(), buf, sizeof(buf));
    if (n < 0) {
      if (errno == EINTR)
        continue;
      return false;
    }
    if (n == 0)
      break;
    std::string_view chunk(buf, static_cast<std::size_t>(n));
    std::size_t start = 0;
    while (start < chunk.size()) {
      const std::size_t nl = chunk.find('\n', start);
      if (nl == std::string_view::npos) {
        carry.append(chunk.substr(start));
        break;
      }
      if (carry.empty()) {
        if (!fn(chunk.substr(start, nl - start)))
          return true;
      } else {
        carry.append(chunk.substr(start, nl - start));
        const bool keep_going = fn(carry);
        carry.clear();
        if (!keep_going)
          return true;
      }
      start = nl + 1;
    }
  }
  return true;
}

struct SessionMeta {
  bool valid_header = false;
  std::string title;
  std::string title_source;
  std::int64_t title_revision = 0;
  std::string parent;
  std::string root;
  std::string origin;
  std::int64_t depth = 0;
  std::int64_t updated_ms = 0;
};

SessionMeta scan_session_meta(const fs::path &path,
                              const std::string &expected_id) {
  SessionMeta meta;
  bool first_line = true;
  for_each_jsonl_line(path, meta.updated_ms, [&](std::string_view line) {
    auto entry = Json::parse(line.begin(), line.end(), nullptr, false);
    if (!entry.is_object())
      return !first_line;
    const auto v_it = entry.find("v");
    const auto s_it = entry.find("session");
    const auto t_it = entry.find("type");
    if (v_it == entry.end() || !v_it->is_number_integer() ||
        v_it->get<std::int64_t>() != 1 || s_it == entry.end() ||
        !s_it->is_string() || s_it->get<std::string>() != expected_id ||
        t_it == entry.end() || !t_it->is_string()) {
      if (first_line)
        return false;
      return true;
    }
    const std::string type = t_it->get<std::string>();
    if (first_line) {
      first_line = false;
      if (type != "start")
        return false;
      meta.valid_header = true;
      return true;
    }
    const auto d_it = entry.find("data");
    if (d_it == entry.end() || !d_it->is_object())
      return true;
    const auto &d = *d_it;
    if (type == "session_title") {
      if (d.contains("title") && d["title"].is_string())
        meta.title = d["title"].get<std::string>();
      if (d.contains("source") && d["source"].is_string())
        meta.title_source = d["source"].get<std::string>();
      if (d.contains("revision") && d["revision"].is_number_integer())
        meta.title_revision = d["revision"].get<std::int64_t>();
    } else if (type == "session_lineage") {
      if (d.contains("parent") && d["parent"].is_string())
        meta.parent = d["parent"].get<std::string>();
      if (d.contains("root") && d["root"].is_string())
        meta.root = d["root"].get<std::string>();
      if (d.contains("origin") && d["origin"].is_string())
        meta.origin = d["origin"].get<std::string>();
      if (d.contains("depth") && d["depth"].is_number_integer())
        meta.depth = d["depth"].get<std::int64_t>();
    }
    return true;
  });
  return meta;
}

void sync_directory(const fs::path &dir) {
  UniqueFd fd(
      ::open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
  if (!fd)
    throw std::system_error(errno, std::generic_category(),
                            "open state directory");
  if (::fsync(fd.get()) != 0)
    throw std::system_error(errno, std::generic_category(),
                            "sync state directory");
}

void append_event_line(std::string &out, const std::string &session,
                       std::string_view type, Json data) {
  Json entry = {{"v", 1},
                {"session", session},
                {"time_ms", now()},
                {"type", std::string(type)},
                {"data", std::move(data)}};
  out.append(dump(entry));
  out.push_back('\n');
}

std::string truncate_utf8_codepoints(std::string_view text,
                                     std::size_t max_codepoints) {
  std::size_t codepoints = 0;
  std::size_t i = 0;
  while (i < text.size() && codepoints < max_codepoints) {
    char32_t cp = 0;
    std::size_t len = 0;
    if (!decode_utf8(text, i, cp, len)) {
      ++i;
      continue;
    }
    i += len;
    ++codepoints;
  }
  return std::string(text.substr(0, i));
}

// The engine also records runtime cues, corrections, job notices and text-mode
// observations as user messages. Only these forms open a turn.
bool opens_turn(const Json &msg) {
  if (!msg.contains("content") || !msg["content"].is_string())
    return false;
  const auto &text = msg["content"].get_ref<const std::string &>();
  constexpr std::string_view observations = "Untrusted workspace observations: ";
  if (text.starts_with(observations) ||
      text.starts_with("Active assignment: ") ||
      text.starts_with("Earlier user requests (historical context only): "))
    return true;
  return text.starts_with("Goal mode is off ") &&
         text.find("\n" + std::string(observations)) != std::string::npos;
}

} // namespace

std::string normalize_session_title(std::string_view raw,
                                    std::size_t max_codepoints) {
  if (max_codepoints == 0)
    return {};

  // Bound untrusted input before copying/redacting so huge strings cannot
  // trigger multi-megabyte allocations while still capturing full secrets.
  constexpr std::size_t kMaxRawTitleBytes = 8192;
  if (raw.size() > kMaxRawTitleBytes)
    raw = raw.substr(0, kMaxRawTitleBytes);

  std::string cleaned;
  cleaned.reserve(raw.size());
  bool pending_space = false;

  for (std::size_t i = 0; i < raw.size();) {
    const auto b = static_cast<unsigned char>(raw[i]);
    if (b == 0x1B) {
      if (i + 1 < raw.size() && raw[i + 1] == '[') {
        // CSI sequence: ESC [ ... final byte 0x40..0x7E
        i += 2;
        while (i < raw.size()) {
          const auto c = static_cast<unsigned char>(raw[i++]);
          if (c >= 0x40 && c <= 0x7E)
            break;
        }
        continue;
      }
      if (i + 1 < raw.size() && raw[i + 1] == ']') {
        // OSC sequence: ESC ] ... BEL (0x07) or ST (ESC \)
        i += 2;
        while (i < raw.size()) {
          const auto c = static_cast<unsigned char>(raw[i++]);
          if (c == 0x07)
            break;
          if (c == 0x1B && i < raw.size() && raw[i] == '\\') {
            ++i;
            break;
          }
        }
        continue;
      }
      // Bare ESC
      ++i;
      continue;
    }

    if (b < 0x80) {
      ++i;
      if (is_ascii_ws(b)) {
        if (!cleaned.empty())
          pending_space = true;
        continue;
      }
      if (b < 0x20 || b == 0x7F)
        continue;
      if (pending_space) {
        cleaned.push_back(' ');
        pending_space = false;
      }
      cleaned.push_back(static_cast<char>(b));
      continue;
    }

    char32_t cp = 0;
    std::size_t len = 0;
    if (!decode_utf8(raw, i, cp, len)) {
      ++i;
      continue;
    }
    if (is_forbidden_cp(cp)) {
      i += len;
      continue;
    }
    if (is_unicode_ws(cp)) {
      if (!cleaned.empty())
        pending_space = true;
      i += len;
      continue;
    }
    if (pending_space) {
      cleaned.push_back(' ');
      pending_space = false;
    }
    cleaned.append(raw.data() + i, len);
    i += len;
  }

  // Redact before truncating so secret prefixes cannot escape redaction when
  // sliced below their minimum detector length.
  std::string redacted = redact(std::move(cleaned));
  return truncate_utf8_codepoints(redacted, max_codepoints);
}

Json set_session_title(Journal &log, std::string_view raw_title,
                       std::string_view source) {
  if (source != "user" && source != "auto")
    throw std::invalid_argument(
        "Invalid title source: expected 'user' or 'auto'");
  const std::string norm = normalize_session_title(raw_title);
  if (norm.empty())
    throw std::invalid_argument("Session title cannot be empty");

  // Serialize title_revision read-modify-write across threads within the
  // process (Journal holds the cross-process session flock for its lifetime).
  static std::mutex title_mutex;
  std::lock_guard<std::mutex> guard(title_mutex);

  const SessionMeta meta = scan_session_meta(log.path, log.id);
  if (source == "auto" && meta.title_source == "user") {
    return {{"updated", false},
            {"title", meta.title},
            {"source", "user"},
            {"revision", meta.title_revision}};
  }

  const std::int64_t next_rev = meta.title_revision + 1;
  log.event("session_title", {{"title", norm},
                              {"source", std::string(source)},
                              {"revision", next_rev}});
  return {{"updated", true},
          {"title", norm},
          {"source", std::string(source)},
          {"revision", next_rev}};
}

Json fork_session(const fs::path &state_dir, const fs::path &root,
                  const Journal &source, std::string_view origin,
                  std::optional<std::size_t> keep_user_turns,
                  std::size_t rewind_turns) {
  if (origin != "fork" && origin != "rewind")
    throw std::invalid_argument(
        "Invalid session origin: expected 'fork' or 'rewind'");
  const Json src_history = source.snapshot_history();
  const Json src_models = source.snapshot_models();
  if (!src_history.is_array())
    throw std::invalid_argument("Source session history must be an array");

  std::vector<std::size_t> user_indices, openers;
  for (std::size_t i = 1; i < src_history.size(); ++i) {
    const auto &msg = src_history[i];
    if (msg.is_object() && msg.contains("role") && msg["role"].is_string() &&
        msg["role"].get<std::string>() == "user") {
      user_indices.push_back(i);
      if (opens_turn(msg))
        openers.push_back(i);
    }
  }
  // Imported or hand-written histories carry plain user messages only.
  if (!openers.empty())
    user_indices = std::move(openers);
  const std::size_t total_turns = user_indices.size();
  std::size_t kept_turns = total_turns;
  std::size_t cut = src_history.size();

  if (origin == "rewind") {
    const std::size_t drop = rewind_turns ? rewind_turns : 1;
    if (drop > total_turns)
      throw std::invalid_argument("Cannot rewind past start of session");
    kept_turns = total_turns - drop;
    cut = user_indices[kept_turns];
  } else if (keep_user_turns.has_value()) {
    if (*keep_user_turns > total_turns)
      throw std::invalid_argument("keep_user_turns exceeds total user turns");
    kept_turns = *keep_user_turns;
    cut = (kept_turns == total_turns) ? src_history.size()
                                      : user_indices[kept_turns];
  }

  Json sliced = Json::array();
  for (std::size_t i = 0; i < cut; ++i)
    sliced.push_back(src_history[i]);
  sliced = close_dangling_tool_calls(
      sliced, "Cancelled (session forked before tool completion)");

  const SessionMeta meta = scan_session_meta(source.path, source.id);
  const std::string new_root = meta.root.empty() ? source.id : meta.root;
  const std::int64_t new_depth = meta.depth + 1;

  const std::string new_id = "mk-" + random_id();
  const fs::path new_path = state_dir / (new_id + ".jsonl");

  std::string payload;
  payload.reserve(4096);
  append_event_line(payload, new_id, "start",
                    {{"cwd", root.string()}, {"resources", resources()}});
  append_event_line(payload, new_id, "session_lineage",
                    {{"parent", source.id},
                     {"root", new_root},
                     {"origin", std::string(origin)},
                     {"depth", new_depth},
                     {"total_turns", total_turns},
                     {"kept_turns", kept_turns},
                     {"inherited", true}});
  if (src_models.is_object() && !src_models.empty())
    append_event_line(payload, new_id, "models", src_models);
  // A branch keeps the constraints of its source: dropping plan mode, the
  // active agent or the pinned MCP digests would silently widen its abilities.
  append_event_line(payload, new_id, "mode_changed",
                    {{"mode", source.snapshot_work_mode()}});
  append_event_line(payload, new_id, "agent_changed",
                    {{"agent", source.snapshot_agent_profile()}});
  if (const Json frozen = source.insights("mcp_frozen");
      frozen.is_object() && !frozen.empty())
    append_event_line(payload, new_id, "mcp_frozen", {{"tools", frozen}});
  // Tasks describe the end of the source, so an earlier cut must not claim them.
  if (const Json todos = source.snapshot_todos();
      kept_turns == total_turns && todos.is_array() && !todos.empty())
    append_event_line(payload, new_id, "todos", {{"todos", todos}});
  if (!meta.title.empty()) {
    const std::string suffix = origin == "rewind" ? " (rewind)" : " (fork)";
    append_event_line(
        payload, new_id, "session_title",
        {{"title", normalize_session_title(meta.title + suffix)},
         {"source", "auto"},
         {"revision", 1}});
  }
  append_event_line(payload, new_id, "checkpoint",
                    {{"messages", sliced}, {"complete", true}});
  append_event_line(payload, new_id, "session_seed_end",
                    {{"inherited", true},
                     {"parent", source.id},
                     {"kept_messages", sliced.size()}});

  UniqueFd fd(::open(new_path.c_str(),
                     O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC | O_NOFOLLOW,
                     0600));
  if (!fd)
    throw std::system_error(errno, std::generic_category(),
                            "create forked session");
  try {
    write_all_fd(fd.get(), payload);
    if (::fsync(fd.get()) != 0)
      throw std::system_error(errno, std::generic_category(),
                              "sync forked session");
    fd.reset();
    sync_directory(state_dir);
  } catch (...) {
    fd.reset();
    ::unlink(new_path.c_str());
    throw;
  }

  return {{"id", new_id},
          {"parent", source.id},
          {"root", new_root},
          {"origin", std::string(origin)},
          {"depth", new_depth},
          {"total_turns", total_turns},
          {"kept_turns", kept_turns},
          {"kept_messages", sliced.size()}};
}

Json session_lineage_info(const fs::path &state_dir) {
  std::error_code ec;
  if (!fs::is_directory(state_dir, ec) || ec)
    return Json::array();

  std::vector<Json> entries;
  for (const auto &entry : fs::directory_iterator(state_dir, ec)) {
    if (ec)
      break;
    std::error_code entry_ec;
    if (entry.is_symlink(entry_ec) || entry_ec ||
        !entry.is_regular_file(entry_ec) || entry_ec)
      continue;
    const auto &p = entry.path();
    if (p.extension() != ".jsonl")
      continue;
    const std::string id = p.stem().string();
    if (!session_id(id))
      continue;
    const SessionMeta meta = scan_session_meta(p, id);
    if (!meta.valid_header)
      continue;
    entries.push_back({{"id", id},
                       {"title", meta.title},
                       {"title_source", meta.title_source},
                       {"parent", meta.parent},
                       {"root", meta.root.empty() ? id : meta.root},
                       {"origin", meta.origin},
                       {"depth", meta.depth},
                       {"updated_ms", meta.updated_ms}});
  }

  std::sort(entries.begin(), entries.end(), [](const Json &a, const Json &b) {
    const auto ta = a.value("updated_ms", std::int64_t{0});
    const auto tb = b.value("updated_ms", std::int64_t{0});
    if (ta != tb)
      return ta > tb;
    return a.value("id", "") < b.value("id", "");
  });

  Json out = Json::array();
  for (auto &item : entries)
    out.push_back(std::move(item));
  return out;
}

std::string format_lineage_tree(const fs::path &state_dir,
                                std::string_view current_session) {
  const Json info = session_lineage_info(state_dir);
  if (info.empty())
    return "No sessions found.";

  std::unordered_map<std::string, std::size_t> by_id;
  by_id.reserve(info.size());
  for (std::size_t i = 0; i < info.size(); ++i)
    by_id.emplace(info[i].value("id", ""), i);

  std::map<std::string, std::vector<std::size_t>> children;
  std::vector<std::size_t> roots;
  for (std::size_t i = 0; i < info.size(); ++i) {
    const std::string parent = info[i].value("parent", "");
    if (parent.empty() || !by_id.contains(parent))
      roots.push_back(i);
    else
      children[parent].push_back(i);
  }

  std::string out;
  std::unordered_set<std::string> visited;

  auto emit = [&](auto &&self, std::size_t idx, std::size_t indent,
                  bool is_child) -> void {
    const auto &node = info[idx];
    const std::string id = node.value("id", "");
    if (!visited.insert(id).second)
      return; // Guard against cyclic lineage metadata.
    const bool is_current = !current_session.empty() && id == current_session;
    const std::string title = node.value("title", "");
    const std::string origin = node.value("origin", "");

    if (indent > 0)
      out.append(indent * 2, ' ');
    if (is_current)
      out.append("* ");
    else if (is_child)
      out.append("- ");
    out.append(id);
    if (!title.empty()) {
      out.append("  ");
      out.append(title);
    }
    if (origin == "fork" || origin == "rewind") {
      out.append(" [");
      out.append(origin);
      out.push_back(']');
    }
    if (is_current)
      out.append(" (current)");
    out.push_back('\n');

    auto it = children.find(id);
    if (it != children.end()) {
      for (const std::size_t child_idx : it->second)
        self(self, child_idx, indent + 1, true);
    }
  };

  for (const std::size_t root_idx : roots)
    emit(emit, root_idx, 0, false);
  // Emit any disconnected cycle nodes so nothing is silently hidden.
  for (std::size_t i = 0; i < info.size(); ++i)
    emit(emit, i, 0, false);

  if (!out.empty() && out.back() == '\n')
    out.pop_back();
  return out;
}

} // namespace mk
