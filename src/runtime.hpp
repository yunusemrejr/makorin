#pragma once
#include <csignal>
#include <filesystem>
#include <nlohmann/json.hpp>
#include <string>
#include <vector>

namespace mk {
using Json = nlohmann::json;
namespace fs = std::filesystem;
extern volatile sig_atomic_t interrupted, stopping;
struct Result {
  int code;
  std::string out, err;
};
Result run(const std::vector<std::string> &argv, const std::string &input,
           int timeout_seconds, size_t limit, std::string until = {});
void record_embedding(const Json &usage);
std::string env(const std::string &key, std::string fallback = {});
std::string trim(std::string s);
bool valid_utf8(const std::string &s);
std::string safe(std::string s);
std::string redact(std::string s);
std::string read_file(const fs::path &file, size_t limit = 1048576);
std::string random_id(size_t bytes = 12);
void private_dir(const fs::path &p);
void save(const fs::path &p, const std::string &data, bool replace = false);
long long now();
} // namespace mk
