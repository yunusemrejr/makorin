#pragma once
#include "engine.hpp"
#include "runtime.hpp"

namespace mk {

struct ServeOptions {
  // Per-submit ceilings owned by the process launcher (caller cannot raise).
  int max_rounds = 0;         // <= 0 uses Engine defaults
  double timeout_sec = 0.0;   // <= 0 disables wall-clock cooperative limit
  double answer_timeout = 0.0; // <= 0 waits until host answers or cancels
};

// Resident bidirectional JSONL server over stdin/stdout (`makorin serve`).
// Duplicates stdout onto a private wire FD and redirects FD 1 -> stderr so
// accidental library/diagnostic output cannot corrupt JSONL framing.
// Supports: ready, hello, ping, submit, answer (ask_id correlated), cancel,
// shutdown, incremental usage notifications, per-submit sandbox budgets, and
// graceful SIGINT/SIGTERM drain emitting the final result line.
int run_serve(Journal &journal, Bridge &bridge, Json config,
              const ServeOptions &options, Provider provider = {});

} // namespace mk
