# Makorin

<img src="docs/makorin.svg" width="360" alt="Makorin, a C++20 coding agent for Linux terminals">

Start in a project directory. Ask Makorin to trace a bug, change the code, and run a check. Close the terminal and return to the same conversation by ID. The session keeps its model choices, tool receipts, notes and usage totals.

Makorin builds one C++20 executable for Debian-based Linux. It uses the system's Git and bubblewrap, links to libcurl, ICU and SQLite, and reads JSON with nlohmann/json. Subscription accounts use their own signed-in CLI clients. No Python or JavaScript runtime is required by Makorin itself.

## Install

On Ubuntu 26.04 or a comparable Debian system with bubblewrap overlay support, run the following in a checkout.

```sh
sudo apt install build-essential cmake git bubblewrap libcurl4-openssl-dev libicu-dev libsqlite3-dev nlohmann-json3-dev
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel 2
ctest --test-dir build --output-on-failure
cmake --install build --prefix "$HOME/.local"
export PATH="$HOME/.local/bin:$PATH"
makorin --version
```

Check that `bwrap --help` lists `--tmp-overlay`. The host must allow the required namespaces. The shell refuses to run if isolation fails. The offline tests actually compile and execute a small program inside this environment.

## Start a session

```sh
cd /path/to/your/project
makorin doctor
makorin
```

The first screen prints a copyable resume command. Run it in the same directory. Type `/resume` to preview other sessions in the same workspace. Search by request excerpt, date or session ID, move with ↑ and ↓, and press Enter to switch. A session open elsewhere stays locked and your current session remains available. Use `makorin sessions` or `/sessions` for a plain list. An unfinished marker means at least one request still needs attention. Use `/retry list` to see the pending IDs. Only one process can open a session at a time. Different sessions can share a checkout.

The default model is `chatgpt/default`. Sign in to Codex with ChatGPT, or use `/model` before the first request. To work locally, start a compatible inference server and select a tool-capable model it actually serves, such as `/model ollama/qwen3:8b`. For one request, use `makorin -p "Describe how the build finds SQLite"`. Progress and the resume command go to stderr.

### Correct work in progress

While Makorin is working, press **Ctrl-]** to open a correction. Enter queues it for the current turn. Esc discards the draft. Makorin applies corrections at a safe boundary and rechecks earlier work. Ordinary typing stays in the next prompt for review. Ctrl-C cancels the active turn. Changes already saved remain on disk.

### Recover a request

If an edit lacks a passing check or a required operation failed, the terminal shows **Unverified** with the reason and request ID. Inspect `/history` and use `/retry ID` to continue. A conflict pauses automatic continuation. Use `/retry ID resume` after checking the files, `/retry ID restart` to rebuild the conversation from the request and its known effects, or `/retry ID abandon` to close it without changing any files. [Recovery and exit codes](docs/runtime.md#receipts-and-recovery)

### Find a command or model

Type `/` to browse commands. Type part of a name or description to filter the list. Use ↑ and ↓ to move, Page Up and Page Down to skip a screen, Tab to fill the prompt, and Enter to choose. Esc hides suggestions and leaves your draft in place. Tab reopens the list.

- Type `/model` to preview choices. Press Space or Enter, then type part of a model ID. For example, `/model qwen` filters the list to matching IDs. Select a row with ↑ or ↓ and press Enter. A provider ending in `/` leaves room for you to type the ID. You can also enter a full ID directly.
- Model pickers and `/capabilities` load configured and active providers in the background. Try `/model chatgpt`, `/model gemini/helium`, `/sub-model deepseek pro` or `/decision-model jev`. The highlighted choice follows its ID as results arrive. Use Esc to dismiss the list. The input stays above suggestions and status.
- Run `/models-refresh all` or name a provider such as `/models-refresh openrouter`. The last successful list stays available on failure. Use `"live_models": false` for manual discovery and see [provider settings](docs/providers.md#inventory-and-diagnostics) for details.
- Type `/help working tree` to find commands by description. When a skill name occurs in several locations, choose a numbered source such as `name@2`. Try `/git sta` to choose between status and staged changes, `/skills ` to find a guide, or `/mcp ` to find a server. Use Tab to insert a folder for `/index` or `/semantic`, or a filename for `/export`. Commands that take free text show the expected argument and leave the wording to you.

| Command | Effect |
| --- | --- |
| `/goal TASK` | Runs the task and requests an additional evidence review before the final answer. |
| `/model`, `/sub-model`, `/review-model` | Show the current selection. Append a provider/model ID to change it for this session. Workers and reviewers inherit the main model unless set. |
| `/models-refresh [PROVIDER]` | List supported providers or refresh one provider or all active providers. |
| `/decision-model` | Select a classifier for automatic effort. Chat models can also extract evidence from long results. |
| `/embedding-model` | Select a vector model for explicit semantic search. |
| `/index [query]`, `/semantic query` | Map the workspace, rank matches locally, or rerank candidates with cached vectors. |
| `/git [view]` | Inspect status, branches, log or statistics. Use `/git patch [file]` and `/git staged-patch [file]` for changes. |
| `/usage`, `/quota`, `/resources` | Inspect model and role totals, subscription windows, CPU, memory and disk. |
| `/mcp [server]`, `/skills [name]` | Discover server tools and inspect skill origins. Use `/skills NAME@2` for the second source. |
| `/peers`, `/inbox` | Find live collaborators or collect messages. |
| `/notes`, `/note TEXT`, `/history TEXT` | Read and record workspace knowledge or search recent journals. |
| `/session`, `/sessions`, `/resume` | Show the current ID, list sessions or switch to a saved session. |
| `/retry` | Find unfinished requests by ID or preview text. Inspect prior effects before retrying. |
| `/export PATH` | Create a private JSONL copy of this session. Existing destinations are refused. |
| `/cleanup`, `/capabilities`, `/help`, `/quit` | Inspect possible leftovers, see the active model's declarations, list commands, or exit (`/exit` also works). |

Use `off` to clear an optional model. After a model switch, the status line waits for input usage from the active model. `/usage` retains earlier totals by model and role. Outside the picker, ↑ and ↓ recall earlier input. Left and Right edit the current line. Ctrl-A and Ctrl-E move to either end. Ctrl-U and Ctrl-K clear text on either side. Ctrl-C cancels work. A bracketed paste that would exceed the 65,536-byte input limit discards the draft and prints a warning. Ctrl-D exits at an empty prompt. Set `NO_COLOR=1` for plain output or `MAKORIN_REDUCED_MOTION=1` to keep color without animation.

## Choose providers

The private config lives at `~/.config/makorin/config.json`, or under `$XDG_CONFIG_HOME`. Copy only the sections you need. Use environment variable names or an owner-only JSON credential file. Keep secrets out of the repository.

```json
{
  "model": "chatgpt/default",
  "favorites": ["chatgpt/default", "gemini/default", "ollama/qwen3:8b"],
  "live_quota": true,
  "providers": {
    "gemini": {"transport": "antigravity", "cli": "agy", "model": "gemini-4-carbon-low"},
    "openrouter": {"api_key_env": "OPENROUTER_API_KEY"},
    "orcarouter": {"api_key_env": "ORCAROUTER_API_KEY"},
    "deepseek": {"api_key_env": "DEEPSEEK_API_KEY"},
    "lab": {"base_url": "http://127.0.0.1:9100/v1", "local_inference": true}
  }
}
```

Use `agy models` to pick a Gemini model available to your account. The [provider guide](docs/providers.md) covers Gemini CLI, ChatGPT, hosted APIs, Ollama, LM Studio, llama.cpp, Antseed, custom endpoints, routing restrictions and media declarations. The model transports currently carry text and tool calls. A media capability declaration alone does not upload attachments or add a renderer.

## What can change on disk?

- The shell runs in an offline, disposable overlay. Compile and run in one invocation. To keep formatter or generator results, the agent can name text outputs for the same review and snapshot process as direct edits. Other build products disappear on exit.
- Persistent edits use exact matching, reject common credential paths, and save private recovery snapshots. Worker edits, bulk changes and removals need a separate model decision. The review transcript records the proposal, reason and alternative when provided.
- A configured MCP server or subscription CLI is trusted software with its own access. A browser or desktop server can act outside the shell. Review its permissions before connecting it. Makorin does not offer an unrestricted host shell, privileged system administration, or an automatic production deployment path.
- A cloud model receives the messages and tool excerpts needed for the turn. Semantic search can send code to its model. Earlier notes can be reused in the same workspace. Switching providers can transfer retained context to the new provider. Use local models for private projects and keep sensitive material outside the working directory.

## How it works

Read the [constitution](src/constitution.hpp), [runtime and journal guide](docs/runtime.md), [workspace safeguards](docs/actions.md), [index design](docs/index.md), [MCP setup](docs/mcp.md), [local collaboration protocol](docs/bridge.md) and [web search behavior](docs/web.md).

The Release and sanitizer jobs in [Linux checks](.github/workflows/check.yml) both run the shell and terminal tests, then run the terminal suite again against a staged installation. ICU provides Unicode segmentation and case handling for search.

The test suite uses deterministic providers, local child processes, a loopback HTTP fixture, real filesystem operations and a Linux pseudoterminal. It requires no API keys and consumes no model tokens. [MIT licensed](LICENSE).
