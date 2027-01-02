#include "actions.hpp"
#include "cli_options.hpp"
#include "commands.hpp"
#include "config_overlay.hpp"
#include "constitution.hpp"
#include "guide.hpp"
#include "hooks.hpp"
#include "provider.hpp"
#include "serve.hpp"
#include "session_commands.hpp"
#include "trajectory.hpp"
#include "trust.hpp"
#include "version.hpp"
#include <algorithm>
#include <atomic>
#include <cctype>
#include <clocale>
#include <condition_variable>
#include <fcntl.h>
#include <future>
#include <iostream>
#include <mutex>
#include <sys/stat.h>
#include <termios.h>
#include <unistd.h>
namespace mk {
using namespace std;
namespace {
void signal_handler(int sig) {
  if (sig != SIGINT)
    stopping = sig;
  interrupted = 1;
}
int doctor(const Json &c) {
  int code = 0;
  cout << "Config  " << config_path() << "\n";
  cout << "Workspace  " << fs::current_path() << "\n";
  for (auto program : {"git", "bwrap"}) {
    try {
      auto r = run({program, "--version"}, "", 5, 2048);
      cout << safe(trim(r.out)) << "\n";
      if (r.code)
        code = 1;
    } catch (const exception &e) {
      cerr << e.what() << "\n";
      code = 1;
    }
  }
  vector<pair<string, Json>> servers;
  for (const auto &[name, data] : c.at("mcp").items())
    servers.emplace_back(name, data);
  vector<pair<string, bool>> results(servers.size());
  vector<future<void>> jobs;
  atomic<size_t> next{0};
  for (size_t i = 0; i < min<size_t>(servers.size(), 4); ++i) {
    jobs.push_back(async(launch::async, [&] {
      for (auto n = next.fetch_add(1); n < servers.size();
           n = next.fetch_add(1)) {
        const auto &[name, data] = servers[n];
        try {
          if (interrupted)
            throw runtime_error("Cancelled");
          Mcp m(Json{{name, data}});
          auto listed = m.list(name);
          string line = name + "  ";
          for (const auto &tool : listed)
            line += tool.at("name").get<string>() + " ";
          results[n] = {line, !listed.empty()};
        } catch (const exception &e) {
          results[n] = {name + "  " + e.what(), false};
        }
      }
    }));
  }
  for (auto &job : jobs)
    job.get();
  for (const auto &[line, ok] : results) {
    cout << safe(redact(line)) << "\n";
    if (!ok)
      code = 1;
  }
  try {
    auto hooks =
        c.contains("hooks") ? parse_hooks(c.at("hooks")) : vector<HookDef>{};
    cout << "Hooks: " << hooks.size() << " configured\n";
  } catch (const exception &e) {
    cerr << "Hooks: invalid configuration: " << safe(redact(e.what())) << "\n";
    code = 1;
  }
  return stopping ? 128 + stopping : interrupted ? 130 : code;
}
void emit_headless_json(const Journal &j, const Engine &engine,
                        const string &answer, int exit_code, bool was_error,
                        const string &error_msg) {
  HeadlessSummary summary;
  summary.session_id = j.id;
  summary.answer = answer;
  const auto stats = j.stats();
  summary.turns = stats.value("rounds", 0);
  const bool unpriced = stats.value("unpriced", 0) > 0 ||
                        stats.value("unpriced_requests", 0) > 0;
  if (!unpriced && (stats.contains("cost") || stats.contains("estimated_usd")))
    summary.cost_usd =
        stats.value("cost", 0.0) + stats.value("estimated_usd", 0.0);
  const auto gs = engine.goal_status();
  if (was_error) {
    summary.status = interrupted ? "interrupted" : "error";
    summary.verified = false;
    summary.note = error_msg;
    summary.exit_code = exit_code ? exit_code : (interrupted ? 130 : 1);
  } else if (interrupted) {
    summary.status = "interrupted";
    summary.verified = false;
    summary.note = "Cancelled";
    summary.exit_code = 130;
  } else if (gs.is_object() && json_str(gs, "status") == "paused") {
    summary.status = "paused";
    summary.verified = false;
    summary.note = json_str(gs, "note");
    summary.exit_code = 2;
  } else if (engine.incomplete()) {
    summary.status = "unverified";
    summary.verified = false;
    summary.note = json_str(gs, "note");
    summary.exit_code = 2;
  } else {
    const string gstatus = json_str(gs, "status");
    summary.status = "done";
    summary.verified = (gstatus == "done");
    summary.note = json_str(gs, "note");
    summary.exit_code = 0;
  }
  cout << dump(format_headless_json(summary)) << "\n" << flush;
}

int run_session(Journal &j, Json c, Terminal &term, const CliOptions &opts,
                bool first_session, unique_ptr<Journal> &next_session) {
  const auto root = fs::canonical(fs::current_path());
  const auto &state = j.dir;
  const bool once = opts.headless;
  const bool json_mode = opts.json_output;
  const bool interactive = !once && term.interactive();
  const optional<string> single = once ? optional<string>(opts.prompt) : nullopt;
  Bridge b(j.id, root);
  auto configured = models(c);
  const string configured_effort = json_str(c, "effort", "auto");
  const auto defaults = state.parent_path() / "model-defaults.json";
  auto remember = [&](const Json &choices, bool busy = false) {
    if (!update_settings(
            defaults,
            [&](Json &saved) {
              for (auto &[role, choice] : choices.items())
                saved[role] = {{"configured",
                                role == "effort" ? Json(configured_effort)
                                                 : configured.at(role)},
                               {"selected", choice}};
            },
            busy))
      throw runtime_error(
          "Model defaults busy. Selection unchanged. Try again.");
  };
  const auto saved_models = j.snapshot_models();
  if (!saved_models.empty()) {
    c.update(saved_models);
  } else {
    auto saved = read_settings(defaults);
    for (auto &[role, value] : configured.items()) {
      if (!saved.contains(role))
        continue;
      const auto &entry = saved.at(role);
      if (!entry.contains("configured") || !entry.contains("selected") ||
          !entry.at("selected").is_string() ||
          (role == "model" && entry.at("selected") == "")) {
        cerr << "Ignoring invalid " << role << " in " << defaults << "\n";
        continue;
      }
      if (entry.at("configured") == value)
        c[role] = entry.at("selected");
    }
    if (saved.contains("effort") && saved.at("effort").is_object()) {
      const auto &entry = saved.at("effort");
      if (entry.contains("configured") && entry.contains("selected") &&
          entry.at("selected").is_string() &&
          entry.at("configured") == configured_effort) {
        auto candidate = c;
        candidate["effort"] = entry.at("selected");
        try {
          validate_settings(candidate);
          c["effort"] = entry.at("selected");
        } catch (const exception &e) {
          cerr << "Ignoring invalid effort in " << defaults << ": "
               << safe(redact(e.what())) << "\n";
        }
      }
    }
  }
  // Legacy selections may be chat models. Keep them on disk, but make their
  // inactive state visible and recoverable in this session.
  if (c.at("decision_model").is_string() &&
      !c.at("decision_model").get<string>().empty() &&
      !decision_model(c.at("decision_model").get<string>())) {
    cerr << "Saved decision model is incompatible; decisions are off for this "
            "session. Choose an OpenRouter decision model or /decision-model "
            "off.\n";
    c["decision_model"] = "";
  }
  if (first_session && !opts.model.empty())
    c["model"] = opts.model;
  if (first_session && opts.max_turns > 0)
    c["max_rounds"] = min(opts.max_turns, 512);
  j.event("models", models(c));
  ProjectMcpApprover mcp_approver;
  if (interactive && isatty(STDIN_FILENO)) {
    mcp_approver = [&](const fs::path &path, const Json &servers) {
      struct CookedGuard {
        termios saved{};
        bool active = false;
        CookedGuard() {
          if (tcgetattr(STDIN_FILENO, &saved) == 0) {
            termios cooked = saved;
            cooked.c_lflag |= (ICANON | ECHO);
            cooked.c_iflag |= ICRNL;
            if (tcsetattr(STDIN_FILENO, TCSANOW, &cooked) == 0)
              active = true;
          }
        }
        ~CookedGuard() {
          if (active)
            tcsetattr(STDIN_FILENO, TCSANOW, &saved);
        }
      } cooked;
      cerr << format_project_mcp_prompt(path, servers)
           << "Trust and load these project MCP servers? [y/N] " << flush;
      string reply;
      if (!getline(cin, reply))
        return false;
      reply = trim(reply);
      for (char &ch : reply)
        ch = char(tolower(static_cast<unsigned char>(ch)));
      return reply == "y" || reply == "yes";
    };
  }
  auto proj_mcp = load_project_mcp(root, state, mcp_approver);
  for (const auto &warning : proj_mcp.warnings)
    term.print(warning + "\n", true);
  Engine engine(j, b, c, [&](string who, string what) {
    if (json_mode)
      term.print(who + ": " + what + "\n", true);
    else
      term.progress(who, what);
  });
  engine.set_project_mcp(proj_mcp.servers, proj_mcp.warnings);
  if (first_session) {
    engine.set_allow_prefixes(opts.allow_prefixes);
    engine.set_autocompact_override(opts.autocompact);
    engine.set_goal_options(opts.verify_cmd, opts.max_turns,
                            opts.budget_set ? opts.budget_usd : 0.0);
    if (!opts.effort.empty())
      engine.set_effort_override(opts.effort);
  }
  auto cfg = engine.config;
  if (!once)
    term.welcome(j, cfg.at("model"));
  else
    cerr << "Session  " << j.id << "\n";
  auto checkpoint = [&]() { return "makorin resume " + j.id; };
  long long beat = 0;
  auto preferences = state / "model-preferences.json";
  auto prefs = read_settings(preferences);
  if (prefs.contains("favorites"))
    cfg["favorites"] = prefs.at("favorites");
  cfg["_recent_models"] = prefs.value("recent", Json::array());
  auto persist = [&](const function<void(Json &)> &change,
                     bool busy = false) {
    return update_settings(
        preferences,
        [&](Json &latest) {
          change(latest);
          prefs = latest;
        },
        busy);
  };
  Catalog catalogs(cfg);
  const auto &inventory = catalogs.inventory;
  if (first_session && opts.budget_set) {
    const string active_model = json_str(cfg, "model");
    catalogs.resolve(active_model);
    if (!model_has_known_pricing(cfg, active_model))
      throw invalid_argument("--budget requires known model pricing for " +
                             active_model);
    cfg["budget_usd"] = opts.budget_usd;
    engine.configure(cfg);
  }
  auto check_decision_inventory = [&](const string &id) {
    if (id == json_str(cfg, "decision_model") ||
        !cfg.value("live_models", true))
      return;
    if (cfg.contains("providers") && cfg["providers"].contains("openrouter") &&
        !cfg["providers"]["openrouter"].value("discovery", true))
      return;
    auto row = inventory.find("openrouter");
    if (row == inventory.end() || row->contains("error") ||
        row->contains("loading") || !row->contains("metadata"))
      return;
    const auto &metadata = row->at("metadata");
    if (!metadata.contains(id) ||
        json_str(metadata.at(id), "kind") != "decision")
      throw invalid_argument(
          "Decision model is unavailable in the current OpenRouter inventory");
  };
  QuotaRefresh quotas(cfg, j);
  const bool live_quota = interactive && cfg.value("live_quota", false);
  if (live_quota)
    quotas.request();
  b.heartbeat(false);
  auto tick = [&]() {
    if (now() - beat > 30000) {
      b.heartbeat(false);
      beat = now();
    }
    quotas.poll();
  };
  auto select_model = [&](const string &key, const string &arg, bool busy) {
    bool disable = arg == "off" && key != "model";
    if (!disable) {
      if (arg.find_first_of("<>") != string::npos)
        throw invalid_argument("Replace the placeholder with a model ID");
      if (key == "decision_model" && !decision_model(arg))
        throw invalid_argument("Choose a supported OpenRouter decision model");
      // The live picker already polls discovery. Never join outstanding
      // provider jobs on the terminal input thread during an active turn.
      if (!busy)
        catalogs.resolve(arg);
      if (key == "decision_model")
        check_decision_inventory(arg);
      auto caps = capabilities(cfg, arg);
      if (key == "embedding_model" && !supports_embeddings(caps))
        throw invalid_argument("This model does not support embeddings");
      if (key != "embedding_model" && caps.at("chat") == false &&
          !(key == "decision_model" && native_decision(arg)))
        throw invalid_argument("This model has chat disabled");
    }
    auto selection = models(cfg);
    selection[key] = disable ? "" : arg;
    auto candidate = cfg;
    candidate.update(selection);
    validate_settings(candidate);
    remember({{key, selection.at(key)}}, busy);
    if (cfg.at(key) == selection[key])
      return;
    if (!disable) {
      try {
        bool saved = persist(
            [&](Json &latest) {
              auto recent = latest.value("recent", vector<string>{});
              erase(recent, arg);
              recent.insert(recent.begin(), arg);
              if (recent.size() > 12)
                recent.resize(12);
              latest["recent"] = recent;
            },
            busy);
        if (saved)
          cfg["_recent_models"] = prefs.at("recent");
        else
          term.progress("preferences",
                        "Recent list busy. Skipped saving this shortcut.");
      } catch (const exception &e) {
        term.progress("preferences",
                      "Could not update recent models: " + string(e.what()));
      }
    }
    j.event("models", selection);
    cfg[key] = selection[key];
    if (busy)
      engine.queue_models(cfg);
    catalogs.changed_selection();
    if (key == "model" || key == "sub_model" || key == "review_model") {
      quotas.selection_changed();
      if (live_quota)
        quotas.request();
    }
  };
  auto inspect = [&](const string &name, const Json &args) {
    engine.configure(cfg);
    return engine.inspect(name, args);
  };
  mutex approval_lock;
  condition_variable approval_changed;
  string approval_token;
  optional<bool> approval;
  string plan_approval_token;
  optional<bool> plan_approval;
  if (interactive) {
    engine.approve_publish = [&](const Json &plan,
                                 const function<void()> &check) {
      unique_lock guard(approval_lock);
      approval.reset();
      approval_token = random_id(4);
      term.progress(
          "GitHub",
          "Commit and push to " + plan.at("repository").get<string>() + " · " +
              plan.at("branch").get<string>() + "\n" +
              plan.at("subject").get<string>() + "\n" + dump(plan.at("paths")) +
              (plan.contains("recovered") ? "\nFrom earlier Makorin work: " +
                                                dump(plan.at("recovered"))
                                          : "") +
              "\nType /git approve " + approval_token +
              " or /git decline within 5 minutes.");
      auto deadline = chrono::steady_clock::now() + chrono::minutes(5);
      try {
        while (!approval && chrono::steady_clock::now() < deadline) {
          approval_changed.wait_for(guard, chrono::milliseconds(150));
          check();
        }
      } catch (...) {
        approval_token.clear();
        throw;
      }
      approval_token.clear();
      return approval.value_or(false);
    };
    engine.plan_exit_handler = [&](const string &plan_summary) {
      unique_lock guard(approval_lock);
      plan_approval.reset();
      plan_approval_token = random_id(4);
      const string shown =
          plan_summary.empty() ? "(empty plan)"
                               : safe(redact(clipped(plan_summary, 2000)));
      term.progress(
          "Plan",
          "Plan ready for review (exit Plan mode to Build mode):\n" + shown +
              "\nType /plan approve " + plan_approval_token +
              " or /plan decline within 5 minutes.");
      auto deadline = chrono::steady_clock::now() + chrono::minutes(5);
      try {
        while (!plan_approval && !interrupted && !stopping &&
               chrono::steady_clock::now() < deadline)
          approval_changed.wait_for(guard, chrono::milliseconds(150));
      } catch (...) {
        plan_approval_token.clear();
        throw;
      }
      plan_approval_token.clear();
      return plan_approval.value_or(false);
    };
  }
  mutex confirm_lock;
  condition_variable confirm_changed;
  bool confirm_pending = false;
  optional<ConfirmDecision> confirm_decision;
  if (interactive && stdin_is_interactive())
    engine.confirm_actions = [&](const Json &pending_shell) {
      const size_t count = pending_shell.is_array() ? pending_shell.size() : 1;
      {
        unique_lock guard(confirm_lock);
        confirm_decision.reset();
        confirm_pending = true;
      }
      term.print("Pending shell action(s):\n" +
                 format_pending_shell_actions(pending_shell) +
                 "Execute " + to_string(count) +
                 " shell action(s)? /approve · /reject REASON · "
                 "/yolo · /human · Ctrl-] comment to reject\n");
      auto deadline = chrono::steady_clock::now() + chrono::minutes(5);
      unique_lock guard(confirm_lock);
      try {
        while (!confirm_decision && !interrupted && !stopping &&
               chrono::steady_clock::now() < deadline) {
          confirm_changed.wait_for(guard, chrono::milliseconds(150));
        }
      } catch (...) {
        confirm_pending = false;
        throw;
      }
      confirm_pending = false;
      if (confirm_decision) {
        auto decision = std::move(*confirm_decision);
        confirm_decision.reset();
        return decision;
      }
      return ConfirmDecision{
          ConfirmDecision::Kind::reject,
          interrupted || stopping ? "Commands cancelled by user."
                                  : "Confirmation expired without reply."};
    };
  auto resolve_confirm = [&](const ConfirmDecision &d) {
    lock_guard guard(confirm_lock);
    if (!confirm_pending || confirm_decision)
      return false;
    confirm_decision = d;
    confirm_pending = false;
    confirm_changed.notify_one();
    return true;
  };
  int exit_code = 0;
  SessionCommandContext cmd_ctx{
      j,
      engine,
      b,
      term,
      cfg,
      c,
      prefs,
      root,
      state,
      preferences,
      opts,
      once,
      interactive,
      json_mode,
      exit_code,
      next_session,
      inventory,
      quotas.current,
      remember,
      persist,
      select_model,
      check_decision_inventory,
      [&](const string &model) { catalogs.resolve(model); },
      [&](bool wait) { return catalogs.browse(wait); },
      [&](const string &name) { return catalogs.refresh(name); },
      [&]() { return quotas.read(); },
      [&]() {
        quotas.selection_changed();
        if (live_quota)
          quotas.request();
        catalogs.changed_selection();
      },
      inspect,
      [&](function<string()> fn) {
        // Without prices and context sizes, spend shows as unknown and the
        // conversation compacts against a guessed window.
        catalogs.prepare(4000);
        price_usage(cfg, j);
        engine.configure(cfg);
        b.heartbeat(true);
        auto job = async(launch::async, std::move(fn));
        struct Unread {
          Engine &engine;
          Terminal &term;
          ~Unread() {
            auto messages = engine.take_unread();
            for (auto it = messages.rbegin(); it != messages.rend(); ++it)
              term.restore_draft(std::move(*it));
          }
        } unread{engine, term};
        auto answer = term.await(
            j, job, interactive, cfg, inventory,
            [&] { return catalogs.browse(); },
            [&](int frame) {
              if (frame && frame % 240 == 0) {
                b.heartbeat(true);
                j.event("resources", resources());
              }
              if (live_quota && frame && frame % 960 == 0)
                quotas.request();
              quotas.poll();
              if (catalogs.poll())
                engine.queue_models(cfg);
            },
            [&](const string &correction) {
              auto d = parse_confirm_reply(correction);
              if (resolve_confirm(d)) {
                if (d.kind == ConfirmDecision::Kind::switch_yolo) {
                  cfg["execution_mode"] = "yolo";
                  term.progress("mode", "Execution mode  yolo");
                } else if (d.kind == ConfirmDecision::Kind::switch_human) {
                  cfg["execution_mode"] = "human";
                  term.progress("mode", "Execution mode  human");
                } else if (d.kind == ConfirmDecision::Kind::approve) {
                  term.progress("mode", "Approved pending shell action(s)");
                } else {
                  term.progress("mode", "Rejected pending shell action(s)");
                }
                return true;
              }
              return engine.steer(correction);
            },
            [&](const string &cmd, const string &arg) {
              return handle_active_turn_command(cmd_ctx, cmd, arg);
            },
            [&]() { return quota_line(quotas.current); });
        if (!json_mode)
          term.answer(answer);
        if (!interactive) {
          if (interrupted)
            exit_code = 130;
          else if (engine.incomplete() && exit_code == 0)
            exit_code = 2;
        }
        b.heartbeat(false);
        if (live_quota && !interrupted)
          quotas.request();
        return answer;
      },
      [&](const string &arg) {
        lock_guard guard(approval_lock);
        if (approval_token.empty() || approval ||
            (arg != "decline" && arg != "approve " + approval_token))
          throw invalid_argument("No matching pending GitHub approval");
        approval = arg != "decline";
        approval_changed.notify_all();
      },
      [&](const string &arg) {
        lock_guard guard(approval_lock);
        if (plan_approval_token.empty() || plan_approval ||
            (arg != "decline" && arg != "approve " + plan_approval_token))
          throw invalid_argument("No matching pending plan approval");
        plan_approval = arg != "decline";
        approval_changed.notify_all();
      },
      resolve_confirm,
  };
  while (!stopping) {
    interrupted = 0;
    if (stopping)
      break;
    cfg["_model_stats"] = j.stats().value("by_model", Json::object());
    cfg["_quota"] = quotas.current;
    cfg["_profile_names"] = Json::array();
    if (prefs.contains("profiles") && prefs.at("profiles").is_object())
      for (const auto &[id, profile] : prefs.at("profiles").items())
        cfg["_profile_names"].push_back(id);
    auto line = once ? single
                     : term.prompt(
                           cfg, j, inventory, tick,
                           [&]() { return quota_line(quotas.current); },
                           [&] { return catalogs.browse(); });
    if (!line || stopping)
      break;
    if (trim(*line).empty()) {
      if (once) {
        if (json_mode)
          emit_headless_json(j, engine, "", 2, true, "Empty prompt");
        return 2;
      }
      continue;
    }
    auto result = handle_session_command(cmd_ctx, *line);
    if (!once && (result.action == SessionCommandAction::quit ||
                  result.action == SessionCommandAction::switch_session))
      break;
    if (once) {
      if (json_mode)
        emit_headless_json(j, engine, result.headless_answer, exit_code,
                           result.error, result.error_message);
      break;
    }
  }
  // Peer sweepers may remove an orphan inbox after its owner exits.
  b.unregister();
  j.mail(b);
  auto cleanup = engine.leftovers();
  j.event(
      "stop",
      {{"resources", resources()}, {"cleanup", cleanup}, {"usage", j.stats()}});
  if (!cleanup.at("review_before_removal").empty())
    term.print("Review before removing  " +
                   safe(dump(cleanup["review_before_removal"])) + "\n",
               true);
  term.print("Resume  " + checkpoint() + "\n", true);
  // A quota read can outlive the last prompt. Wake its subprocess on exit.
  interrupted = 1;
  return stopping ? 128 + stopping : exit_code;
}
// "-p -" and "--goal -" take the prompt from a pipe or file.
string stdin_prompt() {
  constexpr size_t limit = 65536;
  string text(limit + 1, '\0');
  cin.read(text.data(), streamsize(text.size()));
  text.resize(size_t(cin.gcount()));
  if (interrupted || stopping)
    throw runtime_error("Cancelled while reading the prompt");
  if (trim(text).empty() || text.size() > limit || !valid_utf8(text))
    throw invalid_argument(
        "The prompt on standard input must be 1 to 65536 bytes of UTF-8 text");
  return text;
}
int start(int argc, char **argv) {
  setlocale(LC_ALL, "");
  umask(0077);
  signal(SIGPIPE, SIG_IGN);
  struct sigaction act{};
  act.sa_handler = signal_handler;
  sigemptyset(&act.sa_mask);
  sigaction(SIGINT, &act, nullptr);
  sigaction(SIGTERM, &act, nullptr);
  sigaction(SIGHUP, &act, nullptr);
  auto opts = parse_cli_options(argc, argv);
  if (opts.help) {
    cout << command_help() << "\n";
    return 0;
  }
  if (!opts.guide.empty()) {
    if (opts.guide == "constitution")
      cout << constitution;
    else if (opts.guide == "delivery")
      cout << delivery_markdown;
    else if (opts.guide == "slop")
      cout << guide_markdown;
    else if (opts.guide == "harness")
      cout << harness_markdown;
    else if (opts.guide == "engineering")
      cout << engineering_markdown;
    return 0;
  }
  if (opts.version) {
    cout << "makorin " MAKORIN_VERSION " " MAKORIN_REVISION "\n";
    return 0;
  }
  if (opts.inspect) {
    auto root = fs::canonical(fs::current_path());
    auto state = workspace_state(root);
    auto files = discover_trajectories(opts.inspect_target, state);
    return run_trajectory_inspector(files, opts.inspect_step,
                                    opts.inspect_summary, opts.json_output,
                                    !opts.inspect_no_reasoning);
  }
  if (opts.headless && opts.prompt == "-")
    opts.prompt = stdin_prompt();
  auto c = configuration();
  if (!opts.config_specs.empty())
    c = apply_config_overlays(std::move(c), opts.config_specs,
                              config_path().parent_path());
  Json cli_overrides = Json::object();
  if (!opts.output_path.empty())
    cli_overrides["trajectory_output"] = opts.output_path;
  if (!opts.mode.empty())
    cli_overrides["execution_mode"] = opts.mode;
  if (opts.wall_time.has_value())
    cli_overrides["wall_time_limit_seconds"] = *opts.wall_time;
  if (opts.cost_limit.has_value())
    cli_overrides["cost_limit_usd"] = *opts.cost_limit;
  if (opts.text_actions)
    cli_overrides["action_mode"] = "text";
  if (!cli_overrides.empty())
    c = recursive_merge(c, cli_overrides);
  if (!opts.config_specs.empty() || !cli_overrides.empty())
    validate_settings(c);
  if (opts.doctor)
    return doctor(c);
  auto root = fs::canonical(fs::current_path());
  auto state = workspace_state(root);
  if (opts.list_sessions) {
    cout << session_list(state);
    return 0;
  }
  if (opts.serve) {
    ServeOptions serve_opts;
    serve_opts.max_rounds = opts.serve_max_rounds;
    serve_opts.timeout_sec = opts.serve_timeout;
    serve_opts.answer_timeout = opts.serve_answer_timeout;
    Journal journal(
        state, opts.resume ? resolve_session_id(state, opts.resume_id) : "",
        root);
    c.update(journal.snapshot_models());
    if (const auto chosen = json_str(c, "decision_model");
        !chosen.empty() && !decision_model(chosen))
      c["decision_model"] = "";
    validate_settings(c);
    Bridge bridge(journal.id, root);
    return run_serve(journal, bridge, c, serve_opts);
  }
  string id;
  if (opts.continue_latest)
    id = resolve_session_id(state, "");
  else if (opts.resume)
    id = resolve_session_id(state, opts.resume_id);
  Terminal term(!opts.headless);
  auto active = make_unique<Journal>(state, id, root);
  int status = 0;
  bool first_session = true;
  for (;;) {
    interrupted = 0;
    unique_ptr<Journal> next;
    auto result = run_session(*active, c, term, opts, first_session, next);
    first_session = false;
    if (result)
      status = result;
    if (!next || stopping)
      return status;
    active = std::move(next);
  }
}
} // namespace
} // namespace mk
int main(int argc, char **argv) {
  // A closed standard descriptor would be reused by the next open file, and
  // terminal output would then land in the session journal. Reserve all three.
  // Output descriptors stay read-only so a lost answer still reports failure.
  for (int fd = 0; fd < 3; ++fd)
    if (fcntl(fd, F_GETFD) < 0 && errno == EBADF &&
        open("/dev/null", O_RDONLY) != fd)
      return 1;
  if (argc > 1 && std::string_view(argv[0]) == "/makorin-capture")
    return mk::capture_outputs(argc, argv);
  try {
    int code = mk::start(argc, argv);
    // A full disk or closed stdout must not report a lost answer as success.
    std::cout.flush();
    if (!std::cout && !code) {
      std::cerr << "makorin: could not write standard output\n";
      return 1;
    }
    return code;
  } catch (const std::exception &e) {
    std::cerr << "makorin: " << mk::safe(mk::redact(e.what())) << "\n";
    return 1;
  }
}
