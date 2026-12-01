#pragma once

// Fixed-capacity pool of ONE concrete connection type (invariants I4, I7).
//
// The worker owns one ConnPool<T> per connection type (echo, l4, http1, http2,
// http3). Each slot is exactly sizeof(T), so a small connection type does not
// pay for the largest one, and every call below is resolved at compile time:
// the only runtime dispatch left on the data path is the `switch` on the pool id
// carried in the completion tag (see runtime/ConnPools.hpp).
//
// All lifecycle hooks of T are reached through `T::core` (io/ConnCore.hpp), which
// implements I2/I3 once for every type.

#include "coring5/io/ConnCore.hpp"
#include "coring5/mem/HandlePool.hpp"
#include <utility>

namespace Coring5 {

template <ConnectionType T> class ConnPool {
public:
  explicit ConnPool(uint32_t capacity) : pool_(capacity) {}

  // Creates, binds and starts a connection. On success `fd` has been moved into
  // the connection. Returns nullptr and leaves `fd` untouched when the pool is
  // full (the caller counts the rejection; `fd` closes with its owner).
  template <class... Args>
  [[nodiscard]] T *spawn(IoContext &ctx, FdOwner &fd, Args &&...args) {
    auto [h, conn] = pool_.template create<T>(std::move(fd));
    if (conn == nullptr) [[unlikely]] {
      return nullptr;
    }
    conn->core.bind(ConnRef{T::kPool, h});
    conn->start(ctx, std::forward<Args>(args)...);
    return conn;
  }

  // Completion for a connection of this pool. Returns false for a stale or
  // invalid handle (the caller bumps `stale_events`, which must stay 0).
  [[nodiscard]] bool on_cqe(IoContext &ctx, const Cqe &cqe,
                            IoBufferRing::Lease &lease) {
    T *c = pool_.get(cqe.tag.handle());
    if (c == nullptr || c->core.inflight() == 0 ||
        (cqe.tag.kind() == OpKind::Cancel && cqe.more())) [[unlikely]] {
      return false;
    }
    if (c->core.begin_cqe(cqe)) {
      c->on_cqe(ctx, cqe, lease);
    }
    c->core.end_cqe(ctx);
    return true;
  }

  // The exchange pool delivered an exchange whose ingress is connection `h`.
  // False for a stale handle (the worker then detaches the ingress side).
  // Types without an on_exchange() hook ignore it.
  [[nodiscard]] bool on_exchange(IoContext &ctx, Handle h) {
    T *c = pool_.get(h);
    if (c == nullptr) [[unlikely]] {
      return false;
    }
    if constexpr (requires { c->on_exchange(ctx); }) {
      c->on_exchange(ctx);
    }
    return true;
  }

  [[nodiscard]] bool on_timer(IoContext &ctx, Handle h, DeadlineKind kind) {
    T *c = pool_.get(h);
    if (c == nullptr) [[unlikely]] {
      return false;
    }
    if (!c->core.closing()) {
      c->on_timer(ctx, kind);
    }
    return true;
  }

  void begin_drain_all(IoContext &ctx) {
    pool_.for_each([&](Handle, T &c) {
      if (c.core.begin_drain()) {
        c.on_drain(ctx);
      }
    });
  }

  void close_all(IoContext &ctx, Errc why) {
    pool_.for_each([&](Handle, T &c) { c.core.close(ctx, why); });
  }

  // Only the worker, at a safe point, for connections that reached Closed.
  bool destroy(Handle h) noexcept { return pool_.destroy(h); }

  [[nodiscard]] T *get(Handle h) noexcept { return pool_.get(h); }

  // Cold diagnostic. The caller caps the total number of inspected slots.
  [[nodiscard]] uint32_t inflight_ops() {
    uint32_t total = 0;
    pool_.for_each([&](Handle, T &c) { total += c.core.inflight(); });
    return total;
  }

  [[nodiscard]] uint32_t live() const noexcept { return pool_.live(); }
  [[nodiscard]] uint32_t capacity() const noexcept { return pool_.capacity(); }

private:
  HandlePool<T> pool_;
};

} // namespace Coring5
