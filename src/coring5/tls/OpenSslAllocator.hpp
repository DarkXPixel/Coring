#pragma once

#include "coring5/base/Result.hpp"

#include <cstddef>

namespace Coring5 {

struct OpenSslLimits;

namespace OpenSslMemory {

struct Slot;

[[nodiscard]] Result<> install(const OpenSslLimits &limits) noexcept;
[[nodiscard]] bool on_control_thread() noexcept;
[[nodiscard]] Result<> attach_control() noexcept;
// Prime the OpenSSL error queue on the attached control thread.
[[nodiscard]] Result<> prepare_control_errors() noexcept;
void detach_control() noexcept;
[[nodiscard]] Result<> attach_worker(std::size_t worker) noexcept;
[[nodiscard]] Result<bool> detach_worker() noexcept;
[[nodiscard]] bool reclaim_worker(std::size_t worker) noexcept;
[[nodiscard]] Result<Slot *> claim_slot(std::size_t index) noexcept;
[[nodiscard]] bool on_owner_thread(const Slot &slot) noexcept;
void release_slot(Slot *slot) noexcept;

// Attribute new allocations to this slot for the duration of an OpenSSL call.
// Keep the failure flag outside OpenSSL so exhaustion remains visible even
// when the library cannot allocate an error queue entry.
class Scope {
public:
  explicit Scope(Slot *slot = nullptr) noexcept;
  Scope(const Scope &) = delete;
  Scope &operator=(const Scope &) = delete;
  ~Scope();

  [[nodiscard]] bool exhausted() const noexcept;

private:
  Slot *previous_slot_;
  bool previous_exhausted_;
};

} // namespace OpenSslMemory
} // namespace Coring5
