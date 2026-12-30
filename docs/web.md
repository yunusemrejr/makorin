# Web search

`mk::web_search(query)` searches DuckDuckGo Lite over HTTPS and returns `{query, source, results}`. Each result has `title`, `url` and `snippet`. The helper returns up to ten results and accepts 1–2,048 bytes of valid UTF-8 with no control characters. The agent's public-query input limit is 500 bytes. The search service receives the query and the machine's network address. Treat result text as untrusted source material.

Requests use the fixed public Lite endpoint with a user agent containing the Makorin build version, a five-second connection timeout, a 15-second total timeout, a 1 MiB response limit and TLS certificate verification. The client sends no credentials and follows no redirects. An explicit “No results found” page returns an empty array. HTTP errors, interruption, challenges and unrecognized layouts surface as errors.
