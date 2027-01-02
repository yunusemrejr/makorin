#include "text_actions.hpp"
#include "guards.hpp"
#include "state.hpp"
#include <algorithm>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <pthread.h>
#include <regex>
#include <stdexcept>
#include <string_view>
#include <sys/utsname.h>
#include <unordered_map>
#include <utility>
#include <vector>

namespace mk {
namespace {
constexpr size_t kMaxActionRegexLen = 512;
constexpr size_t kMaxActionRegexCache = 64;
constexpr size_t kMaxRegexInputBytes = 64 * 1024;
constexpr size_t kRegexStackBytes = 256 * 1024 * 1024;
constexpr std::string_view kSubmitMarker =
    "COMPLETE_TASK_AND_SUBMIT_FINAL_OUTPUT";
constexpr std::string_view kFormatReminder =
    "Emit exactly one fenced action block per response:\n"
    "```mswea_bash_command\n<command>\n```\n"
    "or\n"
    "```makorin_action\n{\"name\": \"<tool>\", \"args\": {...}}\n```\n"
    "To finish a bash task, run: echo COMPLETE_TASK_AND_SUBMIT_FINAL_OUTPUT";

std::string_view trim_horizontal_right(std::string_view s) {
  while (!s.empty() && (s.back() == ' ' || s.back() == '\t'))
    s.remove_suffix(1);
  return s;
}

std::string_view strip_up_to_three_spaces(std::string_view s) {
  size_t count = 0;
  while (count < 3 && count < s.size() && s[count] == ' ')
    ++count;
  return s.substr(count);
}

enum class FenceKind { none, bash, action };

struct FenceSpec {
  char ch = '\0';
  size_t len = 0;
};

struct OpenFence {
  FenceKind kind = FenceKind::none;
  char ch = '\0';
  size_t len = 0;
};

OpenFence match_opening_fence(std::string_view line) {
  std::string_view s = trim_horizontal_right(strip_up_to_three_spaces(line));
  if (s.size() < 3 || s[0] != '`')
    return {};
  size_t ticks = 0;
  while (ticks < s.size() && s[ticks] == '`')
    ++ticks;
  if (ticks < 3)
    return {};
  std::string_view tag = s.substr(ticks);
  if (tag == "mswea_bash_command" || tag == "makorin_bash")
    return {FenceKind::bash, '`', ticks};
  if (tag == "makorin_action")
    return {FenceKind::action, '`', ticks};
  return {};
}

FenceSpec generic_fence(std::string_view line) {
  std::string_view s = trim_horizontal_right(strip_up_to_three_spaces(line));
  if (s.empty() || (s[0] != '`' && s[0] != '~'))
    return {};
  const char ch = s[0];
  size_t len = 0;
  while (len < s.size() && s[len] == ch)
    ++len;
  if (len < 3)
    return {};
  if (ch == '`' && s.find('`', len) != std::string_view::npos)
    return {};
  return {ch, len};
}

bool is_closing_fence(std::string_view line, char fence_ch = '`',
                      size_t min_len = 3) {
  std::string_view s = trim_horizontal_right(strip_up_to_three_spaces(line));
  size_t len = 0;
  while (len < s.size() && s[len] == fence_ch)
    ++len;
  return len >= min_len && len == s.size();
}

struct HeredocSpec {
  std::string delimiter;
  bool strip_tabs = false;
};

bool is_shell_delim_stop(char c) {
  return c == ' ' || c == '\t' || c == ';' || c == '&' || c == '|' ||
         c == '(' || c == ')' || c == '<' || c == '>';
}

bool is_shell_word_boundary(char c) {
  return c == ' ' || c == '\t' || c == ';' || c == '&' || c == '|' ||
         c == '(' || c == ')';
}

// Parse all unquoted POSIX here-document operators (<<, <<-) on a single shell
// command line, skipping here-strings (<<<), quoted text, escapes, and comments.
void append_line_heredocs(std::string_view line,
                          std::vector<HeredocSpec> &pending) {
  if (line.size() > 4096)
    return;
  bool in_single = false;
  bool in_double = false;
  bool at_word_start = true;
  for (size_t i = 0; i < line.size(); ++i) {
    const char c = line[i];
    if (in_single) {
      if (c == '\'')
        in_single = false;
      continue;
    }
    if (in_double) {
      if (c == '\\' && i + 1 < line.size())
        ++i;
      else if (c == '"')
        in_double = false;
      continue;
    }
    if (c == '\\') {
      if (i + 1 < line.size())
        ++i;
      at_word_start = false;
      continue;
    }
    if (c == '\'') {
      in_single = true;
      at_word_start = false;
      continue;
    }
    if (c == '"') {
      in_double = true;
      at_word_start = false;
      continue;
    }
    if (c == '#' && at_word_start)
      break;
    if (c == '<' && i + 1 < line.size() && line[i + 1] == '<') {
      if (i + 2 < line.size() && line[i + 2] == '<') {
        i += 2;
        while (i + 1 < line.size() && line[i + 1] == '<')
          ++i;
        at_word_start = true;
        continue;
      }
      size_t pos = i + 2;
      bool strip_tabs = false;
      if (pos < line.size() && line[pos] == '-') {
        strip_tabs = true;
        ++pos;
      }
      while (pos < line.size() && (line[pos] == ' ' || line[pos] == '\t'))
        ++pos;
      std::string delim;
      while (pos < line.size() && !is_shell_delim_stop(line[pos])) {
        if (line[pos] == '\'') {
          ++pos;
          while (pos < line.size() && line[pos] != '\'')
            delim.push_back(line[pos++]);
          if (pos < line.size())
            ++pos;
        } else if (line[pos] == '"') {
          ++pos;
          while (pos < line.size() && line[pos] != '"') {
            if (line[pos] == '\\' && pos + 1 < line.size()) {
              const char nxt = line[pos + 1];
              if (nxt == '$' || nxt == '`' || nxt == '"' || nxt == '\\')
                ++pos;
            }
            delim.push_back(line[pos++]);
          }
          if (pos < line.size())
            ++pos;
        } else if (line[pos] == '\\' && pos + 1 < line.size()) {
          ++pos;
          delim.push_back(line[pos++]);
        } else {
          delim.push_back(line[pos++]);
        }
      }
      if (!delim.empty())
        pending.push_back({std::move(delim), strip_tabs});
      i = pos - 1;
      at_word_start = pos < line.size() && is_shell_word_boundary(line[pos]);
      continue;
    }
    at_word_start = is_shell_word_boundary(c);
  }
}

bool match_heredoc_end(std::string_view line, const HeredocSpec &spec) {
  if (line.ends_with('\r'))
    line.remove_suffix(1);
  if (spec.strip_tabs) {
    while (line.starts_with('\t'))
      line.remove_prefix(1);
  }
  return line == spec.delimiter;
}

// Returns the queue of here-documents that the lines so far leave open.
std::vector<HeredocSpec> open_heredocs(std::string_view body) {
  std::vector<HeredocSpec> pending;
  size_t head = 0;
  while (!body.empty()) {
    const auto end = body.find('\n');
    auto line = body.substr(0, end);
    body = end == std::string_view::npos ? std::string_view{}
                                         : body.substr(end + 1);
    if (head < pending.size()) {
      if (match_heredoc_end(line, pending[head]))
        ++head;
      continue;
    }
    append_line_heredocs(line, pending);
  }
  if (head > 0)
    pending.erase(pending.begin(), pending.begin() + static_cast<ptrdiff_t>(head));
  return pending;
}

// A fence inside a here-document is file content when every open here-document
// is closed later in the same block before the block's matching closing fence.
// Otherwise the fence ends the action as usual.
bool fence_is_content(std::string_view body, std::string_view rest,
                      char fence_ch = '`', size_t min_len = 3) {
  auto pending = open_heredocs(body);
  size_t head = 0;
  bool saw_inner_opening = false;
  while (!pending.empty() && !rest.empty()) {
    const auto end = rest.find('\n');
    auto line = rest.substr(0, end);
    rest = end == std::string_view::npos ? std::string_view{}
                                         : rest.substr(end + 1);
    if (line.ends_with('\r'))
      line.remove_suffix(1);
    if (head >= pending.size()) {
      if (is_closing_fence(line, fence_ch, min_len))
        return true;
      if (match_opening_fence(line).kind != FenceKind::none)
        return false;
      continue;
    }
    if (match_heredoc_end(line, pending[head])) {
      ++head;
      saw_inner_opening = false;
      continue;
    }
    if (match_opening_fence(line).kind != FenceKind::none) {
      saw_inner_opening = true;
      continue;
    }
    if (saw_inner_opening) {
      // Distinguish a separate unclosed-heredoc action whose body re-opens the
      // same delimiter from a literal action fence embedded inside one closed
      // heredoc.
      std::vector<HeredocSpec> nested;
      append_line_heredocs(line, nested);
      for (const auto &h : nested) {
        if (h.delimiter == pending[head].delimiter)
          return false;
      }
    }
  }
  return false;
}

std::string read_string_field(const Json &config, const char *key) {
  if (!config.is_object() || !config.contains(key) || config[key].is_null())
    return {};
  if (!config[key].is_string())
    throw std::invalid_argument(std::string(key) + " must be a string");
  return config[key].get<std::string>();
}

size_t utf8_prefix_len(std::string_view s, size_t max_bytes) {
  if (max_bytes >= s.size())
    return s.size();
  size_t end = max_bytes;
  while (end > 0 && (static_cast<unsigned char>(s[end]) & 0xC0) == 0x80)
    --end;
  return end;
}

size_t utf8_suffix_start(std::string_view s, size_t max_bytes) {
  if (max_bytes >= s.size())
    return 0;
  size_t start = s.size() - max_bytes;
  while (start < s.size() &&
         (static_cast<unsigned char>(s[start]) & 0xC0) == 0x80)
    ++start;
  return start;
}

std::string make_call_id(uint64_t step_index, size_t idx) {
  return "txt_" + std::to_string(step_index) + "_" + std::to_string(idx);
}

std::string field_as_text(const Json &val) {
  return val.is_string() ? val.get<std::string>() : dump(val);
}

std::shared_ptr<const std::regex>
compile_action_regex(const std::string &pattern) {
  if (pattern.find('\0') != std::string::npos)
    throw std::invalid_argument("action_regex contains NUL byte");
  if (pattern.size() > kMaxActionRegexLen)
    throw std::invalid_argument(
        "action_regex exceeds maximum length of 512 bytes");
  if (const std::string unsafe = check_safe_regex(pattern); !unsafe.empty())
    throw std::invalid_argument("Unsafe action_regex: " + unsafe);
  static std::mutex cache_mutex;
  static std::unordered_map<std::string, std::shared_ptr<const std::regex>>
      cache;
  {
    std::lock_guard<std::mutex> guard(cache_mutex);
    if (auto it = cache.find(pattern); it != cache.end())
      return it->second;
  }
  std::shared_ptr<const std::regex> compiled;
  try {
    compiled =
        std::make_shared<const std::regex>(pattern, std::regex::ECMAScript);
  } catch (const std::regex_error &e) {
    throw std::invalid_argument(std::string("Invalid action_regex: ") +
                                e.what());
  }
  std::lock_guard<std::mutex> guard(cache_mutex);
  if (auto it = cache.find(pattern); it != cache.end())
    return it->second;
  if (cache.size() >= kMaxActionRegexCache)
    cache.clear();
  cache.emplace(pattern, compiled);
  return compiled;
}

// libstdc++ recurses once or more per matched character, so a pattern such as
// [\s\S]*? over a long reply exceeds the ordinary stack and kills the process.
// Run the bounded match on a reserved stack. Untouched pages cost nothing.
void with_regex_stack(const std::function<void()> &match) {
  struct Task {
    const std::function<void()> &run;
    std::exception_ptr error;
  } task{match, nullptr};
  pthread_attr_t attr;
  pthread_attr_init(&attr);
  pthread_attr_setstacksize(&attr, kRegexStackBytes);
  pthread_t thread;
  const int rc = pthread_create(
      &thread, &attr,
      [](void *arg) -> void * {
        auto &t = *static_cast<Task *>(arg);
        try {
          t.run();
        } catch (...) {
          t.error = std::current_exception();
        }
        return nullptr;
      },
      &task);
  pthread_attr_destroy(&attr);
  if (rc)
    throw std::runtime_error("Cannot reserve memory to match action_regex");
  pthread_join(thread, nullptr);
  if (task.error)
    std::rethrow_exception(task.error);
}

std::string extract_observation_body(const Json &tool_result) {
  if (!tool_result.is_object())
    return field_as_text(tool_result);

  auto append_stream = [](std::string &out, const Json &obj, const char *key) {
    auto it = obj.find(key);
    if (it == obj.end() || it->is_null())
      return false;
    std::string text = field_as_text(*it);
    if (!text.empty()) {
      if (!out.empty() && out.back() != '\n')
        out += '\n';
      out += text;
    }
    return true;
  };

  std::string body;
  bool has_stream = false;
  has_stream |= append_stream(body, tool_result, "stdout");
  has_stream |= append_stream(body, tool_result, "stderr");
  if (!body.empty())
    return body;

  bool has_short_stream = false;
  has_short_stream |= append_stream(body, tool_result, "out");
  has_short_stream |= append_stream(body, tool_result, "err");
  if (!body.empty())
    return body;

  if (auto it = tool_result.find("output");
      it != tool_result.end() && !it->is_null()) {
    std::string out_text = field_as_text(*it);
    if (!out_text.empty() || (!has_stream && !has_short_stream))
      return out_text;
  }

  if (has_stream || has_short_stream)
    return body;

  Json rest = Json::object();
  for (auto it = tool_result.begin(); it != tool_result.end(); ++it) {
    const std::string &k = it.key();
    if (k == "code" || k == "error" || k == "termination")
      continue;
    rest[k] = it.value();
  }
  return rest.empty() ? std::string{} : dump(rest);
}
} // namespace

ActionMode parse_action_mode(const std::string &s) {
  std::string mode = trim(s);
  if (mode.empty() || mode == "tools")
    return ActionMode::tools;
  if (mode == "text")
    return ActionMode::text;
  if (mode == "auto")
    return ActionMode::auto_mode;
  throw std::invalid_argument("Invalid action mode '" + redact(s) +
                              "': expected tools, text, or auto");
}

std::string action_mode_name(ActionMode mode) {
  switch (mode) {
  case ActionMode::tools:
    return "tools";
  case ActionMode::text:
    return "text";
  case ActionMode::auto_mode:
    return "auto";
  }
  throw std::invalid_argument("Unknown ActionMode value");
}

bool use_text_actions(const Json &config, bool model_supports_tools) {
  ActionMode mode = parse_action_mode(read_string_field(config, "action_mode"));
  return mode == ActionMode::text ||
         (mode == ActionMode::auto_mode && !model_supports_tools);
}

void validate_action_regex(const std::string &pattern) {
  if (pattern.empty())
    return;
  (void)compile_action_regex(pattern);
}

std::string text_action_instructions(const Json &config) {
  (void)config;
  std::string out =
      "Respond with brief reasoning followed by EXACTLY ONE fenced action "
      "block:\n\n"
      "```mswea_bash_command\n<shell command>\n```\n\n"
      "or, to invoke a Makorin tool:\n\n"
      "```makorin_action\n{\"name\": \"<tool>\", \"args\": {...}}\n```\n\n"
      "Rules:\n"
      "- Emit exactly one action block per response.\n"
      "- Directory and environment changes do not persist across subshells; "
      "chain related steps with && or pass explicit paths.\n"
      "- To finish a bash task, run `echo "
      "COMPLETE_TASK_AND_SUBMIT_FINAL_OUTPUT` alone on its own step (optionally "
      "followed by final output lines), or return a final text response if "
      "configured.\n";

  struct utsname u{};
  if (uname(&u) == 0) {
    out += "System: ";
    out += u.sysname;
    out += ' ';
    out += u.release;
    out += ' ';
    out += u.machine;
    out += '\n';
  }
  return out;
}

TextActionParseResult parse_text_actions(const std::string &content,
                                         const Json &config,
                                         const std::string &finish_reason,
                                         uint64_t step_index) {
  TextActionParseResult result;
  const bool truncated =
      finish_reason == "length" || finish_reason == "max_output_tokens";
  std::string block_error;

  std::string pattern = read_string_field(config, "action_regex");
  if (!pattern.empty()) {
    std::shared_ptr<const std::regex> re = compile_action_regex(pattern);
    const size_t bounded_len = utf8_prefix_len(content, kMaxRegexInputBytes);
    std::string_view bounded(content.data(), bounded_len);
    try {
      with_regex_stack([&] {
        const bool use_group1 = re->mark_count() >= 1;
        const char *begin = bounded.data();
        const char *end = begin + bounded.size();
        for (std::cregex_iterator it(begin, end, *re), finish; it != finish;
             ++it) {
          const auto &m = *it;
          std::string raw =
              (use_group1 && m[1].matched) ? m.str(1) : m.str(0);
          std::string cmd = trim(std::move(raw));
          ++result.actions_found;
          if (cmd.empty()) {
            block_error = "Empty shell command matched by action_regex.";
            continue;
          }
          result.calls.push_back(
              Json{{"name", "shell"},
                   {"id", make_call_id(step_index, result.calls.size())},
                   {"args",
                    {{"command", std::move(cmd)}, {"submitted", true}}}});
        }
      });
    } catch (const std::exception &e) {
      result.calls.clear();
      result.format_error =
          std::string("action_regex execution failed: ") + e.what();
      return result;
    }
  } else {
    OpenFence open_fence;
    FenceSpec other_fence;
    std::string body;

    auto finalize_block = [&]() {
      ++result.actions_found;
      if (open_fence.kind == FenceKind::bash) {
        std::string cmd = trim(std::move(body));
        if (cmd.empty()) {
          block_error = "Empty shell command in fenced action block.";
        } else {
          result.calls.push_back(
              Json{{"name", "shell"},
                   {"id", make_call_id(step_index, result.calls.size())},
                   {"args",
                    {{"command", std::move(cmd)}, {"submitted", true}}}});
        }
      } else if (open_fence.kind == FenceKind::action) {
        Json parsed = Json::parse(body, nullptr, false);
        if (parsed.is_discarded() || !parsed.is_object()) {
          block_error = "Malformed JSON object in makorin_action block.";
        } else if (!parsed.contains("name") || !parsed["name"].is_string()) {
          block_error =
              "makorin_action requires a non-empty string \"name\" field.";
        } else {
          std::string name = trim(parsed["name"].get<std::string>());
          if (name.empty()) {
            block_error =
                "makorin_action requires a non-empty string \"name\" field.";
          } else {
            Json args = Json::object();
            if (parsed.contains("args")) {
              if (!parsed["args"].is_object()) {
                block_error =
                    "makorin_action \"args\" field must be a JSON object.";
              } else {
                args = std::move(parsed["args"]);
              }
            }
            if (block_error.empty()) {
              result.calls.push_back(
                  Json{{"name", std::move(name)},
                       {"id", make_call_id(step_index, result.calls.size())},
                       {"args", std::move(args)}});
            }
          }
        }
      }
      body.clear();
      open_fence = {};
    };

    size_t pos = 0;
    while (pos <= content.size()) {
      size_t nl = content.find('\n', pos);
      std::string_view line = nl == std::string::npos
                                  ? std::string_view(content).substr(pos)
                                  : std::string_view(content).substr(pos, nl - pos);
      if (!line.empty() && line.back() == '\r')
        line.remove_suffix(1);

      if (open_fence.kind != FenceKind::none) {
        if (is_closing_fence(line, open_fence.ch, open_fence.len) &&
            !(open_fence.kind == FenceKind::bash && nl != std::string::npos &&
              fence_is_content(body, std::string_view(content).substr(nl + 1),
                               open_fence.ch, open_fence.len))) {
          finalize_block();
        } else {
          if (!body.empty())
            body += '\n';
          body.append(line);
        }
      } else if (other_fence.len > 0) {
        if (is_closing_fence(line, other_fence.ch, other_fence.len))
          other_fence = {};
      } else {
        OpenFence opening = match_opening_fence(line);
        if (opening.kind != FenceKind::none) {
          open_fence = opening;
          body.clear();
        } else if (FenceSpec fence = generic_fence(line); fence.len >= 3) {
          other_fence = fence;
        }
      }

      if (nl == std::string::npos)
        break;
      pos = nl + 1;
    }
  }

  if (result.actions_found == 1 && block_error.empty() &&
      result.calls.size() == 1) {
    result.ok = true;
    return result;
  }

  result.calls.clear();
  if (result.actions_found != 1 && truncated) {
    result.format_error =
        "Your previous response reached the output token limit (finish_reason=" +
        finish_reason +
        ") before producing a complete action. Respond more concisely and end "
        "with exactly one fenced action block.";
    return result;
  }

  if (result.actions_found != 1) {
    result.format_error = "Expected exactly 1 action block, found " +
                          std::to_string(result.actions_found) + ". ";
    if (!block_error.empty()) {
      result.format_error += block_error;
      result.format_error += ' ';
    }
    result.format_error += kFormatReminder;
    return result;
  }

  result.format_error = block_error + "\n" + std::string(kFormatReminder);
  return result;
}

std::optional<std::string> check_text_submission(const Json &shell_result) {
  if (!shell_result.is_object())
    return std::nullopt;
  auto code_it = shell_result.find("code");
  if (code_it == shell_result.end() || !code_it->is_number_integer() ||
      *code_it != 0)
    return std::nullopt;
  auto out_it = shell_result.find("stdout");
  if (out_it == shell_result.end() || !out_it->is_string())
    return std::nullopt;

  const std::string &stdout_text = out_it->get_ref<const std::string &>();
  size_t pos = stdout_text.find_first_not_of(" \t\r\n");
  if (pos == std::string::npos)
    return std::nullopt;

  size_t nl = stdout_text.find('\n', pos);
  std::string_view first_line =
      nl == std::string::npos
          ? std::string_view(stdout_text).substr(pos)
          : std::string_view(stdout_text).substr(pos, nl - pos);
  if (!first_line.empty() && first_line.back() == '\r')
    first_line.remove_suffix(1);
  if (first_line != kSubmitMarker)
    return std::nullopt;

  if (nl == std::string::npos)
    return std::string{};
  return stdout_text.substr(nl + 1);
}

// max_chars bounds the redacted observation body in UTF-8 bytes, truncating
// cleanly on codepoint boundaries via utf8_prefix_len / utf8_suffix_start.
std::string format_text_observation(const Json &tool_result, size_t max_chars) {
  std::string out;

  if (tool_result.is_object()) {
    if (auto it = tool_result.find("code");
        it != tool_result.end() && !it->is_null()) {
      out += "<returncode>";
      out += field_as_text(*it);
      out += "</returncode>\n";
    }

    std::string exc;
    for (const char *key : {"error", "termination"}) {
      auto it = tool_result.find(key);
      if (it == tool_result.end() || it->is_null())
        continue;
      std::string text = field_as_text(*it);
      if (!text.empty()) {
        if (!exc.empty())
          exc += '\n';
        exc += text;
      }
    }
    if (!exc.empty()) {
      out += "<exception>";
      out += redact(std::move(exc));
      out += "</exception>\n";
    }
  }

  std::string body = redact(extract_observation_body(tool_result));
  if (body.size() <= max_chars) {
    out += "<output>\n";
    out += body;
    out += "\n</output>";
    return out;
  }

  size_t half = max_chars / 2;
  size_t head_len = utf8_prefix_len(body, half);
  size_t tail_start = utf8_suffix_start(body, half);
  if (tail_start < head_len)
    tail_start = head_len;
  size_t elided = tail_start - head_len;

  out += "<warning>Output exceeded " + std::to_string(max_chars) +
         " chars and was truncated. Use head, tail, sed, or grep to inspect "
         "specific sections.</warning>\n";
  out += "<output_head>\n";
  out.append(body.data(), head_len);
  out += "\n</output_head>\n";
  out += "<elided_chars>" + std::to_string(elided) + "</elided_chars>\n";
  out += "<output_tail>\n";
  out.append(body.data() + tail_start, body.size() - tail_start);
  out += "\n</output_tail>";
  return out;
}
} // namespace mk
