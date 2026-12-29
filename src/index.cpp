#include "index.hpp"
#include "protected.hpp"
#include "provider.hpp"
#include "runtime.hpp"
#include <algorithm>
#include <cctype>
#include <cmath>
#include <fcntl.h>
#include <fstream>
#include <map>
#include <set>
#include <sqlite3.h>
#include <sstream>
#include <stdexcept>
#include <sys/stat.h>
#include <system_error>
#include <unistd.h>
#include <unordered_map>

namespace mk {
namespace fs = std::filesystem;
namespace {
constexpr size_t max_files = 5000, max_file = 128 * 1024,
                 max_total = 32 * 1024 * 1024;
struct DB {
  sqlite3 *p = nullptr;
  explicit DB(const fs::path &f) {
    if (sqlite3_open(f.c_str(), &p) != SQLITE_OK) {
      std::string e = p ? sqlite3_errmsg(p) : "open failed";
      if (p)
        sqlite3_close(p);
      throw std::runtime_error("index database: " + e);
    }
    sqlite3_busy_timeout(p, 5000);
  }
  ~DB() { sqlite3_close(p); }
  void exec(const char *sql) {
    char *e = nullptr;
    if (sqlite3_exec(p, sql, nullptr, nullptr, &e) != SQLITE_OK) {
      std::string s = e ? e : "sqlite error";
      sqlite3_free(e);
      throw std::runtime_error(s);
    }
  }
};
struct Stmt {
  sqlite3_stmt *p = nullptr;
  Stmt(DB &db, const char *sql) {
    if (sqlite3_prepare_v2(db.p, sql, -1, &p, nullptr) != SQLITE_OK)
      throw std::runtime_error(sqlite3_errmsg(db.p));
  }
  ~Stmt() { sqlite3_finalize(p); }
  void text(int n, const std::string &s) {
    sqlite3_bind_text(p, n, s.data(), static_cast<int>(s.size()),
                      SQLITE_TRANSIENT);
  }
  void integer(int n, sqlite3_int64 v) { sqlite3_bind_int64(p, n, v); }
  int step() {
    int rc = sqlite3_step(p);
    if (rc != SQLITE_ROW && rc != SQLITE_DONE)
      throw std::runtime_error(sqlite3_errmsg(sqlite3_db_handle(p)));
    return rc;
  }
  void reset() {
    sqlite3_reset(p);
    sqlite3_clear_bindings(p);
  }
};
std::string lower(std::string s) {
  for (char &c : s)
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return s;
}
std::string col(sqlite3_stmt *p, int i) {
  auto v = sqlite3_column_text(p, i);
  return v ? std::string(reinterpret_cast<const char *>(v),
                         sqlite3_column_bytes(p, i))
           : "";
}
std::string hash(const std::string &s) {
  uint64_t h = 14695981039346656037ULL;
  for (unsigned char c : s) {
    h ^= c;
    h *= 1099511628211ULL;
  }
  std::ostringstream o;
  o << std::hex << h;
  return o.str();
}
bool excluded_path(const fs::path &p) {
  if (protected_path(p))
    return true;
  for (const auto &part : p) {
    auto s = lower(part.string());
    if (s == "node_modules" || s == "vendor" || s == ".venv" ||
        s == "__pycache__")
      return true;
  }
  return false;
}
bool valid_utf8(const std::string &s) {
  for (size_t i = 0; i < s.size();) {
    unsigned char c = s[i];
    size_t n;
    unsigned cp;
    if (c < 0x80) {
      if (c == 0)
        return false;
      n = 1;
      cp = c;
    } else if (c >= 0xc2 && c <= 0xdf) {
      n = 2;
      cp = c & 31;
    } else if (c >= 0xe0 && c <= 0xef) {
      n = 3;
      cp = c & 15;
    } else if (c >= 0xf0 && c <= 0xf4) {
      n = 4;
      cp = c & 7;
    } else
      return false;
    if (i + n > s.size())
      return false;
    for (size_t j = 1; j < n; ++j) {
      unsigned char b = s[i + j];
      if ((b & 0xc0) != 0x80)
        return false;
      cp = (cp << 6) | (b & 63);
    }
    if ((n == 3 && cp < 0x800) || (n == 4 && cp < 0x10000) ||
        (cp >= 0xd800 && cp <= 0xdfff) || cp > 0x10ffff)
      return false;
    i += n;
  }
  return true;
}
std::string prefix_utf8(const std::string &s, size_t max) {
  size_t n = std::min(s.size(), max);
  while (n < s.size() && n > 0 &&
         (static_cast<unsigned char>(s[n]) & 0xc0) == 0x80)
    --n;
  return s.substr(0, n);
}
bool safe_read(const fs::path &root, const fs::path &rel, std::string &out) {
  int dir = open(root.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  if (dir < 0)
    return false;
  std::vector<std::string> parts;
  for (auto &x : rel)
    parts.push_back(x.string());
  for (size_t i = 0; i < parts.size(); ++i) {
    int next = openat(dir, parts[i].c_str(),
                      O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK |
                          (i + 1 < parts.size() ? O_DIRECTORY : 0));
    close(dir);
    if (next < 0)
      return false;
    dir = next;
  }
  struct stat st{};
  if (fstat(dir, &st) || !S_ISREG(st.st_mode) || st.st_nlink != 1 ||
      st.st_size < 0 || st.st_size > static_cast<off_t>(max_file)) {
    close(dir);
    return false;
  }
  char buf[8192];
  ssize_t n;
  while ((n = read(dir, buf, sizeof buf)) > 0) {
    out.append(buf, n);
    if (out.size() > max_file) {
      close(dir);
      return false;
    }
  }
  close(dir);
  return n == 0 && valid_utf8(out);
}
bool looks_secret(const std::string &s) {
  std::string l = lower(s);
  return l.find("-----begin private key-----") != std::string::npos ||
         l.find("-----begin rsa private key-----") != std::string::npos ||
         l.find("-----begin openssh private key-----") != std::string::npos;
}
bool within(const fs::path &p, const fs::path &dir) {
  auto rel = p.lexically_relative(dir);
  return !rel.empty() && *rel.begin() != "..";
}
std::string language(const std::string &path) {
  auto e = lower(fs::path(path).extension().string());
  static const std::map<std::string, std::string> langs = {
      {".cpp", "C++"},       {".cc", "C++"},         {".cxx", "C++"},
      {".hpp", "C++"},       {".h", "C/C++"},        {".c", "C"},
      {".py", "Python"},     {".js", "JavaScript"},  {".jsx", "JavaScript"},
      {".ts", "TypeScript"}, {".tsx", "TypeScript"}, {".rs", "Rust"},
      {".go", "Go"},         {".java", "Java"},      {".md", "Markdown"},
      {".json", "JSON"},     {".html", "HTML"},      {".css", "CSS"},
      {".sh", "Shell"},      {".sql", "SQL"},        {".php", "PHP"}};
  auto i = langs.find(e);
  return i == langs.end() ? "Other" : i->second;
}
std::vector<std::string> terms(const std::string &text) {
  std::vector<std::string> out;
  std::string w;
  auto add = [&]() {
    if (w.size() > 4 && w.ends_with("ing"))
      w.resize(w.size() - 3);
    else if (w.size() > 3 && w.ends_with("ed"))
      w.resize(w.size() - 2);
    else if (w.size() > 3 && w.ends_with("s"))
      w.pop_back();
    if (!w.empty())
      out.push_back(w);
    w.clear();
  };
  for (unsigned char c : text) {
    if (std::isalnum(c) || c == '_')
      w.push_back(static_cast<char>(std::tolower(c)));
    else if (!w.empty())
      add();
  }
  if (!w.empty())
    add();
  return out;
}
double lexical_score(const std::string &path, const std::string &content,
                     const std::vector<std::string> &query) {
  auto words = terms(content), path_words = terms(path);
  std::unordered_map<std::string, int> counts;
  for (auto &w : words)
    ++counts[w];
  for (auto &w : path_words)
    counts[w] += 4;
  double score = 0;
  for (auto &w : query) {
    auto i = counts.find(w);
    if (i != counts.end())
      score += 1.0 + std::log1p(i->second);
  }
  return score;
}
std::vector<double> vector_of(const Json &x) {
  if (!x.is_array() || x.empty() || x.size() > 8192)
    throw std::runtime_error("invalid embedding vector");
  std::vector<double> v;
  for (auto &n : x) {
    if (!n.is_number())
      throw std::runtime_error("invalid embedding vector");
    double d = n.get<double>();
    if (!std::isfinite(d))
      throw std::runtime_error("invalid embedding vector");
    v.push_back(d);
  }
  return v;
}
double cosine(const std::vector<double> &a, const std::vector<double> &b) {
  if (a.size() != b.size())
    throw std::runtime_error("embedding dimensions differ");
  double dot = 0, x = 0, y = 0;
  for (size_t i = 0; i < a.size(); ++i) {
    dot += a[i] * b[i];
    x += a[i] * a[i];
    y += b[i] * b[i];
  }
  return x && y ? dot / std::sqrt(x * y) : 0;
}
} // namespace
Json index(const Json &config, const fs::path &root, const fs::path &state,
           const std::string &query, int limit, bool semantic,
           const std::string &scope) {
  fs::path part(scope);
  if (!scope.empty()) {
    if (part.is_absolute() || scope.size() > 4096 ||
        scope.find('\0') != std::string::npos || !valid_utf8(scope) ||
        excluded_path(part) || redact(scope) != scope)
      throw std::invalid_argument("Invalid search scope");
    for (const auto &x : part)
      if (x == ".." || x == ".")
        throw std::invalid_argument(
            "Use a directory relative to this workspace");
  }
  const std::string prefix = scope.empty() ? "" : (part / "").generic_string();
  // Filter before Git writes the listing. A late subtree remains reachable
  // even if an unscoped manifest exceeds the subprocess output limit.
  auto list = [&](std::vector<std::string> command) {
    if (!prefix.empty())
      command.insert(command.end(), {"--", ":(literal)" + prefix});
    return run(command, "", 20, 8 * 1024 * 1024);
  };
  if (!valid_utf8(query))
    throw std::runtime_error("query must be valid UTF-8");
  const std::string safe_query = redact(query);
  fs::path base = fs::canonical(root);
  if (!fs::is_directory(base))
    throw std::runtime_error("index root is not a directory");
  fs::create_directories(state);
  fs::path private_dir = fs::weakly_canonical(state);
  DB db(private_dir / ("index-" + hash(base.string()) + ".sqlite3"));
  db.exec("PRAGMA journal_mode=WAL; PRAGMA secure_delete=ON; CREATE TABLE IF "
          "NOT EXISTS meta (key TEXT "
          "PRIMARY KEY,value TEXT NOT NULL); CREATE TABLE IF NOT EXISTS "
          "files(path TEXT PRIMARY KEY,content TEXT NOT NULL,bytes INTEGER NOT "
          "NULL,language TEXT NOT NULL); CREATE TABLE IF NOT EXISTS "
          "embeddings(path TEXT NOT NULL, model TEXT NOT NULL, endpoint TEXT "
          "NOT NULL, text TEXT NOT NULL, vector TEXT NOT NULL, used INTEGER "
          "NOT NULL, PRIMARY KEY(path,model,endpoint,text));");
  {
    Stmt s(db, "SELECT value FROM meta WHERE key='root'");
    if (s.step() == SQLITE_ROW && col(s.p, 0) != base.string())
      throw std::runtime_error("index root hash collision");
  }
  bool privacy_migrated = false;
  {
    Stmt version(db, "SELECT value FROM meta WHERE key='privacy_version'");
    privacy_migrated = version.step() == SQLITE_ROW && col(version.p, 0) == "2";
  }
  if (!privacy_migrated) {
    // Older caches may contain unredacted text, including free SQLite pages.
    db.exec(
        "DELETE FROM embeddings; DELETE FROM files; PRAGMA "
        "wal_checkpoint(TRUNCATE); VACUUM; PRAGMA wal_checkpoint(TRUNCATE); "
        "INSERT OR REPLACE INTO meta VALUES('privacy_version','2');");
  }
  db.exec("BEGIN IMMEDIATE");
  bool truncated = false;
  size_t bytes = 0;
  std::map<std::string, size_t> folders, langs;
  struct File {
    std::string path, content;
  };
  std::vector<File> files;
  std::set<std::string> seen;
  try {
    {
      Stmt s(db, "INSERT OR REPLACE INTO meta VALUES('root',?)");
      s.text(1, base.string());
      s.step();
    }
    // git applies per-directory ignore, global excludes and .git/info/exclude.
    auto listing = list({"git", "-C", base.string(), "ls-files", "--cached",
                         "--others", "--exclude-standard", "-z"});
    if (listing.code != 0) {
      auto probe = run(
          {"git", "-C", base.string(), "rev-parse", "--is-inside-work-tree"},
          "", 10, 8192);
      if (probe.code == 0 || listing.code == 124 || listing.code == 130)
        throw std::runtime_error("cannot list Git workspace files: " +
                                 listing.err);
      // A private bare repository gives non-Git workspaces Git's ignore
      // semantics without changing the workspace.
      auto gitdir = private_dir / ("index-git-" + hash(base.string()));
      auto init =
          run({"git", "init", "--bare", "-q", gitdir.string()}, "", 20, 8192);
      if (init.code != 0)
        throw std::runtime_error("cannot initialize private Git index: " +
                                 init.err);
      listing = list({"git", "--git-dir=" + gitdir.string(),
                      "--work-tree=" + base.string(), "ls-files", "--others",
                      "--exclude-standard", "-z"});
      if (listing.code != 0)
        throw std::runtime_error("cannot list workspace files: " + listing.err);
    }
    if (listing.err.find("[output truncated]") != std::string::npos)
      truncated = true;
    std::vector<std::string> paths;
    size_t pos = 0;
    while (pos < listing.out.size()) {
      size_t end = listing.out.find('\0', pos);
      if (end == std::string::npos) {
        truncated = true;
        break;
      }
      paths.push_back(listing.out.substr(pos, end - pos));
      pos = end + 1;
    }
    std::sort(paths.begin(), paths.end());
    paths.erase(std::unique(paths.begin(), paths.end()), paths.end());
    Stmt up(db, "INSERT INTO files(path,content,bytes,language) "
                "VALUES(?,?,?,?) ON CONFLICT(path) DO UPDATE SET "
                "content=excluded.content,bytes=excluded.bytes,language="
                "excluded.language WHERE content<>excluded.content OR "
                "bytes<>excluded.bytes OR language<>excluded.language");
    Stmt evict(db, "DELETE FROM embeddings WHERE path=? AND text<>?");
    for (const auto &name : paths) {
      if (interrupted)
        throw std::runtime_error("index interrupted");
      fs::path rel(name);
      if (rel.empty() || rel.is_absolute() || excluded_path(rel) ||
          !valid_utf8(name) || redact(name) != name)
        continue;
      bool unsafe = false;
      for (auto &part : rel)
        if (part == "..")
          unsafe = true;
      if (unsafe || !name.starts_with(prefix))
        continue;
      auto slash = name.find('/', prefix.size());
      if (slash != std::string::npos)
        ++folders[name.substr(0, slash)];
      if (seen.size() >= max_files || bytes >= max_total) {
        truncated = true;
        continue;
      }
      fs::path full = base / rel;
      std::error_code ec;
      auto resolved = fs::weakly_canonical(full, ec);
      if (ec || !within(resolved, base) || within(resolved, private_dir))
        continue;
      auto st = fs::symlink_status(full, ec);
      if (ec || !fs::is_regular_file(st) || fs::is_symlink(st))
        continue;
      auto n = fs::file_size(full, ec);
      if (ec || n > max_file)
        continue;
      if (bytes + n > max_total) {
        truncated = true;
        continue;
      }
      std::string content;
      if (!safe_read(base, rel, content) || looks_secret(content))
        continue;
      content = redact(content);
      bytes += content.size();
      seen.insert(name);
      evict.text(1, name);
      evict.text(2, prefix_utf8(content, 4096));
      evict.step();
      evict.reset();
      up.text(1, name);
      up.text(2, content);
      up.integer(3, content.size());
      up.text(4, language(name));
      up.step();
      up.reset();
    }
    // A temporary manifest guarantees that removed and newly excluded files
    // disappear.
    db.exec("CREATE TEMP TABLE seen(path TEXT PRIMARY KEY)");
    Stmt ins(db, "INSERT INTO seen VALUES(?)");
    for (auto &p : seen) {
      ins.text(1, p);
      ins.step();
      ins.reset();
    }
    db.exec(
        "DELETE FROM files WHERE path NOT IN (SELECT path FROM seen); DELETE "
        "FROM embeddings WHERE path<>'' AND path NOT IN (SELECT path FROM "
        "files);");
    // Take the result under the same transaction. Another session can switch
    // this bounded cache to a different scope immediately after the commit.
    {
      Stmt read(db, "SELECT path,content,language FROM files ORDER BY path");
      while (read.step() == SQLITE_ROW) {
        if (!query.empty())
          files.push_back({col(read.p, 0), col(read.p, 1)});
        langs[col(read.p, 2)]++;
      }
    }
    db.exec("COMMIT");
  } catch (...) {
    try {
      db.exec("ROLLBACK");
    } catch (...) {
    }
    throw;
  }
  Json result = {{"root", base.string()},
                 {"indexed_files", seen.size()},
                 {"bytes", bytes},
                 {"truncated", truncated}};
  result["scope"] = scope;
  if (query.empty() || truncated) {
    Json counts = Json::object();
    for (const auto &[name, count] : folders) {
      if (counts.size() == 100)
        break;
      counts[name] = count;
    }
    result["folders"] = counts;
    result["folder_count"] = folders.size();
  }
  result["languages"] = langs;
  if (query.empty())
    return result;
  limit = std::clamp(limit, 1, 100);
  struct Hit {
    std::string path, snippet;
    size_t line;
    double score;
  };
  std::vector<Hit> hits;
  result["results"] = Json::array();
  auto query_terms = terms(safe_query);
  if (query_terms.empty())
    return result;
  struct Candidate {
    File file;
    double score;
  };
  std::vector<Candidate> candidates;
  candidates.reserve(files.size());
  for (auto &file : files) {
    double score = lexical_score(file.path, file.content, query_terms);
    candidates.push_back({std::move(file), score});
  }
  std::sort(candidates.begin(), candidates.end(),
            [](const Candidate &a, const Candidate &b) {
              return a.score != b.score ? a.score > b.score
                                        : a.file.path < b.file.path;
            });
  if (semantic) {
    std::string model = config.value("embedding_model", std::string());
    if (model.empty())
      throw std::runtime_error("semantic search requires embedding_model");
    if (query.size() > 4096)
      throw std::runtime_error("semantic query exceeds 4096 bytes");
    if (candidates.size() > 16) {
      candidates.resize(16);
      result["semantic_truncated"] = true;
    }
    if (!candidates.empty()) {
      auto slash = model.find('/');
      std::string provider = model.substr(0, slash), endpoint;
      if (config.contains("providers") && config["providers"].is_object() &&
          config["providers"].contains(provider) &&
          config["providers"][provider].is_object())
        endpoint =
            config["providers"][provider].value("base_url", std::string());
      Json texts = Json::array({safe_query});
      std::vector<std::string> paths = {""};
      for (auto &c : candidates) {
        paths.push_back(c.file.path);
        texts.push_back(prefix_utf8(c.file.content, 4096));
      }
      Json vectors = Json::array();
      for (size_t i = 0; i < texts.size(); ++i)
        vectors.push_back(nullptr);
      Json missing = Json::array();
      std::vector<size_t> missing_indices;
      Stmt get(db, "SELECT vector FROM embeddings WHERE path=? AND model=? AND "
                   "endpoint=? AND text=?");
      for (size_t i = 0; i < texts.size(); ++i) {
        get.text(1, paths[i]);
        get.text(2, model);
        get.text(3, endpoint);
        get.text(4, texts[i].get<std::string>());
        if (get.step() == SQLITE_ROW) {
          auto v = Json::parse(col(get.p, 0));
          vector_of(v);
          vectors[i] = v;
        } else {
          missing.push_back(texts[i]);
          missing_indices.push_back(i);
        }
        get.reset();
      }
      if (!missing.empty()) {
        Json fresh = embed(config, model, missing);
        if (!fresh.is_array() || fresh.size() != missing.size())
          throw std::runtime_error("embedding response count mismatch");
        for (size_t j = 0; j < fresh.size(); ++j) {
          vector_of(fresh[j]);
          vectors[missing_indices[j]] = fresh[j];
        }
      }
      auto q = vector_of(vectors[0]);
      for (size_t i = 0; i < candidates.size(); ++i)
        hits.push_back({candidates[i].file.path,
                        prefix_utf8(candidates[i].file.content, 240), 1,
                        cosine(q, vector_of(vectors[i + 1]))});
      db.exec("BEGIN IMMEDIATE");
      try {
        Stmt put(db, "INSERT OR REPLACE INTO "
                     "embeddings(path,model,endpoint,text,vector,used) "
                     "VALUES(?,?,?,?,?,?)");
        for (size_t i = 0; i < texts.size(); ++i) {
          put.text(1, paths[i]);
          put.text(2, model);
          put.text(3, endpoint);
          put.text(4, texts[i].get<std::string>());
          put.text(5, vectors[i].dump());
          put.integer(6, now());
          put.step();
          put.reset();
        }
        db.exec("DELETE FROM embeddings WHERE path='' AND rowid NOT IN (SELECT "
                "rowid FROM embeddings WHERE path='' ORDER BY used DESC, rowid "
                "DESC LIMIT 64)");
        db.exec(
            "DELETE FROM embeddings WHERE path<>'' AND rowid NOT IN (SELECT "
            "rowid FROM embeddings WHERE path<>'' ORDER BY used DESC, rowid "
            "DESC LIMIT 512)");
        db.exec("COMMIT");
      } catch (...) {
        try {
          db.exec("ROLLBACK");
        } catch (...) {
        }
        throw;
      }
    }
  } else {
    for (auto &c : candidates) {
      if (c.score <= 0)
        continue;
      auto &f = c.file;
      size_t line = 1;
      std::string snippet;
      std::istringstream lines(f.content);
      std::string text;
      while (std::getline(lines, text)) {
        if (lexical_score("", text, query_terms) > 0) {
          snippet = prefix_utf8(text, 240);
          break;
        }
        ++line;
      }
      if (snippet.empty())
        line = 1;
      hits.push_back({f.path, snippet, line, c.score});
    }
  }
  std::sort(hits.begin(), hits.end(), [](const Hit &a, const Hit &b) {
    return a.score != b.score ? a.score > b.score : a.path < b.path;
  });
  result["results"] = Json::array();
  for (size_t i = 0; i < hits.size() && i < static_cast<size_t>(limit); ++i)
    result["results"].push_back({{"path", hits[i].path},
                                 {"line", hits[i].line},
                                 {"snippet", hits[i].snippet},
                                 {"score", hits[i].score}});
  return result;
}
} // namespace mk
