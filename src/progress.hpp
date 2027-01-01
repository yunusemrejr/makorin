#pragma once
#include "state.hpp"
#include <deque>
#include <set>
#include <string>
#include <vector>

namespace mk {
void append_runtime_advice(Json &message, const std::string &advice);

// One owner for "stop researching and apply". Subjects ignore wording.
// A dry subject refuses the next call, including a reworded one or a second
// worker assigned to the same query. Fresh evidence reopens that subject.
class ResearchGate {
  std::set<std::string> dry, closed;

public:
  std::string admit(const std::vector<std::string> &subjects) const;
  void note(const std::vector<std::string> &subjects, bool fresh);
  void settle(const std::vector<std::string> &subjects);
  void applied();
  static std::string advice();
};

std::vector<std::string> research_subjects(const std::string &tool,
                                           const Json &args);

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
  // A correction starts a new approach. It does not erase the repeat count
  // that already said to stop researching.
  void reset_for_correction();
};
} // namespace mk
