#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <limits>
#include <map>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <string_view>
#include <unistd.h>

using Json = nlohmann::json;

namespace {

constexpr std::size_t kMaxHeaderBytes = 64u * 1024u;
constexpr std::size_t kMaxBodyBytes = 16u * 1024u * 1024u;

std::string ascii_lower(std::string_view s) {
  std::string out;
  out.reserve(s.size());
  for (char c : s)
    out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
  return out;
}

bool write_all(int fd, std::string_view data) {
  std::size_t off = 0;
  while (off < data.size()) {
    const ssize_t n = ::write(fd, data.data() + off, data.size() - off);
    if (n > 0) {
      off += static_cast<std::size_t>(n);
      continue;
    }
    if (n < 0 && errno == EINTR)
      continue;
    return false;
  }
  return true;
}

bool send_message(const Json &msg) {
  const std::string body = msg.dump();
  std::string frame;
  frame.reserve(body.size() + 48);
  frame.append("Content-Length: ");
  frame.append(std::to_string(body.size()));
  frame.append("\r\n\r\n");
  frame.append(body);
  return write_all(STDOUT_FILENO, frame);
}

std::optional<std::size_t> parse_content_length(std::string_view header) {
  std::optional<std::size_t> result;
  std::size_t pos = 0;
  while (pos < header.size()) {
    std::size_t end = header.find("\r\n", pos);
    if (end == std::string_view::npos)
      end = header.size();
    const std::string_view line = header.substr(pos, end - pos);
    pos = end + 2;
    if (line.empty())
      continue;
    const std::size_t colon = line.find(':');
    if (colon == std::string_view::npos)
      return std::nullopt;
    if (ascii_lower(line.substr(0, colon)) != "content-length")
      continue;
    std::string_view val = line.substr(colon + 1);
    while (!val.empty() && (val.front() == ' ' || val.front() == '\t'))
      val.remove_prefix(1);
    while (!val.empty() && (val.back() == ' ' || val.back() == '\t'))
      val.remove_suffix(1);
    if (val.empty())
      return std::nullopt;
    std::uint64_t parsed = 0;
    for (char c : val) {
      if (c < '0' || c > '9')
        return std::nullopt;
      const auto d = static_cast<std::uint64_t>(c - '0');
      if (parsed > (std::numeric_limits<std::uint64_t>::max() - d) / 10)
        return std::nullopt;
      parsed = parsed * 10 + d;
    }
    if (result && *result != static_cast<std::size_t>(parsed))
      return std::nullopt;
    result = static_cast<std::size_t>(parsed);
  }
  return result;
}

std::optional<Json> read_message(std::string &buf) {
  for (;;) {
    const std::size_t hdr_end = buf.find("\r\n\r\n");
    if (hdr_end != std::string::npos) {
      if (hdr_end > kMaxHeaderBytes)
        return std::nullopt;
      const auto len =
          parse_content_length(std::string_view(buf).substr(0, hdr_end));
      if (!len || *len > kMaxBodyBytes)
        return std::nullopt;
      const std::size_t body_off = hdr_end + 4;
      if (buf.size() >= body_off + *len) {
        const std::string_view body(buf.data() + body_off, *len);
        Json msg = Json::parse(body.begin(), body.end(), nullptr, false);
        buf.erase(0, body_off + *len);
        if (msg.is_discarded() || !msg.is_object())
          return std::nullopt;
        return msg;
      }
    } else if (buf.size() >= kMaxHeaderBytes) {
      return std::nullopt;
    }

    char chunk[8192];
    const ssize_t n = ::read(STDIN_FILENO, chunk, sizeof(chunk));
    if (n > 0) {
      buf.append(chunk, static_cast<std::size_t>(n));
      continue;
    }
    if (n < 0 && errno == EINTR)
      continue;
    return std::nullopt;
  }
}

bool is_semantic_query(std::string_view method) noexcept {
  return method == "textDocument/definition" ||
         method == "textDocument/references" ||
         method == "textDocument/implementation" ||
         method == "textDocument/hover" ||
         method == "textDocument/documentSymbol";
}

bool create_marker_once(const std::string &path) noexcept {
  const int fd = ::open(path.c_str(), O_CREAT | O_EXCL | O_WRONLY, 0600);
  if (fd < 0)
    return false;
  ::close(fd);
  return true;
}

bool is_id_999(const Json &id) noexcept {
  if (!id.is_number_integer())
    return false;
  return id.is_number_unsigned() ? id.get<std::uint64_t>() == 999u
                                 : id.get<std::int64_t>() == 999;
}

void send_result(const Json &id, const Json &result) {
  send_message({{"jsonrpc", "2.0"}, {"id", id}, {"result", result}});
}

void send_error(const Json &id, int code, const std::string &message) {
  send_message({{"jsonrpc", "2.0"},
                {"id", id},
                {"error", {{"code", code}, {"message", message}}}});
}

} // namespace

int main(int argc, char **argv) {
  std::string crash_once_marker;
  bool hang = false;
  bool bad_encoding = false;
  bool unsolicited_request = false;

  for (int i = 1; i < argc; ++i) {
    const std::string_view arg(argv[i]);
    if (arg == "--crash-once" && i + 1 < argc) {
      crash_once_marker = argv[++i];
    } else if (arg == "--hang") {
      hang = true;
    } else if (arg == "--bad-encoding") {
      bad_encoding = true;
    } else if (arg == "--unsolicited-request") {
      unsolicited_request = true;
    }
  }

  std::string buf;
  std::map<std::string, std::string> open_docs;
  bool shutdown_received = false;

  while (auto maybe_msg = read_message(buf)) {
    const Json &msg = *maybe_msg;
    const std::string method =
        (msg.contains("method") && msg["method"].is_string())
            ? msg["method"].get<std::string>()
            : std::string();
    const bool has_id = msg.contains("id") && !msg["id"].is_null();
    const Json params =
        (msg.contains("params") && msg["params"].is_object())
            ? msg["params"]
            : Json::object();

    if (method == "initialize") {
      const Json result{
          {"capabilities",
           {{"positionEncoding", bad_encoding ? "utf-32" : "utf-16"},
            {"hoverProvider", true},
            {"definitionProvider", true},
            {"referencesProvider", true},
            {"implementationProvider", true},
            {"documentSymbolProvider", true}}}};
      send_result(msg["id"], result);
      continue;
    }

    if (method == "initialized" || method == "$/cancelRequest")
      continue;

    if (method == "textDocument/didOpen") {
      if (params.contains("textDocument") &&
          params["textDocument"].is_object()) {
        const Json &td = params["textDocument"];
        const std::string uri = td.value("uri", std::string());
        const std::string text = td.value("text", std::string());
        if (!uri.empty())
          open_docs[uri] = text;
      }
      continue;
    }

    if (method == "textDocument/didClose") {
      if (params.contains("textDocument") &&
          params["textDocument"].is_object()) {
        const std::string uri =
            params["textDocument"].value("uri", std::string());
        open_docs.erase(uri);
      }
      continue;
    }

    if (method == "shutdown") {
      shutdown_received = true;
      if (has_id)
        send_result(msg["id"], nullptr);
      continue;
    }

    if (method == "exit")
      return shutdown_received ? 0 : 1;

    if (is_semantic_query(method)) {
      if (!crash_once_marker.empty() && create_marker_once(crash_once_marker))
        ::_exit(1);

      if (hang) {
        for (;;)
          ::pause();
      }

      if (unsolicited_request) {
        send_message({{"jsonrpc", "2.0"},
                      {"id", 999},
                      {"method", "workspace/configuration"},
                      {"params", {{"items", Json::array()}}}});
        bool got_reply = false;
        while (auto reply = read_message(buf)) {
          if (reply->contains("id") && is_id_999((*reply)["id"]) &&
              (reply->contains("error") || reply->contains("result"))) {
            got_reply = true;
            break;
          }
          if (reply->value("method", std::string()) == "exit")
            return 0;
        }
        if (!got_reply)
          return 1;
      }

      const std::string uri =
          (params.contains("textDocument") &&
           params["textDocument"].is_object())
              ? params["textDocument"].value("uri", std::string())
              : std::string();
      const std::int64_t line =
          (params.contains("position") && params["position"].is_object())
              ? params["position"].value("line", std::int64_t{0})
              : std::int64_t{0};
      const std::int64_t ch =
          (params.contains("position") && params["position"].is_object())
              ? params["position"].value("character", std::int64_t{0})
              : std::int64_t{0};

      if (method == "textDocument/definition" ||
          method == "textDocument/implementation") {
        send_result(msg["id"],
                    {{"uri", uri},
                     {"range",
                      {{"start", {{"line", line}, {"character", ch}}},
                       {"end", {{"line", line}, {"character", ch}}}}}});
      } else if (method == "textDocument/references") {
        const bool include_decl =
            params.contains("context") && params["context"].is_object() &&
            params["context"].value("includeDeclaration", false);
        if (!include_decl) {
          send_error(msg["id"], -32602,
                     "params.context.includeDeclaration must be true");
          continue;
        }
        send_result(
            msg["id"],
            Json::array(
                {{{"uri", uri},
                  {"range",
                   {{"start", {{"line", line}, {"character", ch}}},
                    {"end", {{"line", line}, {"character", ch}}}}}},
                 {{"uri", uri},
                  {"range",
                   {{"start", {{"line", line + 1}, {"character", 0}}},
                    {"end", {{"line", line + 1}, {"character", 3}}}}}}}));
      } else if (method == "textDocument/hover") {
        std::string value = "mock hover " + uri +
                            " line=" + std::to_string(line) +
                            " character=" + std::to_string(ch);
        const auto doc_it = open_docs.find(uri);
        const bool has_secret =
            uri.find("secret") != std::string::npos ||
            (doc_it != open_docs.end() &&
             doc_it->second.find("secret") != std::string::npos);
        if (has_secret)
          value.append(std::string(" token=") + "sk-" + "testsecret12345678");
        send_result(msg["id"],
                    {{"contents", {{"kind", "markdown"}, {"value", value}}}});
      } else if (method == "textDocument/documentSymbol") {
        send_result(
            msg["id"],
            Json::array(
                {{{"name", "Foo"},
                  {"kind", 5},
                  {"range",
                   {{"start", {{"line", 0}, {"character", 0}}},
                    {"end", {{"line", 4}, {"character", 1}}}}},
                  {"selectionRange",
                   {{"start", {{"line", 0}, {"character", 6}}},
                    {"end", {{"line", 0}, {"character", 9}}}}},
                  {"children",
                   Json::array(
                       {{{"name", "bar"},
                         {"kind", 6},
                         {"range",
                          {{"start", {{"line", 1}, {"character", 2}}},
                           {"end", {{"line", 3}, {"character", 3}}}}},
                         {"selectionRange",
                          {{"start", {{"line", 1}, {"character", 7}}},
                           {"end", {{"line", 1}, {"character", 10}}}}}}})}}}));
      }
      continue;
    }

    if (has_id)
      send_error(msg["id"], -32601, "Method not found");
  }

  return 0;
}
