#include "terminal.hpp"
#include "commands.hpp"
#include "profiles.hpp"
#include "session_commands.hpp"
#include "terminal_text.hpp"
#include "version.hpp"
#include <algorithm>
#include <cctype>
#include <cmath>
#include <csignal>
#include <cstdlib>
#include <fcntl.h>
#include <functional>
#include <iostream>
#include <poll.h>
#include <sstream>
#include <string_view>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <termios.h>
#include <thread>
#include <unicode/utf8.h>
#include <unistd.h>
#include <utility>
namespace mk {
using namespace std;
namespace {
using term::T_AMBER;
using term::T_BODY;
using term::T_CREAM;
using term::T_ERR;
using term::T_INFO;
using term::T_KEYCAP;
using term::T_MUTED;
using term::T_OK;
using term::T_SUBTLE;
using term::T_TEAL;
using term::T_TEAL_DEEP;
using term::T_WARN;
using term::amount;
using term::cache;
using term::cells;
using term::decimal;
using term::detect_color_tier;
using term::edit_key;
using term::editor_line;
using term::fg_code;
using term::fit;
using term::hairline_gauge;
using term::insert_byte;
using term::is_hr;
using term::is_table_sep;
using term::model_id;
using term::next_char;
using term::next_word;
using term::number;
using term::paint_tier;
using term::prev_char;
using term::prev_word;
using term::quantity;
using term::repeat_str;
using term::sel_bg_seq;
using term::skip_escape;
using term::split_table_row;
using term::style_hint_keys;
using term::style_inline;
using term::vertical_cursor;
using term::visible_cells;
using term::wrap_output;
using term::wrap_styled_line;
volatile sig_atomic_t g_resized = 0;
volatile sig_atomic_t g_resumed = 0;
volatile sig_atomic_t g_editor_active = 0;
volatile sig_atomic_t g_raw_keys = 0;
termios g_saved_termios{}, g_cmd_termios{}, g_key_termios{};
struct sigaction g_old_winch{}, g_old_tstp{}, g_old_cont{};
bool g_atexit_registered = false;

void emergency_restore() {
  if (!g_editor_active)
    return;
  tcsetattr(0, TCSANOW, &g_saved_termios);
  constexpr char seq[] = "\033[?2026l\033[?2004l\033[0m\033[?25h";
  auto ignored = write(1, seq, sizeof(seq) - 1);
  (void)ignored;
}
void winch_handler(int) { g_resized = 1; }
void tstp_handler(int) {
  int saved_errno = errno;
  if (g_editor_active) {
    tcsetattr(0, TCSANOW, &g_saved_termios);
    constexpr char seq[] =
        "\033[?2026l\033[?2004l\033[0m\033[?25h\033[9999;1H\r\n";
    auto ignored = write(1, seq, sizeof(seq) - 1);
    (void)ignored;
  }
  // A re-raised default SIGTSTP can be discarded in an orphaned PTY
  // process group. Stop only this process, after restoring the terminal.
  raise(SIGSTOP);
  errno = saved_errno;
}
void cont_handler(int) {
  int saved_errno = errno;
  if (g_editor_active) {
    tcsetattr(0, TCSANOW, g_raw_keys ? &g_key_termios : &g_cmd_termios);
    constexpr char seq[] = "\033[?2004h";
    auto ignored = write(1, seq, sizeof(seq) - 1);
    (void)ignored;
  }
  g_resumed = 1;
  g_resized = 1;
  errno = saved_errno;
}
struct HideCursor {
  bool active;
  explicit HideCursor(bool on) : active(on) {
    if (active) {
      cout << "\033[?25l" << flush;
    }
  }
  ~HideCursor() {
    if (active) {
      cout << "\033[?25h" << flush;
    }
  }
};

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
string machine(const Json &r, int tier = 0) {
  return term::machine_line(r, width(), tier);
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
// Submitted prompts outlive their session so arrow-key recall works after a
// restart, /new or /resume. Entries are redacted before they reach the disk.
class PromptHistory {
  static constexpr size_t entry_limit = 8192, byte_limit = 256 * 1024;
  fs::path path;
  static vector<string> entries(const Json &saved) {
    vector<string> result;
    const auto rows = saved.value("prompts", Json::array());
    for (const auto &row : rows)
      if (row.is_string() && !row.get_ref<const string &>().empty())
        result.push_back(safe(row.get<string>()));
    return result;
  }

public:
  static constexpr size_t count_limit = 250;
  explicit PromptHistory(const Journal &journal)
      : path(journal.dir / "prompt-history.json") {}
  vector<string> load() const {
    try {
      return entries(read_settings(path));
    } catch (const exception &) {
      // Recall is a convenience. An unreadable file must not block a session.
      error_code ec;
      fs::remove(path, ec);
      return {};
    }
  }
  void add(const string &text) const {
    const auto entry = redact(text);
    if (entry.size() > entry_limit || entry == "/quit" || entry == "/exit")
      return;
    try {
      // Another session may hold the lock. Skip the entry, never the prompt.
      update_settings(
          path,
          [&](Json &saved) {
            auto rows = entries(saved);
            if (!rows.empty() && rows.back() == entry)
              return;
            rows.push_back(entry);
            size_t first = rows.size(), bytes = 0;
            while (first && rows.size() - first < count_limit &&
                   bytes + rows[first - 1].size() <= byte_limit)
              bytes += rows[--first].size();
            rows.erase(rows.begin(), rows.begin() + ptrdiff_t(first));
            saved = {{"prompts", std::move(rows)}};
          },
          true);
    } catch (const exception &) {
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
    string bar;
    if (limit > 0) {
      int pct = clamp(int(round(100.0 * double(used) / double(limit))), 0, 100);
      bar = "  " + hairline_gauge(0, double(used), double(limit), 10) + " " +
            to_string(pct) + "%";
    }
    rows.push_back(
        c.value("role", "") + " " + c.value("model", "") + "  " +
        to_string(used) + "/" + (limit ? to_string(limit) : "?") + " tokens" +
        (limit ? "  " + to_string(max(0LL, limit - used)) + " left" : "") +
        bar + "  " + to_string(c.value("request_bytes", 0LL)) + "/" +
        to_string(c.value("input_limit", 0LL)) + " bytes");
  } else if (panel == 4) {
    title = "Usage";
    double elapsed = stats.value("elapsed_ms", 0.);
    rows.push_back(
        "cache " + cache(stats) + "  " + amount(stats) + "  " +
        number(stats, "rounds") +
        (stats.value("rounds", 0.) == 1 ? " round" : " rounds") +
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

  bool pending_refresh = false;

  bool update(const string &filter, const function<bool()> &refresh) {
    if (hidden || !filter.starts_with("/")) {
      if (filter.starts_with("/") &&
          model_picker(filter.substr(0, filter.find(' '))) && refresh())
        pending_refresh = true;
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
    bool refreshed = model_picker(filter.substr(0, filter.find(' '))) &&
                     (filter != "/model" || now() - model_since >= 100) &&
                     refresh();
    bool updated = refreshed || pending_refresh;
    pending_refresh = false;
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
    g_saved_termios = old;
    g_cmd_termios = commands;
    g_key_termios = keys;
    if (!g_atexit_registered) {
      atexit(emergency_restore);
      g_atexit_registered = true;
    }
    if (tcsetattr(0, TCSANOW, &commands))
      throw runtime_error("Cannot enter editor mode");
    g_editor_active = 1;
    g_raw_keys = 0;

    struct sigaction sa_winch{};
    sa_winch.sa_handler = winch_handler;
    sigemptyset(&sa_winch.sa_mask);
    // Linux poll still wakes on SIGWINCH. Restart blocked terminal writes so
    // a resize under backpressure cannot set a permanent stream failure.
    sa_winch.sa_flags = SA_RESTART;
    sigaction(SIGWINCH, &sa_winch, &g_old_winch);

    struct sigaction sa_tstp{};
    sa_tstp.sa_handler = tstp_handler;
    sa_tstp.sa_flags = SA_RESTART;
    sigemptyset(&sa_tstp.sa_mask);
    sigaddset(&sa_tstp.sa_mask, SIGCONT);
    sigaction(SIGTSTP, &sa_tstp, &g_old_tstp);

    struct sigaction sa_cont{};
    sa_cont.sa_handler = cont_handler;
    sa_cont.sa_flags = SA_RESTART;
    sigemptyset(&sa_cont.sa_mask);
    sigaction(SIGCONT, &sa_cont, &g_old_cont);

    cout << "\033[?2004h" << flush;
  }
  ~EditorMode() {
    g_editor_active = 0;
    g_raw_keys = 0;
    tcsetattr(0, TCSANOW, &old);
    sigaction(SIGWINCH, &g_old_winch, nullptr);
    sigaction(SIGTSTP, &g_old_tstp, nullptr);
    sigaction(SIGCONT, &g_old_cont, nullptr);
    cout << "\033[?2026l\033[?2004l\033[0m\033[?25h" << flush;
  }
  // Keep queued bytes out of the terminal line discipline between prompts.
  // Synchronous commands still receive Ctrl-C as a signal.
  struct ReadKeys {
    const EditorMode &mode;
    explicit ReadKeys(const EditorMode &editor) : mode(editor) {
      g_raw_keys = 1;
      if (tcsetattr(0, TCSANOW, &mode.keys)) {
        g_raw_keys = 0;
        throw runtime_error("Cannot read editor input");
      }
    }
    ~ReadKeys() {
      tcsetattr(0, TCSANOW, &mode.commands);
      g_raw_keys = 0;
    }
  };
};
int byte(int timeout, bool in_sequence = false) {
  using namespace chrono;
  pollfd f = {0, POLLIN, 0};
  auto deadline = in_sequence ? steady_clock::now() + milliseconds(timeout)
                              : steady_clock::time_point{};
  for (;;) {
    int ready = poll(&f, 1, timeout);
    if (ready == 0)
      return -2;
    if (ready > 0) {
      unsigned char c;
      auto n = read(0, &c, 1);
      if (n >= 0)
        return n == 1 ? c : -1;
    }
    if (errno != EINTR)
      return -1;
    // A resize wakes the outer editor immediately. Inside a key or paste
    // delimiter, finish reading the sequence within its original deadline.
    if (!in_sequence || interrupted || stopping)
      return -2;
    timeout = int(ceil<milliseconds>(deadline - steady_clock::now()).count());
    if (timeout <= 0)
      return -2;
  }
}
string escape_sequence(int &trailing) {
  string seq;
  int k = byte(32, true);
  if (k == '[') {
    while (seq.size() < 64 && (k = byte(32, true)) >= 0) {
      seq += char(k);
      if (k >= 0x40 && k <= 0x7E)
        break;
      if (!((k >= 0x30 && k <= 0x3F) || (k >= 0x20 && k <= 0x2F)))
        break;
    }
  } else if (k == 'O') {
    k = byte(32, true);
    if (k >= 0)
      seq += char(k);
  } else if (k == ']') {
    int prev = 0;
    for (int i = 0; i < 256; ++i) {
      k = byte(32, true);
      if (k < 0 || k == '\007')
        break;
      if (prev == '\033' && k == '\\')
        break;
      prev = k;
    }
    trailing = -2;
    return "]";
  }
  trailing = k;
  return seq;
}
// Inside bracketed paste, match only the literal closing delimiter ESC [ 2 0 1 ~
// so OSC/CSI bytes in pasted text cannot swallow it and trap paste mode.
bool paste_end_sequence(int &pending) {
  static constexpr char kEnd[] = "[201~";
  for (size_t i = 0; i < sizeof(kEnd) - 1; ++i) {
    int k = byte(32, true);
    if (k == 27) {
      pending = k;
      return false;
    }
    if (k != kEnd[i])
      return false;
  }
  return true;
}
} // namespace
string meter(const Json &s, const string &model, bool include_cost) {
  return term::meter(s, model, include_cost);
}
string usage_table(const Json &s) { return term::usage_table(s, width()); }
string quota_line(const Json &q) { return term::quota_line(q); }
struct Terminal::Editor : EditorMode {};
struct Terminal::Viewport {
  struct Position {
    size_t line, byte;
    auto operator<=>(const Position &) const = default;
  };
  struct Row {
    Position pos;
    string text;
  };
  struct Line {
    size_t id;
    string text;
  };
  static constexpr size_t byte_limit = 1024 * 1024;
  static constexpr size_t line_limit = 4096;
  static constexpr size_t archive_batch = 64 * 1024;
  deque<Line> history;
  deque<Row> wrapped;
  size_t next_id = 0, stored = 0, archived = 0;
  optional<Position> anchor;
  string session;
  vector<string> dock, drawn;
  int cursor_row = 0, cursor_col = 1, drawn_row = 0, drawn_col = 0;
  int columns = 0, rows = 0, wrap_width = 0;
  size_t top = 0, live = 0, body_height = 0;
  bool started = false;

  void wrap(const Line &line) {
    wrap_styled_line(line.text, wrap_width, [&](size_t start, string text) {
      wrapped.push_back({{line.id, start}, std::move(text)});
    });
  }

  void append(string_view text) {
    if (text.empty())
      return;
    const int w = width(), h = height();
    layout(w, h);
    string pending_archive;
    while (!text.empty()) {
      auto line = text.substr(0, text.find('\n'));
      bool split = line.size() > byte_limit;
      if (split) {
        // A single oversized line still reaches the terminal in bounded chunks.
        size_t end = byte_limit;
        while (end > 0 &&
               (static_cast<unsigned char>(line[end]) & 0xc0) == 0x80)
          --end;
        if (end > 0) {
          auto escape = line.rfind('\033', end - 1);
          if (escape != string_view::npos && skip_escape(line, escape) > end)
            end = escape;
        }
        if (end == 0) {
          if (line[0] == '\033') {
            auto esc_end = skip_escape(line, 0);
            size_t advance =
                esc_end > 0 ? min(esc_end, text.size()) : byte_limit;
            text.remove_prefix(advance);
            continue;
          }
          end = min(line.size(), byte_limit);
        }
        line = line.substr(0, end);
      }
      while ((stored + line.size() > byte_limit ||
              history.size() >= line_limit) &&
             !history.empty()) {
        const auto &oldest = history.front();
        while (!wrapped.empty() && wrapped.front().pos.line == oldest.id) {
          if (oldest.id >= archived) {
            append_archive_row(pending_archive, wrapped.front(), h);
            if (pending_archive.size() >= archive_batch)
              flush_evictions(pending_archive, w, h);
          }
          wrapped.pop_front();
        }
        archived = max(archived, oldest.id + 1);
        stored -= oldest.text.size();
        history.pop_front();
      }
      stored += line.size();
      history.push_back({next_id++, string(line)});
      wrap(history.back());
      text.remove_prefix(line.size() +
                         size_t(!split && line.size() < text.size()));
    }
    flush_evictions(pending_archive, w, h);
    layout(w, h);
  }

  void layout(int w, int h) {
    if (wrap_width != w - 1) {
      wrap_width = w - 1;
      wrapped.clear();
      for (const auto &line : history)
        wrap(line);
    }
    body_height = size_t(max(0, h - int(dock.size()) - int(h > 1)));
    live = wrapped.size() - min(wrapped.size(), body_height);
    top = live;
    if (anchor && !wrapped.empty()) {
      auto after = upper_bound(
          wrapped.begin(), wrapped.end(), *anchor,
          [](Position pos, const Row &row) { return pos < row.pos; });
      top = min(live, size_t(after - wrapped.begin() -
                             int(after != wrapped.begin())));
    }
  }

  bool page(const string &key) {
    if (key != "5~" && key != "6~")
      return false;
    if (!body_height || wrapped.empty())
      return true;
    size_t step = max(size_t(1), body_height - 1);
    auto next = key == "5~" ? top - min(top, step) : min(live, top + step);
    if (next == live)
      anchor.reset();
    else
      anchor = wrapped[next].pos;
    top = next;
    return true;
  }

  static string at(int row, int col = 1) {
    return "\033[" + to_string(row) + ";" + to_string(col) + "H";
  }

  string start_display(int h) {
    if (started)
      return {};
    // Move the shell's visible output into native scrollback before drawing.
    started = true;
    return at(h) + string(size_t(h), '\n');
  }

  static void append_archive_row(string &out, const Row &row, int h) {
    out += at(1) + "\033[0m\033[K" + row.text + at(h) + "\n";
  }

  void flush_evictions(string &out, int w, int h) {
    if (out.empty())
      return;
    cout << "\033[?2026h" << start_display(h) << out;
    if (columns == w && rows == h && !drawn.empty()) {
      // Full-screen scrolling writes to native history. Restore the last
      // frame and caret in the same synchronized update, even when paged up.
      for (int i = 0; i < h; ++i)
        cout << at(i + 1) << "\033[K" << drawn[i];
      cout << at(drawn_row, drawn_col);
    } else
      drawn.clear();
    cout << "\033[?2026l" << flush;
    out.clear();
  }

  string archive_to(size_t boundary, int height) {
    auto row = lower_bound(
        wrapped.begin(), wrapped.end(), archived,
        [](const Row &entry, size_t id) { return entry.pos.line < id; });
    string out;
    for (; row != wrapped.end() && row->pos.line < boundary; ++row)
      append_archive_row(out, *row, height);
    archived = max(archived, boundary);
    return out;
  }

  void select_session(const string &id, int w, int h) {
    if (!session.empty() && session != id) {
      if (started) {
        layout(w, h);
        auto out = archive_to(next_id, h);
        if (!out.empty())
          cout << "\033[?2026h" << out << "\033[?2026l" << flush;
      }
      history.clear();
      wrapped.clear();
      stored = 0;
      anchor.reset();
      dock.clear();
      drawn.clear();
      columns = 0;
    }
    session = id;
  }

  void render(int w, int h, const string &header, bool repaint,
              bool echo_draft) {
    vector<string> frame(size_t(h), string{});
    if (h > 1)
      frame.front() = header;
    for (size_t i = 0; i < body_height && top + i < wrapped.size(); ++i)
      frame[i + size_t(h > 1)] = wrapped[top + i].text;
    copy(dock.begin(), dock.end(), frame.end() - dock.size());
    int dock_row = h - int(dock.size()) + 1;
    int caret_row = clamp(dock_row + cursor_row, 1, h);
    int caret_col = clamp(cursor_col, 1, w);
    bool full = repaint || columns != w || rows != h || drawn.empty();
    string out = start_display(h);
    // Save completed logical lines once as they leave the local live view.
    // Scroll on the primary screen so native copy/scrollback stays usable.
    if (body_height && live && !anchor) {
      auto past = archive_to(wrapped[live].pos.line, h);
      full = full || !past.empty();
      out += past;
    }
    const bool dock_changed =
        full || !equal(dock.begin(), dock.end(), drawn.end() - dock.size());
    int prior_row = 0;
    for (int i = 0; i < h; ++i) {
      if (full || (dock_changed && i + 1 >= dock_row) || drawn[i] != frame[i] ||
          (echo_draft && i + 1 == caret_row)) {
        out += prior_row == i && prior_row ? "\r\n" : at(i + 1);
        out += "\033[K" + frame[i];
        prior_row = i + 1;
      }
    }
    if (!out.empty() || caret_row != drawn_row || caret_col != drawn_col)
      cout << "\033[?2026h" << out << at(caret_row, caret_col) << "\033[?2026l"
           << flush;
    columns = w;
    rows = h;
    drawn_row = caret_row;
    drawn_col = caret_col;
    drawn = std::move(frame);
  }
};
Terminal::Terminal(bool edit) {
  if (!env("MAKORIN_COMPACT").empty())
    panel = 0;
  tty = isatty(0) && isatty(1) && env("TERM") != "dumb";
  const char *nc = getenv("NO_COLOR");
  color = tty && (!nc || !nc[0]);
  const char *rm = getenv("MAKORIN_REDUCED_MOTION");
  auto reduced_motion = [](const char *val) {
    if (!val || !val[0])
      return false;
    string v(val);
    transform(v.begin(), v.end(), v.begin(),
              [](unsigned char ch) { return char(tolower(ch)); });
    return v != "0" && v != "false" && v != "off" && v != "no";
  };
  motion = color && !reduced_motion(rm);
  color_tier = detect_color_tier(color);
  if (tty && edit) {
    editor = make_unique<Editor>();
    viewport = make_unique<Viewport>();
  }
}
Terminal::~Terminal() {
  if (viewport && viewport->started) {
    viewport->anchor.reset();
    draw({}, 0, 1, width(), height(), false);
    cout << Viewport::at(height()) << "\r\n" << flush;
  }
}
void Terminal::draw(vector<string> lines, int cursor_row, int cursor_col,
                    int columns, int rows, bool repaint, bool echo_draft) {
  if (!viewport)
    return;
  const int w = width(), h = height();
  if (columns != w || rows != h) {
    columns = w;
    rows = h;
    repaint = true;
  }
  const int max_dock = max(0, rows - int(rows > 1));
  if (int(lines.size()) > max_dock)
    lines.resize(static_cast<size_t>(max_dock));
  cursor_row = clamp(cursor_row, 0, max(0, int(lines.size()) - 1));
  cursor_col = clamp(cursor_col, 1, max(1, columns));
  viewport->dock = std::move(lines);
  viewport->cursor_row = cursor_row;
  viewport->cursor_col = cursor_col;
  viewport->layout(columns, rows);
  const string logo = columns >= 18 ? "  /\\_/\\  " : "";
  string header =
      tone(T_AMBER, logo) + tone(T_TEAL, fit("Makorin", columns - 1));
  if (columns >= 34)
    header += tone(T_MUTED, "  v" MAKORIN_VERSION);
  int room = columns - 1 - visible_cells(header);
  if (viewport->anchor && room >= 8)
    header += tone(T_AMBER, fit("  PgDn to live", room));
  else if (viewport->live > 0 && room >= 12)
    header += tone(T_MUTED, fit("  PgUp/PgDn transcript", room));
  viewport->render(columns, rows, header, repaint, echo_draft);
}
void Terminal::write_output(const string &text, bool error) {
  if (!viewport) {
    (error ? cerr : cout) << text << flush;
    return;
  }
  viewport->append(text);
  int w = width(), h = height();
  if (viewport->columns == w && viewport->rows == h)
    draw(viewport->dock, viewport->cursor_row, viewport->cursor_col, w, h,
         false);
}
void Terminal::print(const string &text, bool error) {
  lock_guard guard(output);
  write_output(safe(redact(text)), error);
}
bool Terminal::page_transcript(const string &key) {
  lock_guard guard(output);
  if (!viewport)
    return false;
  return viewport->page(key);
}
void Terminal::clear_display() {
  lock_guard guard(output);
  if (viewport)
    viewport->drawn.clear();
  cout << "\033[2J\033[H" << flush;
}
string Terminal::paint(int code, const string &text) const {
  return paint_tier(color_tier, code, text);
}
string Terminal::tone(int code, const string &text) const {
  return paint_tier(color_tier, code, text);
}
string Terminal::sel_bg(const string &text) const {
  if (color_tier <= 0 || text.empty())
    return text;
  return sel_bg_seq(color_tier) + text + "\033[0m";
}
void Terminal::answer(const string &text) {
  lock_guard guard(output);
  auto clean = safe(redact(text));
  if (!color) {
    write_output(clean + "\n");
    return;
  }
  if (clean.empty()) {
    write_output("\n");
    return;
  }
  int w = max(20, width() - 1);
  auto wrap = [&](const string &line, const string &indent) {
    return viewport ? indent + line : wrap_output(line, w, indent);
  };
  ostringstream out;
  vector<string> raw_lines;
  {
    istringstream input(clean);
    string l;
    while (getline(input, l))
      raw_lines.push_back(l);
  }
  out << "\n";
  bool code = false;
  string code_lang;
  for (size_t idx = 0; idx < raw_lines.size(); ++idx) {
    const string &orig = raw_lines[idx];
    if (!code && idx == 0 && orig.starts_with("Unverified · ")) {
      out << wrap(tone(T_WARN, "Unverified") + orig.substr(10), "  ") << "\n";
      continue;
    }
    if (!code && orig.starts_with("Resume with /retry ")) {
      out << wrap(tone(T_TEAL, orig), "  ") << "\n";
      continue;
    }
    if (orig.starts_with("```")) {
      const int bar_w = max(12, min(w - 2, 62));
      if (!code) {
        code = true;
        code_lang = trim(orig.substr(3));
        string hdr = code_lang.empty() ? "  ╭─" : "  ╭─ " + code_lang + " ";
        int fill = max(2, bar_w - cells(hdr));
        out << paint_tier(color_tier, T_SUBTLE, hdr + repeat_str("─", fill))
            << "\n";
      } else {
        code = false;
        int fill = max(2, bar_w - 3);
        out << paint_tier(color_tier, T_SUBTLE, "  ╰" + repeat_str("─", fill))
            << "\n";
      }
      continue;
    }
    if (code) {
      out << "  " << paint_tier(color_tier, T_BODY, orig) << "\n";
      continue;
    }
    // Markdown pipe table
    if (orig.find('|') != string::npos && idx + 1 < raw_lines.size() &&
        is_table_sep(raw_lines[idx + 1])) {
      vector<vector<string>> table;
      table.push_back(split_table_row(orig));
      size_t end = idx + 2;
      while (end < raw_lines.size() &&
             raw_lines[end].find('|') != string::npos &&
             !trim(raw_lines[end]).empty()) {
        table.push_back(split_table_row(raw_lines[end]));
        ++end;
      }
      size_t ncols = 0;
      for (const auto &r : table)
        ncols = max(ncols, r.size());
      vector<int> colw(ncols, 0);
      for (const auto &r : table)
        for (size_t c = 0; c < r.size(); ++c)
          colw[c] = max(colw[c], cells(r[c]));
      for (size_t r = 0; r < table.size(); ++r) {
        string row_str = "  ";
        for (size_t c = 0; c < ncols; ++c) {
          if (c)
            row_str += paint_tier(color_tier, T_SUBTLE, " │ ");
          string val = c < table[r].size() ? table[r][c] : "";
          int pad = max(0, colw[c] - cells(val));
          if (r == 0)
            row_str += "\033[1m" + paint_tier(color_tier, T_CREAM, val) +
                       string(pad, ' ') + "\033[0m";
          else
            row_str += style_inline(color_tier, val) + string(pad, ' ');
        }
        out << row_str << "\n";
        if (r == 0) {
          string sep = "  ";
          for (size_t c = 0; c < ncols; ++c) {
            if (c)
              sep += "─┼─";
            for (int k = 0; k < colw[c]; ++k)
              sep += "─";
          }
          out << paint_tier(color_tier, T_SUBTLE, sep) << "\n";
        }
      }
      idx = end - 1;
      continue;
    }
    string line = orig;
    replace(line.begin(), line.end(), '\t', ' ');
    if (is_hr(line)) {
      string rule;
      int len = max(4, min(w - 4, 60));
      for (int i = 0; i < len; ++i)
        rule += "─";
      out << "  " << paint_tier(color_tier, T_SUBTLE, rule) << "\n";
      continue;
    }
    if (line.starts_with('#')) {
      auto n = line.find_first_not_of('#');
      if (n != string::npos && n <= 6 && line[n] == ' ') {
        string text_part = line.substr(n + 1);
        if (n == 1) {
          string styled = "\033[1m" +
                          paint_tier(color_tier, T_TEAL, text_part) + "\033[0m";
          out << wrap(styled, "  ") << "\n";
          string ul;
          int ulen = min(w - 4, max(4, cells(text_part)));
          for (int i = 0; i < ulen; ++i)
            ul += "─";
          out << "  " << paint_tier(color_tier, T_SUBTLE, ul) << "\n";
        } else if (n == 2) {
          string styled = paint_tier(color_tier, T_TEAL, "▸ ") + "\033[1m" +
                          paint_tier(color_tier, T_CREAM, text_part) + "\033[0m";
          out << wrap(styled, "  ") << "\n";
        } else {
          string styled = "\033[1m" +
                          paint_tier(color_tier, T_TEAL_DEEP, text_part) +
                          "\033[0m";
          out << wrap(styled, "  ") << "\n";
        }
        continue;
      }
    }
    if (line.starts_with("> ")) {
      string styled = style_inline(color_tier, line.substr(2));
      out << wrap(styled, "  " + paint_tier(color_tier, T_TEAL, "│") + " ")
          << "\n";
      continue;
    }
    if (line.starts_with("- ") || line.starts_with("* ")) {
      string styled = paint_tier(color_tier, T_AMBER, "• ") +
                      style_inline(color_tier, line.substr(2));
      out << wrap(styled, "  ") << "\n";
      continue;
    }
    if (line.size() >= 3 && isdigit(static_cast<unsigned char>(line[0]))) {
      size_t d = line.find_first_not_of("0123456789");
      if (d != string::npos && d + 1 < line.size() && line[d] == '.' &&
          line[d + 1] == ' ') {
        string num = line.substr(0, d + 1);
        string styled = paint_tier(color_tier, T_TEAL, num + " ") +
                        style_inline(color_tier, line.substr(d + 2));
        out << wrap(styled, "  ") << "\n";
        continue;
      }
    }
    out << wrap(style_inline(color_tier, line), "  ") << "\n";
  }
  write_output(std::move(out).str());
}
void Terminal::selection(const string &label, const string &model) {
  lock_guard guard(output);
  const bool wrap = tty && cells(label) + cells(model) + 4 >= width();
  write_output("  " + label + (wrap ? "\n  " : "  ") + safe(redact(model)) +
               "\n");
}
void Terminal::welcome(const Journal &j, const string &model) {
  lock_guard guard(output);
  previous = editor ? PromptHistory(j).load() : vector<string>{};
  held.clear();
  shown_models.clear();
  if (viewport)
    viewport->select_session(j.id, width(), height());
  ostringstream out;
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
    int right_room = max(8, w - 18);
    string rule;
    for (int i = 0; i < min(right_room, 44); ++i)
      rule += "─";
    vector<string> labels;
    if (w >= 54) {
      string title =
          color ? "\033[1m" + tone(T_TEAL, "MAKORIN") + "\033[0m  " +
                      tone(T_AMBER, "v" MAKORIN_VERSION) +
                      (w >= 78 ? "   " + tone(T_MUTED, "C++20 · Linux · MCP")
                               : "")
                : "MAKORIN  v" MAKORIN_VERSION;
      string cmds = color
                        ? tone(T_KEYCAP, "/goal") + "  " +
                              tone(T_KEYCAP, "/models") + "  " +
                              tone(T_KEYCAP, "/resume") + "  " +
                              tone(T_KEYCAP, "/usage") + "  " +
                              tone(T_KEYCAP, "/help")
                        : "/goal  /models  /resume  /usage  /help";
      labels = {title,
                color ? tone(T_SUBTLE, rule) : rule,
                (color ? tone(T_MUTED, "dir    ") : "dir    ") +
                    tone(T_TEAL, fit(path, max(1, right_room - 7))),
                (color ? tone(T_MUTED, "model  ") : "model  ") +
                    tone(T_BODY, model_id(model, max(1, right_room - 7))),
                cmds};
    } else {
      labels = {tone(T_AMBER, "M A K O R I N   /   " MAKORIN_VERSION), "",
                tone(T_TEAL, fit(path, right_room)), "",
                tone(T_MUTED, "/goal /model /usage /help")};
    }
    out << "\n";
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
      string art_rows;
      for (int i = 0; i < 5; i++) {
        int fox_tone = i == 2 ? T_AMBER : i == 3 ? T_CREAM : i == 1 ? T_TEAL_DEEP : T_TEAL;
        art_rows += tone(fox_tone, pose[i]) + "  " + labels[i] + "\n";
      }
      return art_rows;
    };
    if (motion && viewport && !viewport->started && height() >= 9) {
      HideCursor guard_cursor(true);
      pollfd input{0, POLLIN, 0};
      for (int t = 0; t < 5; ++t) {
        auto first = viewport->next_id;
        viewport->append(frame(t));
        draw({}, 0, 1, width(), height(), false);
        while (!viewport->history.empty() &&
               viewport->history.back().id >= first) {
          viewport->stored -= viewport->history.back().text.size();
          viewport->history.pop_back();
        }
        while (!viewport->wrapped.empty() &&
               viewport->wrapped.back().pos.line >= first)
          viewport->wrapped.pop_back();
        bool skip = poll(&input, 1, t == 3 ? 100 : 66) != 0;
        if (skip)
          break;
      }
    }
    out << frame(5);
  } else
    out << "Makorin " MAKORIN_VERSION "  " << safe(path) << "\n"
        << safe(model) << "  /help\n";
  out << "\n  " << tone(T_TEAL, "makorin resume") << (w < 46 ? "\n  " : " ")
      << j.id << "\n\n";
  const auto hist = j.snapshot_history();
  if (!hist.empty()) {
    auto preview = hist.back().value("content", "");
    out << "  " << (color ? tone(T_TEAL, "│ ") : "") << tone(T_TEAL, "resumed")
        << "  " << (tty ? fit(preview, w - 15) : safe(clipped(preview, 350)))
        << "\n";
  }
  const auto pend = j.snapshot_pending();
  if (!pend.empty())
    out << "  " << (color ? tone(T_AMBER, "│ ") : "") << "Unfinished request  "
        << safe(clipped(pend, 260)) << "\n  "
        << (color ? tone(T_AMBER, "│ ") : "")
        << "Inspect /history before /retry\n";
  write_output(std::move(out).str());
}
int Terminal::append_menu(vector<string> &lines, const Menu &menu,
                          size_t selected, bool moved, int w, int space) const {
  const int count = int(menu.items.size());
  if (!count || space < 1) {
    if (space > 0 && !menu.title.empty())
      lines.push_back("  " + tone(T_TEAL, fit(menu.title, w - 3)));
    return 1;
  }
  const bool framed = color && w >= 32;
  const int inner_w = framed ? w - 5 : w - 3;
  vector<string> hints;
  string bottom_hint_raw;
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
            ? "↑↓ then Enter to choose   Space to filter   Tab fill   Esc hide"
            : filter + "   ↑↓ move  Tab fill  Enter " + enter + "  Esc hide";
    if (framed) {
      bottom_hint_raw = fit(help, max(1, inner_w - 4));
      --space;
    } else {
      if (cells(help) > w - 3) {
        help = opening ? "↑↓ then Enter to choose" : filter + "  ↑↓ move";
        if (space >= 6) {
          hints.push_back("  " + tone(T_MUTED, fit(help, w - 3)));
          --space;
          help = opening ? "Space to filter  Esc hide"
                         : "Tab fill  Enter " + enter + "  Esc hide";
        } else if (!opening)
          help += "  Enter " + enter;
      }
      hints.push_back("  " + tone(T_MUTED, fit(help, w - 3)));
      --space;
    }
  }
  // Expand the focused route in place. Prefer wrapping at a namespace
  // boundary so the release suffix stays together on narrow terminals.
  vector<string> preview;
  const auto &choice = menu.items[selected];
  if (menu.model_choices && !choice.edit && space >= 4 &&
      cells(choice.name) > inner_w - 2 && w >= 18) {
    const int room = max(4, inner_w - 4);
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
  const int max_page = height() > 32 ? 10 : 7;
  int page = min({max_page, count, space - int(space >= 2)});
  int first = clamp(int(selected) - page / 2, 0, count - page);
  if (space >= 2) {
    string pos = "  Row " + to_string(selected + 1) + "/" + to_string(count);
    if (page < count)
      pos += first == 0              ? "  ↓ more"
             : first + page == count ? "  ↑ more"
                                     : "  ↑↓ more";
    if (cells(pos) > w - 10)
      pos.clear();
    if (framed) {
      string header =
          " " + fit(menu.title, max(1, inner_w - 4 - cells(pos))) + pos + " ";
      int dash = max(0, inner_w - 1 - cells(header));
      lines.push_back("  " + tone(T_SUBTLE, "╭─") + tone(T_TEAL, header) +
                      tone(T_SUBTLE, repeat_str("─", dash) + "╮"));
    } else {
      lines.push_back("  " +
                      tone(T_TEAL, fit(menu.title, w - 3 - cells(pos)) + pos));
    }
  }
  int column = menu.label_width + 15 <= w ? menu.label_width : 0;
  for (int i = first; i < first + page; ++i)
    column = max(column, cells(menu.items[i].name));
  if (menu.detail_width && w >= 26)
    column = min(column, max(4, inner_w - 4 -
                                    (w >= menu.detail_width + 25
                                         ? menu.detail_width
                                         : 10)));
  int thumb_pos = 0;
  if (count > page && page > 1)
    thumb_pos = clamp(int(selected) * (page - 1) / max(1, count - 1), 0,
                      page - 1);
  for (int i = first; i < first + page; ++i) {
    const auto &item = menu.items[i];
    const bool active = i == int(selected);
    const bool current = item.name == menu.current ||
                         (item.name == "off" && menu.current == "inherit main");
    int available = min(column, max(1, inner_w - 2));
    string label = menu.model_choices ? model_id(item.name, available)
                                      : fit(item.name, available);
    string rborder;
    if (framed) {
      bool thumb = (count > page) && (i - first == thumb_pos);
      rborder = thumb ? tone(T_TEAL, "┃") : tone(T_SUBTLE, "│");
    }
    if (active && !preview.empty()) {
      for (size_t part = 0; part < preview.size(); ++part) {
        string prefix = part ? "  " : "› ";
        string body = prefix + preview[part] + (current && !part ? " ✓" : "");
        if (framed) {
          int pad = max(0, inner_w - cells(body));
          lines.push_back("  " + tone(T_SUBTLE, "│") + sel_bg_seq(color_tier) +
                          fg_code(color_tier, T_AMBER, true) + prefix +
                          preview[part] +
                          (current && !part
                               ? fg_code(color_tier, T_OK, false) + " ✓"
                               : "") +
                          string(pad, ' ') + "\033[0m" + rborder);
        } else {
          lines.push_back(tone(T_AMBER, "  " + prefix + preview[part]) +
                          (current && !part ? tone(T_OK, " ✓") : ""));
        }
      }
      continue;
    }
    int indent = column + 2;
    string content;
    string content_plain;
    if (inner_w - indent >= 10) {
      int room = max(1, inner_w - indent - 2);
      auto detail = room < menu.detail_width
                        ? fit(item.detail, min(room, 10))
                        : item.detail;
      string dtxt =
          menu.role_choices ? model_id(detail, room) : fit(detail, room);
      int gap = max(1, indent - cells(label));
      string pfx = active ? "› " : "  ";
      content_plain = pfx + label + string(gap, ' ') + dtxt;
      if (framed && active) {
        content = sel_bg_seq(color_tier) + fg_code(color_tier, T_AMBER, true) +
                  pfx + label + string(gap, ' ') +
                  fg_code(color_tier, current ? T_OK : T_BODY, false) + dtxt +
                  string(max(0, inner_w - cells(content_plain)), ' ') +
                  "\033[0m";
      } else {
        content = (active ? tone(T_AMBER, pfx + label) : pfx + label) +
                  string(gap, ' ') + tone(current ? T_OK : T_MUTED, dtxt);
      }
    } else if (current && w >= 14) {
      string pfx = active ? "› " : "  ";
      string mlabel = model_id(item.name, max(1, inner_w - 4));
      content_plain = pfx + mlabel + " ✓";
      if (framed && active) {
        content = sel_bg_seq(color_tier) + fg_code(color_tier, T_AMBER, true) +
                  pfx + mlabel + fg_code(color_tier, T_OK, false) + " ✓" +
                  string(max(0, inner_w - cells(content_plain)), ' ') +
                  "\033[0m";
      } else {
        content = (active ? tone(T_AMBER, pfx) : pfx) + mlabel +
                  tone(T_OK, " ✓");
      }
    } else {
      string pfx = active ? "› " : "  ";
      content_plain = pfx + label;
      if (framed && active) {
        content = sel_bg_seq(color_tier) + fg_code(color_tier, T_AMBER, true) +
                  pfx + label +
                  string(max(0, inner_w - cells(content_plain)), ' ') +
                  "\033[0m";
      } else {
        content = active ? tone(T_AMBER, pfx + label) : pfx + label;
      }
    }
    if (framed) {
      int pad = active ? 0 : max(0, inner_w - cells(content_plain));
      lines.push_back("  " + tone(T_SUBTLE, "│") + content + string(pad, ' ') +
                      rborder);
    } else {
      lines.push_back("  " + content);
    }
  }
  if (framed && !bottom_hint_raw.empty()) {
    string styled_hints =
        " " + style_hint_keys(color_tier, bottom_hint_raw, max(1, inner_w - 2)) +
        " ";
    int dash = max(0, inner_w - 1 - visible_cells(styled_hints));
    lines.push_back("  " + tone(T_SUBTLE, "╰─") + styled_hints +
                    tone(T_SUBTLE, repeat_str("─", dash) + "╯"));
  } else {
    lines.insert(lines.end(), hints.begin(), hints.end());
  }
  return page;
}
vector<string> Terminal::footer(const Json &config, const Journal &journal,
                                int width, long long elapsed, int spin) const {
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
  const string work_mode = data.value("work_mode", "build");
  const string agent_profile = data.value("agent_profile", "default");
  const auto &todos = data.at("todos");
  const string tasks = todo_badge(todos);
  Fields status_tokens;
  if (work_mode == "plan")
    status_tokens.emplace_back(T_AMBER, "[PLAN]");
  // Human mode runs plain input as a command, so never leave it implicit.
  if (const auto mode = config.value("execution_mode", "yolo");
      mode == "human" || mode == "confirm") {
    if (!status_tokens.empty())
      status_tokens.emplace_back(T_MUTED, " ");
    status_tokens.emplace_back(T_AMBER,
                               mode == "human" ? "[HUMAN]" : "[CONFIRM]");
  }
  if (!agent_profile.empty() && agent_profile != "default") {
    if (!status_tokens.empty())
      status_tokens.emplace_back(T_MUTED, " ");
    status_tokens.emplace_back(T_TEAL, "@" + agent_profile);
  }
  if (!tasks.empty()) {
    if (!status_tokens.empty())
      status_tokens.emplace_back(T_MUTED, " ");
    status_tokens.emplace_back(T_INFO, tasks);
    for (const auto &task : todos) {
      if (!task.is_object() || task.value("status", "") != "in_progress")
        continue;
      auto label = task.value("active_form", task.value("content", ""));
      const int room = min(44, w - size(status_tokens) - 3);
      if (!label.empty() && room >= 8)
        status_tokens.emplace_back(T_BODY, " · " + fit(redact(label), room));
      break;
    }
  }
  bool placed_status = false;
  bool metered = false;
  if (state != "idle") {
    static const char *braille[] = {"⠋", "⠙", "⠹", "⠸", "⠼",
                                    "⠴", "⠦", "⠧", "⠇", "⠏"};
    string glyph;
    int gcol = T_AMBER;
    if (state == "running") {
      glyph = (spin >= 0 && motion) ? string(braille[spin % 10]) + " "
              : (color ? "● " : "");
      gcol = T_AMBER;
    } else if (state == "complete") {
      glyph = color ? "✓ " : "";
      gcol = T_OK;
    } else {
      glyph = color ? "× " : "";
      gcol = T_ERR;
    }
    Fields headline{{gcol, glyph + phase},
                    {T_BODY, "  " + clock},
                    {T_AMBER, "  " + cost}};
    string bg = jobs.empty() ? "" : "  BG " + to_string(jobs.size());
    if (!busy && data.value("open_requests", 0ULL))
      bg += "  " + number(data, "open_requests") + " pending";
    if (!busy && total == "0" && panel != 4)
      workers.clear();
    if (!workers.empty() && size(headline) + cells(workers + bg) + 3 > w)
      workers = "Workers " + active + "/" + total;
    if (size(headline) + cells(workers + bg) + 3 > w) {
      if (size(headline) > w) {
        row({headline[0], headline[1]});
        headline = {{222, cost}};
      }
      row(headline);
      if (!workers.empty() || !bg.empty())
        row({{81, workers}, {215, bg}});
    } else {
      if (!workers.empty())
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
      if (!status_tokens.empty() &&
          size(headline) + 5 + size(status_tokens) <= w) {
        headline.push_back(divider);
        headline.insert(headline.end(), status_tokens.begin(),
                        status_tokens.end());
        placed_status = true;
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
      {"yuncomponents", "comp", "cp"}, {"yunreadyuse", "ready", "ru"},
      {"yunusnotes", "notes", "nt"},
      {"yunuschrome", "chrome", "ch"}};
  // Show active services in the working view. The full team breakdown stays
  // available on the team panel, with a separate usage panel for solo turns.
  bool overflow = false;
  Fields brief;
  bool detailed = panel == 4 || (panel == 1 && !order.empty() && w >= 150);
  if (!detailed &&
      (!yun.empty() || !order.empty() || requests.contains("decision") ||
       requests.contains("review") || requests.contains("embedding"))) {
    if (!order.empty()) {
      size_t running = 0;
      for (const auto &id : order)
        if (team.at(id).value("status", "") == "running")
          ++running;
      const auto &agent = team.at(order.front());
      string summary = fit(agent.value("id", ""), 14) + " · " +
                       agent.value("specialist", "general") + " " +
                       agent.value("status", "");
      if (order.size() > 1) {
        if (running > 1)
          summary += " (" + to_string(running) + " running)";
        summary += " +" + to_string(order.size() - 1);
      }
      brief.emplace_back(T_TEAL, summary);
    }
    if (!yun.empty()) {
      if (!brief.empty())
        brief.push_back(divider);
      brief.emplace_back(T_MUTED, "Yun");
      for (auto [key, label, compact] : names) {
        auto count = yun.value(key, 0ULL);
        if (count)
          brief.emplace_back(T_BODY, "  "s + (w < 60 ? compact : label) + " " +
                                         to_string(count));
      }
    }
    for (auto role : {"decision"s, "embedding"s, "review"s}) {
      if (!requests.contains(role))
        continue;
      if (!brief.empty())
        brief.push_back(divider);
      brief.emplace_back(T_MUTED, role + " " + calls(role));
      if (services.contains(role) && w >= 90)
        brief.emplace_back(T_BODY, " " + amount(services.at(role)));
    }
  } else if (detailed &&
             (state != "idle" || !requests.empty() || !yun.empty())) {
    for (int level = 0; level < 4; ++level) {
      Fields left{{80, (level < 2 ? "Main "s : "M"s) + calls("main")}}, right;
      const auto sep = pair{245, level == 0 ? "  │  "s : " │ "s};
      right.push_back(sep);
      right.emplace_back(T_MUTED, "Yun");
      for (auto [key, label, compact] : names) {
        auto n = yun.value(key, 0ULL);
        right.emplace_back(n ? T_TEAL : T_SUBTLE,
                           " "s + (level < 2 ? label : compact) + to_string(n));
      }
      for (auto role : {"decision"s, "embedding"s, "review"s}) {
        bool dec = role == "decision", emb = role == "embedding";
        if (!dec && !emb && !requests.contains(role))
          continue;
        auto usage = services.value(role, Json::object());
        auto label = dec ? "Dec" : emb ? "Emb" : "Rev";
        right.push_back(sep);
        right.emplace_back(T_MUTED,
                           (level < 2 ? string(label) + " " : string(label, 1)) +
                               calls(role));
        if (level == 2 && (dec || emb)) {
          right.emplace_back(
              T_BODY, " " + number(usage, "input") +
                          (emb ? "t" : "↑" + number(usage, "output") + "↓"));
        } else if (level <= 1 && (dec || emb || level == 0)) {
          string tokens = number(usage, "input") +
                          (emb ? "t" : "↑ " + number(usage, "output") + "↓");
          right.emplace_back(T_BODY, " " + tokens);
          bool pending =
              requests.value(role, 0.) >
              usage.value("rounds", 0.) + usage.value("unpriced_requests", 0.);
          right.emplace_back(
              T_AMBER, pending && usage.empty() ? " …" : " " + amount(usage));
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
        left = {{T_TEAL, "M" + calls("main")},
                {T_MUTED, " D" + calls("decision")},
                {T_MUTED, " E" + calls("embedding")},
                {T_MUTED, " R" + calls("review")}};
        string counts;
        for (auto &entry : names)
          counts += " " + to_string(yun.value(entry.key, 0ULL));
        left.emplace_back(T_TEAL, " Yun" + counts);
      } else
        left.insert(left.end(), right.begin(), right.end());
      row(left);
      break;
    }
  }
  string current = data.at("role_models").value("main", model);
  if (!placed_status && !status_tokens.empty()) {
    if (!brief.empty() && size(brief) + 5 + size(status_tokens) > w)
      row(status_tokens);
    else {
      if (!brief.empty())
        brief.push_back(divider);
      brief.insert(brief.end(), status_tokens.begin(), status_tokens.end());
    }
  }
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
  if (detailed) {
    auto workers = config.value("sub_model", "");
    if (!workers.empty() && (!shared || workers != worker_model))
      append(81, "Workers  " + workers);
    for (auto [key, label] :
         {pair{"decision", "Dec  "}, pair{"embedding", "Emb  "},
          pair{"review", "Rev  "}}) {
      string id = config.value(string(key) + "_model", "");
      if (!id.empty())
        append(T_MUTED, string(label) + id);
    }
  }
  if (!brief.empty() && size(line) + 5 + size(brief) <= w) {
    line.push_back(divider);
    line.insert(line.end(), brief.begin(), brief.end());
    brief.clear();
  }
  row(line);
  if (state != "idle" || stats.contains("rounds")) {
    const auto &mcp = data.at("mcp_tools");
    string counts = "Tools " + number(stats, "tools") + "  MCP " +
                    number(data, "mcp_calls") + "  Decisions " +
                    number(stats, "decisions") + " / " + calls("decision") +
                    " calls";
    if (cells(counts) > w)
      counts = "T " + number(stats, "tools") + "  MCP " +
               number(data, "mcp_calls") + "  Dec " +
               number(stats, "decisions") + "/" + calls("decision");
    Fields activity{{T_MUTED, counts}};
    vector<pair<string, size_t>> ordered;
    ordered.reserve(mcp.size());
    for (const auto &[name, count] : mcp.items())
      ordered.emplace_back(name, count.get<size_t>());
    size_t shown_mcp = 0;
    for (size_t idx = 0; idx < ordered.size(); ++idx) {
      const auto &[name, count] = ordered[idx];
      auto part = "  " + name + " " + to_string(count);
      size_t rest = ordered.size() - idx - 1;
      string more = rest ? " +" + to_string(rest) : "";
      if (size(activity) + cells(part) + cells(more) <= w) {
        activity.emplace_back(T_TEAL, part);
        ++shown_mcp;
      } else {
        break;
      }
    }
    if (shown_mcp < ordered.size()) {
      string more = " +" + to_string(ordered.size() - shown_mcp);
      if (size(activity) + cells(more) <= w)
        activity.emplace_back(T_MUTED, more);
    }
    row(activity);
    // Keep the amount intact when abbreviating a long model identifier.
    const auto &providers = data.at("provider_totals");
    const auto &models = data.at("model_totals");
    auto spend = [&](const Json &entries, string label, int max_rows) {
      vector<pair<const string *, const Json *>> ordered_entries;
      ordered_entries.reserve(entries.size());
      for (const auto &[name, ledger] : entries.items())
        ordered_entries.emplace_back(&name, &ledger);
      if (label == "Spend")
        stable_partition(ordered_entries.begin(), ordered_entries.end(),
                         [&](const auto &item) {
                           return *item.first == current ||
                                  *item.first == model;
                         });
      Fields fields{{T_MUTED, label}};
      int remaining = max_rows;
      size_t shown = 0;
      for (const auto &[name_ptr, ledger_ptr] : ordered_entries) {
        const string &name = *name_ptr;
        const Json &ledger = *ledger_ptr;
        string price = " " + amount(ledger);
        string marker = shown + 1 < ordered_entries.size()
                            ? " +" + to_string(ordered_entries.size() - shown - 1)
                            : "";
        int limit = w - cells(label + price + marker) - 2;
        if (limit < 4)
          break;
        string part = "  " + model_id(redact(name), limit);
        if (size(fields) + cells(part + price + marker) > w) {
          if (--remaining == 0)
            break;
          row(fields);
          fields = {{T_MUTED, string(label.size(), ' ')}};
        }
        fields.emplace_back(T_BODY, part);
        fields.emplace_back(T_AMBER, price);
        ++shown;
      }
      if (shown < ordered_entries.size()) {
        string more = " +" + to_string(ordered_entries.size() - shown);
        if (size(fields) + cells(more) <= w)
          fields.emplace_back(T_MUTED, more);
      }
      if (fields.size() > 1)
        row(fields);
    };
    if (providers.size() > 1)
      spend(providers, "Providers", 1);
    if (models.size() > 1)
      spend(models, "Spend", 2);
  }
  if (!brief.empty())
    row(brief);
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
  } else if (panel == 2 && data.at("tools").empty()) {
    row({{T_MUTED, "Tools  " + quantity(stats, "tools", "call") +
                       "  ·  /history for details"}});
  } else if (panel > 1 && (panel != 6 || busy))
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
    row({{T_MUTED, "Running  "},
         {T_BODY, tool.value("preview", tool.value("tool", ""))}});
  }
  if (stats.contains("rounds") && !metered) {
    auto usage = meter(stats, model, state == "idle");
    if (cells(usage) > w && state != "idle")
      usage = number(stats, stats.contains("model_requests") ? "model_requests"
                                                             : "rounds") +
              " req  " + number(stats, "input") + "↑ " +
              number(stats, "output") + "↓  cache " + cache(stats);
    row({{T_MUTED, usage}});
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

// A leading path such as /home/me/app is text, not a command.
static bool slash_command(const string &text) {
  if (!text.starts_with("/") || text.find_first_of("\r\n") != string::npos)
    return false;
  const auto name = text.substr(1, text.find_first_of(" \t") - 1);
  return name.find('/') == string::npos;
}

void Terminal::restore_draft(string text) {
  if (!trim(text).empty())
    held.push_front({std::move(text), false, false, false, {}});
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
  const bool submit_now = held_draft.submit && !trim(s).empty();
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
  string last_input;
  bool expanded = false;
  vector<string> status;
  size_t cursor = s.size(), hist = previous.size();
  string draft, utf8_pending = std::move(held_draft.utf8_pending);
  bool paste = held_draft.paste, redraw = true, deferred_enter = false;
  bool overflow = false, pasted_cr = held_draft.pasted_cr;
  bool discard_paste = held_draft.discard_paste;
  long long last = 0;
  int old_width = 0, old_height = 0;
  bool multiline = false;
  string last_quota;
  size_t last_inv_sig = 0;
  auto inv_digest = [&]() {
    size_t h = 1469598103934665603ULL;
    auto mix = [&](size_t v) {
      h ^= v;
      h *= 1099511628211ULL;
    };
    if (inventory.is_object()) {
      for (const auto &[k, v] : inventory.items()) {
        mix(std::hash<string>{}(k));
        if (v.is_object()) {
          mix(size_t(v.contains("loading")));
          mix(size_t(v.contains("error")));
          mix(v.contains("ids") && v["ids"].is_array() ? v["ids"].size() : 0);
          mix(v.contains("metadata") && v["metadata"].is_object()
                  ? v["metadata"].size()
                  : 0);
        }
      }
    }
    return h;
  };
  auto finish = [&]() {
    lock_guard guard(output);
    if (s.empty())
      return;
    string out;
    if (s.find('\n') != string::npos) {
      istringstream in(safe(redact(s)));
      string l;
      bool first = true;
      while (getline(in, l)) {
        out += (first ? tone(T_TEAL, "  › ") : tone(T_SUBTLE, "  │ ")) + l +
               "\n";
        first = false;
      }
    } else {
      out = tone(T_TEAL, "  › ") + safe(redact(s)) + "\n";
    }
    viewport->append(out);
    vector<string> dock{string{}};
    int w = width(), h = height();
    int room = max(1, h - int(h > 1) - int(h >= 4));
    for (const auto &row : status)
      if (int(dock.size()) < room)
        dock.push_back(row);
    draw(std::move(dock), 0, 1, w, h, false);
  };
  if (submit_now && !stopping) {
    finish();
    string remaining;
    for (const auto &entry : held) {
      if (!entry.submit && !entry.discard_paste && !entry.text.empty()) {
        remaining = entry.text;
        break;
      }
    }
    draft_store.save(remaining);
    return s;
  }
  for (;;) {
    if (stopping) {
      s.clear();
      finish();
      return nullopt;
    }
    int w = width(), h = height();
    bool resized_now = g_resized || g_resumed || w != old_width || h != old_height;
    if (g_resized || g_resumed) {
      g_resized = 0;
      g_resumed = 0;
    }
    bool multiple = s.find('\n') != string::npos;
    tick();
    auto q_now = quotas();
    auto inv_sig = inv_digest();
    if (now() - last >= 2000 || resized_now || multiline != multiple ||
        q_now != last_quota || inv_sig != last_inv_sig) {
      multiline = multiple;
      last_quota = q_now;
      last_inv_sig = inv_sig;
      const auto &q = q_now;
      q_empty = q.empty();
      status = footer(config, journal, w);
      if (panel == 6) {
        auto r = resources();
        double used_mib = r.value("ram_used_mib", 0.);
        double total_mib = r.value("ram_total_mib", 0.);
        double disk_mib = r.value("disk_free_mib", 0.);
        if (color && w >= 72 && total_mib > 0) {
          string c = r.at("cpu_percent").is_number()
                         ? to_string(r.at("cpu_percent").get<int>()) + "%"
                         : "…";
          string left = "System  CPU " + c + "   RAM " +
                        decimal(used_mib / 1024) + "/" +
                        decimal(total_mib / 1024) + " GiB ";
          string right = "   disk " + decimal(disk_mib / 1024) + " GiB free";
          if (cells(left) + 10 + cells(right) <= w - 3)
            status.push_back("  " + tone(T_MUTED, left) +
                             hairline_gauge(color_tier, used_mib, total_mib,
                                            10) +
                             tone(T_MUTED, right));
          else
            status.push_back(
                "  " + tone(T_MUTED, fit("System  " + machine(r, 0), w - 3)));
        } else {
          status.push_back(
              "  " + tone(T_MUTED, fit("System  " + machine(r, 0), w - 3)));
        }
      }
      if (held_command) {
        status.push_back(
            "  " + tone(T_AMBER, fit("Review held input before submitting", w - 3)));
        if (!q.empty())
          status.push_back("  " + tone(T_AMBER, fit(q, w - 3)));
      } else if (!q.empty()) {
        status.push_back("  " + tone(T_AMBER, fit(q, w - 3)));
      } else {
        string hint_raw =
            multiline ? "Ctrl-O newline  ↑↓ lines  Enter send"
            : w < 54  ? "Ctrl-D exit  Ctrl-P panels  Ctrl-N next"
                      : "Ctrl-D exit  Ctrl-P panels  Ctrl-N next  ↑↓ history";
        status.push_back("  " +
                         style_hint_keys(color_tier, hint_raw, w - 3, true));
      }
      old_width = w;
      old_height = h;
      last = now();
      redraw = true;
    }
    if (!paste && picker.update(s, refresh_menu))
      redraw = true;
    if (redraw) {
      if (expanded && menu.enter == Enter::expand)
        menu.enter = Enter::select;
      last_input = s;
      const int room = max(
          1, h - int(h > 1) - int(h >= 11 || (h >= 4 && menu.title.empty())));
      const bool use_top_rule =
          color && w >= 30 && room >= 5 && (multiline || panel != 1);
      vector<string> lines(1);
      int input_row = 0;
      if (use_top_rule) {
        string badge;
        if (multiline) {
          size_t line_no = 1 + size_t(count(s.begin(), s.begin() + cursor, '\n'));
          size_t total_lines = 1 + size_t(count(s.begin(), s.end(), '\n'));
          badge = "─ L" + to_string(line_no) + "/" + to_string(total_lines) + " ─";
        } else if (panel != 1) {
          static const char *pnames[] = {"Compact", "Team", "Tools", "Context",
                                         "Usage", "Decisions", "System", "History"};
          badge = string("─ ") + pnames[panel % 8] + " [Ctrl-P] ─";
        }
        int rlen = min(28, w - 3);
        int blen = cells(badge);
        int dashes = max(0, rlen - blen);
        string rule;
        for (int i = 0; i < dashes; ++i)
          rule += "─";
        lines.insert(lines.begin(), "  " + tone(T_SUBTLE, rule) + tone(T_MUTED, badge));
        input_row = 1;
      }
      if (multiline && h > 2) {
        // Keep lines adjacent to the caret in view, even after a paste.
        const int limit = min(5, max(1, room - 2));
        auto start = cursor ? s.rfind('\n', cursor - 1) : string::npos;
        auto end = s.find('\n', cursor);
        while (int(lines.size()) - (use_top_rule ? 1 : 0) < limit &&
               (start != string::npos || end != string::npos)) {
          int mlines = int(lines.size()) - (use_top_rule ? 1 : 0);
          if (start != string::npos &&
              ((input_row - (use_top_rule ? 1 : 0)) * 2 < mlines ||
               end == string::npos)) {
            auto prev = start ? s.rfind('\n', start - 1) : string::npos;
            auto begin = prev == string::npos ? 0 : prev + 1;
            lines.insert(
                lines.begin() + (use_top_rule ? 1 : 0),
                "  " + tone(T_MUTED, "│ " + fit(s.substr(begin, start - begin),
                                                w - 5)));
            start = prev;
            ++input_row;
          } else {
            auto next = s.find('\n', end + 1);
            lines.push_back(
                "  " + tone(T_MUTED, "│ " + fit(s.substr(end + 1, next - end - 1),
                                                w - 5)));
            end = next;
          }
        }
      }
      if (color && !use_top_rule && w >= 30 && room >= 6 && menu.title.empty())
        lines.push_back("  " + tone(T_SUBTLE, repeat_str("─", w - 3)));
      int count = int(menu.items.size());
      int reserve = menu.title.empty() ? 0 : count ? 3 : 1;
      if ((menu.model_choices || menu.role_choices) && count)
        reserve = min(room - int(lines.size()) - 1, 10);
      if (!status.empty() && room > int(lines.size()))
        reserve = min(reserve, room - int(lines.size()) - 1);
      vector<string> footer;
      for (size_t i = 0;
           i < status.size() &&
           int(footer.size()) < room - int(lines.size()) - max(0, reserve);
           ++i) {
        if (i + 1 == status.size() && !menu.title.empty() && q_empty)
          continue;
        footer.push_back(status[i]);
      }
      picker.page = append_menu(lines, menu, picker.selected, picker.moved, w,
                                room - int(lines.size()) - int(footer.size()));
      lines.insert(lines.end(), footer.begin(), footer.end());
      auto [line, position] = editor_line(s, cursor, w - 5);
      lines[input_row] =
          "  " + tone(T_TEAL, line.substr(0, 4)) + line.substr(4);
      {
        lock_guard guard(output);
        draw(std::move(lines), input_row, 3 + position, w, h, resized_now,
             true);
      }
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
    if (!paste && c == 12) {
      clear_display();
      last = 0;
      redraw = true;
      continue;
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
    // A slash at the untouched, expanded prompt begins a new command.
    if (expanded && c == '/') {
      s.clear();
      cursor = 0;
    }
    if (c != 27)
      expanded = false;
    if (c == 27) {
      auto end_paste = [&]() {
        utf8_pending.clear();
        paste = false;
        discard_paste = false;
        picker.hidden = true;
        menu = {};
        if (overflow) {
          s.clear();
          finish();
          print("  Input discarded. Paste over 65,536 bytes.\n");
          cursor = 0;
          hist = previous.size();
          overflow = picker.hidden = false;
        }
      };
      if (paste) {
        if (paste_end_sequence(pending)) {
          expanded = false;
          end_paste();
        }
      } else {
        int k;
        string seq = escape_sequence(k);
        if (seq != "A" && seq != "B" && seq != "5~" && seq != "6~" &&
            seq != "200~")
          expanded = false;
        if (seq == "200~") {
          utf8_pending.clear();
          paste = true;
          pasted_cr = false;
        } else if (seq == "201~") {
          end_paste();
        } else if (seq.empty()) {
          // Esc and the next edit may arrive in the same read window.
          if (k == 13 || k == 10) {
            bool full = false;
            insert_byte(s, cursor, '\n', utf8_pending, full);
          } else if (k == 127 || k == 8) {
            auto p = prev_word(s, cursor);
            s.erase(p, cursor - p);
            cursor = p;
          } else if (k == 'b') {
            cursor = prev_word(s, cursor);
          } else if (k == 'f') {
            cursor = next_word(s, cursor);
          } else if (k >= 0)
            pending = k;
          if (k != 'b' && k != 'f' && k != 127 && k != 8 && k != 13 && k != 10) {
            picker.hidden = true;
            menu = {};
          }
        } else if (seq == "]" || seq == "I" || seq == "O") {
          // Ignore OSC replies and focus in/out events.
        } else if (seq.starts_with("<")) {
          if (seq.starts_with("<64;") && seq.ends_with("M") &&
              !menu.items.empty()) {
            picker.navigate("A");
            redraw = true;
          } else if (seq.starts_with("<65;") && seq.ends_with("M") &&
                     !menu.items.empty()) {
            picker.navigate("B");
            redraw = true;
          }
        } else if (seq == "13;2u" || seq == "27;2;13~") {
          bool full = false;
          insert_byte(s, cursor, '\n', utf8_pending, full);
        } else if (seq == "Z") {
          if (!menu.items.empty()) {
            picker.navigate("A");
            redraw = true;
          } else {
            panel = (panel + 7) % 8;
            panel_item = 0;
            last = 0;
            redraw = true;
          }
        } else if (picker.navigate(seq) || page_transcript(seq)) {
          redraw = true;
        } else if (size_t moved; (seq == "A" || seq == "B") &&
                                 s.find('\n') != string::npos &&
                                 (moved = vertical_cursor(s, cursor,
                                                          seq == "B")) !=
                                     cursor) {
          cursor = moved;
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
          ((c >= 32 && c != 127) || c == 9 || c == 10 || c == 13)) {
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
      s = trim(s) + " ";
      cursor = s.size();
      expanded = true;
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
          print("  Press Enter again to run the held command.\n");
          last = 0;
          redraw = true;
          continue;
        }
      }
      if (auto error = retry_error(s); c != 9 && !error.empty()) {
        finish();
        print("  " + error + " Edit the draft before submitting.\n");
        redraw = true;
        continue;
      }
      if (menu.keep_filter && !menu.waiting_for_match)
        continue;
      if (c != 9 && incomplete_model(s) && !(choosing && picker.moved)) {
        finish();
        print("  Enter a model ID after the provider slash.\n");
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
      if (previous.empty() || previous.back() != s) {
        previous.push_back(s);
        PromptHistory(journal).add(s);
      }
      if (previous.size() > PromptHistory::count_limit)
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
    if (tty &&
        (what.starts_with("worker-") || !shown_models.insert(what).second))
      return;
    auto sep = what.find("  ");
    if (sep != string::npos) {
      who = what.substr(0, sep);
      what.erase(0, sep + 2);
    }
  }
  bool failed_tool = who == "failed" || who.starts_with("failed/");
  bool tool = failed_tool || who == "tool" || who.starts_with("tool/");
  if (tty && tool) {
    auto split = what.find("  ");
    string action = safe(redact(what.substr(0, split)));
    string detail = split == string::npos ? "" : what.substr(split + 2);
    int w = width();
    int column = max(1, min(w - 3, w < 60 ? 10 : 12));
    auto slash = who.find('/');
    string owner = slash == string::npos
                       ? ""
                       : fit(redact(who.substr(slash + 1)), 12) + " · ";
    // Tool summaries occupy one row. Keep the operation, then its arguments.
    // The journal and /history retain the complete command.
    string lead = "  ";
    auto name = fit(action, max(1, column - (failed_tool ? 4 : 2)));
    if (failed_tool)
      name = "× " + name;
    string text = owner + safe(redact(detail));
    int accent = failed_tool                                ? T_ERR
                 : action == "edit" || action == "parallel" ? T_TEAL
                                                            : T_MUTED;
    what = fit(text, max(1, w - column - 3));
    who = string(max(0, column - 2 - cells(name)), ' ') + name;
    write_output(lead + tone(accent, who) + "  " + what + "\n", true);
  } else {
    string glyph;
    int wtone = T_TEAL;
    if (color) {
      if (who == "error" || who == "err") {
        glyph = "× ";
        wtone = T_ERR;
      } else if (who == "fallback" || who == "input" || who == "steering") {
        glyph = "! ";
        wtone = T_WARN;
      } else if (who == "you") {
        glyph = "› ";
      } else if (who == "agreed") {
        glyph = "✓ ";
        wtone = T_OK;
      } else if (who == "model" || who == "main" || who == "decision") {
        glyph = "· ";
        wtone = T_TEAL;
      } else {
        glyph = "▸ ";
        wtone = T_INFO;
      }
    }
    auto label = tone(wtone, "  " + glyph + safe(redact(who)));
    auto message = safe(redact(what));
    if (tty && !viewport) {
      replace(message.begin(), message.end(), '\t', ' ');
      auto prefix =
          string(2 + cells(glyph) + cells(safe(redact(who))) + 2, ' ');
      auto formatted = wrap_output(message, width() - 1, prefix);
      write_output(label + "  " + formatted.substr(prefix.size()) + "\n", true);
    } else
      write_output(label + "  " + message + "\n", true);
  }
}
string
Terminal::await(const Journal &journal, future<string> &job, bool read_keys,
                const Json &config, const Json &inventory,
                const function<bool()> &refresh_menu,
                const function<void(int)> &tick,
                const function<bool(const string &)> &steer,
                const function<bool(const string &, const string &)> &command,
                const function<string()> &quotas) {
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
         next.text.starts_with("/git approve ") ||
         next.text == "/plan decline" ||
         next.text.starts_with("/plan approve ") ||
         next.text == "/approve" || next.text == "/approve confirm" ||
         next.text == "/reject" || next.text.starts_with("/reject ") ||
         next.text == "/yolo" || next.text == "/human" ||
         next.text == "/mode yolo" || next.text == "/mode human")) {
      const auto space = next.text.find(' ');
      const string name = next.text.substr(0, space);
      const string arg =
          space == string::npos ? "" : trim(next.text.substr(space + 1));
      try {
        if (command(name, arg)) {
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
      auto end_paste = [&]() {
        utf8_pending.clear();
        paste = false;
        if (draft.overflow) {
          draft = {};
          progress("input", "Paste exceeded 65,536 bytes. Draft discarded.");
        }
        if (complete)
          correcting = false;
      };
      if (paste) {
        if (paste_end_sequence(pending))
          end_paste();
      } else {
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
          end_paste();
        } else if (seq.empty()) {
          if (trailing == 13 || trailing == 10) {
            bool full = false;
            insert_byte(draft.text, draft.cursor, '\n', utf8_pending, full);
          } else if (trailing == 127 || trailing == 8) {
            auto p = prev_word(draft.text, draft.cursor);
            draft.text.erase(p, draft.cursor - p);
            draft.cursor = p;
          } else if (trailing == 'b') {
            draft.cursor = prev_word(draft.text, draft.cursor);
          } else if (trailing == 'f') {
            draft.cursor = next_word(draft.text, draft.cursor);
          } else {
            if (trailing >= 0)
              pending = trailing;
            if (correcting) {
              correcting = false;
              correction = {};
              progress("steering", "Correction discarded");
            } else {
              picker.hidden = true;
              expanded = false;
            }
          }
        } else if (seq == "]" || seq == "I" || seq == "O") {
          // Ignore OSC replies and focus events.
        } else if (seq.starts_with("<")) {
          if (!correcting && !complete && !picker.menu.items.empty()) {
            if (seq.starts_with("<64;") && seq.ends_with("M"))
              picker.navigate("A");
            else if (seq.starts_with("<65;") && seq.ends_with("M"))
              picker.navigate("B");
          }
        } else if (seq == "13;2u" || seq == "27;2;13~") {
          bool full = false;
          insert_byte(draft.text, draft.cursor, '\n', utf8_pending, full);
        } else if (seq == "Z") {
          if (!correcting && !complete && !picker.menu.items.empty())
            picker.navigate("A");
          else {
            panel = (panel + 7) % 8;
            panel_item = 0;
          }
        } else if (!correcting && !complete && next.text.starts_with("/") &&
                   (seq == "A" || seq == "B" || seq == "5~" || seq == "6~")) {
          update_picker();
          if (!picker.navigate(seq) && !page_transcript(seq))
            draft.cursor = vertical_cursor(draft.text, draft.cursor, seq == "B");
        } else if (page_transcript(seq)) {
          // Keep completed output and future progress in the same transcript.
        } else if ((seq == "A" || seq == "B") &&
                   draft.text.find('\n') != string::npos)
          draft.cursor = vertical_cursor(draft.text, draft.cursor, seq == "B");
        else
          edit_key(draft.text, draft.cursor, c, seq);
      }
    } else if (paste) {
      if (!(pasted_cr && c == 10) &&
          ((c >= 32 && c != 127) || c == 9 || c == 10 || c == 13)) {
        insert_byte(draft.text, draft.cursor, c == 13 ? '\n' : c, utf8_pending,
                    draft.overflow);
      }
      pasted_cr = c == 13;
    } else if (c == 12) {
      clear_display();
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
               slash_command(next.text) &&
               next.text.find_first_of("\r\n\t") == string::npos &&
               (c == 9 || c == 10 || c == 13)) {
      choose(c == 9);
    } else if (c == 10 || c == 13) {
      // Enter always sends. A running turn reads the message at its next safe
      // boundary. Once the turn stops listening it becomes the next request.
      auto text = trim(draft.text);
      if (text.empty() || draft.overflow ||
          (!correcting && slash_command(text)))
        return;
      bool accepted = false;
      if (!complete && !interrupted) {
        try {
          accepted = steer(text);
        } catch (const length_error &e) {
          progress("steering", e.what());
          return;
        }
      }
      if (previous.empty() || previous.back() != text) {
        previous.push_back(text);
        PromptHistory(journal).add(text);
      }
      if (accepted)
        progress("you", "Sent to this turn  " + clipped(text, 400));
      else {
        held.push_back({text, false, false, false, {}});
        held.back().submit = true;
        progress("you", "Turn closed. Your message is the next request.");
      }
      draft = {};
      correcting = false;
      pasted = false;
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
      bool repaint = g_resized || g_resumed;
      if (repaint) {
        g_resized = 0;
        g_resumed = 0;
      }
      if (!correcting && !pasted)
        update_picker();
      const auto &draft = correcting ? correction : next;
      bool slash = !correcting && next.text.starts_with("/") && !pasted &&
                   !picker.hidden;
      string label = correcting ? (w < 25 ? "Edit" : "Correction")
                     : slash    ? ""
                                : (w < 25 ? "Next" : "Follow-up");
      label = fit(label, w - 8);
      if (!label.empty())
        label += " ";
      auto [line, pos] =
          editor_line(draft.text, draft.cursor, w - cells(label) - 5);
      vector<string> lines{"  " + tone(T_TEAL, label) + line};
      int input_row = 0;
      int limit = max(1, h - int(h > 1) - int(h >= 11 || (h >= 4 && !slash)));
      if (draft.text.find('\n') != string::npos && h > 2) {
        const int mlimit = min(4, max(1, limit - 2));
        auto pstart = draft.cursor ? draft.text.rfind('\n', draft.cursor - 1)
                                   : string::npos;
        auto pend = draft.text.find('\n', draft.cursor);
        while (int(lines.size()) < mlimit &&
               (pstart != string::npos || pend != string::npos)) {
          if (pstart != string::npos &&
              (input_row * 2 < int(lines.size()) || pend == string::npos)) {
            auto prev =
                pstart ? draft.text.rfind('\n', pstart - 1) : string::npos;
            auto begin = prev == string::npos ? 0 : prev + 1;
            lines.insert(
                lines.begin(),
                "  " + tone(T_MUTED,
                            "│ " + fit(draft.text.substr(begin, pstart - begin),
                                       w - 5)));
            pstart = prev;
            ++input_row;
          } else {
            auto nxt = draft.text.find('\n', pend + 1);
            lines.push_back(
                "  " + tone(T_MUTED,
                            "│ " + fit(draft.text.substr(pend + 1, nxt - pend - 1),
                                       w - 5)));
            pend = nxt;
          }
        }
      }
      if (color && w >= 30 && limit >= 6 && !slash)
        lines.push_back("  " + tone(T_SUBTLE, repeat_str("─", w - 3)));
      string help =
          correcting ? "Enter send  Esc discard"
          : w >= 76
              ? "Enter send to this turn  / commands  Ctrl-P panels  Ctrl-C cancel"
          : w >= 47 ? "Enter send to this turn  / commands"
                    : "Enter send";
      auto seconds =
          duration_cast<chrono::seconds>(steady_clock::now() - start).count();
      auto rows = footer(config, journal, w, seconds, frame);
      int room = max(0, limit - int(lines.size()));
      if (slash && !picker.menu.title.empty()) {
        int desired = picker.menu.model_choices || picker.menu.role_choices
                          ? min(10, max(1, room - 1))
                      : room >= 5 ? 3
                                  : 1;
        int reserve = min(int(rows.size()), max(min(1, room), room - desired));
        picker.page = append_menu(lines, picker.menu, picker.selected,
                                  picker.moved, w, room - reserve);
      }
      for (auto &row : rows)
        if (int(lines.size()) < limit)
          lines.push_back(std::move(row));
      if (!slash && quotas) {
        auto q = quotas();
        if (!q.empty() && int(lines.size()) < limit)
          lines.push_back("  " + tone(T_AMBER, fit(q, w - 3)));
      }
      if (!slash && w >= 30 && int(lines.size()) < limit)
        lines.push_back("  " + style_hint_keys(color_tier, help, w - 3));
      {
        lock_guard guard(output);
        draw(std::move(lines), input_row, 3 + cells(label) + pos, w, h,
             repaint);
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
        if (paste) {
          draft.overflow = true;
          progress("input",
                   "Queued input exceeded 65,536 bytes. Draft discarded.");
        } else {
          size_t dropped = 0;
          constexpr size_t drain_cap = 1024 * 1024;
          while (dropped < drain_cap && read(0) != -2)
            ++dropped;
          if (dropped == drain_cap) {
            tcflush(0, TCIFLUSH);
            progress("input",
                     "Queued input exceeded 65,536 bytes. Draft discarded "
                     "(1048576+ extra bytes flushed).");
          } else {
            progress("input",
                     "Queued input exceeded 65,536 bytes. Draft discarded" +
                         (dropped ? " (" + to_string(dropped) +
                                        " extra bytes dropped)."
                                  : "."));
          }
        }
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
  return job.get();
}
} // namespace mk
