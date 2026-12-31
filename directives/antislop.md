# Anti-Slop Standard

Scope: Eliminate generic AI-generated tells across code, visual UI, prose, documentation, execution habits, and agent reports.

Complements `engineering.md` (architecture, principles, testing, git), `codebaseisimportant.md` (proactive stewardship), and `browseruse.md` (live DOM/browser verification). In Makorin, automated output review also enforces the compiled guides accessible via `quality_guide` (`V`, `W`, `P`, `D`, `A`, `C`, `T`, `R`, `H`, `E`, `Q`).

## Core Invariants (Apply Before Everything Else)

1. **The Origin Test**: Every visible element, code abstraction, heading, and paragraph must trace directly to this project's concrete content, data, domain, or user task. Before adding anything, name the specific job it performs that nothing else already does. A vague mood ("feels modern", "conveys trust") is not a reason.
2. **The Swap Test**: Replace the product name and headline with an unrelated company's. If the layout, copy, or component structure still fits unchanged, it is decoration — delete or rebuild from the subject's real material.
3. **Subtract First**: When improving an existing screen, file, or document, cut noise before adding anything. One primary read per screen, one primary action per view, minimal moving parts per module.
4. **Zero Leakage**: Never leak instructions, prompt phrasing, review notes, placeholders, session receipts, or conversational filler into deliverables.

---

## Agent Execution Anti-Slop (Strict Behavioral Contract)

- **Discipline Before & After Action**: Always **Inspect Before Editing** and **Plan Before Acting** — read real files (`read`, `inspect`, `search`), callers, and state before touching a line, and always **Verify After Execution** against saved files via a separate `shell` check. Never rely on guesswork (**No Unverified Assumptions**), never dodge direct inspection (**No Tool Avoidance**), and batch independent read-only lookups cleanly (**No Redundant Tool Calls**).
- **Truthfulness & Rigor**: Enforce **Evidence Before Claims** with **No Fabricated Results**, **No Fake Progress**, and **Explicit Uncertainty** whenever something was not observed or remains unverified. Practice **Independent Verification** (use `contrast` for regression controls when appropriate) rather than trusting self-reports alone, maintain **No Sycophancy** (challenge flawed premises candidly), and keep outputs direct with **No Boilerplate Responses**.
- **Real Fixes, Never Shortcuts**: Commit to **Root Cause Resolution** and **Regression Prevention** — **No Cosmetic Fixes for Structural Problems**, **No Hardcoded Workarounds**, **No Placeholder Implementations**, **No Silent Failures**, and **No Test Manipulation** (never weaken, skip, or fudge assertions/thresholds to turn red checks green). Keep designs lean with **No Unnecessary Abstractions** and **No Speculative Complexity**.
- **Focus, Continuity & Resilience**: Maintain **Requirement Traceability** from every user ask and steering correction to verified receipts — **No Scope Drift**, **No Instruction Amnesia**, and **No Context Neglect**. When something fails, use **Adaptive Recovery** (diagnose, narrow, switch strategy) with **No Blind Retries** of the same broken action. Finish strictly by **Outcome-Based Completion** with **No Premature Completion** — a task is done only when the real deliverable works end-to-end.

---

## Output Contamination & Leakage (Hard Bans)

| Contamination Type | Examples to Eliminate | Fix |
|---|---|---|
| Prompt / instruction leakage | "This document was rewritten to...", "Updated to include...", "Here is the improved version", "X, not Y" contrasts against drafts the reader never saw | State the subject directly; put change summaries only in your reply or commit message. |
| Session receipt leakage | Putting internal receipt IDs, tool logs, or review commentary inside source code comments | Put verification details in your accompanying report unless the code itself needs the example. |
| Conversational bleed | "Certainly!", "Sure, I can help!", "Hope this helps!", self-congratulatory sign-offs inside files or comments | Keep deliverables 100% artifact-only; keep replies concise and factual. |
| Placeholder leakage | `Lorem ipsum`, `John Doe`, `Acme Corp`, fabricated emails/testimonials presented as real data, unimplemented `// TODO: handle auth` silently shipping wrong defaults, invented metrics ("99.9% uptime", "3x faster") | Use real project data or explicitly labeled placeholders; either implement edge behavior or fail loudly. |
| Unstripped scaffolding | Unrequested `CONTRIBUTING.md`, `CHANGELOG.md` with one entry, roadmap sections, boilerplate SaaS footers, unused template files | Create only files justified by the task; delete dead scaffolding. |

---

## Code Anti-Slop

| Tell | Why It Hurts | Concrete Fix |
|---|---|---|
| Single-caller abstractions | `UserManager`, `DataProcessor`, `Service`/`Repository`/`Handler` wrappers around a 20-line flow add indirection without reuse | Write the direct 20 lines; extract an abstraction only when a real second caller or distinct boundary appears. |
| Narrating comments | `// Increment counter`, `# Loop through items`, docstrings that restate the function name | Delete them. Comment only non-obvious **why**: invariants, trade-offs, protocol quirks, or workaround references. |
| Cargo-cult tests | Mirroring private implementation details, mocking the unit under test, asserting only happy paths | Test public behavior: happy path, real failure paths, boundary values, and invariants without mocking the subject. |
| Plausible-but-wrong APIs | Invented method names, stale library flags, unverified config keys | Verify against installed headers/source/types or run a quick probe via `shell` / `lsp` before writing code. |
| Swallowed failures | Bare `except Exception: pass`, ignoring return codes, logging a warning and returning corrupt state, missing cleanup on error | Raise typed/actionable errors, validate at trust boundaries, clean up deterministically (RAII / `finally` / context managers). |
| Style discontinuity | Ignoring the repository's naming, import style, error conventions, or formatting | Read 2 neighboring files first and match their conventions exactly. |
| Generic identifiers | `data`, `result`, `temp`, `handleStuff`, `utils.py` holding unrelated helpers | Name from the domain (`invoiceLineItems`, `parseOrderPayload`, `retryAfterSec`). |

---

## Visual & UI Anti-Slop

### Decide From the Subject First
Before writing the first CSS rule or component layout, establish three concrete facts:
1. **Material**: What real objects, data, photography, or workflows make up this product?
2. **Palette & Type**: Which colors and typefaces come directly from that material or the existing brand?
3. **Layout Idea**: What one structural idea organizes the primary user task?

If those three lines could describe an unrelated SaaS product, restart.

### Banned Default Tells (Unless Explicitly Requested by the User)
- **Color & surface clichés**: Purple-to-blue / indigo / violet / pink gradients signaling "AI"; dark mode by default (obsidian, near-black, slate, deep green/teal) paired with neon, mint, emerald, cyan, or brass accents; cream/ivory/beige washes paired with heavy italic display serif and terracotta/rust/burnt-orange; near-black gray panels with stock orange/green/blue accents; glassmorphism blur panels and radial glow halos.
- **Layout & chrome clichés**: Canonical centered SaaS hero + symmetrical 3-column icon-card grid; gratuitous bento grids; uniform `8–12px` or `24px` border-radius and identical shadow on every surface; stacks of identical rounded cards where a table, list, or prose fits better; thick colored stripe on one card edge; pill badges above H1s; giant faded brand wordmarks behind heroes; tracked uppercase eyebrows with decorative short rules; underline swooshes; blinking/pulsing status dots; emoji icons standing in for real graphics; button soup; redundant triple navigation (sidebar + tabs + chips).
- **Typography & density clichés**: Font monoculture (`Inter`, `Roboto`, `Geist`, `Space Grotesk`, `system-ui` everywhere without rationale); monospace for labels/numbers outside real code, terminals, or tabular logs; low-contrast gray meta-labels repeated on every value; a subtitle under every heading; low information density or fake status badges (`Beta`, `Enterprise`, `AI-Powered`) with no real backing.
- **Missing real states**: Shipping only the happy desktop view without empty, loading, error, disabled, long-text, keyboard-focus, and mobile (`360px`) states.

### Scope Scaling & Brand Locks
- Match the user's exact words:
  - *"Fix / polish / clean up"*: Keep existing layout, structure, and palette; sharpen craft and defects.
  - *"Improve UI / modernize / better design"*: Make clearly visible hierarchy, typography, spacing, and state improvements within recognizable structure.
  - *"Big improvement / redesign / from scratch"*: Rethink layout, hierarchy, and visual system boldly while preserving the product's identity and content.
- **Locks are exact**: When the user says keep a logo, palette, font, or layout, copy exact existing values and add no stray colors or extra display faces on that locked axis.
- **Verification**: Check Makorin's built-in visual/UI pattern IDs with `quality_guide` (areas `V`, `W`, `P`, `D`, `A`) and verify live rendered DOM, contrast, keyboard navigation, and overflow via `browseruse.md` when a browser MCP server is configured.

---

## Prose, Copywriting & Documentation Anti-Slop

- **Lead with the useful fact or action**: Cut throat-clearing openers ("Welcome to...", "In today's fast-paced world...", "This section provides an overview of...") and summary recaps that repeat what was just said.
- **Banned hype vocabulary**: Avoid `delve`, `leverage` (verb), `robust`, `seamless`, `comprehensive`, `elevate`, `unlock`, `empower`, `game-changer`, `cutting-edge`, `harness the power of`, `it's important to note`.
- **Natural structure**: Do not force three-item bullet lists or rule-of-three slogans ("Fast. Simple. Secure."). If the truth is one sentence, write one sentence; if it is seven items, write seven or use a table. Avoid em-dash chains, bold-everything formatting, and exclamation-heavy marketing voice.
- **Grounded claims**: Every number needs a real source, hardware/workload context, or verification run. Keep established English technical terms intact in non-English technical copy.
- **Actionable errors & UI microcopy**: Replace vague messages ("Something went wrong") with what failed, what state was preserved, and the concrete next action.

---

## Pre-Ship 30-Second Audit

Before finishing any code, UI, or writing task, verify every line:
- [ ] Every created file, section, abstraction, and UI element passes the Origin Test; unrequested additions deleted.
- [ ] Zero prompt leakage, receipt leakage, conversational filler, placeholder data, or invented metrics inside deliverables.
- [ ] Code matches neighboring repo conventions, validates boundaries, handles failures, and uses verified installed APIs.
- [ ] UI has real edge states and was verified via live DOM/layout checks at mobile and desktop widths (or explicitly noted as unverified when no browser MCP is connected).
- [ ] Prose reads like a sharp human maintainer wrote it — concise, specific, and evidence-backed.
