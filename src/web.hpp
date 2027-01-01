#pragma once
#include <nlohmann/json.hpp>
#include <string>
namespace mk {
using Json = nlohmann::json;
Json web_search(const std::string &query);
namespace web_detail {
Json parse_lite(const std::string &html);
Json search_at(const std::string &query, const std::string &endpoint);
void reset_cooldown();
}
} // namespace mk
