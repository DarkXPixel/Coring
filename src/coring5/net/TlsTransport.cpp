#include "coring5/net/TlsTransport.hpp"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <new>
#include <sys/mman.h>

namespace Coring5 {
namespace {

constexpr std::size_t kPlaintextBytes = 16 * 1024;
constexpr std::size_t kCiphertextBytes = 32 * 1024;

constexpr uint64_t slot_bit(uint32_t index) noexcept {
  return uint64_t{1} << index;
}

} // namespace

Result<> TlsTransportPool::init(uint32_t capacity, uint32_t max_receive,
                                const OpenSslTicketState *tickets) {
  if (capacity == 0 || capacity > kMaxSlots || max_receive == 0 ||
      max_receive > kMaxReceiveBufferBytes || capacity_ != 0) {
    return unexpected_error(Errc::InvalidArgument);
  }
  const auto ingress = std::max<std::size_t>(kCiphertextBytes, max_receive);
  const auto stride = ingress + kCiphertextBytes + 2 * kPlaintextBytes;
  auto bytes =
      Region::map(capacity * stride + kPlaintextBytes, {.populate = false});
  if (!bytes) {
    return std::unexpected(bytes.error());
  }
  if (::madvise(bytes->data(), bytes->size(), MADV_POPULATE_WRITE) != 0) {
    return unexpected_error(Errc::Overloaded, errno);
  }
  slots_.reset(new (std::nothrow) std::optional<TlsTransport>[capacity]);
  if (!slots_) {
    return unexpected_error(Errc::Overloaded, ENOMEM);
  }
  bytes_ = std::move(*bytes);
  plaintext_ = {bytes_.data() + capacity * stride, kPlaintextBytes};
  ingress_bytes_ = ingress;
  capacity_ = capacity;
  tickets_ = tickets;
  free_ = ~uint64_t{0} >> (kMaxSlots - capacity);
  return {};
}

Result<TlsTransportLease> TlsTransportPool::claim(
    ConnRef owner, std::shared_ptr<const OpenSslCertificateSet> certificates,
    ListenerId listener) {
  if (free_ == 0) {
    return unexpected_error(Errc::Overloaded);
  }
  const auto index = static_cast<uint32_t>(std::countr_zero(free_));
  const auto stride = ingress_bytes_ + kCiphertextBytes + 2 * kPlaintextBytes;
  auto *bytes = bytes_.data() + index * stride;
  const uint64_t policy =
      tickets_ && tickets_->keys ? tickets_->keys->policy() : 0;
  auto &slot = slots_[index].emplace(
      *this, index, owner, std::move(certificates),
      OpenSslTicketBinding{tickets_, listener, policy},
      std::span{bytes, ingress_bytes_},
      std::span{bytes + ingress_bytes_, kCiphertextBytes},
      std::span{bytes + stride - 2 * kPlaintextBytes, kPlaintextBytes},
      std::span{bytes + stride - kPlaintextBytes, kPlaintextBytes});
  free_ &= ~slot_bit(index);
  return TlsTransportLease{&slot};
}

void TlsTransportPool::retire(TimePoint deadline) noexcept {
  for (uint32_t index = 0; index < capacity_; ++index) {
    auto &slot = slots_[index];
    if (slot && !slot->retire_deadline_) {
      slot->retire_deadline_ = deadline;
    }
  }
  if (!next_retirement_ || deadline < *next_retirement_) {
    next_retirement_ = deadline;
  }
}

void TlsTransportPool::release(uint32_t index) noexcept {
  ready_ &= ~slot_bit(index);
  slots_[index].reset();
  free_ |= slot_bit(index);
}

TlsTransport::TlsTransport(
    TlsTransportPool &pool, uint32_t index, ConnRef owner,
    std::shared_ptr<const OpenSslCertificateSet> certificates,
    OpenSslTicketBinding tickets, std::span<std::byte> ingress,
    std::span<std::byte> egress, std::span<std::byte> write,
    std::span<std::byte> send) noexcept
    : pool_(pool), index_(index), owner_(owner),
      certificates_(std::move(certificates)), tickets_(tickets),
      session_(backend_, ingress, egress, write), send_(send) {}

void TlsTransport::Reap::operator()(TlsTransport *transport) const noexcept {
  transport->pool_.release(transport->index_);
}

void TlsTransport::wake() noexcept { pool_.ready_ |= slot_bit(index_); }

void TlsTransport::start(IoContext &ctx, ConnCore &core) {
  deadline_ = DeadlineKind::TlsHandshake;
  core.arm_timer(ctx, deadline_, ctx.limits->header_timeout);
  wake();
}

bool TlsTransport::on_timer(IoContext &ctx, ConnCore &core, DeadlineKind kind) {
  if (kind != DeadlineKind::TlsHandshake && kind != DeadlineKind::TlsShutdown &&
      kind != DeadlineKind::TlsWriteStall) {
    return false;
  }
  core.close(ctx, Errc::Timeout);
  return true;
}

void TlsTransport::reject(IoContext &ctx, ConnCore &core, Errc why) {
  inc(ctx.metrics.conns_rejected);
  inc(ctx.metrics.pool_rejected[pool_index(core.self().pool)]);
  core.close(ctx, why);
}

void TlsTransport::begin_shutdown(IoContext &ctx, ConnCore &core, Errc why) {
  if (!close_reason_) {
    deadline_ = DeadlineKind::TlsShutdown;
    core.arm_timer(ctx, deadline_, ctx.limits->header_timeout);
  }
  close_reason_ = why;
}

void TlsTransport::fail(IoContext &ctx, ConnCore &core, Errc why) {
  if (why == Errc::Overloaded) {
    reject(ctx, core, why);
  } else {
    // A failed OpenSSL step may have queued a fatal alert. Drain what the
    // engine produced under a bounded deadline before canceling the socket.
    begin_shutdown(ctx, core, why);
  }
}

void TlsTransport::drive_handshake(IoContext &ctx, ConnCore &core) {
  if (certificates_) {
    if (auto started =
            backend_.init(std::move(certificates_), index_, tickets_);
        !started) {
      reject(ctx, core, started.error().code);
      return;
    }
  }
  const auto step = session_.handshake();
  if (!step) {
    fail(ctx, core, step.error().code);
    return;
  }
  wait_ = step->progress;
  if (session_.state() == TlsState::Established) {
    core.cancel_timer();
    deadline_ = DeadlineKind::Idle;
    wake(); // Negotiation may have buffered application input.
  } else if (wait_ == TlsProgress::PeerClosed) {
    core.close(ctx, Errc::TlsFailure);
  }
}

void TlsTransport::drive_shutdown(IoContext &ctx, ConnCore &core) {
  const auto step = session_.shutdown();
  if (!step) {
    fail(ctx, core, step.error().code);
    return;
  }
  wait_ = step->progress;
  if (wait_ == TlsProgress::Continue || wait_ == TlsProgress::PeerClosed) {
    wake(); // Check input already buffered when our alert was generated.
  }
}

void TlsTransport::peer_closed(IoContext &ctx, ConnCore &core,
                               TlsPlaintext &application) {
  begin_shutdown(ctx, core, application.on_peer_close());
  wait_ = TlsProgress::Complete;
  wake(); // Reply to the peer's close_notify.
}

bool TlsTransport::drive_plaintext(IoContext &ctx, ConnCore &core,
                                   TlsPlaintext &application) {
  const auto scratch = pool_.plaintext_;
  bool progressed = false;
  auto close = application.close_request();
  const bool retry_read = read_wait_ == TlsProgress::WantWrite;
  if (!session_.write_pending() && read_wait_ != TlsProgress::WantRead &&
      (!close || retry_read)) {
    // Settle a mandatory TLS read retry even after the application has
    // finished receiving.
    const bool discard = retry_read && (close || !application.receiving());
    const auto credit =
        discard ? scratch.size()
                : std::min<std::size_t>(scratch.size(),
                                        application.receive_credit());
    if (credit != 0) {
      const auto step = session_.read_plaintext(scratch.first(credit));
      if (!step) {
        fail(ctx, core, step.error().code);
        return false;
      }
      read_wait_ = step->progress;
      if (read_wait_ == TlsProgress::PeerClosed) {
        peer_closed(ctx, core, application);
        return false;
      }
      if (step->bytes != 0) {
        if (!discard) {
          application.on_plaintext(scratch.first(step->bytes));
          progressed = true;
        }
        ::explicit_bzero(scratch.data(), step->bytes);
      }
    }
  }

  if (core.closing()) {
    return false;
  }
  close = application.close_request();
  if (close && close->abort) {
    core.close(ctx, close->reason);
    return false;
  }
  if (read_wait_ == TlsProgress::WantWrite) {
    return progressed;
  }
  // Copy one prefix into stable TLS storage before returning send credit.
  // Do not stage another prefix until the current record has gone to the wire.
  if (!session_.write_pending() && !wire_pending() && !close) {
    const auto out = application.pending_send();
    if (!out.empty()) {
      const auto n = session_.write_plaintext(out);
      if (n == 0) {
        core.close(ctx, Errc::Internal);
        return false;
      }
      // Staging may synchronously advance to the next pipelined request.
      // Keep this prefix's interval through every partial wire completion.
      write_ = application.write_budget(ctx.now);
      application.on_staged(static_cast<uint32_t>(n));
      progressed = true;
    }
  }
  if (core.closing()) {
    return false;
  }
  close = application.close_request();
  if (close && close->abort) {
    core.close(ctx, close->reason);
    return false;
  }
  if (session_.write_pending() && wait_ != TlsProgress::WantRead) {
    const auto step = session_.flush_plaintext();
    if (!step) {
      fail(ctx, core, step.error().code);
      return false;
    }
    wait_ = step->progress;
    if (wait_ == TlsProgress::PeerClosed) {
      peer_closed(ctx, core, application);
      return false;
    }
    if (step->bytes != 0 && !wire_pending()) {
      wake();
    }
  }
  // Keep the write-stall deadline until the last application bytes complete
  // on the socket. The shutdown deadline covers the alert exchange.
  if (close && !session_.write_pending() && !wire_pending()) {
    begin_shutdown(ctx, core, close->reason);
    wake();
  }
  return progressed;
}

void TlsTransport::receive(IoContext &ctx, ConnCore &core) {
  if (recv_inflight_) {
    return;
  }
  if (tcp_eof_) {
    // WantRead after processing the final input cannot be satisfied.
    core.close(ctx, Errc::TlsFailure);
    return;
  }
  if (!session_.reserve_receive(ctx.buffers.buf_size())) {
    core.close(ctx, Errc::Internal);
    return;
  }
  recv_inflight_ = core.counted(ctx.ring.recv_provided(
      core.fd(), ctx.buffers.bgid(), core.tag(OpKind::Recv)));
  if (!recv_inflight_) {
    session_.release_receive();
    core.close(ctx, Errc::Overloaded);
  }
}

void TlsTransport::send(IoContext &ctx, ConnCore &core) {
  if (send_inflight_) {
    return;
  }
  if (send_.pending().empty()) {
    (void)send_.stage(session_);
  }
  const auto out = send_.pending();
  if (!out.empty()) {
    send_inflight_ = core.counted(
        ctx.ring.send(core.fd(), out.data(), static_cast<uint32_t>(out.size()),
                      core.tag(OpKind::Send)));
    if (!send_inflight_) {
      core.close(ctx, Errc::Overloaded);
    }
  }
}

void TlsTransport::update_write_deadline(TimePoint now, bool sent) {
  if (!serving_plaintext()) {
    return;
  }
  if (wire_pending() || session_.write_pending()) {
    if (sent) {
      write_.expires = now + write_.interval;
    }
    deadline_ = DeadlineKind::TlsWriteStall;
  } else {
    deadline_ = DeadlineKind::Idle;
  }
}

bool TlsTransport::pump(IoContext &ctx, ConnCore &core,
                        TlsPlaintext &application) {
  if (serving_plaintext()) {
    if (const auto close = application.close_request(); close && close->abort) {
      core.close(ctx, close->reason);
      return false;
    }
  }

  // Protocol-only output (e.g. post-handshake tickets) has no staged
  // application prefix. Do not refresh a pending record on a pump wake.
  if (!write_deadline()) {
    write_ = application.write_budget(ctx.now);
  }
  bool progressed = false;
  // Give the backend an empty BIO output queue for each turn. If a previous
  // step filled it, the pending send CQE supplies the next wake. Awaiting input
  // does not stop already generated ciphertext from going out.
  if (session_.pending_ciphertext() == 0) {
    if (serving_plaintext()) {
      progressed = drive_plaintext(ctx, core, application);
    } else if (wait_ != TlsProgress::WantRead) {
      if (handshaking()) {
        drive_handshake(ctx, core);
      } else if (session_.state() == TlsState::Established ||
                 session_.state() == TlsState::Closing) {
        drive_shutdown(ctx, core);
      }
    }
  }
  if (core.closing()) {
    return false;
  }
  if (session_.state() == TlsState::Failed ||
      session_.state() == TlsState::Closed) {
    if (!wire_pending()) {
      core.close(ctx, *close_reason_);
      return false;
    }
    send(ctx, core);
    return false;
  }

  send(ctx, core);
  if (!core.closing()) {
    if (wait_ == TlsProgress::WantRead ||
        (serving_plaintext() && !session_.write_pending() &&
         read_wait_ == TlsProgress::WantRead &&
         application.receive_credit() != 0)) {
      receive(ctx, core);
    }
    if (!core.closing()) {
      update_write_deadline(ctx.now, false);
    }
  }
  return progressed;
}

void TlsTransport::complete(IoContext &ctx, ConnCore &core, const Cqe &cqe,
                            IoBufferRing::Lease &lease) {
  if (cqe.tag.kind() == OpKind::Send) {
    send_inflight_ = false;
    if (cqe.res <= 0 || !send_.complete(static_cast<uint32_t>(cqe.res))) {
      core.close(ctx, cqe.res <= 0 ? Errc::Reset : Errc::Internal);
      return;
    }
    inc(ctx.metrics.bytes_out, static_cast<uint64_t>(cqe.res));
    update_write_deadline(ctx.now, true);
  } else {
    recv_inflight_ = false;
    if (cqe.res > 0 && lease.valid() &&
        lease.size() == static_cast<uint32_t>(cqe.res)) {
      const auto copied = session_.complete_receive(lease.bytes());
      lease.release();
      if (!copied) {
        core.close(ctx, copied.error().code);
        return;
      }
      inc(ctx.metrics.bytes_in, static_cast<uint64_t>(cqe.res));
    } else {
      session_.release_receive();
      if (cqe.res != 0) {
        if (cqe.res == -ENOBUFS) {
          inc(ctx.metrics.nobufs);
        }
        core.close(ctx, cqe.res == -ENOBUFS ? Errc::NoBuffers : Errc::Reset);
        return;
      }
      tcp_eof_ = true;
      (void)session_.notify_eof();
    }
    if (wait_ == TlsProgress::WantRead) {
      wait_ = TlsProgress::Complete;
    }
    if (read_wait_ == TlsProgress::WantRead) {
      read_wait_ = TlsProgress::Complete;
    }
  }
  wake();
}

} // namespace Coring5
