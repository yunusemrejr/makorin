# Clean Codebase Architecture & Large-Repo Hygiene

Scope: Practical discipline for managing large codebases, cleaning up accumulated entropy, and keeping repositories understandable, modular, and reliable.

Complements `linesofcode.md` (file-size & naming rules), `refactoring.md` (step-by-step refactoring patterns), and `codebaseisimportant.md` (stewardship mindset).

## Structural Foundations of a Healthy Codebase

1. **One-Way Acyclic Dependency Graph**:
   - Dependencies flow strictly inward/downward: `entrypoints/UI/CLI -> orchestration/use-cases -> pure domain core -> leaf types/constants`.
   - Adapters (HTTP, DB, filesystem, subprocesses) import domain types/interfaces; pure domain logic never imports UI, CLI, or live network clients.
   - Zero circular imports or headers. If `A` depends on `B` and `B` depends on `A`, extract the shared contract/types into a small leaf module `C` that both depend on.
2. **Explicit Boundaries & Minimal Surface Area**:
   - Keep internal helpers module-private (anonymous namespaces / `static` in C++, `_helper` in Python, unexported in Go/Rust/TS) and keep public APIs narrow and obvious.
   - Validate untrusted data **once** at the ingress boundary (CLI flags, HTTP bodies, config files, env vars, tool outputs) and pass strongly typed, normalized data inside.
   - Keep one authoritative owner per business rule, schema, constant, or default. Duplicated rules silently drift and cause contradictory bugs.
3. **Clear Separation of Concerns**:
   - Never mix terminal/HTML formatting, retry loops, disk caching, and domain parsing inside one function.
   - Separate configuration loading from runtime execution so every module can be instantiated and tested deterministically without touching global state or live networks.

---

## Taming a Chaotic or Legacy Codebase

When dropped into a messy, sprawling, or poorly structured repository, resist both extremes: **do not** perform a reckless big-bang rewrite, and **do not** add more chaos on top of existing chaos.

### 1. Map Before Moving Anything
- Use Makorin's `search` (empty query maps folders), `inspect` (`symbols`, `dependencies`, `impact`, `duplicates`), `lsp`, and `git` (`status`, `log`, `diff`) to identify:
  - **Entrypoints**: Where execution actually begins.
  - **Hotspots (High Churn × High Complexity)**: Large files that change frequently and cause recurring bugs — prioritize these over cold, stable legacy files.
  - **Dead zones**: Unreferenced files, orphaned scripts, obsolete feature flags, duplicate implementations of the same job.
- Verify the current build & test baseline inside `shell` before making cleanup edits.

### 2. Stabilize the Perimeter First
- Pin down deterministic tests around the critical paths you are touching.
- Eliminate global mutable state, import-time side effects (reading env vars or opening network/files during initialization), and hidden singletons that make tests flaky or order-dependent.
- Consolidate scattered configuration & environment reads into one documented config boundary.

### 3. Clean Incrementally by Hotspot
- **Delete dead code boldly (once verified unused)**: Search the whole repo (`search`, `inspect` references/callers), dynamic registries, configs, entrypoints, and tests. Commented-out code blocks, unused imports, unreachable branches, and obsolete shims poison search results and mislead future readers — Git history preserves old code; the live tree should not.
- **Collapse duplicate implementations**: When two modules implement slightly different versions of the same parser, key loader, or formatter, pick or build one clean owner, migrate all callers, test both paths, and delete the duplicate.
- **Replace sprawling God files with focused submodules**: Keep thin compatibility wrappers only when external callers require them, and remove internal forwarding noise once callers are updated.
- **Normalize error handling**: Replace silent catch-all blocks and vague `"Something went wrong"` strings with specific error types, context-rich messages, and deterministic cleanup (RAII, `with`, `try...finally`).

---

## Large-Codebase Navigation & Operational Hygiene

- **Predictable repo layout**: Anyone opening the root directory should immediately see where source code, tests, docs, scripts, and configs live — keep root clutter out.
- **Accurate living docs**: Keep `README.md`, setup/usage commands, architecture summaries, and config examples synchronized with real code. Delete stale docs that contradict reality.
- **Zero runtime/secret clutter in git**: Keep `.gitignore` strict so caches, logs, temp outputs, `.env`, virtualenvs, and scratch files never pollute commits or status checks.
- **Fast, isolated tests**: Unit tests must never depend on live internet access, host home directories, wall-clock races, or test execution order. Slow integration tests should be cleanly separated or bounded.
- **Consistent tooling**: Honor and keep green the repo's formatter, linter, typechecker, and CI checks (`ctest`, `pytest`, `ruff`, `mypy`, `eslint`, `tsc`, `cargo test`, etc.). Fix root causes rather than adding blind suppression comments.

---

## Smells That Demand Action

| Codebase Smell | Underlying Problem | Clean Fix |
|---|---|---|
| Editing one feature requires touching 6 unrelated files | Leaky abstractions / horizontal layering | Co-locate by domain slice behind a clean module boundary |
| "Nobody knows which of these 3 functions is actually used" | Incomplete past migrations / dead code | Trace callers with `inspect` / `lsp`, consolidate to one owner, delete dead copies |
| 1,500-line file mixing I/O, state, formatting, and CLI | Missing modular decomposition | Extract pure logic, transport/I/O, and UI into focused siblings |
| Circular import/header workarounds | Inverted dependency direction | Extract shared types/interfaces into a leaf module |
| Tests break whenever run in parallel or offline | Hidden global state / unmocked I/O | Inject paths/clients/clocks explicitly; isolate temp dirs |
| Docs describe commands or flags that no longer exist | Documentation drift | Update docs in the same change as the code edit |
