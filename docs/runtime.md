# Following one request through Makorin

## Execution

The entry point resolves the physical current directory, loads the user's configuration, locks the session journal and registers with YunBridge. A resumed session restores its model selections before the first prompt. The terminal uses normal scrollback and leaves mouse input to the terminal emulator.

`Engine::ask` sends stable instructions and tool definitions ahead of changing observations. It introduces project guidance as untrusted material. New conversations get recent notes and outcome excerpts from the same directory. Later turns retain successful exchanges. An optional decision provider receives a short extract to select effort when `effort` is `auto`. A manually selected effort takes precedence. Only transports with the corresponding provider feature apply the hint.

The model can request up to three parallel assignments at a time and nine per turn. The main session supplies each worker with its task and tools. Workers cannot recursively launch more workers. A worker can inspect files, test a change, edit through the same checks, record notes, and return findings. Assign disjoint files. A lock serializes edits and each change compares the current contents with the expected source. Other applications do not participate in the lock.

Tool responses retain call IDs. Large results go into the journal and the prompt receives bounded excerpts. A decision model can extract important lines before clipping. Compaction preserves the system message, the active assignment and recent complete call/result groups. Older exchanges become excerpts. The default compaction target is 180,000 serialized message bytes, configurable with `context_bytes`. This is a heuristic, not an exact tokenizer. A single large assignment or tool request can exceed the target.

After edits, a missing successful shell check triggers a verification request. The model must still choose a meaningful test. A goal adds a further evidence pass. These checks improve visibility into skipped steps. They cannot prove correctness, taste or the truth of a model's claims.

## Receipts and recovery

Under `$XDG_STATE_HOME/makorin` (normally `~/.local/state/makorin`), each workspace has a directory marker and private per-session JSON Lines files. Each record has a schema version, millisecond Unix time, session ID, type and data. Use the session ID to correlate requests, responses, calls, tool results, notes, usage, reviews, errors and checkpoints. The CLI also records assignment IDs and resource samples. Model reasoning that a provider does not return is unavailable.

A completed turn writes a checkpoint. If the process stops mid-turn, the last complete conversation and the pending request survive. Opening the same session does not replay actions. Inspect the journal before using `/retry`, which repeats the original prompt including goal mode. A torn last line is preserved separately before recovery. Malformed complete records stop replay. Journals and snapshots are private, but even a redacted export can contain source, private paths and tool output. Review it before sharing. Export currently accepts journals up to 256 MiB.

```sh
makorin sessions
# After /export ~/session.jsonl, inspect calls and outcomes with jq if installed.
jq 'select(.type == "call" or .type == "tool") | [.time_ms,.data.role,.data.id,.data.tool]' ~/session.jsonl
```

Recent history retrieval reads up to the newest 2 MiB of each of 12 journals. The full journal remains available for inspection. `/cleanup` reports current sizes of changed files and flags large files and common scratch names for review. It never treats a suffix as permission to delete a file. Keep the snapshots until the edits are verified. See [workspace actions](actions.md).

## Understanding usage

A round is a successful model response or embedding receipt. Input and output counts include all roles. Cache percentage uses reported cached input divided by input. The last main input is shown separately from cumulative usage. CLI usage may include the provider's own prompt overhead. Subscription calls and account-wide quota windows measure different things. `/quota` queries the configured Codex app server and Antigravity CLI. Set `live_quota` to refresh on launch and after interactive turns.

A question mark means the provider omitted a field. A tilde marks a local estimate. Add a `rates` object keyed by the full model name with `input`, `cached` and `output` prices in USD per million tokens. Reported cost takes precedence. An optional `peak_multiplier` follows the weekday UTC peak windows in [DeepSeek pricing](https://api-docs.deepseek.com/quick_start/pricing/). Local estimates do not account for holiday exceptions, credits or changing prices. Update rates when terms change.

`budget_usd` stops new model work when accumulated reported and estimated costs reach the configured amount. Concurrent work, missing prices and the cost of a final response can exceed it. Use a provider-side limit for a hard cap. `max_rounds` defaults to 48 per main loop and workers have a ceiling of 16. The same prompt prefix supports provider caching. Cache reuse depends on the provider and workload.
