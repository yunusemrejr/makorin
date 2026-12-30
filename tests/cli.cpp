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
      throw runtime_error("Missing " + token + " in " +
                          safe(buffer).substr(0, 800));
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
      if (read_file("saved.jsonl").find("two lines\\n/quit") == string::npos)
        throw runtime_error("Paste split into commands");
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
    cout << "PTY editor, paste, resize, export and resume passed\n";
  } catch (const exception &e) {
    cerr << e.what() << "\n";
    return 1;
  }
}
