#include "ranking.hpp"
#include <stdexcept>
#include <string>

using namespace mk;
using namespace std;
void test_ranking() {
  Json capabilities = Json::array(
      {{{"name", "mcp__yuncontext"},
        {"description", "Find prior session context and project history"},
        {"tags", "history sessions"},
        {"kind", "tool"}},
       {{"name", "mcp__yunwiki"},
        {"description", "Offline technical reference documentation"},
        {"tags", "wiki engineering"},
        {"kind", "tool"}},
       {{"name", "mcp__yunusnotes"},
        {"description", "Owner preferences and working rules"},
        {"tags", "notes preferences"},
        {"kind", "tool"}},
       {{"name", "copy-of-yunwiki"},
        {"description", "Offline technical reference documentation"},
        {"tags", "wiki engineering"},
        {"kind", "tool"}},
       {{"name", "garden"},
        {"description", "Grow plants"},
        {"tags", "soil"},
        {"kind", "skill"}}});
  auto history = rank_capabilities(capabilities, "past session", 3);
  if (history.empty() || history[0].at("name") != "mcp__yuncontext" ||
      !history[0].at("score").is_number())
    throw runtime_error("Capability history ranking failed");
  auto synonym = rank_capabilities(capabilities, "technical wiki", 5);
  if (synonym.empty() || synonym[0].at("name") != "mcp__yunwiki")
    throw runtime_error("Technical capability ranking failed");
  for (const auto &item : synonym)
    if (item.at("name") == "copy-of-yunwiki")
      throw runtime_error("Near-duplicate capability returned");
  auto preference = rank_capabilities(capabilities, "owner preferences", 2);
  if (preference.empty() || preference[0].at("name") != "mcp__yunusnotes")
    throw runtime_error("Preference capability ranking failed");
  if (!rank_capabilities(capabilities, "quuxunmatchable", 10).empty() ||
      !rank_capabilities(capabilities, "the and", 10).empty() ||
      !rank_capabilities(capabilities, "wiki", 0).empty())
    throw runtime_error("Empty or unrelated query returned a result");
  Json large = Json::array();
  for (int i = 0; i < 2200; ++i)
    large.push_back({{"name", "tool-" + to_string(i)},
                     {"description", "item " + to_string(i)},
                     {"tags", "catalog"},
                     {"kind", "tool"}});
  large.push_back(capabilities[1]);
  auto result = rank_capabilities(large, "technical wiki", 4);
  if (result.empty() || result[0].at("name") != "mcp__yunwiki")
    throw runtime_error("Large capability inventory ranking failed");
}
