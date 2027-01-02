# Browser workflow

Priority: Inspect the live tab before acting. Reuse it, protect unsaved work and verify saved state before retrying.

Prefer the service's own tool when it can complete the task. For a signed-in browser, use YunusChrome `help`, then `tabs`. Respect the user's chosen tab; otherwise open one task tab per destination and keep its ID.

Read before acting, starting with read-only extraction (`tabs`, `text`, `snapshot`, `console`) ahead of `eval` — e.g. `{"action":"text","tab":"t3"}` or `{"action":"snapshot","tab":"t3","selector":"main"}`. Use `eval` only for structured DOM or computed-style checks; text-only sessions cannot visually inspect screenshots.

Recheck after navigation or a timeout, and confirm saved state before retrying. Preserve unsaved forms and unrelated tabs. Hand authentication to the user. Confirm the result in the destination.
