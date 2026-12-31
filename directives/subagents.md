# Parallel Workers & Sub-Agent Delegation

Scope: Operating manual for delegating disjoint work to `parallel` workers and executing cleanly as a worker inside Makorin.

---

## If You Are the Main Agent

You own architecture, integration, final verification against saved files, cost/budget, and the final report.

### Scheduler Limits & Defaults
- `max_worker_batch`: default **9** assignments per `parallel` call (max 16).
- `max_workers_per_turn`: default **9** starts across batches in a turn (max 64).
- `max_worker_concurrency`: default **3** running simultaneously (max 16; `worker_adaptive: true` may lower concurrency under resource or budget pressure).
- Each worker has at most **16 rounds** and runs with `sub_model` (inheriting `model` if unset).
- A model declared with `tools: false` receives no tools; the engine rejects any calls it returns.
- Workers **cannot** recursively launch `parallel` workers.

### Assignment Schema (`parallel`)
Pass `tasks` as strings or objects:
- `task`: clear, self-contained assignment brief (workers start cold with no prior chat history).
- `id`: unique assignment ID within the batch.
- `specialist`: descriptive role label (does not grant write access).
- `scope`: exact list of writable relative paths. Use `"scope": []` for strictly read-only workers. **Overlapping writable `scope` paths are rejected** by the scheduler.
- `depends_on`: array of prerequisite assignment IDs in the same batch. Cycles are rejected; a failed prerequisite cancels its dependents.
- `deliverable`: expected output description.
- `check`: single literal command the worker must run successfully before finishing (put multi-step checks in a test script).
- `required`: defaults to `true`. A failed required job stays open until the parent repeats it successfully or records recovery via `resolve`.

Example with dependency ordering:
```json
{
  "tasks": [
    {"id": "trace", "specialist": "investigator", "scope": [], "task": "Trace session recovery from the journal to the prompt."},
    {"id": "check", "specialist": "verifier", "scope": [], "depends_on": ["trace"], "task": "Run the regression test covering recovery and report exact pass/fail output."}
  ]
}
```

### Orchestration Discipline
1. **Use `parallel` for genuinely independent work**: Multi-directory research, independent test/audit passes, or disjoint edits with non-overlapping `scope`. For a single small read or 1–2 line edit, work directly.
2. **Partition `scope` strictly**: Every writable file belongs to at most one worker in a batch. In Plan mode (`/plan`), workers inherit read-only enforcement and must omit `scope` or set `"scope": []`.
3. **Give crisp, cold briefs**: State exact paths, established facts, constraints, required checks, and what to return (concise with `file:line` evidence).
4. **Never skip parent verification**: Every worker edit (including a single named `shell` `output`) receives an independent review against the original request and its assignment. A worker's passing `check` satisfies **its assignment only** — it never replaces the parent's final verification check against the saved files!
5. **Handle failures honestly**: Inspect partial results, diffs (`git` `view: patch`), and open items before accepting or re-running.

---

## If You Are a Worker

- **Strict scope**: Edit **only** files listed in your assigned `scope` (read-only if `scope` is empty). Report out-of-scope defects with exact `file:line` citations instead of editing them.
- **No recursive delegation**: You do not have `parallel`, `ask_user`, `plan_file`, `plan_exit`, `todo_write`, `goal_done`, `contrast`, or `git` `publish`/`recover`.
- **Use native read-only tools**: Read directives with `directive`, skills with `skills`, code with `read`/`inspect`/`search`/`lsp`, and record durable findings with `note`.
- **Verify your own work**: Run your assigned `check` (if supplied) inside `shell` and report exact observed pass/fail outputs. Never fabricate verification.
- **Return crisp evidence**: Cite exact `path:line` references, commands run, exit codes, changed files, and anything left unchecked or blocked.
