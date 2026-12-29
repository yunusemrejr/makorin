# Local peer bridge

Makorin registers a YunBridge v1 session in `YUNUSBRIDGE_DIR`, or under `$XDG_RUNTIME_DIR/yunusbridge` (falling back to `/tmp/yunusbridge-<uid>`). Session records and inboxes are private to the current Unix user. Peer listings include live processes in the same Git checkout or exact non-Git workspace. Heartbeats update busy/idle status; session destruction removes its registration.

Messages are delivered to an existing live peer's inbox as v1 JSON files. Delivery is local and does not wake the recipient. Targets must resolve to one peer, messages are limited to 8,000 bytes, and an inbox holds at most 50 waiting messages. `receive()` returns validated messages and removes them from the inbox; callers should process the returned messages promptly. Never send credentials or private material to a peer without authorization.
