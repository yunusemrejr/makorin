# System & Runtime Awareness (Makorin)

Scope: Authoritative reference for Makorin's runtime limits, resource checking (`resources` / `/resources`), accounting, sandbox boundaries, and shell execution constraints on Linux.

## Check Live Resources Before Heavy Work

Never assume host CPU, RAM, or disk capacity. Use Makorin's native `resources` tool (or ask the user to run `/resources`, `/usage`, and `/quota`) before launching large builds, test suites, or multi-worker batches.

- **`shell` runs in an offline bubblewrap overlay**:
  - No network access inside `shell`.
  - No `$HOME` mount and no `.git` metadata mount.
  - Synthetic minimal `/etc/passwd` and `/etc/group` entries (`root`, `makorin`, `nobody`).
  - Overlay writes are disposable on exit unless captured via `outputs` (up to 32 regular text files, 64 KiB combined original + 64 KiB combined result).
  - POSIX `/bin/sh` only (no Bash arrays, `[[ ... ]]`, or `PIPESTATUS`).
  - Timeout defaults to `60`s, clamped to `1`–`300`s. Command limit: `32,768` bytes.
- **Offline toolchains exposed read-only (when installed in standard locations)**:
  - Rust stable GNU/Linux rustup toolchain + public crates.io index/cache (temporary `CARGO_HOME`; no Cargo credentials or config).
  - Go module cache at `/opt/gomodcache` (`GOPROXY=off`, `GOSUMDB=off`, disposable `GOPATH` and `GOCACHE` under `/tmp`).
  - nvm Node at `/opt/node` when system `node` is absent (`npm_config_offline=true`, temporary npm cache; no `~/.npmrc`).
- **Background jobs (`shell` `background: true`)**:
  - Up to **4 concurrent** background jobs per session, up to **300s** each.
  - Inspect or cancel via `shell_job` (or `/jobs`, `/jobs ID`, `/jobs cancel ID`).
  - Named `outputs` and `expected_exit` require a foreground `shell` call.
  - Wait for remaining jobs before finalizing; only completed checks against the current revision verify edits.

---

## Context, Spill, Receipt & Spending Limits

| Limit | Default | Config / Override |
|---|---|---|
| Request size (`context_bytes`) | `180,000` bytes (scales up to `480,000` for contexts >128k tokens) | `context_bytes` |
| Auto-compaction threshold | `max(10,000, input_limit / 4)` clamped to `window - max_output` | `autocompact`, `/autocompact`, `--autocompact` |
| Spill threshold (`spill_inline_bytes`) | `18,000` bytes (`1,024`–`262,144`) | `spill_inline_bytes`; read via `read_spill` / `/spills` |
| Retained receipt store (`receipts/`) | Up to 8 MiB/result, 4,096 refs, 64 MiB/session | Read via `output` by receipt ID and byte offset |
| Read tool (`read`) | Up to 500 lines, 1 MiB regular text file | Relative workspace paths only |
| Edit tool (`edit`) | 1–100 changes/batch (or unified `diff` up to 64 files, 4 MiB/file) | Atomic snapshots, 3-tier matching |
| Ordinary / goal rounds | `48` ordinary / `96` goal (progress-extended +24 / +48, up to 6 extensions) | `max_rounds` (fixed cap <=256 disables extensions) |
| Wall-clock deadline | Disabled (`0`) | `wall_time_limit_seconds` / `--wall-time SEC` |
| Session budget / cost limit | Disabled | `budget_usd` / `--budget USD`, `cost_limit_usd` / `--cost-limit USD` |
| Worker concurrency | `3` concurrent, `9` batch, `9` per turn | `max_worker_concurrency`, `max_worker_batch`, `max_workers_per_turn` |
| Format error limit | `3` text mode, `2` native tool mode | `max_consecutive_format_errors` |
| Polling deadline (`poll_seconds`) | `1`–`60`s on read, Git, peer, and resource tools | Non-fatal `polling_deadline_reached` |

---

## Heavy-Job Discipline

1. **Check before compiling or testing big projects**: Scale parallelism (e.g., `--parallel 2` or `--parallel 4`) so builds do not exhaust RAM or throttle CPU.
2. **Avoid filling `/tmp` with huge artifacts**: Many Linux systems back `/tmp` with RAM (`tmpfs`). Keep large temporary outputs bounded and clean up build noise inside the overlay.
3. **Never assume GPU / CUDA**: Check hardware explicitly with `resources` or a quick read-only probe before attempting GPU-accelerated workloads.
4. **Keep outputs compact**: Pipe noisy logs or inspect slices with `read_spill` / `output` instead of flooding context.
5. **Respect `budget_usd` and `wall_time_limit_seconds`**: Track spend via `/usage` and cache hit rates via `/cache`. Note `~` marks local estimates and `?` marks unknown prices.
