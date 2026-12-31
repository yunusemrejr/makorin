# Harness Architecture & Operating Environment (Makorin)

Scope: Explains the Makorin C++20 harness — its runtime loop, native tools, `parallel` worker scheduler, `/goal` engine, directives index, journal/recovery model, providers, and slash commands.

Complements `system-awareness.md` (resource limits & runtime constraints) and `safeguards.md` (sandbox and edit protections).

## What You Are Running Inside

Makorin is a single-binary C++20 terminal coding agent for Debian-based Linux. It runs offline checks in a bubblewrap overlay, saves private recovery snapshots for every edit, records an append-only JSONL journal under `$XDG_STATE_HOME/makorin/`, and requires real evidence against saved files before accepting completion.

### Core Runtime Architecture
- **Execution Engine (`Engine::ask`, `Engine::tool`)**:
  - Sends stable system instructions, constitution, directives index, and tool definitions ahead of changing observations for KV cache stability.
  - Defaults to `execution_mode: "yolo"` (offline bubblewrap shell with no prompt). Supports `"confirm"` (regex `whitelist_actions` + interactive `/approve` / `/reject`) and `"human"` (run prompt lines directly in the sandbox).
  - Supports native function calling and text-action mode (`action_mode: "text"` / `"auto"`).
  - Recovers from provider length cutoffs (`thinking`, `text`, `tool`) and empty replies with up to 2 targeted continuation prompts.
  - Runs 2–8 contiguous pure read-only tool calls (without `poll_seconds`) concurrently and commits results in emitted order.
- **Multi-Model Roles**:
  - `model` (`/model`) — main conversation (default `chatgpt/default`).
  - `sub_model` (`/sub-model`) — `parallel` workers (inherits main unless set).
  - `review_model` (`/review-model`) — action proposals, worker edits, output review, and blind goal review (inherits main unless set).
  - `decision_model` (`/decision-model`) — optional OpenRouter decision model for automatic effort and progress assessments.
  - `embedding_model` (`/embedding-model`) — optional vector model for semantic `search`.
- **Execution Modes & Policies**:
  - Build mode (`/build`) — full editing and tool access subject to review and sandbox policy.
  - Plan mode (`/plan`) — read-only allowlist plus `plan_file`, `plan_exit`, `todo_write`, `ask_user`, non-mutating `git`, and `shell` without `outputs`.
  - Custom agent profiles (`/agent [NAME]`) — may only narrow tools via `exclude_tools`; never grant permissions.

---

## Native Tool Surface

| Tool Group | Exact Tools | Purpose |
|---|---|---|
| Files & Code | `read`, `edit`, `inspect`, `search`, `lsp` | Workspace reads, 3-tier/unified-diff atomic edits, AST/symbol inspection, lexical/semantic search, read-only stdio LSP |
| Shell & Verification | `shell`, `shell_job`, `contrast` | Offline bubblewrap overlay shell (1–300s, `background: true`, `outputs`, `checks`, `inputs`), job management, regression controls |
| Git | `git`, `git_changes` | Real-checkout Git inspection, incremental status, `verify`, `recover`, `publish` (main agent) |
| Delegation | `parallel` | Disjoint-scope sub-agent workers with `depends_on`, `deliverable`, and `check` (main agent only) |
| Context & Directives | `directive`, `skills`, `quality_guide`, `knowledge`, `history`, `note`, `output`, `read_spill`, `session_search` | Read directives from `~/.config/makorin/directives/`, read `SKILL.md`, query built-in guides, inspect evidence/history/spills/FTS5 search |
| Planning & Control | `plan_file`, `plan_exit`, `todo_write`, `goal_done`, `ask_user`, `resolve` | Plan mode file/exit, task checklist, goal completion evidence, optional user questions, failure explanations (main-only where restricted) |
| External & IPC | `mcp_list`, `mcp_call`, `web_search`, `peers`, `send_peer` | MCP discovery/calls, public web search (or configured MCP search), local YunBridge peer coordination |
| Telemetry | `resources`, `capabilities` | Live CPU/RAM/disk/session accounting and model routing/media capability declarations |

---

## Key Harness Subsystems

1. **Directives Index (`directives_mode: "index"`)**:
   - Reads `*.md` from `~/.config/makorin/directives/` (or `$XDG_CONFIG_HOME/makorin/directives/`, plus any configured `directives_dirs`).
   - Injects a crisp index (name and 1-line summary) into the prompt prefix; read full content on demand via the native read-only `directive` tool (works in Build, Plan, Confirm, parallel read-only dispatch, and workers without mounting `$HOME` into bubblewrap).
   - Auto-reloads when files are added, edited, or deleted.
2. **Built-in Constitution & Guides**:
   - Compiled into the binary (`--constitution`, `--delivery-guide`, `--slop-guide`, `--harness-guide`, `--engineering-guide`) and searchable via `quality_guide`.
3. **Autonomous `/goal` Engine**:
   - Marks requests `important` in `/requirements`, extends default 96-round allowance in blocks of 48 on real progress (up to 6 extensions unless `max_rounds` is explicit), runs optional `--verify CMD` in bubblewrap before blind `goal_review()`, accepts `goal_done` evidence, pauses cleanly on `BLOCKED:`, and supports at most two goal review passes per revision.
4. **Persistence, Search & Spills (`$XDG_STATE_HOME/makorin/`)**:
   - Append-only JSONL journals with `checkpoint` / `checkpoint_delta`, private edit snapshots, SQLite `receipts/` store (for `output`), SQLite FTS5 `search.sqlite` (for `session_search` / `/search-sessions`), and private `0600` spill files (for `read_spill` / `/spills`).
   - Non-destructive branching via `/fork [TURNS]`, `/rewind [N]`, and `/lineage`.
5. **Project Memory & `/dream`**:
   - If `memory/INDEX.md` exists as a regular non-symlink file inside a non-symlink `memory/` directory, injects a redacted 16,000-byte excerpt as untrusted context alongside `/note` records.

---

## Key Slash Commands

- **Session & Navigation**: `/session`, `/sessions`, `/resume`, `/new [MODEL]`, `/retry [ID] [resume|restart|abandon]`, `/fork [TURNS]`, `/rewind [N]`, `/lineage`, `/title [TEXT]`, `/search-sessions QUERY`, `/export PATH`, `/quit` (`/exit`)
- **Work & Modes**: `/goal TASK|status|resume|clear`, `/plan`, `/build`, `/agent [NAME]`, `/mode [yolo|confirm|human]`, `/sh COMMAND`, `/todos`, `/summary`, `/dream`, `/verify [LEVEL]`
- **Models & Context**: `/model`, `/sub-model`, `/review-model`, `/decision-model`, `/embedding-model`, `/models`, `/models-refresh [PROVIDER]`, `/effort [LEVEL]`, `/context`, `/compact`, `/autocompact [TOKENS|default]`, `/cache`, `/compare ID ID`, `/favorite [ID]`, `/profile [save|load NAME]`, `/capabilities [MODEL]`
- **Inspection & Tools**: `/directives [reload | NAME]`, `/skills [NAME[@VARIANT]]`, `/mcp [SERVER]`, `/lsp [status|shutdown]`, `/spills [ID | sweep]`, `/jobs [ID | cancel ID]`, `/agents [reports]`, `/hooks`, `/tools [QUERY]`, `/retrieval`, `/index [query]`, `/semantic query`, `/git [VIEW]`
- **Evidence, Collaboration & Telemetry**: `/requirements`, `/graph`, `/knowledge [TEXT]`, `/evidence`, `/why [TEXT]`, `/health`, `/intelligence`, `/decisions`, `/learning [TEXT]`, `/usage`, `/quota`, `/resources`, `/cleanup`, `/notes [TEXT]`, `/note TEXT`, `/history [TEXT]`, `/peers`, `/inbox`, `/help [COMMAND]`
