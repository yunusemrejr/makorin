#include "terminal_text.hpp"
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <iomanip>
#include <initializer_list>
#include <optional>
#include <sstream>
#include <unicode/ubrk.h>
#include <unicode/uchar.h>
#include <unicode/utext.h>
#include <unicode/utf8.h>

namespace mk::term {
using namespace std;
using namespace std::string_literals;

namespace {

// Reuse one ICU break iterator and UText per thread so wrapping, cell width,
// and cursor motion avoid opening/closing ICU handles on every cluster.
struct GraphemeCache {
  enum class OpenStatus { Ok, OpenFailed, SetFailed };
  UText ut = UTEXT_INITIALIZER;
  UBreakIterator *it = nullptr;
  GraphemeCache() {
    UErrorCode error = U_ZERO_ERROR;
    it = ubrk_open(UBRK_CHARACTER, "", nullptr, 0, &error);
    if (U_FAILURE(error) || !it) {
      if (it) {
        ubrk_close(it);
        it = nullptr;
      }
    }
  }
  ~GraphemeCache() {
    if (it)
      ubrk_close(it);
    utext_close(&ut);
  }
  GraphemeCache(const GraphemeCache &) = delete;
  GraphemeCache &operator=(const GraphemeCache &) = delete;

  OpenStatus open(string_view s) {
    if (!it)
      return OpenStatus::OpenFailed;
    UErrorCode error = U_ZERO_ERROR;
    utext_openUTF8(&ut, s.data() ? s.data() : "",
                   static_cast<int64_t>(s.size()), &error);
    if (U_FAILURE(error))
      return OpenStatus::OpenFailed;
    ubrk_setUText(it, &ut, &error);
    return U_FAILURE(error) ? OpenStatus::SetFailed : OpenStatus::Ok;
  }

  void detach() noexcept {
    UErrorCode error = U_ZERO_ERROR;
    utext_openUTF8(&ut, "", 0, &error);
  }

  struct ScopedBind {
    GraphemeCache &cache;
    explicit ScopedBind(GraphemeCache &c) noexcept : cache(c) {}
    ~ScopedBind() noexcept { cache.detach(); }
    ScopedBind(const ScopedBind &) = delete;
    ScopedBind &operator=(const ScopedBind &) = delete;
  };
};

GraphemeCache &grapheme_cache() {
  thread_local GraphemeCache cache;
  return cache;
}

void advance_sgr_style(string &style, string_view code) {
  if (code == "\033[0m" || code == "\033[m")
    style.clear();
  else if (code.starts_with("\033[") && code.ends_with("m")) {
    if (style.size() + code.size() <= 128)
      style += code;
    else if (code.size() <= 128)
      style.assign(code);
    else
      style.clear();
  }
}

} // namespace

int detect_color_tier(bool color) {
  if (!color)
    return static_cast<int>(ColorTier::None);
  string ct = env("COLORTERM");
  if (ct.find("truecolor") != string::npos || ct.find("24bit") != string::npos)
    return static_cast<int>(ColorTier::TrueColor);
  string term = env("TERM");
  for (const char *tok : {"256color", "direct", "kitty", "ghostty", "alacritty",
                          "wezterm", "foot", "tmux"}) {
    if (term.find(tok) != string::npos)
      return static_cast<int>(ColorTier::Ansi256);
  }
  return static_cast<int>(ColorTier::Basic16);
}

string fg_seq(int tier, int code) {
  if (tier <= 0)
    return {};
  const char *tc = nullptr;
  int c256 = 252, c16 = 37;
  switch (code) {
  case T_TEAL:
  case 37:
  case 80:
    tc = "32;183;163";
    c256 = 37;
    c16 = 36;
    break;
  case T_TEAL_DEEP:
  case 30:
  case 36:
    tc = "22;126;126";
    c256 = 30;
    c16 = 36;
    break;
  case T_AMBER:
  case 215:
  case 222:
  case 173:
    tc = "255;176;76";
    c256 = 215;
    c16 = 33;
    break;
  case T_CREAM:
  case 254:
    tc = "241;240;235";
    c256 = 254;
    c16 = 37;
    break;
  case T_BODY:
  case 252:
  case 250:
    tc = "220;226;236";
    c256 = 252;
    c16 = 37;
    break;
  case T_MUTED:
  case 247:
  case 246:
    tc = "170;181;199";
    c256 = 249;
    c16 = 37;
    break;
  case T_SUBTLE:
  case 248:
  case 245:
  case 240:
    tc = "83;94;112";
    c256 = 240;
    c16 = 90;
    break;
  case T_OK:
  case 78:
  case 114:
    tc = "74;222;128";
    c256 = 78;
    c16 = 32;
    break;
  case T_WARN:
  case 214:
    tc = "251;191;36";
    c256 = 214;
    c16 = 33;
    break;
  case T_ERR:
  case 203:
  case 209:
    tc = "248;113;113";
    c256 = 203;
    c16 = 31;
    break;
  case T_INFO:
  case 81:
  case 111:
  case 117:
    tc = "103;232;249";
    c256 = 81;
    c16 = 96;
    break;
  case T_KEYCAP:
  case 152:
    tc = "184;230;223";
    c256 = 152;
    c16 = 97;
    break;
  default:
    return "\033[38;5;" + to_string(code) + "m";
  }
  if (tier >= static_cast<int>(ColorTier::TrueColor))
    return string("\033[38;2;") + tc + "m";
  if (tier == static_cast<int>(ColorTier::Ansi256))
    return "\033[38;5;" + to_string(c256) + "m";
  return "\033[" + to_string(c16) + "m";
}

string paint_tier(int tier, int code, const string &text) {
  if (tier <= 0 || text.empty())
    return text;
  return fg_seq(tier, code) + text + "\033[0m";
}

string fg_code(int tier, int code, bool bold) {
  if (tier <= 0)
    return {};
  return (bold ? "\033[1m"s : ""s) + fg_seq(tier, code);
}

string repeat_str(const string &unit, int n) {
  if (n <= 0)
    return {};
  string out;
  out.reserve(unit.size() * size_t(n));
  for (int i = 0; i < n; ++i)
    out += unit;
  return out;
}

string hairline_gauge(int tier, double used, double total, int width_cells) {
  if (total <= 0 || width_cells <= 0)
    return {};
  double ratio = clamp(used / total, 0.0, 1.0);
  int filled = clamp(int(round(ratio * width_cells)), 0, width_cells);
  int fill_tone = ratio >= 0.90 ? T_ERR : ratio >= 0.75 ? T_WARN : T_TEAL;
  string f = repeat_str("━", filled);
  string e = repeat_str("─", width_cells - filled);
  if (tier <= 0)
    return f + e;
  return paint_tier(tier, fill_tone, f) + paint_tier(tier, T_SUBTLE, e);
}

string sel_bg_seq(int tier) {
  if (tier >= static_cast<int>(ColorTier::TrueColor))
    return "\033[48;2;28;38;52m";
  if (tier == static_cast<int>(ColorTier::Ansi256))
    return "\033[48;5;236m";
  if (tier == static_cast<int>(ColorTier::Basic16))
    return "\033[7m";
  return {};
}

string decimal(double x, int digits) {
  ostringstream out;
  out << fixed << setprecision(digits) << x;
  return out.str();
}

string count_str(double x) {
  return x < 1000  ? to_string((long long)x)
         : x < 1e6 ? decimal(x / 1000) + "k"
                   : decimal(x / 1e6, 2) + "M";
}

string amount(const Json &s) {
  const bool unknown =
      s.value("unpriced", 0.) > 0 || s.value("unpriced_requests", 0.) > 0;
  const bool has_sub = s.value("subscription_calls", 0.) > 0;
  string v = s.contains("cost") ? "$" + decimal(s["cost"], 5) : "";
  if (s.contains("estimated_usd"))
    v += (v.empty() ? "" : " + "s) + "~$" + decimal(s["estimated_usd"], 5);
  if (v.empty()) {
    if (has_sub && !unknown)
      return "subscription";
    if (has_sub && unknown)
      return "$? + sub";
    return unknown || s.contains("rounds") ? "$?" : "$0";
  }
  if (has_sub)
    v += " + sub";
  if (unknown)
    v += " + ?";
  return v;
}

string number(const Json &s, string k) {
  string v = count_str(s.value(k, 0.));
  if (s.contains(k + "_unknown"))
    return s.contains(k) ? v + "+?" : "?";
  return v;
}

string quantity(const Json &s, const string &key, const string &noun) {
  return number(s, key) + " " + noun + (s.value(key, 0.) == 1 ? "" : "s");
}

string cache(const Json &s) {
  double covered = s.value("cache_input", 0.);
  if (covered <= 0)
    return "—";
  return decimal(100. * s.value("cache_hits", 0.) / covered, 0) + "%" +
         (s.contains("cache_incomplete") ? "*" : "");
}

string machine_line(const Json &r, int term_width, int tier) {
  string c = r.at("cpu_percent").is_number()
                 ? to_string(r.at("cpu_percent").get<int>()) + "%"
                 : "…";
  double used_mib = r.value("ram_used_mib", 0.);
  double total_mib = r.value("ram_total_mib", 0.);
  if (term_width < 60)
    return "CPU " + c + "  RAM " + decimal(used_mib / 1024) + "G  disk free " +
           decimal(r.value("disk_free_mib", 0.) / 1024, 0) + "G";
  string bar;
  if (tier > 0 && term_width >= 72 && total_mib > 0)
    bar = "  " + hairline_gauge(tier, used_mib, total_mib, 10);
  return "CPU " + c + "   RAM " + decimal(used_mib / 1024) + "/" +
         decimal(total_mib / 1024) + " GiB" + bar + "   disk " +
         decimal(r.value("disk_free_mib", 0.) / 1024) + " GiB free";
}

// ICU's UTF-8 UText reports native byte offsets, so cursor boundaries stay
// valid without converting the editor buffer to UTF-16.
size_t grapheme(string_view s, size_t i, bool forward) {
  if (s.empty())
    return 0;
  i = min(i, s.size());
  auto &cache = grapheme_cache();
  GraphemeCache::ScopedBind bind(cache);
  auto status = cache.open(s);
  if (status == GraphemeCache::OpenStatus::OpenFailed)
    return i;
  int32_t result =
      status == GraphemeCache::OpenStatus::SetFailed
          ? UBRK_DONE
          : (forward ? ubrk_following(cache.it, static_cast<int32_t>(i))
                     : ubrk_preceding(cache.it, static_cast<int32_t>(i)));
  return result == UBRK_DONE ? (forward ? s.size() : 0) : size_t(result);
}

size_t next_char(string_view s, size_t i) {
  if (i >= s.size())
    return s.size();
  unsigned char a = static_cast<unsigned char>(s[i]);
  if (a < 0x80 && a != '\r' && a != '\n') {
    if (i + 1 == s.size())
      return s.size();
    unsigned char b = static_cast<unsigned char>(s[i + 1]);
    if (b < 0x80 && b != '\r' && b != '\n')
      return i + 1;
  }
  return grapheme(s, i, true);
}

size_t prev_char(string_view s, size_t i) {
  if (i == 0)
    return 0;
  i = min(i, s.size());
  unsigned char a = static_cast<unsigned char>(s[i - 1]);
  if (a < 0x80 && a != '\r' && a != '\n') {
    if (i == 1)
      return 0;
    unsigned char b = static_cast<unsigned char>(s[i - 2]);
    if (b < 0x80 && b != '\r' && b != '\n')
      return i - 1;
  }
  return grapheme(s, i, false);
}

size_t prev_word(string_view s, size_t cursor) {
  cursor = min(cursor, s.size());
  while (cursor > 0) {
    size_t p = prev_char(s, cursor);
    if (cursor - p == 1 && (s[p] == ' ' || s[p] == '\t' || s[p] == '\n'))
      cursor = p;
    else
      break;
  }
  while (cursor > 0) {
    size_t p = prev_char(s, cursor);
    if (cursor - p == 1 && (s[p] == ' ' || s[p] == '\t' || s[p] == '\n'))
      break;
    cursor = p;
  }
  return cursor;
}

size_t next_word(string_view s, size_t cursor) {
  cursor = min(cursor, s.size());
  while (cursor < s.size()) {
    size_t n = next_char(s, cursor);
    if (n - cursor == 1 &&
        (s[cursor] == ' ' || s[cursor] == '\t' || s[cursor] == '\n'))
      cursor = n;
    else
      break;
  }
  while (cursor < s.size()) {
    size_t n = next_char(s, cursor);
    if (n - cursor == 1 &&
        (s[cursor] == ' ' || s[cursor] == '\t' || s[cursor] == '\n'))
      break;
    cursor = n;
  }
  return cursor;
}

// Accept a scalar only after every UTF-8 byte has arrived and been validated.
// An incomplete or invalid sequence is never inserted into the draft.
bool insert_byte(string &s, size_t &cursor, int c, string &pending,
                 bool &full) {
  unsigned char ch = static_cast<unsigned char>(c);
  if (ch < 0x80) {
    pending.clear();
    if (s.size() >= 65536) {
      full = true;
      return false;
    }
    s.insert(cursor++, 1, char(ch));
    return true;
  }
  if (ch >= 0xc2 && ch <= 0xf4)
    pending.assign(1, char(ch));
  else if (ch >= 0x80 && ch <= 0xbf && !pending.empty())
    pending += char(ch);
  else {
    pending.clear();
    return false;
  }
  auto lead = static_cast<unsigned char>(pending[0]);
  size_t need = lead < 0xe0 ? 2 : lead < 0xf0 ? 3 : 4;
  if (pending.size() < need)
    return false;
  int32_t offset = 0;
  UChar32 scalar;
  U8_NEXT(pending.data(), offset, static_cast<int32_t>(pending.size()), scalar);
  if (scalar < 0 || size_t(offset) != pending.size()) {
    pending.clear();
    return false;
  }
  if (s.size() + pending.size() > 65536) {
    pending.clear();
    full = true;
    return false;
  }
  s.insert(cursor, pending);
  cursor += pending.size();
  pending.clear();
  return true;
}

int cells(string_view text) {
  if (text.empty())
    return 0;
  bool ascii = true;
  int ascii_width = 0;
  for (unsigned char ch : text) {
    if (ch >= 0x80) {
      ascii = false;
      break;
    }
    if (ch >= 0x20 && ch < 0x7f)
      ++ascii_width;
  }
  if (ascii)
    return ascii_width;

  auto &cache = grapheme_cache();
  GraphemeCache::ScopedBind bind(cache);
  auto status = cache.open(text);
  if (status == GraphemeCache::OpenStatus::OpenFailed)
    return static_cast<int>(text.size());
  if (status == GraphemeCache::OpenStatus::SetFailed)
    return 0;
  int total = 0;
  int32_t start = ubrk_first(cache.it);
  while (start != UBRK_DONE) {
    int32_t end = ubrk_next(cache.it);
    if (end == UBRK_DONE)
      break;
    int32_t pos = start;
    int w = 0;
    bool prev_ext_picto = false;
    while (pos < end) {
      UChar32 cp = 0;
      U8_NEXT(text.data(), pos, end, cp);
      if (cp < 0) {
        w = max(w, 1);
        prev_ext_picto = false;
        continue;
      }
      if (cp == 0xFE0F && prev_ext_picto) {
        w = max(w, 2);
        continue;
      }
      auto cat = u_charType(cp);
      if (cat == U_NON_SPACING_MARK || cat == U_ENCLOSING_MARK ||
          cat == U_FORMAT_CHAR || cat == U_CONTROL_CHAR) {
        continue;
      }
      if (u_hasBinaryProperty(cp, UCHAR_EMOJI_PRESENTATION)) {
        w = max(w, 2);
      } else {
        auto ea = u_getIntPropertyValue(cp, UCHAR_EAST_ASIAN_WIDTH);
        if (ea == U_EA_WIDE || ea == U_EA_FULLWIDTH)
          w = max(w, 2);
        else
          w = max(w, 1);
      }
      prev_ext_picto = u_hasBinaryProperty(cp, UCHAR_EXTENDED_PICTOGRAPHIC);
    }
    total += w;
    start = end;
  }
  return total;
}

size_t skip_escape(string_view s, size_t i) {
  if (i >= s.size() || s[i] != '\033')
    return i;
  if (i + 1 >= s.size())
    return s.size();
  unsigned char next = static_cast<unsigned char>(s[i + 1]);
  if (next == '[') {
    size_t j = i + 2;
    while (j < s.size()) {
      unsigned char b = static_cast<unsigned char>(s[j]);
      if (b >= 0x40 && b <= 0x7E)
        return j + 1;
      if (!((b >= 0x30 && b <= 0x3F) || (b >= 0x20 && b <= 0x2F)))
        return j;
      ++j;
    }
    return s.size();
  }
  if (next == ']') {
    size_t j = i + 2;
    while (j < s.size()) {
      if (s[j] == '\007')
        return j + 1;
      if (s[j] == '\033' && j + 1 < s.size() && s[j + 1] == '\\')
        return j + 2;
      ++j;
    }
    return s.size();
  }
  return i + 2;
}

int visible_cells(string_view text) {
  int total = 0;
  size_t i = 0;
  while (i < text.size()) {
    if (text[i] == '\033') {
      size_t end = skip_escape(text, i);
      i = end > i ? end : i + 1;
      continue;
    }
    size_t next = text.find('\033', i);
    if (next == string_view::npos)
      next = text.size();
    total += cells(text.substr(i, next - i));
    i = next;
  }
  return total;
}

string fit(string value, int available) {
  if (available <= 0)
    return "";
  replace(value.begin(), value.end(), '\n', ' ');
  replace(value.begin(), value.end(), '\t', ' ');
  value = safe(value);
  if (cells(value) <= available)
    return value;
  size_t i = 0;
  int used = 0;
  while (i < value.size()) {
    auto j = next_char(value, i);
    used += cells(string_view(value).substr(i, j - i));
    if (used >= available)
      break;
    i = j;
  }
  return value.substr(0, i) + "…";
}

string style_hint_keys(int tier, const string &raw, int max_w, bool all_keys) {
  string fitted = fit(raw, max_w);
  if (tier <= 0)
    return fitted;
  string out;
  size_t pos = 0;
  while (pos < fitted.size()) {
    size_t end = fitted.find("  ", pos);
    string seg = fitted.substr(pos, end == string::npos ? fitted.size() - pos
                                                        : end - pos);
    size_t sp = seg.find(' ');
    if (sp != string::npos) {
      string first = seg.substr(0, sp);
      bool is_key = all_keys || first.starts_with("Ctrl-") || first == "↑↓" ||
                    first == "Tab" || first == "Enter" || first == "Esc" ||
                    first == "Space" || first == "/";
      if (is_key)
        out += paint_tier(tier, T_KEYCAP, first) +
               paint_tier(tier, T_MUTED, seg.substr(sp));
      else
        out += paint_tier(tier, T_MUTED, seg);
    } else {
      out += paint_tier(tier, T_MUTED, seg);
    }
    if (end == string::npos)
      break;
    out += "  ";
    pos = end + 2;
  }
  return out;
}

// Keep release suffixes visible when long provider IDs share a prefix.
string model_id(const string &name, int available) {
  if (available < 14 || cells(name) <= available)
    return fit(name, available);
  size_t start = name.size();
  int suffix = 0;
  while (start) {
    auto prev = prev_char(name, start);
    int n = cells(string_view(name).substr(prev, start - prev));
    if (suffix + n > available * 2 / 3)
      break;
    start = prev;
    suffix += n;
  }
  return fit(name, available - suffix) + safe(name.substr(start));
}

bool edit_key(string &s, size_t &cursor, int c, const string &seq) {
  if (c == 1 || seq == "H" || seq == "1~" || seq == "7~" || seq == "1;5H")
    cursor = 0;
  else if (c == 5 || seq == "F" || seq == "4~" || seq == "8~" || seq == "1;5F")
    cursor = s.size();
  else if (seq == "1;5D" || seq == "1;3D")
    cursor = prev_word(s, cursor);
  else if (seq == "1;5C" || seq == "1;3C")
    cursor = next_word(s, cursor);
  else if (seq == "D")
    cursor = prev_char(s, cursor);
  else if (seq == "C")
    cursor = next_char(s, cursor);
  else if (c == 21) {
    s.erase(0, cursor);
    cursor = 0;
  } else if (c == 23) {
    auto p = prev_word(s, cursor);
    s.erase(p, cursor - p);
    cursor = p;
  } else if (c == 11)
    s.erase(cursor);
  else if (c == 4 || seq == "3~")
    s.erase(cursor, next_char(s, cursor) - cursor);
  else if (c == 127 || c == 8) {
    auto p = prev_char(s, cursor);
    s.erase(p, cursor - p);
    cursor = p;
  } else
    return false;
  return true;
}

size_t vertical_cursor(string_view s, size_t cursor, bool down) {
  cursor = min(cursor, s.size());
  auto start = cursor ? s.rfind('\n', cursor - 1) : string_view::npos;
  start = start == string_view::npos ? 0 : start + 1;
  auto end = s.find('\n', cursor);
  if (end == string_view::npos)
    end = s.size();
  int column = 0;
  for (auto p = start; p < cursor;) {
    auto next = min(next_char(s, p), cursor);
    if (next <= p)
      break;
    column += cells(s.substr(p, next - p));
    p = next;
  }
  size_t target, target_end;
  if (down) {
    if (end == s.size())
      return cursor;
    target = end + 1;
    target_end = s.find('\n', target);
    if (target_end == string_view::npos)
      target_end = s.size();
  } else {
    if (!start)
      return cursor;
    target_end = start - 1;
    auto p = target_end ? s.rfind('\n', target_end - 1) : string_view::npos;
    target = p == string_view::npos ? 0 : p + 1;
  }
  int used = 0;
  while (target < target_end) {
    auto next = min(next_char(s, target), target_end);
    if (next <= target)
      break;
    int w = cells(s.substr(target, next - target));
    if (used + w > column)
      break;
    used += w;
    target = next;
  }
  return target;
}

pair<string, int> editor_line(string line, size_t cursor, int available) {
  cursor = min(cursor, line.size());
  auto begin = cursor ? line.rfind('\n', cursor - 1) : string::npos;
  begin = begin == string::npos ? 0 : begin + 1;
  auto end = line.find('\n', cursor);
  if (end == string::npos)
    end = line.size();
  line = line.substr(begin, end - begin);
  cursor -= begin;
  replace(line.begin(), line.end(), '\t', ' ');
  auto start = cursor;
  int used = 0;
  while (start) {
    auto p = prev_char(line, start);
    int x = cells(string_view(line).substr(p, start - p));
    if (used + x > available - 2)
      break;
    used += x;
    start = p;
  }
  return {string(start ? "‹ " : "› ") + fit(line.substr(start), available),
          used + 2};
}

string meter(const Json &s, const string &model, bool include_cost) {
  string ctx = !model.empty() && s.value("context_model", "") != model ? "—"
               : s.contains("last_context") && s["last_context"].is_number()
                   ? count_str(s["last_context"])
                   : "—";
  string attempts = quantity(s, "rounds", "call");
  if (s.contains("model_requests") &&
      s.at("model_requests") != s.value("rounds", 0.))
    attempts = quantity(s, "model_requests", "call") + " · " +
               quantity(s, "rounds", "receipt");
  string line = attempts + "   " + number(s, "input") + " in   " +
                number(s, "output") + " out   cache " + cache(s) + "   ctx " +
                ctx;
  if (include_cost)
    line += "   " + amount(s);
  if (s.value("subscription_calls", 0.) > 0)
    line += "   sub " + number(s, "subscription_calls");
  return line;
}

string usage_table(const Json &s, int term_width) {
  ostringstream out;
  const int w = term_width;
  auto row = [&](initializer_list<string> fields) {
    int col = 0;
    for (auto &f : fields) {
      if (col && col + 3 + cells(f) >= w) {
        out << "\n";
        col = 0;
      }
      if (!col) {
        out << "  ";
        col = 2;
      } else {
        out << "   ";
        col += 3;
      }
      out << f;
      col += cells(f);
    }
    out << "\n";
  };
  row({"Usage", amount(s), quantity(s, "rounds", "round"),
       quantity(s, "turns", "turn"),
       quantity(s, "subscription_calls", "subscription call")});
  row({number(s, "input") + " in", number(s, "output") + " out",
       number(s, "cached") + " cached (" + cache(s) + ")"});
  if (s.contains("model_requests"))
    row({quantity(s, "model_requests", "model request"),
         quantity(s, "rounds", "usage receipt")});
  if (s.contains("mcp_tools")) {
    row({quantity(s, "mcp_calls", "MCP call")});
    for (const auto &[key, n] : s.at("mcp_tools").items())
      row({"  " + key, to_string(n.get<size_t>())});
  }
  if (s.contains("requests") && s.at("requests").contains("decision"))
    row({quantity(s, "decisions", "decision"),
         quantity(s.at("requests"), "decision", "decision request"),
         quantity(s, "decision_reuses", "reused assessment")});
  if (s.contains("provider_totals"))
    for (const auto &[name, usage] : s.at("provider_totals").items())
      row({name, amount(usage), quantity(usage, "rounds", "call"),
           number(usage, "input") + " in", number(usage, "output") + " out",
           quantity(usage, "subscription_calls", "subscription call")});
  if (s.contains("yun")) {
    out << "  Yun requests\n";
    for (auto &[key, n] : s.at("yun").items())
      row({"  " + key, to_string(n.get<size_t>())});
  }
  row({quantity(s, "tools", "tool"),
       quantity(s, "tool_failures", "failed tool"),
       quantity(s, "compactions", "compaction"),
       quantity(s, "failures", "error")});
  if (auto reserved = s.value("reserved_unknown_usd", 0.); reserved > 0)
    row({"Budget held for unpriced requests", "$" + decimal(reserved, 5)});
  if (s.value("unpriced_requests", 0.) > 0)
    row({quantity(s, "unpriced_requests", "request") +
         " without transport receipts"});
  if (s.contains("by_model"))
    for (const auto &[model, roles] : s.at("by_model").items()) {
      out << "\n";
      row({model});
      for (const auto &[role, x] : roles.items()) {
        row({"  " + role, quantity(x, "rounds", "call"), amount(x),
             decimal(x.value("elapsed_ms", 0.) / 1000) + "s"});
        row({"  " + number(x, "input") + " in", number(x, "output") + " out",
             number(x, "cached") + " cached (" + cache(x) + ")"});
      }
    }
  if (s.contains("context_model")) {
    row({"Last main input",
         s["last_context"].is_number() ? count_str(s["last_context"])
                                       : "unknown",
         s.at("context_model").get<string>()});
  }
  const bool legend = s.contains("unpriced") || s.contains("cost_unknown") ||
                      s.contains("input_unknown") ||
                      s.contains("output_unknown") ||
                      s.contains("cached_unknown") ||
                      s.value("unpriced_requests", 0.) > 0 ||
                      s.contains("cache_incomplete") ||
                      s.contains("estimated_usd");
  if (legend)
    row({"? unavailable", "~ estimate", "* partial"});
  return out.str();
}

string quota_line(const Json &q) {
  auto fmt_window = [](int mins) -> string {
    if (mins <= 0)
      return {};
    if (mins % 1440 == 0)
      return to_string(mins / 1440) + "d";
    if (mins % 60 == 0)
      return to_string(mins / 60) + "h";
    return to_string(mins) + "m";
  };
  auto append_window_obj = [&](string &out, const Json &x) -> bool {
    if (!x.is_object())
      return false;
    double left = -1.0;
    if (x.contains("usedPercent") && x["usedPercent"].is_number()) {
      double used = x["usedPercent"].get<double>();
      if (used >= 0 && used <= 100)
        left = 100. - used;
    } else if (x.contains("remainingPercent") &&
               x["remainingPercent"].is_number()) {
      double rem = x["remainingPercent"].get<double>();
      if (rem >= 0 && rem <= 100)
        left = rem;
    } else if (x.contains("remaining_fraction") &&
               x["remaining_fraction"].is_number()) {
      double frac = x["remaining_fraction"].get<double>();
      if (frac >= 0 && frac <= 1)
        left = frac * 100.;
    }
    if (left < 0.0)
      return false;
    int mins = x.contains("windowDurationMins") &&
                       x["windowDurationMins"].is_number_integer()
                   ? x["windowDurationMins"].get<int>()
                   : 0;
    string label = fmt_window(mins);
    if (label.empty() && x.contains("window") && x["window"].is_string()) {
      string w = x["window"].get<string>();
      if (w == "weekly")
        label = "7d";
      else if (w == "5h" || w == "7d" || w == "24h" || w == "1d")
        label = w;
    }
    if (!label.empty())
      out += " " + label;
    out += " " + decimal(left, 0) + "% left";
    return true;
  };
  string text;
  if (q.contains("chatgpt")) {
    text = "ChatGPT";
    bool seen = false;
    if (q.at("chatgpt").is_object()) {
      for (auto k : {"primary", "secondary"})
        if (q.at("chatgpt").contains(k))
          seen |= append_window_obj(text, q.at("chatgpt")[k]);
    }
    if (!seen)
      text += " quota unavailable";
  }
  if (q.contains("gemini")) {
    const string label =
        q.contains("gemini_label") && q["gemini_label"].is_string() &&
                !q["gemini_label"].get<string>().empty()
            ? q["gemini_label"].get<string>()
            : string("Gemini");
    text += (text.empty() ? "" : "   "s) + label;
    bool seen = false;
    if (q.at("gemini").is_array())
      for (const auto &entry : q.at("gemini")) {
        if (!entry.is_string())
          continue;
        istringstream line(entry.get<string>());
        string k, v;
        getline(line, k, '\t');
        getline(line, v, '\t');
        string kl = lower_ascii(trim(k));
        string win;
        if (kl.starts_with("weekly") || kl == "7d")
          win = "7d";
        else if (kl.starts_with("five hour") || kl.starts_with("5-hour") ||
                 kl.starts_with("5 hour") || kl == "5h")
          win = "5h";
        else if (kl.starts_with("daily") || kl == "24h" || kl == "1d")
          win = "1d";
        else if (kl.starts_with("monthly") || kl == "30d")
          win = "30d";
        else
          continue;
        v = trim(v);
        if (v.size() < 2 || v.size() > 4 || v.back() != '%' ||
            v.find_first_not_of("0123456789") != v.size() - 1 || stoi(v) > 100)
          continue;
        text += " " + win + " " + v + " left";
        seen = true;
      }
    if (!seen)
      text += " quota unavailable";
  }
  if (q.contains("grok") && q.at("grok").is_object()) {
    string part = "Grok";
    bool seen = false;
    for (auto k : {"primary", "secondary"})
      if (q.at("grok").contains(k))
        seen |= append_window_obj(part, q.at("grok")[k]);
    if (!seen && q.at("grok").contains("windows") &&
        q.at("grok")["windows"].is_array())
      for (const auto &w : q.at("grok")["windows"])
        seen |= append_window_obj(part, w);
    if (seen)
      text += (text.empty() ? "" : "   "s) + part;
  }
  return text;
}

void wrap_styled_line(string_view line_text, int wrap_width,
                      const function<void(size_t, string)> &emit) {
  const int limit = max(1, wrap_width);
  string text, style;
  size_t start = 0;
  int used = 0, indent = 0;
  bool inked = false;
  // The latest space on this row. Moving the word after it keeps words whole.
  struct Break {
    size_t text, source;
    int used;
    string style;
  };
  optional<Break> space;
  auto push = [&] {
    if (!style.empty())
      text += "\033[0m";
    emit(start, std::move(text));
    text = string(size_t(indent), ' ') + style;
    used = indent;
    space.reset();
  };
  auto mark = [&](size_t source) {
    if (inked)
      space = Break{text.size(), source, used, style};
  };
  for (size_t i = 0; i < line_text.size();) {
    if (line_text[i] == '\033') {
      size_t end = skip_escape(line_text, i);
      string_view code = line_text.substr(i, end - i);
      text += code;
      advance_sgr_style(style, code);
      i = end;
      continue;
    }
    if (line_text[i] == '\t') {
      int spaces = 8 - used % 8;
      if (used >= limit) {
        push();
        start = i;
      }
      spaces = min(spaces, limit - used);
      text.append(size_t(spaces), ' ');
      used += spaces;
      ++i;
      mark(i);
      continue;
    }
    auto end = next_char(line_text, i);
    string_view cluster = line_text.substr(i, end - i);
    int size = cells(cluster);
    if (used && used + size > limit) {
      if (cluster == " " && inked) {
        // The row boundary replaces the spaces between two words.
        i = min(line_text.find_first_not_of(' ', i), line_text.size());
        if (i == line_text.size())
          break;
        push();
        start = i;
        continue;
      }
      if (space) {
        auto word = text.substr(space->text);
        text.resize(space->text);
        if (!space->style.empty())
          text += "\033[0m";
        emit(start, std::move(text));
        text = string(size_t(indent), ' ') + space->style + word;
        used = indent + used - space->used;
        start = space->source;
        space.reset();
      } else {
        push();
        start = i;
      }
    }
    if (!inked && cluster != " ") {
      inked = true;
      indent = used <= limit / 4 ? used : 0;
    }
    text += cluster;
    used += size;
    i = end;
    if (cluster == " ")
      mark(i);
  }
  push();
}

// Wrap already styled text without counting escape sequences as screen cells.
string wrap_output(string_view text, int width, string_view indent) {
  string out(indent);
  const int indent_cells = visible_cells(indent);
  int column = indent_cells;
  for (size_t i = 0; i < text.size();) {
    if (text[i] == '\033') {
      size_t end = skip_escape(text, i);
      if (end > i) {
        out += text.substr(i, end - i);
        i = end;
        continue;
      }
    }
    if (text[i] == '\n') {
      out += '\n';
      out += indent;
      column = indent_cells;
      ++i;
      continue;
    }
    auto end = next_char(text, i);
    string_view ch = text.substr(i, end - i);
    int n = cells(ch);
    if (ch == " " && column > indent_cells) {
      int word = 0;
      for (size_t j = end;
           j < text.size() && text[j] != ' ' && text[j] != '\n';) {
        if (text[j] == '\033') {
          size_t stop = skip_escape(text, j);
          if (stop > j) {
            j = stop;
            continue;
          }
        }
        auto stop = next_char(text, j);
        word += cells(text.substr(j, stop - j));
        j = stop;
      }
      if (word && column + 1 + word > width) {
        out += '\n';
        out += indent;
        column = indent_cells;
        i = end;
        continue;
      }
    }
    if (column + n > width && column > indent_cells) {
      out += '\n';
      out += indent;
      column = indent_cells;
      if (ch == " ") {
        i = end;
        continue;
      }
    }
    out += ch;
    column += n;
    i = end;
  }
  return out;
}

string style_inline(int tier, const string &line) {
  string styled;
  for (size_t i = 0; i < line.size();) {
    if (line[i] == '`') {
      auto end = line.find('`', i + 1);
      if (end != string::npos && end > i + 1) {
        styled += paint_tier(tier, T_AMBER, line.substr(i + 1, end - i - 1));
        i = end + 1;
        continue;
      }
    }
    if (line.compare(i, 2, "**") == 0) {
      auto end = line.find("**", i + 2);
      if (end != string::npos && end > i + 2) {
        string inner = line.substr(i + 2, end - i - 2);
        if (inner.find('`') == string::npos) {
          styled += "\033[1m" + inner + "\033[0m";
        } else {
          size_t pos = 0;
          while (pos < inner.size()) {
            auto tick = inner.find('`', pos);
            auto tick_end =
                tick == string::npos ? string::npos : inner.find('`', tick + 1);
            if (tick == string::npos || tick_end == string::npos ||
                tick_end <= tick + 1) {
              styled += "\033[1m" + inner.substr(pos) + "\033[0m";
              break;
            }
            if (tick > pos)
              styled += "\033[1m" + inner.substr(pos, tick - pos) + "\033[0m";
            styled += "\033[1m" + fg_seq(tier, T_AMBER) +
                      inner.substr(tick + 1, tick_end - tick - 1) + "\033[0m";
            pos = tick_end + 1;
          }
        }
        i = end + 2;
        continue;
      }
    }
    if (line.compare(i, 2, "~~") == 0) {
      auto end = line.find("~~", i + 2);
      if (end != string::npos && end > i + 2) {
        styled += "\033[9m" + fg_seq(tier, T_MUTED) +
                  line.substr(i + 2, end - i - 2) + "\033[0m";
        i = end + 2;
        continue;
      }
    }
    if (line[i] == '*' && (i + 1 < line.size() && line[i + 1] != ' ' &&
                           line[i + 1] != '*')) {
      auto end = line.find('*', i + 1);
      if (end != string::npos && end > i + 1 && line[end - 1] != ' ') {
        styled += "\033[3m" + line.substr(i + 1, end - i - 1) + "\033[0m";
        i = end + 1;
        continue;
      }
    }
    if (line[i] == '[') {
      auto mid = line.find("](", i + 1);
      if (mid != string::npos) {
        auto end = line.find(')', mid + 2);
        if (end != string::npos && mid > i + 1) {
          string label = line.substr(i + 1, mid - i - 1);
          string url = line.substr(mid + 2, end - mid - 2);
          styled += paint_tier(tier, T_TEAL, label) +
                    paint_tier(tier, T_SUBTLE, " (" + url + ")");
          i = end + 1;
          continue;
        }
      }
    }
    styled += line[i++];
  }
  return styled;
}

bool is_table_sep(const string &line) {
  auto t = trim(line);
  if (t.find('|') == string::npos || t.find('-') == string::npos)
    return false;
  for (char ch : t)
    if (ch != '|' && ch != '-' && ch != ':' && ch != ' ' && ch != '\t')
      return false;
  return true;
}

vector<string> split_table_row(const string &line) {
  string t = trim(line);
  if (t.starts_with("|"))
    t.erase(0, 1);
  if (t.ends_with("|"))
    t.pop_back();
  vector<string> cols;
  size_t pos = 0;
  while (pos <= t.size()) {
    size_t bar = t.find('|', pos);
    if (bar == string::npos) {
      cols.push_back(trim(t.substr(pos)));
      break;
    }
    cols.push_back(trim(t.substr(pos, bar - pos)));
    pos = bar + 1;
  }
  return cols;
}

bool is_hr(const string &line) {
  auto t = trim(line);
  if (t.size() < 3)
    return false;
  char c = t[0];
  if (c != '-' && c != '*' && c != '_')
    return false;
  return t.find_first_not_of(string(1, c) + " ") == string::npos;
}

} // namespace mk::term
