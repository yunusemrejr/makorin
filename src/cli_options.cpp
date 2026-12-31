#include "cli_options.hpp"
#include "compaction.hpp"
#include "execution_mode.hpp"
#include <array>
#include <cctype>
#include <charconv>
#include <cmath>
#include <limits>
#include <stdexcept>
#include <string_view>
#include <system_error>

namespace mk {
namespace {

constexpr int kMaxTurnsLimit = 512;

constexpr std::array<std::string_view, 6> kValidEfforts = {
    "auto", "low", "medium", "high", "xhigh", "max",
};

bool is_valid_effort(std::string_view value) {
  for (std::string_view level : kValidEfforts) {
    if (value == level)
      return true;
  }
  return false;
}

std::string_view guide_name_for_flag(std::string_view arg) {
  if (arg == "--constitution")
    return "constitution";
  if (arg == "--delivery-guide")
    return "delivery";
  if (arg == "--slop-guide")
    return "slop";
  if (arg == "--harness-guide")
    return "harness";
  if (arg == "--engineering-guide")
    return "engineering";
  return {};
}

bool take_short_value(int argc, char **argv, int &i, std::string_view arg,
                      std::string_view flag, std::string &out) {
  if (arg != flag)
    return false;
  if (i + 1 >= argc || !argv[i + 1])
    throw std::invalid_argument("Missing value for " + std::string(flag));
  out = argv[++i];
  return true;
}

bool take_long_value(int argc, char **argv, int &i, std::string_view arg,
                     std::string_view flag, std::string &out) {
  if (arg == flag) {
    if (i + 1 >= argc || !argv[i + 1])
      throw std::invalid_argument("Missing value for " + std::string(flag));
    out = argv[++i];
    return true;
  }
  if (arg.size() > flag.size() && arg.starts_with(flag) &&
      arg[flag.size()] == '=') {
    out = arg.substr(flag.size() + 1);
    return true;
  }
  return false;
}

int parse_max_turns(std::string_view raw) {
  if (raw.empty())
    throw std::invalid_argument(
        "--max-turns requires an integer between 1 and 512");
  int value = 0;
  for (char c : raw) {
    if (c < '0' || c > '9')
      throw std::invalid_argument("Invalid --max-turns value: " +
                                  std::string(raw));
    const int digit = c - '0';
    if (value > (kMaxTurnsLimit - digit) / 10)
      throw std::invalid_argument("--max-turns must be between 1 and 512");
    value = value * 10 + digit;
  }
  if (value < 1 || value > kMaxTurnsLimit)
    throw std::invalid_argument("--max-turns must be between 1 and 512");
  return value;
}

double parse_budget(std::string_view raw) {
  if (raw.empty())
    throw std::invalid_argument("--budget requires a finite positive number");
  std::size_t pos = 0;
  bool has_digit = false;
  while (pos < raw.size() && raw[pos] >= '0' && raw[pos] <= '9') {
    has_digit = true;
    ++pos;
  }
  if (pos < raw.size() && raw[pos] == '.') {
    ++pos;
    while (pos < raw.size() && raw[pos] >= '0' && raw[pos] <= '9') {
      has_digit = true;
      ++pos;
    }
  }
  if (!has_digit)
    throw std::invalid_argument("Invalid --budget value: " + std::string(raw));
  if (pos < raw.size() && (raw[pos] == 'e' || raw[pos] == 'E')) {
    ++pos;
    if (pos < raw.size() && (raw[pos] == '+' || raw[pos] == '-'))
      ++pos;
    bool exp_digit = false;
    while (pos < raw.size() && raw[pos] >= '0' && raw[pos] <= '9') {
      exp_digit = true;
      ++pos;
    }
    if (!exp_digit)
      throw std::invalid_argument("Invalid --budget value: " +
                                  std::string(raw));
  }
  if (pos != raw.size())
    throw std::invalid_argument("Invalid --budget value: " + std::string(raw));

  double value = 0.0;
  const auto [ptr, ec] = std::from_chars(raw.data(), raw.data() + raw.size(),
                                         value, std::chars_format::general);
  if (ec != std::errc{} || ptr != raw.data() + raw.size() ||
      !std::isfinite(value) || value <= 0.0)
    throw std::invalid_argument("--budget must be a finite positive number: " +
                                std::string(raw));
  return value;
}

void set_resume_id(CliOptions &opts, const std::string &value) {
  if (opts.resume)
    throw std::invalid_argument("--resume/-r may only be specified once");
  if (trim(value).empty())
    throw std::invalid_argument("Session ID required");
  opts.resume = true;
  opts.resume_id = value;
}

long long parse_nonneg_int_bounded(const std::string &raw, long long max_val,
                                   const char *flag) {
  if (raw.empty() || raw.find_first_not_of("0123456789") != std::string::npos)
    throw std::invalid_argument(std::string(flag) +
                                " must be a non-negative integer <= " +
                                std::to_string(max_val));
  std::size_t idx = 0;
  long long value = 0;
  try {
    value = std::stoll(raw, &idx);
  } catch (const std::exception &) {
    throw std::invalid_argument(std::string(flag) + " integer out of range");
  }
  if (idx != raw.size() || value < 0 || value > max_val)
    throw std::invalid_argument(std::string(flag) +
                                " must be a non-negative integer <= " +
                                std::to_string(max_val));
  return value;
}

double parse_nonneg_double(const std::string &raw, const char *flag) {
  if (raw.empty() || std::isspace(static_cast<unsigned char>(raw[0])) ||
      raw[0] == '-' || raw[0] == '+')
    throw std::invalid_argument(std::string(flag) +
                                " must be a finite non-negative number");
  std::size_t idx = 0;
  double value = 0.0;
  try {
    value = std::stod(raw, &idx);
  } catch (const std::exception &) {
    throw std::invalid_argument(std::string(flag) + " number out of range");
  }
  if (idx != raw.size() || !std::isfinite(value) || value < 0.0)
    throw std::invalid_argument(std::string(flag) +
                                " must be a finite non-negative number");
  return value;
}

} // namespace

CliOptions parse_cli_options(int argc, char **argv) {
  CliOptions opts;
  if (argc <= 1 || !argv)
    return opts;

  int early_count = 0;
  std::string_view early_name;
  bool has_print = false;
  bool has_run_option = false;
  bool has_overlay_option = false;

  auto record_early = [&](std::string_view flag) {
    if (early_count > 0)
      throw std::invalid_argument("Cannot combine " + std::string(early_name) +
                                  " with " + std::string(flag));
    ++early_count;
    early_name = flag;
  };

  for (int i = 1; i < argc; ++i) {
    if (!argv[i])
      throw std::invalid_argument("Null command-line argument");
    const std::string_view arg = argv[i];
    std::string value;

    if (arg == "--help" || arg == "-h") {
      record_early(arg);
      opts.help = true;
    } else if (arg == "--version") {
      record_early(arg);
      opts.version = true;
    } else if (const std::string_view guide = guide_name_for_flag(arg);
               !guide.empty()) {
      record_early(arg);
      opts.guide = std::string(guide);
    } else if (arg == "doctor" && !has_run_option && !opts.doctor) {
      record_early(arg);
      opts.doctor = true;
    } else if (i == 1 && arg == "sessions") {
      record_early(arg);
      opts.list_sessions = true;
    } else if (i == 1 && arg == "serve") {
      opts.serve = true;
      auto parse_pos_int = [](const char *flag, const std::string &raw) -> int {
        if (raw.empty() || raw.find_first_not_of("0123456789") != std::string::npos)
          throw std::invalid_argument(std::string(flag) +
                                      " requires a positive integer");
        std::size_t pos = 0;
        unsigned long val = 0;
        try {
          val = std::stoul(raw, &pos, 10);
        } catch (const std::exception &) {
          throw std::invalid_argument(std::string(flag) + " value out of range");
        }
        if (pos != raw.size() || val == 0 ||
            val > static_cast<unsigned long>(std::numeric_limits<int>::max()))
          throw std::invalid_argument(std::string(flag) +
                                      " requires a positive integer");
        return static_cast<int>(val);
      };
      auto parse_pos_double = [](const char *flag,
                                 const std::string &raw) -> double {
        if (raw.empty() ||
            !(std::isdigit(static_cast<unsigned char>(raw[0])) || raw[0] == '.'))
          throw std::invalid_argument(std::string(flag) +
                                      " requires a positive number");
        std::size_t pos = 0;
        double val = 0.0;
        try {
          val = std::stod(raw, &pos);
        } catch (const std::exception &) {
          throw std::invalid_argument(std::string(flag) + " value out of range");
        }
        if (pos != raw.size() || !std::isfinite(val) || val <= 0.0)
          throw std::invalid_argument(std::string(flag) +
                                      " requires a positive number");
        return val;
      };
      for (int j = i + 1; j < argc; ++j) {
        if (!argv[j])
          throw std::invalid_argument("Null command-line argument");
        const std::string_view a = argv[j];
        auto need_value = [&]() -> std::string {
          if (j + 1 >= argc || !argv[j + 1])
            throw std::invalid_argument("Missing value for " + std::string(a));
          return argv[++j];
        };
        if (a == "--max-rounds")
          opts.serve_max_rounds = parse_pos_int("--max-rounds", need_value());
        else if (a == "--timeout")
          opts.serve_timeout = parse_pos_double("--timeout", need_value());
        else if (a == "--answer-timeout")
          opts.serve_answer_timeout =
              parse_pos_double("--answer-timeout", need_value());
        else
          throw std::invalid_argument("Unknown flag for serve: " +
                                      std::string(a));
      }
      return opts;
    } else if (i == 1 && arg == "inspect") {
      opts.inspect = true;
      for (int j = i + 1; j < argc; ++j) {
        if (!argv[j])
          throw std::invalid_argument("Null command-line argument");
        const std::string_view a = argv[j];
        if (a == "--step") {
          if (j + 1 >= argc || !argv[j + 1])
            throw std::invalid_argument("--step requires a 1-based step number");
          auto n = parse_nonneg_int_bounded(argv[++j], 10000000, "--step");
          if (n < 1)
            throw std::invalid_argument("--step must be >= 1");
          opts.inspect_step = static_cast<std::size_t>(n - 1);
        } else if (a == "--summary") {
          opts.inspect_summary = true;
        } else if (a == "--json") {
          opts.json_output = true;
        } else if (a == "--no-reasoning") {
          opts.inspect_no_reasoning = true;
        } else if (a.starts_with("-")) {
          throw std::invalid_argument("Unknown inspect option: " +
                                      std::string(a));
        } else if (opts.inspect_target.empty()) {
          opts.inspect_target = std::string(a);
        } else {
          throw std::invalid_argument("Unexpected inspect argument: " +
                                      std::string(a));
        }
      }
      if (opts.inspect_target.empty())
        throw std::invalid_argument(
            "Usage: makorin inspect TARGET [--step N] [--summary] [--json] "
            "[--no-reasoning]");
      return opts;
    } else if (i == 1 && arg == "resume") {
      if (i + 1 >= argc || !argv[i + 1])
        throw std::invalid_argument("Usage: makorin resume ID");
      has_run_option = true;
      set_resume_id(opts, argv[++i]);
    } else if (take_long_value(argc, argv, i, arg, "--config", value)) {
      has_overlay_option = true;
      opts.config_specs.push_back(std::move(value));
    } else if (take_long_value(argc, argv, i, arg, "--set", value)) {
      if (value.find('=') == std::string::npos)
        throw std::invalid_argument("--set requires KEY.PATH=VALUE");
      has_overlay_option = true;
      opts.config_specs.push_back(std::move(value));
    } else if (take_short_value(argc, argv, i, arg, "-o", value) ||
               take_long_value(argc, argv, i, arg, "--output", value)) {
      if (value.empty() || value.find('\0') != std::string::npos)
        throw std::invalid_argument("Invalid trajectory output path");
      has_overlay_option = true;
      opts.output_path = std::move(value);
    } else if (take_long_value(argc, argv, i, arg, "--mode", value)) {
      auto m = parse_execution_mode(value);
      has_overlay_option = true;
      opts.mode = execution_mode_name(m);
    } else if (arg == "--yolo") {
      has_overlay_option = true;
      opts.mode = "yolo";
    } else if (take_long_value(argc, argv, i, arg, "--wall-time", value)) {
      has_overlay_option = true;
      opts.wall_time = parse_nonneg_int_bounded(value, 86400, "--wall-time");
    } else if (take_long_value(argc, argv, i, arg, "--cost-limit", value)) {
      has_overlay_option = true;
      opts.cost_limit = parse_nonneg_double(value, "--cost-limit");
    } else if (arg == "--text-actions") {
      has_overlay_option = true;
      opts.text_actions = true;
    } else if (arg == "-c" || arg == "--continue") {
      has_run_option = true;
      opts.continue_latest = true;
    } else if (take_short_value(argc, argv, i, arg, "-r", value) ||
               take_long_value(argc, argv, i, arg, "--resume", value)) {
      has_run_option = true;
      set_resume_id(opts, value);
    } else if (take_short_value(argc, argv, i, arg, "-p", value) ||
               take_long_value(argc, argv, i, arg, "--print", value)) {
      if (has_print)
        throw std::invalid_argument("-p/--print may only be specified once");
      has_run_option = true;
      has_print = true;
      opts.headless = true;
      opts.prompt = std::move(value);
    } else if (take_long_value(argc, argv, i, arg, "--goal", value)) {
      if (opts.goal_mode)
        throw std::invalid_argument("--goal may only be specified once");
      if (trim(value).empty())
        throw std::invalid_argument("--goal requires a non-empty task");
      has_run_option = true;
      opts.goal_mode = true;
      opts.headless = true;
      opts.prompt = std::move(value);
    } else if (arg == "--json") {
      has_run_option = true;
      opts.json_output = true;
    } else if (take_long_value(argc, argv, i, arg, "--model", value)) {
      if (!opts.model.empty())
        throw std::invalid_argument("--model may only be specified once");
      if (trim(value).empty())
        throw std::invalid_argument("--model requires a non-empty value");
      has_run_option = true;
      opts.model = trim(std::move(value));
    } else if (take_long_value(argc, argv, i, arg, "--effort", value)) {
      if (!opts.effort.empty())
        throw std::invalid_argument("--effort may only be specified once");
      if (!is_valid_effort(value))
        throw std::invalid_argument(
            "Invalid --effort value: " + value +
            " (expected auto|low|medium|high|xhigh|max)");
      has_run_option = true;
      opts.effort = std::move(value);
    } else if (take_long_value(argc, argv, i, arg, "--autocompact", value)) {
      if (opts.autocompact.has_value())
        throw std::invalid_argument("--autocompact may only be specified once");
      has_run_option = true;
      opts.autocompact = parse_token_count(value);
    } else if (take_long_value(argc, argv, i, arg, "--verify", value)) {
      if (!opts.verify_cmd.empty())
        throw std::invalid_argument("--verify may only be specified once");
      if (trim(value).empty())
        throw std::invalid_argument("--verify requires a non-empty command");
      has_run_option = true;
      opts.verify_cmd = std::move(value);
    } else if (take_long_value(argc, argv, i, arg, "--max-turns", value)) {
      if (opts.max_turns != 0)
        throw std::invalid_argument("--max-turns may only be specified once");
      has_run_option = true;
      opts.max_turns = parse_max_turns(value);
    } else if (take_long_value(argc, argv, i, arg, "--budget", value)) {
      if (opts.budget_set)
        throw std::invalid_argument("--budget may only be specified once");
      has_run_option = true;
      opts.budget_usd = parse_budget(value);
      opts.budget_set = true;
    } else if (take_long_value(argc, argv, i, arg, "--allow", value)) {
      if (trim(value).empty())
        throw std::invalid_argument("--allow requires a non-empty prefix");
      has_run_option = true;
      opts.allow_prefixes.push_back(std::move(value));
    } else if (!arg.empty() && arg.front() == '-') {
      throw std::invalid_argument("Unknown option: " + std::string(arg));
    } else {
      throw std::invalid_argument("Unexpected argument: " + std::string(arg));
    }
  }

  if (early_count > 0 &&
      (has_run_option || (!opts.doctor && (has_overlay_option || argc > 2))))
    throw std::invalid_argument("Cannot combine " + std::string(early_name) +
                                " with other options");
  if (opts.continue_latest && opts.resume)
    throw std::invalid_argument(
        "Cannot combine --continue/-c with --resume/-r");
  if (has_print && opts.goal_mode)
    throw std::invalid_argument("Cannot combine -p/--print with --goal");
  if (opts.json_output && !opts.headless && !opts.inspect)
    throw std::invalid_argument("--json requires -p/--print, --goal, or inspect");

  return opts;
}

Json format_headless_json(const HeadlessSummary &summary) {
  Json cost = nullptr;
  if (summary.cost_usd && std::isfinite(*summary.cost_usd)) {
    const double rounded =
        std::round(*summary.cost_usd * 1'000'000.0) / 1'000'000.0;
    cost = (rounded == 0.0) ? 0.0 : rounded;
  }
  return Json{
      {"status", summary.status},
      {"verified", summary.verified},
      {"session", summary.session_id},
      {"cost", cost},
      {"turns", summary.turns},
      {"note", summary.note},
      {"answer", summary.answer},
      {"exit_code", summary.exit_code},
  };
}

} // namespace mk
