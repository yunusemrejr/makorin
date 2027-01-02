#pragma once
#include <nlohmann/json.hpp>
#include <string>
namespace mk {
using Json = nlohmann::json;
Json web_search(const std::string &query);
bool search_available(const std::string &endpoint = {});
long long search_cooldown_remaining_seconds(const std::string &endpoint = {});
std::string search_reactivation_iso(const std::string &endpoint = {});
namespace web_detail {
Json parse_lite(const std::string &html);
Json search_at(const std::string &query, const std::string &endpoint);
void reset_cooldown();
}
} // namespace mk
