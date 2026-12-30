#pragma once
#include "runtime.hpp"
#include <functional>
namespace mk {
class Bridge {
public:
  Bridge(const std::string &id, const fs::path &cwd);
  ~Bridge();
  Bridge(const Bridge &) = delete;
  Bridge &operator=(const Bridge &) = delete;
  void unregister() noexcept;
  void heartbeat(bool busy);
  Json peers();
  Json send(const std::string &target, const std::string &text,
            const Json &coordination = nullptr);
  static bool current(const Json &message);
  // Keep a claim in the inbox until the caller commits its receipt.
  void receive(const std::function<void(const Json &)> &receipt);

private:
  std::string id_, workspace_, cwd_, start_, boot_;
  fs::path base_;
  long long started_;
  bool registered_ = false;
};
} // namespace mk
