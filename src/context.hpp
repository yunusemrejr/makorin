#pragma once
#include "state.hpp"
#include <string_view>

namespace mk {

// Per-model multiplicative calibrator (actual_input / heuristic_estimate),
// clamped to [0.5, 3.0] and reset whenever the active model changes.
struct TokenCalibrator {
  double factor = 1.0;
  size_t last_raw = 0;
  std::string model;

  void reset(std::string_view next_model = {}) noexcept {
    factor = 1.0;
    last_raw = 0;
    model.assign(next_model);
  }
  void note_estimate(std::string_view current_model, size_t raw) noexcept;
  void observe_actual(std::string_view current_model,
                      size_t actual_input) noexcept;
  size_t calibrate(size_t raw) const noexcept;
};

size_t token_estimate(const std::string &model, const std::string &text,
                      const Json &config);
std::string useful_context(const Json &messages, size_t end, size_t bytes);
Json prefix_change(const std::string &previous, const std::string &current);
Json cache_stats(const Json &stats);
void retain_result(const Journal &log, const std::string &id,
                   const std::string &redacted, bool important);
std::string fetch_result(const Journal &log, const std::string &id);

} // namespace mk
