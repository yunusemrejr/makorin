#pragma once
#include "runtime.hpp"
#include <cstddef>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace mk::engine_detail {

inline constexpr char resume_after_plan[] =
    "Runtime: continue using a different approach. Explain any remaining "
    "blocker. No actions ran during planning.";

bool has_blocked_line(std::string_view text) noexcept;
std::string blocked_category(const std::string &text);
std::string blocked_category_label(const std::string &cat);
std::string str_field(const Json &obj, const char *key,
                      const std::string &def = {});
Json redact_json(const Json &v);
std::string load_project_guidance(const Json &config, const fs::path &root);
std::string reply_text(const Json &r);
Json message(std::string role, std::string content);
std::string required(const Json &obj, std::string key);
std::string argument_spec(const std::string &tool);
std::string selected(const Json &c, const std::string &key);
Json as_object(std::string text);
Json names(const Json &servers);
std::string tool_summary(std::string name, const Json &a);

std::size_t output_reserve(const Json &config, const Json &caps,
                           std::size_t context);
std::pair<std::size_t, Json> model_window(const Json &config,
                                          const std::string &model);
std::size_t input_limit(const Json &config, const Json &caps);
std::string opt_string(const Json &obj, const char *key,
                       const std::string &def = "");
int opt_int(const Json &obj, const char *key, int def);
bool opt_bool(const Json &obj, const char *key, bool def);
std::vector<std::string> string_list(const Json &obj, const char *key);
void check_size(const std::string &model, std::size_t bytes, std::size_t limit);

} // namespace mk::engine_detail
