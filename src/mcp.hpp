#pragma once
#include <memory>
#include <nlohmann/json.hpp>
#include <string>

namespace mk {
using Json = nlohmann::json;
class Mcp {
public:
  explicit Mcp(const Json &servers);
  ~Mcp();
  Mcp(const Mcp &) = delete;
  Mcp &operator=(const Mcp &) = delete;
  Json list(const std::string &server);
  Json call(const std::string &server, const std::string &tool,
            const Json &args);

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};
} // namespace mk
