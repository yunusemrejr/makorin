#include "actions.hpp"
#include "diffapply.hpp"
#include "evidence.hpp"
#include "repository.hpp"
#include "state.hpp"
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <fcntl.h>
#include <stdexcept>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <thread>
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
  for (const char *command :
       {"make -s test", "make asan-test",
        "set -e\nmake -s test\nmake -s asan-test",
        "set -e\nmake asan-test\nmake test\n",
        "set -e\nmake test\nmake -s test\nmake asan-test"}) {
    require(
        mk::check_level(command) == "functional" &&
            mk::valid_worker_check(command, {{"status", "ok"}, {"code", 0}}),
        "Make test command was not recognized");
  }
  for (const char *command :
       {"make -n test", "make -s test | cat",
        "set -e\nmake -s test\nmake -s asan-test\necho ok",
        "set -e\nmake test\nmake -n asan-test",
        "set -e\nmake test\nmake asan-test || true",
        "set -e\nmake test\nmake asan-test -s", "set -e\nmake test",
        "make test\nmake asan-test", "make -s asan-test --dry-run"})
    require(
        mk::check_level(command) == "unknown" &&
            !mk::valid_worker_check(command, {{"status", "ok"}, {"code", 0}}),
        "unsafe Make check accepted");
  char pattern[] = "/tmp/makorin-actions-XXXXXX";
  char *dir = mkdtemp(pattern);
  if (!dir)
    throw std::runtime_error("mkdtemp failed");
  mk::fs::path base = dir, root = base / "work", state = base / "state";
  mk::fs::create_directory(root);
  try {
    mk::save(root / "file.txt", "one\ntwo\n", false);
    mk::save(root / "Makefile", "test:\n\ttrue\n", false);
    {
      mk::private_dir(state);
      auto previous = mk::fs::current_path();
      mk::fs::current_path(root);
      mk::Journal journal(state, "", root);
      mk::Evidence evidence(journal);
      auto stamps = evidence.start_check(
          {{"command", "set -e\nmake asan-test\nmake -s test\n"},
           {"checks", Json::array({"file.txt"})}});
      mk::fs::current_path(previous);
      require(stamps.at("Makefile").is_array() &&
                  stamps.at("file.txt").is_array(),
              "Make sequence omitted manifest or checked file stamps");
    }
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
    auto reconciled = mk::reconcile_edit(root, state, partial.at("snapshot"));
    require(reconciled.at("paths").at(0).at("state") == "applied" &&
                reconciled.at("paths").at(1).at("state") == "unchanged",
            "partial batch reconciliation disagrees with saved files");
    for (const std::string stopped : {"edit_intent", "edit_file", "second_file", "edit_result"}) {
      auto first = stopped + "-first", second = stopped + "-second";
      Json proposal = Json::array({{{"path", first}, {"before", ""}, {"after", "a"}},
                                    {{"path", second}, {"before", ""}, {"after", "b"}}});
      std::string session;
      {
        mk::Journal journal(state, "", root);
        session = journal.id;
      }
      auto child = fork();
      require(child >= 0, "cannot fork editor");
      if (child == 0) {
        try {
          mk::Journal journal(state, session, root);
          journal.event("prompt", {{"id", stopped}, {"text", "interrupted edit"}});
          mk::edit_workspace(root, state, proposal, false,
                             [&](const std::string &type, const Json &data) {
                               journal.event(type, data);
                               if (type == stopped || (stopped == "second_file" &&
                                                       type == "edit_file" && data.at("path") == second))
                                 kill(getpid(), SIGKILL);
                             });
        } catch (...) {
          _exit(2);
        }
        _exit(1);
      }
      int status = 0;
      require(waitpid(child, &status, 0) == child && WIFSIGNALED(status) &&
                  WTERMSIG(status) == SIGKILL,
              "could not reproduce interruption during edit");
      mk::Journal journal(state, session, root);
      auto pending = journal.pending_requests().at(0);
      require(pending.at("intents").empty() == (stopped == "edit_result"),
              "edit intent was cleared before the durable result");
      auto snapshot = pending.at("snapshots").at(0);
      auto recovered = mk::reconcile_edit(root, state, snapshot);
      const bool published = stopped != "edit_intent";
      const bool both = stopped == "second_file" || stopped == "edit_result";
      require(recovered.at("paths").at(0).at("state") ==
                      (published ? "applied" : "unchanged") &&
                  recovered.at("paths").at(1).at("state") == (both ? "applied" : "unchanged") &&
                  pending.at("paths").size() == (both ? 2 : static_cast<size_t>(published)),
              "restarted editor did not recover exact per-path state");
      mk::save(root / first, "later user content", published);
      recovered = mk::reconcile_edit(root, state, snapshot);
      require(recovered.at("paths").at(0).at("state") == "conflict" &&
                  mk::read_file(root / first) == "later user content",
              "reconciliation changed a later user edit");
    }
    // Another process replaces a file after publication but before readback.
    bool planned = false;
    auto race = mk::edit_workspace(
        root, state,
        Json::array({{{"path","raced.txt"},{"before",""},{"after","ours"}}}),
        false, [&](const std::string &type, const Json &data) {
          if (type == "edit_intent")
            planned = !mk::fs::exists(root / "raced.txt") &&
                      data.at("operations")[0]["action"] == "create";
          if (type == "edit_file")
            mk::save(root / "raced.txt","theirs", true);
        });
    require(planned && race["ok"] == false && race["readback"] == "incomplete" &&
                race["applied"] == Json::array({"raced.txt"}) &&
                mk::read_file(root / "raced.txt") == "theirs",
            "post-write review missed or replaced an intervening edit");
    bool cancelled = false;
    auto stopped_batch = mk::edit_workspace(
        root, state,
        Json::array({{{"path","cancel-one"},{"before",""},{"after","one"}},
                     {{"path","cancel-two"},{"before",""},{"after","two"}}}),
        false, [&](const std::string &type, const Json &) {
          if (type == "edit_file") cancelled = true;
        }, [&] {
          if (cancelled) throw std::runtime_error("cancelled while publishing");
        });
    require(stopped_batch["ok"] == false && stopped_batch["readback"] == "incomplete" &&
                stopped_batch["applied"] == Json::array({"cancel-one"}) &&
                !mk::fs::exists(root / "cancel-two"), "cancelled batch continued writing");
    auto unsynced = mk::edit_workspace(
        root, state, Json::array({{{"path", "unsynced"}, {"before", ""}, {"after", "a"}}}),
        false, [&](const std::string &type, const Json &) {
          if (type == "edit_intent")
            fail_directory_sync = true;
        });
    require(!fail_directory_sync && unsynced.at("ok") == false &&
                unsynced.at("applied") == Json::array({"unsynced"}) &&
                unsynced.at("uncertain_paths") == Json::array({"unsynced"}) &&
                mk::read_file(root / "unsynced") == "a",
            "failed workspace directory sync concealed a published edit");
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
    mk::save(root / "multi.txt", "alpha middle omega", false);
    Json multi = Json::array(
        {{{"path", "multi.txt"}, {"before", "omega"}, {"after", "END"}},
         {{"path", "multi.txt"}, {"before", "alpha"}, {"after", "START"}}});
    auto combined = mk::edit_workspace(root, state, multi, false);
    auto saved =
        mk::load_edit(root, state, combined.at("snapshot").get<std::string>());
    require(combined.at("ok") == true &&
                combined.at("applied") == Json::array({"multi.txt"}) &&
                mk::read_file(root / "multi.txt") == "START middle END" &&
                saved.at("files").size() == 1 &&
                saved.at("files").at(0).at("content") == "alpha middle omega" &&
                saved.at("files").at(0).at("after") == "START middle END",
            "same-file patches did not share one snapshot and write");
    mk::save(root / "multi.txt", "alpha middle omega alpha", true);
    fails([&] { mk::edit_workspace(root, state, multi, false); },
          "ambiguous same-file patch accepted");
    require(mk::read_file(root / "multi.txt") == "alpha middle omega alpha",
            "ambiguous patch changed the file");
    mk::save(root / "multi.txt", "abcdef", true);
    Json overlap = Json::array(
        {{{"path", "multi.txt"}, {"before", "abc"}, {"after", "x"}},
         {{"path", "multi.txt"}, {"before", "cde"}, {"after", "y"}}});
    fails([&] { mk::edit_workspace(root, state, overlap, false); },
          "overlapping same-file patches accepted");
    for (const auto &extra : Json::array(
             {{{"path", "multi.txt"},
               {"before", "abcdef"},
               {"after", "x"},
               {"whole_file", true}},
              {{"path", "multi.txt"},
               {"before", "abcdef"},
               {"after", ""},
               {"remove", true}},
              {{"path", "multi.txt"}, {"before", ""}, {"after", "x"}}})) {
      Json mixed = Json::array({overlap.at(0), extra});
      fails([&] { mk::edit_workspace(root, state, mixed, true); },
            "mixed same-file operations accepted");
    }
    require(mk::read_file(root / "multi.txt") == "abcdef",
            "rejected patches changed the file");
    const std::string large = std::string(100, 'a') + std::string(100, 'b');
    mk::save(root / "multi.txt", large, true);
    Json truncate = Json::array({{{"path", "multi.txt"},
                                  {"before", std::string(100, 'a')},
                                  {"after", "a"}},
                                 {{"path", "multi.txt"},
                                  {"before", std::string(100, 'b')},
                                  {"after", "b"}}});
    fails([&] { mk::edit_workspace(root, state, truncate, false); },
          "aggregate file truncation bypassed review");
    require(mk::read_file(root / "multi.txt") == large,
            "unreviewed truncation changed the file");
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
                         "head -c 524289 /dev/zero | tr '\\0' x > out"}) {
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
    utsname host{};
    if (const char *home = std::getenv("HOME");
        home && !uname(&host) &&
        mk::fs::exists(mk::fs::path(home) /
                       (std::string(".rustup/toolchains/stable-") +
                        host.machine + "-unknown-linux-gnu/bin/cargo"))) {
      mk::save(root / "Cargo.toml",
               "[package]\nname = \"sandbox-check\"\nversion = "
               "\"0.1.0\"\nedition = \"2021\"\n");
      mk::fs::create_directory(root / "src");
      mk::save(root / "src/lib.rs",
               "#[test] fn works() { assert_eq!(2 + 2, 4); }\n");
      auto rust = mk::shell(root,
                            "test ! -e $CARGO_HOME/credentials.toml && "
                            "test ! -e $CARGO_HOME/config.toml && "
                            "test ! -e $CARGO_HOME/git && "
                            "test ! -e /home && cargo test --offline",
                            60);
      if (rust.at("code") != 0)
        throw std::runtime_error("offline Rust sandbox test failed: " +
                                 rust.dump());
      require(!mk::fs::exists(root / "target") &&
                  !mk::fs::exists(root / "Cargo.lock"),
              "Rust sandbox persisted build artifacts");
    }
    require(mk::read_file(root / "file.txt") == "one\nthree\n",
            "shell persisted writes");
    // Destructive shell guard regressions (wrapper flags + recursion depth).
    std::string deep = "true";
    for (int k = 0; k < 10; ++k) {
      std::string esc;
      for (char c : deep) {
        if (c == '\\' || c == '"')
          esc.push_back('\\');
        esc.push_back(c);
      }
      deep = "sh -c \"" + esc + "\"";
    }
    for (const std::string &bad_cmd :
         std::vector<std::string>{"env -u FOO rm -rf /",
                                  "env -u FOO BAR=1 rm -rf /",
                                  "nice -n 5 mkfs.ext4 /dev/sda",
                                  "timeout -k 1 5 shutdown now",
                                  "sudo -u root rm -rf /", deep}) {
      bool refused = false;
      try {
        (void)mk::shell(root, bad_cmd, 10);
      } catch (const std::exception &) {
        refused = true;
      }
      if (!refused)
        throw std::runtime_error("destructive command not refused: " + bad_cmd);
    }
    for (const char *ok_cmd : {"env -u FOO echo ok", "nice -n 5 true",
                               "timeout -k 1 5 true",
                               "echo /dev/sda",
                               "echo ok # /dev/sda rm -rf /",
                               "grep -F /dev/sda file.txt; true"}) {
      auto res = mk::shell(root, ok_cmd, 10);
      require(res.at("code") == 0, "benign command failed in sandbox");
    }
    for (const std::string &bad_dev_cmd :
         std::vector<std::string>{"cat > /dev/sda",
                                  "echo x >> /dev/nvme0n1",
                                  "cp file.txt /dev/sda",
                                  "tee /dev/sda",
                                  "shred /dev/sda",
                                  "blkdiscard /dev/nvme0n1",
                                  "dd if=/dev/zero of=/dev/sda"}) {
      bool refused = false;
      try {
        (void)mk::shell(root, bad_dev_cmd, 10);
      } catch (const std::exception &) {
        refused = true;
      }
      if (!refused)
        throw std::runtime_error("destructive device command not refused: " +
                                 bad_dev_cmd);
    }
    // Special file (FIFO) in workspace must not abort shell().
    require(mkfifo((root / "pipe.fifo").c_str(), 0600) == 0,
            "could not create fixture FIFO");
    auto fifo_res =
        mk::shell(root, "printf '%s|%s' \"$LANG\" \"$LC_ALL\"", 10);
    unlink((root / "pipe.fifo").c_str());
    require(fifo_res.at("code") == 0 &&
                fifo_res.at("stdout") == "C.UTF-8|C.UTF-8",
            "FIFO aborted shell() or UTF-8 locale missing in sandbox");
  // Also exercise actions.lock wait/release using non-blocking retry loop.
    {
      int lfd = open((state / "actions.lock").c_str(),
                     O_CREAT | O_RDWR | O_CLOEXEC, 0600);
      require(lfd >= 0 && flock(lfd, LOCK_EX) == 0, "fixture flock failed");
      std::jthread releaser([lfd] {
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
        flock(lfd, LOCK_UN);
        close(lfd);
      });
      Json lock_edit = Json::array(
          {{{"path", "locked.txt"}, {"before", ""}, {"after", "unlocked"}}});
      require(mk::edit_workspace(root, state, lock_edit, false)["ok"] == true,
              "edit_workspace failed after actions.lock release");
    }
    // Edit resilience: CRLF preservation (eol_edit).
    mk::save(root / "crlf.txt", "alpha\r\nbeta\r\ngamma\r\n", false);
    Json crlf_patch = Json::array({{{"path", "crlf.txt"},
                                    {"before", "alpha\nbeta\n"},
                                    {"after", "ALPHA\nBETA\n"}}});
    auto crlf_res = mk::edit_workspace(root, state, crlf_patch, false);
    require(crlf_res.at("ok") == true &&
                mk::read_file(root / "crlf.txt") == "ALPHA\r\nBETA\r\ngamma\r\n",
            "CRLF eol_edit did not preserve CRLF line endings");
    // Edit resilience: trailing-whitespace loose match preserves EOL.
    mk::save(root / "loose.txt", "one   \r\ntwo\t \r\nthree\r\n", false);
    Json loose_patch = Json::array({{{"path", "loose.txt"},
                                     {"before", "one\ntwo\n"},
                                     {"after", "ONE\nTWO"}}});
    auto loose_res = mk::edit_workspace(root, state, loose_patch, false);
    require(loose_res.at("ok") == true &&
                mk::read_file(root / "loose.txt") == "ONE\r\nTWO\r\nthree\r\n",
            "loose_edit did not preserve EOL or match trailing whitespace");
    // Ambiguous loose match rejected with count.
    mk::save(root / "loose-dup.txt", "dup  \nmid\ndup\t\n", false);
    bool dup_err = false;
    try {
      (void)mk::edit_workspace(
          root, state,
          Json::array({{{"path", "loose-dup.txt"},
                        {"before", "dup"},
                        {"after", "new"}}}),
          false);
    } catch (const std::exception &e) {
      std::string msg = e.what();
      dup_err = msg.find("matched 2 times") != std::string::npos;
    }
    require(dup_err, "ambiguous loose match did not report match count");
    // Closest-line hint on miss.
    mk::save(root / "hint.txt", "int unrelated = 0;\nint compute_total_value() { return 1; }\n", false);
    bool got_hint = false;
    try {
      (void)mk::edit_workspace(
          root, state,
          Json::array({{{"path", "hint.txt"},
                        {"before", "int compute_total_values() { return 1; }"},
                        {"after", "int x = 0;"}}}),
          false);
    } catch (const std::exception &e) {
      std::string msg = e.what();
      got_hint = msg.find("Closest: line 2:") != std::string::npos &&
                 msg.find("compute_total_value") != std::string::npos;
    }
    require(got_hint, "missing edit did not include Closest: line hint");
    // Strict remove: true still rejects CRLF/loose mismatch.
    mk::save(root / "strict-rm.txt", "keep\r\nme\r\n", false);
    fails(
        [&] {
          (void)mk::edit_workspace(
              root, state,
              Json::array({{{"path", "strict-rm.txt"},
                            {"before", "keep\nme\n"},
                            {"after", ""},
                            {"remove", true}}}),
              true);
        },
        "strict remove accepted CRLF mismatch");
    require(mk::fs::exists(root / "strict-rm.txt"),
            "rejected strict remove deleted file");
    // MAKORIN_COMMAND env-eval checks: output, exit codes, quotes, unset env.
    auto env_echo = mk::shell(root, "echo ok", 10);
    require(env_echo.at("code") == 0 && env_echo.at("stdout") == "ok\n",
            "MAKORIN_COMMAND echo ok failed");
    auto env_code = mk::shell(root, "exit 42", 10);
    require(env_code.at("code") == 42, "MAKORIN_COMMAND exit code failed");
    auto env_quotes = mk::shell(
        root, R"(printf "%s|%s" "hello world" 'single $q')", 10);
    require(env_quotes.at("code") == 0 &&
                env_quotes.at("stdout") == "hello world|single $q",
            "MAKORIN_COMMAND quote handling failed");
    auto env_unset = mk::shell(
        root, "test -z \"${MAKORIN_COMMAND+x}\" && printf unset", 10);
    require(env_unset.at("code") == 0 && env_unset.at("stdout") == "unset",
            "MAKORIN_COMMAND was still set inside running command");
    auto env_hash = mk::shell(root, "# comment\necho hash-ok", 10);
    require(env_hash.at("code") == 0 && env_hash.at("stdout") == "hash-ok\n",
            "MAKORIN_COMMAND leading comment failed");
    auto env_semi = mk::shell(root, "; echo semi", 10);
    require(env_semi.at("code") != 0,
            "MAKORIN_COMMAND leading semicolon should fail cleanly");
    auto env_ws = mk::shell(
        root, "  test -z \"${MAKORIN_COMMAND+x}\" && printf ws-unset", 10);
    require(env_ws.at("code") == 0 && env_ws.at("stdout") == "ws-unset",
            "MAKORIN_COMMAND leading whitespace did not unset");
    // Normalized duplicate shell output rejection.
    fails([&] { mk::shell(root, "true", 10, {"./a.txt", "a.txt"}); },
          "normalized duplicate shell output accepted");
    // Outputs timeout reports termination matching regular shell.
    auto out_timeout = mk::shell(root, "sleep 5", 1, {"timeout_out.txt"});
    require(out_timeout.value("termination", "") == "timed out" &&
                out_timeout.at("changes").empty(),
            "shell with outputs timeout missing termination");
    // diffapply component-level '..' check: accept '..foo', reject '../foo' & '..'.
    mk::save(root / "..foo", "old\n", false);
    mk::fs::create_directories(root / "b");
    mk::save(root / "b/real.txt", "one\n", false);
    auto unprefixed = mk::build_diff_changes(
        root, "--- b/real.txt\n+++ b/real.txt\n@@ -1 +1 @@\n-one\n+two\n");
    require(unprefixed.ok && unprefixed.changes.at(0).at("path") == "b/real.txt",
          "a real b/ directory lost its name");
    auto renamed = mk::build_diff_changes(
        ".",
        "diff --git a/one.txt b/two.txt\nsimilarity index 100%\n"
        "rename from one.txt\nrename to two.txt\n"
        "diff --git a/f b/f\n--- a/f\n+++ b/f\n@@ -1 +1 @@\n-x\n+y\n",
        "", 0);
    require(!renamed.error.empty() &&
                renamed.error.find("one.txt") != std::string::npos,
            "a rename-only diff section was dropped silently");
    auto ok_dotdot = mk::build_diff_changes(
        root, "--- a/..foo\n+++ b/..foo\n@@ -1 +1 @@\n-old\n+new\n");
    require(ok_dotdot.ok && ok_dotdot.changes.size() == 1 &&
                ok_dotdot.changes[0].at("path") == "..foo",
            "diffapply rejected valid ..foo filename");
    auto bad_parent = mk::build_diff_changes(
        root, "--- a/../foo\n+++ b/../foo\n@@ -1 +1 @@\n-old\n+new\n");
    require(!bad_parent.ok, "diffapply accepted ../foo escape");
    auto bad_dotdot = mk::build_diff_changes(
        root, "--- a/..\n+++ b/..\n@@ -1 +1 @@\n-old\n+new\n");
    require(!bad_dotdot.ok, "diffapply accepted .. path");
    // The CLI ignores SIGPIPE. Producers in a pipeline must still stop.
    auto old_pipe = signal(SIGPIPE, SIG_IGN);
    auto piped = mk::shell(root, "while :; do echo row; done | head -n 1", 5);
    signal(SIGPIPE, old_pipe);
    require(piped.at("code") == 0 && piped.at("stdout") == "row\n" &&
                piped.at("stderr") == "",
            "shell pipeline inherited ignored SIGPIPE");
    // A one-line anchor in a CRLF file must not introduce bare LF endings.
    mk::save(root / "crlf_anchor.txt", "one\r\ntwo\r\nthree", false);
    for (const auto &[before, after] :
         std::vector<std::pair<std::string, std::string>>{
             {"one", "one\nextra"}, {"\ntwo", "\nmid\ntwo"}, {"three", "3\n4"}}) {
      auto crlf = mk::edit_workspace(
          root, state,
          {{{"path", "crlf_anchor.txt"}, {"before", before}, {"after", after}}}, true);
      require(crlf.at("ok") == true, "CRLF anchor edit failed");
    }
    require(mk::read_file(root / "crlf_anchor.txt") ==
                "one\r\nextra\r\nmid\r\ntwo\r\n3\r\n4",
            "exact edit mixed line endings in a CRLF file");
    // Mid-hunk '--- ' followed by '+++ ' must not split into a bogus section.
    mk::save(root / "mid.js", "let x = 1;\n-- x;\nlet y = 2;\n", false);
    auto mid_hunk = mk::build_diff_changes(
        root,
        "--- a/mid.js\n+++ b/mid.js\n@@ -1,3 +1,3 @@\n"
        " let x = 1;\n--- x;\n+++ x;\n let y = 2;\n");
    require(mid_hunk.ok && mid_hunk.changes.size() == 1 &&
                mid_hunk.changes[0].at("path") == "mid.js" &&
                mid_hunk.changes[0].at("after").get<std::string>().find(
                    "++ x;") != std::string::npos,
            "diffapply falsely split hunk on mid-hunk ---/+++ lines");
    // Removal allows omitted after, rejects non-string/non-empty after, and
    // clarifies missing/empty before without expect_empty.
    mk::save(root / "rm-omit.txt", "bye\n", false);
    Json rm_omit = Json::array(
        {{{"path", "rm-omit.txt"}, {"before", "bye\n"}, {"remove", true}}});
    require(mk::edit_workspace(root, state, rm_omit, true)["ok"] == true &&
                !mk::fs::exists(root / "rm-omit.txt"),
            "remove with omitted after failed");
    fails([&] {
            mk::edit_workspace(
                root, state,
                {{{"path", "rm-omit.txt"},
                  {"before", "bye\n"},
                  {"after", 123},
                  {"remove", true}}},
                true);
          },
          "remove with non-string after accepted");
    fails([&] {
            mk::edit_workspace(
                root, state,
                {{{"path", "rm-omit.txt"},
                  {"before", "bye\n"},
                  {"after", "nonempty"},
                  {"remove", true}}},
                true);
          },
          "remove with non-empty after accepted");
    bool rm_err_clear = false;
    try {
      mk::edit_workspace(
          root, state,
          {{{"path", "rm-omit.txt"}, {"before", ""}, {"remove", true}}}, true);
    } catch (const std::exception &e) {
      rm_err_clear = std::string(e.what()).find(
                         "remove requires full original before (or "
                         "expected_sha256, or expect_empty=true with empty "
                         "before)") != std::string::npos;
    }
    require(rm_err_clear, "remove missing/empty before error was unclear");
    // capture_outputs names missing paths (up to 5), oversized paths, and
    // load/target errors; run_shell appends clipped redacted diagnostics.
    auto miss6 = mk::shell(
        root, "true", 10,
        {"m1.txt", "m2.txt", "m3.txt", "m4.txt", "m5.txt", "m6.txt"});
    const auto miss_diag = miss6.value("diagnostics", std::string{});
    require(miss6.at("code") == 65 &&
                miss_diag.find(
                    "Missing named shell output: m1.txt, m2.txt, m3.txt, "
                    "m4.txt, m5.txt") != std::string::npos &&
                miss_diag.find("m6.txt") == std::string::npos,
            "capture_outputs did not cap/list missing paths");
    auto ok150 =
        mk::shell(root, "head -c 150000 /dev/zero | tr '\\0' 'a' > big150.txt",
                  10, {"big150.txt"});
    require(ok150.at("code") == 0 && ok150.at("changes").size() == 1 &&
                ok150.at("changes")[0].at("after").get<std::string>().size() ==
                    150000,
            "150 KiB shell output under 512 KiB cap failed");
    auto over512 =
        mk::shell(root, "head -c 524289 /dev/zero | tr '\\0' 'a' > big.txt", 10,
                  {"big.txt"});
    require(over512.at("code") == 65 &&
                over512.value("diagnostics", std::string{})
                        .find("Generated data exceeds 512 KiB at big.txt") !=
                    std::string::npos,
            "capture_outputs omitted oversized path");
    auto miss_sub = mk::shell(root, "true", 10, {"no_such_dir/out.txt"});
    require(miss_sub.at("code") == 65 &&
                miss_sub.value("diagnostics", std::string{})
                        .find("Missing named shell output: no_such_dir/out.txt") !=
                    std::string::npos,
            "capture_outputs omitted missing subdirectory path");
    // Host-owned overlay detects discarded writes and whiteout deletions.
    mk::save(root / "victim.txt", "keep me\n", false);
    auto dw = mk::shell(root, "printf x > created.txt; rm victim.txt", 10);
    require(dw.at("code") == 0 && dw.contains("discarded_writes") &&
                dw.at("discarded_writes").is_array(),
            "shell did not report discarded_writes");
    const auto dw_dump = dw.at("discarded_writes").dump();
    require(dw_dump.find("created.txt") != std::string::npos &&
                dw_dump.find("victim.txt (deleted)") != std::string::npos &&
                mk::fs::exists(root / "victim.txt") &&
                !mk::fs::exists(root / "created.txt"),
            "discarded_writes missed created or whiteout-deleted file");
    // expected_sha256 removal and removal mismatch diagnostics.
    mk::save(root / "sha_rm.txt", "probe-123\n", false);
    bool saw_rm_hint = false;
    try {
      mk::edit_workspace(
          root, state,
          {{{"path", "sha_rm.txt"},
            {"before", "probe-123"},
            {"after", ""},
            {"remove", true}}},
          true);
    } catch (const std::exception &e) {
      std::string msg = e.what();
      saw_rm_hint = msg.find("10 bytes, sha256 ") != std::string::npos &&
                    msg.find("Actual content:") != std::string::npos;
    }
    require(saw_rm_hint, "remove mismatch omitted byte size/sha256/content hint");
    fails([&] {
            mk::edit_workspace(
                root, state,
                {{{"path", "sha_rm.txt"},
                  {"expected_sha256", std::string(64, '0')},
                  {"remove", true}}},
                true);
          },
          "mismatched expected_sha256 removal accepted");
    mk::edit_workspace(
        root, state,
        {{{"path", "sha_rm.txt"},
          {"expected_sha256", mk::sha256_hex("probe-123\n")},
          {"remove", true}}},
        true);
    require(!mk::fs::exists(root / "sha_rm.txt"),
            "expected_sha256 removal did not delete file");
    auto sym_cap = mk::shell(root, "ln -s file.txt sym.txt", 10, {"sym.txt"});
    require(sym_cap.at("code") == 65 &&
                sym_cap.value("diagnostics", std::string{}).find("sym.txt: ") !=
                    std::string::npos,
            "capture_outputs omitted path on load failure");
    bool post_diag_ok = false;
    try {
      (void)mk::shell(root,
                      "echo diag-marker-123 >&2; "
                      "printf 'sk-1234567890abcdefghijklmnop\\n' > leak.txt",
                      10, {"leak.txt"});
    } catch (const std::exception &e) {
      std::string msg = e.what();
      post_diag_ok =
          msg.find("refusing potentially sensitive generated edit") !=
              std::string::npos &&
          msg.find("diag-marker-123") != std::string::npos;
    }
    require(post_diag_ok,
            "run_shell post-capture error dropped script diagnostics");
    // Evidence::start_check recognizes test ! -f/-d, node --check, py_compile
    // and rejects wrong-extension operands.
    mk::save(root / "app.js", "console.log(1);\n", false);
    mk::save(root / "app.py", "x = 1\n", false);
    {
      auto previous = mk::fs::current_path();
      mk::fs::current_path(root);
      try {
        mk::Journal evj(state, "", root);
        mk::Evidence ev(evj);
        mk::save(root / "app2.js", "console.log(2);\n", false);
        ev.changed(Json::array(
            {"gone.txt", "gone_dir", "app.js", "app2.js", "app.py"}));
        auto st_f = ev.start_check({{"command", "test ! -f gone.txt"}});
        auto st_d = ev.start_check({{"command", "test ! -d gone_dir"}});
        auto st_js = ev.start_check(
            {{"command", "node --check app.js"},
             {"checks", Json::array({"app.js"})}});
        auto st_chain = ev.start_check(
            {{"command", "node --check app.js && node -c app2.js"},
             {"checks", Json::array({"app.js", "app2.js"})}});
        auto st_verify = ev.start_check(
            {{"command", "node verify_regression.js"},
             {"checks", Json::array({"app.js"})}});
        auto st_js_bad = ev.start_check(
            {{"command", "node --check app.py"},
             {"checks", Json::array({"app.py"})}});
        auto st_py = ev.start_check(
            {{"command", "python3 -m py_compile app.py"},
             {"checks", Json::array({"app.py"})}});
        auto st_py_bad = ev.start_check(
            {{"command", "python3 -m py_compile app.js"},
             {"checks", Json::array({"app.js"})}});
        require(st_f.contains("gone.txt") && st_d.contains("gone_dir") &&
                    st_js.contains("app.js") && st_chain.contains("app.js") &&
                    st_chain.contains("app2.js") &&
                    st_verify.contains("app.js") &&
                    mk::check_level("node --check app.js && node -c app2.js") ==
                        "structural" &&
                    mk::check_level("node verify_regression.js") ==
                        "functional" &&
                    !st_js_bad.contains("app.py") &&
                    st_py.contains("app.py") && !st_py_bad.contains("app.js"),
                "start_check misclassified test ! -f/-d, node --check/-c chain, verify_*, or py_compile");

        // Heredoc functional checks: positive single & multi-heredoc forms.
        const std::string hdoc_single =
            "cat > /tmp/check_app.js <<'NODE'\nconsole.log('ok');\nNODE\n"
            "node --test /tmp/check_app.js";
        const std::string hdoc_multi =
            "set -e\n"
            "cat >/tmp/hdoc_a.js <<'NODE'\nexport const a = 1;\nNODE\n"
            "cat <<'NODE' > /tmp/hdoc_b.js\nconsole.log('ok');\nNODE\n"
            "node --test /tmp/hdoc_a.js /tmp/hdoc_b.js";
        require(mk::check_level(hdoc_single) == "functional" &&
                    mk::check_level(hdoc_multi) == "functional",
                "valid /tmp heredoc checks did not classify as functional");
        ev.changed(Json::array({"app.js"}));
        auto rev_hdoc = ev.version();
        auto st_hdoc_single = ev.start_check(
            {{"command", hdoc_single}, {"checks", Json::array({"app.js"})}});
        auto st_hdoc_multi = ev.start_check(
            {{"command", hdoc_multi}, {"checks", Json::array({"app.js"})}});
        require(st_hdoc_single.contains("app.js") &&
                    st_hdoc_multi.contains("app.js"),
                "start_check did not capture stamps for /tmp heredoc checks");
        ev.record("hdoc1", "main", "shell",
                  {{"command", hdoc_single},
                   {"checks", Json::array({"app.js"})}},
                  {{"status", "ok"}, {"code", 0}}, rev_hdoc, st_hdoc_single);
        const auto hdoc_state = ev.state();
        const auto &hdoc_checks = hdoc_state.at("checks");
        const auto &hdoc_unchecked = hdoc_state.at("unchecked");
        bool hdoc_passed = std::any_of(
            hdoc_checks.begin(), hdoc_checks.end(), [](const Json &c) {
              return c.value("id", "") == "hdoc1" &&
                     c.value("passed", false) &&
                     c.value("level", "") == "functional";
            });
        bool app_unchecked = std::any_of(
            hdoc_unchecked.begin(), hdoc_unchecked.end(),
            [](const Json &u) { return u == "app.js"; });
        require(hdoc_passed && !app_unchecked,
                "heredoc functional check did not record passed=true or clear unchecked");

        // Heredoc negative/security cases must stay "unknown" and capture nothing.
        const std::vector<std::string> bad_heredocs = {
            "cat > /tmp/unquoted.js <<NODE\n$(id)\nNODE\nnode --test /tmp/unquoted.js",
            "cat > app.js <<'NODE'\nconsole.log(1);\nNODE\nnode --test app.js",
            "cat > /tmp/../app.js <<'NODE'\nconsole.log(1);\nNODE\nnode --test /tmp/../app.js",
            "cat > /tmp/echo_only.js <<'NODE'\n1\nNODE\necho ok",
            "cat > /tmp/test_f.js <<'NODE'\n1\nNODE\ntest -f app.js",
            "cat > /tmp/syntax_only.js <<'NODE'\n1\nNODE\nnode --check app.js",
            "cat > /tmp/extra.js <<'NODE'\n1\nNODE\nnode --test /tmp/extra.js\necho extra",
            "cat > /tmp/unclosed.js <<'NODE'\n1\nnode --test /tmp/unclosed.js",
            "cat > /tmp/dry.js <<'NODE'\n1\nNODE\nnode --test --dry-run /tmp/dry.js",
        };
        ev.changed(Json::array({"app.js"}));
        for (const auto &bad : bad_heredocs) {
          auto st_bad = ev.start_check(
              {{"command", bad}, {"checks", Json::array({"app.js"})}});
          require(mk::check_level(bad) == "unknown" && st_bad.empty(),
                  ("unsafe/non-functional heredoc accepted: " + bad).c_str());
        }

        // Shell generated-edit auto-resolution clears a prior failed edit on the
        // same path, and leaves failures on other paths untouched.
        ev.record("edit_fail", "main", "edit",
                  {{"changes", Json::array({{{"path", "app.js"},
                                             {"before", "old"},
                                             {"after", "new"}}})}},
                  {{"status", "failed"}, {"error", "mismatch"}},
                  ev.version(), Json::object());
        require(ev.has_failure("edit_fail"),
                "failed edit was not recorded in Evidence failures");
        ev.record("shell_other", "main", "shell",
                  {{"command", "true"}, {"outputs", Json::array({"app2.js"})}},
                  {{"status", "ok"}, {"code", 0},
                   {"applied", Json::array({"app2.js"})}},
                  ev.version(), Json::object());
        require(ev.has_failure("edit_fail"),
                "shell output for unrelated path resolved failed edit");
        ev.record("shell_fix", "main", "shell",
                  {{"command", "true"}, {"outputs", Json::array({"app.js"})}},
                  {{"status", "ok"}, {"code", 0},
                   {"applied", Json::array({"app.js"})}},
                  ev.version(), Json::object());
        require(!ev.has_failure("edit_fail"),
                "successful shell output on app.js did not resolve failed edit");

        // Fresh/read-only turn verification: running a functional check with
        // explicit checks on existing files when unchecked/verified are empty
        // records passed=true and non-empty scope, while a missing path stays
        // passed=false with empty scope.
        mk::Evidence ev_ro(evj);
        auto ro_args = Json{{"command", "node --test catalog.test.cjs"},
                            {"checks", Json::array({"app.js"})}};
        auto ro_before = ev_ro.start_check(ro_args);
        ev_ro.record("ro_pass", "main", "shell", ro_args,
                     {{"status", "ok"}, {"code", 0}}, ev_ro.version(),
                     ro_before);
        auto ro_checks = ev_ro.state().at("checks");
        bool ro_ok = std::any_of(
            ro_checks.begin(), ro_checks.end(), [](const Json &c) {
              return c.value("id", "") == "ro_pass" &&
                     c.value("passed", false) &&
                     c.value("level", "") == "functional" &&
                     c.contains("scope") && c["scope"].is_array() &&
                     c["scope"].size() == 1 && c["scope"][0] == "app.js";
            });
        require(ro_ok, "read-only functional check did not record passed=true and scope");

        auto missing_args = Json{{"command", "node --test catalog.test.cjs"},
                                 {"checks", Json::array({"does_not_exist.js"})}};
        auto missing_before = ev_ro.start_check(missing_args);
        ev_ro.record("ro_missing", "main", "shell", missing_args,
                     {{"status", "ok"}, {"code", 0}}, ev_ro.version(),
                     missing_before);
        auto ro_checks2 = ev_ro.state().at("checks");
        bool missing_rejected = std::any_of(
            ro_checks2.begin(), ro_checks2.end(), [](const Json &c) {
              return c.value("id", "") == "ro_missing" &&
                     !c.value("passed", true) &&
                     c.contains("scope") && c["scope"].empty();
            });
        require(missing_rejected,
                "missing file in explicit checks unexpectedly recorded passed=true");

        // Verify separated execution vs evidence-acceptance fields on check events.
        auto ro_pass_it = std::find_if(
            ro_checks2.begin(), ro_checks2.end(),
            [](const Json &c) { return c.value("id", "") == "ro_pass"; });
        auto ro_missing_it = std::find_if(
            ro_checks2.begin(), ro_checks2.end(),
            [](const Json &c) { return c.value("id", "") == "ro_missing"; });
        require(ro_pass_it != ro_checks2.end() &&
                    ro_pass_it->value("execution_ok", false) &&
                    ro_pass_it->value("accepted_as_evidence", false) &&
                    ro_pass_it->contains("covered_paths") &&
                    (*ro_pass_it)["covered_paths"].is_array() &&
                    (*ro_pass_it)["covered_paths"].size() == 1 &&
                    (*ro_pass_it)["covered_paths"][0] == "app.js" &&
                    ro_pass_it->value("coverage_note", "missing").empty(),
                "passing check missing execution_ok/accepted_as_evidence/covered_paths fields");
        require(ro_missing_it != ro_checks2.end() &&
                    ro_missing_it->value("execution_ok", false) &&
                    !ro_missing_it->value("accepted_as_evidence", true) &&
                    ro_missing_it->contains("covered_paths") &&
                    (*ro_missing_it)["covered_paths"].is_array() &&
                    (*ro_missing_it)["covered_paths"].empty() &&
                    !ro_missing_it->value("coverage_note", "").empty(),
                "zero-scope ok check did not separate execution_ok from accepted_as_evidence");
        ev_ro.record("ro_fail", "main", "shell", ro_args,
                     {{"status", "failed"}, {"code", 1}}, ev_ro.version(),
                     ro_before);
        auto ro_checks3 = ev_ro.state().at("checks");
        auto ro_fail_it = std::find_if(
            ro_checks3.begin(), ro_checks3.end(),
            [](const Json &c) { return c.value("id", "") == "ro_fail"; });
        require(ro_fail_it != ro_checks3.end() &&
                    !ro_fail_it->value("execution_ok", true) &&
                    !ro_fail_it->value("accepted_as_evidence", true) &&
                    ro_fail_it->contains("covered_paths") &&
                    (*ro_fail_it)["covered_paths"].empty(),
                "failed check did not record execution_ok=false and accepted_as_evidence=false");

        // is_git_workspace distinguishes git dirs/worktrees from non-git dirs.
        auto ng = base / "non_git_ws";
        auto gw = base / "git_ws";
        auto gw_sub = gw / "sub";
        auto gwt = base / "git_wt";
        mk::fs::create_directories(ng);
        mk::fs::create_directories(gw / ".git");
        mk::fs::create_directories(gw_sub);
        mk::fs::create_directories(gwt);
        mk::save(gwt / ".git", "gitdir: /elsewhere\n", true);
        require(!mk::is_git_workspace(mk::fs::path{}) &&
                    !mk::is_git_workspace(ng) &&
                    mk::is_git_workspace(gw) &&
                    mk::is_git_workspace(gw_sub) &&
                    mk::is_git_workspace(gwt),
                "is_git_workspace misclassified git vs non-git directory");
      } catch (...) {
        mk::fs::current_path(previous);
        throw;
      }
      mk::fs::current_path(previous);
    }
  } catch (...) {
    mk::fs::remove_all(base);
    throw;
  }
  mk::fs::remove_all(base);
}
