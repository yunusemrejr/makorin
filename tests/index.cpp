#include "index.hpp"
#include "runtime.hpp"
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
#include <unistd.h>

#ifdef MK_INDEX_MOCK_EMBED
static int embedding_calls = 0;
static std::size_t embedding_batch = 0;
static mk::Json embedding_texts;
namespace mk {
Json embed(const Json &, const std::string &, const Json &texts) {
  ++embedding_calls;
  embedding_batch = texts.size();
  embedding_texts = texts;
  Json result = Json::array();
  for (std::size_t i = 0; i < texts.size(); ++i)
    result.push_back({1.0, 0.0});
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
  mk::index(cfg, clean, state, std::string("find ") + test_token, 10, true);
  auto sent = embedding_texts.dump();
  require(sent.find(test_token) == std::string::npos &&
              sent.find("[redacted]") != std::string::npos,
          "embedding query or source not redacted");
  require(embedding_texts[1].get<std::string>().size() == 4095,
          "UTF-8 excerpt boundary split");
  require(embedding_texts[2].get<std::string>().find("[redacted]") !=
              std::string::npos,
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
#endif
}
#ifdef MK_INDEX_MOCK_EMBED
int main() { test_index(); }
#endif
