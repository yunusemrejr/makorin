#include "secrets.hpp"
#include <algorithm>
#include <array>
#include <cctype>

namespace mk {
namespace {

constexpr bool is_ascii_alnum(unsigned char c) noexcept {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
         (c >= '0' && c <= '9');
}

constexpr bool is_ascii_digit(unsigned char c) noexcept {
  return c >= '0' && c <= '9';
}

constexpr bool is_ascii_hex(unsigned char c) noexcept {
  return is_ascii_digit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

constexpr bool is_aws_alnum(unsigned char c) noexcept {
  return (c >= 'A' && c <= 'Z') || (c >= '2' && c <= '7') ||
         (c >= '0' && c <= '9');
}

constexpr bool is_token_char(unsigned char c) noexcept {
  return is_ascii_alnum(c) || c == '.' || c == '_' || c == '~' || c == '+' ||
         c == '/' || c == '=' || c == '-';
}

constexpr bool is_b64url_char(unsigned char c) noexcept {
  return is_ascii_alnum(c) || c == '_' || c == '-';
}

constexpr bool is_b64_char(unsigned char c) noexcept {
  return is_ascii_alnum(c) || c == '+' || c == '/' || c == '=' || c == '_' ||
         c == '-';
}

constexpr bool is_word_boundary_before(std::string_view s,
                                       std::size_t pos) noexcept {
  return pos == 0 || !is_ascii_alnum(static_cast<unsigned char>(s[pos - 1]));
}

constexpr bool is_strict_boundary_before(std::string_view s,
                                         std::size_t pos) noexcept {
  if (pos == 0)
    return true;
  const auto c = static_cast<unsigned char>(s[pos - 1]);
  return !is_ascii_alnum(c) && c != '_';
}

constexpr bool is_strict_boundary_after(std::string_view s,
                                        std::size_t pos) noexcept {
  if (pos >= s.size())
    return true;
  const auto c = static_cast<unsigned char>(s[pos]);
  return !is_ascii_alnum(c) && c != '_';
}

bool starts_with_icase(std::string_view s, std::size_t pos,
                       std::string_view prefix) noexcept {
  if (pos + prefix.size() > s.size())
    return false;
  for (std::size_t i = 0; i < prefix.size(); ++i) {
    const auto a = static_cast<unsigned char>(s[pos + i]);
    const auto b = static_cast<unsigned char>(prefix[i]);
    const unsigned char la = (a >= 'A' && a <= 'Z') ? (a + 32) : a;
    const unsigned char lb = (b >= 'A' && b <= 'Z') ? (b + 32) : b;
    if (la != lb)
      return false;
  }
  return true;
}

std::size_t scan_while(std::string_view s, std::size_t pos,
                       bool (*pred)(unsigned char) noexcept) noexcept {
  while (pos < s.size() && pred(static_cast<unsigned char>(s[pos])))
    ++pos;
  return pos;
}

enum class CharClass : unsigned char {
  Token,
  Alnum,
  AlnumUnderscore,
  Hex,
  Base64Url,
  AwsUpperAlnum,
};

constexpr bool match_class(CharClass cls, unsigned char c) noexcept {
  switch (cls) {
  case CharClass::Token:
    return is_token_char(c);
  case CharClass::Alnum:
    return is_ascii_alnum(c);
  case CharClass::AlnumUnderscore:
    return is_ascii_alnum(c) || c == '_';
  case CharClass::Hex:
    return is_ascii_hex(c);
  case CharClass::Base64Url:
    return is_b64url_char(c);
  case CharClass::AwsUpperAlnum:
    return is_aws_alnum(c);
  }
  return false;
}

struct PrefixRule {
  std::string_view prefix;
  std::string_view kind;
  CharClass body;
  std::size_t min_len;
  std::size_t exact_len; // 0 means unbounded (>= min_len)
  bool icase;
};

// Ordered longest/most-specific prefix first within shared first letters.
constexpr std::array<PrefixRule, 37> kPrefixRules{{
    // OpenAI / Anthropic / OpenRouter / DeepSeek / compatible sk- tokens
    {"sk-proj-", "openai_key", CharClass::Token, 8, 0, true},
    {"sk-svcacct-", "openai_key", CharClass::Token, 8, 0, true},
    {"sk-ant-", "anthropic_key", CharClass::Token, 8, 0, true},
    {"sk-or-v1-", "openrouter_key", CharClass::Token, 8, 0, true},
    {"sk-or-", "openrouter_key", CharClass::Token, 8, 0, true},
    {"sk_live_", "stripe_key", CharClass::Alnum, 16, 0, false},
    {"sk-", "api_sk_key", CharClass::Token, 8, 0, true},
    // Stripe / webhook secrets
    {"rk_live_", "stripe_restricted_key", CharClass::Alnum, 16, 0, false},
    {"pk_live_", "stripe_publishable_key", CharClass::Alnum, 16, 0, false},
    {"whsec_", "webhook_secret", CharClass::AlnumUnderscore, 16, 0, false},
    // GitHub tokens (case-insensitive to match legacy Makorin contract)
    {"github_pat_", "github_pat", CharClass::Token, 8, 0, true},
    {"ghp_", "github_token", CharClass::Token, 8, 0, true},
    {"gho_", "github_token", CharClass::Token, 8, 0, true},
    {"ghu_", "github_token", CharClass::Token, 8, 0, true},
    {"ghs_", "github_token", CharClass::Token, 8, 0, true},
    {"ghr_", "github_token", CharClass::Token, 8, 0, true},
    // GitLab tokens
    {"glpat-", "gitlab_pat", CharClass::Token, 16, 0, false},
    {"glrt-", "gitlab_runner_token", CharClass::Token, 16, 0, false},
    {"gldt-", "gitlab_deploy_token", CharClass::Token, 16, 0, false},
    // AWS access key IDs (AKIA/ASIA/ABIA/ACCA/AIDA/AROA/AIPA + 16 chars)
    {"AKIA", "aws_access_key", CharClass::AwsUpperAlnum, 16, 16, false},
    {"ASIA", "aws_session_key", CharClass::AwsUpperAlnum, 16, 16, false},
    {"ABIA", "aws_sts_key", CharClass::AwsUpperAlnum, 16, 16, false},
    {"ACCA", "aws_context_key", CharClass::AwsUpperAlnum, 16, 16, false},
    // Google API & OAuth
    {"AIza", "google_api_key", CharClass::Base64Url, 35, 35, false},
    {"ya29.", "google_oauth", CharClass::Token, 20, 0, false},
    // Slack tokens
    {"xoxb-", "slack_token", CharClass::Token, 12, 0, false},
    {"xoxp-", "slack_token", CharClass::Token, 12, 0, false},
    {"xoxa-", "slack_token", CharClass::Token, 12, 0, false},
    {"xoxr-", "slack_token", CharClass::Token, 12, 0, false},
    {"xoxs-", "slack_token", CharClass::Token, 12, 0, false},
    {"xapp-", "slack_app_token", CharClass::Token, 12, 0, false},
    // Package registries & ML/cloud APIs
    {"hf_", "huggingface_token", CharClass::Alnum, 20, 0, false},
    {"npm_", "npm_token", CharClass::Alnum, 20, 0, false},
    {"pypi-", "pypi_token", CharClass::Token, 20, 0, false},
    {"pplx-", "perplexity_key", CharClass::Alnum, 20, 0, false},
    {"dapi", "databricks_token", CharClass::Hex, 32, 32, false},
    {"hvs.", "vault_token", CharClass::Token, 20, 0, false},
}};

constexpr std::array<PrefixRule, 12> kExtraPrefixRules{{
    {"dop_v1_", "digitalocean_token", CharClass::Hex, 64, 64, false},
    {"doo_v1_", "digitalocean_token", CharClass::Hex, 64, 64, false},
    {"dor_v1_", "digitalocean_token", CharClass::Hex, 64, 64, false},
    {"lin_api_", "linear_key", CharClass::Alnum, 20, 0, false},
    {"gsk_", "groq_key", CharClass::Alnum, 20, 0, false},
    {"r8_", "replicate_key", CharClass::Alnum, 20, 0, false},
    {"sbp_", "supabase_token", CharClass::Alnum, 20, 0, false},
    {"vercel_", "vercel_token", CharClass::AlnumUnderscore, 20, 0, false},
    {"key-", "mailgun_key", CharClass::Hex, 32, 32, false},
    {"SK", "twilio_key", CharClass::Hex, 32, 32, false},
    {"xai-", "xai_key", CharClass::Alnum, 20, 0, false},
    {"GOCSPX-", "google_client_secret", CharClass::Base64Url, 20, 0, false},
}};

bool try_prefix_rule(std::string_view s, std::size_t pos,
                     const PrefixRule &rule, SecretSpan &out) noexcept {
  if (!is_word_boundary_before(s, pos))
    return false;
  const bool prefix_match = rule.icase
                                ? starts_with_icase(s, pos, rule.prefix)
                                : s.substr(pos).starts_with(rule.prefix);
  if (!prefix_match)
    return false;
  std::size_t cur = pos + rule.prefix.size();
  while (cur < s.size() &&
         match_class(rule.body, static_cast<unsigned char>(s[cur])))
    ++cur;
  const std::size_t body_len = cur - (pos + rule.prefix.size());
  if (body_len < rule.min_len)
    return false;
  if (rule.exact_len != 0) {
    if (body_len != rule.exact_len || !is_strict_boundary_after(s, cur))
      return false;
  }
  out = {pos, cur, rule.kind};
  return true;
}

// PEM private key block: -----BEGIN [... ]PRIVATE KEY----- ... END (or body).
bool try_pem_block(std::string_view s, std::size_t pos,
                   bool &end_search_exhausted, SecretSpan &out) noexcept {
  static constexpr std::string_view kBegin = "-----BEGIN ";
  static constexpr std::string_view kPrivSuffix = "PRIVATE KEY-----";
  if (!s.substr(pos).starts_with(kBegin))
    return false;
  const auto header_end = s.find("-----", pos + kBegin.size());
  if (header_end == std::string_view::npos || header_end - pos > 64)
    return false;
  const std::size_t header_close = header_end + 5;
  const std::string_view header = s.substr(pos, header_close - pos);
  if (!header.ends_with(kPrivSuffix))
    return false;

  if (!end_search_exhausted) {
    std::size_t search_from = header_close;
    while (true) {
      const auto end_marker = s.find("-----END ", search_from);
      if (end_marker == std::string_view::npos) {
        // Memoize absence so truncated PEM headers cannot trigger O(N^2) scans.
        end_search_exhausted = true;
        break;
      }
      const auto end_close = s.find("-----", end_marker + 9);
      if (end_close == std::string_view::npos) {
        end_search_exhausted = true;
        break;
      }
      const std::string_view footer =
          s.substr(end_marker, end_close + 5 - end_marker);
      if (end_close - end_marker <= 64 && footer.ends_with(kPrivSuffix)) {
        out = {pos, end_close + 5, "pem_private_key"};
        return true;
      }
      search_from = end_marker + 9;
    }
  }
  // Truncated PEM without END marker: redact header plus contiguous key lines.
  std::size_t cur = header_close;
  while (cur < s.size()) {
    const auto c = static_cast<unsigned char>(s[cur]);
    if (is_b64_char(c) || c == '\r' || c == '\n' || c == ' ' || c == '\t' ||
        c == ':' || c == ',')
      ++cur;
    else if (c == '\\' && cur + 1 < s.size() &&
             (s[cur + 1] == 'n' || s[cur + 1] == 'r' || s[cur + 1] == 't'))
      cur += 2; // Tool results are redacted after JSON escaping.
    else
      break;
  }
  out = {pos, cur, "pem_private_key"};
  return true;
}

// JWT: eyJ<b64url>=8 . eyJ<b64url>=8 . <b64url>=8
bool try_jwt(std::string_view s, std::size_t pos, SecretSpan &out) noexcept {
  if (!is_strict_boundary_before(s, pos) || !s.substr(pos).starts_with("eyJ"))
    return false;
  const std::size_t d1 = scan_while(s, pos, is_b64url_char);
  if (d1 - pos < 10 || d1 >= s.size() || s[d1] != '.')
    return false;
  if (!s.substr(d1 + 1).starts_with("eyJ"))
    return false;
  const std::size_t d2 = scan_while(s, d1 + 1, is_b64url_char);
  if (d2 - (d1 + 1) < 10 || d2 >= s.size() || s[d2] != '.')
    return false;
  const std::size_t end = scan_while(s, d2 + 1, is_b64url_char);
  if (end - (d2 + 1) < 8 || !is_strict_boundary_after(s, end))
    return false;
  out = {pos, end, "jwt"};
  return true;
}

// SendGrid: SG.<22 b64url>.<43 b64url>
bool try_sendgrid(std::string_view s, std::size_t pos,
                  SecretSpan &out) noexcept {
  if (!is_strict_boundary_before(s, pos) || !s.substr(pos).starts_with("SG."))
    return false;
  const std::size_t d1 = scan_while(s, pos + 3, is_b64url_char);
  if (d1 - (pos + 3) < 16 || d1 >= s.size() || s[d1] != '.')
    return false;
  const std::size_t end = scan_while(s, d1 + 1, is_b64url_char);
  if (end - (d1 + 1) < 32 || !is_strict_boundary_after(s, end))
    return false;
  out = {pos, end, "sendgrid_key"};
  return true;
}

// HTTP Authorization header: Bearer <token> or Basic <base64>.
bool try_http_auth(std::string_view s, std::size_t pos,
                   SecretSpan &out) noexcept {
  if (!is_word_boundary_before(s, pos))
    return false;
  std::size_t prefix_len = 0;
  std::string_view kind;
  bool basic = false;
  if (starts_with_icase(s, pos, "Bearer")) {
    prefix_len = 6;
    kind = "bearer_token";
  } else if (starts_with_icase(s, pos, "Basic")) {
    prefix_len = 5;
    kind = "basic_auth";
    basic = true;
  } else {
    return false;
  }
  std::size_t cur = pos + prefix_len;
  if (cur >= s.size() || (s[cur] != ' ' && s[cur] != '\t'))
    return false;
  while (cur < s.size() && (s[cur] == ' ' || s[cur] == '\t'))
    ++cur;
  const std::size_t val_start = cur;
  cur = scan_while(s, cur, basic ? is_b64_char : is_token_char);
  if (cur - val_start < 8)
    return false;
  if (basic) {
    // Avoid false positives on ordinary English ("Basic configuration").
    // Require either base64 padding, digits/symbols, or >= 12 continuous chars
    // with mixed case.
    bool has_digit_or_sym = false, has_upper = false, has_lower = false;
    for (std::size_t k = val_start; k < cur; ++k) {
      const auto c = static_cast<unsigned char>(s[k]);
      if (is_ascii_digit(c) || c == '+' || c == '/' || c == '=')
        has_digit_or_sym = true;
      else if (c >= 'A' && c <= 'Z')
        has_upper = true;
      else if (c >= 'a' && c <= 'z')
        has_lower = true;
    }
    if (!has_digit_or_sym && !(cur - val_start >= 12 && has_upper && has_lower))
      return false;
  }
  out = {pos, cur, kind};
  return true;
}

// URL embedded password: scheme://user:password@host (redacts password only).
bool try_url_password(std::string_view s, std::size_t pos,
                      SecretSpan &out) noexcept {
  if (pos < 2 || !s.substr(pos).starts_with("://"))
    return false;
  // Verify valid scheme before "://".
  std::size_t sc = pos;
  while (sc > 0 && pos - sc < 16) {
    const auto c = static_cast<unsigned char>(s[sc - 1]);
    if (is_ascii_alnum(c) || c == '+' || c == '-' || c == '.')
      --sc;
    else
      break;
  }
  if (sc == pos || !std::isalpha(static_cast<unsigned char>(s[sc])))
    return false;

  const std::size_t auth_start = pos + 3;
  const std::size_t limit = std::min(s.size(), auth_start + 512);
  std::size_t colon = std::string_view::npos;
  std::size_t at = std::string_view::npos;
  for (std::size_t k = auth_start; k < limit; ++k) {
    const auto c = static_cast<unsigned char>(s[k]);
    if (c <= 0x20 || c == '/' || c == '?' || c == '#' || c == '"' ||
        c == '\'' || c == '<' || c == '>' || c == ')' || c == ']')
      break;
    if (c == ':' && colon == std::string_view::npos)
      colon = k;
    else if (c == '@')
      at = k;
  }
  if (colon == std::string_view::npos || at == std::string_view::npos ||
      colon == auth_start || at <= colon + 1)
    return false;
  const std::string_view pass = s.substr(colon + 1, at - (colon + 1));
  // Ignore already-redacted placeholders.
  if (pass == "[redacted]")
    return false;
  out = {colon + 1, at, "url_password"};
  return true;
}

// Connection-string password parameters: Password=<secret>; or pwd=<secret>;
bool try_dsn_password(std::string_view s, std::size_t pos,
                      SecretSpan &out) noexcept {
  // Environment names such as DB_PASSWORD, PGPASSWORD, and db_password have a
  // prefix.
  const auto prev = pos > 0 ? static_cast<unsigned char>(s[pos - 1]) : 0;
  const bool env_name = pos > 0 && starts_with_icase(s, pos, "password=") &&
                        (prev == '_' || (prev >= 'A' && prev <= 'Z') ||
                         (prev >= 'a' && prev <= 'z'));
  if (!env_name && !is_strict_boundary_before(s, pos))
    return false;
  std::size_t key_len = 0;
  if (starts_with_icase(s, pos, "Password="))
    key_len = 9;
  else if (starts_with_icase(s, pos, "Pwd="))
    key_len = 4;
  else
    return false;
  std::size_t val_start = pos + key_len;
  std::size_t cur = val_start;
  auto scan_unquoted = [&]() noexcept {
    cur = val_start;
    while (cur < s.size()) {
      const auto c = static_cast<unsigned char>(s[cur]);
      if (c <= 0x20 || c == ';' || c == '"' || c == '\'' || c == '&')
        break;
      ++cur;
    }
  };
  if (val_start < s.size() && (s[val_start] == '"' || s[val_start] == '\'')) {
    const char quote = s[val_start];
    val_start += 1;
    cur = val_start;
    constexpr std::size_t kMaxQuotedPasswordBytes = 512;
    const std::size_t limit =
        std::min(s.size(), val_start + kMaxQuotedPasswordBytes);
    bool closed = false;
    while (cur < limit) {
      const char ch = s[cur];
      if (ch == '\r' || ch == '\n')
        break;
      if (ch == '\\' && cur + 1 < limit) {
        const char next = s[cur + 1];
        if (next == '\r' || next == '\n')
          break;
        cur += 2;
        continue;
      }
      if (ch == quote) {
        closed = true;
        break;
      }
      ++cur;
    }
    if (!closed)
      scan_unquoted();
  } else {
    scan_unquoted();
  }
  if (cur - val_start < 8)
    return false;
  const std::string_view val = s.substr(val_start, cur - val_start);
  if (val == "[redacted]" || val.starts_with("$") || val.starts_with("{"))
    return false;
  out = {val_start, cur, "dsn_password"};
  return true;
}

// Telegram bot token: <8-10 digits>:<35 base64url chars>
bool try_telegram_token(std::string_view s, std::size_t pos,
                        SecretSpan &out) noexcept {
  if (!is_strict_boundary_before(s, pos))
    return false;
  const std::size_t d_end = scan_while(s, pos, is_ascii_digit);
  const std::size_t d_len = d_end - pos;
  if (d_len < 8 || d_len > 10 || d_end >= s.size() || s[d_end] != ':')
    return false;
  const std::size_t body_start = d_end + 1;
  if (body_start + 35 > s.size() || s[body_start] != 'A' ||
      s[body_start + 1] != 'A')
    return false;
  const std::size_t end = scan_while(s, body_start, is_b64url_char);
  if (end - body_start != 35 || !is_strict_boundary_after(s, end))
    return false;
  out = {pos, end, "telegram_bot_token"};
  return true;
}

} // namespace

std::vector<SecretSpan> scan_secrets(std::string_view text) {
  std::vector<SecretSpan> spans;
  bool pem_end_exhausted = false;

  for (std::size_t i = 0; i < text.size();) {
    const auto c = static_cast<unsigned char>(text[i]);
    SecretSpan hit{};
    bool matched = false;

    // Fast dispatch on trigger byte keeps plain text scanning linear and hot.
    switch (c) {
    case '-':
      matched = try_pem_block(text, i, pem_end_exhausted, hit);
      break;
    case ':':
      matched = try_url_password(text, i, hit);
      break;
    case 'b':
    case 'B':
      matched = try_http_auth(text, i, hit);
      break;
    case 'e':
      matched = try_jwt(text, i, hit);
      break;
    case 'S':
      matched = try_sendgrid(text, i, hit);
      if (!matched)
        matched = try_prefix_rule(text, i, kExtraPrefixRules[9], hit);
      if (!matched) {
        // Case-insensitive sk- rules when uppercase 'S'.
        for (std::size_t r = 0; r < 7 && !matched; ++r)
          if (kPrefixRules[r].icase)
            matched = try_prefix_rule(text, i, kPrefixRules[r], hit);
      }
      break;
    case 'p':
    case 'P':
      matched = try_dsn_password(text, i, hit);
      if (!matched) {
        for (const auto &rule : kPrefixRules) {
          if (rule.prefix[0] == 'p') {
            if (try_prefix_rule(text, i, rule, hit)) {
              matched = true;
              break;
            }
          }
        }
      }
      break;
    case '0':
    case '1':
    case '2':
    case '3':
    case '4':
    case '5':
    case '6':
    case '7':
    case '8':
    case '9':
      matched = try_telegram_token(text, i, hit);
      break;
    case 's':
    case 'r':
    case 'w':
    case 'g':
    case 'G':
    case 'A':
    case 'y':
    case 'x':
    case 'h':
    case 'n':
    case 'd':
    case 'l':
    case 'v':
    case 'k': {
      const unsigned char lc = (c >= 'A' && c <= 'Z') ? (c + 32) : c;
      for (const auto &rule : kPrefixRules) {
        const auto rc = static_cast<unsigned char>(rule.prefix[0]);
        if (rc == c || (rule.icase && rc == lc)) {
          if (try_prefix_rule(text, i, rule, hit)) {
            matched = true;
            break;
          }
        }
      }
      if (!matched) {
        for (const auto &rule : kExtraPrefixRules) {
          const auto rc = static_cast<unsigned char>(rule.prefix[0]);
          if (rc == c || (rule.icase && rc == lc)) {
            if (try_prefix_rule(text, i, rule, hit)) {
              matched = true;
              break;
            }
          }
        }
      }
      break;
    }
    default:
      break;
    }

    if (matched) {
      spans.push_back(hit);
      i = std::max(hit.end, i + 1);
    } else {
      ++i;
    }
  }
  return spans;
}

std::string redact_secrets(std::string_view text) {
  auto spans = scan_secrets(text);
  if (spans.empty())
    return std::string(text);

  std::string out;
  out.reserve(text.size());
  std::size_t cursor = 0;
  for (const auto &span : spans) {
    if (span.start < cursor)
      continue;
    out.append(text.substr(cursor, span.start - cursor));
    out.append("[redacted]");
    cursor = span.end;
  }
  out.append(text.substr(cursor));
  return out;
}

} // namespace mk
