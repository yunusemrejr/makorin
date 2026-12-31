# Safeguards, Sandbox & Edit Protections

Scope: Documents Makorin's real defense-in-depth layers — offline bubblewrap overlay shell, execution modes (`yolo` / `confirm` / `human`), atomic edit snapshots, proposal reviews, protected paths, and MCP/hook security boundaries.

## 1. Offline Bubblewrap Overlay Shell (`shell`)

- Every `shell` command runs in a **network-isolated bubblewrap namespace** with a temporary workspace overlay (`--tmp-overlay`) and a synthetic minimal `/etc/passwd` + `/etc/group`.
- Overlay writes disappear when the command exits. To keep formatter or generator output, name up to 32 regular text files in `outputs` so they pass through Makorin's review and snapshot pipeline.
- `.git` metadata, `$HOME`, and common credential paths are **not** mounted into the shell. Only standard public toolchain caches (rustup/crates.io, `~/go/pkg/mod`, nvm Node when system `node` is absent) are exposed read-only.
- The command is passed via `--setenv MAKORIN_COMMAND` and immediately cleared before evaluation (`eval "unset MAKORIN_COMMAND;$MAKORIN_COMMAND"`), avoiding wrapper-script interpolation.
- Bubblewrap overlay support is mandatory; Makorin refuses to run `shell` if isolation fails (no unsandboxed fallback).
- Timeout defaults to 60 seconds and clamps to `1`–`300` seconds. Command size caps at 32,768 bytes.
- The shell guard blocks direct recursive removal of the workspace root or its entire contents as defense in depth.

---

## 2. Execution Modes (`execution_mode` / `/mode`)

| Mode | Behavior |
|---|---|
| `yolo` (default) | Runs sandboxed `shell` commands immediately without prompting. Bubblewrap isolation and edit reviews still apply. |
| `confirm` | Pauses before non-whitelisted `shell` commands (`whitelist_actions` regex array anchored at start; anchor end with `$` to prevent `;`/`&&` chaining). Interactive prompt accepts `/approve`, `/reject REASON`, `/yolo`, or `/human`. Headless/non-TTY runs fail closed. |
| `human` | Runs plain prompt lines directly in the offline sandbox and records command + output into the conversation transcript. `/sh COMMAND` runs one sandboxed command from any mode. |

Repeatable `--allow RULE` flags bypass the action review model call only for narrowly matched single simple shell commands (no chaining, redirection, piping, subshells, globs, or expansion) or exact MCP tool identifiers (`mcp__<server>__<tool>` or `<server>:<tool>`). Matching shell commands still run inside bubblewrap.

---

## 3. Persistent Edits & Proposal Reviews (`edit`)

- `edit` rejects symlinks, hard-linked files, path traversal outside the workspace, and common secret/credential paths (`protected_path`).
- Every edit saves private original and intended contents in a snapshot before publishing, records `edit_intent`, syncs the parent directory, and reopens destinations for readback verification.
- Separate model review is triggered automatically for:
  - Worker edits (including named `shell` `outputs`)
  - File removals (`remove: true`)
  - Replacing nonempty text with nothing
  - Shrinking a match of at least 200 bytes to less than half its length
  - Changing more than 3 distinct paths in the same turn
- `remove` and `whole_file` edits require strictly exact matching (never fall back to line-ending or whitespace-normalized matching).

---

## 4. External Tools, Hooks & Untrusted Input

- **MCP servers (`mcp_call`)**: Require a `rationale` and independent review unless listed in `read_tools` or `read_actions` in `~/.config/makorin/config.json`. First discovery freezes each tool's SHA-256 schema digest (`mcp_frozen`); drift blocks calls until a `/new` session accepts the new schema.
- **Project-local MCP (`mcp.json` / `.mcp.json`)**: Requires interactive SHA-256 raw-byte trust approval before loading; never auto-approved in headless or piped runs.
- **Lifecycle hooks**: Read **only** from `~/.config/makorin/config.json` (never from workspace files). Inherit a scrubbed environment stripping secrets and loader/shell injection variables.
- **GitHub publication (`git` `view: publish`)**: Requires verified changes, empty staging area, SSH origin matching live tip, independent review, and live interactive `/git approve TOKEN` within five minutes. Never force-pushes.
- **Untrusted content**: Workspace files, `AGENTS.md`, `memory/INDEX.md`, skills, directives, web results, MCP outputs, and peer messages are untrusted input and can never grant permissions.
