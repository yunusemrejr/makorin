#include "session_search.hpp"
#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <fcntl.h>
#include <stdexcept>
#include <sys/file.h>
#include <sys/stat.h>
#include <system_error>
#include <unistd.h>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace mk {
namespace {

constexpr std::size_t kMaxDocBytes = 16384;
constexpr std::size_t kMaxExcerptBytes = 320;
constexpr std::size_t kClippedExcerptTarget = 260;
constexpr std::size_t kClippedDocTarget = 16300;

struct IndexedMeta {
  std::int64_t mtime_ns = 0;
  std::int64_t file_size = 0;
};

struct ParsedSession {
  bool valid_header = false;
  std::string parent_id;
  std::string title;
  // Every message first seen in this session, with its index at that time.
  std::vector<std::pair<std::size_t, Json>> messages;
};

// Hash full message JSON so reused sequential tool_call_ids with new outputs
// remain distinct across compactions and forks.
std::size_t message_identity(const Json &msg) {
  return std::hash<std::string>{}(dump(msg));
}

class TransactionGuard {
  SqliteDb &db_;
  bool active_ = false;

public:
  explicit TransactionGuard(SqliteDb &db) : db_(db) {
    db_.exec("BEGIN IMMEDIATE;");
    active_ = true;
  }
  TransactionGuard(const TransactionGuard &) = delete;
  TransactionGuard &operator=(const TransactionGuard &) = delete;
  ~TransactionGuard() noexcept {
    if (active_) {
      try {
        db_.exec("ROLLBACK;");
      } catch (...) {
      }
    }
  }
  void commit() {
    db_.exec("COMMIT;");
    active_ = false;
  }
};

std::string clip_utf8_hard(std::string s, std::size_t max_bytes) {
  if (s.size() <= max_bytes)
    return s;
  std::size_t end = max_bytes;
  while (end > 0 && (static_cast<unsigned char>(s[end]) & 0xC0) == 0x80)
    --end;
  s.resize(end);
  return s;
}

std::string sanitize_doc(std::string s) {
  if (s.empty())
    return s;
  s = redact(std::move(s));
  if (s.size() > kMaxDocBytes) {
    s = clipped(std::move(s), kClippedDocTarget);
    if (s.size() > kMaxDocBytes)
      s = clip_utf8_hard(std::move(s), kMaxDocBytes);
  }
  return s;
}

std::string format_excerpt(std::string s) {
  s = redact(std::move(s));
  if (s.size() > kMaxExcerptBytes) {
    s = clipped(std::move(s), kClippedExcerptTarget);
    if (s.size() > kMaxExcerptBytes)
      s = clip_utf8_hard(std::move(s), kMaxExcerptBytes);
  }
  return s;
}

std::string extract_content_text(const Json &content) {
  if (content.is_string())
    return content.get<std::string>();
  if (!content.is_array())
    return {};
  std::string out;
  for (const auto &part : content) {
    std::string piece;
    if (part.is_string()) {
      piece = part.get<std::string>();
    } else if (part.is_object() && part.contains("text") &&
               part["text"].is_string()) {
      piece = part["text"].get<std::string>();
    }
    if (!piece.empty()) {
      if (!out.empty())
        out.push_back('\n');
      out.append(piece);
    }
  }
  return out;
}

std::string extract_tool_calls_text(const Json &msg) {
  const auto it = msg.find("tool_calls");
  if (it == msg.end() || !it->is_array())
    return {};
  std::string out;
  for (const auto &call : *it) {
    if (!call.is_object())
      continue;
    std::string name;
    std::string args;
    if (call.contains("function") && call["function"].is_object()) {
      const auto &fn = call["function"];
      if (fn.contains("name") && fn["name"].is_string())
        name = fn["name"].get<std::string>();
      if (fn.contains("arguments")) {
        args = fn["arguments"].is_string() ? fn["arguments"].get<std::string>()
                                           : dump(fn["arguments"]);
      }
    } else {
      if (call.contains("name") && call["name"].is_string())
        name = call["name"].get<std::string>();
      if (call.contains("args")) {
        args = call["args"].is_string() ? call["args"].get<std::string>()
                                        : dump(call["args"]);
      }
    }
    if (name.empty() && args.empty())
      continue;
    if (!out.empty())
      out.push_back('\n');
    out.append(name);
    if (!args.empty()) {
      out.push_back(' ');
      out.append(args);
    }
  }
  return out;
}

template <typename Fn>
bool stream_jsonl_lines(const fs::path &path, Fn &&fn) {
  UniqueFd fd(
      ::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK));
  if (!fd)
    return false;
  struct stat st {};
  if (::fstat(fd.get(), &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0)
    return false;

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

ParsedSession parse_session_journal(const fs::path &path,
                                    const std::string &expected_id) {
  ParsedSession parsed;
  bool first_line = true;
  std::size_t chain = 0; // Length of the current checkpoint chain.
  std::size_t ordinal = 0;
  std::unordered_map<std::size_t, std::size_t> known;
  std::vector<std::size_t> prev_ids;
  stream_jsonl_lines(path, [&](std::string_view line) {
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
      return !first_line;
    }
    const std::string type = t_it->get<std::string>();
    if (first_line) {
      first_line = false;
      if (type != "start")
        return false;
      parsed.valid_header = true;
      return true;
    }
    const auto d_it = entry.find("data");
    if (d_it == entry.end() || !d_it->is_object())
      return true;
    const auto &d = *d_it;
    if (type == "session_title" && d.contains("title") &&
        d["title"].is_string()) {
      parsed.title = redact(d["title"].get<std::string>());
    } else if (type == "session_lineage" && d.contains("parent") &&
               d["parent"].is_string()) {
      parsed.parent_id = d["parent"].get<std::string>();
    } else if (type == "session_seed_end" && d.contains("inherited") &&
               d["inherited"].is_boolean() && d["inherited"].get<bool>()) {
      // The parent already indexes its own turns; keep prev_ids/known so a
      // forked child's subsequent full checkpoint does not re-index inherited
      // turns while still indexing any newly appended or repeated messages.
      parsed.messages.clear();
    } else if (type == "checkpoint" && d.contains("messages") &&
               d["messages"].is_array()) {
      // A compacted baseline replaces history for the model, not for search.
      // Keep earlier turns and add only what the new baseline introduces.
      const auto &msgs = d["messages"];
      std::vector<std::size_t> ids;
      ids.reserve(msgs.size());
      for (const auto &msg : msgs)
        ids.push_back(message_identity(msg));
      const bool is_extension =
          !prev_ids.empty() && ids.size() >= prev_ids.size() &&
          std::equal(prev_ids.begin(), prev_ids.end(), ids.begin());
      if (is_extension) {
        for (std::size_t i = prev_ids.size(); i < ids.size(); ++i) {
          ++known[ids[i]];
          parsed.messages.emplace_back(ordinal++, msgs[i]);
        }
      } else {
        std::unordered_map<std::size_t, std::size_t> seen;
        for (std::size_t i = 0; i < ids.size(); ++i) {
          const std::size_t occ = ++seen[ids[i]];
          const auto it = known.find(ids[i]);
          if (it != known.end() && occ <= it->second)
            continue;
          parsed.messages.emplace_back(ordinal++, msgs[i]);
        }
        for (const auto &[id, count] : seen) {
          auto &slot = known[id];
          if (count > slot)
            slot = count;
        }
      }
      prev_ids = std::move(ids);
      chain = msgs.size();
    } else if (type == "checkpoint_delta" && d.contains("messages") &&
               d["messages"].is_array() && d.contains("base") &&
               d["base"].is_number_unsigned() &&
               d["base"].get<std::size_t>() == chain) {
      // Follow Makorin's incremental checkpoint chain so turns after the first
      // full checkpoint are indexed instead of silently dropped.
      for (const auto &msg : d["messages"]) {
        const auto id = message_identity(msg);
        ++known[id];
        prev_ids.push_back(id);
        parsed.messages.emplace_back(ordinal++, msg);
      }
      chain += d["messages"].size();
    }
    return true;
  });
  return parsed;
}

} // namespace

std::string sanitize_fts5_query(std::string_view raw) {
  std::string out;
  std::string token;
  token.reserve(raw.size());

  auto flush = [&]() {
    if (token.empty())
      return;
    if (!out.empty())
      out.push_back(' ');
    out.push_back('"');
    out.append(token);
    out.push_back('"');
    token.clear();
  };

  for (const char ch : raw) {
    const auto c = static_cast<unsigned char>(ch);
    if (c <= 0x20 || c == 0x7F) {
      flush();
      continue;
    }
    if (c == '"')
      continue;
    token.push_back(ch);
  }
  flush();
  return out;
}

SessionSearchIndex::SessionSearchIndex(const fs::path &state_dir)
    : state_dir_(state_dir) {
  private_dir(state_dir_);
  const fs::path db_path = state_dir_ / "search.sqlite";
  auto is_corrupt = [](const std::runtime_error &e) {
    const std::string_view reason = e.what();
    return reason.find("not a database") != std::string_view::npos ||
           reason.find("malformed") != std::string_view::npos;
  };
  try {
    open_index(db_path);
  } catch (const std::runtime_error &e) {
    // The journals are authoritative. Rebuild a damaged cache under an
    // exclusive lock instead of racing concurrent readers/writers.
    if (!is_corrupt(e))
      throw;
    db_.close();
    const fs::path lock_path = state_dir_ / "search.sqlite.lock";
    UniqueFd lock_fd(::open(lock_path.c_str(),
                            O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600));
    if (!lock_fd)
      throw std::system_error(errno, std::generic_category(),
                              "open search db lock");
    while (::flock(lock_fd.get(), LOCK_EX) != 0) {
      if (errno == EINTR)
        continue;
      throw std::system_error(errno, std::generic_category(), "lock search db");
    }
    try {
      // Retry in case another process already rebuilt the index.
      open_index(db_path);
    } catch (const std::runtime_error &retry_e) {
      if (!is_corrupt(retry_e))
        throw;
      db_.close();
      for (const char *suffix : {"", "-wal", "-shm"})
        ::unlink((db_path.string() + suffix).c_str());
      open_index(db_path);
    }
  }
}

void SessionSearchIndex::open_index(const fs::path &db_path) {
  db_ = SqliteDb::open(db_path.string(), SQLITE_OPEN_READWRITE |
                                             SQLITE_OPEN_CREATE |
                                             SQLITE_OPEN_NOFOLLOW);
  {
    UniqueFd perm_fd(
        ::open(db_path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC));
    if (!perm_fd)
      throw std::system_error(errno, std::generic_category(),
                              "open search db for fchmod");
    struct stat st{};
    if (::fstat(perm_fd.get(), &st) != 0 || !S_ISREG(st.st_mode))
      throw std::runtime_error("search db is not a regular file");
    if (::fchmod(perm_fd.get(), 0600) != 0)
      throw std::system_error(errno, std::generic_category(),
                              "fchmod search db");
  }
  db_.busy_timeout(3000);
  db_.exec("PRAGMA journal_mode=WAL;"
           "PRAGMA synchronous=NORMAL;"
           "PRAGMA auto_vacuum=INCREMENTAL;"
           "PRAGMA application_id=1296782163;");
  TransactionGuard tx(db_);
  std::int64_t version = 0;
  {
    auto st = SqliteStmt::prepare(db_.get(), "PRAGMA user_version;");
    if (st.step())
      version = st.column_int64(0);
  }
  // Version 1 dropped every turn that preceded a compaction.
  if (version < 2)
    db_.exec("DROP TABLE IF EXISTS sessions_meta;"
             "DROP TABLE IF EXISTS docs_fts;"
             "PRAGMA user_version=2;");
  db_.exec("CREATE TABLE IF NOT EXISTS sessions_meta("
           "session_id TEXT PRIMARY KEY,"
           "parent_id TEXT NOT NULL,"
           "title TEXT NOT NULL,"
           "mtime_ns INTEGER NOT NULL,"
           "file_size INTEGER NOT NULL);"
           "CREATE VIRTUAL TABLE IF NOT EXISTS docs_fts USING fts5("
           "session_id UNINDEXED,"
           "turn_idx UNINDEXED,"
           "role UNINDEXED,"
           "title,"
           "prompt,"
           "response,"
           "tool_call,"
           "tool_result,"
           "tokenize='unicode61 remove_diacritics 2');");
  tx.commit();
}

Json SessionSearchIndex::sync() {
  std::unordered_map<std::string, IndexedMeta> existing;
  {
    auto st = SqliteStmt::prepare(
        db_.get(),
        "SELECT session_id, mtime_ns, file_size FROM sessions_meta;");
    while (st.step()) {
      existing.emplace(st.column_text(0),
                       IndexedMeta{st.column_int64(1), st.column_int64(2)});
    }
  }

  std::size_t indexed = 0;
  std::size_t skipped = 0;
  std::size_t removed = 0;
  std::unordered_set<std::string> seen;

  auto del_fts = SqliteStmt::prepare(
      db_.get(), "DELETE FROM docs_fts WHERE session_id = ?1;");
  auto del_meta = SqliteStmt::prepare(
      db_.get(), "DELETE FROM sessions_meta WHERE session_id = ?1;");
  auto upsert_meta = SqliteStmt::prepare(
      db_.get(),
      "INSERT INTO sessions_meta(session_id, parent_id, title, mtime_ns, "
      "file_size) VALUES(?1, ?2, ?3, ?4, ?5) "
      "ON CONFLICT(session_id) DO UPDATE SET "
      "parent_id=excluded.parent_id, title=excluded.title, "
      "mtime_ns=excluded.mtime_ns, file_size=excluded.file_size;");
  auto ins_fts = SqliteStmt::prepare(
      db_.get(),
      "INSERT INTO docs_fts(session_id, turn_idx, role, title, prompt, "
      "response, tool_call, tool_result) "
      "VALUES(?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8);");

  bool scan_incomplete = false;
  std::error_code ec;
  if (fs::is_directory(state_dir_, ec) && !ec) {
    fs::directory_iterator it(state_dir_, ec);
    if (ec) {
      scan_incomplete = true;
    } else {
      for (; it != fs::directory_iterator(); it.increment(ec)) {
        if (ec) {
          scan_incomplete = true;
          break;
        }
        const auto &p = it->path();
        if (p.extension() != ".jsonl")
          continue;
        const std::string id = p.stem().string();
        if (!session_id(id))
          continue;
        struct stat st {};
        if (::lstat(p.c_str(), &st) != 0 || !S_ISREG(st.st_mode) ||
            st.st_size < 0)
          continue;
        const std::int64_t mtime_ns =
            static_cast<std::int64_t>(st.st_mtim.tv_sec) * 1000000000LL +
            static_cast<std::int64_t>(st.st_mtim.tv_nsec);
        const std::int64_t file_size = static_cast<std::int64_t>(st.st_size);
        seen.insert(id);

        const auto existing_it = existing.find(id);
        if (existing_it != existing.end() &&
            existing_it->second.mtime_ns == mtime_ns &&
            existing_it->second.file_size == file_size) {
          ++skipped;
          continue;
        }

        ParsedSession parsed = parse_session_journal(p, id);
        if (!parsed.valid_header) {
          ++skipped;
          continue;
        }

        TransactionGuard tx(db_);
        del_fts.reset();
        del_fts.bind_text(1, id);
        del_fts.step();

        if (!parsed.title.empty()) {
          ins_fts.reset();
          ins_fts.bind_text(1, id);
          ins_fts.bind_int64(2, -1);
          ins_fts.bind_text(3, "title");
          ins_fts.bind_text(4, sanitize_doc(parsed.title));
          ins_fts.bind_text(5, "");
          ins_fts.bind_text(6, "");
          ins_fts.bind_text(7, "");
          ins_fts.bind_text(8, "");
          ins_fts.step();
        }

        for (const auto &[i, msg] : parsed.messages) {
          if (!msg.is_object() || !msg.contains("role") ||
              !msg["role"].is_string())
            continue;
          const std::string role = msg["role"].get<std::string>();
          std::string prompt;
          std::string response;
          std::string tool_call;
          std::string tool_result;

          if (role == "user") {
            prompt = sanitize_doc(
                extract_content_text(msg.value("content", Json())));
            if (prompt.empty())
              continue;
          } else if (role == "assistant") {
            response = sanitize_doc(
                extract_content_text(msg.value("content", Json())));
            tool_call = sanitize_doc(extract_tool_calls_text(msg));
            if (response.empty() && tool_call.empty())
              continue;
          } else if (role == "tool") {
            tool_result = sanitize_doc(
                extract_content_text(msg.value("content", Json())));
            if (tool_result.empty())
              continue;
          } else {
            continue;
          }

          ins_fts.reset();
          ins_fts.bind_text(1, id);
          ins_fts.bind_int64(2, static_cast<std::int64_t>(i));
          ins_fts.bind_text(3, role);
          ins_fts.bind_text(4, "");
          ins_fts.bind_text(5, prompt);
          ins_fts.bind_text(6, response);
          ins_fts.bind_text(7, tool_call);
          ins_fts.bind_text(8, tool_result);
          ins_fts.step();
        }

        upsert_meta.reset();
        upsert_meta.bind_text(1, id);
        upsert_meta.bind_text(2, parsed.parent_id);
        upsert_meta.bind_text(3, parsed.title);
        upsert_meta.bind_int64(4, mtime_ns);
        upsert_meta.bind_int64(5, file_size);
        upsert_meta.step();

        tx.commit();
        ++indexed;
      }
      if (ec)
        scan_incomplete = true;
    }
  } else {
    scan_incomplete = true;
  }

  if (!scan_incomplete) {
    std::vector<std::string> stale;
    for (const auto &[id, _] : existing) {
      if (!seen.contains(id))
        stale.push_back(id);
    }
    if (!stale.empty()) {
      TransactionGuard tx(db_);
      for (const auto &id : stale) {
        del_fts.reset();
        del_fts.bind_text(1, id);
        del_fts.step();

        del_meta.reset();
        del_meta.bind_text(1, id);
        del_meta.step();
        ++removed;
      }
      tx.commit();
    }
  }

  return {{"indexed", indexed}, {"skipped", skipped}, {"removed", removed}};
}

Json SessionSearchIndex::search(std::string_view query, std::size_t limit,
                                std::string_view session_filter,
                                std::string_view role_filter) {
  sync();
  const std::string fts_query = sanitize_fts5_query(query);
  if (fts_query.empty())
    throw std::invalid_argument("Search query must contain at least one term");

  const std::size_t clamped_limit = std::clamp<std::size_t>(limit, 1, 20);

  std::string where = "WHERE docs_fts MATCH ?";
  if (!session_filter.empty())
    where += " AND docs_fts.session_id = ?";
  if (!role_filter.empty())
    where += " AND docs_fts.role = ?";

  auto bind_filters = [&](SqliteStmt &st) {
    int idx = 1;
    st.bind_text(idx++, fts_query);
    if (!session_filter.empty())
      st.bind_text(idx++, session_filter);
    if (!role_filter.empty())
      st.bind_text(idx++, role_filter);
    return idx;
  };

  std::int64_t total = 0;
  {
    const std::string count_sql = "SELECT COUNT(*) FROM docs_fts " + where + ";";
    auto st = SqliteStmt::prepare(db_.get(), count_sql);
    bind_filters(st);
    if (st.step())
      total = st.column_int64(0);
  }

  // FTS5 bm25() assigns one weight per table column including UNINDEXED ones:
  // (session_id, turn_idx, role, title=4.0, prompt=3.0, response=2.0,
  //  tool_call=1.5, tool_result=0.5). Lower (more negative) scores rank higher.
  const std::string sql =
      "SELECT docs_fts.session_id, COALESCE(sessions_meta.title, ''), "
      "docs_fts.turn_idx, docs_fts.role, "
      "bm25(docs_fts, 0.0, 0.0, 0.0, 4.0, 3.0, 2.0, 1.5, 0.5) AS score, "
      "snippet(docs_fts, -1, '[', ']', '…', 24) "
      "FROM docs_fts "
      "LEFT JOIN sessions_meta ON sessions_meta.session_id = docs_fts.session_id " +
      where + " ORDER BY score ASC LIMIT ?;";

  Json results = Json::array();
  {
    auto st = SqliteStmt::prepare(db_.get(), sql);
    const int limit_idx = bind_filters(st);
    st.bind_int64(limit_idx, static_cast<std::int64_t>(clamped_limit));
    while (st.step()) {
      results.push_back({{"session_id", st.column_text(0)},
                         {"title", st.column_text(1)},
                         {"turn", st.column_int64(2)},
                         {"role", st.column_text(3)},
                         {"score", st.column_double(4)},
                         {"excerpt", format_excerpt(st.column_text(5))}});
    }
  }

  return {{"query", std::string(query)},
          {"fts_query", fts_query},
          {"total", total},
          {"results", std::move(results)}};
}

} // namespace mk
