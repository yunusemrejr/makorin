#include "provider.hpp"
#include "accounting.hpp"
#include "antigravity.hpp"
#include "commands.hpp"
#include "loopback.hpp"
#include <algorithm>
#include <arpa/inet.h>
#include <array>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <limits>
#include <netinet/in.h>
#include <source_location>
#include <stdexcept>
#include <sys/socket.h>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <vector>
using mk::Json;
namespace {
void check(bool b,
           std::source_location where = std::source_location::current()) {
  if (!b)
    throw std::runtime_error("provider assertion failed on line " +
                             std::to_string(where.line()));
}
template <class F> void rejects(F f) {
  try {
    f();
  } catch (const std::exception &) {
    return;
  }
  throw std::runtime_error("provider accepted invalid input");
}

struct LocalServer {
  int listener = -1;
  int port = 0;
  std::thread worker;
  LocalServer() {
    listener = socket(AF_INET, SOCK_STREAM, 0);
    if (listener < 0)
      throw std::runtime_error("fixture socket failed");
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = 0;
    if (bind(listener, reinterpret_cast<sockaddr *>(&a), sizeof(a)) ||
        listen(listener, 4)) {
      close(listener);
      throw std::runtime_error("fixture bind failed");
    }
    socklen_t n = sizeof(a);
    getsockname(listener, reinterpret_cast<sockaddr *>(&a), &n);
    port = ntohs(a.sin_port);
    worker = std::thread([this] {
      for (int i = 0; i < 4; ++i) {
        int fd = accept(listener, nullptr, nullptr);
        if (fd < 0)
          return;
        std::string request;
        char buf[4096];
        while (request.find("\r\n\r\n") == std::string::npos) {
          auto n = recv(fd, buf, sizeof(buf), 0);
          if (n <= 0)
            break;
          request.append(buf, n);
        }
        auto end = request.find("\r\n\r\n");
        if (end == std::string::npos) {
          close(fd);
          return;
        }
        auto length = request.find("Content-Length:");
        size_t bodylen =
            length == std::string::npos
                ? 0
                : static_cast<size_t>(std::stoul(request.substr(length + 15)));
        while (request.size() < end + 4 + bodylen) {
          auto n = recv(fd, buf, sizeof(buf), 0);
          if (n <= 0)
            break;
          request.append(buf, n);
        }
        bool ok =
            (i != 2 || request.find("Authorization: Bearer fixture-secret") !=
                           std::string::npos) &&
            (i == 2 || request.find("Authorization:") == std::string::npos);
        Json body;
        if (i == 3) {
          ok = ok && request.starts_with("GET /v1/models ");
          body = {{"data", Json::array({{{"id", "alpha"}},
                                        {{"id", "alpha"}},
                                        {{"id", "beta"}}})}};
        } else if (i == 1)
          body = {{"data",
                   Json::array({{{"index", 0},
                                 {"embedding", Json::array({0.25, 0.5})}}})},
                  {"usage", {{"prompt_tokens", 2}}}};
        else
          body = {
              {"choices", Json::array({{{"finish_reason", "stop"},
                                        {"message",
                                         {{"role", "assistant"},
                                          {"content", "local answer"}}}}})}};
        auto data = body.dump();
        auto response = std::string(ok ? "HTTP/1.1 200 OK\r\n"
                                       : "HTTP/1.1 400 Bad Request\r\n") +
                        "Content-Type: application/json\r\nContent-Length: " +
                        std::to_string(data.size()) +
                        "\r\nConnection: close\r\n\r\n" + data;
        size_t sent = 0;
        while (sent < response.size()) {
          auto n = send(fd, response.data() + sent, response.size() - sent,
                        MSG_NOSIGNAL);
          if (n <= 0)
            break;
          sent += static_cast<size_t>(n);
        }
        close(fd);
      }
    });
  }
  ~LocalServer() {
    shutdown(listener, SHUT_RDWR);
    close(listener);
    if (worker.joinable())
      worker.join();
  }
};
void decision_catalogs() {
  using namespace std;
  for (const auto *field : {"prompt_tokens_details", "input_tokens_details"}) {
    auto completion = mk::provider_detail::parse_completion(
        {{"choices",
          Json::array({{{"message", {{"role", "assistant"}, {"content", "ok"}}},
                        {"finish_reason", "stop"}}})},
         {"usage",
          {{"prompt_tokens", 100},
           {field, {{"cached_tokens", 40}, {"cache_write_tokens", 25}}}}}});
    check(completion["usage"]["cache_write"] == 25 &&
          completion["usage"]["cached"] == 40);
    auto with_null = mk::provider_detail::parse_completion(
        {{"choices",
          Json::array({{{"message", {{"role", "assistant"}, {"content", "ok"}}},
                        {"finish_reason", "stop"}}})},
         {"usage", {{"prompt_tokens", 100}, {field, nullptr}}}});
    check(with_null["usage"]["input"] == 100 &&
          with_null["usage"]["cached"].is_null());
  }
  const string jev = "openrouter/typesafe/jev-1.16";
  Json messages =
      Json::array({{{"role", "system"}, {"content", "internal guidance"}},
                   {{"role", "user"}, {"content", "Assess the request"}}});
  atomic<size_t> bytes = 0;
  mk_fixture::Loopback api([&](const string &request) -> mk_fixture::HttpReply {
    check(request.find("Authorization:") == string::npos);
    if (request.starts_with("GET /v1/models?output_modalities=all "))
      return {200, R"({"data":[
        {"id":"typesafe/jev-1.16","endpoints":["/api/v1/decisions"]},
        {"id":"baseten/elephant-1","endpoints":["/api/v1/decisions"]},
        {"id":"deepseek/a-new-release","context_length":77777,"top_provider":{"max_completion_tokens":1234},"pricing":{"prompt":"0.000001","completion":"0.000002","input_cache_read":"0.0000001"},"supported_reasoning_efforts":["low","high"],"supported_parameters":["reasoning","tools"],"architecture":{"input_modalities":["text","image"]},"endpoints":["/api/v1/chat/completions"]},
        {"id":"deepseek/batch-only","endpoints":["/api/v1/batches"]},
        {"id":"deepseek/a-new-release","endpoints":["/api/v1/chat/completions"]},
        {"id":"typesafe/jev-9.99"},
        {"id":"typesafe/jev-1.15","endpoints":["/api/v1/chat/completions"]},
        {"id":"typesafe/jev-router","endpoints":["/api/v1/chat/completions"]},
        {"id":"openai/gpt-6","endpoints":["/api/v1/decisions"]},
        {"id":"openrouter/auto"},{"id":"deepseek/bad\nline"}]})",
              ""};
    if (request.starts_with("GET /v1/models "))
      return {
          200,
          R"({"data":[{"id":"typesafe/jev-1.14","supported_endpoint_types":["systemone"]},{"id":"deepseek/new-id","supported_endpoint_types":["openai"]}]})",
          ""};
    auto data = request.substr(request.find("\r\n\r\n") + 4);
    bytes = data.size();
    auto body = Json::parse(data);
    check(!body.contains("messages") && !body.contains("tools") &&
          body.at("state") == "Assess the request" &&
          body.at("questions").at("effort").at("criteria").size() == 3 &&
          data.find("internal guidance") == string::npos);
    if (body.at("model") == "typesafe/jev-1.14")
      check(request.starts_with("POST /v1/systemone "));
    else
      check(request.starts_with("POST /v1/decisions "));
    if (body.at("model") == "baseten/elephant-1")
      return {
          200,
          R"({"answers":{"effort":{"type":"choice","choice":"bad"}},"usage":{"input_tokens":7,"cost":0.001}})",
          ""};
    return {
        200,
        R"({"answers":{"effort":{"type":"choice","choice":"high"}},"usage":{"input_tokens":3,"output_tokens":1,"cost":0.001}})",
        ""};
  });
  Json cfg;
  for (string name : {"openrouter", "orcarouter"})
    cfg["providers"][name] = {{"base_url", api.endpoint() + "v1"},
                              {"api_key_env", ""}};
  auto inventory = mk::model_inventory(cfg, "openrouter");
  check(inventory.at("ids") ==
        Json::array({jev, "openrouter/baseten/elephant-1",
                     "openrouter/deepseek/a-new-release"}));
  check(inventory.at("metadata")
            .at("openrouter/deepseek/a-new-release")
            .at("context") == 77777);
  const auto &meta =
      inventory.at("metadata").at("openrouter/deepseek/a-new-release");
  check(meta.at("max_output") == 1234 && meta.at("reasoning") == true &&
        meta.at("pricing_usd_per_token").at("prompt") == 0.000001 &&
        meta.at("input_modalities").size() == 2);
  Json discovery = {{"openrouter", inventory}};
  auto detected = mk::capabilities({{"_session_inventory", discovery}},
                                   "openrouter/deepseek/a-new-release");
  check(detected["chat"] == true && detected["tools"] == true);
  cfg["effort"] = "high";
  cfg["_model_stats"]["openrouter/deepseek/a-new-release"]["main"] = {
      {"elapsed_ms", 600},
      {"elapsed_samples", 2},
      {"successes", 3},
      {"errors", 1}};
  auto comparison = mk::model_comparison(
      cfg, discovery,
      {"openrouter/deepseek/a-new-release", "openrouter/typesafe/jev-1.16"});
  check(comparison[0]["context"]["value"] == 77777 &&
        comparison[0]["context"]["evidence"] == "verified" &&
        comparison[0]["reasoning_levels"]["value"] ==
            Json::array({"low", "high"}) &&
        comparison[0]["pricing_usd_per_token"]["value"]["input_cache_read"] ==
            .0000001 &&
        comparison[0]["max_output"]["value"] == 1234 &&
        comparison[0]["effort"]["transmitted"] == "high" &&
        comparison[0]["observed"]["latency_mean_ms"] == 300 &&
        comparison[0]["observed"]["success_rate"] == 0.75 &&
        comparison[1]["observed"]["success_rate"].is_null() &&
        comparison[0]["subscription_access"]["value"].is_null());
  Json menu_config = cfg;
  menu_config["model"] = "openrouter/deepseek/a-new-release";
  for (const auto *field :
       {"sub_model", "review_model", "decision_model", "embedding_model"})
    menu_config[field] = "";
  menu_config["favorites"] = Json::array({"openrouter/deepseek/a-new-release"});
  menu_config["_recent_models"] =
      Json::array({"openrouter/deepseek/a-new-release"});
  mk::Commands menu(menu_config, "fixture", discovery);
  auto decisions = menu.model_catalog("/decision-model");
  Json empty_decisions = {
      {"openrouter", {{"metadata", Json::object()}, {"ids", Json::array()}}}};
  mk::Commands empty_menu(menu_config, "fixture", empty_decisions);
  int compatible_options = 0;
  for (const auto &row : empty_menu.model_catalog("/decision-model"))
    if (row["selectable"] == true) {
      ++compatible_options;
      check(row["id"] == "off" &&
            row.at("detail").get<std::string>().find(
                "no compatible models available") != std::string::npos);
    }
  check(compatible_options == 1);
  bool has_jev = false, has_elephant = false;
  for (const auto &item : decisions) {
    const string id = item.at("id");
    if (id == jev)
      has_jev = true;
    if (id == "openrouter/baseten/elephant-1")
      has_elephant = true;
    check(id != "openrouter/deepseek/a-new-release" &&
          id != "chatgpt/default" && id != "orcarouter/");
  }
  check(has_jev && has_elephant &&
        !mk::decision_model("openrouter/baseten/chat-model") &&
        !mk::decision_model("orcarouter/typesafe/jev-1.14") &&
        mk::decision_model(jev));
  const string phantom = "openrouter/typesafe/jev-9.99";
  menu_config["decision_model"] = phantom;
  menu_config["favorites"].push_back(phantom);
  menu_config["_recent_models"].push_back(phantom);
  mk::Commands missing_menu(menu_config, "fixture", discovery);
  bool unavailable = false;
  for (const auto &item : missing_menu.model_catalog("/decision-model")) {
    check(item.at("id") != phantom);
    if (item.at("id") == "off")
      unavailable = item.at("detail").get<string>().find(
                        "saved selection unavailable") != string::npos;
  }
  check(unavailable && menu_config["decision_model"] == phantom);
  auto stale = discovery;
  stale["openrouter"]["error"] = "offline";
  mk::Commands stale_menu(menu_config, "fixture", stale);
  bool last_known = false, unverified = false;
  for (const auto &item : stale_menu.model_catalog("/decision-model")) {
    if (item.at("id") == jev)
      last_known =
          item.at("detail").get<string>().find("last known") != string::npos;
    if (item.at("id") == "off")
      unverified = item.at("detail").get<string>().find(
                       "saved selection unverified") != string::npos;
  }
  check(last_known && unverified);
  auto contradicted = discovery;
  contradicted["openrouter"]["metadata"][jev]["kind"] = "chat";
  mk::Commands contradicted_menu(menu_config, "fixture", contradicted);
  for (const auto &item : contradicted_menu.model_catalog("/decision-model"))
    check(item.at("id") != jev);
  menu_config["decision_model"] = "ollama/legacy-chat";
  mk::Commands legacy_menu(menu_config, "fixture", discovery);
  for (const auto &item : legacy_menu.model_catalog("/decision-model"))
    check(item.at("id") != "ollama/legacy-chat");
  auto fuzzy = menu.preview("/model dskanr");
  check(!fuzzy.items.empty() &&
        fuzzy.items.front().name == "openrouter/deepseek/a-new-release" &&
        fuzzy.items.front().detail.find("favorite") != string::npos &&
        fuzzy.items.front().detail.find("recent") != string::npos);
  check(mk::adapter_info(cfg, "openrouter/deepseek/a-new-release",
                         "")["transmitted_effort"]
            .is_null());
  check(mk::discover_models(cfg, "orcarouter") ==
        Json::array(
            {"orcarouter/deepseek/new-id", "orcarouter/typesafe/jev-1.14"}));
  for (auto id : {jev, string("orcarouter/typesafe/jev-1.14")}) {
    check(mk::capabilities(cfg, id).at("chat") == false &&
          !mk::supports_embeddings(mk::capabilities(cfg, id)));
    auto result = mk::complete(cfg, id, messages, Json::array(), "low");
    check(result.at("calls").empty() && result.at("usage").at("input") == 3 &&
          Json::parse(result.at("text").get<string>()).at("effort") == "high" &&
          mk::request_size(cfg, id, messages, Json::array(), "low") == bytes);
    rejects([&] { mk::complete(cfg, id, messages, Json::array({1}), "low"); });
  }
  try {
    mk::complete(cfg, "openrouter/baseten/elephant-1", messages, Json::array(),
                 "low");
    throw runtime_error("invalid effort was accepted");
  } catch (const mk::ReceiptError &e) {
    check(e.receipt.at("input") == 7 && e.receipt.at("cost") == 0.001);
  }
  check(!api.failed && api.requests == 5);
}
} // namespace
void test_provider() {
  decision_catalogs();
  Json response = {
      {"choices",
       Json::array({{{"finish_reason", "tool_calls"},
                     {"message",
                      {{"role", "assistant"},
                       {"content", nullptr},
                       {"tool_calls",
                        Json::array({{{"id", "call_1"},
                                      {"type", "function"},
                                      {"function",
                                       {{"name", "read"},
                                        {"arguments", "{\"x\":1}"}}}}})}}}}})},
      {"usage",
       {{"prompt_tokens", 9},
        {"completion_tokens", 2},
        {"prompt_tokens_details", {{"cached_tokens", 4}}},
        {"cost", 0.2}}}};
  auto out = mk::provider_detail::parse_completion(response);
  check(out["usage"]["input"] == 9 && out["usage"]["output"] == 2 &&
        out["calls"][0]["args"]["x"] == 1 && out["usage"]["cached"] == 4 &&
        out["usage"]["cost"] == 0.2);
  Json enriched = response;
  auto &raw_message = enriched["choices"][0]["message"];
  raw_message["reasoning_content"] = "private reasoning";
  raw_message["reasoning_details"] = Json::array({{{"opaque", "secret"}}});
  raw_message["opaque"] = "extra";
  raw_message["tool_calls"][0]["opaque"] = "extra";
  raw_message["tool_calls"][0]["function"]["opaque"] = "extra";
  auto clean = mk::provider_detail::parse_completion(enriched);
  check(clean["message"] == out["message"] && clean["calls"] == out["calls"] &&
        clean["message"]["tool_calls"][0]["function"]["arguments"] ==
            "{\"x\":1}");
  raw_message["tool_calls"].push_back(raw_message["tool_calls"][0]);
  bool duplicate_billed = false;
  try {
    mk::provider_detail::parse_completion(enriched);
  } catch (const mk::ReceiptError &e) {
    duplicate_billed = e.receipt["input"] == 9 && e.receipt["cost"] == 0.2;
  }
  check(duplicate_billed);
  Json input_details = response;
  input_details["usage"].erase("prompt_tokens_details");
  input_details["usage"]["input_tokens_details"] = {{"cached_tokens", 5}};
  check(mk::provider_detail::parse_completion(
            input_details)["usage"]["cached"] == 5);
  for (auto reason : {"error", "content_filter", "tool_calls", "cancelled",
                      "insufficient_system_resource", "wrong_role"}) {
    Json invalid = response;
    invalid["choices"][0]["finish_reason"] =
        std::string(reason) == "wrong_role" ? "stop" : reason;
    invalid["choices"][0]["message"] = {
        {"role", std::string(reason) == "wrong_role" ? "user" : "assistant"},
        {"content", "unfinished draft"}};
    bool billed = false;
    try {
      mk::provider_detail::parse_completion(invalid);
    } catch (const mk::ReceiptError &e) {
      billed = e.receipt.at("input") == 9 && e.receipt.at("cost") == 0.2;
    }
    check(billed);
  }
  response["choices"][0]["message"]["tool_calls"][0]["function"]["arguments"] =
      "[]";
  rejects([&] { mk::provider_detail::parse_completion(response); });
  response["choices"][0]["finish_reason"] = "length";
  rejects([&] { mk::provider_detail::parse_completion(response); });
  bool retained = false;
  try {
    mk::provider_detail::parse_completion(response);
  } catch (const mk::ReceiptError &e) {
    retained = e.receipt["input"] == 9 && e.receipt["cost"] == 0.2;
  }
  check(retained);
  // Typed TruncatedCompletion classification on finish_reason == "length".
  {
    const Json base_usage = {
        {"prompt_tokens", 15}, {"completion_tokens", 40}, {"cost", 0.3}};
    // 1. Thinking cutoff: null, empty string, or missing content.
    for (const auto &msg : std::vector<Json>{
             Json{{"role", "assistant"}, {"content", nullptr}},
             Json{{"role", "assistant"}, {"content", ""}},
             Json{{"role", "assistant"}}}) {
      bool caught = false;
      try {
        mk::provider_detail::parse_completion(
            {{"choices",
              Json::array({{{"finish_reason", "length"}, {"message", msg}}})},
             {"usage", base_usage}});
      } catch (const mk::TruncatedCompletion &e) {
        caught = e.kind == "thinking" && e.partial_text.empty() &&
                 std::string(e.what()).find("truncated") != std::string::npos &&
                 e.receipt["input"] == 15 && e.receipt["output"] == 40 &&
                 e.receipt["cost"] == 0.3;
      }
      check(caught);
    }
    // Thinking cutoff without usage still throws TruncatedCompletion.
    {
      bool caught = false;
      try {
        mk::provider_detail::parse_completion(
            {{"choices",
              Json::array({{{"finish_reason", "length"},
                            {"message",
                             {{"role", "assistant"}, {"content", nullptr}}}}})}});
      } catch (const mk::TruncatedCompletion &e) {
        caught = e.kind == "thinking" && e.partial_text.empty() &&
                 e.receipt["input"].is_null();
      }
      check(caught);
    }
    // 2. Text cutoff: non-empty string content preserved in partial_text.
    {
      bool caught = false;
      try {
        mk::provider_detail::parse_completion(
            {{"choices",
              Json::array({{{"finish_reason", "length"},
                            {"message",
                             {{"role", "assistant"},
                              {"content", "partial draft text"}}}}})},
             {"usage", base_usage}});
      } catch (const mk::TruncatedCompletion &e) {
        caught = e.kind == "text" &&
                 e.partial_text == "partial draft text" &&
                 std::string(e.what()).find("truncated") != std::string::npos &&
                 e.receipt["input"] == 15 && e.receipt["output"] == 40;
      }
      check(caught);
    }
    // 3. Tool cutoff: non-empty tool_calls with invalid/truncated JSON args
    //    (and even when content is also present) throws kind == "tool".
    for (const auto &content : std::vector<Json>{nullptr, "draft before call"}) {
      bool caught = false;
      try {
        mk::provider_detail::parse_completion(
            {{"choices",
              Json::array(
                  {{{"finish_reason", "length"},
                    {"message",
                     {{"role", "assistant"},
                      {"content", content},
                      {"tool_calls",
                       Json::array({{{"id", "call_trunc"},
                                     {"type", "function"},
                                     {"function",
                                      {{"name", "write_file"},
                                       {"arguments", "{\"path\":\"a.cpp"}}}}})}}}}})},
             {"usage", base_usage}});
      } catch (const mk::TruncatedCompletion &e) {
        caught = e.kind == "tool" && e.partial_text.empty() &&
                 std::string(e.what()).find("truncated") != std::string::npos &&
                 e.receipt["input"] == 15 && e.receipt["output"] == 40;
      }
      check(caught);
    }
  }
  Json emb = {
      {"data",
       Json::array({{{"index", 1}, {"embedding", Json::array({3, 4})}},
                    {{"index", 0}, {"embedding", Json::array({1, 2})}}})}};
  check(mk::provider_detail::parse_embeddings(emb, 2)[0][0] == 1);
  emb["data"][1]["index"] = 1;
  rejects([&] { mk::provider_detail::parse_embeddings(emb, 2); });
  rejects([] { mk::capabilities(Json::object(), "openrouter/auto"); });
  rejects([] { mk::capabilities(Json::object(), "openrouter/openai/gpt-4o"); });
  auto unknown = mk::capabilities(Json::object(), "deepseek/deepseek-chat");
  check(unknown["chat"].is_null() && unknown["tools"].is_null() &&
        unknown["capabilities_verified"] == false);
  const auto exe = std::filesystem::canonical("/proc/self/exe").string();
  Json config = {
      {"providers", {{"chatgpt", {{"cli", exe}}}, {"gemini", {{"cli", exe}}}, {"grok", {{"cli", exe}}}}}};
  Json messages =
      Json::array({{{"role", "user"}, {"content", "fixture prompt"}}});
  setenv("XAI_API_KEY", "must-not-leak", 1);
  setenv("GROK_MODELS_BASE_URL", "https://invalid.example", 1);
  auto grok = mk::complete(config, "grok/default", messages, Json::array(), "high");
  auto info = mk::adapter_info(config, "grok/default", "high");
  check(info["transmitted_effort"] == "high" && info["timeout_seconds"] == 600 &&
        info["stdout_idle_seconds"] == 180);
  auto pinned = config;
  pinned["providers"]["grok"]["timeout_seconds"] = 1;
  auto fixed = mk::adapter_info(pinned, "grok/default", "high");
  check(fixed["timeout_seconds"] == 1 && fixed["stdout_idle_seconds"] == 0);
  auto silent = mk::adapter_info(config, "grok/default", "xhigh");
  check(silent["timeout_seconds"] == 600 && silent["stdout_idle_seconds"] == 0);
  {
    auto stream = [](std::string command, int timeout) {
      return mk::run({"sh", "-c", command}, "", timeout, 4096, {}, nullptr,
                     mk::CaptureMode::head, 1);
    };
    const auto active = stream("sleep .6; echo a; sleep .6; echo b", 4);
    check(active.code == 0 && active.out == "a\nb\n");
    const auto idle = stream("sleep .6; echo noisy >&2; sleep .6", 4);
    check(idle.end == mk::Result::idle_timeout && idle.code == 124);
    const auto hard = stream("sleep .6; echo a; sleep .6", 1);
    check(hard.end == mk::Result::timed_out && hard.code == 124);
  }
  rejects([&] { mk::complete(config, "grok/grok-unlisted", messages, Json::array(), ""); });
  check(grok["text"] == "fixture answer" && grok["calls"][0]["args"]["term"] == "x");
  check(grok["usage"]["input"] == 53 && grok["usage"]["cached"] == 41 && grok["usage"]["output"] == 5 &&
        mk::receipt(config, "grok/default", grok["usage"], false)["cached"] == 41);
  {
    // Grok's launch uses `env -i`, so the reply shape travels in the prompt
    // the fixture already reads, not in an environment variable.
    auto ask = [&](const char *prompt) {
      Json turn = Json::array({{{"role", "user"}, {"content", prompt}}});
      return mk::complete(config, "grok/grok-4.7", turn, Json::array(), "high");
    };
    auto refused = [&](const char *prompt) {
      Json got;
      bool threw = false;
      try {
        got = ask(prompt);
      } catch (const std::exception &) {
        threw = true;
      }
      check(threw && got.is_null());
    };
    auto leading = ask("fixture prompt leading-text");
    check(leading["text"] == "found the row" && leading["calls"].size() == 2);
    check(leading["calls"][0]["id"] == "call-1" &&
          leading["calls"][0]["name"] == "lookup" &&
          leading["calls"][0]["args"] == Json({{"term", "alpha"}}));
    check(leading["calls"][1]["id"] == "call-2" &&
          leading["calls"][1]["name"] == "read" &&
          leading["calls"][1]["args"] == Json({{"path", "a.cpp"}}));
    check(leading["usage"]["input"] == 53 && leading["usage"]["cached"] == 41 &&
          leading["usage"]["output"] == 5);
    check(leading["message"]["content"] == "found the row");
    auto named = ask("fixture prompt arguments-prose");
    check(named["text"] == "Open {src} and search." && named["calls"].size() == 2);
    check(named["calls"][0]["id"] == "call-a" &&
          named["calls"][0]["name"] == "read" &&
          named["calls"][0]["args"] == Json({{"path", "src/provider.cpp"}}));
    check(named["calls"][1]["id"] == "call-b" &&
          named["calls"][1]["name"] == "grep" &&
          named["calls"][1]["args"] == Json({{"pattern", "protocol"}}));
    check(named["usage"]["input"] == 53 && named["usage"]["cached"] == 41 &&
          named["usage"]["output"] == 5);
    check(named["message"]["content"] == "Open {src} and search." &&
          named["message"]["tool_calls"][0]["id"] == "call-a" &&
          named["message"]["tool_calls"][1]["function"]["name"] == "grep");
    refused("fixture prompt prose-only");
    refused("fixture prompt duplicate-id");
    refused("fixture prompt bad-args");
    refused("fixture prompt arguments-string");
    refused("fixture prompt incomplete");
    refused("fixture prompt failed-stream");
    refused("fixture prompt truncated");
    refused("fixture prompt duplicate-end");
  }
  check(mk::capabilities(config, "grok/grok-4.7")["subscription"] == true);
  rejects([&] { mk::capabilities(config, "grok/gpt-4"); });
  auto defaults = mk::inventory_providers(Json::object(), true);
  check(std::find(defaults.begin(), defaults.end(), "grok") != defaults.end());
  Json disabled = {{"providers", {{"grok", {{"discovery", false}}}}}};
  auto disabled_names = mk::inventory_providers(disabled, true);
  check(std::find(disabled_names.begin(), disabled_names.end(), "grok") == disabled_names.end());
  auto inventory = mk::model_inventory(config, "grok");
  check(std::find(inventory["ids"].begin(), inventory["ids"].end(), "grok/grok-4.7") != inventory["ids"].end());
  unsetenv("XAI_API_KEY");
  unsetenv("GROK_MODELS_BASE_URL");
  {
    char tmp[] = "/tmp/makorin-grok-fixture-XXXXXX";
    auto dir = mkdtemp(tmp);
    check(dir != nullptr);
    auto script = std::filesystem::path(dir) / "grok";
    { std::ofstream out(script); out << "#!/bin/sh\necho 'You are logged in with an API key.'\n"; }
    chmod(script.c_str(), 0700);
    Json wrong_login = {{"providers", {{"grok", {{"cli", script.string()}}}}}};
    rejects([&] { mk::complete(wrong_login, "grok/grok-4.7", messages, Json::array(), ""); });
    { std::ofstream out(script); out << "#!/bin/sh\nif [ \"$1\" = models ]; then\n"
        "  printf 'You are logged in with grok.com.\\nDefault model: grok-4.7\\nAvailable models:\\n  * grok-4.7 (default)\\n'\n"
        "else\n  printf '%s\\n' '{\"text\":\"{}\",\"is_error\":true}'\nfi\n"; }
    rejects([&] { mk::complete(wrong_login, "grok/grok-4.7", messages, Json::array(), ""); });
    std::filesystem::remove_all(dir);
  }
  {
    char pattern[] = "/tmp/makorin-slow-cli-XXXXXX";
    auto dir = mkdtemp(pattern);
    check(dir != nullptr);
    auto script = std::filesystem::path(dir) / "gemini";
    { std::ofstream out(script); out << "#!/bin/sh\nexec sleep 20\n"; }
    chmod(script.c_str(), 0700);
    for (bool agy : {false, true}) {
      Json slow = {{"providers",
                    {{"gemini",
                      {{"cli", script.string()}, {"timeout_seconds", 1}}}}}};
      if (agy)
        slow["providers"]["gemini"]["transport"] = "antigravity";
      const auto started = std::chrono::steady_clock::now();
      std::string error;
      try {
        mk::complete(slow, "gemini/gemini-3-pro", messages, Json::array(), "");
      } catch (const std::exception &e) {
        error = e.what();
      }
      check(error.find("timed out") != std::string::npos &&
            std::chrono::steady_clock::now() - started <
                std::chrono::seconds(10));
      slow["providers"]["gemini"]["timeout_seconds"] = 0;
      rejects([&] {
        mk::complete(slow, "gemini/gemini-3-pro", messages, Json::array(), "");
      });
    }
    std::filesystem::remove_all(dir);
  }
  auto codex =
      mk::complete(config, "chatgpt/default", messages, Json::array(), "high");
  check(codex["text"] == "fixture answer" &&
        codex["calls"][0]["args"]["term"] == "x");
  check(codex["usage"]["input"] == 10 && codex["usage"]["cached"] == 3 &&
        codex["usage"]["output"] == 2);
  check(codex["usage"]["rate_limits"].size() == 1 &&
        codex["message"]["tool_calls"][0]["id"] == "fixture-id");
  // Codex CLI accepts xhigh/max by clamping to high in both invocation and adapter_info.
  {
    struct EffortEnvGuard {
      explicit EffortEnvGuard(const char *val) {
        setenv("MK_EXPECT_EFFORT", val, 1);
      }
      ~EffortEnvGuard() { unsetenv("MK_EXPECT_EFFORT"); }
    };
    EffortEnvGuard guard("high");
    for (const char *req : {"xhigh", "max"}) {
      auto info = mk::adapter_info(config, "chatgpt/default", req);
      check(info.at("adapter") == "codex-cli" &&
            info.at("transmitted_effort") == "high");
      auto clamped =
          mk::complete(config, "chatgpt/default", messages, Json::array(), req);
      check(clamped["text"] == "fixture answer");
    }
  }
  // Levels advertised by the signed-in account reach Codex without clamping.
  {
    auto inventory = mk::model_inventory(config, "chatgpt");
    check(inventory.at("ids").size() == 2);
    auto live = config;
    live["_session_inventory"]["chatgpt"] = inventory;
    for (const auto &[model, requested, sent] :
         std::vector<std::array<std::string, 3>>{
             {"chatgpt/gpt-6.3", "max", "max"},
             {"chatgpt/gpt-6.3", "xhigh", "xhigh"},
             {"chatgpt/default", "max", "max"},
             {"chatgpt/gpt-5", "max", "xhigh"},
             {"chatgpt/gpt-4", "max", "high"}}) {
      check(mk::adapter_info(live, model, requested).at("transmitted_effort") ==
            sent);
      setenv("MK_EXPECT_EFFORT", sent.c_str(), 1);
      auto reply =
          mk::complete(live, model, messages, Json::array(), requested);
      unsetenv("MK_EXPECT_EFFORT");
      check(reply["text"] == "fixture answer");
    }
  }
  setenv("MK_FIXTURE_STATE", "duplicate_calls", 1);
  bool duplicate_subscription_billed = false;
  try {
    mk::complete(config, "chatgpt/default", messages, Json::array(), "");
  } catch (const mk::ReceiptError &e) {
    duplicate_subscription_billed = e.receipt["input"] == 10;
  }
  unsetenv("MK_FIXTURE_STATE");
  check(duplicate_subscription_billed);
  setenv("MK_EXPECT_MODEL", "gpt-6.3", 1);
  mk::complete(config, "chatgpt/gpt-6.3", messages, Json::array(), "");
  setenv("MK_EXPECT_MODEL", "gemini-3-pro", 1);
  mk::complete(config, "gemini/gemini-3-pro", messages, Json::array(), "");
  unsetenv("MK_EXPECT_MODEL");
  auto gemini =
      mk::complete(config, "gemini/default", messages, Json::array(), "");
  check(gemini["text"] == "fixture answer" && gemini["usage"]["input"] == 12 &&
        gemini["usage"]["output"] == 5 && gemini["usage"]["cached"] == 2);
  check(gemini["usage"]["rate_limits"].size() == 1);
  for (auto state : {"partial_usage", "overflow_usage"}) {
    setenv("MK_FIXTURE_STATE", state, 1);
    auto partial =
        mk::complete(config, "gemini/default", messages, Json::array(), "");
    unsetenv("MK_FIXTURE_STATE");
    check(partial["usage"]["input"].is_null());
    check(partial["usage"]["output"] == 5 && partial["usage"]["cached"] == 3);
  }
  for (auto mode : {"partial", "failed"}) {
    setenv("MK_FIXTURE_STATE", mode, 1);
    rejects([&] {
      mk::complete(config, "chatgpt/default", messages, Json::array(), "");
    });
    unsetenv("MK_FIXTURE_STATE");
  }
  setenv("MK_FIXTURE_BAD", "1", 1);
  bool recorded = false;
  try {
    mk::complete(config, "chatgpt/default", messages, Json::array(), "");
  } catch (const mk::ReceiptError &e) {
    recorded = e.receipt["cached"] == 3 && e.receipt["input"] == 10;
  }
  check(recorded);
  try {
    rejects([&] {
      mk::complete(config, "chatgpt/default", messages, Json::array(), "");
    });
    rejects([&] {
      mk::complete(config, "gemini/default", messages, Json::array(), "");
    });
  } catch (...) {
    unsetenv("MK_FIXTURE_BAD");
    throw;
  }
  unsetenv("MK_FIXTURE_BAD");
  LocalServer server;
  std::string base = "http://localhost:" + std::to_string(server.port) + "/v1";
  Json local = {{"providers",
                 {{"ollama",
                   {{"base_url", base},
                    {"models",
                     {{"anything",
                       {{"context", 8192},
                        {"tools", false},
                        {"image_input", true}}}}}}}}}};
  auto c = mk::capabilities(local, "ollama/anything");
  check(c["context"] == 8192 && c["tools"] == false &&
        c["image_input"] == true);
  auto answer =
      mk::complete(local, "ollama/anything", messages, Json::array(), "");
  check(answer["text"] == "local answer");
  check(mk::embed(local, "ollama/anything", Json::array({"one"}))[0][1] == 0.5);
  char name[] = "/tmp/makorin-auth-test-XXXXXX";
  auto dir = mkdtemp(name);
  if (!dir)
    throw std::runtime_error("fixture temp dir failed");
  std::filesystem::path key = std::filesystem::path(dir) / "auth.json";
  {
    std::ofstream out(key);
    out << R"({"provider":{"key":"fixture-secret"}})";
  }
  chmod(key.c_str(), 0600);
  local["providers"]["ollama"]["auth_file"] = key.string();
  local["providers"]["ollama"]["auth_pointer"] = "/provider/key";
  try {
    check(mk::complete(local, "ollama/anything", messages, Json::array(),
                       "")["text"] == "local answer");
    chmod(key.c_str(), 0644);
    rejects([&] {
      mk::complete(local, "ollama/anything", messages, Json::array(), "");
    });
    chmod(key.c_str(), 0600);
    auto link = std::filesystem::path(dir) / "link";
    std::filesystem::create_symlink(key, link);
    local["providers"]["ollama"]["auth_file"] = link.string();
    rejects([&] {
      mk::complete(local, "ollama/anything", messages, Json::array(), "");
    });
  } catch (...) {
    std::filesystem::remove_all(dir);
    throw;
  }
  std::filesystem::remove_all(dir);
  local["providers"]["ollama"].erase("auth_file");
  local["providers"]["ollama"].erase("auth_pointer");
  check(mk::discover_models(local, "ollama") ==
        Json::array({"ollama/alpha", "ollama/beta"}));
  local["providers"]["chatgpt"]["cli"] = "/bin/false";
  rejects([&] { mk::discover_models(local, "chatgpt"); });
  rejects([&] {
    mk::capabilities(
        Json{{"providers",
              {{"remote", {{"base_url", "http://example.com/v1"}}}}}},
        "remote/qwen/model");
  });
  rejects([&] {
    mk::capabilities(
        Json{{"providers",
              {{"remote", {{"base_url", "https://example.com/v1"}}}}}},
        "remote/openai/gpt-6");
  });
  rejects([&] { mk::capabilities(Json::object(), "antseed/openai/gpt-6"); });
  rejects([&] {
    mk::capabilities(
        Json{{"providers",
              {{"remote", {{"base_url", "https://example.com/v1"}}}}}},
        "remote/qwen/openai/gpt-6");
  });
  check(
      mk::capabilities(
          Json{{"providers",
                {{"custom", {{"base_url", base}, {"local_inference", true}}}}}},
          "custom/my-model")["model"] == "my-model");
  check(mk::capabilities(Json::object(),
                         "antseed/deepseek-v4-flash")["provider"] == "antseed");
  check(mk::capabilities(Json::object(), "lmstudio/local-model")["provider"] ==
        "lmstudio");
  check(mk::capabilities(Json::object(), "llamacpp/local-model")["provider"] ==
        "llamacpp");
  check(mk::capabilities(Json::object(), "chatgpt/gpt-6.3")["subscription"] ==
        true);
  check(mk::capabilities(Json::object(),
                         "gemini/gemini-3-pro")["subscription"] == true);
  // Antigravity envelope hardening: prose-wrapped, omitted calls, malformed.
  auto prose_env = mk::agy_response(
      {{"status", "SUCCESS"},
       {"response",
        "Here is the answer:\n{\"text\":\"ok\",\"calls\":[]}\nThanks!"}});
  check(prose_env["text"] == "ok" && prose_env["calls"].empty());
  auto omitted_calls = mk::agy_response(
      {{"status", "SUCCESS"}, {"response", R"({"text":"no calls"})"}});
  check(omitted_calls["text"] == "no calls" && omitted_calls["calls"].empty());
  auto null_calls = mk::agy_response(
      {{"status", "SUCCESS"},
       {"response", R"({"text":"null calls","calls":null})"}});
  check(null_calls["text"] == "null calls" && null_calls["calls"].empty());
  for (const auto &bad : std::vector<Json>{
           Json{{"status", "SUCCESS"}, {"response", R"({"calls":[]})"}},
           Json{{"status", "SUCCESS"},
                {"response", R"({"text":123,"calls":[]})"}},
           Json{{"status", "SUCCESS"},
                {"response", R"({"text":"x","calls":"bad"})"}},
           Json{{"status", "SUCCESS"},
                {"response", R"({"text":"x","calls":[1]})"}},
           Json{{"status", "SUCCESS"},
                {"response", R"({"text":"x","calls":[{"id":"1","name":"t"}]})"}},
           Json{{"status", "SUCCESS"},
                {"response",
                 R"({"text":"x","calls":[{"id":"1","name":"t","args":[]}]})"}},
       })
    rejects([&] { mk::agy_response(bad); });
  // Accounting validation: null effort/policy/rates and negative budget.
  rejects([] { mk::validate_settings({{"effort", nullptr}}); });
  rejects([] { mk::validate_settings({{"unpriced_policy", nullptr}}); });
  rejects([] { mk::validate_settings({{"budget_usd", -1.0}}); });
  rejects([] {
    mk::validate_settings({{"rates", {{"m", {{"input", nullptr}}}}}});
  });
  auto r_null_rate = mk::receipt(
      {{"rates", {{"openrouter/m", {{"input", 1.0}, {"cached", nullptr}, {"output", 2.0}}}}}},
      "openrouter/m", {{"input", 1000}, {"output", 500}, {"cached", 200}},
      false);
  check(r_null_rate.contains("estimated_usd"));
  // Hardened Antigravity envelope extraction, usage reconciliation, and cache/max_output parsing.
  auto brace_prose = mk::agy_response(
      {{"status", "SUCCESS"},
       {"response",
        "Checked {foo.cpp} first:\n{\"text\":\"ready\",\"calls\":[]}\nNote {done}"}});
  check(brace_prose["text"] == "ready" && brace_prose["calls"].empty());
  auto fenced_prose = mk::agy_response(
      {{"status", "SUCCESS"},
       {"response",
        "Plan:\n```json\n{\"text\":\"fenced\",\"calls\":[]}\n```\nDone."}});
  check(fenced_prose["text"] == "fenced");
  auto synth_id = mk::agy_response(
      {{"status", "SUCCESS"},
       {"response", R"({"calls":[{"name":"t","args":{}}]})"}});
  auto synth_id2 = mk::agy_response(
      {{"status", "SUCCESS"},
       {"response", R"({"calls":[{"name":"t","args":{}}]})"}});
  const std::string sid1 = synth_id["calls"][0]["id"];
  const std::string sid2 = synth_id2["calls"][0]["id"];
  check(synth_id["text"] == "" && synth_id["calls"].size() == 1 &&
        sid1.starts_with("agy-call-") && sid1.ends_with("-0") &&
        sid2.starts_with("agy-call-") && sid2.ends_with("-0") && sid1 != sid2);
  auto reasoning_no_double = mk::agy_response(
      {{"status", "SUCCESS"},
       {"response", R"({"text":"ok","calls":[]})"},
       {"usage",
        {{"input_tokens", 100},
         {"cache_read_tokens", 40},
         {"cache_write_tokens", 15},
         {"output_tokens", 20},
         {"reasoning_tokens", 30},
         {"total_tokens", 150}}}});
  check(reasoning_no_double["usage"]["input"] == 100 &&
        reasoning_no_double["usage"]["cached"] == 40 &&
        reasoning_no_double["usage"]["cache_write"] == 15);
  auto no_double = mk::agy_response(
      {{"status", "SUCCESS"},
       {"response", R"({"text":"ok","calls":[]})"},
       {"usage",
        {{"input_tokens", 100},
         {"cache_read_tokens", 40},
         {"output_tokens", 20},
         {"total_tokens", 120}}}});
  check(no_double["usage"]["input"] == 100 &&
        no_double["usage"]["cached"] == 40);
  rejects([] {
    mk::agy_response(
        {{"status", "SUCCESS"},
         {"response", R"({"text":"a","calls":[]} {"text":"b","calls":[]})"}});
  });
  auto anthropic_u = mk::provider_detail::parse_completion(
      {{"choices",
        Json::array({{{"finish_reason", "stop"},
                      {"message", {{"role", "assistant"}, {"content", "ok"}}}}})},
       {"usage",
        {{"input_tokens", 10},
         {"output_tokens", 5},
         {"cache_read_input_tokens", 7},
         {"cache_creation_input_tokens", 3}}}});
  check(anthropic_u["usage"]["input"] == 20 &&
        anthropic_u["usage"]["cached"] == 7 &&
        anthropic_u["usage"]["cache_write"] == 3);
  // OpenAI prompt_tokens already includes cached tokens; must not add twice.
  auto openai_u = mk::provider_detail::parse_completion(
      {{"choices",
        Json::array({{{"finish_reason", "stop"},
                      {"message", {{"role", "assistant"}, {"content", "ok"}}}}})},
       {"usage",
        {{"prompt_tokens", 100},
         {"completion_tokens", 5},
         {"cache_read_input_tokens", 40},
         {"input_tokens", "bad"}}}});
  check(openai_u["usage"]["input"] == 100 &&
        openai_u["usage"]["cached"] == 40);
  // Non-numeric token values must not overwrite nulls or valid counts.
  auto non_num_u = mk::provider_detail::parse_completion(
      {{"choices",
        Json::array({{{"finish_reason", "stop"},
                      {"message", {{"role", "assistant"}, {"content", "ok"}}}}})},
       {"usage",
        {{"input_tokens", 12},
         {"prompt_tokens", "invalid"},
         {"output_tokens", "invalid"}}}});
  check(non_num_u["usage"]["input"] == 12 &&
        non_num_u["usage"]["output"].is_null());
  // Cache-write pricing: zero double-charging when cache_write rate configured.
  auto cw_receipt = mk::receipt(
      {{"rates",
        {{"openrouter/cw",
          {{"input", 2.0}, {"cached", 0.5}, {"cache_write", 3.0}, {"output", 10.0}}}}}},
      "openrouter/cw", anthropic_u["usage"], false);
  // 10 ordinary * 2 + 7 cached * 0.5 + 3 write * 3 + 5 out * 10 = 82.5 / 1e6
  check(std::abs(cw_receipt.at("estimated_usd").get<double>() - 82.5 / 1e6) <
            1e-12 &&
        std::abs(cw_receipt.at("estimated_savings_usd").get<double>() -
                 10.5 / 1e6) < 1e-12);
  // Without cache_write rate, cache_write tokens bill at ordinary input rate.
  auto cw_fallback = mk::receipt(
      {{"rates",
        {{"openrouter/cw",
          {{"input", 2.0}, {"cached", 0.5}, {"output", 10.0}}}}}},
      "openrouter/cw", anthropic_u["usage"], false);
  // (10 + 3) * 2 + 7 * 0.5 + 5 * 10 = 79.5 / 1e6
  check(std::abs(cw_fallback.at("estimated_usd").get<double>() - 79.5 / 1e6) <
        1e-12);
  // Shared URL validation helper keeps [::1] and rewrites localhost only.
  auto v6 = mk::validate_http_url("http://[::1]:8080/v1", false, "test URL");
  check(v6.loopback && v6.url == "http://[::1]:8080/v1");
  auto v4 = mk::validate_http_url("http://localhost:8080/v1", false, "test URL");
  check(v4.loopback && v4.url == "http://127.0.0.1:8080/v1");
  rejects([] {
    mk::validate_http_url("http://example.com/v1", false, "test URL");
  });
  // capabilities() preserves reasoning and reasoning_levels metadata.
  auto cap_reason = mk::capabilities(
      {{"_session_inventory",
        {{"openrouter",
          {{"metadata",
            {{"openrouter/deepseek/r1",
              {{"kind", "chat"},
               {"reasoning", true},
               {"reasoning_levels", Json::array({"low", "high"})}}}}}}}}}},
      "openrouter/deepseek/r1");
  check(cap_reason["reasoning"] == true &&
        cap_reason["reasoning_levels"] == Json::array({"low", "high"}));
  // codex exec --json skips non-JSON warning/diagnostic lines on stdout.
  setenv("MK_FIXTURE_STATE", "noisy_stdout", 1);
  auto noisy_codex =
      mk::complete(config, "chatgpt/default", messages, Json::array(), "");
  unsetenv("MK_FIXTURE_STATE");
  check(noisy_codex["text"] == "fixture answer" &&
        noisy_codex["usage"]["input"] == 10);
  auto cap_meta = mk::capabilities(
      {{"_session_inventory",
        {{"openrouter",
          {{"metadata",
            {{"openrouter/deepseek/m",
              {{"kind", "chat"}, {"max_output", 4096}}}}}}}}}},
      "openrouter/deepseek/m");
  check(cap_meta["max_output"] == 4096);
  rejects([] {
    mk::capabilities(
        {{"providers",
          {{"openrouter",
            {{"models", {{"deepseek/m", {{"max_output", 0}}}}}}}}}},
        "openrouter/deepseek/m");
  });
  {
    const std::string fake_tok = std::string("sk") + "-0123456789abcdef012345";
    mk_fixture::Loopback err_srv(
        [&](const std::string &) -> mk_fixture::HttpReply {
          return {400,
                  Json({{"error", {{"message", "bad auth " + fake_tok}}}}).dump(),
                  ""};
        });
    Json ecfg = {{"providers",
                  {{"ollama", {{"base_url", err_srv.endpoint() + "v1"}}}}}};
    bool got_detail = false;
    try {
      mk::complete(ecfg, "ollama/m", messages, Json::array(), "");
    } catch (const std::exception &e) {
      std::string msg = e.what();
      got_detail = msg.find("provider returned HTTP 400") != std::string::npos &&
                   msg.find("bad auth") != std::string::npos &&
                   msg.find(fake_tok) == std::string::npos;
    }
    check(got_detail);
  }
  {
    mk_fixture::Loopback cancel_srv(
        [&](const std::string &) -> mk_fixture::HttpReply {
          std::this_thread::sleep_for(std::chrono::milliseconds(800));
          return {200,
                  Json({{"choices",
                         Json::array({{{"message",
                                        {{"role", "assistant"},
                                         {"content", "late"}}},
                                       {"finish_reason", "stop"}}})}})
                      .dump(),
                  ""};
        });
    Json ccfg = {
        {"providers",
         {{"ollama", {{"base_url", cancel_srv.endpoint() + "v1"}}}}}};
    struct ClearInterrupt {
      ~ClearInterrupt() { mk::interrupted = 0; }
    } clear;
    std::jthread stopper([] {
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
      mk::interrupted = 1;
    });
    bool cancelled = false;
    try {
      mk::complete(ccfg, "ollama/m", messages, Json::array(), "");
    } catch (const std::exception &e) {
      cancelled = std::string(e.what()) == "provider request cancelled";
    }
    check(cancelled);
  }
  // chat_body accepts xhigh and max effort levels for OpenRouter/OrcaRouter.
  {
    std::vector<Json> seen;
    mk_fixture::Loopback eff_srv(
        [&](const std::string &raw) -> mk_fixture::HttpReply {
          auto sep = raw.find("\r\n\r\n");
          if (sep != std::string::npos)
            seen.push_back(Json::parse(raw.substr(sep + 4)));
          return {200,
                  Json({{"choices",
                         Json::array({{{"message",
                                        {{"role", "assistant"},
                                         {"content", "ok"}}},
                                       {"finish_reason", "stop"}}})}})
                      .dump(),
                  ""};
        });
    Json ecfg = {{"providers",
                  {{"openrouter",
                    {{"base_url", eff_srv.endpoint() + "v1"},
                     {"api_key_env", ""}}},
                   {"orcarouter",
                    {{"base_url", eff_srv.endpoint() + "v1"},
                     {"api_key_env", ""}}}}}};
    mk::complete(ecfg, "openrouter/qwen/qwen3-32b", messages, Json::array(),
                 "xhigh");
    mk::complete(ecfg, "openrouter/qwen/qwen3-32b", messages, Json::array(),
                 "max");
    mk::complete(ecfg, "orcarouter/qwen/qwen3-32b", messages, Json::array(),
                 "xhigh");
    mk::complete(ecfg, "orcarouter/qwen/qwen3-32b", messages, Json::array(),
                 "max");
    check(seen.size() == 4 &&
          seen[0].at("reasoning").at("effort") == "xhigh" &&
          seen[1].at("reasoning").at("effort") == "max" &&
          seen[2].at("reasoning_effort") == "xhigh" &&
          seen[3].at("reasoning_effort") == "max");
  }
  // OpenRouter BYOK: prefer larger upstream_inference_cost over small fee, and
  // reject negative / non-finite usage.cost.
  {
    auto make_resp = [](Json u) {
      return Json{{"choices",
                   Json::array({{{"finish_reason", "stop"},
                                 {"message",
                                  {{"role", "assistant"},
                                   {"content", "ok"}}}}})},
                  {"usage", std::move(u)}};
    };
    auto byok_fee = mk::provider_detail::parse_completion(make_resp(
        {{"prompt_tokens", 10},
         {"completion_tokens", 5},
         {"cost", 0.001},
         {"cost_details", {{"upstream_inference_cost", 0.05}}}}));
    check(std::fabs(byok_fee["usage"]["cost"].get<double>() - 0.05) < 1e-9);
    auto neg_only = mk::provider_detail::parse_completion(
        make_resp({{"prompt_tokens", 10}, {"completion_tokens", 5}, {"cost", -0.5}}));
    check(neg_only["usage"]["cost"].is_null());
    auto neg_with_up = mk::provider_detail::parse_completion(make_resp(
        {{"prompt_tokens", 10},
         {"completion_tokens", 5},
         {"cost", -0.5},
         {"cost_details", {{"upstream_inference_cost", 0.02}}}}));
    check(std::fabs(neg_with_up["usage"]["cost"].get<double>() - 0.02) < 1e-9);
    auto nan_only = mk::provider_detail::parse_completion(make_resp(
        {{"prompt_tokens", 10},
         {"completion_tokens", 5},
         {"cost", std::numeric_limits<double>::quiet_NaN()}}));
    check(nan_only["usage"]["cost"].is_null());
  }
  // HTTP 500, 502, 504 without usage receipt map to ProviderUnavailable.
  for (int code : {500, 502, 504}) {
    mk_fixture::Loopback srv(
        [code](const std::string &) -> mk_fixture::HttpReply {
          return {code, R"({"error":"transient"})", ""};
        });
    Json tcfg = {
        {"providers", {{"ollama", {{"base_url", srv.endpoint() + "v1"}}}}}};
    bool unavailable = false;
    try {
      mk::complete(tcfg, "ollama/m", messages, Json::array(), "");
    } catch (const mk::ProviderUnavailable &) {
      unavailable = true;
    }
    check(unavailable);
  }
  // Transient socket drop (CURLE_GOT_NOTHING) maps to ProviderUnavailable so
  // Engine::infer() retries cleanly instead of aborting.
  {
    struct DropServer {
      int listener = -1;
      int port = 0;
      std::thread worker;
      DropServer() {
        listener = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (listener < 0)
          throw std::runtime_error("drop socket failed");
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        socklen_t n = sizeof(a);
        if (bind(listener, reinterpret_cast<sockaddr *>(&a), n) ||
            listen(listener, 2) ||
            getsockname(listener, reinterpret_cast<sockaddr *>(&a), &n)) {
          close(listener);
          throw std::runtime_error("drop bind failed");
        }
        port = ntohs(a.sin_port);
        worker = std::thread([this] {
          for (;;) {
            int fd = accept4(listener, nullptr, nullptr, SOCK_CLOEXEC);
            if (fd < 0)
              return;
            close(fd);
          }
        });
      }
      ~DropServer() {
        shutdown(listener, SHUT_RDWR);
        close(listener);
        if (worker.joinable())
          worker.join();
      }
    } drop;
    Json dcfg = {{"providers",
                  {{"ollama",
                    {{"base_url",
                      "http://127.0.0.1:" + std::to_string(drop.port) +
                          "/v1"}}}}}};
    bool unavailable = false;
    try {
      mk::complete(dcfg, "ollama/m", messages, Json::array(), "");
    } catch (const mk::ProviderUnavailable &) {
      unavailable = true;
    }
    check(unavailable);
  }
  // Auth refresh reloads from an initially empty env key on 401 and cancels
  // promptly during auth_refresh_wait_seconds.
  {
    const char *env_var = "MK_TEST_EMPTY_REFRESH_KEY";
    unsetenv(env_var);
    struct RestoreEnv {
      const char *name;
      ~RestoreEnv() { unsetenv(name); }
    } restore_env{env_var};
    int hits = 0;
    mk_fixture::Loopback auth_srv(
        [&](const std::string &raw) -> mk_fixture::HttpReply {
          ++hits;
          if (hits == 1) {
            check(raw.find("Authorization:") == std::string::npos);
            setenv(env_var, "rotated-empty-key", 1);
            return {401, R"({"error":"auth required"})", ""};
          }
          check(raw.find("Authorization: Bearer rotated-empty-key") !=
                std::string::npos);
          return {200,
                  Json({{"choices",
                         Json::array({{{"message",
                                        {{"role", "assistant"},
                                         {"content", "refreshed"}}},
                                       {"finish_reason", "stop"}}})}})
                      .dump(),
                  ""};
        });
    Json acfg = {{"providers",
                  {{"ollama",
                    {{"base_url", auth_srv.endpoint() + "v1"},
                     {"api_key_env", env_var}}}}}};
    auto refreshed = mk::complete(acfg, "ollama/m", messages, Json::array(), "");
    check(refreshed["text"] == "refreshed" && hits == 2);

    unsetenv(env_var);
    mk_fixture::Loopback wait_srv(
        [](const std::string &) -> mk_fixture::HttpReply {
          return {401, R"({"error":"wait"})", ""};
        });
    Json wcfg = {{"providers",
                  {{"ollama",
                    {{"base_url", wait_srv.endpoint() + "v1"},
                     {"api_key_env", env_var},
                     {"auth_refresh_wait_seconds", 10}}}}}};
    struct ClearInterrupt {
      ~ClearInterrupt() { mk::interrupted = 0; }
    } clear;
    auto t0 = std::chrono::steady_clock::now();
    std::jthread stopper([] {
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
      mk::interrupted = 1;
    });
    bool cancelled = false;
    try {
      mk::complete(wcfg, "ollama/m", messages, Json::array(), "");
    } catch (const std::exception &e) {
      cancelled = std::string(e.what()) == "provider request cancelled";
    }
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                  std::chrono::steady_clock::now() - t0)
                  .count();
    check(cancelled && ms < 1500);
  }
  // Gateways can return HTTP 200 and report an upstream failure in the body.
  {
    Json envelope;
    mk_fixture::Loopback srv([&](const std::string &) -> mk_fixture::HttpReply {
      return {200, envelope.dump(), ""};
    });
    Json cfg = {{"providers",
                 {{"ollama", {{"base_url", srv.endpoint() + "v1"}}}}}};
    auto failure = [&](Json body) -> std::pair<std::string, std::string> {
      envelope = std::move(body);
      try {
        mk::complete(cfg, "ollama/m", messages, Json::array(), "");
      } catch (const mk::ProviderUnavailable &e) {
        return {"unavailable", e.what()};
      } catch (const mk::ReceiptError &e) {
        return {"receipt", e.what()};
      } catch (const std::exception &e) {
        return {"error", e.what()};
      }
      return {"accepted", ""};
    };
    auto limited = failure(
        {{"error",
          {{"code", 429},
           {"message", "Provider returned error"},
           {"metadata", {{"raw", "model is rate-limited upstream"}}}}}});
    check(limited.first == "unavailable" &&
          limited.second.find("429") != std::string::npos &&
          limited.second.find("rate-limited upstream") != std::string::npos);
    auto denied = failure({{"error", {{"code", 402}, {"message", "No credit"}}}});
    check(denied.first == "error" &&
          denied.second.find("No credit") != std::string::npos);
    check(failure({{"error", {{"code", "502"}, {"message", "bad upstream"}}},
                   {"usage", {{"prompt_tokens", 4}}}})
              .first == "receipt");
    auto choice = failure(
        {{"choices",
          Json::array({{{"finish_reason", "error"},
                        {"error", {{"code", 502}, {"message", "cut off"}}},
                        {"message", {{"role", "assistant"},
                                     {"content", "par"}}}}})}});
    check(choice.first == "error" &&
          choice.second.find("cut off") != std::string::npos);
    for (int status : {529, 408}) {
      mk_fixture::Loopback busy(
          [&](const std::string &) -> mk_fixture::HttpReply {
            return {status, R"({"error":{"message":"busy"}})", ""};
          });
      Json bcfg = {{"providers",
                    {{"ollama", {{"base_url", busy.endpoint() + "v1"}}}}}};
      bool retryable = false;
      try {
        mk::complete(bcfg, "ollama/m", messages, Json::array(), "");
      } catch (const mk::ProviderUnavailable &) {
        retryable = true;
      } catch (const std::exception &) {
      }
      check(retryable == (status == 529));
    }
  }
  // Compatible servers omit `type`, send empty arguments or typed text parts.
  {
    auto lenient = mk::provider_detail::parse_completion(
        {{"choices",
          Json::array(
              {{{"finish_reason", "tool_calls"},
                {"message",
                 {{"role", "assistant"},
                  {"content",
                   Json::array({{{"type", "thinking"}, {"thinking", "private"}},
                                {{"type", "text"}, {"text", "Look"}},
                                {{"type", "text"}, {"text", "ing"}}})},
                  {"tool_calls",
                   Json::array({{{"id", "a"},
                                 {"function",
                                  {{"name", "list"}, {"arguments", ""}}}}})}}}}})}});
    check(lenient["text"] == "Looking" &&
          lenient["message"]["content"] == "Looking" &&
          lenient["calls"][0]["args"] == Json::object() &&
          lenient["message"]["tool_calls"][0]["function"]["arguments"] == "{}" &&
          lenient["message"]["tool_calls"][0]["type"] == "function");
    for (const auto &bad :
         {Json{{"content", Json::array({{{"type", "image_url"}}})}},
          Json{{"content", "x"},
               {"tool_calls",
                Json::array({{{"id", "a"},
                              {"type", "custom"},
                              {"function",
                               {{"name", "f"}, {"arguments", "{}"}}}}})}}})
      rejects([&] {
        mk::provider_detail::parse_completion(
            {{"choices", Json::array({{{"finish_reason", "stop"},
                                       {"message", bad}}})}});
      });
  }
  // Antigravity fenced JSON envelope containing nested triple-backtick fences.
  {
    auto nested = mk::agy_response(
        {{"status", "SUCCESS"},
         {"response",
          "Plan:\n```json\n"
          "{\"text\":\"Here is code:\\n```cpp\\nint x;\\n```\\nDone.\",\"calls\":[]}\n"
          "```\nTail."}});
    check(nested["text"] == "Here is code:\n```cpp\nint x;\n```\nDone." &&
          nested["calls"].empty());
  }
}

int fixture_cli(int argc, char **argv) {
  if (argc < 2)
    return 3;
  std::string mode = argv[1];
  if (mode == "login") {
    if (argc != 3 || std::string(argv[2]) != "status")
      return 4;
    std::cerr << "Logged in using ChatGPT\n";
    return 0;
  }
  if (mode == "app-server") {
    std::cout << R"({"id":1,"result":{}})" << '\n'
              << Json({{"id", 2},
                       {"result",
                        {{"data",
                          Json::array(
                              {{{"id", "gpt-6.3"},
                                {"model", "gpt-6.3"},
                                {"hidden", false},
                                {"isDefault", true},
                                {"supportedReasoningEfforts",
                                 Json::array({{{"reasoningEffort", "high"}},
                                              {{"reasoningEffort", "xhigh"}},
                                              {{"reasoningEffort", "max"}}})}},
                               {{"id", "gpt-5"},
                                {"model", "gpt-5"},
                                {"hidden", false},
                                {"supportedReasoningEfforts",
                                 Json::array({{{"reasoningEffort", "high"}},
                                              {{"reasoningEffort",
                                                "xhigh"}}})}}})},
                         {"nextCursor", nullptr}}}})
                     .dump()
              << std::endl;
    return 0;
  }
  if (mode == "models") {
    if (std::getenv("XAI_API_KEY") || std::getenv("GROK_MODELS_BASE_URL")) return 15;
    std::cout << "You are logged in with grok.com.\nDefault model: grok-4.7\nAvailable models:\n  * grok-4.7 (default)\n  - grok-4.7-build-fast\n  - grok-4.7:proxy\n";
    return 0;
  }
  if (mode == "--verbatim") {
    std::vector<std::string> args(argv + 1, argv + argc);
    auto has = [&](const std::string &x) { return std::find(args.begin(), args.end(), x) != args.end(); };
    if (std::getenv("XAI_API_KEY") || std::getenv("GROK_MODELS_BASE_URL") ||
        !has("--no-memory") || !has("--no-subagents") || !has("--disable-web-search") ||
        !has("dontAsk") || !has("read_file,search_tool,use_tool") || !has("grok-4.7") ||
        !has("--max-turns") || !has("--reasoning-effort") || !has("high") || !has("--system-prompt-override") || !has("-p")) return 16;
    std::string input((std::istreambuf_iterator<char>(std::cin)), {});
    if (input.find("fixture prompt") == std::string::npos) return 17;
    std::string protocol =
        R"({"text":"fixture answer","calls":[{"id":"fixture-id","name":"lookup","args":{"term":"x"}}]})";
    if (input.find("fixture prompt leading-text") != std::string::npos) {
      protocol = std::string("Checked {foo.cpp} before answering.\n") +
                 Json({{"text", "found the row"},
                       {"calls",
                        Json::array({{{"id", "call-1"},
                                      {"name", "lookup"},
                                      {"args", {{"term", "alpha"}}}},
                                     {{"id", "call-2"},
                                      {"name", "read"},
                                      {"args", {{"path", "a.cpp"}}}}})}})
                     .dump();
    } else if (input.find("fixture prompt arguments-prose") != std::string::npos) {
      protocol = std::string("  Open {src} and search.\n") +
                 Json({{"calls",
                        Json::array({{{"id", "call-a"},
                                      {"name", "read"},
                                      {"arguments", {{"path", "src/provider.cpp"}}}},
                                     {{"id", "call-b"},
                                      {"name", "grep"},
                                      {"arguments", {{"pattern", "protocol"}}}}})}})
                     .dump();
    } else if (input.find("fixture prompt prose-only") != std::string::npos) {
      protocol = "I would call a tool, but this reply has no protocol object.";
    } else if (input.find("fixture prompt duplicate-id") != std::string::npos) {
      protocol = std::string("Calling twice.\n") +
                 R"({"text":"twice","calls":[{"id":"same","name":"lookup","args":{"term":"x"}},{"id":"same","name":"lookup","args":{"term":"y"}}]})";
    } else if (input.find("fixture prompt bad-args") != std::string::npos) {
      protocol = std::string("Bad parameters.\n") +
                 R"({"text":"bad","calls":[{"id":"call-1","name":"lookup","args":["not-an-object"]}]})";
    } else if (input.find("fixture prompt arguments-string") != std::string::npos) {
      protocol = std::string("String arguments.\n") +
                 R"({"calls":[{"id":"call-1","name":"lookup","arguments":"{\"term\":1}"}]})";
    }
    if (!has("streaming-json"))
      return 18;
    auto emit = [](const Json &event) { std::cout << event.dump() << '\n'; };
    emit({{"type", "thought"}, {"data", "not response text"}});
    emit({{"type", "text"}, {"data", protocol.substr(0, 4)}});
    emit({{"type", "text"}, {"data", protocol.substr(4)}});
    if (input.find("fixture prompt incomplete") != std::string::npos)
      return 0;
    if (input.find("fixture prompt failed-stream") != std::string::npos)
      emit({{"type", "error"}, {"error", "interrupted"}});
    const bool truncated = input.find("fixture prompt truncated") != std::string::npos;
    const Json usage = {{"input_tokens", 12}, {"cache_read_input_tokens", 41},
                        {"output_tokens", 5}};
    emit({{"type", "usage"}, {"usage", usage}});
    const Json end = {{"type", "end"}, {"usage", usage},
                      {"stopReason", truncated ? "MaxTokens" : "EndTurn"}};
    emit(end);
    if (input.find("fixture prompt duplicate-end") != std::string::npos)
      emit(end);
    return 0;
  }
  const bool codex = mode == "exec";
  if (!codex && mode != "--approval-mode")
    return 5;
  std::vector<std::string> args(argv + 1, argv + argc);
  auto has = [&](const std::string &arg) {
    return std::find(args.begin(), args.end(), arg) != args.end();
  };
  if (const char *expected = std::getenv("MK_EXPECT_MODEL")) {
    auto m = std::find(args.begin(), args.end(), "--model");
    if (m == args.end() || ++m == args.end() || *m != expected)
      return 9;
  }
  if (const char *expected = std::getenv("MK_EXPECT_EFFORT")) {
    auto e = std::find(args.begin(), args.end(), "--effort");
    if (e == args.end() || ++e == args.end() || *e != expected)
      return 10;
  }
  if (codex && (!has("--ignore-user-config") || !has("read-only") ||
                !has("shell_tool") || !has("forced_login_method=\"chatgpt\"")))
    return 6;
  if (!codex && (!has("plan") || !has("json") || !has("none") ||
                 std::getenv("GEMINI_API_KEY")))
    return 7;
  // Real headless runs reject or downgrade an untrusted scratch directory.
  if (!codex) {
    const char *trusted = std::getenv("GEMINI_CLI_TRUST_WORKSPACE");
    if (!trusted || std::string(trusted) != "true")
      return 12;
  }
  std::string input((std::istreambuf_iterator<char>(std::cin)), {});
  if (input.find("Follow the system message") == std::string::npos ||
      input.find("fixture prompt") == std::string::npos ||
      input.find("\"messages\"") == std::string::npos)
    return 8;
  std::string answer =
      R"({"text":"fixture answer","calls":[{"id":"fixture-id","name":"lookup","args":{"term":"x"}}]})";
  if (std::getenv("MK_FIXTURE_BAD"))
    answer = "invalid json";
  if (const char *state = std::getenv("MK_FIXTURE_STATE");
      state && std::string(state) == "duplicate_calls")
    answer =
        R"({"text":"fixture answer","calls":[{"id":"same","name":"lookup","args":{}},{"id":"same","name":"lookup","args":{}}]})";
  if (codex) {
    if (auto mode = std::getenv("MK_FIXTURE_STATE");
        mode && std::string(mode) == "noisy_stdout") {
      std::cout << "WARNING: diagnostic line before JSON\n";
    }
    std::cout << Json({{"type", "item.completed"},
                       {"item", {{"type", "agent_message"}, {"text", answer}}}})
                     .dump()
              << '\n';
    if (auto mode = std::getenv("MK_FIXTURE_STATE");
        mode && std::string(mode) != "duplicate_calls" &&
        std::string(mode) != "noisy_stdout") {
      if (std::string(mode) == "failed")
        std::cout << R"({"type":"turn.failed"})" << '\n';
      return 0;
    }
    std::cout << Json({{"type", "rate_limit.updated"}, {"remaining", 4}}).dump()
              << '\n';
    std::cout << Json({{"type", "turn.completed"},
                       {"usage",
                        {{"input_tokens", 10},
                         {"cached_input_tokens", 3},
                         {"output_tokens", 2}}}})
                     .dump()
              << '\n';
  } else {
    Json models = {
        {"test-model",
         {{"tokens", {{"prompt", 12}, {"candidates", 3}, {"thoughts", 2}, {"cached", 2}}}}}};
    if (const char *state = std::getenv("MK_FIXTURE_STATE")) {
      if (std::string(state) == "partial_usage")
        models["other"]["tokens"] = {{"candidates", 2}, {"cached", 1}};
      else if (std::string(state) == "overflow_usage")
        models["other"]["tokens"] = {{"prompt", 9223372036854775807LL},
                                     {"candidates", 2},
                                     {"cached", 1}};
    }
    std::cout << Json({{"response", answer},
                       {"stats", {{"models", models}}},
                       {"rate_limits", {{"remaining", 3}}}})
                     .dump()
              << '\n';
  }
  return 0;
}
