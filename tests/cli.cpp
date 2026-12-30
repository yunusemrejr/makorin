#include "commands.hpp"
#include "runtime.hpp"
#include <chrono>
#include <fcntl.h>
#include <iostream>
#include <poll.h>
#include <pty.h>
#include <regex>
#include <sys/wait.h>
#include <termios.h>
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
  Pty(const char *exe, string session = {}) {
    winsize sz{28, 100, 0, 0};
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
void check_menu(const Json &config) {
  Commands menu(config, "mk-example");
  auto choices = menu.preview("/").items;
  set<string> names;
  for (auto &choice : choices) {
    if (!names.insert(choice.name).second ||
        command_help().find("  " + choice.name + " ") == string::npos ||
        choice.detail.empty() || menu.preview(choice.name).title.empty())
      throw runtime_error("Missing command help or preview for " + choice.name);
  }
  if (names.size() != 28 || !names.contains("/exit") ||
      !menu.preview("normal text").items.empty())
    throw runtime_error("Slash command inventory");
  auto expect = [&](string line, string first) {
    auto found = menu.preview(line).items;
    if (found.empty() || found.front().line != first)
      throw runtime_error("First option for " + line + " should be " + first);
  };
  expect("/worKer", "/sub-model ");
  expect("/git sta", "/git status");
  expect("/git staged", "/git staged");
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
       {"/model", "/sub-model", "/review-model", "/decision-model"}) {
    expect(cmd + " aLpHa", cmd + " ollama/alpha");
    if (!menu.preview(cmd + " embedder").items.empty())
      throw runtime_error("Embedding-only model offered for chat");
    if (cmd != "/model")
      expect(cmd + " off", cmd + " off");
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
      menu.preview("/git").items.size() != 5 ||
      menu.preview("/git sta").items.size() != 2 ||
      menu.preview("/model ollama/custom").enter != Enter::submit)
    throw runtime_error("Incorrect filtering, capabilities or literal ID");
}

void check_picker(const char *exe) {
  auto cfg = config_path();
  private_dir(cfg.parent_path());
  save(cfg, R"({
    "favorites":["ollama/alpha","ollama/alpine","ollama/alpha","ollama/<model>",
                 "openrouter/openai/blocked","invalid","ollama/invalid\noption"],
    "providers":{"ollama":{"models":{"alpha":{"context":8192},"embedder":{"chat":false,"embeddings":true}}}},
    "mcp":{"Prod":{},"prod":{},"build-tools":{},"unsafe\u001b[2J":{}}
  })");
  fs::create_directories(".agents/skills/cpp-review");
  fs::create_directory("vendor");
  fs::create_directory("src");
  fs::create_directory("src needle");
  save("src/match.txt", "needle");
  save(".agents/skills/cpp-review/SKILL.md", "Skill body reached");
  check_menu(configuration());
  setenv("NO_COLOR", "1", 1);
  Pty p(exe);
  p.until("Ctrl-D");
  auto step = [&](string keys, string expected) {
    p.buffer.clear();
    p.send(keys);
    p.until(expected);
    if (p.buffer.find("\033[38;") != string::npos)
      throw runtime_error("NO_COLOR ignored");
  };
  step("/", "Commands  Row 1/28  ↓ more");
  step("\033[A", "› /exit");
  step("\033[B", "› /goal");
  step("\033[6~", "8/28");
  step("\033[5~", "1/28");
  step("\033[B\r", "Main model  Row 1/");
  p.until("› chatgpt/default");
  step("alp", "1/2");
  step("\033[B", "› ollama/alpine");
  step("\r", "Main  ollama/alpine");
  step("/model\rALPHA\r", "Main  ollama/alpha");
  step("/sub-m\talpine\r", "Workers  ollama/alpine");
  step("/sub-model off\r", "Workers  inherit main");
  step("/embedding-model emb\r", "Embeddings  ollama/embedder");
  step("/embedding-model chatgpt/default\r", "does not support embeddings");
  step("/model ollama/<model>\r", "Replace the placeholder");
  step("/model ollama/alph\r", "Main  ollama/alph");
  step("/model /quit\r", "model must be provider/model");
  step("/model\r\033[200~/note pasted command\033[201~\r", "Recorded");
  step("/model\r\033[200~ollama/from-paste\033[201~\r",
       "Main  ollama/from-paste");
  step("/model\r", "Type to filter");
  step("\033", "› /model ");
  step("\t", "Main model  Row 1/");
  step("\003/decision-model alpha\r", "Decisions  ollama/alpha");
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
  step("/mcp bu\t", "› /mcp build-tools");
  step("\033", "Ctrl-D");
  step("\t", "› build-tools");
  step("\003/index --in my\tneedle\r", "my source/example.cpp");
  step("/note one\r", "Recorded");
  step("/note two\r", "Recorded");
  step("draft\033[A\033[A", "› /note one");
  step("\033[B\033[B", "› draft");
  step("\003/gi\033t", "› /git");
  step("\003/usage\r", "subscription calls");
  p.finish();
  auto pipe = run({exe}, "/model\n/git\n/exit\n", 5, 8192);
  if (pipe.code || pipe.out.find("Main  chatgpt/default") == string::npos ||
      pipe.out.find("\033[") != string::npos ||
      pipe.out.find("Tab fill") != string::npos)
    throw runtime_error("Noninteractive command handling");
}
} // namespace
int main(int argc, char **argv) {
  try {
    if (argc != 2)
      return 1;
    Fixture home;
    string id;
    {
      Pty first(argv[1]);
      first.until("Ctrl-D");
      smatch m;
      if (!regex_search(first.buffer, m, regex("mk-[0-9a-f]{24}")))
        throw runtime_error("No session id");
      id = m.str();
      first.send(
          "/model ollama/fixture\r/sub-model lmstudio/local\r/decision-model "
          "off\r/embedding-model ollama/embed\r");
      first.until("Embeddings  ollama/embed");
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
    check_picker(argv[1]);
    cout << "Command picker, PTY editor, paste, resize, export and resume "
            "passed\n";
  } catch (const exception &e) {
    cerr << e.what() << "\n";
    return 1;
  }
}
