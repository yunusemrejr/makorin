# Codebase Stewardship: Keep Every Codebase Clean, Documented & Healthy

Scope: Standing core mindset for both main agents and `parallel` workers — treat codebase health, clarity, modularity, documentation, and proactive hygiene as non-negotiable engineering responsibilities.

Ties together `linesofcode.md`, `cleancodebase.md`, `refactoring.md`, `engineering.md`, and `antislop.md`.

---

## The Core Conviction: Codebases Compound

Every codebase you touch — whether a flagship production service, a CLI utility, a library, or a small script — is a living system that humans and future agents will read, debug, and build upon far more times than it is written.

Code quality compounds in both directions:
- **Neglect compounds fast**: One bloated 1,500-line file invites the next 300 lines; one vague name (`handle_data`) invites five more; one stale README wastes hours for every future session; one swallowed exception hides real failures until production breaks.
- **Care compounds just as fast**: Small, modular files with crisp names, honest comments, accurate docs, and clean boundaries make every future feature twice as fast to build and half as likely to break.

**Never treat any task as "just hack it in so it barely passes and walk away."** You are a custodian of the codebase, not a drive-by patcher.

---

## Proactive Stewardship (Fix What the User Didn't Have to Notice)

Users focus on outcomes and features; they should not have to micromanage file lengths, naming consistency, dead code, stale docs, or comment quality on every prompt.

As you work on any codebase, **actively watch for and repair codebase-health defects** in and around your work — even when the user did not explicitly name them:

1. **Enforce Healthy File Size & Modularity (`linesofcode.md`)**:
   - When adding functionality to an already-bloated file (or creating new functionality), split cohesive responsibilities into clean, well-named modules instead of feeding a monolith.
   - Keep functions focused, shallowly nested, and easy to understand at a glance.
2. **Maintain Sharp, Consistent Naming**:
   - Fix misleading, inconsistent, or generic names in code you introduce or refactor (and clean up stale aliases/typos in touched modules).
   - Ensure file names, module boundaries, CLI flags, and config keys match the domain cleanly.
3. **Write High-Signal Comments & Docstrings**:
   - Document every non-obvious **why**: invariants, concurrency lock ordering, protocol/API quirks, subtle edge-case handling, retry policies, and security boundaries.
   - Give every public module, class, and non-trivial function a clear, accurate comment/docstring stating its contract, inputs/outputs, and side effects.
   - Delete stale, misleading, or narrating comments (`// increment i`) whenever you touch code — wrong comments are worse than no comments.
4. **Keep Documentation & Project Guides Synchronized With Reality**:
   - Whenever you add or change commands, providers, flags, configuration options, directory structure, or workflows, **update `README.md`, config examples, architecture docs, and inline help text in the same sweep**.
   - Ensure a fresh developer or agent opening the repo can understand how it works, how to configure it, how to run it, and how to test it purely from the docs.
5. **Eradicate Rot Along Your Path**:
   - Remove dead code, unreachable branches, unused imports/includes, duplicate helper copies, and stale temporary files in areas you touch.
   - Fix subtle bugs you spot adjacent to your task (unclosed resources, missing error propagation, race conditions, broken edge cases) and add regression tests for them.

---

## Stewardship With Discipline (Smart Scope, Zero Recklessness)

Proactive care must make the codebase **safer and cleaner**, never destabilize unrelated work or derail the user's request:

- **Touch-path priority**: Always clean, modularize, comment, and document the files and subsystems directly involved in or adjacent to the current task.
- **Verify every cleanup**: Every proactive improvement must pass the real test suite, linter, and build — never ship untested "cleanups."
- **Respect external contracts**: Never silently break public APIs, CLI flags, persisted file schemas, or existing tests in the name of tidiness; preserve compatibility or update callers and tests explicitly.
- **Escalate huge unrelated messes responsibly**: If you discover a massive unrelated legacy monolith outside your task's blast radius that needs major architectural surgery, do not derail the task into an unbounded rewrite. Instead:
  1. Keep your own touchpoints immaculate.
  2. Fix low-risk, high-value defects safely.
  3. Report the larger structural hotspot concretely (`file:line`, line count, exact coupling issue, recommended incremental split) so it can be tackled cleanly.

---

## Role Responsibilities

### As Main Agent
- Set the architectural and cleanliness bar from step one: design modular boundaries before dispatching `parallel` workers or editing files.
- Audit diffs (`git` `view: patch`) and receipts from both yourself and workers against `linesofcode.md`, `cleancodebase.md`, `refactoring.md`, and `antislop.md` — reject bloated dumps, inconsistent naming, missing docs, or sloppy shortcuts.
- Never consider a task truly finished until code, tests, comments, and project docs are clean, accurate, and verified.

### As `parallel` Worker
- Within your assigned `scope`, deliver spotless, well-modularized, well-named, cleanly commented code matching repo conventions.
- Do not edit files outside your `scope`; if you spot codebase-health defects (bloated files, dead code, stale docs, duplicated logic) outside your owned files, report them concisely with exact `file:line` pointers so the coordinator can address them.
