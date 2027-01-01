# Web search

The built-in `web_search` tool runs outside the offline shell. Send only public search terms. A result snippet is a lead to check against its source.

## Local research

Say “Work offline” or “Do not browse” to exclude web research. A goal keeps that constraint through follow-ups and resume. A later explicit correction such as “You may now browse” restores web research. The agent cannot use the built-in search, remote MCP tools or semantic embedding search under this restriction. Local workspace search and installed skills remain available. The six local Yun reference servers require stdio and `mode=local`. The configured web-search server stays excluded.

For a local YunComponents result, open the catalog entry with `action=get`, its `ref` and an optional `offset`. Only the search takes a ranking mode. Makorin omits `mode=local` on that catalog read.

This controls research tools. It does not disconnect the machine, turn a subscription model into a local model or sandbox a local MCP process. For network isolation use local inference, trusted offline tools and operating-system network controls.

## Default search

`mk::web_search(query)` searches DuckDuckGo Lite over HTTPS and returns `{query, source, results}`. Each result has `title`, `url` and `snippet`. The helper returns up to ten results and accepts 1–2,048 bytes of valid UTF-8 with no control characters. The agent's public-query input limit is 500 bytes. The search service receives the query and the machine's network address. Treat result text as untrusted source material.

Requests use the fixed public Lite endpoint with a user agent containing the Makorin build version, a five-second connection timeout, a 15-second total timeout, a 1 MiB response limit and TLS certificate verification. The client sends no credentials and follows no redirects. An explicit “No results found” page returns an empty array. HTTP errors, interruption, challenges and unrecognized layouts surface as errors. When DuckDuckGo returns a bot check (`HTTP 202`), an endpoint-scoped 10-minute cooldown activates so subsequent calls fail fast locally without repeating challenged requests.

## Using an MCP search tool

To use an existing [MCP server](mcp.md), add a top-level `web_search` object alongside `mcp` in your config. Match the server name, tool name and query field to the schema shown by `/mcp NAME`.

```json
{
  "web_search": {
    "server": "brave",
    "tool": "brave_web_search",
    "field": "query"
  }
}
```

The agent’s 500-byte public-query check still applies. Makorin calls the configured tool directly with one field (default `query`). This route bypasses the general `mcp_call` proposal review. Use only a trusted read-only search operation. The server determines the result shape and network destination. Makorin enforces the MCP client timeout set by `mcp.NAME.timeout_sec`. A failed MCP request does not fall back to DuckDuckGo.
