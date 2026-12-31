#pragma once
#include <cstddef>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <nlohmann/json.hpp>
#include <string>
#include <string_view>
#include <vector>

namespace mk {

using Json = nlohmann::json;
namespace fs = std::filesystem;

// Converts a 1-based UTF-8 code-point column (clamped to line length) to a
// 0-based UTF-16 code-unit offset. Supplementary code points (U+10000..U+10FFFF)
// count as 2 UTF-16 code units; BMP code points count as 1.
[[nodiscard]] std::size_t utf8_col_to_utf16(std::string_view line_utf8,
                                            std::size_t col_1based) noexcept;

// Converts a 0-based UTF-16 code-unit offset back to a 1-based UTF-8
// code-point column (clamped to line length + 1). Offsets landing inside a
// surrogate pair snap to the start of that code point.
[[nodiscard]] std::size_t
utf16_col_to_utf8(std::string_view line_utf8,
                  std::size_t utf16_col_0based) noexcept;

struct LspServerConfig {
  std::string id;
  std::string command;
  std::vector<std::string> args;
  std::map<std::string, std::string> env;
  std::map<std::string, std::string> extension_to_language;
  int request_timeout_ms = 15000;
  int shutdown_timeout_ms = 3000;
  std::size_t max_message_bytes = 16 * 1024 * 1024;
};

struct LspRegistry {
  std::map<std::string, LspServerConfig> servers;
  std::map<std::string, std::string> ext_to_server;
};

// Parses optional config["lsp"]["servers"]. Returns an empty registry when
// absent or null. Throws std::invalid_argument on malformed entries or
// extension conflicts, leaving no partial state.
[[nodiscard]] LspRegistry parse_lsp_config(const Json &config);

// Thread-safe pool managing at most one stdio LSP process per
// (server_id, canonical_workspace). All queries serialize per pool instance.
class LspPool {
public:
  LspPool(const fs::path &workspace_root, const Json &config);
  ~LspPool() noexcept;

  LspPool(const LspPool &) = delete;
  LspPool &operator=(const LspPool &) = delete;
  LspPool(LspPool &&) = delete;
  LspPool &operator=(LspPool &&) = delete;

  // Parses the new config and shuts down existing instances before activating
  // the new registry.
  void reconfigure(const Json &config);

  // Supported ops: "definition", "references", "implementation", "hover",
  // "symbols". Performs read-before-spawn containment checks before starting
  // or looking up any server process.
  Json query(const std::string &op, const std::string &rel_path,
             int line_1based = 1, int column_1based = 1);

  [[nodiscard]] Json status() const;
  Json shutdown_all();

private:
  struct Instance;

  mutable std::mutex mutex_;
  fs::path workspace_root_;
  LspRegistry registry_;
  std::map<std::string, std::unique_ptr<Instance>> instances_;
};

} // namespace mk
