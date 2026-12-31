#include "index.hpp"
#include "protected.hpp"
#include "provider.hpp"
#include "runtime.hpp"
#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <fcntl.h>
#include <fstream>
#include <linux/openat2.h>
#include <map>
#include <memory>
#include <set>
#include <regex>
#include <sqlite3.h>
#include <sstream>
#include <stdexcept>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <system_error>
#include <thread>
#include <unicode/brkiter.h>
#include <unicode/normalizer2.h>
#include <unicode/uscript.h>
#include <unicode/utf8.h>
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
char lower_ascii(char c) { return c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c; }
std::string lower(std::string s) {
  std::transform(s.begin(), s.end(), s.begin(), lower_ascii);
  return s;
}
std::string_view col(sqlite3_stmt *p, int i) {
  auto v = sqlite3_column_text(p, i);
  return v ? std::string_view(reinterpret_cast<const char *>(v),
                              sqlite3_column_bytes(p, i))
           : std::string_view{};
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
std::string prefix_utf8(const std::string &s, size_t max) {
  size_t n = std::min(s.size(), max);
  while (n < s.size() && n > 0 &&
         (static_cast<unsigned char>(s[n]) & 0xc0) == 0x80)
    --n;
  return s.substr(0, n);
}
struct Fd {
  const int n;
  ~Fd() {
    if (n >= 0)
      close(n);
  }
};
struct InitializationLock {
  Fd lock;
  explicit InitializationLock(const fs::path &database)
      : lock{open((database.string() + ".init-lock").c_str(),
                  O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600)} {
    if (lock.n < 0)
      throw std::runtime_error("cannot open index initialization lock");
    const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (flock(lock.n, LOCK_EX | LOCK_NB) != 0) {
      if (interrupted)
        throw std::runtime_error("index interrupted");
      if ((errno != EWOULDBLOCK && errno != EINTR) ||
          std::chrono::steady_clock::now() >= end)
        throw std::runtime_error("cannot acquire index initialization lock");
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
  }
};
void initialize(DB &db, const fs::path &database, const std::string &root) {
  // Keep SQLite's journal setup and privacy migration outside concurrent
  // initialization. The sidecar lock does not cover file scans or ranking.
  InitializationLock lock(database);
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
    if (s.step() == SQLITE_ROW) {
      if (col(s.p, 0) != root)
        throw std::runtime_error("index root hash collision");
    } else {
      Stmt put(db, "INSERT OR IGNORE INTO meta VALUES('root',?)");
      put.text(1, root);
      put.step();
      s.reset();
      if (s.step() != SQLITE_ROW || col(s.p, 0) != root)
        throw std::runtime_error("index root hash collision");
    }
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
}
int open_file(int root, const fs::path &rel) {
  constexpr int flags = O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK;
  struct open_how how{};
  how.flags = flags;
  how.resolve = RESOLVE_BENEATH | RESOLVE_NO_SYMLINKS;
  int fd = static_cast<int>(
      syscall(SYS_openat2, root, rel.c_str(), &how, sizeof(how)));
  if (fd >= 0 || (errno != ENOSYS && errno != EPERM && errno != EINVAL))
    return fd;
  int dir = fcntl(root, F_DUPFD_CLOEXEC, 3);
  if (dir < 0)
    return dir;
  for (auto part = rel.begin(); part != rel.end(); ++part) {
    int next = openat(dir, part->c_str(),
                      flags | (std::next(part) != rel.end() ? O_DIRECTORY : 0));
    close(dir);
    if (next < 0)
      return next;
    dir = next;
  }
  return dir;
}
bool safe_read(int root, const fs::path &rel, size_t budget, std::string &out,
               bool &truncated) {
  Fd file{open_file(root, rel)};
  if (file.n < 0)
    return false;
  struct stat st{};
  if (fstat(file.n, &st) || !S_ISREG(st.st_mode) || st.st_nlink != 1 ||
      st.st_size < 0 || st.st_size > static_cast<off_t>(max_file))
    return false;
  if (static_cast<size_t>(st.st_size) > budget) {
    truncated = true;
    return false;
  }
  char buf[8192];
  ssize_t n;
  while ((n = read(file.n, buf, sizeof buf)) > 0) {
    out.append(buf, n);
    if (out.size() > max_file)
      return false;
  }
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
bool ascii(std::string_view s) {
  return std::all_of(s.begin(), s.end(),
                     [](unsigned char c) { return c < 128; });
}
bool ascii_word(unsigned char c) {
  return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
         (c >= '0' && c <= '9') || c == '_';
}
void stem(std::string &s) {
  if (s.size() > 4 && s.ends_with("ing"))
    s.resize(s.size() - 3);
  else if (s.size() > 3 && s.ends_with("ed"))
    s.resize(s.size() - 2);
  else if (s.size() > 3 && s.ends_with("s"))
    s.pop_back();
}
struct Word {
  std::string key, turkic;
  bool turkish = false, unspaced = false;
};
struct Tokenizer {
  std::unique_ptr<icu::BreakIterator> breaks;
  const icu::Normalizer2 *nfc = nullptr;

  Word word(std::string_view text) {
    Word out;
    if (ascii(text)) {
      out.key = lower(std::string(text));
      stem(out.key);
      if (text.find('I') != std::string_view::npos) {
        for (char c : text)
          if (c == 'I')
            out.turkic += "ı";
          else
            out.turkic += lower_ascii(c);
      }
      return out;
    }
    UErrorCode error = U_ZERO_ERROR;
    if (!nfc)
      nfc = icu::Normalizer2::getNFCInstance(error);
    if (U_FAILURE(error))
      throw std::runtime_error("cannot initialize Unicode normalization");
    auto raw = icu::UnicodeString::fromUTF8(
        icu::StringPiece(text.data(), text.size()));
    icu::UnicodeString normalized, folded;
    nfc->normalize(raw, normalized, error);
    for (int32_t i = 0; i < normalized.length();) {
      UChar32 c = normalized.char32At(i);
      out.turkish |= c == 0x0130 || c == 0x0131 || c == 0x015e || c == 0x015f ||
                     c == 0x011e || c == 0x011f || c == 0x00c7 || c == 0x00e7 ||
                     c == 0x00d6 || c == 0x00f6 || c == 0x00dc || c == 0x00fc;
      auto script = uscript_getScript(c, &error);
      out.unspaced |= script == USCRIPT_HAN || script == USCRIPT_HIRAGANA ||
                      script == USCRIPT_KATAKANA || script == USCRIPT_THAI ||
                      script == USCRIPT_LAO || script == USCRIPT_KHMER ||
                      script == USCRIPT_MYANMAR;
      i += U16_LENGTH(c);
    }
    auto fold = [&](uint32_t options, std::string &key) {
      auto cased = normalized;
      cased.foldCase(options);
      nfc->normalize(cased, folded, error);
      folded.toUTF8String(key);
    };
    fold(U_FOLD_CASE_DEFAULT, out.key);
    fold(U_FOLD_CASE_EXCLUDE_SPECIAL_I, out.turkic);
    if (U_FAILURE(error))
      throw std::runtime_error("cannot normalize Unicode search text");
    return out;
  }

  template <class F> void each(std::string_view text, F visit) {
    if (ascii(text)) {
      for (size_t p = 0; p < text.size();) {
        const size_t start = p++;
        if (!ascii_word(text[start]))
          continue;
        while (p < text.size() && ascii_word(text[p]))
          ++p;
        visit(start, text.substr(start, p - start));
      }
      return;
    }
    UErrorCode error = U_ZERO_ERROR;
    if (!breaks)
      breaks.reset(icu::BreakIterator::createWordInstance(
          icu::Locale::getRoot(), error));
    auto close_text = [](UText *t) { utext_close(t); };
    std::unique_ptr<UText, decltype(close_text)> source(
        utext_openUTF8(nullptr, text.data(), text.size(), &error), close_text);
    if (U_FAILURE(error))
      throw std::runtime_error("cannot initialize Unicode word boundaries");
    breaks->setText(source.get(), error);
    if (U_FAILURE(error))
      throw std::runtime_error("cannot find Unicode word boundaries");
    for (int32_t start = breaks->first(), end = breaks->next();
         end != icu::BreakIterator::DONE; start = end, end = breaks->next())
      if (breaks->getRuleStatus() != UBRK_WORD_NONE)
        visit(static_cast<size_t>(start), text.substr(start, end - start));
  }
};
bool blank(std::string_view text) {
  const auto *bytes = reinterpret_cast<const uint8_t *>(text.data());
  for (size_t i = 0; i < text.size();) {
    UChar32 c;
    U8_NEXT(bytes, i, text.size(), c);
    if (!u_isUWhiteSpace(c))
      return false;
  }
  return true;
}
struct Search {
  Tokenizer tokenizer;
  std::vector<Word> query;
  std::vector<std::pair<size_t, std::string>> unspaced;

  explicit Search(const std::string &text) {
    tokenizer.each(text, [&](size_t, std::string_view raw) {
      auto word = tokenizer.word(raw);
      if (std::any_of(query.begin(), query.end(), [&](const Word &old) {
            return word.key == old.key && word.turkic == old.turkic;
          }))
        return;
      if (word.unspaced)
        unspaced.emplace_back(query.size(), raw);
      query.push_back(std::move(word));
    });
  }
  size_t match(std::string_view text, std::vector<size_t> &counts,
               std::vector<bool> &matched, size_t &anchor, size_t weight) {
    std::fill(matched.begin(), matched.end(), false);
    anchor = text.size();
    auto add = [&](size_t term, size_t start) {
      anchor = std::min(anchor, start);
      matched[term] = true;
      counts[term] += weight;
    };
    tokenizer.each(text, [&](size_t start, std::string_view raw) {
      auto word = tokenizer.word(raw);
      for (size_t i = 0; i < query.size(); ++i) {
        const auto &term = query[i];
        if ((word.turkish || term.turkish)
                ? (word.turkic.empty() ? word.key : word.turkic) ==
                      (term.turkic.empty() ? term.key : term.turkic)
                : word.key == term.key)
          add(i, start);
      }
    });
    for (const auto &[id, raw] : unspaced) {
      const auto start = text.find(raw);
      if (!matched[id] && start != std::string_view::npos)
        add(id, start);
    }
    return std::count(matched.begin(), matched.end(), true);
  }
};
struct Evidence {
  size_t line = 0, offset = 0, anchor = 0, matching_terms = 0;
  double score = 0;
};
Evidence rank(Search &search, const std::string &path,
              const std::string &content) {
  Evidence best;
  if (search.query.empty())
    return best;
  std::vector<size_t> counts(search.query.size());
  std::vector<bool> matched(search.query.size());
  size_t anchor = 0;
  search.match(path, counts, matched, anchor, 2);
  for (size_t pos = 0, line = 1; pos < content.size(); ++line) {
    size_t end = content.find('\n', pos);
    if (end == std::string::npos)
      end = content.size();
    const auto text = std::string_view(content).substr(pos, end - pos);
    const auto terms = search.match(text, counts, matched, anchor, 1);
    if (terms > best.matching_terms)
      best = {line, pos, pos + anchor, terms, 0};
    pos = end + 1;
  }
  // Prefer evidence containing more query terms together over repeated words
  // or a duplicate basename with no supporting text.
  best.score = 3.0 * best.matching_terms;
  for (auto count : counts)
    if (count)
      best.score += 1.0 + std::log1p(count);
  return best;
}
std::string passage(const std::string &content, const Evidence &evidence,
                    size_t max_bytes, bool single_line) {
  size_t start = evidence.offset;
  if (evidence.anchor - start > max_bytes / 2) {
    start = evidence.anchor - max_bytes / 4;
    while (start < content.size() &&
           (static_cast<unsigned char>(content[start]) & 0xc0) == 0x80)
      ++start;
  }
  const auto end = single_line ? content.find('\n', start) : content.size();
  return prefix_utf8(content.substr(start, end - start), max_bytes);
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
std::vector<std::string> search_directories(const fs::path &root) {
  std::vector<std::string> dirs;
  size_t scanned = 0;
  for (const auto &e : fs::directory_iterator(
           root, fs::directory_options::skip_permission_denied)) {
    if (++scanned > 4096)
      break;
    std::error_code ec;
    auto name = e.path().filename();
    if (!excluded_path(name) && fs::is_directory(e.symlink_status(ec)) &&
        valid_utf8(name.string()))
      dirs.push_back(name.string());
  }
  std::sort(dirs.begin(), dirs.end());
  return dirs;
}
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
  const auto database =
      private_dir / ("index-" + hash(base.string()) + ".sqlite3");
  DB db(database);
  initialize(db, database, base.string());
  bool truncated = false;
  size_t bytes = 0;
  std::map<std::string, size_t> folders, langs;
  struct File {
    std::string path, content, language;
  };
  std::vector<File> files;
  // Git applies per-directory ignore, global excludes and .git/info/exclude.
  auto listing =
      list({"git", "-c", "core.fsmonitor=false", "-c",
            "core.hooksPath=/dev/null", "-C", base.string(), "ls-files",
            "--cached", "--others", "--exclude-standard", "-z"});
  if (listing.code != 0) {
    auto probe =
        run({"git", "-C", base.string(), "rev-parse", "--is-inside-work-tree"},
            "", 10, 8192);
    if (probe.code == 0 || listing.code == 124 || listing.code == 130)
      throw std::runtime_error("cannot list Git workspace files: " +
                               listing.err);
    // Preserve Git ignore rules in workspaces without a repository.
    auto gitdir = private_dir / ("index-git-" + hash(base.string()));
    if (!fs::is_regular_file(gitdir / "HEAD")) {
      InitializationLock lock(database);
      if (!fs::is_regular_file(gitdir / "HEAD")) {
        auto init =
            run({"git", "init", "--bare", "-q", gitdir.string()}, "", 20, 8192);
        if (init.code != 0)
          throw std::runtime_error("cannot initialize private Git index: " +
                                   init.err);
      }
    }
    listing = list({"git", "-c", "core.fsmonitor=false", "-c",
                    "core.hooksPath=/dev/null", "--git-dir=" + gitdir.string(),
                    "--work-tree=" + base.string(), "ls-files", "--others",
                    "--exclude-standard", "-z"});
    if (listing.code != 0)
      throw std::runtime_error("cannot list workspace files: " + listing.err);
  }
  truncated = listing.err.find("[output truncated]") != std::string::npos;
  std::vector<std::string> paths;
  for (size_t pos = 0; pos < listing.out.size();) {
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
  Fd root_fd{
      open(base.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)};
  if (root_fd.n < 0)
    throw std::runtime_error("cannot open index root");
  const auto private_scope = private_dir.lexically_relative(base);
  for (const auto &name : paths) {
    if (interrupted)
      throw std::runtime_error("index interrupted");
    fs::path rel(name);
    if (rel.empty() || rel.is_absolute() || excluded_path(rel) ||
        !valid_utf8(name) || redact(name) != name ||
        !name.starts_with(prefix) ||
        std::any_of(rel.begin(), rel.end(), [](const auto &part) {
          return part == ".." || part == ".";
        }))
      continue;
    auto slash = name.find('/', prefix.size());
    if (slash != std::string::npos)
      ++folders[name.substr(0, slash)];
    if (files.size() >= max_files || bytes >= max_total) {
      truncated = true;
      continue;
    }
    if (!private_scope.empty() && *private_scope.begin() != ".." &&
        within(rel, private_scope))
      continue;
    std::string content;
    if (!safe_read(root_fd.n, rel, max_total - bytes, content, truncated) ||
        looks_secret(content))
      continue;
    content = redact(std::move(content));
    if (content.size() > max_total - bytes) {
      truncated = true;
      continue;
    }
    bytes += content.size();
    auto lang = language(name);
    ++langs[lang];
    files.push_back({name, std::move(content), std::move(lang)});
  }
  // Compare freshly read content, including same-size edits with restored
  // timestamps. Warm searches need no write lock. Recheck under the lock
  // on the changed path, since another search can change the cached scope.
  auto reconcile = [&](bool write) {
    Stmt existing(db, "SELECT path,content FROM files ORDER BY path");
    std::vector<std::string> removed;
    std::vector<const File *> changed;
    int row = existing.step();
    for (const auto &file : files) {
      while (row == SQLITE_ROW && col(existing.p, 0) < file.path) {
        if (!write)
          return false;
        removed.emplace_back(col(existing.p, 0));
        row = existing.step();
      }
      if (row == SQLITE_ROW && col(existing.p, 0) == file.path) {
        if (col(existing.p, 1) != file.content) {
          if (!write)
            return false;
          changed.push_back(&file);
        }
        row = existing.step();
      } else {
        if (!write)
          return false;
        changed.push_back(&file);
      }
    }
    for (; row == SQLITE_ROW; row = existing.step()) {
      if (!write)
        return false;
      removed.emplace_back(col(existing.p, 0));
    }
    if (!write)
      return true;
    Stmt drop(db, "DELETE FROM files WHERE path=?");
    Stmt evict(db, "DELETE FROM embeddings WHERE path=?");
    auto clear = [&](Stmt &stmt, const std::string &path) {
      stmt.text(1, path);
      stmt.step();
      stmt.reset();
    };
    for (auto &path : removed) {
      clear(drop, path);
      clear(evict, path);
    }
    Stmt upsert(db, "INSERT OR REPLACE INTO files VALUES(?,?,?,?)");
    for (const auto *file : changed) {
      // Passage vectors from changed content may no longer be eligible.
      clear(evict, file->path);
      upsert.text(1, file->path);
      upsert.text(2, file->content);
      upsert.integer(3, file->content.size());
      upsert.text(4, file->language);
      upsert.step();
      upsert.reset();
    }
    return true;
  };
  if (!reconcile(false)) {
    db.exec("BEGIN IMMEDIATE");
    try {
      reconcile(true);
      db.exec("COMMIT");
    } catch (...) {
      try {
        db.exec("ROLLBACK");
      } catch (...) {
      }
      throw;
    }
  }
  Json result = {{"root", base.string()},
                 {"indexed_files", files.size()},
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
    const char *location;
    double score, lexical_score;
    double semantic_score = 0;
    size_t lexical_rank = 0, semantic_rank = 0;
  };
  std::vector<Hit> hits;
  result["results"] = Json::array();
  if (blank(safe_query))
    return result;
  Search search(safe_query);
  struct Candidate {
    const File *file;
    Evidence evidence;
  };
  std::vector<Candidate> candidates;
  candidates.reserve(files.size());
  for (const auto &file : files) {
    if (interrupted)
      throw std::runtime_error("index interrupted");
    auto evidence = rank(search, file.path, file.content);
    if (semantic || evidence.score > 0)
      candidates.push_back({&file, evidence});
  }
  std::sort(candidates.begin(), candidates.end(),
            [](const Candidate &a, const Candidate &b) {
              return a.evidence.score != b.evidence.score
                         ? a.evidence.score > b.evidence.score
                         : a.file->path < b.file->path;
            });
  if (semantic) {
    std::string model = config.value("embedding_model", std::string());
    if (model.empty()) throw std::runtime_error("semantic search requires embedding_model");
    if (query.size() > 4096) throw std::runtime_error("semantic query exceeds 4096 bytes");
    // The semantic page is ordered independently of lexical score. Lexical
    // anchors remain available on every page, including late matching lines.
    if (config.contains("_semantic_offset") && (!config["_semantic_offset"].is_number_integer() || config["_semantic_offset"].get<long long>() < 0)) throw std::invalid_argument("invalid semantic offset");
    if (config.contains("semantic_page_size") && (!config["semantic_page_size"].is_number_integer() || config["semantic_page_size"].get<long long>() < 1 || config["semantic_page_size"].get<long long>() > 64)) throw std::invalid_argument("invalid semantic page size");
    size_t offset = config.value("_semantic_offset", size_t{0});
    if (offset > files.size()) throw std::invalid_argument("semantic offset exceeds indexed files");
    size_t page_size = config.value("semantic_page_size", size_t{48});
    size_t page_end = std::min(files.size(), offset + page_size);
    std::vector<const Candidate *> selected;
    std::set<std::string> selected_paths;
    for (const auto &c : candidates) {
      if (c.evidence.score <= 0 || selected.size() == 16) break;
      selected.push_back(&c); selected_paths.insert(c.file->path);
    }
    // File order is stable and independent of query. Callers can continue at
    // semantic_next_offset; each page is explicitly bounded and repeatable.
    std::map<std::string,const Candidate *> by_path;
    for (const auto &c : candidates) by_path[c.file->path] = &c;
    for (size_t i=offset; i<page_end; ++i)
      if (selected_paths.insert(files[i].path).second) selected.push_back(by_path.at(files[i].path));
    // Resolve only literal local dependencies already in the filtered index.
    // Ambiguous basenames are skipped instead of guessing a relationship.
    Json expansions=Json::array();
    static const std::regex include_line(R"re(^\s*#\s*include\s*"([^"\n]+)")re");
    static const std::regex import_line(R"re(^\s*(?:from|import)\s+([A-Za-z_][A-Za-z0-9_.]*))re");
    for (const auto &c : candidates) {
      if (c.evidence.score<=0 || expansions.size()>=16) break;
      size_t pos=0;
      while (pos<c.file->content.size() && expansions.size()<16) {
        auto end=c.file->content.find('\n',pos); if (end==std::string::npos) end=c.file->content.size();
        auto line=c.file->content.substr(pos,std::min<size_t>(end-pos,1024)); std::smatch match;
        std::string target;
        if (std::regex_search(line,match,include_line)) target=match[1].str();
        else if (std::regex_search(line,match,import_line)) {
          target=match[1].str(); std::replace(target.begin(),target.end(),'.','/'); target+=".py";
        }
        if (!target.empty()) {
          auto relative=(fs::path(c.file->path).parent_path()/target).lexically_normal().generic_string();
          const Candidate *dependency=nullptr;
          if (by_path.contains(relative)) dependency=by_path.at(relative);
          else if (by_path.contains(target)) dependency=by_path.at(target);
          if (dependency && selected_paths.insert(dependency->file->path).second) {
            selected.push_back(dependency);
            expansions.push_back({{"from",c.file->path},{"to",dependency->file->path}});
          }
        }
        pos=end+1;
      }
    }
    result["dependency_expansions"]=std::move(expansions);
    result["semantic_truncated"] = page_end < files.size();
    result["semantic_next_offset"] = page_end < files.size() ? Json(page_end) : Json(nullptr);
    result["semantic_offset"] = offset;
    if (!selected.empty()) {
      auto slash=model.find('/');
      std::string provider=model.substr(0,slash), endpoint;
      if (config.contains("providers") && config["providers"].is_object() &&
          config["providers"].contains(provider) && config["providers"][provider].is_object())
        endpoint=config["providers"][provider].value("base_url",std::string());
      struct Segment { const Candidate *candidate; Evidence evidence; const char *location; };
      std::vector<Segment> segments;
      Json texts=Json::array({safe_query});
      std::vector<std::string> paths={""};
      size_t outbound=safe_query.size();
      bool passage_truncated=false;
      auto add_segment = [&](const Candidate *c, Evidence evidence, const char *location) {
        auto text=passage(c->file->content,evidence,4096,false);
        if (texts.size() >= 129 || outbound + text.size() > 524288) { passage_truncated=true; return; }
        outbound += text.size(); paths.push_back(c->file->path); texts.push_back(std::move(text));
        segments.push_back({c,evidence,location});
      };
      // Always include one passage per selected file before optional symbols.
      for (auto *c : selected) add_segment(c,c->evidence,c->evidence.line ? "passage" : "document");
      for (auto *c : selected) {
        if (c->file->language == "Other" || c->file->language == "Markdown" || c->file->language == "JSON" || c->file->language == "HTML" || c->file->language == "CSS" || c->file->language == "SQL") continue;
        size_t pos=0, line=1, found=0;
        while (pos<c->file->content.size() && found<8) {
          auto end=c->file->content.find('\n',pos);
          if (end==std::string::npos) end=c->file->content.size();
          auto text=std::string_view(c->file->content).substr(pos,end-pos);
          auto first=text.find_first_not_of(" \t");
          auto t=first==std::string_view::npos ? std::string_view{} : text.substr(first);
          bool symbol=t.starts_with("def ") || t.starts_with("async def ") || t.starts_with("class ") || t.starts_with("fn ") || t.starts_with("pub fn ") || t.starts_with("func ") || t.starts_with("function ") || t.starts_with("export function ") ||
             (t.find('(')!=std::string_view::npos && t.find(')')!=std::string_view::npos && t.find('{')!=std::string_view::npos && !t.starts_with("if ") && !t.starts_with("for ") && !t.starts_with("while ") && !t.starts_with("switch "));
          if (symbol && pos != c->evidence.offset) { Evidence e; e.line=line; e.offset=pos; e.anchor=pos; add_segment(c,e,"symbol"); ++found; }
          pos=end+1; ++line;
        }
        if (found==8 && pos<c->file->content.size()) passage_truncated=true;
      }
      result["semantic_passages_truncated"]=passage_truncated;
      Json vectors=Json::array(); for (size_t i=0;i<texts.size();++i) vectors.push_back(nullptr);
      Json missing=Json::array();
      std::map<std::string,size_t> slots;
      std::vector<std::pair<size_t,size_t>> missing_indices;
      std::vector<size_t> hit_indices;
      Stmt get(db,"SELECT vector FROM embeddings WHERE path=? AND model=? AND endpoint=? AND text=?");
      for (size_t i=0;i<texts.size();++i) {
        get.text(1,paths[i]); get.text(2,model); get.text(3,endpoint); get.text(4,texts[i].get<std::string>());
        if (get.step()==SQLITE_ROW) { auto v=Json::parse(col(get.p,0)); vector_of(v); vectors[i]=v; hit_indices.push_back(i); }
        else {
          auto [slot,inserted]=slots.try_emplace(texts[i].get_ref<const std::string &>(),missing.size());
          if (inserted) missing.push_back(texts[i]);
          missing_indices.emplace_back(i,slot->second);
        }
        get.reset();
      }
      if (!missing.empty()) {
        Json fresh=embed(config,model,missing);
        if (!fresh.is_array() || fresh.size()!=missing.size()) throw std::runtime_error("embedding response count mismatch");
        for (const auto &v : fresh) vector_of(v);
        for (auto [i,slot] : missing_indices) vectors[i]=fresh[slot];
      }
      std::set<size_t> refreshed;
      for (auto [i, _] : missing_indices)
        refreshed.insert(i);
      auto mark_refreshed = [&](size_t idx) {
        if (refreshed.insert(idx).second)
          missing_indices.emplace_back(idx, 0);
      };
      auto q=vector_of(vectors[0]);
      std::vector<size_t> mismatched;
      for (size_t i=1;i<vectors.size();++i) {
        if (vector_of(vectors[i]).size()!=q.size()) mismatched.push_back(i);
      }
      if (!mismatched.empty()) {
        const size_t doc_dim = vector_of(vectors[mismatched[0]]).size();
        bool uniform_docs =
            !refreshed.contains(0) && mismatched.size() == vectors.size() - 1;
        if (uniform_docs) {
          for (size_t i : mismatched) {
            if (vector_of(vectors[i]).size() != doc_dim) {
              uniform_docs = false;
              break;
            }
          }
        }
        if (uniform_docs) {
          Json fresh_q=embed(config,model,Json::array({texts[0]}));
          if (!fresh_q.is_array() || fresh_q.size()!=1) throw std::runtime_error("embedding response count mismatch");
          q=vector_of(fresh_q[0]);
          vectors[0]=fresh_q[0];
          mark_refreshed(0);
          mismatched.clear();
          for (size_t i=1;i<vectors.size();++i)
            if (vector_of(vectors[i]).size()!=q.size()) mismatched.push_back(i);
        }
        if (!mismatched.empty()) {
          Json re_texts=Json::array();
          for (auto i : mismatched) re_texts.push_back(texts[i]);
          Json fresh=embed(config,model,re_texts);
          if (!fresh.is_array() || fresh.size()!=re_texts.size()) throw std::runtime_error("embedding response count mismatch");
          bool query_stale=false;
          for (size_t k=0;k<mismatched.size();++k) {
            auto vec=vector_of(fresh[k]);
            auto idx=mismatched[k];
            vectors[idx]=fresh[k];
            mark_refreshed(idx);
            if (vec.size()!=q.size()) query_stale=true;
          }
          if (query_stale && !refreshed.contains(0)) {
            Json fresh_q=embed(config,model,Json::array({texts[0]}));
            if (!fresh_q.is_array() || fresh_q.size()!=1) throw std::runtime_error("embedding response count mismatch");
            q=vector_of(fresh_q[0]);
            vectors[0]=fresh_q[0];
            mark_refreshed(0);
            std::vector<size_t> still_bad;
            for (size_t i=1;i<vectors.size();++i)
              if (vector_of(vectors[i]).size()!=q.size()) still_bad.push_back(i);
            if (!still_bad.empty()) {
              Json re_doc=Json::array();
              for (auto i : still_bad) re_doc.push_back(texts[i]);
              Json fresh_doc=embed(config,model,re_doc);
              if (!fresh_doc.is_array() || fresh_doc.size()!=re_doc.size()) throw std::runtime_error("embedding response count mismatch");
              for (size_t k=0;k<still_bad.size();++k) {
                vector_of(fresh_doc[k]);
                vectors[still_bad[k]]=fresh_doc[k];
                mark_refreshed(still_bad[k]);
              }
            }
          }
        }
      }
      hit_indices.erase(
          std::remove_if(hit_indices.begin(), hit_indices.end(),
                         [&](size_t i) { return refreshed.contains(i); }),
          hit_indices.end());
      // Deduplicate per file using its strongest semantic passage, preserving
      // the supporting location rather than attributing a document score to a line.
      std::map<std::string,Hit> best;
      for (size_t i=0;i<segments.size();++i) {
        const auto &segment=segments[i]; const auto &c=*segment.candidate;
        double similarity=cosine(q,vector_of(vectors[i+1]));
        Hit hit={c.file->path,passage(c.file->content,segment.evidence,240,segment.evidence.line!=0),segment.evidence.line,segment.location,similarity,c.evidence.score,similarity};
        auto it=best.find(hit.path);
        if (it==best.end() || similarity>it->second.semantic_score) best.insert_or_assign(hit.path,std::move(hit));
      }
      if (!refreshed.empty() || !hit_indices.empty()) {
        db.exec("BEGIN IMMEDIATE");
        try {
          const auto stamp_now = now();
          if (!hit_indices.empty()) {
            Stmt touch(db,"UPDATE embeddings SET used=? WHERE path=? AND model=? AND endpoint=? AND text=?");
            for (auto i : hit_indices) {
              touch.integer(1,stamp_now); touch.text(2,paths[i]); touch.text(3,model); touch.text(4,endpoint); touch.text(5,texts[i].get<std::string>()); touch.step(); touch.reset();
            }
          }
          if (!refreshed.empty()) {
            Stmt put(db,"INSERT OR REPLACE INTO embeddings(path,model,endpoint,text,vector,used) SELECT ?,?,?,?,?,? WHERE ?='' OR EXISTS (SELECT 1 FROM files WHERE path=? AND content=?)");
            for (size_t i : refreshed) {
              put.text(1,paths[i]); put.text(2,model); put.text(3,endpoint); put.text(4,texts[i].get<std::string>()); put.text(5,vectors[i].dump()); put.integer(6,stamp_now); put.text(7,paths[i]); put.text(8,paths[i]); put.text(9,i ? segments[i-1].candidate->file->content : ""); put.step(); put.reset();
            }
            db.exec("DELETE FROM embeddings WHERE path='' AND rowid NOT IN (SELECT rowid FROM embeddings WHERE path='' ORDER BY used DESC, rowid DESC LIMIT 64)");
            db.exec("DELETE FROM embeddings WHERE path<>'' AND rowid NOT IN (SELECT rowid FROM embeddings WHERE path<>'' ORDER BY used DESC, rowid DESC LIMIT 512)");
          }
          db.exec("COMMIT");
        } catch (...) { try { db.exec("ROLLBACK"); } catch (...) {} throw; }
      }
      std::vector<Hit> dense; for (auto &[_,hit] : best) dense.push_back(std::move(hit));
      std::sort(dense.begin(),dense.end(),[](const Hit &a,const Hit &b){return a.semantic_score!=b.semantic_score ? a.semantic_score>b.semantic_score : a.path<b.path;});
      std::map<std::string,Hit> fused;
      for (size_t i=0;i<dense.size();++i) {
        auto hit=dense[i]; hit.semantic_rank=i+1; hit.score=1.0/(60.0+i+1); fused.emplace(hit.path,std::move(hit));
      }
      size_t rank=0;
      for (const auto &c : candidates) {
        if (c.evidence.score<=0) break;
        ++rank;
        auto it=fused.find(c.file->path);
        if (it==fused.end()) {
          const auto &e=c.evidence;
          Hit hit={c.file->path,e.line ? passage(c.file->content,e,240,true) : "",e.line,e.line ? "match" : "path",0,e.score};
          it=fused.emplace(hit.path,std::move(hit)).first;
        }
        it->second.lexical_rank=rank; it->second.score+=1.0/(60.0+rank);
      }
      for (auto &[_,hit] : fused) hits.push_back(std::move(hit));
    }
  } else {
    for (auto &c : candidates) {
      const auto &evidence = c.evidence;
      hits.push_back(
          {c.file->path,
           evidence.line ? passage(c.file->content, evidence, 240, true) : "",
           evidence.line, evidence.line ? "match" : "path", evidence.score,
           evidence.score});
    }
  }
  std::sort(hits.begin(), hits.end(), [](const Hit &a, const Hit &b) {
    if (a.score != b.score)
      return a.score > b.score;
    if (a.lexical_score != b.lexical_score)
      return a.lexical_score > b.lexical_score;
    return a.path < b.path;
  });
  result["results"] = Json::array();
  for (size_t i = 0; i < hits.size() && i < static_cast<size_t>(limit); ++i)
    result["results"].push_back(
        {{"path", hits[i].path},
         {"line", hits[i].line ? Json(hits[i].line) : Json(nullptr)},
         {"location", hits[i].location},
         {"snippet", hits[i].snippet},
         {"score", hits[i].score}});
  if (semantic) for (size_t i=0; i<result["results"].size(); ++i) {
    result["results"][i]["lexical_rank"] = hits[i].lexical_rank ? Json(hits[i].lexical_rank) : Json(nullptr);
    result["results"][i]["semantic_rank"] = hits[i].semantic_rank ? Json(hits[i].semantic_rank) : Json(nullptr);
  }
  return result;
}
} // namespace mk
