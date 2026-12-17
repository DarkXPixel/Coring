#pragma once

#include "coring5/base/Capacity.hpp"
#include "coring5/io/ConnCore.hpp"
#include "coring5/mem/Region.hpp"
#include "coring5/tls/OpenSsl.hpp"

#include <bit>
#include <memory>
#include <optional>
#include <utility>

namespace Coring5 {

// Borrowed for one pump call. Receive spans are valid only during delivery,
// and outbound bytes are copied before their staging is acknowledged.
class TlsPlaintext {
public:
  struct CloseRequest {
    Errc reason;
    bool abort; // skip TLS shutdown on application failure
  };

  // A stopped receiver can discard bytes to settle a pending TLS read retry.
  [[nodiscard]] virtual bool receiving() const noexcept = 0;
  // Return zero when receive is blocked or stopped.
  [[nodiscard]] virtual uint32_t receive_credit() noexcept = 0;
  virtual void on_plaintext(std::span<const std::byte> bytes) noexcept = 0;
  [[nodiscard]] virtual std::span<const std::byte> pending_send() noexcept = 0;
  struct WriteBudget {
    Millis interval;
    TimePoint expires;
  };
  [[nodiscard]] virtual WriteBudget
  write_budget(TimePoint now) const noexcept = 0;
  virtual void on_staged(uint32_t bytes) noexcept = 0;
  // For graceful close, report a request once all output has been staged.
  [[nodiscard]] virtual std::optional<CloseRequest>
  close_request() const noexcept = 0;
  // End plaintext delivery on close_notify and report the reason to record.
  virtual Errc on_peer_close() noexcept = 0;

protected:
  ~TlsPlaintext() = default;
};

class TlsTransportPool;

// Worker-local TCP TLS adapter. Backend calls run from the ready drain.
// The containing connection owns the OpTags and fd and retains the lease
// through counted reap.
class TlsTransport {
public:
  struct Reap {
    void operator()(TlsTransport *transport) const noexcept;
  };

  TlsTransport(TlsTransportPool &pool, uint32_t index, ConnRef owner,
               std::shared_ptr<const OpenSslCertificateSet> certificates,
               OpenSslTicketBinding tickets, std::span<std::byte> ingress,
               std::span<std::byte> egress, std::span<std::byte> write,
               std::span<std::byte> send) noexcept;

  void start(IoContext &ctx, ConnCore &core);
  void wake() noexcept;
  void complete(IoContext &ctx, ConnCore &core, const Cqe &cqe,
                IoBufferRing::Lease &lease);
  // True if plaintext was delivered or staged and the caller needs a turn.
  [[nodiscard]] bool pump(IoContext &ctx, ConnCore &core,
                          TlsPlaintext &application);
  [[nodiscard]] bool on_timer(IoContext &ctx, ConnCore &core,
                              DeadlineKind kind);
  [[nodiscard]] bool handshaking() const noexcept {
    return session_.state() == TlsState::Handshaking;
  }
  [[nodiscard]] bool serving_plaintext() const noexcept {
    return !close_reason_ && session_.state() == TlsState::Established;
  }
  // The adapter multiplexes this absolute wait with its application timer.
  [[nodiscard]] std::optional<TimePoint> write_deadline() const noexcept {
    if (deadline_ == DeadlineKind::TlsWriteStall) {
      return write_.expires;
    }
    return std::nullopt;
  }
  static void reject(IoContext &ctx, ConnCore &core, Errc why);

private:
  friend class TlsTransportPool;

  void drive_handshake(IoContext &ctx, ConnCore &core);
  void drive_shutdown(IoContext &ctx, ConnCore &core);
  bool drive_plaintext(IoContext &ctx, ConnCore &core,
                       TlsPlaintext &application);
  void peer_closed(IoContext &ctx, ConnCore &core, TlsPlaintext &application);
  void begin_shutdown(IoContext &ctx, ConnCore &core, Errc why);
  void fail(IoContext &ctx, ConnCore &core, Errc why);
  void receive(IoContext &ctx, ConnCore &core);
  void send(IoContext &ctx, ConnCore &core);
  void update_write_deadline(TimePoint now, bool sent);

  [[nodiscard]] bool wire_pending() const noexcept {
    return session_.pending_ciphertext() != 0 || !send_.pending().empty();
  }

  TlsTransportPool &pool_;
  const uint32_t index_;
  const ConnRef owner_;
  // Pin on accept, then transfer to the backend before SSL_new. The backend
  // releases the pin after SSL_free. The control side owns the final reference.
  std::shared_ptr<const OpenSslCertificateSet> certificates_;
  OpenSslTicketBinding tickets_;
  OpenSslBackend backend_;
  TlsSession session_;
  TlsSendBuffer send_;
  std::optional<Errc> close_reason_;
  std::optional<TimePoint> retire_deadline_;
  TlsPlaintext::WriteBudget write_{};
  DeadlineKind deadline_{DeadlineKind::Idle};
  TlsProgress wait_{TlsProgress::Complete}; // handshake, staged write, shutdown
  TlsProgress read_wait_{TlsProgress::Complete};
  bool recv_inflight_{false};
  bool send_inflight_{false};
  bool tcp_eof_{false};
};

using TlsTransportLease = std::unique_ptr<TlsTransport, TlsTransport::Reap>;

// Each bit is a slot with no SQEs of its own. The TLS lease is returned only
// when the owning connection is reaped. A worker drives each ready slot at most
// once per loop, including slots woken by fragmented I/O or by the engine.
class TlsTransportPool {
public:
  static constexpr uint32_t kMaxSlots = kMaxTlsSlots;

  [[nodiscard]] Result<> init(uint32_t capacity, uint32_t max_receive,
                              const OpenSslTicketState *tickets = nullptr);
  [[nodiscard]] Result<TlsTransportLease>
  claim(ConnRef owner,
        std::shared_ptr<const OpenSslCertificateSet> certificates,
        ListenerId listener = {});

  void retire(TimePoint deadline) noexcept;
  template <class F> void expire_retired(TimePoint now, F &&close) {
    if (!next_retirement_ || now < *next_retirement_) {
      return;
    }
    next_retirement_.reset();
    for (uint32_t index = 0; index < capacity_; ++index) {
      auto &slot = slots_[index];
      if (!slot || !slot->retire_deadline_) {
        continue;
      }
      const auto deadline = *slot->retire_deadline_;
      if (now >= deadline) {
        slot->retire_deadline_.reset();
        close(slot->owner_);
      } else if (!next_retirement_ || deadline < *next_retirement_) {
        next_retirement_ = deadline;
      }
    }
  }

  [[nodiscard]] bool has_ready() const noexcept { return ready_ != 0; }
  [[nodiscard]] uint32_t capacity() const noexcept { return capacity_; }
  [[nodiscard]] std::size_t wire_bytes() const noexcept {
    return bytes_.size();
  }
  [[nodiscard]] uint32_t live() const noexcept {
    return capacity_ - static_cast<uint32_t>(std::popcount(free_));
  }
  template <class F> void drain(F &&deliver) {
    auto ready = std::exchange(ready_, 0);
    while (ready != 0) {
      const auto index = static_cast<uint32_t>(std::countr_zero(ready));
      ready &= ready - 1;
      deliver(slots_[index]->owner_);
    }
  }

private:
  friend class TlsTransport;

  void release(uint32_t index) noexcept;

  Region bytes_;
  std::unique_ptr<std::optional<TlsTransport>[]> slots_;
  std::span<std::byte> plaintext_; // one synchronous read scratch per worker
  std::size_t ingress_bytes_{0};
  uint32_t capacity_{0};
  uint64_t free_{0};
  uint64_t ready_{0};
  const OpenSslTicketState *tickets_{nullptr};
  std::optional<TimePoint> next_retirement_;
};

} // namespace Coring5
