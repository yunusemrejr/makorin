#pragma once
#include "runtime.hpp"
#include <stdexcept>

// The ordinary scripted replies still count only the main and worker turns.
// Require the separate reviewer to see this turn's actual delegation receipt.
inline bool delegation_review(const mk::Json &messages) {
  if (messages.front().value("content", "").find("Makorin output review") ==
      std::string::npos)
    return false;
  auto data = mk::Json::parse(messages.back().at("content").get<std::string>());
  if (data.at("patterns").get<std::string>().find("H25") == std::string::npos)
    throw std::runtime_error("Missing worker evidence rule");
  for (auto &step : data.at("receipts"))
    if (step.value("tool", "") == "parallel")
      return true;
  throw std::runtime_error("Missing delegation receipt");
}
inline constexpr char workflow_pass[] =
    R"({"verdict":"pass","findings":"The coordinator checked the worker results and retained outstanding failures."})";
