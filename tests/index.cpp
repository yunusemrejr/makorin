#include "index.hpp"
#include "runtime.hpp"
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <future>
#include <latch>
#include <stdexcept>
#include <string>
#include <sys/stat.h>
#include <tuple>
#include <unistd.h>
#ifdef MK_INDEX_MOCK_EMBED
#include <sqlite3.h>
#endif

#ifdef MK_INDEX_MOCK_EMBED
static int embedding_calls = 0;
static std::size_t embedding_batch = 0;
static mk::Json embedding_texts;
static bool semantic_fixture = false;
static int embedding_dim = 2;
namespace mk {
Json embed(const Json &, const std::string &, const Json &texts) {
  ++embedding_calls;
  embedding_batch = texts.size();
  embedding_texts = texts;
  Json result = Json::array();
  for (std::size_t i = 0; i < texts.size(); ++i) {
    const auto text = texts[i].get<std::string>();
    if (embedding_dim == 3) {
      result.push_back(Json::array({1.0, 0.0, 0.0}));
    } else if (semantic_fixture)
      result.push_back(text == "nebula" || text == "meaning only" ||
                               text.starts_with("int luminous") ||
                               text.find("semantic-target") != std::string::npos
                           ? Json::array({1.0,0.0}) : Json::array({0.0,1.0}));
    else result.push_back({1.0, 0.0});
  }
  return result;
}
} // namespace mk
#endif

namespace {
void require(bool value, const char *message) {
  if (!value)
    throw std::runtime_error(message);
}
struct TempDir {
  std::filesystem::path path;
  TempDir() {
    std::string name =
        (std::filesystem::temp_directory_path() / "makorin-index-XXXXXX")
            .string();
    if (!mkdtemp(name.data()))
      throw std::runtime_error("mkdtemp failed");
    path = name;
  }
  ~TempDir() {
    std::error_code ec;
    std::filesystem::remove_all(path, ec);
  }
};
void write(const std::filesystem::path &p, const std::string &s) {
  std::ofstream f(p);
  f << s;
  if (!f)
    throw std::runtime_error("test write failed");
}
} // namespace
void test_index() {
  TempDir tmp;
  auto root = tmp.path / "repo", state = tmp.path / "state";
  std::filesystem::create_directories(root);
  auto init = mk::run({"git", "init", "-q", root.string()}, "", 10, 4096);
  require(init.code == 0, "git init failed");
  write(root / ".gitignore", "ignored.txt\n");
  write(root / "alpha.cpp", "int searchable = 1;\n");
  write(root / "ignored.txt", "searchable ignored\n");
  write(root / ".env", "searchable secret\n");
  auto map = mk::index(mk::Json::object(), root, state, "", 10, false);
  require(map["indexed_files"] == 2, "incorrect eligible file count");
  auto first =
      mk::index(mk::Json::object(), root, state, "SEARCHABLE", 10, false);
  require(first["results"].size() == 1 &&
              first["results"][0]["path"] == "alpha.cpp",
          "search or exclusions failed");
  write(root / "alpha.cpp", "new content\n");
  write(root / "beta.cpp", "searchable moved\n");
  std::filesystem::remove(root / "alpha.cpp");
  auto changed =
      mk::index(mk::Json::object(), root, state, "searchable", 10, false);
  require(changed["results"].size() == 1 &&
              changed["results"][0]["path"] == "beta.cpp",
          "incremental reconciliation failed");
  write(root / "beta.cpp", "-----BEGIN PRIVATE KEY-----\nsearchable\n");
  auto secret =
      mk::index(mk::Json::object(), root, state, "searchable", 10, false);
  require(secret["results"].empty(), "private key remained searchable");
  auto nonrepo = tmp.path / "plain";
  std::filesystem::create_directories(nonrepo);
  write(nonrepo / ".gitignore", "skip.txt\n");
  write(nonrepo / "skip.txt", "unwanted marker\n");
  write(nonrepo / "keep.txt", "running marker\n");
  auto plain =
      mk::index(mk::Json::object(), nonrepo, state, "running", 10, false);
  require(plain["results"].size() == 1 &&
              plain["results"][0]["path"] == "keep.txt",
          "non-Git ignore handling failed");
  auto stems = mk::index(mk::Json::object(), nonrepo, state, "runs", 10, false);
  require(stems["results"].empty(), "unexpected stem match");
  auto private_root = tmp.path / "privacy";
  std::filesystem::create_directories(private_root);
  for (const auto &path :
       {".codex/file", ".gemini/file", ".pi/file", ".ogpi/file", ".config/file",
        ".local/state/file", ".ssh/file"}) {
    auto file = private_root / path;
    std::filesystem::create_directories(file.parent_path());
    write(file, "needle");
  }
  write(private_root / "auth.json", "needle");
  write(private_root / ".npmrc", "needle");
  write(private_root / "auth.cpp", "needle");
  write(private_root / "invalid.txt", std::string("needle\xff", 7));
  std::filesystem::create_symlink("auth.cpp", private_root / "alias.cpp");
  std::filesystem::create_hard_link(private_root / "auth.cpp",
                                    private_root / "hard.cpp");
  auto excluded =
      mk::index(mk::Json::object(), private_root, state, "needle", 10, false);
  require(excluded["results"].empty(),
          "protected, invalid, symlink or hardlink indexed");
  std::filesystem::remove(private_root / "hard.cpp");
  auto allowed =
      mk::index(mk::Json::object(), private_root, state, "needle", 10, false);
  require(allowed["results"].size() == 1 &&
              allowed["results"][0]["path"] == "auth.cpp",
          "ordinary auth source excluded");
  // Matching the scope literally must not expand pathspec metacharacters.
  for (auto folder : {"module[1]", "module1"}) {
    std::filesystem::create_directory(root / folder);
    write(root / folder / "source.cpp", "scopedhit");
  }
  auto scoped = mk::index(mk::Json::object(), root, state, "scopedhit", 10,
                          false, "module[1]");
  require(scoped["indexed_files"] == 1 && scoped["results"].size() == 1 &&
              scoped["results"][0]["path"] == "module[1]/source.cpp",
          "search scope expanded as pattern or lost relative path");
  for (auto scope : {"../plain", "/tmp", "a/../b", ".config", ".git"}) {
    bool rejected = false;
    try {
      mk::index(mk::Json::object(), root, state, "", 10, false, scope);
    } catch (const std::invalid_argument &) {
      rejected = true;
    }
    require(rejected, "invalid scope accepted");
  }
  auto wide = tmp.path / "wide";
  std::filesystem::create_directories(wide / "z");
  std::filesystem::create_directory(wide / "a");
  for (int i = 0; i < 5001; ++i)
    write(wide / "a" / std::to_string(i), "x");
  write(wide / "z" / "last", "telescope");
  auto inventory = mk::index(mk::Json::object(), wide, state, "", 10, false);
  require(inventory.at("truncated") == true &&
              inventory.at("folders").at("z") == 1 &&
              inventory.at("indexed_files") == 5000,
          "large folder map lost late subtree");
  auto late =
      mk::index(mk::Json::object(), wide, state, "telescope", 10, false, "z");
  require(late.at("results").at(0).at("path") == "z/last" &&
              late.at("truncated") == false,
          "scoped search could not recover past cutoff");
  auto deep = wide / "b";
  for (int i = 0; i < 10; ++i)
    deep /= std::string(220, 'd');
  std::filesystem::create_directories(deep);
  // Git repeats the long parent path per entry. Keep tiny files and prove
  // that an unfiltered listing cannot reach z, even before content indexing.
  for (int i = 0; i < 3900; ++i)
    write(deep / std::to_string(i), "");
  auto overflow = mk::index(mk::Json::object(), wide, state, "", 10, false);
  require(overflow.at("truncated") && !overflow.at("folders").contains("z"),
          "fixture must overflow the Git listing limit");
  auto beyond =
      mk::index(mk::Json::object(), wide, state, "telescope", 10, false, "z/");
  require(beyond.at("results").at(0).at("path") == "z/last",
          "directory filter applied after Git listing cap");
  std::filesystem::create_directories(root / "lib" / "docs");
  write(root / "lib/docs/file.md", "scopedhit");
  write(root / "lib/docs/guide.md", "scopedhit");
  std::latch ready(2);
  auto compete = [&](std::string scope, std::string prefix, std::string lang,
                     int n) {
    ready.arrive_and_wait();
    for (int i = 0; i < 5; ++i) {
      auto r = mk::index(mk::Json::object(), root, state, "scopedhit", 10,
                         false, scope);
      require(r.at("indexed_files") == n && r.at("languages").at(lang) == n &&
                  r.at("results").size() == static_cast<size_t>(n),
              "scope lost its transaction");
      for (const auto &hit : r.at("results"))
        require(hit.at("path").get<std::string>().starts_with(prefix),
                "scope crossed concurrent index");
    }
  };
  auto left = std::async(std::launch::async, compete, "lib//docs/", "lib/docs/",
                         "Markdown", 2);
  compete("module1", "module1/", "C++", 1);
  left.get();
  auto cold_state = tmp.path / "cold-state";
  std::latch cold_ready(2);
  auto cold = [&](const std::string &scope, int count) {
    cold_ready.arrive_and_wait();
    auto result = mk::index(mk::Json::object(), root, cold_state, "scopedhit",
                            10, false, scope);
    require(result.at("indexed_files") == count &&
                result.at("results").size() == static_cast<size_t>(count),
            "concurrent cold index setup lost a scope");
  };
  auto first_open = std::async(std::launch::async, cold, "lib/docs", 2);
  cold("module1", 1);
  first_open.get();
  {
    struct stat dir_st{};
    require(::stat(cold_state.c_str(), &dir_st) == 0 &&
                (dir_st.st_mode & 077) == 0,
            "index state directory is not private (0700)");
    bool saw_db = false;
    for (const auto &e : std::filesystem::directory_iterator(cold_state)) {
      if (e.path().extension() == ".sqlite3") {
        struct stat db_st{};
        require(::stat(e.path().c_str(), &db_st) == 0 &&
                    (db_st.st_mode & 077) == 0,
                "index sqlite database is not private (0600)");
        saw_db = true;
      }
    }
    require(saw_db, "missing index sqlite database in cold_state");
  }
  auto corpus = tmp.path / "retrieval";
  std::filesystem::create_directories(corpus / "guide");
  std::filesystem::create_directories(corpus / "archive");
  write(corpus / "dotless.txt", "intro\nIŞIK giriş\n");
  write(corpus / "dotted.txt", "İZMİR gösterge\n");
  write(corpus / "wrong.txt", "İŞİK ızmır\n");
  write(corpus / "tokyo.txt", "intro\n地下鉄新東京駅前で待つ\n");
  write(corpus / "guide" / "manual.md",
        "recovery\nsummary\nUse recovery_status to check recovery status.\n");
  write(corpus / "archive" / "manual.md", "Recovery notes\nStatus checklist\n");
  write(corpus / "accents.txt", "cafe\xcc\x81\n");
  std::string padding;
  for (int i = 0; i < 900; ++i)
    padding += "unrelated heading\n";
  const auto late_path = corpus / "late.txt";
  const auto late_prefix = padding + std::string(5500, ' ') + "needle ";
  write(late_path, late_prefix + "first\n");
  auto lexical = [&](const std::string &q) {
    return mk::index(mk::Json::object(), corpus, state, q, 5, false)
        .at("results");
  };
  for (const auto &[query, path, line, match] :
       std::vector<std::tuple<std::string, std::string, int, std::string>>{
           {"ışık", "dotless.txt", 2, "IŞIK"},
           {"izmir", "dotted.txt", 1, "İZMİR"},
           {"東京", "tokyo.txt", 2, "東京"},
           {"recovery_status", "guide/manual.md", 3, "recovery_status"},
           {"café", "accents.txt", 1, "cafe"},
           {"needle", "late.txt", 901, "needle"}}) {
    auto hits = lexical(query);
    require(hits.size() == 1 && hits[0]["path"] == path &&
                hits[0]["line"] == line && hits[0]["location"] == "match" &&
                hits[0]["snippet"].get<std::string>().find(match) !=
                    std::string::npos,
            "fixed-corpus path, passage or line mismatch");
  }
  auto linked = lexical("recovery, status!");
  require(linked.size() == 2 && linked[0]["path"] == "guide/manual.md" &&
              linked[0]["line"] == 3 &&
              linked[1]["path"] == "archive/manual.md",
          "word co-occurrence did not outrank scattered matches");
  // Unicode Turkic folding on ASCII-folded words must stem consistently.
  write(corpus / "turkic_stem.txt", "importing modules\n");
  write(corpus / "turkic_upper.txt", "\xc4\xb0mporting modules\n");
  auto q_turkic = lexical("\xc4\xb0mporting");
  require(q_turkic.size() == 2,
          "Turkish dotted-I query did not match ASCII importing");
  auto q_ascii = lexical("importing");
  require(q_ascii.size() == 2,
          "ASCII importing query did not match Turkish dotted-I İmporting");
  write(corpus / "turkic_dotless.txt", "IMPORTING modules\n");
  auto q_dotless = lexical("\xc4\xb0mporting");
  require(q_dotless.size() == 2,
          "Turkish dotted-I query wrongly matched dotless IMPORTING");
  auto names = lexical("manual");
  require(names.size() == 2 && names[0]["location"] == "path" &&
              names[0]["line"].is_null(),
          "path match claimed a source line");
  require(lexical("no_matching_veggie").empty(),
          "no-hit lexical search returned matches");
  const auto original_time = std::filesystem::last_write_time(late_path);
  write(late_path, late_prefix + "other\n");
  std::filesystem::last_write_time(late_path, original_time);
  require(lexical("needle")[0]["snippet"].get<std::string>().ends_with("other"),
          "same-size edit with restored mtime returned stale content");
  write(corpus / ".gitignore", "late.txt\n");
  require(lexical("needle").empty(),
          "new ignore rule left the source searchable");
  std::filesystem::remove(corpus / ".gitignore");
  require(lexical("needle").size() == 1,
          "removed ignore rule did not restore the source");
  bool threw = false;
  try {
    mk::index(mk::Json::object(), root, state, "x", 10, true);
  } catch (const std::exception &) {
    threw = true;
  }
  require(threw, "semantic search must require a model");
#ifdef MK_INDEX_MOCK_EMBED
  mk::Json cfg = {{"embedding_model", "mock/model"}};
  mk::index(cfg, nonrepo, state, "running", 10, true);
  require(embedding_calls == 1 && embedding_batch == 3,
          "first embedding batch");
  mk::index(cfg, nonrepo, state, "running", 10, true);
  require(embedding_calls == 1, "cached embeddings should be reused");
  write(nonrepo / "keep.txt", "running changed\n");
  mk::index(cfg, nonrepo, state, "running", 10, true);
  require(embedding_calls == 2 && embedding_batch == 1,
          "changed file cache invalidation");
  auto clean = tmp.path / "redaction";
  std::filesystem::create_directories(clean);
  const std::string test_token = "ghp_abcdefghijklmnopqrstuvwx";
  write(clean / "code.txt", std::string(4095, 'a') + "é " + test_token);
  write(clean / "other.txt", std::string("source ") + test_token);
  write(clean / "boundary.txt", std::string(4095, 'a') + "é");
  mk::index(cfg, clean, state, std::string("find ") + test_token, 10, true);
  auto sent = embedding_texts.dump();
  require(sent.find(test_token) == std::string::npos &&
              sent.find("[redacted]") != std::string::npos,
          "embedding query or source not redacted");
  require(embedding_texts.back().get<std::string>().size() == 4095,
          "UTF-8 excerpt boundary split");
  require(std::count_if(embedding_texts.begin() + 1, embedding_texts.end(),
                        [](const auto &text) {
                          return text.template get<std::string>().find(
                                     "[redacted]") != std::string::npos;
                        }) == 2,
          "source content was not redacted before embedding");
  for (const auto &entry : std::filesystem::directory_iterator(state))
    if (entry.path().extension() == ".sqlite3") {
      std::ifstream f(entry.path(), std::ios::binary);
      std::string bytes((std::istreambuf_iterator<char>(f)), {});
      require(bytes.find(test_token) == std::string::npos,
              "test_token persisted in database");
    }
  embedding_calls = 2;
  cfg["embedding_model"] = "mock/other";
  mk::index(cfg, nonrepo, state, "running", 10, true);
  require(embedding_calls == 3 && embedding_batch == 3,
          "model cache isolation");
  cfg["providers"]["mock"]["base_url"] = "http://127.0.0.1:1";
  mk::index(cfg, nonrepo, state, "running", 10, true);
  require(embedding_calls == 4 && embedding_batch == 3,
          "endpoint cache isolation");
  mk::index(cfg, corpus, state, "\xe3\x80\x80", 5, true);
  require(embedding_calls == 4,
          "whitespace query contacted embedding provider");
  auto semantic = [&](const std::string &query) {
    return mk::index(cfg, corpus, state, query, 100, true);
  };
  auto late_result = semantic("needle");
  require(embedding_calls == 5 && embedding_texts[1].get<std::string>().find(
                                      "needle other") != std::string::npos,
          "late matching passage was omitted from outbound embedding text");
  for (const auto &hit : late_result["results"]) {
    if (hit["path"] == "late.txt")
      require(hit["location"] == "passage" && hit["line"] == 901 &&
                  hit["snippet"].get<std::string>().ends_with("needle other"),
              "semantic passage did not identify the supporting line");
    else
      require(hit["location"] == "document" && hit["line"].is_null(),
              "document-level similarity claimed a supporting line");
  }
  require(semantic("needle") == late_result && embedding_calls == 5,
          "identical warm semantic search incurred new work");
  write(late_path, late_prefix + "edited\n");
  semantic("needle");
  require(embedding_calls == 6 && embedding_batch == 1 &&
              embedding_texts[0].get<std::string>().find("needle edited") !=
                  std::string::npos,
          "edit beyond old excerpt prefix did not refresh the relevant vector");
  for (int i = 0; i < 20; ++i)
    write(corpus / ("extra-" + std::to_string(i) + ".txt"), "padding only");
  auto japanese = semantic("東京");
  require(embedding_calls == 7 && japanese["semantic_truncated"] == false &&
              japanese["results"][0]["path"] == "tokyo.txt" &&
              japanese["results"].size() == japanese["indexed_files"] &&
              embedding_texts[0] == "東京" &&
              embedding_texts[1].get<std::string>().find("東京") !=
                  std::string::npos &&
              std::all_of(embedding_texts.begin() + 1, embedding_texts.end(),
                          [](const auto &x) {
                            return x.is_string() &&
                                   x.template get<std::string>().size() <= 4096;
                          }),
          "Japanese semantic search lost supporting passage or exceeded "
          "outbound limits");
  auto twins = tmp.path / "twins";
  std::filesystem::create_directory(twins);
  for (auto path : {"one.txt", "two.txt"})
    write(twins / path, "shared passage");
  auto lookup = [&] {
    return mk::index(cfg, twins, state, "shared", 10, true);
  };
  auto paired = lookup();
  require(embedding_calls == 8 && embedding_batch == 2 &&
              paired["results"].size() == 2 &&
              paired["results"][0]["path"] != paired["results"][1]["path"],
          "identical passages should share one embedding and retain both hits");
  require(paired == lookup() && embedding_calls == 8,
          "shared passage was not cached for both paths");
  auto hybrid = tmp.path / "hybrid";
  std::filesystem::create_directory(hybrid);
  for (int i=0; i<20; ++i)
    write(hybrid / ("decoy-" + std::to_string(i) + ".txt"), "nebula lexical decoy");
  write(hybrid / "semantic-result.txt", "semantic-target related concept");
  semantic_fixture = true;
  auto mixed = mk::index(cfg, hybrid, state, "nebula", 100, true);
  require(std::any_of(mixed["results"].begin(), mixed["results"].end(), [](const auto &hit) {
    return hit["path"] == "semantic-result.txt" && hit["lexical_rank"].is_null() && hit["semantic_rank"] == 1;
  }), "semantic-only candidate lost behind more than 16 lexical matches");
  auto zero = mk::index(cfg, hybrid, state, "meaning only", 100, true);
  require(!zero["results"].empty() && zero["results"][0]["path"] == "semantic-result.txt" &&
          zero["results"][0]["lexical_rank"].is_null(), "semantic retrieval requires a lexical match");
  auto symbol = tmp.path / "symbol";
  std::filesystem::create_directory(symbol);
  write(symbol / "module.cpp", "// file heading\nint luminous() { return 1; }\n");
  auto symbol_result = mk::index(cfg, symbol, state, "meaning only", 10, true);
  require(symbol_result["results"][0]["location"] == "symbol" &&
          symbol_result["results"][0]["line"] == 2, "symbol passage not identified");
  auto pages = tmp.path / "pages";
  std::filesystem::create_directories(pages);
  write(pages / "one.txt", "filler one");
  write(pages / "two.txt", "semantic-target");
  auto paged_cfg = cfg; paged_cfg["semantic_page_size"] = 1;
  auto page_first = mk::index(paged_cfg,pages,state,"meaning only",10,true);
  require(page_first["semantic_next_offset"] == 1 && page_first["semantic_truncated"] == true, "semantic page cursor missing");
  paged_cfg["_semantic_offset"] = page_first["semantic_next_offset"];
  auto second = mk::index(paged_cfg,pages,state,"meaning only",10,true);
  require(second["results"].size() == 1 && second["results"][0]["path"] == "two.txt" &&
          second["semantic_next_offset"].is_null(), "semantic pagination omitted later file");
  auto deps = tmp.path / "dependencies";
  std::filesystem::create_directories(deps / "src");
  write(deps / "src/a.cpp", "#include \"z.h\"\nint nebula() { return 1; }\n");
  write(deps / "src/z.h", "semantic-target\n");
  auto dep_cfg=cfg; dep_cfg["semantic_page_size"]=1;
  auto expanded=mk::index(dep_cfg,deps,state,"nebula",10,true);
  require(expanded["dependency_expansions"].size()==1, "dependency expansion not recorded");
  require(std::any_of(expanded["results"].begin(),expanded["results"].end(),[](const auto &hit){ return hit["path"]=="src/z.h"; }), "local dependency omitted");
  // Warm semantic cache hits must refresh LRU `used` timestamps in SQLite.
  {
    auto lru_dir = tmp.path / "lru_hit";
    auto lru_state = tmp.path / "lru_state";
    std::filesystem::create_directories(lru_dir);
    std::filesystem::create_directories(lru_state);
    write(lru_dir / "hot.txt", "semantic-target hot entry\n");
    int before_calls = embedding_calls;
    (void)mk::index(cfg, lru_dir, lru_state, "meaning only", 5, true);
    require(embedding_calls == before_calls + 1, "expected initial embed call");
    std::filesystem::path db_path;
    for (const auto &e : std::filesystem::directory_iterator(lru_state))
      if (e.path().extension() == ".sqlite3")
        db_path = e.path();
    require(!db_path.empty(), "missing index sqlite db");
    sqlite3 *db = nullptr;
    require(sqlite3_open(db_path.c_str(), &db) == SQLITE_OK, "sqlite3_open failed");
    require(sqlite3_exec(db, "UPDATE embeddings SET used = 1;", nullptr, nullptr, nullptr) == SQLITE_OK,
            "failed to backdate embeddings.used");
    sqlite3_close(db);
    (void)mk::index(cfg, lru_dir, lru_state, "meaning only", 5, true);
    require(embedding_calls == before_calls + 1, "warm hit unexpectedly re-embedded");
    require(sqlite3_open(db_path.c_str(), &db) == SQLITE_OK, "sqlite3_open reopen failed");
    sqlite3_stmt *st = nullptr;
    require(sqlite3_prepare_v2(db, "SELECT MIN(used) FROM embeddings;", -1, &st, nullptr) == SQLITE_OK &&
                sqlite3_step(st) == SQLITE_ROW,
            "failed to query embeddings.used");
    long long min_used = sqlite3_column_int64(st, 0);
    sqlite3_finalize(st);
    sqlite3_close(db);
    require(min_used > 1, "warm semantic cache hit did not refresh LRU used timestamp");
  }
  // Stale cached query vector dim vs uniform cached doc dims: 1 re-embed call.
  {
    auto stale_dir = tmp.path / "stale_q";
    auto stale_state = tmp.path / "stale_q_state";
    std::filesystem::create_directories(stale_dir);
    std::filesystem::create_directories(stale_state);
    write(stale_dir / "a.txt", "alpha doc\n");
    write(stale_dir / "b.txt", "beta doc\n");
    embedding_dim = 3;
    int before = embedding_calls;
    (void)mk::index(cfg, stale_dir, stale_state, "stale query", 5, true);
    require(embedding_calls == before + 1, "initial 3-dim embed failed");
    std::filesystem::path db_path;
    for (const auto &e : std::filesystem::directory_iterator(stale_state))
      if (e.path().extension() == ".sqlite3")
        db_path = e.path();
    sqlite3 *db = nullptr;
    require(sqlite3_open(db_path.c_str(), &db) == SQLITE_OK,
            "sqlite3_open failed");
    require(sqlite3_exec(db,
                         "UPDATE embeddings SET vector='[1.0,0.0]' WHERE path='';",
                         nullptr, nullptr, nullptr) == SQLITE_OK,
            "failed to corrupt cached query dim");
    sqlite3_close(db);
    before = embedding_calls;
    auto fixed = mk::index(cfg, stale_dir, stale_state, "stale query", 5, true);
    require(embedding_calls == before + 1 && embedding_batch == 1 &&
                embedding_texts[0] == "stale query" &&
                fixed["results"].size() == 2,
            "stale query dim did not re-embed query first in 1 call");
    // Corrupt JSON in a cached embedding row must be treated as a cache miss.
    require(sqlite3_open(db_path.c_str(), &db) == SQLITE_OK,
            "sqlite3_open failed");
    require(sqlite3_exec(db,
                         "UPDATE embeddings SET vector='not-json' WHERE path='';",
                         nullptr, nullptr, nullptr) == SQLITE_OK,
            "failed to corrupt cached embedding JSON");
    sqlite3_close(db);
    before = embedding_calls;
    auto recovered =
        mk::index(cfg, stale_dir, stale_state, "stale query", 5, true);
    embedding_dim = 2;
    require(embedding_calls == before + 1 && recovered["results"].size() == 2,
            "corrupt cached embedding JSON was not treated as cache miss");
  }
  semantic_fixture=false;
#endif
  // Truncated UTF-8 passage boundary must not read out of bounds.
  auto utf8_dir = tmp.path / "utf8";
  std::filesystem::create_directories(utf8_dir);
  write(utf8_dir / "chars.txt", std::string(200, 'a') + "éééé target\n");
  auto utf8_res =
      mk::index(mk::Json::object(), utf8_dir, state, "target", 5, false);
  require(utf8_res["results"].size() == 1, "utf8 passage lookup failed");
}
#ifdef MK_INDEX_MOCK_EMBED
int main() { test_index(); }
#endif
