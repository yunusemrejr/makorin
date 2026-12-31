#pragma once
#include "runtime.hpp"
#include <cstddef>
#include <optional>
#include <string>
#include <vector>

namespace mk {

struct CliOptions {
  // Early-exit info/subcommand modes (existing contracts preserved 100%)
  bool help = false;
  bool version = false;
  bool doctor = false;
  bool list_sessions = false;
  bool serve = false;
  int serve_max_rounds = 0;
  double serve_timeout = 0.0;
  double serve_answer_timeout = 0.0;
  bool inspect = false;
  std::string inspect_target;
  std::optional<std::size_t> inspect_step; // 0-based step index
  bool inspect_summary = false;
  bool inspect_no_reasoning = false;
  std::string guide; // "constitution"|"delivery"|"slop"|"harness"|"engineering"

  // Session selection
  bool continue_latest = false; // -c / --continue
  bool resume = false;          // resume ID / -r ID / --resume ID
  std::string resume_id;        // exact ID or prefix

  // Execution modes
  bool headless = false;    // -p/--print or --goal
  bool goal_mode = false;   // --goal TASK
  bool json_output = false; // --json
  std::string prompt;       // TASK from -p/--print or --goal

  // Overrides for this run
  std::string model;                      // --model PROVIDER/ID
  std::string effort;                     // --effort auto|low|medium|high|xhigh|max
  std::optional<std::size_t> autocompact; // --autocompact TOKENS (parsed via parse_token_count)
  std::string verify_cmd;                 // --verify CMD
  int max_turns = 0;                      // --max-turns N (0 = unset)
  double budget_usd = 0.0;                // --budget USD (0.0 = unset)
  bool budget_set = false;
  std::vector<std::string> allow_prefixes; // repeatable --allow PREFIX

  // Config overlays and mini-swe-agent run overrides
  std::vector<std::string> config_specs; // repeatable --config / --set in order
  std::string output_path;               // -o / --output FILE.traj.json
  std::string mode;                      // --mode yolo|confirm|human or --yolo
  std::optional<long long> wall_time;    // --wall-time SEC (0..86400)
  std::optional<double> cost_limit;      // --cost-limit USD (>= 0)
  bool text_actions = false;             // --text-actions
};

CliOptions parse_cli_options(int argc, char **argv);

struct HeadlessSummary {
  std::string status; // "done" | "paused" | "unverified" | "error" | "interrupted"
  bool verified = false;
  std::string session_id;
  std::optional<double> cost_usd; // std::nullopt when unpriced -> JSON null!
  int turns = 0;
  std::string note;
  std::string answer;
  int exit_code = 0;
};

Json format_headless_json(const HeadlessSummary &summary);

} // namespace mk
