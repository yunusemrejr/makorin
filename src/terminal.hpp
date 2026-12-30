#pragma once
#include "state.hpp"
#include <optional>
namespace mk {
std::string usage_table(const Json &stats);
std::string meter(const Json &stats, const std::string &model = {});
std::string quota_line(const Json &quota);
class Terminal {
  bool tty, color, motion;
  std::vector<std::string> previous;
  std::mutex output;
  std::string paint(int code, const std::string &text) const;

public:
  Terminal();
  void selection(const std::string &label, const std::string &model);
  void welcome(const Journal &journal, const std::string &model);
  std::optional<std::string> prompt(const std::string &model, const Journal &j,
                                    const std::function<void()> &tick,
                                    const std::function<std::string()> &quota);
  void progress(std::string who, std::string what);
  void busy(int frame, int seconds, const Json &stats,
            const std::string &model);
  void clear_progress();
};
} // namespace mk
