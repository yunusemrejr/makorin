#include "serve.hpp"
#include "plan.hpp"
#include "raii.hpp"
#include "provider.hpp"
#include "session_commands.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <climits>
#include <cmath>
#include <condition_variable>
#include <csignal>
#include <cstring>
#include <fcntl.h>
#include <memory>
#include <mutex>
#include <optional>
#include <poll.h>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <unistd.h>
#include <utility>

namespace mk {
namespace {

constexpr int kProtocolVersion = 1;
constexpr size_t kMaxLineBytes = 1048576; // 1 MiB
constexpr size_t kReadChunkBytes = 8192;
constexpr int kHeartbeatMs = 30000;

static_assert(std::atomic<int>::is_always_lock_free,
              "Signal self-pipe fd must be lock-free");

std::atomic<int> g_signal_pipe_fd{-1};

extern "C" void serve_signal_handler(int /*sig*/) {
  const int saved_errno = errno;
  interrupted = 1;
  const int fd = g_signal_pipe_fd.load(std::memory_order_relaxed);
  if (fd >= 0) {
    const unsigned char byte = 1;
    const ssize_t ignored = ::write(fd, &byte, 1);
    (void)ignored;
  }
  errno = saved_errno;
}

class StdoutRedirectGuard {
  UniqueFd saved_stdout_;
  bool redirected_ = false;

public:
  StdoutRedirectGuard() = default;
  StdoutRedirectGuard(const StdoutRedirectGuard &) = delete;
  StdoutRedirectGuard &operator=(const StdoutRedirectGuard &) = delete;

  bool redirect_to_stderr() noexcept {
    const int saved = ::fcntl(STDOUT_FILENO, F_DUPFD_CLOEXEC, 3);
    if (saved < 0)
      return false;
    saved_stdout_.reset(saved);
    std::fflush(stdout);
    while (::dup2(STDERR_FILENO, STDOUT_FILENO) < 0) {
      if (errno != EINTR) {
        saved_stdout_.reset();
        return false;
      }
    }
    redirected_ = true;
    return true;
  }

  ~StdoutRedirectGuard() noexcept {
    if (!redirected_ || !saved_stdout_)
      return;
    std::fflush(stdout);
    while (::dup2(saved_stdout_.get(), STDOUT_FILENO) < 0 && errno == EINTR) {
    }
  }
};

class SignalGuard {
  struct sigaction old_int_{};
  struct sigaction old_term_{};
  struct sigaction old_pipe_{};
  sig_atomic_t old_interrupted_ = 0;
  bool installed_int_ = false;
  bool installed_term_ = false;
  bool installed_pipe_ = false;

public:
  SignalGuard() = default;
  SignalGuard(const SignalGuard &) = delete;
  SignalGuard &operator=(const SignalGuard &) = delete;

  bool install(int write_fd) noexcept {
    old_interrupted_ = interrupted;

    struct sigaction sa_pipe{};
    sa_pipe.sa_handler = SIG_IGN;
    sigemptyset(&sa_pipe.sa_mask);
    sa_pipe.sa_flags = 0;
    if (::sigaction(SIGPIPE, &sa_pipe, &old_pipe_) == 0) {
      installed_pipe_ = true;
    } else {
      return false;
    }

    g_signal_pipe_fd.store(write_fd, std::memory_order_seq_cst);

    struct sigaction sa{};
    sa.sa_handler = serve_signal_handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESETHAND;

    if (::sigaction(SIGINT, &sa, &old_int_) == 0) {
      installed_int_ = true;
    } else {
      g_signal_pipe_fd.store(-1, std::memory_order_seq_cst);
      ::sigaction(SIGPIPE, &old_pipe_, nullptr);
      installed_pipe_ = false;
      return false;
    }
    if (::sigaction(SIGTERM, &sa, &old_term_) == 0) {
      installed_term_ = true;
    } else {
      ::sigaction(SIGINT, &old_int_, nullptr);
      installed_int_ = false;
      g_signal_pipe_fd.store(-1, std::memory_order_seq_cst);
      ::sigaction(SIGPIPE, &old_pipe_, nullptr);
      installed_pipe_ = false;
      return false;
    }
    return true;
  }

  ~SignalGuard() noexcept {
    if (installed_term_)
      ::sigaction(SIGTERM, &old_term_, nullptr);
    if (installed_int_)
      ::sigaction(SIGINT, &old_int_, nullptr);
    if (installed_pipe_)
      ::sigaction(SIGPIPE, &old_pipe_, nullptr);
    g_signal_pipe_fd.store(-1, std::memory_order_seq_cst);
    interrupted = old_interrupted_;
  }
};

bool write_all(int fd, std::string_view data) noexcept {
  constexpr auto kWriteTimeout = std::chrono::seconds(5);
  const auto deadline = std::chrono::steady_clock::now() + kWriteTimeout;
  size_t off = 0;
  while (off < data.size()) {
    const auto now = std::chrono::steady_clock::now();
    if (now >= deadline)
      return false;
    const auto rem_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now)
            .count();
    struct pollfd pfd{};
    pfd.fd = fd;
    pfd.events = POLLOUT;
    const int pr = ::poll(
        &pfd, 1, static_cast<int>(std::clamp<long long>(rem_ms, 1, 100)));
    if (pr < 0) {
      if (errno == EINTR) {
        if (std::chrono::steady_clock::now() >= deadline)
          return false;
        continue;
      }
      return false;
    }
    if (pr == 0) {
      continue;
    }
    if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL))
      return false;
    const size_t chunk = std::min<size_t>(data.size() - off, PIPE_BUF);
    const ssize_t n = ::write(fd, data.data() + off, chunk);
    if (n > 0) {
      off += static_cast<size_t>(n);
      continue;
    }
    if (n < 0 && errno == EINTR) {
      if (std::chrono::steady_clock::now() >= deadline)
        return false;
      continue;
    }
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
      if (std::chrono::steady_clock::now() >= deadline)
        return false;
      ::poll(nullptr, 0, 1);
      continue;
    }
    return false;
  }
  return true;
}

void drain_pipe(int fd) noexcept {
  unsigned char buf[128];
  for (;;) {
    const ssize_t n = ::read(fd, buf, sizeof(buf));
    if (n > 0)
      continue;
    if (n < 0 && errno == EINTR)
      continue;
    break;
  }
}

Json capabilities_json() {
  return Json::array({"submit", "answer", "cancel", "ping", "shutdown",
                      "ask_id", "usage_notify", "usage_cache", "error_codes",
                      "per_run_budget", "signal_drain", "hello", "op_id",
                      "plan_mode"});
}

Json extract_op_id(const Json &req) {
  if (req.is_object() && req.contains("op_id") && !req["op_id"].is_null())
    return req["op_id"];
  return Json();
}

bool is_blank(std::string_view s) noexcept {
  return std::all_of(s.begin(), s.end(), [](unsigned char c) {
    return std::isspace(c) != 0;
  });
}

bool is_valid_run_id(std::string_view id) noexcept {
  if (id.empty() || id.size() > 128)
    return false;
  return std::all_of(id.begin(), id.end(), [](unsigned char c) {
    return c >= 0x21 && c <= 0x7E;
  });
}

double finite_nonneg(const Json &obj, const char *key) {
  if (!obj.is_object() || !obj.contains(key) || !obj[key].is_number())
    return 0.0;
  const double v = obj[key].get<double>();
  return (std::isfinite(v) && v >= 0.0) ? v : 0.0;
}

Json usage_snapshot(const Journal &journal) {
  const Json stats = journal.stats();
  const double input = finite_nonneg(stats, "input");
  const double output = finite_nonneg(stats, "output");
  const double cached = finite_nonneg(stats, "cached");
  const double rounds = finite_nonneg(stats, "rounds");
  const double cost_usd = finite_nonneg(stats, "cost");
  const double cache_input = finite_nonneg(stats, "cache_input");
  const double cache_hits = finite_nonneg(stats, "cache_hits");

  double cache_hit_pct = 0.0;
  if (cache_input > 0.0)
    cache_hit_pct = (cache_hits * 100.0) / cache_input;
  else if (input > 0.0 && cached > 0.0)
    cache_hit_pct = (cached * 100.0) / input;
  if (!std::isfinite(cache_hit_pct))
    cache_hit_pct = 0.0;
  cache_hit_pct = std::clamp(cache_hit_pct, 0.0, 100.0);

  return Json{
      {"input", input},
      {"output", output},
      {"cached", cached},
      {"cache_hit_pct", cache_hit_pct},
      {"rounds", rounds},
      {"cost_usd", cost_usd},
      {"estimated_usd", finite_nonneg(stats, "estimated_usd")},
      {"unpriced_calls", finite_nonneg(stats, "unpriced") +
                             finite_nonneg(stats, "unpriced_requests")},
  };
}

std::string classify_exception_code(const std::exception &e,
                                    const Engine &engine, bool cancelled) {
  if (cancelled)
    return "cancelled";
  const std::string last = engine.last_error_code();
  if (!last.empty())
    return last;
  if (dynamic_cast<const ProviderUnavailable *>(&e) != nullptr)
    return "provider_unavailable";
  if (dynamic_cast<const IncompleteResponse *>(&e) != nullptr)
    return "incomplete_response";
  if (dynamic_cast<const InvalidCompletion *>(&e) != nullptr)
    return "invalid_completion";
  if (dynamic_cast<const ReceiptError *>(&e) != nullptr)
    return "provider_receipt_error";
  return "execution_error";
}

struct AskState {
  std::string ask_id;
  bool answered = false;
  bool cancelled = false;
  bool eof = false;
  bool has_approved = false;
  bool approved = false;
  std::string answer;
  std::condition_variable cv;
};

struct RunState {
  std::string run_id;
  uint64_t seq = 0; // Guarded exclusively by ServerState::wire_lock.
  std::atomic<bool> cancel_requested{false};
  // Guarded by ServerState::state_lock.
  std::shared_ptr<AskState> pending_ask;
  bool abandoned = false;
  std::string abandoned_ask_id;

  explicit RunState(std::string id) : run_id(std::move(id)) {}
};

struct ServerState {
  UniqueFd wire_fd;
  int wake_fd = -1; // Write end of the self-pipe, used when the wire breaks.
  std::mutex wire_lock;
  bool wire_broken = false;

  std::mutex state_lock;
  std::shared_ptr<RunState> active_run;
  bool eof_seen = false;

  const ServeOptions &options;

  ServerState(UniqueFd fd, const ServeOptions &opts, int wake)
      : wire_fd(std::move(fd)), wake_fd(wake), options(opts) {}

  // No later frame can be framed after a partial write. Stop the server so the
  // host sees end of file instead of waiting for a result that cannot arrive.
  void break_wire() noexcept {
    wire_broken = true;
    const unsigned char byte = 1;
    const ssize_t ignored = ::write(wake_fd, &byte, 1);
    (void)ignored;
  }

  bool emit(Json msg) {
    msg["protocol"] = kProtocolVersion;
    std::lock_guard<std::mutex> lock(wire_lock);
    if (wire_broken)
      return false;
    std::string line = msg.dump(-1, ' ', false, Json::error_handler_t::replace);
    line.push_back('\n');
    if (!write_all(wire_fd.get(), line)) {
      break_wire();
      return false;
    }
    return true;
  }

  bool emit_run(const std::shared_ptr<RunState> &run, Json msg) {
    msg["protocol"] = kProtocolVersion;
    msg["run_id"] = run->run_id;
    std::lock_guard<std::mutex> lock(wire_lock);
    if (wire_broken)
      return false;
    msg["seq"] = ++run->seq;
    std::string line = msg.dump(-1, ' ', false, Json::error_handler_t::replace);
    line.push_back('\n');
    if (!write_all(wire_fd.get(), line)) {
      break_wire();
      return false;
    }
    return true;
  }

  bool emit_error(const std::string &code, const std::string &message,
                  const Json &op_id = Json()) {
    Json msg = {
        {"type", "error"},
        {"error", {{"code", code}, {"message", message}}},
        {"message", message},
    };
    if (!op_id.is_null())
      msg["op_id"] = op_id;
    return emit(std::move(msg));
  }

  std::shared_ptr<RunState> current_run() {
    std::lock_guard<std::mutex> lock(state_lock);
    return active_run;
  }

  void wake_pending_ask(const std::shared_ptr<RunState> &run, bool as_cancel,
                        bool as_eof) {
    std::shared_ptr<AskState> ask;
    {
      std::lock_guard<std::mutex> lock(state_lock);
      if (as_cancel)
        run->cancel_requested.store(true);
      ask = std::exchange(run->pending_ask, nullptr);
      if (ask) {
        if (as_cancel)
          ask->cancelled = true;
        if (as_eof)
          ask->eof = true;
      }
    }
    if (ask)
      ask->cv.notify_all();
  }

  void cancel_active(Engine &engine) {
    auto run = current_run();
    if (!run)
      return;
    run->cancel_requested.store(true);
    engine.cancel_active();
    wake_pending_ask(run, /*as_cancel=*/true, /*as_eof=*/false);
  }

  void wake_for_eof(Engine &engine) {
    std::shared_ptr<RunState> run;
    std::shared_ptr<AskState> ask;
    {
      std::lock_guard<std::mutex> lock(state_lock);
      eof_seen = true;
      run = active_run;
      if (run) {
        run->cancel_requested.store(true);
        ask = std::exchange(run->pending_ask, nullptr);
        if (ask)
          ask->eof = true;
      }
    }
    if (run)
      engine.cancel_active();
    if (ask)
      ask->cv.notify_all();
  }

  struct AskOutcome {
    bool answered = false;
    bool has_approved = false;
    bool approved = false;
    std::string text;
  };

  AskOutcome wait_for_ask(const std::shared_ptr<RunState> &run,
                          const std::string &kind, const std::string &question,
                          const Json &opts) {
    AskOutcome out;
    auto ask = std::make_shared<AskState>();
    ask->ask_id = random_id(6);

    {
      std::lock_guard<std::mutex> lock(state_lock);
      if (run->cancel_requested.load() || eof_seen)
        return out;
      run->pending_ask = ask;
    }

    emit_run(run, {{"type", "notify"},
                   {"kind", "ask"},
                   {"data",
                    {{"kind", kind},
                     {"ask_id", ask->ask_id},
                     {"question", question},
                     {"options", opts}}}});

    std::unique_lock<std::mutex> lock(state_lock);
    auto done = [&]() {
      return ask->answered || ask->cancelled || ask->eof ||
             run->cancel_requested.load() || eof_seen;
    };

    bool woke = true;
    if (std::isfinite(options.answer_timeout) && options.answer_timeout > 0.0) {
      constexpr double kMaxTimeoutSec = 86400.0 * 365.0;
      const double clamped_sec = std::min(options.answer_timeout, kMaxTimeoutSec);
      const auto dur =
          std::chrono::duration_cast<std::chrono::steady_clock::duration>(
              std::chrono::duration<double>(clamped_sec));
      woke = ask->cv.wait_for(lock, dur, done);
    } else {
      ask->cv.wait(lock, done);
    }

    if (run->pending_ask == ask)
      run->pending_ask.reset();

    if (!woke && !done()) {
      run->abandoned = true;
      run->abandoned_ask_id = ask->ask_id;
      return out;
    }

    if (ask->answered) {
      out.answered = true;
      out.has_approved = ask->has_approved;
      out.approved = ask->approved;
      out.text = ask->answer;
    }
    return out;
  }
};

bool interpret_approval(const ServerState::AskOutcome &outcome) {
  if (!outcome.answered)
    return false;
  if (outcome.has_approved)
    return outcome.approved;
  const std::string v = lower_ascii(trim(outcome.text));
  return v == "true" || v == "yes" || v == "y" || v == "1" || v == "approve" ||
         v == "approved" || v == "ok";
}

bool version_supported(const Json &req) {
  if (!req.contains("protocol_versions") || !req["protocol_versions"].is_array())
    return false;
  for (const auto &v : req["protocol_versions"]) {
    if (v.is_number_integer() && v.get<long long>() == kProtocolVersion)
      return true;
  }
  return false;
}

bool extract_answer_payload(const Json &req, std::string &answer_out,
                            bool &has_approved_out, bool &approved_out,
                            std::string &error_out) {
  has_approved_out = false;
  approved_out = false;

  if (req.contains("answer") && req["answer"].is_string()) {
    answer_out = req["answer"].get<std::string>();
    return true;
  }
  if (req.contains("answers") && req["answers"].is_array()) {
    std::string joined;
    for (size_t i = 0; i < req["answers"].size(); ++i) {
      const auto &el = req["answers"][i];
      if (!el.is_string()) {
        error_out = "'answers' array must contain strings";
        return false;
      }
      if (i > 0)
        joined.push_back('\n');
      joined += el.get<std::string>();
    }
    answer_out = std::move(joined);
    return true;
  }
  if (req.contains("approved") && req["approved"].is_boolean()) {
    has_approved_out = true;
    approved_out = req["approved"].get<bool>();
    answer_out = approved_out ? "approve" : "reject";
    return true;
  }
  error_out =
      "answer op requires 'answer' string, 'answers' array, or 'approved' bool";
  return false;
}

} // namespace

int run_serve(Journal &journal, Bridge &bridge, Json config,
              const ServeOptions &options, Provider provider) {
  const int dup_fd = ::fcntl(STDOUT_FILENO, F_DUPFD_CLOEXEC, 3);
  if (dup_fd < 0)
    return 1;
  UniqueFd wire_fd(dup_fd);

  StdoutRedirectGuard stdout_guard;
  if (!stdout_guard.redirect_to_stderr())
    return 1;

  int sig_fds[2] = {-1, -1};
  if (::pipe2(sig_fds, O_NONBLOCK | O_CLOEXEC) != 0)
    return 1;
  UniqueFd sig_read(sig_fds[0]);
  UniqueFd sig_write(sig_fds[1]);

  SignalGuard signal_guard;
  if (!signal_guard.install(sig_write.get()))
    return 1;

  ServerState state(std::move(wire_fd), options, sig_write.get());

  // Peers hide sessions whose heartbeat is two hours old.
  std::mutex presence_lock;
  auto heartbeat = [&]() {
    std::lock_guard<std::mutex> lock(presence_lock);
    try {
      bridge.heartbeat(static_cast<bool>(state.current_run()));
    } catch (const std::exception &e) {
      std::fprintf(stderr, "bridge heartbeat: %s\n", e.what());
    }
  };
  heartbeat();

  Report report_cb = [&state](std::string who, std::string message) {
    auto run = state.current_run();
    if (!run)
      return;
    state.emit_run(run, {{"type", "log"}, {"who", who}, {"message", message}});
  };

  {
    // Serve clients need the same prices and context sizes as the terminal.
    Catalog catalogs(config);
    catalogs.prepare(4000);
    price_usage(config, journal);
  }
  Engine engine(journal, bridge, std::move(config), std::move(report_cb),
                std::move(provider));

  state.emit({{"type", "ready"},
              {"protocol_version", kProtocolVersion},
              {"pid", static_cast<long>(::getpid())},
              {"session_id", journal.id},
              {"mode", work_mode_name(engine.work_mode())},
              {"capabilities", capabilities_json()}});

  std::thread worker;
  auto join_worker = [&]() {
    if (worker.joinable())
      worker.join();
  };

  auto handle_submit = [&](const Json &req, const Json &op_id) {
    if (!req.contains("prompt") || !req["prompt"].is_string()) {
      state.emit_error("protocol", "submit requires non-empty 'prompt' string",
                       op_id);
      return;
    }
    const std::string prompt = req["prompt"].get<std::string>();
    if (trim(prompt).empty()) {
      state.emit_error("protocol", "submit requires non-empty 'prompt' string",
                       op_id);
      return;
    }

    std::string run_id;
    if (req.contains("run_id") && !req["run_id"].is_null()) {
      if (!req["run_id"].is_string()) {
        state.emit_error("protocol", "'run_id' must be a non-empty string",
                         op_id);
        return;
      }
      run_id = req["run_id"].get<std::string>();
      if (!is_valid_run_id(run_id)) {
        state.emit_error(
            "protocol",
            "'run_id' must be 1..128 printable ASCII characters without "
            "whitespace or control characters",
            op_id);
        return;
      }
    } else {
      run_id = random_id(8);
    }

    bool goal = false;
    if (req.contains("goal") && !req["goal"].is_null()) {
      if (!req["goal"].is_boolean()) {
        state.emit_error("protocol", "'goal' must be a boolean", op_id);
        return;
      }
      goal = req["goal"].get<bool>();
    }

    bool already_active = false;
    bool duplicate_run_id = false;
    {
      std::lock_guard<std::mutex> lock(state.state_lock);
      if (state.active_run) {
        already_active = true;
        duplicate_run_id = (state.active_run->run_id == run_id);
      }
    }
    if (already_active) {
      state.emit_error("protocol",
                       duplicate_run_id ? "Duplicate active 'run_id'"
                                        : "A run is already active",
                       op_id);
      return;
    }

    join_worker();

    // Enforce launcher-owned ceilings; caller cannot raise these.
    engine.set_turn_limits({options.max_rounds, options.timeout_sec});
    engine.clear_cancel();

    auto run = std::make_shared<RunState>(std::move(run_id));
    {
      std::lock_guard<std::mutex> lock(state.state_lock);
      state.active_run = run;
    }

    engine.event_sink = [&state, &journal, run](const std::string &kind,
                                                const Json &data) {
      const Json payload = (kind == "usage") ? usage_snapshot(journal) : data;
      state.emit_run(run,
                     {{"type", "notify"}, {"kind", kind}, {"data", payload}});
    };
    engine.ask_handler = [&state, run](const std::string &question,
                                       const Json &opts)
        -> std::optional<std::string> {
      auto outcome = state.wait_for_ask(run, "ask", question, opts);
      return outcome.answered ? std::optional<std::string>(outcome.text)
                              : std::nullopt;
    };
    engine.plan_exit_handler = [&state, run](const std::string &plan_summary) {
      auto outcome =
          state.wait_for_ask(run, "confirm", plan_summary,
                             Json::array({"approve", "reject"}));
      return interpret_approval(outcome);
    };

    heartbeat();
    state.emit_run(run, {{"type", "start"}});

    try {
      worker = std::thread([&state, &engine, &journal, &heartbeat, run, prompt, goal]() {
        std::string answer;
        bool verified = false;
        bool cancelled = false;
        Json errors = Json::array();
        Json error_messages = Json::array();

        try {
          answer = engine.ask(prompt, goal);
          cancelled = run->cancel_requested.load();
          verified = !engine.incomplete();
          const std::string code = engine.last_error_code();
          if (!code.empty()) {
            const std::string msg =
                answer.empty() ? ("Run finished with error: " + code) : answer;
            errors.push_back({{"code", code}, {"message", msg}});
            error_messages.push_back(msg);
          }
        } catch (const std::exception &e) {
          cancelled = run->cancel_requested.load() || (interrupted != 0);
          verified = false;
          const std::string code = classify_exception_code(e, engine, cancelled);
          const std::string msg = e.what();
          errors.push_back({{"code", code}, {"message", msg}});
          error_messages.push_back(msg);
        } catch (...) {
          cancelled = run->cancel_requested.load() || (interrupted != 0);
          verified = false;
          const std::string code = cancelled ? "cancelled" : "execution_error";
          const std::string msg = "Unknown error during run";
          errors.push_back({{"code", code}, {"message", msg}});
          error_messages.push_back(msg);
        }

        if (cancelled && errors.empty()) {
          const std::string msg = "Run cancelled";
          errors.push_back({{"code", "cancelled"}, {"message", msg}});
          error_messages.push_back(msg);
        }

        // Clear pending ask & callbacks before emitting terminal result and
        // clearing active_run.
        state.wake_pending_ask(run, /*as_cancel=*/false, /*as_eof=*/false);
        engine.ask_handler = {};
        engine.plan_exit_handler = {};
        engine.event_sink = {};

        const Json usage = usage_snapshot(journal);
        // Clear active_run before emitting terminal result so a host that
        // immediately submits the next run upon reading `result` never races
        // with "Another run is already active" (handle_submit joins `worker`
        // before emitting the next run's `start`, preserving wire order).
        {
          std::lock_guard<std::mutex> lock(state.state_lock);
          if (state.active_run == run)
            state.active_run.reset();
        }
        heartbeat();
        state.emit_run(run, {{"type", "result"},
                             {"answer", answer},
                             {"verified", verified},
                             {"cancelled", cancelled},
                             {"errors", errors},
                             {"error_messages", error_messages},
                             {"usage", usage},
                             {"session_id", journal.id}});
      });
    } catch (const std::exception &e) {
      state.wake_pending_ask(run, /*as_cancel=*/true, /*as_eof=*/false);
      engine.ask_handler = {};
      engine.plan_exit_handler = {};
      engine.event_sink = {};
      const std::string msg = std::string("Failed to launch worker: ") + e.what();
      state.emit_run(run, {{"type", "result"},
                           {"answer", ""},
                           {"verified", false},
                           {"cancelled", false},
                           {"errors", Json::array({{{"code", "internal"},
                                                    {"message", msg}}})},
                           {"error_messages", Json::array({msg})},
                           {"usage", usage_snapshot(journal)},
                           {"session_id", journal.id}});
      std::lock_guard<std::mutex> lock(state.state_lock);
      if (state.active_run == run)
        state.active_run.reset();
    }
  };

  auto handle_answer = [&](const Json &req, const Json &op_id) {
    std::string req_run_id;
    bool has_run_id = false;
    if (req.contains("run_id") && !req["run_id"].is_null()) {
      if (!req["run_id"].is_string()) {
        state.emit_error("protocol", "'run_id' must be a string", op_id);
        return;
      }
      has_run_id = true;
      req_run_id = req["run_id"].get<std::string>();
    }

    std::string req_ask_id;
    bool has_ask_id = false;
    if (req.contains("ask_id") && !req["ask_id"].is_null()) {
      if (!req["ask_id"].is_string() || req["ask_id"].get<std::string>().empty()) {
        state.emit_error("protocol", "'ask_id' must be a non-empty string",
                         op_id);
        return;
      }
      has_ask_id = true;
      req_ask_id = req["ask_id"].get<std::string>();
    }

    std::string answer_text;
    bool has_approved = false;
    bool approved = false;
    std::string err_msg;

    std::shared_ptr<AskState> to_notify;
    {
      std::lock_guard<std::mutex> lock(state.state_lock);
      if (!state.active_run) {
        err_msg = "No active run";
      } else if (has_run_id && req_run_id != state.active_run->run_id) {
        err_msg = "run_id mismatch: expected " + state.active_run->run_id;
      } else if (!state.active_run->pending_ask) {
        if (state.active_run->abandoned) {
          const std::string &ab_id = state.active_run->abandoned_ask_id;
          err_msg = has_ask_id
                        ? ("No pending ask matching " + req_ask_id + " (ask " +
                           ab_id + " timed out and was abandoned)")
                        : ("Uncorrelated answer rejected: ask " + ab_id +
                           " timed out and was abandoned");
        } else {
          err_msg = "No pending ask";
        }
      } else {
        const auto &pending = state.active_run->pending_ask;
        if (has_ask_id && req_ask_id != pending->ask_id) {
          err_msg = "ask_id mismatch: expected " + pending->ask_id;
        } else if (extract_answer_payload(req, answer_text, has_approved,
                                          approved, err_msg)) {
          pending->answer = std::move(answer_text);
          pending->has_approved = has_approved;
          pending->approved = approved;
          pending->answered = true;
          to_notify = std::exchange(state.active_run->pending_ask, nullptr);
        }
      }
    }

    if (!err_msg.empty()) {
      state.emit_error("protocol", err_msg, op_id);
      return;
    }
    if (to_notify)
      to_notify->cv.notify_all();
  };

  auto handle_cancel = [&](const Json &req, const Json &op_id) {
    if (req.contains("run_id") && !req["run_id"].is_null()) {
      if (!req["run_id"].is_string()) {
        state.emit_error("protocol", "'run_id' must be a string", op_id);
        return;
      }
      const std::string req_run_id = req["run_id"].get<std::string>();
      auto run = state.current_run();
      if (!run || run->run_id != req_run_id) {
        state.emit_error("protocol", "No matching active run for cancel",
                         op_id);
        return;
      }
    }
    state.cancel_active(engine);
  };

  bool should_exit = false;
  auto handle_line = [&](std::string_view line) {
    if (!line.empty() && line.back() == '\r')
      line.remove_suffix(1);
    if (is_blank(line))
      return;

    Json req = Json::parse(line, nullptr, false);
    if (req.is_discarded() || !req.is_object()) {
      state.emit_error("protocol", "Invalid JSON object");
      return;
    }

    // Echoing an arbitrarily nested value would recurse once per level.
    if (req.contains("op_id") && req["op_id"].is_structured()) {
      state.emit_error("protocol", "'op_id' must be a string or number");
      return;
    }
    const Json op_id = extract_op_id(req);
    if (!req.contains("op") || !req["op"].is_string()) {
      state.emit_error("protocol", "Missing or non-string 'op'", op_id);
      return;
    }

    const std::string op = req["op"].get<std::string>();
    if (op == "hello") {
      if (!version_supported(req)) {
        state.emit_error("protocol",
                         "Unsupported protocol_versions; version 1 required",
                         op_id);
        return;
      }
      Json reply = {{"type", "hello"},
                    {"protocol_version", kProtocolVersion},
                    {"capabilities", capabilities_json()}};
      if (!op_id.is_null())
        reply["op_id"] = op_id;
      state.emit(std::move(reply));
    } else if (op == "ping") {
      Json reply = {{"type", "pong"}};
      if (!op_id.is_null())
        reply["op_id"] = op_id;
      state.emit(std::move(reply));
    } else if (op == "submit") {
      handle_submit(req, op_id);
    } else if (op == "answer") {
      handle_answer(req, op_id);
    } else if (op == "cancel") {
      handle_cancel(req, op_id);
    } else if (op == "shutdown") {
      state.cancel_active(engine);
      should_exit = true;
    } else {
      state.emit_error("protocol", "Unknown op: " + op, op_id);
    }
  };

  std::string line_buf;
  line_buf.reserve(4096);
  bool discarding = false;
  char read_buf[kReadChunkBytes];
  auto last_beat = std::chrono::steady_clock::now();

  while (!should_exit) {
    struct pollfd pfds[2]{};
    pfds[0].fd = STDIN_FILENO;
    pfds[0].events = POLLIN;
    pfds[1].fd = sig_read.get();
    pfds[1].events = POLLIN;

    const int pr = ::poll(pfds, 2, kHeartbeatMs);
    if (pr < 0) {
      if (errno == EINTR)
        continue;
      state.wake_for_eof(engine);
      break;
    }
    if (pr == 0 || std::chrono::steady_clock::now() - last_beat >=
                       std::chrono::milliseconds(kHeartbeatMs)) {
      heartbeat();
      last_beat = std::chrono::steady_clock::now();
    }

    if (pfds[1].revents & (POLLIN | POLLERR | POLLHUP)) {
      drain_pipe(sig_read.get());
      state.cancel_active(engine);
      should_exit = true;
      break;
    }

    if (pfds[0].revents & (POLLIN | POLLERR | POLLHUP | POLLNVAL)) {
      if (pfds[0].revents & POLLNVAL) {
        state.wake_for_eof(engine);
        break;
      }
      const ssize_t n = ::read(STDIN_FILENO, read_buf, sizeof(read_buf));
      if (n > 0) {
        size_t pos = 0;
        const size_t total = static_cast<size_t>(n);
        while (pos < total && !should_exit) {
          const void *nl = std::memchr(read_buf + pos, '\n', total - pos);
          if (discarding) {
            if (!nl) {
              pos = total;
              break;
            }
            pos = static_cast<size_t>(static_cast<const char *>(nl) - read_buf) +
                  1;
            discarding = false;
            continue;
          }
          if (!nl) {
            const size_t chunk = total - pos;
            if (line_buf.size() + chunk > kMaxLineBytes) {
              line_buf.clear();
              discarding = true;
              state.emit_error("protocol",
                               "Input line exceeds 1048576 byte limit");
            } else {
              line_buf.append(read_buf + pos, chunk);
            }
            pos = total;
            break;
          }
          const size_t nl_idx =
              static_cast<size_t>(static_cast<const char *>(nl) - read_buf);
          const size_t chunk = nl_idx - pos;
          if (line_buf.size() + chunk > kMaxLineBytes) {
            line_buf.clear();
            state.emit_error("protocol",
                             "Input line exceeds 1048576 byte limit");
          } else {
            line_buf.append(read_buf + pos, chunk);
            handle_line(line_buf);
            line_buf.clear();
          }
          pos = nl_idx + 1;
        }
      } else if (n == 0) {
        state.wake_for_eof(engine);
        break;
      } else if (errno == EINTR) {
        continue;
      } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
        continue;
      } else {
        state.wake_for_eof(engine);
        break;
      }
    }
  }

  join_worker();
  std::lock_guard<std::mutex> lock(state.wire_lock);
  return state.wire_broken ? 1 : 0;
}

} // namespace mk
