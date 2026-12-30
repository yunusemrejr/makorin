// Opt-in transport smoke test. Never registered with CTest or run by CI.
#include "accounting.hpp"
#include "provider.hpp"
#include "state.hpp"
#include <cstdlib>
#include <iostream>

int main(int argc, char **argv) {
  using namespace mk;
  if (argc != 3 || std::string_view(argv[1]) != "--live") {
    std::cerr << "Usage: provider_smoke --live PROVIDER/MODEL\n";
    return 2;
  }
  try {
    auto config = configuration();
    const std::string model = argv[2];
    const bool decision = native_decision(model);
    const auto caps = capabilities(config, model);
    if (!decision && caps.at("chat") == false)
      throw std::invalid_argument("Choose a chat or decision model");
    validate_settings(config);
    config["max_output_tokens"] =
        std::min(128, config.value("max_output_tokens", 128));
    const char *prompt =
        decision
            ? "Look up the spelling of apple."
            : "Reply with exactly the word ORBIT. No other text, no tools.";
    const auto messages =
        Json::array({{{"role", "user"}, {"content", prompt}}});
    char dir[] = "/tmp/makorin-smoke-XXXXXX";
    if (!mkdtemp(dir))
      throw std::runtime_error("Cannot create smoke test directory");
    struct Scratch {
      fs::path path;
      ~Scratch() {
        std::error_code ec;
        fs::remove_all(path, ec);
      }
    } scratch{dir};
    Journal journal(dir, "", dir);
    Admission admission;
    auto ticket = admission.enter(
        config, journal, model,
        request_size(config, model, messages, Json::array(), "low"));
    auto result = complete(config, model, messages, Json::array(), "low");
    const auto text = result.at("text").get<std::string>();
    const bool ok = result.at("calls").empty() &&
                    (decision ? Json::parse(text).at("effort") == "low"
                              : trim(text) == "ORBIT");
    auto usage = result.at("usage");
    std::cout << (ok ? "PASS" : "Unexpected response") << "  "
              << safe(redact(model)) << "  input=" << usage["input"]
              << " output=" << usage["output"] << " cost=" << usage["cost"]
              << "\n";
    return ok ? 0 : 1;
  } catch (const ReceiptError &e) {
    std::cerr << safe(redact(e.what()))
              << "  cost=" << e.receipt.value("cost", Json(nullptr)) << "\n";
  } catch (const std::exception &e) {
    std::cerr << safe(redact(e.what())) << "\n";
  }
  return 1;
}
