#include "accounting.hpp"
#include "actions.hpp"
#include "bridge.hpp"
#include "cli_options.hpp"
#include "config_overlay.hpp"
#include "engine.hpp"
#include "execution_mode.hpp"
#include "guards.hpp"
#include "provider.hpp"
#include "runtime.hpp"
#include "state.hpp"
#include "text_actions.hpp"
#include "trajectory.hpp"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

namespace {
using mk::Json;
namespace fs = std::filesystem;

void require(bool ok, const char *message) {
  if (!ok)
    throw std::runtime_error(message);
}

template <class F> void require_throws(F &&fn, const std::string &needle = {}) {
  try {
    fn();
  } catch (const std::exception &e) {
    if (!needle.empty() &&
        std::string(e.what()).find(needle) == std::string::npos)
      throw std::runtime_error("Exception mismatch: expected '" + needle +
                               "', got '" + e.what() + "'");
    return;
  }
  throw std::runtime_error(
      needle.empty() ? "Expected exception"
                     : ("Expected exception containing '" + needle + "'"));
}

struct TempEnv {
  fs::path old_cwd = fs::current_path();
  std::string dir = "/tmp/makorin-miniswe-XXXXXX";
  fs::path root;
  fs::path state;
  std::vector<std::pair<std::string, std::optional<std::string>>> old_env;

  TempEnv() {
    if (!mkdtemp(dir.data()))
      throw std::runtime_error("mkdtemp failed");
    for (const char *name : {"HOME", "XDG_CONFIG_HOME", "XDG_STATE_HOME",
                             "XDG_RUNTIME_DIR", "YUNUSBRIDGE_DIR"}) {
      const char *cur = std::getenv(name);
      old_env.emplace_back(name,
                           cur ? std::optional<std::string>(cur) : std::nullopt);
      fs::path sub = fs::path(dir) / name;
      fs::create_directories(sub);
      setenv(name, sub.c_str(), 1);
    }
    root = fs::path(dir) / "root";
    state = fs::path(dir) / "state";
    fs::create_directories(root);
    fs::create_directories(state);
    fs::current_path(root);
  }

  ~TempEnv() {
    mk::interrupted = 0;
    std::error_code ec;
    fs::current_path(old_cwd, ec);
    for (const auto &[name, value] : old_env) {
      if (value)
        setenv(name.c_str(), value->c_str(), 1);
      else
        unsetenv(name.c_str());
    }
    fs::remove_all(dir, ec);
  }

  TempEnv(const TempEnv &) = delete;
  TempEnv &operator=(const TempEnv &) = delete;
};

Json base_config() {
  return {{"model", "chatgpt/default"},
          {"sub_model", "deepseek/deepseek-chat"},
          {"review_model", "gemini/default"},
          {"decision_model", ""},
          {"embedding_model", ""},
          {"mcp", Json::object()},
          {"effort", "high"},
          {"context_bytes", 30000}};
}

Json text_reply(const std::string &text, double cost = 0.01,
                const std::string &finish_reason = "stop") {
  return {{"text", text},
          {"finish_reason", finish_reason},
          {"message", {{"role", "assistant"}, {"content", text}}},
          {"calls", Json::array()},
          {"usage",
           {{"input", 100}, {"output", 10}, {"cached", 0}, {"cost", cost}}}};
}

Json make_call(const std::string &id, const std::string &name, Json args) {
  return {{"id", id}, {"name", name}, {"args", std::move(args)}};
}

Json tool_reply(Json calls, double cost = 0.01) {
  Json wire = Json::array();
  for (const auto &c : calls) {
    wire.push_back(
        {{"id", c.at("id")},
         {"type", "function"},
         {"function",
          {{"name", c.at("name")}, {"arguments", c.at("args").dump()}}}});
  }
  auto r = text_reply("", cost, "tool_calls");
  r["calls"] = std::move(calls);
  r["message"] = {
      {"role", "assistant"}, {"content", nullptr}, {"tool_calls", wire}};
  return r;
}

bool has_cache_control(const Json &msg) {
  if (!msg.is_object())
    return false;
  if (msg.contains("cache_control"))
    return true;
  if (msg.contains("content") && msg.at("content").is_array()) {
    for (const auto &part : msg.at("content"))
      if (part.is_object() && part.contains("cache_control"))
        return true;
  }
  return false;
}

size_t count_cache_controls(const Json &messages) {
  size_t total = 0;
  for (const auto &msg : messages) {
    if (!msg.is_object())
      continue;
    if (msg.contains("cache_control"))
      ++total;
    if (msg.contains("content") && msg.at("content").is_array()) {
      for (const auto &part : msg.at("content"))
        if (part.is_object() && part.contains("cache_control"))
          ++total;
    }
  }
  return total;
}

void test_runtime_and_shell() {
  // 1a. Head+tail capture with multibyte UTF-8 across cut boundaries.
  constexpr size_t kLimit = 256;
  constexpr size_t kTargetSize = 4096;
  const std::string head_marker = "HEAD_MARKER:";
  const std::string tail_marker = ":TAIL_MARKER";
  const std::string utf8_unit = "日本語😀"; // 13 bytes
  std::string payload = head_marker;
  while (payload.size() + utf8_unit.size() + tail_marker.size() <= kTargetSize)
    payload += utf8_unit;
  while (payload.size() + tail_marker.size() < kTargetSize)
    payload.push_back('x');
  payload += tail_marker;
  require(payload.size() == kTargetSize, "fixture payload size mismatch");

  auto raw_head = mk::run({"/bin/cat"}, payload, 5, kLimit, {}, nullptr,
                          mk::CaptureMode::head);
  require(raw_head.code == 0 && raw_head.out.size() == kLimit &&
              raw_head.out.find("HEAD_MARKER") != std::string::npos &&
              raw_head.out.find("bytes elided") == std::string::npos,
          "run() CaptureMode::head altered raw prefix");

  auto bounded = mk::run({"/bin/cat"}, payload, 5, kLimit, {}, nullptr,
                         mk::CaptureMode::head_tail);
  require(bounded.code == 0, "cat exited non-zero");
  require(bounded.out.size() <= kLimit,
          "run() stdout exceeded requested capture limit");
  require(bounded.out_elided > 0, "run() did not report out_elided");
  require(mk::valid_utf8(bounded.out),
          "run() head+tail output produced invalid UTF-8");
  require(bounded.out.find("HEAD_MARKER") != std::string::npos,
          "run() dropped HEAD_MARKER");
  require(bounded.out.find("TAIL_MARKER") != std::string::npos,
          "run() dropped TAIL_MARKER");
  require(bounded.err.find("[output truncated]") != std::string::npos,
          "run() missing [output truncated] marker in stderr");

  // 1b. Sandbox shell hygiene env vars & large output (>130 KiB).
  TempEnv env;
  auto env_res = mk::shell(
      env.root,
      "printf 'PAGER=%s\\nMANPAGER=%s\\nGIT_PAGER=%s\\nLESS=%s\\n"
      "PIP_PROGRESS_BAR=%s\\nTQDM_DISABLE=%s\\n' "
      "\"$PAGER\" \"$MANPAGER\" \"$GIT_PAGER\" \"$LESS\" "
      "\"$PIP_PROGRESS_BAR\" \"$TQDM_DISABLE\"",
      10);
  require(env_res.value("code", -1) == 0, "shell env probe failed");
  const std::string env_out = env_res.value("stdout", std::string{});
  for (const char *expected : {"PAGER=cat\n", "MANPAGER=cat\n",
                               "GIT_PAGER=cat\n", "LESS=-R\n",
                               "PIP_PROGRESS_BAR=off\n", "TQDM_DISABLE=1\n"}) {
    require(env_out.find(expected) != std::string::npos,
            "missing sandbox hygiene env var");
  }

  auto large_res = mk::shell(
      env.root,
      "head -c 135000 /dev/zero | tr '\\0' 'A'; printf 'SHELL_TAIL_MARKER'",
      10);
  require(large_res.value("code", -1) == 0, "large shell output failed");
  require(large_res.contains("elided_bytes") &&
              large_res.at("elided_bytes").get<size_t>() > 0,
          "large shell output missing elided_bytes");
  require(large_res.contains("warning") &&
              large_res.at("warning").is_string() &&
              !large_res.at("warning").get<std::string>().empty(),
          "large shell output missing warning");
  require(large_res.value("stdout", std::string{}).find("SHELL_TAIL_MARKER") !=
              std::string::npos,
          "large shell output dropped tail marker");
}

void test_provider_upgrades() {
  using namespace mk::provider_detail;

  // 2a. Anthropic thinking block reordering.
  Json mixed = Json::array({{{"role", "assistant"},
                             {"content",
                              Json::array({{{"type", "text"}, {"text", "hi"}},
                                           {{"type", "tool_use"},
                                            {"id", "t1"},
                                            {"name", "shell"},
                                            {"input", {{"command", "ls"}}}},
                                           {{"type", "thinking"},
                                            {"thinking", "plan"},
                                            {"signature", "sig-abc"}},
                                           {{"type", "redacted_thinking"},
                                            {"data", "red-xyz"}}})}}});
  Json reordered = reorder_anthropic_thinking_blocks(mixed);
  const auto &blocks = reordered.at(0).at("content");
  require(blocks.size() == 4, "reordered block count mismatch");
  require(blocks[0]["type"] == "thinking" &&
              blocks[0]["signature"] == "sig-abc",
          "thinking block not moved first or signature altered");
  require(blocks[1]["type"] == "redacted_thinking" &&
              blocks[1]["data"] == "red-xyz",
          "redacted_thinking block not preserved");
  require(blocks[2]["type"] == "text" && blocks[3]["type"] == "tool_use",
          "non-thinking block order altered");

  Json thinking_only = Json::array(
      {{{"role", "assistant"},
        {"content", Json::array({{{"type", "thinking"},
                                  {"thinking", "only"},
                                  {"signature", "sig-only"}}})}}});
  Json padded = reorder_anthropic_thinking_blocks(thinking_only);
  const auto &pblocks = padded.at(0).at("content");
  require(pblocks.size() == 2 && pblocks[0]["type"] == "thinking" &&
              pblocks[0]["signature"] == "sig-only" &&
              pblocks[1]["type"] == "text" && pblocks[1]["text"] == "",
          "thinking-only assistant message missing trailing empty text block");

  // 2b. Cache control placement & stripping.
  Json conv = Json::array(
      {{{"role", "user"},
        {"cache_control", {{"type", "ephemeral"}}},
        {"content",
         Json::array({{{"type", "text"},
                       {"text", "first"},
                       {"cache_control", {{"type", "ephemeral"}}}}})}},
       {{"role", "assistant"}, {"content", "second"}}});
  Json cc = apply_cache_control(conv, "default_end");
  require(count_cache_controls(cc) == 1,
          "default_end must emit a single trailing cache_control");
  require(!has_cache_control(cc[0]), "pre-existing cache_control not stripped");
  require(cc[1]["content"][0]["cache_control"]["type"] == "ephemeral",
          "trailing assistant text missing ephemeral cache_control");

  // role=="tool" gets top-level cache_control.
  Json tool_tail = Json::array(
      {{{"role", "user"}, {"content", "go"}},
       {{"role", "tool"}, {"tool_call_id", "c1"}, {"content", "ok"}}});
  Json cc_tool = apply_cache_control(tool_tail, "default_end");
  require(count_cache_controls(cc_tool) == 1 &&
              cc_tool[1].contains("cache_control") &&
              cc_tool[1]["cache_control"]["type"] == "ephemeral" &&
              cc_tool[1]["content"].is_string(),
          "role==tool must receive top-level cache_control");

  // null content with tool_calls gets top-level cache_control.
  Json null_tc = Json::array(
      {{{"role", "user"}, {"content", "go"}},
       {{"role", "assistant"},
        {"content", nullptr},
        {"tool_calls", Json::array({{{"id", "c1"}}})}}});
  Json cc_tc = apply_cache_control(null_tc, "default_end");
  require(count_cache_controls(cc_tc) == 1 &&
              cc_tc[1]["cache_control"]["type"] == "ephemeral",
          "null content with tool_calls missing top-level cache_control");

  // Empty string and thinking-only trailing messages are skipped.
  Json skip_tail = Json::array(
      {{{"role", "user"}, {"content", "real prompt"}},
       {{"role", "assistant"},
        {"content", Json::array({{{"type", "thinking"},
                                  {"thinking", "hmm"},
                                  {"signature", "s"}}})}},
       {{"role", "user"}, {"content", ""}}});
  Json cc_skip = apply_cache_control(skip_tail, "default_end");
  require(count_cache_controls(cc_skip) == 1 && has_cache_control(cc_skip[0]) &&
              !has_cache_control(cc_skip[1]) && !has_cache_control(cc_skip[2]),
          "empty or thinking-only trailing messages must be skipped");

  // "off" is a no-op; invalid mode throws.
  require(apply_cache_control(conv, "off") == conv, "mode off must be no-op");
  require_throws([&] { (void)apply_cache_control(conv, "bad_mode"); });

  // 2c. normalize_finish_reason.
  require(normalize_finish_reason(
              {{"choices", Json::array({{{"finish_reason", "stop"}}})}}) ==
              "stop",
          "chat finish_reason stop failed");
  require(normalize_finish_reason(
              {{"choices", Json::array({{{"finish_reason", "length"}}})}}) ==
              "length",
          "chat finish_reason length failed");
  require(normalize_finish_reason(
              {{"status", "incomplete"},
               {"incomplete_details", {{"reason", "max_output_tokens"}}}}) ==
              "length",
          "responses incomplete max_output_tokens must map to length");
  require(normalize_finish_reason({{"status", "completed"}}) == "completed",
          "responses completed status altered");
  require(normalize_finish_reason(
              {{"status", "incomplete"},
               {"incomplete_details", {{"reason", "content_filter"}}}}) ==
              "incomplete",
          "responses other incomplete status altered");

  // 2d. parse_completion BYOK upstream_inference_cost and finish_reason.
  Json byok_resp = {
      {"choices", Json::array({{{"finish_reason", "stop"},
                                {"message",
                                 {{"role", "assistant"},
                                  {"content", "done"}}}}})},
      {"usage",
       {{"prompt_tokens", 10},
        {"completion_tokens", 5},
        {"cost", 0.0},
        {"cost_details", {{"upstream_inference_cost", 0.0123}}}}}};
  Json byok_parsed = parse_completion(byok_resp);
  require(std::fabs(byok_parsed.at("usage").at("cost").get<double>() - 0.0123) <
              1e-9,
          "BYOK upstream_inference_cost did not resolve when usage.cost==0");
  require(byok_parsed.at("finish_reason") == "stop",
          "parse_completion missing finish_reason");

  Json direct_resp = byok_resp;
  direct_resp["usage"]["cost"] = 0.05;
  Json direct_parsed = parse_completion(direct_resp);
  require(std::fabs(direct_parsed.at("usage").at("cost").get<double>() - 0.05) <
              1e-9,
          "positive usage.cost must win over upstream_inference_cost");

  Json null_fr_resp = byok_resp;
  null_fr_resp["choices"][0]["finish_reason"] = nullptr;
  Json null_fr_parsed = parse_completion(null_fr_resp);
  require(null_fr_parsed.at("finish_reason") == "",
          "parse_completion must normalize JSON null finish_reason cleanly");
}

void test_config_overlays() {
  // 3a. recursive_merge.
  const Json base = {{"a", {{"x", 1}, {"y", 2}}},
                     {"arr", Json::array({1, 2})},
                     {"scalar", "old"}};
  const Json overlay = {{"a", {{"y", 99}, {"z", 3}}},
                        {"arr", Json::array({9})},
                        {"scalar", "new"}};
  const Json base_copy = base;
  const Json overlay_copy = overlay;
  Json merged = mk::recursive_merge(base, overlay);
  require(base == base_copy && overlay == overlay_copy,
          "recursive_merge mutated input objects");
  require(merged["a"]["x"] == 1 && merged["a"]["y"] == 99 &&
              merged["a"]["z"] == 3,
          "recursive_merge deep object merge failed");
  require(merged["arr"] == Json::array({9}),
          "recursive_merge must overwrite arrays");
  require(merged["scalar"] == "new",
          "recursive_merge must overwrite scalars");

  // 3b. parse_config_kv.
  Json nested = mk::parse_config_kv("a.b.c=42");
  require(nested["a"]["b"]["c"] == 42, "dotted int parse failed");
  require(mk::parse_config_kv("flag=true")["flag"] == true, "bool parse failed");
  require(std::fabs(mk::parse_config_kv("pi=3.5")["pi"].get<double>() - 3.5) <
              1e-9,
          "float parse failed");
  require(mk::parse_config_kv("xs=[1,2]")["xs"] == Json::array({1, 2}),
          "array parse failed");
  require(mk::parse_config_kv("obj={\"k\":1}")["obj"] == Json{{"k", 1}},
          "object parse failed");
  require(mk::parse_config_kv("mode=confirm")["mode"] == "confirm",
          "string fallback failed");
  require(mk::parse_config_kv("expr=a=b")["expr"] == "a=b",
          "split on first '=' failed");
  Json dotted = mk::parse_config_kv(R"(autocompact.grok/grok-4\.7=200000)");
  require(dotted["autocompact"]["grok/grok-4.7"] == 200000,
          "escaped dot key path failed");
  Json escaped_bs = mk::parse_config_kv(R"(a.b\\c=1)");
  require(escaped_bs["a"]["b\\c"] == 1, "escaped backslash key failed");
  Json bs_before_dot = mk::parse_config_kv(R"(a\\.b=2)");
  require(bs_before_dot["a\\"]["b"] == 2,
          "escaped backslash before dot separator failed");

  require_throws([] { (void)mk::parse_config_kv("no_equals"); });
  require_throws([] { (void)mk::parse_config_kv(".a=1"); });
  require_throws([] { (void)mk::parse_config_kv("a..b=1"); });
  require_throws([] { (void)mk::parse_config_kv("a.=1"); });
  require_throws([] { (void)mk::parse_config_kv("a\x01b=1"); });
  require_throws([] { (void)mk::parse_config_kv("a\nb=1"); });
  {
    std::string k16 = "s0", k17 = "s0";
    for (int i = 1; i < 16; ++i)
      k16 += ".s" + std::to_string(i);
    for (int i = 1; i < 17; ++i)
      k17 += ".s" + std::to_string(i);
    (void)mk::parse_config_kv(k16 + "=1");
    require_throws([&] { (void)mk::parse_config_kv(k17 + "=1"); });
  }

  // 3c. resolve_config_file & apply_config_overlays.
  TempEnv env;
  fs::path cfg_dir = fs::path(env.dir) / "cfg";
  fs::create_directories(cfg_dir / "presets");
  mk::save(cfg_dir / "exact.json", R"({"k":"exact","n":1})");
  mk::save(cfg_dir / "presets" / "my_preset.json",
           R"({"k":"preset","nested":{"p":true}})");

  require(mk::resolve_config_file((cfg_dir / "exact.json").string(), cfg_dir) ==
              cfg_dir / "exact.json",
          "exact config file lookup failed");
  require(mk::resolve_config_file((cfg_dir / "exact").string(), cfg_dir) ==
              cfg_dir / "exact.json",
          ".json suffix lookup failed");
  require(mk::resolve_config_file("my_preset", cfg_dir) ==
              cfg_dir / "presets" / "my_preset.json",
          "presets/ lookup failed");
  require_throws([&] { (void)mk::resolve_config_file("../escape", cfg_dir); });

  Json overlaid = mk::apply_config_overlays(
      {{"k", "base"}, {"nested", {{"b", true}}}},
      {(cfg_dir / "exact").string(), "my_preset", "k=kv"}, cfg_dir);
  require(overlaid["k"] == "kv" && overlaid["n"] == 1 &&
              overlaid["nested"]["b"] == true &&
              overlaid["nested"]["p"] == true,
          "apply_config_overlays precedence failed");

  fs::path eq_cfg = cfg_dir / "preset=v2.json";
  mk::save(eq_cfg, R"({"eq_loaded":true,"v":2})");
  Json eq_obj = mk::load_config_spec(eq_cfg.string(), cfg_dir);
  require(eq_obj.value("eq_loaded", false) && eq_obj.value("v", 0) == 2,
          "load_config_spec must load existing file containing '='");

  fs::path sym_cfg = cfg_dir / "sym.json";
  fs::create_symlink(cfg_dir / "exact.json", sym_cfg);
  require_throws([&] { (void)mk::resolve_config_file(sym_cfg.string(), cfg_dir); },
                 "symlink");
}

void test_text_actions_and_engine() {
  // 4a. O(N) fence scanner.
  Json cfg = Json::object();
  auto bash1 = mk::parse_text_actions(
      "Plan:\n```mswea_bash_command\necho one\n```\n", cfg, "stop", 0);
  require(bash1.ok && bash1.actions_found == 1 &&
              bash1.calls[0]["name"] == "shell" &&
              bash1.calls[0]["args"]["command"] == "echo one",
          "mswea_bash_command parse failed");

  auto bash2 = mk::parse_text_actions("```makorin_bash\nls -la\n```", cfg, "stop",
                                      1);
  require(bash2.ok && bash2.calls[0]["name"] == "shell" &&
              bash2.calls[0]["args"]["command"] == "ls -la",
          "makorin_bash parse failed");

  auto act = mk::parse_text_actions(
      "```makorin_action\n{\"name\":\"note\",\"args\":{\"text\":\"hi\"}}\n```",
      cfg, "stop", 2);
  require(act.ok && act.calls[0]["name"] == "note" &&
              act.calls[0]["args"]["text"] == "hi",
          "makorin_action JSON parse failed");

  auto nested = mk::parse_text_actions(
      "````markdown\n```mswea_bash_command\necho fake\n```\n````\n", cfg, "stop",
      3);
  require(!nested.ok && nested.actions_found == 0,
          "nested 4-backtick fence must not trigger action match");

  auto custom = mk::parse_text_actions(
      "DO: echo regex_ok", Json{{"action_regex", R"(DO:\s*(.+))"}}, "stop", 4);
  require(custom.ok && custom.calls[0]["args"]["command"] == "echo regex_ok",
          "custom action_regex parse failed");

  auto zero_len = mk::parse_text_actions("incomplete output", cfg, "length", 5);
  require(!zero_len.ok && zero_len.actions_found == 0 &&
              zero_len.format_error.find("token limit") != std::string::npos,
          "0-action length truncation error should mention token limit");

  auto multi = mk::parse_text_actions(
      "```mswea_bash_command\necho a\n```\n```mswea_bash_command\necho b\n```",
      cfg, "stop", 6);
  require(!multi.ok && multi.actions_found == 2,
          "multiple actions must produce format_error");

  auto heredoc = mk::parse_text_actions(
      "```mswea_bash_command\ncat > README.md <<'EOF'\n# Use\n```\nmake\n"
      "```\nEOF\nls\n```\nDone.",
      cfg, "stop", 7);
  require(heredoc.ok && heredoc.calls[0]["args"]["command"] ==
                            "cat > README.md <<'EOF'\n# Use\n```\nmake\n```\n"
                            "EOF\nls",
          "a fence inside a here-document ended the action");
  auto unclosed = mk::parse_text_actions(
      "```mswea_bash_command\ncat <<EOF\nhi\n```\nEOF is missing.", cfg, "stop",
      8);
  require(unclosed.ok &&
              unclosed.calls[0]["args"]["command"] == "cat <<EOF\nhi",
          "an unclosed here-document swallowed the closing fence");
  auto separate = mk::parse_text_actions(
      "```mswea_bash_command\ncat <<EOF\nhi\n```\n"
      "```mswea_bash_command\ncat <<EOF\nhi\nEOF\n```",
      cfg, "stop", 9);
  require(!separate.ok && separate.actions_found == 2,
          "an open here-document merged two actions");

  auto tilde_quoted = mk::parse_text_actions(
      "~~~markdown\n```mswea_bash_command\necho nope\n```\n~~~\n", cfg, "stop",
      10);
  require(!tilde_quoted.ok && tilde_quoted.actions_found == 0,
          "tilde-fenced quoted action block must be suppressed");

  auto four_tick = mk::parse_text_actions(
      "````mswea_bash_command\ncat <<'EOF'\n```\ninner\n```\nEOF\n````\n", cfg,
      "stop", 11);
  require(four_tick.ok && four_tick.actions_found == 1 &&
              four_tick.calls[0]["args"]["command"] ==
                  "cat <<'EOF'\n```\ninner\n```\nEOF",
          "4-backtick action fence failed");

  auto hyphen_hd = mk::parse_text_actions(
      "```mswea_bash_command\ncat <<'END-DOC'\n```\ninside\n```\nEND-DOC\n"
      "echo after\n```",
      cfg, "stop", 12);
  require(hyphen_hd.ok &&
              hyphen_hd.calls[0]["args"]["command"] ==
                  "cat <<'END-DOC'\n```\ninside\n```\nEND-DOC\necho after",
          "hyphenated heredoc delimiter with inner fence failed");

  auto multi_hd = mk::parse_text_actions(
      "```mswea_bash_command\ncat <<A; cat <<'B'\n```\nfirst\nA\n```\n"
      "second\nB\n```",
      cfg, "stop", 13);
  require(multi_hd.ok &&
              multi_hd.calls[0]["args"]["command"] ==
                  "cat <<A; cat <<'B'\n```\nfirst\nA\n```\nsecond\nB",
          "multiple heredocs on one line failed");

  auto nested_action_hd = mk::parse_text_actions(
      "```mswea_bash_command\ncat <<'EOF'\n```\nexample\n```\n"
      "```mswea_bash_command\necho demo\n```\nEOF\necho done\n```",
      cfg, "stop", 14);
  require(nested_action_hd.ok &&
              nested_action_hd.calls[0]["args"]["command"] ==
                  "cat <<'EOF'\n```\nexample\n```\n```mswea_bash_command\n"
                  "echo demo\n```\nEOF\necho done",
          "literal action fence inside closed heredoc broke parsing");

  // Long matches must not overflow the stack of the regex executor.
  const std::string long_cmd = "echo " + std::string(60000, 'a');
  auto long_re = mk::parse_text_actions(
      "x\n```bash\n" + long_cmd + "\n```\n```bash\nsecond\n```\n",
      Json{{"action_regex", R"(```bash\n([\s\S]*?)\n```\n```)"}}, "stop", 4);
  require(long_re.ok && long_re.calls[0]["args"]["command"] == long_cmd,
          "long custom action_regex match failed");
  require(mk::action_whitelisted(long_cmd, {"echo [a-z ]*$"}) &&
              !mk::action_whitelisted(long_cmd + ";", {"echo [a-z ]*$"}),
          "long command whitelist match failed");
  // ReDoS rejection and 64 KiB bound on custom action_regex.
  for (const char *evil : {"(a+)+", "(.*)*", "(a|a)+", "((a)+)+",
                           "(.+)\\1+", "(a{1,5})+", "(a+){3}", "(a{1,10}){10}",
                           "a+b+c+d+e+f+g+h+i+j+k+l+m+n+o+p+q+"}) {
    require_throws([&] { mk::validate_action_regex(evil); });
    require_throws([&] {
      (void)mk::parse_text_actions("DO: x", Json{{"action_regex", evil}},
                                   "stop", 7);
    });
  }
  require(!mk::check_safe_regex(R"((.+)\1+)").empty(),
          "check_safe_regex must reject backreferences");
  require(mk::check_safe_regex(R"((\d{1,3}\.){3}\d{1,3})").empty(),
          "check_safe_regex must accept bounded IPv4 pattern");
  const std::string pad70k(70 * 1024, 'x');
  auto bounded_rx = mk::parse_text_actions(
      pad70k + "\nDO: echo late\n", Json{{"action_regex", R"(DO:\s*(.+))"}},
      "stop", 8);
  require(!bounded_rx.ok && bounded_rx.actions_found == 0,
          "custom action_regex must be bounded to 64 KiB");
  auto full_fence = mk::parse_text_actions(
      pad70k + "\n```mswea_bash_command\necho late\n```\n", cfg, "stop", 9);
  require(full_fence.ok && full_fence.calls[0]["args"]["command"] == "echo late",
          "fenced parser must remain linear-time past 64 KiB");

  // 4b. check_text_submission.
  auto sub_ok = mk::check_text_submission(
      {{"code", 0},
       {"stdout", "COMPLETE_TASK_AND_SUBMIT_FINAL_OUTPUT\nfinal answer"}});
  require(sub_ok.has_value() && *sub_ok == "final answer",
          "check_text_submission code 0 failed");
  auto sub_fail = mk::check_text_submission(
      {{"code", 1},
       {"stdout", "COMPLETE_TASK_AND_SUBMIT_FINAL_OUTPUT\nfinal answer"}});
  require(!sub_fail.has_value(), "check_text_submission must ignore code != 0");
  auto sub_narrow = mk::check_text_submission(
      {{"code", 1LL << 32},
       {"stdout", "COMPLETE_TASK_AND_SUBMIT_FINAL_OUTPUT\n"}});
  require(!sub_narrow.has_value(),
          "check_text_submission must not narrow 64-bit non-zero code");

  // 4c. format_text_observation.
  // A Latin-1 file read must produce an observation, not abort the turn.
  require(mk::format_text_observation({{"content", "caf\xe9"}}).find("caf") !=
            std::string::npos,
        "non-UTF-8 tool result has no observation");
  std::string obs_small =
      mk::format_text_observation({{"code", 0}, {"stdout", "hello"}});
  require(obs_small.find("<returncode>0</returncode>") != std::string::npos &&
              obs_small.find("<output>\nhello\n</output>") !=
                  std::string::npos,
          "format_text_observation XML tags missing");

  std::string utf8_big;
  for (int i = 0; i < 60; ++i)
    utf8_big += "日本語😀";
  std::string obs_big =
      mk::format_text_observation({{"code", 0}, {"stdout", utf8_big}}, 80);
  require(obs_big.find("<elided_chars>") != std::string::npos &&
              obs_big.find("<warning>") != std::string::npos &&
              mk::valid_utf8(obs_big),
          "format_text_observation elision or UTF-8 safety failed");

  std::string obs_empty_stdout = mk::format_text_observation(
      {{"code", 0}, {"stdout", ""}, {"output", "fallback_ok"}});
  require(obs_empty_stdout.find("fallback_ok") != std::string::npos,
          "empty stdout shadowed non-empty output in format_text_observation");
  std::string obs_both_empty = mk::format_text_observation(
      {{"code", 0}, {"stdout", ""}, {"stderr", ""}});
  require(obs_both_empty.find("\"stdout\"") == std::string::npos,
          "empty stdout/stderr leaked raw JSON object");

  // 4d. Scripted Engine Case A: action_mode="text" + trajectory_output.
  {
    TempEnv env;
    mk::Journal log(env.state, "", env.root);
    mk::Bridge bridge(log.id, env.root);
    fs::path traj_path = env.root / "text_run.traj.json";
    auto c = base_config();
    c["action_mode"] = "text";
    c["trajectory_output"] = traj_path.string();
    std::atomic<int> round = 0;
    bool saw_format_error = false;
    bool saw_hello_obs = false;
    mk::Provider fake = [&](const Json &, const std::string &,
                            const Json &messages, const Json &,
                            const std::string &) -> Json {
      int n = round++;
      if (n == 0)
        return text_reply("I forgot the fenced block.", 0.004);
      if (n == 1) {
        const std::string last = messages.back().value("content", "");
        saw_format_error =
            last.find("Expected exactly 1 action block") != std::string::npos;
        return text_reply("```mswea_bash_command\necho hello\n```", 0.006);
      }
      const std::string last = messages.back().value("content", "");
      saw_hello_obs = last.find("hello") != std::string::npos;
      return text_reply(
          "```mswea_bash_command\necho COMPLETE_TASK_AND_SUBMIT_FINAL_OUTPUT "
          "&& echo DONE_TEXT\n```",
          0.005);
    };
    mk::Engine engine(log, bridge, c, [](std::string, std::string) {}, fake);
    std::string final_out = engine.ask("say hello and submit");
    require(saw_format_error, "Engine did not send format error feedback");
    require(saw_hello_obs, "Engine did not run echo hello in sandbox");
    require(mk::trim(final_out) == "DONE_TEXT", "unexpected text submission");
    require(engine.exit_status() == "Submitted",
            "expected Submitted exit_status");
    require(fs::exists(traj_path), "trajectory_output file not created");
    Json traj = Json::parse(mk::read_file(traj_path));
    require(traj.at("trajectory_format") == "mini-swe-agent-1.1",
            "trajectory_format mismatch");
    require(traj.at("info").at("exit_status") == "Submitted",
            "trajectory exit_status mismatch");
    const auto &ms = traj.at("info").at("model_stats");
    require(ms.at("instance_cost").get<double>() >= 0.014,
            "trajectory missed billed malformed-turn cost");
    require(ms.at("api_calls").get<long long>() == 3,
            "trajectory api_calls mismatch");
  }

  // 4e. Scripted Engine Case B: max_consecutive_format_errors: 2.
  {
    TempEnv env;
    mk::Journal log(env.state, "", env.root);
    mk::Bridge bridge(log.id, env.root);
    auto c = base_config();
    c["action_mode"] = "text";
    c["max_consecutive_format_errors"] = 2;
    mk::Provider fake = [&](const Json &, const std::string &, const Json &,
                            const Json &, const std::string &) -> Json {
      return text_reply("still no fence", 0.001);
    };
    mk::Engine engine(log, bridge, c, [](std::string, std::string) {}, fake);
    require_throws([&] { (void)engine.ask("loop bad format"); },
                   "RepeatedFormatError");
    require(engine.exit_status() == "RepeatedFormatError",
            "expected RepeatedFormatError exit_status");
  }
}

void test_execution_modes_and_engine() {
  // 5a. Unit helpers.
  require(mk::parse_execution_mode("") == mk::ExecutionMode::yolo &&
              mk::parse_execution_mode("yolo") == mk::ExecutionMode::yolo &&
              mk::parse_execution_mode("confirm") ==
                  mk::ExecutionMode::confirm &&
              mk::parse_execution_mode("human") == mk::ExecutionMode::human,
          "parse_execution_mode failed");
  require_throws([] { (void)mk::parse_execution_mode("invalid"); });

  mk::validate_whitelist_actions(Json::array({"^echo\\b", "^ls$"}));
  require_throws(
      [] { mk::validate_whitelist_actions(Json::object()); });
  require_throws(
      [] { mk::validate_whitelist_actions(Json::array({"["})); });
  require_throws(
      [] { mk::validate_whitelist_actions(Json::array({123})); });
  for (const char *evil : {"(a+)+", "(.*)*", "(a|a)+", "((a)+)+",
                           "a+b+c+d+e+f+g+h+i+j+k+l+m+n+o+p+q+"}) {
    require_throws(
        [&] { mk::validate_whitelist_actions(Json::array({evil})); });
    require(!mk::action_whitelisted("aaaaaaaaaaaa", {evil}),
            "unsafe whitelist pattern must return false safely");
  }

  std::vector<std::string> patterns = {"^echo\\b"};
  require(mk::action_whitelisted("echo hello", patterns),
          "anchored whitelist should match start");
  require(!mk::action_whitelisted("ls && echo hello", patterns),
          "anchored whitelist must not match mid-command");

  require(mk::parse_confirm_reply("").kind ==
              mk::ConfirmDecision::Kind::approve,
          "empty reply should approve");
  require(mk::parse_confirm_reply("/approve").kind ==
              mk::ConfirmDecision::Kind::approve,
          "/approve should approve");
  require(mk::parse_confirm_reply("/y").kind ==
              mk::ConfirmDecision::Kind::switch_yolo,
          "/y should switch_yolo");
  require(mk::parse_confirm_reply("/human").kind ==
              mk::ConfirmDecision::Kind::switch_human,
          "/human should switch_human");
  auto rej_bare = mk::parse_confirm_reply("/reject");
  require(rej_bare.kind == mk::ConfirmDecision::Kind::reject &&
              rej_bare.reason.find("Rejected by user.") != std::string::npos &&
              rej_bare.reason.find("/reject") == std::string::npos,
          "/reject should use default rejection message without prefix");
  auto rej_msg = mk::parse_confirm_reply("/reject unsafe flags");
  require(rej_msg.kind == mk::ConfirmDecision::Kind::reject &&
              rej_msg.reason.find("unsafe flags") != std::string::npos &&
              rej_msg.reason.find("/reject") == std::string::npos,
          "/reject <reason> should strip '/reject ' prefix");
  auto rej = mk::parse_confirm_reply("use safe flag");
  require(rej.kind == mk::ConfirmDecision::Kind::reject &&
              rej.reason.find("use safe flag") != std::string::npos,
          "reject reply should preserve reason");

  Json msgs = Json::array();
  Json unexec = Json::array({make_call("id-1", "shell", {{"command", "rm"}}),
                             make_call("id-2", "shell", {{"command", "ls"}})});
  mk::pad_unexecuted_tool_calls(msgs, unexec, 0, "blocked");
  require(msgs.size() == 2 && msgs[0]["role"] == "tool" &&
              msgs[0]["tool_call_id"] == "id-1" &&
              msgs[1]["tool_call_id"] == "id-2" &&
              msgs[0]["content"].get<std::string>().find("UserRejection") !=
                  std::string::npos,
          "pad_unexecuted_tool_calls failed");

  // 5b. Engine confirm mode: whitelist, reject, headless fail-closed, human.
  {
    TempEnv env;
    mk::Journal log(env.state, "", env.root);
    mk::Bridge bridge(log.id, env.root);
    auto c = base_config();
    c["execution_mode"] = "confirm";
    c["whitelist_actions"] = Json::array({"^echo\\b"});
    fs::path marker = env.root / "should_not_exist";
    std::atomic<int> round = 0;
    std::atomic<int> confirm_calls = 0;
    bool saw_rejection = false;
    mk::Provider fake = [&](const Json &, const std::string &,
                            const Json &messages, const Json &,
                            const std::string &) -> Json {
      int n = round++;
      if (n == 0)
        return tool_reply(
            Json::array({make_call("c1", "shell",
                                   {{"command", "echo allowed_probe"}})}));
      if (n == 1)
        return tool_reply(Json::array(
            {make_call("c2", "shell",
                       {{"command", "touch '" + marker.string() + "'"}})}));
      for (const auto &m : messages) {
        if (m.value("role", "") == "tool" &&
            m.value("tool_call_id", "") == "c2") {
          const std::string body = m.value("content", "");
          saw_rejection =
              body.find("UserRejection") != std::string::npos &&
              body.find("use safe flag") != std::string::npos;
        }
      }
      return text_reply("completed after rejection");
    };
    mk::Engine engine(log, bridge, c, [](std::string, std::string) {}, fake);
    engine.confirm_actions = [&](const Json &) {
      ++confirm_calls;
      return mk::ConfirmDecision{mk::ConfirmDecision::Kind::reject,
                                 "Commands not executed: use safe flag"};
    };
    std::string out = engine.ask("confirm flow");
    require(out == "completed after rejection", "unexpected confirm outcome");
    require(confirm_calls == 1,
            "confirm_actions must skip whitelisted echo and run once for touch");
    require(!fs::exists(marker), "rejected shell command executed");
    require(saw_rejection, "model did not observe padded UserRejection");

    // Human command runs in sandbox and appends to log.history.
    const size_t before_hist = log.history.size();
    Json human_res = engine.run_human_command("echo human_probe");
    require(human_res.value("code", -1) == 0 &&
                human_res.value("stdout", "").find("human_probe") !=
                    std::string::npos,
            "run_human_command execution failed");
    require(log.history.size() == before_hist + 2,
            "run_human_command must append command and observation");
  }

  // format_human_command_message must redact secrets.
  Json redacted_cmd =
      mk::format_human_command_message("echo sk-secret1234567890");
  const std::string redacted_body = redacted_cmd.value("content", "");
  require(redacted_body.find("[redacted]") != std::string::npos &&
              redacted_body.find("sk-secret1234567890") == std::string::npos,
          "format_human_command_message must redact secret tokens");

  // Mixed batch confirm rejection: neither whitelisted nor non-whitelisted
  // command runs, and both tool_call_ids receive adjacent role=="tool" replies.
  {
    TempEnv env;
    mk::Journal log(env.state, "", env.root);
    mk::Bridge bridge(log.id, env.root);
    auto c = base_config();
    c["execution_mode"] = "confirm";
    c["whitelist_actions"] = Json::array({"^echo\\b"});
    fs::path marker_ok = env.root / "mixed_ok_should_not_exist";
    fs::path marker_nope = env.root / "mixed_nope_should_not_exist";
    std::atomic<int> round = 0;
    size_t pending_count = 0;
    bool saw_adjacent_pair = false;
    mk::Provider fake = [&](const Json &, const std::string &,
                            const Json &messages, const Json &,
                            const std::string &) -> Json {
      if (round++ == 0)
        return tool_reply(Json::array(
            {make_call("m1", "shell",
                       {{"command", "echo ok > '" + marker_ok.string() + "'"}}),
             make_call("m2", "shell",
                       {{"command",
                         "printf nope > '" + marker_nope.string() + "'"}})}));
      for (size_t i = 0; i + 2 < messages.size(); ++i) {
        if (messages[i].value("role", "") == "assistant" &&
            messages[i].contains("tool_calls") &&
            messages[i]["tool_calls"].is_array() &&
            messages[i]["tool_calls"].size() == 2 &&
            messages[i + 1].value("role", "") == "tool" &&
            messages[i + 2].value("role", "") == "tool") {
          const std::string id1 = messages[i + 1].value("tool_call_id", "");
          const std::string id2 = messages[i + 2].value("tool_call_id", "");
          saw_adjacent_pair =
              (id1 == "m1" && id2 == "m2") || (id1 == "m2" && id2 == "m1");
        }
      }
      return text_reply("mixed batch rejected");
    };
    mk::Engine engine(log, bridge, c, [](std::string, std::string) {}, fake);
    engine.confirm_actions = [&](const Json &pending) {
      pending_count = pending.is_array() ? pending.size() : 0;
      return mk::ConfirmDecision{mk::ConfirmDecision::Kind::reject,
                                 "Commands not executed: batch rejected"};
    };
    require(engine.ask("mixed confirm") == "mixed batch rejected",
            "unexpected mixed confirm outcome");
    require(pending_count == 1,
            "confirm_actions should only list non-whitelisted call");
    require(!fs::exists(marker_ok) && !fs::exists(marker_nope),
            "neither command in a rejected mixed batch may execute");
    require(saw_adjacent_pair,
            "both tool_call_ids must have adjacent role==tool entries");
  }

  // Headless confirm mode (confirm_actions == nullptr) fails closed.
  {
    TempEnv env;
    mk::Journal log(env.state, "", env.root);
    mk::Bridge bridge(log.id, env.root);
    auto c = base_config();
    c["execution_mode"] = "confirm";
    c["whitelist_actions"] = Json::array({"^echo\\b"});
    mk::Provider fake = [&](const Json &, const std::string &, const Json &,
                            const Json &, const std::string &) -> Json {
      return tool_reply(
          Json::array({make_call("h1", "shell", {{"command", "true"}})}));
    };
    mk::Engine engine(log, bridge, c, [](std::string, std::string) {}, fake);
    require_throws([&] { (void)engine.ask("headless confirm"); });
    require(engine.exit_status() == "UserRejection",
            "headless confirm mode must set UserRejection");
  }
}

void test_guardrails() {
  // 6a. validate_settings accepts valid keys and rejects bad ones.
  Json valid = base_config();
  valid["wall_time_limit_seconds"] = 60;
  valid["cost_limit_usd"] = 1.5;
  valid["max_consecutive_format_errors"] = 3;
  valid["execution_mode"] = "confirm";
  valid["whitelist_actions"] = Json::array({"^echo\\b"});
  valid["action_mode"] = "text";
  valid["action_regex"] = "^RUN:(.*)$";
  valid["cache_control"] = "default_end";
  valid["trajectory_output"] = "/tmp/example.traj.json";
  mk::validate_settings(valid);

  auto bad_with = [&](const char *key, Json val) {
    Json cfg = base_config();
    cfg[key] = std::move(val);
    require_throws([&] { mk::validate_settings(cfg); });
  };
  valid["effort"] = "xhigh";
  mk::validate_settings(valid);
  valid["effort"] = "max";
  mk::validate_settings(valid);
  bad_with("effort", "ultra");
  bad_with("wall_time_limit_seconds", -1);
  bad_with("wall_time_limit_seconds", 99999);
  bad_with("cost_limit_usd", -0.1);
  bad_with("max_consecutive_format_errors", -1);
  bad_with("execution_mode", "bad");
  bad_with("whitelist_actions", Json::array({"["}));
  bad_with("action_mode", "bad");
  bad_with("action_regex", "[");
  bad_with("cache_control", "bad");

  // 6b. cost_limit_usd triggers LimitsExceeded before round 2.
  {
    TempEnv env;
    mk::Journal log(env.state, "", env.root);
    mk::Bridge bridge(log.id, env.root);
    auto c = base_config();
    c["cost_limit_usd"] = 0.01;
    std::atomic<int> round = 0;
    mk::Provider fake = [&](const Json &, const std::string &, const Json &,
                            const Json &, const std::string &) -> Json {
      if (round++ == 0)
        return tool_reply(
            Json::array({make_call("n1", "note", {{"text", "spend"}})}), 0.02);
      return text_reply("should not run", 0.01);
    };
    mk::Engine engine(log, bridge, c, [](std::string, std::string) {}, fake);
    require_throws([&] { (void)engine.ask("cost limit"); }, "LimitsExceeded");
    require(engine.exit_status() == "LimitsExceeded",
            "expected LimitsExceeded exit_status");
  }

  // 6c. wall_time_limit_seconds triggers TimeExceeded.
  {
    TempEnv env;
    mk::Journal log(env.state, "", env.root);
    mk::Bridge bridge(log.id, env.root);
    auto c = base_config();
    c["wall_time_limit_seconds"] = 1;
    mk::Provider fake = [&](const Json &, const std::string &, const Json &,
                            const Json &, const std::string &) -> Json {
      std::this_thread::sleep_for(std::chrono::milliseconds(1150));
      return tool_reply(
          Json::array({make_call("s1", "shell", {{"command", "echo late"}})}),
          0.001);
    };
    mk::Engine engine(log, bridge, c, [](std::string, std::string) {}, fake);
    require_throws([&] { (void)engine.ask("wall limit"); }, "TimeExceeded");
    require(engine.exit_status() == "TimeExceeded",
            "expected TimeExceeded exit_status");
  }
}

void test_trajectory() {
  // 7a. sanitize_trajectory_config.
  Json raw_cfg = {{"api_key", "sk-secret"},
                  {"access_token", "tok-secret"},
                  {"_session_inventory", {{"openrouter", Json::object()}}},
                  {"max_tokens", 2048},
                  {"model", "openai/gpt-5"},
                  {"execution_mode", "confirm"}};
  Json sanitized = mk::sanitize_trajectory_config(raw_cfg);
  require(!sanitized.contains("api_key") &&
              !sanitized.contains("access_token") &&
              !sanitized.contains("_session_inventory"),
          "sanitize_trajectory_config failed to strip secrets");
  require(sanitized["max_tokens"] == 2048 &&
              sanitized["model"] == "openai/gpt-5" &&
              sanitized["execution_mode"] == "confirm",
          "sanitize_trajectory_config stripped non-secret fields");

  // 7b. save_trajectory overwrite semantics.
  TempEnv env;
  fs::path traj_a = env.root / "a.traj.json";
  Json doc_json = {
      {"trajectory_format", "mini-swe-agent-1.1"},
      {"info",
       {{"session_id", "mk-test-session"},
        {"exit_status", "Submitted"},
        {"makorin_version", "test"},
        {"model_stats", {{"instance_cost", 0.25}, {"api_calls", 2}}}}},
      {"messages",
       Json::array({{{"role", "user"}, {"content", "do task"}},
                    {{"role", "assistant"},
                     {"reasoning_content", "secret thought"},
                     {"content", "calling shell"},
                     {"tool_calls",
                      Json::array({{{"id", "c1"},
                                    {"function",
                                     {{"name", "shell"},
                                      {"arguments", "{\"command\":\"ls\"}"}}}}})}},
                    {{"role", "tool"},
                     {"tool_call_id", "c1"},
                     {"name", "shell"},
                     {"content", "file.txt"}}})}};
  mk::save_trajectory(traj_a, doc_json, false);
  require_throws([&] { mk::save_trajectory(traj_a, doc_json, false); });
  Json doc_json_v2 = doc_json;
  doc_json_v2["info"]["exit_status"] = "LimitsExceeded";
  mk::save_trajectory(traj_a, doc_json_v2, true);
  auto loaded_traj = mk::load_trajectory_file(traj_a);
  require(loaded_traj.info["exit_status"] == "LimitsExceeded",
          "save_trajectory replace=true did not overwrite");

  // 7c. load_trajectory_file: bare JSON array & .jsonl with checkpoint_delta.
  fs::path bare = env.root / "bare.json";
  mk::save(bare, doc_json["messages"].dump());
  auto loaded_bare = mk::load_trajectory_file(bare);
  require(loaded_bare.messages.size() == 3 && loaded_bare.steps.size() == 2,
          "bare JSON array trajectory load or step grouping failed");

  std::string sid;
  fs::path journal_path;
  {
    mk::Journal j(env.state, "", env.root);
    sid = j.id;
    journal_path = j.path;
    j.checkpoint(Json::array({{{"role", "user"}, {"content", "start"}}}));
    Json next = j.history;
    next.push_back({{"role", "assistant"}, {"content", "reply delta"}});
    j.checkpoint(next);
    j.event("usage", {{"role", "main"},
                      {"model", "chatgpt/default"},
                      {"usage", {{"input", 50}, {"output", 5}, {"cost", 0.02}}}});
    j.event("turn_outcome", {{"status", "Submitted"}});
  }
  auto loaded_jsonl = mk::load_trajectory_file(journal_path);
  require(loaded_jsonl.messages.size() == 2 &&
              loaded_jsonl.messages[1]["content"] == "reply delta" &&
              loaded_jsonl.info["exit_status"] == "Submitted",
          "jsonl checkpoint_delta trajectory load failed");
  {
    std::ofstream torn(journal_path, std::ios::app);
    torn << "{\"v\":1,\"type\":\"che";
  }
  require(mk::load_trajectory_file(journal_path).messages.size() == 2,
          "a torn final journal record must not hide the trajectory");

  fs::path exit_precedence_path = env.root / "exit_precedence.jsonl";
  mk::save(exit_precedence_path,
           "{\"type\":\"turn_outcome\",\"data\":{\"status\":\"complete\"}}\n"
           "{\"type\":\"exit\",\"data\":{\"exit_status\":\"TimeExceeded\"}}\n");
  auto loaded_exit_prec = mk::load_trajectory_file(exit_precedence_path);
  require(loaded_exit_prec.info["exit_status"] == "TimeExceeded",
          "explicit exit event must take precedence over turn_outcome");

  // 7d. discover_trajectories sorted order & session ID resolution.
  fs::path traj_b = env.root / "sub" / "b.traj.json";
  fs::create_directories(traj_b.parent_path());
  mk::save_trajectory(traj_b, doc_json, true);
  auto discovered = mk::discover_trajectories(env.root, env.state);
  require(discovered.size() == 2 && discovered[0] == traj_a &&
              discovered[1] == traj_b,
          "discover_trajectories did not return sorted *.traj.json files");
  auto by_sid = mk::discover_trajectories(sid, env.state);
  require(by_sid.size() == 1 && by_sid[0] == journal_path,
          "discover_trajectories failed to resolve session ID");

  // 7e. format_trajectory_summary & format_trajectory_step.
  std::string summary = mk::format_trajectory_summary(loaded_traj);
  require(summary.find("mini-swe-agent-1.1") != std::string::npos &&
              summary.find("mk-test-session") != std::string::npos &&
              summary.find("LimitsExceeded") != std::string::npos &&
              summary.find("$0.2500") != std::string::npos &&
              summary.find("API calls: 2") != std::string::npos,
          "format_trajectory_summary missing expected fields");

  std::string step_with_r = mk::format_trajectory_step(loaded_traj, 1, true);
  std::string step_no_r = mk::format_trajectory_step(loaded_traj, 1, false);
  require(step_with_r.find("REASONING:") != std::string::npos &&
              step_with_r.find("secret thought") != std::string::npos,
          "format_trajectory_step(show_reasoning=true) omitted reasoning");
  require(step_no_r.find("REASONING:") == std::string::npos &&
              step_no_r.find("secret thought") == std::string::npos,
          "format_trajectory_step(show_reasoning=false) leaked reasoning");
}
void test_cli_options_forms() {
  auto parse_args = [](std::initializer_list<std::string> items) {
    std::vector<std::string> copy(items);
    std::vector<char *> argv;
    argv.reserve(copy.size());
    for (auto &s : copy)
      argv.push_back(s.data());
    return mk::parse_cli_options(static_cast<int>(argv.size()), argv.data());
  };

  auto serve_eq = parse_args(
      {"mk", "serve", "--timeout=12.5", "--max-rounds=5",
       "--answer-timeout=2.5", "--resume=mk-123"});
  require(serve_eq.serve && std::fabs(serve_eq.serve_timeout - 12.5) < 1e-9 &&
              serve_eq.serve_max_rounds == 5 &&
              std::fabs(serve_eq.serve_answer_timeout - 2.5) < 1e-9 &&
              serve_eq.resume && serve_eq.resume_id == "mk-123",
          "serve --flag=VALUE parsing failed");

  auto insp_eq = parse_args({"mk", "inspect", "foo.traj.json", "--step=2"});
  require(insp_eq.inspect && insp_eq.inspect_target == "foo.traj.json" &&
              insp_eq.inspect_step.has_value() && *insp_eq.inspect_step == 1,
          "inspect --step=VALUE parsing failed");

  require_throws([&] { (void)parse_args({"mk", "serve", "--timeout", "1e16"}); },
                 "2592000");
  require_throws(
      [&] { (void)parse_args({"mk", "serve", "--answer-timeout=1e16"}); },
      "2592000");
}
} // namespace

void test_miniswe() {
  test_runtime_and_shell();
  test_provider_upgrades();
  test_config_overlays();
  test_text_actions_and_engine();
  test_execution_modes_and_engine();
  test_guardrails();
  test_trajectory();
  test_cli_options_forms();
}
