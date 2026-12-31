#pragma once
#include <atomic>
#include <nlohmann/json.hpp>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
namespace mk {
using Json = nlohmann::json;
// No completion was accepted. Do not use for timeouts after dispatch,
// malformed responses, CLI errors or failed external tool operations.
struct ProviderUnavailable : std::runtime_error {
  long long retry_after;
  ProviderUnavailable(const std::string &reason, long long seconds)
      : std::runtime_error(reason), retry_after(seconds) {}
};
// A truncated HTTP success body cannot authorize any local tool call.
// Its cost is unknown, unlike a connection rejected before inference.
struct IncompleteResponse : std::runtime_error {
  using std::runtime_error::runtime_error;
};
// A provider can bill a response that fails tool validation. Keep its
// accounting separate from execution so the next budget check sees the cost.
struct ReceiptError : std::runtime_error {
  Json receipt;
  ReceiptError(const std::string &message, const Json &usage)
      : std::runtime_error(message), receipt(usage) {}
};
struct InvalidCompletion : ReceiptError {
  using ReceiptError::ReceiptError;
};
// A completion cut short by the provider's output token limit (finish_reason == "length").
// Inherits ReceiptError so usage accounting still records the call, while allowing the
// engine loop to emit a targeted continuation prompt (never executing truncated tool calls).
struct TruncatedCompletion : ReceiptError {
  std::string kind;         // "thinking", "text", or "tool"
  std::string partial_text; // non-empty when kind == "text"
  TruncatedCompletion(const std::string &message, const Json &usage,
                      std::string cutoff_kind, std::string text = {})
      : ReceiptError(message, usage), kind(std::move(cutoff_kind)),
        partial_text(std::move(text)) {}
};
struct ValidatedUrl {
  std::string url;
  bool loopback = false;
};
ValidatedUrl validate_http_url(const std::string &raw,
                               bool reject_query_fragment = false,
                               const char *label = "URL");
bool native_decision(const std::string &model);
// Models eligible for the decision role use OpenRouter’s decisions endpoint.
bool decision_model(const std::string &model);
Json model_inventory(const Json &config, const std::string &provider);
Json discover_models(const Json &config, const std::string &provider);
// Measure the serialized adapter payload, including tool schemas. Keep this
// on the same builders as complete(): admission uses bytes, not token counts.
std::size_t request_size(const Json &config, const std::string &model,
                         const Json &messages, const Json &tools,
                         const std::string &effort);
Json adapter_info(const Json &config, const std::string &model,
                  const std::string &effort);
Json complete(const Json &config, const std::string &model,
              const Json &messages, const Json &tools,
              const std::string &effort);
bool supports_embeddings(const Json &caps);
// The engine installs per-thread admission and usage callbacks for a search.
// Record the response before decoding vectors: malformed data can still cost.
void begin_embedding(std::size_t bytes);
Json embed(const Json &config, const std::string &model, const Json &texts);
Json capabilities(const Json &config, const std::string &model);
// RAII binding of a per-turn atomic cancel flag for the current thread so
// in-flight HTTP transport (libcurl progress callback + auth refresh wait)
// aborts immediately on `makorin serve` cancel without setting process-global interrupted.
class ScopedCancelFlag {
  const std::atomic<bool> *prev_;
public:
  explicit ScopedCancelFlag(const std::atomic<bool> *flag) noexcept;
  ~ScopedCancelFlag() noexcept;
  ScopedCancelFlag(const ScopedCancelFlag &) = delete;
  ScopedCancelFlag &operator=(const ScopedCancelFlag &) = delete;
};
bool transport_cancelled() noexcept;
namespace provider_detail {
Json parse_completion(const Json &response, bool keep_reasoning = false);
Json parse_embeddings(const Json &response, std::size_t count);
Json reorder_anthropic_thinking_blocks(Json messages);
Json apply_cache_control(Json messages, std::string_view mode);
std::string normalize_finish_reason(const Json &response);
} // namespace provider_detail
} // namespace mk
