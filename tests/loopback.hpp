#pragma once
#include <atomic>
#include <functional>
#include <netinet/in.h>
#include <stdexcept>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

namespace mk_fixture {
struct HttpReply {
  int status = 200;
  std::string body, headers;
};

class Loopback {
  int listener = -1;
  int port = 0;
  std::thread worker;

  static std::string read_request(int fd) {
    std::string request;
    size_t total = 0;
    char buf[4096];
    while (request.size() < 64 * 1024) {
      auto n = recv(fd, buf, sizeof(buf), 0);
      if (n <= 0)
        return {};
      request.append(buf, n);
      if (!total) {
        auto end = request.find("\r\n\r\n");
        if (end == std::string::npos)
          continue;
        auto length = request.find("\r\nContent-Length:");
        total = end + 4;
        if (length < end)
          total += std::stoul(request.substr(length + 17));
      }
      if (request.size() >= total)
        return request;
    }
    return {};
  }

public:
  std::atomic<unsigned> requests{0};
  std::atomic<bool> failed{false};

  explicit Loopback(std::function<HttpReply(const std::string &)> respond) {
    listener = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (listener < 0)
      throw std::runtime_error("loopback socket failed");
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t n = sizeof(address);
    if (bind(listener, reinterpret_cast<sockaddr *>(&address), n) ||
        listen(listener, 4) ||
        getsockname(listener, reinterpret_cast<sockaddr *>(&address), &n)) {
      close(listener);
      throw std::runtime_error("loopback bind failed");
    }
    port = ntohs(address.sin_port);
    worker = std::thread([this, respond = std::move(respond)] {
      for (;;) {
        int fd = accept4(listener, nullptr, nullptr, SOCK_CLOEXEC);
        if (fd < 0)
          return;
        timeval timeout{2, 0};
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
        try {
          auto request = read_request(fd);
          if (!request.empty()) {
            ++requests;
            auto reply = respond(request);
            const auto response = "HTTP/1.1 " + std::to_string(reply.status) +
                                  " Fixture\r\nContent-Length: " +
                                  std::to_string(reply.body.size()) +
                                  "\r\nConnection: close\r\n" + reply.headers +
                                  "\r\n" + reply.body;
            size_t sent = 0;
            while (sent < response.size()) {
              auto n = send(fd, response.data() + sent, response.size() - sent,
                            MSG_NOSIGNAL);
              if (n <= 0)
                break;
              sent += static_cast<size_t>(n);
            }
          }
        } catch (...) {
          failed = true;
        }
        close(fd);
      }
    });
  }
  Loopback(const Loopback &) = delete;
  ~Loopback() {
    shutdown(listener, SHUT_RDWR);
    worker.join();
    close(listener);
  }
  std::string endpoint() const {
    return "http://127.0.0.1:" + std::to_string(port) + "/";
  }
};
} // namespace mk_fixture
