# Following one request through Makorin

## Execution

The entry point resolves the physical current directory, loads the user's configuration, locks the session journal and registers with YunBridge. A resumed session restores its model selections before the first prompt. The terminal uses normal scrollback and leaves mouse input to the terminal emulator.

`Engine::ask` sends stable instructions and tool definitions ahead of changing observations. It introduces project guidance as untrusted material. New conversations get recent notes and outcome excerpts from the same directory. Later turns retain successful exchanges. An optional decision provider receives a short extract to select effort when `effort` is `auto`. A manually selected effort takes precedence. Only transports with the corresponding provider feature apply the hint.

The model can request up to three parallel assignments at a time and nine per turn. The main session supplies each worker with its task, model capabilities and the same snapshot of project guidance. A model declared with `tools: false` receives no tools. The engine rejects any calls it returns. Workers cannot recursively launch more workers. A worker can inspect files, test a change, edit through the same checks, record notes, and return findings. Every worker edit, including a single named shell output, receives an independent review against the original request and its specific assignment. Assign disjoint files. A lock serializes edits and each change compares the current contents with the expected source. Other applications do not participate in the lock.

Worker tasks may be strings or objects. In an object, `task` is the assignment, `scope` lists exact writable paths, `id` identifies the job, `deliverable` describes the expected result, and `check` specifies a command the worker must run successfully. Use one literal command for this check. Put multi-step checks in a test script. Each job is required by default. Set `required` to false only when a missing result is acceptable. A failed mandatory job stays open until the parent repeats it successfully or records a recovery with `resolve`. A worker's checks never replace the parent's check of saved changes. The event log distinguishes assignments, their outcomes and their enclosing tool call.

### How a turn finishes

Each nonempty publication advances the revision, including generated output, worker edits and partial batches. A check is a separate shell call against saved files. A direct assertion such as `test -s src/file.cpp` can identify its own target. For a suite, supply a rationale and the covered workspace paths. For example, a configured Python project can use this shell tool argument object.

```json
{"command":"python3 -m pytest tests/test_parser.py","checks":["parser.py"],"rationale":"Exercise the changed parser against the saved fixtures."}
```

Use a recognizable test or validation command. Simple observations and arbitrary labels do not count as proof. The runtime recognizes common runners and single-file assertions, including quoted paths such as `test -s 'notes for release.txt'`. List-only modes, dry runs and empty CTest results cannot verify an edit. For direct CTest checks, Makorin adds `--no-tests=error` when no policy was supplied and records the executed command. A syntax-only compiler check must name the source file it checks.

Makorin compares file identity, mode, size and nanosecond timestamps before and after a check and again before accepting the final answer. If a verified path changes, a `check_invalidated` event reopens that path for inspection. This relies on filesystem metadata. A check cannot guarantee that the file will stay unchanged after the turn ends.

Unrecognized checks leave the paths unverified. A model can explain a failure by calling `resolve` with its receipt ID and a concrete explanation. This cannot clear an unchecked edit. For a deliberate negative diagnostic, set `expected_exit` between 1 and 123 and explain the rationale. That diagnostic has no verification credit. A successful rerun clears matching failures. The user still judges whether the selected tests cover the task.

A goal adds a review in the main conversation. Later edits or corrections reopen the relevant checks and invalidate the previous goal review. A separate proposal review can inherit the main model. The journal records the actual role and model for each request. The loop detects repeated tool cycles and suppresses duplicate note writes. The read, Git, peer and resource tools accept a polling deadline of 1–60 seconds through `poll_seconds`. Round and spending limits continue to apply.

### Request size and retained output

The request-size check includes tool definitions and the transport wrapper. `context_bytes` defaults to 180,000. A smaller configured limit also applies to the first request. If the main request cannot fit, Makorin skips automatic effort selection. If a model declares a token window, the engine reserves `max_output_tokens` or one eighth of the window up to 4,096 tokens, then estimates two bytes per remaining token. This conservative approximation can reject a request that a particular tokenizer could fit. The smaller bound applies. A request that cannot fit stops before dispatch with a size explanation.

Compaction preserves the active assignment, evidence, unresolved failures and complete call groups. An oversized call group can become an excerpt with receipt references. Large tool results stay in the journal. Within a turn the `output` tool retrieves bounded ranges from up to 8 MiB of retained, redacted results by receipt ID and byte offset. A helper's extract is labelled unverified. `request_bytes` records the submitted payload size and `message_bytes` the message array alone.

## Receipts and recovery

Under `$XDG_STATE_HOME/makorin` (normally `~/.local/state/makorin`), each workspace has a directory marker and private per-session JSON Lines files. Each record has a schema version, millisecond Unix time, session ID, type and data. Use the session ID to correlate requests, responses, calls, tool results, notes, usage, reviews, errors and checkpoints. The CLI also records assignment IDs and resource samples. Model reasoning that a provider does not return is unavailable.

A checkpoint saves the conversation. Its `complete` field distinguishes a finished request from a saved, unverified draft. The first checkpoint and any rewritten conversation prefix store all messages. When the previous conversation is an exact prefix, a `checkpoint_delta` stores the prior message count in `data.base` and only the additional messages in `data.messages`. Replay requires the current count to match the base. A changed system prompt or a compaction can cause a new full checkpoint.

Version 0.4 reads previous journals. Use 0.4 or later to continue a session written by 0.4. Earlier readers do not understand multiple pending requests or the distinction between an incomplete checkpoint and success. Keep the journal and its snapshots together. An export preserves the ordered events including deltas. It does not copy the snapshot files.

Use `/retry list` to see all pending requests. Bare `/retry` selects the most recent pending request. `/retry ID` retains the original goal and checks saved files against their private snapshots. An unrelated question cannot clear this work. A conflict or unresolved side effect needs inspection. Choose `/retry ID resume` to continue, `/retry ID restart` for fresh conversational context with the same recorded effects, or `/retry ID abandon` to close the request. None of these commands restores or deletes files. Reconcile any operation without a known outcome at its destination. A previously attempted external action may be blocked to avoid repeating its effects.

For `-p` and pipelines, successful execution returns 0, command errors and exhausted limits return 1, an unverified draft returns 2 and Ctrl-C returns 130. A previous error in a pipeline remains visible even after a later success. A failed direct `/git` keeps its native code in JSON and returns a failing process status. Each interactive command returns to the editor after an error.

A torn last line is preserved separately before recovery. Malformed complete records stop replay. Journals and snapshots are private, but even a redacted export can contain source, private paths and tool output. Review it before sharing. Export currently accepts journals up to 256 MiB.

```sh
makorin sessions
# After /export ~/session.jsonl, inspect calls and outcomes with jq if installed.
jq 'select(.type == "call" or .type == "tool") | [.time_ms,.data.role,.data.id,.data.tool]' ~/session.jsonl
```

Use `/notes` for explicit notebook entries. `/history` includes recent prompts, tool calls and results, reviews, assignments, applied paths, commands, notes, failures and summaries. Both accept a literal filter and show recent entries first. A new conversation retrieves notes and summaries as untrusted context. Session previews scan backward in blocks so that a large tool response cannot hide an unfinished prompt.

Recent history retrieval merges events by timestamp from the newest 2 MiB of each of up to 12 recent journals. Only summaries backed by a complete checkpoint enter recall. The full journal remains available for inspection. `/cleanup` reports current sizes of changed files and flags large files and common scratch names for review. It never treats a suffix as permission to delete a file. Keep the snapshots until the edits are verified. See [workspace actions](actions.md).

## Understanding usage

A round counts a received model or embedding result. A billed HTTP response with invalid tool arguments or a truncated finish still contributes its reported usage before the error is returned. A transport failure that returns no receipt leaves the price unknown. The terminal shows `$?` or adds `+ ?` to any known total. Input and output counts include all roles. The cache percentage divides cached tokens by input tokens only for receipts that report both counts. An asterisk marks incomplete coverage. For example, 60 cached tokens out of 100 reported input tokens, plus an embedding call with 300 input tokens and no cache figure, displays 60%* and 400 total input tokens. The last main input is shown separately from cumulative usage. CLI usage may include the provider's own prompt overhead. Subscription calls and account-wide quota windows measure different things. `/quota` checks the active provider through the Codex app server or Antigravity CLI when supported. Changing models discards late results from the previous selection. Set `live_quota` to refresh on launch and after interactive turns.

A question mark means the provider omitted a field. A subscription call without a per-request price contributes to subscription usage separately from API costs. A failed tool counts in the tool totals even when the model recovers in the same turn. A tilde marks a local estimate. Add a `rates` object keyed by the full model name with `input`, `cached` and `output` prices in USD per million tokens. Reported cost takes precedence. An optional `peak_multiplier` follows the weekday UTC peak windows in [DeepSeek pricing](https://api-docs.deepseek.com/quick_start/pricing/). Local estimates do not account for holiday exceptions, credits or changing prices. Update rates when terms change.

Omit `budget_usd` for no session spending limit. Setting it to zero blocks new model and embedding calls, including subscription calls. A positive `budget_usd` stops new model work when accumulated reported and estimated costs reach the configured amount. With rates and an HTTP `max_output_tokens` limit, each call reserves an estimated upper amount before dispatch. For embeddings the calculation uses the actual serialized input size. Settled receipts replace the reservation. Invalid or missing price fields remain unknown, and an unreconciled reservation is shown separately from recorded spending. With a budget, the default `unpriced_policy` of `serialize` runs unbounded calls one at a time. `warn` permits concurrent calls with an unknown price. `stop` blocks unbounded work and stops after an unpriced result. Subscription calls remain separate from API estimates. An unknown price or a final response can still exceed the threshold. Use a provider-side limit for a hard cap. `max_rounds` defaults to 48 per main loop. Set it to 1 to allow a single round. The main loop has a ceiling of 256 rounds and workers have a ceiling of 16. The same prompt prefix supports provider caching. Cache reuse depends on the provider and workload.
