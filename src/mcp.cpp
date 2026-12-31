#include "mcp.hpp"
#include "runtime.hpp"
#include "version.hpp"
#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <curl/curl.h>
#include <fcntl.h>
#include <map>
#include <poll.h>
#include <set>
#include <signal.h>
#include <spawn.h>
#include <stdexcept>
#include <sys/socket.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>
extern char **environ;
namespace mk {
namespace {
using Clock = std::chrono::steady_clock;
constexpr size_t max_message = 8 * 1024 * 1024;
constexpr size_t max_discovery_bytes = 16 * 1024 * 1024;
constexpr size_t max_discovery_items = 1024;
constexpr auto protocol_version = "2025-03-26";
void check_interrupt() {
  if (interrupted)
    throw std::runtime_error("MCP request interrupted");
}
long remaining_ms(Clock::time_point end) {
  check_interrupt();
  const auto ms =
      std::chrono::ceil<std::chrono::milliseconds>(end - Clock::now()).count();
  if (ms <= 0)
    throw std::runtime_error("MCP request timed out");
  return static_cast<long>(ms);
}
struct Discovery {
  Clock::time_point end;
  size_t bytes_left = max_discovery_bytes;
  bool consume(size_t bytes) {
    if (bytes > bytes_left)
      return false;
    bytes_left -= bytes;
    return true;
  }
};
std::string err(const char *s) {
  return std::string(s) + ": " + std::strerror(errno);
}
struct Fd {
  int n = -1;
  ~Fd() {
    if (n >= 0)
      close(n);
  }
  Fd() = default;
  explicit Fd(int x) : n(x) {}
  Fd(const Fd &) = delete;
  Fd &operator=(const Fd &) = delete;
  int release() {
    int x = n;
    n = -1;
    return x;
  }
};
int wait_fd(int fd, short events, Clock::time_point end) {
  for (;;) {
    const auto ms = remaining_ms(end);
    pollfd p{fd, events, 0};
    int r = poll(&p, 1, static_cast<int>(std::min<long long>(ms, 100)));
    if (r < 0 && errno != EINTR)
      throw std::runtime_error(err("MCP poll"));
    if (r > 0) {
      if (p.revents & events)
        return p.revents;
      throw std::runtime_error("MCP server disconnected");
    }
  }
}
struct RpcError : std::runtime_error {
  using std::runtime_error::runtime_error;
};
struct Connection {
  Json config;
  pid_t pid = -1;
  Fd input, output;
  std::string buffer, session, version = protocol_version;
  long timeout = 30;
  uint64_t next_id = 0;
  bool ready = false;
  uint64_t generation = 0;
  uint64_t schema_revision = 0;
  void observe(const Json &j) {
    if (j.is_object() &&
        j.value("method", std::string()) ==
            "notifications/tools/list_changed" &&
        !j.contains("id"))
      ++schema_revision;
  }
  explicit Connection(Json c) : config(std::move(c)) {
    if (!config.is_object())
      throw std::runtime_error("MCP server configuration must be an object");
    timeout = config.value("timeout_sec", 30L);
    if (timeout < 1 || timeout > 3600)
      throw std::runtime_error("MCP timeout_sec must be 1..3600");
    if (config.contains("command") == config.contains("url"))
      throw std::runtime_error(
          "MCP server requires exactly one of command or url");
  }
  ~Connection() { stop(); }
  void stop() noexcept {
    if (input.n >= 0) {
      close(input.n);
      input.n = -1;
    }
    if (output.n >= 0) {
      close(output.n);
      output.n = -1;
    }
    if (pid > 0) {
      int status;
      pid_t r = waitpid(pid, &status, WNOHANG);
      if (r == 0) {
        if (kill(-pid, SIGTERM) != 0 && (errno == ESRCH || errno == EPERM))
          kill(pid, SIGTERM);
        for (int i = 0; i < 20; i++) {
          r = waitpid(pid, &status, WNOHANG);
          if (r != 0)
            break;
          std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        if (r == 0) {
          if (kill(-pid, SIGKILL) != 0 && (errno == ESRCH || errno == EPERM))
            kill(pid, SIGKILL);
          while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
          }
        }
      }
      pid = -1;
    }
    ready = false;
    buffer.clear();
    session.clear();
  }
  void start() {
    std::string cmd = config.at("command").get<std::string>();
    if (cmd.empty() || cmd.find('\0') != std::string::npos)
      throw std::runtime_error("MCP command is empty or invalid");
    std::vector<std::string> strings{cmd};
    if (config.contains("args")) {
      if (!config["args"].is_array())
        throw std::runtime_error("MCP args must be an array");
      for (auto &a : config["args"]) {
        auto val = a.get<std::string>();
        if (val.find('\0') != std::string::npos)
          throw std::runtime_error("invalid MCP argument");
        strings.push_back(std::move(val));
      }
    }
    std::vector<char *> argv;
    for (auto &s : strings)
      argv.push_back(s.data());
    argv.push_back(nullptr);
    std::map<std::string, std::string> env;
    auto inherit = [&](const std::string &key) {
      if (const char *value = getenv(key.c_str()))
        env[key] = value;
    };
    for (const char *key : {"PATH", "HOME", "LANG", "LC_ALL", "TMPDIR"})
      inherit(key);
    if (config.contains("pass_env")) {
      if (!config["pass_env"].is_array())
        throw std::runtime_error("MCP pass_env must be an array");
      for (const auto &item : config["pass_env"]) {
        auto key = item.get<std::string>();
        if (key.empty() || key.find('=') != std::string::npos ||
            key.find('\0') != std::string::npos)
          throw std::runtime_error("invalid MCP environment variable name");
        inherit(key);
      }
    }
    if (config.contains("env")) {
      if (!config["env"].is_object())
        throw std::runtime_error("MCP env must be an object");
      for (auto it = config["env"].begin(); it != config["env"].end(); ++it) {
        if (it.key().empty() || it.key().find('=') != std::string::npos ||
            it.key().find('\0') != std::string::npos)
          throw std::runtime_error("invalid MCP environment variable name");
        auto val = it.value().get<std::string>();
        if (val.find('\0') != std::string::npos)
          throw std::runtime_error("invalid MCP environment variable value");
        env[it.key()] = std::move(val);
      }
    }
    std::vector<std::string> es;
    for (auto &[k, v] : env)
      es.push_back(k + "=" + v);
    std::vector<char *> ep;
    for (auto &s : es)
      ep.push_back(s.data());
    ep.push_back(nullptr);
    int a[2], b[2];
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, a) < 0)
      throw std::runtime_error(err("MCP socketpair"));
    Fd a0(a[0]), a1(a[1]);
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, b) < 0)
      throw std::runtime_error(err("MCP socketpair"));
    Fd b0(b[0]), b1(b[1]);
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_adddup2(&actions, a1.n, STDIN_FILENO);
    posix_spawn_file_actions_adddup2(&actions, b1.n, STDOUT_FILENO);
    posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null",
                                     O_WRONLY, 0);
    posix_spawn_file_actions_addclosefrom_np(&actions, 3);
    posix_spawnattr_t attr;
    posix_spawnattr_init(&attr);
    posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETPGROUP);
    posix_spawnattr_setpgroup(&attr, 0);
    int rc = posix_spawnp(&pid, cmd.c_str(), &actions, &attr, argv.data(),
                          ep.data());
    posix_spawnattr_destroy(&attr);
    posix_spawn_file_actions_destroy(&actions);
    if (rc) {
      pid = -1;
      throw std::runtime_error("MCP spawn: " + std::string(std::strerror(rc)));
    }
    input.n = a0.release();
    output.n = b0.release();
  }
  void write_line(const Json &j, Clock::time_point end) {
    std::string s = j.dump() + "\n";
    size_t off = 0;
    while (off < s.size()) {
      wait_fd(input.n, POLLOUT, end);
      ssize_t n = send(input.n, s.data() + off, s.size() - off,
                       MSG_NOSIGNAL | MSG_DONTWAIT);
      if (n < 0 && (errno == EINTR || errno == EAGAIN))
        continue;
      if (n <= 0)
        throw std::runtime_error(err("MCP write"));
      off += static_cast<size_t>(n);
    }
  }
  Json read_message(Clock::time_point end, Discovery *discovery) {
    // A page can span thousands of reads. Scan each byte only once.
    size_t scanned = 0;
    for (;;) {
      remaining_ms(end);
      auto pos = buffer.find('\n', scanned);
      scanned = buffer.size();
      if (pos != std::string::npos) {
        if (pos > max_message)
          throw std::runtime_error("MCP message exceeds size limit");
        if (discovery && !discovery->consume(pos + 1))
          throw std::runtime_error("MCP discovery exceeds response byte limit");
        std::string line = buffer.substr(0, pos);
        buffer.erase(0, pos + 1);
        try {
          return Json::parse(line);
        } catch (const std::exception &) {
          throw std::runtime_error("MCP server sent invalid JSON");
        }
      }
      if (buffer.size() > max_message)
        throw std::runtime_error("MCP message exceeds size limit");
      if (discovery && buffer.size() >= discovery->bytes_left)
        throw std::runtime_error("MCP discovery exceeds response byte limit");
      wait_fd(output.n, POLLIN, end);
      char data[4096];
      ssize_t n = read(output.n, data, sizeof(data));
      if (n < 0 && errno == EINTR)
        continue;
      if (n <= 0)
        throw std::runtime_error("MCP server closed stdout");
      buffer.append(data, static_cast<size_t>(n));
    }
  }
  struct Body {
    std::string text;
    Discovery *discovery;
    const char *error = nullptr;
  };
  struct Headers {
    std::string session;
    std::string content_type;
  };
  static size_t body_cb(char *p, size_t s, size_t n, void *ctx) {
    auto &body = *static_cast<Body *>(ctx);
    if (s && n > SIZE_MAX / s)
      return 0;
    const size_t count = s * n;
    if (count > max_message - body.text.size()) {
      body.error = "MCP message exceeds size limit";
      return 0;
    }
    if (body.discovery && !body.discovery->consume(count)) {
      body.error = "MCP discovery exceeds response byte limit";
      return 0;
    }
    body.text.append(p, count);
    return count;
  }
  static size_t header_cb(char *p, size_t s, size_t n, void *ctx) {
    if (s && n > SIZE_MAX / s)
      return 0;
    size_t count = s * n;
    auto &headers = *static_cast<Headers *>(ctx);
    std::string line(p, count);
    auto colon = line.find(':');
    if (colon != std::string::npos) {
      std::string key = line.substr(0, colon);
      for (char &c : key)
        if (c >= 'A' && c <= 'Z')
          c += 'a' - 'A';
      auto v = line.substr(colon + 1);
      auto first = v.find_first_not_of(" \t");
      auto last = v.find_last_not_of(" \t\r\n");
      if (first != std::string::npos) {
        std::string val = v.substr(first, last - first + 1);
        if (key == "mcp-session-id")
          headers.session = std::move(val);
        else if (key == "content-type") {
          for (char &c : val)
            if (c >= 'A' && c <= 'Z')
              c += 'a' - 'A';
          headers.content_type = std::move(val);
        }
      }
    }
    return count;
  }
  static int progress(void *, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
    return interrupted ? 1 : 0;
  }
  Json http(const Json &request, bool notification, Clock::time_point end,
            Discovery *discovery) {
    static const int initialized = []() {
      return curl_global_init(CURL_GLOBAL_DEFAULT);
    }();
    if (initialized != CURLE_OK)
      throw std::runtime_error("MCP curl initialization failed");
    CURL *curl = curl_easy_init();
    if (!curl)
      throw std::runtime_error("MCP curl allocation failed");
    struct Guard {
      CURL *p;
      curl_slist *h = nullptr;
      ~Guard() {
        curl_slist_free_all(h);
        curl_easy_cleanup(p);
      }
    } guard{curl};
    auto add = [&](const std::string &h) {
      auto *p = curl_slist_append(guard.h, h.c_str());
      if (!p)
        throw std::runtime_error("MCP header allocation failed");
      guard.h = p;
    };
    add("Content-Type: application/json");
    add("Accept: application/json, text/event-stream");
    if (!session.empty())
      add("Mcp-Session-Id: " + session);
    if (request.at("method") != "initialize")
      add("MCP-Protocol-Version: " + version);
    if (config.contains("bearer_token_env")) {
      auto name = config.at("bearer_token_env").get<std::string>();
      const char *token = getenv(name.c_str());
      if (!token || !*token)
        throw std::runtime_error(
            "MCP bearer token environment variable is missing");
      std::string t(token);
      if (t.find_first_of("\r\n") != std::string::npos)
        throw std::runtime_error("invalid MCP bearer token");
      add("Authorization: Bearer " + t);
    }
    std::string url = config.contains("url") && config["url"].is_string()
                          ? config["url"].get<std::string>()
                          : "",
                payload = request.dump();
    Headers headers;
    Body response{"", discovery};
    if (url.empty() || url.find_first_of("\r\n\t ") != std::string::npos)
      throw std::runtime_error("invalid MCP URL");
    CURLU *u = curl_url();
    if (!u)
      throw std::runtime_error("cannot parse MCP URL");
    std::unique_ptr<CURLU, decltype(&curl_url_cleanup)> uholder(
        u, curl_url_cleanup);
    if (curl_url_set(u, CURLUPART_URL, url.c_str(), 0) != CURLUE_OK)
      throw std::runtime_error("invalid MCP URL");
    auto part = [&](CURLUPart p) {
      char *x = nullptr;
      if (curl_url_get(u, p, &x, 0) != CURLUE_OK)
        return std::string();
      std::unique_ptr<char, decltype(&curl_free)> q(x, curl_free);
      return std::string(x);
    };
    auto scheme = part(CURLUPART_SCHEME), host = part(CURLUPART_HOST);
    if (!part(CURLUPART_USER).empty() || !part(CURLUPART_PASSWORD).empty() ||
        host.empty())
      throw std::runtime_error("invalid MCP URL authority");
    if (host == "localhost") {
      if (curl_url_set(u, CURLUPART_HOST, "127.0.0.1", 0) != CURLUE_OK)
        throw std::runtime_error("invalid MCP loopback URL");
      url = part(CURLUPART_URL);
      host = "127.0.0.1";
    }
    bool local = (host == "127.0.0.1" || host == "[::1]");
    if (scheme != "https" && !(scheme == "http" && local))
      throw std::runtime_error("Remote MCP requires HTTPS");
    if (local)
      curl_easy_setopt(curl, CURLOPT_NOPROXY, "*");
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_POST, 1L);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, payload.c_str());
    curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE,
                     static_cast<long>(payload.size()));
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, guard.h);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, body_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &response);
    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, header_cb);
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, &headers);
    const long rem = remaining_ms(end);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, rem);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, std::min<long>(rem, 15000L));
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 0L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, progress);
    CURLcode rc = curl_easy_perform(curl);
    if (rc != CURLE_OK) {
      check_interrupt();
      if (response.error)
        throw std::runtime_error(response.error);
      if (rc == CURLE_OPERATION_TIMEDOUT)
        throw std::runtime_error("MCP request timed out");
      throw std::runtime_error("MCP HTTP: " +
                               std::string(curl_easy_strerror(rc)));
    }
    long status = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
    if (status < 200 || status >= 300)
      throw std::runtime_error("MCP HTTP status " + std::to_string(status));
    if (!headers.session.empty())
      session = headers.session;
    if (notification)
      return nullptr;
    const auto &body = response.text;
    const bool is_sse = headers.content_type.starts_with("text/event-stream");
    try {
      if (is_sse) {
        std::string data;
        Json matched;
        size_t pos = 0;
        while (pos < body.size()) {
          auto end = body.find('\n', pos);
          if (end == std::string::npos)
            end = body.size();
          auto line = body.substr(pos, end - pos);
          if (!line.empty() && line.back() == '\r')
            line.pop_back();
          if (line.rfind("data:", 0) == 0) {
            auto part = line.substr(5);
            if (!part.empty() && part[0] == ' ')
              part.erase(0, 1);
            if (!data.empty())
              data += '\n';
            data += part;
          }
          if (line.empty() && !data.empty()) {
            auto j = Json::parse(data, nullptr, false);
            if (j.is_object()) {
              observe(j);
              if (j.contains("id") && j["id"] == request["id"])
                matched = std::move(j);
            }
            data.clear();
          }
          pos = end + 1;
        }
        if (!data.empty()) {
          auto j = Json::parse(data, nullptr, false);
          if (j.is_object()) {
            observe(j);
            if (j.contains("id") && j["id"] == request["id"])
              matched = std::move(j);
          }
        }
        if (!matched.is_null())
          return matched;
        throw std::runtime_error("MCP HTTP stream ended without response");
      }
      return Json::parse(body);
    } catch (const Json::exception &) {
      throw std::runtime_error("MCP HTTP response is invalid JSON");
    }
  }
  Json request(const std::string &method, const Json &params,
               bool notification = false, Discovery *discovery = nullptr) try {
    auto end = Clock::now() + std::chrono::seconds(timeout);
    if (discovery)
      end = std::min(end, discovery->end);
    remaining_ms(end);
    Json j = {{"jsonrpc", "2.0"}, {"method", method}, {"params", params}};
    const auto id = ++next_id;
    if (!notification)
      j["id"] = id;
    Json response;
    if (config.contains("url"))
      response = http(j, notification, end, discovery);
    else {
      write_line(j, end);
      if (notification)
        return nullptr;
      for (;;) {
        response = read_message(end, discovery);
        observe(response);
        if (response.is_object() && response.contains("id") &&
            response["id"] == id &&
            (response.contains("result") || response.contains("error")))
          break;
        reply_to_server(response, end);
      }
    }
    remaining_ms(end);
    if (notification)
      return nullptr;
    if (!response.is_object() ||
        response.value("jsonrpc", std::string()) != "2.0" ||
        !response.contains("id") || response["id"] != id)
      throw std::runtime_error("invalid MCP JSON-RPC response");
    if (response.contains("error"))
      throw RpcError("MCP error: " + response["error"].dump());
    if (!response.contains("result") || !response["result"].is_object())
      throw std::runtime_error("MCP response has no result object");
    return response["result"];
  } catch (const RpcError &e) {
    throw std::runtime_error("MCP " + method + ": " + e.what());
  } catch (const std::exception &e) {
    stop();
    throw std::runtime_error("MCP " + method + ": " + e.what());
  }
  void reply_to_server(const Json &request, Clock::time_point end) {
    if (!request.contains("id") || !request.contains("method"))
      return;
    Json response = {{"jsonrpc", "2.0"}, {"id", request["id"]}};
    if (request.at("method") == "ping")
      response["result"] = Json::object();
    else
      response["error"] = {{"code", -32601},
                           {"message", "Client method not supported"}};
    write_line(response, end);
  }
  // Observe queued list changes before dispatch. Once a frame starts, give
  // it the same bounded read and reply handling as an in-flight request.
  void drain_idle() {
    if (!ready || config.contains("url"))
      return;
    Discovery pending{Clock::now() + std::chrono::seconds(timeout)};
    try {
      for (;;) {
        remaining_ms(pending.end);
        if (buffer.empty()) {
          pollfd fd{output.n, POLLIN, 0};
          auto n = poll(&fd, 1, 0);
          if (n < 0 && errno == EINTR)
            continue;
          if (n < 0)
            throw std::runtime_error(err("MCP poll"));
          if (n == 0)
            break;
          if (fd.revents & (POLLHUP | POLLERR | POLLNVAL)) {
            stop();
            break;
          }
        }
        auto event = read_message(pending.end, &pending);
        observe(event);
        reply_to_server(event, pending.end);
      }
    } catch (...) {
      stop();
      throw;
    }
  }
  void init(Discovery *discovery = nullptr) {
    // An idle stdio server may exit cleanly between calls. Reconnect only
    // before dispatch, never after a request might have reached the server.
    if (ready && pid > 0) {
      pollfd fd{output.n, POLLIN, 0};
      if (poll(&fd, 1, 0) > 0 && (fd.revents & (POLLHUP | POLLERR | POLLNVAL)))
        stop();
    }
    if (ready)
      return;
    try {
      check_interrupt();
      version = protocol_version;
      if (config.contains("command"))
        start();
      auto r = request(
          "initialize",
          {{"protocolVersion", version},
           {"capabilities", Json::object()},
           {"clientInfo", {{"name", "makorin"}, {"version", MAKORIN_VERSION}}}},
          false, discovery);
      if (!r.contains("protocolVersion") || !r["protocolVersion"].is_string())
        throw std::runtime_error("MCP initialize missing protocol version");
      version = r["protocolVersion"].get<std::string>();
      if (version.empty() || version.size() > 32 ||
          version.find_first_not_of("0123456789-") != std::string::npos)
        throw std::runtime_error("MCP initialize invalid protocol version");
      request("notifications/initialized", Json::object(), true, discovery);
      ready = true;
      ++generation;
    } catch (...) {
      stop();
      throw;
    }
  }
};
} // namespace
struct Mcp::Impl {
  Json servers;
  std::map<std::string, std::unique_ptr<Connection>> connections;
  struct Snapshot {
    std::map<std::string, Json> listed;
    std::set<std::string> stale, removed;
    uint64_t generation = 0, revision = 0;
  };
  std::map<std::string, Snapshot> snapshots;
  explicit Impl(Json s) : servers(std::move(s)) {
    if (!servers.is_object())
      throw std::runtime_error("MCP servers must be an object");
  }
  Connection &get(const std::string &name) {
    if (!servers.contains(name))
      throw std::runtime_error("unknown MCP server: " + name);
    auto &p = connections[name];
    if (!p)
      p = std::make_unique<Connection>(servers[name]);
    return *p;
  }
};
Mcp::Mcp(const Json &servers) : impl_(std::make_unique<Impl>(servers)) {}
Mcp::~Mcp() = default;
namespace {
Json discover(Connection &c) {
  Discovery discovery{Clock::now() + std::chrono::seconds(c.timeout)};
  try {
    c.init(&discovery);
    const auto revision = c.schema_revision;
    Json out = Json::array();
    std::set<std::string> cursors, names;
    Json params = Json::object();
    for (size_t page = 0; page < 1000; ++page) {
      Json r = c.request("tools/list", params, false, &discovery);
      if (!r.contains("tools") || !r["tools"].is_array())
        throw std::runtime_error("MCP tools/list missing tools array");
      if (r["tools"].size() > max_discovery_items - out.size())
        throw std::runtime_error("MCP discovery exceeds tool item limit");
      for (auto &t : r["tools"]) {
        if (!t.is_object() || !t.contains("name") || !t["name"].is_string() ||
            t["name"].get<std::string>().empty())
          throw std::runtime_error("invalid MCP tool name");
        const auto name = t["name"].get<std::string>();
        if (name.size() > 128 ||
            !std::all_of(name.begin(), name.end(), [](unsigned char ch) {
              return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                     (ch >= '0' && ch <= '9') || ch == '_' || ch == '-' ||
                     ch == '.';
            }))
          throw std::runtime_error("invalid MCP tool name");
        if (!names.insert(name).second)
          throw std::runtime_error("duplicate MCP tool name");
        out.push_back(std::move(t));
      }
      remaining_ms(discovery.end);
      if (!r.contains("nextCursor") || r["nextCursor"].is_null()) {
        if (c.schema_revision != revision)
          throw std::runtime_error(
              "MCP tools changed during discovery; list tools again");
        return out;
      }
      if (!r["nextCursor"].is_string() ||
          r["nextCursor"].get<std::string>().empty())
        throw std::runtime_error("invalid MCP cursor");
      auto cursor = r["nextCursor"].get<std::string>();
      if (!cursors.insert(cursor).second)
        throw std::runtime_error("repeated MCP cursor");
      params = {{"cursor", cursor}};
    }
    throw std::runtime_error("MCP pagination limit exceeded");
  } catch (const std::exception &e) {
    c.stop();
    throw std::runtime_error("MCP discovery: " + std::string(e.what()));
  }
}
} // namespace

static std::map<std::string, Json> tool_map(const Json &tools) {
  std::map<std::string, Json> result;
  for (const auto &tool : tools)
    if (tool.is_object() && tool.contains("name") && tool["name"].is_string())
      result.emplace(tool["name"].get<std::string>(), tool);
  return result;
}
Json Mcp::list(const std::string &server) {
  auto &c = impl_->get(server);
  auto tools = discover(c);
  auto &snapshot = impl_->snapshots[server];
  auto listed = tool_map(tools);
  for (const auto &[name, ignored] : snapshot.listed)
    if (!listed.contains(name))
      snapshot.removed.insert(name);
  for (const auto &[name, ignored] : listed)
    snapshot.removed.erase(name);
  snapshot.listed = std::move(listed);
  snapshot.stale.clear();
  snapshot.generation = c.generation;
  snapshot.revision = c.schema_revision;
  return tools;
}
Json Mcp::call(const std::string &server, const std::string &tool,
               const Json &args, const std::function<void()> &before_dispatch) {
  if (!args.is_object())
    throw std::runtime_error("MCP tool arguments must be an object");
  auto &c = impl_->get(server);
  c.init();
  c.drain_idle();
  c.init();
  auto found = impl_->snapshots.find(server);
  if (found != impl_->snapshots.end()) {
    auto &snapshot = found->second;
    if (snapshot.generation != c.generation ||
        snapshot.revision != c.schema_revision) {
      auto current = tool_map(discover(c));
      const auto discovered_revision = c.schema_revision;
      c.drain_idle();
      if (!c.ready || c.schema_revision != discovered_revision)
        throw std::runtime_error(
            "MCP tools changed during discovery; list tools again");
      for (const auto &[name, old_tool] : snapshot.listed) {
        auto now = current.find(name);
        if (now == current.end() || now->second != old_tool)
          snapshot.stale.insert(name);
      }
      snapshot.generation = c.generation;
      snapshot.revision = c.schema_revision;
    }
    if (snapshot.stale.contains(tool) || snapshot.removed.contains(tool))
      throw std::runtime_error(
          "MCP tool changed or was removed; list tools again before calling: " +
          tool);
  }
  if (before_dispatch)
    before_dispatch();
  auto result = c.request("tools/call", {{"name", tool}, {"arguments", args}});
  if (result.contains("content") && result["content"].is_array()) {
    auto omit = [](Json &object, const char *key) {
      if (!object.is_object() || !object.contains(key) ||
          !object[key].is_string())
        return;
      const auto size = object[key].get_ref<const std::string &>().size();
      const auto mime =
          object.contains("mimeType") && object["mimeType"].is_string()
              ? object["mimeType"].get<std::string>()
              : "unknown";
      object[key] = "[binary omitted; media type: " + mime +
                    "; encoded bytes: " + std::to_string(size) + "]";
    };
    for (auto &block : result["content"]) {
      if (!block.is_object())
        continue;
      const auto type = block.value("type", std::string());
      if (type == "image" || type == "audio")
        omit(block, "data");
      if (type == "resource" && block.contains("resource"))
        omit(block["resource"], "blob");
    }
  }
  return result;
}
} // namespace mk
