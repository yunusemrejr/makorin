#pragma once
#include "runtime.hpp"
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace mk {

inline constexpr std::size_t kMaxDirectiveFiles = 128;
inline constexpr std::size_t kMaxDirectiveBytes = 131072;       // 128 KiB
inline constexpr std::size_t kMaxDirectiveInlineBytes = 524288; // 512 KiB
inline constexpr std::size_t kMaxDirectiveDirs = 32;

struct DirectiveFile {
  std::string display_name;
  std::string summary;
  std::string content;
  fs::path canonical_path;
  std::size_t bytes = 0;
  bool volatile_file = false;
};

struct DirectivesBundle {
  std::vector<DirectiveFile> active_files;
  std::vector<std::string> empty_files;
  std::vector<std::string> warnings;
  // The prompt can remain stable while a volatile body changes on disk.
  std::string fingerprint, content_fingerprint;
  fs::path default_dir;
  std::string mode = "index";
};

fs::path default_directives_dir();
std::string extract_directive_summary(std::string_view content,
                                      std::size_t max_chars = 200);
bool is_volatile_directive(std::string_view content) noexcept;
std::string directive_read_identity(const DirectiveFile &file);
std::string directive_index_digest(const DirectivesBundle &bundle);
Json directive_index_entries(const DirectivesBundle &bundle);
DirectivesBundle load_directives(const Json &config,
                                 bool refresh_computer = false,
                                 bool read_only = false);
std::optional<DirectiveFile> find_directive(const DirectivesBundle &bundle,
                                            std::string_view name);
std::string render_directives_prompt(const DirectivesBundle &bundle,
                                     std::string_view role = "main");
class Journal;
Json directive_index_delta(const Journal &log, const DirectivesBundle &bundle,
                           const std::string &agent = "main",
                           bool force = false);
bool directive_read_unchanged(const Journal &log, const DirectiveFile &file,
                              const std::string &agent = "main",
                              bool force = false);
Json directive_unchanged_ack(const DirectiveFile &file,
                             const std::string &digest);
std::string directive_agent(const std::string &role, const std::string &assignment);
std::string directive_followup(Journal &log, const DirectivesBundle &rules,
                               const std::string &role, const std::string &assignment,
                               bool compacted, Json &pending_state);
void validate_directives_for_request(const DirectivesBundle &bundle);
std::string reviewer_directives(const DirectivesBundle &bundle);
std::string render_directives_goal_reminder(const DirectivesBundle &bundle);
std::string format_directives_summary(const DirectivesBundle &bundle);

} // namespace mk
