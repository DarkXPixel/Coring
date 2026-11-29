#include "OpenSslAllocator.hpp"

#include "coring5/tls/OpenSsl.hpp"

#include <openssl/crypto.h>
#include <openssl/err.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <new>
#include <span>
#include <sys/mman.h>
#include <utility>

#ifdef CORING5_M5_ARENA_AUDIT
#include <chrono>
#include <cinttypes>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <unistd.h>
#endif

namespace Coring5::OpenSslMemory {

class Arena;

struct Slot {
  Arena *owner{nullptr};
  std::size_t charged{0};
  std::atomic<bool> claimed{false};
};

namespace {

#ifdef CORING5_M5_ARENA_AUDIT
constinit std::atomic<uint64_t> audit_events{0};
constinit std::atomic<uint64_t> audit_write_errors{0};
constexpr uint64_t kAuditEventLimit = 500'000;

__attribute__((format(printf, 2, 3))) void
audit_log(bool event, const char *fmt, ...) noexcept {
  if (event && audit_events.fetch_add(1, std::memory_order_relaxed) >=
                   kAuditEventLimit) {
    return;
  }
  const int saved = errno;
  char row[1024];
  va_list args;
  va_start(args, fmt);
  const int length = std::vsnprintf(row, sizeof(row), fmt, args);
  va_end(args);
  if (length <= 0 || static_cast<std::size_t>(length) >= sizeof(row) ||
      ::write(STDERR_FILENO, row, static_cast<std::size_t>(length)) != length) {
    audit_write_errors.fetch_add(1, std::memory_order_relaxed);
  }
  errno = saved;
}

void audit_finish() noexcept {
  audit_log(false, "M5_ARENA_END %" PRIu64 " %" PRIu64 " %" PRIu64 "\n",
            audit_events.load(std::memory_order_relaxed), kAuditEventLimit,
            audit_write_errors.load(std::memory_order_relaxed));
}

using AuditClock = std::chrono::steady_clock;
struct ScanAudit {
  uint64_t calls{0};
  uint64_t total_nodes{0};
  uint64_t max_nodes{0};
  uint64_t max_ns{0};
};

struct ObserveScan {
  explicit ObserveScan(ScanAudit &counters) : stats{counters} {}
  ~ObserveScan() { finish(); }
  void finish() noexcept {
    if (finished) {
      return;
    }
    finished = true;
    ++stats.calls;
    stats.total_nodes += nodes;
    stats.max_nodes = std::max(stats.max_nodes, nodes);
    const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                        AuditClock::now() - start)
                        .count();
    stats.max_ns = std::max(stats.max_ns, static_cast<uint64_t>(ns));
  }
  ScanAudit &stats;
  AuditClock::time_point start{AuditClock::now()};
  uint64_t nodes{0};
  bool finished{false};
};

struct FreeAudit {
  std::size_t bytes{0};
  std::size_t largest{0};
  std::size_t blocks{0};
};

#endif

constexpr auto kAlignment = alignof(std::max_align_t);

struct alignas(kAlignment) Block {
  Arena *owner;
  std::size_t size;
  std::size_t previous_size;
  std::size_t requested{0}; // zero marks a free block
  Slot *slot{nullptr};
  Block *previous_free{nullptr};
  Block *next{nullptr}; // free list or a deferred free, never both
};

constexpr auto kMinBlock = sizeof(Block) + kAlignment;
static_assert(std::atomic<Block *>::is_always_lock_free);
static_assert(std::atomic<bool>::is_always_lock_free);

constexpr std::size_t aligned_down(std::size_t size) noexcept {
  return size - size % kAlignment;
}

constexpr std::size_t aligned_up(std::size_t size) noexcept {
  return aligned_down(size + kAlignment - 1);
}

// Prepare backing pages while the owner is still on the control path.
Result<void *> map_arena(std::size_t bytes) noexcept {
  auto *mapping = ::mmap(nullptr, bytes, PROT_READ | PROT_WRITE,
                         MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (mapping == MAP_FAILED) {
    return unexpected_error(Errc::Overloaded, errno);
  }
  if (::madvise(mapping, bytes, MADV_POPULATE_WRITE) != 0) {
    const auto error = errno;
    ::munmap(mapping, bytes);
    return unexpected_error(Errc::Overloaded, error);
  }
  return mapping;
}

} // namespace

// Boundary tags allow a freed block to coalesce with either neighbour. Only
// the owning thread edits these tags, the free list and the quota counters.
class alignas(kAlignment) Arena {
public:
  void init(std::span<std::byte> storage, std::span<Slot> slots,
            std::size_t session_limit) noexcept {
    storage_ = storage;
#ifdef CORING5_M5_ARENA_AUDIT
    capacity_ = storage.size();
    alloc_scans_ = {};
    contiguous_scans_ = {};
    charged_ = 0;
    peak_ = 0;
    slot_peak_ = 0;
    peak_free_ = {capacity_, capacity_, 1};
#endif
    slots_ = slots;
    session_limit_ = session_limit;
    free_ = make_block(0, storage_.size(), 0);
    for (auto &slot : slots_) {
      slot.owner = this;
    }
  }

  void *allocate(std::size_t size, Slot *slot) noexcept;
  void *resize(Block &block, std::size_t size) noexcept;
  void release(Block &block) noexcept;
  void defer(Block &block) noexcept;
  void collect() noexcept;
  bool has_contiguous_space(std::size_t bytes) noexcept;
  Result<> reserve_worker(const OpenSslLimits &limits) noexcept;
  bool reclaim_worker() noexcept;

#ifdef CORING5_M5_ARENA_AUDIT
  void audit_block(const char *kind, const Block &block, const char *file,
                   int line) const noexcept;
  void audit_state(const char *stage) const noexcept;
  void audit_defer(const void *data, const char *file, int line) const noexcept;
  void audit_delta(const char *kind, const void *data, const char *file,
                   int line) const noexcept;
  void audit_charge(std::size_t bytes, const Slot *slot) noexcept;
  FreeAudit audit_free() const noexcept;
#endif

  std::span<Slot> slots() noexcept { return slots_; }
  std::atomic<bool> attached{false};

private:
  static std::uintptr_t address(const void *ptr) noexcept {
    return reinterpret_cast<std::uintptr_t>(ptr);
  }
  std::size_t offset_of(const Block &block) const noexcept {
    return address(&block) - address(storage_.data());
  }
  std::byte *payload(const Block &block) const noexcept {
    return storage_.data() + offset_of(block) + sizeof(Block);
  }
  Block *make_block(std::size_t offset, std::size_t size,
                    std::size_t previous) noexcept {
    return std::construct_at(
        reinterpret_cast<Block *>(storage_.data() + offset),
        Block{this, size, previous});
  }
  Block *block_at(std::size_t offset) const noexcept {
    return std::launder(reinterpret_cast<Block *>(storage_.data() + offset));
  }
  Block *following(const Block &block) const noexcept {
    const auto offset = offset_of(block) + block.size;
    return offset < storage_.size() ? block_at(offset) : nullptr;
  }

  void link(Block &block) noexcept;
  void unlink(Block &block) noexcept;
  Block &split(Block &block, std::size_t size) noexcept;
  void recycle(Block &block) noexcept;

  void *worker_mapping_{nullptr};
  std::size_t worker_bytes_{0};
  std::size_t live_blocks_{0};
  std::span<std::byte> storage_;
  std::span<Slot> slots_;
  std::size_t session_limit_{0};
  Block *free_{nullptr};
  std::atomic<Block *> deferred_{nullptr};
#ifdef CORING5_M5_ARENA_AUDIT
  ScanAudit alloc_scans_;
  ScanAudit contiguous_scans_;
  FreeAudit peak_free_;
  std::size_t charged_{0};
  std::size_t peak_{0};
  std::size_t slot_peak_{0};
  std::size_t capacity_{0};
#endif
};

#ifdef CORING5_M5_ARENA_AUDIT
FreeAudit Arena::audit_free() const noexcept {
  FreeAudit available;
  for (auto *block = free_; block != nullptr; block = block->next) {
    available.bytes += block->size;
    available.largest = std::max(available.largest, block->size);
    ++available.blocks;
  }
  return available;
}

void Arena::audit_charge(std::size_t bytes, const Slot *slot) noexcept {
  charged_ += bytes;
  if (slot != nullptr) {
    slot_peak_ = std::max(slot_peak_, slot->charged);
  }
  if (charged_ > peak_) {
    peak_ = charged_;
    peak_free_ = audit_free();
  }
}

void Arena::audit_block(const char *kind, const Block &block, const char *file,
                        int line) const noexcept {
  const auto slot = block.slot == nullptr ? -1 : block.slot - slots_.data();
  audit_log(true, "M5_BLOCK %s %" PRIxPTR " %" PRIxPTR " %td %zu %zu %s %d\n",
            kind, address(this), address(payload(block)), slot, block.size,
            block.requested, file == nullptr ? "-" : file, line);
}

void Arena::audit_delta(const char *kind, const void *data, const char *file,
                        int line) const noexcept {
  const auto &block = *std::launder(
      reinterpret_cast<const Block *>(address(data) - sizeof(Block)));
  audit_block(kind, block, file, line);
}

void Arena::audit_defer(const void *data, const char *file,
                        int line) const noexcept {
  audit_log(true, "M5_DEFER %" PRIxPTR " %" PRIxPTR " %d %s %d\n",
            address(this), address(data), ::gettid(),
            file == nullptr ? "-" : file, line);
}

void Arena::audit_state(const char *stage) const noexcept {
  const auto free = audit_free();
  audit_log(false,
            "M5_ARENA %s %" PRIxPTR
            " %zu %zu %zu %zu %zu %zu %zu %zu %zu %zu %zu %zu %zu\n",
            stage, address(this), capacity_, charged_, live_blocks_, peak_,
            slot_peak_, peak_free_.bytes, peak_free_.largest, peak_free_.blocks,
            free.bytes, free.largest, free.blocks, capacity_ / kMinBlock,
            session_limit_);
  audit_log(false,
            "M5_SCAN %s %" PRIxPTR " %" PRIu64 " %" PRIu64 " %" PRIu64
            " %" PRIu64 " %" PRIu64 " %" PRIu64 " %" PRIu64 " %" PRIu64 "\n",
            stage, address(this), alloc_scans_.calls, alloc_scans_.total_nodes,
            alloc_scans_.max_nodes, alloc_scans_.max_ns,
            contiguous_scans_.calls, contiguous_scans_.total_nodes,
            contiguous_scans_.max_nodes, contiguous_scans_.max_ns);
}
#endif

void Arena::link(Block &block) noexcept {
  block.previous_free = nullptr;
  block.next = free_;
  if (free_ != nullptr) {
    free_->previous_free = &block;
  }
  free_ = &block;
}

void Arena::unlink(Block &block) noexcept {
  if (block.previous_free != nullptr) {
    block.previous_free->next = block.next;
  } else {
    free_ = block.next;
  }
  if (block.next != nullptr) {
    block.next->previous_free = block.previous_free;
  }
}

Block &Arena::split(Block &block, std::size_t size) noexcept {
  auto &tail = *make_block(offset_of(block) + size, block.size - size, size);
  block.size = size;
  if (auto *next = following(tail)) {
    next->previous_size = tail.size;
  }
  return tail;
}

void Arena::recycle(Block &block) noexcept {
  auto *merged = &block;
  if (block.previous_size != 0) {
    auto *previous = block_at(offset_of(block) - block.previous_size);
    if (previous->requested == 0) {
      unlink(*previous);
      previous->size += block.size;
      std::destroy_at(&block);
      merged = previous;
    }
  }
  if (auto *next = following(*merged);
      next != nullptr && next->requested == 0) {
    unlink(*next);
    merged->size += next->size;
    std::destroy_at(next);
  }
  if (auto *next = following(*merged)) {
    next->previous_size = merged->size;
  }
  link(*merged);
}

void *Arena::allocate(std::size_t size, Slot *slot) noexcept {
  if (size > storage_.size() - sizeof(Block)) {
    return nullptr;
  }
  collect();
  const auto needed = sizeof(Block) + aligned_up(size);
  const auto credit =
      slot == nullptr ? storage_.size() : session_limit_ - slot->charged;
  if (needed > credit) {
    return nullptr;
  }
#ifdef CORING5_M5_ARENA_AUDIT
  auto scan = ObserveScan{alloc_scans_};
#endif
  for (auto *block = free_; block != nullptr; block = block->next) {
#ifdef CORING5_M5_ARENA_AUDIT
    ++scan.nodes;
#endif
    if (block->size < needed) {
      continue;
    }
    const bool can_split = block->size - needed >= kMinBlock;
    const auto charge = can_split ? needed : block->size;
    if (charge > credit) {
      continue;
    }
    unlink(*block);
    if (can_split) {
      link(split(*block, needed));
    }
    block->requested = size;
    block->slot = slot;
    if (slot != nullptr) {
      slot->charged += charge;
    }
    ++live_blocks_;
#ifdef CORING5_M5_ARENA_AUDIT
    scan.finish();
    audit_charge(charge, slot);
#endif
    return payload(*block);
  }
  return nullptr;
}

void *Arena::resize(Block &block, std::size_t size) noexcept {
  auto *data = payload(block);
  const auto capacity = block.size - sizeof(Block);
  if (size <= capacity) {
    if (size < block.requested) {
      ::explicit_bzero(data + size, capacity - size);
      const auto needed = sizeof(Block) + aligned_up(size);
      if (block.size - needed >= kMinBlock) {
        auto &tail = split(block, needed);
        if (block.slot != nullptr) {
          block.slot->charged -= tail.size;
        }
#ifdef CORING5_M5_ARENA_AUDIT
        charged_ -= tail.size;
#endif
        recycle(tail);
      }
    }
    block.requested = size;
    return data;
  }

  // Both blocks are charged to the original owner until the copy succeeds.
  auto *replacement = allocate(size, block.slot);
  if (replacement != nullptr) {
    std::memcpy(replacement, data, block.requested);
    release(block);
  }
  return replacement;
}

void Arena::release(Block &block) noexcept {
#ifdef CORING5_M5_ARENA_AUDIT
  audit_block("release", block, nullptr, 0);
  charged_ -= block.size;
#endif
  ::explicit_bzero(payload(block), block.size - sizeof(Block));
  if (block.slot != nullptr) {
    block.slot->charged -= block.size;
    block.slot = nullptr;
  }
  block.requested = 0;
  --live_blocks_;
  recycle(block);
}

void Arena::defer(Block &block) noexcept {
  auto *head = deferred_.load(std::memory_order_relaxed);
  do {
    block.next = head;
  } while (!deferred_.compare_exchange_weak(
      head, &block, std::memory_order_release, std::memory_order_relaxed));
}

void Arena::collect() noexcept {
  if (deferred_.load(std::memory_order_relaxed) == nullptr) {
    return;
  }
  auto *block = deferred_.exchange(nullptr, std::memory_order_acquire);
  while (block != nullptr) {
    auto *next = block->next;
    release(*block);
    block = next;
  }
}

bool Arena::has_contiguous_space(std::size_t bytes) noexcept {
  collect();
#ifdef CORING5_M5_ARENA_AUDIT
  auto scan = ObserveScan{contiguous_scans_};
#endif
  for (auto *block = free_; block != nullptr; block = block->next) {
#ifdef CORING5_M5_ARENA_AUDIT
    ++scan.nodes;
#endif
    if (block->size >= bytes) {
      return true;
    }
  }
  return false;
}

Result<> Arena::reserve_worker(const OpenSslLimits &limits) noexcept {
  if (worker_mapping_ != nullptr) {
    collect();
    return {};
  }
  const auto bytes = aligned_down(limits.worker_bytes);
  auto mapping = map_arena(bytes);
  if (!mapping) {
    return std::unexpected(mapping.error());
  }
  worker_mapping_ = *mapping;
  worker_bytes_ = bytes;
  auto *storage = ::new (*mapping) std::byte[bytes];
  auto *slots = ::new (storage) Slot[limits.sessions_per_worker];
  const auto quota_bytes =
      aligned_up(limits.sessions_per_worker * sizeof(Slot));
  init({storage + quota_bytes, bytes - quota_bytes},
       {slots, limits.sessions_per_worker}, limits.session_bytes);
  return {};
}

bool Arena::reclaim_worker() noexcept {
  if (worker_mapping_ == nullptr) {
    return true;
  }
  collect();
  // A foreign free still contributes to live_blocks_ until collected here.
  // At zero, no thread can still be holding or enqueueing a worker block.
  if (live_blocks_ != 0 || ::munmap(worker_mapping_, worker_bytes_) != 0) {
    return false;
  }
  worker_mapping_ = nullptr;
  storage_ = {};
  slots_ = {};
  free_ = nullptr;
  return true;
}

namespace {

// The table and control storage stay valid through OpenSSL process cleanup.
// Workers publish and retire their own separately mapped backing storage.
constinit Arena *arenas = nullptr;
constinit OpenSslLimits worker_limits{};
constinit thread_local Arena *current_arena = nullptr;
constinit thread_local Slot *current_slot = nullptr;
constinit thread_local bool allocation_failed = false;
constinit thread_local bool in_hook = false;
constinit thread_local bool control_errors_ready = false;
#ifdef CORING5_M5_ARENA_AUDIT
struct HookAudit {
  uint64_t mallocs{0};
  uint64_t reallocs{0};
  uint64_t frees{0};
  uint64_t failures{0};
  uint64_t deferred{0};
};
constinit thread_local HookAudit hooks{};

void audit_hooks(const char *stage) noexcept {
  audit_log(false,
            "M5_HOOK %s %d %" PRIxPTR " %" PRIu64 " %" PRIu64 " %" PRIu64
            " %" PRIu64 " %" PRIu64 "\n",
            stage, ::gettid(), reinterpret_cast<std::uintptr_t>(current_arena),
            hooks.mallocs, hooks.reallocs, hooks.frees, hooks.failures,
            hooks.deferred);
  hooks = {};
}
#endif

class HookGuard {
public:
  HookGuard() noexcept { in_hook = true; }
  ~HookGuard() { in_hook = false; }
};

Block &block_for(void *ptr) noexcept {
  // A hook pointer refers to an allocated payload in our byte array. Recover
  // the header address without arithmetic relative to the OpenSSL object.
  const auto address = reinterpret_cast<std::uintptr_t>(ptr) - sizeof(Block);
  return *std::launder(reinterpret_cast<Block *>(address));
}

void *allocation_failure() noexcept {
#ifdef CORING5_M5_ARENA_AUDIT
  ++hooks.failures;
#endif
  allocation_failed = true;
  errno = ENOMEM;
  return nullptr;
}

void *pool_malloc(std::size_t size, [[maybe_unused]] const char *file,
                  [[maybe_unused]] int line) noexcept {
#ifdef CORING5_M5_ARENA_AUDIT
  ++hooks.mallocs;
#endif
  if (size == 0) {
    return nullptr;
  }
  if (in_hook) {
    return allocation_failure();
  }
  const HookGuard guard;
  if (current_arena != nullptr) {
    if (auto *data = current_arena->allocate(size, current_slot)) {
#ifdef CORING5_M5_ARENA_AUDIT
      current_arena->audit_delta("charge", data, file, line);
#endif
      return data;
    }
  }
  return allocation_failure();
}

void pool_free(void *ptr, [[maybe_unused]] const char *file,
               [[maybe_unused]] int line) noexcept {
#ifdef CORING5_M5_ARENA_AUDIT
  ++hooks.frees;
#endif
  if (ptr == nullptr) {
    return;
  }
  auto &block = block_for(ptr);
  if (in_hook || block.owner != current_arena) {
#ifdef CORING5_M5_ARENA_AUDIT
    ++hooks.deferred;
    block.owner->audit_defer(ptr, file, line);
#endif
    block.owner->defer(block);
    return;
  }
  const HookGuard guard;
  current_arena->release(block);
}

void *pool_realloc(void *ptr, std::size_t size, const char *file,
                   int line) noexcept {
#ifdef CORING5_M5_ARENA_AUDIT
  ++hooks.reallocs;
#endif
  if (ptr == nullptr) {
    return pool_malloc(size, file, line);
  }
  if (size == 0) {
    pool_free(ptr, file, line);
    return nullptr;
  }
  if (in_hook) {
    return allocation_failure();
  }
  const HookGuard guard;
  auto &block = block_for(ptr);
  if (block.owner == current_arena) {
    if (auto *data = current_arena->resize(block, size)) {
#ifdef CORING5_M5_ARENA_AUDIT
      current_arena->audit_delta(data == ptr ? "resize" : "charge", data, file,
                                 line);
#endif
      return data;
    }
  }
  return allocation_failure();
}

} // namespace

Result<> install(const OpenSslLimits &limits) noexcept {
  constexpr auto kMaxBytes =
      static_cast<std::size_t>(std::numeric_limits<std::ptrdiff_t>::max());
  constexpr auto kMinArena = sizeof(Arena) + kMinBlock;
  const auto control_bytes = aligned_down(limits.control_bytes);
  const auto worker_bytes = aligned_down(limits.worker_bytes);
  if (arenas != nullptr || control_bytes < kMinArena ||
      control_bytes > kMaxBytes) {
    return unexpected_error(Errc::InvalidArgument);
  }
  if (limits.workers == 0) {
    if (limits.worker_bytes != 0 || limits.sessions_per_worker != 0 ||
        limits.session_bytes != 0) {
      return unexpected_error(Errc::InvalidArgument);
    }
  } else {
    if (worker_bytes < kMinArena || worker_bytes > kMaxBytes ||
        limits.workers >
            (kMaxBytes - control_bytes) / (worker_bytes + sizeof(Arena)) ||
        limits.sessions_per_worker == 0 ||
        limits.sessions_per_worker >
            (worker_bytes - kMinBlock) / sizeof(Slot) ||
        limits.session_bytes < kMinBlock) {
      return unexpected_error(Errc::InvalidArgument);
    }
    const auto quota_bytes =
        aligned_up(limits.sessions_per_worker * sizeof(Slot));
    if (quota_bytes > worker_bytes - kMinBlock ||
        limits.session_bytes > worker_bytes - quota_bytes) {
      return unexpected_error(Errc::InvalidArgument);
    }
  }

  CRYPTO_malloc_fn malloc_hook = nullptr;
  CRYPTO_realloc_fn realloc_hook = nullptr;
  CRYPTO_free_fn free_hook = nullptr;
  CRYPTO_get_mem_functions(&malloc_hook, &realloc_hook, &free_hook);
  if (malloc_hook != CRYPTO_malloc || realloc_hook != CRYPTO_realloc ||
      free_hook != CRYPTO_free) {
    return unexpected_error(Errc::TlsFailure);
  }

  const auto bytes = control_bytes + limits.workers * sizeof(Arena);
  auto mapping = map_arena(bytes);
  if (!mapping) {
    return std::unexpected(mapping.error());
  }
  auto *storage = ::new (*mapping) std::byte[bytes];
  auto *table = ::new (storage) Arena[limits.workers + 1];
  const auto control_capacity = control_bytes - sizeof(Arena);
  table[0].init(
      {storage + (limits.workers + 1) * sizeof(Arena), control_capacity}, {},
      0);

  if (CRYPTO_set_mem_functions(pool_malloc, pool_realloc, pool_free) != 1) {
    ::munmap(*mapping, bytes);
    return unexpected_error(Errc::TlsFailure);
  }
#ifdef CORING5_M5_ARENA_AUDIT
  // Registered before OpenSSL initialization, so this also covers its exit
  // cleanup.
  (void)std::atexit(audit_finish);
  audit_log(false, "M5_HOOKS_INSTALLED\n");
#endif
  arenas = table;
  worker_limits = limits;
  current_arena = &table[0];
  current_arena->attached.store(true, std::memory_order_relaxed);
  return {};
}

bool on_control_thread() noexcept {
  return current_arena != nullptr && current_arena == arenas;
}

Result<> attach_control() noexcept {
  if (arenas == nullptr || current_arena != nullptr ||
      arenas[0].attached.exchange(true, std::memory_order_acquire)) {
    return unexpected_error(Errc::InvalidArgument);
  }
  current_arena = &arenas[0];
  return {};
}

Result<> prepare_control_errors() noexcept {
  if (control_errors_ready) {
    return {};
  }
  // On a cold thread, OpenSSL 4.1 allocates its TLS table and sparse array
  // before installing the ERR recursion sentinel. A failed hook has already
  // returned when libcrypto reports it, so the hook guard alone cannot stop
  // that recursion. Require room for the cold bootstrap (including arena
  // headers) before making any ERR calls. Only this thread can consume it.
  constexpr std::size_t kErrorBootstrapBytes = 16 * 1024;
  if (!current_arena->has_contiguous_space(kErrorBootstrapBytes)) {
    return unexpected_error(Errc::Overloaded, ENOMEM);
  }
  Scope scope;
  ERR_raise(ERR_LIB_SSL, ERR_R_INTERNAL_ERROR);
  const auto error = ERR_peek_last_error();
  ERR_clear_error();
  if (scope.exhausted()) {
    return unexpected_error(Errc::Overloaded, ENOMEM);
  }
  if (error != ERR_PACK(ERR_LIB_SSL, 0, ERR_R_INTERNAL_ERROR)) {
    return unexpected_error(Errc::TlsFailure);
  }
  control_errors_ready = true;
  return {};
}

void detach_control() noexcept {
  OPENSSL_thread_stop();
  control_errors_ready = false;
  current_arena->collect();
#ifdef CORING5_M5_ARENA_AUDIT
  current_arena->audit_state("control_detach");
  audit_hooks("control_detach");
#endif
  current_arena->attached.store(false, std::memory_order_release);
  current_arena = nullptr;
}

Result<> attach_worker(std::size_t worker) noexcept {
  if (current_arena != nullptr || worker >= worker_limits.workers) {
    return unexpected_error(Errc::InvalidArgument);
  }
  auto &arena = arenas[worker + 1];
  if (arena.attached.exchange(true, std::memory_order_acquire)) {
    return unexpected_error(Errc::InvalidArgument);
  }
  if (auto reserved = arena.reserve_worker(worker_limits); !reserved) {
    arena.attached.store(false, std::memory_order_release);
    return reserved;
  }
  current_arena = &arena;
#ifdef CORING5_M5_ARENA_AUDIT
  audit_log(false, "M5_OWNER %zu %d %" PRIxPTR "\n", worker, ::gettid(),
            reinterpret_cast<std::uintptr_t>(&arena));
#endif
  return {};
}

Result<bool> detach_worker() noexcept {
  if (current_arena == nullptr || on_control_thread() ||
      current_slot != nullptr ||
      std::ranges::any_of(current_arena->slots(), [](const Slot &slot) {
        return slot.claimed.load(std::memory_order_acquire);
      })) {
    return unexpected_error(Errc::InvalidArgument);
  }
  OPENSSL_thread_stop();
#ifdef CORING5_M5_ARENA_AUDIT
  current_arena->collect();
  current_arena->audit_state("thread_stop");
  audit_hooks("thread_stop");
#endif
  const bool reclaimed = current_arena->reclaim_worker();
  current_arena->attached.store(false, std::memory_order_release);
  current_arena = nullptr;
  return reclaimed;
}

bool reclaim_worker(std::size_t worker) noexcept {
  if (worker >= worker_limits.workers) {
    return true;
  }
  auto &arena = arenas[worker + 1];
  if (arena.attached.exchange(true, std::memory_order_acquire)) {
    return false;
  }
#ifdef CORING5_M5_ARENA_AUDIT
  if (arena.slots().data() != nullptr) {
    arena.collect();
    arena.audit_state("generation_retired");
  }
#endif
  const bool reclaimed = arena.reclaim_worker();
#ifdef CORING5_M5_ARENA_AUDIT
  audit_log(false, "M5_RECLAIM %zu %d %" PRIu64 " %" PRIu64 " %" PRIu64 "\n",
            worker, reclaimed, audit_events.load(std::memory_order_relaxed),
            kAuditEventLimit,
            audit_write_errors.load(std::memory_order_relaxed));
#endif
  arena.attached.store(false, std::memory_order_release);
  return reclaimed;
}

Result<Slot *> claim_slot(std::size_t index) noexcept {
  if (current_arena == nullptr || index >= current_arena->slots().size()) {
    return unexpected_error(Errc::InvalidArgument);
  }
  auto &slot = current_arena->slots()[index];
  if (slot.claimed.exchange(true, std::memory_order_acquire)) {
    return unexpected_error(Errc::Overloaded);
  }
#ifdef CORING5_M5_ARENA_AUDIT
  audit_log(true, "M5_SLOT claim %" PRIxPTR " %zu\n",
            reinterpret_cast<std::uintptr_t>(current_arena), index);
#endif
  return &slot;
}

bool on_owner_thread(const Slot &slot) noexcept {
  return current_arena == slot.owner;
}

void release_slot(Slot *slot) noexcept {
  // Library-owned allocations can outlive a session. Each keeps its original
  // quota charge until its owner processes the free.
#ifdef CORING5_M5_ARENA_AUDIT
  audit_log(true, "M5_SLOT release %" PRIxPTR " %td\n",
            reinterpret_cast<std::uintptr_t>(slot->owner),
            slot - slot->owner->slots().data());
#endif
  slot->claimed.store(false, std::memory_order_release);
}

Scope::Scope(Slot *slot) noexcept
    : previous_slot_(std::exchange(current_slot, slot)),
      previous_exhausted_(std::exchange(allocation_failed, false)) {}

Scope::~Scope() {
  current_slot = previous_slot_;
  allocation_failed |= previous_exhausted_;
}

bool Scope::exhausted() const noexcept { return allocation_failed; }

} // namespace Coring5::OpenSslMemory
