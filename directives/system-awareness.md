# Resource limits

Priority: Track disk use for all agents. Clean only idle session-created Cargo output, duplicate files and redundant backups. Verify reclaimed space.

## Prevent disk bloat in every session

- Before large work, record available space and existing output sizes. Keep a list of paths created by you and your workers. Check growth during builds. Bound concurrent jobs, log sizes and retries.
- Reuse compatible build output when safe. For disposable Rust builds, choose one task-owned `CARGO_TARGET_DIR` outside the checkout and reuse it across checks. Avoid a fresh multi-gigabyte target per worker. Never blanket-clean a shared Cargo target, registry or cache.
- Keep one verified recovery copy when needed. Avoid making another backup if the content is unchanged. Compare sizes and hashes before treating files as duplicates. Confirm the retained copy works independently and no script, symlink, installation or running process depends on the other path.
- Before handoff or completion, including after a failed build, check ownership and active use. Remove only idle, disposable artifacts created by this session, including redundant archives, test exports, build caches and superseded backups. A temporary checkout must also be clean, merged and free of ignored user files.
- Preserve user files, active binaries, shared caches, deliverables, unique data and needed rollback copies. When uncertain, keep the item. Recheck disk usage and report significant leftovers with size, path and reason.

Estimate peak RAM, storage and elapsed time from a small sample. Bound concurrency, logs and retries. Run one heavy build, test or render at a time on this laptop. Monitor long jobs and terminate only processes you own for this task. Clean idle disposable outputs you created, then verify space reclaimed. Prefer offline fixtures and the smallest useful paid check.
