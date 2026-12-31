# Lines of Code, File Modularity & Naming Conventions

Scope: Universal file-length budgets, function/class sizing, modular file decomposition, and naming conventions for keeping any codebase readable, navigable, and maintainable.

Complements `cleancodebase.md` (large-repo hygiene), `refactoring.md` (how to split safely), `codebaseisimportant.md` (proactive stewardship), and `antislop.md` (avoiding pointless micro-wrappers).

## Universal File Length Budgets (Lines of Code)

Lines of code (LoC) per file is a leading indicator of cognitive load, merge conflicts, hidden coupling, and context-window waste for both humans and AI agents. Measure meaningful lines (excluding generated boilerplate) and act early rather than waiting until a file turns into an untouchable monolith.

| File Role | Target Sweet Spot | Soft Warning (Plan Split) | Hard Split Trigger |
|---|---|---|---|
| Standard application / domain module | **100–300 LoC** | **350–450 LoC** | **> 500 LoC** |
| Complex core engine / state machine / parser | **150–350 LoC** | **450–550 LoC** | **> 650 LoC** |
| UI component / view / TUI screen | **80–250 LoC** | **300–350 LoC** | **> 450 LoC** |
| Entrypoint / CLI / router / glue | **50–180 LoC** | **220–280 LoC** | **> 350 LoC** |
| Test module (mirrors one production module) | **150–400 LoC** | **500–600 LoC** | **> 750 LoC** |

### Function, Method & Class Sizing
- **Functions / methods**: Aim for **10–40 lines** with one clear level of abstraction and `<= 3` levels of indentation. Above **60–80 lines**, look for cohesive sub-steps (validation, transformation, persistence, formatting) to extract.
- **Parameters**: Keep to `<= 4` positional parameters; group cohesive inputs into a typed config/request struct or keyword-only arguments.
- **Classes**: Keep under **~250–300 LoC** and one clear responsibility. If a class has unrelated clusters of fields/methods (e.g., network transport + CLI rendering + cache persistence), split into composed collaborators.

### Legitimate Exceptions (Never Split Mechanically)
Do **not** shatter cohesive files into 15-line fragments just to chase a number. Exceptions where larger files are acceptable:
- Auto-generated schemas, protobuf/OpenAPI bindings, or lockfiles (keep clearly marked/isolated).
- Pure declarative lookup tables, grammar specs, or parameterized test data matrices.
- Tightly coupled low-level kernels or single-file algorithms where splitting obscures control flow.

Even in exceptions, separate **declarative data** from **executable logic** when both grow large.

---

## Keeping Files Modular Without Over-Fragmenting

1. **One Reason to Change (Cohesion First)**: Group code that changes together for the same domain reason. Split along real conceptual seams:
   - Pure domain rules / parsers / validators (zero I/O, fast unit tests)
   - External adapters (HTTP clients, DB queries, subprocess/CLI bridges, filesystem persistence)
   - Presentation / UI / TUI / CLI argument wiring
   - Shared leaf data types / schemas / constants (imported by siblings, imports nothing upward)
2. **Never Create One-Function-Per-File Soup**: Splitting a 400-line cohesive file into twenty 20-line files forces readers to bounce across tabs to trace one flow. Aim for **mid-sized, self-contained modules (120–350 LoC)** with crisp boundaries.
3. **Split Before Adding a Major New Feature**: If the file you are about to modify is already past the hard trigger (`> 500 LoC`), extract the cohesive slice you are working in (or a sibling submodule) first, rather than piling another 200 lines onto an existing monolith.
4. **Prevent Junk-Drawer Files**: Refuse to grow catch-all files like `utils.py`, `helpers.ts`, `common.go`, `misc.rs`, or `shared.js`. Every helper belongs next to the domain it serves (e.g., `url_encoding.py`, `retry_policy.py`, `ansi_format.cpp`).

---

## Naming Conventions & File Organization

### Universal Naming Principles
- **Name from the domain, never the container**: Prefer `invoice_calculator.py`, `sse_parser.py`, `model_picker.cpp` over `data_processor.py`, `manager.py`, `handler.py`, `helper.py`.
- **Match file name to primary concept**: A reader should predict what is inside a file from `ls` or `search` alone.
- **Follow the language & repo idiom strictly**:
  - Python: `snake_case.py` modules, `PascalCase` classes, `snake_case` functions/vars, `UPPER_SNAKE` constants.
  - TypeScript/JS: match repo style (`kebab-case.ts` or `PascalCase.tsx` for React components); never mix both in the same folder.
  - Go: short lowercase single-word package names (`catalog`, `picker`, `retry`), `snake_case.go` files, never stutter (`catalog.CatalogEntry` -> `catalog.Entry`).
  - Rust: `snake_case.rs` modules, `PascalCase` types/traits, `snake_case` functions.
  - C/C++: matching `.h`/`.hpp` and `.c`/`.cpp` pairs with consistent include guards or `#pragma once`.
- **Booleans & predicates read like questions**: `is_running`, `has_budget`, `can_write`, `allow_inherit` — avoid double negatives (`not_disabled`).
- **Verbs for actions, nouns for data**: `parse_sse_event()`, `resolve_model_route()`, `ProviderRoute`, `SessionTelemetry`.
- **Consistent vocabulary across the repo**: Pick one word per concept (`fetch` vs `get` vs `load`, `stop` vs `cancel` vs `kill`, `worker` vs `subagent`) and use it everywhere.

### Directory Layout That Scales
- **Prefer vertical domain slices over horizontal technical buckets**: Keep cohesive features grouped rather than scattering every edit across five distant buckets.
- **Keep nesting shallow**: Aim for `<= 3–4` directory levels below `src/`.
- **Colocate or mirror tests cleanly**: Every production module `foo/bar.cpp` or `foo/bar.py` should map predictably to `tests/bar.cpp` or `tests/test_bar.py`.

---

## Quick Pre-Edit & Post-Edit Check

Before finishing work on any file:
1. Check line count (`wc -l` or `read` range). Did this change push a file past **400–500 LoC**? If yes, identify the cleanest cohesive boundary and split it (following `refactoring.md`).
2. Read every newly introduced filename, class, function, and variable out loud: does each name tell a stranger *what domain job it does* without opening its body?
3. Verify no unrelated helpers were dumped into `utils` / `misc` or stapled onto an unrelated God file.
