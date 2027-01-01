# Local peer bridge

Makorin registers a YunBridge v1 session in `YUNUSBRIDGE_DIR`, or under `$XDG_RUNTIME_DIR/yunusbridge` (falling back to `/tmp/yunusbridge-<uid>`). Session records and inboxes are private to the current Unix user. Peer listings include live processes in the same Git checkout or exact non-Git workspace. Heartbeats update busy/idle status; session destruction removes its registration.

Use `/peers` to find Basic Pi (`bpi-`), YunusPi, YunusCodex, YunusAntigravity, OGPI and other Makorin sessions. Address Makorin by its full `mk-` session ID. It reads messages at the next turn or when you open `/inbox`.

Messages are delivered to an existing live peer's inbox as v1 JSON files. Delivery is local and does not wake the recipient. Targets must resolve to one peer. Messages are limited to 8,000 Unicode code points, and the shared inbox lock enforces the 50-message capacity across concurrent Makorin senders.

Peer listings leave mail waiting. When the session reads its inbox, it claims each message under the inbox lock, syncs a redacted receipt to its journal, then removes the original from the inbox. A failed receipt leaves the original available. If a receiver stops after recording the receipt, the next receiver recognizes it by workspace, recipient and message ID. On normal exit Makorin withdraws its registration and saves unread mail in its journal before other harnesses sweep the inbox. Each turn takes a batch in journal receipt order within one quarter of its input byte limit. Larger messages remain available through `/inbox`.

Mail used as turn context stays available for retry until a completed checkpoint records it as processed. Opening `/inbox` marks the returned messages processed for that session. Session journals retain received messages after processing so they can be inspected in history. Never send credentials or private material to a peer without authorization.

## Coordination receipts

An optional `coordination` object carries version 1, a type, an expiry in Unix milliseconds and an optional `replyTo` message ID. Recognized types are `INTENT`, `CLAIM`, `RELEASE`, `QUESTION`, `FINDING`, `WARNING`, `CHECK_RESULT`, `HANDOFF`, `ACK` and `SUPERSEDE`. Expired coordination messages are excluded from context, including after journal replay. Plain messages remain valid until processed.

Publishing a file confirms a local enqueue. The receiving journal records collection. A peer can explicitly reply with an `ACK` and the original message ID. None of these events proves that a request was carried out. Clients can enforce different queue or display limits. Keep exchanges below the smaller limit and check the destination before repeating an uncertain action.
