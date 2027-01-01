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

The same sample had 1,787 tool receipts. Shell, file reads, MCP and Git accounted for 986, 207, 141 and 140 respectively. Recorded turn outcomes included nine interruptions, four completions and three unverified results. The sample contained two mail receipts and no named directive reads or task-list events. These observations explain the emphasis on interruption, receipt recovery and instrumented fixtures. They do not establish why any particular turn stopped or how often users will adopt a feature.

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

### Second pass and regression checks

| Reproduction | Correction | Where to verify |
| --- | --- | --- |
| A single directive read worked. Asking for the list and body together produced two JSON nulls. The parallel dispatcher admitted the tool without implementing it. | Sequential and parallel calls share a snapshot lookup. Record complete and partial deliveries separately in emitted order. An unmatched parallel handler returns an explicit error. | [Restart and tool results](../tests/directive_resume.py) checks the exact content returned to the next model invocation and the new index after restart. |
| A live status file replaced by rename caused repeated reminders despite unchanged guidance. | Separate prompt identity from live body identity. Ignore the volatile inode, size and update time for the prompt. Track body digests for named reads and recheck unread versions at intervals. | [Directive scenarios](../tests/mini_features.cpp) replace the file each round, check the twelfth request, exercise empty and inline directories, and separate main and worker receipts. |
| A 24,000-byte request failed after compaction. The engine restored earlier exchanges up to the byte limit and then added an introduction to those exchanges. | Reserve the serialized introduction and separator first. Keep earlier untrusted excerpts separate from the fresh request. | The small-window case in [mini features](../tests/mini_features.cpp) checks a 4,096-byte target and the exact final user message. [Turn contracts](../tests/engine.cpp) exercise the provider size check. |
| Background status could survive a restart without a process. A reused ID could show another job's receipt. | Use the live monitor only while its registration and owner agree with the journal. An orphan is interrupted. Preserve terminal results and reset a reused row. | [Shell contracts](../tests/engine.cpp) cover pipe pressure, owner isolation, independent cancellation, actual exit codes, timeouts and reuse across resume. [Recovery](../tests/deepseek_harness.cpp) checks orphan status before cancellation. |
| A resize test could pass on the previous frame. Sending Ctrl-C immediately before suspend could also race the switch to cooked terminal input. | Check the distinctive worker label at both widths and observe the normal command prompt before suspending. | [Active terminal](../tests/active_terminal.py) drives a real tmux pane while a request is pending. [PTY cases](../tests/cli.cpp) verify restoration of input flags, synchronized output, keyboard editing and export. |

### Delivery review

A directive change used to append a new user message before a second compaction. This could displace a pending mail envelope or the latest tool exchange. A successful checkpoint might then acknowledge unseen mail. The reminder is inserted before the protected tail, only if it fits. If space is tight it contracts to one line or stays pending. A provider error leaves the previous manifest in force, so a removal can be announced on retry.

Compaction can reduce bytes without reducing the number of messages. The engine returns an explicit compaction signal. A named tool lookup also differs from delivery. The journal records a complete read only after the model request succeeds with that result present. A spill or clipped exchange gets a partial receipt. A scoped journal snapshot avoids copying every past worker's ledger on each inference.

### Operational boundaries

- **MCP and autonomy.** Use `makorin doctor` to check discovered servers. `/mcp NAME` inspects a schema. The project trust record, agent profile and read-only policy still apply. Discovery alone cannot establish whether a remote action would succeed. The [MCP fixtures](../tests/mcp.cpp) exercise connection reuse, interrupted discovery, schema changes, stdio and HTTP. Ordinary reads need no new approval from the directive feature.
- **Time and parallel work.** The main prompt receives host data at turn start. Workers receive their own launch snapshot alongside dependencies. A long task can refresh it with `resources`. An independent process may finish during inference. A required result still has to reach the next model request before completion.
- **Logs and notebooks.** The session ID identifies the append-only JSONL journal. Use `/notes` for decisions, `/todos` for current work, and `/history` for commands, changes, goal verification, directive reads, job transitions and peer dispatches. Redaction and size limits apply. Model-private reasoning is unavailable. Short excerpts and digests are evidence of recorded operations, never proof that an agent understood a file.
- **Review and delivery.** Goal review has a bounded repair path. The main prompt asks for a checklist and a verified or partial status for substantive requests. A requested response format takes precedence. The runtime retains the independent Unverified status when evidence is missing.
- **Maintainability.** Keep one directive priority string, one goal-state predicate and one snapshot lookup. Keep the parallel part free of journal writes. The large turn loop still owns scheduling, repair, message pairing and state changes. Moving a single branch without its policy and ordered receipt handling produced the parallel-read defect. Test both paths when introducing a tool.

Run the [offline checks](development.md#run-the-offline-checks) and repeat the PTY and loopback tests against the installed executable. Verify the installed executable matches the tested build and the published branch resolves to the reviewed commit. Keep private configuration, active processes and live journals outside the package.

### Test isolation

The sanitizer run for `ac77680` reached the 60-second CTest timeout inside a single process covering execution, background jobs, reliability, long goals and recovery. The output identified completed cases but gave no duration for individual families. The four `contracts_turns_*` processes retain the same timeout per process. A separate temporary workspace for the 103-round continuation and the fixed 12-round limit makes those tests independent of files created by shorter reliability scenarios. The aggregate `--suite turns` command still runs all four groups.

## Review of `cdff998`

Five areas were read against their callers and tests: tool effects, the turn loop, the terminal, providers with MCP, and persistence with `serve`. Every correction below has a regression check. Live provider calls were not made.

### Delivery checks

GitHub checks were red because one JSON example in `docs/mcp.md` was a fragment. That failure hid a second one: the packet test fixed its context window in bytes, so a longer constitution broke it. Size a fixture from the prompt it measures.

### Tasks and beliefs

The todo list was replaced whole on each call. An agent could drop open work by omission and then finish. The harness now owns the invariants:

- Stable IDs. An omitted open task is carried over. Only `completed` or `superseded` retires it.
- `blocked`, `failed` and `superseded` need a reason. Dependencies must exist, must not form a cycle and must finish first.
- One reconciliation prompt before the final answer, and before a goal pays for a review. A goal cannot complete over an open task.
- A claim can supersede another. Derived claims lose support and the tasks that cite them in `basis` reopen. Staleness from an edited file does not reopen finished work.

### Corrections by boundary

| Boundary | Failure found |
| --- | --- |
| Continuity | `/compact` closed an unfinished request. Cancelling a batch lost up to 12 rounds. Compaction dropped unread results behind a notice. A follow-up question overwrote a paused goal. Branches forgot Plan mode, models and pinned MCP digests. |
| Answers | A reply cut by the output limit returned only its last part. The Unverified report could overwrite a tool result. Text mode closed a request before checking its evidence. |
| Limits | Workers ignored the turn deadline and cost limit. Correcting a turn marked its workers as unreliable. |
| Effects | A diff hunk with short context could land on the wrong lines. Edits inserted LF lines into CRLF files. A hook descendant survived its timeout. |
| Providers | A gateway error inside HTTP 200 was not retried. Codex effort was always lowered to `high`. Gemini thinking tokens were not counted. An expired MCP session could not be renewed. |
| Interface | Long words split mid-line. Prompt history ended with the session. A full disk reported success. A `serve` session looked busy to its peers, then disappeared. |

### Security and trust

- A project `mcp.json` could set `read_tools`, `read_actions` or `pass_env`. The approval prompt never showed them, yet they waived review and forwarded credentials. Only the owner's configuration can set them now.
- Language servers inherited every provider key. They get the same scrubbed environment as hooks.
- A hook matcher outside the supported syntax loaded and never fired. It is now a configuration error.
- With a closed standard output, terminal text was written into the session journal.
- Long input could overflow the stack or stall in `std::regex`. Keep repeated groups out of patterns that see model or tool text.

### Follow-up fixes

- `Evidence::save` journals each effect once as `effects_added` instead of repeating the full list. Replay accepts both forms. A Makorin release before this change reads only the full form, so finish pending work before downgrading.
- A fence inside a here-document is file content in text action mode when the document closes later in the same block.
- A Git diff section without hunks (rename, mode, binary or empty file) is refused by name. It used to be dropped while the rest applied.
- An unknown spill ID reports the ID, not a private state path.

### Open items

- `engine.cpp` still holds the whole turn loop. Split it along the scheduling, completion and message-pairing boundaries, with the parallel-read tests in place first.
- Task ownership covers the main list only. Worker assignments keep their separate dependency model.
- A correction sent while a goal verify command runs waits for that command.
- Each provider request opens a new TLS connection. Reuse needs proof that curl cannot resend a POST.

## Review of a real goal session

A 20-minute browser research goal failed in ways the earlier tests did not reach. Its journal was replayed against the fixes. Regression checks are in [`loop_regressions.cpp`](../tests/loop_regressions.cpp) and [`follow_up.py`](../tests/follow_up.py).

| Seen by the user | Cause | Now |
| --- | --- | --- |
| A message typed during a turn did nothing. | Enter worked only after Ctrl-]. | Enter sends to the turn. A message that arrives too late becomes the next request. One the turn accepted and never read returns to the prompt. |
| A message after Ctrl-C lost the task. | It opened a new request, so reviewers judged the work against that one sentence. | It joins the cancelled goal. A paused goal still waits for `/goal resume`. |
| `go on` stopped at "Unverified effects". | An error reply from an MCP server was recorded as an unknown effect. | An error reply is an answer. `go on` continues past unanswered calls and refuses to repeat them. Changed files still need a decision. |
| Spend showed `$?`. | Prices loaded only when a model picker opened. | The first request loads them, and earlier calls are estimated once. |
| No subagents ran. | The directive said to wait for authorization, and nothing checked the request. | Asking for subagents authorizes them. The runtime reminds the agent until one starts. |
| Every page read took a reviewer call. | No browser action counted as a read. | The owner's `yunuschrome` page reads skip review. |
| Browser tabs were lost after Ctrl-C. | Cancelling stopped every MCP server. | Only a server with a call in flight stops. |

Two smaller changes: a listing such as `ls src; ls missing` that printed results no longer opens a failure to resolve, and an `mcp_call` without a rationale goes to the reviewer instead of failing.

Not covered: live providers and the real Yun servers. The OrcaRouter price fields come from its public documentation, not from a recorded response.
