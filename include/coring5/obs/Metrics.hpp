#pragma once

// Per-worker metric shards. Each worker thread is the ONLY writer of its shard
// (relaxed atomics, no read-modify-write contention); the control thread reads.
// Shards are cache-line aligned so workers never false-share.

#include "coring5/base/Result.hpp"
#include "coring5/base/Types.hpp"
#include <array>
#include <atomic>
#include <bit>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <type_traits>

namespace Coring5 {

using Counter = std::atomic<uint64_t>;

inline void inc(Counter &c, uint64_t n = 1) noexcept {
  c.fetch_add(n, std::memory_order_relaxed);
}
inline void set(Counter &c, uint64_t v) noexcept {
  c.store(v, std::memory_order_relaxed);
}
[[nodiscard]] inline uint64_t get(const Counter &c) noexcept {
  return c.load(std::memory_order_relaxed);
}

// Log2 histogram: bucket i holds values in [2^(i-1), 2^i). Good enough to spot
// loop stalls; use HDR histograms on the load-generator side for real latency.
class Log2Histogram {
public:
  static constexpr std::size_t kBuckets = 48; // up to ~2^47 ns = 39 hours

  void record(uint64_t value) noexcept {
    auto b = static_cast<std::size_t>(std::bit_width(value));
    if (b >= kBuckets) {
      b = kBuckets - 1;
    }
    inc(buckets_[b]);
  }

  [[nodiscard]] uint64_t count() const noexcept {
    uint64_t n = 0;
    for (const auto &b : buckets_) {
      n += get(b);
    }
    return n;
  }

  // Upper bound of the bucket containing quantile q in [0,1]; 0 if empty.
  [[nodiscard]] uint64_t quantile_upper_bound(double q) const noexcept {
    const uint64_t total = count();
    if (total == 0) {
      return 0;
    }
    const auto target = static_cast<uint64_t>(static_cast<double>(total) * q);
    uint64_t seen = 0;
    for (std::size_t i = 0; i < kBuckets; ++i) {
      seen += get(buckets_[i]);
      if (seen > target) {
        return i == 0 ? 0 : (uint64_t{1} << i);
      }
    }
    return uint64_t{1} << (kBuckets - 1);
  }

  [[nodiscard]] uint64_t bucket_count(std::size_t bucket) const noexcept {
    return get(buckets_[bucket]);
  }

private:
  std::array<Counter, kBuckets> buckets_{};
};

struct CapacityUse {
  uint64_t capacity{};
  uint64_t used{};
};

struct WorkerCapacity {
  uint64_t observed_ns{};
  uint64_t generation{};
  uint64_t accepting{};
  uint64_t sq_entries{};
  uint64_t cq_entries{};
  uint64_t buffer_bytes{};
  uint64_t relay_chunk_bytes{};
  uint64_t stage_chunk_bytes{};
  uint64_t route_scratch_bytes{};
  uint64_t tls_accepting{};
  uint64_t tls_wire_bytes{};
  CapacityUse listeners{};
  uint64_t listeners_retiring{};
  uint64_t listeners_prepared{};
  std::array<CapacityUse, kPoolCount> connections{};
  CapacityUse buffers{}, exchanges{}, relay{}, stage{}, idle{}, tls{};
  uint64_t buffers_unpublished{};
  uint64_t relay_peak{}, stage_peak{};
};

// Single writer. A reader accepts only a complete observation between two
// reads of the same even sequence. Every field is atomic, including when a
// reader overlaps publication and must retry. No mailbox wake is needed.
class alignas(64) WorkerCapacityShard {
public:
  void publish(const WorkerCapacity &value) noexcept;
  [[nodiscard]] std::optional<WorkerCapacity> read() const noexcept;

private:
  static_assert(std::has_unique_object_representations_v<WorkerCapacity>);
  static_assert(sizeof(WorkerCapacity) % sizeof(uint64_t) == 0);
  using Words = std::array<uint64_t, sizeof(WorkerCapacity) / sizeof(uint64_t)>;
  Counter sequence_{0};
  std::array<Counter, std::tuple_size_v<Words>> words_{};
};

struct alignas(64) WorkerMetrics {
  Counter accepts{0};
  Counter accept_errors{0};
  Counter conns_rejected{0}; // pool full, load shed (all pools)
  Counter conns_live{0};     // gauge (all pools)
  // Per connection pool, indexed by PoolId (rendered with a proto="..." label).
  std::array<Counter, kPoolCount> pool_accepts{};
  std::array<Counter, kPoolCount> pool_rejected{};
  std::array<Counter, kPoolCount> pool_live{}; // gauge
  Counter stale_events{0};                     // MUST stay 0 (invariant I4)
  Counter nobufs{0};
  Counter sq_full{0};
  Counter cq_overflow{0};
  Counter bytes_in{0};
  Counter bytes_out{0};
  Counter trailers_forwarded{0}; // fields serialized downstream
  Counter trailers_dropped{0};   // valid fields suppressed by policy
  Counter trailers_rejected{0};  // invalid trailer blocks
  Counter access_log_dropped{0}; // this worker's access-log ring was full
  Counter loop_iterations{0};
  Counter cqes{0};
  Counter buffers_free{0}; // gauge
  Counter config_generation{0};
  // l4 relay (M3)
  Counter upstream_connect_ok{0};
  Counter upstream_connect_fail{0};
  Counter upstream_retries{0};     // connect retried on another backend
  Counter upstream_ejections{0};   // backends ejected by passive health
  Counter upstream_panic_picks{0}; // all backends ejected: picked anyway
  Counter relay_pauses{0};         // a direction hit its watermark
  Counter relay_chunks_in_use{0};  // gauge
  Counter relay_chunks_peak{0};    // gauge: high-water mark since start
  Counter relay_shed{0};           // closed because the chunk pool was empty
  std::array<Counter, kErrcCount> closes{};
  Log2Histogram loop_ns;
  // Positive only during Worker::run. Control samples affinity independently.
  std::atomic<int> worker_tid{0};
  WorkerCapacityShard capacity;
};

// Prometheus-style text, aggregated over all shards.
[[nodiscard]] std::string render_metrics(std::span<const WorkerMetrics> shards);

// Raw, independently sampled counters, keyed by worker shard index.
[[nodiscard]] std::string
render_loop_histograms(std::span<const WorkerMetrics> shards);

} // namespace Coring5
