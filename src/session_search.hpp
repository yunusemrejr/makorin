#pragma once
#include "raii.hpp"
#include "state.hpp"
#include <cstddef>
#include <string>
#include <string_view>

namespace mk {

// Splits on ASCII whitespace/control bytes, removes quotes and NULs, wraps each
// token in double quotes, and joins with spaces to prevent FTS5 injection.
[[nodiscard]] std::string sanitize_fts5_query(std::string_view raw);

class SessionSearchIndex {
  fs::path state_dir_;
  SqliteDb db_;
  void open_index(const fs::path &db_path);

public:
  explicit SessionSearchIndex(const fs::path &state_dir);

  // Incrementally indexes new/updated session journals and removes deleted ones.
  Json sync();

  // Syncs the index, then runs a weighted BM25 search with optional filters.
  Json search(std::string_view query, std::size_t limit = 8,
              std::string_view session_filter = {},
              std::string_view role_filter = {});
};

} // namespace mk
