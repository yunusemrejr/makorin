# Web search

`mk::web_search(query)` searches DuckDuckGo Lite over HTTPS and returns `{query, source, results}`. Each result has `title`, `url`, and `snippet`; at most ten are returned. Queries must contain 1–2048 bytes and no control characters. The search service receives the query and the machine's network address; result text is untrusted source material.

Requests use the fixed public Lite endpoint without credentials, a five-second connection timeout, a 15-second total timeout, a 1 MiB response limit, TLS certificate verification, and no redirects. Search failures, challenges, and unrecognized page layouts throw an error. An explicit “No results found” page returns an empty array. DuckDuckGo can change its HTML or block automated requests, so availability is not guaranteed.
