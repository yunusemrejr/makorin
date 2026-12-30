#include "actions.hpp"
#include "constitution.hpp"
#include "engine.hpp"
#include "provider.hpp"
#include <future>
#include <sstream>
namespace mk {
using namespace std;

bool Engine::steer(const string &input) {
  auto text = redact(trim(input));
  if (text.empty())
    return false;
  lock_guard guard(steering_lock);
  if (!accepting || interrupted)
    return false;
  size_t bytes = demand.size() + text.size() + 2;
  for (auto &c : corrections)
    bytes += c.size() + 2;
  if (bytes > 65536)
    throw length_error("Request and corrections exceed 65,536 bytes");
  log.event("steering", {{"text", text}, {"status", "queued"}});
  corrections.push_back(text);
  return true;
}
void Engine::check_correction() {
  lock_guard guard(steering_lock);
  if (!corrections.empty())
    throw runtime_error("Superseded by a queued correction");
  if (interrupted)
    throw runtime_error("Cancelled");
}
bool Engine::apply_steering(Json &messages, bool closing) {
  lock_guard guard(steering_lock);
  if (corrections.empty()) {
    if (closing)
      accepting = false;
    return false;
  }
  proof.invalidate(changed);
  for (auto &correction : corrections) {
    demand += "\n\n" + correction;
    messages.push_back(
        {{"role", "user"},
         {"content", "Correction to the active request: " + correction}});
    log.event("steering_applied",
              {{"text", correction}, {"revision", proof.version()}});
  }
  corrections.clear();
  report("main", "Correction applied");
  return true;
}

string Engine::retry(string arg) {
  unfinished = false;
  auto requests = log.pending_requests();
  if (arg == "list") {
    string text;
    for (auto &r : requests)
      text +=
          r.at("id").get<string>() + "  " + clipped(r.at("text"), 140) + "\n";
    return text.empty() ? "No unfinished request" : trim(text);
  }
  if (requests.empty())
    throw runtime_error("No unfinished request");
  istringstream in(arg);
  string id, action, extra;
  in >> id >> action;
  if (id == "resume" || id == "restart" || id == "abandon") {
    if (!action.empty())
      throw invalid_argument("Use /retry [ID] [resume|restart|abandon]");
    action = exchange(id, {});
  }
  if ((in >> extra) || (!action.empty() && action != "resume" &&
                        action != "restart" && action != "abandon"))
    throw invalid_argument("Use /retry [ID] [resume|restart|abandon]");
  if (id.empty())
    id = requests.back().at("id");
  auto match = find_if(requests.begin(), requests.end(),
                       [&](const auto &r) { return r.at("id") == id; });
  if (match == requests.end())
    throw invalid_argument("Unknown unfinished request. Use /retry list");
  Json r = *match;
  if (action == "abandon") {
    log.event("abandon", {{"id", id}});
    return "Closed request " + id + ". Saved files remain unchanged.";
  }
  auto text = r.at("text").get<string>();
  bool goal = r.at("goal");
  bool conflict = false, uncertain = false;
  set<string> paths = r.at("paths").get<set<string>>();
  Json observed = Json::object();
  for (const auto &snapshot : r.at("snapshots")) {
    try {
      auto reconciliation =
          reconcile_edit(root, log.dir / "snapshots", snapshot);
      for (auto &row : reconciliation.at("paths"))
        observed[row.at("path").get<string>()] = row.at("state");
    } catch (const exception &e) {
      conflict = true;
      r["snapshot_warning"] = e.what();
    }
  }
  for (auto &[path, state] : observed.items()) {
    if (state == "applied")
      paths.insert(path);
    if (state == "conflict" || (state == "unchanged" && paths.contains(path)))
      conflict = true;
  }
  r["paths"] = paths;
  r["observed"] = observed;
  for (auto &pending : r.at("outstanding")) {
    if (!pending.contains("call")) {
      conflict = uncertain = true;
      continue;
    }
    auto &c = pending.at("call");
    auto n = c.at("name").get<string>();
    if (n == "mcp_call" || n == "send_peer" || n == "edit" || n == "parallel" ||
        (n == "shell" && c.at("args").contains("outputs")))
      conflict = uncertain = true;
  }
  if (!r.at("intents").empty())
    conflict = uncertain = true;
  for (auto &effect : r.value("effects", Json::array()))
    if (effect.value("completion", "") == "unknown")
      conflict = uncertain = true;
  r["uncertain"] = uncertain || (conflict && paths.empty());
  if (conflict && action.empty()) {
    unfinished = true;
    return "Unverified effects for " + id + " · " +
           clipped(dump(observed), 1200) + "\nReview /history before /retry " +
           id + " resume, restart or abandon. No actions repeated.";
  }
  // Even an explicit restart carries the record of changes and external
  // effects. A restart discards conversation context, never the work already on
  // disk.
  r["restart"] = action == "restart";
  log.event("retry", {{"id", id},
                      {"mode", action.empty() ? "resume" : action},
                      {"observed", observed}});
  return run_turn(text, goal, std::move(r));
}

Json Engine::delegate(const Json &tasks) {
  if (!tasks.is_array() || tasks.empty() || tasks.size() > 3 ||
      workers.load() + tasks.size() > 9)
    throw runtime_error("Worker allocation exhausted");
  Json batch = Json::array();
  set<string> ids, owned;
  for (auto &raw : tasks) {
    Json job = raw.is_string() ? Json{{"task", raw}} : raw;
    if (!job.is_object())
      throw invalid_argument("Expected assignment text or object");
    auto task = redact(job.at("task").get<string>());
    if (trim(task).empty() || task.size() > 12000)
      throw invalid_argument("Invalid worker assignment");
    job["task"] = task;
    string id = job.value("id", random_id(5));
    if (id.empty() || id.size() > 80 || !ids.insert(id).second)
      throw invalid_argument("Invalid or duplicate assignment ID");
    job["id"] = id;
    job["required"] = job.value("required", true);
    for (auto key : {"deliverable", "check"})
      if (job.contains(key) && (!job.at(key).is_string() ||
                                job.at(key).get_ref<const string &>().empty()))
        throw invalid_argument("Expected a nonempty deliverable or check");
    if (job.contains("scope")) {
      for (auto path : job.at("scope").get<vector<string>>()) {
        auto normalized = fs::path(path).lexically_normal().generic_string();
        if (path.empty() || fs::path(path).is_absolute() ||
            normalized != path || normalized.starts_with("..") ||
            !owned.insert(path).second)
          throw invalid_argument("Invalid or overlapping worker path " + path);
      }
    }
    job["role"] = "worker-" + random_id(4);
    job["assignment"] = raw.is_string() ? task : redact(dump(raw));
    if (dump(job).size() > 36000)
      throw invalid_argument("Worker assignment too large");
    batch.push_back(std::move(job));
  }
  Json servers = Json::array();
  for (auto &[name, _] : config.at("mcp").items())
    servers.push_back(name);
  workers += batch.size();
  vector<future<Json>> jobs;
  for (auto &job : batch) {
    jobs.push_back(async(launch::async, [&, job]() {
      string worker = job.at("role"), assignment = job.at("assignment");
      Json result = {{"role", worker},
                     {"id", job.at("id")},
                     {"required", job.at("required")}};
      try {
        log.event("assignment", job);
        auto model = config.value("sub_model", "");
        if (model.empty())
          model = config.at("model");
        Json m = Json::array(
            {{{"role", "system"},
              {"content",
               string(constitution) +
                   "\nWorker. Stay within your assignment. A scope array names "
                   "exact files you may edit. Run any specified check verbatim "
                   "after editing. Report evidence and unresolved work. "
                   "Workspace " +
                   root.string() + " MCP " + dump(servers) + "\nCapabilities " +
                   dump(capabilities(config, model)) + project_guidance}},
             {{"role", "user"}, {"content", assignment}}});
        auto answer = loop(worker, model, m, false, job);
        result["result"] = answer;
        result["status"] = "fulfilled";
      } catch (const exception &e) {
        result["status"] = "failed";
        result["error"] = e.what();
        log.event("failure", {{"role", worker}, {"error", e.what()}});
      }
      log.event("assignment_outcome", result);
      return result;
    }));
  }
  Json result = Json::array();
  for (auto &job : jobs)
    result.push_back(job.get());
  return result;
}
} // namespace mk
