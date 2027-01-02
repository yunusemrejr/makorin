# Following one request through Makorin

## Execution

The entry point resolves the physical current directory, loads the user's configuration, locks the session journal and registers with YunBridge. A resumed session restores its model selections before the first prompt. Page Up anchors the transcript while new output arrives. Resizing rewraps the text around that anchor. The in-app transcript retains up to 4,096 lines or 1 MiB. Older lines pass to native scrollback, whose limit depends on the terminal. Switching sessions starts a separate view and input history. Mouse selection stays with the terminal.

The main agent can use `ask_user` for an optional preference. Makorin prints the question and a proposed default and immediately returns an unanswered receipt. Type a message and press Enter to steer the active turn, or follow up later. Silence grants no permission.

`Engine::ask` sends stable instructions and tool definitions ahead of changing observations. It introduces project guidance as untrusted material. New conversations get recent notes and outcome excerpts from the same directory. Later turns start from the last checkpoint, which can include an unverified draft. An optional decision provider receives a short extract to select effort when `effort` is `auto`. A manually selected effort takes precedence. Only transports with the corresponding provider feature apply the hint.

Makorin asks the main agent, workers and reviewers to think in English. Progress updates and handoffs stay in English even when source material is in another language. The requested language still applies to the answer, code and delivered text. This is a model instruction. Makorin cannot inspect a provider’s private reasoning.

### Worker handoffs

A batch can contain up to nine assignments by default, with nine starts available across the turn. Up to three workers run concurrently by default. Each free slot takes the next ready assignment, even if another worker is still busy. Results return in assignment order. The journal records time from scheduling to each start in `queue_ms` and the duration of each started assignment in `elapsed_ms`. The scheduler validates the full dependency graph and file ownership before starting anyone. A cancelled assignment that never starts consumes no slot. A started worker counts even if it fails. Each report shows the remaining allowance. [Worker limits](configuration.md#worker-limits) control these separately. The main session supplies each worker with its task, model capabilities and the same snapshot of project guidance. A model declared with `tools: false` receives no tools. The engine rejects any calls it returns. Workers cannot recursively launch more workers. A worker can inspect files, test a change, edit through the same checks, record notes, and return findings. Every worker edit, including a single named shell output, receives an independent review against the original request and its specific assignment. Assign disjoint files. A lock serializes edits and each change compares the current contents with the expected source. Other applications do not participate in the lock.

The tool schema stays stable while worker starts remain. Once all starts are used, the next request omits `parallel`. A worker that encounters a failed operation gets its receipt ID and recovery instructions. With three rounds left, Makorin lists outstanding failures so the worker can explain any verified recovery before handing back its findings. If an operation remains unresolved, the final synthesis asks for partial findings and open receipts. The assignment still counts as failed.

Worker tasks may be strings or objects. In an object, `task` is the assignment, `scope` lists exact writable paths, `id` identifies the job, `deliverable` describes the expected result, and `check` specifies a command the worker must run successfully. Use one literal command for this check. Put multi-step checks in a test script. Each job is required by default. Set `required` to false only when a missing result is acceptable. A failed mandatory job stays open until the parent repeats it successfully or records a recovery with `resolve`. A worker's checks never replace the parent's check of saved changes. The event log distinguishes assignments, their outcomes and their enclosing tool call. Each assignment outcome records `report_returned`, `blocked`, optional `blocker_category`, and `objective_verified` (`fulfilled && report_returned && !blocked` without unverified/failed-check report markers). On failure, text after `Verified findings: `, `Partial findings: `, or `Findings: ` is preserved in `findings`.

Use `depends_on` to name prerequisite assignment IDs in the same batch. A failed prerequisite cancels its dependents. The scheduler rejects dependency cycles and overlapping writable paths. A specialist label describes the assignment. It does not grant write access. Use `"scope": []` to forbid direct edits and generated file outputs by that worker. Separate permissions govern external tools.

For example, the second worker below can read the first worker’s findings before choosing a test. The parent must still inspect the evidence.

```json
{
  "tasks": [
    {"id": "trace", "specialist": "investigator", "scope": [], "task": "Trace session recovery from the journal to the prompt."},
    {"id": "check", "specialist": "verifier", "scope": [], "depends_on": ["trace"], "task": "Find and run the regression test that exercises the reported recovery path."}
  ]
}
```

### Automatic change plans

The unit of work is one proposed batch of workspace changes. It can contain several files, including outputs captured from a shell command. A worker goes through the same publication path as the main agent. Existing approval rules for destructive, worker and large changes still apply.

1. Makorin validates the proposal against the current files. Before the first write it records an `edit_intent` with the recovery snapshot and a plan. Each step names the operation, relative path, old and new sizes, matching implementation requirements when known, and the minimum level of evidence. The rationale comes from the proposer. Makorin derives the operations and check levels from the actual batch.
2. After publishing the batch, Makorin reopens the destinations under the edit lock. It checks contents and permission bits against the intended files, or absence for a deletion. A mismatch or a partially published batch remains visible as an incomplete readback. Makorin preserves competing edits and records which paths it published.
3. The tool result tells the agent which checks are due. A readback never clears a required test. A subsequent edit reopens the affected checks.

Planning and readback use local operations. They add no model requests. No-op batches skip both. `/why plan` and `/why readback` show recent records. `/history edit_intent` searches the journal. External MCP actions have their own receipt rules and do not go through the workspace editor.

### How a turn finishes

Each nonempty publication advances the revision, including generated output, worker edits and partial batches. A check is a separate shell call against saved files. A direct assertion such as `test -s notes.txt` can identify its own target. For a suite, supply a rationale and the covered workspace paths. For example, a configured Python project can use this shell tool argument object.

```json
{"command":"python3 -m pytest tests/test_parser.py","checks":["parser.py"],"rationale":"Exercise the changed parser against the saved fixtures."}
```

Use a recognizable test or validation command. Simple observations and arbitrary labels do not count as proof. The runtime recognizes common runners, single-file assertions such as `test -s 'notes for release.txt'` or `test ! -e|-f|-d path`, syntax checks (`node --check`, `python3 -m py_compile`, `gcc`/`g++`/`clang`/`clang++ -fsyntax-only`, `tsc --noEmit`, `ruff check`, `go vet`, `cargo check|clippy`, `make check`, package-runner `check`/`lint`), fail-fast `&&` build-and-test chains whose setup/build prefix steps (`cd`, `mkdir`, `cmake`, `make`, `ninja`, compiler, `cargo build`, `go build`, `tsc`, or package build) end with a recognized runner or a newly compiled test binary, and up to four single-quoted heredoc scripts written under `/tmp/` (optional `set -e`/`-eu`/`-euo pipefail`, `cat > /tmp/<safe> <<'DELIM'` or `cat <<'DELIM' > /tmp/<safe>`) followed directly by a recognized functional test runner. Unquoted delimiters, destinations outside `/tmp/`, path traversal (`..`), unclosed delimiters, non-functional runners, and trailing extra commands remain `unknown` and capture no check stamps. List-only modes, dry runs and empty CTest results cannot verify an edit. For direct or trailing CTest checks, Makorin adds `--no-tests=error` when no policy was supplied and records the executed command. Syntax-only checks must name the source file they check.

Makorin compares file identity, mode, size and nanosecond timestamps before and after a check and again before accepting the final answer. If a verified path changes, a `check_invalidated` event reopens that path for inspection. This relies on filesystem metadata. A check cannot guarantee that the file will stay unchanged after the turn ends.

Unrecognized checks leave the paths unverified. A model can explain a failure by calling `resolve` with its receipt ID and a concrete explanation. This cannot clear an unchecked edit. For a deliberate negative diagnostic, set `expected_exit` between 1 and 123 and explain the rationale. That diagnostic has no verification credit. A successful rerun clears matching failures. The user still judges whether the selected tests cover the task.

### Built-in output review

For a standalone snippet, ask for the replacement source in the reply and say “without editing files.” Makorin reviews the returned code without requiring a file change. A request to edit a named file still needs evidence of the edit. Session receipts in source comments trigger a reader-boundary review (Q07). Put verification details in the accompanying report unless the code itself needs the example.

A backend request can also change a customer notice. Makorin considers the current request, the proposed answer, file types, saved text and tool receipts separately. For a changed file it compares the first available edit snapshot with the current contents and includes the span from the first changed line to the last. A worker's draft is checked within its assignment. The coordinator checks the combined saved changes after the workers return.

Run `makorin --constitution` to read the rules that start each chat request. The main agent, workers and independent reviewers receive these rules even when launched from another directory. Decisions and embeddings have separate, constrained payloads. On resume the runtime replaces saved system messages with the installed instructions. The journal records `rules_restored` when it finds a missing, duplicated or outdated prefix. The `rule_version` on chat requests identifies the compiled constitution and guide contents.

The native `quality_guide` tool accepts an area letter for an index, words such as `keyboard` for matching titles, or an ID such as `C03`, `H25`, `Q01` or `E46` for the full row. The [four guides](../README.md#built-in-reviews) cover visual design, sites, workflows, data, accessibility, writing, documents, trust, harness operation and engineering. A matched phrase or CSS rule can have a purpose. A reviewer accepting a flagged candidate must give an explanation for its ID.

### Directives discovery and prompt caching

Before building requests, Makorin scans `~/.config/makorin/directives/` (and any configured `directives_dirs` per [directive configuration](configuration.md#directives)) for regular `*.md` files. In the default `"index"` mode, it formats a compact, deterministic Directives Index containing each directive's name and one-line summary (extracted from a leading `Scope:` or `Summary:` line in the first 12 non-empty lines, YAML frontmatter `scope`/`summary`/`description`, first prose line, or first heading) instead of dumping every directive body into context.

Applicable owner directives take priority over skills, project files, profiles and guesses about intent. Main agents and workers are instructed to read them first, within the explicit request and existing authority limits. Tool-free reviewers receive a bounded summary and must flag missing guidance that affects a verdict. These reminders cannot guarantee model compliance.

The native `directive` tool returns a list or a named body. A successful request carrying the complete named result records `directive_read` with the agent, filename and content digest. A preview or shortened result records `directive_partial`. Use `read_spill` or the receipt's `output` ranges for the remainder. A list or failed lookup supplies no read receipt. Concurrent reads share one snapshot and record receipts in call order. The reminder state advances only after a successful provider response. The runtime checks for unread versions every twelve model requests per role and revisits guidance after compaction. Replacing a volatile file with the same summary refreshes its body without triggering repeated notices.

The index sits in the stable prompt prefix across ordinary turns, compaction, `/goal` review, and `parallel` worker prompts so repeated requests preserve provider prompt KV caching. Because directory entries and summaries are sorted deterministically, unchanged directive sets produce byte-identical prefixes; adding, editing, or deleting a file triggers hot-reload at the next safe boundary (or immediately via `/directives reload`). Agents open full directive text on demand through the native read-only `directive` tool without mounting `$HOME` into bubblewrap. Files marked `<!-- AUTO-GENERATED & AUTOMATICALLY UPDATED FILE` are treated as volatile so live updates stay fresh without destabilizing cached static guidance.

A new application request brings in setup, usage and verification checks. Makorin looks for a root README, CONTRIBUTING.md and documentation indexes in `docs/`. Review includes short excerpts and checks that the files stayed current. Without a readable, nonempty project guide the reviewer must resolve Q01. A one-off example can justify an exception. A README alone cannot prove that its directions work. Actions, reference identifiers, requested browser origins and edit citations help the reviewer distinguish a lookup from applying it.

For relevant work the configured review model, falling back to the main model, receives a separate tool-free request. It includes the applicable pattern index, selected examples and edits, and the redacted output under review. Browser action reviews for `yunuschrome` include `actor_owned_tabs` when the acting role owns open tabs from prior `action: "open"` calls (removed on `action: "close"`). Engineering and harness checks include recent tool receipts (scoped to the acting role for workers, including `directive` names, and excluding other roles' receipts), available MCP servers and worker information. Delegation, MCP calls and peer messages also trigger harness review. When research is paused or edit focus is active, local `yunuschrome` verification (`help`, `status`, `tabs`, `close`, `file://`, `http(s)://localhost`/`127.0.0.1`/`[::1]` URLs, and actions on actor-owned local tabs) remains permitted, post-edit `output`/`read_spill` recall is allowed once no matching edit is pending, and `ResearchGate` clears after a saved edit lands. Milestone decision checks receive `research_paused: true` and clamp contradictory `retrieve`/`delegate: "yes"` advice to `"no"`. These requests use the normal model budget and context limits. A simple unrelated question needs no extra inference.

If several changed files exceed the reviewer’s context together, Makorin plans smaller requests before starting review. Each request keeps whole artifacts, the review rules and the corresponding candidate IDs. All parts must pass. A single oversized artifact still needs a larger review context.

A malformed output or goal verdict gets one request for valid JSON under the same budget. An invalid action approval still fails closed. A repair verdict names a pattern and returns findings for correction. A blocked verdict returns the missing evidence to the agent for another attempt. An unchanged rejected submission cannot earn a pass by resubmission. Up to two repair prompts fit within the existing round limit. Repeated rejected material, an unavailable review, an unexplained candidate, a changed file during review or an oversized request leaves the task **Unverified**. Inspect `/why output review` and `/retry list`. Edits already on disk stay in place. Review runs before completion and cannot undo external actions. It evaluates supplied evidence and cannot independently see a running interface, validate an unsupported claim or guarantee detection of every defect.

### Provider cutoff and empty-reply recovery

When a provider stops at its output limit (`finish_reason == "length"`), Makorin classifies the truncated completion as `thinking` (no text or tool calls), `text` (nonempty assistant text), or `tool` (truncated tool call array). It never executes a truncated tool call. If rounds remain and the turn is not interrupted, Makorin retries up to **2 times** with a targeted continuation prompt:

- `thinking`: asks the model to think more briefly and emit its answer or next tool call.
- `text`: appends the partial text as an assistant message and asks the model to continue without repeating.
- `tool`: tells the model the call did not run and asks it to split the work into smaller calls.

When a reply completes with neither text nor tool calls (outside replan mode), Makorin requests continuation up to **2 times** before accepting the turn result. Any reply containing text or tool calls resets both retry counters. Both recoveries log `supervision` events under phase `provider recovery`.

### Which changes reopen verification?

A shell check can name up to 100 paths in `checks` and up to 32 extra files in `inputs`. Use `inputs` for headers, imported modules, fixtures, test files and nested manifests. They do not earn credit as tested edits. Declared inputs must be readable regular files in the workspace. The same rules apply to background checks. A required worker check also tracks its assigned file scope.

For functional checks Makorin watches local files in the first two command words, such as `sh check.sh`, and common root manifests and lockfiles for CMake, Make, Cargo, Node, Python and Go. It compares file identity, size, mode and timestamps before and after a check and again before completion. It cannot discover every transitive import or external dependency. Declare relevant files explicitly. See [regression controls](actions.md#regression-controls) for an example.

A changed input invalidates the affected receipts and reopens covered edits. The journal retains the earlier result. Check `/knowledge` for stale observations and `/why` for invalidations. A test-only task can also lose its passing receipt. The active task view holds 256 recent receipts. Reopening an unfinished request requires fresh checks on its changes.

### Goal review and repair limits

`/goal TASK` starts goal priority for the session. The current task, steering corrections and subsequent requests carry `important` in `/requirements`. Resuming the journal restores that priority. The compact goal context contains the objective and excerpts of the six most recent follow-ups and applied corrections. Use `/history` to inspect older instructions. A later `/goal` sets the current objective. Ordinary requests in a fresh session use `standard` and still need proof for their changes. `/intelligence` shows the session mode. Informational commands such as `/usage` do not start a review.

Goal mode adds the following lifecycle controls:

- **`goal_done` tool**: Available to the main agent only during an active `/goal`. Accepts nonempty `evidence` (redacted and clipped to 4,000 bytes) that is passed into independent review as `goal_done_evidence`.
- **Sandboxed `--verify` gate**: When `--verify CMD` is configured, Makorin runs `CMD` inside the offline bubblewrap shell (300-second timeout) before blind `goal_review()` when the current revision has not yet passed it. A nonzero exit or termination feeds up to the last 4,000 bytes of combined output back to the model and keeps the loop running. Three failures in a row without an intervening tool call stop the goal as **Unverified**; a passing run records a `goal_verify` event and supplies `verify_command` evidence to `goal_review()`.
- **`BLOCKED:` pause**: If the main agent's final answer contains a line starting with `BLOCKED:`, `BLOCKED [category]:`, or `BLOCKED (category):` (outside fenced blocks), Makorin classifies `blocker_category` (`user_decision`, `environment`, `provider`, `verification`, or `policy`), logs goal status `paused`, marks the turn unfinished and returns the message so the user can unblock it. `goal_is_active()` treats only empty or `"active"` goal status as active (not `"paused"` or `"cleared"`). Standalone answer-only follow-up questions (`deliverable == "answer"`) run independently of a `"paused"` goal. In `todo_write`, a `blocked` task with a nonempty `reason` is treated as settled and excluded from `open_todos`.
- **`/goal status | resume | clear`**: `status` shows the saved goal record; `resume` retries the original pending request with its full text, corrections, effect checks and recorded limits. It will not recreate a closed request from the abbreviated objective. Use `/retry list` to select another request if needed. `/goal clear` resets session priority without deleting saved work. It records status `cleared` and sets a one-turn `GOAL_OFF` boundary (`Goal mode is off (status: cleared by user)...`) on the next prompt so earlier goal instructions no longer apply unless the user resumes the goal.

A goal starts with 96 rounds by default. Goal `--max-turns` and configured `max_rounds` disable automatic extensions. When both apply, the smaller ceiling wins. In the last eight rounds Makorin can add 48 more (up to six extensions) when the turn has saved distinct new file content, verified distinct content, completed a worker batch or increased the number of fulfilled requirements since the previous extension. Ordinary requests start with 48 rounds and earn 24 at a time. In either mode, four distinct successful observations can earn one discovery extension when no requested edit is pending. A further extension requires sustained inspection since the last extension, with 12 fresh read or inspection results for ordinary work or 24 for a goal. Further extensions require milestones; edit-revert cycles back to previously seen file content do not qualify. Empty reads beyond EOF, repeated output, resource samples and job polls do not qualify. Use `/why goal progress` or `/why turn progress` to inspect these decisions. Set `max_rounds` for a fixed ceiling or `budget_usd` for session spending control.

When the main agent proposes a final answer, the runtime checks evidence and stale observations. A goal adds a review of the request, corrections, saved work and deliveries. A [configured reviewer](configuration.md#model-roles) can independently inspect the evidence before the main agent sees its findings. An initial repair finding prompts a focused correction and fresh verification. A new revision requires another review. Repeating an answer cannot clear a repair finding.

Each version of a request allows at most two goal review passes. An in-flight correction cancels outstanding shell jobs, reopens the tool phase and starts a fresh review of the corrected work. Earlier receipts, spending and worker limits carry forward. The second is for checking revised work or new passing evidence. After pass two, the runtime keeps tool definitions in the prompt prefix for cache stability while rejecting any additional tool batch before dispatch, including delegated changes. A further revision, an unresolved finding, a blocked or unavailable independent review, or too few remaining rounds for review leaves the request **Unverified**. Use `/why goal review` and `/retry list` to inspect what remains. Verification reminders are limited to one per revision, with a total of one in ordinary mode or two in goal mode. The existing round and spending limits always take precedence. A retry starts a fresh attempt. For the active unfinished goal or a sole pending request, a standalone `go on`, `continue`, `resume`, `keep going` or `proceed` has the same effect as retrying its ID. Makorin reunites pending continuations from older journals with their original goal, including their saved paths and unresolved failures. If several requests are pending and no active goal matches, choose an ID from the list. An apply-only follow-up such as `just apply it` can rejoin an interrupted or unverified implementation for the active goal or a single pending ordinary request. If the saved files conflict, review the changes and use `/retry ID` to choose how to continue. Continuing grants no new permission to repeat external actions.

A separate proposal review can inherit the main model. The journal records the actual role and model for each request. When the same read, search, inspection, resource or peer lookup repeats without progress, the loop returns a skipped receipt for the duplicate while other actions in its batch can still run. Four consecutive batches made entirely of duplicates trigger a planning step with tools withheld if time remains and no job is pending. Repeating the same rejected actions after replanning keeps the request open for recovery. Duplicate note writes are suppressed. The read, Git, peer and resource tools accept a polling deadline of 1–60 seconds through `poll_seconds`. When a consecutive polling window expires, Makorin returns a non-fatal `polling_deadline_reached` tool result so the turn can continue instead of aborting. An intervening non-polling round, revision change or user steering starts a fresh polling window, subject to a per-revision ceiling. Round and spending limits continue to apply.

### When a tool loop stalls

In Build mode, Makorin tracks whether a requested workspace edit has reached disk. A different search result does not satisfy that requirement. When you name a file, the saved path must match. For a static HTML update without a filename, a scratch text file cannot stand in for the page. Verification still requires a separate check of the saved work.

While an edit is pending, Makorin redirects the agent to implementation after any of these events.

- The team makes 16 lookups across workspace or web searches, browser and search integrations, history searches and receipt reads.
- The main agent makes 32 local inspections, including shell calls without a saved change or functional test.
- Two worker batches fail or return partial results.

New surveys and delegation pause. Local file reads, lexical search, edits and checks remain available. Up to four receipt reads can finish the edit; more receipt reads that still do not save the page are refused, the same as another search. A matching save resets the counters. After six more main tool rounds without a matching save, Makorin returns **Unverified** and keeps the request available for retry. Use `/why progress` to see the redirect. Research-only requests retain their ordinary round and discovery limits. Web lookups, browser calls, history searches and failed worker waves do not earn an extra round window, and a file that is not the requested page does not count as progress.

An explicit `stop searching`, including `PLEASE STOP SEARCHING MORE and apply`, takes effect at the next tool boundary. It also suppresses automatic research on retry. Replaying or resuming the original goal text does not clear it, even when that text itself allowed browsing. `JUST FRICKING APPLY` and `just apply it` continue that same unfinished goal instead of opening a new one. A later `you may now browse` lifts the user restriction (and resets the per-turn built-in `web_search` DuckDuckGo HTTP 202 bot-check circuit-breaker). Refused tool calls distinguish an explicit user stop (`"Research paused. Stopped by user request."`, `pause_source: "user"`) from the automatic research throttle (`"Research paused. Stopped by automatic research throttle."`, `pause_source: "auto"`). Immediately on the first built-in `web_search` DuckDuckGo bot-check cooldown (`!search_available()` or `web_search_bot_blocks > 0`), built-in `web_search` is paused and omitted from tool specs unless a search MCP server is configured; blocked calls include remaining seconds and the UTC ISO reactivation timestamp. The broader `work offline` rule additionally limits non-research integrations. Stopping a search never grants permission to write or publish.

For user-configured `yunuschrome::chrome` calls, Makorin tracks tabs opened by each actor (`open` creates ownership, `go`/`navigate` updates URL, `close` and `not_found` errors remove it; `tabs` listings never confer ownership). Actor-owned `switch` and `close` calls (without `steps`, `js`, or `force: true`) skip the LLM action reviewer and record `actor-owned browser tab`. Other browser actions include `actor_owned_tabs` in the review payload; routine reversible edits and actor-owned `open`/`go`/`navigate`/`eval` calls use `medium` review effort while removals, truncations, `git publish`, non-owned tabs, `force: true`, and page interactions stay `high`. Worker rounds spent solely on non-duplicate `directive`, `mcp_list`, or `resolve` bootstrap calls grant up to 8 bonus rounds so mandatory bootstrap does not exhaust the 16-round work budget. Strict `&&` chains of recognized checks (including `node --check`/`-c`, `python3 -m py_compile`, `test ! -f/-d`, and `verify_*`/`check_*` scripts) union checked paths at the weakest segment level.

The same subject investigated again with no new evidence is refused, including after an exact redirect of a duplicate call and after repeated browser scripts. A reworded call or a second worker assignment does not start that research again. A queued correction to stop searching cancels the next search before it is approved. A failed shell at an unknown level, with no covered paths, is not stored as a gating check. A worker that stops because of open receipts or the 16-round limit still returns the findings it verified. Compaction keeps the goal, later corrections and those findings, and the compaction record does not drop to zero retained prior messages while they exist. Retrying the same goal keeps that stop and does not dispatch the same research again.

A required worker that already failed because it hit its round limit, left a browser call unresolved, or never wrote its deliverable is not started again for that same task. Plans, tool rationales and worker handoffs stay in English. Quoted page or source text is left as written. Persistence probes and ad-hoc verifiers named `probe_*.txt`, `test.txt` or `verify_*.js` are not written into the project and do not satisfy an edit. Removing one of those files is still allowed. A project file that merely contains the word probe, such as `health_probe.cpp`, is not one of these probes. A check with an unknown level, an empty scope, or exit 0 on an unscoped command is not a pass. Prose `resolve` cannot clear a failed page edit, including one whose before-text is missing, unless a real check of the saved files has passed. Compaction keeps the latest correction and a verbatim slice of the file text the next edit needs.

Each agent keeps the last 64 distinct result fingerprints for its current loop. It discounts volatile timing fields, resource readings and unsupported assertions. A new observation, changed revision or increase in fulfilled requirements resets the quiet interval. After two quiet tool rounds, the next request includes a suggestion to try another explanation. At five it asks the agent to reassess blockers. The existing repeated-call guard and spending limits remain in force.

A timed poll or inspection of a pending background job has its own waiting state. Starting a job and receiving its result also break the interval. Use `/health` for the latest signal and `/why progress` for the sequence, including reported tokens and how many rounds had prices. These are indicators of repeated output. A new error may be useful, and a different output can still be irrelevant.

### Verification levels

`/verify` shows the current minimum. `/verify auto` restores automatic selection. Makorin normally requires a functional check for recognized source files. A file existence test alone can establish that a new document was saved. Read the document to judge its contents.

The levels in increasing order are `existence`, `structural`, `functional`, `behavioral`, `integration` and `requirement`. Syntax checks and formatting checks establish structure. For stronger evidence, set `minimum_verification` and map a recognized test command to the level its tests actually exercise. The command string must match exactly.

```json
{
  "minimum_verification": "integration",
  "verification_commands": {"python3 -m pytest tests/integration": "integration"}
}
```

A label describes the intended scope of a suite. Inspect its assertions and the recorded result before relying on it. The journal’s `check` event gives the level, accepted paths and any paths still requiring a stronger check.

Run test commands directly, such as `make test` or `make -s asan-test`. For a combined check use `set -e` followed by the two Make targets on separate lines. Piping through `tail` can mask a failing exit status. Makorin recognizes summaries such as `All 7 tests passed.` and records the actual process exit separately.

### Trace a conclusion

Start with `/requirements` for the latest task breakdown. Use `/graph` to follow a requirement to its receipts and `/knowledge` to look up a path or receipt ID. The breakdown is inferred from the prompt and can miss distinctions between tasks. Compare the actual files checked with the user’s request.

An **observed** record describes a tool result. Read its status before drawing a conclusion. **Retrieved** text can come from a worker, history or an external source. A **derived** claim cites observation IDs. **Assumed**, **contradicted** and **unknown** identify claims that need further evidence. A changed file or stale source can invalidate an earlier conclusion. Read the current file and repeat the relevant check before reusing it.

### Request size and retained output

The request-size check includes tool definitions and the transport wrapper. When `context_bytes` is omitted, Makorin defaults to 180,000 bytes and scales conservatively up to 480,000 bytes when a model declares a context window above 128,000 tokens. An explicit `context_bytes` value is honored verbatim and also applies to the first request. If the main request cannot fit, Makorin skips automatic effort selection. If a model declares a token window, the engine reserves `max_output_tokens`, the model's declared `max_output` (capped at one quarter of the window and 16,384 tokens), or one eighth of the window up to 4,096 tokens, then estimates two bytes per remaining token. This conservative approximation can reject a request that a particular tokenizer could fit. The smaller bound applies. A request that cannot fit stops before dispatch with a size explanation.

Compaction preserves the active assignment, evidence, unresolved failures, structured `todos`, and complete call groups. Workers keep the initial assignment with its bounded dependency reports. When space permits, the main conversation retains excerpts of recent user requests and corrections as historical context. A restart clears that context. An oversized call group can become an excerpt with receipt references. The journal keeps tool results. All completed shell results, including short diagnostics and background jobs, and other large outputs are also retained for the `output` tool. It retrieves results by receipt ID and byte offset, including after resume. Follow the returned `next` offset so you stay on a UTF-8 boundary. The private SQLite store under `receipts/` shares identical redacted bodies within a session. It accepts up to 8 MiB per result and retains at most 4,096 references and 64 MiB of unique payloads per session. These limits exclude database overhead. A result may be evicted. Search `/history` or inspect an export if it is no longer available. A helper's extract is labelled unverified. `request_bytes` records the submitted payload size and `message_bytes` the message array alone.

Token estimation is CJK-aware: ASCII prose uses a configurable `bytes_per_token` ratio (default `3.5` for `gemini/` models, `4.0` otherwise), ASCII punctuation uses `0.6`, CJK/fullwidth codepoints (`U+3000–U+9FFF`, `U+F900–U+FAFF`, `U+FF00–U+FFEF`, `U+20000–U+2FA1F`) use `0.5`, and other non-ASCII codepoints use `1.2`. `TokenCalibrator` adjusts subsequent estimates per model by the ratio of actual reported input tokens to the last raw estimate, clamped to `[0.5, 3.0]` and reset whenever the active model changes.

### Plan mode, custom profiles, and todos

- **Plan/Build mode lifecycle.** Use `/plan` to enter read-only Plan mode and `/build` (or approved `plan_exit`) to return to Build mode. Transitions emit a `mode_changed` journal event (`mode`, `plan_path`) and restore across session resume without truncating an existing plan file. While in Plan mode, a default-deny allowlist permits only read-only tools, `plan_file`, `plan_exit`, `todo_write`, `ask_user`, non-mutating `git` views, and `shell` calls without `outputs`. Parallel workers inherit read-only enforcement and must omit `scope` or set `"scope": []`. Leaving Plan mode via `plan_exit` requires a non-empty plan file and explicit user approval.
- **Custom agent profiles.** Use `/agent` to list discovered profiles and `/agent NAME` (or `/agent default`) to switch. Switches emit an `agent_changed` journal event and replay on resume. Profiles can only narrow available tools via `exclude_tools`—never grant permissions. The shared `tool_excluded` predicate enforces exact names, linear-time `*` globs, and `__`-delimited namespace prefixes (e.g., `mcp__git` matches `mcp__git__list`, while `write` does not match `todo_write`) consistently across tool schemas, prompt assembly, and `Engine::tool()`.
- **Structured task checklists.** `todo_write` persists the current list through a `todos` journal event, replays it on resume, emits it to `serve` clients, and formats it into compaction summaries. Inspect it anytime with `/todos`. Before accepting an answer in Build mode, Makorin checks the list once if the turn changed it or a goal is active. Open tasks prompt one reconciliation. A goal with open or blocked tasks then stays **Unverified**. An ordinary turn finishes and reports them.

Use `/context` to inspect estimated or last-reported token usage alongside the active compaction threshold and byte/token breakdown (system prompt, local tools, MCP tools and conversation). Run `/compact` to compact the active conversation immediately and write a checkpoint; it requires more than two messages.

Auto-compaction runs when serialized bytes exceed the budget or when the main agent's last reported input tokens exceed the active threshold (`--autocompact`, per-model `config.json` `"autocompact"`, or the default `max(10000, input_limit / 4)` clamped to `window - max_output`). Use `/autocompact [TOKENS|default]` to view, persist or clear the per-model threshold (minimum `10,000`; accepts `k`/`m` suffixes, commas and underscores). If a token-triggered compaction does not shrink the conversation, Makorin backs off and waits until reported input tokens exceed `1.2 ×` the failed token count before trying again. A successful compaction or `/compact` clears the backoff.

### Project memory and `/dream`

At turn start, if `memory/INDEX.md` exists in the workspace root as a regular non-symlink file inside a non-symlink `memory/` directory, Makorin injects a redacted 16,000-byte excerpt as untrusted context alongside workspace `/note` records. Use `/dream` to run a maintenance turn that reads `memory/INDEX.md`, every file it routes to and `/notes`, merges duplicates, removes facts superseded by the codebase (keeping unbuilt plans), tightens wording and summarizes what changed.

## Receipts and recovery

Under `$XDG_STATE_HOME/makorin` (normally `~/.local/state/makorin`), each workspace has a directory marker and private per-session JSON Lines files. Each record has a schema version, millisecond Unix time, session ID, type and data. Use the session ID to correlate requests, responses, calls, tool results, notes, usage, reviews, errors and checkpoints. Subsequent `evidence` events delta-encode `failures` via `failures_added` and `failures_removed` (replay remains backward-compatible with legacy full `failures` maps). The CLI also records assignment IDs and resource samples. Model reasoning that a provider does not return is unavailable.

A checkpoint saves the conversation. Its `complete` field distinguishes a finished request from a saved, unverified draft. The first checkpoint and any rewritten conversation prefix store all messages. When the previous conversation is an exact prefix, a `checkpoint_delta` stores the prior message count in `data.base` and only the additional messages in `data.messages`. Replay requires the current count to match the base. A changed system prompt or a compaction can cause a new full checkpoint.

Keep the journal and its snapshots together. An export preserves ordered events including deltas. It does not copy snapshot files. Readers older than 0.4 cannot distinguish an incomplete checkpoint from a completed request or track multiple pending requests.

### Choose a recovery action

Long main turns save a checkpoint every 12 rounds at a complete tool boundary. An inference failure after earlier rounds also saves the paired conversation. MCP and peer operations carry a separate dispatch record. A rejected proposal cannot create an unknown external effect. A dispatched action without a receipt still requires reconciliation. Earlier journals without this distinction retain conservative recovery.

Use `/retry list` for pending **request IDs** inside this session. `makorin resume` takes a **session ID** beginning with `mk-`. An unrelated question does not clear a pending request.

| Situation | Command | What happens |
| --- | --- | --- |
| A request stopped before finishing | `/retry ID` | Reconcile recorded snapshots against the workspace. A conflict pauses the retry before repeating work. Bare `/retry` selects the most recent pending request. |
| You inspected the conflict and want to continue | `/retry ID resume` | Continue with checkpoint context, the original request and the recorded effects. |
| Earlier conversation is misleading | `/retry ID restart` | Start fresh conversational context with the request and its recorded effects. |
| You no longer want this request | `/retry ID abandon` | Close just this request. Previously saved files stay in place. |

If a local edit lost its acknowledgement, Makorin matches its operation ID to the saved plan and checks every destination against the snapshot. A complete match lets the main agent resume with fresh checks. A partial match, an older record without the ID or a reported disk sync failure still needs inspection. Matching content alone grants no permission to publish.

Continuing can run more tools. Inspect `/git patch` and `/history` first. An external operation can succeed before its receipt reaches the journal. Check the destination before sending it again. Makorin may block a repeat while the outcome is uncertain.

### Exit status

For `-p` and piped input, test the exit status before using the answer.

| Code | Meaning |
| --- | --- |
| `0` | Successful command or completed turn |
| `1` | Error, including a failed direct Git command or exhausted model loop |
| `2` | Unverified answer or empty one-shot input |
| `130` | Interrupted with Ctrl-C |

A later successful line in the same input stream does not clear an earlier failure. A direct `/git` also reports Git’s own exit code in its JSON. In a terminal, a command error returns you to the editor.

### Headless JSON output

With `-p`/`--print` or `--goal`, pass `--json` to emit a single JSON summary object. Unpriced runs report `"cost": null`; priced runs round `cost` to six decimal places. Valid `status` values are `"done"`, `"paused"`, `"unverified"`, `"error"` and `"interrupted"`.

```json
{
  "status": "done",
  "verified": true,
  "session": "mk-0123456789abcdef",
  "cost": null,
  "turns": 3,
  "note": "",
  "answer": "All checks passed.",
  "exit_code": 0
}
```

### Reading a receipt

A torn last line is preserved separately before recovery. Malformed complete records stop replay. Journals and snapshots are private, but even a redacted export can contain source, private paths and tool output. Review it before sharing. Export currently accepts journals up to 256 MiB.

Run `/export ~/session.jsonl` inside Makorin with a fresh filename for the full JSON Lines journal, or `/export ~/session.traj.json` (or `-o ~/session.traj.json` on launch) for a redacted `mini-swe-agent-1.1` trajectory file with model stats, exit status, and linear messages. Browse saved `.traj.json` files, directories of trajectories, or workspace session IDs step-by-step from the terminal with `makorin inspect TARGET` (keys `h`/`l` step, `0`/`$` jump, `j`/`k` scroll, `H`/`L` switch file, `r` toggle reasoning, `R` reload, `q` quit; `--summary`, `--step N`, `--json`, and `--no-reasoning` for scripts). Then, in your shell, use `jq` to inspect the JSONL sequence without dumping the full source or arguments.

Sandboxed shell commands run with non-interactive environment defaults (`PAGER=cat`, `MANPAGER=cat`, `GIT_PAGER=cat`, `LESS=-R`, `PIP_PROGRESS_BAR=off`, `TQDM_DISABLE=1`) and bounded head+tail capture so long build and test logs keep both initial context and trailing errors on UTF-8 boundaries along with the exact `elided_bytes` count.

```sh
jq -c 'select(.type == "call" or .type == "tool") |
  [.request_id, .attempt, .data.role, .data.id, .type,
   (.data.call.name // .data.tool), .data.outcome.status]' ~/session.jsonl
```

Pair `call` and `tool` events by `data.id`, Makorin’s receipt ID. The provider’s ID appears in `call.data.call.id` and `tool.data.call_id`. Concurrent workers can interleave their events. A direct `/git` inspection has a standalone `tool` record with role `cli`. For a model edit, look for the following evidence.

| Event | What it establishes |
| --- | --- |
| `edit_intent` | A snapshot and proposed paths exist. Publication may still fail. |
| `edit_file`, `edit_result` | Check the recorded paths, `applied` and any `uncertain_paths` for partial publication. |
| `check`, `check_invalidated` | Compare the checked scope and revision with later changes. A passed check can become stale. |
| `turn_outcome`, `checkpoint` or `checkpoint_delta` | Inspect the outcome and the checkpoint’s `data.complete` flag. An interrupted attempt can end without a checkpoint. |

At session start (`start` and `resume` events) and in `resources()`, Makorin records both `version` (`MAKORIN_VERSION`) and `revision` (`MAKORIN_REVISION`). The main request and each worker handoff carry a host snapshot with the Makorin version, revision, Unix time in milliseconds and resource readings. The `resources` tool refreshes the snapshot. These readings describe the host at observation time.

Use `/todos` for the session plan. The main agent updates the list with `todo_write`. Unfinished tasks stay until they are completed or superseded. A bounded summary follows later requests, compaction and goal review. Use `/notes` for explicit notebook entries. `/history` includes recent prompts, tool calls and results, reviews, assignments, applied paths, commands, notes, goals, task lists, shell jobs, directive reads, peer dispatches, failures and summaries. Both accept a literal filter and show recent entries first. A new conversation retrieves notes and summaries as untrusted context. Session previews scan backward in blocks so that a large tool response cannot hide an unfinished prompt.

### Session branching, titles, FTS5 search and output spills

- **Non-destructive branching:** `/fork [TURNS]` copies history up to a user-turn boundary into a brand-new `mk-...` session while leaving the parent journal intact. Branches keep the selected models, Plan or Build mode, active agent and pinned MCP tool digests. A full fork also keeps its tasks. `/rewind [N]` creates a rewind child omitting the last `N` user turns (default `1`); runtime cues and corrections inside a turn are not counted. Both close any dangling `tool_calls` with balanced synthetic tool results and record durable `session_lineage` and `session_seed_end` events. Use `/lineage` to view the workspace tree.
- **Sanitized titles:** `/title TEXT` pins a user-authored title after stripping ANSI/CSI/OSC, C0/C1 and Unicode bidi control sequences, truncating on UTF-8 code-point boundaries and redacting secrets.
- **Cross-session FTS5 search:** `/search-sessions QUERY` and the `session_search` tool maintain an incremental SQLite FTS5 index (`search.sqlite`) with weighted BM25 ranking (`title`, `prompt`, `response`, `tool_call`, `tool_result`) and lineage deduplication so forked sessions do not duplicate inherited parent hits. Turns removed from model context by compaction stay searchable. A damaged index is rebuilt from the journals.
- **Private spill store:** Main-agent tool results (excluding `output` and `read_spill`) larger than `spill_inline_bytes` (default 18,000 bytes) are redacted with the linear credential scanner and written privately (`0600`, `O_CREAT|O_EXCL|O_NOFOLLOW`) under the workspace state directory. The model receives a UTF-8-safe head/tail preview and `spill_id` to inspect slices or search matches via `read_spill` or `/spills`.
- **Compaction and repeat guards:** Compaction uses an O(N) prefix-sum balanced tool-pairing scan so retained history never splits an assistant `tool_calls` entry from its matching `tool` results. It deduplicates preserved corrections by event ID (and normalized text, treating 400-byte matching prefixes of clipped variants as duplicates), excludes prior compaction summary wrappers (`Earlier context (`, `Earlier user requests (historical context only)`, `Earlier conversation summary`, `Earlier excerpts (untrusted)`, `Earlier tool exchanges for context.`), keeps the active assignment separate from historical summaries, and records `"compaction"` event metrics: `before_bytes`, `after_bytes`, `removed`, `retained_prior_messages`, `unique_original_retained`, `distinct_corrections_retained`, `duplicated_summary_bytes`, `original_messages_removed`, `messages_reconstructed`, and `net_message_reduction`. A canonical repeat-tool guard emits graduated advisories at 3, 5 and 8 consecutive identical calls.
- **Built-in web search cooldown:** `src/web.cpp` exposes `search_available()`, `search_cooldown_remaining_seconds()`, and `search_reactivation_iso()` with a 10-minute cooldown and ISO UTC reactivation timestamp after DuckDuckGo HTTP 202 or bot-check challenges. Immediately on the first bot-check cooldown (`!search_available()` or `web_search_bot_blocks > 0`), the turn loop hides built-in `web_search` from tool specs (unless a search MCP server is configured) and returns the remaining seconds and reactivation ISO timestamp on blocked calls.

Recent history retrieval merges events by timestamp from the newest 2 MiB of each of up to 12 recent journals. Only summaries backed by a complete checkpoint enter recall. The full journal remains available for inspection. `/cleanup` reports current sizes of changed files and flags large files and common scratch names for review. It never treats a suffix as permission to delete a file. Keep the snapshots until the edits are verified. See [workspace actions](actions.md).

## Understanding usage

A round counts a received model or embedding result. A billed HTTP response with invalid tool arguments or a truncated finish still contributes its reported usage before the error is returned. A transport failure that returns no receipt leaves the price unknown. The terminal shows `$?` or adds `+ ?` to any known total. Input and output counts include all roles. The cache percentage divides cached tokens by input tokens only for receipts that report both counts. An asterisk marks incomplete coverage. For example, 60 cached tokens out of 100 reported input tokens, plus an embedding call with 300 input tokens and no cache figure, displays 60%* and 400 total input tokens. The last main input is shown separately from cumulative usage. CLI usage may include the provider's own prompt overhead. Subscription calls and account-wide quota windows measure different things. `/quota` checks active subscription roles (`model`, `sub_model` and `review_model`) through the Codex app server (including extra windows in `rateLimitsByLimitId`), Antigravity CLI (`Gemini Models`, `Claude and GPT models`, and structured `command.data.groups` fallback), or Grok CLI (`grok usage --json`) when supported. Changing those roles discards late results from the previous selection. Set `live_quota` to refresh on launch, periodically during long turns and after interactive turns; the terminal footer displays remaining window percentages both while a turn is running and at the idle prompt (including held drafts).

### Spending checkpoints

Makorin gives the acting model a session total and a breakdown by role after delegation, on stalled rounds, after four browser script calls or after eight tool rounds. A checkpoint also fires when the acting model’s receipts since the last update reach five cents or 10% of the configured limit, whichever is smaller. At 80% of the limit the reminder prioritizes outstanding requirements and verification. These local checks add no model requests and impose no new spending cap.

The breakdown includes earlier attempts and parallel workers. It separates reported charges, estimates (`~$`), unpriced requests and subscription calls. A review of a browser action counts under review. The tool itself has no inferred dollar price. Use `/usage` for the model and role ledger.

### Reading cache figures

`/cache` groups receipts by model and role. `measured_input` includes only calls that reported both input and cached tokens. `uncached_tokens` subtracts confirmed hits from that same measured input. It excludes calls missing either count. `cache_write_tokens` and `cache_write_samples` track provider-reported writes separately from reads. A missing write count is unknown. A missing hit rate means there was no usable denominator. `unknown_calls` counts incomplete observations. `last_prefix` compares successive local requests and estimates shared tokens. Only provider receipts establish cache hits.

When both input rates are configured, estimated savings equal cached tokens times the difference between ordinary and cached prices per million tokens, divided by one million. Subscription calls have no local dollar estimate. These estimates do not establish what a provider charged.

### Cost estimates

A question mark means the provider omitted a field. A subscription call without a per-request price contributes to subscription usage separately from API costs. A failed tool counts in the tool totals even when the model recovers in the same turn. A tilde marks a local estimate. Add a `rates` object keyed by the full model name with `input`, `cached`, optional `cache_write` and `output` prices in USD per million tokens. Reported cost takes precedence. Makorin applies an optional `peak_multiplier` on weekdays from 01:00 to 04:00 and 06:00 to 10:00 UTC, excluding the end times. Local estimates do not account for holiday exceptions, credits or changing prices. Update rates when terms change.

### Budget enforcement

Omit `budget_usd` for no session spending limit. Setting it to zero blocks new model and embedding calls, including subscription calls. A goal that was not given `--budget` records `budget_usd` 0 in its options. That recorded zero means the cap was omitted: it does not block model calls, and it does not turn the research limits off. A positive `budget_usd` stops new model work when accumulated reported and estimated costs reach the configured amount. Unpriced calls stay visible as unknown and are named when a budget or a user objection stops further calls. If the user objects to spending, for example `you spent so much already`, new model calls wait until the user allows more, such as `you may spend`. With rates and an HTTP `max_output_tokens` limit, each call reserves an estimated upper amount before dispatch. For embeddings the calculation uses the actual serialized input size. Settled receipts replace the reservation. Invalid or missing price fields remain unknown, and an unreconciled reservation is shown separately from recorded spending. With a budget, the default `unpriced_policy` of `serialize` runs unbounded calls one at a time. `warn` permits concurrent calls with an unknown price. `stop` blocks unbounded work and stops after an unpriced result. Subscription calls remain separate from API estimates. An unknown price or a final response can still exceed the threshold. Use a provider-side limit for a hard cap. See [configuration](configuration.md#request-and-spending-limits) for the separate round and size limits.
