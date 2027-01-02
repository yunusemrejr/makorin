#pragma once
#include <functional>
#include <memory>
#include <nlohmann/json.hpp>
#include <string>

namespace mk {
using Json = nlohmann::json;
// A session loop owns its connections. Give each concurrent worker its own
// client: JSON-RPC IDs, pending input and session headers are mutable.
class Mcp {
public:
  explicit Mcp(const Json &servers);
  ~Mcp();
  Mcp(const Mcp &) = delete;
  Mcp &operator=(const Mcp &) = delete;
  Json list(const std::string &server);
  // A server can return isError in a valid result. A transport exception
  // leaves the remote outcome unknown, so a caller must not retry blindly.
  Json call(const std::string &server, const std::string &tool,
            const Json &args,
            const std::function<void()> &before_dispatch = {});

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};
Json effective_mcp_action_classifications(const std::string &server,
                                          const std::string &tool,
                                          const Json &schema,
                                          const Json &server_cfg);
} // namespace mk
