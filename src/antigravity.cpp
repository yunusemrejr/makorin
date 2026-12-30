#include "antigravity.hpp"
#include "provider.hpp"
#include "version.hpp"
#include <sstream>
#include <unistd.h>
namespace mk {
using namespace std;
static string extract_json_object(const string &text) {
  auto start = text.find('{');
  if (start == string::npos)
    return {};
  int depth = 0;
  bool in_string = false;
  bool escaped = false;
  for (size_t i = start; i < text.size(); ++i) {
    char ch = text[i];
    if (in_string) {
      if (escaped)
        escaped = false;
      else if (ch == '\\')
        escaped = true;
      else if (ch == '"')
        in_string = false;
      continue;
    }
    if (ch == '"')
      in_string = true;
    else if (ch == '{')
      ++depth;
    else if (ch == '}' && --depth == 0) {
      // Reject ambiguous replies containing a second JSON object or code fence.
      auto tail = text.substr(i + 1);
      if (tail.find('{') != string::npos || tail.find('}') != string::npos)
        return {};
      return text.substr(start, i - start + 1);
    }
  }
  return {};
}
static Json parse_envelope(const Json &result) {
  if (!result.is_object() || !result.contains("status") ||
      !result["status"].is_string() || result["status"] != "SUCCESS" ||
      !result.contains("response") || !result["response"].is_string())
    throw runtime_error("Antigravity did not complete the request");
  auto text = trim(result["response"].get<string>());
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
  if (!parsed.is_object()) {
    auto candidate = extract_json_object(text);
    if (!candidate.empty())
      parsed = Json::parse(candidate, nullptr, false);
  }
  if (!parsed.is_object() || !parsed.contains("text") ||
      !parsed["text"].is_string())
    throw runtime_error("Antigravity returned a malformed tool envelope");
  Json calls = Json::array();
  if (parsed.contains("calls") && !parsed["calls"].is_null()) {
    if (!parsed["calls"].is_array())
      throw runtime_error("Antigravity returned a malformed tool envelope");
    calls = parsed["calls"];
  }
  Json wire = {{"role", "assistant"}, {"content", parsed["text"]}};
  for (auto &c : calls) {
    if (!c.is_object() || !c.contains("id") || !c["id"].is_string() ||
        !c.contains("name") || !c["name"].is_string())
      throw runtime_error("Antigravity returned a malformed tool envelope");
    if (!c.contains("args") || !c["args"].is_object())
      throw runtime_error("Invalid tool arguments");
    wire["tool_calls"].push_back(
        {{"type", "function"},
         {"id", c["id"]},
         {"function", {{"name", c["name"]}, {"arguments", c["args"].dump()}}}});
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
  if (!config.is_object() || !config.contains("providers") ||
      !config["providers"].is_object() ||
      !config["providers"].contains("gemini") ||
      !config["providers"]["gemini"].is_object())
    throw runtime_error("Gemini provider configuration is missing");
  const auto &c = config["providers"]["gemini"];
  if (model == "default" && (!c.contains("model") || !c["model"].is_string()))
    throw invalid_argument("Select a subscription model from agy models");
  string selected = model == "default" ? c["model"].get<string>() : model;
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
  string cli =
      c.contains("cli") && c["cli"].is_string() ? c["cli"].get<string>() : "agy";
  auto r = run({dir, cli, "--no-server", "--sandbox", "--mode", "plan",
                "--model", selected, "--input-format", "stream-json",
                "--output-format", "stream-json", "--print", ""},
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
    if (item.is_object() && item.contains("event") &&
        item["event"].is_string() && item["event"] == "result" &&
        item.contains("result"))
      return agy_response(item["result"]);
  }
  throw runtime_error("Antigravity stream ended before the result");
}
Json quota(const Json &config) {
  if (!config.is_object() || !config.contains("model") ||
      !config["model"].is_string())
    return {{"provider", ""}, {"status", "unsupported"}};
  const string model = config["model"].get<string>();
  const string provider = model.substr(0, model.find('/'));
  auto providers = config.contains("providers") && config["providers"].is_object()
                       ? config["providers"]
                       : Json::object();
  const auto options = providers.contains(provider) && providers[provider].is_object()
                           ? providers[provider]
                           : Json::object();
  Json q = {{"provider", provider}, {"status", "unsupported"}};
  const bool chatgpt = provider == "chatgpt";
  const string transport = options.contains("transport") &&
                                   options["transport"].is_string()
                               ? options["transport"].get<string>()
                               : "";
  if (!chatgpt && !(provider == "gemini" && transport == "antigravity"))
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
      auto cli = options.contains("cli") && options["cli"].is_string()
                     ? options["cli"].get<string>()
                     : "codex";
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
      auto cli = options.contains("cli") && options["cli"].is_string()
                     ? options["cli"].get<string>()
                     : "agy";
      auto r = run({cli, "usage", "--json"}, "", 15, 65536);
      if (r.code)
        return failed(r.code);
      auto data = Json::parse(r.out);
      if (!data.is_object() || !data.contains("response") ||
          !data["response"].is_string()) {
        q["reason"] = "invalid client response";
        return q;
      }
      istringstream lines(data["response"].get<string>());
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
