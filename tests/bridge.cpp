#include "bridge.hpp"
#include <cstdlib>
#include <stdexcept>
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
  std::string a = "mk-aaaaaaaaaaaaaaaaaaaaaaaa",
              b = "mk-bbbbbbbbbbbbbbbbbbbbbbbb";
  {
    mk::Bridge one(a, tmp.p), two(b, tmp.p);
    check(one.peers().size() == 1, "bridge peers");
    auto sent = one.send(b, "hello");
    auto received = two.receive();
    check(received.size() == 1 && received[0]["id"] == sent["id"] &&
              received[0]["text"] == "hello",
          "bridge delivery");
    check(two.receive().empty(), "bridge duplicate delivery");
    two.heartbeat(false);
    check(one.peers()[0]["status"] == "idle", "heartbeat status");
    bool rejected = false;
    try {
      one.send("../bad", "hi");
    } catch (const std::exception &) {
      rejected = true;
    }
    check(rejected, "invalid target accepted");
  }
  check(!std::filesystem::exists(dir / "sessions" / (a + ".json")),
        "session not unregistered");
}
