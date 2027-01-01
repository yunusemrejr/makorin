#pragma once
#include "state.hpp"
#include <deque>

namespace mk {
void append_runtime_advice(Json &message, const std::string &advice);

// Per-loop only. Fingerprints are hints for choosing a different investigation,
// never a cache key, proof of a claim, or permission to skip a required check.
class ProgressWatch {
  std::deque<size_t> seen;
  unsigned long revision = 0;
  size_t satisfied = 0, quiet = 0, tokens = 0, metered = 0;
  size_t estimates = 0;
  double spend = 0, estimated = 0;
  size_t since_update = 0, browser_scripts = 0;
  double interval_cost = 0;

public:
  std::string spending(const Journal &log, const Json &calls, const Json &usage,
                       double limit, bool stalled);
  bool observe(const std::string &tool, const Json &result, const Json &basis);
  Json finish(bool fresh, bool waiting, unsigned long version, size_t fulfilled,
              const Json &usage);
};
} // namespace mk
