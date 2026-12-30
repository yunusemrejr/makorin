#include "antigravity.hpp"
#include "provider.hpp"
#include "version.hpp"
#include <sstream>
#include <unistd.h>
namespace mk {
using namespace std;
static Json parse_envelope(const Json &result) {
  if (result.at("status") != "SUCCESS")
    throw runtime_error("Antigravity did not complete the request");
  auto text = trim(result.at("response"));
  if (text.starts_with("```") && text.ends_with("```")) {
    auto end = text.find('\n');
    if (end != string::npos && end + 4 <= text.size()) {
      auto language = trim(text.substr(3, end - 3));
      if (language.empty() || language == "json" || language == "JSON")
        text = text.substr(end + 1, text.size() - end - 4);
    } else if (text.starts_with("```json") && text.size() >= 10)
      text = text.substr(7, text.size() - 10);
  }
  auto parsed = Json::parse(text, nullptr, false);
  if (!parsed.is_object() || !parsed.contains("calls") ||
      !parsed.at("calls").is_array() || !parsed.contains("text") ||
      !parsed.at("text").is_string())
    throw runtime_error("Antigravity returned a malformed tool envelope");
  Json wire = {{"role", "assistant"}, {"content", parsed.at("text")}};
  for (auto &c : parsed.at("calls")) {
    if (!c.at("args").is_object())
      throw runtime_error("Invalid tool arguments");
    wire["tool_calls"].push_back(
        {{"type", "function"},
         {"id", c.at("id")},
         {"function",
          {{"name", c.at("name")}, {"arguments", c.at("args").dump()}}}});
  }
  auto response = provider_detail::parse_completion(
      {{"choices",
        Json::array({{{"message", wire}, {"finish_reason", "stop"}}})}});
  return response;
}
Json agy_response(const Json &result) {
  auto u = result.is_object() ? result.value("usage", Json::object())
                              : Json::object();
  if (!u.is_object())
    u = Json::object();
  auto count = [&](const char *k) -> Json {
    if (u.contains(k) && u[k].is_number_integer() && u[k].get<double>() >= 0)
      return u[k];
    return nullptr;
  };
  auto input = count("input_tokens"), cached = count("cache_read_tokens");
  if (input.is_number() && cached.is_number())
    input = input.get<double>() + cached.get<double>();
  Json receipt = {{"input", input},
                  {"cached", cached},
                  {"output", count("output_tokens")},
                  {"cost", nullptr},
                  {"raw", u}};
  try {
    auto response = parse_envelope(result);
    response["usage"] = receipt;
    return response;
  } catch (const exception &e) {
    if (!u.empty())
      throw ReceiptError(e.what(), receipt);
    throw;
  }
}
string agy_payload(const Json &messages, const Json &tools) {
  string instruction =
      R"(Act as a model for Makorin. Do not use Antigravity tools. Reply only with JSON {"text":"answer","calls":[]}. To request Makorin tools return {"text":"short public plan","calls":[{"id":"unique","name":"tool","args":{}}]}. Never execute them yourself. Follow the system message. )" +
      nlohmann::ordered_json{{"tools", tools}, {"messages", messages}}.dump();
  Json request = {{"event", "user"},
                  {"message",
                   {{"content", Json::array({{{"type", "text"},
                                              {"text", instruction}}})}}}};
  return request.dump() + "\n";
}
Json antigravity(const Json &config, const string &model, const Json &messages,
                 const Json &tools) {
  auto c = config.at("providers").at("gemini");
  string selected = model == "default" ? c.at("model").get<string>() : model;
  if (!selected.starts_with("gemini-") && !selected.starts_with("claude-"))
    throw invalid_argument("Select a subscription model from agy models");
  string dir = "/tmp/makorin-agy-XXXXXX";
  if (!mkdtemp(dir.data()))
    throw runtime_error("Cannot create provider workspace");
  struct Scratch {
    fs::path dir;
    ~Scratch() {
      error_code ec;
      fs::remove_all(dir, ec);
    }
  } scratch{dir};
  auto r = run({dir, c.value("cli", "agy"), "--no-server", "--sandbox",
                "--mode", "plan", "--model", selected, "--input-format",
                "stream-json", "--output-format", "stream-json", "--print", ""},
               agy_payload(messages, tools), 180, 8 << 20);
  if (r.end == Result::cancelled || r.code == 130)
    throw runtime_error("Antigravity cancelled");
  if (r.end == Result::timed_out)
    throw runtime_error("Antigravity timed out");
  if (r.code)
    throw runtime_error("Antigravity failed (exit " + to_string(r.code) +
                        "). Check agy login and agy models.");
  istringstream lines(r.out);
  for (string line; getline(lines, line);) {
    auto item = Json::parse(line, nullptr, false);
    if (item.is_object() && item.value("event", "") == "result")
      return agy_response(item.at("result"));
  }
  throw runtime_error("Antigravity stream ended before the result");
}
Json quota(const Json &config) {
  const string model = config.at("model");
  const string provider = model.substr(0, model.find('/'));
  auto providers = config.value("providers", Json::object());
  const auto options = providers.value(provider, Json::object());
  Json q = {{"provider", provider}, {"status", "unsupported"}};
  const bool chatgpt = provider == "chatgpt";
  if (!chatgpt &&
      !(provider == "gemini" && options.value("transport", "") == "antigravity"))
    return q;
  q["status"] = "unavailable";
  q[provider] = nullptr;
  auto failed = [&](int code) {
    q["reason"] = code == 124 ? "timeout" :
                  code == 130 ? "cancelled" : "client exit";
    return q;
  };
  try {
    if (chatgpt) {
      auto cli = options.value("cli", "codex");
      const string request =
        R"({"method":"initialize","id":1,"params":{"clientInfo":{"name":"makorin","version":")" MAKORIN_VERSION
        R"("}}}
{"method":"initialized"}
{"method":"account/rateLimits/read","id":2}
)";
      auto r = run({cli, "app-server"}, request, 12, 1 << 20, "\"rateLimits\"");
      if (r.code)
        return failed(r.code);
      istringstream lines(r.out);
      for (string line; getline(lines, line);) {
        auto d = Json::parse(line, nullptr, false);
        if (d.is_object() && d.contains("id") && d["id"] == 2 &&
            d.contains("result") && d["result"].is_object() &&
            d["result"].contains("rateLimits") &&
            d["result"]["rateLimits"].is_object()) {
          const auto &limits = d["result"]["rateLimits"];
          if (limits.value("primary", Json{}).is_object() ||
              limits.value("secondary", Json{}).is_object()) {
            q[provider] = {{"primary", limits.value("primary", Json{})},
                           {"secondary", limits.value("secondary", Json{})}};
            break;
          }
        }
      }
    } else {
      auto r = run({options.value("cli", "agy"), "usage", "--json"}, "", 15, 65536);
      if (r.code)
        return failed(r.code);
      auto data = Json::parse(r.out);
      istringstream lines(data.at("response").get<string>());
      for (string line; getline(lines, line);)
        if (line.starts_with("Gemini Models\t"))
          q[provider].push_back(line.substr(14));
    }
    if (q[provider].is_null())
      q["reason"] = "no quota windows returned";
    else
      q["status"] = "available";
  } catch (const system_error &) {
    q["reason"] = "client unavailable";
  } catch (const exception &) {
    q["reason"] = "invalid client response";
  }
  return q;
}
} // namespace mk
