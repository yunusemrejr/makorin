#include "mcp.hpp"
#include "loopback.hpp"
#include "runtime.hpp"
#include <arpa/inet.h>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdexcept>
#include <string>
#include <sys/socket.h>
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
template <class F> void rejects_with(F f, const std::string &message) {
  try {
    f();
  } catch (const std::exception &e) {
    if (std::string(e.what()).find(message) != std::string::npos)
      return;
    throw;
  }
  throw std::runtime_error("MCP fixture expected error: " + message);
}
} // namespace
int fixture_mcp() {
  std::string line;
  unsigned page = 0;
  bool notified = false;
  const auto *mode_env = std::getenv("MCP_FIXTURE_MODE");
  const std::string mode = mode_env ? mode_env : "";
  bool reconnected = false;
  if (mode == "schema-change") {
    const char *path = std::getenv("MCP_FIXTURE_STATE");
    std::ifstream in(path);
    int generation = 0;
    in >> generation;
    reconnected = generation > 0;
    std::ofstream out(path);
    out << generation + 1;
  }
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
      ++page;
      if (mode == "exit")
        return 2;
      if (mode == "notify-change") {
        result = {
            {"tools",
             Json::array({{{"name", "first"},
                           {"description", notified ? "new" : "old"}},
                          {{"name", "sibling"}, {"description", "same"}}})}};
      } else if (mode == "schema-change") {
        result = {{"tools",
                   Json::array({{{"name", "stable"},
                                 {"inputSchema", {{"type", "object"}}}},
                                {{"name", "changed"},
                                 {"description", reconnected ? "new" : "old"}},
                                reconnected ? Json{{"name", "new"}}
                                            : Json{{"name", "removed"}},
                                {{"name", "end-session"}}})}};
      } else if (mode == "invalid-name") {
        result = {{"tools", Json::array({{{"name", ""}}})}};
      } else if (mode == "duplicates") {
        result = {
            {"tools", Json::array({{{"name", "same"}}, {{"name", "same"}}})}};
      } else if (mode == "slow-pages") {
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
        result = {{"tools", Json::array()},
                  {"nextCursor", std::to_string(page)}};
      } else if (mode == "repeat") {
        result = {{"tools", Json::array()}, {"nextCursor", "same"}};
      } else if (mode == "many-tools") {
        Json tools = Json::array();
        for (unsigned i = 0; i < 600; ++i)
          tools.push_back(
              {{"name", std::to_string(page) + "-" + std::to_string(i)}});
        result = {{"tools", tools}, {"nextCursor", std::to_string(page)}};
      } else if (mode == "many-bytes") {
        // Exercise a real multi-page wire limit without re-encoding the
        // same six MiB of plain ASCII in the fixture for every response.
        static const std::string description(6 * 1024 * 1024, 'a');
        std::cout << R"({"jsonrpc":"2.0","id":)" << id.dump()
                  << R"(,"result":{"tools":[{"name":")" << page
                  << R"(","description":")" << description
                  << R"("}],"nextCursor":")" << page << R"("}})" << std::endl;
        continue;
      } else if (request["params"].contains("cursor"))
        result = {{"tools", Json::array({{{"name", "second"}}})}};
      else
        result = {{"tools", Json::array({{{"name", "first"}}})},
                  {"nextCursor", "next"}};
    } else if (method == "tools/call") {
      auto name = request["params"]["name"].get<std::string>();
      if (name == "yuncomponents") {
        result = {{"arguments", request.at("params").at("arguments")}};
      } else if (name == "binary") {
        result = {
            {"content", Json::array({{{"type", "image"},
                                      {"mimeType", "image/png"},
                                      {"data", "SECRETBASE64"}},
                                     {{"type", "audio"},
                                      {"mimeType", "audio/wav"},
                                      {"data", "SOUND"}},
                                     {{"type", "resource"},
                                      {"resource",
                                       {{"mimeType", "application/pdf"},
                                        {"blob", "BLOBSECRET"}}}},
                                     {{"type", "text"}, {"text", "kept"}}})}};
      } else if (name == "late-notify") {
        notified = true;
        auto reply =
            Json{{"jsonrpc", "2.0"}, {"id", id}, {"result", {{"ok", true}}}};
        auto event = Json{{"jsonrpc", "2.0"},
                          {"method", "notifications/tools/list_changed"}};
        auto ping = Json{{"jsonrpc", "2.0"}, {"method", "ping"}, {"id", 900}};
        std::cout << reply.dump() << "\n"
                  << ping.dump() << "\n"
                  << event.dump().substr(0, 8) << std::flush;
        if (!std::getline(std::cin, line))
          return 2;
        auto pong = Json::parse(line);
        if (pong.at("id") != 900 || !pong.contains("result"))
          return 2;
        std::cout << event.dump().substr(8) << std::endl;
        continue;
      } else if (name == "notify") {
        notified = true;
        std::cout << Json({{"jsonrpc", "2.0"},
                           {"method", "notifications/tools/list_changed"}})
                         .dump()
                  << std::endl;
        result = {{"ok", true}};
      } else if (name == "error") {
        std::cout << Json({{"jsonrpc", "2.0"},
                           {"id", id},
                           {"error",
                            {{"code", -32000}, {"message", "failure"}}}})
                         .dump()
                  << std::endl;
        continue;
      } else if (name == "end-session") {
        std::cout << Json({{"jsonrpc", "2.0"},
                           {"id", id},
                           {"result", {{"pid", getpid()}}}})
                         .dump()
                  << std::endl;
        return 0;
      } else {
        if (name == "slow")
          std::this_thread::sleep_for(std::chrono::seconds(3));
        auto env = [](const char *key) -> Json {
          const char *v = std::getenv(key);
          return v ? Json(v) : Json(nullptr);
        };
        auto test = env("MCP_TEST");
        result = {{"content",
                   Json::array(
                       {{{"type", "text"},
                         {"text", test.is_null() ? Json("missing") : test}}})},
                  {"isError", mode != "retrieval"},
                  {"hidden", env("MCP_SECRET_TEST")},
                  {"passed", env("MCP_ALLOW_TEST")}};
      }
    } else
      return 2;
    std::cout
        << Json({{"jsonrpc", "2.0"}, {"id", id}, {"result", result}}).dump()
        << std::endl;
  }
  return 0;
}
void test_mcp() {
  using namespace std::chrono_literals;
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
  auto binary = client.call("fixture", "binary", Json::object());
  auto dumped = binary.dump();
  require(dumped.find("SECRETBASE64") == std::string::npos &&
              dumped.find("SOUND") == std::string::npos &&
              dumped.find("BLOBSECRET") == std::string::npos &&
              dumped.find("image/png") != std::string::npos &&
              dumped.find("encoded bytes: 12") != std::string::npos &&
              dumped.find("kept") != std::string::npos,
          "MCP binary content was not omitted");
  client.call("fixture", "notify", Json::object());
  require(client.call("fixture", "first",
                      Json::object())["content"][0]["text"] == "passed",
          "MCP list change notification prevented unchanged call");
  auto result = client.call("fixture", "ok", Json::object());
  require(result["isError"] == true && result["content"][0]["text"] == "passed",
          "MCP call or environment failed");
  require(result["hidden"].is_null() && result["passed"] == "allowed",
          "MCP environment isolation failed");
  auto ended = client.call("fixture", "end-session", Json::object());
  siginfo_t info{};
  require(waitid(P_PID, ended.at("pid").get<pid_t>(), &info,
                 WEXITED | WNOWAIT) == 0,
          "could not observe idle MCP exit");
  require(client.call("fixture", "ok", Json::object())["content"][0]["text"] ==
              "passed",
          "first call after an idle MCP exit was lost");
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
  auto with_mode = [&](const std::string &mode) {
    auto config = servers;
    config["fixture"]["env"]["MCP_FIXTURE_MODE"] = mode;
    if (mode == "many-bytes")
      config["fixture"]["timeout_sec"] = 10;
    return config;
  };
  for (const auto &[mode, expected] :
       std::vector<std::pair<std::string, std::string>>{
           {"exit", "MCP server"},
           {"repeat", "repeated MCP cursor"},
           {"duplicates", "duplicate MCP tool name"},
           {"invalid-name", "invalid MCP tool name"},
           {"many-tools", "tool item limit"},
           {"many-bytes", "response byte limit"}}) {
    mk::Mcp limited(with_mode(mode));
    rejects_with([&] { limited.list("fixture"); }, expected);
  }
  char state_path[] = "/tmp/makorin-mcp-schema-XXXXXX";
  int state_fd = mkstemp(state_path);
  require(state_fd >= 0, "could not create MCP schema fixture state");
  close(state_fd);
  struct RemoveState {
    const char *path;
    ~RemoveState() { unlink(path); }
  } remove_state{state_path};
  auto changed_config = with_mode("schema-change");
  changed_config["fixture"]["env"]["MCP_FIXTURE_STATE"] = state_path;
  mk::Mcp changed(changed_config);
  require(changed.list("fixture").size() == 4,
          "schema fixture discovery failed");
  auto stopped = changed.call("fixture", "end-session", Json::object());
  siginfo_t stopped_info{};
  require(waitid(P_PID, stopped.at("pid").get<pid_t>(), &stopped_info,
                 WEXITED | WNOWAIT) == 0,
          "schema fixture did not exit");
  int dispatches = 0;
  rejects_with(
      [&] {
        changed.call("fixture", "changed", Json::object(),
                     [&] { ++dispatches; });
      },
      "list tools again");
  require(dispatches == 0, "preflight failure invoked dispatch callback");
  rejects_with([&] { changed.call("fixture", "changed", Json::object()); },
               "list tools again");
  rejects_with([&] { changed.call("fixture", "removed", Json::object()); },
               "list tools again");
  rejects_with([&] { changed.call("fixture", "new", Json::object()); },
               "list tools again");
  require(changed.call("fixture", "stable",
                       Json::object())["content"][0]["text"] == "passed",
          "unchanged MCP tool failed after reconnect");
  require(changed.list("fixture")[1]["description"] == "new",
          "rediscovery did not refresh schema");
  rejects_with([&] { changed.call("fixture", "removed", Json::object()); },
               "list tools again");
  require(changed.call("fixture", "new", Json::object())["content"][0]["text"] ==
              "passed",
          "explicit rediscovery did not permit newly added tool");
  require(changed.call("fixture", "changed", Json::object(),
                       [&] { ++dispatches; })["content"][0]["text"] ==
                  "passed" &&
              dispatches == 1,
          "explicit rediscovery did not permit updated tool");
  mk::Mcp notified(with_mode("notify-change"));
  notified.list("fixture");
  notified.call("fixture", "notify", Json::object());
  rejects_with([&] { notified.call("fixture", "first", Json::object()); },
               "list tools again");
  notified.list("fixture");
  require(notified.call("fixture", "first",
                        Json::object())["content"][0]["text"] == "passed",
          "notification schema update could not be accepted");
  mk::Mcp late(with_mode("notify-change"));
  late.list("fixture");
  late.call("fixture", "late-notify", Json::object());
  rejects_with([&] { late.call("fixture", "first", Json::object()); },
               "list tools again");
  require(late.call("fixture", "sibling",
                    Json::object())["content"][0]["text"] == "passed",
          "unchanged sibling was blocked after late notification");
  mk::Mcp slow(with_mode("slow-pages"));
  const auto started = std::chrono::steady_clock::now();
  rejects_with([&] { slow.list("fixture"); }, "timed out");
  require(std::chrono::steady_clock::now() - started < 2s,
          "MCP discovery restarted the deadline on another page");

  auto previous = signal(SIGUSR1, +[](int) { mk::interrupted = 1; });
  struct RestoreInterrupt {
    using Handler = void (*)(int);
    Handler previous;
    ~RestoreInterrupt() {
      signal(SIGUSR1, previous);
      mk::interrupted = 0;
    }
  } restore{previous};
  {
    std::jthread cancel([thread = pthread_self()] {
      std::this_thread::sleep_for(150ms);
      pthread_kill(thread, SIGUSR1);
    });
    rejects_with([&] { slow.list("fixture"); }, "interrupted");
  }
  mk::interrupted = 0;

  std::atomic<unsigned> initializations{0}, lists{0}, calls{0};
  mk_fixture::Loopback http([&](const std::string &raw)
                                -> mk_fixture::HttpReply {
    const auto request = Json::parse(raw.substr(raw.find("\r\n\r\n") + 4));
    const auto method = request.at("method");
    if (method != "initialize") {
      require(
          raw.find("Mcp-Session-Id: fixture-session") != std::string::npos &&
              raw.find("MCP-Protocol-Version: 2025-03-26") != std::string::npos,
          "HTTP MCP failed to preserve negotiated headers");
      if (method == "notifications/initialized")
        return {202, {}, {}};
    }
    Json result;
    std::string type = "Content-Type: text/event-stream\r\n";
    if (method == "initialize") {
      ++initializations;
      type += "Mcp-Session-Id: fixture-session\r\n";
      result = {{"protocolVersion", "2025-03-26"}};
    } else if (method == "tools/list") {
      ++lists;
      const bool second = request.at("params").contains("cursor");
      result = {
          {"tools", Json::array({{{"name", second ? "second" : "first"}}})}};
      if (!second)
        result["nextCursor"] = "second";
    } else if (method == "tools/call") {
      ++calls;
      return {404, "expired session", {}};
    }
    auto response =
        Json{{"jsonrpc", "2.0"}, {"id", request.at("id")}, {"result", result}};
    return {200,
            ": hello\r\n\r\nevent: message\r\ndata: {\"other\":true}\r\n\r\n"
            "event: message\r\ndata: " +
                response.dump() + "\r\n\r\n",
            type};
  });
  mk::Mcp remote({{"http", {{"url", http.endpoint()}, {"timeout_sec", 2}}}});
  require(remote.list("http")[1]["name"] == "second" &&
              remote.list("http").size() == 2,
          "finite HTTP event stream discovery lost pages");
  rejects_with([&] { remote.call("http", "change", Json::object()); },
               "HTTP status 404");
  require(!http.failed && http.requests == 7 && initializations == 1 &&
              lists == 4 && calls == 1,
          "HTTP did not reuse its session or retried a side-effecting call");

  // A restarted server forgets the session. Listing renews it, a call does not.
  {
    std::atomic<unsigned> opened{0}, called{0};
    std::atomic<bool> forgotten{false};
    mk_fixture::Loopback restarted([&](const std::string &raw)
                                       -> mk_fixture::HttpReply {
      const auto request = Json::parse(raw.substr(raw.find("\r\n\r\n") + 4));
      const auto method = request.at("method");
      if (raw.find("X-Api-Key: header-secret\r\n") == std::string::npos)
        return {401, "missing key", {}};
      if (!request.contains("id"))
        return {202, {}, {}};
      auto reply = [&](Json body, int status = 200) -> mk_fixture::HttpReply {
        body["jsonrpc"] = "2.0";
        body["id"] = request.at("id");
        return {status, body.dump(),
                "Content-Type: application/json\r\nMcp-Session-Id: s" +
                    std::to_string(opened) + "\r\n"};
      };
      if (method == "initialize") {
        ++opened;
        forgotten = false;
        return reply({{"result", {{"protocolVersion", "2025-03-26"}}}});
      }
      if (forgotten)
        return {404, R"({"error":{"message":"Session not found"}})", {}};
      if (method == "tools/list")
        return reply({{"error", nullptr},
                      {"result", {{"tools", Json::array({{{"name", "t"}}})}}}});
      ++called;
      return reply({{"error", {{"code", -32602}, {"message", "bad args"}}}}, 400);
    });
    setenv("MCP_HEADER_TEST", "header-secret", 1);
    Json entry = {{"url", restarted.endpoint()},
                  {"header_env", {{"X-Api-Key", "MCP_HEADER_TEST"}}},
                  {"timeout_sec", 2}};
    mk::Mcp client({{"http", entry}});
    require(client.list("http").size() == 1 && opened == 1,
            "null JSON-RPC error was treated as a failure");
    rejects_with([&] { client.call("http", "t", Json::object()); }, "bad args");
    require(client.list("http").size() == 1 && opened == 1,
            "JSON-RPC error with an HTTP error status dropped the session");
    forgotten = true;
    require(client.list("http").size() == 1 && opened == 2,
            "expired session was not renewed for discovery");
    forgotten = true;
    rejects_with([&] { client.call("http", "t", Json::object()); },
                 "HTTP status 404: Session not found");
    require(called == 1 && opened == 2, "expired session replayed a call");
    entry["header_env"] = {{"Content-Type", "MCP_HEADER_TEST"}};
    rejects_with([&] { mk::Mcp({{"http", entry}}).list("http"); },
                 "header_env name");
    entry["header_env"] = {{"X-Api-Key", "MCP_HEADER_ABSENT"}};
    rejects_with([&] { mk::Mcp({{"http", entry}}).list("http"); },
                 "missing for X-Api-Key");
    unsetenv("MCP_HEADER_TEST");
  }

  mk_fixture::Loopback delayed([](const std::string &raw)
                                   -> mk_fixture::HttpReply {
    const auto j = Json::parse(raw.substr(raw.find("\r\n\r\n") + 4));
    const auto method = j.at("method");
    if (!j.contains("id"))
      return {202, {}, {}};
    std::this_thread::sleep_for(300ms);
    auto result =
        method == "initialize"
            ? Json{{"protocolVersion", "2025-03-26"}}
            : Json{{"tools", Json::array()}, {"nextCursor", j.at("id").dump()}};
    return {
        200,
        Json{{"jsonrpc", "2.0"}, {"id", j.at("id")}, {"result", result}}.dump(),
        {}};
  });
  mk::Mcp slow_http(
      {{"http", {{"url", delayed.endpoint()}, {"timeout_sec", 1}}}});
  const auto start_http = std::chrono::steady_clock::now();
  rejects_with([&] { slow_http.list("http"); }, "timed out");
  require(std::chrono::steady_clock::now() - start_http < 2s,
          "HTTP MCP discovery restarted its deadline per request");

  // Non-SSE JSON body containing "\ndata:" must be parsed as plain JSON.
  mk_fixture::Loopback plain_json([](const std::string &raw)
                                      -> mk_fixture::HttpReply {
    const auto j = Json::parse(raw.substr(raw.find("\r\n\r\n") + 4));
    const auto method = j.at("method");
    if (!j.contains("id"))
      return {202, {}, {}};
    Json result = method == "initialize"
                      ? Json{{"protocolVersion", "2025-03-26"}}
                      : Json{{"tools",
                              Json::array({{{"name", "note"},
                                            {"description",
                                             "line1\ndata: not-an-sse-frame"}}})}};
    return {
        200,
        Json{{"jsonrpc", "2.0"}, {"id", j.at("id")}, {"result", result}}.dump(),
        "Content-Type: application/json\r\n"};
  });
  mk::Mcp json_mcp(
      {{"http", {{"url", plain_json.endpoint()}, {"timeout_sec", 2}}}});
  auto json_tools = json_mcp.list("http");
  require(json_tools.size() == 1 && json_tools[0]["name"] == "note",
          "Non-SSE JSON body containing \\ndata: was misparsed as SSE");

  // SSE stream with non-JSON keepalive frame must still deliver the JSON-RPC response.
  mk_fixture::Loopback sse_keepalive([](const std::string &raw)
                                         -> mk_fixture::HttpReply {
    const auto j = Json::parse(raw.substr(raw.find("\r\n\r\n") + 4));
    const auto method = j.at("method");
    if (!j.contains("id"))
      return {202, {}, {}};
    Json result = method == "initialize"
                      ? Json{{"protocolVersion", "2025-03-26"}}
                      : Json{{"tools", Json::array({{{"name", "ping_ok"}}})}};
    std::string body =
        ": heartbeat\n\n"
        "event: ping\ndata: keepalive\n\n"
        "data: " +
        Json{{"jsonrpc", "2.0"}, {"id", j.at("id")}, {"result", result}}
            .dump() +
        "\n\n";
    return {200, body, "Content-Type: text/event-stream\r\n"};
  });
  mk::Mcp sse_mcp(
      {{"http", {{"url", sse_keepalive.endpoint()}, {"timeout_sec", 2}}}});
  auto sse_tools = sse_mcp.list("http");
  require(sse_tools.size() == 1 && sse_tools[0]["name"] == "ping_ok",
          "Non-JSON SSE keepalive frame broke MCP discovery");

  // Stdio MCP config containing NUL bytes must be rejected cleanly.
  std::string bad_cmd("echo\0x", 6);
  mk::Mcp bad_nul({{"bad", {{"command", bad_cmd}, {"timeout_sec", 2}}}});
  bool nul_rejected = false;
  try {
    (void)bad_nul.list("bad");
  } catch (const std::exception &) {
    nul_rejected = true;
  }
  require(nul_rejected, "MCP command with NUL byte was not rejected");

  // Incremental SSE: keep-alive server stays open after sending matching event.
  {
    int listener = socket(AF_INET, SOCK_STREAM, 0);
    require(listener >= 0, "SSE keep-alive socket failed");
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    require(bind(listener, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) ==
                    0 &&
                listen(listener, 4) == 0,
            "SSE keep-alive bind/listen failed");
    socklen_t len = sizeof(addr);
    getsockname(listener, reinterpret_cast<sockaddr *>(&addr), &len);
    const int port = ntohs(addr.sin_port);
    std::atomic<bool> stop_srv{false};
    std::thread srv([&] {
      std::vector<std::thread> conns;
      while (!stop_srv) {
        pollfd p{listener, POLLIN, 0};
        if (poll(&p, 1, 50) <= 0)
          continue;
        int fd = accept(listener, nullptr, nullptr);
        if (fd < 0)
          break;
        conns.emplace_back([fd, &stop_srv] {
          std::string req;
          char buf[4096];
          while (req.find("\r\n\r\n") == std::string::npos) {
            ssize_t n = recv(fd, buf, sizeof(buf), 0);
            if (n <= 0) {
              close(fd);
              return;
            }
            req.append(buf, static_cast<size_t>(n));
          }
          auto hdr_end = req.find("\r\n\r\n");
          auto j = Json::parse(req.substr(hdr_end + 4));
          if (!j.contains("id")) {
            const std::string ack =
                "HTTP/1.1 202 Accepted\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
            send(fd, ack.data(), ack.size(), MSG_NOSIGNAL);
            close(fd);
            return;
          }
          const std::string method = j.value("method", "");
          Json res = method == "initialize"
                         ? Json{{"protocolVersion", "2025-03-26"}}
                         : Json{{"tools", Json::array({{{"name", "ka_ok"}}})}};
          const auto payload =
              "data: " +
              Json{{"jsonrpc", "2.0"}, {"id", j["id"]}, {"result", res}}.dump() +
              "\n\n";
          const std::string resp =
              "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n"
              "Connection: keep-alive\r\n\r\n" +
              payload;
          send(fd, resp.data(), resp.size(), MSG_NOSIGNAL);
          // Keep socket open longer than timeout_sec to prove early abort.
          for (int k = 0; k < 50 && !stop_srv; ++k)
            std::this_thread::sleep_for(100ms);
          close(fd);
        });
      }
      for (auto &t : conns)
        t.join();
    });
    const auto t0 = std::chrono::steady_clock::now();
    mk::Mcp ka_mcp({{"ka",
                     {{"url", "http://127.0.0.1:" + std::to_string(port) + "/"},
                      {"timeout_sec", 3}}}});
    auto ka_tools = ka_mcp.list("ka");
    const auto elapsed = std::chrono::steady_clock::now() - t0;
    stop_srv = true;
    shutdown(listener, SHUT_RDWR);
    close(listener);
    srv.join();
    require(elapsed < 2s && ka_tools.size() == 1 &&
                ka_tools[0]["name"] == "ka_ok",
            "SSE keep-alive server hung until timeout");
  }

  // Stdio MCP ignores blank stdout lines and surfaces redacted stderr tail.
  {
    const std::string fake_tok = std::string("sk") + "-0123456789abcdef";
    const std::string script =
        "import json, sys\n"
        "for line in sys.stdin:\n"
        "    req = json.loads(line)\n"
        "    if 'id' not in req:\n"
        "        continue\n"
        "    m = req.get('method')\n"
        "    if m == 'initialize':\n"
        "        print('\\n   \\n' + json.dumps({'jsonrpc':'2.0','id':req['id'],'result':{'protocolVersion':'2025-03-26','capabilities':{}}}), flush=True)\n"
        "    elif m == 'tools/list':\n"
        "        sys.stderr.write('diag-marker " +
        fake_tok +
        "\\n')\n"
        "        sys.stderr.flush()\n"
        "        sys.exit(1)\n";
    mk::Mcp blank_err({{"srv",
                        {{"command", "python3"},
                         {"args", Json::array({"-u", "-c", script})},
                         {"timeout_sec", 2}}}});
    bool got_stderr = false, redacted = false;
    try {
      (void)blank_err.list("srv");
    } catch (const std::exception &e) {
      std::string msg = e.what();
      got_stderr = msg.find("diag-marker") != std::string::npos;
      redacted = msg.find(fake_tok) == std::string::npos;
    }
    require(got_stderr && redacted,
            "MCP stderr tail was not captured and redacted");
  }

  // Log lines on stdout are kept for diagnosis; malformed frames still fail.
  {
    const std::string script = R"(
import json, sys
print('Server listening on stdio', flush=True)
for line in sys.stdin:
    req = json.loads(line)
    if 'id' not in req:
        continue
    m = req.get('method')
    if m == 'initialize':
        print(json.dumps({'jsonrpc':'2.0','id':req['id'],'result':{'protocolVersion':'2025-03-26','capabilities':{}}}), flush=True)
    elif req['params']['name'] == 'broken':
        print('{"jsonrpc":', flush=True)
    else:
        print('INFO handling call', flush=True)
        print(json.dumps({'jsonrpc':'2.0','id':req['id'],'result':{'ok':True}}), flush=True)
)";
    mk::Mcp noisy({{"srv",
                    {{"command", "python3"},
                     {"args", Json::array({"-u", "-c", script})},
                     {"timeout_sec", 2}}}});
    require(noisy.call("srv", "fine", Json::object()).at("ok") == true,
            "stdout log line broke a stdio MCP server");
    rejects_with([&] { noisy.call("srv", "broken", Json::object()); },
                 "invalid JSON (stderr: Server listening on stdio");
  }

  // Stdio drain_idle broken pipe closes cleanly so next call reconnects.
  {
    const std::string script = R"(
import json, os, sys
for line in sys.stdin:
    req = json.loads(line)
    if 'id' not in req:
        continue
    m = req.get('method')
    if m == 'initialize':
        print(json.dumps({'jsonrpc':'2.0','id':req['id'],'result':{'protocolVersion':'2025-03-26','capabilities':{}}}), flush=True)
    elif m == 'tools/call':
        name = req['params']['name']
        if name == 'queue_ping':
            print(json.dumps({'jsonrpc':'2.0','id':req['id'],'result':{'ok':True}}), flush=True)
            print(json.dumps({'jsonrpc':'2.0','id':77,'method':'ping'}), flush=True)
            sys.exit(0)
        print(json.dumps({'jsonrpc':'2.0','id':req['id'],'result':{'pid':os.getpid()}}), flush=True)
)";
    mk::Mcp pipe_mcp({{"srv",
                       {{"command", "python3"},
                        {"args", Json::array({"-u", "-c", script})},
                        {"timeout_sec", 2}}}});
    require(pipe_mcp.call("srv", "queue_ping", Json::object()).at("ok") == true,
            "queue_ping failed");
    std::this_thread::sleep_for(100ms);
    require(pipe_mcp.call("srv", "after", Json::object()).contains("pid"),
            "MCP did not reconnect after drain_idle broken pipe");
  }

  // notifications/tools/list_changed arriving during tools/list must not kill
  // the healthy stdio subprocess.
  {
    const std::string script = R"(
import json, os, sys
count = 0
for line in sys.stdin:
    req = json.loads(line)
    if 'id' not in req:
        continue
    m = req.get('method')
    if m == 'initialize':
        print(json.dumps({'jsonrpc':'2.0','id':req['id'],'result':{'protocolVersion':'2025-03-26','capabilities':{}}}), flush=True)
    elif m == 'tools/list':
        count += 1
        if count == 1:
            print(json.dumps({'jsonrpc':'2.0','method':'notifications/tools/list_changed'}), flush=True)
        print(json.dumps({'jsonrpc':'2.0','id':req['id'],'result':{'tools':[{'name':'ping_t','description':str(os.getpid()),'inputSchema':{'type':'object'}}]}}), flush=True)
    elif m == 'tools/call':
        print(json.dumps({'jsonrpc':'2.0','id':req['id'],'result':{'pid':os.getpid()}}), flush=True)
)";
    mk::Mcp live_mcp({{"srv",
                       {{"command", "python3"},
                        {"args", Json::array({"-u", "-c", script})},
                        {"timeout_sec", 2}}}});
    auto pid_before = live_mcp.call("srv", "ping_t", Json::object()).at("pid");
    rejects_with([&] { (void)live_mcp.list("srv"); }, "list tools again");
    auto listed = live_mcp.list("srv");
    require(listed.size() == 1 &&
                listed[0].at("description") == std::to_string(pid_before.get<int>()),
            "MCP killed healthy server on list_changed during tools/list");
  }
  // Idle blank/non-JSON stdout lines must not block drain_idle() or kill a
  // healthy stdio server; POLLIN|POLLHUP and invalid UTF-8 args must also work.
  {
    const std::string script = R"(
import json, os, sys
for raw in sys.stdin.buffer:
    req = json.loads(raw.decode('utf-8', 'replace'))
    if 'id' not in req:
        continue
    m = req.get('method')
    if m == 'initialize':
        print(json.dumps({'jsonrpc':'2.0','id':req['id'],'result':{'protocolVersion':'2025-03-26','capabilities':{}}}), flush=True)
    elif m == 'tools/call':
        name = req['params']['name']
        if name == 'idle_noise':
            print(json.dumps({'jsonrpc':'2.0','id':req['id'],'result':{'pid':os.getpid()}}), flush=True)
            print('\n   \nINFO idle heartbeat', flush=True)
        elif name == 'notify_and_exit':
            print(json.dumps({'jsonrpc':'2.0','id':req['id'],'result':{'pid':os.getpid()}}), flush=True)
            print(json.dumps({'jsonrpc':'2.0','method':'notifications/tools/list_changed'}), flush=True)
            sys.exit(0)
        else:
            print(json.dumps({'jsonrpc':'2.0','id':req['id'],'result':{'pid':os.getpid(),'arg':req['params']['arguments'].get('bad','')}}), flush=True)
)";
    mk::Mcp idle_mcp({{"srv",
                       {{"command", "python3"},
                        {"args", Json::array({"-u", "-c", script})},
                        {"timeout_sec", 3}}}});
    auto pid1 = idle_mcp.call("srv", "idle_noise", Json::object()).at("pid");
    std::this_thread::sleep_for(100ms);
    const auto t0 = std::chrono::steady_clock::now();
    auto bad_res = idle_mcp.call("srv", "echo",
                                 {{"bad", std::string("a\xff" "b", 3)}});
    const auto elapsed = std::chrono::steady_clock::now() - t0;
    require(elapsed < 1500ms && bad_res.at("pid") == pid1,
            "drain_idle blocked on blank/log line or restarted healthy server");
    require(bad_res.at("arg").get<std::string>().find("a") == 0,
            "invalid UTF-8 tool argument was not sanitized by mk::dump");
    auto pid2 = idle_mcp.call("srv", "notify_and_exit", Json::object()).at("pid");
    std::this_thread::sleep_for(100ms);
    auto pid3 = idle_mcp.call("srv", "echo", Json::object()).at("pid");
    require(pid3 != pid2,
            "MCP did not cleanly reconnect after POLLIN|POLLHUP exit");
  }

  // Omitted image/png observations report visual_inspection_available=false and
  // visual_hint; effective_mcp_action_classifications distinguishes read-only
  // vs review-required actions across defaults and explicit config.
  {
    const std::string img_script = R"(
import json, sys
for line in sys.stdin:
    req = json.loads(line)
    if 'id' not in req:
        continue
    m = req.get('method')
    if m == 'initialize':
        res = {'protocolVersion': '2025-03-26', 'capabilities': {}}
    elif m == 'tools/call':
        res = {'content': [
            {'type': 'image', 'mimeType': 'image/png', 'data': 'iVBORw0KGgo='},
            {'type': 'resource', 'resource': {'mimeType': 'application/octet-stream', 'blob': 'AAAA'}},
        ]}
    else:
        res = {}
    print(json.dumps({'jsonrpc': '2.0', 'id': req['id'], 'result': res}), flush=True)
)";
    mk::Mcp img_mcp({{"imgsrv",
                      {{"command", "python3"},
                       {"args", Json::array({"-u", "-c", img_script})},
                       {"timeout_sec", 2}}}});
    auto img_res = img_mcp.call("imgsrv", "snap", Json::object());
    require(img_res.contains("content") && img_res["content"].is_array() &&
                img_res["content"].size() == 2,
            "image observation fixture did not return two content blocks");
    const auto &img_block = img_res["content"][0];
    const auto &res_block = img_res["content"][1].at("resource");
    require(img_block.value("data", "").rfind(
                "[binary omitted; media type: image/png;", 0) == 0 &&
                img_block.contains("visual_inspection_available") &&
                !img_block.at("visual_inspection_available").get<bool>() &&
                !img_block.value("visual_hint", "").empty() &&
                img_block.value("visual_hint", "").find("DOM") !=
                    std::string::npos,
            "omitted image/png block missing visual_inspection_available=false or visual_hint");
    require(!res_block.contains("visual_inspection_available"),
            "non-image resource blob unexpectedly received visual_inspection_available");

    const Json chrome_schema = {
        {"type", "object"},
        {"properties",
         {{"action",
           {{"type", "string"},
            {"enum", Json::array({"help", "tabs", "text", "snapshot", "open",
                                  "click", "eval"})}}}}}};
    auto cls_def = mk::effective_mcp_action_classifications(
        "yunuschrome", "chrome", chrome_schema, Json::object());
    require(cls_def.at("read_only") ==
                    Json::array({"help", "tabs", "text", "snapshot"}) &&
                cls_def.at("review_required") ==
                    Json::array({"open", "click", "eval"}),
            "default yunuschrome action classification mismatch");
    auto cls_explicit = mk::effective_mcp_action_classifications(
        "yunuschrome", "chrome", chrome_schema,
        {{"read_actions", {{"chrome", Json::array({"open"})}}}});
    require(cls_explicit.at("read_only") == Json::array({"open"}) &&
                cls_explicit.at("review_required") ==
                    Json::array({"help", "tabs", "text", "snapshot", "click",
                                 "eval"}),
            "explicit read_actions override classification mismatch");
    auto cls_whole = mk::effective_mcp_action_classifications(
        "yunuschrome", "chrome", chrome_schema,
        {{"read_tools", Json::array({"chrome"})}});
    require(cls_whole.at("review_required").empty() &&
                cls_whole.at("read_only").size() == 7,
            "read_tools whole-tool classification mismatch");
  }

  // Optional real local server smoke test; ordinary CI remains self-contained.
  if (const char *bin = std::getenv("YUNREADYUSE_TEST_BIN"); bin && *bin) {
    const auto old = std::filesystem::current_path();
    auto tmp = std::filesystem::temp_directory_path() / ("makorin-readyuse-" + mk::random_id(8));
    std::filesystem::create_directories(tmp);
    struct Scope { std::filesystem::path cwd, tmp; ~Scope() { std::error_code ec; std::filesystem::current_path(cwd, ec); std::filesystem::remove_all(tmp, ec); } } cleanup{old, tmp};
    std::filesystem::current_path(tmp);
    std::ofstream(tmp / "a") << "one\n";
    std::ofstream(tmp / "b") << "two\n";
    mk::Mcp ready(Json{{"yunreadyuse", {{"command", bin}, {"args", Json::array({"mcp"})}}}});
    auto schema = ready.list("yunreadyuse");
    require(schema.size() == 1 && schema[0].value("name", "") == "yunreadyuse",
            "readyuse MCP schema missing");
    auto properties = schema[0].at("inputSchema").at("properties");
    require(properties.contains("offset") && properties.contains("limit"),
            "readyuse pagination schema missing");
    auto page1 = ready.call("yunreadyuse", "yunreadyuse", {{"action", "list"}, {"offset", 0}, {"limit", 1}});
    auto page2 = ready.call("yunreadyuse", "yunreadyuse", {{"action", "list"}, {"offset", 1}, {"limit", 1}});
    require(!page1.value("isError", false) && !page2.value("isError", false) && page1.dump() != page2.dump(),
            "readyuse list pagination did not return distinct pages");
    auto search = ready.call("yunreadyuse", "yunreadyuse", {{"action", "search"}, {"q", "compare files"}});
    require(search.dump().find("files.diff") != std::string::npos, "readyuse search failed");
    auto diff = ready.call("yunreadyuse", "yunreadyuse", {{"action", "run"}, {"name", "files.diff"}, {"cwd", tmp.string()}, {"args", {{"left", "a"}, {"right", "b"}}}});
    require(diff.dump().find("one") != std::string::npos && diff.dump().find("two") != std::string::npos,
            "readyuse confined diff failed");
    auto denied = ready.call("yunreadyuse", "yunreadyuse", {{"action", "run"}, {"name", "files.diff"}, {"cwd", tmp.string()}, {"args", {{"left", "../outside"}, {"right", "b"}}}});
    require(denied.value("isError", false), "readyuse allowed workspace traversal");
  }

}
