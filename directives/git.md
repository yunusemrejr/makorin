# Git Version Control & Makorin Publication Workflow

Scope: Local Git discipline, reading repository state outside the offline shell, safe recovery, and Makorin's explicit approval-gated GitHub publication model.

Complements `engineering.md` and `safeguards.md`.

## How Git Works in Makorin

The offline bubblewrap `shell` hides `.git` metadata. Always inspect and operate on the real checkout through Makorin's native `git` and `git_changes` tools (or user slash commands `/git ...`):

| View / Command | Purpose |
|---|---|
| `git` `view: status` (`/git status`) | Working tree changes and untracked files (omits ignored files). |
| `git` `view: log` (`/git log`) | Latest 15 commits on the current branch. |
| `git` `view: branches` (`/git branches`) | Local branches. |
| `git` `view: diff` / `staged` (`/git diff`, `/git staged`) | Change statistics (optional relative `path`). |
| `git` `view: patch` / `staged-patch` (`/git patch`, `/git staged-patch`) | Tracked diffs (skips protected paths; capped at 32 files and 64 KiB; optional relative `path`). |
| `git_changes` | Incremental status deltas since a prior `cursor`. |
| `git` `view: verify` (`/git verify`) | Fresh read-only check comparing HEAD against the configured GitHub origin over SSH or HTTPS (`verified: true` only on a clean exact match). |
| `git` `view: recover` | Main agent only: recover up to 32 tracked text files left by another Makorin session when an unbroken edit sequence matches recent journals. |
| `git` `view: publish` | Main agent only: propose committing verified files from this request and pushing to the current branch of an SSH GitHub origin. |

---

## Core Version-Control Discipline

1. **Inspect before editing or delivering**: Check `git` `view: status` and `view: patch` before making broad edits or proposing publication, especially when sibling sessions (`peers`) are active.
2. **Never push unasked**: Propose `git` `view: publish` only when the user explicitly requests GitHub delivery. Workers and headless scripts can never approve a push.
3. **Zero secrets or runtime artifacts**: Confirm edits never introduce `.env` files, private keys, API tokens, virtualenvs, logs, caches, or scratch dumps. Protected paths are skipped in patch views and rejected by `publish`.
4. **Verified changes only**: Every file in a `publish` proposal must belong to the current request, pass its required checks against the current revision, resolve any open failures, and pass output review.

---

## GitHub Publication Rules (`view: publish`)

Makorin enforces strict preconditions before proposing a push:

- Start at a regular checkout root on a named branch with a single SSH GitHub origin and an empty staging area.
- The local branch must match the live remote tip before committing.
- Unrelated changes in the same files, protected paths, pending Git operations, custom hooks, signing, push URLs, and filtered files are rejected.
- Only the verified listed paths are committed and pushed; other unstaged files stay local.
- The isolated transport uses SSH authentication and known host keys from the host while the disposable `shell` remains offline.
- **Interactive approval required**: In a live terminal, the user checks the repository, branch, subject, and file list and enters `/git approve TOKEN` within five minutes (or `/git decline`).
- **No force-push**: After pushing, Makorin re-reads the live branch. If a connection fails after committing locally, inspect `/git verify` and retry the original request so Makorin can reconcile or retry the recorded commit without duplicating it.

---

## Recovering Earlier Makorin Session Changes (`view: recover`)

When another Makorin session left tracked edits in the working tree:
1. Inspect `/git patch` first.
2. The main agent may request `git` `view: recover` with explicit `paths` (up to 32 tracked text files) and a `rationale`.
3. Recovery requires an unbroken chain of saved edits in one session from the Git version to the exact working copy (scanning the last 4 MiB of each of the 12 most recent journals, up to 256 snapshots). Missing history, outside edits, staged work, or permission changes stop recovery.
4. Recovered files require fresh verification checks before publication.

---

## Safe History Practices (For Users Running Git Outside Makorin)

- Avoid destructive rewrites (`git reset --hard`, `git clean -fdx`, `git checkout -- .`, `git push --force`). Prefer `git revert <sha>` for pushed commits, `git clean -fdn` (dry run) before deleting untracked files, and `git stash push -u -m "<reason>"` before switching branches with local edits.
- Check `git reflog` before assuming a local commit is lost.
- When sibling sessions share the repository, use `peers` and `send_peer` to coordinate file ownership so concurrent edits do not collide.
