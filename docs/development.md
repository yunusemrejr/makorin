# Changing Makorin

Start with the [build instructions](../README.md#install). Keep the build tree separate from your installed binary. During development, invoke `build/makorin` explicitly so a copy earlier on `PATH` cannot hide your changes.

See the [engineering notebook](engineering-audit.md) for the session lifecycle, recovery checks and audit findings.

## Trace an edit

Suppose a worker formats `src/lexer.cpp`. The command exits with code 0, but the user still sees **Unverified**. Follow the file through four distinct steps.

1. **Capture.** [`shell`](../src/actions.cpp) runs in a disposable overlay. Only declared `outputs` become replacement proposals. A successful formatter with no declared outputs leaves the checkout alone.
2. **Review and publish.** [`Engine::tool`](../src/engine.cpp) routes generated proposals through the same edit path as direct replacements. The worker’s scope and review still apply. [`edit_workspace`](../src/actions.cpp) saves a snapshot and records intent before publishing. Inspect `applied` even on failure. Earlier files in a batch may already be visible.
3. **Check the saved file.** [`Evidence::start_check` and `record`](../src/evidence.cpp) compare file metadata around a separate main-agent check. A worker’s own required check only satisfies its assignment. An edit during the check, an unexpected exit or a command that only lists tests can leave the file unchecked.
4. **Finish or recover.** The main loop revalidates the saved paths before accepting a final answer. [`Journal::checkpoint`](../src/state.cpp) can save an incomplete conversation. A complete checkpoint closes the corresponding request. [`Engine::retry`](../src/turn.cpp) reconciles snapshots with current files and keeps uncertain effects visible even on restart.

For the exact tool arguments, see [generated outputs](actions.md#keeping-a-formatter-or-generator-result) and [verification](runtime.md#how-a-turn-finishes). For a real session, inspect [the journal](runtime.md#reading-a-receipt) before repeating an action.

## Where to change behavior

| Change | Keep these paths in agreement | Exercise |
| --- | --- | --- |
| Slash command or model picker | [Command table and completions](../src/commands.cpp), [session command dispatch](../src/session_commands.cpp), [entry point](../src/main.cpp), [terminal text helpers](../src/terminal_text.cpp), [terminal UI](../src/terminal.cpp) and [command reference](../README.md#command-reference) | [Pseudoterminal and pipe tests](../tests/cli.cpp) |
| Agent tool or worker permission | [Schema and helpers](../src/engine_helpers.cpp) ([header](../src/engine_helpers.hpp)), [dispatch and results](../src/engine.cpp), [review policy](../src/engine_review.cpp), [worker assignments](../src/turn.cpp) and [evidence rules](../src/evidence.cpp) | [Scripted conversations](../tests/engine.cpp) and [file operations](../tests/actions.cpp) |
| Provider or usage | [Payload construction and decoding](../src/provider.cpp), [Antigravity](../src/antigravity.cpp), [admission](../src/accounting.cpp) and [journal totals](../src/state.cpp) | [Provider fixtures](../tests/provider.cpp) and [usage checks](../tests/main.cpp) |
| Resume, export or mail | [Journal replay](../src/state.cpp), [retry](../src/turn.cpp) and [bridge](../src/bridge.cpp) | [Journal recovery](../tests/journal.cpp) and [bridge delivery](../tests/bridge.cpp) |
| Search | [Workspace scan and vector cache](../src/index.cpp), [Git views](../src/repository.cpp) and [web results](../src/web.cpp) | [Index fixtures](../tests/index.cpp), [Git fixtures](../tests/main.cpp) and [web fixtures](../tests/web.cpp) |
| Code inspection | [Lexical search and Clang analysis](../src/inspect.cpp), [stdio LSP pool](../src/lsp.cpp) and [workspace reads](../src/actions.cpp) | [Pagination, Unicode and rename previews](../tests/inspect.cpp) and [LSP and harness suites](../tests/deepseek_harness.cpp) |
| Session branching, FTS5 search and spills | [Fork/rewind/title](../src/session_ops.cpp), [SQLite FTS5 index](../src/session_search.cpp), [spill store](../src/spill.cpp), [secret scanner](../src/secrets.cpp) and [guards](../src/guards.cpp) | [DeepSeek-harness unit and E2E suite](../tests/deepseek_harness.cpp) |
| Evidence and progress | [Result fingerprints](../src/progress.cpp), [retrieval ranking](../src/router.cpp) and [control overlays](../src/actions.cpp) | [Learning signals](../tests/intelligence.cpp) and [loopback regressions](../tests/supervisor.py) |
| Prompt retention and supervision | [Context and result store](../src/context.cpp), [compaction, review and goal lifecycle](../src/engine_review.cpp), [observation tracking](../src/supervision.cpp) and [verification](../src/evidence.cpp) | [Scripted conversations](../tests/engine.cpp) and [journal replay](../tests/journal.cpp) |
| Config overlays, text actions, modes and trajectories | [Config overlays](../src/config_overlay.cpp), [text-based actions](../src/text_actions.cpp), [execution modes](../src/execution_mode.cpp) and [trajectory inspector](../src/trajectory.cpp) | [Mini-SWE contracts](../tests/miniswe.cpp) and [CLI tests](../tests/cli.cpp) |
| Lifecycle hooks, profiles and guidance | [Hooks](../src/hooks.cpp) ([header](../src/hooks.hpp)) and [profiles/commands/guidance](../src/profiles.cpp) ([header](../src/profiles.hpp)) | [Scripted conversations](../tests/engine.cpp) and [provider fixtures](../tests/provider.cpp) |
| Plan mode and unified diff edits | [Plan sessions](../src/plan.cpp) ([header](../src/plan.hpp)), [unified diff parser](../src/diffapply.cpp) ([header](../src/diffapply.hpp)) and [file actions](../src/actions.cpp) | [File operations](../tests/actions.cpp) and [scripted conversations](../tests/engine.cpp) |
| Resident JSONL server and FD hygiene | [Serve protocol](../src/serve.cpp) ([header](../src/serve.hpp)) and [UniqueFd](../src/raii.hpp) | [Serve protocol](../docs/serve.md) and [CLI tests](../tests/cli.cpp) |
| MCP transport | [Connection lifecycle](../src/mcp.cpp) and [tool review policy](../src/engine.cpp) | [Stdio and loopback tests](../tests/mcp.cpp) |
| CLI options and headless output | [Option parser and JSON summary](../src/cli_options.hpp) and [implementation](../src/cli_options.cpp) | [Pseudoterminal and pipe tests](../tests/cli.cpp) and `tests/mini_features.cpp` |
| Trust, allow rules and project MCP pinning | [Trust declarations](../src/trust.hpp) and [implementation](../src/trust.cpp) | `tests/mini_features.cpp` and [Stdio and loopback tests](../tests/mcp.cpp) |
| Context reporting and auto-compaction | [Compaction declarations](../src/compaction.hpp) and [implementation](../src/compaction.cpp) | `tests/mini_features.cpp` and [Scripted conversations](../tests/engine.cpp) |
| Directives | [Directives header](../src/directives.hpp), [implementation](../src/directives.cpp) and [harness directive](../directives/harness.md) | [Scripted conversations](../tests/engine.cpp) and [Documentation check](../tests/docs.py) |

## Run the offline checks

From the repository root, rebuild before invoking CTest. Use the contract label or an exact test name to shorten a local iteration.

```sh
cmake --build build --parallel 2
ctest --test-dir build -L contracts --no-tests=error --output-on-failure
ctest --test-dir build -R '^index_cache$' --no-tests=error --output-on-failure
ctest --test-dir build -R '^terminal$' --no-tests=error --output-on-failure
python3 tests/docs.py build/makorin
python3 tests/supervisor.py build/makorin
python3 tests/provider_recovery.py build/makorin
python3 tests/slop.py build/makorin
python3 tests/model_memory.py build/makorin
python3 tests/model_picker.py build/makorin
python3 tests/viewport.py build/makorin
python3 tests/active_terminal.py build/makorin
python3 tests/follow_up.py build/makorin
python3 tests/serve_protocol.py build/makorin
python3 tests/directive_resume.py build/makorin
```

- The `contracts` label runs eight processes. Four cover core behavior, integrations, Mini-SWE and interactive features. The other four isolate turn execution, reliability, long goals and recovery, including real bubblewrap commands. Use `ctest --test-dir build -R contracts_turns --output-on-failure` or `build/makorin_tests --suite turns` for all four turn groups. Run `build/makorin_tests` without arguments to exercise all cases in one process. A machine without usable namespaces cannot exercise that path. Check `bwrap --help` for `--tmp-overlay` and inspect the failing command’s diagnostics.
- `index_cache` builds the index fixture with mock embeddings so it can count cache hits and misses without an account.
- `terminal` drives the supplied executable through a Linux pseudoterminal and pipes. To test a staged install, run `build/terminal_test /absolute/path/to/bin/makorin`.
- `viewport.py` uses tmux to check pinned rows, paging, selection, resize, cumulative billing, session isolation and native scrollback during a 4,300-line burst.
- `follow_up.py` needs tmux. It runs a goal against a loopback router and checks call prices, a message sent mid-turn, cancellation, a follow-up that asks for subagents and a message typed while the last answer arrives.
- `active_terminal.py` needs tmux. It checks the active task at 156 and 62 columns, holds a loopback request open while switching models, checks three concurrent shell outcomes and pairs each tool call with its journal receipt.
- `directive_resume.py` checks a parallel list and named read against a loopback provider. It edits a directive during a pause, restarts the executable, then checks prompt order, request identity and journal receipts.
- The Python 3 supervisor test uses a loopback model. It exercises stale check inputs, stalled reads, active job polling, pre-edit controls and retry after a weak control. It also sends varied history queries, attempts a disposable shell write, saves a real HTML change and checks that the research tools return after the save. It changes a file after an observation and checks the next request, then verifies that an unsupported completion exits with status 2.
- The Python 3 documentation check compares the command table with `--help`, runs the offline first session in a temporary home, checks local Markdown links and parses fenced JSON examples. It uses only the standard library.

`CMakeLists.txt` runs `cmake/version.cmake` at configure time and on every incremental build via the `makorin_version` custom target (`ALL`, dependency of `core`) to refresh `generated/version.hpp` from `src/version.hpp.in`. It sets `MAKORIN_GIT_REVISION` (emitted as the `MAKORIN_REVISION` macro) to `git rev-parse HEAD`, appending `-dirty` when `git status --porcelain --untracked-files=no` is nonempty, or `unknown` if Git fails.

The [Linux workflow](../.github/workflows/check.yml) shows the Release and sanitizer configurations. The separate [provider smoke test](providers.md#inventory-and-diagnostics) uses a real account and is excluded from normal builds and CTest.

## Invariants worth testing

- **Replay.** Append an event, close the writer, reopen the journal and compare recovered state. Also try a torn final record. Session previews must be safe while a writer is active.
- **Accounting.** Keep the reservation alive until the usage or unknown-price event is recorded. A malformed response can still incur a charge. Check the next admission decision as well as the displayed total.
- **External effects.** A missing response can follow a successful action. Use a fixture that records the request before disconnecting and assert the number of calls. Check what a retry sees.
- **Concurrent work.** A worker can finish after a correction arrives. Verify that a superseded proposal cannot publish an edit and that the parent checks the final saved content.

## Changing the constitution or review checks

Edit [Constitution.md](../resources/Constitution.md) or the relevant guide in `resources/`. Preserve existing rule IDs. CMake checks the version, article sequence and guide counts before generating headers. Keep the runtime index and the installed byte comparisons in [the output review test](../tests/slop.py) in sync. Test both a defect and a justified exception. Rebuild and run `python3 tests/slop.py build/makorin` and `python3 tests/model_memory.py build/makorin`. Repeat against the installed executable from outside the checkout. Editing an installed Markdown copy does not change the running rules.
