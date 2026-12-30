# Local peer bridge

Makorin registers a YunBridge v1 session in `YUNUSBRIDGE_DIR`, or under `$XDG_RUNTIME_DIR/yunusbridge` (falling back to `/tmp/yunusbridge-<uid>`). Session records and inboxes are private to the current Unix user. Peer listings include live processes in the same Git checkout or exact non-Git workspace. Heartbeats update busy/idle status; session destruction removes its registration.

Messages are delivered to an existing live peer's inbox as v1 JSON files. Delivery is local and does not wake the recipient. Targets must resolve to one peer. Messages are limited to 8,000 bytes, and the shared inbox lock enforces the 50-message capacity across concurrent Makorin senders.

Peer listings leave mail waiting. When the session reads its inbox, it claims each message under the inbox lock, syncs a redacted receipt to its journal, then removes the original from the inbox. A failed receipt leaves the original available. If a receiver stops after recording the receipt, the next receiver recognizes it by workspace, recipient and message ID. Stopping a session removes its live registration and preserves unread mail.

Mail used as turn context stays available for retry until a completed checkpoint records it as processed. Opening `/inbox` marks the returned messages processed for that session. Session journals retain received messages after processing so they can be inspected in history. Never send credentials or private material to a peer without authorization.
