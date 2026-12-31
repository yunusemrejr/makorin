#pragma once
#include <csignal>
#include <filesystem>
#include <mutex>
#include <nlohmann/json.hpp>
#include <stop_token>
#include <string>
#include <vector>

namespace mk {
using Json = nlohmann::json;
namespace fs = std::filesystem;
extern volatile sig_atomic_t interrupted, stopping;
struct Result {
  int code;
  std::string out, err;
  enum End { exited, cancelled, timed_out } end = exited;
  size_t out_elided = 0, err_elided = 0;
};
struct RunMonitor {
  std::stop_source stop;
  std::mutex lock;
  std::string tail;
};
enum class CaptureMode { head, head_tail };
// An initial absolute directory sets the child's cwd and is removed from argv.
// Capture at most limit bytes per stream. head_tail preserves both ends on
// UTF-8 boundaries within limit for human/agent shell logs while keeping head
// raw for structured/NUL-delimited tools. Timeout and cancel return 124 / 130.
Result run(const std::vector<std::string> &argv, const std::string &input,
           int timeout_seconds, size_t limit, std::string until = {},
           RunMonitor *monitor = nullptr,
           CaptureMode capture = CaptureMode::head);
void record_embedding(const Json &usage);
std::string env(const std::string &key, std::string fallback = {});
std::string trim(std::string s);
bool valid_utf8(const std::string &s);
std::string safe(std::string s);
std::string redact(std::string s);
std::string read_file(const fs::path &file, size_t limit = 1048576);
std::string random_id(size_t bytes = 12);
void private_dir(const fs::path &p);
// Default to exclusive creation. A directory sync error can follow a successful
// rename, so check the destination before retrying a failed save.
void save(const fs::path &p, const std::string &data, bool replace = false);
long long now();
} // namespace mk
