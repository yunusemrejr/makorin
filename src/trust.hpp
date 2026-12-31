#pragma once
#include "runtime.hpp"
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace mk {

std::string printable_approval(const std::string &text, bool keep_lines = false);

bool allow_matches_command(const std::vector<std::string> &allows,
                           const std::string &command);

bool allow_matches_mcp(const std::vector<std::string> &allows,
                       const std::string &server, const std::string &tool);

struct ProjectMcpResult {
  fs::path path;
  Json servers = Json::object();
  std::vector<std::string> warnings;
  bool loaded = false;
  bool approved = false;
};

using ProjectMcpApprover =
    std::function<bool(const fs::path &path, const Json &servers)>;

ProjectMcpResult load_project_mcp(const fs::path &root, const fs::path &state,
                                  const ProjectMcpApprover &approver = {});

std::string format_project_mcp_prompt(const fs::path &path,
                                      const Json &servers);

std::string mcp_tool_digest(const Json &schema);

struct McpFrozenCheck {
  Json initial = Json::object();
  std::vector<std::string> drifted;
};

McpFrozenCheck check_frozen_mcp_tools(std::string_view server,
                                      const Json &listed_tools,
                                      const Json &existing_frozen);

} // namespace mk
