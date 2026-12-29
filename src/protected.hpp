#pragma once
#include <algorithm>
#include <cctype>
#include <filesystem>
#include <string>
namespace mk {
inline bool protected_component(std::string n) {
  std::transform(n.begin(), n.end(), n.begin(), [](unsigned char c) {
    return static_cast<char>(std::tolower(c));
  });
  return n == ".git" || n == ".ssh" || n == ".gnupg" || n == ".aws" ||
         n == ".kube" || n == ".codex" || n == ".gemini" || n == ".pi" ||
         n == ".ogpi" || n == ".config" || n == ".npmrc" || n == ".pypirc" ||
         n == ".netrc" || n == "auth.json" || n == "credentials" ||
         n == "secrets" || n == "secret" || n == "id_rsa" ||
         n == "id_ed25519" || n == "service-account.json" || n == ".env" ||
         n.rfind(".env.", 0) == 0 || n.ends_with(".pem") ||
         n.ends_with(".key") || n.ends_with(".p12") || n.ends_with(".pfx") ||
         n.find("credential") != std::string::npos ||
         n.find("secret") != std::string::npos;
}
inline bool protected_path(const std::filesystem::path &p) {
  std::string previous;
  for (const auto &part : p) {
    auto current = part.string();
    std::transform(
        current.begin(), current.end(), current.begin(),
        [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (protected_component(current) ||
        (previous == ".local" && current == "state"))
      return true;
    previous = current;
  }
  return false;
}
} // namespace mk
