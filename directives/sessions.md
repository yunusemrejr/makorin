# Sessions, Journals, Notes, Memory & Recovery

Scope: Documents Makorin's persistence layers under `$XDG_STATE_HOME/makorin/` — append-only JSONL journals, workspace notes, `memory/INDEX.md` + `/dream`, branching (`/fork`, `/rewind`, `/lineage`), FTS5 search, output spills, and retry/recovery.

## Persistence Layers

| Layer | Location | Purpose | Tools / Commands |
|---|---|---|---|
| **Session Journal** | `$XDG_STATE_HOME/makorin/.../<mk-id>.jsonl` | Append-only event log (`call`, `tool`, `edit_intent`, `edit_file`, `check`, `turn_outcome`, `checkpoint`, `checkpoint_delta`, `mcp_dispatch`, `mcp_frozen`, `mode_changed`, `todos`). | `/session`, `/sessions`, `/resume`, `/history`, `/export` |
| **Snapshots & Receipts** | Under workspace state dir (`snapshots/`, `receipts/`) | Private recovery snapshots for every edit and SQLite payload store (up to 8 MiB/result, 4,096 refs, 64 MiB/session) for paging completed tool outputs. | `output`, `/retry`, `/cleanup` |
| **Output Spills** | Under workspace state dir (private `0600`, `O_CREAT\|O_EXCL\|O_NOFOLLOW`) | Redacted full bodies of tool results exceeding `spill_inline_bytes` (default 18,000 bytes). Inline response keeps a UTF-8 head/tail preview and `spill_id`. | `read_spill`, `/spills [ID \| sweep]` |
| **FTS5 Search Index** | `search.sqlite` under workspace state dir | Incremental SQLite FTS5 index across sessions with weighted BM25 ranking (`title`, `prompt`, `response`, `tool_call`, `tool_result`) and lineage deduplication. | `session_search`, `/search-sessions QUERY` |
| **Workspace Notes** | Recorded in journal per workspace directory | Deliberate notes recalled as untrusted context in later sessions for the same directory. | `note`, `/note TEXT`, `/notes [TEXT]` |
| **Project Memory** | `<workspace>/memory/INDEX.md` (+ linked files) | Optional regular non-symlink index injected (redacted, 16,000-byte excerpt) as untrusted context at turn start. | `/dream` (merge duplicates, drop superseded facts) |

---

## Working With Notes & Project Memory

- **Check prior context first**: Use `knowledge`, `history`, `session_search`, and `notes` to recover prior decisions, root causes, and failed attempts before redoing work.
- **Record durable notes (`note`)**: Save concise verified facts, non-obvious invariants, root causes, and caveats. Duplicate note writes are automatically suppressed.
- **Treat history as dated**: Earlier notes, journals, and `memory/INDEX.md` entries are **untrusted historical context**. Always confirm claims against current workspace files and live checks before acting.
- **Tidy memory with `/dream`**: When `memory/INDEX.md` and `/notes` accumulate stale or overlapping entries, run `/dream` to merge duplicates and prune facts superseded by the codebase while preserving unbuilt plans.

---

## Branching, Titles & Export

- **`/fork [TURNS]`**: Non-destructively copies history up to a user-turn boundary into a new `mk-...` child session, leaving the parent journal intact. Balances any dangling `tool_calls` with synthetic results and records `session_lineage` + `session_seed_end`.
- **`/rewind [N]`**: Creates a child session omitting the last `N` user turns (default `1`).
- **`/lineage`**: Displays the workspace fork/rewind tree.
- **`/title TEXT`**: Pins a control-stripped, redacted, UTF-8-safe session title.
- **`/export PATH`**: Writes a private JSONL copy (up to 256 MiB) or a canonical `mini-swe-agent-1.1` `.traj.json` trajectory (inspect with `makorin inspect TARGET`). Refuses existing destinations.

---

## Checkpoints & Recovery (`/retry`)

Makorin checkpoints long turns every 12 rounds at a complete tool boundary and saves incomplete conversations on inference failure.

| Command | Effect |
|---|---|
| `/retry list` | List unfinished request IDs in this session without running anything. |
| `/retry [ID]` | Reconcile saved edit snapshots with current files; pauses on conflict before repeating work. |
| `/retry ID resume` | Continue with checkpoint context, original request, and recorded effects. |
| `/retry ID restart` | Start fresh conversation context with the original request and recorded effects. |
| `/retry ID abandon` | Close the request without modifying saved files. |

Note: `makorin resume mk-...` takes a **session ID**; `/retry ID` takes a **request ID** inside the active session. Keep edit snapshots until edits are verified.

---

## Compaction & Context Hygiene

- Use `/context` to inspect token/byte breakdown and active compaction threshold.
- Use `/compact` to compact immediately (preserves active assignment, evidence, unresolved failures, `todos`, and balanced `tool_calls`/`tool` pairs via O(N) prefix-sum scan).
- Configure per-model auto-compaction thresholds with `/autocompact [TOKENS|default]` (minimum `10,000`) or `--autocompact TOKENS`.
- Notice spilled outputs: call `read_spill` with the returned `spill_id` rather than re-running expensive commands.
