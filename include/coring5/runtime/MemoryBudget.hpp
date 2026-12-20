#pragma once

#include "coring5/base/MemorySize.hpp"

#include <concepts>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <type_traits>
#include <utility>

namespace Coring5 {

using MemorySize::Bytes;
using ObservationTick = uint64_t; // monotonic elapsed ticks in caller units

enum class BudgetPhase { Bootstrap, Runtime, Closing, Closed };
enum class FundingClass { Fixed, Dynamic, DedicatedProgress };
enum class ObservedPressure { Normal, High };
enum class AdmissionPressure { Normal, High, Deficit, Unavailable, Retained };
enum class TeardownOutcome { Destroyed, Retryable, Unknown, Terminal };

struct Teardown {
  TeardownOutcome outcome{TeardownOutcome::Unknown};
  Error error{};
};

struct FundingTotals {
  Bytes fixed{};
  Bytes dynamic{};
  Bytes dedicated_progress{};
};

struct AdmissionEpoch {
  uint64_t id{};
  uint64_t observation_revision{};
  uint64_t membership{};
  ObservationTick observed_at{};
  ObservationTick expires_at{}; // exclusive
  Bytes authorized{};
  Bytes granted{};
  Bytes deficit{};
  bool deficit_overflow{};
  ObservedPressure pressure{ObservedPressure::Normal};
};

struct BudgetSnapshot {
  BudgetPhase phase{BudgetPhase::Closed};
  FundingTotals funding;
  Bytes limit{};
  Bytes allowance{};
  Bytes reserved{};
  Bytes committed{};
  Bytes pending{};
  Bytes used{};
  Bytes retiring{};
  Bytes embedded_progress{};
  Bytes quarantined{};
  Bytes abandoned{}; // permanently retained, with no release capability
  std::size_t quarantine_records{};
  uint64_t revision{};
  AdmissionEpoch epoch;
  AdmissionPressure pressure{AdmissionPressure::Unavailable};
  std::optional<ObservationTick> observation_age;
  Bytes internal_available{};
  std::optional<Bytes> external_available;
  Bytes available{};
};

struct BudgetBootstrap {
  Bytes limit{};
  Bytes allowance{};
  // Pre-existing process-lifetime backing, excluding the ledger allocation.
  Bytes fixed_backing{};
  // Upper bound on the one allocation for the state and shared control block.
  // Allocator overhead beyond the allocation request belongs in allowance.
  Bytes ledger_allocation_bound{};
  // Additional physical resources only. Funded before any ordinary grant.
  Bytes dedicated_progress{};
  uint64_t membership{};
};

struct ExternalLimit {
  Bytes limit{};
  Bytes current{};
};

struct ExternalObservation {
  uint64_t membership{};
  ObservationTick observed_at{};
  ObservationTick expires_at{};
  // Raw remaining host capacity before outstanding commitments and allowance.
  // The caller supplies the complete set of finite ancestors.
  std::optional<Bytes> host_free_bytes;
  std::span<const ExternalLimit> ancestors;
  ObservedPressure pressure{ObservedPressure::Normal};
};

struct BudgetState;
class ProcessMemoryBudget;
class BackingCharge;

class ObservationBasis {
  friend class ProcessMemoryBudget;

  std::weak_ptr<BudgetState> state_;
  uint64_t revision_{};
  uint64_t epoch_{};
  uint64_t membership_{};
};

// Keeps accounting alive through late administrative confirmation. Each
// incarnation can be confirmed once, including after reuse of its slot.
class QuarantineTicket {
public:
  QuarantineTicket(QuarantineTicket &&) noexcept = default;
  QuarantineTicket &operator=(QuarantineTicket &&) = delete;

  // Trusted completion from the physical owner for this exact incarnation.
  // A stale ticket never invokes a teardown or acts on a replacement record.
  [[nodiscard]] Result<void> reconcile(Teardown completion) const noexcept;

private:
  friend class BackingCharge;
  QuarantineTicket(std::shared_ptr<BudgetState> state, std::size_t slot,
                   uint64_t incarnation) noexcept;

  std::shared_ptr<BudgetState> state_;
  std::size_t slot_;
  uint64_t incarnation_;
};

class Reservation {
public:
  Reservation() noexcept = default;
  Reservation(Reservation &&other) noexcept;
  Reservation &operator=(Reservation &&other) noexcept;
  ~Reservation();

  [[nodiscard]] Bytes bytes() const noexcept { return bytes_; }
  [[nodiscard]] FundingClass funding() const noexcept { return funding_; }
  // Split before creating backing. Equal size transfers the entire reservation.
  [[nodiscard]] Result<Reservation> split(Bytes bytes) noexcept;
  void cancel() noexcept;
  // Call only once this token's entire backing has been created. The
  // transition is infallible and allocates no metadata.
  [[nodiscard]] BackingCharge materialize() && noexcept;

private:
  friend class ProcessMemoryBudget;
  Reservation(std::shared_ptr<BudgetState> state, FundingClass funding,
              Bytes bytes) noexcept;

  std::shared_ptr<BudgetState> state_;
  Bytes bytes_{};
  FundingClass funding_{FundingClass::Fixed};
};

class BackingCharge {
public:
  BackingCharge(BackingCharge &&other) noexcept;
  // An owner must resolve existing backing before replacing its charge.
  BackingCharge &operator=(BackingCharge &&) = delete;
  ~BackingCharge();

  [[nodiscard]] Bytes bytes() const noexcept { return bytes_; }
  [[nodiscard]] FundingClass funding() const noexcept { return funding_; }

  [[nodiscard]] Result<void> set_used(Bytes bytes) noexcept;
  [[nodiscard]] Result<void> set_embedded_progress(Bytes bytes) noexcept;
  void retire() noexcept;

  // The exclusive physical owner supplies the teardown of this backing. The
  // callback runs outside the accounting lock and must not reenter this token.
  // Failed teardown preserves the charge. Retry policy belongs to the owner.
  template <class Destroy>
    requires std::is_nothrow_invocable_r_v<Teardown, Destroy>
  [[nodiscard]] Result<Teardown> destroy(Destroy &&teardown) noexcept {
    if (!state_ || failed_) {
      return unexpected_error(Errc::InvalidArgument);
    }
    const Teardown outcome = std::invoke(std::forward<Destroy>(teardown));
    finish_teardown(outcome);
    return outcome;
  }

  // Transfers failed teardown to a bounded record. On failure this token
  // still owns the credit and can be retained for later reconciliation.
  [[nodiscard]] Result<QuarantineTicket> quarantine() noexcept;

  // For a trusted late completion, including when quarantine was unavailable.
  [[nodiscard]] Result<void> reconcile(Teardown completion) noexcept;

private:
  friend class Reservation;
  BackingCharge(std::shared_ptr<BudgetState> state, FundingClass funding,
                Bytes bytes) noexcept;
  void finish_teardown(Teardown outcome) noexcept;
  void release_confirmed() noexcept;

  std::shared_ptr<BudgetState> state_;
  Bytes bytes_{};
  Bytes used_{};
  Bytes embedded_{};
  FundingClass funding_;
  bool retiring_{};
  std::optional<Teardown> failed_;
};

struct OrdinaryReservations {
  Reservation fixed;
  Reservation dynamic;
};

struct BudgetLayout {
  std::size_t state_bytes{};
  std::size_t state_alignment{};
  std::size_t quarantine_record_bytes{};
};

class ProcessMemoryBudget {
public:
  static constexpr std::size_t quarantine_capacity = 8;
  static constexpr std::size_t max_ancestors = 64;

  // Bootstrap returns any dedicated funding directly to its designated owner.
  // Nonzero funding requires an empty destination. Ordinary grants cannot
  // access this credit once the ledger has been created.
  [[nodiscard]] static Result<ProcessMemoryBudget>
  create(BudgetBootstrap policy, Reservation *progress = nullptr) noexcept;
  [[nodiscard]] static BudgetLayout layout() noexcept;

  ProcessMemoryBudget(ProcessMemoryBudget &&) noexcept = default;
  ProcessMemoryBudget &operator=(ProcessMemoryBudget &&) = delete;
  ~ProcessMemoryBudget();

  [[nodiscard]] Result<OrdinaryReservations>
  reserve(Bytes fixed, Bytes dynamic, ObservationTick now) const noexcept;
  [[nodiscard]] Result<void> enter_runtime(Bytes limit,
                                           Bytes mandatory_remaining,
                                           ObservationTick now) const noexcept;
  void begin_close() const noexcept;
  [[nodiscard]] Result<void> finish_close() const noexcept;

  // Capture before sampling. Success requires an unchanged publication
  // revision. Failure can invalidate the captured epoch and membership even
  // after financial changes. Recovery requires a basis captured after failure.
  [[nodiscard]] ObservationBasis capture_observation() const noexcept;
  [[nodiscard]] Result<void> observe(const ObservationBasis &basis,
                                     ExternalObservation sample,
                                     ObservationTick now) const noexcept;
  [[nodiscard]] Result<void>
  observation_unavailable(const ObservationBasis &basis) const noexcept;
  [[nodiscard]] Result<void>
  change_membership(uint64_t revision) const noexcept;
  [[nodiscard]] BudgetSnapshot snapshot(ObservationTick now) const noexcept;

private:
  explicit ProcessMemoryBudget(std::shared_ptr<BudgetState> state) noexcept;

  std::shared_ptr<BudgetState> state_;
};

} // namespace Coring5
