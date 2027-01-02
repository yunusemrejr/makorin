#include "web.hpp"
#include "loopback.hpp"
#include "runtime.hpp"
#include "version.hpp"
#include <chrono>
#include <pthread.h>
#include <stdexcept>
#include <string>
using mk::Json;
namespace {
void check(bool b) {
  if (!b)
    throw std::runtime_error("web search test failed");
}
template <class F> void rejects(F f) {
  try {
    f();
  } catch (const std::exception &) {
    return;
  }
  throw std::runtime_error("web search accepted invalid input");
}
template <class F> void rejects_with(F f, const std::string &reason) {
  try {
    f();
  } catch (const std::exception &e) {
    if (std::string(e.what()).find(reason) != std::string::npos)
      return;
    throw;
  }
  throw std::runtime_error("web search fixture expected error: " + reason);
}
} // namespace
void test_web() {
  const std::string page =
      R"(<html><body><a href="//duckduckgo.com/l/?uddg=https%3A%2F%2Fexample.org%2Fa%3Fx%3D1%26y%3D2&amp;rut=x" class='result-link'>A &amp; <b>B</b></a><td class='result-snippet'>Example &#x3a; text</td><a class="result-link" href="https://example.net/">Next</a><td class="result-snippet">Second</td></body></html>)";
  auto results = mk::web_detail::parse_lite(page);
  check(results.size() == 2 && results[0]["title"] == "A & B" &&
        results[0]["url"] == "https://example.org/a?x=1&y=2" &&
        results[0]["snippet"] == "Example : text" &&
        results[1]["snippet"] == "Second");
  check(mk::web_detail::parse_lite("<html>No results found</html>").empty());
  check(mk::web_detail::parse_lite("<p>No results found").empty());
  rejects_with(
      [] {
        mk::web_detail::parse_lite(
            "<html><form id='challenge-form'></form></html>");
      },
      "challenge");
  rejects_with([] { mk::web_detail::parse_lite("<html>unknown page</html>"); },
               "not recognized");
  rejects([] {
    mk::web_detail::parse_lite(
        "<a class='result-link' href='javascript:alert(1)'>bad</a>");
  });
  rejects([] { mk::web_search(""); });
  rejects([] { mk::web_search("abc\nfoo"); });
  rejects([] { mk::web_search(std::string(2049, 'x')); });
  rejects([] { mk::web_search("abc\xff"); });
  check(
      mk::web_detail::parse_lite(
          "<a class='result-link' href='https://example.org'>About CAPTCHA</a>")
          .size() == 1);
  {
    const std::string trick =
        R"(<html><body><a class="result-link" href="https://example.org/result-link-docs">Guide to result-link</a><a href="https://example.org/other">result-link ref</a><td class="result-snippet">Preserved snippet</td></body></html>)";
    auto r = mk::web_detail::parse_lite(trick);
    check(r.size() == 1 && r[0]["title"] == "Guide to result-link" &&
          r[0]["url"] == "https://example.org/result-link-docs" &&
          r[0]["snippet"] == "Preserved snippet");
  }
  check(mk::web_detail::parse_lite(
            "<p>No results found for <strong>makorin</strong></p>")
            .empty());
  rejects_with(
      [] {
        mk::web_detail::parse_lite(
            "<html><a class='new-result' href='https://example.org'>"
            "No results found when filters conflict</a></html>");
      },
      "not recognized");

  using namespace std::chrono_literals;
  mk_fixture::Loopback server(
      [&](const std::string &raw) -> mk_fixture::HttpReply {
        check(raw.find("User-Agent: Makorin/" MAKORIN_VERSION "\r\n") !=
              std::string::npos);
        if (raw.starts_with("GET /?q=unavailable "))
          return {503, page, {}};
        if (raw.starts_with("GET /?q=cancel ")) {
          std::this_thread::sleep_for(1500ms);
          return {200, page, {}};
        }
        check(raw.starts_with("GET /?q=%E6%9D%B1%E4%BA%AC%20book ") ||
              raw.starts_with("GET /?q=" + std::string(2048, 'x') + " "));
        return {200, page, {}};
      });
  auto request = [&](const std::string &query) {
    return mk::web_detail::search_at(query, server.endpoint());
  };
  check(request("東京 book").at("results") == results);
  check(request(std::string(2048, 'x')).at("results") == results);
  rejects_with([&] { request("unavailable"); }, "HTTP 503");
  {
    auto previous = signal(SIGUSR1, +[](int) { mk::interrupted = 1; });
    struct RestoreInterrupt {
      using Handler = void (*)(int);
      Handler previous;
      ~RestoreInterrupt() {
        signal(SIGUSR1, previous);
        mk::interrupted = 0;
      }
    } restore{previous};
    std::jthread cancel([thread = pthread_self()] {
      std::this_thread::sleep_for(150ms);
      pthread_kill(thread, SIGUSR1);
    });
    rejects_with([&] { request("cancel"); }, "interrupted");
  }
  check(!server.failed && server.requests == 4);

  // HTTP 202 triggers an endpoint-scoped cooldown that fails fast locally.
  mk::web_detail::reset_cooldown();
  mk_fixture::Loopback bot(
      [&](const std::string &) -> mk_fixture::HttpReply {
        return {202, "<html>bot check</html>", {}};
      });
  mk_fixture::Loopback other(
      [&](const std::string &) -> mk_fixture::HttpReply {
        return {200, page, {}};
      });
  check(mk::search_available(bot.endpoint()) &&
        mk::search_cooldown_remaining_seconds(bot.endpoint()) == 0 &&
        mk::search_reactivation_iso(bot.endpoint()).empty());
  rejects_with([&] { mk::web_detail::search_at("q1", bot.endpoint()); }, "202");
  check(bot.requests == 1);
  check(!mk::search_available(bot.endpoint()) &&
        mk::search_cooldown_remaining_seconds(bot.endpoint()) > 0 &&
        !mk::search_reactivation_iso(bot.endpoint()).empty());
  check(mk::search_available(other.endpoint()) &&
        mk::search_cooldown_remaining_seconds(other.endpoint()) == 0);
  rejects_with([&] { mk::web_detail::search_at("q2", bot.endpoint()); },
               "cooldown");
  check(bot.requests == 1);
  check(mk::web_detail::search_at("q3", other.endpoint()).at("results") ==
        results);
  check(other.requests == 1);
  mk::web_detail::reset_cooldown();
  check(mk::search_available(bot.endpoint()) &&
        mk::search_cooldown_remaining_seconds(bot.endpoint()) == 0 &&
        mk::search_reactivation_iso(bot.endpoint()).empty());
  rejects_with([&] { mk::web_detail::search_at("q4", bot.endpoint()); }, "202");
  check(bot.requests == 2);
  mk::web_detail::reset_cooldown();
}
