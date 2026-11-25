#include "coring5/tls/TlsSession.hpp"

#include <algorithm>
#include <cstring>

namespace Coring5 {

TlsSession::TlsSession(TlsBackend &backend, std::span<std::byte> ingress,
                       std::span<std::byte> egress,
                       std::span<std::byte> write) noexcept
    : backend_(backend), bio_(ingress, egress), write_storage_(write) {}

TlsSession::~TlsSession() { consume_write(write_pending_.size()); }

std::size_t TlsSession::receive_credit() const noexcept {
  if (reserved_ != 0 || bio_.eof_ || state_ == TlsState::Closed ||
      state_ == TlsState::Failed) {
    return 0;
  }
  return bio_.ingress_.credit();
}

bool TlsSession::reserve_receive(std::size_t max_bytes) noexcept {
  if (max_bytes == 0 || max_bytes > receive_credit()) {
    return false;
  }
  reserved_ = max_bytes;
  return true;
}

Result<std::size_t>
TlsSession::complete_receive(std::span<const std::byte> in) noexcept {
  if (reserved_ == 0 || in.size() > reserved_) {
    return unexpected_error(Errc::InvalidArgument);
  }
  release_receive();
  if (state_ == TlsState::Closed || state_ == TlsState::Failed) {
    return 0;
  }
  return bio_.ingress_.push(in);
}

std::size_t
TlsSession::feed_ciphertext(std::span<const std::byte> in) noexcept {
  return bio_.ingress_.push(in.first(std::min(in.size(), receive_credit())));
}

Result<> TlsSession::notify_eof() noexcept {
  if (reserved_ != 0) {
    return unexpected_error(Errc::InvalidArgument);
  }
  bio_.eof_ = true;
  return {};
}

std::size_t TlsSession::pending_ciphertext() const noexcept {
  return bio_.pending_output();
}

std::size_t TlsSession::take_ciphertext(std::span<std::byte> out) noexcept {
  return bio_.egress_.pop(out);
}

Result<TlsStep> TlsSession::check_step(Result<TlsStep> step,
                                       std::size_t credit) noexcept {
  if (step && (step->bytes > credit ||
               (step->progress != TlsProgress::Complete && step->bytes != 0))) {
    step = unexpected_error(Errc::Internal);
  }
  if (!step) {
    state_ = TlsState::Failed;
    consume_write(write_pending_.size());
  }
  return step;
}

Result<TlsStep> TlsSession::handshake() noexcept {
  if (state_ != TlsState::Handshaking) {
    return unexpected_error(Errc::InvalidArgument);
  }
  auto step = check_step(backend_.handshake(bio_), 0);
  if (step && step->progress == TlsProgress::Complete) {
    state_ = TlsState::Established;
  } else if (step && step->progress == TlsProgress::PeerClosed) {
    state_ = TlsState::Closing;
  }
  return step;
}

Result<TlsStep> TlsSession::read_plaintext(std::span<std::byte> out) noexcept {
  if (state_ != TlsState::Established || write_pending()) {
    return unexpected_error(Errc::InvalidArgument);
  }
  if (out.empty()) {
    return TlsStep{};
  }
  auto step = check_step(backend_.read(bio_, out), out.size());
  read_needs_write_ = step && step->progress == TlsProgress::WantWrite;
  if (step && step->progress == TlsProgress::PeerClosed) {
    state_ = TlsState::Closing;
  }
  return step;
}

std::size_t
TlsSession::write_plaintext(std::span<const std::byte> in) noexcept {
  if (state_ != TlsState::Established || write_pending() || read_needs_write_) {
    return 0;
  }
  const auto n = std::min(in.size(), write_storage_.size());
  if (n != 0) {
    std::memmove(write_storage_.data(), in.data(), n);
    write_pending_ = write_storage_.first(n);
  }
  return n;
}

void TlsSession::consume_write(std::size_t bytes) noexcept {
  if (bytes != 0) {
    ::explicit_bzero(write_pending_.data(), bytes);
    write_pending_ = write_pending_.subspan(bytes);
  }
}

Result<TlsStep> TlsSession::flush_plaintext() noexcept {
  if (state_ != TlsState::Established) {
    return unexpected_error(Errc::InvalidArgument);
  }
  if (!write_pending()) {
    return TlsStep{};
  }
  auto step =
      check_step(backend_.write(bio_, write_pending_), write_pending_.size());
  if (step && step->progress == TlsProgress::Complete) {
    consume_write(step->bytes);
  } else if (step && step->progress == TlsProgress::PeerClosed) {
    state_ = TlsState::Closing;
    consume_write(write_pending_.size());
  }
  return step;
}

Result<TlsStep> TlsSession::shutdown() noexcept {
  if ((state_ != TlsState::Established && state_ != TlsState::Closing) ||
      write_pending() || read_needs_write_) {
    return unexpected_error(Errc::InvalidArgument);
  }
  state_ = TlsState::Closing;
  auto step = check_step(backend_.shutdown(bio_), 0);
  if (step && step->progress == TlsProgress::Complete) {
    state_ = TlsState::Closed;
  }
  return step;
}

} // namespace Coring5
