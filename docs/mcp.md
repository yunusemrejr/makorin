# MCP servers

Makorin connects to Model Context Protocol (MCP) servers over standard input and output (stdio) or HTTP. Use `/mcp` to list configured names without opening connections. Use `/mcp NAME` to contact one server and retrieve its current tool schemas. `makorin doctor` probes all configured servers and returns a failure if any list is empty or unavailable.

## Configure a connection

Configure the top-level `mcp` key in `~/.config/makorin/config.json` as an object keyed by server name. A stdio server has a `command`, an optional `args` array, and an optional `env` object of environment overrides. It inherits only PATH, HOME, LANG, LC_ALL and TMPDIR by default. Add variable names to `pass_env` to pass other values explicitly; `env` supplies explicit overrides. Server stderr is kept off the terminal to prevent terminal control sequences, while a bounded 4 KiB redacted tail is attached to startup or transport errors. Stray log lines on stdout are skipped and added to that tail. An HTTP server has a `url`; set `bearer_token_env` to the name of an environment variable containing its bearer token. For other credential headers, `header_env` maps a header name to an environment variable name, for example `{"X-Api-Key": "SERVICE_KEY"}`. Never put the token itself in configuration. Both transports accept `timeout_sec` (1–3600; default 30 seconds).

```json
{
  "mcp": {
    "local": {"command": "my-mcp-server", "args": ["--stdio"]},
    "remote": {"url": "https://example.org/mcp", "bearer_token_env": "MCP_TOKEN"}
  }
}
```

## Project-local MCP configuration

A workspace root may provide stdio servers in `mcp.json` or `.mcp.json` (checked in that order) with a top-level `mcpServers` object. Files must be regular, non-symlink files up to 1 MiB. Each entry requires a nonempty string `command`, an optional string array `args`, and an optional string-valued `env` object. An integer `timeout_sec` and `"auto_retrieval": false` are also accepted. Other keys, including `read_tools`, `read_actions` and `pass_env`, are ignored with a warning. Only your own configuration can waive review or forward credentials.

Because repository files are untrusted, Makorin pins trust to the raw file bytes:

- It computes the SHA-256 digest of the canonical file path and checks `<workspace-state>/mcp-trust/<path-sha256>` (regular non-symlink file, max 1,024 bytes) for the matching SHA-256 digest of the raw config bytes.
- If no matching grant exists, an interactive terminal displays each server's name, command, `args`, `timeout_sec` (when set), and `env` entries with redacted values, sanitized via `printable_approval()` to escape control characters, backslashes, non-ASCII code points and long runs of spaces or blank lines.
- Headless and piped runs never auto-approve project-local servers; unapproved configs are skipped with a warning.

Any edit to `mcp.json` or `.mcp.json` changes its raw-byte SHA-256 digest and requires fresh interactive approval.

```json
{
  "mcpServers": {
    "local-tools": {
      "command": "my-mcp-server",
      "args": ["--stdio"],
      "env": {"MODE": "read"}
    }
  }
}
```

## Discovery and calls

Connections are initialized lazily and reused. Tool discovery fetches current schemas and follows cursors within one `timeout_sec` budget, including initialization and all pages. Discovery accepts up to 1,000 pages, 1,024 tools and 16 MiB of response bodies or stdio frames, with an 8 MiB limit for each response. Discovery rejects repeated cursors, duplicate or invalid tool names and incomplete results. After a reconnect or observed `notifications/tools/list_changed`, Makorin refreshes a previously listed schema before dispatch. Any changed, removed or newly added tool stays blocked until explicit rediscovery confirms it. Other available tools can still run. Recheck the action and arguments against the new schema before proceeding.

On first discovery in a session, Makorin also records each tool's SHA-256 schema digest (`mcp_tool_digest(schema)`) in the journal under `mcp_frozen` keyed by `server::tool`. On session resume or rediscovery, any tool whose digest differs from its frozen entry is marked drifted, emits a `supervision` `schema_drift` warning and is blocked from `mcp_call` until you start a `/new` session to accept the changed schema.

Calls retain text and `isError` results. The text transport replaces inline MCP image, audio and embedded resource blobs with their media type and encoded size before journaling or model use. This receipt cannot establish what a screenshot shows. Use an authorized viewer, accessibility tree or extraction tool to inspect the actual content. A server may still store its own files or return sensitive text. Transport, protocol and JSON-RPC failures identify the request phase. Each call is subject to the request timeout and application interruption. A failed tool call may have reached the server, so the client makes a single attempt. If an HTTP server reports that the session expired, discovery opens a new session once; calls are not replayed. Stdio subprocesses are terminated and reaped when the connection closes. HTTP supports JSON and incremental server-sent event responses (including keep-alive streams), session IDs and bearer authentication. Use HTTPS for remote servers and protect the bearer-token environment.

## Review policy

A model request through `mcp_call` requires a rationale and an independent review unless the owner lists that exact tool under the server's `read_tools`, or lists the exact operation in `read_actions`, such as `{"read_actions":{"browser":["tabs","snapshot","screenshot","console"]}}`. The action must match the tool argument named `action`. A `read_tools` entry covers the entire tool, including any future actions it gains. Grant these exceptions only to trusted read-only operations. A local server runs with your account’s access. A remote server acts with the permissions of its service credentials.

Before invoking a reviewer, Makorin refuses to repeat an external call that was sent earlier and never answered. Other calls to the same tool stay available so the agent can inspect what happened. An error reply from the server counts as an answer. Makorin also blocks blind immediate repeats of the same non-read call. After a confirmed workspace change, a fresh confirmed observation, a different confirmed action or user steering, a new reviewed call to the same target is allowed. The refusal to repeat an unanswered call continues across retries.

A [configured web search](web.md#using-an-mcp-search-tool) takes a separate route and calls its designated tool directly. Choose a read-only search tool.

For a `yunuschrome` server in your own configuration, these `chrome` actions need no reviewer because they only look at a page: `help`, `status`, `tabs`, `text`, `snapshot`, `console`, `wait` and `screenshot`. A call with `steps` or `js` is always reviewed. Set `read_actions` for the server to replace this list, for example with `{}`.

## Automatic lookups

When preparing a turn, Makorin can look up project context before a model asks for a tool. Use `/retrieval` to inspect lookups and `/tools QUERY` to find related capabilities. A catalog entry can come from a cached schema or an installed utility. Confirm the live schema with `/mcp NAME` before relying on its arguments.

The automatic lookup planner can use native tools and selected local stdio servers. An MCP operation must match `read_tools` or `read_actions` on the configured server. Makorin uses predefined topics for these lookups. The project history tool also receives the workspace path. A local server can have its own network access.

Set `"auto_retrieval": false` at the top level to disable this planner or inside a server definition to exclude just that server. `retrieval_limit` defaults to five attempts per turn and is clamped to 0–5; only relevant, permitted candidates are attempted. These settings leave explicit tool calls, model discovery and the session’s normal journal recall available. The highest-ranked native lookup keeps its place. Relevant MCP guidance takes priority over additional native scans. Successful server lookups include a short recipe for opening a relevant result.

If an idle stdio server closes its output, Makorin reinitializes it before the next call. A lost response after dispatch can leave an uncertain effect. The client never automatically replays that action. The `mcp_dispatch` journal event identifies the role, server, tool and source at the dispatch boundary, after schema checks. Its presence alone does not prove success.

On retry, matching successful automatic server excerpts from the same request can be reused after checking the current permissions. Native working-tree and workspace lookups run again to reflect changes. Failed or unavailable excerpts are not reused.

The planner requests local mode from its Yun searches. Only a fixed public topic is sent, but a local stdio server can still use the network; review the server's behavior and configuration.

## YunReadyUse scripts

Add the server to `~/.config/makorin/config.json` beside any other entries in `mcp`, using the absolute launcher path:

```json
{
  "mcp": {
    "yunreadyuse": {
      "command": "/home/USER/.local/bin/yunreadyuse",
      "args": ["mcp"],
      "read_actions": {"yunreadyuse": ["search", "list", "describe", "run"]}
    }
  }
}
```

Requests that mention scripts, CSV data, duplicates or file comparisons search this catalog automatically when `search` is listed in `read_actions`. Only a fixed topic is sent.

When installed and configured as `yunreadyuse`, discover scripts with `mcp_call` using tool `yunreadyuse` and `{"action":"search","q":"compare files"}`. Use `{"action":"list","offset":0,"limit":20}` to page through the live catalog. Inspect a result with `{"action":"describe","name":"files.diff"}` before running it with `{"action":"run","name":"files.diff","args":{"left":"a","right":"b"},"cwd":"/absolute/workspace"}`. Runs must stay within the workspace; network scripts require `network:true` and normal external-action review. Offline research blocks network scripts. The catalog is supplied by the server.
