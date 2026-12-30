#pragma once
#include "state.hpp"
#include <map>

namespace mk {
std::string command_help();
std::string model_key(const std::string &command);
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
  int label_width = 0;
};

class Commands {
  const Json &config;
  const std::string session;
  std::map<std::string, std::vector<Choice>> cache;
  std::vector<Choice> options(const std::string &cmd) const;

public:
  Commands(const Json &cfg, const std::string &id) : config(cfg), session(id) {}
  Menu preview(const std::string &line);
};
} // namespace mk
