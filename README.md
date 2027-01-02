# Makorin

<img src="docs/makorin.svg" width="360" alt="Makorin, a C++20 coding agent for Linux terminals">

Makorin is a terminal coding agent for Debian-based Linux. Start it in the directory you want to work on. It can trace a bug, edit files and run checks in an offline shell. You can close the terminal, resume by ID and inspect the record of what changed.

[Install](#install) · [First session](#start-a-session) · [Commands](#command-reference) · [Configuration](docs/configuration.md) · [Recovery](docs/runtime.md#receipts-and-recovery) · [Contributing](docs/development.md)

## Install

Makorin builds one C++20 executable. It uses Git and bubblewrap at runtime and links to the system's libcurl, ICU, OpenSSL and SQLite. Subscription providers use their signed-in CLI clients. Makorin itself needs no Python or JavaScript runtime.

On Ubuntu 26.04 or a comparable Debian system with bubblewrap overlay support, start in a Makorin checkout.

```sh
sudo apt install build-essential clang cmake git bubblewrap libssl-dev libcurl4-openssl-dev libicu-dev libsqlite3-dev nlohmann-json3-dev
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel 2
ctest --test-dir build --output-on-failure
cmake --install build --prefix "$HOME/.local"
export PATH="$HOME/.local/bin:$PATH"
makorin --version
```

Check that `bwrap --help` lists `--tmp-overlay`. The host must allow the required namespaces. The shell refuses to run if isolation fails. The offline tests actually compile and execute a small program inside this environment.

## Built-in reviews

Every acting agent and reviewer receives the [Makorin constitution](resources/Constitution.md). Makorin checks relevant drafts, saved changes and tool activity against four guides. A finding identifies the affected area and prompts a correction. An unresolved review leaves the request **Unverified**. See [what the reviewer receives](docs/runtime.md#built-in-output-review) for scope, cost and limits.

| Read offline | Guide |
| --- | --- |
| `makorin --constitution` | [Responsibilities, authority and verification](resources/Constitution.md) |
| `makorin --delivery-guide` | [10 checks for documentation, research, interaction and delivery](resources/Delivery.md) |
| `makorin --slop-guide` | [400 UI, UX and copywriting patterns](resources/UI_UX_and_Copywriting_Slop.md) |
| `makorin --harness-guide` | [30 checks for tool choice, Yun services, delegation and recovery](resources/Harness_Awareness.md) |
| `makorin --engineering-guide` | [62 checks for code, contracts, tests, comments and documentation](resources/Software_Engineering.md) |

The executable contains the Markdown. Installation also places readable copies under `share/makorin` in the installation prefix. Rebuild and reinstall after editing a guide.

Starter Markdown directives live in `directives/` and install under `share/makorin/directives/`. A fresh profile is seeded from the installed set. Add, edit, rename or delete ordinary Markdown files freely; missing or modified `computer.md` and `harness.md` are restored from the installed defaults, or from copies inside the executable when it runs without them. Inspect directives with `/directives`. Makorin tells the main agent and workers to review the entire index and read relevant directives before consulting skills, inspecting project files or inferring intent. See [directive configuration](docs/configuration.md#directives) and [harness overview](directives/harness.md).

## Start a session

```sh
cd /path/to/your/project
makorin doctor
makorin
```

`doctor` checks Git and bubblewrap versions and contacts **every configured MCP server** to list its tools. It does not test model access or run a sandboxed command.

Try these commands at the Makorin prompt. They work without a model account and leave your project files untouched.

```text
/session
/retry list
/quit
```

Copy the `makorin resume mk-…` command from `/session` and run it in the same directory. The retry list in a fresh session should say `No unfinished request`. If you lose the command, use `makorin sessions`. Each physical directory has its own session list, even inside a single Git checkout.

### Ask the first question

The first session defaults to `chatgpt/default`. Sign in to Codex with ChatGPT, or select another provider with `/model`. For local inference, start a compatible server and choose a tool-capable model it serves, for example `/model ollama/qwen3:8b`. Then ask a question about this checkout, such as “Where does the build find SQLite? Show the file and line.”

For one request from your usual shell, run `makorin -p "Describe how the build finds SQLite"`. This starts a new session with your saved model choices. Progress and the resume command go to stderr. Use `-p -` or `--goal -` to read up to 65,536 bytes of prompt from standard input. Use [the exit status](docs/runtime.md#exit-status) in scripts. Pass `-o run.traj.json` to save a `mini-swe-agent-1.1` trajectory after each checkpoint, and inspect saved trajectories or sessions step-by-step with `makorin inspect run.traj.json` (or `makorin inspect DIRECTORY`). Layer per-run overrides without editing your config file using repeatable `--config SPEC`, `--set key.subkey=value`, `--wall-time SEC`, `--cost-limit USD`, `--mode yolo|confirm|human`, `--yolo`, and `--text-actions`.

To drive multiple turns from a host process over bidirectional JSONL on stdin/stdout, run `makorin serve`. See the [serve protocol](docs/serve.md).

CLI options compose across interactive, resume and headless runs:

| Flag | Effect |
| --- | --- |
| `-c`, `--continue` | Resume the most recent session in this workspace. Cannot be combined with `-r`/`--resume`. |
| `-r`, `--resume ID` | Resume a session by exact ID or unique prefix (same as `makorin resume ID`). |
| `--goal TASK` | Run a headless goal turn with review and verification. Cannot be combined with `-p`/`--print`. |
| `--verify CMD` | Run a sandboxed verification command before blind goal review. |
| `--max-turns N` | Cap goal turns for this run (`1`–`512`). |
| `--budget USD` | Override the session budget for this run (finite positive USD amount; requires known model pricing via a subscription route, configured `rates`, or live pricing). |
| `--json` | Emit a structured JSON summary for `-p`/`--print` or `--goal` runs. See [headless JSON output](docs/runtime.md#headless-json-output). |
| `--model PROVIDER/ID` | Override the main model for this run. |
| `--effort LEVEL` | Override reasoning effort (`auto`, `low`, `medium`, `high`, `xhigh`, `max`). |
| `--autocompact TOKENS` | Override the auto-compaction threshold for this run (minimum `10,000`; accepts `k`/`m` suffixes). |
| `--allow RULE` | Repeatable prefix rule bypassing the action review model for matching single shell commands or MCP tools. Still runs inside bubblewrap. See [allow rules](docs/actions.md#allow-prefixes). |

### Switch sessions

Type `/resume` to search by request excerpt, date or session ID. Use ↑ and ↓ to preview matches and Enter to switch. Two sessions can share a directory. Only one process can write a given session, so a failed switch to a locked session keeps the current one open. An unfinished marker means at least one request still needs attention.

### Edit a prompt and follow the work

Use **Ctrl-O** to insert a newline and Enter to submit. Backspace removes a whole character, including combining marks. **Ctrl-P** cycles through agents, tools, context, usage, decisions and failures, system resources, history and a compact view. **Ctrl-N** advances within the current panel. Start with `MAKORIN_COMPACT=1` to hide the panel.

**Page Up** and **Page Down** scroll the transcript while the header, input and footer stay in place. Page Down returns to live output at the end. In a picker the same keys page through choices. The terminal still owns mouse selection and native scrollback.

The live footer shows the running command, task count and active task when space permits. Use `/todos` for the complete session list. Completed commands get one preview line, with the exit status and receipt ID on failures. Use `/history` to inspect commands, `/retrieval` for automatic lookups and `/retry list` for unfinished requests.

The footer tracks elapsed time, session spend, tool and MCP calls, decisions and active workers. A decision request can answer several questions. The two decision counts show new answers and provider calls. Switching models retains earlier charges across roles and providers. Narrow panes abbreviate names and totals. Use `/usage` for the full ledger. The working view shows services in use. Cycle to Usage for detailed service counts or System for CPU, RAM and free space. Wide terminals can show the detailed team view alongside worker activity. For example, `layout·inv 3/7✓` means the layout investigator made three model requests and seven tool calls. A running worker shows `…`, a failure shows `!` and an interruption shows `×`. **Ctrl-N** cycles through workers when the line fills. Use `/agents` for full names and model assignments or `/agents reports` for recent handoffs. The footer retains the latest 128 names and the total number started.

MCP counts include dispatches from automatic lookups, configured web search and explicit calls, including client failures. Recommendations, rejected requests and tool listings are excluded. Older journals without dispatch records cannot supply these counts. Compact labels follow the same order as the wide view, from Context, Wiki, Skills, Powers and Components to Notes and Chrome. **Dec**, **Emb** and **Rev** track decision, embedding and review requests. The arrows show input and output tokens. Embeddings show input tokens only. Spend updates with receipts, with `~` for estimates and `?` for missing prices. Subscription calls are counted separately. Use `/usage` for the breakdown.

### Run a shell in the background

Ask Makorin to run a long check in the background and continue with independent work. Main and worker agents can use `shell` with `background: true`. The job runs in the same offline, disposable workspace as foreground commands. Up to four jobs can run at once for up to 300 seconds each. Named file outputs and expected failures need a foreground command.

Use `/jobs` for recent jobs, `/jobs ID` for details or `/jobs cancel ID` to stop one. Type `/jobs cancel ` and use Tab to fill an ID before pressing Enter. The footer shows active jobs. The agent receives the result automatically and waits for its remaining jobs before signing off. Only completed checks against the tested revision can verify edits. Ctrl-C cancels the turn and its jobs. Resuming shows interrupted jobs without relaunching them.

### Follow a plan and review

Before saving a batch, Makorin prints the planned action and records the paths, purpose and minimum checks. It reopens the saved files immediately. A line such as `1 file matched · verification pending` means the bytes are right and the behavioral check is still due. Inspect the details with `/why plan`, `/why readback` and `/requirements`.

Use `/goal TASK` for work that needs sustained investigation and an extra review. Progress can extend the default round allowance without a manual retry. An explicit `max_rounds` or goal `--max-turns` caps the loop. The lower limit wins. Further messages in that session keep the same priority, even after `makorin resume`. Use `/goal status`, `/goal resume` or `/goal clear` to manage the active goal, or start a fresh session with `/new` for ordinary work. See [goal review and repair limits](docs/runtime.md#goal-review-and-repair-limits).

Project-local memory lives in `memory/INDEX.md` alongside workspace `/note` records. When present as a regular file, its index is injected as untrusted context at turn start. Run `/dream` to review linked memory files, merge duplicates and drop superseded facts. See [project memory and `/dream`](docs/runtime.md#project-memory-and-dream).

If a file update gets stuck in research, send `Stop searching and apply the changes`. Makorin pauses new searches, keeps local reads and edits available, and asks the agent to save a supported change or identify what is missing. After an interruption, `just apply it` can resume the pending implementation. See [research limits and recovery](docs/runtime.md#when-a-tool-loop-stalls).

### Check whether a test catches the bug

Ask Makorin to run the regression test on the saved fix, then try the same test with the previous version of the edited file. The `contrast` tool restores that file only inside a disposable shell. Use `/why regression control` to see whether the test caught the expected failure, passed both versions or produced an inconclusive result. See the [worked example](docs/actions.md#regression-controls).

When an agent keeps getting the same results, Makorin suggests changing approach. Use `/why progress` to see the stalled rounds and their reported usage. [Session learning](docs/knowledge.md#retrieval-and-learning) uses the journal to rank optional lookups and guide workers without calling another model.

### Correct work in progress

While Makorin is working, type a message and press Enter to send it to the current turn. Makorin applies it after the current step and rechecks earlier work. If the turn has already closed, your message becomes the next request. **Ctrl-]** opens a separate correction line when you want to keep an unfinished draft; Esc discards it. Ctrl-C cancels the active turn. A message sent after you cancel a goal continues that goal. Changes already saved remain on disk.

Type **`/`** while work continues to open suggestions. Choose **`/model`**, filter the list and press Enter. **Main** shows the last model called and **Next** shows a pending change. The next main request uses the new selection, including a later round of the same goal. A call already in flight finishes on its original model. The other role pickers work the same way at round boundaries. Workers already in a batch keep their model. Makorin remembers all five role choices across new sessions and workspaces, including `off`. Resuming a session restores its own selections. [How config changes affect a saved selection](docs/configuration.md#model-roles)

You can also run `/agents`, `/jobs`, `/usage`, `/session`, `/history`, `/export` and `/help` during a turn. Other commands stay in the draft for review after the turn.

### Check the checkout and GitHub

The Git tool reads the real checkout even though the shell has no Git metadata. `/git diff` and `/git staged` show tracked changes. Both accept a relative path. Use `/git status` for untracked files.

`/git verify` reads the current branch from the configured GitHub origin over SSH or HTTPS. It reports the two commit IDs, whether they match and whether the tree is clean. Only a clean match sets `verified` to true. A missing branch or failed lookup leaves the match unknown. Each check is a fresh observation. It cannot tell you who pushed the commit.

When you ask for a GitHub update in an interactive session, Makorin can commit the verified files and push to the current branch of an SSH origin. Check the proposed repository, branch, message and paths. Type `/git approve TOKEN` with the code shown, or `/git decline`. [Publication checks and recovery](docs/actions.md#github-publication)

### Recover a request

If an edit lacks a passing check or a required operation failed, the terminal shows **Unverified** with the reason and request ID. Inspect `/history` and use `/retry ID` to continue. For the active unfinished goal or a single pending request, typing `go on` or `continue` resumes the original request with its saved changes. A conflict pauses automatic continuation. Use `/retry ID resume` after checking the files, `/retry ID restart` to rebuild the conversation from the request and its known effects, or `/retry ID abandon` to close it without changing any files. [Recovery and exit codes](docs/runtime.md#receipts-and-recovery)

### Find a command or model

Type `/` to browse commands. Type part of a name or description to filter the list. Use ↑ and ↓ to move, Page Up and Page Down to skip a screen, Tab to fill the prompt, and Enter to choose. Esc hides suggestions and leaves your draft in place. Tab reopens the list.

- Type `/models` to see all five roles. Press Enter to print the list, or move to a role with ↑ or ↓ and press Enter to edit it. You can also type `/models worker` and press Enter. The list uses your current selections, including changes queued during a turn.
- Type `/model` to preview choices. Press Space or Enter, then type part of a model ID. For example, `/model qwen` filters the list to matching IDs. Select a row with ↑ or ↓ and press Enter. A provider ending in `/` leaves room for you to type the ID. You can also enter a full ID directly.
- Model pickers and `/capabilities` load configured and active providers in the background. Try `/model chatgpt`, `/model gemini/helium`, `/model grok/grok-4.7`, `/sub-model deepseek pro` or `/decision-model jev`. The highlighted choice follows its ID as results arrive. Use Esc to dismiss the list. The input stays above suggestions and status.
- Run `/models-refresh all` or name a provider such as `/models-refresh openrouter`. The last successful list stays available on failure. Use `"live_models": false` for manual discovery and see [provider settings](docs/providers.md#inventory-and-diagnostics) for details.
- In the interactive picker, type `/help working tree` to find commands by description. In scripts, use an exact command such as `makorin -p "/help git"`. When a skill name occurs in several locations, choose a numbered source such as `name@2`. Try `/git sta` to choose between status and staged changes, `/skills ` to find a guide, or `/mcp ` to find a server. Use Tab to insert a folder for `/index` or `/semantic`, or a filename for `/export`. Commands that take free text show the expected argument and leave the wording to you.

## Command reference

In a terminal, Enter can open a picker. With `-p` or piped input, use complete commands and full model IDs. Run `makorin --help` for the installed version’s syntax.

| Command | Effect |
| --- | --- |
| `/goal TASK` | Mark this request and later requests in this session important. Use `status`, `resume` or `clear` to inspect, continue or end goal mode. |
| `/plan`, `/build` | Enter read-only Plan mode with a per-session plan file, or return to Build mode. |
| `/agent [NAME]` | List or switch custom agent profiles (`default` restores built-in). |
| `/hooks` | Inspect configured lifecycle hooks and recent hook runs. |
| `/todos` | Show the structured task checklist for this session. |
| `/summary` | Summarize this session’s progress concisely without editing files. |
| `/model`, `/sub-model`, `/review-model` | Show the current selection. Append a provider/model ID to change it here and in future sessions. Workers and reviewers inherit the main model unless set. |
| `/models` | List the five model choices. In the terminal, select a role to open its picker. |
| `/models-refresh [PROVIDER]` | List supported providers or refresh one provider or all active providers. |
| `/decision-model` | Select an OpenRouter decision model for automatic effort and progress assessments. |
| `/embedding-model` | Select a vector model for explicit semantic search. |
| `/context` | Inspect context window usage, compaction threshold and byte/token breakdown. |
| `/compact` | Compact the active conversation now while keeping current state and paired tool calls. |
| `/autocompact [TOKENS|default]` | Show, set or clear the per-model auto-compaction threshold in `config.json`. |
| `/index [query]`, `/semantic query` | Map the workspace, rank matches locally, or combine independent [semantic and lexical results](docs/index.md#semantic-search). |
| `/git [view]` | Inspect status, branches, log or statistics. Use `/git patch [file]` and `/git staged-patch [file]` for changes. Use `/git verify` to check live GitHub state. |
| `/compare ID ID` | Compare two to six full model IDs. Check whether a value comes from configuration, a provider listing or session observations. |
| `/favorite [ID]`, `/profile` | List or toggle favorites. Use `/profile save NAME` and `/profile load NAME` for [workspace model settings](docs/configuration.md#workspace-profiles). |
| `/cache` | Compare reported cache hits, estimates and the most recent prompt prefix by model and role. |
| `/requirements`, `/graph` | Trace tasks to their [dependencies and receipts](docs/knowledge.md). |
| `/knowledge [TEXT]`, `/evidence` | Inspect observations, retrieved material and claims. Filter by a path or receipt ID. |
| `/verify [LEVEL]` | Show or set the [minimum check strength](docs/runtime.md#verification-levels). |
| `/mode [yolo\|confirm\|human]` | Show or switch the [shell execution mode](docs/configuration.md#execution-modes-and-overlays) (`yolo`, `confirm` with regex whitelist, or `human`). |
| `/approve`, `/reject [TEXT]`, `/yolo`, `/human` | Answer a pending [confirm-mode](docs/configuration.md#execution-modes-and-overlays) shell prompt. |
| `/sh COMMAND` | Run a command directly inside Makorin's offline sandbox and record both command and output in conversation history. |
| `/effort [LEVEL]` | Show or set reasoning effort for subsequent requests (`auto`, `low`, `medium`, `high`, `xhigh`, `max`). |
| `/jobs` | Inspect monitored shells or cancel one by ID. |
| `/agents`, `/health` | Inspect active assignments and handoffs, or check pending work and failures. |
| `/tools [QUERY]`, `/retrieval` | Find available tools and skills, or inspect recent lookups. |
| `/intelligence`, `/decisions`, `/why [TEXT]` | Inspect active settings, decision records and reasons for actions. |
| `/learning [TEXT]` | Inspect tool outcomes, automatic lookup use and specialist costs by model. |
| `/usage`, `/quota`, `/resources` | Inspect model and role totals, subscription windows, CPU, memory and disk. |
| `/mcp [server]`, `/skills [name]` | Discover server tools and inspect skill origins. Use `/skills NAME@2` for the second source. |
| `/directives [reload | NAME]` | List, reload or inspect Markdown directives from `~/.config/makorin/directives/`. |
| `/lsp [status\|shutdown]` | Inspect configured stdio language servers or stop running LSP processes. |
| `/spills [ID \| sweep]` | List, read line slices of, or safely sweep expired spilled tool outputs. |
| `/peers`, `/inbox` | Find live collaborators or collect messages. |
| `/notes [TEXT]`, `/note TEXT`, `/history [TEXT]` | Read and record workspace knowledge or search recent journals. |
| `/search-sessions QUERY` | Full-text BM25 search across workspace sessions (SQLite FTS5) with lineage deduplication. |
| `/title [TEXT]` | Show or pin a sanitized, control-stripped title for the active session. |
| `/fork [TURNS]`, `/rewind [N]`, `/lineage` | Branch or rewind a session non-destructively into a new child session, or view the workspace lineage tree. |
| `/dream` | Review `memory/INDEX.md`, its routed files and `/notes`; merge duplicates and remove superseded facts. |
| `/session`, `/sessions`, `/resume` | Show the current ID, list sessions or switch to a saved session. |
| `/new [MODEL]` | Start a fresh session, optionally switching the main model. |
| `/retry list` | List unfinished requests without executing them. |
| `/retry [ID]` | Retry a request. With no ID, the command can rerun the most recent pending request. [Inspect effects and choose a recovery action](docs/runtime.md#choose-a-recovery-action) first. |
| `/export PATH` | Create a private JSONL copy, or a canonical `mini-swe-agent-1.1` `.traj.json` trajectory when the path ends with `.traj.json`. Existing destinations are refused. |
| `/cleanup` | Report possible leftovers for inspection. Nothing is removed. |
| `/capabilities [MODEL]`, `/help [COMMAND]` | Inspect capability declarations or command syntax. |
| `/quit`, `/exit` | End the session. Saved work remains available to resume. |

Use `off` to reset an optional role to its [default](docs/configuration.md#model-roles). After a model switch, the status line waits for input usage from the active model. `/usage` retains earlier totals by model and role. Ctrl-O inserts a newline. In a multiline draft, ↑ and ↓ move between lines and nearby lines stay visible. Outside the picker, ↑ on the first line and ↓ on the last line recall earlier input from this workspace, including past sessions. Makorin redacts recognized credentials and keeps the latest 250 entries in the private state directory. Entries over 8 KB last only for the current session. Left and Right edit the current line. Ctrl-A and Ctrl-E move to either end. Ctrl-U and Ctrl-K clear text on either side. Ctrl-C cancels work. A bracketed paste that would exceed the 65,536-byte input limit discards the draft and prints a warning. Ctrl-D exits at an empty prompt. Set `NO_COLOR=1` for plain output or `MAKORIN_REDUCED_MOTION=1` to keep color without animation.

## Choose providers

Set defaults in `~/.config/makorin/config.json` or `$XDG_CONFIG_HOME/makorin/config.json`. For example, to start new sessions against a local Ollama server and browse models manually, use the following settings. Replace the model ID with one installed on your server.

```json
{
  "model": "ollama/qwen3:8b",
  "live_models": false
}
```

See [configuration and role defaults](docs/configuration.md) for effort, budgets, skills and session precedence. The [provider guide](docs/providers.md) covers subscription CLIs, HTTP credentials, model discovery and custom endpoints. Current transports carry text and tool calls. Declaring a media capability does not enable attachment uploads or rendering.

## What can change on disk?

- The shell runs in an offline, disposable overlay. Compile and run in one invocation. To keep formatter or generator results, the agent can name text outputs for the same review and snapshot process as direct edits. Other build products disappear on exit.
- Persistent edits use exact matching, reject common credential paths, and save private recovery snapshots. Worker edits, bulk changes and removals need a separate model decision. The review transcript records the proposal, reason and alternative when provided.
- A configured MCP server or subscription CLI is trusted software with its own access. A browser or desktop server can act outside the shell. Review its permissions before connecting it. Project-local `mcp.json` or `.mcp.json` stdio servers require interactive SHA-256 trust approval before they load and are never auto-approved in headless or piped runs. See [project-local MCP trust](docs/mcp.md#project-local-mcp-configuration). Makorin does not offer an unrestricted host shell, privileged system administration, or an automatic production deployment path.
- A cloud model receives the messages and tool excerpts needed for the turn. Semantic search can send code to its model. Earlier notes can be reused in the same workspace. Switching providers can transfer retained context to the new provider. Use local models for private projects and keep sensitive material outside the working directory.

## How it works

Read the [constitution](resources/Constitution.md), [runtime and journal guide](docs/runtime.md), [workspace safeguards](docs/actions.md), [index design](docs/index.md), [MCP setup](docs/mcp.md), [local collaboration protocol](docs/bridge.md), [serve protocol](docs/serve.md) and [web search behavior](docs/web.md).

The [harness engineering guide](docs/harness-engineering.md) collects lessons that apply to any agent harness. The [maintainer guide](docs/development.md) traces one edit through the code and maps changes to offline tests. The Release and sanitizer jobs in [Linux checks](.github/workflows/check.yml) both run the shell and terminal tests, then run the terminal suite again against a staged installation. ICU provides Unicode segmentation and case handling for search.

The test suite uses deterministic providers, local child processes, a loopback HTTP fixture, real filesystem operations and a Linux pseudoterminal. It requires no API keys and consumes no model tokens. [MIT licensed](LICENSE).
