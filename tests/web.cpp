#include "web.hpp"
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
  rejects([] {
    mk::web_detail::parse_lite(
        "<html><form id='challenge-form'></form></html>");
  });
  rejects([] { mk::web_detail::parse_lite("<html>unknown page</html>"); });
  rejects([] {
    mk::web_detail::parse_lite(
        "<a class='result-link' href='javascript:alert(1)'>bad</a>");
  });
  rejects([] { mk::web_search(""); });
  rejects([] { mk::web_search("abc\nfoo"); });
}
