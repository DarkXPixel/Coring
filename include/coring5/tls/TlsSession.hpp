#pragma once

#include "coring5/base/Result.hpp"
#include "coring5/tls/TlsBuffers.hpp"

#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

namespace Coring5 {

enum class TlsState : uint8_t {
  Handshaking,
  Established,
  Closing,
  Closed,
  Failed
};
enum class TlsProgress : uint8_t {
  Complete,
  WantRead,
  WantWrite,
  PeerClosed,
  Continue // shutdown sent the local alert and can now process peer input
};

struct TlsStep {
  TlsProgress progress{TlsProgress::Complete};
  std::size_t bytes{0}; // plaintext transferred on Complete
};

// One backend instance per slot. Use bounded storage and borrow the read span
// and the BIO queues only during the call. A retryable write can reference the
// pending slot-owned span until the write completes or fails. Retryable calls
// report zero plaintext progress. Report a clean peer alert as PeerClosed and
// exhausted input without that alert as a TLS error.
class TlsBackend {
public:
  virtual ~TlsBackend() = default;
  [[nodiscard]] virtual Result<TlsStep>
  handshake(TlsBioBuffers &bio) noexcept = 0;
  [[nodiscard]] virtual Result<TlsStep>
  read(TlsBioBuffers &bio, std::span<std::byte> out) noexcept = 0;
  [[nodiscard]] virtual Result<TlsStep>
  write(TlsBioBuffers &bio, std::span<const std::byte> in) noexcept = 0;
  // Complete once both close alerts have been processed. The caller may
  // still need to drain the outgoing alert from the ciphertext queue.
  [[nodiscard]] virtual Result<TlsStep>
  shutdown(TlsBioBuffers &bio) noexcept = 0;
  [[nodiscard]] virtual std::string_view alpn() const noexcept = 0;
  [[nodiscard]] virtual std::string_view sni() const noexcept = 0;
};

// Worker-local, sans-I/O session. The backend outlives the session. The three
// disjoint, nonempty storage spans stay valid through backend teardown. Each
// call drives at most one backend step.
class TlsSession {
public:
  TlsSession(TlsBackend &backend, std::span<std::byte> ingress,
             std::span<std::byte> egress, std::span<std::byte> write) noexcept;
  TlsSession(const TlsSession &) = delete;
  TlsSession &operator=(const TlsSession &) = delete;
  ~TlsSession();

  [[nodiscard]] TlsState state() const noexcept { return state_; }
  // One outstanding receive. Reserve before submission, then commit the CQE's
  // bytes or release the reservation on failure. Release the lease after copy.
  [[nodiscard]] std::size_t receive_credit() const noexcept;
  [[nodiscard]] bool reserve_receive(std::size_t max_bytes) noexcept;
  [[nodiscard]] Result<std::size_t>
  complete_receive(std::span<const std::byte> in) noexcept;
  void release_receive() noexcept { reserved_ = 0; }
  // Direct input for callers without an outstanding receive reservation.
  [[nodiscard]] std::size_t
  feed_ciphertext(std::span<const std::byte> in) noexcept;
  [[nodiscard]] Result<> notify_eof() noexcept;

  [[nodiscard]] std::size_t pending_ciphertext() const noexcept;
  [[nodiscard]] std::size_t take_ciphertext(std::span<std::byte> out) noexcept;

  [[nodiscard]] Result<TlsStep> handshake() noexcept;
  // Caller supplies only as much storage as the application can receive.
  // Flush any staged write first. After WantWrite, drain ciphertext and retry
  // the read before staging a write or starting shutdown.
  [[nodiscard]] Result<TlsStep>
  read_plaintext(std::span<std::byte> out) noexcept;
  // Stage a prefix. Retain its exact address and length across retry results.
  [[nodiscard]] std::size_t
  write_plaintext(std::span<const std::byte> in) noexcept;
  [[nodiscard]] bool write_pending() const noexcept {
    return !write_pending_.empty();
  }
  [[nodiscard]] Result<TlsStep> flush_plaintext() noexcept;
  [[nodiscard]] Result<TlsStep> shutdown() noexcept;
  // Backend-owned views, valid through the backend's session lifetime.
  [[nodiscard]] std::string_view alpn() const noexcept {
    return backend_.alpn();
  }
  [[nodiscard]] std::string_view sni() const noexcept { return backend_.sni(); }

private:
  Result<TlsStep> check_step(Result<TlsStep> step, std::size_t credit) noexcept;
  void consume_write(std::size_t bytes) noexcept;

  TlsBackend &backend_;
  TlsBioBuffers bio_;
  std::span<std::byte> write_storage_;
  std::span<std::byte> write_pending_;
  std::size_t reserved_{0};
  TlsState state_{TlsState::Handshaking};
  bool read_needs_write_{false};
};

} // namespace Coring5
