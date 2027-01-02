#pragma once
#include "state.hpp"
#include <deque>
#include <future>
#include <memory>
#include <optional>
#include <set>
namespace mk {
std::string usage_table(const Json &stats);
std::string meter(const Json &stats, const std::string &model = {},
                  bool include_cost = true);
std::string quota_line(const Json &quota);
struct Menu;
class Terminal {
  struct Editor;
  struct Viewport;
  struct HeldDraft {
    std::string text;
    bool paste = false, pasted_cr = false, discard_paste = false;
    std::string utf8_pending;
    bool model_picker = false;
    std::string highlight = {};
    bool submit = false; // Enter was pressed after the turn stopped listening.
  };
  bool tty, color, motion;
  int color_tier = 0;
  bool closed = false;
  int panel = 1;
  size_t panel_item = 0;
  std::deque<HeldDraft> held;
  std::unique_ptr<Editor> editor;
  std::unique_ptr<Viewport> viewport;
  std::vector<std::string> previous;
  std::mutex output;
  std::set<std::string> shown_models;
  void write_output(const std::string &text, bool error = false);
  void draw(std::vector<std::string> lines, int cursor_row, int cursor_col,
            int columns, int rows, bool repaint, bool echo_draft = false);
  bool page_transcript(const std::string &key);
  void clear_display();
  std::vector<std::string> footer(const Json &config, const Journal &journal,
                                  int width, long long elapsed = -1,
                                  int spin = -1) const;
  std::string paint(int code, const std::string &text) const;
  std::string tone(int code, const std::string &text) const;
  std::string sel_bg(const std::string &text) const;
  int append_menu(std::vector<std::string> &lines, const Menu &menu,
                  size_t selected, bool moved, int w, int space) const;

public:
  explicit Terminal(bool edit = true);
  ~Terminal();
  bool interactive() const { return bool(editor); }
  void print(const std::string &text, bool error = false);
  void selection(const std::string &label, const std::string &model);
  void welcome(const Journal &journal, const std::string &model);
  void answer(const std::string &text);
  std::optional<std::string> prompt(const Json &config, const Journal &j,
                                    const Json &inventory,
                                    const std::function<void()> &tick,
                                    const std::function<std::string()> &quota,
                                    const std::function<bool()> &refresh_menu);
  std::string await(const Journal &journal, std::future<std::string> &job,
                    bool read_keys, const Json &config, const Json &inventory,
                    const std::function<bool()> &refresh_menu,
                    const std::function<void(int)> &tick,
                    const std::function<bool(const std::string &)> &steer,
                    const std::function<bool(const std::string &,
                                             const std::string &)> &command,
                    const std::function<std::string()> &quotas = {});
  void progress(std::string who, std::string what);
  // Returns a message that a stopped turn never read to the prompt.
  void restore_draft(std::string text);
};
} // namespace mk
