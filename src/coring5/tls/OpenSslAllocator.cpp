#include "OpenSslAllocator.hpp"

#include "coring5/tls/OpenSsl.hpp"

#include <openssl/crypto.h>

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

namespace Coring5::OpenSslMemory {

class Arena;

struct Slot {
  Arena *owner{nullptr};
  std::size_t charged{0};
  std::atomic<bool> claimed{false};
};

namespace {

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
  Result<> reserve_worker(const OpenSslLimits &limits) noexcept;
  bool reclaim_worker() noexcept;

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
};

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
  for (auto *block = free_; block != nullptr; block = block->next) {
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

Block &block_for(void *ptr) noexcept {
  // A hook pointer refers to an allocated payload in our byte array. Recover
  // the header address without arithmetic relative to the OpenSSL object.
  const auto address = reinterpret_cast<std::uintptr_t>(ptr) - sizeof(Block);
  return *std::launder(reinterpret_cast<Block *>(address));
}

void *allocation_failure() noexcept {
  allocation_failed = true;
  errno = ENOMEM;
  return nullptr;
}

void *pool_malloc(std::size_t size, const char *, int) noexcept {
  if (size == 0) {
    return nullptr;
  }
  if (current_arena != nullptr) {
    if (auto *data = current_arena->allocate(size, current_slot)) {
      return data;
    }
  }
  return allocation_failure();
}

void pool_free(void *ptr, const char *, int) noexcept {
  if (ptr == nullptr) {
    return;
  }
  auto &block = block_for(ptr);
  if (block.owner == current_arena) {
    current_arena->release(block);
  } else {
    block.owner->defer(block);
  }
}

void *pool_realloc(void *ptr, std::size_t size, const char *file,
                   int line) noexcept {
  if (ptr == nullptr) {
    return pool_malloc(size, file, line);
  }
  if (size == 0) {
    pool_free(ptr, file, line);
    return nullptr;
  }
  auto &block = block_for(ptr);
  if (block.owner == current_arena) {
    if (auto *data = current_arena->resize(block, size)) {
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

void detach_control() noexcept {
  OPENSSL_thread_stop();
  current_arena->collect();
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
  const bool reclaimed = arena.reclaim_worker();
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
  return &slot;
}

bool on_owner_thread(const Slot &slot) noexcept {
  return current_arena == slot.owner;
}

void release_slot(Slot *slot) noexcept {
  // Library-owned allocations can outlive a session. Each keeps its original
  // quota charge until its owner processes the free.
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
