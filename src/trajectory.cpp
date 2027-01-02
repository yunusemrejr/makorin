#include "trajectory.hpp"
#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <iomanip>
#include <iostream>
#include <limits>
#include <poll.h>
#include <set>
#include <sstream>
#include <stdexcept>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>

namespace mk {
namespace {

constexpr size_t kMaxTrajectoryBytes = 64ULL << 20;
constexpr size_t kMaxSanitizeDepth = 64;
constexpr size_t kMaxPreviewChars = 96;

std::string normalize_key(std::string_view raw) {
  std::string key;
  key.reserve(raw.size() + 4);
  for (size_t i = 0; i < raw.size(); ++i) {
    const auto c = static_cast<unsigned char>(raw[i]);
    if (c == '-') {
      key.push_back('_');
      continue;
    }
    if (std::isupper(c) && !key.empty() && key.back() != '_') {
      const auto prev = static_cast<unsigned char>(raw[i - 1]);
      const bool next_lower =
          i + 1 < raw.size() &&
          std::islower(static_cast<unsigned char>(raw[i + 1]));
      if (std::islower(prev) || std::isdigit(prev) ||
          (std::isupper(prev) && next_lower)) {
        key.push_back('_');
      }
    }
    key.push_back(static_cast<char>(std::tolower(c)));
  }
  return key;
}

bool is_sensitive_key(std::string_view raw, bool include_internal) {
  const std::string key = normalize_key(raw);
  if (include_internal && key == "_session_inventory")
    return true;
  static const std::set<std::string> exact = {
      "api_key",        "apikey",         "x_api_key",
      "token",          "access_token",   "refresh_token",
      "id_token",       "auth_token",     "bearer_token",
      "api_token",      "session_token",  "csrf_token",
      "secret",         "secret_key",     "client_secret",
      "api_secret",     "password",       "passwd",
      "passphrase",     "authorization",  "proxy_authorization",
      "private_key",    "cookie",         "set_cookie",
      "credential",     "credentials"};
  if (exact.contains(key))
    return true;
  for (std::string_view suffix : {"_api_key", "_secret", "_password",
                                  "_passphrase", "_token", "_private_key"}) {
    if (key.size() > suffix.size() && key.ends_with(suffix))
      return true;
  }
  return false;
}

bool is_secret_config_key(std::string_view raw) {
  return is_sensitive_key(raw, true);
}

bool is_sensitive_message_key(std::string_view raw) {
  return is_sensitive_key(raw, false);
}

Json sanitize_config_recursive(const Json &value, size_t depth) {
  if (depth >= kMaxSanitizeDepth)
    return "[max depth]";
  if (value.is_string())
    return redact(value.get<std::string>());
  if (value.is_array()) {
    Json out = Json::array();
    for (const auto &item : value)
      out.push_back(sanitize_config_recursive(item, depth + 1));
    return out;
  }
  if (value.is_object()) {
    Json out = Json::object();
    for (auto it = value.begin(); it != value.end(); ++it) {
      if (is_secret_config_key(it.key()))
        continue;
      out[it.key()] = sanitize_config_recursive(it.value(), depth + 1);
    }
    return out;
  }
  return value;
}

void redact_messages_inplace(Json &value, size_t depth = 0) {
  if (depth >= kMaxSanitizeDepth)
    return;
  if (value.is_string()) {
    value = redact(value.get<std::string>());
  } else if (value.is_array()) {
    for (auto &item : value)
      redact_messages_inplace(item, depth + 1);
  } else if (value.is_object()) {
    for (auto it = value.begin(); it != value.end(); ++it) {
      if (is_sensitive_message_key(it.key()))
        it.value() = "[redacted]";
      else
        redact_messages_inplace(it.value(), depth + 1);
    }
  }
}

double stat_double(const Json &stats, const char *key) {
  auto it = stats.find(key);
  if (it == stats.end() || !it->is_number())
    return 0.0;
  double v = it->get<double>();
  return std::isfinite(v) && v >= 0.0 ? v : 0.0;
}

long long stat_count(const Json &stats, const char *key) {
  double v = stat_double(stats, key);
  const double max_ll =
      static_cast<double>(std::numeric_limits<long long>::max());
  if (v >= max_ll)
    return std::numeric_limits<long long>::max();
  return static_cast<long long>(std::llround(v));
}

bool starts_new_step(const Json &msg) {
  if (!msg.is_object())
    return false;
  if (msg.contains("role") && msg["role"].is_string() &&
      msg["role"].get<std::string>() == "assistant")
    return true;
  if (msg.contains("tool_calls") && msg["tool_calls"].is_array() &&
      !msg["tool_calls"].empty())
    return true;
  if (msg.contains("extra") && msg["extra"].is_object()) {
    const auto &extra = msg["extra"];
    if (extra.contains("actions") && extra["actions"].is_array() &&
        !extra["actions"].empty())
      return true;
  }
  return false;
}

std::string extract_blocks_text(const Json &blocks) {
  if (blocks.is_string())
    return blocks.get<std::string>();
  if (!blocks.is_array())
    return {};
  std::string out;
  auto append = [&](const std::string &piece) {
    if (piece.empty())
      return;
    if (!out.empty())
      out += '\n';
    out += piece;
  };
  for (const auto &block : blocks) {
    if (block.is_string()) {
      append(block.get<std::string>());
      continue;
    }
    if (!block.is_object())
      continue;
    const std::string type =
        block.contains("type") && block["type"].is_string()
            ? block["type"].get<std::string>()
            : "";
    if (block.contains("text") && block["text"].is_string()) {
      append(block["text"].get<std::string>());
    } else if (block.contains("output_text") &&
               block["output_text"].is_string()) {
      append(block["output_text"].get<std::string>());
    } else if (block.contains("content") &&
               (block["content"].is_string() || block["content"].is_array())) {
      append(extract_blocks_text(block["content"]));
    } else if (type == "image" || type == "image_url" ||
               type == "input_image") {
      append("[image]");
    }
  }
  return out;
}

std::string format_tool_calls(const Json &calls) {
  if (!calls.is_array() || calls.empty())
    return {};
  std::ostringstream out;
  for (size_t i = 0; i < calls.size(); ++i) {
    const auto &call = calls[i];
    if (i)
      out << '\n';
    if (!call.is_object()) {
      out << "[tool_call] " << dump(call);
      continue;
    }
    std::string name;
    std::string args;
    if (call.contains("function") && call["function"].is_object()) {
      const auto &fn = call["function"];
      if (fn.contains("name") && fn["name"].is_string())
        name = fn["name"].get<std::string>();
      if (fn.contains("arguments"))
        args = fn["arguments"].is_string() ? fn["arguments"].get<std::string>()
                                           : dump(fn["arguments"]);
    } else {
      if (call.contains("name") && call["name"].is_string())
        name = call["name"].get<std::string>();
      if (call.contains("arguments"))
        args = call["arguments"].is_string()
                   ? call["arguments"].get<std::string>()
                   : dump(call["arguments"]);
      else if (call.contains("args"))
        args = call["args"].is_string() ? call["args"].get<std::string>()
                                        : dump(call["args"]);
    }
    std::string id;
    if (call.contains("id") && call["id"].is_string())
      id = call["id"].get<std::string>();
    out << "[tool_call " << (name.empty() ? "?" : name);
    if (!id.empty())
      out << " (" << id << ")";
    out << "]";
    if (!args.empty())
      out << " " << args;
  }
  return out.str();
}

std::string extract_reasoning(const Json &msg) {
  if (!msg.is_object())
    return {};
  for (const char *key : {"reasoning_content", "reasoning"}) {
    auto it = msg.find(key);
    if (it == msg.end() || it->is_null())
      continue;
    if (it->is_string())
      return it->get<std::string>();
    if (it->is_array()) {
      std::string text = extract_blocks_text(*it);
      if (!text.empty())
        return text;
    }
    if (it->is_object()) {
      if (it->contains("content")) {
        std::string text = extract_blocks_text((*it)["content"]);
        if (!text.empty())
          return text;
      }
      if (it->contains("text") && (*it)["text"].is_string())
        return (*it)["text"].get<std::string>();
      return dump(*it);
    }
  }
  return {};
}

std::string single_line_preview(std::string s, size_t max_chars) {
  for (char &c : s)
    if (c == '\n' || c == '\r' || c == '\t')
      c = ' ';
  s = safe(trim(std::move(s)));
  if (s.size() <= max_chars)
    return s;
  size_t keep = max_chars;
  while (keep && (static_cast<unsigned char>(s[keep]) & 0xc0) == 0x80)
    --keep;
  s.resize(keep);
  s += "...";
  return s;
}

void truncate_utf8_inplace(std::string &s, size_t max_bytes) {
  if (s.size() <= max_bytes)
    return;
  size_t keep = max_bytes;
  while (keep && (static_cast<unsigned char>(s[keep]) & 0xc0) == 0x80)
    --keep;
  s.resize(keep);
}

std::vector<std::string> split_lines(const std::string &text) {
  std::vector<std::string> lines;
  size_t start = 0;
  while (start <= text.size()) {
    size_t nl = text.find('\n', start);
    if (nl == std::string::npos) {
      lines.push_back(text.substr(start));
      break;
    }
    lines.push_back(text.substr(start, nl - start));
    start = nl + 1;
  }
  if (lines.size() > 1 && lines.back().empty())
    lines.pop_back();
  return lines;
}

std::string uppercase(std::string s) {
  for (char &c : s)
    c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
  return s;
}

TrajectoryDoc load_jsonl_trajectory(const fs::path &path,
                                    const std::string &raw) {
  TrajectoryDoc doc;
  doc.name = path.filename().string();
  doc.path = path;

  Json checkpoint_messages = Json::array();
  bool has_checkpoint = false;
  Json post_checkpoint = Json::array();
  Json reconstructed = Json::array();
  auto record_msg = [&](Json msg) {
    if (has_checkpoint)
      post_checkpoint.push_back(std::move(msg));
    else
      reconstructed.push_back(std::move(msg));
  };
  Json stats = Json::object();
  std::string sid;
  std::string version;
  std::string exit_status;
  bool has_explicit_exit_status = false;
  std::string submission;
  bool has_explicit_exit_submission = false;
  size_t valid_lines = 0;

  std::istringstream in(raw);
  std::string line;
  size_t lineno = 0;
  while (std::getline(in, line)) {
    ++lineno;
    if (trim(line).empty())
      continue;
    Json e;
    try {
      e = Json::parse(line);
    } catch (const std::exception &err) {
      // A live writer or a hard stop can leave the last record unterminated.
      if (in.eof() && valid_lines)
        break;
      throw std::runtime_error("Invalid JSONL at " + path.string() + ":" +
                               std::to_string(lineno) + ": " + err.what());
    }
    if (!e.is_object())
      throw std::runtime_error("Expected JSON object at " + path.string() +
                               ":" + std::to_string(lineno));
    ++valid_lines;

    if (sid.empty() && e.contains("session") && e["session"].is_string())
      sid = e["session"].get<std::string>();

    const std::string type = e.contains("type") && e["type"].is_string()
                                 ? e["type"].get<std::string>()
                                 : "";
    const Json &d = e.contains("data") && e["data"].is_object()
                        ? e["data"]
                        : (e.contains("payload") && e["payload"].is_object()
                               ? e["payload"]
                               : e);

    if (type == "checkpoint" || type == "checkpoint_delta") {
      if (d.contains("messages") && d["messages"].is_array()) {
        if (type == "checkpoint") {
          checkpoint_messages = d["messages"];
          has_checkpoint = true;
          post_checkpoint.clear();
        } else if (has_checkpoint) {
          if (!d.contains("base") || !d["base"].is_number_unsigned())
            throw std::runtime_error("Broken checkpoint chain in " +
                                     path.string());
          const size_t base = d["base"].get<size_t>();
          if (base != checkpoint_messages.size())
            throw std::runtime_error("Broken checkpoint chain in " +
                                     path.string());
          checkpoint_messages.insert(checkpoint_messages.end(),
                                     d["messages"].begin(),
                                     d["messages"].end());
          post_checkpoint.clear();
        }
      }
      if (d.contains("stats") && d["stats"].is_object())
        stats = d["stats"];
    } else if (type == "prompt") {
      if (d.contains("text") && d["text"].is_string())
        record_msg(
            {{"role", "user"}, {"content", d["text"].get<std::string>()}});
    } else if (type == "turn" || type == "assistant") {
      if (d.contains("message") && d["message"].is_object()) {
        record_msg(d["message"]);
      } else {
        Json msg = {{"role", "assistant"}};
        if (d.contains("content"))
          msg["content"] = d["content"];
        else if (d.contains("text"))
          msg["content"] = d["text"];
        if (d.contains("tool_calls"))
          msg["tool_calls"] = d["tool_calls"];
        if (d.contains("reasoning_content"))
          msg["reasoning_content"] = d["reasoning_content"];
        record_msg(std::move(msg));
      }
    } else if (type == "tool") {
      Json msg = {{"role", "tool"}};
      if (d.contains("id"))
        msg["tool_call_id"] = d["id"];
      if (d.contains("tool"))
        msg["name"] = d["tool"];
      if (d.contains("result"))
        msg["content"] =
            d["result"].is_string() ? d["result"] : Json(dump(d["result"]));
      else if (d.contains("content"))
        msg["content"] = d["content"];
      record_msg(std::move(msg));
    } else if (type == "request") {
      stats["api_calls"] = stat_count(stats, "api_calls") + 1;
    } else if (type == "usage" && d.contains("usage") &&
               d["usage"].is_object()) {
      const auto &u = d["usage"];
      stats["instance_cost"] =
          stat_double(stats, "instance_cost") + stat_double(u, "cost") +
          stat_double(u, "estimated_usd");
      stats["input_tokens"] =
          stat_count(stats, "input_tokens") + stat_count(u, "input");
      stats["output_tokens"] =
          stat_count(stats, "output_tokens") + stat_count(u, "output");
      stats["cached_tokens"] =
          stat_count(stats, "cached_tokens") + stat_count(u, "cached");
      stats["rounds"] = stat_count(stats, "rounds") + 1;
    } else if (type == "stats" && d.is_object()) {
      for (auto it = d.begin(); it != d.end(); ++it)
        stats[it.key()] = it.value();
    } else if (type == "exit") {
      if (d.contains("exit_status") && d["exit_status"].is_string()) {
        exit_status = d["exit_status"].get<std::string>();
        has_explicit_exit_status = true;
      }
      if (d.contains("submission") && d["submission"].is_string()) {
        submission = d["submission"].get<std::string>();
        has_explicit_exit_submission = true;
      }
    } else if (type == "turn_outcome") {
      if (!has_explicit_exit_status && d.contains("status") &&
          d["status"].is_string())
        exit_status = d["status"].get<std::string>();
      if (!has_explicit_exit_submission && d.contains("submission") &&
          d["submission"].is_string())
        submission = d["submission"].get<std::string>();
    } else if (type == "start") {
      if (d.contains("makorin_version") && d["makorin_version"].is_string())
        version = d["makorin_version"].get<std::string>();
    }
  }

  if (!valid_lines)
    throw std::runtime_error("Empty JSONL trajectory file: " + path.string());

  if (has_checkpoint) {
    checkpoint_messages.insert(checkpoint_messages.end(),
                               post_checkpoint.begin(),
                               post_checkpoint.end());
    doc.messages = std::move(checkpoint_messages);
  } else {
    doc.messages = std::move(reconstructed);
  }
  doc.info = Json::object();
  if (!sid.empty())
    doc.info["session_id"] = sid;
  if (!version.empty())
    doc.info["makorin_version"] = version;
  if (!exit_status.empty())
    doc.info["exit_status"] = exit_status;
  if (!submission.empty())
    doc.info["submission"] = redact(submission);
  if (!stats.empty()) {
    Json model_stats = stats;
    if (!model_stats.contains("api_calls") && model_stats.contains("rounds"))
      model_stats["api_calls"] = model_stats["rounds"];
    doc.info["model_stats"] = std::move(model_stats);
  }
  doc.info["source_format"] = "jsonl";
  doc.steps = messages_to_steps(doc.messages);
  return doc;
}

class RawTerminal {
  bool active = false;
  termios orig{};

public:
  RawTerminal() {
    if (tcgetattr(STDIN_FILENO, &orig) != 0)
      return;
    termios raw = orig;
    raw.c_lflag &= ~(ICANON | ECHO);
    raw.c_cc[VMIN] = 1;
    raw.c_cc[VTIME] = 0;
    if (tcsetattr(STDIN_FILENO, TCSANOW, &raw) == 0)
      active = true;
  }
  ~RawTerminal() {
    if (active)
      tcsetattr(STDIN_FILENO, TCSANOW, &orig);
  }
  RawTerminal(const RawTerminal &) = delete;
  RawTerminal &operator=(const RawTerminal &) = delete;
  bool ok() const noexcept { return active; }
};

std::pair<size_t, size_t> terminal_size() {
  winsize ws{};
  if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_row >= 6 &&
      ws.ws_col >= 20)
    return {ws.ws_row, ws.ws_col};
  return {24, 80};
}

bool read_byte(char &ch, int timeout_ms) {
  if (interrupted || stopping)
    return false;
  if (timeout_ms >= 0) {
    pollfd pfd{STDIN_FILENO, POLLIN, 0};
    int rc;
    do {
      rc = poll(&pfd, 1, timeout_ms);
      if (rc < 0 && errno == EINTR && (interrupted || stopping))
        return false;
    } while (rc < 0 && errno == EINTR);
    if (rc <= 0 || !(pfd.revents & POLLIN))
      return false;
  }
  ssize_t n;
  do {
    n = read(STDIN_FILENO, &ch, 1);
    if (n < 0 && errno == EINTR && (interrupted || stopping))
      return false;
  } while (n < 0 && errno == EINTR);
  return n == 1;
}

Json json_payload_for_doc(const TrajectoryDoc &doc,
                          std::optional<size_t> step_opt) {
  Json out = {
      {"trajectory", doc.name},
      {"info", doc.info},
      {"step_count", doc.steps.size()},
  };
  if (step_opt.has_value()) {
    out["step"] = doc.steps[*step_opt];
  } else {
    out["steps"] = doc.steps;
  }
  return out;
}

} // namespace

Json sanitize_trajectory_config(const Json &config) {
  return sanitize_config_recursive(config, 0);
}

Json build_trajectory(const Journal &log, const Json &config,
                      const std::string &version,
                      const std::string &exit_status,
                      const std::string &submission) {
  const Json stats = log.stats();
  const double instance_cost =
      stat_double(stats, "cost") + stat_double(stats, "estimated_usd");
  const long long api_calls = stats.contains("model_requests")
                                  ? stat_count(stats, "model_requests")
                                  : stat_count(stats, "rounds");
  const Json hist = log.snapshot_history();
  Json messages = hist.is_array() ? hist : Json::array();
  redact_messages_inplace(messages);

  return {
      {"trajectory_format", "mini-swe-agent-1.1"},
      {"info",
       {
           {"makorin_version", version},
           {"session_id", log.id},
           {"exit_status", exit_status},
           {"submission", redact(submission)},
           {"model_stats",
            {
                {"instance_cost", instance_cost},
                {"api_calls", api_calls},
                {"input_tokens", stat_count(stats, "input")},
                {"output_tokens", stat_count(stats, "output")},
                {"cached_tokens", stat_count(stats, "cached")},
            }},
           {"config", sanitize_trajectory_config(config)},
       }},
      {"messages", std::move(messages)},
  };
}

void save_trajectory(const fs::path &destination, const Json &trajectory,
                     bool replace) {
  save(destination, dump(trajectory, 2) + "\n", replace);
}

std::vector<std::vector<Json>> messages_to_steps(const Json &messages) {
  std::vector<std::vector<Json>> steps;
  if (!messages.is_array())
    return steps;
  std::vector<Json> current;
  for (const auto &msg : messages) {
    if (starts_new_step(msg) && !current.empty()) {
      steps.push_back(std::move(current));
      current.clear();
    }
    current.push_back(msg);
  }
  if (!current.empty())
    steps.push_back(std::move(current));
  return steps;
}

std::string extract_message_content(const Json &msg) {
  if (msg.is_string())
    return msg.get<std::string>();
  if (!msg.is_object())
    return dump(msg);

  std::string out;
  auto append = [&](const std::string &piece) {
    if (piece.empty())
      return;
    if (!out.empty())
      out += '\n';
    out += piece;
  };

  if (msg.contains("content") && !msg["content"].is_null()) {
    const auto &content = msg["content"];
    if (content.is_string())
      append(content.get<std::string>());
    else if (content.is_array())
      append(extract_blocks_text(content));
    else
      append(dump(content));
  }

  if (msg.contains("output") && !msg["output"].is_null()) {
    const auto &output = msg["output"];
    if (output.is_string())
      append(output.get<std::string>());
    else if (output.is_array())
      append(extract_blocks_text(output));
    else if (output.is_object()) {
      if (output.contains("text") && output["text"].is_string())
        append(output["text"].get<std::string>());
      else
        append(dump(output));
    }
  }

  if (msg.contains("tool_calls") && msg["tool_calls"].is_array() &&
      !msg["tool_calls"].empty()) {
    append(format_tool_calls(msg["tool_calls"]));
  } else if (msg.contains("type") && msg["type"].is_string() &&
             msg["type"].get<std::string>() == "function_call") {
    append(format_tool_calls(Json::array({msg})));
  }

  return out;
}

TrajectoryDoc load_trajectory_file(const fs::path &path) {
  const std::string raw = read_file(path, kMaxTrajectoryBytes);
  if (path.extension() == ".jsonl")
    return load_jsonl_trajectory(path, raw);

  Json data;
  try {
    data = Json::parse(raw);
  } catch (const std::exception &e) {
    throw std::runtime_error("Invalid JSON trajectory in " + path.string() +
                             ": " + e.what());
  }

  TrajectoryDoc doc;
  doc.name = path.filename().string();
  doc.path = path;
  if (data.is_array()) {
    doc.messages = std::move(data);
    doc.info = Json::object();
  } else if (data.is_object() && data.contains("messages") &&
             data["messages"].is_array()) {
    doc.messages = std::move(data["messages"]);
    doc.info = data.contains("info") && data["info"].is_object()
                   ? std::move(data["info"])
                   : Json::object();
    if (data.contains("trajectory_format") &&
        data["trajectory_format"].is_string() &&
        !doc.info.contains("trajectory_format")) {
      doc.info["trajectory_format"] = data["trajectory_format"];
    }
  } else {
    throw std::runtime_error(
        "Invalid trajectory format in " + path.string() +
        ": expected an object with a 'messages' array or a bare JSON array");
  }
  doc.steps = messages_to_steps(doc.messages);
  return doc;
}

std::vector<fs::path> discover_trajectories(
    const fs::path &target, const fs::path &workspace_state_dir) {
  std::error_code ec;
  if (fs::is_regular_file(target, ec) && !ec)
    return {target};

  ec.clear();
  if (fs::is_directory(target, ec) && !ec) {
    std::vector<fs::path> found;
    auto opts = fs::directory_options::skip_permission_denied;
    for (fs::recursive_directory_iterator it(target, opts, ec), end;
         it != end && !ec; it.increment(ec)) {
      std::error_code entry_ec;
      if (it->is_directory(entry_ec) && !entry_ec &&
          it->path().filename() == ".git") {
        it.disable_recursion_pending();
        continue;
      }
      if (!it->is_regular_file(entry_ec) || entry_ec)
        continue;
      const std::string name = it->path().filename().string();
      if (name.ends_with(".traj.json"))
        found.push_back(it->path());
    }
    std::sort(found.begin(), found.end());
    if (!found.empty())
      return found;
  }

  const std::string target_str = target.string();
  if (!workspace_state_dir.empty() && session_id(target_str)) {
    fs::path journal = workspace_state_dir / (target_str + ".jsonl");
    ec.clear();
    if (fs::is_regular_file(journal, ec) && !ec)
      return {journal};
  }

  throw std::invalid_argument("No trajectories found for: " + target_str);
}

std::string format_trajectory_summary(const TrajectoryDoc &doc) {
  std::ostringstream out;
  out << "Trajectory: " << safe(doc.name) << "\n";

  const std::string format =
      doc.info.contains("trajectory_format") &&
              doc.info["trajectory_format"].is_string()
          ? doc.info["trajectory_format"].get<std::string>()
          : (doc.info.contains("source_format") &&
                     doc.info["source_format"].is_string()
                 ? doc.info["source_format"].get<std::string>()
                 : "unknown");
  const std::string version =
      doc.info.contains("makorin_version") &&
              doc.info["makorin_version"].is_string()
          ? doc.info["makorin_version"].get<std::string>()
          : "";
  out << "Format: " << safe(format);
  if (!version.empty())
    out << " (makorin " << safe(version) << ")";
  out << "\n";

  if (doc.info.contains("session_id") && doc.info["session_id"].is_string())
    out << "Session: " << safe(doc.info["session_id"].get<std::string>())
        << "\n";
  if (doc.info.contains("exit_status") && doc.info["exit_status"].is_string() &&
      !doc.info["exit_status"].get<std::string>().empty())
    out << "Exit status: " << safe(doc.info["exit_status"].get<std::string>())
        << "\n";

  out << "Steps: " << doc.steps.size()
      << "  Messages: " << (doc.messages.is_array() ? doc.messages.size() : 0)
      << "\n";

  if (doc.info.contains("model_stats") && doc.info["model_stats"].is_object()) {
    const auto &ms = doc.info["model_stats"];
    out << std::fixed << std::setprecision(4)
        << "Cost: $" << stat_double(ms, "instance_cost")
        << "  API calls: " << stat_count(ms, "api_calls") << "\n";
  }

  for (size_t i = 0; i < doc.steps.size(); ++i) {
    const auto &step = doc.steps[i];
    std::string roles;
    std::string preview;
    for (const auto &msg : step) {
      std::string role = msg.is_object() && msg.contains("role") &&
                                 msg["role"].is_string()
                             ? msg["role"].get<std::string>()
                             : "msg";
      if (!roles.empty())
        roles += ',';
      roles += role;
      if (preview.empty()) {
        std::string text = extract_message_content(msg);
        if (!trim(text).empty())
          preview = single_line_preview(text, kMaxPreviewChars);
      }
    }
    out << "  [" << (i + 1) << "] " << safe(roles);
    if (!preview.empty())
      out << ": " << preview;
    out << "\n";
  }
  return out.str();
}

std::string format_trajectory_step(const TrajectoryDoc &doc, size_t step_index,
                                   bool show_reasoning) {
  if (doc.steps.empty())
    return "No steps in trajectory " + safe(doc.name) + ".\n";
  if (step_index >= doc.steps.size())
    throw std::out_of_range("Step index " + std::to_string(step_index) +
                            " out of range (0.." +
                            std::to_string(doc.steps.size() - 1) + ")");

  std::ostringstream out;
  out << "Step " << (step_index + 1) << "/" << doc.steps.size() << " — "
      << safe(doc.name) << "\n";
  for (const auto &msg : doc.steps[step_index]) {
    std::string role = msg.is_object() && msg.contains("role") &&
                               msg["role"].is_string()
                           ? uppercase(msg["role"].get<std::string>())
                           : "MESSAGE";
    out << "\n=== " << safe(role);
    if (msg.is_object()) {
      if (msg.contains("name") && msg["name"].is_string() &&
          !msg["name"].get<std::string>().empty())
        out << " (" << safe(msg["name"].get<std::string>()) << ")";
      if (msg.contains("tool_call_id") && msg["tool_call_id"].is_string() &&
          !msg["tool_call_id"].get<std::string>().empty())
        out << " [" << safe(msg["tool_call_id"].get<std::string>()) << "]";
    }
    out << " ===\n";

    if (show_reasoning) {
      std::string reasoning = extract_reasoning(msg);
      if (!trim(reasoning).empty())
        out << "REASONING:\n" << safe(reasoning) << "\n\n";
    }

    std::string content = extract_message_content(msg);
    if (!content.empty())
      out << safe(content) << "\n";
  }
  return out.str();
}

int run_trajectory_inspector(const std::vector<fs::path> &files,
                             std::optional<size_t> step_opt, bool summary_only,
                             bool json_out, bool show_reasoning) {
  if (files.empty()) {
    std::cerr << "No trajectory files provided.\n";
    return 1;
  }

  std::vector<TrajectoryDoc> docs;
  docs.reserve(files.size());
  for (const auto &f : files) {
    try {
      docs.push_back(load_trajectory_file(f));
    } catch (const std::exception &e) {
      std::cerr << "Failed to load " << f.string() << ": " << e.what() << "\n";
      return 1;
    }
  }

  if (step_opt.has_value()) {
    for (const auto &doc : docs) {
      if (doc.steps.empty() || *step_opt >= doc.steps.size()) {
        std::cerr << "Step " << (*step_opt + 1) << " out of range for "
                  << doc.name << " (" << doc.steps.size() << " steps).\n";
        return 1;
      }
    }
  }

  if (json_out) {
    if (docs.size() == 1) {
      std::cout << dump(json_payload_for_doc(docs.front(), step_opt), 2)
                << "\n";
    } else {
      Json arr = Json::array();
      for (const auto &doc : docs)
        arr.push_back(json_payload_for_doc(doc, step_opt));
      std::cout << dump(arr, 2) << "\n";
    }
    return 0;
  }

  if (summary_only || !isatty(STDIN_FILENO) || !isatty(STDOUT_FILENO)) {
    for (size_t i = 0; i < docs.size(); ++i) {
      if (i)
        std::cout << "\n---\n";
      if (step_opt.has_value())
        std::cout << format_trajectory_step(docs[i], *step_opt, show_reasoning);
      else
        std::cout << format_trajectory_summary(docs[i]);
    }
    return 0;
  }

  RawTerminal raw;
  if (!raw.ok()) {
    if (step_opt.has_value())
      std::cout << format_trajectory_step(docs.front(), *step_opt,
                                          show_reasoning);
    else
      std::cout << format_trajectory_summary(docs.front());
    return 0;
  }

  size_t traj_idx = 0;
  size_t step_idx = step_opt.value_or(0);
  size_t scroll = 0;
  bool reasoning = show_reasoning;
  std::string status_msg;
  std::vector<std::string> lines;
  bool dirty = true;

  auto rebuild = [&] {
    const auto &doc = docs[traj_idx];
    if (doc.steps.empty()) {
      step_idx = 0;
      lines = split_lines("No steps in trajectory " + safe(doc.name) + ".\n");
    } else {
      step_idx = std::min(step_idx, doc.steps.size() - 1);
      lines = split_lines(format_trajectory_step(doc, step_idx, reasoning));
    }
    dirty = false;
  };

  while (!interrupted && !stopping) {
    if (dirty)
      rebuild();

    auto [rows, cols] = terminal_size();
    const size_t body_rows = rows > 2 ? rows - 2 : 1;
    const size_t max_scroll =
        lines.size() > body_rows ? lines.size() - body_rows : 0;
    scroll = std::min(scroll, max_scroll);

    const auto &doc = docs[traj_idx];
    std::ostringstream frame;
    frame << "\x1b[2J\x1b[H";

    std::string header =
        "[" + std::to_string(traj_idx + 1) + "/" + std::to_string(docs.size()) +
        "] " + safe(doc.name) + "  step " +
        std::to_string(doc.steps.empty() ? 0 : step_idx + 1) + "/" +
        std::to_string(doc.steps.size()) +
        "  reasoning:" + (reasoning ? "on" : "off") + "  lines " +
        std::to_string(lines.empty() ? 0 : scroll + 1) + "-" +
        std::to_string(std::min(scroll + body_rows, lines.size())) + "/" +
        std::to_string(lines.size());
    if (!status_msg.empty())
      header += "  (" + safe(status_msg) + ")";
    truncate_utf8_inplace(header, cols);
    frame << "\x1b[7m" << header << "\x1b[0m\n";

    for (size_t i = 0; i < body_rows; ++i) {
      size_t idx = scroll + i;
      if (idx < lines.size()) {
        std::string line = lines[idx];
        truncate_utf8_inplace(line, cols);
        frame << line;
      }
      frame << "\n";
    }

    std::string footer =
        "h/l:step  0/$:first/last  j/k:scroll  H/L:traj  r:reasoning  R:reload  "
        "q:quit";
    truncate_utf8_inplace(footer, cols);
    frame << "\x1b[7m" << footer << "\x1b[0m";

    std::cout << frame.str() << std::flush;
    status_msg.clear();

    char ch = 0;
    if (!read_byte(ch, -1))
      break;

    if (ch == 'q' || ch == 'Q' || ch == '\x03') {
      break;
    } else if (ch == 'h') {
      if (step_idx > 0) {
        --step_idx;
        scroll = 0;
        dirty = true;
      }
    } else if (ch == 'l') {
      if (!doc.steps.empty() && step_idx + 1 < doc.steps.size()) {
        ++step_idx;
        scroll = 0;
        dirty = true;
      }
    } else if (ch == '0') {
      if (step_idx != 0) {
        step_idx = 0;
        scroll = 0;
        dirty = true;
      }
    } else if (ch == '$') {
      if (!doc.steps.empty() && step_idx + 1 != doc.steps.size()) {
        step_idx = doc.steps.size() - 1;
        scroll = 0;
        dirty = true;
      }
    } else if (ch == 'j') {
      if (scroll < max_scroll)
        ++scroll;
    } else if (ch == 'k') {
      if (scroll > 0)
        --scroll;
    } else if (ch == 'H') {
      if (traj_idx > 0) {
        --traj_idx;
        step_idx = 0;
        scroll = 0;
        dirty = true;
      }
    } else if (ch == 'L') {
      if (traj_idx + 1 < docs.size()) {
        ++traj_idx;
        step_idx = 0;
        scroll = 0;
        dirty = true;
      }
    } else if (ch == 'r') {
      reasoning = !reasoning;
      scroll = 0;
      dirty = true;
    } else if (ch == 'R') {
      try {
        docs[traj_idx] = load_trajectory_file(docs[traj_idx].path);
        scroll = 0;
        dirty = true;
        status_msg = "reloaded";
      } catch (const std::exception &e) {
        status_msg = std::string("reload failed: ") + e.what();
      }
    } else if (ch == '\x1b') {
      char seq1 = 0;
      if (!read_byte(seq1, 25) || seq1 != '[')
        continue;
      char seq2 = 0;
      if (!read_byte(seq2, 25))
        continue;
      if (seq2 == 'A') {
        if (scroll > 0)
          --scroll;
      } else if (seq2 == 'B') {
        if (scroll < max_scroll)
          ++scroll;
      } else if (seq2 == 'C') {
        if (!doc.steps.empty() && step_idx + 1 < doc.steps.size()) {
          ++step_idx;
          scroll = 0;
          dirty = true;
        }
      } else if (seq2 == 'D') {
        if (step_idx > 0) {
          --step_idx;
          scroll = 0;
          dirty = true;
        }
      } else if (seq2 == 'H') {
        if (step_idx != 0) {
          step_idx = 0;
          scroll = 0;
          dirty = true;
        }
      } else if (seq2 == 'F') {
        if (!doc.steps.empty() && step_idx + 1 != doc.steps.size()) {
          step_idx = doc.steps.size() - 1;
          scroll = 0;
          dirty = true;
        }
      } else if (seq2 == '5' || seq2 == '6') {
        char tilde = 0;
        if (read_byte(tilde, 25) && tilde == '~') {
          if (seq2 == '5')
            scroll = scroll > body_rows ? scroll - body_rows : 0;
          else
            scroll = std::min(scroll + body_rows, max_scroll);
        }
      }
    }
  }

  std::cout << "\n" << std::flush;
  return 0;
}

} // namespace mk
