# Makorin engineering notebook

Baseline `be6cba7` on Linux. The installed 0.13.3 executable matched the Release build byte for byte. The eight original CTest suites passed before the audit. Tests use private temporary homes, local model fixtures and real subprocesses. They do not measure remote inference quality.

## System map

```text
shell / terminal / JSONL host
  main + cli_options ── commands + session_commands ── terminal + terminal_text
  serve ────────────────────────┐                         ↑ dashboard
                                ↓                         │
  bridge ↔ mail ↔ Journal ← Engine::run_turn → loop → provider / antigravity
                    ↑          ↑               ├─ review + evidence
            supervision     retry              ├─ delegate → worker loops
                    ↑                          └─ tool → effects + receipts
     checkpoint, accounting, notes, todos                ↓
          workspace state                     overlay / edits / Git / MCP
```

Makorin owns the conversation, tool permissions, verification, and journal. The subscription CLIs supply model replies. It is a native C++20 application with an optional JSONL host interface. The terminal is its interactive interface. A web GUI and a second supervisor daemon would introduce extra state owners.

| Boundary | Code and purpose | Failure to check |
| --- | --- | --- |
| Startup | `main`, `cli_options`, `config_overlay`, `profiles`, `commands` combine settings, saved choices, profiles and per-run flags. | A second session must not inherit one-shot flags. |
| User input | `terminal`, `terminal_text`, `session_commands`, `serve` own editing, model selection, streaming, steering, resize, approval and cancellation. ICU supplies grapheme boundaries. | A command during inference can render a stale model, lose input or hold a worker lock. |
| Rules | `directives`, `profiles`, `hooks`, `plan`, `trust`, `execution_mode` distinguish owner guidance, workspace data, policy and permission. | A stable prompt fingerprint need not imply a fresh directive body. |
| Inference | `catalog`, `provider`, `antigravity`, `accounting`, `text_actions` select adapters, enforce budgets and normalize replies. | A transport retry must not replay a tool. Missing prices are unknown. |
| Context | `context`, `compaction`, `engine_review`, `progress`, `supervision` retain requirements, evidence and important receipts as the window fills. | A clipped display string cannot be the canonical retry request. |
| Work | `engine`, `turn`, `jobs`, `runtime` dispatch calls, schedule bounded worker dependencies, own futures and reap subprocess groups. | One cancellation must have the right scope. Never finish with an uncollected effect. |
| Effects | `actions`, `diffapply`, `repository`, `evidence`, `guards`, `secrets` separate overlay execution, publication, saved-file checks and review. | Successful generation does not verify a saved edit. Unknown delivery needs reconciliation. |
| Knowledge | `router`, `ranking`, `index`, `inspect`, `lsp`, `web`, `mcp` offer lexical, semantic, language-server, browser and connected tools. | Discovery is distinct from invocation. Read-only scope and frozen schemas must survive resume. |
| Continuity | `state`, `bridge`, `session_ops`, `session_search`, `spill`, `trajectory` handle JSONL replay, peer receipts, branches, FTS5 and exports. | A resume must reopen one journal. A peer receipt precedes deletion and a complete checkpoint precedes acknowledgement. |

## Evidence and work list

A local aggregate of 20 original journals showed 922 requests, 920 usage records, 918 responses, 44 compactions, 14 assignments, 10 shell-job events and 26 failures. These event kinds have different lifetimes. Their counts alone cannot diagnose lost responses. Private prompts, file contents, account details and IDs are excluded here.

Earlier changes separated the terminal and command layer (`da2613d`), isolated review helpers (`a70487d`) and hardened MCP schema checks (`be6cba7`). At this baseline `engine.cpp` still spans 4,719 lines and `terminal.cpp` 2,887. The large integration fixtures cover many features but some assertions stop at a status string or fingerprint. Focus splits on ownership boundaries and tests on the behavior observed at the next boundary.

1. Trace directive precedence and freshness from files to the actual provider inputs. Include workers, review, compaction, live edits and restart.
2. Reconcile paused goals, request identity, verification settings, priority and reporting after a clear or retry.
3. Exercise peer delivery, notebooks, jobs, worker independence and terminal status against the journal. Retest after integrating concurrent changes.
4. Reopen the installed executable and verify the published commit.

## Implementation comparisons

[Codex's plan handler](https://github.com/openai/codex/blob/main/codex-rs/core/src/tools/handlers/plan.rs) separates plan events from the tool response. [Gemini CLI's todo handler](https://github.com/google-gemini/gemini-cli/blob/main/packages/core/src/tools/write-todos.ts) validates a whole replacement list and limits active items. Both favor explicit state. Makorin already has a journaled list, so improve its consumption and visibility without adding a second task database. Parallel worker assignments have their own dependency and status model.

### Directive pass

The baseline compared the prompt fingerprint after rereading every file and returned the old object on a match. A volatile file edited in place still returned its original body after an explicit reload. The old worker prompt also placed the directive index after project guidance. Main and worker prompts now put directive priority immediately after the constitution, before the project, profile and skill guidance. One directory snapshot controls both the prompt and tool list at each round. A separate digest covers actual file contents. Reviewers receive bounded summaries and priority instructions because they cannot call tools.

### Goal pass

A blocked goal followed by process exit, resume and `/goal resume` opened a second request. The display objective omitted part of the original text. Even after success the first request remained pending. The command now selects the original pending ID and goes through retry reconciliation. A missing request cannot be recreated from display text. Goal limits and verification commands are recorded before inference, including on attempts interrupted before any pause event.

A cleared goal left an object in the monitor. Testing for its presence kept the goal badge and high priority active. The dashboard, supervision, command output and engine now share the same status predicate. Completed goals retain the intentional session priority until cleared. Explicit round ceilings also disable earned extensions and compose with stricter host limits.

### Concurrency and collaboration pass

A shell ID could be reused once its process finished. The journal merged the next start into the previous row, so the running process could inherit an exit code and output. Query also checked the journal owner before independently looking up a live monitor. Keep registration, observation and cancellation under the same job lock, reset a reused row, and never hold the lock while waiting for the shell. A separate worker must keep running when another job is cancelled.

Bridge deduplication needs a durable key, but its random suffix is unsuitable for deciding the order of previously recorded receipts. Replay now keeps pending keys in receipt order and discards processed keys from the queue while retaining deduplication tombstones. The bridge cannot reconstruct the exact send order of simultaneously queued files with equal timestamps. The guarantee begins at collection.

### Terminal plan

A running task has a journaled status, active wording and accountable worker or main agent. The existing task count alone does not tell a user what is happening.
Use Makorin's existing terminal font and information color. Keep emphasis on the current assignment, then its neighbors in the count.
Use the first available footer line with enough cells for the current task. Preserve spend, context, role and model fields and the full list in `/todos`.
