# How Makorin decides what it knows

Suppose the request is “Fix parser.cpp, run the tests and push to GitHub.” A file edit answers one question. The check that ran against that revision answers another. A remote service has to confirm the push. Inspect these separately with `/requirements`, `/evidence` and `/graph`.

## Following a claim

The local runtime assigns IDs to calls and records their outcomes. A read records the file version and range. A command records the exit status and the versions of files it checks. The model can use the `knowledge` tool to find observations or to add an interpretation with source IDs.

| Classification | Meaning |
| --- | --- |
| Observed | A native operation returned this result. Check its status and scope. |
| Retrieved | A source such as a worker, a library or a service supplied information. |
| Derived | An inference cites successful observations. Its reasoning still needs scrutiny. |
| Assumed | A working premise or a note has no independent proof. |
| Unknown | Evidence is insufficient, expired or unavailable. |
| Contradicted | A conflict was reported or a later attempt contradicted an earlier success. |

A changed file invalidates readings tied to the previous version. Reopening a session replays its journal and checks source versions when you inspect the evidence. A derived claim can cite observations and other derived claims. It loses support if any of them goes stale or leaves the active window. A correction also invalidates earlier inferences. The active view holds 96 recent facts and 256 relationships. Use `/history` for older attempts.

To revise a belief, the model records the new claim with `supersedes` set to the old claim’s ID. The old claim becomes contradicted. Claims derived from it lose support, and tasks that name any of them in `basis` return to pending. Recent claims and the reason any of them fell follow later turns and compaction, so an agent does not resume from a disproved premise.

## Completion and verification

The requirement ledger recognizes common English action verbs, filenames, test requests and delivery destinations. It infers dependencies for tests and delivery. Separate independent deliverables onto different lines when practical. You can compare the extracted requirements with the request while work is in progress. A missing receipt prompts a targeted follow-up. Outstanding evidence keeps the request available to `/retry`.

The rules are conservative for recognized actions and incomplete for unrestricted natural language. In particular, a successful test command cannot establish that the suite covers the right behavior. See [verification](runtime.md) for check scope and [configuration](configuration.md) for minimum levels. A reviewer configured through `/review-model` gets a separate review request for changed goal artifacts with bounded excerpts and evidence before the main draft is shared.

For a trusted MCP operation, a server configuration can map fields from its structured response to a delivery receipt. For example, this fragment belongs **inside the existing server entry**.

```json
{
  "delivery_receipts": {
    "push_branch": {
      "action": "push",
      "field": "pushed",
      "destination_field": "service"
    }
  }
}
```

Here the server must return a boolean `pushed` and a string `service` such as `github` in `structuredContent`. A staging receipt cannot confirm production. This mapping grants no permission to run the tool. Configure it only for operations that confirm the result at the destination. Inspect the revision and target before repeating an uncertain delivery.

## Retrieval and learning

`/tools QUERY` searches native definitions, installed skills, utility names and configured MCP capabilities. Executable discovery visits absolute PATH directories with a 32,768-entry scan bound. It does not launch those programs. Automatic recommendations look up utility names mentioned in the request. Use `/tools QUERY` to search the full inventory. Explicit MCP discovery populates a private schema cache. Entries expire after 24 hours or when the configuration or server executable identity changes. A server that changes behavior without changing its launcher may need a fresh listing.

Automatic retrieval starts with a local relevance check. An explicit request naming an installed local skill can surface its name and the `skills` tool arguments needed to load it, without including its contents. Global retrieval limits and opt-outs still apply; skill opt-outs suppress skill suggestions and Yunskills lookup. MCP recommendations require a current discovered schema and honor server opt-outs. The default limit is five attempts, with fewer when fewer candidates are relevant or permitted. Set `retrieval_limit` from 0 through 5, or set `auto_retrieval` to false globally or on a server. The router uses fixed public topics, requests local mode for Yun searches and checks configured read permissions. Browser discovery asks for help. Normal browser actions and writes still follow the tool policy. A local server is a trust boundary and can access the network. Review what its executable actually does before enabling it.

`/retrieval` distinguishes suggestions, returned excerpts and opened results (retaining up to 256 retrieval entries and 256 receipts). When an edit cites source receipt IDs in `uses`, it accepts retrieval entries in `opened`, `retrieved`, `used`, `checked`, or `verified_association`, as well as successful `read`, `search`, `web_search`, `mcp_call`, `skills`, `inspect`, `history`, `shell`, `output`, `read_spill`, `directive`, `git`, and `parallel` (including `partial` `parallel`) receipts. Unknown or failed IDs are rejected with the offending ID named and do not record a sticky failure. A verified association means the cited edit passed the recorded checks and the turn completed. It cannot prove that a particular source caused the success.

`/learning` separates tool return rates from task outcomes. The runtime combines a smoothed success rate with a recent moving average and a sequential likelihood ratio. `/health` exposes deterioration signals. The local recommendation order also considers uncertainty and estimated cost. These estimates come from the current journal, so a new session has little evidence. Model selections, spending limits and approvals stay authoritative. Sharing a lesson through YunContext requires a separately authorized write. Include the supporting receipt and identify the older lesson when correcting it.

Before the first inference, the router ranks eligible lookups for the current kind of request. The `prefetch` section of `/learning` counts a hit when a returned source is later opened successfully through the same tool or cited by a verified edit. A follow-up is a proxy for interest. A useful excerpt may need no follow-up. Failed or unused lookups receive no credit. Interrupted turns are excluded.

After three samples, the router blends its initial ranking with the smoothed hit rate divided by one plus the mean lookup time in seconds. Three consecutive lookup failures defer that route for one eligible opportunity. `/retrieval` shows the deferral. The next opportunity can try again. This ordering operates within the existing lookup budget, topic filters and permissions. Explicit tool calls and required checks remain available.

The `specialists` section separates assignment outcomes by worker model and specialty. Compare `requests` with `priced` before interpreting `reported_usd`. A dispatch can fail without a usage receipt. Interruptions retain their usage and count separately from fulfillment failures. Assignment fulfillment records whether the worker returned its required work. Inspect the evidence to judge correctness.

Workers in one research batch start from different methods, cycling through tracing the implementation, seeking a counterexample and following a real input. Skeptics, verifiers and quality reviewers receive explicit dependency reports but skip automatic evidence excerpts so they can gather their own observations. `/agents reports` includes each method. With adaptive workers enabled, three or more assignments and a smoothed fulfillment rate below half trigger a reminder to supply reproducible evidence. See `/why worker guidance`. No additional worker is launched.

The native `directive` index and read helpers persist acknowledgement state in the journal via `directive_index` events (`index_reviewed`, `index_digest`, and per-file `entries`). Across turns and compaction, `directive_index_delta()` returns `unchanged: true` (or only changed/removed entries) when the index matches the last reviewed digest, and `directive_read_unchanged()` returns an unchanged acknowledgement for directives already read at the exact version. The `directive` tool schema accepts optional `force: boolean` (`force: true` bypasses unchanged acknowledgements and forces a full index or directive reread).

The `quality_guide` lookup rejects unknown IDs with suggestions for common external aliases (`UI01`/`UI-1`/`UI1`, `UX01`/`UX-1`/`UX1`/`UI-2`, `ENG-1`, `TXT-1`, `TXT-2`, `ROLE-1`, `SRC-1`, `SRC-2`, `PROOF-1`), prefix hints (for example `V01`), and the valid prefix list (`V`, `W`, `P`, `D`, `A`, `C`, `T`, `R`, `H`, `E`, `Q`).

Use `/decisions` for decision-model usage and `/why` for recorded recommendations, prompts for missing proof and review results. A missing model or an invalid recommendation leaves the native controls in force.
