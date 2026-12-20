#include "coring5/runtime/MemoryPlan.hpp"

#include "coring5/base/Capacity.hpp"

#include <algorithm>
#include <limits>

namespace Coring5::MemoryPlan {
namespace {

Result<Cost> mapping(Result<Bytes> requested, Bytes page_bytes) noexcept {
  if (!requested) {
    return std::unexpected(requested.error());
  }
  return MemorySize::page_round(*requested, page_bytes)
      .transform(
          [](Bytes bytes) { return Cost{bytes, CostBasis::Exact, false}; });
}

Result<Bytes> product_plus(uint64_t count, Bytes stride, Bytes base) noexcept {
  return MemorySize::multiply(count, stride).and_then([base](Bytes payload) {
    return MemorySize::add(payload, base);
  });
}

bool known(CostBasis basis) noexcept {
  return basis == CostBasis::Exact || basis == CostBasis::UpperBound;
}

} // namespace

Result<Cost> combine(Cost first, Cost second) noexcept {
  if (!known(first.basis) || !known(second.basis)) {
    return unexpected_error(Errc::Unsupported);
  }
  const auto basis = first.basis == CostBasis::UpperBound ||
                             second.basis == CostBasis::UpperBound
                         ? CostBasis::UpperBound
                         : CostBasis::Exact;
  return MemorySize::add(first.bytes, second.bytes).transform([&](Bytes bytes) {
    return Cost{bytes, basis,
                first.external_uncertainty || second.external_uncertainty};
  });
}

Result<Cost> arrays(uint64_t count, ArrayLayout layout) noexcept {
  if (!known(layout.basis)) {
    return unexpected_error(Errc::Unsupported);
  }
  return MemorySize::array_bytes(count, layout.stride_bytes,
                                 layout.prefix_bytes, layout.extent_alignment,
                                 layout.max_count)
      .transform([&](Bytes bytes) {
        return Cost{bytes, layout.basis, layout.external_uncertainty};
      });
}

Result<Cost> pool(uint64_t capacity, ArrayLayout slots,
                  ArrayLayout free_indices) noexcept {
  const auto max_indices = std::numeric_limits<uint32_t>::max();
  if (capacity > max_indices) {
    return unexpected_error(Errc::TooLarge);
  }
  return arrays(capacity, slots).and_then([&](Cost backing) {
    return arrays(capacity, free_indices).and_then([&](Cost indices) {
      return combine(backing, indices);
    });
  });
}

Result<Cost> chunks(uint64_t count, Bytes chunk_bytes, ArrayLayout free_links,
                    Bytes page_bytes) noexcept {
  constexpr auto max_chunks = std::numeric_limits<uint32_t>::max() - 1;
  if (count > max_chunks ||
      chunk_bytes > std::numeric_limits<uint32_t>::max()) {
    return unexpected_error(Errc::TooLarge);
  }
  if (count == 0 || chunk_bytes == 0) {
    return unexpected_error(Errc::InvalidArgument);
  }
  return mapping(MemorySize::multiply(count, chunk_bytes), page_bytes)
      .and_then([&](Cost slab) {
        return arrays(count, free_links).and_then([&](Cost indices) {
          return combine(slab, indices);
        });
      });
}

Result<Cost> relay(Bytes requested_bytes, Bytes chunk_bytes,
                   ArrayLayout free_links, Bytes page_bytes) noexcept {
  if (chunk_bytes == 0) {
    return unexpected_error(Errc::InvalidArgument);
  }
  return chunks(requested_bytes / chunk_bytes, chunk_bytes, free_links,
                page_bytes);
}

Result<Cost> stage(uint64_t http_slots, Bytes stage_bytes,
                   Bytes min_response_bytes, ArrayLayout free_links,
                   Bytes page_bytes) noexcept {
  if (stage_bytes == 0 || min_response_bytes == 0) {
    return unexpected_error(Errc::InvalidArgument);
  }
  return MemorySize::multiply(http_slots, 5).and_then([&](Bytes count) {
    return chunks(count, std::max(stage_bytes, min_response_bytes), free_links,
                  page_bytes)
        .and_then([&](Cost storage) {
          // The separate route scratch is a byte array on the verified layout.
          return combine(storage, Cost{stage_bytes, CostBasis::Exact, true});
        });
  });
}

Result<RingCost> ring(RingLayout layout, Bytes page_bytes) noexcept {
  if ((layout.mapping != RingLayout::Mapping::Shared &&
       layout.mapping != RingLayout::Mapping::Separate) ||
      !layout.sq_prefix_bytes || !layout.cq_entries_offset ||
      layout.sqe_bytes != 64 || layout.cqe_bytes != 16) {
    return unexpected_error(Errc::Unsupported);
  }
  if (!std::has_single_bit(layout.sq_entries) ||
      !std::has_single_bit(layout.cq_entries) ||
      layout.cq_entries < layout.sq_entries || *layout.cq_entries_offset == 0 ||
      (layout.sq_array_offset &&
       *layout.sq_array_offset < *layout.sq_prefix_bytes)) {
    return unexpected_error(Errc::InvalidArgument);
  }
  const Result<Bytes> sq_end =
      layout.sq_array_offset
          ? product_plus(layout.sq_entries, 4, *layout.sq_array_offset)
          : Result<Bytes>{*layout.sq_prefix_bytes};
  const auto cq_end = product_plus(layout.cq_entries, layout.cqe_bytes,
                                   *layout.cq_entries_offset);
  if (!sq_end || !cq_end) {
    return unexpected_error(Errc::TooLarge);
  }
  const bool shared = layout.mapping == RingLayout::Mapping::Shared;
  if (!shared && *sq_end == 0) {
    return unexpected_error(Errc::InvalidArgument);
  }
  const auto sq =
      mapping(shared ? std::max(*sq_end, *cq_end) : *sq_end, page_bytes);
  const auto cq = mapping(*cq_end, page_bytes);
  const auto sqes = mapping(
      MemorySize::multiply(layout.sq_entries, layout.sqe_bytes), page_bytes);
  if (!sq || !cq || !sqes) {
    return std::unexpected(!sq ? sq.error()
                               : (!cq ? cq.error() : sqes.error()));
  }
  const auto queues = shared ? sq : combine(*sq, *cq);
  return queues.and_then([&](Cost pair) {
    return combine(pair, *sqes).transform([&](Cost total) {
      total.external_uncertainty = true;
      return RingCost{*sq, shared ? std::nullopt : std::optional<Cost>{*cq},
                      *sqes, total};
    });
  });
}

Result<ProvidedBuffers> provided_buffers(uint32_t count, Bytes buffer_bytes,
                                         Bytes page_bytes) noexcept {
  if (!std::has_single_bit(count) || count < 2 || count > kMaxProvidedBuffers ||
      buffer_bytes == 0 ||
      buffer_bytes > std::numeric_limits<uint32_t>::max()) {
    return unexpected_error(Errc::InvalidArgument);
  }
  const auto descriptors = mapping(MemorySize::multiply(count, 16), page_bytes);
  if (!descriptors) {
    return std::unexpected(descriptors.error());
  }
  return mapping(MemorySize::multiply(count, buffer_bytes), page_bytes)
      .transform(
          [&](Cost slab) { return ProvidedBuffers{*descriptors, slab}; });
}

Result<Cost> tls_control(uint32_t workers, TlsControlLayout layout,
                         Bytes page_bytes) noexcept {
  if (layout.base_arena_bytes == 0 || layout.worker_slot_bytes == 0) {
    return unexpected_error(Errc::Unsupported);
  }
  return mapping(
      product_plus(workers, layout.worker_slot_bytes, layout.base_arena_bytes),
      page_bytes);
}

Result<TlsWorkerCost> tls_worker(uint32_t sessions, Bytes rx_bytes,
                                 TlsWorkerLayout layout,
                                 Bytes page_bytes) noexcept {
  if (sessions == 0 || rx_bytes == 0) {
    return unexpected_error(Errc::InvalidArgument);
  }
  if (layout.base_arena_bytes == 0 || layout.arena_per_session_bytes == 0 ||
      layout.min_wire_rx_bytes == 0 || layout.wire_tx_bytes == 0 ||
      layout.wire_fixed_bytes == 0) {
    return unexpected_error(Errc::Unsupported);
  }
  const auto arena =
      mapping(product_plus(sessions, layout.arena_per_session_bytes,
                           layout.base_arena_bytes),
              page_bytes);
  if (!arena) {
    return std::unexpected(arena.error());
  }
  const auto wire_bytes =
      MemorySize::add(std::max(rx_bytes, layout.min_wire_rx_bytes),
                      layout.wire_tx_bytes)
          .and_then([&](Bytes stride) {
            return product_plus(sessions, stride, layout.wire_fixed_bytes);
          });
  const auto wire = mapping(wire_bytes, page_bytes);
  if (!wire) {
    return std::unexpected(wire.error());
  }
  return arrays(sessions, layout.session_slots).transform([&](Cost slots) {
    return TlsWorkerCost{*arena, *wire, slots};
  });
}

Result<Cost> fixed_metadata(std::optional<Bytes> backing_bytes, CostBasis basis,
                            bool external_uncertainty) noexcept {
  if (!backing_bytes || !known(basis)) {
    return unexpected_error(Errc::Unsupported);
  }
  return Cost{*backing_bytes, basis, external_uncertainty};
}

} // namespace Coring5::MemoryPlan
