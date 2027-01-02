# Configuring Makorin

Start with no config file to use the signed-in Codex CLI. To change defaults, put a JSON object in `$XDG_CONFIG_HOME/makorin/config.json` (normally `~/.config/makorin/config.json`). Keep it outside the project. `makorin doctor` prints the resolved path and probes the configured MCP servers.

Makorin reads the file at process start. Restart to pick up a changed endpoint.

## Model roles

Selecting a model, clearing an optional role with `off` or loading a profile saves the affected choices for new sessions in every workspace. Resuming an existing session restores its own five choices and leaves the defaults alone. Running sessions keep their current models until you change them.

The private file `$XDG_STATE_HOME/makorin/model-defaults.json` records each selected model ID and the corresponding config value at selection time. A different value in your config takes precedence for that role. To return all new sessions to the configured defaults, move the defaults file aside while Makorin is closed. The config file and session journals are separate.

Use a full `provider/model` ID. The first slash separates the provider from the rest of the ID. For example, `openrouter/qwen/…` names the `openrouter` provider.

| Config key | Command | When omitted | What the role receives |
| --- | --- | --- | --- |
| `model` | `/model` | `chatgpt/default` | The conversation, workspace observations and tool results |
| `sub_model` | `/sub-model` | Inherit main | The delegated assignment, project guidance and its own tool results |
| `review_model` | `/review-model` | Inherit main | The user request, proposed action and any worker assignment |
| `decision_model` | `/decision-model` | Off | An OpenRouter decision model for automatic effort and structured assessments. |
| `embedding_model` | `/embedding-model` | Off | The search query and candidate passages for [semantic search](index.md) |

Use `off` with any optional role to restore its default. For example, `/sub-model off` makes workers follow later main-model changes. A proposal review runs in a separate conversation even when it uses the same model. The main conversation checks each `/goal` and its subsequent requests before finishing. If you select a `review_model`, changed goals also receive a separate review. The reviewer receives the task, requirement ledger, check results and bounded excerpts of changed files. It does not receive the draft answer. Its structured verdict is `pass`, `repair` or `blocked`. A missing or malformed verdict cannot approve a request. See [review limits](runtime.md#goal-review-and-repair-limits). Set `independent_review` to `true` to include goals without edits when a reviewer is configured.

With a `decision_model` selected, automatic effort batches the initial classification with recommendations about retrieval, delegation and verification. After repeated failures or when a changed goal is ready for review, Makorin can ask for one more assessment using the objective and evidence. Set `supervise_decisions` to `false` to disable that extra assessment. A manually selected effort stays in force. Both reviews and assessments use the session budget.

[Automatic retrieval](knowledge.md#retrieval-and-learning) can query configured read tools. Set `auto_retrieval` to `false` globally or for an individual server to disable it. The default `retrieval_limit` allows up to five relevant lookups per turn. The allowed range is zero to five.

**Before switching providers**, consider which earlier messages, notes and code excerpts the new model could receive. A local main model can still use remote helpers, a remote embedding endpoint or a networked MCP server.

## Workspace profiles

Use `/favorite` to see the current list. `/favorite ollama/qwen3:8b` toggles that ID. Once saved, the workspace’s favorites take precedence over `favorites` in the user config.

A profile saves the five role selections and effort together. Choose a single-word name of up to 64 bytes. Saving under an existing name replaces that profile. For example, use the following sequence to try a different main model and then return to your original choices.

```text
/profile save usual
/model ollama/qwen3:8b
/profile load usual
```

Use `/profile` to list saved settings. The workspace stores profiles, favorites and recent models in `model-preferences.json` under its private state directory. Profiles reference model IDs. Provider URLs and credentials still come from your configuration.

## Example with two providers

This example keeps new conversations on the Codex subscription and assigns workers to a local server. Substitute an installed Ollama model. Remove `sub_model` to let workers follow the main selection.

```json
{
  "model": "chatgpt/default",
  "sub_model": "ollama/qwen3:8b",
  "favorites": ["chatgpt/default", "ollama/qwen3:8b"],
  "live_models": false,
  "live_quota": false,
  "effort": "medium"
}
```

With these settings, `/models-refresh ollama` still asks the server for its inventory. `/quota` explicitly requests the active subscription’s windows. When model metadata omits a context window, Makorin applies built-in defaults for known subscriptions (`chatgpt` `gpt-5`/`gpt-6`: `272000`; `gemini` `gemini-`: `1048576`, `claude-`: `200000`; `grok` `grok-4`: `256000`) and exposes `context_fallback: true` in resolved capabilities whenever the window remains unknown. For MCP servers with action enums, `mcp_list` reports the effective `action_classifications` (`read_only` vs `review_required`) derived from `read_tools`, explicit `read_actions`, and built-in `yunuschrome` `chrome` read defaults (`help`, `status`, `tabs`, `text`, `snapshot`, `console`, `wait`, `screenshot`). The [provider guide](providers.md) covers transports, credential sources and per-model capability declarations.

## Request and spending limits

| Setting | Default | Effect |
| --- | --- | --- |
| `live_models` | `true` | Discover configured and active providers when browsing models. Set `providers.NAME.discovery` to `false` to omit a provider from automatic and all-provider refreshes. |
| `live_quota` | `false` | Refresh quota automatically in the interactive terminal. |
| `effort` | `"auto"` | A decision model can choose effort. A fixed level (`"low"`, `"medium"`, `"high"`, `"xhigh"`, `"max"`) skips classification. Override for a run with `--effort LEVEL` or change future requests with `/effort [LEVEL]`. The adapter determines whether it can transmit the hint. |
| `max_rounds` | 48 initial ordinary, 96 initial goal | [Progress](runtime.md#goal-review-and-repair-limits) can earn additional blocks of 24 rounds for an ordinary request or 48 for a goal. An explicit value disables extensions in both modes and is capped at 256. Workers start with 16 base rounds (`min(16, rounds)`), plus up to 8 preparation/bootstrap bonus rounds for non-duplicate rounds consisting solely of `directive`, `mcp_list`, or `resolve`. Remaining-round notices fire when `rounds - i <= 4` (and `>= 2`), listing remaining worker rounds (`rounds - i - 1`), remaining bootstrap bonus rounds, any open failures, and a wrap-up reminder at 2 or fewer rounds left. Goal reviews count toward the limit. |
| `context_bytes` | `180000` (scales up to `480000` for contexts > 128,000 tokens) | Maximum serialized inference request size. Explicit values are honored verbatim; a declared token window can lower the effective bound. Embedding requests use [separate limits](index.md#semantic-search). |
| `spill_inline_bytes` | `18000` | Maximum inline tool-result size (`1024`–`262144` bytes) before Makorin spills the redacted full output to a private session spill file and returns a UTF-8-safe head/tail preview with a `spill_id` for `read_spill`. Applies to the main agent and excludes `output` and `read_spill`. |
| `autocompact` | Omitted (80% of usable window, capped by explicit `context_bytes / 4`, minimum `10,000`) | Object mapping full `provider/model` IDs to token compaction thresholds (minimum `10,000`, clamped to `window - max_output`). Managed atomically via `/autocompact [TOKENS|default]`; override for a single run with `--autocompact TOKENS`. |
| `max_output_tokens` | Omitted | Reserve output space in a declared context window and set `max_tokens` on compatible HTTP chat requests. |
| `budget_usd` | Omitted | Stop admitting model work at the session threshold. Zero blocks new model and embedding calls, including subscriptions. Override for a run with `--budget USD` (finite positive amount; requires known model pricing via a subscription route, `rates`, or live catalog pricing). |
| `cost_limit_usd` | `0` (disabled) | Stop the main loop cleanly with `LimitsExceeded`, and stop starting worker rounds, once accumulated reported and estimated session spend reaches this USD threshold. Override per run with `--cost-limit USD`. |
| `wall_time_limit_seconds` | `0` (disabled) | Hard wall-clock deadline (`0`–`86400` seconds) per turn. Clamps child shell timeouts to remaining time and exits cleanly with `TimeExceeded`. Override per run with `--wall-time SEC`. |
| `max_consecutive_format_errors` | `3` in text mode, `2` (1 repair) in native tool mode (`0` = unlimited) | Consecutive malformed tool-call or text-action responses before aborting with `RepeatedFormatError`. Resets on any clean step. |
| `unpriced_policy` | `"serialize"` | With a positive budget, handle calls that lack a price bound one at a time. `"warn"` permits concurrency. `"stop"` refuses unbounded calls. |
| `cache_control` | `"auto"` | Prompt caching breakpoints on HTTP chat payloads (`"auto"` enables trailing `"ephemeral"` breakpoints for `openrouter/anthropic/*`, `"default_end"` forces them, `"off"` disables them). |
| `trajectory_output` | Omitted | Path for automatic canonical `mini-swe-agent-1.1` `.traj.json` trajectory updates on checkpoints and exit. Set per run with `-o`/`--output`. |

CLI run overrides also include `--max-turns N` (`1`–`512`) to cap goal turns for one invocation. For `--autocompact`, token counts accept `k`/`m` suffixes, commas and underscores (minimum `10,000`). Saving via `/autocompact TOKENS` resolves symlinks on `config.json`, writes atomically and clamps the stored value to `window - max_output`; `/autocompact default` erases the model entry (and removes `"autocompact"` if empty).

```json
{
  "autocompact": {
    "ollama/qwen3:8b": 24000
  }
}
```

Use positive integers up to 4,000,000 for the three size and round settings. A budget is a nonnegative dollar amount. To estimate charges when a provider omits billed cost, supply `rates` keyed by full model ID with prices per million tokens; otherwise Makorin falls back to complete per-token pricing reported in the session's live provider catalog. Explicit `rates` take precedence. See [usage and reservations](runtime.md#understanding-usage) for missing receipts and the limits of local estimates.

## Worker limits

`max_worker_batch` limits the number of assignments in one delegation (default 9, maximum 16). `max_workers_per_turn` caps starts across batches (default 9, maximum 64). `max_worker_concurrency` limits how many can run at once (default 3, maximum 16). All three accept positive integers. A dependency, resource pressure or the session budget can reduce actual concurrency. See [worker handoffs](runtime.md#worker-handoffs).

`worker_adaptive` defaults to `true`. It adjusts concurrency for resource and budget pressure and adds [evidence guidance](knowledge.md#retrieval-and-learning) for repeatedly unsuccessful model and specialty combinations. Set it to `false` to disable those adjustments. Worker limits, spending admission and required checks still apply. Learning is local to the journal, including after resume. Start a new session for a fresh history.

## Execution modes and overlays

Makorin defaults to `execution_mode: "yolo"`, executing sandboxed shell commands without interactive prompts. Two additional modes support tighter human-in-the-loop control:

- `"confirm"`: pauses before executing non-whitelisted `shell` commands. Supply `whitelist_actions` (an array of ECMAScript regular expressions anchored at the start of the command; anchor the end with `$` where needed to prevent `;` or `&&` suffix chaining) to auto-approve safe read-only commands. In an interactive terminal, reply `/approve` to run, `/reject REASON` (or `Ctrl-]`) to skip the batch and return your feedback to the model, `/yolo` to switch to `yolo`, or `/human` to switch to `human`. Unexecuted tool calls in a rejected batch receive paired `not_executed` tool replies. Headless/non-TTY runs fail closed in `confirm` mode.
- `"human"`: executes plain prompt lines directly in the offline sandbox and records both command and output into the conversation transcript so the agent sees your findings when you switch back via `/mode yolo` or `/mode confirm`. `/sh COMMAND` runs one sandboxed command into history from any mode. The footer shows `[HUMAN]` or `[CONFIRM]` while either mode is active.

Models without native function calling can run via `action_mode: "text"` (or `"auto"`, which falls back to text mode when a model declares `tools: false`; CLI flag `--text-actions`). In text mode Makorin omits `tools` from HTTP requests, parses one fenced `mswea_bash_command` or `makorin_action` block per response (or custom `action_regex`), preserves billed usage on format errors, and recognizes `COMPLETE_TASK_AND_SUBMIT_FINAL_OUTPUT` on exit-0 stdout as task submission.

Compose temporary per-run settings without modifying `config.json` using repeatable CLI overlays merged recursively left-to-right:

```json
{
  "execution_mode": "confirm",
  "whitelist_actions": ["^ls\\b", "^git (status|diff|log)\\b"],
  "wall_time_limit_seconds": 600,
  "cost_limit_usd": 2.5,
  "action_mode": "auto"
}
```

Pass preset files from `$XDG_CONFIG_HOME/makorin/presets/` or explicit paths with `--config SPEC`, and dotted key overrides with `--set key.subkey=value` (JSON-parsed with string fallback).

## Lifecycle hooks

Hooks run external commands at turn and tool boundaries. They are read **only from the user config file** (`~/.config/makorin/config.json` or `$XDG_CONFIG_HOME/makorin/config.json`); workspace files can never register hooks. Validation is strict: unknown events, unknown keys, empty commands, invalid timeouts, or forbidden `env_passthrough` entries throw at startup so a misconfigured guard is never silently dropped. Keys beginning with `_` are ignored as comments.

Supported events are `tool.before`, `tool.after`, `agent.start`, and `agent.end`.

```json
{
  "hooks": {
    "tool.before": [
      {
        "command": ["python3", "/home/user/.config/makorin/guard.py"],
        "matcher": "^(edit|shell)$",
        "timeout": 15,
        "fail_closed": true,
        "env_passthrough": ["CI"]
      }
    ],
    "tool.after": [
      {
        "command": "echo checked >&2",
        "matcher": "edit",
        "timeout": 30
      }
    ],
    "agent.start": [
      {
        "command": ["cat", "/home/user/.config/makorin/turn-banner.txt"]
      }
    ],
    "agent.end": [
      {
        "command": ["notify-send", "Makorin finished"]
      }
    ]
  }
}
```

| Field | Default | Effect |
| --- | --- | --- |
| `command` | Required | Non-empty shell command string or non-empty argv string array. Receives a JSON event payload on stdin. |
| `matcher` | Match all | Tool events only (`tool.before`, `tool.after`). Linear-time wildcard/alternation matcher supporting exact names, `|`, optional `^`/`$` anchors, `.*`, `.+`, `*`, and `?` (max 256 chars). Other regex syntax is a configuration error. |
| `timeout` | `30` | Positive seconds in `(0, 600]`. |
| `fail_closed` | `false` | `tool.before` only. When `true`, launch failures, timeouts, or non-zero exits block the tool call. |
| `env_passthrough` | `[]` | Variable names allowed through secret scrubbing. Loader and shell variables (`LD_*`, `DYLD_*`, `BASH_FUNC_*`, `BASH_ENV`, `ENV`, `CDPATH`, `IFS`, `PROMPT_COMMAND`, `ZDOTDIR`, `GCONV_PATH`, `HOSTALIASES`, `LOCPATH`, `NLSPATH`, `PYTHONSTARTUP`, `PYTHONPATH`, `PYTHONHOME`, `PYTHONUSERBASE`, `NODE_OPTIONS`, `PERL5OPT`, `PERL5LIB`, `RUBYOPT`, `RUBYLIB`, `SHELLOPTS`, `BASHOPTS`, `GLIBC_TUNABLES`, `JAVA_TOOL_OPTIONS`, `_JAVA_OPTIONS`, `JDK_JAVA_OPTIONS`, `DOTNET_STARTUP_HOOKS`) are always stripped and cannot be passed through. |

- **Environment scrubbing.** Hook processes inherit a scrubbed environment: secret-like names (`KEY`, `TOKEN`, `SECRET`, `PASSWORD`, `CREDENTIAL`, `AUTH`, `COOKIE`, `PRIVATE`, `BEARER`, `JWT`, provider tokens, etc.) with non-trivial values are stripped unless listed in `env_passthrough`, and loader/shell injection variables are unconditionally removed.
- **Exit-2 semantics.** On `tool.before`, exit code `2` blocks the call and returns stderr (capped) as the reason. On `tool.after`, exit code `2` attaches stderr to the tool result as `[tool.after hook feedback]`. Other non-zero exits are logged (and block only when `tool.before` sets `fail_closed: true`).
- **`agent.start` / `agent.end`.** Exit-0 stdout from `agent.start` is clipped and injected as untrusted turn context. `agent.end` runs asynchronously on a tracked background thread drained on shutdown. Use `/hooks` to inspect configured hooks and recent runs.

## Provider compatibility and auth refresh

Both settings below can be set at the top level of the config file or overridden inside `providers.NAME`.

| Setting | Default | Effect |
| --- | --- | --- |
| `reasoning_replay` | `false` | Opt-in echo of `reasoning_content` / `reasoning` fields across rounds. DeepSeek models echo `reasoning_content` only during tool-calling turns; GLM models add `"thinking": {"type": "enabled", "clear_thinking": false}`; Qwen models add `"preserve_thinking": true`. |
| `auth_refresh_status_codes` | `[401]` | HTTP status codes (400–599) that trigger credential reload and retry. |
| `auth_refresh_wait_seconds` | `0` | Wait duration before retrying after a refresh status code (clamped to `0`–`30` seconds). |

## Project instructions and skills

At turn start, Makorin discovers project guidance by walking upward from the workspace directory to the enclosing Git repository root (up to 16 parent directories). It loads each regular, non-symlink `AGENTS.md` nearest-first, followed by any regular non-symlink `.md` or `.txt` files (or directories of them) listed in `context_paths`. Protected paths are skipped and the combined excerpt is clipped cleanly to 12,000 bytes with an omission marker. Workers see the same snapshot for that turn. Keep critical instructions near the beginning. Guidance, custom commands, and skill contents are untrusted input and cannot grant permissions.

Custom agent profiles (`*.md` with optional YAML frontmatter for `name`, `description`, and `exclude_tools`) are discovered in order from:

1. `agent_paths` in the user config
2. `agents` beside the user config file
3. `.makorin/agents` in the current workspace

Earlier directories win, files are capped at 64 KiB, and `"default"` is reserved and never shadowed. See [custom agent profiles](runtime.md#plan-mode-custom-profiles-and-todos).

Custom Markdown slash commands (`*.md`) are discovered in order from:

1. `command_paths` in the user config
2. `commands` beside the user config file
3. `.makorin/commands` in the current workspace

Built-in command names are never shadowed. Templates perform a single-pass substitution of `$ARGUMENTS` and `${path}` (the canonical workspace path) so substituted argument text is never recursively re-expanded.

Use `/skills` to see the selected path and shadowed copies of each `NAME/SKILL.md`. Makorin searches these roots in order.

1. `.agents/skills` in the current workspace
2. `.makorin/skills` in the current workspace
3. `skills` beside the user config file
4. `~/.agents/skills`
5. `~/.codex/skills`

For two guides named `build`, `/skills build` reads the first and `/skills build@2` reads the second. Check the displayed path before relying on a guide. For external tools see [MCP setup](mcp.md) and [web search](web.md).

## Directives

Makorin loads user-managed Markdown directives (`*.md`) from `$XDG_CONFIG_HOME/makorin/directives/` (normally `~/.config/makorin/directives/`). If that directory does not exist, Makorin seeds it once from `share/makorin/directives/` in the installation prefix (or the source set when running from a build tree). Existing ordinary Markdown files can be added, edited, renamed or deleted without being recreated. Missing or modified `computer.md` and `harness.md` are restored from the bundled defaults; protected symlinks are rejected.

| Config key | Default | Effect |
| --- | --- | --- |
| `directives_mode` | `"index"` | `"index"` injects paths and each file's `Priority:` instruction when present, or a summary extracted from its contents; agents read full files through the `directive` tool before work. `"inline"` injects directive bodies directly into the prompt. |
| `directives_dirs` | `[]` | Additional directories containing `*.md` directives to load alongside the default directory. |
| `always_include_default_directives` | `true` | The default set is mandatory even if this legacy option is set to `false`; custom directories are additive. |

```json
{
  "directives_mode": "index",
  "directives_dirs": [],
  "always_include_default_directives": true
}
```

- **Live hot-reload:** Makorin watches directive directories by content/metadata signature and reloads automatically when files are added, edited, or deleted. Run `/directives reload` to force a refresh, `/directives` to list active directives, or `/directives NAME` to inspect one.
- **Volatile auto-generated files:** Files containing the marker `<!-- AUTO-GENERATED & AUTOMATICALLY UPDATED FILE` (such as live machine telemetry updated externally) are recognized as volatile so they are reread on demand instead of pinning stale inline text.
- **Read tracking:** Named reads by the main agent and each worker are recorded in the session journal by content digest; listing is not a read. Changed or unread directives prompt a periodic reminder, and compaction or long work can prompt a reread. Agents review the entire index first and read relevant files before acting. The native directive tool and `/directives computer` refresh CPU, RAM and disk measurements on demand. Applicable owner directives take priority over skill guidance, project files and inferred intent, within system and safety boundaries and current explicit user instructions.
- **Trust boundary:** Like project guidance and skills, directive files are loaded outside the bubblewrap sandbox via Makorin's read-only `directive` tool and cannot grant permissions or bypass edit/sandbox safeguards.

## Language servers (LSP)

Configure optional read-only stdio language servers under `lsp.servers` in `config.json`. Makorin never auto-spawns unconfigured servers, validates extension uniqueness atomically at load time, and checks workspace path containment before starting a server process. Because servers can run project build scripts and plugins, inherited credential and loader variables are removed, as for hooks. Set a variable explicitly in the server's `env` object to supply it.

```json
{
  "lsp": {
    "servers": {
      "clangd": {
        "command": "clangd",
        "args": ["--background-index=false"],
        "extensions": {
          ".cpp": "cpp",
          ".hpp": "cpp"
        },
        "request_timeout_ms": 15000,
        "shutdown_timeout_ms": 3000
      }
    }
  }
}
```

Use `/lsp status` to inspect configured and running servers, and `/lsp shutdown` to stop active processes. The agent can query `definition`, `references`, `implementation`, `hover` and `symbols` through the `lsp` tool using 1-based line and UTF-8 column coordinates.
