#pragma once
#include <unistd.h>
#include <utility>

namespace mk {

// Move-only RAII wrapper for POSIX file descriptors so error and early-return
// paths cannot leak descriptors into child processes or exhaust process limits.
class UniqueFd {
  int fd_ = -1;

public:
  constexpr UniqueFd() noexcept = default;
  explicit constexpr UniqueFd(int fd) noexcept : fd_(fd) {}
  ~UniqueFd() noexcept { reset(); }

  UniqueFd(const UniqueFd &) = delete;
  UniqueFd &operator=(const UniqueFd &) = delete;

  constexpr UniqueFd(UniqueFd &&other) noexcept
      : fd_(std::exchange(other.fd_, -1)) {}
  UniqueFd &operator=(UniqueFd &&other) noexcept {
    if (this != &other) {
      reset();
      fd_ = std::exchange(other.fd_, -1);
    }
    return *this;
  }

  constexpr int get() const noexcept { return fd_; }
  constexpr bool valid() const noexcept { return fd_ >= 0; }
  explicit constexpr operator bool() const noexcept { return valid(); }

  int release() noexcept { return std::exchange(fd_, -1); }

  void reset(int next = -1) noexcept {
    if (fd_ >= 0)
      ::close(fd_);
    fd_ = next;
  }
};

} // namespace mk
