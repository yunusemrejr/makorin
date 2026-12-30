# Workspace actions

`shell(root, command, timeout)` runs a command in a network-isolated bubblewrap namespace with a temporary workspace overlay. Overlay writes disappear when the process exits. The optional fourth argument names text outputs to propose as workspace edits. The environment is cleared, output is capped, and the timeout is 1–300 seconds. Bubblewrap and its overlay support are mandatory; there is no unsandboxed fallback. Common secret names and `.git` are masked, but filename matching cannot identify every secret or hard-linked alias. Do not put unrelated sensitive data in the workspace. The device/OS command filter is a defense in depth, not a shell parser or an authorization boundary.

`read_workspace(root, path, line, count)` reads up to 500 lines from a regular text file, with a 1 MiB file limit. Paths are relative; symlinks, hard-linked files, traversal and common secret names are rejected.

`edit_workspace(root, state, changes, reviewed)` accepts an array of `{path, before, after}`. Empty `before` creates a new file only. To edit an existing empty file, pass `expect_empty: true`. Otherwise the exact text must occur once. More than three changes, removals, deletions and major truncations require `reviewed: true`. To remove a file, use `remove: true`, set `before` to its entire contents and `after` to an empty string. For an empty file, set `expect_empty: true`. Missing parent directories for new files are created without following symlinks. If a later edit fails, those directories can remain empty.

Edits preserve existing file permissions and save the original and intended file contents in a private snapshot before publishing. The engine records the intent, syncs each changed file's parent directory, then records the published path and final batch result. A failure syncing the directory reports the affected file in both `applied` and `uncertain_paths` because it was visible when the error occurred.

On retry, the reconciler compares the current contents and mode with the snapshot and identifies matching planned changes, unchanged paths and conflicts. `state` must be a private trusted directory outside the workspace. The edit lock coordinates Makorin processes. Check current files and inspect the exact diff before manually restoring an original snapshot.

## Keeping a formatter or generator result

For example, a model can call `shell` with the following arguments.

```json
{
  "command": "clang-format -i src/lexer.cpp && clang-format --dry-run --Werror src/lexer.cpp",
  "outputs": ["src/lexer.cpp"],
  "rationale": "Apply the requested formatting to the lexer only. Preserve its original in a recovery snapshot."
}
```

Before starting, Makorin reads the original text for each declared workspace path. After a successful command, it captures the named results from the same overlay. Command output is combined into `diagnostics` to keep it separate from file data. Missing files, failed commands, invalid UTF-8, binary data, matching secret patterns and oversized batches prevent publication. The limit is 32 files, 64 KiB combined original text and 64 KiB combined result text. The review request also has a 100,000-byte limit after JSON serialization.

Only content changes are considered. The process cannot use this channel to delete paths, publish symlinks or set executable bits. A new output becomes a regular text file. Existing files must still match the original in full. Worker outputs always require a separate review against the delegated assignment. The engine applies the same cumulative bulk checks, recovery snapshots and partial-failure reporting as direct edits. Read `applied` and `ok` as well as the command exit code. An empty `applied` list means nothing was published. Run a separate verification against the saved files.

## Repository patches

Use `/git patch` for unstaged changes and `/git staged-patch` for the index. Append a relative filename to see only that file. The agent can request the same views with the Git tool. Protected paths are skipped. Output is bounded to 32 files and 64 KiB. Git metadata stays outside the shell.

## Offline Rust builds

When the standard rustup stable GNU/Linux toolchain is installed under the user’s home, the shell exposes that toolchain read-only. Cargo uses a temporary `CARGO_HOME`. Only the standard public crates.io index and compressed crate cache are mounted read-only. Cargo configuration, credentials, private registries, Git checkouts and the user’s home are not mounted. Cached crates are unpacked into temporary storage, and offline builds require the necessary index entries and archives to be present. The public cache is treated as public data. Do not store private files in it. Other toolchain layouts are not discovered.
