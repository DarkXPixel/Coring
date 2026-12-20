#pragma once

#include "coring5/base/MemorySize.hpp"

#include <optional>

namespace Coring5::MemoryPlan {

using MemorySize::Bytes;

enum class CostBasis { Missing, Exact, UpperBound };

// bytes covers known backing only. External uncertainty (e.g. kernel ring
// allocations or allocator overhead) must be covered by separate policy.
struct Cost {
  Bytes bytes{};
  CostBasis basis{CostBasis::Missing};
  bool external_uncertainty{};
};

struct ArrayLayout {
  Bytes stride_bytes{};
  Bytes prefix_bytes{};
  Bytes extent_alignment{};
  uint64_t max_count{};
  CostBasis basis{CostBasis::Missing};
  bool external_uncertainty{};
};

struct RingLayout {
  enum class Mapping { Unknown, Shared, Separate };
  Mapping mapping{Mapping::Unknown};
  uint32_t sq_entries{};
  uint32_t cq_entries{};
  std::optional<Bytes> sq_prefix_bytes;
  std::optional<Bytes> sq_array_offset; // absent for NO_SQARRAY
  std::optional<Bytes> cq_entries_offset;
  Bytes sqe_bytes{}; // Batch I verified ordinary 64-byte SQEs
  Bytes cqe_bytes{}; // Batch I verified ordinary 16-byte CQEs
};

struct RingCost {
  Cost sq;                // shared SQ/CQ extent when cq is absent
  std::optional<Cost> cq; // separate mapping only
  Cost sqes;
  Cost total; // includes explicit kernel uncertainty
};

struct ProvidedBuffers {
  Cost descriptors;
  Cost payload;
};

struct TlsControlLayout {
  Bytes base_arena_bytes{};
  Bytes worker_slot_bytes{};
};

struct TlsWorkerLayout {
  Bytes base_arena_bytes{};
  Bytes arena_per_session_bytes{};
  Bytes min_wire_rx_bytes{};
  Bytes wire_tx_bytes{};
  Bytes wire_fixed_bytes{};
  ArrayLayout session_slots;
};

struct TlsWorkerCost {
  Cost arena;
  Cost wire;
  Cost slots; // separately allocated array, including its cookie
};

[[nodiscard]] Result<Cost> combine(Cost first, Cost second) noexcept;
[[nodiscard]] Result<Cost> arrays(uint64_t count, ArrayLayout layout) noexcept;
[[nodiscard]] Result<Cost> pool(uint64_t capacity, ArrayLayout slots,
                                ArrayLayout free_indices) noexcept;
[[nodiscard]] Result<Cost> chunks(uint64_t count, Bytes chunk_bytes,
                                  ArrayLayout free_links,
                                  Bytes page_bytes) noexcept;
[[nodiscard]] Result<Cost> relay(Bytes requested_bytes, Bytes chunk_bytes,
                                 ArrayLayout free_links,
                                 Bytes page_bytes) noexcept;
[[nodiscard]] Result<Cost> stage(uint64_t http_slots, Bytes stage_bytes,
                                 Bytes min_response_bytes,
                                 ArrayLayout free_links,
                                 Bytes page_bytes) noexcept;
[[nodiscard]] Result<RingCost> ring(RingLayout layout,
                                    Bytes page_bytes) noexcept;
[[nodiscard]] Result<ProvidedBuffers>
provided_buffers(uint32_t count, Bytes buffer_bytes, Bytes page_bytes) noexcept;
[[nodiscard]] Result<Cost> tls_control(uint32_t workers,
                                       TlsControlLayout layout,
                                       Bytes page_bytes) noexcept;
[[nodiscard]] Result<TlsWorkerCost> tls_worker(uint32_t sessions,
                                               Bytes rx_bytes,
                                               TlsWorkerLayout layout,
                                               Bytes page_bytes) noexcept;

// Inline metadata is already covered by its enclosing physical owner.
[[nodiscard]] Result<Cost> fixed_metadata(std::optional<Bytes> backing_bytes,
                                          CostBasis basis,
                                          bool external_uncertainty) noexcept;

} // namespace Coring5::MemoryPlan
