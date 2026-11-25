#include "coring5/tls/TlsBuffers.hpp"

#include "coring5/tls/TlsSession.hpp"

#include <algorithm>
#include <cstring>

namespace Coring5 {

std::size_t
TlsBioBuffers::ByteQueue::push(std::span<const std::byte> in) noexcept {
  const auto n = std::min(in.size(), credit());
  if (n == 0) {
    return 0;
  }
  const auto tail = (head_ + size_) % storage_.size();
  const auto first = std::min(n, storage_.size() - tail);
  std::memcpy(storage_.data() + tail, in.data(), first);
  std::memcpy(storage_.data(), in.data() + first, n - first);
  size_ += n;
  return n;
}

std::size_t TlsBioBuffers::ByteQueue::pop(std::span<std::byte> out) noexcept {
  const auto n = std::min(out.size(), size_);
  if (n == 0) {
    return 0;
  }
  const auto first = std::min(n, storage_.size() - head_);
  std::memcpy(out.data(), storage_.data() + head_, first);
  std::memcpy(out.data() + first, storage_.data(), n - first);
  head_ = (head_ + n) % storage_.size();
  size_ -= n;
  return n;
}

std::size_t TlsBioBuffers::read_ciphertext(std::span<std::byte> out) noexcept {
  return ingress_.pop(out);
}

bool TlsBioBuffers::input_eof() const noexcept {
  return eof_ && ingress_.size() == 0;
}

std::size_t
TlsBioBuffers::write_ciphertext(std::span<const std::byte> in) noexcept {
  return egress_.push(in);
}

std::size_t TlsSendBuffer::stage(TlsSession &session) noexcept {
  if (!pending_.empty()) {
    return 0;
  }
  pending_ = storage_.first(session.take_ciphertext(storage_));
  return pending_.size();
}

Result<> TlsSendBuffer::complete(std::size_t sent) noexcept {
  if (sent > pending_.size()) {
    return unexpected_error(Errc::InvalidArgument);
  }
  pending_ = pending_.subspan(sent);
  return {};
}

} // namespace Coring5
