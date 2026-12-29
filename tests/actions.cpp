#include "actions.hpp"
#include <cerrno>
#include <cstdlib>
#include <stdexcept>
#include <sys/stat.h>
#include <unistd.h>
using mk::Json;
namespace {
void require(bool v, const char *m) {
  if (!v)
    throw std::runtime_error(m);
}
template <class F> void fails(F f, const char *m) {
  try {
    f();
  } catch (const std::exception &) {
    return;
  }
  throw std::runtime_error(m);
}
} // namespace
// Faults are confined to this thread in the test executable. The production
// writer and its sequence of syscalls are exercised without a mock filesystem.
namespace {
thread_local bool fail_directory_sync = false;
thread_local int regular_sync_countdown = 0;
} // namespace
extern "C" int __real_fsync(int);
extern "C" int __wrap_fsync(int fd) {
  struct stat st{};
  if ((fail_directory_sync || regular_sync_countdown) && fstat(fd, &st) == 0) {
    if ((S_ISDIR(st.st_mode) && fail_directory_sync) ||
        (S_ISREG(st.st_mode) && regular_sync_countdown &&
         --regular_sync_countdown == 0)) {
      fail_directory_sync = false;
      errno = EIO;
      return -1;
    }
  }
  return __real_fsync(fd);
}
void test_actions() {
  char pattern[] = "/tmp/makorin-actions-XXXXXX";
  char *dir = mkdtemp(pattern);
  if (!dir)
    throw std::runtime_error("mkdtemp failed");
  mk::fs::path base = dir, root = base / "work", state = base / "state";
  mk::fs::create_directory(root);
  try {
    mk::save(root / "file.txt", "one\ntwo\n", false);
    mk::save(root / ".env", "secret\n", false);
    auto read = mk::read_workspace(root, "file.txt", 2, 1);
    require(read["content"] == "two\n", "read lines failed");
    fails([&] { mk::read_workspace(root, "../outside", 1, 1); },
          "path escape allowed");
    fails([&] { mk::read_workspace(root, ".env", 1, 1); },
          "secret read allowed");
    mk::fs::create_symlink("file.txt", root / "link");
    fails([&] { mk::read_workspace(root, "link", 1, 1); },
          "symlink read allowed");
    for (const auto &path :
         {"auth.json", ".codex/data", ".gemini/data", ".pi/data", ".ogpi/data",
          ".config/data", ".local/state/data", ".npmrc"}) {
      fails([&] { mk::read_workspace(root, path, 1, 1); },
            "protected path accepted");
    }
    mk::save(root / "empty.txt", "", false);
    Json empty_edit = Json::array({{{"path", "empty.txt"},
                                    {"before", ""},
                                    {"after", "filled"},
                                    {"expect_empty", true}}});
    require(mk::edit_workspace(root, state, empty_edit, false)["ok"] == true &&
                mk::read_file(root / "empty.txt") == "filled",
            "empty edit failed");
    fails([&] { mk::edit_workspace(root, state, empty_edit, false); },
          "nonempty file accepted as empty");
    mk::save(root / "empty-remove.txt", "", false);
    Json empty_remove = Json::array({{{"path", "empty-remove.txt"},
                                      {"before", ""},
                                      {"after", ""},
                                      {"expect_empty", true},
                                      {"remove", true}}});
    require(mk::requires_review(empty_remove), "empty removal lacks review");
    require(mk::edit_workspace(root, state, empty_remove, true)["ok"] == true &&
                !mk::fs::exists(root / "empty-remove.txt"),
            "empty removal failed");
    Json nested = Json::array(
        {{{"path", "new/deep/file.txt"}, {"before", ""}, {"after", "nested"}}});
    require(mk::edit_workspace(root, state, nested, false)["ok"] == true &&
                mk::read_file(root / "new/deep/file.txt") == "nested",
            "nested creation failed");
    mk::fs::create_directory_symlink("new", root / "linked-dir");
    Json through_link = Json::array({{{"path", "linked-dir/new.txt"},
                                      {"before", ""},
                                      {"after", "unsafe"}}});
    fails([&] { mk::edit_workspace(root, state, through_link, false); },
          "nested symlink followed");
    Json preflight = Json::array(
        {{{"path", "untouched/child.txt"}, {"before", ""}, {"after", "new"}},
         {{"path", "missing.txt"}, {"before", "old"}, {"after", "new"}}});
    fails([&] { mk::edit_workspace(root, state, preflight, false); },
          "invalid preflight accepted");
    require(!mk::fs::exists(root / "untouched"),
            "preflight created a directory");
    Json batch =
        Json::array({{{"path", "first"}, {"before", ""}, {"after", "a"}},
                     {{"path", "second"}, {"before", ""}, {"after", "b"}}});
    fail_directory_sync = true;
    fails([&] { mk::edit_workspace(root, state, batch, false); },
          "failed snapshot directory sync ignored");
    require(!fail_directory_sync && !mk::fs::exists(root / "first") &&
                !mk::fs::exists(root / "second"),
            "edited after failed snapshot sync");
    // Snapshot, first staged edit, second staged edit.
    regular_sync_countdown = 3;
    auto partial = mk::edit_workspace(root, state, batch, false);
    require(regular_sync_countdown == 0 && partial.at("ok") == false &&
                partial.at("applied") == Json::array({"first"}) &&
                mk::read_file(root / "first") == "a" &&
                !mk::fs::exists(root / "second"),
            "partial edit receipt disagrees with workspace");
    for (const auto &file : mk::fs::directory_iterator(root))
      require(!file.path().filename().string().starts_with(".makorin-edit-"),
              "failed batch leaked staging file");
    Json change = Json::array(
        {{{"path", "file.txt"}, {"before", "two"}, {"after", "three"}}});
    auto result = mk::edit_workspace(root, state, change, false);
    require(result["ok"] == true &&
                mk::read_file(root / "file.txt") == "one\nthree\n",
            "edit failed");
    require(mk::fs::exists(result["snapshot"].get<std::string>()),
            "snapshot missing");
    fails([&] { mk::edit_workspace(root, state, change, false); },
          "stale input accepted");
    Json removal = Json::array({{{"path", "file.txt"},
                                 {"before", "one\nthree\n"},
                                 {"after", ""},
                                 {"remove", true}}});
    require(mk::requires_review(removal), "removal review missing");
    fails([&] { mk::edit_workspace(root, state, removal, false); },
          "unreviewed removal accepted");
    auto generated =
        mk::shell(root, "printf 'after' > file.txt", 10, {"file.txt"});
    require(generated.at("code") == 0 && generated.at("changes").size() == 1 &&
                mk::read_file(root / "file.txt") == "one\nthree\n",
            "capture should only propose a change");
    mk::save(root / "file.txt", "one\nthree\nconcurrent\n", true);
    fails(
        [&] { mk::edit_workspace(root, state, generated.at("changes"), true); },
        "captured output overwrote an appended concurrent edit");
    require(mk::read_file(root / "file.txt") == "one\nthree\nconcurrent\n",
            "concurrent edit lost");
    mk::save(root / "file.txt", "one\nthree\n", true);
    for (auto path : {".env", "../elsewhere", "link"})
      fails([&] { mk::shell(root, "true", 10, {path}); },
            "unsafe shell output target");
    for (auto command : {"printf 'a\\000b' > out",
                         "head -c 65537 /dev/zero | tr '\\0' x > out"}) {
      auto rejected = mk::shell(root, command, 10, {"out"});
      require(rejected.at("code") != 0 && rejected.at("changes").empty(),
              "binary or oversized generated data accepted");
    }
    for (auto command :
         {"printf 'sk-abcdefghijklmnop' > out", "printf '\\377' > out"})
      fails([&] { mk::shell(root, command, 10, {"out"}); },
            "invalid generated data");
    auto parent_link =
        mk::shell(root, "ln -s new redirect", 10, {"redirect/deep/file.txt"});
    require(parent_link.at("code") != 0 && parent_link.at("changes").empty(),
            "followed symlink in generated output parent");
    auto paired =
        mk::shell(root, "printf new > copy", 10, {"file.txt", "copy"});
    mk::save(root / "file.txt", "intervening edit", true);
    fails([&] { mk::edit_workspace(root, state, paired.at("changes"), true); },
          "ignored stale unchanged output");
    require(!mk::fs::exists(root / "copy"), "stale batch wrote a sibling");
    mk::save(root / "file.txt", "one\nthree\n", true);
    auto link = mk::shell(root, "ln -s file.txt out", 10, {"out"});
    require(link["code"] != 0 && link["changes"].empty(),
            "followed generated symlink");
    auto missing = mk::shell(root, "printf x > good", 10, {"good", "missing"});
    require(missing["code"] != 0 && missing["changes"].empty(),
            "incomplete batch accepted");
    auto s = mk::shell(
        root, "printf changed > file.txt; cat .env; printf shell-ok", 10);
    require(s["code"] == 0 && s["stdout"] == "shell-ok",
            "shell isolation or secret masking failed");
    mk::save(root / "main.cpp", "int main(){return 0;}\n");
    auto built = mk::shell(root, "c++ main.cpp -o app && ./app", 20);
    require(built["code"] == 0 && !mk::fs::exists(root / "app"),
            "C++ compile/run failed or left artifacts");
    require(mk::read_file(root / "file.txt") == "one\nthree\n",
            "shell persisted writes");
  } catch (...) {
    mk::fs::remove_all(base);
    throw;
  }
  mk::fs::remove_all(base);
}
