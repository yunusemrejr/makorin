#include "web.hpp"
#include "runtime.hpp"
#include <algorithm>
#include <cctype>
#include <climits>
#include <curl/curl.h>
#include <memory>
#include <mutex>
#include <regex>
#include <stdexcept>

namespace mk {
namespace {
constexpr size_t max_response = 1024 * 1024;
std::string lower(std::string s) {
  for (char &c : s)
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return s;
}
void utf8(std::string &s, unsigned long n) {
  if (n == 0 || n > 0x10ffff || (n >= 0xd800 && n <= 0xdfff))
    return;
  if (n < 0x80)
    s.push_back(static_cast<char>(n));
  else if (n < 0x800) {
    s.push_back(static_cast<char>(0xc0 | (n >> 6)));
    s.push_back(static_cast<char>(0x80 | (n & 63)));
  } else if (n < 0x10000) {
    s.push_back(static_cast<char>(0xe0 | (n >> 12)));
    s.push_back(static_cast<char>(0x80 | ((n >> 6) & 63)));
    s.push_back(static_cast<char>(0x80 | (n & 63)));
  } else {
    s.push_back(static_cast<char>(0xf0 | (n >> 18)));
    s.push_back(static_cast<char>(0x80 | ((n >> 12) & 63)));
    s.push_back(static_cast<char>(0x80 | ((n >> 6) & 63)));
    s.push_back(static_cast<char>(0x80 | (n & 63)));
  }
}
std::string entities(const std::string &s) {
  std::string out;
  for (size_t i = 0; i < s.size(); ++i) {
    if (s[i] != '&') {
      out += s[i];
      continue;
    }
    auto end = s.find(';', i + 1);
    if (end == std::string::npos || end - i > 12) {
      out += '&';
      continue;
    }
    auto e = s.substr(i + 1, end - i - 1);
    std::string value;
    if (e == "amp")
      value = "&";
    else if (e == "lt")
      value = "<";
    else if (e == "gt")
      value = ">";
    else if (e == "quot")
      value = "\"";
    else if (e == "apos" || e == "#39")
      value = "'";
    else if (e == "nbsp")
      value = " ";
    else if (!e.empty() && e[0] == '#') {
      try {
        size_t used = 0;
        bool hex = e.size() > 2 && (e[1] == 'x' || e[1] == 'X');
        auto number = std::stoul(e.substr(hex ? 2 : 1), &used, hex ? 16 : 10);
        if (used == e.size() - (hex ? 2 : 1))
          utf8(value, number);
      } catch (const std::exception &) {
      }
    }
    if (value.empty()) {
      out.append(s, i, end - i + 1);
    } else
      out += value;
    i = end;
  }
  return out;
}
std::string text_content(const std::string &s) {
  std::string out;
  bool tag = false, space = false;
  for (char c : s) {
    if (c == '<') {
      tag = true;
      space = true;
      continue;
    }
    if (c == '>' && tag) {
      tag = false;
      continue;
    }
    if (tag)
      continue;
    if (std::isspace(static_cast<unsigned char>(c))) {
      space = true;
      continue;
    }
    if (space && !out.empty())
      out += ' ';
    space = false;
    out += c;
  }
  return entities(out);
}
std::string attr(const std::string &tag, const std::string &name) {
  std::regex re("(?:^|[[:space:]])" + name + R"(\s*=\s*(["'])(.*?)\1)",
                std::regex::icase);
  std::smatch m;
  return std::regex_search(tag, m, re) ? entities(m[2].str()) : "";
}
bool class_has(const std::string &tag, const std::string &name) {
  auto c = " " + attr(tag, "class") + " ";
  return c.find(" " + name + " ") != std::string::npos;
}
std::string decode_url(std::string s) {
  std::string o;
  auto hex = [](char c) -> int {
    if (c >= '0' && c <= '9')
      return c - '0';
    if (c >= 'a' && c <= 'f')
      return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
      return c - 'A' + 10;
    return -1;
  };
  for (size_t i = 0; i < s.size(); i++) {
    if (s[i] == '%' && i + 2 < s.size()) {
      int a = hex(s[i + 1]), b = hex(s[i + 2]);
      if (a >= 0 && b >= 0) {
        o += static_cast<char>((a << 4) | b);
        i += 2;
        continue;
      }
    }
    o += s[i] == '+' ? ' ' : s[i];
  }
  return o;
}
std::string destination(std::string href) {
  if (href.rfind("//duckduckgo.com/l/?", 0) == 0 ||
      href.rfind("https://duckduckgo.com/l/?", 0) == 0 ||
      href.rfind("/l/?", 0) == 0) {
    auto q = href.find('?');
    auto parts = href.substr(q + 1);
    size_t p = 0;
    bool found = false;
    while (p < parts.size()) {
      auto e = parts.find('&', p);
      auto part = parts.substr(p, e == std::string::npos ? e : e - p);
      if (part.rfind("uddg=", 0) == 0) {
        href = decode_url(part.substr(5));
        found = true;
        break;
      }
      if (e == std::string::npos)
        break;
      p = e + 1;
    }
    if (!found)
      return "";
  }
  if (href.rfind("https://", 0) != 0 && href.rfind("http://", 0) != 0)
    return "";
  if (href.find_first_of("\r\n\t ") != std::string::npos)
    return "";
  return href;
}
struct Buffer {
  std::string data;
  bool overflow = false;
};
size_t write_data(char *p, size_t a, size_t b, void *v) {
  auto &o = *static_cast<Buffer *>(v);
  if (a && b > SIZE_MAX / a)
    return 0;
  auto n = a * b;
  if (n > max_response - o.data.size()) {
    o.overflow = true;
    return 0;
  }
  o.data.append(p, n);
  return n;
}
int progress(void *, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
  return interrupted ? 1 : 0;
}
} // namespace
namespace web_detail {
Json parse_lite(const std::string &html) {
  if (html.size() > max_response)
    throw std::runtime_error("web search response too large");
  auto l = lower(html);
  if (l.find("anomaly-modal") != std::string::npos ||
      l.find("challenge-form") != std::string::npos ||
      l.find("bots use duckduckgo") != std::string::npos ||
      l.find("captcha") != std::string::npos)
    throw std::runtime_error("web search returned a challenge");
  Json results = Json::array();
  size_t pos = 0;
  while ((pos = l.find("<a ", pos)) != std::string::npos &&
         results.size() < 10) {
    auto end = l.find('>', pos);
    if (end == std::string::npos)
      throw std::runtime_error("invalid search HTML");
    auto tag = html.substr(pos, end - pos + 1);
    pos = end + 1;
    if (!class_has(tag, "result-link"))
      continue;
    auto close = l.find("</a>", pos);
    if (close == std::string::npos)
      throw std::runtime_error("invalid result link");
    auto title = text_content(html.substr(pos, close - pos));
    auto url = destination(attr(tag, "href"));
    auto next = l.find("result-link", close);
    auto snippetpos = l.find("result-snippet", close);
    std::string snippet;
    if (snippetpos != std::string::npos &&
        (next == std::string::npos || snippetpos < next)) {
      auto gt = l.find('>', snippetpos);
      auto stop =
          gt == std::string::npos ? std::string::npos : l.find("</td>", gt);
      if (gt == std::string::npos || stop == std::string::npos)
        throw std::runtime_error("invalid search snippet");
      snippet = text_content(html.substr(gt + 1, stop - gt - 1));
    }
    if (!title.empty() && !url.empty())
      results.push_back({{"title", title}, {"url", url}, {"snippet", snippet}});
    pos = close + 4;
  }
  if (results.empty() && l.find("no results found") == std::string::npos)
    throw std::runtime_error("web search response not recognized");
  return results;
}
} // namespace web_detail
Json web_search(const std::string &query) {
  if (query.empty() || query.size() > 2048 ||
      std::all_of(query.begin(), query.end(),
                  [](unsigned char c) { return std::isspace(c); }))
    throw std::invalid_argument("invalid web search query");
  for (unsigned char c : query)
    if (c < 32 || c == 127)
      throw std::invalid_argument("control character in web search query");
  static std::once_flag init;
  std::call_once(init, [] {
    if (curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK)
      throw std::runtime_error("curl initialization failed");
  });
  std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> curl(curl_easy_init(),
                                                           curl_easy_cleanup);
  if (!curl)
    throw std::runtime_error("curl initialization failed");
  std::unique_ptr<char, decltype(&curl_free)> escaped(
      curl_easy_escape(curl.get(), query.c_str(),
                       static_cast<int>(query.size())),
      curl_free);
  if (!escaped)
    throw std::runtime_error("could not encode search query");
  std::string url =
      "https://lite.duckduckgo.com/lite/?q=" + std::string(escaped.get());
  Buffer b;
  curl_easy_setopt(curl.get(), CURLOPT_URL, url.c_str());
  curl_easy_setopt(curl.get(), CURLOPT_USERAGENT, "Makorin/0.1");
  curl_easy_setopt(curl.get(), CURLOPT_WRITEFUNCTION, write_data);
  curl_easy_setopt(curl.get(), CURLOPT_WRITEDATA, &b);
  curl_easy_setopt(curl.get(), CURLOPT_CONNECTTIMEOUT, 5L);
  curl_easy_setopt(curl.get(), CURLOPT_TIMEOUT, 15L);
  curl_easy_setopt(curl.get(), CURLOPT_NOSIGNAL, 1L);
  curl_easy_setopt(curl.get(), CURLOPT_FOLLOWLOCATION, 0L);
  curl_easy_setopt(curl.get(), CURLOPT_XFERINFOFUNCTION, progress);
  curl_easy_setopt(curl.get(), CURLOPT_NOPROGRESS, 0L);
  auto e = curl_easy_perform(curl.get());
  if (e != CURLE_OK)
    throw std::runtime_error(
        b.overflow ? "web search response too large"
                   : std::string("web search transport failed: ") +
                         curl_easy_strerror(e));
  long status = 0;
  curl_easy_getinfo(curl.get(), CURLINFO_RESPONSE_CODE, &status);
  if (status != 200)
    throw std::runtime_error("web search returned HTTP " +
                             std::to_string(status));
  return {{"query", query},
          {"source", "duckduckgo"},
          {"results", web_detail::parse_lite(b.data)}};
}
} // namespace mk
