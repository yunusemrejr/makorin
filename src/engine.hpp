#pragma once
#include "bridge.hpp"
#include "mcp.hpp"
#include "state.hpp"
#include <atomic>
#include <functional>
namespace mk {
using Report = std::function<void(std::string, std::string)>;
using Provider =
    std::function<Json(const Json &, const std::string &, const Json &,
                       const Json &, const std::string &)>;
class Engine {
  Journal &log;
  Bridge &bridge;
  fs::path root;
  Report report;
  Provider provider;
  std::mutex bridge_lock, edit_lock;
  std::atomic<int> workers = 0;
  std::atomic<bool> verified_after_edit = false;
  std::set<std::string> changed;
  std::string demand, effort, project_guidance;
  Json infer(std::string role, std::string model, const Json &messages,
             const Json &tools, std::string level);
  Json tool(Mcp &mcp, const std::string &role, const std::string &name,
            const Json &args, const std::string &assignment);
  bool review(const std::string &name, const Json &args,
              const std::string &role, const std::string &assignment);
  std::string loop(std::string role, std::string model, Json &messages,
                   bool goal);
  void compact(Json &messages, std::size_t budget,
               const std::string &assignment);
  void check_budget() const;

public:
  Json config;
  Engine(Journal &j, Bridge &b, Json c, Report r, Provider p = {});
  std::string ask(const std::string &prompt, bool goal = false);
  Json inspect(const std::string &name, const Json &args);
  Json leftovers();
};
Json tool_specs(bool worker);
Json skills(const fs::path &root, const std::string &name);
} // namespace mk
