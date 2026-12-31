#pragma once
#include "runtime.hpp"
#include <cstddef>
#include <functional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace mk::term {

// Terminal color capability tiers.
enum class ColorTier : int {
  None = 0,
  Basic16 = 1,
  Ansi256 = 2,
  TrueColor = 3,
};

// Makorin semantic color tokens (docs/makorin.svg brand palette)
enum Tone : int {
  T_TEAL = 1001,
  T_TEAL_DEEP,
  T_AMBER,
  T_CREAM,
  T_BODY,
  T_MUTED,
  T_SUBTLE,
  T_OK,
  T_WARN,
  T_ERR,
  T_INFO,
  T_KEYCAP
};

int detect_color_tier(bool color);
std::string fg_seq(int tier, int code);
std::string fg_code(int tier, int code, bool bold = false);
std::string paint_tier(int tier, int code, const std::string &text);
std::string sel_bg_seq(int tier);
std::string repeat_str(const std::string &unit, int n);
std::string hairline_gauge(int tier, double used, double total,
                           int width_cells = 10);

// Pure numeric, usage, quota, and system summary formatters.
std::string decimal(double x, int digits = 1);
std::string count_str(double x);
std::string amount(const Json &stats);
std::string number(const Json &stats, std::string k);
std::string quantity(const Json &stats, const std::string &key,
                     const std::string &noun);
std::string cache(const Json &stats);
std::string machine_line(const Json &r, int term_width, int tier = 0);
std::string meter(const Json &stats, const std::string &model = {},
                  bool include_cost = true);
std::string usage_table(const Json &stats, int term_width);
std::string quota_line(const Json &quota);

// ICU grapheme cluster stepping, UTF-8 editing, cell width, and ANSI skips.
size_t grapheme(std::string_view s, size_t i, bool forward);
size_t next_char(std::string_view s, size_t i);
size_t prev_char(std::string_view s, size_t i);
size_t prev_word(std::string_view s, size_t cursor);
size_t next_word(std::string_view s, size_t cursor);
bool insert_byte(std::string &s, size_t &cursor, int c, std::string &pending,
                 bool &full);
int cells(std::string_view text);
size_t skip_escape(std::string_view s, size_t i);
int visible_cells(std::string_view text);
std::string fit(std::string value, int available);
std::string style_hint_keys(int tier, const std::string &raw, int max_w,
                            bool all_keys = false);
std::string model_id(const std::string &name, int available);

// Multiline editor cursor math and pure buffer editing helpers.
bool edit_key(std::string &s, size_t &cursor, int c,
              const std::string &seq = {});
size_t vertical_cursor(std::string_view s, size_t cursor, bool down);
std::pair<std::string, int> editor_line(std::string line, size_t cursor,
                                        int available);

// ANSI-aware line wrapping and inline Markdown styling helpers.
void wrap_styled_line(std::string_view line_text, int wrap_width,
                      const std::function<void(size_t, std::string)> &emit);
std::string wrap_output(std::string_view text, int width, std::string_view indent);
std::string style_inline(int tier, const std::string &line);
bool is_table_sep(const std::string &line);
std::vector<std::string> split_table_row(const std::string &line);
bool is_hr(const std::string &line);

} // namespace mk::term
