#include "actions.hpp"
#include <cstdlib>
#include <stdexcept>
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
