#pragma once
#include "state.hpp"
#include <cstddef>
#include <map>

namespace mk {
inline constexpr size_t compare_min = 2;
inline constexpr size_t compare_max = 6;
std::string command_help(const std::string &command = {});
std::vector<std::string> builtin_command_names();
Json model_comparison(const Json &config, const Json &inventory,
                      const std::vector<std::string> &models);
std::string model_key(const std::string &command);
bool model_picker(const std::string &command);
std::string model_label(const std::string &key);
std::string model_selection(const Json &config, const std::string &key);

struct Choice {
  std::string name, detail, line;
  bool edit = false;
};

enum class Enter { submit, select, expand };
struct Menu {
  std::string title;
  std::vector<Choice> items;
  // Enter preserves complete commands, custom IDs and free-form arguments.
  // Moving the highlight or using Tab always chooses the indicated row.
  Enter enter = Enter::submit;
  bool bare_options = false;
  bool model_choices = false;
  bool role_choices = false;
  bool keep_filter = false;
  std::string current;
  bool waiting_for_match = false;
  int label_width = 0;
  int detail_width = 0;
};

class Commands {
  const Json &config;
  const Json &inventory;
  const Journal *journal;
  const std::string session;
  std::map<std::string, std::vector<Choice>> cache;
  std::vector<Choice> options(const std::string &cmd) const;

public:
  Commands(const Json &cfg, const std::string &id, const Json &discovery,
           const Journal *log = nullptr)
      : config(cfg), inventory(discovery), journal(log), session(id) {}
  Json model_catalog(const std::string &cmd) const;
  void invalidate() { cache.clear(); }
  Menu preview(const std::string &line);
};

std::vector<std::string> inventory_providers(const Json &config,
                                             bool active_only = false);
} // namespace mk
