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

For semantic search, pass `semantic=true` and configure a nonempty `embedding_model`. It sends the redacted query and one redacted passage of at most 4,096 bytes from each of up to 16 files. Candidate selection uses lexical relevance with ties resolved by path. `semantic_truncated` indicates whether there were more candidates. Identical uncached inputs share one embedding in each batch. Results and cache entries remain separate for each file. The request can incur network charges and sends source text to the configured embedding provider.

Semantic results are ranked by cosine similarity. A `passage` result gives the real line anchoring the embedded excerpt and a preview of the matching text. A `document` result gives the start of a file as a preview, with `line: null` because the search has document-level similarity only. The private cache keys vectors by path, exact text, model and configured endpoint and caps them at 64 query entries and 512 source entries. Edits and exclusions invalidate source entries. Empty or whitespace-only queries and ordinary lexical searches make no embedding requests.
