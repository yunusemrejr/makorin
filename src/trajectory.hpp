#pragma once
#include "runtime.hpp"
#include "state.hpp"
#include <cstddef>
#include <optional>
#include <string>
#include <vector>

namespace mk {

struct TrajectoryDoc {
  std::string name;
  fs::path path;
  Json info = Json::object();
  Json messages = Json::array();
  std::vector<std::vector<Json>> steps;
};

Json sanitize_trajectory_config(const Json &config);

Json build_trajectory(const Journal &log, const Json &config,
                      const std::string &version,
                      const std::string &exit_status = "",
                      const std::string &submission = "");

void save_trajectory(const fs::path &destination, const Json &trajectory,
                     bool replace = false);

std::vector<std::vector<Json>> messages_to_steps(const Json &messages);

std::string extract_message_content(const Json &msg);

TrajectoryDoc load_trajectory_file(const fs::path &path);

std::vector<fs::path> discover_trajectories(
    const fs::path &target, const fs::path &workspace_state_dir = {});

std::string format_trajectory_summary(const TrajectoryDoc &doc);

std::string format_trajectory_step(const TrajectoryDoc &doc, size_t step_index,
                                   bool show_reasoning = true);

int run_trajectory_inspector(const std::vector<fs::path> &files,
                             std::optional<size_t> step_opt, bool summary_only,
                             bool json_out, bool show_reasoning);

} // namespace mk
