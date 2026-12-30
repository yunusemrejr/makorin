#pragma once
#include "state.hpp"
#include <deque>
#include <future>
#include <memory>
#include <optional>
namespace mk {
std::string usage_table(const Json &stats);
std::string meter(const Json &stats, const std::string &model = {});
std::string quota_line(const Json &quota);
struct Menu;
class Terminal {
  struct Editor;
  struct HeldDraft {
    std::string text;
    bool paste = false, pasted_cr = false, discard_paste = false;
  };
  bool tty, color, motion;
  bool closed = false;
  std::deque<HeldDraft> held;
  std::unique_ptr<Editor> editor;
  std::vector<std::string> previous;
  std::mutex output;
  std::string paint(int code, const std::string &text) const;
  int append_menu(std::vector<std::string> &lines, const Menu &menu,
                  size_t selected, bool moved, int w, int space) const;

public:
  explicit Terminal(bool edit = true);
  ~Terminal();
  bool interactive() const { return bool(editor); }
  void selection(const std::string &label, const std::string &model);
  void welcome(const Journal &journal, const std::string &model);
  std::optional<std::string> prompt(const Json &config, const Journal &j,
                                    const Json &inventory,
                                    const std::function<void()> &tick,
                                    const std::function<std::string()> &quota);
  std::string await(std::future<std::string> &job, bool read_keys,
                    const std::function<std::string(int)> &status,
                    const std::function<bool(const std::string &)> &steer);
  void progress(std::string who, std::string what);
};
} // namespace mk
