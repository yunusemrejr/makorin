#include "cli_options.hpp"
#include "commands.hpp"
#include "directives.hpp"
#include "loopback.hpp"
#include "runtime.hpp"
#include "session_commands.hpp"
#include "session_ops.hpp"
#include "session_search.hpp"
#include "spill.hpp"
#include "terminal.hpp"
#include "terminal_text.hpp"
#include <atomic>
#include <chrono>
#include <clocale>
#include <cmath>
#include <fcntl.h>
#include <fstream>
#include <future>
#include <iostream>
#include <poll.h>
#include <pty.h>
#include <regex>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <termios.h>
#include <thread>
#include <unistd.h>

using namespace mk;
using namespace std;
namespace {
struct Fixture {
  string base = "/tmp/makorin-pty-XXXXXX";
  Fixture() {
    if (!mkdtemp(base.data()))
      throw runtime_error("test workspace");
    for (auto key :
         {"HOME", "XDG_CONFIG_HOME", "XDG_STATE_HOME", "YUNUSBRIDGE_DIR"}) {
      auto path = base + "/" + key;
      private_dir(path);
      setenv(key, path.c_str(), 1);
    }
    fs::create_directory(base + "/work");
    fs::current_path(base + "/work");
    setenv("TERM", "xterm-256color", 1);
    setenv("MAKORIN_REDUCED_MOTION", "1", 1);
  }
  ~Fixture() {
    error_code e;
    fs::current_path("/", e);
    fs::remove_all(base, e);
  }
};
struct Pty {
  int fd = -1;
  pid_t child = -1;
  string buffer;
  Pty(const char *exe, string session = {}, unsigned short width = 100) {
    winsize sz{28, width, 0, 0};
    child = forkpty(&fd, nullptr, nullptr, &sz);
    if (child < 0)
      throw runtime_error("forkpty failed");
    if (!child) {
      if (session.empty())
        execl(exe, exe, nullptr);
      else
        execl(exe, exe, "resume", session.c_str(), nullptr);
      _exit(110);
    }
  }
  void send(string line) {
    size_t pos = 0;
    while (pos < line.size()) {
      auto n = write(fd, line.data() + pos, line.size() - pos);
      if (n <= 0)
        throw runtime_error("PTY write failed");
      pos += n;
    }
  }
  void until(string token) {
    auto until = chrono::steady_clock::now() + chrono::seconds(4);
    while (buffer.find(token) == string::npos &&
           chrono::steady_clock::now() < until) {
      pollfd p{fd, POLLIN, 0};
      if (poll(&p, 1, 100) <= 0)
        continue;
      char b[8192];
      auto n = read(fd, b, sizeof b);
      if (n <= 0)
        break;
      buffer.append(b, n);
    }
    if (buffer.find(token) == string::npos)
      throw runtime_error(
          "Missing " + token + " in " +
          safe(buffer).substr(buffer.size() > 1200 ? buffer.size() - 1200 : 0));
  }
  void finish() {
    send("/quit\r");
    wait_exit();
  }
  void wait_exit() {
    until("Resume  makorin resume");
    int s = 0;
    waitpid(child, &s, 0);
    child = -1;
    if (!WIFEXITED(s) || WEXITSTATUS(s) != 0)
      throw runtime_error("Bad CLI exit");
  }
  ~Pty() {
    if (child > 0) {
      kill(child, SIGKILL);
      waitpid(child, nullptr, 0);
    }
    if (fd >= 0)
      close(fd);
  }
};
void check_terminal_text_units() {
  using namespace mk::term;

  // Color tier & styling basics.
  if (detect_color_tier(false) != static_cast<int>(ColorTier::None) ||
      paint_tier(0, T_TEAL, "hi") != "hi" || !sel_bg_seq(0).empty() ||
      paint_tier(2, T_TEAL, "hi") != "\033[38;5;37mhi\033[0m")
    throw runtime_error("terminal_text color tier/styling mismatch");

  // skip_escape: CSI, OSC (BEL & ST), 2-byte escape, malformed/unterminated.
  const string csi = "\033[31;1mX";
  if (skip_escape(csi, 0) != csi.size() - 1)
    throw runtime_error("skip_escape failed on CSI SGR");
  const string csi_priv = "\033[?2026hX";
  if (skip_escape(csi_priv, 0) != csi_priv.size() - 1)
    throw runtime_error("skip_escape failed on private CSI");
  const string osc_bel = "\033]0;title\007X";
  if (skip_escape(osc_bel, 0) != osc_bel.size() - 1)
    throw runtime_error("skip_escape failed on OSC BEL");
  const string osc_st = "\033]8;;https://example.com\033\\X";
  if (skip_escape(osc_st, 0) != osc_st.size() - 1)
    throw runtime_error("skip_escape failed on OSC ST");
  const string bad_csi = "\033[31\x01X";
  if (skip_escape(bad_csi, 0) != 4)
    throw runtime_error("skip_escape failed on malformed CSI");
  if (skip_escape("\033[31;", 0) != 5 || skip_escape("\033]0;open", 0) != 8 ||
      skip_escape("\033", 0) != 1 || skip_escape("\033=X", 0) != 2 ||
      skip_escape("abc", 1) != 1 || skip_escape("abc", 99) != 99)
    throw runtime_error("skip_escape failed on edge/unterminated cases");

  // cells & visible_cells: ASCII, combining, CJK wide, emoji, VS16, ZWJ, ANSI.
  if (cells("") != 0 || cells("abc") != 3 || cells("a\x07b") != 2 ||
      cells("e\u0301") != 1 || cells("中文") != 4 || cells("a中b") != 4 ||
      cells("😀") != 2 || cells("❤\ufe0f") != 2 ||
      cells("👩\u200d💻") != 2)
    throw runtime_error("cells width calculation mismatch");
  const string styled =
      "\033[38;2;32;183;163m中e\u0301\033[0m \033]8;;https://x\007😀\033]8;;\007";
  if (visible_cells(styled) != 6)
    throw runtime_error("visible_cells counted escape bytes as width");

  // grapheme cache repeated invocations, CRLF, empty, and invalid UTF-8.
  const string comb = "e\u0301x";
  const string zwj = "👩\u200d💻!";
  for (int rep = 0; rep < 3; ++rep) {
    if (grapheme("", 0, true) != 0 || grapheme("", 0, false) != 0 ||
        grapheme(comb, 0, true) != 3 || grapheme(comb, 3, false) != 0 ||
        next_char(zwj, 0) != zwj.size() - 1 ||
        prev_char(zwj, zwj.size() - 1) != 0 ||
        next_char("\r\n", 0) != 2 || prev_char("\r\n", 2) != 0)
      throw runtime_error("grapheme cache repeated invocation mismatch");
    const string invalid = "\xff\xfe\xe2\x82\x80";
    size_t fwd = 0;
    for (int steps = 0; fwd < invalid.size() && steps <= 16; ++steps) {
      size_t nxt = next_char(invalid, fwd);
      if (nxt <= fwd)
        throw runtime_error("next_char stalled on invalid UTF-8");
      fwd = nxt;
    }
    if (fwd != invalid.size() || cells(invalid) < 0)
      throw runtime_error("invalid UTF-8 traversal or width failed");
  }

  // Multi-threaded grapheme/cells stress test with short-lived heap strings
  // so ASan detects any retained dangling pointer in thread-local UText cache.
  {
    atomic<bool> thread_ok{true};
    vector<thread> workers;
    workers.reserve(4);
    for (int t = 0; t < 4; ++t) {
      workers.emplace_back([&, t] {
        for (int iter = 0; iter < 200; ++iter) {
          string tmp = "t" + to_string(t) + " e\u0301 中 👩\u200d💻 " +
                       to_string(iter) + string(32, 'x');
          if (cells(tmp) <= 0 || grapheme(tmp, 0, true) == 0 ||
              grapheme(tmp, tmp.size(), false) >= tmp.size()) {
            thread_ok.store(false);
            return;
          }
        }
      });
    }
    for (auto &w : workers)
      w.join();
    if (!thread_ok.load())
      throw runtime_error("multi-thread grapheme/cells stress test failed");
  }

  // vertical_cursor across ASCII, CJK double-width, and combining-mark lines.
  const string multi = "a中b\ne\u0301xyz\n01234";
  const size_t l0_b = 4;            // "a"(1) + "中"(3) => col 3
  const size_t l1_start = 6;        // "a中b\n" = 6 bytes
  const size_t l1_z = l1_start + 5; // "e\u0301"(3) + "x"(1) + "y"(1) => col 3
  const size_t l2_2 = 15;           // "a中b\ne\u0301xyz\n"(13) + "01"(2)
  const size_t l2_3 = 16;           // "a中b\ne\u0301xyz\n"(13) + "012"(3)
  if (vertical_cursor(multi, l0_b, false) != l0_b)
    throw runtime_error("vertical_cursor up on first line moved");
  if (vertical_cursor(multi, l0_b, true) != l1_z)
    throw runtime_error("vertical_cursor down ASCII+CJK -> combining mismatch");
  if (vertical_cursor(multi, l1_z, false) != l0_b)
    throw runtime_error("vertical_cursor up combining -> ASCII+CJK mismatch");
  if (vertical_cursor(multi, l1_z, true) != l2_3)
    throw runtime_error("vertical_cursor down combining -> ASCII mismatch");
  if (vertical_cursor(multi, l2_2, false) != l1_start + 4) // col 2 ('2') -> 'y'
    throw runtime_error("vertical_cursor up to combining line mismatch");
  // Moving up from col 2 ('2', byte 8) on "012" to "a中b" must stop before '中' (byte 1).
  const string cjk_pair = "a中b\n012";
  if (vertical_cursor(cjk_pair, 8, false) != 1)
    throw runtime_error("vertical_cursor split CJK wide char");
  if (vertical_cursor(cjk_pair, 8, true) != 8)
    throw runtime_error("vertical_cursor down on last line moved");

  // fit, wrap_output, and wrap_styled_line preserve ANSI without width leakage.
  if (!fit("abc", 0).empty() || fit("a\tb\nc", 10) != "a b c" ||
      fit("中文测试", 5) != "中文…" || fit("abcdef", 4) != "abc…")
    throw runtime_error("fit truncation mismatch");
  const string ansi_words = "\033[32mone\033[0m \033[33mtwo\033[0m \033[34mthree\033[0m";
  const string wrapped = wrap_output(ansi_words, 10, "  ");
  if (wrapped != "  \033[32mone\033[0m \033[33mtwo\033[0m\n  \033[34mthree\033[0m")
    throw runtime_error("wrap_output ANSI word wrap mismatch: " + safe(wrapped));
  if (visible_cells(wrapped.substr(0, wrapped.find('\n'))) != 9)
    throw runtime_error("wrap_output first line visible width mismatch");
  vector<pair<size_t, string>> styled_rows;
  wrap_styled_line("\033[31mab\tcd\033[0m", 6, [&](size_t start, string row) {
    styled_rows.emplace_back(start, std::move(row));
  });
  if (styled_rows.size() != 2 || styled_rows[0].first != 0 ||
      styled_rows[0].second != "\033[31mab    \033[0m" ||
      styled_rows[1].second != "\033[31mcd\033[0m")
    throw runtime_error("wrap_styled_line tab/SGR continuation mismatch");
  size_t tiny_count = 0;
  wrap_styled_line("hi", 0, [&](size_t, string) { ++tiny_count; });
  if (tiny_count != 2)
    throw runtime_error("wrap_styled_line zero-width guard mismatch");
  // Words stay whole, continuation rows keep the indent and styles reopen.
  string prose;
  size_t last_start = 0;
  wrap_styled_line("  one \033[31mtwo three\033[0m four", 11,
                   [&](size_t start, string row) {
                     prose += row + "|";
                     last_start = start;
                   });
  if (prose != "  one \033[31mtwo \033[0m|  \033[31mthree\033[0m |  four|" ||
      last_start != 25)
    throw runtime_error("wrap_styled_line split a word: " + safe(prose));
  const string mixed =
      "   lead  \033[1mwide \u65e5\u672c\u8a9e\u65e5\u672c\033[0m "
      "averyveryverylongunbrokentoken   e\u0301 \u3042 tail";
  auto inked = [](string text) {
    text = regex_replace(text, regex("\033\\[[0-9;]*m"), "");
    erase(text, ' ');
    return text;
  };
  for (int limit = 2; limit < 70; ++limit) {
    string joined;
    size_t prior = 0;
    wrap_styled_line(mixed, limit, [&](size_t start, string row) {
      if (visible_cells(row) > limit || start < prior)
        throw runtime_error("wrap_styled_line row overflow at " +
                            to_string(limit));
      prior = start;
      joined += row;
    });
    if (inked(joined) != inked(mixed))
      throw runtime_error("wrap_styled_line lost text at " + to_string(limit));
  }

  // Pure editor helpers and formatters sanity.
  string ed = "hello e\u0301";
  size_t cur = ed.size();
  if (!edit_key(ed, cur, 127) || ed != "hello " || cur != 6)
    throw runtime_error("edit_key backspace failed on combining grapheme");
  auto [eline, epos] = editor_line("abcdef", 6, 8);
  if (eline.empty() || epos < 2)
    throw runtime_error("editor_line returned invalid cursor position");
  if (mk::term::meter({{"rounds", 1}, {"input", 10}, {"output", 5}})
          .find("10 in") == string::npos)
    throw runtime_error("term::meter missing input token count");
  if (mk::term::usage_table({{"rounds", 1}, {"input", 10}, {"output", 5}}, 40)
          .find("10 in") == string::npos)
    throw runtime_error("term::usage_table missing input token count");
  if (mk::term::quota_line({{"gemini", Json::array({"Weekly\t73%"})}}) !=
      "Gemini 7d 73% left")
    throw runtime_error("term::quota_line mismatch");
}

void check_answer_format() {
  for (bool plain : {false, true}) {
    int fd;
    winsize size{24, 38, 0, 0};
    auto child = forkpty(&fd, nullptr, nullptr, &size);
    if (child < 0)
      throw runtime_error("forkpty failed");
    if (!child) {
      if (plain)
        setenv("NO_COLOR", "1", 1);
      else
        unsetenv("NO_COLOR");
      Terminal terminal(false);
      terminal.answer(
          "## Heading\nA **bold** and `code` value\n```cpp\n  x ** y\n```");
      terminal.answer("__init__.py\n```make\n\tprintf "
                      "a-long-command-that-is-wider-than-the-terminal\n```");
      terminal.progress("model", "main  ollama/example");
      terminal.progress("model", "main  ollama/example");
      terminal.progress("main", "shell  first line\nsecond line");
      terminal.progress("tool", "shell  git diff\n" + string(300, 'x'));
      terminal.progress("failed", "shell  aabbcc  ·  exit 2");
      _exit(0);
    }
    string out;
    char bytes[4096];
    ssize_t n;
    while ((n = read(fd, bytes, sizeof bytes)) > 0)
      out.append(bytes, n);
    close(fd);
    int status;
    waitpid(child, &status, 0);
    if (!WIFEXITED(status) || WEXITSTATUS(status))
      throw runtime_error("Answer formatting fixture failed");
    auto flattened = regex_replace(out, regex("\033\\[[0-9;?]*[a-zA-Z]"), "");
    if (flattened.find("git diff x") == string::npos ||
        flattened.find("xxx…") == string::npos ||
        flattened.find("× shell  aabbcc  ·  exit 2") == string::npos ||
        flattened.find("bytes omitted") != string::npos)
      throw runtime_error("Tool activity did not fit on one terminal row");
    if (plain) {
      if (out.find("## Heading") == string::npos ||
          out.find("**bold**") == string::npos ||
          out.find("`code`") == string::npos)
        throw runtime_error("NO_COLOR did not preserve Markdown");
    } else if (out.find("## Heading") != string::npos ||
               out.find("**bold**") != string::npos ||
               out.find("  x ** y") == string::npos ||
               out.find("__init__.py") == string::npos ||
               out.find(
                   "\tprintf a-long-command-that-is-wider-than-the-terminal") ==
                   string::npos ||
               out.find("\033[1mbold\033[0m") == string::npos ||
               out.find("second line") == string::npos ||
               out.find("ollama/example") != out.rfind("ollama/example"))
      throw runtime_error("Styled answer or progress formatting failed");
  }
}
void wait_fixture(const function<bool()> &ready, const string &description) {
  auto end = chrono::steady_clock::now() + chrono::seconds(3);
  while (!ready()) {
    if (chrono::steady_clock::now() >= end)
      throw runtime_error("Fixture did not reach " + description);
    this_thread::sleep_for(chrono::milliseconds(10));
  }
}
void wait_file(const fs::path &path) {
  wait_fixture([&] { return fs::exists(path); }, path.string());
}
void check_menu(const Json &config) {
  const Json inventory = {{"ollama",
                           {{"ids", {"ollama/inventory-model"}},
                            {"refreshed", "2026-12-30 10:00 UTC"}}}};
  Commands menu(config, "mk-example", inventory);
  auto choices = menu.preview("/").items;
  set<string> names;
  for (auto &choice : choices) {
    if (!names.insert(choice.name).second ||
        command_help().find("  " + choice.name + " ") == string::npos ||
        choice.detail.empty() || menu.preview(choice.name).title.empty())
      throw runtime_error("Missing command help or preview for " + choice.name);
  }
  set<string> help_names;
  istringstream help(command_help());
  for (string line; getline(help, line);) {
    if (line.starts_with("  /")) {
      auto end = line.find(' ', 2);
      help_names.insert(line.substr(2, end - 2));
    }
  }
  if (names != help_names || !names.contains("/exit") ||
      !menu.preview("normal text").items.empty())
    throw runtime_error("Slash command inventory");
  auto expect = [&](string line, string first) {
    auto found = menu.preview(line).items;
    if (found.empty() || found.front().line != first)
      throw runtime_error("First option for " + line + " should be " + first);
  };
  expect("/verify fun", "/verify functional");
  expect("/profile sav", "/profile save ");
  expect("/tools git", "/tools git");
  expect("/favorite inventory", "/favorite ollama/inventory-model");
  expect("/compare alpha", "/compare ollama/alpha ");
  expect("/compare ollama/alpha inventory",
         "/compare ollama/alpha ollama/inventory-model");
  auto saved = config;
  saved["_profile_names"] = {"work"};
  Commands profiles(saved, "mk-example", inventory);
  auto load = profiles.preview("/profile load wo");
  if (load.items.empty() || load.items.front().line != "/profile load work" ||
      menu.preview("/tools clang-format").enter != Enter::submit ||
      !menu.preview("/profile save dev").items.empty() ||
      !menu.preview("/compare ollama/alpha").items.front().edit ||
      menu.preview("/compare ollama/alpha ollama/custom").enter !=
          Enter::submit)
    throw runtime_error("Free arguments or model comparison picker");
  expect("/worKer", "/sub-model ");
  expect("/git sta", "/git status");
  expect("/git staged", "/git staged");
  expect("/git patch", "/git patch");
  expect("/git ver", "/git verify");
  expect("/git staged-patch", "/git staged-patch");
  expect("/model 8192", "/model ollama/alpha");
  expect("/help working tree", "/help /git");
  expect("/skills cpp", "/skills cpp-review");
  expect("/mcp build", "/mcp build-tools");
  expect("/mcp Prod", "/mcp Prod");
  expect("/mcp prod", "/mcp prod");
  if (menu.preview("/mcp ").enter != Enter::submit ||
      menu.preview("/skills ").enter != Enter::submit ||
      !menu.preview("/index --in src needle").items.empty())
    throw runtime_error("A complete command must retain its meaning");
  expect("/index --in my", "/index --in \"my source\" ");
  expect("/semantic my", "/semantic --in \"my source\" ");
  expect("/export ", "/export mk-example.jsonl");
  expect("/embedding-model emb", "/embedding-model ollama/embedder");
  expect("/capabilities emb", "/capabilities ollama/embedder");
  for (string cmd :
       {"/model", "/sub-model", "/review-model", "/decision-model",
        "/embedding-model"}) {
    if (cmd == "/decision-model") {
      if (!menu.preview(cmd + " aLpHa").items.empty() ||
          !menu.preview(cmd + " inventory").items.empty() ||
          !menu.preview(cmd + " unverified").items.empty())
        throw runtime_error("Ordinary models offered as decision models");
    } else {
      expect(cmd + " aLpHa", cmd + " ollama/alpha");
      expect(cmd + " inventory", cmd + " ollama/inventory-model");
    }
    if (cmd != "/embedding-model" &&
        !menu.preview(cmd + " embedder").items.empty())
      throw runtime_error("Embedding-only model offered for chat");
    if (cmd != "/model")
      expect(cmd + " off", cmd + " off");
    auto rows = menu.model_catalog(cmd);
    auto picker = menu.preview(cmd).items;
    if (rows.size() != picker.size())
      throw runtime_error("Different catalog sizes for " + cmd);
    for (size_t i = 0; i < rows.size(); ++i)
      if (rows[i].at("id") != picker[i].name ||
          rows[i].at("detail") != picker[i].detail ||
          rows[i].at("selectable") != !picker[i].edit)
        throw runtime_error("Different pipe and picker choices for " + cmd);
  }
  for (auto input :
       {"/model <model>", "/model blocked", "/model invalid",
        "/embedding-model chatgpt", "/embedding-model gemini",
        "/embedding-model deepseek", "/index .git", "/index vendor",
        "/mcp unsafe", "/skills nope", "/note /model", "/goal abc"})
    if (!menu.preview(input).items.empty())
      throw runtime_error("Unexpected suggestion for "s + input);
  auto alpha = menu.preview("/model alpha").items;
  if (alpha.size() != 1 || alpha.front().detail.find("8192") == string::npos ||
      menu.preview("/git").items.size() != 8 ||
      menu.preview("/git sta").items.size() != 3 ||
      menu.preview("/model ollama/custom").enter != Enter::submit)
    throw runtime_error("Incorrect filtering, capabilities or literal ID");
}

void check_picker(const char *exe) {
  auto cfg = config_path();
  private_dir(cfg.parent_path());
  save(cfg, R"({
    "live_models":false,
    "favorites":["ollama/alpha","ollama/alpine","ollama/alpha","ollama/<model>",
                 "openrouter/openai/blocked","invalid","ollama/invalid\noption"],
    "providers":{"ollama":{"models":{"alpha":{"context":8192},"embedder":{"chat":false,"embeddings":true}}}},
    "mcp":{"Prod":{},"prod":{},"build-tools":{},"unsafe\u001b[2J":{}}
  })",
       true);
  fs::create_directories(".agents/skills/cpp-review");
  fs::create_directory("vendor");
  fs::create_directory("src");
  fs::create_directory("src needle");
  save("src/match.txt", "needle");
  save(".agents/skills/cpp-review/SKILL.md", "Skill body reached");
  fs::create_directories(".makorin/skills/cpp-review");
  save(".makorin/skills/cpp-review/SKILL.md", "Alternate body reached");
  check_menu(configuration());
  setenv("NO_COLOR", "1", 1);
  Pty p(exe);
  p.until("Ctrl-D");
  if (!regex_search(p.buffer,
                    regex("\033\\[K  › \r+\n\033\\[K  chatgpt/default")))
    throw runtime_error("Prompt must precede the footer");
  auto step = [&](string keys, string expected) {
    p.buffer.clear();
    p.send(keys);
    p.until(expected);
    if (p.buffer.find("\033[38;") != string::npos)
      throw runtime_error("NO_COLOR ignored");
  };
  auto picker_config = configuration();
  const Json picker_inventory = Json::object();
  Commands picker(picker_config, "mk-example", picker_inventory);
  const string total = to_string(picker.preview("/").items.size());
  step("/", "Commands  Row 1/" + total + "  ↓ more");
  p.until("chatgpt/default");
  auto choice = p.buffer.find("› /goal");
  auto hint = p.buffer.find("↑↓ move");
  auto footer = p.buffer.find("chatgpt/default");
  if (choice == string::npos || hint == string::npos ||
      footer == string::npos || !(choice < hint && hint < footer))
    throw runtime_error("Suggestions must precede hints and footer");
  step("\033[A", "› /exit");
  step("\033[B", "› /goal");
  step("\033[6~", "8/" + total);
  step("\033[5~", "1/" + total);
  step("\033[B\r", "Main model  Row 1/");
  p.until("› chatgpt/default");
  step("alp", "1/2");
  step("\033[B", "› ollama/alpine");
  step("\r", "Main  ollama/alpine");
  step("/model\rALPHA\r", "Main  ollama/alpha");
  step("/verify fun", "› functional");
  step("\r", "Minimum verification  functional");
  step("/compare alpha\r", "› /compare ollama/alpha ");
  step("alpine\r", "\"id\": \"ollama/alpine\"");
  step("/sub-m\talpine\r", "Workers  ollama/alpine");
  step("/sub-model off\r", "Workers  inherit main");
  step("/embedding-model embedder\r", "Embeddings  ollama/embedder");
  step("/embedding-model chatgpt/default\r", "does not support embeddings");
  step("/model ollama/<model>\r", "Replace the placeholder");
  step("/model ollama/alph\r", "Main  ollama/alph");
  step("/model /quit\r", "model must be provider/model");
  step("/model antseed/\r", "Enter a model ID after the provider slash.");
  step("deepseek-v4-flash\r", "Main  antseed/deepseek-v4-flash");
  step("\033[200~/retry 176ff59427cd\n/retry 176ff59427cd\033[201~go\r",
       "Recovery command contains multiple lines");
  step("\003\033[200~/retry 176ff59427cd\033[201~go on\r",
       "Unexpected text after the recovery ID");
  step("\003\033[200~/retry list\n\033[201~\r", "No unfinished request");
  step("/note after-retry-review\r", "Recorded");
  step("/model\r\033[200~/note pasted command\033[201~\r", "Recorded");
  step("/model\r\033[200~ollama/from-paste\033[201~\r",
       "Main  ollama/from-paste");
  step("/model\r", "Type to filter");
  step("\033", "› /model ");
  step("\t", "Main model  Row 1/");
  step("\003/decision-model ollama/alpha\r",
       "Choose a supported OpenRouter decision model");
  step("/review-model alpine\r", "Review  ollama/alpine");
  step("/mcp \r", "\"build-tools\"");
  step("/mcp Prod\t", "› /mcp Prod");
  step("\003/index --in src needle\r", "src/match.txt");
  step("/model no-such-item", "No match");
  step("\033[A", "› /model no-such-item");
  step("\025/git sta", "› status");
  winsize small{7, 38, 0, 0};
  ioctl(p.fd, TIOCSWINSZ, &small);
  step("\033[B\t", "› /git staged");
  step("\003/skills cpp\r", "Skill body reached");
  step("/skills cpp", "› cpp-review");
  step("\033[B", "› cpp-review@2");
  // The word wraps whole at 38 columns.
  step("\r", "Alternate body ");
  p.until("reached\"");
  step("/mcp bu\t", "› /mcp build-tools");
  step("\033", "Ctrl-D");
  step("\t", "› build-tools");
  step("\003/index --in my\tneedle\r", "source/example.cpp");
  step("/note one\r", "Recorded");
  step("/note two\r", "Recorded");
  step("draft\033[A\033[A", "› /note one");
  step("\033[B\033[B", "› draft");
  step("\003/gi\033t", "› /git");
  step("\003/git status\r", "\"code\": 128");
  step("/usage\r", "subscription calls");
  p.finish();
  auto pipe = run({exe},
                  "/model\n/sub-model\n/decision-model\n/embedding-model\n"
                  "/review-model\n/help /model\n/exit\n",
                  5, 32768);
  if (pipe.code || pipe.out.find("Main  ollama/from-paste") == string::npos ||
      pipe.out.find("\"id\": \"ollama/embedder\"") == string::npos ||
      pipe.out.find("favorite · 8192 ctx") == string::npos ||
      pipe.out.find("\033[") != string::npos ||
      pipe.out.find("Tab fill") != string::npos)
    throw runtime_error("Noninteractive command handling");
  auto git = run({exe}, "/git\n/exit\n", 5, 8192);
  if (git.code != 1 || git.out.find("\"code\": 128") == string::npos)
    throw runtime_error("Failed Git command did not preserve its JSON and exit nonzero");
  const auto prior = fs::current_path();
  fs::create_directory("git-control");
  fs::current_path("git-control");
  if (run({"git", "init", "-q"}, "", 5, 4096).code)
    throw runtime_error("Could not create Git control workspace");
  for (auto args : vector<vector<string>>{{exe}, {exe, "-p", "/git status"}}) {
    auto status = run(args, args.size()==1 ? "/git status\n/quit\n" : "", 5, 8192);
    if (status.code || status.out.find("\"code\": 0")==string::npos ||
        status.out.find("branch.head")==string::npos)
      throw runtime_error("Git success missing from CLI");
  }
  Pty control(exe);
  control.until("Ctrl-D");
  control.send("/git status\r");
  control.until("branch.head");
  control.finish();
  fs::current_path(prior);

}

void check_catalogs(const char *exe) {
  auto cli = fs::absolute("catalog-cli");
  save(cli, R"SH(#!/bin/sh
case $1 in
models)
  sleep 0.25
  printf 'gemini-helium-low\tHelium low\ngemini-helium-high\tHelium high\n'
  ;;
app-server)
  read -r init && read -r ready && read -r list || exit 11
  case $list in
    *model/list*cursor*second*) echo '{"id":2,"result":{"data":[{"id":"gpt-fixture-b"}],"nextCursor":null}}';;
    *model/list*) echo '{"id":2,"result":{"data":[{"model":"gpt-fixture-a"},{"model":"gpt-secret","hidden":true}],"nextCursor":"second"}}';;
    *) exit 12;;
  esac;;
*) exit 13;;
esac
)SH");
  fs::permissions(cli, fs::perms::owner_all);
  atomic<bool> fail = false;
  mk_fixture::Loopback server([&](const string &r) -> mk_fixture::HttpReply {
    if (!r.starts_with("GET /v1/models?output_modalities=all ") ||
        r.find("Authorization:") != string::npos)
      throw runtime_error("unexpected provider request");
    if (fail)
      return {503, "{}", ""};
    return {
        200,
        R"({"data":[{"id":"typesafe/jev-1.16","endpoints":["/api/v1/decisions"]},{"id":"deepseek/fixture-pro","endpoints":["/api/v1/chat/completions"]},{"id":"baai/bge-fixture","endpoints":["/api/v1/embeddings"]}]})",
        ""};
  });
  Json cfg;
  cfg["providers"]["chatgpt"]["cli"] = cli.string();
  cfg["providers"]["gemini"] = {{"cli", cli.string()},
                                {"transport", "antigravity"}};
  cfg["providers"]["openrouter"] = {{"base_url", server.endpoint() + "v1"},
                                    {"api_key_env", ""}};
  cfg["providers"]["ollama"] = {{"base_url", server.endpoint() + "v1"},
                                {"discovery", false}};
  save(config_path(), cfg.dump(), true);
  {
    Pty p(exe);
    p.until("Ctrl-D");
    if (server.requests)
      throw runtime_error("discovery ran before opening a model picker");
    auto step = [&](string keys, string want) {
      p.buffer.clear();
      p.send(keys);
      p.until(want);
    };
    step("/model gemini/helium\r", "Main  gemini/gemini-helium-low");
    step("/sub-model chatgpt fixture", "chatgpt/gpt-fixture-b");
    if (p.buffer.find("gpt-secret") != string::npos)
      throw runtime_error("hidden subscription model leaked");
    step("\033[B\r", "Workers  chatgpt/gpt-fixture-b");
    step("/decision-model jev\r", "Decisions  openrouter/typesafe/jev-1.16");
    step("/review-model deepseek pro\r",
         "Review  openrouter/deepseek/fixture-pro");
    step("/model openrouter/baai/bge-fixture\r", "chat disabled");
    step("/embedding-model openrouter/deepseek/fixture-pro\r",
         "does not support embeddings");
    step("/capabilities openrouter/baai/bge-fixture\r", "\"embeddings\": true");
    step("/model jev", "No match");
    fail = true;
    step("\025/models-refresh openrouter\r", "Keeping the previous model list");
    step("/decision-model jev", "last known");
    p.send("\003");
    p.finish();
    if (server.failed || server.requests != 2)
      throw runtime_error("extra inventory request or inference");
  }
  {
    Pty one(exe);
    one.until("Ctrl-D");
    one.send("/models-refresh chatgpt\r");
    one.until("gpt-fixture-b");
    one.finish();
    if (server.requests != 2)
      throw runtime_error("Named refresh contacted another provider");
  }
  cfg["live_models"] = false;
  save(config_path(), cfg.dump(), true);
  save(cli, "#!/bin/sh\ntouch offline-inventory-attempt\nexit 1\n", true);
  fs::permissions(cli, fs::perms::owner_all);
  auto offline = run({exe}, "/model\n/decision-model\n/quit\n", 5, 32768);
  if (offline.code || server.requests != 2 ||
      fs::exists("offline-inventory-attempt") || offline.out.find("gpt-fixture-a") != string::npos)
    throw runtime_error("offline browsing launched a provider");
  auto offline_decisions = run({exe}, "/decision-model\n/quit\n", 5, 32768);
  if (offline_decisions.code || server.requests != 2 ||
      offline_decisions.out.find("ollama/") != string::npos ||
      offline_decisions.out.find("deepseek/fixture-pro") != string::npos ||
      offline_decisions.out.find("openrouter/") == string::npos)
    throw runtime_error(
        "offline decision picker offered an incompatible model");
}

void check_quotas(const char *exe) {
  fs::path bin = fs::absolute("fixture-bin");
  fs::create_directory(bin);
  const auto real_path = env("PATH");
  string fixture_path = bin.string() + ":" + real_path;
  setenv("PATH", fixture_path.c_str(), 1);
  auto script = [&](const string &name, const string &contents) {
    auto path = bin / name;
    save(path, contents, true);
    fs::permissions(path, fs::perms::owner_exec, fs::perm_options::add);
  };
  script("codex", R"(#!/bin/sh
[ "$1" = app-server ] || exit 89
read -r first
read -r second
read -r third
case "$third" in *account/rateLimits/read*) ;; *) exit 88;; esac
touch quota-started
while [ ! -f quota-release ]; do sleep 0.025; done
printf '%s\n' '{"id": 2, "result": {"rateLimits": {"primary": {"windowDurationMins": 300, "usedPercent": 23}}}}'
touch quota-finished
cat >/dev/null
)");
  script("antigravity-fixture", R"(#!/bin/sh
[ "$1 $2" = "usage --json" ] || exit 89
printf '%s\n' '{"response":"Gemini Models\tWeekly\t73%"}'
)");
  Json cfg = {{"model", "ollama/fixture"},
              {"live_quota", true},
              {"live_models", false},
              {"providers",
               {{"gemini",
                 {{"transport", "antigravity"},
                  {"cli", (bin / "antigravity-fixture").string()}}}}}};
  save(config_path(), cfg.dump(), true);
  {
    Pty p(exe);
    p.until("Ctrl-D");
    p.buffer.clear();
    p.send("/model chatgpt/default\r");
    p.until("Main  chatgpt/default");
    wait_file("quota-started");
    p.buffer.clear();
    p.send("/model gemini/default\r/quota\r");
    p.until("\"status\": \"available\"");
    p.until("Gemini 7d 73% left");
    save("quota-release", "");
    wait_file("quota-finished");
    p.buffer.clear();
    p.send("/model ollama/fixture\r/quota\r/export quota.jsonl\r");
    p.until("\"status\": \"unsupported\"");
    p.until("Saved  quota.jsonl");
    p.finish();
  }
  auto exported = read_file("quota.jsonl");
  if (exported.find("\"usedPercent\":23") != string::npos ||
      exported.find("\"usedPercent\": 23") != string::npos ||
      exported.find("\"generation\":3") == string::npos)
    throw runtime_error("A superseded quota response reached the journal");
  auto pipe = run({exe}, "/model chatgpt/default\n/quota\n"
                         "/model ollama/fixture\n/quota\n/quit\n",
                  5, 8192);
  if (pipe.code || pipe.out.find("\"usedPercent\": 23") == string::npos ||
      pipe.out.find("\"status\": \"unsupported\"") == string::npos ||
      pipe.out.find("\"generation\": 3") == string::npos)
    throw runtime_error("Quota did not follow the active model in pipe mode");
  cfg["providers"]["chatgpt"]["cli"] = (bin / "missing").string();
  save(config_path(), cfg.dump(), true);
  auto missing = run({exe, "-p", "/quota"}, "", 5, 8192);
  if (missing.code || missing.out.find("\"status\": \"unsupported\"") == string::npos)
    throw runtime_error("Inactive subscription was queried for local model");
  cfg["model"] = "chatgpt/default";
  save(config_path(), cfg.dump(), true);
  missing = run({exe, "-p", "/quota"}, "", 5, 8192);
  if (missing.code || missing.out.find("client unavailable") == string::npos)
    throw runtime_error("Missing quota client was indistinguishable from an unsupported provider");
  script("quota-timeout", "#!/bin/sh\nexit 124\n");
  cfg["providers"]["chatgpt"]["cli"] = (bin / "quota-timeout").string();
  save(config_path(), cfg.dump(), true);
  auto timed_out = run({exe, "-p", "/quota"}, "", 5, 8192);
  if (timed_out.code || timed_out.out.find("\"reason\": \"timeout\"") == string::npos)
    throw runtime_error("Quota timeout was reported as an unavailable client");
  // Multi-role subscription quota + Antigravity "Claude and GPT models" +
  // Codex rateLimitsByLimitId extra 5h window.
  script("codex-multi", R"(#!/bin/sh
[ "$1" = app-server ] || exit 89
read -r first
read -r second
read -r third
printf '%s\n' '{"id": 2, "result": {"rateLimits": {"primary": {"windowDurationMins": 10080, "usedPercent": 33}, "secondary": null}, "rateLimitsByLimitId": {"codex-5h": {"primary": {"windowDurationMins": 300, "usedPercent": 15}}}}}'
cat >/dev/null
)");
  script("agy-claude-gpt", R"(#!/bin/sh
[ "$1 $2" = "usage --json" ] || exit 89
printf '%s\n' '{"response":"Gemini Models\tWeekly Limit Remaining\t98%\nGemini Models\tFive Hour Limit Remaining\t97%\nClaude and GPT models\tWeekly Limit Remaining\t100%\nClaude and GPT models\tFive Hour Limit Remaining\t95%\n"}'
)");
  cfg["model"] = "chatgpt/default";
  cfg["sub_model"] = "gemini/claude-opus";
  cfg["providers"]["chatgpt"]["cli"] = (bin / "codex-multi").string();
  cfg["providers"]["gemini"]["cli"] = (bin / "agy-claude-gpt").string();
  save(config_path(), cfg.dump(), true);
  auto multi_q = run({exe, "-p", "/quota"}, "", 5, 8192);
  auto multi_json = Json::parse(multi_q.out, nullptr, false);
  auto multi_line =
      multi_json.is_object() ? mk::term::quota_line(multi_json) : string{};
  if (multi_q.code || !multi_json.is_object() ||
      multi_line.find("ChatGPT 7d 67% left 5h 85% left") == string::npos ||
      multi_line.find("Claude/GPT 7d 100% left 5h 95% left") == string::npos)
    throw runtime_error("Multi-role / Claude-GPT / rateLimitsByLimitId quota failed: " +
                        multi_q.out + " -> " + multi_line);
  setenv("PATH", real_path.c_str(), 1);
}

struct LocalProvider {
  atomic<int> inventories{0}, turns{0}, corrections{0};
  atomic<bool> switched{false};
  atomic<bool> release{false}, overflow_release{false}, late_release{false};
  mk_fixture::Loopback listener{[this](const string &request) {
    Json body;
    if (request.starts_with("GET /v1/models ")) {
      ++inventories;
      body = {{"data", Json::array({{{"id", "fresh-fixture"}}})}};
    } else if (request.starts_with("POST /v1/chat/completions ")) {
      auto end = request.find("\r\n\r\n") + 4;
      auto payload = Json::parse(request.substr(end));
      const auto &messages = payload.at("messages");
      int turn = ++turns;
      if (turn == 2 && payload.at("model") == "live-beta" &&
          messages.front().at("content").get<string>().find(
              R"("model":"live-beta")") != string::npos)
        switched = true;
      bool mcp_request = false, shell_request = false, overflow_request = false;
      bool late_request = false, background = false;
      for (const auto &entry : messages) {
        if (entry.value("role", "") != "user")
          continue;
        auto content = entry.value("content", "");
        if (turn == 1 &&
            content.find("Request: Background shell question") != string::npos)
          background = true;
        if (content.find("Request: Slow MCP question") != string::npos)
          mcp_request = true;
        if (content.find("Request: Slow shell question") != string::npos)
          shell_request = true;
        if (content.find("Request: Slow overflow question") != string::npos)
          overflow_request = true;
        if (content.find("Request: Slow late question") != string::npos)
          late_request = true;
        if (content.find("Corrected fixture\nKeep second line") != string::npos)
          ++corrections;
      }
      if (mcp_request || shell_request || background) {
        string tool = mcp_request ? "mcp_call" : "shell";
        Json args = mcp_request ? Json{{"server", "fixture"}, {"tool", "sleep"},
                                      {"args", Json::object()}}
                                : Json{{"command", "sleep 8"}};
        if (background)
          args = {{"command", "printf job-ready; sleep 8"},
                  {"background", true}};
        Json calls = Json::array(
            {{{"id", "mock-tool"}, {"type", "function"},
              {"function", {{"name", tool}, {"arguments", args.dump()}}}}});
        body = {{"choices", Json::array({{{"finish_reason", "tool_calls"},
                  {"message", {{"role", "assistant"}, {"content", nullptr},
                               {"tool_calls", calls}}}}})}};
      } else {
        auto deadline = chrono::steady_clock::now() + chrono::seconds(4);
        while (turn == 1 && !release && chrono::steady_clock::now() < deadline)
          this_thread::sleep_for(chrono::milliseconds(5));
        while (((overflow_request && !late_request && !overflow_release) ||
                (late_request && !late_release)) &&
               chrono::steady_clock::now() < deadline)
          this_thread::sleep_for(chrono::milliseconds(5));
        const char *answer = late_request     ? "Late fixture answer"
                             : overflow_request ? "Overflow fixture answer"
                             : turn == 1     ? "Initial answer"
                                             : "Corrected answer";
        body = {{"choices", Json::array({{{"finish_reason", "stop"},
                  {"message", {{"role", "assistant"},
                               {"content", answer}}}}})}};
      }
    } else
      throw runtime_error("unexpected fixture route");
    return mk_fixture::HttpReply{200, body.dump(),
                                 "Content-Type: application/json\r\n"};
  }};
  string endpoint() const { return listener.endpoint() + "v1"; }
};
struct DoctorCounts {
  unsigned active = 0, peak = 0;
};
DoctorCounts doctor_counts(int delta = 0) {
  int fd = open("doctor-counts", O_CREAT | O_RDWR | O_CLOEXEC, 0600);
  if (fd < 0)
    throw runtime_error("Cannot open doctor fixture counts");
  struct Close {
    int fd;
    ~Close() { close(fd); }
  } close_fd{fd};
  if (flock(fd, LOCK_EX) < 0)
    throw runtime_error("Cannot lock doctor fixture counts");
  DoctorCounts counts;
  auto read = pread(fd, &counts, sizeof counts, 0);
  if (read != 0 && read != sizeof counts)
    throw runtime_error("Invalid doctor fixture counts");
  if (delta) {
    counts.active += delta;
    counts.peak = max(counts.active, counts.peak);
    if (pwrite(fd, &counts, sizeof counts, 0) != sizeof counts)
      throw runtime_error("Cannot write doctor fixture counts");
  }
  return counts;
}

int fixture_mcp(bool doctor) {
  for (string line; getline(cin, line);) {
    auto rpc = Json::parse(line);
    if (!rpc.contains("id"))
      continue;
    Json result;
    if (rpc.at("method") == "initialize")
      result = {{"protocolVersion", "2025-03-26"},
                {"capabilities", Json::object()},
                {"serverInfo", {{"name", "terminal-fixture"}, {"version", "1"}}}};
    else if (rpc.at("method") == "tools/call") {
      save("mcp-fixture-pid", to_string(getpid()), true);
      this_thread::sleep_for(chrono::seconds(8));
      result = {{"content", Json::array()}};
    } else if (rpc.at("method") == "tools/list" && doctor) {
      doctor_counts(1);
      wait_file("doctor-release");
      doctor_counts(-1);
      result = {{"tools", Json::array({{{"name", "doctor-fixture"}}})}};
    } else
      return 2;
    cout << Json{{"jsonrpc", "2.0"}, {"id", rpc.at("id")}, {"result", result}}.dump()
         << endl;
  }
  return 0;
}

void check_doctor(const char *exe) {
  Json cfg = {{"mcp", Json::object()}};
  for (const auto *name : {"one", "two", "three", "four", "five", "six"})
    cfg["mcp"][name] = {{"command", fs::canonical("/proc/self/exe").string()},
                        {"args", {"--doctor-mcp"}}, {"timeout_sec", 5}};
  save(config_path(), cfg.dump(), true);
  auto job = async(launch::async, [&] { return run({exe, "doctor"}, "", 8, 8192); });
  wait_fixture([] { return doctor_counts().active >= 4; }, "four concurrent doctor checks");
  this_thread::sleep_for(chrono::milliseconds(100));
  save("doctor-release", "");
  auto result = job.get();
  auto counts = doctor_counts();
  if (result.code || counts.peak != 4 || counts.active != 0)
    throw runtime_error("Doctor did not limit concurrent MCP discovery to four");
  for (const auto &[name, options] : cfg.at("mcp").items())
    if (result.out.find(name + "  doctor-fixture") == string::npos)
      throw runtime_error("Doctor omitted " + name);
}

void check_live_discovery(const char *exe) {
  LocalProvider provider;
  atomic<bool> release_catalog{false};
  mk_fixture::Loopback catalog([&](const string &request)
                                   -> mk_fixture::HttpReply {
    if (!request.starts_with("GET /v1/models?output_modalities=all "))
      throw runtime_error("unexpected discovery request");
    wait_fixture([&] { return release_catalog.load(); }, "release inventory");
    return {
        200,
        R"({"data":[{"id":"baai/bge-delayed","endpoints":["/api/v1/embeddings"]}]})",
        ""};
  });
  Json cfg = {{"model", "ollama/live-alpha"}, {"live_quota", false}};
  cfg["providers"]["ollama"] = {{"base_url", provider.endpoint()},
                                {"discovery", false}};
  cfg["providers"]["openrouter"] = {{"base_url", catalog.endpoint() + "v1"},
                                    {"api_key_env", ""}};
  save(config_path(), cfg.dump(), true);
  Pty p(exe);
  p.until("Ctrl-D");
  p.send("Say hello\r");
  wait_fixture([&] { return provider.turns == 1; }, "held main request");
  p.buffer.clear();
  p.send("/model openrouter/baai/bge-delayed\r");
  p.until("Fetching models");
  release_catalog = true;
  p.until("chat disabled");
  if (p.buffer.find("Next     openrouter") != string::npos || catalog.failed)
    throw runtime_error(
        "Unvalidated model accepted while inventory was loading");
  p.buffer.clear();
  p.send("\025/model ollama/final-beta\r");
  p.until("Next     ollama/final-beta");
  provider.release = true;
  p.buffer.clear();
  p.until("Turn complete");
  p.until("Main     ollama/live-alpha");
  p.until("Next     ollama/final-beta");
  if (provider.turns != 1)
    throw runtime_error("Model selection replayed the completed turn");
  p.finish();
}

void check_live_picker(const char *exe) {
  LocalProvider provider;
  Json cfg = {{"model", "ollama/live-alpha"},
              {"live_models", false},
              {"live_quota", false},
              {"favorites", {"ollama/live-beta", "ollama/live-alpha"}},
              {"providers", {{"ollama", {{"base_url", provider.endpoint()}}}}}};
  save(config_path(), cfg.dump(), true);
  string id;
  {
    Pty p(exe);
    auto step = [&](const string &keys, const string &expected) {
      p.buffer.clear();
      p.send(keys);
      p.until(expected);
    };
    p.until("Ctrl-D");
    smatch m;
    if (!regex_search(p.buffer, m, regex("mk-[0-9a-f]{24}")))
      throw runtime_error("No session for live picker");
    id = m.str();
    step("/goal Say hello\r", "Goal running");
    wait_fixture([&] { return provider.turns == 1; }, "first goal request");
    step("/mo", "› /model");
    p.until("Workers 0 active / 0 used");
    p.until("Goal running");
    p.until("$0");
    step("\t", "Main model  Row 1/");
    step("\033[B", "Row 2/");
    step("\033", "Follow-up");
    step("\025/model\r", "Type to filter");
    winsize size{12, 48, 0, 0};
    ioctl(p.fd, TIOCSWINSZ, &size);
    step("live-beta", "ollama/live-beta");
    p.until("Goal running");
    p.until("00:01");
    auto lock = workspace_state(fs::current_path()) / "model-preferences.lock";
    int fd = open(lock.c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    if (fd < 0 || flock(fd, LOCK_EX | LOCK_NB))
      throw runtime_error("Cannot simulate busy preferences");
    step("\r", "Recent list busy");
    p.until("next request");
    p.until("Next     ollama/live-beta");
    close(fd);
    if (provider.turns != 1)
      throw runtime_error("Switch restarted the in-flight request");
    step("\033[200~/model ollama/pasted\033[201~\r", "Follow-up");
    step("\025/usage\r", "Usage");
    step("/model live-", "Main model");
    step("\033[B", "Row 2/");
    provider.release = true;
    p.until("Goal complete");
    p.buffer.clear();
    p.send("\033[A");
    p.until("Row 1/");
    p.send("\003");
    if (!provider.switched)
      throw runtime_error("Goal review used stale model or stale capabilities");
    p.finish();
  }
  Pty resumed(exe, id);
  resumed.until("Main     ollama/live-beta");
  resumed.until("Goal complete");
  resumed.finish();
}

void check_steering(const char *exe) {
  LocalProvider provider;
  Json cfg = {{"model", "ollama/fixture"},
              {"providers", {{"ollama", {{"base_url", provider.endpoint()}}}}}};
  save(config_path(), cfg.dump(), true);
  auto catalog = run({exe}, "/model\n/models-refresh ollama\n"
                            "/help /model\n/quit\n", 5, 8192);
  auto result = catalog.out.find("\"refreshed\":");
  if (catalog.code || provider.inventories != 2 || provider.turns != 0 ||
      result == string::npos ||
      catalog.out.substr(0, result).find("\"id\": \"ollama/fresh-fixture\"") ==
          string::npos ||
      catalog.out.substr(result).find("\"id\": \"ollama/fresh-fixture\"") ==
          string::npos)
    throw runtime_error(
        "Missing automatic discovery or unexpected repeat request");

  Pty p(exe);
  auto step = [&](const string &keys, const string &expected) {
    p.buffer.clear();
    p.send(keys);
    p.until(expected);
  };
  p.until("Ctrl-D");
  step("/models-refresh ollama\r", "\"refreshed\":");
  step("/model fresh\r", "Main  ollama/fresh-fixture");
  if (provider.inventories != 3 || provider.turns != 0)
    throw runtime_error("Model picker performed a network request");
  step("Slow fixture question\r", "Enter send to this turn");
  wait_fixture([&] { return provider.turns == 1; }, "first inference");
  // A copied approval token must reach its handler instead of staying held.
  step("\033[200~/plan approve c0ffee\033[201~\r",
       "No matching pending plan approval");
  // Confirmation commands are listed and route to their handler mid-turn.
  step("\025/approve", "Run the shell actions awaiting confirmation");
  step(" confirm\r", "No pending shell confirmation");
  step("\025/note held-never-submitted\r", "Follow-up");
  winsize narrow{7, 16, 0, 0};
  ioctl(p.fd, TIOCSWINSZ, &narrow);
  p.buffer.clear();
  p.until("  Next ‹ ");
  auto row = p.buffer.find("  Next ‹ ");
  auto end = p.buffer.find('\r', row);
  if (end == string::npos ||
      count_if(p.buffer.begin() + row, p.buffer.begin() + end,
               [](unsigned char c) { return (c & 0xc0) != 0x80; }) >= 16)
    throw runtime_error("Busy next draft wraps at 16 columns");
  winsize normal{28, 100, 0, 0};
  ioctl(p.fd, TIOCSWINSZ, &normal);
  step("\035discard-me", "Correction");
  step("\033", "Correction discarded");
  winsize small{7, 38, 0, 0};
  ioctl(p.fd, TIOCSWINSZ, &small);
  step("\035bad draft", "Correction");
  ioctl(p.fd, TIOCSWINSZ, &normal);
  step("\025\033[200~" + string(65530, 'Z') + "\033[201~\r", "65,536");
  step("\025\033[200~Corrected fixture\r\nKeep second linX\033[201~\177e\r",
       "Sent to this turn");
  provider.release = true;
  try {
    p.until("Corrected answer");
  } catch (const exception &e) {
    throw runtime_error(
        "Steering HTTP requests " + to_string(provider.turns.load()) +
        ", corrected payloads " + to_string(provider.corrections.load()) +
        ", fixture error " + to_string(provider.listener.failed.load()) + ". " +
        e.what());
  }
  if (provider.turns != 2 || provider.corrections != 1 ||
      provider.listener.failed)
    throw runtime_error("Rendered reply without exactly one corrected request");
  p.until("Review held input");
  step("\r", "Press Enter again to run the held command.");
  step("\003/export steering.jsonl\r", "Saved  steering.jsonl");
  auto exported = read_file("steering.jsonl");
  if (provider.turns != 2 || provider.corrections != 1 ||
      exported.find("held-never-submitted") != string::npos ||
      exported.find("discard-me") != string::npos ||
      exported.find("Corrected fixture") == string::npos)
    throw runtime_error("Steering did not reach exactly one model round or held input was executed");
  step("Slow overflow question\r", "Enter send");
  wait_fixture([&] { return provider.turns == 3; }, "overflow inference");
  p.send("\033[200~/note overflow-prefix " + string(72000, 'Z'));
  provider.overflow_release = true;
  p.until("Overflow fixture answer");
  p.until("Draft discarded");
  step("/note overflow-tail\033[201~\r/export busy-paste.jsonl\r",
       "Saved  busy-paste.jsonl");
  exported = read_file("busy-paste.jsonl");
  if (exported.find("overflow-prefix") != string::npos ||
      exported.find("overflow-tail") != string::npos)
    throw runtime_error("Oversized paste crossing turn completion was submitted");
  step("Slow late question\r", "Enter send");
  wait_fixture([&] { return provider.turns == 4; }, "late inference");
  step("\035Late fixture correction", "Late fixture correction");
  p.buffer.clear();
  provider.late_release = true;
  p.until("Correction held for the next request");
  p.until("Late fixture answer");
  p.until("\033[K  › Late fixture correction");
  step("\003/export late-draft.jsonl\r", "Saved  late-draft.jsonl");
  p.finish();
  if (read_file("late-draft.jsonl").find("Late fixture correction") != string::npos)
    throw runtime_error("Late correction ran without user submission");
}

void check_mcp_cancellation(const char *exe) {
  LocalProvider provider;
  Json cfg = {{"model", "ollama/fixture"},
              {"providers", {{"ollama", {{"base_url", provider.endpoint()}}}}},
              {"mcp", {{"fixture", {{"command", fs::canonical("/proc/self/exe").string()},
                                    {"args", {"--slow-mcp"}},
                                    {"timeout_sec", 10},
                                    {"read_tools", {"sleep"}}}}}}};
  save(config_path(), cfg.dump(), true);
  Pty p(exe);
  p.until("Ctrl-D");
  auto call_mcp = [&] {
    p.buffer.clear();
    p.send("Slow MCP question\r");
    wait_file("mcp-fixture-pid");
    auto pid = stoi(read_file("mcp-fixture-pid"));
    fs::remove("mcp-fixture-pid");
    return pid;
  };
  auto stopped = [](pid_t pid) {
    if (kill(pid, 0) != -1 || errno != ESRCH)
      throw runtime_error("Cancelled MCP process is still running");
  };
  auto first = call_mcp();
  p.send("\035draft for cancelled turn\003");
  p.until("Cancelled. Completed actions remain");
  p.until("Ctrl-D");
  stopped(first);
  p.buffer.clear();
  p.send("/session\r");
  p.until("makorin resume mk-");
  p.buffer.clear();
  p.send("/retry ");
  p.until("Slow MCP question");
  p.buffer.clear();
  p.send("\033[B\r");
  p.until("Close this unfinished request");
  p.buffer.clear();
  p.send("\033[A\r");
  p.until(" abandon");
  if (p.buffer.find("Closed request") != string::npos)
    throw runtime_error("Recovery picker abandoned a request before confirmation");
  p.send("\r");
  p.until("Closed request");
  auto second = call_mcp();
  p.send("\004");
  p.wait_exit();
  stopped(second);
}

pid_t shell_sleep(pid_t parent, int depth = 5) {
  if (!depth)
    return 0;
  string proc = "/proc/" + to_string(parent);
  error_code ec;
  fs::directory_iterator tasks(proc + "/task", ec), end;
  for (; !ec && tasks != end; tasks.increment(ec)) {
    ifstream children(tasks->path() / "children");
    for (pid_t child; children >> child;) {
      ifstream name("/proc/" + to_string(child) + "/comm");
      string program;
      if (getline(name, program) && program == "sleep")
        return child;
      if (auto grandchild = shell_sleep(child, depth - 1))
        return grandchild;
    }
  }
  return 0;
}

void check_activity(const char *exe) {
  string id;
  save(config_path(), R"({"live_models":false,"live_quota":false})", true);
  {
    auto root = fs::current_path();
    Journal j(workspace_state(root), "", root);
    id = j.id;
    j.event("prompt", {{"text", "investigate"}, {"goal", true}});
    j.event("assignment", {{"role", "worker-a"},
                           {"model", "ollama/worker"},
                           {"id", "layout"},
                           {"specialist", "investigator"}});
    auto request = [&](string role, string model) {
      j.event("request", {{"role", role}, {"model", model}});
    };
    request("worker-a", "ollama/worker");
    j.event(
        "call",
        {{"id", "first"},
         {"role", "worker-a"},
         {"call", {{"name", "mcp_call"}, {"args", {{"server", "yunwiki"}}}}}});
    j.event("mcp_dispatch", {{"role", "worker-a"},
                             {"id", "first"},
                             {"server", "yunwiki"},
                             {"tool", "yunwiki"}});
    j.event("mcp_dispatch", {{"role", "main"},
                             {"id", "receipt"},
                             {"server", "yuncontext"},
                             {"tool", "yuncontext"}});
    j.event("mcp_dispatch", {{"role", "main"}, {"id", "ready"},
                             {"server", "yunreadyuse"}, {"tool", "yunreadyuse"}});
    j.event("routing", {{"stage", "recommended"}, {"server", "yunskills"}});
    j.event("routing", {{"stage", "retrieved"},
                        {"id", "receipt"},
                        {"server", "yuncontext"},
                        {"tool", "yuncontext"}});
    j.event("assignment_outcome",
            {{"role", "worker-a"}, {"status", "fulfilled"}});
    j.event("turn_outcome", {{"status", "complete"}});
    j.event("prompt", {{"text", "continue"}});
    for (auto model : {"ollama/one", "ollama/two"}) {
      request("decision", model);
      j.event("usage",
              {{"role", "decision"},
               {"model", model},
               {"usage", {{"input", 20}, {"output", 4}, {"cost", 0.003}}}});
    }
    request("embedding", "ollama/embed");
    j.event("usage", {{"role", "embedding"},
                      {"model", "ollama/embed"},
                      {"usage", {{"input", 120}, {"estimated_usd", 0.002}}}});
    j.event("turn_outcome", {{"status", "complete"}});
  }
  unsetenv("NO_COLOR");
  Pty p(exe, id, 238);
  p.until("Ctrl-D");
  auto start = p.buffer.find("layout·");
  if (start == string::npos)
    throw runtime_error("lost previous worker after resume");
  auto line = p.buffer.substr(start, p.buffer.find('\n', start) - start);
  if (line.find("\033[38;5;") == string::npos &&
      line.find("\033[38;2;") == string::npos)
    throw runtime_error("missing telemetry colors");
  auto plain = regex_replace(line, regex("\033\\[[0-9;]+m"), "");
  for (auto text : {"layout·investigator 1/1✓", "ctx1 wiki1 skills0", "ready1",
                    "Dec 2 40↑ 8↓ $0.00600", "Emb 1 120t ~$0.00200"})
    if (plain.find(text) == string::npos)
      throw runtime_error("missing same-line metric " + string(text) + " in " +
                          plain);
  p.until("Workers 0 active / 1 used");
  p.until("ollama/worker");
  p.buffer.clear();
  p.send("/agents\r");
  p.until("layout · investigator");
  p.until("worker-a");
  p.finish();
  setenv("NO_COLOR", "1", 1);
}

void check_mcp_overflow(const char *exe) {
  string id;
  save(config_path(), R"({"live_models":false,"live_quota":false})", true);
  {
    auto root = fs::current_path();
    Journal j(workspace_state(root), "", root);
    id = j.id;
    j.event("prompt", {{"text", "mcp overflow"}});
    for (auto [server, tool] :
         vector<pair<string, string>>{{"srv-a", "tool-one"},
                                      {"srv-b", "tool-two"},
                                      {"srv-c", "tool-three"},
                                      {"srv-d", "tool-four"}})
      j.event("mcp_dispatch",
              {{"role", "main"}, {"id", server + tool}, {"server", server}, {"tool", tool}});
    j.event("turn_outcome", {{"status", "complete"}});
  }
  auto footer_row = [&](unsigned short width) {
    Pty p(exe, id, width);
    p.until("Ctrl-D");
    p.until("Tools 0  MCP 4");
    auto start = p.buffer.find("Tools 0  MCP 4");
    auto end = p.buffer.find_first_of("\r\n", start);
    auto line = p.buffer.substr(start, end == string::npos ? string::npos : end - start);
    p.finish();
    return regex_replace(line, regex("\033\\[[0-9;]*m"), "");
  };
  setenv("NO_COLOR", "1", 1);
  auto narrow = footer_row(80);
  if (narrow.find("srv-a/tool-one 1") == string::npos ||
      narrow.find("srv-d/tool-four") != string::npos ||
      !regex_search(narrow, regex(R"( \+[1-3](\b|$))")))
    throw runtime_error("Narrow MCP footer missing +N overflow indicator: " +
                        narrow);
  auto wide = footer_row(160);
  for (auto entry : {"srv-a/tool-one 1", "srv-b/tool-two 1",
                     "srv-c/tool-three 1", "srv-d/tool-four 1"})
    if (wide.find(entry) == string::npos)
      throw runtime_error("Wide MCP footer omitted " + string(entry) + " in " +
                          wide);
  if (regex_search(wide, regex(R"( \+[0-9]+(\b|$))")))
    throw runtime_error("Wide MCP footer unexpectedly showed +N overflow: " +
                        wide);
}

void check_background_shell(const char *exe) {
  LocalProvider provider;
  provider.release = true;
  Json cfg = {{"model", "ollama/fixture"},
              {"live_models", false},
              {"providers", {{"ollama", {{"base_url", provider.endpoint()}}}}}};
  save(config_path(), cfg.dump(), true);
  Pty p(exe);
  p.until("Ctrl-D");
  p.buffer.clear();
  p.send("Background shell question\r");
  p.until("BG 1");
  p.until("/jobs");
  pid_t sleep = 0;
  wait_fixture(
      [&] { return (sleep = shell_sleep(p.child)) > 0 && provider.turns >= 2; },
      "concurrent model turn and background sleep");
  smatch m;
  if (!regex_search(p.buffer, m, regex("background shell ([0-9a-f]{12})")))
    throw runtime_error("background launch missing id");
  string id = m[1];
  p.buffer.clear();
  p.send("/jo");
  p.until("› /jobs");
  p.send("\025/jobs " + id + "\r");
  p.until("job-ready");
  p.buffer.clear();
  p.send("/jobs cancel ");
  p.until("Cancel a running shell");
  p.until("› " + id);
  p.send("\t");
  p.until("/jobs cancel " + id);
  if (!shell_sleep(p.child))
    throw runtime_error("Tab cancelled without explicit submission");
  p.send("\r");
  p.until("cancelling");
  p.until("Corrected answer");
  p.until("Ctrl-D");
  if (kill(sleep, 0) != -1 || errno != ESRCH)
    throw runtime_error("cancelled background shell leaked a child");
  p.finish();
}

void check_sota_tui_regressions(const char *exe) {
  // 1. command_help() dynamic column alignment (no collision on long /semantic)
  auto help = command_help();
  auto sem = help.find("  /semantic [--offset N] [--in DIR] Q");
  if (sem == string::npos)
    throw runtime_error("Missing /semantic line in command_help");
  auto sem_end = help.find('\n', sem);
  auto sem_line = help.substr(sem, sem_end - sem);
  if (sem_line.find("Q  ") == string::npos)
    throw runtime_error("command_help column overflow on /semantic: " + sem_line);

  // 2. Color tier ladder (NO_COLOR="" vs NO_COLOR=1, 16-color, 256-color, truecolor)
  //    and rich Markdown rendering (tables, blockquotes, lists, code cards, italic, nested)
  auto capture_pty = [&](const char *no_color, const char *term,
                         const char *colorterm, const char *locale_val,
                         const function<void()> &fn) {
    int fd;
    winsize sz{28, 84, 0, 0};
    auto child = forkpty(&fd, nullptr, nullptr, &sz);
    if (child < 0)
      throw runtime_error("forkpty failed");
    if (!child) {
      if (no_color)
        setenv("NO_COLOR", no_color, 1);
      else
        unsetenv("NO_COLOR");
      if (term)
        setenv("TERM", term, 1);
      else
        unsetenv("TERM");
      if (colorterm)
        setenv("COLORTERM", colorterm, 1);
      else
        unsetenv("COLORTERM");
      if (locale_val)
        setenv("LC_ALL", locale_val, 1);
      fn();
      _exit(0);
    }
    string out;
    char buf[4096];
    ssize_t n;
    while ((n = read(fd, buf, sizeof buf)) > 0)
      out.append(buf, n);
    close(fd);
    int st = 0;
    waitpid(child, &st, 0);
    if (!WIFEXITED(st) || WEXITSTATUS(st))
      throw runtime_error("PTY color/markdown child failed");
    return out;
  };
  auto md_sample = [&] {
    Terminal t(false);
    t.answer("# Title\n## Section\n> Quote line\n- Item **bold `code`** and "
             "*ital* and ~~old~~\n\n| A | B |\n| --- | --- |\n| x | y |\n\n"
             "```cpp\nint v = 1;\n```");
  };
  auto empty_nc = capture_pty("", "xterm-256color", "truecolor", nullptr, md_sample);
  if (empty_nc.find("\033[38;2;") == string::npos ||
      empty_nc.find("╭─ cpp") == string::npos ||
      empty_nc.find("╰─") == string::npos ||
      empty_nc.find("┼") == string::npos ||
      empty_nc.find("•") == string::npos ||
      empty_nc.find("\033[1m") == string::npos ||
      empty_nc.find("`code`") != string::npos ||
      empty_nc.find("\033[3mital\033[0m") == string::npos ||
      empty_nc.find("\033[9m") == string::npos ||
      empty_nc.find("old\033[0m") == string::npos ||
      empty_nc.find("int v = 1;") == string::npos)
    throw runtime_error("NO_COLOR=\"\" or truecolor Markdown formatting failed");

  auto c256 = capture_pty(nullptr, "xterm-256color", "", nullptr, md_sample);
  if (c256.find("\033[38;5;") == string::npos ||
      c256.find("\033[38;2;") != string::npos)
    throw runtime_error("256-color tier emitted wrong SGR sequences");

  auto c16 = capture_pty(nullptr, "linux", "", nullptr, md_sample);
  if (c16.find("\033[38;5;") != string::npos ||
      c16.find("\033[38;2;") != string::npos ||
      c16.find("\033[3") == string::npos)
    throw runtime_error("16-color fallback leaked 256/RGB escapes or dropped color");

  // 3. Modern input escapes (SGR mouse/focus/OSC non-leak, Ctrl+W, Ctrl+Left/Right,
  //    Shift+Enter, Ctrl+L, Shift+Tab), LC_ALL=C UTF-8 width, SIGWINCH, SIGTSTP/SIGCONT,
  //    and balanced DEC 2026 synchronized output.
  save(config_path(),
       R"({"model":"ollama/alpha","embedding_model":"ollama/embed-only","live_models":false,"live_quota":false,"favorites":["ollama/alpha","ollama/alpine"]})",
       true);
  // Embedding-only model must not leak into chat /model picker even without discovery metadata.
  {
    auto cfg = configuration();
    const Json empty_inv = Json::object();
    Commands cmds(cfg, "mk-embed-check", empty_inv);
    auto items = cmds.preview("/model ").items;
    for (const auto &it : items)
      if (it.name == "ollama/embed-only")
        throw runtime_error("embedding_model leaked into /model picker");
  }
  unsetenv("NO_COLOR");
  setenv("COLORTERM", "truecolor", 1);
  setenv("TERM", "xterm-256color", 1);
  {
    Pty p(exe);
    p.until("Ctrl-D");
    // Check DEC 2026 sync output is balanced in initial render.
    auto count_sub = [](const string &hay, const string &needle) {
      size_t n = 0, pos = 0;
      while ((pos = hay.find(needle, pos)) != string::npos) {
        ++n;
        pos += needle.size();
      }
      return n;
    };
    if (count_sub(p.buffer, "\033[?2026h") == 0 ||
        count_sub(p.buffer, "\033[?2026h") != count_sub(p.buffer, "\033[?2026l"))
      throw runtime_error("Unbalanced DEC 2026 sync output on startup");

    // SGR mouse wheel/click, focus in/out, and OSC reply must NEVER leak bytes into draft.
    p.buffer.clear();
    p.send("/note clean\033[<64;120;35M\033[I\033[O\033]11;rgb:0000/0000/0000\007ok\r");
    p.until("Recorded");

    // Ctrl+W deletes previous word; Ctrl+Left/Right jumps words; Shift+Enter inserts newline.
    p.buffer.clear();
    p.send("/note alpha dropme\027beta\033[1;5Dpre-\033[1;5C\033[13;2uend\r");
    p.until("Recorded");

    // Ctrl+L clears screen and cleanly redraws.
    p.buffer.clear();
    p.send("\014");
    p.until("\033[2J\033[H");
    p.until("Ctrl-D");

    // Shift+Tab navigates picker upward (wraps from first item to /exit).
    p.buffer.clear();
    p.send("/\033[Z");
    p.until("/exit");
    p.send("\003");

    // Hold the terminal's output queue closed while the editor writes a
    // new frame. A resize must not poison stdout for subsequent redraws.
    int slave = open(ptsname(p.fd), O_RDWR | O_NOCTTY | O_CLOEXEC);
    if (slave < 0 || tcflow(slave, TCOOFF))
      throw runtime_error("Cannot hold PTY output");
    p.buffer.clear();
    p.send("/model ");
    this_thread::sleep_for(chrono::milliseconds(60));
    winsize held{24, 81, 0, 0};
    int resize = ioctl(p.fd, TIOCSWINSZ, &held);
    this_thread::sleep_for(chrono::milliseconds(20));
    int released = tcflow(slave, TCOON);
    close(slave);
    if (resize || released)
      throw runtime_error("Cannot resize or release PTY output");
    p.until("Row 1/");
    p.buffer.clear();
    p.send("\033[B");
    p.until("Row 2/");
    p.send("\003");
    p.until("Ctrl-D");

    // Narrow UTF-8 resize + SIGWINCH must keep valid UTF-8 and not crash.
    p.buffer.clear();
    p.send("/model ");
    p.until("Main model");
    winsize tiny{14, 34, 0, 0};
    p.buffer.clear();
    ioctl(p.fd, TIOCSWINSZ, &tiny);
    p.until("Row 1/");
    p.buffer.clear();
    p.send("\033");
    this_thread::sleep_for(chrono::milliseconds(5));
    kill(p.child, SIGWINCH);
    p.send("[B");
    p.until("Row 2/");
    if (!valid_utf8(p.buffer))
      throw runtime_error("Narrow picker resize produced invalid UTF-8");
    winsize wide{34, 120, 0, 0};
    ioctl(p.fd, TIOCSWINSZ, &wide);
    kill(p.child, SIGWINCH);
    p.buffer.clear();
    p.send("\003");
    // A pending Ctrl-C can be interpreted as SIGINT if the driver processes
    // it after suspension has restored ISIG. Observe the cleared picker first.
    p.until("Ctrl-D");

    // SIGTSTP must restore ICANON|ECHO and reset modes; SIGCONT must re-enter raw mode cleanly.
    p.buffer.clear();
    kill(p.child, SIGTSTP);
    p.until("\033[?2026l\033[?2004l\033[0m\033[?25h");
    wait_fixture(
        [&] {
          int status = 0;
          return waitpid(p.child, &status, WUNTRACED | WNOHANG) == p.child &&
                 WIFSTOPPED(status);
        },
        "editor process stopped before resume");
    wait_fixture(
        [&] {
          termios st{};
          return tcgetattr(p.fd, &st) == 0 && (st.c_lflag & ICANON) &&
                 (st.c_lflag & ECHO);
        },
        "termios restore on SIGTSTP");
    p.buffer.clear();
    kill(p.child, SIGCONT);
    p.until("\033[?2004h");
    wait_fixture(
        [&] {
          termios st{};
          return tcgetattr(p.fd, &st) == 0 && !(st.c_lflag & ICANON) &&
                 !(st.c_lflag & ECHO);
        },
        "raw mode restore on SIGCONT");

    // Export and verify keyboard editing results.
    p.buffer.clear();
    p.send("/export sota-check.jsonl\r");
    p.until("Saved  sota-check.jsonl");
    p.finish();

    auto exported = read_file("sota-check.jsonl");
    if (exported.find("cleanok") == string::npos)
      throw runtime_error("Long CSI/OSC/mouse sequence leaked characters into draft");
    if (exported.find("alpha pre-beta\\nend") == string::npos)
      throw runtime_error("Ctrl+W / Ctrl+Left / Ctrl+Right / Shift+Enter editing failed");
  }
  setenv("NO_COLOR", "1", 1);
}

void check_directives_cli(const char *exe) {
  auto ddir = config_path().parent_path() / "directives";
  error_code ec;
  fs::remove_all(ddir, ec);
  private_dir(ddir);
  save(ddir / "engineering.md",
       "Scope: Engineering discipline.\nKeep modules focused.\n", true);
  save(ddir / "subagents.md",
       "Scope: Subagent rules.\nReport exact evidence.\n", true);

  // Verify /directives completion menu entries offline.
  {
    Json cfg = {{"model", "ollama/fixture"}};
    Commands menu(cfg, "mk-example", Json::object());
    auto preview = menu.preview("/directives ");
    auto has_item = [&](const string &name) {
      return any_of(preview.items.begin(), preview.items.end(),
                    [&](const Choice &c) { return c.name == name; });
    };
    if (!has_item("reload") || !has_item("engineering.md") ||
        !has_item("subagents.md"))
      throw runtime_error("/directives completion missing expected entries");
  }

  // Verify /directives, /directives <name>, /directives reload, and rejection
  // inside an offline PTY session with isolated XDG_CONFIG_HOME.
  {
    Pty p(exe);
    p.until("Ctrl-D");
    p.buffer.clear();
    p.send("/directives\r");
    p.until("Use /directives <name>");
    if (p.buffer.find("mode: index") == string::npos ||
        p.buffer.find("engineering.md") == string::npos ||
        p.buffer.find("subagents.md") == string::npos)
      throw runtime_error("/directives list missing expected files");

    p.buffer.clear();
    p.send("/directives engineering.md\r");
    p.until("Keep modules focused.");

    save(ddir / "extra.md", "Scope: Extra rule.\nAdded dynamically.\n", true);
    p.buffer.clear();
    p.send("/directives reload\r");
    p.until("5 active, changed");

    p.buffer.clear();
    p.send("/directives reload\r");
    p.until("5 active, unchanged");

    p.buffer.clear();
    p.send("/directives ../secret\r");
    p.until("Unknown directive");
    p.finish();
  }

  fs::remove_all(ddir, ec);
}

void check_reliability_fixes(const char *) {
  // /mcp completion must tolerate missing or non-object config["mcp"].
  for (const Json &bad : {Json::object(), Json{{"mcp", nullptr}},
                          Json{{"mcp", "bad"}}, Json{{"mcp", Json::array()}}}) {
    Commands menu(bad, "mk-example", Json::object());
    if (!menu.preview("/mcp ").items.empty())
      throw runtime_error("/mcp completion should ignore non-object config");
  }

  // /directives completion and read-only loading must never mutate disk.
  auto ddir = config_path().parent_path() / "directives";
  error_code ec;
  fs::remove_all(ddir, ec);
  if (fs::exists(ddir))
    throw runtime_error("failed to clear directives dir before read-only check");
  {
    Json cfg = {{"model", "ollama/fixture"}};
    Commands menu(cfg, "mk-example", Json::object());
    auto preview = menu.preview("/directives ");
    if (preview.items.empty() || preview.items.front().name != "reload")
      throw runtime_error("/directives completion missing reload");
    (void)load_directives(cfg, false, true);
    if (fs::exists(ddir))
      throw runtime_error("read-only directives load mutated disk");
  }

  // price_usage must tolerate missing/unpriced journals without throwing.
  auto sdir = fs::path(env("XDG_STATE_HOME")) / "reliability-state";
  private_dir(sdir);
  {
    Journal j(sdir, "", fs::current_path());
    Json cfg = {{"model", "ollama/fixture"}};
    price_usage(cfg, j);
    j.event("usage", {{"model", "ollama/fixture"},
                      {"role", "main"},
                      {"usage", {{"input", 100}, {"output", 20}}}});
    price_usage(cfg, j);
  }

  // SpillStore query total_matches must count chunk-boundary matches after truncation.
  {
    SpillStore store(sdir, "spill-boundary-session");
    string payload = "NEEDLE\n";
    payload += string(16384 - 7 - 4, 'a') + "NEEDLE\n";
    payload += string(16384 - 3 - 3, 'b') + "needle\n";
    SpillEntry entry = store.write("boundary", payload);
    Json ci = store.read_slice(entry.id, 1, 1, "NEEDLE", true);
    if (!ci.value("truncated", false) || ci.at("matches").size() != 1 ||
        ci.value("total_matches", size_t{0}) != 3)
      throw runtime_error("SpillStore dropped boundary match after truncation (ci): " +
                          ci.dump());
    Json cs = store.read_slice(entry.id, 1, 1, "NEEDLE", false);
    if (!cs.value("truncated", false) || cs.at("matches").size() != 1 ||
        cs.value("total_matches", size_t{0}) != 2)
      throw runtime_error("SpillStore dropped boundary match after truncation (cs): " +
                          cs.dump());

    // Planted FIFOs must never hang SpillStore, session_ops, or session_search.
    fs::path spill_fifo = entry.path.parent_path() / "planted.txt";
    if (::mkfifo(spill_fifo.c_str(), 0600) != 0)
      throw runtime_error("failed to create spill FIFO");
    (void)store.list();
    bool rejected = false;
    try {
      (void)store.read_slice("planted");
    } catch (const runtime_error &) {
      rejected = true;
    }
    if (!rejected)
      throw runtime_error("SpillStore::read_slice must reject planted FIFO");
  }
  {
    fs::path jfifo = sdir / "planted.jsonl";
    if (::mkfifo(jfifo.c_str(), 0600) != 0)
      throw runtime_error("failed to create journal FIFO");
    (void)session_lineage_info(sdir);
    SessionSearchIndex idx(sdir);
    (void)idx.sync();
  }
  fs::remove_all(sdir, ec);
}

void check_shell_cancellation(const char *exe) {
  LocalProvider provider;
  provider.release = true;
  Json cfg = {{"model", "ollama/fixture"},
              {"providers", {{"ollama", {{"base_url", provider.endpoint()}}}}}};
  save(config_path(), cfg.dump(), true);
  Pty p(exe);
  p.until("Ctrl-D");
  p.buffer.clear();
  p.send("Slow shell question\r");
  p.until("shell  sleep 8");
  pid_t sleep = 0;
  wait_fixture([&] { return (sleep = shell_sleep(p.child)) > 0; },
               "sleep inside the shell sandbox");
  p.send("\003");
  p.until("Cancelled. Completed actions remain");
  p.until("Ctrl-D");
  if (kill(sleep, 0) != -1 || errno != ESRCH)
    throw runtime_error("Cancelled shell left its sleep process running");
  p.finish();
}
} // namespace
int main(int argc, char **argv) {
  try {
    if (argc != 2)
      return 1;
    if (string_view(argv[1]) == "--slow-mcp" ||
        string_view(argv[1]) == "--doctor-mcp")
      return fixture_mcp(string_view(argv[1]) == "--doctor-mcp");
    Fixture home;
    private_dir(config_path().parent_path());
    save(config_path(), R"({"live_models":false})", true);
    check_terminal_text_units();
    check_answer_format();
    string id;
    {
      Pty first(argv[1]);
      first.until("Ctrl-D");
      smatch m;
      if (!regex_search(first.buffer, m, regex("mk-[0-9a-f]{24}")))
        throw runtime_error("No session id");
      id = m.str();
      for (const string &panel : {"Tools", "Context", "Usage", "Decisions / failures",
                                  "System", "History / recovery"}) {
        first.buffer.clear();
        first.send("\020");
        first.until(panel);
      }
      first.send("\020\020"); // compact, then return to Agents
      first.send(
          "/model ollama/fixture\r/sub-model lmstudio/local\r/decision-model "
          "off\r/embedding-model ollama/embed\r");
      first.until("Embeddings  ollama/embed");
      termios mode{};
      if (tcgetattr(first.fd, &mode) || (mode.c_lflag & ICANON) ||
          (mode.c_iflag & ICRNL))
        throw runtime_error("Interactive command left the terminal line discipline enabled");
      winsize size{20, 45, 0, 0};
      ioctl(first.fd, TIOCSWINSZ, &size);
      first.send("\033[200~/note prefix-that-must-not-run" +
                 string(66000, 'Z') + "\033[201~\r");
      first.until("Input discarded");
      first.send("\033[200~/note two lines\r\n/quit\033[201~\r");
      first.until("Recorded");
      auto rejected = first.buffer.find("Input discarded");
      auto next = first.buffer.find("two lines", rejected);
      if (next == string::npos ||
          first.buffer.find("\033[?2004l", rejected) < next)
        throw runtime_error("Editor left raw mode during paste recovery");
      fs::create_directory("my source");
      save("my source/example.cpp", "needle");
      first.send("/index --in \"my source\" needle\r");
      first.until("my source/example.cpp");
      first.send("/export saved.jsonl\r");
      first.until("Saved  saved.jsonl");
      first.finish();
      if (read_file("saved.jsonl").find("prefix-that-must-not-run") !=
          string::npos)
        throw runtime_error("oversized paste was partially submitted");
      if (read_file("saved.jsonl").find("two lines\\n/quit") == string::npos) {
        auto exported = read_file("saved.jsonl");
        auto where = exported.find("two lines");
        throw runtime_error("Paste split into commands: " +
                            (where == string::npos
                                 ? "missing note"
                                 : exported.substr(where, 50)));
      }
    }
    {
      Pty resumed(argv[1], id);
      resumed.until("ollama/fixture");
      resumed.send("/sub-model\r/notes\r");
      resumed.until("Workers  lmstudio/local");
      resumed.until("two lines");
      resumed.finish();
    }
    {
      Pty switcher(argv[1]);
      switcher.until("Ctrl-D");
      smatch m;
      if (!regex_search(switcher.buffer, m, regex("mk-[0-9a-f]{24}")))
        throw runtime_error("No source session");
      auto original = m.str();
      switcher.until("ollama/fixture");
      switcher.send("/model chatgpt/default\r");
      switcher.until("Main  chatgpt/default");
      switcher.send("/resume two lines");
      switcher.until("› two lines");
      switcher.until(id.substr(0, 10));
      switcher.buffer.clear();
      switcher.send("\r");
      switcher.until("ollama/fixture");
      switcher.until("Ctrl-D");
      switcher.buffer.clear();
      auto decoy =
          run({argv[1], "-p", "/note mentions " + original}, "", 5, 4096);
      if (decoy.code)
        throw runtime_error("Could not prepare conflicting preview");
      switcher.send("/resume " + original + "\r");
      switcher.until("chatgpt/default");
      switcher.until("Ctrl-D");
      switcher.buffer.clear();
      switcher.send("/session\r");
      switcher.until("makorin resume " + original);
      {
        Pty other(argv[1], id);
        other.until("Ctrl-D");
        switcher.buffer.clear();
        switcher.send("/resume " + id + "\r");
        switcher.until("Session already open");
        switcher.buffer.clear();
        switcher.send("/session\r");
        switcher.until("makorin resume " + original);
        other.finish();
      }
      switcher.finish();
    }
    {
      Pty interrupted(argv[1]);
      interrupted.until("Ctrl-D");
      termios state{};
      if (tcgetattr(interrupted.fd, &state) || (state.c_lflag & ICANON))
        throw runtime_error("editor failed to enter raw mode");
      kill(interrupted.child, SIGTERM);
      interrupted.until("Resume  makorin resume");
      int status = 0;
      waitpid(interrupted.child, &status, 0);
      interrupted.child = -1;
      if (!WIFEXITED(status) || WEXITSTATUS(status) != 128 + SIGTERM ||
          tcgetattr(interrupted.fd, &state) || !(state.c_lflag & ICANON) ||
          !(state.c_lflag & ECHO))
        throw runtime_error("termination failed to restore terminal");
    }
    auto listing = run({argv[1], "sessions"}, "", 4, 2048);
    if (listing.code || listing.out.find(id) == string::npos ||
        listing.out.find("two lines") == string::npos)
      throw runtime_error("Missing from sessions");
    // Each independent scenario starts with its own user defaults.
    for (auto check :
         {check_picker, check_catalogs, check_quotas, check_live_discovery,
          check_live_picker, check_steering, check_doctor,
          check_mcp_cancellation, check_shell_cancellation,
          check_background_shell, check_activity, check_mcp_overflow,
          check_sota_tui_regressions}) {
      auto dir = home.base + "/" + mk::random_id(5);
      private_dir(dir);
      setenv("XDG_STATE_HOME", dir.c_str(), 1);
      check(argv[1]);
    }
    {
      Pty editing(argv[1]);
      editing.until("Ctrl-D");
      // Editing removes a complete grapheme, including combining marks and ZWJ.
      editing.send("/note grapheme e\xcc\x81\177ok\r");
      editing.until("Recorded");
      editing.send("/note emoji \xf0\x9f\x91\xa9\xe2\x80\x8d\xf0\x9f\x92\xbb\177done\r");
      editing.send("/note multi\017line\r");
      editing.send("/export editor-check.jsonl\r");
      editing.until("Saved  editor-check.jsonl");
      auto edited = read_file("editor-check.jsonl");
      if (edited.find("grapheme ok") == string::npos ||
          edited.find("emoji done") == string::npos ||
          edited.find("multi\\nline") == string::npos)
        throw runtime_error("Unicode grapheme or multiline editing failed");
      editing.finish();
    }
    {
      string crash_id;
      {
        Pty unfinished(argv[1]);
        unfinished.until("Ctrl-D");
        smatch m;
        if (!regex_search(unfinished.buffer, m, regex("mk-[0-9a-f]{24}")))
          throw runtime_error("No session id for draft recovery");
        crash_id = m.str();
        unfinished.buffer.clear();
        unfinished.send("/note recovered-draft");
        unfinished.until("recovered-draft");
        auto path = workspace_state(fs::current_path()) / (crash_id + ".draft");
        struct stat st{};
        if (stat(path.c_str(), &st) || (st.st_mode & 077))
          throw runtime_error("Draft checkpoint is not private");
        kill(unfinished.child, SIGKILL);
        waitpid(unfinished.child, nullptr, 0);
        unfinished.child = -1;
      }
      Pty recovered(argv[1], crash_id);
      recovered.until("Review held input");
      if (recovered.buffer.find("Recorded") != string::npos)
        throw runtime_error("Recovered draft ran without confirmation");
      recovered.send("\r");
      recovered.until("Press Enter again");
      recovered.send("\r");
      recovered.until("Recorded");
      recovered.finish();
      auto path = workspace_state(fs::current_path()) / (crash_id + ".draft");
      if (fs::exists(path))
        throw runtime_error("Submitted draft checkpoint remains");
    }
    {
      // Input recall survives a restart without writing credentials to disk.
      const auto path =
          workspace_state(fs::current_path()) / "prompt-history.json";
      const string token = "ghp_" + string(36, 'a');
      {
        Pty first(argv[1]);
        first.until("Ctrl-D");
        first.send("/note recall-oldest\r");
        first.until("Recorded");
        first.buffer.clear();
        first.send("/note recall-top\017recall-bottom\r");
        first.until("Recorded");
        first.buffer.clear();
        first.send("/note recall " + token + "\r");
        first.until("Recorded");
        first.finish();
      }
      struct stat st{};
      if (stat(path.c_str(), &st) || (st.st_mode & 077))
        throw runtime_error("Prompt history is not private");
      auto saved = read_file(path);
      if (saved.find(token) != string::npos ||
          saved.find("[redacted]") == string::npos ||
          saved.find("/quit") != string::npos)
        throw runtime_error("Prompt history kept a credential or exit command");
      Pty second(argv[1]);
      second.until("Ctrl-D");
      second.send("\033[A");
      second.until("[redacted]");
      second.send("\033[A");
      second.until("recall-bottom");
      // Up leaves a multi-line entry from its first line.
      second.buffer.clear();
      second.send("\033[A\033[A");
      second.until("› /note recall-oldest");
      second.buffer.clear();
      second.send("\003/mode human\r");
      second.until("[HUMAN]");
      second.buffer.clear();
      second.send("/mode confirm\r");
      second.until("[CONFIRM]");
      second.finish();
      save(path, "{broken", true);
      Pty third(argv[1]);
      third.until("Ctrl-D");
      third.send("/note recall-after-damage\r");
      third.until("Recorded");
      third.finish();
      if (read_file(path).find("recall-after-damage") == string::npos)
        throw runtime_error("Damaged prompt history was not replaced");
    }
    {
      // Verify /models <role>, unknown role rejection, and --in unclosed quote rejection.
      auto r = run({argv[1]}, "/models worker\n/models bogus\n/index --in \"unclosed\n/quit\n", 10, 65536);
      if (r.out.find("Workers") == string::npos)
        throw runtime_error("/models worker did not show Workers role");
      if ((r.out + r.err).find("Unknown role 'bogus'") == string::npos)
        throw runtime_error("/models bogus was not rejected");
      if ((r.out + r.err).find("Unclosed quote in --in DIR") == string::npos)
        throw runtime_error("unclosed --in quote was not rejected");
    }
    {
      // Compare SSOT bounds, usage_table legend/provider columns, and /commands fixes.
      if (compare_min != 2 || compare_max != 6)
        throw runtime_error("compare_min/compare_max SSOT mismatch");
      bool rejected_one = false, rejected_seven = false;
      try {
        (void)model_comparison(Json::object(), Json::object(), {"ollama/a"});
      } catch (const invalid_argument &) {
        rejected_one = true;
      }
      try {
        (void)model_comparison(Json::object(), Json::object(),
                               {"ollama/a", "ollama/b", "ollama/c", "ollama/d",
                                "ollama/e", "ollama/f", "ollama/g"});
      } catch (const invalid_argument &) {
        rejected_seven = true;
      }
      if (!rejected_one || !rejected_seven)
        throw runtime_error("model_comparison did not enforce compare_min/max");

      Json inv = {
          {"ollama",
           {{"ids", Json::array({"ollama/cheap"})},
            {"metadata",
             {{"ollama/cheap",
               {{"kind", "chat"},
                {"pricing_usd_per_token",
                 {{"prompt", 1.5e-7}, {"completion", 3e-6}}}}}}}}},
          {"openrouter", {{"loading", true}}}};
      Json cfg = {{"model", "ollama/cheap"},
                  {"sub_model", ""},
                  {"decision_model", "openrouter/typesafe/jev-1.16"},
                  {"embedding_model", ""},
                  {"review_model", ""}};
      Commands cmds(cfg, "mk-test", inv);
      auto nonsub = cmds.preview("/compare ollama/no-such-model");
      if (nonsub.title.find("No matching subscription model") != string::npos ||
          nonsub.title.find("No matching model") == string::npos)
        throw runtime_error("Non-subscription miss showed subscription message");
      auto dec = cmds.preview("/decision-model ");
      bool kept_saved = any_of(dec.items.begin(), dec.items.end(),
                               [](const Choice &c) {
                                 return c.name == "openrouter/typesafe/jev-1.16" &&
                                        c.detail.find("unverified") != string::npos;
                               });
      if (!kept_saved)
        throw runtime_error("Saved decision model hidden while inventory loading");
      auto loading_or = cmds.preview("/compare OpenRouter/missing");
      if (!loading_or.waiting_for_match)
        throw runtime_error("waiting_for_match did not lowercase provider key");
      auto model_menu = cmds.preview("/model ollama/cheap");
      bool fixed_price = any_of(model_menu.items.begin(), model_menu.items.end(),
                                [](const Choice &c) {
                                  return c.name == "ollama/cheap" &&
                                         c.detail.find("$0.15/$3") != string::npos &&
                                         c.detail.find("e-") == string::npos;
                                });
      if (!fixed_price)
        throw runtime_error("Catalog price used scientific notation or wrong decimal");

      Json stats = {{"cost", 0.0},
                    {"subscription_calls", 2},
                    {"input_unknown", 1},
                    {"rounds", 3},
                    {"input", 10},
                    {"output", 5},
                    {"provider_totals",
                     {{"ollama",
                       {{"cost", 0.0},
                        {"subscription_calls", 2},
                        {"rounds", 3},
                        {"input", 10},
                        {"output", 5}}}}}};
      auto table = usage_table(stats);
      if (table.find("$0.00000 + sub") == string::npos ||
          table.find("3 calls") == string::npos ||
          table.find("2 subscription calls") == string::npos ||
          table.find("? unavailable") == string::npos)
        throw runtime_error("usage_table missed + sub, provider cols, or legend");
      auto legend_cache = usage_table({{"cache_incomplete", 1}});
      if (legend_cache.find("? unavailable") == string::npos)
        throw runtime_error("usage_table suppressed legend for cache_incomplete");

      auto cli_checks =
          run({argv[1]},
              "/goal\n/why NoSuchEntry\n/learning NoSuchEntry\n/health\n"
              "/semantic --in src --offset 2 query\n"
              "/semantic --offset 2 --in src query\n/quit\n",
              10, 65536);
      if (cli_checks.out.find("No active goal. Usage: /goal TASK") == string::npos)
        throw runtime_error("Empty /goal did not print usage hint");
      if (cli_checks.out.find("No matches") == string::npos)
        throw runtime_error("/why or /learning did not print No matches");
      for (auto key : {"\"tool_failures\"", "\"unpriced\"",
                       "\"unpriced_requests\"", "\"compactions\""})
        if (cli_checks.out.find(key) == string::npos)
          throw runtime_error(string("/health missing ") + key);
      if ((cli_checks.out + cli_checks.err).find("Expected --offset") != string::npos ||
          (cli_checks.out + cli_checks.err).find("Expected --in") != string::npos)
        throw runtime_error("/semantic flag ordering failed");

      // Wave 2C-1 real-binary CLI checks: slash commands, -c/--continue, -r prefix,
      // flag errors, and -p --json against a local loopback mock.
      auto cfg_file = config_path();
      optional<string> prev_cfg;
      if (fs::exists(cfg_file))
        prev_cfg = read_file(cfg_file);
      struct RestoreCfg {
        fs::path p;
        optional<string> old;
        ~RestoreCfg() {
          if (old)
            save(p, *old, true);
        }
      } restore_cfg{cfg_file, prev_cfg};

      auto slash = run({argv[1]},
                       "/context\n/compact\n/autocompact\n/autocompact 200k\n"
                       "/autocompact default\n/effort\n/effort xhigh\n/effort\n"
                       "/goal status\n/goal clear\n/new\n/session\n/quit\n",
                       10, 65536);
      if (slash.code != 0)
        throw runtime_error("Wave 2C-1 slash command run failed: " + slash.err);
      for (const char *needle : {"Context:", "Nothing to compact.",
                                 "Auto-compact at ", "Auto-compact set to ",
                                 "reset to default", "Effort:",
                                 "Effort set to xhigh",
                                 "No active goal. Usage: /goal TASK",
                                 "Goal cleared.", "New session  mk-"}) {
        if (slash.out.find(needle) == string::npos)
          throw runtime_error(string("Wave 2C-1 slash output missing: ") +
                              needle);
      }

      // -c / --continue and -r <prefix>
      auto marked = run({argv[1]}, "/note continue-marker-2c1\n/quit\n", 10, 65536);
      smatch sid_match;
      if (marked.code != 0 ||
          (!regex_search(marked.err, sid_match, regex("mk-[0-9a-f]{24}")) &&
           !regex_search(marked.out, sid_match, regex("mk-[0-9a-f]{24}"))))
        throw runtime_error("Could not capture session ID for -c/-r test");
      string saved_id = sid_match.str();
      for (auto flag : {"-c", "--continue"}) {
        auto cont = run({argv[1], flag}, "/notes\n/quit\n", 10, 65536);
        if (cont.code != 0 || cont.out.find("continue-marker-2c1") == string::npos)
          throw runtime_error(string("Resume via ") + flag + " lost saved note");
      }
      auto pref = run({argv[1], "-r", saved_id}, "/notes\n/quit\n", 10, 65536);
      if (pref.code != 0 || pref.out.find("continue-marker-2c1") == string::npos)
        throw runtime_error("Resume via -r exact ID lost saved note");
      auto short_pref =
          run({argv[1], "-r", saved_id.substr(0, 15)}, "/notes\n/quit\n", 10, 65536);
      if (short_pref.code != 0 ||
          short_pref.out.find("continue-marker-2c1") == string::npos)
        throw runtime_error("Resume via -r prefix lost saved note");

      // Flag conflict and --budget pricing rejection checks
      auto bad_json = run({argv[1], "--json"}, "", 5, 4096);
      if (bad_json.code == 0 ||
          bad_json.err.find("--json requires") == string::npos)
        throw runtime_error("Bare --json was not rejected cleanly");
      auto bad_combo = run({argv[1], "-c", "-r", saved_id}, "", 5, 4096);
      if (bad_combo.code == 0 ||
          bad_combo.err.find("Cannot combine") == string::npos)
        throw runtime_error("-c combined with -r was not rejected cleanly");
      auto bad_budget = run({argv[1], "-p", "hi", "--model", "ollama/unpriced",
                             "--budget", "1.0"},
                            "", 5, 4096);
      if (bad_budget.code == 0 ||
          bad_budget.err.find("--budget requires known model pricing") ==
              string::npos)
        throw runtime_error("--budget on unpriced model was not rejected");

      // -p --json against local loopback mock
      mk_fixture::Loopback json_mock([&](const string &req) -> mk_fixture::HttpReply {
        if (req.find("/v1/chat/completions") != string::npos) {
          Json body = {
              {"id", "chatcmpl-mock"},
              {"object", "chat.completion"},
              {"model", "json-mock"},
              {"choices",
               Json::array({{{"index", 0},
                              {"finish_reason", "stop"},
                              {"message",
                               {{"role", "assistant"},
                                {"content", "hello-from-mock"}}}}})},
              {"usage", {{"prompt_tokens", 12}, {"completion_tokens", 4}}}};
          return {200, body.dump(), ""};
        }
        return {404, "{}", ""};
      });
      Json mock_cfg = Json::object();
      mock_cfg["live_models"] = false;
      mock_cfg["model"] = "ollama/json-mock";
      mock_cfg["providers"]["ollama"] = {
          {"base_url", json_mock.endpoint() + "v1"}, {"api_key_env", ""}};
      private_dir(cfg_file.parent_path());
      save(cfg_file, mock_cfg.dump(2), true);
      auto json_run = run({argv[1], "-p", "say hi", "--model",
                           "ollama/json-mock", "--json"},
                          "", 10, 65536);
      if (json_run.code != 0)
        throw runtime_error("-p --json failed: " + json_run.err +
                            " out=" + json_run.out);
      auto parsed_json = Json::parse(trim(json_run.out), nullptr, false);
      if (parsed_json.is_discarded() || !parsed_json.is_object() ||
          parsed_json.value("status", "") != "done" ||
          parsed_json.value("answer", "") != "hello-from-mock" ||
          parsed_json.value("exit_code", -1) != 0 ||
          !parsed_json.contains("cost") || !parsed_json["cost"].is_null() ||
          !parsed_json.value("session", "").starts_with("mk-"))
        throw runtime_error("Unexpected -p --json output: " + json_run.out);
      for (string command : {"/title", "/lineage", "/quit"}) {
        auto plain = run({argv[1], "-p", command, "--json"}, "", 10, 65536);
        parsed_json = Json::parse(trim(plain.out), nullptr, false);
        if (plain.code || !parsed_json.is_object() ||
            (command != "/quit" &&
             parsed_json.value("answer", "").empty()))
          throw runtime_error(command + " --json output: " + plain.out);
      }
      // A prompt may arrive on standard input.
      auto piped = run({argv[1], "-p", "-"}, "/title\n", 10, 65536);
      auto blank = run({argv[1], "-p", "-"}, " \n", 10, 65536);
      auto large = run({argv[1], "-p", "-"}, string(65537, 'x'), 10, 65536);
      if (piped.code || piped.out.find("(untitled)") == string::npos ||
          blank.code != 1 || large.code != 1 ||
          large.err.find("1 to 65536 bytes") == string::npos)
        throw runtime_error("Prompt from standard input: " + piped.out +
                            piped.err + blank.err + large.err);
      // Losing the answer must not look like success.
      auto lost = run({"/bin/sh", "-c", "exec \"$1\" --version >/dev/full",
                       "sh", argv[1]},
                      "", 10, 4096);
      if (lost.code != 1 ||
          lost.err.find("could not write standard output") == string::npos)
        throw runtime_error("Lost standard output reported success");
      lost = run({"/bin/sh", "-c",
                  "exec \"$1\" -p '/note closed-output' >&-", "sh", argv[1]},
                 "", 10, 4096);
      smatch closed_id;
      if (lost.code != 1 ||
          !regex_search(lost.err, closed_id, regex("mk-[0-9a-f]{24}")))
        throw runtime_error("Closed standard output: " + lost.err);
      istringstream records(read_file(workspace_state(fs::current_path()) /
                                      (closed_id.str() + ".jsonl")));
      for (string record; getline(records, record);)
        if (!Json::accept(record))
          throw runtime_error("Terminal output reached the journal: " + record);
      auto invalid = run({argv[1]}, "/new no-provider\n/new ollama/<model>\n",
                         10, 65536);
      if (invalid.code != 1 ||
          invalid.out.find("New session") != string::npos ||
          invalid.err.find("model must be provider/model") == string::npos ||
          invalid.err.find("Replace the placeholder") == string::npos)
        throw runtime_error("/new accepted an invalid model: " + invalid.out +
                            invalid.err);
    }
    {
      // Verify mini-swe-agent CLI overlays (--set/--config/--mode/--wall-time),
      // /mode, /sh, /export *.traj.json, and `makorin inspect`.
      auto traj_path = fs::current_path() / "cli_check.traj.json";
      error_code ec;
      fs::remove(traj_path, ec);
      auto r = run({argv[1], "--mode", "confirm", "--wall-time", "120", "--set",
                    "max_consecutive_format_errors=4"},
                   "/mode\n/mode yolo\n/sh printf human_cli_ok\n/export " +
                       traj_path.string() + "\n/quit\n",
                   15, 65536);
      if (r.code != 0)
        throw runtime_error("CLI mini-swe-agent session failed: " + r.err);
      if (r.out.find("Execution mode  confirm") == string::npos ||
          r.out.find("Execution mode  yolo") == string::npos ||
          r.out.find("human_cli_ok") == string::npos ||
          r.out.find("Saved  ") == string::npos)
        throw runtime_error("CLI /mode, /sh, or /export .traj.json output missing");
      auto traj = Json::parse(read_file(traj_path));
      if (traj.value("trajectory_format", "") != "mini-swe-agent-1.1" ||
          !traj.contains("messages") || traj["messages"].size() < 2)
        throw runtime_error("Exported .traj.json missing mini-swe-agent-1.1 structure");
      auto insp = run({argv[1], "inspect", traj_path.string(), "--summary"}, "",
                      10, 65536);
      if (insp.code != 0 || insp.out.find("cli_check.traj.json") == string::npos)
        throw runtime_error("makorin inspect --summary failed: " + insp.err);
      auto insp_json =
          run({argv[1], "inspect", traj_path.string(), "--step", "1", "--json"},
              "", 10, 65536);
      if (insp_json.code != 0)
        throw runtime_error("makorin inspect --step 1 --json failed: " +
                            insp_json.err);
      auto parsed_insp = Json::parse(insp_json.out);
      if (!parsed_insp.contains("step_count") ||
          parsed_insp["step_count"].get<size_t>() < 1)
        throw runtime_error("makorin inspect --json returned empty step_count");
      fs::remove(traj_path, ec);
    }
    {
      // Locale-independent strict CLI float parsing, hex float rejection, and
      // empty -p/--print rejection.
      auto parse_args = [](initializer_list<string> items) {
        vector<string> copy(items);
        vector<char *> argv;
        argv.reserve(copy.size());
        for (auto &s : copy)
          argv.push_back(s.data());
        return parse_cli_options(static_cast<int>(argv.size()), argv.data());
      };
      auto expect_reject = [&](initializer_list<string> items,
                               const string &label) {
        bool rejected = false;
        try {
          (void)parse_args(items);
        } catch (const invalid_argument &) {
          rejected = true;
        }
        if (!rejected)
          throw runtime_error("Expected rejection for " + label);
      };

      expect_reject({"mk", "-p", ""}, "-p empty");
      expect_reject({"mk", "-p", "   "}, "-p whitespace");
      expect_reject({"mk", "--mode", "confirm", "--yolo"}, "mode conflict");
      if (parse_args({"mk", "--yolo", "--mode", "yolo"}).mode != "yolo")
        throw runtime_error("Repeated execution mode was rejected");
      expect_reject({"mk", "--wall-time", "0x1p4"}, "--wall-time hex");
      expect_reject({"mk", "--cost-limit", "0x1p4"}, "--cost-limit hex");
      expect_reject({"mk", "serve", "--timeout", "0x1p4"}, "serve --timeout hex");
      expect_reject({"mk", "serve", "--answer-timeout", "0x1p4"},
                    "serve --answer-timeout hex");
      expect_reject({"mk", "--cost-limit", "1,5"}, "--cost-limit comma");
      expect_reject({"mk", "serve", "--timeout", "1,5"},
                    "serve --timeout comma");
      expect_reject({"mk", "serve", "--answer-timeout", "0,5"},
                    "serve --answer-timeout comma");

      struct LocaleGuard {
        string prev;
        explicit LocaleGuard(const char *cur) : prev(cur ? cur : "C") {}
        ~LocaleGuard() { setlocale(LC_NUMERIC, prev.c_str()); }
      };
      LocaleGuard loc_guard(setlocale(LC_NUMERIC, nullptr));
      for (const char *loc : {"tr_TR.UTF-8", "de_DE.UTF-8", "C"}) {
        if (!setlocale(LC_NUMERIC, loc))
          continue;
        auto cost_opts = parse_args({"mk", "--cost-limit", "2.5"});
        if (!cost_opts.cost_limit.has_value() ||
            abs(*cost_opts.cost_limit - 2.5) > 1e-9)
          throw runtime_error(string("--cost-limit 2.5 failed in locale ") +
                              loc);
        auto serve_opts = parse_args({"mk", "serve", "--timeout", "1.5",
                                      "--answer-timeout", "0.5"});
        if (abs(serve_opts.serve_timeout - 1.5) > 1e-9 ||
            abs(serve_opts.serve_answer_timeout - 0.5) > 1e-9)
          throw runtime_error(string("serve timeouts failed in locale ") + loc);
        expect_reject({"mk", "--cost-limit", "2,5"},
                      string("--cost-limit comma in ") + loc);
        expect_reject({"mk", "serve", "--timeout", "1,5"},
                      string("serve --timeout comma in ") + loc);
        expect_reject({"mk", "serve", "--answer-timeout", "0,5"},
                      string("serve --answer-timeout comma in ") + loc);
      }
    }
    check_directives_cli(argv[1]);
    check_reliability_fixes(argv[1]);
    cout << "Command picker, quota, steering, PTY editor, paste, resize, export and resume "
            "passed\n";
  } catch (const exception &e) {
    cerr << e.what() << "\n";
    return 1;
  }
}
