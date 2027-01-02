#include "web.hpp"
#include "runtime.hpp"
#include "version.hpp"
#include <algorithm>
#include <cctype>
#include <chrono>
#include <climits>
#include <ctime>
#include <curl/curl.h>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <unordered_map>
#include <utility>

namespace mk {
namespace {
constexpr size_t max_response = 1024 * 1024;
constexpr auto bot_check_cooldown = std::chrono::minutes(10);
constexpr std::string_view default_search_endpoint =
    "https://lite.duckduckgo.com/lite/";
struct CooldownEntry {
  std::chrono::steady_clock::time_point steady_until;
  std::chrono::system_clock::time_point wall_until;
};
std::mutex cooldown_mutex;
std::unordered_map<std::string, CooldownEntry> cooldown_until;
std::string effective_endpoint(const std::string &endpoint) {
  return endpoint.empty() ? std::string(default_search_endpoint) : endpoint;
}
std::string format_iso_utc(std::chrono::system_clock::time_point tp) {
  const std::time_t secs = std::chrono::system_clock::to_time_t(tp);
  std::tm utc{};
  if (!gmtime_r(&secs, &utc))
    return "";
  char buf[32];
  if (std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &utc) == 0)
    return "";
  return buf;
}
std::optional<std::pair<std::chrono::seconds, std::string>>
check_cooldown(const std::string &endpoint) {
  const auto key = effective_endpoint(endpoint);
  std::lock_guard<std::mutex> lock(cooldown_mutex);
  auto it = cooldown_until.find(key);
  if (it == cooldown_until.end())
    return std::nullopt;
  const auto now = std::chrono::steady_clock::now();
  if (now >= it->second.steady_until) {
    cooldown_until.erase(it);
    return std::nullopt;
  }
  return std::pair{
      std::chrono::ceil<std::chrono::seconds>(it->second.steady_until - now),
      format_iso_utc(it->second.wall_until)};
}
std::string set_cooldown(const std::string &endpoint) {
  const auto key = effective_endpoint(endpoint);
  const auto now = std::chrono::steady_clock::now();
  const auto wall_until = std::chrono::ceil<std::chrono::seconds>(
      std::chrono::system_clock::now() + bot_check_cooldown);
  std::lock_guard<std::mutex> lock(cooldown_mutex);
  std::erase_if(cooldown_until, [now](const auto &entry) {
    return now >= entry.second.steady_until;
  });
  cooldown_until[key] = CooldownEntry{now + bot_check_cooldown, wall_until};
  return format_iso_utc(wall_until);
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
    auto semi = std::string_view(s).substr(i + 1, 12).find(';');
    if (semi == std::string_view::npos) {
      out += '&';
      continue;
    }
    const auto end = i + 1 + semi;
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
  auto space = [](unsigned char c) { return std::isspace(c); };
  auto pos = tag.find_first_of(" \t\r\n\f");
  if (pos == std::string::npos)
    return "";
  for (; pos < tag.size() && tag[pos] != '>';) {
    if (space(tag[pos]) || tag[pos] == '/' || tag[pos] == '=') {
      ++pos;
      continue;
    }
    const auto first = pos;
    while (pos < tag.size() && !space(tag[pos]) && tag[pos] != '=' &&
           tag[pos] != '>')
      ++pos;
    const auto key = lower_ascii(tag.substr(first, pos - first));
    while (pos < tag.size() && space(tag[pos]))
      ++pos;
    if (pos == tag.size() || tag[pos] != '=')
      continue;
    ++pos;
    while (pos < tag.size() && space(tag[pos]))
      ++pos;
    if (pos == tag.size())
      return "";
    const auto quote = tag[pos];
    const auto start = pos;
    if (quote == '\'' || quote == '"') {
      pos = tag.find(quote, pos + 1);
      if (pos == std::string::npos)
        return "";
      if (key == name)
        return entities(tag.substr(start + 1, pos - start - 1));
      ++pos;
    } else {
      while (pos < tag.size() && !space(tag[pos]) && tag[pos] != '>')
        ++pos;
      if (key == name)
        return entities(tag.substr(start, pos - start));
    }
  }
  return "";
}
bool class_has(const std::string &tag, const std::string &name) {
  auto c = " " + attr(tag, "class") + " ";
  for (auto &ch : c)
    if (std::isspace(static_cast<unsigned char>(ch)))
      ch = ' ';
  return c.find(" " + name + " ") != std::string::npos;
}
size_t find_next_result_link(const std::string &html, const std::string &lower,
                             size_t from) {
  size_t p = from;
  while ((p = lower.find("<a", p)) != std::string::npos) {
    if (p + 2 == lower.size() ||
        !std::isspace(static_cast<unsigned char>(lower[p + 2]))) {
      p += 2;
      continue;
    }
    auto end = lower.find('>', p);
    if (end == std::string::npos)
      return std::string::npos;
    if (class_has(html.substr(p, end - p + 1), "result-link"))
      return p;
    p = end + 1;
  }
  return std::string::npos;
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
  if (!valid_utf8(href) ||
      std::any_of(href.begin(), href.end(),
                  [](unsigned char c) { return c <= 32 || c == 127; }))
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
  return transport_cancelled() ? 1 : 0;
}
bool explicit_empty(const std::string &html) {
  constexpr std::string_view marker = "no results found";
  for (size_t lt = html.find('<'); lt != std::string::npos;) {
    const auto gt = html.find('>', lt);
    if (gt == std::string::npos)
      break;
    const auto tag = std::string_view(html).substr(lt + 1, gt - lt - 1);
    lt = html.find('<', gt + 1);
    const auto name = tag.substr(0, tag.find_first_of(" \t\r\n"));
    if (name != "html" && name != "div" && name != "p" && name != "span" &&
        name != "td" && name != "b" && name != "strong")
      continue;
    const auto len = lt == std::string::npos ? std::string::npos : lt - gt - 1;
    auto text = std::string_view(html).substr(gt + 1, len);
    const auto first = text.find_first_not_of(" \t\r\n");
    if (first == std::string_view::npos ||
        !text.substr(first).starts_with(marker))
      continue;
    text.remove_prefix(first + marker.size());
    const auto last = text.find_last_not_of(" \t\r\n");
    text = text.substr(0, last == std::string_view::npos ? 0 : last + 1);
    if (text.empty() || text == "." || text == "!" || text == " for" ||
        text.starts_with(" for "))
      return true;
  }
  return false;
}
} // namespace
namespace web_detail {
Json parse_lite(const std::string &html) {
  if (html.size() > max_response)
    throw std::runtime_error("web search response too large");
  if (!valid_utf8(html))
    throw std::runtime_error("web search response is not valid UTF-8");
  auto l = lower_ascii(html);
  if (l.find("anomaly-modal") != std::string::npos ||
      l.find("challenge-form") != std::string::npos ||
      l.find("unfortunately, bots use duckduckgo") != std::string::npos)
    throw std::runtime_error("web search returned a challenge");
  Json results = Json::array();
  bool had_result_link = false;
  size_t pos = 0;
  while ((pos = l.find("<a", pos)) != std::string::npos &&
         results.size() < 10) {
    if (pos + 2 == l.size() ||
        !std::isspace(static_cast<unsigned char>(l[pos + 2]))) {
      pos += 2;
      continue;
    }
    auto end = l.find('>', pos);
    if (end == std::string::npos)
      throw std::runtime_error("invalid search HTML");
    auto tag = html.substr(pos, end - pos + 1);
    pos = end + 1;
    if (!class_has(tag, "result-link"))
      continue;
    had_result_link = true;
    auto close = l.find("</a>", pos);
    if (close == std::string::npos)
      throw std::runtime_error("invalid result link");
    auto title = text_content(html.substr(pos, close - pos));
    auto url = destination(attr(tag, "href"));
    pos = close + 4;
    if (title.empty() || url.empty())
      continue;
    auto next = find_next_result_link(html, l, pos);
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
    results.push_back({{"title", title}, {"url", url}, {"snippet", snippet}});
  }
  if (results.empty()) {
    // A recognized empty response has an explicit message in a text node.
    // A broken link elsewhere on the page still indicates parser failure.
    if (had_result_link || !explicit_empty(l))
      throw std::runtime_error("web search response not recognized");
  }
  return results;
}
Json search_at(const std::string &query, const std::string &endpoint) {
  if (query.empty() || query.size() > 2048 ||
      std::all_of(query.begin(), query.end(),
                  [](unsigned char c) { return std::isspace(c); }))
    throw std::invalid_argument("invalid web search query");
  for (unsigned char c : query)
    if (c < 32 || c == 127)
      throw std::invalid_argument("control character in web search query");
  if (!valid_utf8(query))
    throw std::invalid_argument("web search query is not valid UTF-8");
  if (transport_cancelled())
    throw std::runtime_error("web search interrupted");
  if (auto active = check_cooldown(endpoint)) {
    const std::string until =
        active->second.empty() ? "" : ", until " + active->second;
    throw std::runtime_error(
        "DuckDuckGo bot-check cooldown is active (" +
        std::to_string(active->first.count()) + "s remaining" + until +
        "). Skipping request. Use a browser or another configured source, or "
        "set web_search to a search MCP server.");
  }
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
  std::string url = endpoint + "?q=" + escaped.get();
  Buffer b;
  curl_easy_setopt(curl.get(), CURLOPT_URL, url.c_str());
  curl_easy_setopt(curl.get(), CURLOPT_USERAGENT, "Makorin/" MAKORIN_VERSION);
  curl_easy_setopt(curl.get(), CURLOPT_PROTOCOLS_STR, "http,https");
  if (endpoint.starts_with("http://127.0.0.1:"))
    curl_easy_setopt(curl.get(), CURLOPT_NOPROXY, "127.0.0.1");
  curl_easy_setopt(curl.get(), CURLOPT_WRITEFUNCTION, write_data);
  curl_easy_setopt(curl.get(), CURLOPT_WRITEDATA, &b);
  curl_easy_setopt(curl.get(), CURLOPT_CONNECTTIMEOUT, 5L);
  curl_easy_setopt(curl.get(), CURLOPT_TIMEOUT, 15L);
  curl_easy_setopt(curl.get(), CURLOPT_NOSIGNAL, 1L);
  curl_easy_setopt(curl.get(), CURLOPT_FOLLOWLOCATION, 0L);
  curl_easy_setopt(curl.get(), CURLOPT_XFERINFOFUNCTION, progress);
  curl_easy_setopt(curl.get(), CURLOPT_NOPROGRESS, 0L);
  auto e = curl_easy_perform(curl.get());
  if (transport_cancelled())
    throw std::runtime_error("web search interrupted");
  if (e != CURLE_OK)
    throw std::runtime_error(
        b.overflow ? "web search response too large"
                   : std::string("web search transport failed: ") +
                         curl_easy_strerror(e));
  long status = 0;
  curl_easy_getinfo(curl.get(), CURLINFO_RESPONSE_CODE, &status);
  if (status == 202) {
    const auto until = set_cooldown(endpoint);
    const std::string reactivate = until.empty() ? "" : " until " + until;
    throw std::runtime_error(
        "DuckDuckGo answered with a bot check (HTTP 202) instead of results. "
        "Repeating the search will not help now (10-minute cooldown active" +
        reactivate +
        "). Use a browser or another configured source, or set web_search to a "
        "search MCP server.");
  }
  if (status != 200)
    throw std::runtime_error("web search returned HTTP " +
                             std::to_string(status));
  Json results;
  try {
    results = web_detail::parse_lite(b.data);
  } catch (const std::runtime_error &err) {
    if (std::string_view(err.what()) == "web search returned a challenge") {
      const auto until = set_cooldown(endpoint);
      const std::string reactivate = until.empty() ? "" : " until " + until;
      throw std::runtime_error(
          "DuckDuckGo answered with a bot-check challenge instead of results "
          "(10-minute cooldown active" +
          reactivate +
          "). Use a browser or another configured source, or set web_search to "
          "a search MCP server.");
    }
    throw;
  }
  return {{"query", query}, {"source", "duckduckgo"}, {"results", results}};
}
void reset_cooldown() {
  std::lock_guard<std::mutex> lock(cooldown_mutex);
  cooldown_until.clear();
}
} // namespace web_detail
bool search_available(const std::string &endpoint) {
  return !check_cooldown(endpoint).has_value();
}
long long search_cooldown_remaining_seconds(const std::string &endpoint) {
  if (auto active = check_cooldown(endpoint))
    return active->first.count();
  return 0;
}
std::string search_reactivation_iso(const std::string &endpoint) {
  if (auto active = check_cooldown(endpoint))
    return active->second;
  return "";
}
Json web_search(const std::string &query) {
  return web_detail::search_at(query, std::string(default_search_endpoint));
}
} // namespace mk
