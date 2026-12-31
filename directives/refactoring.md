# Refactoring Playbook & Safe Structural Evolution

Scope: Concrete, behavior-preserving refactoring techniques and step-by-step patterns for improving existing code safely without regressions or over-engineering.

Complements `linesofcode.md` (sizing/naming), `cleancodebase.md` (repo hygiene), and `engineering.md` (general workflow).

## The Golden Rules of Refactoring

1. **Preserve Observable Behavior Strictly**: Refactoring improves internal structure while keeping external behavior identical. If you need both a refactor and a feature/bug-fix, **do them in separate steps**:
   - Step A (Structural): Refactor so the change becomes easy -> run tests -> confirm identical green behavior.
   - Step B (Behavioral): Implement the feature or bug fix cleanly on top -> add new tests -> verify.
   - Never hide behavior changes inside a "cleanup" diff, and never bundle unrelated refactors into an urgent one-line hotfix.
2. **Safety Net Before Surgery**: Before refactoring code with weak or missing test coverage, write **characterization tests** (recording exact current inputs, outputs, side effects, and edge-case errors) first. Refactor only after the safety net passes.
3. **Small, Always-Green Steps**: Each intermediate step should compile and pass tests inside `shell`. Avoid multi-hour "everything is broken until the very end" rewrites.

---

## High-Leverage Refactoring Patterns

### 1. Extract Pure Core, Push I/O to Edges
When a function interleaves filesystem/network/subprocess calls with complex decision logic:
- Pull parsing, scoring, validation, diffing, or state-transition logic into pure functions taking plain data and returning plain data.
- Keep the outer shell thin: read inputs -> call pure core -> apply side effects.
- Result: Core logic becomes trivially testable in milliseconds with zero mocks, and I/O failures stay isolated at the edge.

### 2. Seam Injection (Make Untestable Code Testable)
When code hardcodes `time()`, `HOME`, live HTTP clients, subprocesses, or global singletons:
- Introduce clean optional dependency parameters with sensible production defaults (clock callback, base directory path, transport interface).
- Avoid inventing heavyweight DI frameworks; plain parameters or small callable/interface arguments suffice.

### 3. Strangler Fig & Expand-Migrate-Contract
For replacing an entrenched, risky subsystem (provider router, TUI prompt loop, storage format, database schema):
1. **Expand**: Build the new implementation cleanly alongside the old behind a clear interface/adapter, keeping existing callers working.
2. **Migrate**: Route callers one slice at a time with parity tests verifying equivalent or improved behavior.
3. **Contract**: Once all callers use the new path and verification passes, **delete the old implementation completely**. Never stop at step 2 and leave two half-active systems forever.

### 4. Decomposing God Files & God Classes (4-Step Extraction)
To split a bloated 1,000+ line module safely without breaking callers:
1. Map cohesive clusters using `inspect` (`symbols`, `dependencies`, `callers`, `callees`) or `lsp`.
2. Move one cohesive cluster into a well-named sibling module with explicit arguments (no reaching back into private internals of the parent).
3. Re-export or delegate from the original module only where external callers or existing tests require the old symbol.
4. Run the full affected test suite after **each** extracted slice before moving the next one.

### 5. Simplifying Tangled Control Flow
- **Flatten nesting with guard clauses**: Return early on invalid, empty, or trivial cases so the main path sits at top indentation.
- **Replace flag-boolean explosions with explicit modes/types**: Turn multiple trailing booleans into a clear enum, struct, or dedicated entry function.
- **Replace sprawling `if/else if` chains with dispatch tables or typed handlers**: Map command names, provider slugs, or event types to cohesive handler functions.
- **Introduce Value Objects**: When the same 4–6 variables travel together across multiple functions, bind them into an immutable struct with boundary validation in one place.

### 6. Breaking Circular Dependencies
When `module_a` and `module_b` mutually depend on each other:
- **Best fix**: Extract shared data structures/interfaces into a leaf module imported by both.
- **Alternative**: Pass a narrow callback or interface from the orchestrator down to the collaborator instead of letting the collaborator import the orchestrator.
- **Avoid**: Hiding circular dependencies with fragile forward hacks or late runtime imports when a clean leaf type solves the cycle.

---

## Knowing When NOT to Refactor (Anti-Over-Engineering)

- **Rule of Three**: Two pieces of code that look similar today may diverge tomorrow. Wait until a genuine third occurrence — or a verified single business-rule invariant — before inventing a shared abstraction.
- **No Premature Frameworks**: Never replace 40 lines of clear, concrete code with 200 lines of abstract base classes, registries, and factories nobody asked for.
- **No Churn Without Measurable Improvement**: Every refactor must make the code concretely easier to read, test, debug, or extend (less duplication, shallower nesting, clearer boundaries, eliminated bug class). If the diff only rearranges syntax without clarity gains, revert it.
- **Finish What You Start**: Update all callers, imports/includes, types, tests, and docs in the same sweep so no orphaned symbols or misleading comments remain.
