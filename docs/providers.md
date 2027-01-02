# Provider transports

Set [role defaults](configuration.md#model-roles) in your user config or choose models in a running session. Use `/models-refresh NAME` to test discovery for one provider. Use `/capabilities PROVIDER/ID` to inspect what Makorin knows about one model. Neither check proves that a full inference request will succeed.

## HTTP endpoints

Models use `provider/model`. Built-in OpenAI-compatible local presets are `ollama/<model>` (`http://127.0.0.1:11434/v1`), `lmstudio/<model>` (`http://127.0.0.1:1234/v1`), and `llamacpp/<model>` (`http://127.0.0.1:8080/v1`). `antseed/<model>` targets the [Antseed buyer proxy](https://antseed.com/docs/api/) at `http://127.0.0.1:8377/v1`. Antseed can route to paid remote sellers even though the proxy is local; configure its spending controls separately.

Configure an endpoint with `providers.<provider>.base_url`, including `/v1` where required. Custom provider names use the same API. HTTP is accepted only for `127.0.0.1`, `[::1]` or `localhost` (rewritten to `127.0.0.1`). Remote endpoints require HTTPS and a configured credential. Local loopback requires no key by default. The configured endpoint receives the conversation and any credential; redirects are disabled and local requests bypass proxy settings. `timeout_seconds` is 1–600, default 120. An explicit `timeout_seconds` is a hard limit for subscription clients too. Without an override, subscription clients get 180 seconds, or 600 for `xhigh` and `max` effort. Grok uses the CLI’s `streaming-json` output. At ordinary effort levels including `high`, each stdout update restarts a 180-second idle timer, with a 600-second total limit. At `xhigh` and `max`, Grok can stay silent for the full 600 seconds. Makorin accepts tool calls only after the stream ends successfully.

For a key, set `providers.<provider>.api_key_env` to the **name** of an environment variable, or use `auth_file` and `auth_pointer` to read an existing JSON key, for example:

```json
{"providers":{"myserver":{"base_url":"https://example.com/v1","api_key_env":"MYSERVER_KEY"},"ollama":{"auth_file":"/home/user/.config/service/auth.json","auth_pointer":"/provider/key"}}}
```

The auth file must be an owner-only regular file, owned by the current user; symbolic links in the path are rejected. The JSON pointer must select a non-empty string. The two credential sources are mutually exclusive. The standard hosted providers use `OPENROUTER_API_KEY`, `ORCAROUTER_API_KEY`, and `DEEPSEEK_API_KEY` by default. Do not place the key itself in the configuration.

Ollama, LM Studio and llama.cpp loopback endpoints accept arbitrary local model IDs. A custom loopback server can opt into that behavior with `local_inference: true`; this asserts the server actually runs models locally and must not be used for a hosted proxy. Antseed and remote APIs restrict IDs to recognized non-flagship families and reject automatic routers. This is an ID-based guard, not proof of what a server or alias actually runs; select trusted endpoints and concrete models. Flagship providers must use their subscription CLI transport.

Optional per-model declarations use `providers.<provider>.models.<model-id>`, for example `{"context":8192,"tools":true,"image_input":false}`. `context` is a positive token count. Capability keys are `chat`, `tools`, `embeddings`, `image_input`, `audio_input`, `video_input`, `image_generation`, `audio_generation`, and `video_generation`; values are boolean or null. These are user-provided declarations, not detected facts. Embeddings require an endpoint that implements `/embeddings`; the provider's returned usage is recorded by the runtime.

Use `/compare ID ID` with two to six full IDs. Missing limits, prices, supported effort levels and tool support remain unknown. Provider listings describe advertised behavior. A successful subscription call shows earlier access for that session. It does not promise remaining quota. A manually selected model with unknown capabilities can still be tried. Explicitly disabled features remain disabled.

## Subscription clients

Set `providers.chatgpt.cli`, `providers.gemini.cli`, or `providers.grok.cli` to select a CLI binary; defaults are `codex`, `gemini`, and `grok`. `chatgpt/default`, `chatgpt/gpt-...`, `gemini/default` and `gemini/gemini-...` invoke the respective signed-in CLI, not a direct API. Codex must report ChatGPT login and is configured to enforce it. Gemini requires Google OAuth and an installed Gemini CLI. The alternate `providers.gemini.transport: "antigravity"` uses the separate Antigravity adapter. `grok/grok-4.7` and other `grok/grok-...` IDs use the official Grok Build CLI signed in to grok.com; run `grok login --oauth` first. `grok/default` selects the default reported by the signed-in CLI. Explicit model IDs must appear in its native model list. Makorin checks the CLI reports a grok.com login before each request and does not use API keys for this route. CLI availability, selected model access and authentication depend on the installed version and account.

For Antigravity, use `agy models` to find an available ID. Set `providers.gemini.model` to that bare ID when using `gemini/default`. An explicit `gemini/gemini-…` or `gemini/claude-…` selection overrides the fallback. The latter requires the Antigravity transport. Replace the example ID with one from your account.

```json
{
  "model": "gemini/default",
  "providers": {
    "gemini": {
      "transport": "antigravity",
      "cli": "agy",
      "model": "gemini-4-carbon-low"
    }
  }
}
```

The official CLI path sends a structured prompt and expects a strict JSON object with `text` and `calls` (`id`, `name`, and object `args`). The host must validate and authorize each call. CLIs run in temporary directories with best-effort restrictions; these are trusted subprocesses, not security sandboxes. Codex ignores user config, disables shell and app features, uses read-only mode, and disables web search and subagents. Gemini requests plan mode and OAuth, trusts only the scratch directory so that these settings apply, disables extensions, uses a scratch tool allowlist, and strips common API credential environment variables. CLI behavior varies by version, and these settings do not prove that every built-in tool, inherited policy, configuration source or read-only filesystem access is disabled. Grok runs with a minimal environment, no memory, subagents or web search, and its native tools are disabled; host tool calls use the same validated JSON protocol. Gemini has had noninteractive authentication fallback reports; verify its OAuth mode before use.

References: [Ollama OpenAI compatibility](https://docs.ollama.com/api/openai-compatibility), [LM Studio local server](https://lmstudio.ai/docs/developer/openai-compat), [Antseed buyer API](https://antseed.com/docs/api/), [Codex non-interactive mode](https://developers.openai.com/codex/noninteractive), [Gemini CLI headless mode](https://github.com/google-gemini/gemini-cli/blob/main/docs/cli/headless.md).

## Incomplete responses

Makorin rejects responses marked as failed, cancelled, filtered or truncated, messages with a non-assistant role, and a `tool_calls` finish with no calls. For OpenAI-compatible responses, the supported explicit finish reasons are `stop` and `tool_calls`. Codex must emit `turn.completed` before its answer is accepted. A failed turn or an error reported by the Gemini CLI also stops the request. A rejected answer can still have a usage receipt. Check `/usage` before retrying.

Makorin retries connection, name resolution, transient transport drops/timeouts (`CURLE_OPERATION_TIMEDOUT`, `CURLE_RECV_ERROR`, `CURLE_GOT_NOTHING`, `CURLE_SEND_ERROR`, `CURLE_HTTP2`, `CURLE_HTTP2_STREAM`), and HTTP 429, 500, 502, 503, 504 or 529 without a usage receipt on the selected model. The delay starts at 350 ms, doubles after each retry and respects a longer `Retry-After`. Retries can start within eight seconds of the original request, or one second for optional decisions. A started request retains its own transport timeout. Each attempt repeats context and spending checks. An outage that outlasts the window leaves the task recoverable with its earlier tool receipts. Response-size overflows, user cancellations, authentication failures and failed CLI calls do not trigger this retry. Use `/why provider recovery` to inspect the decision. The journal links attempts with `inference_id` and numbers them with `transport_attempt`.

A gateway can return HTTP 200 with only an `error` object. Makorin applies the same retry rules to its `code` and shows the upstream message.

If a successful HTTP chat response ends before its declared size arrives, the incomplete response cannot run tools. Makorin records an unpriced attempt and can request one shorter response within the remaining budget. A non-success HTTP response carrying usage still enters the ledger. Check for unknown charges before retrying.

Invalid JSON arguments or duplicate call IDs invalidate the entire HTTP tool batch before any call runs. A tool-enabled agent can request corrected responses up to `max_consecutive_format_errors` before failing with `RepeatedFormatError`. Earlier completed tools are not replayed by the retry. Makorin retains assistant text and the standard function call fields for subsequent requests. For OpenAI-compatible HTTP chat payloads, Makorin also reorders Anthropic `thinking`/`redacted_thinking` blocks ahead of other content blocks (preserving signatures verbatim), applies single trailing ephemeral `cache_control` breakpoints when enabled (`cache_control: "auto"` enables this for `openrouter/anthropic/*`), and falls back to OpenRouter's `usage.cost_details.upstream_inference_cost` when BYOK responses report `usage.cost: 0`. For models without native function calling, enable [text-based action mode](configuration.md#execution-modes-and-overlays) (`action_mode: "text"` or `--text-actions`).

## Inventory and diagnostics

Opening a model picker starts background discovery for configured providers and active model roles. Choices also include favorites, configured IDs, defaults and manual entry. Use `/help model` for plain output. Model lists are shared across roles for five minutes in this session. A failed refresh keeps the last successful list and retries after 30 seconds on the next browse. `/models-refresh all` requests fresh lists. Use `/models-refresh NAME` to inspect or retry one provider.

The first request also loads the list for a selected OpenRouter or OrcaRouter model, waiting up to four seconds. Makorin needs its prices to estimate spend when a provider returns no charge, and its context size to decide when to compact. Calls made before a price was known are estimated once it arrives. Estimates carry `~`. A call whose cost stays unknown shows `?`.

Set `"live_models": false` to disable automatic discovery or `"discovery": false` inside a provider to exclude it from automatic and all-provider refreshes. An explicit named refresh still works. Discovery sends no conversation. Codex uses the signed-in app server's paginated `model/list`, including each model's reasoning levels. `xhigh` and `max` are sent when listed; otherwise they fall back to the highest listed level or `high`. Antigravity uses `agy models`. Grok uses `grok models` and checks its reported login. Other Gemini CLI versions need a working `models` command or a configured ID. HTTP providers use authenticated `GET /models` where required, with a timeout of `min(timeout_seconds, 25)` seconds (default 25 seconds). A listing indicates what a provider advertises. Access can still vary by account.

OpenRouter's all-modalities list includes structured decision models. The decision picker lists only versions confirmed by the inventory. A saved choice missing from the list stays saved with an availability warning. Direct entry and profile changes reject a new choice that contradicts a successful current inventory. The picker checks the declared endpoint and Makorin's allowed model families, excluding automatic routers, batch-only endpoints and API routes for subscription-only families. Try `/decision-model jev` to compare concrete versions. The decision role accepts recognized OpenRouter decision model families and uses the [OpenRouter decisions API](https://openrouter.ai/docs/guides/features/decisions) with the existing OpenRouter credentials. Chat models and OrcaRouter models cannot be selected for this role. Existing incompatible saved selections must be replaced or disabled; they are not silently substituted. These models cannot run tools or summarize long output. Manual effort takes precedence.

For a paid or subscription smoke check, build `cmake --build build --target provider_smoke` and run `build/provider_smoke --live PROVIDER/MODEL` with one concrete ID. This makes one short request through the normal adapter with no Makorin tools or project content. A null cost means the provider supplied no dollar figure. This target is excluded from normal builds and offline tests.

Request events identify the Makorin adapter version, the selected model, requested effort, decision source and transmitted effort. A null transmitted effort means no effort override was sent. Manual settings take precedence over automatic classification. Adapter errors distinguish dispatch and response decoding. The external CLI's version and account access should be checked separately when diagnosing an installation.
