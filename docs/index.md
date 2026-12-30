# Repository index

Start with a map, then narrow the search to a directory. These commands run inside Makorin.

```text
/index
/index --in src checkpoint
/semantic --in src recover an unfinished request
```

The first two operations stay local. The third requires an [embedding model](configuration.md#model-roles) and can send source excerpts to it. Search terms after the directory are taken literally, so omit quotation marks around ordinary free text.

## File selection

The index scans a Git working tree with `git ls-files --cached --others --exclude-standard`, so Git's nested `.gitignore`, global excludes and `.git/info/exclude` apply to untracked files. Git's normal behavior includes tracked files even if a later ignore rule matches them. For a non-Git directory, a private bare Git repository in the state directory applies Git ignore rules without modifying the workspace. Git must be installed; failures and interruptions are reported instead of silently using an incomplete listing.

For a large checkout start with `/index`. The `folders` field groups listed paths under up to 100 immediate subdirectories. Counts apply after name filters, before file-type, size and content checks. `folder_count` includes all groups in the listing. The listing itself is capped at 8 MiB. If `truncated` is true, narrow the next query. For example, `/index --in src/editor cursor` searches one subtree, and `/semantic --in "apps/photo editor" undo` accepts a directory with spaces. Agents pass the same directory as `scope` to the search tool.

A scope is a literal workspace-relative directory. It applies before Git produces its file list, so late subtrees are reachable even when the top-level listing overflows. Results retain workspace-relative paths for reads and edits. A scoped scan replaces the current cached manifest to bound storage. Returning to an earlier scope can require fresh embeddings.

A private SQLite database in the supplied state directory records eligible file contents. Each call lists and rereads eligible files before using the cache. An unchanged scan uses a read-only manifest comparison. A short write transaction updates changed content and removes deleted or excluded entries. The search uses that call's file snapshot even when another caller switches the cached scope.

## Reading results

Lexical search uses ICU word boundaries, canonical Unicode normalization, case folding and basic English suffix stemming. Turkish matches distinguish the dotted and dotless forms when the text uses Turkish letters. Exact substrings support matches inside Japanese compounds and other scripts without spaces. Results prefer lines that contain several query terms together. `location: "match"` gives a one-based source `line` and a `snippet` near the match. `location: "path"` means only the path matched, with `line: null` and an empty snippet.

An empty query returns file and byte counts and a language breakdown. Limits are 5,000 files, 128 KiB per file, 32 MiB total, and 100 returned results. `truncated` indicates the scan hit a listing, file or total-byte limit. Binary files, symlinks and hard-linked files are skipped.

Common credential paths, key extensions and files containing private-key headers are excluded. This is a precaution, not a general secret detector: other files can contain credentials. The database contains source text and must stay private. Keep sensitive data outside the checkout. Ignore rules only protect untracked files. Keep the state directory private.

## Semantic search

Set an `embedding_model` before using `/semantic` or the search tool’s `semantic=true` option. **Each request can send source text to that provider and incur charges.** Use `--in DIR` to narrow its scope.

The first page combines up to 16 lexical matches with a separate page of files in stable path order and up to 16 resolved local dependencies. That separate page defaults to 48 files. Set `semantic_page_size` between 1 and 64. Continue with the returned `semantic_next_offset`, for example `/semantic --offset 48 --in src recover an unfinished request`. Keep the same scope and query. The tool argument is `offset`.

The engine selects one passage per candidate, then looks for up to eight additional symbol locations per source file. Symbol detection uses declaration patterns. The search caps a batch at 128 source passages and 512 KiB including the query, with at most 4,096 bytes per passage. Check `semantic_truncated` for further pages and `semantic_passages_truncated` for omitted excerpts. Repeated inputs can share a single embedding.

Reciprocal rank fusion combines the lexical rank with the best cosine-similarity rank for each file. A `symbol` or `passage` location gives a line anchor. A `document` match has no precise line. The private cache keys vectors by path, exact text, model and configured endpoint and caps them at 64 query entries and 512 source entries. Edits and exclusions invalidate source entries. Empty or whitespace-only queries and ordinary lexical searches make no embedding requests.

## Inspecting source code

Ask the agent to use `inspect` when you need source locations or an exact comparison. For example, to trace a function in two files, the agent can request the following page.

```json
{
  "op": "references",
  "symbol": "parse_header",
  "paths": ["src/header.c", "tests/header.c"],
  "limit": 20
}
```

Use the returned `next_offset` as `offset` with the same arguments until it is null. A byte limit can end a page before the requested row count. Rerun the search if the source changes between pages.

| Operation | What the result establishes |
| --- | --- |
| `read`, `compare`, `duplicates` | Read selected text, compare two files byte for byte, or find identical file contents. A duplicate can still be required at both paths. |
| `symbols`, `references`, `dependencies` | Find candidate declarations, identifier occurrences and import lines. Text matches can include comments and inactive code. |
| `callers`, `callees`, `impact` | Find likely call sites and related lines. Confirm bindings before changing a shared name. |
| `ast`, `ast_calls` | Ask Clang to parse a C or C++ source file in the disposable shell. These results cover the selected translation unit with the flags used for that invocation. |
| `transform`, `ast_transform` | Preview a unique text replacement or a constrained rename of a static function. Publishing still requires an [edit](actions.md#persistent-edits) and a separate check. |

Prefer explicit paths in large trees. Automatic inspection walks source files directly, so the Git-based index and an inspection can cover different files. The inspection limit is 500 files and 4 MiB combined. A large Clang syntax tree, missing build flags or unresolved references can prevent an AST result. A failed inspection leaves the question open.
