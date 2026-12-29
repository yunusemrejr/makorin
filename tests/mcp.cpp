#include "mcp.hpp"
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <stdexcept>
#include <string>
#include <thread>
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
int fixture_mcp() {
  std::string line;
  while (std::getline(std::cin, line)) {
    auto request = Json::parse(line);
    if (!request.contains("id"))
      continue;
    auto method = request.at("method").get<std::string>();
    auto id = request.at("id");
    Json result;
    if (method == "initialize") {
      result = {{"protocolVersion", "2025-03-26"},
                {"capabilities", Json::object()},
                {"serverInfo", {{"name", "test"}, {"version", "1"}}}};
    } else if (method == "tools/list") {
      if (request["params"].contains("cursor"))
        result = {{"tools", Json::array({{{"name", "second"}}})}};
      else
        result = {{"tools", Json::array({{{"name", "first"}}})},
                  {"nextCursor", "next"}};
    } else if (method == "tools/call") {
      auto name = request["params"]["name"].get<std::string>();
      if (name == "error") {
        std::cout << Json({{"jsonrpc", "2.0"},
                           {"id", id},
                           {"error",
                            {{"code", -32000}, {"message", "failure"}}}})
                         .dump()
                  << std::endl;
        continue;
      }
      if (name == "slow")
        std::this_thread::sleep_for(std::chrono::seconds(3));
      auto env = [](const char *key) -> Json {
        const char *v = std::getenv(key);
        return v ? Json(v) : Json(nullptr);
      };
      auto test = env("MCP_TEST");
      result = {
          {"content",
           Json::array({{{"type", "text"},
                         {"text", test.is_null() ? Json("missing") : test}}})},
          {"isError", true},
          {"hidden", env("MCP_SECRET_TEST")},
          {"passed", env("MCP_ALLOW_TEST")}};
    } else
      return 2;
    std::cout
        << Json({{"jsonrpc", "2.0"}, {"id", id}, {"result", result}}).dump()
        << std::endl;
  }
  return 0;
}
void test_mcp() {
  setenv("MCP_SECRET_TEST", "secret", 1);
  setenv("MCP_ALLOW_TEST", "allowed", 1);
  Json servers = {{"fixture",
                   {{"command", "/proc/self/exe"},
                    {"args", Json::array({"--fixture-mcp"})},
                    {"env", {{"MCP_TEST", "passed"}}},
                    {"timeout_sec", 1},
                    {"pass_env", Json::array({"MCP_ALLOW_TEST"})}}}};
  mk::Mcp client(servers);
  auto tools = client.list("fixture");
  require(tools.size() == 2 && tools[1]["name"] == "second",
          "MCP pagination failed");
  auto result = client.call("fixture", "ok", Json::object());
  require(result["isError"] == true && result["content"][0]["text"] == "passed",
          "MCP call or environment failed");
  require(result["hidden"].is_null() && result["passed"] == "allowed",
          "MCP environment isolation failed");
  unsetenv("MCP_SECRET_TEST");
  unsetenv("MCP_ALLOW_TEST");
  fails([&] { client.call("fixture", "error", Json::object()); },
        "MCP error not surfaced");
  fails([&] { client.call("missing", "x", Json::object()); },
        "unknown MCP server accepted");
  fails([&] { client.call("fixture", "x", Json::array()); },
        "invalid arguments accepted");
  fails([&] { client.call("fixture", "slow", Json::object()); },
        "MCP timeout not enforced");
  require(client.list("fixture").size() == 2,
          "MCP connection did not recover after timeout");
}
