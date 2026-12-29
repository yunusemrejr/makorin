#pragma once
#include <nlohmann/json.hpp>
#include <string>
namespace mk {
using Json = nlohmann::json;
Json web_search(const std::string &query);
namespace web_detail {
Json parse_lite(const std::string &html);
}
} // namespace mk
