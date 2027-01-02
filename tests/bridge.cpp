#include "bridge.hpp"
#include "state.hpp"
#include <cstdlib>
#include <future>
#include <stdexcept>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
namespace {
void check(bool ok, const char *why) {
  if (!ok)
    throw std::runtime_error(why);
}
struct Tmp {
  std::string p = "/tmp/makorin-bridge-XXXXXX";
  Tmp() {
    if (!mkdtemp(p.data()))
      throw std::runtime_error("mkdtemp failed");
  }
  ~Tmp() {
    std::error_code e;
    std::filesystem::remove_all(p, e);
  }
};
struct Restore {
  std::string old;
  bool existed;
  Restore() {
    auto p = getenv("YUNUSBRIDGE_DIR");
    existed = p;
    if (p)
      old = p;
  }
  ~Restore() {
    if (existed)
      setenv("YUNUSBRIDGE_DIR", old.c_str(), 1);
    else
      unsetenv("YUNUSBRIDGE_DIR");
  }
};
} // namespace
void test_bridge() {
  Tmp tmp;
  Restore restore;
  auto dir = std::filesystem::path(tmp.p) / "bridge";
  setenv("YUNUSBRIDGE_DIR", dir.c_str(), 1);
  std::string a = "mk-aaaaaaaaaaaaaaaaaaaaaaaa", b;
  auto state = std::filesystem::path(tmp.p) / "state";
  mk::private_dir(state);
  {
    mk::Journal journal(state, "", tmp.p);
    b = journal.id;
  }
  {
    mk::Bridge one(a, tmp.p), two(b, tmp.p);
    check(one.peers().size() == 1, "bridge peers");
    // Recognize a live Basic Pi peer in the same workspace and deliver to it.
    std::string bpi_id = "bpi-123456789abc";
    mk::private_dir(dir / "inbox" / bpi_id);
    auto self_rec = one.peers().at(0);
    mk::Json bpi_rec = self_rec;
    bpi_rec["id"] = bpi_id;
    bpi_rec["harness"] = "basicpi";
    bpi_rec["name"] = "basicpi-1234";
    bpi_rec["status"] = "idle";
    bpi_rec["wakes"] = false;
    bpi_rec["shared"] = false;
    mk::save(dir / "sessions" / (bpi_id + ".json"), bpi_rec.dump(), true);
    bool found_bpi = false;
    for (const auto &p : one.peers()) {
      if (p.value("id", "") == bpi_id && p.value("harness", "") == "basicpi" &&
          p.value("display", "") == "Basic Pi")
        found_bpi = true;
    }
    check(found_bpi, "Basic Pi peer not recognized");
    auto bpi_sent = one.send(bpi_id, "hello basic pi");
    check(mk::fs::exists(dir / "inbox" / bpi_id /
                         (bpi_sent.at("id").get<std::string>() + ".json")),
          "message to Basic Pi not delivered");
    mk::fs::remove(dir / "sessions" / (bpi_id + ".json"));
    mk::fs::remove_all(dir / "inbox" / bpi_id);
    std::string full;
    for (int i = 0; i < 8000; ++i)
      full += "🌍";
    auto escaped = one.send(b, full);
    auto file =
        dir / "inbox" / b / (escaped.at("id").get<std::string>() + ".json");
    mk::save(file, escaped.dump(-1, ' ', true), true);
    int delivered = 0;
    two.receive([&](const mk::Json &msg) {
      check(msg.at("text") == full, "damaged Unicode message");
      ++delivered;
    });
    check(delivered == 1, "full Unicode message lost");
    for (const auto &invalid : {full + "ş", std::string("\xff")}) {
      bool refused = false;
      try {
        one.send(b, invalid);
      } catch (const std::runtime_error &) {
        refused = true;
      }
      check(refused, "invalid or overlong bridge text accepted");
    }
    auto expires = std::chrono::duration_cast<std::chrono::milliseconds>(
                       std::chrono::system_clock::now().time_since_epoch())
                       .count() +
                   60000;
    mk::Json ack = {{"version", 1},
                    {"type", "ACK"},
                    {"replyTo", escaped["id"]},
                    {"expires", expires}};
    one.send(b, "received", ack);
    two.receive([&](auto &message) {
      check(message.at("coordination") == ack, "ack metadata lost");
      ++delivered;
    });
    check(delivered == 2, "typed acknowledgment missing");
    auto expired = one.send(b, "no longer current", ack);
    expired["coordination"]["expires"] = 1;
    auto expired_path =
        dir / "inbox" / b / (expired["id"].get<std::string>() + ".json");
    mk::save(expired_path, expired.dump(), true);
    two.receive([&](auto &) { ++delivered; });
    check(delivered == 2 && !mk::fs::exists(expired_path),
          "expired coordination was used or occupied inbox");
    auto sent = one.send(b, "hello sk-abcdefghijklmnop");
    auto inbox = dir / "inbox" / b;
    auto queued = inbox / (sent.at("id").get<std::string>() + ".json");
    bool failed = false;
    try {
      two.receive(
          [](const mk::Json &) { throw std::runtime_error("failed receipt"); });
    } catch (const std::exception &) {
      failed = true;
    }
    check(failed && mk::fs::exists(queued), "failed receipt consumed mail");
    // Files that are not messages never leave, so they must not use the cap.
    for (int i = 0; i < 50; ++i)
      mk::save(inbox / ("stray-" + std::to_string(i) + ".json"), "{}");
    auto admitted = one.send(b, "room despite strays");
    mk::fs::remove(inbox / (admitted.at("id").get<std::string>() + ".json"));
    for (int i = 0; i < 50; ++i)
      mk::fs::remove(inbox / ("stray-" + std::to_string(i) + ".json"));
    // Corrupt inbox files must be removed instead of wedging the inbox cap.
    auto corrupt = inbox / "1000000000000-deadbeef.json";
    mk::save(corrupt, "{not valid json", true);
    bool saw_valid_after_corrupt = false;
    try {
      two.receive([&](const mk::Json &msg) {
        if (msg.at("id") == sent.at("id"))
          saw_valid_after_corrupt = true;
        throw std::runtime_error("keep valid queued");
      });
    } catch (const std::exception &) {
    }
    check(saw_valid_after_corrupt && !mk::fs::exists(corrupt) &&
              mk::fs::exists(queued),
          "corrupt inbox file remained or valid message was dropped");
    // Published 0-byte inbox files are corrupt (save() publishes atomically)
    // and must be removed instead of wedging the inbox cap; unreadable files
    // remain treated as transient and are preserved.
    auto empty_msg = inbox / "1000000000001-eeeeeeee.json";
    mk::save(empty_msg, "", true);
    auto locked_msg = inbox / "1000000000002-ffffffff.json";
    mk::save(locked_msg, sent.dump(), true);
    const bool check_eacces = geteuid() != 0;
    if (check_eacces)
      chmod(locked_msg.c_str(), 0000);
    try {
      two.receive([&](const mk::Json &) {
        throw std::runtime_error("keep valid queued");
      });
    } catch (const std::exception &) {
    }
    const bool empty_removed = !mk::fs::exists(empty_msg);
    const bool locked_kept = mk::fs::exists(locked_msg);
    if (check_eacces)
      chmod(locked_msg.c_str(), 0600);
    if (!empty_removed)
      mk::fs::remove(empty_msg);
    mk::fs::remove(locked_msg);
    check(empty_removed, "0-byte corrupt inbox file was not removed");
    check(!check_eacces || locked_kept,
          "unreadable transient inbox file was deleted");
    auto crash_at = [&](bool write_receipt) {
      auto receiver = fork();
      check(receiver >= 0, "cannot fork receiver");
      if (receiver == 0) {
        try {
          mk::Journal journal(state, b, tmp.p);
          two.receive([&](const mk::Json &message) {
            if (write_receipt)
              journal.event("mail_receipt", message);
            kill(getpid(), SIGKILL);
          });
        } catch (...) {
          _exit(2);
        }
        _exit(1);
      }
      int status = 0;
      check(waitpid(receiver, &status, 0) == receiver && WIFSIGNALED(status) &&
                WTERMSIG(status) == SIGKILL && mk::fs::exists(queued),
            "interrupted receiver removed unread mail");
    };
    crash_at(false);
    crash_at(true);
    {
      mk::Journal journal(state, b, tmp.p);
      auto received = journal.mail(two);
      check(received.size() == 1 && received[0]["id"] == sent["id"] &&
                received[0]["text"] == "hello [redacted]" &&
                !mk::fs::exists(queued),
            "mail receipt was duplicated or lost after interruption");
      check(journal.mail(two) == received,
            "unprocessed receipt vanished after collection");
      auto reader = [&] { return journal.mail(two, true); };
      auto competing = std::async(std::launch::async, reader);
      auto first = reader();
      auto second = competing.get();
      check(first.size() + second.size() == 1 && journal.mail(two).empty(),
            "competing readers processed one receipt twice");
      // A filesystem retry of an acknowledged message is removed from the
      // inbox without a second logical delivery.
      mk::save(queued, sent.dump());
      check(journal.mail(two).empty() && !mk::fs::exists(queued),
            "acknowledged mail was delivered again");
    }
    {
      mk::Journal journal(state, b, tmp.p);
      check(journal.mail(two).empty(), "processed mail returned after restart");
      auto message = one.send(b, "commit with checkpoint");
      auto batch = journal.mail(two);
      check(batch.size() == 1 && batch.at(0).at("id") == message.at("id"),
            "mail batch missing checkpoint fixture");
      journal.checkpoint(mk::Json::array(), false, batch);
      check(journal.mail(two) == batch, "incomplete checkpoint processed mail");
      journal.checkpoint(mk::Json::array(), true, batch);
    }
    {
      mk::Journal journal(state, b, tmp.p);
      check(journal.mail(two).empty(),
            "checkpoint did not acknowledge its mail on replay");
      for (auto suffix : {"ffffffff", "00000000"}) {
        auto next = sent;
        next["id"] = std::string("1000000000001-") + suffix;
        next["text"] = suffix;
        journal.event("mail_receipt", next);
      }
    }
    {
      mk::Journal journal(state, b, tmp.p);
      auto batch = journal.mail(two);
      check(batch.size() == 2 && batch[0]["text"] == "ffffffff" &&
                batch[1]["text"] == "00000000",
            "replay sorted receipts by random ID instead of arrival");
      journal.mail_processed(mk::Json::array({batch[0]}));
      check(journal.mail(two, true) == mk::Json::array({batch[1]}) &&
                journal.mail(two).empty(),
            "partial acknowledgement dropped or duplicated another receipt");
    }
    two.heartbeat(false);
    check(one.peers()[0]["status"] == "idle", "heartbeat status");
    bool rejected = false;
    try {
      one.send("../bad", "hi");
    } catch (const std::exception &) {
      rejected = true;
    }
    check(rejected, "invalid target accepted");
    // A solo 0-byte corrupt file returns cleanly, is removed, and does not
    // consume an inbox slot against future valid messages.
    auto solo_empty = inbox / "1000000000003-aaaaaaaa.json";
    mk::save(solo_empty, "", true);
    bool empty_delivered = false;
    two.receive([&](const mk::Json &) { empty_delivered = true; });
    check(!empty_delivered && !mk::fs::exists(solo_empty),
          "0-byte corrupt file was delivered or remained in inbox");
    for (int i = 0; i < 49; ++i) {
      auto id = std::to_string(1000000000000LL + i) + "-abcdef00";
      auto waiting = sent;
      waiting["id"] = id;
      mk::save(inbox / (id + ".json"), waiting.dump());
    }
    auto sender = [&] {
      try {
        one.send(b, "last slot");
        return true;
      } catch (const std::exception &e) {
        if (std::string(e.what()) != "bridge inbox full")
          throw;
        return false;
      }
    };
    auto other_sender = std::async(std::launch::async, sender);
    auto last_slot = sender();
    check(last_slot != other_sender.get(),
          "concurrent senders exceeded inbox capacity");
  }
  check(!std::filesystem::exists(dir / "sessions" / (a + ".json")),
        "session not unregistered");
  size_t unread = 0;
  for (const auto &entry : mk::fs::directory_iterator(dir / "inbox" / b))
    if (entry.path().extension() == ".json")
      ++unread;
  check(unread == 50, "bridge cleanup removed unread messages");
}
