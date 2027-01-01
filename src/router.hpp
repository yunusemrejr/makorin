#pragma once
#include "mcp.hpp"
#include "state.hpp"
namespace mk {
struct ResearchPolicy {
  bool offline = false;
  bool stopped = false;
};
ResearchPolicy research_policy(const std::string &text, ResearchPolicy prior);
bool offline_research(const std::string &text, bool inherited = false);
bool local_reference(const Json &config, const std::string &server);
Json route_plan(const std::string &text, const Json &signals, bool entering,
                const Json &predictions = Json::object(),
                bool inherited = false);
Json route_retrieval(const Json &config, const fs::path &root, Journal &log,
                     Mcp &client, const std::string &prompt,
                     const std::function<void()> &before_lookup = {});
Json strategy(const Json &prior, const Json &evidence);
} // namespace mk
