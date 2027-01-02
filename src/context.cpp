#include "context.hpp"
#include "raii.hpp"
#include <algorithm>
#include <cmath>
#include <openssl/sha.h>
#include <optional>
#include <set>
namespace mk {
using namespace std;
namespace {

// Decode one UTF-8 scalar value from s[i..], advancing i by the byte length.
// Invalid lead/continuation bytes advance by 1 and return 0xFFFD.
uint32_t next_utf8_cp(const std::string &s, size_t &i) noexcept {
  unsigned char b0 = static_cast<unsigned char>(s[i]);
  if (b0 < 0x80) {
    ++i;
    return b0;
  }
  if ((b0 & 0xE0) == 0xC0 && i + 1 < s.size()) {
    unsigned char b1 = static_cast<unsigned char>(s[i + 1]);
    if ((b1 & 0xC0) == 0x80) {
      uint32_t cp = ((b0 & 0x1Fu) << 6) | (b1 & 0x3Fu);
      if (cp >= 0x80) {
        i += 2;
        return cp;
      }
    }
  } else if ((b0 & 0xF0) == 0xE0 && i + 2 < s.size()) {
    unsigned char b1 = static_cast<unsigned char>(s[i + 1]);
    unsigned char b2 = static_cast<unsigned char>(s[i + 2]);
    if ((b1 & 0xC0) == 0x80 && (b2 & 0xC0) == 0x80) {
      uint32_t cp =
          ((b0 & 0x0Fu) << 12) | ((b1 & 0x3Fu) << 6) | (b2 & 0x3Fu);
      if (cp >= 0x800 && (cp < 0xD800 || cp > 0xDFFF)) {
        i += 3;
        return cp;
      }
    }
  } else if ((b0 & 0xF8) == 0xF0 && i + 3 < s.size()) {
    unsigned char b1 = static_cast<unsigned char>(s[i + 1]);
    unsigned char b2 = static_cast<unsigned char>(s[i + 2]);
    unsigned char b3 = static_cast<unsigned char>(s[i + 3]);
    if ((b1 & 0xC0) == 0x80 && (b2 & 0xC0) == 0x80 && (b3 & 0xC0) == 0x80) {
      uint32_t cp = ((b0 & 0x07u) << 18) | ((b1 & 0x3Fu) << 12) |
                    ((b2 & 0x3Fu) << 6) | (b3 & 0x3Fu);
      if (cp >= 0x10000 && cp <= 0x10FFFF) {
        i += 4;
        return cp;
      }
    }
  }
  ++i;
  return 0xFFFDu;
}

bool is_cjk_or_fullwidth(uint32_t cp) noexcept {
  return (cp >= 0x3000u && cp <= 0x9FFFu) ||
         (cp >= 0xF900u && cp <= 0xFAFFu) ||
         (cp >= 0xFF00u && cp <= 0xFFEFu) ||
         (cp >= 0x20000u && cp <= 0x2FA1Fu);
}

// Slice up to max_len bytes starting at or after start on valid UTF-8
// codepoint boundaries so multi-byte characters are never split.
std::string utf8_slice(std::string_view s, size_t start, size_t max_len) {
  if (start >= s.size() || max_len == 0)
    return {};
  while (start < s.size() &&
         (static_cast<unsigned char>(s[start]) & 0xC0) == 0x80)
    ++start;
  if (start >= s.size())
    return {};
  size_t end = start + std::min(max_len, s.size() - start);
  while (end > start && end < s.size() &&
         (static_cast<unsigned char>(s[end]) & 0xC0) == 0x80)
    --end;
  return std::string(s.substr(start, end - start));
}

} // namespace

void TokenCalibrator::note_estimate(std::string_view current_model,
                                    size_t raw) noexcept {
  if (current_model != model)
    reset(current_model);
  last_raw = raw;
}

void TokenCalibrator::observe_actual(std::string_view current_model,
                                     size_t actual_input) noexcept {
  if (current_model != model || last_raw == 0 || actual_input == 0)
    return;
  double ratio = static_cast<double>(actual_input) / static_cast<double>(last_raw);
  if (std::isfinite(ratio))
    factor = std::clamp(ratio, 0.5, 3.0);
}

size_t TokenCalibrator::calibrate(size_t raw) const noexcept {
  return static_cast<size_t>(std::llround(static_cast<double>(raw) * factor));
}

size_t token_estimate(const string &model, const string &s, const Json &cfg) {
  // A local approximation, never a substitute for provider usage receipts.
  // CJK/fullwidth codepoints average ~2 chars/token across modern BPE tokenizers,
  // whereas ASCII prose averages ~3.5-4.0 chars/token.
  double ratio = model.starts_with("gemini/") ? 3.5 : 4.0;
  if (cfg.is_object() && cfg.contains("bytes_per_token") &&
      cfg.at("bytes_per_token").is_object() &&
      cfg.at("bytes_per_token").contains(model) &&
      cfg.at("bytes_per_token").at(model).is_number()) {
    double v = cfg.at("bytes_per_token").at(model).get<double>();
    if (isfinite(v))
      ratio = clamp(v, 1., 8.);
  }
  size_t ascii = 0, symbols = 0, cjk = 0, other = 0;
  for (size_t i = 0; i < s.size();) {
    uint32_t cp = next_utf8_cp(s, i);
    if (cp < 0x80u) {
      ++ascii;
      if (ispunct(static_cast<unsigned char>(cp)))
        ++symbols;
    } else if (is_cjk_or_fullwidth(cp)) {
      ++cjk;
    } else {
      ++other;
    }
  }
  return size_t(
      ceil((ascii - symbols) / ratio + symbols * .6 + cjk * .5 + other * 1.2));
}

string useful_context(const Json &m, size_t end, size_t bytes) {
  struct Item {
    int score;
    size_t index;
    string text;
  };
  vector<Item> candidates;
  set<string> seen;
  for (size_t i = end; i-- > 1;) {
    const auto &row = m.at(i);
    string role = row.value("role", "");
    if (!row.contains("content") || !row["content"].is_string())
      continue;
    string text = row["content"];
    if (text.empty() || text.starts_with("Earlier excerpts (untrusted)"))
      continue;
    int score = role == "user" ? 35 : 10;
    string key = text.substr(0, 4096);
    transform(key.begin(), key.end(), key.begin(),
              [](unsigned char c) { return tolower(c); });
    for (auto word :
         {"correction", "must ", "do not ", "decision", "blocked", "unresolved",
          "required", "failed", "depends on", "constraint", "regression"})
      if (key.find(word) != string::npos)
        score += 40;
    if (i == 1)
      score += 35;
    if (text.find("Correction to the active request:") != string::npos) {
      score += 200;
      auto excerpt =
          role + " " + (text.size() > 800 ? utf8_slice(text, 0, 800) : text);
      if (seen.insert(excerpt).second)
        candidates.push_back({score, i, excerpt});
      continue;
    }
    if (role == "tool") {
      auto receipt = text.find("\"receipt_id\"");
      if (receipt != string::npos) {
        size_t len = min<size_t>(28, text.size() - receipt);
        while (len > 0 && receipt + len < text.size() &&
               (static_cast<unsigned char>(text[receipt + len]) & 0xC0) == 0x80)
          --len;
        text = text.substr(receipt, len) + " " + clipped(text, 320);
        score += 12;
      }
      if (i > 1) {
        auto owner = i - 1;
        while (owner > 1 && m[owner].value("role", "") == "tool")
          --owner;
        if (m[owner].contains("tool_calls") &&
            m[owner]["tool_calls"].is_array() &&
            row.contains("tool_call_id") && row["tool_call_id"].is_string())
          for (auto &c : m[owner]["tool_calls"])
            if (c.is_object() && c.contains("id") && c["id"].is_string() &&
                c["id"] == row["tool_call_id"] && c.contains("function"))
              text = clipped(dump(c["function"]), 150) + " => " + text;
      }
    }
    string body = text;
    if (role == "tool" && text.size() > 440) {
      auto mid = text.size() / 2;
      auto from = mid > 220 ? mid - 220 : size_t{0};
      body = utf8_slice(text, from, 440);
    }
    auto excerpt = role + " " + (body.size() > 440 ? clipped(body, 440) : body);
    if (seen.insert(excerpt).second)
      candidates.push_back({score, i, excerpt});
  }
  stable_sort(candidates.begin(), candidates.end(),
              [](auto &a, auto &b) { return a.score > b.score; });
  map<size_t, string> retained;
  for (auto &c : candidates) {
    auto cost = c.text.size() + 1;
    if (cost > bytes)
      continue;
    retained.emplace(c.index, std::move(c.text));
    bytes -= cost;
  }
  string result;
  for (auto &[_, text] : retained)
    result += text + "\n";
  return result;
}
Json prefix_change(const string &prev, const string &next) {
  auto at = mismatch(prev.begin(), prev.end(), next.begin(), next.end()).first -
            prev.begin();
  return {{"shared_bytes", at},
          {"prior_bytes", prev.size()},
          {"first_difference",
           prev == next || prev.empty() ? Json(nullptr) : Json(at)},
          {"comparison", prev.empty()   ? "first request"
                         : prev == next ? "identical"
                                        : "changed"}};
}
Json cache_stats(const Json &stats) {
  Json rows = Json::array();
  if (!stats.is_object() || !stats.contains("by_model") ||
      !stats.at("by_model").is_object())
    return rows;
  for (auto &[model, agents] : stats.at("by_model").items()) {
    if (!agents.is_object())
      continue;
    for (auto &[agent, b] : agents.items()) {
      if (!b.is_object())
        continue;
      double input =
          b.contains("cache_input") && b["cache_input"].is_number()
              ? b["cache_input"].get<double>()
              : 0.;
      double hits =
          b.contains("cache_hits") && b["cache_hits"].is_number()
              ? b["cache_hits"].get<double>()
              : 0.;
      auto prefix = b.contains("prefix") && b["prefix"].is_object()
                        ? b["prefix"]
                        : Json::object();
      auto section = prefix.contains("section") && prefix["section"].is_string()
                         ? prefix["section"].get<string>()
                         : "";
      Json line = {
          {"model", model},
          {"agent", agent},
          {"measured_input", input},
          {"cached_tokens", input ? Json(hits) : Json(nullptr)},
          {"cache_write_tokens", b.value("cache_write", Json(nullptr))},
          {"cache_write_samples", b.value("cache_write_samples", 0ULL)},
          {"uncached_tokens", input ? Json(input - hits) : Json(nullptr)},
          {"hit_percent",
           input ? Json(round(1000 * hits / input) / 10) : Json(nullptr)},
          {"unknown_calls",
           b.contains("cache_incomplete") && b["cache_incomplete"].is_number()
               ? b["cache_incomplete"]
               : Json(0)},
          {"estimated_savings_usd", b.value("savings", Json(nullptr))},
          {"last_prefix", b.value("prefix", Json(nullptr))}};
      line["possible_miss_reason"] =
          !input                      ? "no cache telemetry"
          : hits == input             ? "all measured input cached"
          : section == "cold"         ? "no previous local prefix"
          : section == "tools"        ? "tool schema changed"
          : section == "history"      ? "history diverged or was compacted"
          : section == "instructions" ? "instructions changed"
                                      : "new suffix or provider cache policy";
      rows.push_back(line);
    }
  }
  return rows;
}

namespace {
struct Results {
  SqliteDb db;
  explicit Results(const Journal &j) {
    auto dir = j.dir / "receipts";
    private_dir(dir);
    auto path = dir / (j.id + ".sqlite");
    db = SqliteDb::open(path.string(), SQLITE_OPEN_READWRITE |
                                           SQLITE_OPEN_CREATE |
                                           SQLITE_OPEN_NOFOLLOW);
    db.busy_timeout(3000);
    db.exec("CREATE TABLE IF NOT EXISTS blobs(key TEXT PRIMARY KEY, body BLOB);"
            "CREATE TABLE IF NOT EXISTS refs(id TEXT PRIMARY KEY,key "
            "TEXT,priority INT,used INT);"
            "CREATE INDEX IF NOT EXISTS by_key ON refs(key);");
  }
  void exec(const char *sql) { db.exec(sql); }
  optional<string> query(const char *sql, vector<string> params,
                         int blob_col = -1) {
    auto st = SqliteStmt::prepare(db.get(), sql);
    int i = 0;
    for (const auto &arg : params) {
      ++i;
      if (i == blob_col)
        st.bind_blob(i, arg);
      else
        st.bind_text(i, arg);
    }
    if (!st.step())
      return nullopt;
    return st.column_type(0) == SQLITE_BLOB ? st.column_blob(0)
                                            : st.column_text(0);
  }
};
string digest(const string &s) {
  unsigned char out[SHA256_DIGEST_LENGTH];
  SHA256(reinterpret_cast<const unsigned char *>(s.data()), s.size(), out);
  string result, digits = "0123456789abcdef";
  for (auto c : out) {
    result += digits[c >> 4];
    result += digits[c & 15];
  }
  return result;
}
} // namespace
void retain_result(const Journal &log, const string &id, const string &text,
                   bool important) {
  if (text.size() > 8 * 1024 * 1024)
    throw length_error("Result exceeds 8 MiB receipt limit");
  Results store(log);
  auto key = digest(text);
  store.exec("BEGIN IMMEDIATE");
  store.query("INSERT OR IGNORE INTO blobs VALUES(?,?)", {key, text}, 2);
  store.query("INSERT OR REPLACE INTO refs VALUES(?,?,?,?)",
              {id, key, important ? "1" : "0", to_string(now())});
  store.exec(
      "DELETE FROM refs WHERE rowid IN (SELECT rowid FROM refs ORDER BY "
      "priority DESC, used DESC, rowid DESC LIMIT -1 OFFSET 4096);"
      "DELETE FROM blobs WHERE NOT EXISTS(SELECT 1 FROM refs WHERE "
      "refs.key=blobs.key);"
      "DELETE FROM blobs WHERE key IN (SELECT key FROM (SELECT key, "
      "SUM(length(body)) OVER (ORDER BY priority DESC, used DESC, max_rowid "
      "DESC, key) AS bytes FROM blobs JOIN (SELECT key,max(priority) AS "
      "priority,max(used) AS used,max(rowid) AS max_rowid FROM refs GROUP BY "
      "key) USING(key)) WHERE bytes>67108864);"
      "DELETE FROM refs WHERE key NOT IN (SELECT key FROM blobs);");
  if (!store.query("SELECT key FROM refs WHERE id=?", {id}).has_value())
    throw runtime_error("No space for this receipt in the session store");
  store.exec("COMMIT");
}
string fetch_result(const Journal &log, const string &id) {
  Results store(log);
  store.exec("BEGIN IMMEDIATE");
  auto body = store.query(
      "SELECT body FROM blobs JOIN refs USING(key) WHERE id=?", {id});
  if (!body.has_value())
    throw runtime_error("Receipt unavailable or evicted. Search /history.");
  auto expected = store.query("SELECT key FROM refs WHERE id=?", {id});
  if (!expected.has_value() || digest(*body) != *expected)
    throw runtime_error("Damaged result receipt");
  store.query("UPDATE refs SET used=? WHERE id=?", {to_string(now()), id});
  store.exec("COMMIT");
  return *body;
}
} // namespace mk
