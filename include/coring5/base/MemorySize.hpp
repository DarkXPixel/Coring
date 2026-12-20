#pragma once

#include "coring5/base/Result.hpp"

#include <bit>
#include <concepts>
#include <limits>

namespace Coring5::MemorySize {

using Bytes = uint64_t;
inline constexpr Bytes KiB = 1024;
inline constexpr Bytes MiB = KiB * KiB;

[[nodiscard]] constexpr Result<Bytes> add(Bytes a, Bytes b) noexcept {
  if (b > std::numeric_limits<Bytes>::max() - a) {
    return unexpected_error(Errc::TooLarge);
  }
  return a + b;
}

[[nodiscard]] constexpr Result<Bytes> subtract(Bytes a, Bytes b) noexcept {
  if (b > a) {
    return unexpected_error(Errc::TooLarge);
  }
  return a - b;
}

[[nodiscard]] constexpr Result<Bytes> multiply(Bytes a, Bytes b) noexcept {
  if (b != 0 && a > std::numeric_limits<Bytes>::max() / b) {
    return unexpected_error(Errc::TooLarge);
  }
  return a * b;
}

[[nodiscard]] constexpr Result<Bytes> align_up(Bytes bytes,
                                               Bytes alignment) noexcept {
  if (!std::has_single_bit(alignment)) {
    return unexpected_error(Errc::InvalidArgument);
  }
  const Bytes remainder = bytes & (alignment - 1);
  return remainder == 0 ? Result<Bytes>{bytes}
                        : add(bytes, alignment - remainder);
}

[[nodiscard]] constexpr Result<Bytes> page_round(Bytes bytes,
                                                 Bytes page_bytes) noexcept {
  return align_up(bytes, page_bytes);
}

[[nodiscard]] constexpr Result<Bytes> from_kib(uint64_t count) noexcept {
  return multiply(count, KiB);
}

[[nodiscard]] constexpr Result<Bytes> from_mib(uint64_t count) noexcept {
  return multiply(count, MiB);
}

// Integral sources and unsigned integral destinations, including character
// types and bool where they satisfy the constraints. Only exact values fit.
template <std::unsigned_integral To, std::integral From>
[[nodiscard]] constexpr Result<To> narrow(From value) noexcept {
  if constexpr (std::signed_integral<From>) {
    if (value < 0) {
      return unexpected_error(Errc::TooLarge);
    }
  }
  if constexpr (std::numeric_limits<From>::digits >
                std::numeric_limits<To>::digits) {
    // The destination maximum is representable in From in this branch.
    if (value > static_cast<From>(std::numeric_limits<To>::max())) {
      return unexpected_error(Errc::TooLarge);
    }
  }
  return static_cast<To>(value);
}

// prefix_bytes includes any array cookie. extent_alignment is the rounding
// applied to the requested extent, not the alignment of the first element.
[[nodiscard]] constexpr Result<Bytes>
array_bytes(uint64_t count, Bytes stride_bytes, Bytes prefix_bytes,
            Bytes extent_alignment, uint64_t max_count) noexcept {
  if (stride_bytes == 0) {
    return unexpected_error(Errc::InvalidArgument);
  }
  if (count > max_count) {
    return unexpected_error(Errc::TooLarge);
  }
  const auto payload = multiply(count, stride_bytes);
  if (!payload) {
    return std::unexpected(payload.error());
  }
  const auto extent = add(*payload, prefix_bytes);
  if (!extent) {
    return std::unexpected(extent.error());
  }
  return align_up(*extent, extent_alignment);
}

// For headroom only. Sizing and ownership arithmetic must reject underflow.
[[nodiscard]] constexpr Bytes saturating_sub(Bytes a, Bytes b) noexcept {
  return a > b ? a - b : 0;
}

} // namespace Coring5::MemorySize
