#pragma once
#include "runtime.hpp"
#include <map>
#include <set>

namespace mk {
std::string guide_lookup(const std::string &query);
std::string guide_advice(const std::string &request);
struct ReviewMaterial {
  std::string areas, guidance;
  std::set<std::string> candidates;
};
ReviewMaterial review_material(const std::string &request,
                               const std::string &path,
                               const std::string &output, bool workflow,
                               bool force);
std::string changed_section(const std::string &before,
                            const std::string &after);
} // namespace mk
