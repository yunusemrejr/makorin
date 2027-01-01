# Engineering and verification

Priority: Reproduce failures, fix their cause and test the real workflow after the last edit. Cover errors and cancellation.

Read the applicable instructions, real callers and tests first. For a bug, reproduce it at the smallest boundary that exhibits it. Trace inputs, state and failures to their origin. Keep a regression test that fails for the original reason. If a fix fails twice, revisit the full path and test a different explanation.

Validate input and permissions at trust boundaries, parameterize queries and escape output. Account for cancellation, timeouts, concurrent edits and cleanup. Avoid retries that repeat side effects. Run focused tests, applicable lint and builds, then exercise the user workflow after the final edit. Report what ran and what remains uncertain.
