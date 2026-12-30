#include "terminal.hpp"
#include "version.hpp"
#include <algorithm>
#include <cmath>
#include <cwchar>
#include <iomanip>
#include <iostream>
#include <poll.h>
#include <sstream>
#include <sys/ioctl.h>
#include <termios.h>
#include <thread>
#include <unistd.h>
namespace mk {
using namespace std;
namespace {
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
  string v = s.contains("cost") ? "$" + decimal(s["cost"], 5) : "";
  if (s.contains("estimated_usd"))
    v += (v.empty() ? "" : " + "s) + "~$" + decimal(s["estimated_usd"], 5);
  if (v.empty()) {
    if (s.value("subscription_calls", 0.) > 0 && !s.contains("unpriced"))
      return "subscription";
    return s.contains("rounds") ? "$?" : "$0";
  }
  if (s.value("unpriced", 0) > 0)
    v += " + ?";
  return v;
}
string number(const Json &s, string k) {
  string v = count_str(s.value(k, 0.));
  if (s.contains(k + "_unknown"))
    return s.contains(k) ? v + "+?" : "?";
  return v;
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
size_t next_char(const string &s, size_t i) {
  if (i < s.size())
    ++i;
  while (i < s.size() && (s[i] & 192) == 128)
    ++i;
  return i;
}
size_t prev_char(const string &s, size_t i) {
  if (i)
    --i;
  while (i && (s[i] & 192) == 128)
    --i;
  return i;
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
struct EditorMode {
  termios old{};
  EditorMode() {
    if (tcgetattr(0, &old))
      throw runtime_error("Cannot read terminal settings");
    auto raw = old;
    raw.c_lflag &= ~(ICANON | ECHO | ISIG | IEXTEN);
    raw.c_iflag &= ~(IXON | ICRNL);
    raw.c_cc[VMIN] = 1;
    raw.c_cc[VTIME] = 0;
    if (tcsetattr(0, TCSANOW, &raw))
      throw runtime_error("Cannot enter editor mode");
    cout << "\033[?2004h";
  }
  ~EditorMode() {
    tcsetattr(0, TCSANOW, &old);
    cout << "\033[?2004l\033[?25h" << flush;
  }
};
int byte(int timeout) {
  pollfd f = {0, POLLIN, 0};
  int ready = poll(&f, 1, timeout);
  if (ready == 0 || (ready < 0 && errno == EINTR))
    return -2;
  unsigned char c;
  return read(0, &c, 1) == 1 ? c : -1;
}
} // namespace
string meter(const Json &s, const string &model) {
  string ctx = !model.empty() && s.value("context_model", "") != model ? "—"
               : s.contains("last_context") && s["last_context"].is_number()
                   ? count_str(s["last_context"])
                   : "—";
  return "r" + number(s, "rounds") + "  in " + number(s, "input") + "  out " +
         number(s, "output") + "  cache " + cache(s) + "  ctx " + ctx + "  " +
         amount(s) + "  sub " + number(s, "subscription_calls");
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
  row({"Usage", amount(s), number(s, "rounds") + " rounds",
       number(s, "turns") + " turns",
       number(s, "subscription_calls") + " subscription calls"});
  row({number(s, "input") + " in", number(s, "output") + " out",
       number(s, "cached") + " cached (" + cache(s) + ")"});
  row({number(s, "tools") + " tools",
       number(s, "tool_failures") + " failed tools",
       number(s, "compactions") + " compactions",
       number(s, "failures") + " errors"});
  if (s.contains("by_model"))
    for (const auto &[model, roles] : s.at("by_model").items()) {
      out << "\n";
      row({model});
      for (const auto &[role, x] : roles.items()) {
        row({"  " + role, number(x, "rounds") + " calls", amount(x),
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
Terminal::Terminal() {
  tty = isatty(0) && isatty(1) && env("TERM") != "dumb";
  color = tty && !getenv("NO_COLOR");
  motion = color && !getenv("MAKORIN_REDUCED_MOTION");
}
string Terminal::paint(int code, const string &text) const {
  return color ? "\033[38;5;" + to_string(code) + "m" + text + "\033[0m" : text;
}
void Terminal::selection(const string &label, const string &model) {
  const bool wrap = tty && cells(label) + cells(model) + 4 >= width();
  cout << "  " << label << (wrap ? "\n  " : "  ") << safe(redact(model))
       << "\n";
}
void Terminal::welcome(const Journal &j, const string &model) {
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
                                    : "/goal    /model    /usage    /help"};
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
optional<string> Terminal::prompt(const string &model, const Journal &journal,
                                  const function<void()> &tick,
                                  const function<string()> &quotas) {
  string s;
  if (!tty) {
    if (getline(cin, s))
      return s;
    return nullopt;
  }
  EditorMode raw;
  size_t cursor = 0, hist = previous.size();
  string draft;
  bool paste = false, redraw = true, overflow = false, pasted_cr = false;
  long long last = 0;
  int old_width = 0;
  int rows = 0;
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
    int w = width();
    if (now() - last >= 2000 || w != old_width) {
      tick();
      auto stats = journal.stats();
      auto q = quotas();
      rewind_prompt();
      cout << "\033[K  " << paint(37, fit(model, w - 3));
      rows = 3;
      if (stats.contains("rounds")) {
        string metrics = meter(stats, model);
        if (cells(metrics) > w - 3) {
          metrics = "r" + number(stats, "rounds") + "  " + amount(stats) +
                    "  cache " + cache(stats);
          auto ctx = stats.find("last_context");
          if (stats.value("context_model", "") == model && ctx != stats.end() &&
              ctx->is_number())
            metrics += "  ctx " + count_str(ctx->get<double>());
        }
        cout << "\n\033[K  " << paint(215, fit(metrics, w - 3));
        ++rows;
      }
      cout << "\n\033[K  " << paint(247, fit(machine(resources()), w - 3))
           << "\n\033[K  "
           << paint(q.empty() ? 245 : 173,
                    fit(q.empty() ? (w < 60 ? "Tab complete    Ctrl-D exit"
                                            : "Tab completes commands    "
                                              "Ctrl-D exits")
                                  : q,
                        w - 3))
           << "\n";
      old_width = w;
      last = now();
      redraw = true;
    }
    if (redraw) {
      string line = s;
      replace(line.begin(), line.end(), '\n', ' ');
      replace(line.begin(), line.end(), '\t', ' ');
      size_t start = cursor;
      int used = 0;
      while (start) {
        auto p = prev_char(line, start);
        int x = cells(string_view(line).substr(p, start - p));
        if (used + x > w - 7)
          break;
        used += x;
        start = p;
      }
      cout << "\r\033[K" << paint(37, start ? "  ‹ " : "  › ")
           << fit(line.substr(start), w - 5) << "\r\033[" << 4 + used << "C"
           << flush;
      redraw = false;
    }
    int c = byte(150);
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
    if (c == 27) {
      string seq;
      int k = byte(32);
      if (k == '[' || k == 'O') {
        while (seq.size() < 10 && (k = byte(32)) >= 0) {
          seq += char(k);
          if (k >= 64)
            break;
        }
      }
      if (seq == "200~") {
        paste = true;
        pasted_cr = false;
      } else if (seq == "201~") {
        paste = false;
        if (overflow) {
          s.clear();
          finish();
          cout << "  Paste exceeded 65,536 bytes. Input discarded.\n" << flush;
          return s;
        }
      } else if (!paste) {
        if (seq == "D")
          cursor = prev_char(s, cursor);
        if (seq == "C")
          cursor = next_char(s, cursor);
        if (seq == "H" || seq == "1~")
          cursor = 0;
        if (seq == "F" || seq == "4~")
          cursor = s.size();
        if (seq == "3~")
          s.erase(cursor, next_char(s, cursor) - cursor);
        if (seq == "A" && hist > 0) {
          if (hist == previous.size())
            draft = s;
          s = previous[--hist];
          cursor = s.size();
        }
        if (seq == "B" && hist < previous.size()) {
          s = ++hist == previous.size() ? draft : previous[hist];
          cursor = s.size();
        }
      }
    } else if (paste) {
      if (!(pasted_cr && c == 10) &&
          (c >= 32 || c == 9 || c == 10 || c == 13)) {
        if (s.size() == 65536)
          overflow = true;
        else
          s.insert(cursor++, 1, c == 13 ? '\n' : char(c));
      }
      pasted_cr = c == 13;
    } else if (c == 3) {
      s.clear();
      cursor = 0;
      hist = previous.size();
    } else if (c == 13 || c == 10) {
      finish();
      if (!s.empty()) {
        previous.push_back(s);
        if (previous.size() > 250)
          previous.erase(previous.begin());
      }
      return s;
    } else if (c == 1)
      cursor = 0;
    else if (c == 5)
      cursor = s.size();
    else if (c == 21) {
      s.erase(0, cursor);
      cursor = 0;
    } else if (c == 11)
      s.erase(cursor);
    else if (c == 4)
      s.erase(cursor, next_char(s, cursor) - cursor);
    else if (c == 127 || c == 8) {
      auto p = prev_char(s, cursor);
      s.erase(p, cursor - p);
      cursor = p;
    } else if (c == 9 && s.starts_with("/")) {
      string match;
      for (
          string item :
          {"/goal",           "/model",        "/sub-model", "/embedding-model",
           "/decision-model", "/help",         "/export",    "/usage",
           "/notes",          "/quit",         "/history",   "/resources",
           "/skills",         "/peers",        "/mcp",       "/quota",
           "/index",          "/retry",        "/cleanup",   "/session",
           "/sessions",       "/review-model", "/semantic",  "/capabilities",
           "/note",           "/git",          "/inbox"})
        if (item.starts_with(s)) {
          if (!match.empty()) {
            match.clear();
            break;
          }
          match = item;
        }
      if (!match.empty()) {
        s = match + " ";
        cursor = s.size();
      }
    } else if (c >= 32 && s.size() < 65536)
      s.insert(cursor++, 1, char(c));
    redraw = !paste;
  }
}
void Terminal::progress(string who, string what) {
  lock_guard guard(output);
  if (tty)
    cout << "\r\033[K";
  cerr << paint(who == "error"    ? 203
                : who == "agreed" ? 215
                                  : 37,
                "  " + who)
       << "  " << safe(redact(what)) << "\n"
       << flush;
}
void Terminal::busy(int frame, int sec, const Json &stats,
                    const string &model) {
  if (!tty)
    return;
  lock_guard guard(output);
  const vector<string> trail = {"▁▃▆█▆▃▁", "▁▁▃▆█▆▃", "▃▁▁▃▆█▆", "▆▃▁▁▃▆█",
                                "█▆▃▁▁▃▆", "▆█▆▃▁▁▃", "▃▆█▆▃▁▁"};
  string label = to_string(sec) + "s  " + meter(stats, model);
  cout << "\r\033[K  " << paint(215, motion ? trail[frame % 7] : "working")
       << "  " << fit(label, width() - 12) << flush;
}
void Terminal::clear_progress() {
  if (tty) {
    lock_guard guard(output);
    cout << "\r\033[K" << flush;
  }
}
} // namespace mk
