#pragma once

#include "coring5/base/Types.hpp"

#include <algorithm>
#include <csignal>
#include <cstdlib>
#include <ctime>
#include <limits>
#include <string_view>
#include <unistd.h>

namespace Coring5 {

inline constexpr int kIoFailStopExit = 70;
inline constexpr std::chrono::milliseconds kIoRecoveryGrace{5000};

inline constexpr std::chrono::milliseconds kMaxDrainTimeout{
    std::numeric_limits<uint32_t>::max()};
inline constexpr auto kMaxWatchdogTimeout =
    kMaxDrainTimeout + kIoRecoveryGrace + std::chrono::seconds{1};
inline constexpr std::chrono::seconds kStartupTimeout{60};

[[nodiscard]] inline constexpr auto
drain_budget(std::chrono::milliseconds value) noexcept {
  return std::clamp(value, std::chrono::milliseconds::zero(), kMaxDrainTimeout);
}

// All callers use the bounded drain budget or a fixed recovery interval.
[[nodiscard]] inline TimePoint
io_deadline_after(TimePoint now, std::chrono::milliseconds delay) noexcept {
  const auto bounded =
      std::clamp(delay, std::chrono::milliseconds::zero(), kMaxWatchdogTimeout);
  static_assert(kMaxWatchdogTimeout <
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    Clock::duration::max()));
  const auto ticks = std::chrono::duration_cast<Clock::duration>(bounded);
  return now > TimePoint::max() - ticks ? TimePoint::max() : now + ticks;
}

// An independent Linux process deadline. SIGKILL cannot be blocked by the
// worker signal mask or delayed by a userspace lock or blocked stderr write.
class IoRecoveryDeadline {
public:
  IoRecoveryDeadline() = default;
  IoRecoveryDeadline(const IoRecoveryDeadline &) = delete;
  IoRecoveryDeadline &operator=(const IoRecoveryDeadline &) = delete;
  ~IoRecoveryDeadline() {
    if (created_) {
      (void)::timer_delete(timer_);
    }
  }

  void arm(std::chrono::milliseconds timeout) noexcept {
    if (!created_) {
      sigevent event{};
      event.sigev_notify = SIGEV_SIGNAL;
      event.sigev_signo = SIGKILL;
      if (::timer_create(CLOCK_MONOTONIC, &event, &timer_) != 0) {
        std::_Exit(kIoFailStopExit);
      }
      created_ = true;
    }
    // Zero it_value disarms a POSIX timer. Keep every arm request active.
    timeout =
        std::clamp(timeout, std::chrono::milliseconds{1}, kMaxWatchdogTimeout);
    constexpr auto max_seconds =
        std::chrono::duration_cast<std::chrono::seconds>(kMaxWatchdogTimeout)
            .count();
    static_assert(max_seconds <= std::numeric_limits<time_t>::max());
    const itimerspec spec{
        .it_interval = {},
        .it_value = {static_cast<time_t>(timeout.count() / 1000),
                     static_cast<long>(timeout.count() % 1000 * 1'000'000)}};
    if (::timer_settime(timer_, 0, &spec, nullptr) != 0) {
      std::_Exit(kIoFailStopExit);
    }
  }

private:
  timer_t timer_{};
  bool created_{false};
};

[[noreturn]] inline void io_fail_stop(std::string_view diagnostic) noexcept {
  IoRecoveryDeadline output_deadline;
  output_deadline.arm(std::chrono::milliseconds{250});
  sigset_t mask;
  ::sigemptyset(&mask);
  ::sigaddset(&mask, SIGPIPE);
  (void)::pthread_sigmask(SIG_BLOCK, &mask, nullptr);
  (void)::write(STDERR_FILENO, diagnostic.data(), diagnostic.size());
  std::_Exit(kIoFailStopExit);
}

} // namespace Coring5
