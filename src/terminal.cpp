#include "terminal.hpp"
#include "commands.hpp"
#include "version.hpp"
#include <algorithm>
#include <cmath>
#include <cwchar>
#include <fcntl.h>
#include <iomanip>
#include <iostream>
#include <poll.h>
#include <sstream>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <termios.h>
#include <thread>
#include <unicode/ubrk.h>
#include <unicode/utext.h>
#include <unicode/utf8.h>
#include <unistd.h>
#include <utility>
namespace mk {
using namespace std;
namespace {
int height() {
  winsize s{};
  return ioctl(1, TIOCGWINSZ, &s) < 0 || !s.ws_row ? 24 : s.ws_row;
}
int width() {
  winsize s{};
  if (ioctl(1, TIOCGWINSZ, &s) < 0 || !s.ws_col)
    return 80;
  return max(8, int(s.ws_col));
}
string decimal(double x, int digits = 1) {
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
  string v = s.contains("cost") ? "$" + decimal(s["cost"], 5) : "";
  if (s.contains("estimated_usd"))
    v += (v.empty() ? "" : " + "s) + "~$" + decimal(s["estimated_usd"], 5);
  if (v.empty()) {
    if (s.value("subscription_calls", 0.) > 0 && !unknown)
      return "subscription";
    return unknown || s.contains("rounds") ? "$?" : "$0";
  }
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
string machine(const Json &r) {
  string c = r.at("cpu_percent").is_number()
                 ? to_string(r.at("cpu_percent").get<int>()) + "%"
                 : "…";
  if (width() < 60)
    return "CPU " + c + "  RAM " + decimal(r.value("ram_used_mib", 0.) / 1024) +
           "G  disk free " + decimal(r.value("disk_free_mib", 0.) / 1024, 0) +
           "G";
  return "CPU " + c + "   RAM " + decimal(r.value("ram_used_mib", 0.) / 1024) +
         "/" + decimal(r.value("ram_total_mib", 0.) / 1024) + " GiB   disk " +
         decimal(r.value("disk_free_mib", 0.) / 1024) + " GiB free";
}
// ICU's UTF-8 UText reports native byte offsets, so cursor boundaries stay
// valid without converting the editor buffer to UTF-16.
size_t grapheme(const string &s, size_t i, bool forward) {
  UErrorCode error = U_ZERO_ERROR;
  UText text = UTEXT_INITIALIZER;
  utext_openUTF8(&text, s.data(), static_cast<int64_t>(s.size()), &error);
  UBreakIterator *it = ubrk_open(UBRK_CHARACTER, nullptr, nullptr, 0, &error);
  if (U_FAILURE(error) || !it) {
    if (it)
      ubrk_close(it);
    utext_close(&text);
    return i;
  }
  ubrk_setUText(it, &text, &error);
  int32_t result =
      U_FAILURE(error)
          ? UBRK_DONE
          : (forward ? ubrk_following(it, static_cast<int32_t>(i))
                     : ubrk_preceding(it, static_cast<int32_t>(i)));
  ubrk_close(it);
  utext_close(&text);
  return result == UBRK_DONE ? (forward ? s.size() : 0) : size_t(result);
}
size_t next_char(const string &s, size_t i) { return grapheme(s, i, true); }
size_t prev_char(const string &s, size_t i) { return grapheme(s, i, false); }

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
  int n = 0;
  mbstate_t state{};
  while (!text.empty()) {
    wchar_t c;
    auto size = mbrtowc(&c, text.data(), text.size(), &state);
    if (!size || size > text.size()) {
      text.remove_prefix(1);
      ++n;
      state = {};
    } else {
      n += max(0, wcwidth(c));
      text.remove_prefix(size);
    }
  }
  return n;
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
  return fit(name, available - suffix) + name.substr(start);
}
// One private checkpoint per journal. Write a fresh file and rename it only
// after its contents are durable, so a crash cannot leave a partial draft.
class DraftStore {
  int dir = -1;
  string name;
  unsigned serial = 0;
  bool warned = false;
  void warning() {
    if (!warned) {
      cerr << "Makorin: could not save or recover the private draft.\n";
      warned = true;
    }
  }

public:
  explicit DraftStore(const Journal &journal) : name(journal.id + ".draft") {
    dir = open(journal.dir.c_str(),
               O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (dir < 0)
      warning();
  }
  ~DraftStore() {
    if (dir >= 0)
      close(dir);
  }
  string load() {
    if (dir < 0)
      return {};
    int fd = openat(dir, name.c_str(),
                    O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) {
      if (errno != ENOENT)
        warning();
      return {};
    }
    struct stat st{};
    if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_uid != geteuid() ||
        (st.st_mode & 077) || st.st_size < 0 || st.st_size > 65536) {
      close(fd);
      warning();
      return {};
    }
    string result(size_t(st.st_size), '\0');
    size_t pos = 0;
    while (pos < result.size()) {
      auto n = read(fd, result.data() + pos, result.size() - pos);
      if (n < 0 && errno == EINTR)
        continue;
      if (n <= 0) {
        close(fd);
        warning();
        return {};
      }
      pos += size_t(n);
    }
    close(fd);
    int32_t p = 0, length = static_cast<int32_t>(result.size());
    while (p < length) {
      UChar32 c;
      U8_NEXT(result.data(), p, length, c);
      if (c < 0 || (c < 32 && c != '\n' && c != '\t')) {
        warning();
        return {};
      }
    }
    return result;
  }
  void save(const string &value) {
    if (dir < 0)
      return;
    if (value.empty()) {
      if (unlinkat(dir, name.c_str(), 0) && errno != ENOENT)
        warning();
      else if (fsync(dir))
        warning();
      return;
    }
    string temp;
    int fd = -1;
    for (int attempt = 0; attempt < 8 && fd < 0; ++attempt) {
      temp = name + ".tmp-" + to_string(getpid()) + "-" + to_string(serial++);
      fd = openat(dir, temp.c_str(),
                  O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
      if (fd < 0 && errno != EEXIST)
        break;
    }
    if (fd < 0) {
      warning();
      return;
    }
    size_t pos = 0;
    bool ok = true;
    while (pos < value.size()) {
      auto n = write(fd, value.data() + pos, value.size() - pos);
      if (n < 0 && errno == EINTR)
        continue;
      if (n <= 0) {
        ok = false;
        break;
      }
      pos += size_t(n);
    }
    if (ok && fsync(fd))
      ok = false;
    if (close(fd))
      ok = false;
    if (ok && renameat(dir, temp.c_str(), dir, name.c_str()))
      ok = false;
    if (ok && fsync(dir))
      ok = false;
    if (!ok) {
      unlinkat(dir, temp.c_str(), 0);
      warning();
    }
  }
};
string panel_line(const Json &data, int panel, size_t item) {
  const auto &stats = data.at("totals");
  vector<string> rows;
  string title;
  if (panel == 2) {
    title = "Tools";
    for (const auto &t : data.value("tools", Json::array())) {
      auto start = t.value("started_ms", 0LL);
      rows.push_back(
          t.value("role", "") + " " + t.value("tool", "") +
          (start > 0 ? "  " + to_string(max(0LL, now() - start) / 1000) + "s"
                     : ""));
    }
  } else if (panel == 3) {
    title = "Context";
    auto c = data.value("context", Json::object());
    auto used = c.value("estimated_tokens", 0LL),
         limit = c.value("input_tokens", 0LL);
    rows.push_back(
        c.value("role", "") + " " + c.value("model", "") + "  " +
        to_string(used) + "/" + (limit ? to_string(limit) : "?") + " tokens" +
        (limit ? "  " + to_string(max(0LL, limit - used)) + " left" : "") +
        "  " + to_string(c.value("request_bytes", 0LL)) + "/" +
        to_string(c.value("input_limit", 0LL)) + " bytes");
  } else if (panel == 4) {
    title = "Usage";
    double elapsed = stats.value("elapsed_ms", 0.);
    rows.push_back(
        "cache " + cache(stats) + "  " + amount(stats) + "  " +
        number(stats, "rounds") + " rounds" +
        (elapsed > 0 && stats.contains("cost")
             ? "  $" +
                   decimal(stats.value("cost", 0.) * 3600000. / elapsed, 4) +
                   "/h"
             : ""));
  } else if (panel == 5) {
    title = "Decisions / failures";
    auto failures = data.value("failures", Json::object());
    if (failures.is_object())
      for (auto it = failures.begin(); it != failures.end(); ++it)
        rows.push_back("Failure " + it.key() + ": " +
                       (it.value().is_string() ? it.value().get<string>()
                                               : it.value().dump()));
    for (const auto &v : data.value("decisions", Json::array()))
      if (v.is_string())
        rows.push_back("Decision: " + v.get<string>());
  } else if (panel == 6) {
    title = "System";
    rows.push_back(machine(resources()));
  } else if (panel == 7) {
    title = "History / recovery";
    for (const auto &v : data.value("history", Json::array()))
      if (v.is_string())
        rows.push_back(v.get<string>());
  }
  string result = title + "  ";
  if (rows.empty())
    result += "None";
  else
    result += to_string(item % rows.size() + 1) + "/" + to_string(rows.size()) +
              "  " + rows[item % rows.size()];
  return redact(result);
}
// Both editors use the same discovery cache and keep a moved highlight on
// the same ID when a provider finishes populating the list.
struct Picker {
  Commands commands;
  explicit Picker(Commands commands) : commands(std::move(commands)) {}
  Menu menu;
  size_t selected = 0;
  bool moved = false, hidden = false;
  int page = 1;
  string last;
  long long model_since = 0;

  bool update(const string &filter, const function<bool()> &refresh) {
    if (hidden || !filter.starts_with("/")) {
      bool changed = !menu.title.empty();
      menu = {};
      last.clear();
      moved = false;
      selected = 0;
      return changed;
    }
    // /model is also a prefix of /models-refresh.
    if (filter == "/model" && last != filter)
      model_since = now();
    bool updated = model_picker(filter.substr(0, filter.find(' '))) &&
                   (filter != "/model" || now() - model_since >= 100) &&
                   refresh();
    if (last == filter && !updated)
      return false;
    string keep = moved && last == filter && selected < menu.items.size()
                      ? menu.items[selected].line
                      : "";
    if (updated)
      commands.invalidate();
    menu = commands.preview(filter);
    last = filter;
    restore(keep);
    return true;
  }
  void restore(const string &keep) {
    selected = 0;
    moved = false;
    if (!keep.empty())
      for (size_t i = 0; i < menu.items.size(); ++i)
        if (menu.items[i].line == keep) {
          selected = i;
          moved = true;
          break;
        }
  }
  bool navigate(const string &seq) {
    auto n = menu.items.size();
    if (!n || height() <= 1)
      return false;
    if (seq == "A")
      selected = selected ? selected - 1 : n - 1;
    else if (seq == "B")
      selected = (selected + 1) % n;
    else if (seq == "5~")
      selected -= min(selected, size_t(page));
    else if (seq == "6~")
      selected = min(n - 1, selected + page);
    else
      return false;
    moved = true;
    return true;
  }
};
struct EditorMode {
  termios old{}, commands{}, keys{};
  EditorMode() {
    if (tcgetattr(0, &old))
      throw runtime_error("Cannot read terminal settings");
    commands = old;
    commands.c_lflag &= ~(ICANON | ECHO | IEXTEN);
    commands.c_lflag |= ISIG | NOFLSH;
    commands.c_iflag &= ~(IXON | ICRNL);
    commands.c_cc[VMIN] = 1;
    commands.c_cc[VTIME] = 0;
    commands.c_cc[VQUIT] = _POSIX_VDISABLE;
    commands.c_cc[VSUSP] = _POSIX_VDISABLE;
    keys = commands;
    keys.c_lflag &= ~ISIG;
    if (tcsetattr(0, TCSANOW, &commands))
      throw runtime_error("Cannot enter editor mode");
    cout << "\033[?2004h" << flush;
  }
  ~EditorMode() {
    tcsetattr(0, TCSANOW, &old);
    cout << "\033[?2004l\033[?25h" << flush;
  }
  // Keep queued bytes out of the terminal line discipline between prompts.
  // Synchronous commands still receive Ctrl-C as a signal.
  struct ReadKeys {
    const EditorMode &mode;
    explicit ReadKeys(const EditorMode &editor) : mode(editor) {
      if (tcsetattr(0, TCSANOW, &mode.keys))
        throw runtime_error("Cannot read editor input");
    }
    ~ReadKeys() { tcsetattr(0, TCSANOW, &mode.commands); }
  };
};
int byte(int timeout) {
  pollfd f = {0, POLLIN, 0};
  int ready = poll(&f, 1, timeout);
  if (ready == 0 || (ready < 0 && errno == EINTR))
    return -2;
  if (ready < 0)
    return -1;
  unsigned char c;
  return read(0, &c, 1) == 1 ? c : -1;
}
string escape_sequence(int &trailing) {
  string seq;
  int k = byte(32);
  if (k == '[' || k == 'O') {
    while (seq.size() < 10 && (k = byte(32)) >= 0) {
      seq += char(k);
      if (k >= 64)
        break;
    }
  }
  trailing = k;
  return seq;
}
bool edit_key(string &s, size_t &cursor, int c, const string &seq = {}) {
  if (c == 1 || seq == "H" || seq == "1~")
    cursor = 0;
  else if (c == 5 || seq == "F" || seq == "4~")
    cursor = s.size();
  else if (seq == "D")
    cursor = prev_char(s, cursor);
  else if (seq == "C")
    cursor = next_char(s, cursor);
  else if (c == 21) {
    s.erase(0, cursor);
    cursor = 0;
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
size_t vertical_cursor(const string &s, size_t cursor, bool down) {
  auto start = cursor ? s.rfind('\n', cursor - 1) : string::npos;
  start = start == string::npos ? 0 : start + 1;
  auto end = s.find('\n', cursor);
  if (end == string::npos)
    end = s.size();
  size_t column = 0;
  for (auto p = start; p < cursor; p = next_char(s, p))
    ++column;
  size_t target, target_end;
  if (down) {
    if (end == s.size())
      return cursor;
    target = end + 1;
    target_end = s.find('\n', target);
    if (target_end == string::npos)
      target_end = s.size();
  } else {
    if (!start)
      return cursor;
    target_end = start - 1;
    auto p = target_end ? s.rfind('\n', target_end - 1) : string::npos;
    target = p == string::npos ? 0 : p + 1;
  }
  while (column-- && target < target_end)
    target = next_char(s, target);
  return target;
}
pair<string, int> editor_line(string line, size_t cursor, int available) {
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
} // namespace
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
string usage_table(const Json &s) {
  ostringstream out;
  const int w = width();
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
  if (s.contains("unpriced") || s.contains("estimated_usd") ||
      s.contains("cached_unknown"))
    row({"? unavailable", "~ estimate", "* partial"});
  return out.str();
}
string quota_line(const Json &q) {
  string text;
  if (q.contains("chatgpt")) {
    text = "ChatGPT";
    bool seen = false;
    for (auto k : {"primary", "secondary"})
      if (q.at("chatgpt").contains(k) && q.at("chatgpt")[k].is_object()) {
        auto &x = q.at("chatgpt")[k];
        if (!x.contains("usedPercent") || !x["usedPercent"].is_number() ||
            x["usedPercent"] < 0 || x["usedPercent"] > 100)
          continue;
        int mins = x.contains("windowDurationMins") &&
                           x["windowDurationMins"].is_number_integer()
                       ? x["windowDurationMins"].get<int>()
                       : 0;
        if (mins > 0)
          text += " " + (mins == 10080 ? "7d"
                         : mins % 60   ? to_string(mins) + "m"
                                       : to_string(mins / 60) + "h");
        text +=
            " " + decimal(100. - x["usedPercent"].get<double>(), 0) + "% left";
        seen = true;
      }
    if (!seen)
      text += " quota unavailable";
  }
  if (q.contains("gemini")) {
    text += (text.empty() ? "" : "   "s) + "Gemini";
    bool seen = false;
    if (q.at("gemini").is_array())
      for (const auto &entry : q.at("gemini")) {
        if (!entry.is_string())
          continue;
        istringstream line(entry.get<string>());
        string k, v;
        getline(line, k, '\t');
        getline(line, v, '\t');
        if (!k.starts_with("Weekly") && !k.starts_with("Five Hour"))
          continue;
        if (v.size() < 2 || v.size() > 4 || v.back() != '%' ||
            v.find_first_not_of("0123456789") != v.size() - 1 || stoi(v) > 100)
          continue;
        text += (k.starts_with("Weekly") ? " 7d " : " 5h ") + v + " left";
        seen = true;
      }
    if (!seen)
      text += " quota unavailable";
  }
  return text;
}
struct Terminal::Editor : EditorMode {};
Terminal::Terminal(bool edit) {
  if (!env("MAKORIN_COMPACT").empty())
    panel = 0;
  tty = isatty(0) && isatty(1) && env("TERM") != "dumb";
  color = tty && !getenv("NO_COLOR");
  motion = color && !getenv("MAKORIN_REDUCED_MOTION");
  if (tty && edit)
    editor = make_unique<Editor>();
}
Terminal::~Terminal() = default;
string Terminal::paint(int code, const string &text) const {
  return color ? "\033[38;5;" + to_string(code) + "m" + text + "\033[0m" : text;
}
// Wrap already styled text without counting escape sequences as screen cells.
static string wrap_output(const string &text, int width, const string &indent) {
  string out = indent;
  int column = cells(indent);
  for (size_t i = 0; i < text.size();) {
    if (text[i] == '\033') {
      auto end = text.find('m', i);
      if (end != string::npos) {
        out += text.substr(i, end - i + 1);
        i = end + 1;
        continue;
      }
    }
    if (text[i] == '\n') {
      out += "\n" + indent;
      column = cells(indent);
      ++i;
      continue;
    }
    auto end = next_char(text, i);
    string ch = text.substr(i, end - i);
    int n = cells(ch);
    if (ch == " " && column > cells(indent)) {
      int word = 0;
      for (size_t j = end;
           j < text.size() && text[j] != ' ' && text[j] != '\n';) {
        if (text[j] == '\033') {
          auto stop = text.find('m', j);
          if (stop != string::npos) {
            j = stop + 1;
            continue;
          }
        }
        auto stop = next_char(text, j);
        word += cells(string_view(text).substr(j, stop - j));
        j = stop;
      }
      if (word && column + 1 + word > width) {
        out += "\n" + indent;
        column = cells(indent);
        i = end;
        continue;
      }
    }
    if (column + n > width && column > cells(indent)) {
      out += "\n" + indent;
      column = cells(indent);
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
void Terminal::answer(const string &text) {
  auto clean = safe(redact(text));
  if (!color) {
    cout << clean << "\n" << flush;
    return;
  }
  istringstream input(clean);
  string line;
  bool code = false;
  if (clean.empty()) {
    cout << "\n" << flush;
    return;
  }
  while (getline(input, line)) {
    if (line.starts_with("```")) {
      code = !code;
      continue;
    }
    if (code) {
      cout << paint(247, line) << "\n";
      continue;
    }
    replace(line.begin(), line.end(), '\t', ' ');
    bool heading = false;
    if (line.starts_with('#')) {
      auto n = line.find_first_not_of('#');
      if (n != string::npos && n <= 6 && line[n] == ' ') {
        line.erase(0, n + 1);
        heading = true;
      }
    }
    string styled;
    {
      for (size_t i = 0; i < line.size();) {
        string marker;
        if (line.compare(i, 2, "**") == 0)
          marker = line.substr(i, 2);
        else if (line[i] == '`')
          marker = "`";
        if (!marker.empty()) {
          auto end = line.find(marker, i + marker.size());
          if (end != string::npos && end > i + marker.size()) {
            auto value =
                line.substr(i + marker.size(), end - i - marker.size());
            styled += marker == "`" ? paint(215, value)
                                    : "\033[1m" + value + "\033[0m";
            i = end + marker.size();
            continue;
          }
        }
        styled += line[i++];
      }
      if (heading)
        styled = "\033[1m" + styled + "\033[0m";
    }
    cout << wrap_output(styled, width() - 1, "  ") << "\n";
  }
  cout << flush;
}
void Terminal::selection(const string &label, const string &model) {
  const bool wrap = tty && cells(label) + cells(model) + 4 >= width();
  cout << "  " << label << (wrap ? "\n  " : "  ") << safe(redact(model))
       << "\n";
}
void Terminal::welcome(const Journal &j, const string &model) {
  previous.clear();
  string path = fs::current_path().string();
  if (!env("HOME").empty() && path.starts_with(env("HOME") + "/"))
    path.replace(0, env("HOME").size(), "~");
  int w = width();
  if (tty && w >= 42) {
    // The leaf identifies the checkout when a long absolute path will not fit.
    if (cells(path) > w - 18) {
      size_t first = path.size();
      while (first) {
        auto previous = prev_char(path, first);
        if (cells(string_view(path).substr(previous)) > w - 19)
          break;
        first = previous;
      }
      path = "…" + path.substr(first);
    }
    vector<string> art = {R"(   /\     /\  )", R"(  /  \___/  \ )",
                          R"(  \  >   _  / )", R"(   \   v   /  )",
                          R"(    `-----'   )"};
    vector<string> labels = {"M A K O R I N   /   " MAKORIN_VERSION, "", path,
                             "",
                             w < 55 ? "/goal /model /usage /help"
                                    : "/goal    /models    /usage    /help"};
    cout << "\n";
    // Early input finishes the reveal. Nothing is consumed before the editor.
    auto frame = [&](int t) {
      auto pose = art;
      if (t == 0) {
        pose[0] = R"(              )";
        pose[1] = R"(   __     __  )";
        pose[2] = R"(   \ \___/ /  )";
        pose[3] = R"(   | -   - |  )";
      } else if (t == 1) {
        pose[0] = R"(  __       __ )";
        pose[1] = R"(  \  \___/  / )";
        pose[2] = R"(  |  -   -  | )";
      } else if (t == 2) {
        pose[2] = R"(  \  o   o  / )";
      } else if (t == 3) {
        pose[2] = R"(  \   o   o / )";
      } else if (t == 4) {
        pose[2] = R"(  \  >   -  / )";
      }
      for (int i = 0; i < 5; i++) {
        cout << paint(i == 2 ? 215 : 36, pose[i]) << "  "
             << paint(i == 0   ? 215
                      : i == 2 ? 37
                               : 247,
                      fit(labels[i], w - 18))
             << "\033[K\n";
      }
    };
    if (motion) {
      cout << "\033[?25l";
      pollfd input{0, POLLIN, 0};
      for (int t = 0; t < 5; ++t) {
        frame(t);
        cout << flush;
        bool skip = poll(&input, 1, t == 3 ? 100 : 66) != 0;
        cout << "\033[5A";
        if (skip)
          break;
      }
    }
    frame(5);
    if (motion)
      cout << "\033[?25h";
  } else
    cout << "Makorin " MAKORIN_VERSION "  " << safe(path) << "\n"
         << safe(model) << "  /help\n";
  cout << "\n  " << paint(37, "makorin resume") << (w < 46 ? "\n  " : " ")
       << j.id << "\n\n";
  if (!j.history.empty()) {
    auto preview = j.history.back().value("content", "");
    cout << "  " << paint(37, "resumed") << "  "
         << (tty ? fit(preview, w - 13) : safe(clipped(preview, 350))) << "\n";
  }
  if (!j.pending.empty())
    cout << "  Unfinished request  " << safe(clipped(j.pending, 260))
         << "\n  Inspect /history before /retry\n";
  cout << flush;
}
int Terminal::append_menu(vector<string> &lines, const Menu &menu,
                          size_t selected, bool moved, int w, int space) const {
  const int count = int(menu.items.size());
  if (!count || space < 1) {
    if (space > 0 && !menu.title.empty())
      lines.push_back("  " + paint(37, fit(menu.title, w - 3)));
    return 1;
  }
  vector<string> hints;
  if (space >= 3) {
    bool opening = !moved && menu.enter == Enter::expand;
    string filter = menu.bare_options ? "Space to filter" : "Type to filter";
    string enter = moved || menu.enter == Enter::select ? "choose" : "run";
    if (menu.role_choices)
      enter = moved || menu.enter == Enter::select ? "edit role" : "list";
    else if (menu.model_choices && menu.items[selected].edit)
      enter = "edit ID";
    else if (menu.model_choices && !moved && menu.enter == Enter::submit)
      enter = "use typed ID";
    string help =
        opening
            ? "Space or Enter to filter   ↑↓ move   Tab fill   Esc hide"
            : filter + "   ↑↓ move  Tab fill  Enter " + enter + "  Esc hide";
    if (cells(help) > w - 3) {
      help = (opening ? "Enter to filter" : filter) + "  ↑↓ move";
      if (space >= 6) {
        hints.push_back("  " + paint(247, fit(help, w - 3)));
        --space;
        help = opening ? "Tab fill  Esc hide"
                       : "Tab fill  Enter " + enter + "  Esc hide";
      } else if (!opening)
        help += "  Enter " + enter;
    }
    hints.push_back("  " + paint(247, fit(help, w - 3)));
    --space;
  }
  // Expand the focused route in place. Prefer wrapping at a namespace
  // boundary so the release suffix stays together on narrow terminals.
  vector<string> preview;
  const auto &choice = menu.items[selected];
  if (menu.model_choices && !choice.edit && space >= 4 &&
      cells(choice.name) > w - 5 && w >= 18) {
    const int room = w - 7;
    size_t start = 0;
    while (start < choice.name.size() &&
           int(preview.size()) < min(3, space - 1)) {
      size_t end = start;
      int used = 0;
      while (end < choice.name.size()) {
        auto next = next_char(choice.name, end);
        used += cells(string_view(choice.name).substr(end, next - end));
        if (used > room)
          break;
        end = next;
      }
      if (end == start)
        break;
      if (end < choice.name.size()) {
        auto sep = choice.name.rfind('/', end - 1);
        if (sep != string::npos && sep > start)
          end = sep + 1;
      }
      preview.push_back(choice.name.substr(start, end - start));
      start = end;
    }
    if (start != choice.name.size())
      preview.clear();
    if (!preview.empty())
      space -= int(preview.size()) - 1;
  }
  int page = min({7, count, space - int(space >= 2)});
  int first = clamp(int(selected) - page / 2, 0, count - page);
  if (space >= 2) {
    string pos = "  Row " + to_string(selected + 1) + "/" + to_string(count);
    if (page < count)
      pos += first == 0              ? "  ↓ more"
             : first + page == count ? "  ↑ more"
                                     : "  ↑↓ more";
    if (cells(pos) > w - 8)
      pos.clear();
    lines.push_back("  " +
                    paint(37, fit(menu.title, w - 3 - cells(pos)) + pos));
  }
  int column = menu.label_width + 15 <= w ? menu.label_width : 0;
  for (int i = first; i < first + page; ++i)
    column = max(column, cells(menu.items[i].name));
  if (menu.detail_width && w >= 26)
    column = min(
        column, w - 7 - (w >= menu.detail_width + 25 ? menu.detail_width : 10));
  for (int i = first; i < first + page; ++i) {
    const auto &item = menu.items[i];
    int available = min(column, w - 5);
    string label = menu.model_choices ? model_id(item.name, available)
                                      : fit(item.name, available);
    string row =
        i == int(selected) ? paint(215, "  › " + label) : "    " + label;
    const bool current = item.name == menu.current ||
                         (item.name == "off" && menu.current == "inherit main");
    if (i == int(selected) && !preview.empty()) {
      for (size_t part = 0; part < preview.size(); ++part) {
        string prefix = part ? "    " : "  › ";
        lines.push_back(paint(215, prefix + preview[part]) +
                        (current && !part ? paint(80, " ✓") : ""));
      }
      continue;
    }
    int indent = column + 2;
    if (w - indent >= 13) {
      int room = w - indent - 5;
      auto detail =
          room < menu.detail_width ? item.detail.substr(0, 10) : item.detail;
      row +=
          string(indent - cells(label), ' ') +
          paint(current ? 80 : 247,
                menu.role_choices ? model_id(detail, room) : fit(detail, room));
    } else if (current && w >= 14) {
      row = (i == int(selected) ? paint(215, "  › ") : "    ") +
            model_id(item.name, w - 7) + paint(80, " ✓");
    }
    lines.push_back(row);
  }
  lines.insert(lines.end(), hints.begin(), hints.end());
  return page;
}
vector<string> Terminal::footer(const Json &config, const Journal &journal,
                                int width, long long elapsed) const {
  const auto data = journal.dashboard();
  const auto &stats = data.at("totals"), &team = data.at("team"),
             &requests = data.at("requests"), &services = data.at("services"),
             &yun = data.at("yun"), &jobs = data.at("jobs");
  const bool busy = elapsed >= 0;
  const int w = max(1, width - 3);
  vector<string> rows;
  const string model = redact(config.at("model"));
  // Lay out complete fields in display cells before adding ANSI escapes.
  using Fields = vector<pair<int, string>>;
  auto size = [](const Fields &fields) {
    int n = 0;
    for (auto &[_, text] : fields)
      n += cells(text);
    return n;
  };
  auto row = [&](const Fields &fields) {
    string line = "  ";
    int room = w;
    for (auto &[color, text] : fields) {
      if (room <= 0)
        break;
      auto piece = fit(redact(text), room);
      line += paint(color, piece);
      room -= cells(piece);
    }
    rows.push_back(std::move(line));
  };
  auto state = data.value("run_status", "idle");
  if (busy)
    state = interrupted ? "cancelling" : "running";
  const auto divider = pair{245, "  │  "s};
  auto two = [](long long n) { return (n < 10 ? "0"s : "") + to_string(n); };
  if (!busy)
    elapsed =
        max(0LL, data.value("ended_ms", 0LL) - data.value("started_ms", 0LL)) /
        1000;
  string clock = (elapsed >= 3600 ? to_string(elapsed / 3600) + ":" : "") +
                 two(elapsed / 60 % 60) + ":" + two(elapsed % 60);
  auto phase = (data.value("goal", false) ? "Goal "s : "Turn ") + state;
  string active = to_string(data.at("agents").size());
  string total = to_string(data.at("workers_used").get<size_t>());
  auto cost = amount(stats);
  string workers = "Workers " + active + " active / " + total + " used";
  bool metered = false;
  if (state != "idle") {
    Fields headline{{state == "running"    ? 215
                     : state == "complete" ? 78
                                           : 209,
                     phase},
                    {252, "  " + clock},
                    {222, "  " + cost}};
    string bg = jobs.empty() ? "" : "  BG " + to_string(jobs.size());
    if (size(headline) + cells(workers + bg) + 3 > w)
      workers = "Workers " + active + "/" + total;
    if (size(headline) + cells(workers + bg) + 3 > w) {
      if (size(headline) > w) {
        row({headline[0], headline[1]});
        headline = {{222, cost}};
      }
      row(headline);
      row({{81, workers}, {215, bg}});
    } else {
      headline.emplace_back(81, "   " + workers);
      if (!bg.empty())
        headline.emplace_back(215, bg);
      // Allow the context reading to grow from a dash to a token count
      // without moving the model and job rows during a switch.
      if (stats.contains("rounds") &&
          size(headline) + 5 + cells(meter(stats, model, false)) <= w - 4) {
        metered = true;
        headline.push_back(divider);
        headline.emplace_back(250, meter(stats, model, false));
      }
      row(headline);
    }
  }

  vector<string> order = data.at("team_order").get<vector<string>>();
  stable_partition(order.begin(), order.end(), [&](auto &id) {
    return team.at(id)["status"] == "running";
  });
  if (!order.empty() && panel == 1)
    rotate(order.begin(), order.begin() + panel_item % order.size(),
           order.end());
  auto status_color = [](const string &status) {
    return status == "running"     ? 81
           : status == "fulfilled" ? 78
           : status == "failed"    ? 203
                                   : 215;
  };
  auto calls = [&](const string &role) {
    return to_string(requests.value(role, 0ULL));
  };
  struct YunLabel {
    const char *key, *label, *compact;
  };
  static constexpr YunLabel names[] = {
      {"yuncontext", "ctx", "ctx"},    {"yunwiki", "wiki", "wk"},
      {"yunskills", "skills", "sk"},   {"yunpowers", "powers", "pw"},
      {"yuncomponents", "comp", "cp"}, {"yunusnotes", "notes", "nt"},
      {"yunuschrome", "chrome", "ch"}};
  // Prefer all workers plus every service. Shorten labels before paging names.
  bool overflow = false;
  if (state != "idle" || !requests.empty() || !yun.empty()) {
    for (int level = 0; level < 4; ++level) {
      Fields left{{80, (level < 2 ? "Main "s : "M"s) + calls("main")}}, right;
      const auto sep = pair{245, level == 0 ? "  │  "s : " │ "s};
      right.push_back(sep);
      right.emplace_back(111, "Yun");
      for (auto [key, label, compact] : names) {
        auto n = yun.value(key, 0ULL);
        right.emplace_back(n ? 117 : 248,
                           " "s + (level < 2 ? label : compact) + to_string(n));
      }
      for (auto role : {"decision"s, "embedding"s, "review"s}) {
        bool dec = role == "decision", emb = role == "embedding";
        if (!dec && !emb && !requests.contains(role))
          continue;
        auto usage = services.value(role, Json::object());
        auto label = dec ? "Dec" : emb ? "Emb" : "Rev";
        right.push_back(sep);
        right.emplace_back(
            dec   ? 177
            : emb ? 114
                  : 215,
            (level < 2 ? string(label) + " " : string(label, 1)) + calls(role));
        if (level == 2 && (dec || emb)) {
          right.emplace_back(
              250, " " + number(usage, "input") +
                       (emb ? "t" : "↑" + number(usage, "output") + "↓"));
        } else if (level <= 1 && (dec || emb || level == 0)) {
          string tokens = number(usage, "input") +
                          (emb ? "t" : "↑ " + number(usage, "output") + "↓");
          right.emplace_back(250, " " + tokens);
          bool pending =
              requests.value(role, 0.) >
              usage.value("rounds", 0.) + usage.value("unpriced_requests", 0.);
          right.emplace_back(
              222, pending && usage.empty() ? " …" : " " + amount(usage));
        }
      }
      size_t shown = 0;
      for (const auto &id : order) {
        const auto &agent = team.at(id);
        auto status = agent.value("status", "");
        auto name = fit(agent.value("id", ""), level == 0 ? 24 : 12);
        auto type = agent.value("specialist", "general");
        auto tag = type.substr(0, level == 0 ? type.size() : 3);
        if (level == 1 && (type == "skeptic" || type == "planner"))
          tag = type.substr(0, 4);
        string counts = to_string(agent.value("calls", 0ULL)) + "/" +
                        to_string(agent.value("tools", 0ULL));
        string mark = status == "running"     ? "…"
                      : status == "failed"    ? "!"
                      : status == "fulfilled" ? "✓"
                                              : "×";
        auto part = name + "·" + tag + " " + counts + mark;
        auto space = shown == 0 ? sep : pair{245, level < 2 ? "  "s : " "s};
        if (size(left) + cells(space.second + part) + size(right) +
                (shown + 1 < order.size() ? 5 : 0) >
            w)
          break;
        left.push_back(space);
        left.emplace_back(status_color(status), part);
        ++shown;
      }
      overflow = shown < order.size();
      if ((overflow && (level < 2 || (level == 2 && !shown))) ||
          (size(left) + size(right) > w && level < 3))
        continue;
      if (overflow)
        left.emplace_back(247, " +" + to_string(order.size() - shown));
      if (size(left) + size(right) > w) {
        left = {{37, "M" + calls("main")},
                {177, " D" + calls("decision")},
                {114, " E" + calls("embedding")},
                {215, " R" + calls("review")}};
        string counts;
        for (auto &entry : names)
          counts += " " + to_string(yun.value(entry.key, 0ULL));
        left.emplace_back(111, " Yun" + counts);
      } else
        left.insert(left.end(), right.begin(), right.end());
      row(left);
      break;
    }
  }
  string current = data.at("role_models").value("main", model);
  Fields line{{80, state == "idle" ? model_id(current, w)
                                   : "Main     " + model_id(current, w - 9)}};
  auto append = [&](int color, const string &text) {
    if (size(line) + 5 + cells(text) > w)
      return false;
    line.push_back(divider);
    line.emplace_back(color, text);
    return true;
  };
  if (current != model && !append(215, "Next     " + model)) {
    row(line);
    line = {{215, "Next     " + model_id(model, w - 9)}};
  }
  bool common = !order.empty();
  string worker_model = common ? team.at(order.front()).value("model", "") : "";
  for (auto &id : order)
    common &= team.at(id).value("model", "") == worker_model;
  bool shared =
      common && !worker_model.empty() && append(81, "Workers  " + worker_model);
  if (panel == 1) {
    auto workers = config.value("sub_model", "");
    if (!workers.empty() && (!shared || workers != worker_model))
      append(81, "Workers  " + workers);
    for (auto [key, label] :
         {pair{"decision", "Dec  "}, pair{"embedding", "Emb  "},
          pair{"review", "Rev  "}}) {
      string id = config.value(string(key) + "_model", "");
      if (!id.empty())
        append(key == "decision"s    ? 177
               : key == "embedding"s ? 114
                                     : 215,
               string(label) + id);
    }
  }
  row(line);
  if (panel == 1 && !order.empty() && (overflow || !shared || panel_item)) {
    auto &agent = team.at(order.front());
    string status = agent.value("status", "");
    string label = agent.value("id", "") + " · " +
                   agent.value("specialist", "general") + "  " +
                   quantity(agent, "calls", "call") + "  " +
                   quantity(agent, "tools", "tool");
    if (w < 64) {
      label = fit(agent.value("id", ""), 12) + "·" +
              agent.value("specialist", "general").substr(0, 3) + " " +
              to_string(agent.value("calls", 0ULL)) + "/" +
              to_string(agent.value("tools", 0ULL));
    }
    string hint =
        order.size() > 1 &&
                cells(label) + cells(agent.value("model", "")) + 15 <= w
            ? "  Ctrl-N next"
            : "";
    row({{status_color(status), label},
         {81, "  " + model_id(agent.value("model", ""), w - cells(label) - 2)},
         {247, hint}});
  } else if (panel > 1)
    row({{247, panel_line(data, panel, panel_item)}});
  if (!jobs.empty()) {
    const auto &job = jobs.at(panel_item % jobs.size());
    row({{215, "BG " + job.value("id", "")},
         {250, "  " + job.value("role", "") + "  " +
                   to_string(max(0LL, now() - job.value("started_ms", now())) /
                             1000) +
                   "s"},
         {247, "  /jobs  "},
         {252, job.value("command", "")}});
  } else if (busy && panel == 1 && !data.at("tools").empty()) {
    const auto &tool = data.at("tools").back();
    row({{247, "Tool     "},
         {81, tool.value("tool", "") + "  " +
                  to_string(max(0LL, now() - tool.value("started_ms", now())) /
                            1000) +
                  "s"}});
  }
  if (stats.contains("rounds") && !metered) {
    auto usage = meter(stats, model, state == "idle");
    if (cells(usage) > w && state != "idle")
      usage = number(stats, stats.contains("model_requests") ? "model_requests"
                                                             : "rounds") +
              " req  " + number(stats, "input") + "↑ " +
              number(stats, "output") + "↓  cache " + cache(stats);
    row({{248, usage}});
  }
  return rows;
}
// A recovery command must be one line: never interpret a pasted second line
// as part of its ID or action. Keep the whole draft available for correction.
static string retry_error(const string &draft) {
  auto text = trim(draft);
  if (!text.starts_with("/retry") || text.size() <= 6 ||
      text.find_first_of(" \t\r\n", 6) != 6)
    return {};
  if (text.find_first_of("\r\n") != string::npos)
    return "Recovery command contains multiple lines.";
  istringstream fields(text.substr(6));
  string id;
  fields >> id;
  if (id.size() > 12 && id.find_first_not_of("0123456789abcdef") >= 12)
    return "Unexpected text after the recovery ID.";
  return {};
}

static bool incomplete_model(const string &text) {
  auto space = text.find(' ');
  if (space == string::npos || model_key(text.substr(0, space)).empty())
    return false;
  auto arg = trim(text.substr(space + 1));
  auto slash = arg.find('/');
  return slash != string::npos && slash + 1 == arg.size();
}

optional<string> Terminal::prompt(const Json &config, const Journal &journal,
                                  const Json &inventory,
                                  const function<void()> &tick,
                                  const function<string()> &quotas,
                                  const function<bool()> &refresh_menu) {
  string s;
  if (!tty) {
    if (getline(cin, s))
      return s;
    return nullopt;
  }
  if (closed)
    return nullopt;
  DraftStore draft_store(journal);
  HeldDraft held_draft;
  bool recovered = false;
  if (!held.empty()) {
    held_draft = std::move(held.front());
    held.pop_front();
  } else {
    held_draft.text = draft_store.load();
    recovered = !held_draft.text.empty();
  }
  s = std::move(held_draft.text);
  bool held_command = recovered || held_draft.paste ||
                      (!held_draft.model_picker && trim(s).starts_with("/"));
  string checkpoint = s;
  size_t paste_checkpoint = s.size();
  EditorMode::ReadKeys read_keys(*editor);
  Picker picker{Commands(config, journal.id, inventory, &journal)};
  auto &menu = picker.menu;
  picker.hidden = !s.empty() && !held_draft.model_picker;
  if (held_draft.model_picker) {
    picker.update(s, refresh_menu);
    picker.restore(held_draft.highlight);
  }
  bool q_empty = true;
  int pending = -1;
  string last_input, browse;
  vector<string> status, drawn;
  size_t cursor = s.size(), hist = previous.size();
  string draft, utf8_pending = std::move(held_draft.utf8_pending);
  bool paste = held_draft.paste, redraw = true, deferred_enter = false;
  bool overflow = false, pasted_cr = held_draft.pasted_cr;
  bool discard_paste = held_draft.discard_paste;
  long long last = 0;
  int old_width = 0, old_height = 0;
  int rows = 0;
  bool multiline = false;
  auto rewind_prompt = [&]() {
    cout << "\r";
    if (rows)
      cout << "\033[" << rows << "A";
  };
  auto finish = [&]() {
    rewind_prompt();
    cout << "\033[J" << paint(37, "  › ") << safe(redact(s)) << "\n" << flush;
  };
  for (;;) {
    if (stopping) {
      s.clear();
      finish();
      return nullopt;
    }
    int w = width(), h = height();
    bool multiple = s.find('\n') != string::npos;
    if (now() - last >= 2000 || w != old_width || h != old_height ||
        multiline != multiple) {
      multiline = multiple;
      tick();
      auto q = quotas();
      q_empty = q.empty();
      status = footer(config, journal, w);
      status.push_back("  " + paint(247, fit(machine(resources()), w - 3)));
      status.push_back(
          "  " +
          paint(
              q.empty() ? 248 : 173,
              fit(held_command ? "Review held input before submitting"
                  : q.empty()
                      ? (multiline ? "Ctrl-O newline    ↑↓ lines    Enter send"
                         : w < 54
                             ? "Ctrl-D exit  Ctrl-P panels  Ctrl-N next"
                             : "Ctrl-D exit  Ctrl-P panels  Ctrl-N next  ↑↓ "
                               "history")
                      : q,
                  w - 3)));
      if (old_width != w || old_height != h)
        drawn.clear();
      old_width = w;
      old_height = h;
      last = now();
      redraw = true;
    }
    const auto &filter = browse.empty() ? s : browse;
    if (!paste && picker.update(filter, refresh_menu))
      redraw = true;
    if (redraw) {
      if (!browse.empty())
        menu.enter = Enter::select;
      last_input = s;
      vector<string> lines(1);
      int input_row = 0;
      if (multiline && h > 2) {
        // Keep lines adjacent to the caret in view, even after a paste.
        const int limit = min(5, h - 2);
        auto start = cursor ? s.rfind('\n', cursor - 1) : string::npos;
        auto end = s.find('\n', cursor);
        while (int(lines.size()) < limit &&
               (start != string::npos || end != string::npos)) {
          if (start != string::npos &&
              (input_row * 2 < int(lines.size()) || end == string::npos)) {
            auto prev = start ? s.rfind('\n', start - 1) : string::npos;
            auto begin = prev == string::npos ? 0 : prev + 1;
            lines.insert(
                lines.begin(),
                "  " + paint(247, "│ " + fit(s.substr(begin, start - begin),
                                             w - 5)));
            start = prev;
            ++input_row;
          } else {
            auto next = s.find('\n', end + 1);
            lines.push_back(
                "  " + paint(247, "│ " + fit(s.substr(end + 1, next - end - 1),
                                             w - 5)));
            end = next;
          }
        }
      }
      int count = int(menu.items.size());
      int reserve = menu.title.empty() ? 0 : count ? 3 : 1;
      if ((menu.model_choices || menu.role_choices) && count)
        reserve = min(h - 1, 10);
      vector<string> footer;
      for (size_t i = 0; i < status.size() &&
                         int(footer.size()) < h - int(lines.size()) - reserve;
           ++i) {
        if (i + 1 == status.size() && !menu.title.empty() && q_empty)
          continue;
        footer.push_back(status[i]);
      }
      picker.page = append_menu(lines, menu, picker.selected, picker.moved, w,
                                h - int(lines.size()) - int(footer.size()));
      lines.insert(lines.end(), footer.begin(), footer.end());
      // Anchor the editor above its results. Shrinking a filtered list clears
      // stale rows without moving the caret or rewriting the transcript.
      if (lines != drawn || rows != input_row) {
        rewind_prompt();
        for (size_t i = 0; i < lines.size(); ++i) {
          if (i)
            cout << "\r\n";
          if (int(i) == rows || i + 1 == lines.size() || i >= drawn.size() ||
              drawn[i] != lines[i])
            cout << "\033[K" << lines[i];
        }
        cout << "\033[J";
        int below = int(lines.size()) - input_row - 1;
        if (below)
          cout << "\033[" << below << "A";
        rows = input_row;
        drawn = std::move(lines);
      }
      auto [line, position] = browse.empty()
                                  ? editor_line(s, cursor, w - 5)
                                  : editor_line(browse, browse.size(), w - 5);
      cout << "\r\033[K  " << paint(37, line.substr(0, 4)) << line.substr(4)
           << "\r\033[" << 2 + position << "C" << flush;
      redraw = false;
    }
    // A search submitted before discovery finishes still selects a real row.
    // Any further keystroke cancels the pending choice.
    int c = pending >= 0
                ? pending
                : byte(deferred_enter && !menu.waiting_for_match ? 0 : 150);
    pending = -1;
    if (c == -2 && deferred_enter && !menu.waiting_for_match && !interrupted) {
      deferred_enter = false;
      if (!menu.items.empty())
        c = 13;
    }
    if (c != -2 || interrupted)
      deferred_enter = false;
    if (c == -2) {
      if (interrupted) {
        s.clear();
        finish();
        return s;
      }
      continue;
    }
    if (c < 0 || (!paste && c == 4 && s.empty())) {
      finish();
      return nullopt;
    }
    if (!paste && c == 16) {
      panel = (panel + 1) % 8;
      panel_item = 0;
      last = 0;
      redraw = true;
      continue;
    }
    if (!paste && c == 14 && panel) {
      ++panel_item;
      last = 0;
      redraw = true;
      continue;
    }
    bool choosing = !menu.items.empty() && h > 1;
    if (!browse.empty() && c != 27) {
      // A submitted bare model command starts a fresh, empty filter. A new
      // slash command at this prompt is independent of the previous one.
      if (c != '/' && c != 3) {
        s = browse;
        cursor = s.size();
      }
      browse.clear();
    }
    if (c == 27) {
      int k;
      string seq = escape_sequence(k);
      if (seq == "200~") {
        utf8_pending.clear();
        paste = true;
        pasted_cr = false;
      } else if (seq == "201~") {
        utf8_pending.clear();
        paste = false;
        discard_paste = false;
        picker.hidden = true;
        menu = {};
        if (overflow) {
          s.clear();
          finish();
          cout << "  Paste exceeded 65,536 bytes. Input discarded.\n" << flush;
          cursor = 0;
          hist = previous.size();
          overflow = picker.hidden = false;
          rows = 0;
          drawn.clear();
        }
      } else if (!paste) {
        if (seq.empty()) {
          // Esc and the next edit may arrive in the same read window.
          if (k == 13 || k == 10) {
            bool full = false;
            insert_byte(s, cursor, '\n', utf8_pending, full);
          } else
            pending = k;
          if (!browse.empty()) {
            s = browse;
            cursor = s.size();
            browse.clear();
          }
          picker.hidden = true;
          menu = {};
        } else if (picker.navigate(seq)) {
          redraw = true;
        } else if ((seq == "A" || seq == "B") && s.find('\n') != string::npos) {
          cursor = vertical_cursor(s, cursor, seq == "B");
        } else if ((seq == "A" || seq == "B") && menu.title.empty()) {
          if (seq == "A" && hist > 0) {
            if (hist == previous.size())
              draft = s;
            s = previous[--hist];
          } else if (seq == "B" && hist < previous.size())
            s = ++hist == previous.size() ? draft : previous[hist];
          cursor = s.size();
          picker.hidden = true;
          menu = {};
        } else if (edit_key(s, cursor, c, seq) && seq == "3~")
          picker.hidden = false;
      }
    } else if (paste) {
      if (!discard_paste && !(pasted_cr && c == 10) &&
          (c >= 32 || c == 9 || c == 10 || c == 13)) {
        insert_byte(s, cursor, c == 13 ? '\n' : c, utf8_pending, overflow);
      }
      pasted_cr = c == 13;
    } else if (c == 15) {
      bool full = false;
      insert_byte(s, cursor, '\n', utf8_pending, full);
    } else if (c == 9 && s.starts_with("/") && picker.hidden) {
      picker.hidden = false;
      last_input.clear();
    } else if ((c == 13 || c == 10) && !picker.moved &&
               menu.enter == Enter::expand) {
      browse = trim(s) + " ";
      s.clear();
      cursor = 0;
    } else if (c == 9 && !picker.moved && menu.bare_options) {
      s += " ";
      cursor = s.size();
    } else if (c == 3) {
      s.clear();
      held_command = false;
      cursor = 0;
      hist = previous.size();
      menu = {};
      picker.hidden = false;
    } else if (c == 13 || c == 10 || c == 9) {
      if (held_command && (c == 13 || c == 10)) {
        held_command = false;
        if (trim(s).starts_with("/")) {
          finish();
          cout << "  Press Enter again to run the held command.\n" << flush;
          rows = 0;
          drawn.clear();
          last = 0;
          redraw = true;
          continue;
        }
      }
      if (auto error = retry_error(s); c != 9 && !error.empty()) {
        finish();
        cout << "  " << error << " Edit the draft before submitting.\n"
             << flush;
        rows = 0;
        drawn.clear();
        redraw = true;
        continue;
      }
      if (menu.keep_filter && !menu.waiting_for_match)
        continue;
      if (c != 9 && incomplete_model(s) && !(choosing && picker.moved)) {
        finish();
        cout << "  Enter a model ID after the provider slash.\n" << flush;
        rows = 0;
        drawn.clear();
        redraw = true;
        continue;
      }
      if (menu.waiting_for_match && c != 9) {
        deferred_enter = true;
        continue;
      }
      if (choosing && (picker.moved || c == 9 || menu.enter == Enter::select)) {
        auto &choice = menu.items[picker.selected];
        s = choice.line;
        cursor = s.size();
        if (choice.edit || c == 9 ||
            (!picker.moved && (s == "/retry" || s == "/quit" || s == "/exit") &&
             s != last_input)) {
          redraw = true;
          continue;
        }
      } else if (c == 9)
        continue;
      if (s.empty())
        continue;
      finish();
      draft_store.save({});
      previous.push_back(s);
      if (previous.size() > 250)
        previous.erase(previous.begin());
      return s;
    } else if (c >= 32 && c != 127) {
      bool full = false;
      insert_byte(s, cursor, c, utf8_pending, full);
    } else {
      utf8_pending.clear();
      edit_key(s, cursor, c);
    }
    if (s != checkpoint &&
        (!paste || overflow || s.size() >= paste_checkpoint + 1024)) {
      // A partial oversize paste must never become a recoverable submission.
      draft_store.save(overflow ? string{} : s);
      checkpoint = s;
      paste_checkpoint = s.size();
    }
    if (!paste && c != 27 && s != last_input)
      picker.hidden = false;
    redraw = !paste;
  }
}
void Terminal::progress(string who, string what) {
  lock_guard guard(output);
  if (who == "model") {
    if (tty && !shown_models.insert(what).second)
      return;
    auto sep = what.find("  ");
    if (sep != string::npos) {
      who = what.substr(0, sep);
      what.erase(0, sep + 2);
    }
  }
  if (tty)
    cout << "\r\033[J";
  auto label = paint(who == "error"    ? 203
                     : who == "agreed" ? 215
                                       : 37,
                     "  " + safe(redact(who)));
  auto message = safe(redact(what));
  if (tty) {
    replace(message.begin(), message.end(), '\t', ' ');
    auto prefix = string(2 + cells(safe(redact(who))) + 2, ' ');
    auto formatted = wrap_output(message, width() - 1, prefix);
    cerr << label << "  " << formatted.substr(prefix.size()) << "\n" << flush;
    if (live_width == width() && live_height == height())
      cout << live_frame << flush;
    else
      live_frame.clear();
  } else
    cerr << label << "  " << message << "\n" << flush;
}
string
Terminal::await(const Journal &journal, future<string> &job, bool read_keys,
                const Json &config, const Json &inventory,
                const function<bool()> &refresh_menu,
                const function<void(int)> &tick,
                const function<bool(const string &)> &steer,
                const function<bool(const string &, const string &)> &command) {
  using namespace chrono;
  if (!read_keys) {
    for (int frame = 0;
         job.wait_for(milliseconds(125)) != future_status::ready;)
      tick(++frame);
    return job.get();
  }

  EditorMode::ReadKeys keys(*editor);
  struct Draft {
    string text;
    size_t cursor = 0;
    bool overflow = false;
  };
  Draft next, correction;
  DraftStore queued_store(journal);
  string queued_checkpoint;
  size_t queued_paste_checkpoint = 0;
  bool correcting = false, paste = false, pasted_cr = false;
  string utf8_pending;
  int pending = -1;
  Picker picker{Commands(config, journal.id, inventory, &journal)};
  bool expanded = false, deferred = false, pasted = false;
  string pending_provider;
  auto loading = [&] {
    return !pending_provider.empty() && inventory.contains(pending_provider) &&
           inventory.at(pending_provider).contains("loading");
  };
  auto update_picker = [&] {
    picker.update(next.text, refresh_menu);
    if (expanded && picker.menu.enter == Enter::expand)
      picker.menu.enter = Enter::select;
  };
  auto choose = [&](bool tab) {
    if (tab && picker.hidden) {
      picker.hidden = false;
      return;
    }
    if ((picker.hidden || pasted) && !tab &&
        (next.text == "/git decline" ||
         next.text.starts_with("/git approve "))) {
      try {
        if (command("/git", trim(next.text.substr(5)))) {
          next = {};
          pasted = false;
          picker.hidden = false;
        }
      } catch (const exception &e) {
        progress("error", e.what());
      }
      return;
    }
    if (picker.hidden || pasted)
      return;
    update_picker();
    auto &menu = picker.menu;
    if (!picker.moved &&
        ((tab && menu.bare_options) || (!tab && menu.enter == Enter::expand))) {
      next.text = trim(next.text) + " ";
      next.cursor = next.text.size();
      expanded = true;
      return;
    }
    if (menu.keep_filter && !menu.waiting_for_match)
      return;
    if (!tab && menu.waiting_for_match) {
      deferred = true;
      return;
    }
    if (!menu.items.empty() && height() > 1 &&
        (picker.moved || tab || menu.enter == Enter::select)) {
      const auto &choice = menu.items[picker.selected];
      next.text = choice.line;
      next.cursor = next.text.size();
      if (tab || choice.edit)
        return;
    } else if (tab)
      return;
    if (incomplete_model(next.text)) {
      progress("input", "Enter a model ID after the provider slash.");
      return;
    }
    auto space = next.text.find(' ');
    auto name = next.text.substr(0, space);
    string arg = space == string::npos ? "" : trim(next.text.substr(space + 1));
    // Preserve the chosen ID across discovery and wait only for its provider.
    if (!model_key(name).empty() && arg.find('/') != string::npos) {
      pending_provider = arg.substr(0, arg.find('/'));
      if (loading()) {
        deferred = true;
        return;
      }
    }
    try {
      if (!command(name, arg)) {
        picker.hidden = true;
        progress("input", "Command held for review after this turn.");
        return;
      }
      next = {};
      expanded = false;
      picker.commands.invalidate();
      picker.update("", refresh_menu);
    } catch (const exception &e) {
      progress("error", e.what());
    }
  };
  auto handle = [&](int c, bool complete) {
    deferred = false;
    pending_provider.clear();
    auto &draft = correcting ? correction : next;
    if (!correcting && !paste && c != 27 && c != 9 && c != 10 && c != 13) {
      picker.hidden = false;
      if (next.text.empty()) {
        pasted = false;
        expanded = false;
      }
    }
    if (c < 0 || (!paste && c == 4 && !correcting && next.text.empty())) {
      closed = true;
      if (!complete)
        interrupted = 1;
    } else if (c == 27) {
      int trailing;
      auto seq = escape_sequence(trailing);
      if (seq == "200~") {
        utf8_pending.clear();
        if (!correcting) {
          pasted = true;
          picker.hidden = true;
        }
        paste = true;
        pasted_cr = false;
      } else if (seq == "201~") {
        utf8_pending.clear();
        paste = false;
        if (draft.overflow) {
          draft = {};
          progress("input", "Paste exceeded 65,536 bytes. Draft discarded.");
        }
        if (complete)
          correcting = false;
      } else if (!paste && seq.empty()) {
        pending = trailing;
        if (correcting) {
          correcting = false;
          correction = {};
          progress("steering", "Correction discarded");
        } else {
          picker.hidden = true;
          expanded = false;
        }
      } else if (!paste && !correcting && !complete &&
                 next.text.starts_with("/") &&
                 (seq == "A" || seq == "B" || seq == "5~" || seq == "6~")) {
        update_picker();
        if (!picker.navigate(seq) && (seq == "A" || seq == "B"))
          draft.cursor = vertical_cursor(draft.text, draft.cursor, seq == "B");
      } else if (!paste && (seq == "A" || seq == "B") &&
                 draft.text.find('\n') != string::npos)
        draft.cursor = vertical_cursor(draft.text, draft.cursor, seq == "B");
      else if (!paste)
        edit_key(draft.text, draft.cursor, c, seq);
    } else if (paste) {
      if (!(pasted_cr && c == 10) &&
          (c >= 32 || c == 9 || c == 10 || c == 13)) {
        insert_byte(draft.text, draft.cursor, c == 13 ? '\n' : c, utf8_pending,
                    draft.overflow);
      }
      pasted_cr = c == 13;
    } else if (c == 16) {
      panel = (panel + 1) % 8;
      panel_item = 0;
    } else if (c == 14 && panel) {
      ++panel_item;
    } else if (c == 29 && !complete && !interrupted) {
      correcting = true;
    } else if (c == 3 && !complete) {
      correcting = false;
      correction = {};
      interrupted = 1;
    } else if (!complete && !correcting && !interrupted &&
               next.text.starts_with("/") &&
               next.text.find_first_of("\r\n\t") == string::npos &&
               (c == 9 || c == 10 || c == 13)) {
      choose(c == 9);
    } else if (c == 10 || c == 13) {
      if (correcting && !complete && !interrupted) {
        auto text = trim(correction.text);
        if (text.empty())
          return;
        bool accepted;
        try {
          accepted = steer(text);
        } catch (const length_error &e) {
          progress("steering", e.what());
          return;
        }
        if (accepted)
          progress("steering", "Correction queued for this turn");
        else {
          held.push_front(
              {std::move(correction.text), false, false, false, {}});
          progress("steering",
                   "Turn closed. Correction held for the next request");
        }
        correcting = false;
        correction = {};
      }
    } else if (c == 15) {
      bool full = false;
      insert_byte(draft.text, draft.cursor, '\n', utf8_pending, full);
    } else if (c >= 32 && c != 127) {
      bool full = false;
      insert_byte(draft.text, draft.cursor, c, utf8_pending, full);
    } else {
      utf8_pending.clear();
      edit_key(draft.text, draft.cursor, c);
    }
  };

  auto checkpoint_next = [&] {
    if (next.text != queued_checkpoint &&
        (!paste || correcting || next.overflow ||
         next.text.size() >= queued_paste_checkpoint + 1024)) {
      queued_store.save(next.overflow ? string{} : next.text);
      queued_checkpoint = next.text;
      queued_paste_checkpoint = next.text.size();
    }
  };

  auto read = [&](int timeout) {
    if (pending >= 0)
      return exchange(pending, -1);
    return byte(timeout);
  };
  int frame = 0;
  const auto start = steady_clock::now();
  auto refresh = start;
  while (job.wait_for(milliseconds(0)) != future_status::ready) {
    if (steady_clock::now() >= refresh) {
      tick(frame++);
      refresh = steady_clock::now() + milliseconds(125);
    }
    if (!paste) {
      int w = width(), h = height();
      if (!correcting && !pasted)
        update_picker();
      const auto &draft = correcting ? correction : next;
      bool slash = !correcting && next.text.starts_with("/") && !pasted &&
                   !picker.hidden;
      string label = correcting ? (w < 25 ? "Edit" : "Correction")
                     : slash    ? ""
                                : (w < 25 ? "Next" : "Next request");
      label = fit(label, w - 8);
      if (!label.empty())
        label += " ";
      auto [line, pos] =
          editor_line(draft.text, draft.cursor, w - cells(label) - 5);
      vector<string> lines{"  " + paint(37, label) + line};
      string help =
          correcting ? "Enter queue  Esc discard"
          : w >= 76
              ? "Ctrl-] steer   / commands   Ctrl-P panels   Ctrl-C cancel"
          : w >= 47 ? "Ctrl-] steer   / commands"
                    : "Ctrl-] steer";
      if (!correcting && !slash && next.text.empty() && w >= 35)
        lines.front() += paint(247, fit("  " + help, w - cells(label) - 5));
      else if (correcting || !slash)
        lines.push_back("  " + paint(247, fit(help, w - 3)));
      auto seconds =
          duration_cast<chrono::seconds>(steady_clock::now() - start).count();
      auto rows = footer(config, journal, w, seconds);
      int room = max(0, h - int(lines.size()));
      if (slash && !picker.menu.title.empty()) {
        int desired = picker.menu.model_choices || picker.menu.role_choices
                          ? min(10, max(1, room - 1))
                      : room >= 5 ? 3
                                  : 1;
        int reserve = min(int(rows.size()), max(0, room - desired));
        picker.page = append_menu(lines, picker.menu, picker.selected,
                                  picker.moved, w, room - reserve);
      }
      for (auto &row : rows)
        if (int(lines.size()) < h)
          lines.push_back(std::move(row));
      string screen = "\r\033[J" + lines.front();
      for (size_t i = 1; i < lines.size() && int(i) < h; ++i)
        screen += "\r\n" + lines[i];
      auto below = min(h, int(lines.size())) - 1;
      if (below)
        screen += "\033[" + to_string(below) + "A";
      screen += "\r\033[" + to_string(2 + cells(label) + pos) + "C";
      lock_guard guard(output);
      if (live_frame != screen || live_width != w || live_height != h) {
        live_width = w;
        live_height = h;
        live_frame = std::move(screen);
        cout << live_frame << flush;
      }
    }
    if (closed) {
      job.wait_for(milliseconds(125));
      continue;
    }
    bool ready = deferred && !loading() && !picker.menu.waiting_for_match;
    int first = read(ready ? 0 : 125);
    if (first == -2 && ready) {
      deferred = false;
      if ((!pending_provider.empty() || !picker.menu.items.empty()) &&
          !interrupted && job.wait_for(milliseconds(0)) != future_status::ready)
        first = 13;
    }
    for (int c = first, n = 0; c != -2; c = read(0)) {
      handle(c, false);
      checkpoint_next();
      if (closed || ++n == 1024 ||
          job.wait_for(milliseconds(0)) == future_status::ready)
        break;
    }
  }
  // Bytes waiting when the turn closes are still busy input. Do not hand a
  // queued Enter to the ordinary command prompt.
  if (!closed) {
    int count = 0;
    for (int c = read(0); c != -2; c = read(0)) {
      handle(c, true);
      checkpoint_next();
      if (closed)
        break;
      if (++count >= 65536) {
        auto &draft = correcting ? correction : next;
        draft = {};
        if (paste)
          draft.overflow = true;
        else
          tcflush(0, TCIFLUSH);
        progress("input",
                 "Queued input exceeded 65,536 bytes. Draft discarded.");
        break;
      }
    }
  }
  auto preserve = [&](Draft &draft, bool continuing_paste) {
    if (draft.overflow) {
      if (continuing_paste) {
        held.push_front({{}, true, pasted_cr, true, {}});
        progress("input", "Paste exceeded 65,536 bytes. Draft discarded.");
      }
    } else if (!draft.text.empty() || continuing_paste) {
      HeldDraft input{
          std::move(draft.text), continuing_paste, pasted_cr, false, {}};
      if (&draft == &next && !continuing_paste && !pasted && !picker.hidden &&
          !model_key(input.text.substr(0, input.text.find(' '))).empty()) {
        // Keep the open picker across the turn boundary. Never replay Enter
        // from the input queue, a paste or a recovered draft.
        input.model_picker = true;
        if (picker.moved && picker.last == input.text)
          input.highlight = picker.menu.items[picker.selected].line;
      }
      if (continuing_paste)
        input.utf8_pending = std::move(utf8_pending);
      if (continuing_paste)
        held.push_front(std::move(input));
      else
        held.push_back(std::move(input));
    }
  };
  if (!correction.overflow &&
      (!correction.text.empty() || (paste && correcting)))
    progress("steering", "Turn closed. Correction held for the next request");
  preserve(correction, paste && correcting);
  preserve(next, paste && !correcting);
  {
    lock_guard guard(output);
    live_frame.clear();
    cout << "\r\033[J" << flush;
  }
  return job.get();
}
} // namespace mk
