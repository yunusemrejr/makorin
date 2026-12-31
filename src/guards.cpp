#include "guards.hpp"
#include "state.hpp"
#include <algorithm>
#include <deque>
#include <limits>
#include <unordered_map>
#include <utility>
#include <vector>

namespace mk {
namespace {

void append_canonical_json(const Json &value, std::string &out) {
  if (value.is_object()) {
    std::vector<std::pair<std::string_view, const Json *>> items;
    items.reserve(value.size());
    for (auto it = value.begin(); it != value.end(); ++it)
      items.emplace_back(it.key(), &it.value());
    std::sort(items.begin(), items.end(),
              [](const auto &a, const auto &b) { return a.first < b.first; });
    out.push_back('{');
    for (std::size_t i = 0; i < items.size(); ++i) {
      if (i > 0)
        out.push_back(',');
      // Reuse mk::dump() so escaping and invalid-UTF-8 replacement match repo
      // policy.
      out.append(dump(Json(std::string(items[i].first))));
      out.push_back(':');
      append_canonical_json(*items[i].second, out);
    }
    out.push_back('}');
  } else if (value.is_array()) {
    out.push_back('[');
    for (std::size_t i = 0; i < value.size(); ++i) {
      if (i > 0)
        out.push_back(',');
      append_canonical_json(value[i], out);
    }
    out.push_back(']');
  } else {
    out.append(dump(value));
  }
}

std::string_view role_of(const Json &msg) noexcept {
  if (!msg.is_object())
    return {};
  const auto it = msg.find("role");
  if (it == msg.end() || !it->is_string())
    return {};
  return it->get_ref<const std::string &>();
}

template <typename Fn> void for_each_tool_call_id(const Json &msg, Fn &&fn) {
  const auto it = msg.find("tool_calls");
  if (it == msg.end() || !it->is_array())
    return;
  for (const auto &tc : *it) {
    if (!tc.is_object())
      continue;
    const auto id_it = tc.find("id");
    if (id_it != tc.end() && id_it->is_string()) {
      const std::string &id = id_it->get_ref<const std::string &>();
      if (!id.empty())
        fn(id);
    }
  }
}

std::string_view tool_call_id_of(const Json &msg) noexcept {
  const auto it = msg.find("tool_call_id");
  if (it == msg.end() || !it->is_string())
    return {};
  return it->get_ref<const std::string &>();
}

std::size_t saturating_add(std::size_t a, std::size_t b) noexcept {
  const std::size_t max_v = std::numeric_limits<std::size_t>::max();
  return a > max_v - b ? max_v : a + b;
}

} // namespace

std::string canonical_json(const Json &value) {
  std::string out;
  append_canonical_json(value, out);
  return out;
}

std::vector<std::size_t> balanced_cut_points(const Json &messages) {
  if (!messages.is_array())
    return {0};

  const std::size_t n = messages.size();
  std::vector<std::size_t> cuts;
  cuts.reserve(n);

  // Track multiplicity per ID so duplicate tool call IDs balance accurately.
  std::unordered_map<std::string, std::size_t> open_counts;
  std::size_t open_total = 0;

  for (std::size_t i = 1; i < n; ++i) {
    if (open_total == 0)
      cuts.push_back(i);

    const Json &msg = messages[i];
    const std::string_view role = role_of(msg);
    if (role == "assistant") {
      for_each_tool_call_id(msg, [&](const std::string &id) {
        ++open_counts[id];
        ++open_total;
      });
    } else if (role == "tool") {
      const std::string_view id = tool_call_id_of(msg);
      if (!id.empty()) {
        const auto it = open_counts.find(std::string(id));
        if (it != open_counts.end()) {
          if (--it->second == 0)
            open_counts.erase(it);
          --open_total;
        }
      }
    }
  }

  cuts.push_back(n);
  return cuts;
}

std::size_t select_balanced_tail(const Json &messages, std::size_t max_bytes) {
  if (!messages.is_array())
    return 0;

  const std::size_t n = messages.size();
  if (n <= 1)
    return n;

  // Compact JSON array size is exact: '[' + sum(dump(msg).size()) + commas + ']'.
  std::vector<std::size_t> suffix_bytes(n + 1, 0);
  for (std::size_t i = n; i-- > 1;) {
    suffix_bytes[i] = saturating_add(suffix_bytes[i + 1], dump(messages[i]).size());
  }

  const auto cuts = balanced_cut_points(messages);
  std::optional<std::size_t> last_non_empty;

  for (const std::size_t cut : cuts) {
    if (cut < 1 || cut >= n)
      continue;
    last_non_empty = cut;
    const std::size_t commas = n - 1 - cut;
    const std::size_t tail_bytes =
        saturating_add(saturating_add(2, commas), suffix_bytes[cut]);
    if (tail_bytes <= max_bytes)
      return cut;
  }

  return last_non_empty.value_or(n);
}

Json close_dangling_tool_calls(const Json &messages, std::string_view reason) {
  if (!messages.is_array())
    return messages;

  const std::size_t n = messages.size();
  std::vector<std::string> order;
  std::vector<bool> closed;
  std::vector<std::pair<std::size_t, std::size_t>> declared(n, {0, 0});
  std::unordered_map<std::string, std::deque<std::size_t>> pending;

  for (std::size_t i = 0; i < n; ++i) {
    const auto &msg = messages[i];
    const std::string_view role = role_of(msg);
    if (role == "assistant") {
      const std::size_t start = order.size();
      for_each_tool_call_id(msg, [&](const std::string &id) {
        const std::size_t idx = order.size();
        order.push_back(id);
        closed.push_back(false);
        pending[id].push_back(idx);
      });
      declared[i] = {start, order.size() - start};
    } else if (role == "tool") {
      const std::string_view id = tool_call_id_of(msg);
      if (!id.empty()) {
        const auto it = pending.find(std::string(id));
        if (it != pending.end()) {
          // FIFO close preserves exact declaration order for remaining calls.
          closed[it->second.front()] = true;
          it->second.pop_front();
          if (it->second.empty())
            pending.erase(it);
        }
      }
    }
  }

  Json out = Json::array();
  const std::string reason_str(reason);
  for (std::size_t i = 0; i < n;) {
    const auto &msg = messages[i];
    out.push_back(msg);
    const auto [start, count] = declared[i];
    if (count > 0) {
      std::size_t j = i + 1;
      while (j < n && role_of(messages[j]) == "tool") {
        out.push_back(messages[j]);
        ++j;
      }
      for (std::size_t idx = start; idx < start + count; ++idx) {
        if (!closed[idx]) {
          out.push_back(Json{{"role", "tool"},
                             {"tool_call_id", order[idx]},
                             {"content", reason_str}});
        }
      }
      i = j;
      continue;
    }
    ++i;
  }
  return out;
}

RepeatToolGuard::RepeatToolGuard(std::array<std::size_t, 3> thresholds) noexcept
    : thresholds_(thresholds) {}

void RepeatToolGuard::reset() noexcept {
  last_tool_.clear();
  last_args_canonical_.clear();
  streak_ = 0;
}

std::optional<std::string> RepeatToolGuard::observe(std::string_view tool,
                                                    const Json &args,
                                                    bool succeeded) {
  std::string canon = canonical_json(args);
  const bool same =
      (streak_ > 0 && tool == last_tool_ && canon == last_args_canonical_);

  if (same) {
    ++streak_;
  } else if (streak_ == 0 || !succeeded) {
    last_tool_.assign(tool);
    last_args_canonical_ = std::move(canon);
    streak_ = 1;
  } else {
    // A different successful call indicates progress and clears the streak.
    reset();
    return std::nullopt;
  }

  const std::size_t t0 = thresholds_[0];
  const std::size_t t1 = thresholds_[1];
  const std::size_t t2 = thresholds_[2];

  if (t2 > 0 && streak_ >= t2 && (streak_ == t2 || streak_ % t2 == 0)) {
    return "Repeated call limit reached: '" + std::string(tool) +
           "' was called with identical arguments " + std::to_string(streak_) +
           " times in a row. Stop retrying this call; switch strategy or "
           "explain the blocker plainly.";
  }
  if (t1 > 0 && streak_ == t1) {
    return "Escalated repeat warning: '" + std::string(tool) +
           "' was called with identical arguments " + std::to_string(streak_) +
           " times in a row. Change strategy or report the blocker instead of "
           "repeating it.";
  }
  if (t0 > 0 && streak_ == t0) {
    return "Advisory: '" + std::string(tool) +
           "' has been called with identical arguments " +
           std::to_string(streak_) +
           " times in a row. Verify whether progress is being made or adjust "
           "your approach.";
  }
  return std::nullopt;
}

namespace {
constexpr std::size_t kMaxRegexQuantifiers = 16;
constexpr std::size_t kMaxRegexGroupDepth = 8;
constexpr std::size_t kMaxBoundedQuantifier = 16;
constexpr std::size_t kMaxNestedQuantProduct = 64;

struct BraceQuant {
  bool valid = false;
  bool repeating = false;
  bool unbounded = false;
  std::size_t max_val = 0;
  std::size_t end = 0;
};

BraceQuant parse_brace_quantifier(std::string_view p, std::size_t start) {
  BraceQuant out;
  std::size_t i = start + 1;
  if (i >= p.size() || p[i] < '0' || p[i] > '9')
    return out;
  std::size_t min_val = 0;
  while (i < p.size() && p[i] >= '0' && p[i] <= '9') {
    min_val = min_val < 1000
                  ? min_val * 10 + static_cast<std::size_t>(p[i] - '0')
                  : 1000;
    ++i;
  }
  if (i < p.size() && p[i] == '}') {
    out.valid = true;
    out.repeating = min_val > 1;
    out.unbounded = min_val > kMaxBoundedQuantifier;
    out.max_val = min_val;
    out.end = i;
    return out;
  }
  if (i >= p.size() || p[i] != ',')
    return out;
  ++i;
  if (i < p.size() && p[i] == '}') {
    out.valid = true;
    out.repeating = true;
    out.unbounded = true;
    out.end = i;
    return out;
  }
  if (i >= p.size() || p[i] < '0' || p[i] > '9')
    return out;
  std::size_t max_val = 0;
  while (i < p.size() && p[i] >= '0' && p[i] <= '9') {
    max_val = max_val < 1000
                  ? max_val * 10 + static_cast<std::size_t>(p[i] - '0')
                  : 1000;
    ++i;
  }
  if (i < p.size() && p[i] == '}') {
    out.valid = true;
    out.repeating = max_val > 1;
    out.unbounded = max_val > kMaxBoundedQuantifier;
    out.max_val = max_val;
    out.end = i;
  }
  return out;
}
} // namespace

std::string check_safe_regex(std::string_view p) {
  struct GroupFrame {
    bool has_quant = false;
    bool has_unbounded_quant = false;
    std::size_t max_quant_bound = 1;
    bool has_alt = false;
  };
  std::vector<GroupFrame> stack;
  stack.push_back({});
  std::size_t quantifiers = 0;
  bool in_class = false;
  bool class_start = false;

  for (std::size_t i = 0; i < p.size(); ++i) {
    const char c = p[i];
    if (c == '\\') {
      if (i + 1 < p.size()) {
        const char next = p[i + 1];
        if (!in_class && next >= '1' && next <= '9')
          return "backreferences are not allowed in regex patterns";
        ++i;
      }
      class_start = false;
      continue;
    }
    if (in_class) {
      if (c == ']' && !class_start)
        in_class = false;
      class_start = false;
      continue;
    }
    if (c == '[') {
      in_class = true;
      class_start = true;
      if (i + 1 < p.size() && p[i + 1] == '^')
        ++i;
      continue;
    }
    if (c == '(') {
      if (stack.size() > kMaxRegexGroupDepth)
        return "regex group nesting exceeds maximum depth";
      stack.push_back({});
      if (i + 1 < p.size() && p[i + 1] == '?') {
        if (i + 2 < p.size() &&
            (p[i + 2] == ':' || p[i + 2] == '=' || p[i + 2] == '!')) {
          i += 2;
        }
      }
      continue;
    }
    if (c == ')') {
      if (stack.size() > 1) {
        const GroupFrame finished = stack.back();
        stack.pop_back();
        bool has_outer_quant = false;
        bool outer_repeating = false;
        bool outer_unbounded = false;
        std::size_t outer_max = 1;
        if (i + 1 < p.size()) {
          const char next = p[i + 1];
          if (next == '+' || next == '*') {
            has_outer_quant = true;
            outer_repeating = true;
            outer_unbounded = true;
            ++i;
          } else if (next == '?') {
            has_outer_quant = true;
            ++i;
          } else if (next == '{') {
            const BraceQuant bq = parse_brace_quantifier(p, i + 1);
            if (bq.valid) {
              has_outer_quant = true;
              outer_repeating = bq.repeating;
              outer_unbounded = bq.unbounded;
              outer_max = bq.max_val;
              i = bq.end;
            }
          }
        }
        if (has_outer_quant) {
          if (++quantifiers > kMaxRegexQuantifiers)
            return "regex exceeds maximum of 16 quantifiers";
          if (i + 1 < p.size() && p[i + 1] == '?')
            ++i;
          if (outer_unbounded && finished.has_quant)
            return "nested quantifiers are not allowed";
          if (outer_repeating && finished.has_unbounded_quant)
            return "nested quantifiers are not allowed";
          if (outer_repeating && finished.has_quant) {
            if (outer_max > 0 &&
                finished.max_quant_bound > kMaxNestedQuantProduct / outer_max)
              return "nested quantifiers are not allowed";
            stack.back().max_quant_bound = std::max(
                stack.back().max_quant_bound,
                finished.max_quant_bound * outer_max);
          } else {
            stack.back().max_quant_bound = std::max(
                stack.back().max_quant_bound, finished.max_quant_bound);
          }
          if (outer_repeating && finished.has_alt)
            return "repeated alternation groups are not allowed";
          stack.back().has_quant = true;
          if (outer_unbounded || finished.has_unbounded_quant)
            stack.back().has_unbounded_quant = true;
        } else if (finished.has_quant) {
          stack.back().has_quant = true;
          if (finished.has_unbounded_quant)
            stack.back().has_unbounded_quant = true;
          stack.back().max_quant_bound = std::max(
              stack.back().max_quant_bound, finished.max_quant_bound);
        }
        if (finished.has_alt)
          stack.back().has_alt = true;
      }
      continue;
    }
    if (c == '|') {
      stack.back().has_alt = true;
      continue;
    }
    bool is_quant = false;
    bool quant_unbounded = false;
    std::size_t quant_max = 1;
    if (c == '+' || c == '*') {
      is_quant = true;
      quant_unbounded = true;
    } else if (c == '?') {
      is_quant = true;
    } else if (c == '{') {
      const BraceQuant bq = parse_brace_quantifier(p, i);
      if (bq.valid) {
        is_quant = true;
        quant_unbounded = bq.unbounded;
        quant_max = bq.max_val;
        i = bq.end;
      }
    }
    if (is_quant) {
      if (++quantifiers > kMaxRegexQuantifiers)
        return "regex exceeds maximum of 16 quantifiers";
      stack.back().has_quant = true;
      if (quant_unbounded)
        stack.back().has_unbounded_quant = true;
      else if (quant_max > stack.back().max_quant_bound)
        stack.back().max_quant_bound = quant_max;
      if (i + 1 < p.size() && p[i + 1] == '?')
        ++i;
    }
  }
  return {};
}

} // namespace mk
