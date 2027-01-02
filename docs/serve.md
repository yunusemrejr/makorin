# Resident JSONL serve protocol

`makorin serve` runs a resident bidirectional JSON Lines (protocol v1) server over stdin and stdout so an external host can drive multiple turns in one session without spawning a new process per request.

```sh
makorin serve [--resume ID] [--max-rounds N] [--timeout SECONDS] [--answer-timeout SECONDS]
```

| Flag | Effect |
| --- | --- |
| `--resume ID` | Continue a saved session by ID or unique prefix, with its history, models and mode. Without it, each server starts a new session. |
| `--max-rounds N` | Per-submit round ceiling owned by the launcher (callers cannot raise it). |
| `--timeout SECONDS` | Cooperative wall-clock timeout per `submit` (positive number up to `2592000` seconds / 30 days; callers cannot raise it). |
| `--answer-timeout SECONDS` | Maximum wait for an `answer` to an `ask` or `confirm` prompt before abandoning it (positive number up to `2592000` seconds / 30 days). |

All value flags accept either `--flag VALUE` or `--flag=VALUE`.

## Wire isolation and framing

- At startup, Makorin duplicates stdout onto a private close-on-exec wire descriptor (`F_DUPFD_CLOEXEC`) and redirects FD 1 to stderr. Accidental library or diagnostic output cannot corrupt JSONL framing on the wire.
- Messages are single-line UTF-8 JSON objects terminated by `\n` (trailing `\r` is stripped on input). Blank lines are ignored. Input lines larger than 1,048,576 bytes are discarded and answered with a `protocol` error.
- Every emitted object carries `"protocol": 1`. Run-scoped messages also carry `"run_id"` and a monotonically increasing `"seq"`.

## Startup handshake

On startup, the server writes a `ready` line immediately:

```json
{
  "protocol": 1,
  "type": "ready",
  "protocol_version": 1,
  "pid": 12345,
  "session_id": "mk-0123456789abcdef",
  "mode": "build",
  "capabilities": [
    "submit",
    "answer",
    "cancel",
    "ping",
    "shutdown",
    "ask_id",
    "usage_notify",
    "usage_cache",
    "error_codes",
    "per_run_budget",
    "signal_drain",
    "hello",
    "op_id",
    "plan_mode"
  ]
}
```

Clients can negotiate capabilities with `hello`:

```json
{"op": "hello", "op_id": "h1", "protocol_versions": [1]}
```

The server replies with `{"protocol": 1, "type": "hello", "protocol_version": 1, "capabilities": [...], "op_id": "h1"}` or an `error` if version `1` is absent.

## Client operations

All operations accept an optional string or number `op_id` echoed on direct replies and protocol errors.

| `op` | Fields | Behavior |
| --- | --- | --- |
| `hello` | `protocol_versions: [1]`, optional `op_id` | Verify protocol version compatibility and return `capabilities`. |
| `ping` | optional `op_id` | Reply immediately with `{"protocol": 1, "type": "pong"}`. |
| `submit` | `prompt` (non-empty string), optional `run_id` (1–128 printable ASCII chars, no whitespace/controls), optional `goal` (bool) | Start one turn on the worker thread. Only one run may be active at a time (and duplicate active `run_id`s are rejected). Launcher-owned `--max-rounds` and `--timeout` ceilings are re-applied before every `submit`. |
| `answer` | optional `run_id`, optional `ask_id`, plus one of `answer` (string), `answers` (string array), or `approved` (bool) | Deliver a response to a pending `ask` or `confirm` prompt. |
| `cancel` | optional `run_id` | Cooperatively cancel the active run and wake any pending `ask`. |
| `shutdown` | optional `op_id` | Cancel any active run, drain the worker thread, and exit with status `0`. |

### `ask_id` correlation and abandoned-ask latching

When the engine invokes `ask_user` or requests `plan_exit` approval, the server emits a `notify` event with `"kind": "ask"` or `"kind": "confirm"` and a unique `ask_id`:

```json
{
  "protocol": 1,
  "run_id": "run-1",
  "seq": 4,
  "type": "notify",
  "kind": "ask",
  "data": {
    "kind": "confirm",
    "ask_id": "a1b2c3d4e5f6",
    "question": "Summary of the plan...",
    "options": ["approve", "reject"]
  }
}
```

- If `ask_id` is supplied on `answer`, it must match the currently pending prompt.
- For `confirm` prompts (`plan_exit`), `approved: true` or affirmative text (`true`, `yes`, `y`, `1`, `approve`, `approved`, `ok`) approves switching to Build mode; anything else rejects.
- If `--answer-timeout` expires before a response arrives, the ask is cleared and latched as abandoned. Any late or uncorrelated `answer` for that run is rejected with a `protocol` error citing the abandoned `ask_id`.

## Server events

| `type` | Key fields | Meaning |
| --- | --- | --- |
| `ready` | `protocol_version`, `pid`, `session_id`, `mode`, `capabilities` | Server initialized and ready for input. |
| `hello` | `protocol_version`, `capabilities`, optional `op_id` | Handshake response. |
| `pong` | optional `op_id` | Response to `ping`. |
| `start` | `run_id`, `seq` | Active run started. |
| `log` | `run_id`, `seq`, `who`, `message` | Progress or diagnostic message from the engine. |
| `notify` | `run_id`, `seq`, `kind`, `data` | Structured notification (`ask`, `usage`, `todos`, tool lifecycle, etc.). |
| `result` | `run_id`, `seq`, `answer`, `verified`, `cancelled`, `errors`, `error_messages`, `usage`, `session_id` | Terminal outcome for a run. |
| `error` | `error: {code, message}`, `message`, optional `op_id` | Protocol or validation error for a request line. |

Incremental `usage` notifications and the final `result.usage` object report `input`, `output`, `cached`, `cache_hit_pct`, `rounds`, `cost_usd`, `estimated_usd` and `unpriced_calls`. `cost_usd` holds provider-reported charges only. `estimated_usd` covers calls valued from a configured or listed price.

## Structured error codes

`result.errors` is an array of `{"code": "...", "message": "..."}` objects (mirrored as strings in `result.error_messages`). Standard codes include:

- `protocol` — malformed JSON, unknown op, concurrent run, mismatched `run_id`/`ask_id`, abandoned ask, or oversized line.
- `cancelled` — run stopped via `cancel`, `shutdown`, EOF, or signal.
- `provider_unavailable` — provider could not be reached or initialized.
- `incomplete_response` — provider returned a truncated or incomplete response.
- `invalid_completion` — completion failed structural validation.
- `provider_receipt_error` — provider returned an unusable response after incurring usage.
- `execution_error` — unclassified runtime failure (when no more specific `engine.last_error_code()` is set).
- `internal` — server failed to launch the run worker thread.

## Graceful signal drain and EOF

`makorin serve` installs `SIGINT` and `SIGTERM` handlers backed by a non-blocking close-on-exec self-pipe (`SA_RESETHAND`). Receiving either signal (or EOF on stdin) cancels the active run, wakes any pending `ask`, and joins the worker thread so the server flushes the final `result` frame on the private wire FD before exiting.

A host must keep reading. If a frame cannot be written within five seconds, or the reader closes the pipe, the server cancels the active run and exits with status `1`, because later frames could not be framed reliably. The peer bridge record shows `busy` during a run and `idle` otherwise, refreshed every 30 seconds.
