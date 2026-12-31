#pragma once
#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

namespace mk {

struct SecretSpan {
  std::size_t start;
  std::size_t end;
  std::string_view kind;
};

// Linear O(N), zero-regex scanner over 28 structured credential formats
// (PEM private keys, cloud/VCS/LLM provider tokens, JWTs, HTTP Bearer/Basic
// headers, URL embedded passwords, and DSN password parameters).
[[nodiscard]] std::vector<SecretSpan> scan_secrets(std::string_view text);

// Replaces every detected credential span with "[redacted]".
// Fast-paths cleanly when no secrets are found.
[[nodiscard]] std::string redact_secrets(std::string_view text);

} // namespace mk
