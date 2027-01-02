#include "trust.hpp"
#include "raii.hpp"
#include "runtime.hpp"
#include <cerrno>
#include <cstdint>
#include <fcntl.h>
#include <stdexcept>
#include <sys/stat.h>
#include <unistd.h>
#include <unordered_set>

namespace mk {
namespace {

constexpr size_t kMaxProjectMcpBytes = 1024 * 1024;
constexpr size_t kMaxGrantBytes = 1024;
constexpr char kHex[] = "0123456789abcdef";

constexpr bool is_ascii_ctrl(char c) noexcept {
  const auto uc = static_cast<unsigned char>(c);
  return uc < 0x20u || uc == 0x7Fu;
}

void append_hex(std::string &out, uint32_t value, int digits) {
  for (int shift = (digits - 1) * 4; shift >= 0; shift -= 4)
    out.push_back(kHex[(value >> shift) & 0x0fu]);
}

void append_codepoint(std::string &out, uint32_t cp) {
  if (cp < 0x100u) {
    out += "\\x";
    append_hex(out, cp, 2);
  } else if (cp <= 0xFFFFu) {
    out += "\\u";
    append_hex(out, cp, 4);
  } else {
    out += "\\U";
    append_hex(out, cp, 8);
  }
}

bool decode_utf8(std::string_view s, size_t pos, uint32_t &cp,
                 size_t &consumed) noexcept {
  const auto b0 = static_cast<unsigned char>(s[pos]);
  size_t need = 0;
  uint32_t val = 0;
  if (b0 >= 0xC2u && b0 <= 0xDFu) {
    need = 2;
    val = b0 & 0x1Fu;
  } else if (b0 >= 0xE0u && b0 <= 0xEFu) {
    need = 3;
    val = b0 & 0x0Fu;
  } else if (b0 >= 0xF0u && b0 <= 0xF4u) {
    need = 4;
    val = b0 & 0x07u;
  } else {
    return false;
  }
  if (pos + need > s.size())
    return false;
  for (size_t k = 1; k < need; ++k) {
    const auto bk = static_cast<unsigned char>(s[pos + k]);
    if ((bk & 0xC0u) != 0x80u)
      return false;
    val = (val << 6) | (bk & 0x3Fu);
  }
  if ((need == 3 && val < 0x800u) || (need == 4 && val < 0x10000u) ||
      (val >= 0xD800u && val <= 0xDFFFu) || val > 0x10FFFFu)
    return false;
  cp = val;
  consumed = need;
  return true;
}

std::string collapse_blank_lines(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  size_t i = 0;
  const size_t n = text.size();
  while (i < n) {
    if (text[i] != '\n') {
      out.push_back(text[i++]);
      continue;
    }
    size_t j = i + 1;
    size_t nl_count = 1;
    size_t last_nl_end = i + 1;
    while (j < n) {
      size_t k = j;
      while (k < n && (text[k] == ' ' || text[k] == '\t'))
        ++k;
      if (k < n && text[k] == '\n') {
        ++nl_count;
        last_nl_end = k + 1;
        j = k + 1;
      } else {
        break;
      }
    }
    if (nl_count >= 3) {
      out.push_back('\n');
      out.push_back('[');
      out += std::to_string(nl_count - 1);
      out += " blank lines]\n";
      i = last_nl_end;
    } else {
      out.append(text, i, last_nl_end - i);
      i = last_nl_end;
    }
  }
  return out;
}

bool tokenize_simple_command(std::string_view src,
                             std::vector<std::string> &tokens) {
  tokens.clear();
  std::string tok;
  bool in_tok = false;
  bool single_q = false;
  bool double_q = false;

  auto flush = [&] {
    if (in_tok) {
      tokens.push_back(std::move(tok));
      tok.clear();
      in_tok = false;
    }
  };

  for (size_t i = 0; i < src.size(); ++i) {
    const char c = src[i];
    if (is_ascii_ctrl(c))
      return false;
    if (single_q) {
      if (c == '\'') {
        single_q = false;
      } else {
        tok.push_back(c);
        in_tok = true;
      }
      continue;
    }
    if (double_q) {
      if (c == '"') {
        double_q = false;
      } else if (c == '\\') {
        if (i + 1 >= src.size())
          return false;
        const char next = src[++i];
        if (is_ascii_ctrl(next))
          return false;
        if (next == '"' || next == '\\' || next == '$' || next == '`') {
          tok.push_back(next);
        } else {
          tok.push_back('\\');
          tok.push_back(next);
        }
        in_tok = true;
      } else if (c == '$' || c == '`') {
        // Reject command substitution and unescaped '$' inside double quotes.
        return false;
      } else {
        tok.push_back(c);
        in_tok = true;
      }
      continue;
    }
    // Unquoted state
    if (c == '\'') {
      single_q = true;
      in_tok = true;
    } else if (c == '"') {
      double_q = true;
      in_tok = true;
    } else if (c == '\\') {
      if (i + 1 >= src.size())
        return false;
      const char next = src[++i];
      if (is_ascii_ctrl(next))
        return false;
      tok.push_back(next);
      in_tok = true;
    } else if (c == ';' || c == '|' || c == '&' || c == '$' || c == '`' ||
               c == '<' || c == '>' || c == '(' || c == ')' || c == '{' ||
               c == '}' || c == '*' || c == '?' || c == '[' || c == ']' ||
               c == '~') {
      return false;
    } else if (c == ' ') {
      flush();
    } else {
      tok.push_back(c);
      in_tok = true;
    }
  }
  if (single_q || double_q)
    return false;
  flush();
  return !tokens.empty();
}

bool tool_prefix_matches(std::string_view tool,
                         std::string_view prefix) noexcept {
  if (!tool.starts_with(prefix))
    return false;
  if (tool.size() == prefix.size())
    return true;
  // Require an explicit trailing delimiter for prefix wildcards so
  // "read" never authorizes "read_secrets".
  const char last = prefix.back();
  return last == '_' || last == '-';
}

bool frozen_key_belongs_to_server(std::string_view key,
                                  std::string_view prefix) noexcept {
  if (!key.starts_with(prefix))
    return false;
  // Prevent server "a" from claiming keys belonging to server "a::b".
  return key.substr(prefix.size()).find("::") == std::string_view::npos;
}

bool read_fd_regular(int fd, size_t max_bytes, std::string &out,
                     std::string &err_msg) {
  out.clear();
  err_msg.clear();
  struct stat st {};
  if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
    err_msg = "not a regular file";
    return false;
  }
  if (st.st_size < 0 || static_cast<uint64_t>(st.st_size) > max_bytes) {
    err_msg = "file exceeds size limit";
    return false;
  }
  out.reserve(static_cast<size_t>(st.st_size));
  char buf[8192];
  for (;;) {
    const ssize_t n = read(fd, buf, sizeof(buf));
    if (n < 0 && errno == EINTR)
      continue;
    if (n < 0) {
      err_msg = "read failed";
      out.clear();
      return false;
    }
    if (n == 0)
      break;
    if (out.size() + static_cast<size_t>(n) > max_bytes) {
      err_msg = "file exceeds size limit";
      out.clear();
      return false;
    }
    out.append(buf, static_cast<size_t>(n));
  }
  return true;
}

bool read_regular_nofollow(const fs::path &p, size_t max_bytes,
                           std::string &out, std::string &err_msg) {
  out.clear();
  err_msg.clear();
  const int fd =
      open(p.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
  if (fd < 0) {
    err_msg = errno == ELOOP ? "symlink not allowed" : "cannot open file";
    return false;
  }
  UniqueFd guard(fd);
  return read_fd_regular(guard.get(), max_bytes, out, err_msg);
}

} // namespace

std::string printable_approval(const std::string &text, bool keep_lines) {
  const std::string input = keep_lines ? collapse_blank_lines(text) : text;
  const size_t space_threshold = keep_lines ? 16 : 3;
  std::string out;
  out.reserve(input.size());
  const size_t n = input.size();
  for (size_t i = 0; i < n;) {
    const char c = input[i];
    const auto uc = static_cast<unsigned char>(c);
    if (c == ' ') {
      size_t j = i;
      while (j < n && input[j] == ' ')
        ++j;
      const size_t run = j - i;
      if (run >= space_threshold) {
        out.push_back('[');
        out += std::to_string(run);
        out += " spaces]";
      } else {
        out.append(run, ' ');
      }
      i = j;
    } else if (c == '\n') {
      if (keep_lines)
        out.push_back('\n');
      else
        out += "\\n";
      ++i;
    } else if (c == '\r') {
      out += "\\r";
      ++i;
    } else if (c == '\t') {
      out += "\\t";
      ++i;
    } else if (c == '\\') {
      out += "\\\\";
      ++i;
    } else if (uc >= 0x20u && uc <= 0x7Eu) {
      out.push_back(c);
      ++i;
    } else if (uc < 0x80u) {
      append_codepoint(out, uc);
      ++i;
    } else {
      uint32_t cp = 0;
      size_t consumed = 0;
      if (decode_utf8(input, i, cp, consumed)) {
        append_codepoint(out, cp);
        i += consumed;
      } else {
        append_codepoint(out, uc);
        ++i;
      }
    }
  }
  return out;
}

bool allow_matches_command(const std::vector<std::string> &allows,
                           const std::string &command) {
  std::vector<std::string> cmd_tokens;
  if (!tokenize_simple_command(command, cmd_tokens))
    return false;
  for (const auto &prefix : allows) {
    if (prefix.empty() || prefix.starts_with("mcp__"))
      continue;
    std::vector<std::string> prefix_tokens;
    if (!tokenize_simple_command(prefix, prefix_tokens))
      continue;
    if (cmd_tokens.size() < prefix_tokens.size())
      continue;
    bool match = true;
    for (size_t i = 0; i < prefix_tokens.size(); ++i) {
      if (cmd_tokens[i] != prefix_tokens[i]) {
        match = false;
        break;
      }
    }
    if (match)
      return true;
  }
  return false;
}

bool allow_matches_mcp(const std::vector<std::string> &allows,
                       const std::string &server, const std::string &tool) {
  for (const auto &prefix : allows) {
    if (prefix.empty())
      continue;
    const std::string_view pv = prefix;
    if (pv.starts_with("mcp__")) {
      const std::string_view rest = pv.substr(5);
      const size_t sep = rest.find("__");
      if (sep == std::string_view::npos || sep == 0)
        continue;
      const std::string_view rule_server = rest.substr(0, sep);
      const std::string_view rule_tool = rest.substr(sep + 2);
      if (rule_server != server)
        continue;
      if (rule_tool.empty() || tool_prefix_matches(tool, rule_tool))
        return true;
    } else if (const size_t colon_pos = pv.find(':');
               colon_pos != std::string_view::npos && colon_pos > 0) {
      const std::string_view rule_server = pv.substr(0, colon_pos);
      const std::string_view rule_tool = pv.substr(colon_pos + 1);
      if (rule_server != server)
        continue;
      if (rule_tool.empty() || rule_tool == "*" ||
          tool_prefix_matches(tool, rule_tool))
        return true;
    }
  }
  return false;
}

ProjectMcpResult load_project_mcp(const fs::path &root, const fs::path &state,
                                  const ProjectMcpApprover &approver) {
  ProjectMcpResult result;
  std::error_code ec;
  const fs::path canonical_root = fs::canonical(root, ec);
  if (ec || canonical_root.empty()) {
    result.warnings.push_back("Skipped project MCP config in " +
                              printable_approval(root.string()) +
                              ": cannot resolve workspace root");
    return result;
  }

  const int root_fd =
      open(canonical_root.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (root_fd < 0) {
    result.warnings.push_back("Skipped project MCP config in " +
                              printable_approval(canonical_root.string()) +
                              ": cannot open workspace root");
    return result;
  }
  UniqueFd root_guard(root_fd);

  fs::path candidate;
  UniqueFd file_guard;
  for (const char *name : {"mcp.json", ".mcp.json"}) {
    const int fd =
        openat(root_fd, name, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0 && errno == ENOENT)
      continue;
    candidate = canonical_root / name;
    if (fd < 0) {
      result.path = candidate;
      result.warnings.push_back(
          "Skipped project MCP config " +
          printable_approval(candidate.string()) + ": " +
          (errno == ELOOP ? "symlink not allowed" : "cannot open file"));
      return result;
    }
    file_guard.reset(fd);
    break;
  }
  if (candidate.empty())
    return result;

  result.path = candidate;
  std::string raw_bytes;
  std::string read_err;
  if (!read_fd_regular(file_guard.get(), kMaxProjectMcpBytes, raw_bytes,
                       read_err)) {
    result.warnings.push_back("Skipped project MCP config " +
                              printable_approval(candidate.string()) + ": " +
                              read_err);
    return result;
  }

  Json parsed = Json::parse(raw_bytes, nullptr, false);
  if (parsed.is_discarded() || !parsed.is_object()) {
    result.warnings.push_back("Skipped project MCP config " +
                              printable_approval(candidate.string()) +
                              ": invalid JSON object");
    return result;
  }
  if (!parsed.contains("mcpServers") || !parsed["mcpServers"].is_object()) {
    result.warnings.push_back("Skipped project MCP config " +
                              printable_approval(candidate.string()) +
                              ": mcpServers must be an object");
    return result;
  }

  Json stdio_servers = Json::object();
  for (const auto &[name, entry] : parsed["mcpServers"].items()) {
    if (!entry.is_object()) {
      result.warnings.push_back("Skipped MCP server '" +
                                printable_approval(name) +
                                "': entry must be an object");
      continue;
    }
    if (!entry.contains("command") || !entry["command"].is_string() ||
        entry["command"].get_ref<const std::string &>().empty()) {
      result.warnings.push_back("Skipped MCP server '" +
                                printable_approval(name) +
                                "': missing valid stdio command string");
      continue;
    }
    if (entry.contains("args")) {
      bool valid_args = entry["args"].is_array();
      if (valid_args) {
        for (const auto &arg : entry["args"]) {
          if (!arg.is_string()) {
            valid_args = false;
            break;
          }
        }
      }
      if (!valid_args) {
        result.warnings.push_back("Skipped MCP server '" +
                                  printable_approval(name) +
                                  "': args must be an array of strings");
        continue;
      }
    }
    if (entry.contains("env")) {
      bool valid_env = entry["env"].is_object();
      if (valid_env) {
        for (const auto &[k, v] : entry["env"].items()) {
          (void)k;
          if (!v.is_string()) {
            valid_env = false;
            break;
          }
        }
      }
      if (!valid_env) {
        result.warnings.push_back("Skipped MCP server '" +
                                  printable_approval(name) +
                                  "': env must be an object of strings");
        continue;
      }
    }
    // Approval covers what the prompt shows. Keys such as read_tools,
    // read_actions and pass_env waive review or hand over credentials, so only
    // the owner's own configuration may set them.
    Json server = Json::object();
    std::string dropped;
    for (const auto &[key, value] : entry.items()) {
      if (key == "command" || key == "args" || key == "env" ||
          (key == "timeout_sec" && value.is_number_integer()) ||
          (key == "auto_retrieval" && value == false))
        server[key] = value;
      else if (key != "type")
        dropped += (dropped.empty() ? "" : ", ") + printable_approval(key);
    }
    if (!dropped.empty())
      result.warnings.push_back("Ignored owner-only keys in MCP server '" +
                                printable_approval(name) + "': " + dropped);
    stdio_servers[name] = std::move(server);
  }

  if (stdio_servers.empty())
    return result;

  const std::string path_hash = sha256_hex(candidate.string());
  const std::string digest = sha256_hex(raw_bytes);
  if (path_hash.empty() || digest.empty()) {
    result.warnings.push_back("Skipped project MCP config " +
                              printable_approval(candidate.string()) +
                              ": failed to hash config");
    return result;
  }

  const fs::path grant_dir = state / "mcp-trust";
  const fs::path grant_path = grant_dir / path_hash;

  std::string grant_bytes;
  std::string grant_err;
  if (read_regular_nofollow(grant_path, kMaxGrantBytes, grant_bytes,
                            grant_err)) {
    if (trim(grant_bytes) == digest) {
      result.servers = std::move(stdio_servers);
      result.loaded = true;
      result.approved = true;
      return result;
    }
  }

  if (!approver || !approver(candidate, stdio_servers)) {
    result.warnings.push_back(
        "Skipped project MCP servers in " +
        printable_approval(candidate.string()) +
        ": not approved; run interactively to review and approve them.");
    return result;
  }

  try {
    private_dir(grant_dir);
    save(grant_path, digest + "\n", true);
  } catch (const std::exception &e) {
    result.warnings.push_back("Failed to persist MCP trust grant for " +
                              printable_approval(candidate.string()) + ": " +
                              e.what());
    return result;
  }

  result.servers = std::move(stdio_servers);
  result.loaded = true;
  result.approved = true;
  return result;
}

std::string format_project_mcp_prompt(const fs::path &path,
                                      const Json &servers) {
  std::string out =
      "Project MCP servers in " + printable_approval(path.string()) + ":\n";
  if (!servers.is_object())
    return out;
  for (const auto &[name, entry] : servers.items()) {
    out += "  - " + printable_approval(name) + ": ";
    if (entry.is_object() && entry.contains("command") &&
        entry["command"].is_string()) {
      out += printable_approval(entry["command"].get_ref<const std::string &>());
      if (entry.contains("args") && entry["args"].is_array()) {
        for (const auto &arg : entry["args"]) {
          if (arg.is_string()) {
            out.push_back(' ');
            out += printable_approval(arg.get_ref<const std::string &>());
          }
        }
      }
      if (entry.contains("env") && entry["env"].is_object() &&
          !entry["env"].empty()) {
        out += " [env:";
        bool first = true;
        for (const auto &[k, v] : entry["env"].items()) {
          out += first ? " " : ", ";
          out += printable_approval(k);
          if (v.is_string()) {
            out.push_back('=');
            out += printable_approval(redact(v.get_ref<const std::string &>()));
          }
          first = false;
        }
        out.push_back(']');
      }
      if (entry.contains("timeout_sec") &&
          entry["timeout_sec"].is_number_integer()) {
        out += " [timeout: " +
               std::to_string(entry["timeout_sec"].get<int64_t>()) + "s]";
      }
    }
    out.push_back('\n');
  }
  return out;
}

std::string mcp_tool_digest(const Json &schema) {
  std::string digest =
      sha256_hex(schema.dump(-1, ' ', false, Json::error_handler_t::replace));
  if (digest.empty())
    throw std::runtime_error("failed to compute SHA-256 digest");
  return digest;
}

McpFrozenCheck check_frozen_mcp_tools(std::string_view server,
                                      const Json &listed_tools,
                                      const Json &existing_frozen) {
  McpFrozenCheck result;
  if (!listed_tools.is_array())
    return result;
  const std::string prefix = std::string(server) + "::";
  bool server_seen = false;
  if (existing_frozen.is_object()) {
    for (auto it = existing_frozen.begin(); it != existing_frozen.end(); ++it) {
      if (frozen_key_belongs_to_server(it.key(), prefix)) {
        server_seen = true;
        break;
      }
    }
  }
  std::unordered_set<std::string> seen_keys;
  for (const auto &tool : listed_tools) {
    if (!tool.is_object() || !tool.contains("name") ||
        !tool["name"].is_string())
      continue;
    const auto &tool_name = tool["name"].get_ref<const std::string &>();
    if (tool_name.empty())
      continue;
    const std::string key = prefix + tool_name;
    const std::string digest = mcp_tool_digest(tool);
    if (!server_seen) {
      result.initial[key] = digest;
    } else {
      seen_keys.insert(key);
      if (!existing_frozen.contains(key) || !existing_frozen[key].is_string() ||
          existing_frozen[key] != digest) {
        result.drifted.push_back(key);
      }
    }
  }
  if (!server_seen) {
    if (result.initial.empty())
      result.initial[prefix] = "";
  } else if (existing_frozen.is_object()) {
    for (auto it = existing_frozen.begin(); it != existing_frozen.end(); ++it) {
      if (frozen_key_belongs_to_server(it.key(), prefix) &&
          it.key().size() > prefix.size() && !seen_keys.contains(it.key())) {
        result.drifted.push_back(it.key());
      }
    }
  }
  return result;
}

} // namespace mk
