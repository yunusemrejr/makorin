# MCP servers

Configure the top-level `mcp` key in `~/.config/makorin/config.json` as an object keyed by server name. A stdio server has a `command`, an optional `args` array, and an optional `env` object of environment overrides. It inherits only PATH, HOME, LANG, LC_ALL and TMPDIR by default. Add variable names to `pass_env` to pass other values explicitly; `env` supplies explicit overrides. Server stderr is discarded to prevent terminal control sequences. An HTTP server has a `url`; set `bearer_token_env` to the name of an environment variable containing its bearer token. Never put the token itself in configuration. Both transports accept `timeout_sec` (1–3600; default 30 seconds).

```json
{
  "mcp": {
    "local": {"command": "my-mcp-server", "args": ["--stdio"]},
    "remote": {"url": "https://example.org/mcp", "bearer_token_env": "MCP_TOKEN"}
  }
}
```

Connections are initialized lazily and reused. Tool discovery follows cursors, and calls return the server's raw result, including `isError` results. Transport, protocol, and JSON-RPC errors throw exceptions. Requests are bounded by the configured timeout and the application interrupt flag; they are not automatically retried because a tool call may have side effects. Stdio subprocesses are terminated and reaped at destruction. HTTP supports JSON and finite server-sent-event responses, session IDs, and bearer authentication; long-lived streams, OAuth discovery, server-initiated requests over HTTP, and legacy SSE transport are not supported. Use HTTPS for remote servers and protect the bearer-token environment.

A model call to a tool requires a rationale and an independent review unless the owner lists that exact tool under the server's `read_tools`, or lists the exact operation in `read_actions`, such as `{"read_actions":{"browser":["tabs","snapshot"]}}`. Grant these exceptions only to trusted read-only operations. A server is a separate program running as you. Its name and advertised schema are not enforcement boundaries.
