#pragma once

#include "coring5/base/Result.hpp"

#include <cstddef>
#include <span>

namespace Coring5 {

class TlsSession;

// The backend's BIO reads and writes these fixed-capacity queues. Storage is
// reserved by the caller at startup and belongs exclusively to this slot.
class TlsBioBuffers {
public:
  // An empty read is retryable until input_eof() becomes true.
  [[nodiscard]] std::size_t read_ciphertext(std::span<std::byte> out) noexcept;
  [[nodiscard]] bool input_eof() const noexcept;
  [[nodiscard]] std::size_t pending_input() const noexcept {
    return ingress_.size();
  }
  [[nodiscard]] std::size_t pending_output() const noexcept {
    return egress_.size();
  }
  [[nodiscard]] std::size_t
  write_ciphertext(std::span<const std::byte> in) noexcept;

private:
  friend class TlsSession;

  class ByteQueue {
  public:
    explicit ByteQueue(std::span<std::byte> storage) noexcept
        : storage_(storage) {}

    [[nodiscard]] std::size_t size() const noexcept { return size_; }
    [[nodiscard]] std::size_t credit() const noexcept {
      return storage_.size() - size_;
    }
    std::size_t push(std::span<const std::byte> in) noexcept;
    std::size_t pop(std::span<std::byte> out) noexcept;

  private:
    std::span<std::byte> storage_;
    std::size_t head_{0};
    std::size_t size_{0};
  };

  TlsBioBuffers(std::span<std::byte> ingress,
                std::span<std::byte> egress) noexcept
      : ingress_(ingress), egress_(egress) {}
  TlsBioBuffers(const TlsBioBuffers &) = delete;
  TlsBioBuffers &operator=(const TlsBioBuffers &) = delete;

  ByteQueue ingress_;
  ByteQueue egress_;
  bool eof_{false};
};

// One startup-reserved send buffer per TLS slot, with storage disjoint from the
// session's buffers. The transport submits one send from pending() at a time
// and retains the buffer and its storage until the final CQE.
class TlsSendBuffer {
public:
  explicit TlsSendBuffer(std::span<std::byte> storage) noexcept
      : storage_(storage) {}
  TlsSendBuffer(const TlsSendBuffer &) = delete;
  TlsSendBuffer &operator=(const TlsSendBuffer &) = delete;

  // Stage only after all previously staged bytes have completed.
  [[nodiscard]] std::size_t stage(TlsSession &session) noexcept;
  [[nodiscard]] std::span<const std::byte> pending() const noexcept {
    return pending_;
  }
  // Call for bytes released by the send completion. Queue failures and failed
  // sends leave the suffix intact until retry or slot reap.
  [[nodiscard]] Result<> complete(std::size_t sent) noexcept;

private:
  std::span<std::byte> storage_;
  std::span<const std::byte> pending_;
};

} // namespace Coring5
