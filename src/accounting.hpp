#pragma once
#include "state.hpp"
#include <condition_variable>

namespace mk {
void validate_settings(const Json &config);
Json receipt(const Json &config, const std::string &model, Json usage,
             bool embedding = false);

// All roles share one pool of in-flight reservations. Keep the ticket alive
// through the usage or unpriced-request journal event. Releasing it sooner
// lets a waiting worker spend the same budget before the receipt is visible.
class Admission {
  std::mutex mutex;
  std::condition_variable changed;
  double reserved = 0;
  int active = 0;
  bool exclusive = false;

public:
  class Ticket {
    Admission &owner;
    double amount;

  public:
    Ticket(Admission &owner, double amount) : owner(owner), amount(amount) {}
    double reservation() const { return amount; }
    Ticket(const Ticket &) = delete;
    ~Ticket();
  };
  Ticket enter(const Json &config, Journal &log, const std::string &model,
               size_t bytes, bool embedding = false);
};
} // namespace mk
