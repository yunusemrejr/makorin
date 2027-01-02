#include "mcp.hpp"
#include "provider.hpp"
#include "raii.hpp"
#include "runtime.hpp"
#include "state.hpp"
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
constexpr size_t max_stderr_tail = 4096;
constexpr auto protocol_version = "2025-03-26";
void check_interrupt() {
  if (transport_cancelled())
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
struct RpcError : std::runtime_error {
  using std::runtime_error::runtime_error;
};
struct BrokenPipe : std::runtime_error {
  using std::runtime_error::runtime_error;
};
struct ToolsChangedError : std::runtime_error {
  using std::runtime_error::runtime_error;
};
// A 404 for a request carrying a session ID: the server forgot the session.
struct SessionExpired : std::runtime_error {
  using std::runtime_error::runtime_error;
};
struct Connection {
  Json config;
  pid_t pid = -1;
  Fd input, output, stderr_fd;
  std::string buffer, stderr_tail, session, version = protocol_version;
  long timeout = 30;
  uint64_t next_id = 0;
  bool ready = false;
  uint64_t generation = 0;
  uint64_t schema_revision = 0;
  void drain_stderr() noexcept {
    if (stderr_fd.n < 0)
      return;
    char buf[4096];
    size_t total = 0;
    while (total < 65536) {
      ssize_t n = read(stderr_fd.n, buf, sizeof(buf));
      if (n < 0 && errno == EINTR)
        continue;
      if (n == 0) {
        close(stderr_fd.release());
        break;
      }
      if (n < 0) {
        if (errno != EAGAIN && errno != EWOULDBLOCK)
          close(stderr_fd.release());
        break;
      }
      stderr_tail.append(buf, static_cast<size_t>(n));
      if (stderr_tail.size() > max_stderr_tail)
        stderr_tail.erase(0, stderr_tail.size() - max_stderr_tail);
      total += static_cast<size_t>(n);
    }
  }
  std::string with_stderr(const std::string &msg) {
    drain_stderr();
    auto snippet = clipped(safe(redact(trim(stderr_tail))), max_stderr_tail);
    if (snippet.empty())
      return msg;
    return msg + " (stderr: " + snippet + ")";
  }
  int wait_io(int fd, short events, Clock::time_point end) {
    for (;;) {
      drain_stderr();
      const auto ms = remaining_ms(end);
      pollfd p[2]{{fd, events, 0}, {stderr_fd.n, POLLIN, 0}};
      nfds_t nfds = stderr_fd.n >= 0 ? 2 : 1;
      int r = poll(p, nfds, static_cast<int>(std::min<long long>(ms, 100)));
      if (r < 0 && errno != EINTR)
        throw std::runtime_error(err("MCP poll"));
      if (r > 0) {
        if (nfds == 2 && (p[1].revents & (POLLIN | POLLHUP | POLLERR)))
          drain_stderr();
        if (p[0].revents & events)
          return p[0].revents;
        if (p[0].revents & (POLLHUP | POLLERR | POLLNVAL))
          throw BrokenPipe(with_stderr("MCP server disconnected"));
      }
    }
  }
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
    drain_stderr();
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
    drain_stderr();
    if (stderr_fd.n >= 0) {
      close(stderr_fd.n);
      stderr_fd.n = -1;
    }
    ready = false;
    buffer.clear();
    stderr_tail.clear();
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
    int a[2], b[2], e[2];
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, a) < 0)
      throw std::runtime_error(err("MCP socketpair"));
    Fd a0(a[0]), a1(a[1]);
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, b) < 0)
      throw std::runtime_error(err("MCP socketpair"));
    Fd b0(b[0]), b1(b[1]);
    if (pipe2(e, O_CLOEXEC) < 0)
      throw std::runtime_error(err("MCP stderr pipe"));
    Fd e0(e[0]), e1(e[1]);
    int eflags = fcntl(e0.n, F_GETFL, 0);
    if (eflags >= 0)
      fcntl(e0.n, F_SETFL, eflags | O_NONBLOCK);
    ensure_fd_above_stdio(a1.n);
    ensure_fd_above_stdio(b1.n);
    ensure_fd_above_stdio(e1.n);
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_adddup2(&actions, a1.n, STDIN_FILENO);
    posix_spawn_file_actions_adddup2(&actions, b1.n, STDOUT_FILENO);
    posix_spawn_file_actions_adddup2(&actions, e1.n, STDERR_FILENO);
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
    stderr_fd.n = e0.release();
    stderr_tail.clear();
  }
  void append_stderr_tail(const std::string &text) {
    stderr_tail += text;
    if (stderr_tail.size() > max_stderr_tail)
      stderr_tail.erase(0, stderr_tail.size() - max_stderr_tail);
  }
  void write_line(const Json &j, Clock::time_point end) {
    std::string s = dump(j) + "\n";
    size_t off = 0;
    while (off < s.size()) {
      wait_io(input.n, POLLOUT, end);
      ssize_t n = send(input.n, s.data() + off, s.size() - off,
                       MSG_NOSIGNAL | MSG_DONTWAIT);
      if (n < 0 && (errno == EINTR || errno == EAGAIN))
        continue;
      if (n <= 0) {
        const int saved = errno;
        if (n == 0 || saved == EPIPE || saved == ECONNRESET)
          throw BrokenPipe(with_stderr("MCP write: " +
                                       std::string(std::strerror(saved ? saved : EPIPE))));
        throw std::runtime_error(
            with_stderr("MCP write: " + std::string(std::strerror(saved))));
      }
      off += static_cast<size_t>(n);
    }
  }
  Json read_message(Clock::time_point end, Discovery *discovery,
                    size_t *bytes_read = nullptr) {
    // A page can span thousands of reads. Scan each byte only once.
    size_t scanned = 0;
    for (;;) {
      remaining_ms(end);
      drain_stderr();
      auto pos = buffer.find('\n', scanned);
      scanned = buffer.size();
      if (pos != std::string::npos) {
        if (pos > max_message)
          throw std::runtime_error("MCP message exceeds size limit");
        if (discovery && !discovery->consume(pos + 1))
          throw std::runtime_error("MCP discovery exceeds response byte limit");
        if (bytes_read)
          *bytes_read += pos + 1;
        std::string line = buffer.substr(0, pos);
        buffer.erase(0, pos + 1);
        scanned = 0;
        const auto first = line.find_first_not_of(" \t\r");
        if (first == std::string::npos)
          continue;
        if (line[first] != '{' && line[first] != '[') {
          // Servers and their launchers often print banners or log lines to
          // stdout. Keep them for diagnosis instead of dropping the server.
          append_stderr_tail(clipped(line, 512) + "\n");
          continue;
        }
        try {
          return Json::parse(line);
        } catch (const std::exception &) {
          throw std::runtime_error(
              with_stderr("MCP server sent invalid JSON"));
        }
      }
      if (buffer.size() > max_message)
        throw std::runtime_error("MCP message exceeds size limit");
      if (discovery && buffer.size() >= discovery->bytes_left)
        throw std::runtime_error("MCP discovery exceeds response byte limit");
      wait_io(output.n, POLLIN, end);
      char data[4096];
      ssize_t n = read(output.n, data, sizeof(data));
      if (n < 0 && errno == EINTR)
        continue;
      if (n <= 0)
        throw std::runtime_error(with_stderr("MCP server closed stdout"));
      buffer.append(data, static_cast<size_t>(n));
    }
  }
  struct Headers {
    std::string session;
    std::string content_type;
  };
  struct Body {
    std::string text;
    Discovery *discovery = nullptr;
    Headers *headers = nullptr;
    Connection *conn = nullptr;
    Json expected_id = nullptr;
    bool notification = false;
    bool has_match = false;
    Json matched = nullptr;
    std::string sse_line;
    std::string sse_data;
    size_t sse_non_matching_bytes = 0;
    const char *error = nullptr;
    bool dispatch_sse_event() {
      if (sse_data.empty())
        return true;
      const size_t event_bytes = sse_data.size();
      auto j = Json::parse(sse_data, nullptr, false);
      sse_data.clear();
      if (j.is_object()) {
        if (conn)
          conn->observe(j);
        if (!notification && !expected_id.is_null() && j.contains("id") &&
            j["id"] == expected_id &&
            (j.contains("result") || j.contains("error"))) {
          matched = std::move(j);
          has_match = true;
          return false;
        }
      }
      if (event_bytes > max_discovery_bytes - sse_non_matching_bytes) {
        error = "MCP notification stream exceeds byte limit";
        return false;
      }
      sse_non_matching_bytes += event_bytes;
      return true;
    }
    bool process_sse_line() {
      if (!sse_line.empty() && sse_line.back() == '\r')
        sse_line.pop_back();
      if (sse_line.empty()) {
        return dispatch_sse_event();
      }
      if (sse_line.rfind("data:", 0) == 0) {
        auto part = sse_line.substr(5);
        if (!part.empty() && part[0] == ' ')
          part.erase(0, 1);
        const size_t extra = part.size() + (sse_data.empty() ? 0 : 1);
        if (extra > max_message - sse_data.size()) {
          error = "MCP message exceeds size limit";
          return false;
        }
        if (!sse_data.empty())
          sse_data += '\n';
        sse_data += part;
      } else {
        const size_t ignored_bytes = sse_line.size() + 1;
        if (ignored_bytes > max_discovery_bytes - sse_non_matching_bytes) {
          error = "MCP notification stream exceeds byte limit";
          return false;
        }
        sse_non_matching_bytes += ignored_bytes;
      }
      sse_line.clear();
      return true;
    }
    bool feed_sse(const char *p, size_t count) {
      size_t pos = 0;
      while (pos < count) {
        const char *nl =
            static_cast<const char *>(std::memchr(p + pos, '\n', count - pos));
        const size_t end = nl ? static_cast<size_t>(nl - p) : count;
        const size_t chunk = end - pos;
        if (chunk > max_message - sse_line.size()) {
          error = "MCP message exceeds size limit";
          return false;
        }
        sse_line.append(p + pos, chunk);
        if (!nl)
          break;
        if (!process_sse_line())
          return false;
        pos = end + 1;
      }
      return true;
    }
  };
  static size_t body_cb(char *p, size_t s, size_t n, void *ctx) {
    auto &body = *static_cast<Body *>(ctx);
    if (s && n > SIZE_MAX / s)
      return 0;
    const size_t count = s * n;
    if (body.discovery && !body.discovery->consume(count)) {
      body.error = "MCP discovery exceeds response byte limit";
      return 0;
    }
    const bool is_sse =
        body.headers && body.headers->content_type.starts_with("text/event-stream");
    if (is_sse) {
      if (!body.feed_sse(p, count))
        return 0;
      return count;
    }
    if (count > max_message - body.text.size()) {
      body.error = "MCP message exceeds size limit";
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
          headers.content_type = lower_ascii(val);
        }
      }
    }
    return count;
  }
  static int progress(void *, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
    return transport_cancelled() ? 1 : 0;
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
    if (config.contains("header_env")) {
      // Other credential headers, such as X-Api-Key. Values stay out of
      // configuration, like the bearer token.
      if (!config["header_env"].is_object())
        throw std::runtime_error("MCP header_env must be an object");
      for (const auto &[name, source] : config["header_env"].items()) {
        static constexpr std::string_view reserved[] = {
            "accept", "content-type", "content-length", "host",
            "transfer-encoding", "mcp-session-id", "mcp-protocol-version"};
        const auto lower = lower_ascii(name);
        if (name.empty() ||
            !std::all_of(name.begin(), name.end(),
                         [](unsigned char c) {
                           return c < 128 && (std::isalnum(c) || c == '-' ||
                                              c == '_');
                         }) ||
            std::find(std::begin(reserved), std::end(reserved), lower) !=
                std::end(reserved) ||
            (lower == "authorization" && config.contains("bearer_token_env")))
          throw std::runtime_error("invalid MCP header_env name");
        const char *value = getenv(source.get<std::string>().c_str());
        if (!value || !*value)
          throw std::runtime_error(
              "MCP header environment variable is missing for " + name);
        std::string text(value);
        if (text.find_first_of("\r\n") != std::string::npos)
          throw std::runtime_error("invalid MCP header value for " + name);
        add(name + ": " + text);
      }
    }
    std::string url = config.contains("url") && config["url"].is_string()
                          ? config["url"].get<std::string>()
                          : "",
                payload = dump(request);
    Headers headers;
    Body response;
    response.discovery = discovery;
    response.headers = &headers;
    response.conn = this;
    response.expected_id = notification ? Json(nullptr) : request.value("id", Json(nullptr));
    response.notification = notification;
    auto validated = validate_http_url(url, false, "MCP URL");
    url = std::move(validated.url);
    if (validated.loopback)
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
    if (rc != CURLE_OK && !(rc == CURLE_WRITE_ERROR && response.has_match)) {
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
    if (status < 200 || status >= 300) {
      auto reason = "MCP HTTP status " + std::to_string(status);
      auto body = Json::parse(response.text, nullptr, false);
      std::string detail;
      if (body.is_object() && body.contains("error")) {
        // A JSON-RPC error for this request leaves the session usable.
        if (!notification && status != 404 && body["error"].is_object() &&
            body.contains("id") && body["id"] == request["id"])
          return body;
        const auto &error = body["error"];
        if (error.is_object() && error.contains("message") &&
            error["message"].is_string())
          detail = error["message"].get<std::string>();
        else if (error.is_string())
          detail = error.get<std::string>();
      } else
        detail = trim(response.text);
      detail = clipped(safe(redact(detail)), 200);
      if (!detail.empty())
        reason += ": " + detail;
      if (status == 404 && !session.empty())
        throw SessionExpired(reason);
      throw std::runtime_error(reason);
    }
    if (!headers.session.empty())
      session = headers.session;
    if (notification)
      return nullptr;
    const bool is_sse = headers.content_type.starts_with("text/event-stream");
    try {
      if (is_sse) {
        if (!response.has_match) {
          if (!response.sse_line.empty() && !response.process_sse_line()) {
            if (response.error)
              throw std::runtime_error(response.error);
          }
          if (!response.has_match && !response.sse_data.empty() &&
              !response.dispatch_sse_event()) {
            if (response.error)
              throw std::runtime_error(response.error);
          }
        }
        if (response.has_match)
          return response.matched;
        throw std::runtime_error("MCP HTTP stream ended without response");
      }
      return Json::parse(response.text);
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
      size_t notif_bytes = 0;
      for (;;) {
        size_t frame_bytes = 0;
        response = read_message(end, discovery, &frame_bytes);
        observe(response);
        if (response.is_object() && response.contains("id") &&
            response["id"] == id &&
            (response.contains("result") || response.contains("error")))
          break;
        if (!discovery) {
          if (frame_bytes > max_discovery_bytes - notif_bytes)
            throw std::runtime_error(
                "MCP notification stream exceeds byte limit");
          notif_bytes += frame_bytes;
        }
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
    if (response.contains("error") && !response["error"].is_null())
      throw RpcError("MCP error: " + dump(response["error"]));
    if (!response.contains("result") || !response["result"].is_object())
      throw std::runtime_error("MCP response has no result object");
    return response["result"];
  } catch (const RpcError &e) {
    throw std::runtime_error("MCP " + method + ": " + e.what());
  } catch (const SessionExpired &e) {
    stop();
    throw SessionExpired("MCP " + method + ": " + e.what());
  } catch (const std::exception &e) {
    const std::string detail = config.contains("url")
                                   ? std::string(e.what())
                                   : with_stderr(e.what());
    stop();
    throw std::runtime_error("MCP " + method + ": " + detail);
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
        auto pos = buffer.find('\n');
        if (pos != std::string::npos) {
          if (pos > max_message)
            throw std::runtime_error("MCP message exceeds size limit");
          if (!pending.consume(pos + 1))
            throw std::runtime_error("MCP discovery exceeds response byte limit");
          std::string line = buffer.substr(0, pos);
          buffer.erase(0, pos + 1);
          const auto first = line.find_first_not_of(" \t\r");
          if (first == std::string::npos)
            continue;
          if (line[first] != '{' && line[first] != '[') {
            append_stderr_tail(clipped(line, 512) + "\n");
            continue;
          }
          Json event;
          try {
            event = Json::parse(line);
          } catch (const std::exception &) {
            throw std::runtime_error(
                with_stderr("MCP server sent invalid JSON"));
          }
          observe(event);
          try {
            reply_to_server(event, pending.end);
          } catch (const BrokenPipe &) {
            stop();
            break;
          }
          continue;
        }
        if (buffer.size() > max_message)
          throw std::runtime_error("MCP message exceeds size limit");
        if (buffer.size() >= pending.bytes_left)
          throw std::runtime_error("MCP discovery exceeds response byte limit");
        // Drain already-available bytes non-blockingly so queued data arriving
        // alongside POLLHUP is observed before stopping.
        char data[4096];
        ssize_t n = recv(output.n, data, sizeof(data), MSG_DONTWAIT);
        if (n < 0 && errno == EINTR)
          continue;
        if (n > 0) {
          buffer.append(data, static_cast<size_t>(n));
          continue;
        }
        if (n == 0) {
          stop();
          break;
        }
        if (errno != EAGAIN && errno != EWOULDBLOCK) {
          stop();
          break;
        }
        pollfd fd{output.n, POLLIN, 0};
        auto r = poll(&fd, 1, 0);
        if (r < 0 && errno == EINTR)
          continue;
        if (r < 0)
          throw std::runtime_error(err("MCP poll"));
        if (r > 0 && (fd.revents & POLLIN))
          continue;
        if (r > 0 && (fd.revents & (POLLHUP | POLLERR | POLLNVAL))) {
          stop();
          break;
        }
        // Only wait to complete an already-started JSON frame. Blank or
        // non-JSON stdout noise from an idle server must not stall or kill it.
        const auto first = buffer.find_first_not_of(" \t\r");
        if (first == std::string::npos ||
            (buffer[first] != '{' && buffer[first] != '['))
          break;
        auto event = read_message(pending.end, &pending);
        observe(event);
        try {
          reply_to_server(event, pending.end);
        } catch (const BrokenPipe &) {
          stop();
          break;
        }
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
Json discover(Connection &c, bool renew = true) {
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
      if (c.schema_revision != revision)
        throw ToolsChangedError(
            "MCP tools changed during discovery; list tools again");
      if (!r.contains("nextCursor") || r["nextCursor"].is_null())
        return out;
      if (!r["nextCursor"].is_string() ||
          r["nextCursor"].get<std::string>().empty())
        throw std::runtime_error("invalid MCP cursor");
      auto cursor = r["nextCursor"].get<std::string>();
      if (!cursors.insert(cursor).second)
        throw std::runtime_error("repeated MCP cursor");
      params = {{"cursor", cursor}};
    }
    throw std::runtime_error("MCP pagination limit exceeded");
  } catch (const ToolsChangedError &e) {
    throw std::runtime_error("MCP discovery: " + std::string(e.what()));
  } catch (const SessionExpired &e) {
    // Listing has no side effects, so a forgotten session can be renewed here.
    // Tool calls are never replayed.
    if (renew)
      return discover(c, false);
    throw std::runtime_error("MCP discovery: " + std::string(e.what()));
  } catch (const std::exception &e) {
    c.stop();
    throw std::runtime_error("MCP discovery: " + std::string(e.what()));
  }
}
} // namespace

static std::vector<std::string> extract_action_enum(const Json &schema) {
  std::vector<std::string> out;
  if (!schema.is_object() || !schema.contains("properties") ||
      !schema["properties"].is_object())
    return out;
  const auto &props = schema["properties"];
  if (!props.contains("action") || !props["action"].is_object())
    return out;
  const auto &act = props["action"];
  if (!act.contains("enum") || !act["enum"].is_array())
    return out;
  std::set<std::string> seen;
  for (const auto &v : act["enum"]) {
    if (!v.is_string())
      continue;
    auto s = v.get<std::string>();
    if (seen.insert(s).second)
      out.push_back(std::move(s));
  }
  return out;
}
static std::map<std::string, Json> tool_map(const Json &tools) {
  std::map<std::string, Json> result;
  for (const auto &tool : tools)
    if (tool.is_object() && tool.contains("name") && tool["name"].is_string())
      result.emplace(tool["name"].get<std::string>(), tool);
  return result;
}
Json effective_mcp_action_classifications(const std::string &server,
                                          const std::string &tool,
                                          const Json &schema,
                                          const Json &server_cfg) {
  bool whole_tool_read = false;
  std::set<std::string> read_set;
  const bool has_explicit_read_actions =
      server_cfg.is_object() && server_cfg.contains("read_actions");
  if (server_cfg.is_object()) {
    if (server_cfg.contains("read_tools") &&
        server_cfg["read_tools"].is_array()) {
      for (const auto &t : server_cfg["read_tools"]) {
        if (t.is_string() && t.get_ref<const std::string &>() == tool) {
          whole_tool_read = true;
          break;
        }
      }
    }
    if (has_explicit_read_actions && server_cfg["read_actions"].is_object()) {
      const auto &ra = server_cfg["read_actions"];
      if (ra.contains(tool) && ra[tool].is_array()) {
        for (const auto &a : ra[tool])
          if (a.is_string())
            read_set.insert(a.get<std::string>());
      }
    }
  }
  if (!has_explicit_read_actions && server == "yunuschrome" &&
      tool == "chrome") {
    static const std::set<std::string> chrome_defaults{
        "help",     "status",  "tabs", "text",
        "snapshot", "console", "wait", "screenshot"};
    read_set.insert(chrome_defaults.begin(), chrome_defaults.end());
  }
  const auto enum_actions = extract_action_enum(schema);
  Json read_only = Json::array();
  Json review_required = Json::array();
  if (!enum_actions.empty()) {
    for (const auto &act : enum_actions) {
      if (whole_tool_read || read_set.contains(act))
        read_only.push_back(act);
      else
        review_required.push_back(act);
    }
  } else {
    for (const auto &act : read_set)
      read_only.push_back(act);
  }
  return {{"read_only", std::move(read_only)},
          {"review_required", std::move(review_required)}};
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
  for (auto &t : tools) {
    if (!t.is_object() || !t.contains("inputSchema"))
      continue;
    const auto &schema = t["inputSchema"];
    if (extract_action_enum(schema).empty())
      continue;
    t["action_classifications"] = effective_mcp_action_classifications(
        server, t.value("name", std::string()), schema, c.config);
  }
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
        if (now == current.end())
          snapshot.removed.insert(name);
        else if (now->second != old_tool)
          snapshot.stale.insert(name);
      }
      for (const auto &[name, ignored] : current) {
        if (!snapshot.listed.contains(name))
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
    auto omit = [](Json &object, const char *key, bool is_image_block = false) {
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
      const bool is_image_mime =
          mime.size() >= 6 &&
          std::equal(mime.begin(), mime.begin() + 6, "image/",
                     [](unsigned char a, unsigned char b) {
                       return std::tolower(a) == b;
                     });
      if (is_image_block || is_image_mime) {
        object["visual_inspection_available"] = false;
        object["visual_hint"] =
            "Text-only session cannot inspect image pixels; use DOM text, "
            "snapshot, accessibility, and computed-style layout checks "
            "instead.";
      }
    };
    for (auto &block : result["content"]) {
      if (!block.is_object())
        continue;
      const auto type = block.value("type", std::string());
      if (type == "image" || type == "audio")
        omit(block, "data", type == "image");
      if (type == "resource" && block.contains("resource"))
        omit(block["resource"], "blob");
    }
  }
  return result;
}
} // namespace mk
