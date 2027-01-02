#include "antigravity.hpp"
#include "provider.hpp"
#include "state.hpp"
#include "version.hpp"
#include <algorithm>
#include <climits>
#include <cstdint>
#include <sstream>
#include <unistd.h>
namespace mk {
using namespace std;
static bool is_envelope(const Json &j) {
  return j.is_object() && (j.contains("text") || j.contains("calls"));
}
static size_t find_closing_fence(const string &text, size_t start,
                                 bool respect_json_strings) {
  bool in_string = false;
  bool escaped = false;
  for (size_t i = start; i < text.size(); ++i) {
    char ch = text[i];
    if (respect_json_strings && in_string) {
      if (escaped)
        escaped = false;
      else if (ch == '\\')
        escaped = true;
      else if (ch == '"')
        in_string = false;
      continue;
    }
    if (respect_json_strings && ch == '"') {
      in_string = true;
      continue;
    }
    if (i + 3 <= text.size() && text.compare(i, 3, "```") == 0)
      return i;
  }
  return string::npos;
}
static Json extract_envelope_candidate(const string &text) {
  vector<Json> fenced;
  size_t pos = 0;
  while ((pos = text.find("```", pos)) != string::npos) {
    auto nl = text.find('\n', pos + 3);
    if (nl == string::npos)
      break;
    auto language = trim(text.substr(pos + 3, nl - pos - 3));
    const bool json_fence =
        language.empty() || language == "json" || language == "JSON";
    size_t close = json_fence ? find_closing_fence(text, nl + 1, true)
                              : text.find("```", nl + 1);
    if (close == string::npos && json_fence)
      close = text.find("```", nl + 1);
    if (close == string::npos)
      break;
    if (json_fence) {
      auto j = Json::parse(text.substr(nl + 1, close - nl - 1), nullptr, false);
      if (is_envelope(j))
        fenced.push_back(std::move(j));
    }
    pos = close + 3;
  }
  if (fenced.size() == 1)
    return fenced.front();
  if (fenced.size() > 1)
    return Json();
  vector<Json> candidates;
  for (size_t i = 0; i < text.size(); ++i) {
    if (text[i] != '{')
      continue;
    int depth = 0;
    bool in_string = false;
    bool escaped = false;
    for (size_t j = i; j < text.size(); ++j) {
      char ch = text[j];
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
        auto parsed = Json::parse(text.substr(i, j - i + 1), nullptr, false);
        if (is_envelope(parsed))
          candidates.push_back(std::move(parsed));
        i = j;
        break;
      }
    }
  }
  if (candidates.size() == 1)
    return candidates.front();
  return Json();
}
static Json parse_envelope(const Json &result) {
  if (!result.is_object() || !result.contains("status") ||
      !result["status"].is_string() || result["status"] != "SUCCESS" ||
      !result.contains("response") || !result["response"].is_string())
    throw runtime_error("Antigravity did not complete the request");
  auto text = trim(result["response"].get<string>());
  auto parsed = Json::parse(text, nullptr, false);
  if (!parsed.is_object())
    parsed = extract_envelope_candidate(text);
  if (!parsed.is_object())
    throw runtime_error("Antigravity returned a malformed tool envelope");
  Json calls = Json::array();
  if (parsed.contains("calls") && !parsed["calls"].is_null()) {
    if (!parsed["calls"].is_array())
      throw runtime_error("Antigravity returned a malformed tool envelope");
    calls = parsed["calls"];
  }
  string reply_text;
  if (!parsed.contains("text") || parsed["text"].is_null()) {
    if (calls.empty())
      throw runtime_error("Antigravity returned a malformed tool envelope");
  } else if (!parsed["text"].is_string())
    throw runtime_error("Antigravity returned a malformed tool envelope");
  else
    reply_text = parsed["text"].get<string>();
  Json wire = {{"role", "assistant"}, {"content", reply_text}};
  for (size_t idx = 0; idx < calls.size(); ++idx) {
    const auto &c = calls[idx];
    if (!c.is_object() || !c.contains("name") || !c["name"].is_string() ||
        c["name"].get<string>().empty())
      throw runtime_error("Antigravity returned a malformed tool envelope");
    string id;
    if (!c.contains("id") || c["id"].is_null() ||
        (c["id"].is_string() && c["id"].get<string>().empty()))
      id = "agy-call-" + random_id(4) + "-" + to_string(idx);
    else if (c["id"].is_string())
      id = c["id"].get<string>();
    else
      throw runtime_error("Antigravity returned a malformed tool envelope");
    if (!c.contains("args") || !c["args"].is_object())
      throw runtime_error("Invalid tool arguments");
    wire["tool_calls"].push_back(
        {{"type", "function"},
         {"id", id},
         {"function",
          {{"name", c["name"]}, {"arguments", dump(c["args"])}}}});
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
    if (!u.contains(k))
      return nullptr;
    const auto &v = u[k];
    if (v.is_number_unsigned()) {
      const auto n = v.get<uint64_t>();
      return n <= static_cast<uint64_t>(INT64_MAX)
                 ? Json(static_cast<int64_t>(n))
                 : Json(nullptr);
    }
    if (v.is_number_integer()) {
      const auto n = v.get<int64_t>();
      return n >= 0 ? Json(n) : Json(nullptr);
    }
    return nullptr;
  };
  auto input = count("input_tokens"), cached = count("cache_read_tokens"),
       cache_write = count("cache_write_tokens");
  auto out = count("output_tokens"), total = count("total_tokens"),
       thinking = count("thinking_tokens"),
       reasoning = count("reasoning_tokens");
  if (input.is_number_integer() && cached.is_number_integer() &&
      cached.get<int64_t>() > 0) {
    bool already_included = false;
    if (total.is_number_integer() && out.is_number_integer()) {
      const int64_t in_v = input.get<int64_t>(), out_v = out.get<int64_t>(),
                    tot_v = total.get<int64_t>();
      const int64_t t_v =
          thinking.is_number_integer() ? thinking.get<int64_t>() : 0;
      const int64_t r_v =
          reasoning.is_number_integer() ? reasoning.get<int64_t>() : 0;
      const int64_t extra = max(t_v, r_v);
      if (in_v <= tot_v &&
          (tot_v - in_v == out_v ||
           (out_v <= tot_v - in_v && tot_v - in_v - out_v == extra)))
        already_included = true;
    }
    if (!already_included) {
      const int64_t in_v = input.get<int64_t>(), ca_v = cached.get<int64_t>();
      input = (ca_v <= INT64_MAX - in_v) ? in_v + ca_v : INT64_MAX;
    }
  }
  Json receipt = {{"input", input},
                  {"cached", cached},
                  {"output", out},
                  {"cost", nullptr},
                  {"raw", u}};
  if (!cache_write.is_null())
    receipt["cache_write"] = cache_write;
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
      nlohmann::ordered_json{{"tools", tools}, {"messages", messages}}.dump(
          -1, ' ', false, nlohmann::ordered_json::error_handler_t::replace);
  Json request = {{"event", "user"},
                  {"message",
                   {{"content", Json::array({{{"type", "text"},
                                              {"text", instruction}}})}}}};
  return dump(request) + "\n";
}
Json antigravity(const Json &config, const string &model, const Json &messages,
                 const Json &tools, int timeout) {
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
               agy_payload(messages, tools), timeout, 8 << 20);
  if (r.end == Result::cancelled || r.code == 130)
    throw runtime_error("Antigravity cancelled");
  if (r.end == Result::timed_out)
    throw runtime_error("Antigravity timed out");
  if (r.code) {
    auto detail = clipped(safe(redact(trim(r.err))), 200);
    throw runtime_error("Antigravity failed (exit " + to_string(r.code) +
                        "). Check agy login and agy models." +
                        (detail.empty() ? "" : " " + detail));
  }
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
namespace {
Json query_provider_quota(const string &provider, const string &model,
                          const Json &options) {
  Json q = {{"provider", provider}, {"status", "unsupported"}};
  const bool chatgpt = provider == "chatgpt";
  const string transport = options.contains("transport") &&
                                   options["transport"].is_string()
                               ? options["transport"].get<string>()
                               : "";
  const bool agy = provider == "gemini" && transport == "antigravity";
  const bool grok = provider == "grok";
  if (!chatgpt && !agy && !grok)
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
          Json primary = limits.value("primary", Json{});
          Json secondary = limits.value("secondary", Json{});
          if (!secondary.is_object() &&
              d["result"].contains("rateLimitsByLimitId") &&
              d["result"]["rateLimitsByLimitId"].is_object()) {
            const int primary_mins =
                primary.is_object() ? primary.value("windowDurationMins", 0)
                                    : 0;
            for (const auto &[_, bucket] :
                 d["result"]["rateLimitsByLimitId"].items()) {
              if (!bucket.is_object())
                continue;
              for (auto key : {"primary", "secondary"}) {
                if (!bucket.contains(key) || !bucket[key].is_object())
                  continue;
                const auto &cand = bucket[key];
                int mins = cand.value("windowDurationMins", 0);
                if (!primary.is_object()) {
                  primary = cand;
                } else if (mins > 0 && mins != primary_mins) {
                  secondary = cand;
                  break;
                }
              }
              if (secondary.is_object())
                break;
            }
          }
          if (primary.is_object() || secondary.is_object()) {
            q[provider] = {{"primary", std::move(primary)},
                           {"secondary", std::move(secondary)}};
            break;
          }
        }
      }
    } else if (agy) {
      auto cli = options.contains("cli") && options["cli"].is_string()
                     ? options["cli"].get<string>()
                     : "agy";
      auto r = run({cli, "usage", "--json"}, "", 15, 65536);
      if (r.code)
        return failed(r.code);
      auto data = Json::parse(r.out);
      if (!data.is_object() ||
          (!data.contains("response") && !data.contains("command"))) {
        q["reason"] = "invalid client response";
        return q;
      }
      const bool want_claude =
          model.find("/claude-") != string::npos ||
          (options.contains("model") && options["model"].is_string() &&
           options["model"].get<string>().starts_with("claude-"));
      vector<string> gemini_lines, claude_lines;
      if (data.contains("response") && data["response"].is_string()) {
        istringstream lines(data["response"].get<string>());
        for (string line; getline(lines, line);) {
          auto tab = line.find('\t');
          if (tab == string::npos)
            continue;
          string group = lower_ascii(line.substr(0, tab));
          string rest = line.substr(tab + 1);
          if (group.starts_with("gemini"))
            gemini_lines.push_back(std::move(rest));
          else if (group.starts_with("claude"))
            claude_lines.push_back(std::move(rest));
        }
      }
      if (gemini_lines.empty() && claude_lines.empty() &&
          data.contains("command") && data["command"].is_object() &&
          data["command"].contains("data") &&
          data["command"]["data"].is_object() &&
          data["command"]["data"].contains("groups") &&
          data["command"]["data"]["groups"].is_array()) {
        for (const auto &grp : data["command"]["data"]["groups"]) {
          if (!grp.is_object() || !grp.contains("buckets") ||
              !grp["buckets"].is_array())
            continue;
          string gname = lower_ascii(grp.value("name", ""));
          auto *dst = gname.starts_with("gemini")   ? &gemini_lines
                      : gname.starts_with("claude") ? &claude_lines
                                                    : nullptr;
          if (!dst)
            continue;
          for (const auto &b : grp["buckets"]) {
            if (!b.is_object() || !b.contains("remaining_fraction") ||
                !b["remaining_fraction"].is_number())
              continue;
            double frac = b["remaining_fraction"].get<double>();
            if (!isfinite(frac) || frac < 0.0 || frac > 1.0)
              continue;
            int pct = static_cast<int>(llround(frac * 100.0));
            string win = lower_ascii(b.value("window", ""));
            string label = win == "weekly" || win == "7d"
                               ? "Weekly Limit Remaining"
                           : win == "5h" ? "Five Hour Limit Remaining"
                                         : b.value("name", "");
            if (!label.empty())
              dst->push_back(label + "\t" + to_string(pct) + "%");
          }
        }
      }
      const bool use_claude =
          (want_claude && !claude_lines.empty()) ||
          (gemini_lines.empty() && !claude_lines.empty());
      const auto &chosen = use_claude ? claude_lines : gemini_lines;
      if (!chosen.empty()) {
        q[provider] = Json::array();
        for (const auto &entry : chosen)
          q[provider].push_back(entry);
        if (use_claude)
          q["gemini_label"] = "Claude/GPT";
      }
    } else if (grok) {
      auto cli = options.contains("cli") && options["cli"].is_string()
                     ? options["cli"].get<string>()
                     : "grok";
      auto r = run({cli, "usage", "--json"}, "", 5, 65536);
      if (r.code) {
        auto combined = lower_ascii(r.out + "\n" + r.err);
        if (combined.find("can't show your plan's usage") != string::npos ||
            combined.find("run /usage inside grok") != string::npos) {
          q.erase(provider);
          q["status"] = "unsupported";
          return q;
        }
        return failed(r.code);
      }
      auto data = Json::parse(r.out, nullptr, false);
      if (!data.is_object()) {
        q["reason"] = "invalid client response";
        return q;
      }
      const Json &src =
          data.contains("rateLimits") && data["rateLimits"].is_object()
              ? data["rateLimits"]
              : data;
      Json primary = src.value("primary", Json{});
      Json secondary = src.value("secondary", Json{});
      if (primary.is_object() || secondary.is_object()) {
        q[provider] = {{"primary", std::move(primary)},
                       {"secondary", std::move(secondary)}};
      } else if (src.contains("windows") && src["windows"].is_array() &&
                 !src["windows"].empty()) {
        q[provider] = {{"windows", src["windows"]}};
      }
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
} // namespace

Json quota(const Json &config) {
  if (!config.is_object() || !config.contains("model") ||
      !config["model"].is_string())
    return {{"provider", ""}, {"status", "unsupported"}};
  auto providers =
      config.contains("providers") && config["providers"].is_object()
          ? config["providers"]
          : Json::object();
  auto provider_of = [](const string &m) { return m.substr(0, m.find('/')); };
  auto options_of = [&](const string &p) {
    return providers.contains(p) && providers[p].is_object() ? providers[p]
                                                             : Json::object();
  };
  const string main_model = config["model"].get<string>();
  const string main_provider = provider_of(main_model);
  vector<pair<string, string>> targets;
  set<string> seen;
  auto add_role = [&](const char *key) {
    if (!config.contains(key) || !config[key].is_string())
      return;
    string m = config[key].get<string>();
    if (m.empty())
      return;
    string p = provider_of(m);
    if (seen.insert(p).second)
      targets.emplace_back(std::move(p), std::move(m));
  };
  add_role("model");
  add_role("sub_model");
  add_role("review_model");

  Json merged = query_provider_quota(main_provider, main_model,
                                     options_of(main_provider));
  for (size_t i = 1; i < targets.size(); ++i) {
    const auto &[p, m] = targets[i];
    auto extra = query_provider_quota(p, m, options_of(p));
    if (extra.value("status", "") == "available" && extra.contains(p)) {
      merged[p] = extra[p];
      if (extra.contains("gemini_label"))
        merged["gemini_label"] = extra["gemini_label"];
      if (merged.value("status", "") != "available") {
        merged["status"] = "available";
        merged.erase("reason");
      }
    }
  }
  return merged;
}
} // namespace mk
