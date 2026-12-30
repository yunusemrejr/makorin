# Workspace actions

`shell(root, command, timeout)` runs a command in a network-isolated bubblewrap namespace with a temporary workspace overlay. Overlay writes disappear when the process exits. The optional fourth argument names text outputs to propose as workspace edits. The environment is cleared, output is capped, and the timeout is 1–300 seconds. Bubblewrap and its overlay support are mandatory; there is no unsandboxed fallback. Common secret names and `.git` are masked, but filename matching cannot identify every secret or hard-linked alias. Do not put unrelated sensitive data in the workspace. The device/OS command filter is a defense in depth, not a shell parser or an authorization boundary.

`read_workspace(root, path, line, count)` reads up to 500 lines from a regular text file, with a 1 MiB file limit. Paths are relative; symlinks, hard-linked files, traversal and common secret names are rejected.

`edit_workspace(root, state, changes, reviewed)` accepts an array of `{path, before, after}`. Empty `before` creates a new file only; to edit an existing empty file, pass `expect_empty: true`. Otherwise the exact text must occur once. More than three changes, removals, deletions and major truncations require `reviewed: true`. To remove a file, use `remove: true`, set `before` to its entire contents and `after` to an empty string. For an empty file, set `expect_empty: true`. Missing parent directories for new files are created without following symlinks; if a later edit fails, those directories can remain empty. Edits preserve existing file permissions, use a private snapshot in `state`, and report applied paths and any partial failure. `state` must be a private trusted directory outside the workspace; snapshots contain original file contents and must be protected accordingly. The lock coordinates this application's edits; external writers are not covered, so do not edit concurrently with other tools. Restore from the recorded snapshot manually after reviewing the current files.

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
