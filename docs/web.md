# Web search

The built-in `web_search` tool runs outside the offline shell. Send only public search terms. A result snippet is a lead to check against its source.

## Default search

`mk::web_search(query)` searches DuckDuckGo Lite over HTTPS and returns `{query, source, results}`. Each result has `title`, `url` and `snippet`. The helper returns up to ten results and accepts 1–2,048 bytes of valid UTF-8 with no control characters. The agent's public-query input limit is 500 bytes. The search service receives the query and the machine's network address. Treat result text as untrusted source material.

Requests use the fixed public Lite endpoint with a user agent containing the Makorin build version, a five-second connection timeout, a 15-second total timeout, a 1 MiB response limit and TLS certificate verification. The client sends no credentials and follows no redirects. An explicit “No results found” page returns an empty array. HTTP errors, interruption, challenges and unrecognized layouts surface as errors.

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
