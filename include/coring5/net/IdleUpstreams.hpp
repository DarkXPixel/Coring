#pragma once

#include "coring5/io/FdOwner.hpp"
#include "coring5/upstream/UpstreamPool.hpp"

#include <array>

namespace Coring5 {

// Worker-local HTTP/1 sockets. Idle fds own no SQEs and hold no backend lease.
class IdleUpstreams {
public:
  static constexpr std::size_t kCapacity = 64;
  [[nodiscard]] FdOwner take(BackendRef backend, TimePoint now) noexcept;
  void park(BackendRef backend, TimePoint expires, FdOwner fd) noexcept;
  void expire(const UpstreamPool &pool, TimePoint now) noexcept;
  void stop() noexcept;
  [[nodiscard]] uint32_t live() const noexcept { return live_; }
  static constexpr std::size_t kPerBackend = 4;

private:
  struct Entry {
    BackendRef backend;
    TimePoint expires;
    FdOwner fd;
  };

  uint32_t live_{};
  std::array<Entry, kCapacity> entries_{};
  bool running_{true};
};

} // namespace Coring5
