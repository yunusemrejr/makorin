# Workspace actions

A shell command can succeed without changing a single project file. Use `/git patch` to inspect the saved result and `/history` to find the edit receipt. Read new files directly. `/git status` omits ignored untracked files and may group new files under a directory name.

## Reads and temporary commands

`shell(root, command, timeout)` runs a command in a network-isolated bubblewrap namespace with a temporary workspace overlay. Overlay writes disappear when the process exits, and plain `shell` calls report any uncaptured overlay creations, edits, or deletions in `discarded_writes` (with a `WARNING: Disposable shell discarded writes...` persistence notice) so agents notice lost writes immediately. The command string is passed via `--setenv MAKORIN_COMMAND` and immediately cleared inside `/bin/sh -c 'eval "unset MAKORIN_COMMAND;$MAKORIN_COMMAND"'`, so untrusted command text is never interpolated into the wrapper script or capture command. The shell guard refuses direct recursive removal of the workspace root or its entire contents. Name the scratch directory you intend to clean. The guard catches common mistakes and the overlay provides isolation. The optional fourth argument names text outputs to propose as workspace edits. If the running Makorin executable was replaced or unlinked (reported as `(deleted)` under `/proc/self/exe`), the capture launcher copies the live executable into the private scratch directory (falling back to the executable path without the suffix if needed) before binding it read-only into bubblewrap. The shell starts in `/work` with a temporary home. Commands can contain up to 32,768 bytes. The tool defaults to 60 seconds and clamps the timeout to 1–300 seconds. Bubblewrap and its overlay support are mandatory; there is no unsandboxed fallback. If a host-backed `--overlay` run exits nonzero with empty stdout and a `bwrap:` error, Makorin retries automatically with `--tmp-overlay /work`. Common secret names and `.git` are masked, but filename matching cannot identify every secret or hard-linked alias. Do not put unrelated sensitive data in the workspace. The device/OS command filter is a defense in depth, not a shell parser or an authorization boundary.

`read_workspace(root, path, line, count)` reads up to 500 lines from a regular text file, with a 1 MiB file limit. Line numbers start at 1. Paths are relative. Makorin rejects symlinks, hard-linked files, traversal and common secret names. Code inspection (`inspect`) skips regex scans (`call`, `pydef` and `dep`) on lines longer than 10,000 bytes to guard against pathological regex backtracking (ReDoS). The result names such files in `skipped`, up to 20, with the total in `skipped_files`.

### Allow prefixes

Repeatable `--allow RULE` flags bypass the action review model call (logging `allowed by --allow prefix`) only for narrowly matched operations:

- **Shell commands**: Tokenized as a single simple command. Any chaining, redirection, piping, subshell, newline, control character, variable expansion (`$VAR`, `${...}`, `$(...)`), glob (`*`, `?`, `[`), tilde expansion (`~`), or unescaped `$`/backtick inside double quotes fails the match and falls back to normal review. Matching commands still run inside the offline bubblewrap sandbox.
- **MCP tools**: Matches only explicit `mcp__<server>__<tool>` (with non-alphanumeric characters outside `_` and `-` replaced by `_`) or `<server>:<tool>` rules on identifier boundaries (a trailing `_` matches a prefix of the next segment, and an exact match approves that tool only; bare names like `git` or partial-word prefixes like `mcp__fs__read` do not match `mcp__fs__read_secrets`).

### Concurrent read-only tool dispatch

When a turn emits a contiguous run of 2 to 8 pure read-only tool calls without `poll_seconds`—`read`, `inspect`, `git_changes`, `skills`, `directive`, `capabilities`, `resources`, or non-`publish`/non-`recover` `git` views—Makorin runs them (and their `tool.before` hooks) concurrently. Results, `tool.after` hooks, journal records, and evidence updates are committed in deterministic emitted order after the batch completes. Duplicate-call guards stop a batch before repeating an identical call three times.

### Reading directives (`directive`)

The native read-only `directive` tool lists or reads Markdown directives from `~/.config/makorin/directives/` (and any configured `directives_dirs`). It runs in Build mode, read-only Plan mode, Confirm mode (without prompting), concurrent read-only dispatch, and `parallel` workers—so agents can inspect full directive text on demand without mounting `$HOME` into the offline bubblewrap shell. Calling `directive` with no name lists active directives and their one-line summaries; passing a directive name (with or without `.md`) returns the file's validated UTF-8 contents.

### Recall, MCP discovery and image outputs

`output(id, offset?, count?)` returns a UTF-8-safe byte slice as `{"text", "source_receipt_id", "offset", "end", "next", "total"}` and resolves chained `output` receipt IDs back to the underlying source receipt (up to 8 hops, adding `resolved_from_output_receipt` when aliased). During research pause or edit focus, `output` and `read_spill` remain available for bounded recall (up to 4 recalls without an edit while `edit_focus` or `awaiting_edit` is active; `session_search` is similarly bounded).

`mcp_list` attaches `action_classifications` (`read_only` vs `review_required`) to discovered tools that declare an `action` enum, reflecting `read_tools`, explicit `read_actions`, and built-in `yunuschrome` `chrome` read defaults. When `mcp_call` omits inline binary data for an `image` block or `image/*` media type, it adds `visual_inspection_available: false` and a `visual_hint` directing the agent to DOM text, snapshot, accessibility, and computed-style checks. For user-configured `yunuschrome`, Makorin tracks `actor_owned_tabs` per role so owned `close`/`switch` lifecycle calls (without `steps`, `js`, or `force: true`) skip redundant review and browser action reviews receive the role's owned tab map. When a browser call fails with `tab_in_use` (or equivalent busy/owned-by-another error), the result attaches the actor's `owned_tabs` (`[{"tab", "url"}]`) and a non-retry `hint` to reuse an owned tab or open a new one.

### Plan and task tools

Available to the main agent only:

- `plan_file(action, content?)` reads, writes, or appends (`read`, `write`, `append`) the canonical per-session plan file inside Makorin’s private state directory (`O_NOFOLLOW`, mode `0600`, valid UTF-8, up to 256 KiB).
- `plan_exit()` requests explicit user approval to leave Plan mode and return to Build mode. It refuses empty plan files and never transitions without an approval handler (interactive prompt, `/build`, or `serve` `confirm` answer).
- `todo_write(todos)` updates the session’s task list. Each item requires `content` and `status`: `pending`, `in_progress`, `completed`, `blocked`, `failed` or `superseded`. The last three need a `reason`. Makorin assigns an `id` such as `t3` and keeps it while the wording or the ID repeats, and preserves or attaches an owning `request_id` (existing item or prior matching `id`, else the active `request_id`). Optional fields are `active_form`, `evidence`, `depends_on` (task IDs) and `basis` (claim IDs). An update that omits unfinished tasks keeps them open and lists them in `carried`. A task cannot complete before its dependencies, and cycles are refused.

See [Plan mode, custom profiles, and todos](runtime.md#plan-mode-custom-profiles-and-todos) for persistence and policy rules.

## Persistent edits

The model proposes `changes` and a `rationale`. Only the engine can pass the review decision to `edit_workspace(root, state, changes, reviewed)`. Each batch accepts 1–100 changes with fields `{path, before, after}`. Alternatively, `edit` accepts a unified `diff` string instead of `changes` (never both), with an optional `path` fallback for headerless single-file patches. The structural diff parser strips surrounding Markdown fences, handles up to 64 file sections (4 MiB per file), matches removed `-` lines strictly, prefers exact context near `old_start`, then a unique exact match anywhere in the file, and only then tolerates up to `FUZZ=3` mismatched context lines within `±3` of `old_start` when at least one nonblank line still matches. A hunk line without a ` `, `-` or `+` prefix is rejected. The parser also preserves the original file’s line endings and trailing-newline state. Every target path is validated against workspace containment, symlinks, and `protected_path`. All hunks apply in memory all-or-nothing and emit standard `{path, before, after}` entries so diff edits inherit the exact same `edit_workspace` snapshot, review, readback, and protected-path pipeline. Several replacements can target one file. Each `before` must match uniquely in the original text, and the matches must be disjoint. Standard edits use three-tier matching:

1. **Exact match**: literal substring search.
2. **Line-ending-preserving match**: matches ignoring CRLF vs. LF differences and adapts replacement line endings to match the target span.
3. **Trailing-whitespace-normalized line match**: matches lines uniquely after stripping trailing spaces/tabs, preserving the target line endings.

If all three tiers fail, the error includes a `Closest: line N: "..."` hint for the best matching line (Ratcliff-Obershelp similarity ≥ 0.6 over up to 512 bytes). `remove` and `whole_file` edits remain strictly exact and never fall back to tiers 2 or 3. Makorin saves one snapshot entry and writes that file once. Creation, removal and whole-file replacement each require an exclusive path in the batch. Empty `before` creates a new file only. To edit an existing empty file, pass `expect_empty: true`. Otherwise the text must occur once. The engine requests a review for worker writes, file removals, replacing nonempty text with nothing, and shrinking a match of at least 200 bytes to less than half its length. It also counts distinct paths already changed in this turn. Splitting writes into smaller calls still triggers review when the set grows beyond three paths. To remove a file, use `remove: true`, set `before` to its entire contents (or supply `expected_sha256` with the 64-character lowercase SHA-256 digest of the existing file), and omit `after` (or pass `after: ""`; non-string or non-empty `after` is rejected). Missing or empty `before` without `expected_sha256` or `expect_empty: true` fails with `remove requires full original before (or expected_sha256, or expect_empty=true with empty before)`, and a mismatched `before` on removal reports the actual byte size and SHA-256 digest (plus a redacted content preview for small files). Missing parent directories for new files are created without following symlinks. If a later edit fails, those directories can remain empty.

Edits preserve existing file permissions and save the original and intended file contents in a private snapshot before publishing. The engine records the intent, syncs each changed file's parent directory, then records the published path and final batch result. A failure syncing the directory reports the affected file in both `applied` and `uncertain_paths` because it was visible when the error occurred.

Publication is atomic per replacement. If a later file fails, earlier changes remain in place. On [retry](runtime.md#choose-a-recovery-action), the reconciler compares the current contents and mode with the snapshot and identifies matching planned changes, unchanged paths and conflicts. `state` must be a private trusted directory outside the workspace. The edit lock coordinates Makorin processes. Check current files and inspect the exact diff before manually restoring an original snapshot.

## Keeping a formatter or generator result

For example, a model can call `shell` with the following arguments.

```json
{
  "command": "clang-format -i src/lexer.cpp && clang-format --dry-run --Werror src/lexer.cpp",
  "outputs": ["src/lexer.cpp"],
  "rationale": "Apply the requested formatting to the lexer only. Preserve its original in a recovery snapshot."
}
```

Before starting, Makorin reads the original text for each declared workspace path. After a successful command, it captures the named results from the same overlay. Command output is combined into `diagnostics` to keep it separate from file data. Missing files (including under missing subdirectories), failed commands, invalid UTF-8, binary data, matching secret patterns and oversized batches prevent publication and identify the offending path(s) (up to 5 missing paths). Post-capture failures append clipped, redacted script diagnostics when available. The limit is 64 files, 512 KiB combined original text and 512 KiB combined result text. Proposals over 100,000 bytes (up to 1 MiB) for `whole_file` edits are diff-centered and compacted for action review before rejection.

Only content changes are considered. The process cannot use this channel to delete paths, publish symlinks or set executable bits. A new output becomes a regular text file. Existing files must still match the original in full. Worker outputs always require a separate review against the delegated assignment. The engine applies the same cumulative bulk checks, recovery snapshots and partial-failure reporting as direct edits. Read `applied` and `ok` as well as the command exit code. An empty `applied` list means nothing was published. Run a separate verification against the saved files.

## Regression controls

Suppose a parser silently accepts an empty record. After editing `parser.py`, the main agent can run a focused test with these `shell` arguments.

```json
{
  "command": "python3 -m pytest tests/test_parser.py -q",
  "checks": ["parser.py"],
  "inputs": ["tests/test_parser.py", "tests/empty.csv"],
  "rationale": "Verify that the saved parser rejects an empty record."
}
```

After the test passes, the agent can call `contrast` with a distinctive assertion message from the test.

```json
{"path":"parser.py","failure":"empty record was accepted","timeout":30}
```

Makorin takes the command from the passing receipt. In a fresh offline overlay, it replaces only `parser.py` with its contents immediately before the latest edit in this request. The current test and other files stay in place. The tool accepts no replacement text, alternate command, snapshot path or persistent outputs. The checkout stays untouched.

| Verdict | What happened |
| --- | --- |
| `distinguished` | The previous version exited with code 1–123 and emitted the requested text, absent from the passing run. Check the assertion and surrounding diagnostics. |
| `passes_both` | Both versions exited successfully. Check whether the test actually exercises the defect and rebuild stale artifacts. |
| `inconclusive` | The result could not isolate the expected failure. Examples include a timeout, a different error or a message present in both runs. |

The tool schema accepts an optional `baseline` (`"first"` default, selecting the pre-turn `first_request_edit` snapshot, or `"latest"`, selecting the pre-last-edit `latest_edit` snapshot). The runtime emits `{"phase", "path", "baseline", "snapshot_selected", "baseline_source", "control_exit", "verdict"}` (`proof.baseline(path)` still supplies the passing check receipt and stamps). Each `check` journal record (see [verification](runtime.md#how-a-turn-finishes)) records `execution_ok`, `covered_paths`, `accepted_as_evidence`, and `coverage_note` alongside `passed`, `scope`, `requires`, `level`, `command`, `revision`, and `code`.

Use `/why regression control` and `/evidence` to inspect the baseline ID, previous-version exit code and verdict. Only a current functional check on an existing modified file qualifies. Newly created or deleted files and missing snapshots cannot supply this control. The last eight successful scoped functional outputs are available in memory. Rerun the positive check if it has expired, after a dependency changes or on retry. A reconciled retry can reuse the original snapshot.

The comparison is optional and runs a second shell. It adds no separate model review. A weak or inconclusive comparison leaves an open failure until the agent strengthens the test and successfully repeats the control, or records an explicit explanation with `resolve`. A matching substring can still be misleading. Prefer a unique failure message and one focused test.

## Repository patches

Use `/git status` for the working tree, `/git log` for the latest 15 commits and `/git branches` for local branches. `/git diff` and `/git staged` show statistics. Status and statistics can include names of protected files.

Use `/git patch` for unstaged changes to tracked files and `/git staged-patch` for the index. Both patch views skip protected paths and limit output to 32 files and 64 KiB. Append a relative filename to either command to see only that file. The agent can request the same views through the Git tool. Outside a Git repository, read-only `git` views (`status`, `diff`, and similar non-mutating queries) returning exit `128`/`129` (`not a git repository`) are treated as pre-execution rejections and do not pollute open failures or fail a read-only worker; worker prompts also note when `.git` is absent (`has_git == false`) and retrieval skips native `git` when `!is_git_workspace(root)`. Git metadata stays outside the shell.

## GitHub publication

The main agent can propose `git` with `view: publish`, a one-line `message` and a `rationale` when you request delivery. The verified changes must belong to this request. The agent must resolve failed checks and complete an output review. A separate reviewer considers the proposal. Only a live interactive terminal can approve it. Review the displayed repository, branch, subject and file list, then enter `/git approve TOKEN` within five minutes or `/git decline`. Workers and scripts cannot approve a push.

If another Makorin session left changes in the working tree, inspect `/git patch` first. The main agent can request `git` with `view: recover`, explicit `paths` and a `rationale`. Recovery checks up to 32 tracked text files against recent successful edit records. Each file needs an unbroken sequence of saved edits in one session, from the Git version to the exact working copy. The search covers the last 4 MiB of each of the 12 most recent workspace journals and examines up to 256 snapshots. Missing history, outside edits, staged work or changed permissions stop recovery. The checkout stays untouched.

Recovered files need fresh checks. The approval prompt identifies them separately. Neither recovery nor resolving an earlier failed attempt counts as a push. If recovery cannot establish the history, resume the original request or use the project's Git workflow.

Start at a regular checkout root with a named branch, a single SSH GitHub origin and an empty staging area. The branch must match the live tip before committing. Makorin rejects unrelated changes in the same files, protected paths, pending Git operations, custom hooks, signing, push URLs and filtered files. It commits only the listed paths and checks the resulting commit before pushing. Other unstaged files remain local. The isolated transport uses SSH authentication and known host keys from the host. The disposable shell stays offline.

Makorin never force-pushes. After a push it reads the live branch again. A matching commit confirms delivery even if unrelated files keep the working tree dirty. If the connection fails after a local commit, check `/git verify` and retry the original request. Makorin can reconcile a completed push or request approval to retry the recorded commit without creating a duplicate.

## Offline toolchains and sandbox environment

The shell provides synthetic minimal `/etc/passwd` and `/etc/group` entries (`root`, `makorin` for the current UID/GID, and `nobody`) without mounting host user files. When present, `/etc/alternatives` and `/etc/fonts` are mounted read-only and `/usr/local/bin` is included on `PATH`.

When the standard rustup stable GNU/Linux toolchain is installed under the user’s home, the shell exposes that toolchain read-only. Cargo uses a temporary `CARGO_HOME`. Only the standard public crates.io index and compressed crate cache are mounted read-only. Cargo configuration, credentials, private registries, Git checkouts and the user’s home are not mounted. Cached crates are unpacked into temporary storage, and offline builds require the necessary index entries and archives to be present.

When `~/go/pkg/mod` exists as a regular directory, the shell mounts it read-only at `/opt/gomodcache` with `GOPROXY=off`, `GOSUMDB=off`, and disposable `GOPATH` and `GOCACHE` under `/tmp`. When system `node` is absent and an nvm Node installation exists under `~/.nvm/versions/node`, the active (or latest) runtime is mounted read-only at `/opt/node` with `npm_config_offline=true` and a temporary npm cache, without exposing `~/.npmrc` or credentials. Public module caches are treated as public data. Do not store private files in them. Other toolchain layouts are not discovered.
