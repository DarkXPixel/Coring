#include "coring5/runtime/MemoryBudget.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <limits>
#include <mutex>
#include <new>

namespace Coring5 {
namespace {

using MemorySize::saturating_sub;
constexpr auto max_counter = std::numeric_limits<uint64_t>::max();

struct BackingRecord {
  Bytes bytes{};
  Bytes used{};
  Bytes embedded{};
  FundingClass funding{FundingClass::Fixed};
};

struct QuarantineRecord {
  BackingRecord backing;
  uint64_t incarnation{};
  Teardown failure;
};

// allocate_shared rebinds this to the actual storage layout. Check its
// allocation request against the pre-funded bound before touching the heap.
template <class T> struct LedgerAllocator {
  using value_type = T;

  explicit LedgerAllocator(Bytes bound) noexcept : bound_bytes(bound) {}
  template <class U>
  LedgerAllocator(const LedgerAllocator<U> &other) noexcept
      : bound_bytes(other.bound_bytes) {}

  T *allocate(std::size_t count) {
    if (count > bound_bytes / sizeof(T)) {
      throw std::bad_alloc{};
    }
    return std::allocator<T>{}.allocate(count);
  }

  void deallocate(T *p, std::size_t count) noexcept {
    std::allocator<T>{}.deallocate(p, count);
  }

  bool operator==(const LedgerAllocator &) const noexcept = default;
  Bytes bound_bytes;
};

bool admits(BudgetPhase phase) noexcept {
  return phase == BudgetPhase::Bootstrap || phase == BudgetPhase::Runtime;
}

} // namespace

struct BudgetState {
  BudgetState(BudgetBootstrap policy, Bytes fixed_bytes, Bytes reserved_bytes) {
    totals.phase = BudgetPhase::Bootstrap;
    totals.funding = {fixed_bytes, 0, policy.dedicated_progress};
    totals.limit = policy.limit;
    totals.allowance = policy.allowance;
    totals.reserved = reserved_bytes;
    totals.committed = fixed_bytes;
    totals.pending = policy.dedicated_progress;
    totals.revision = 1;
    totals.epoch.membership = policy.membership;
    membership = policy.membership;
  }

  // Every method below runs under mutex. The token fields are exclusively
  // owned by their callers. Only aggregate state and receipts are shared.
  void revise() noexcept {
    if (totals.revision < max_counter) {
      ++totals.revision;
    }
  }

  Bytes &funding(FundingClass kind) noexcept {
    switch (kind) {
    case FundingClass::Fixed:
      return totals.funding.fixed;
    case FundingClass::Dynamic:
      return totals.funding.dynamic;
    case FundingClass::DedicatedProgress:
      return totals.funding.dedicated_progress;
    }
    std::unreachable();
  }

  void cancel(FundingClass kind, Bytes bytes) noexcept {
    // All subtractions spend credits exclusively owned by the caller.
    totals.pending -= bytes;
    totals.reserved -= bytes;
    funding(kind) -= bytes;
    revise();
  }

  void retire(Bytes bytes, bool &retiring) noexcept {
    if (!retiring) {
      totals.retiring += bytes;
      retiring = true;
    }
  }

  void release(BackingRecord record, bool retiring) noexcept {
    totals.committed -= record.bytes;
    totals.reserved -= record.bytes;
    totals.used -= record.used;
    totals.embedded_progress -= record.embedded;
    funding(record.funding) -= record.bytes;
    if (retiring) {
      totals.retiring -= record.bytes;
    }
    revise();
  }

  void invalidate_observation() noexcept {
    observation_valid = false;
    // A successful sample already in flight cannot reopen admission.
    revise();
  }

  void advance_time(ObservationTick now) noexcept {
    watermark = std::max(watermark, now);
  }

  bool fresh() const noexcept {
    return observation_valid && totals.revision != max_counter &&
           watermark < totals.epoch.expires_at;
  }

  AdmissionPressure pressure() const noexcept {
    if (totals.abandoned != 0) {
      return AdmissionPressure::Retained;
    }
    if (!fresh()) {
      return AdmissionPressure::Unavailable;
    }
    if (totals.epoch.deficit != 0) {
      return AdmissionPressure::Deficit;
    }
    return totals.epoch.pressure == ObservedPressure::High
               ? AdmissionPressure::High
               : AdmissionPressure::Normal;
  }

  Bytes internal_available() const noexcept {
    return saturating_sub(saturating_sub(totals.limit, totals.reserved),
                          totals.allowance);
  }

  Bytes epoch_remaining() const noexcept {
    return totals.epoch.authorized - totals.epoch.granted;
  }

  Bytes available() const noexcept {
    if (!admits(totals.phase) || pressure() != AdmissionPressure::Normal) {
      return 0;
    }
    return std::min(internal_available(), epoch_remaining());
  }

  void close_admission() noexcept {
    if (admits(totals.phase)) {
      totals.phase = BudgetPhase::Closing;
      revise();
    }
  }

  std::mutex mutex;
  BudgetSnapshot totals;
  std::array<QuarantineRecord, ProcessMemoryBudget::quarantine_capacity>
      records;
  uint64_t membership{};
  uint64_t last_incarnation{};
  ObservationTick watermark{};
  bool observation_valid{};
};

Reservation::Reservation(std::shared_ptr<BudgetState> state,
                         FundingClass funding, Bytes bytes) noexcept
    : state_(std::move(state)), bytes_(bytes), funding_(funding) {}

Reservation::Reservation(Reservation &&other) noexcept
    : state_(std::move(other.state_)), bytes_(std::exchange(other.bytes_, 0)),
      funding_(other.funding_) {}

Reservation &Reservation::operator=(Reservation &&other) noexcept {
  if (this != &other) {
    cancel();
    state_ = std::move(other.state_);
    bytes_ = std::exchange(other.bytes_, 0);
    funding_ = other.funding_;
  }
  return *this;
}

Reservation::~Reservation() { cancel(); }

void Reservation::cancel() noexcept {
  if (state_) {
    {
      const std::lock_guard lock(state_->mutex);
      state_->cancel(funding_, std::exchange(bytes_, 0));
    }
    state_.reset();
  }
}

Result<Reservation> Reservation::split(Bytes bytes) noexcept {
  if (bytes == 0 || bytes > bytes_) {
    return unexpected_error(Errc::InvalidArgument);
  }
  if (bytes == bytes_) {
    return Reservation(std::move(*this));
  }
  bytes_ -= bytes;
  return Reservation(state_, funding_, bytes);
}

BackingCharge Reservation::materialize() && noexcept {
  if (state_) {
    const std::lock_guard lock(state_->mutex);
    state_->totals.pending -= bytes_;
    // Both subtotals are bounded by reserved. This moves existing credit.
    state_->totals.committed += bytes_;
    state_->revise();
  }
  return BackingCharge(std::move(state_), funding_, std::exchange(bytes_, 0));
}

BackingCharge::BackingCharge(std::shared_ptr<BudgetState> state,
                             FundingClass funding, Bytes bytes) noexcept
    : state_(std::move(state)), bytes_(bytes), funding_(funding) {}

BackingCharge::BackingCharge(BackingCharge &&other) noexcept
    : state_(std::move(other.state_)), bytes_(std::exchange(other.bytes_, 0)),
      used_(std::exchange(other.used_, 0)),
      embedded_(std::exchange(other.embedded_, 0)), funding_(other.funding_),
      retiring_(std::exchange(other.retiring_, false)),
      failed_(std::exchange(other.failed_, std::nullopt)) {}

BackingCharge::~BackingCharge() {
  if (state_) {
    const std::lock_guard lock(state_->mutex);
    // Publish retirement and terminal retention together. Admission observes
    // both or neither, even when no quarantine slot is available.
    state_->retire(bytes_, retiring_);
    state_->totals.abandoned += bytes_;
    state_->revise();
  }
}

Result<void> BackingCharge::set_used(Bytes bytes) noexcept {
  if (!state_ || failed_ || bytes > bytes_) {
    return unexpected_error(Errc::InvalidArgument);
  }
  const std::lock_guard lock(state_->mutex);
  state_->totals.used -= used_;
  state_->totals.used += bytes;
  used_ = bytes;
  return {};
}

Result<void> BackingCharge::set_embedded_progress(Bytes bytes) noexcept {
  if (!state_ || failed_ || funding_ == FundingClass::DedicatedProgress ||
      bytes > bytes_) {
    return unexpected_error(Errc::InvalidArgument);
  }
  const std::lock_guard lock(state_->mutex);
  state_->totals.embedded_progress -= embedded_;
  state_->totals.embedded_progress += bytes;
  embedded_ = bytes;
  return {};
}

void BackingCharge::retire() noexcept {
  if (state_ && !retiring_) {
    const std::lock_guard lock(state_->mutex);
    state_->retire(bytes_, retiring_);
  }
}

void BackingCharge::finish_teardown(Teardown outcome) noexcept {
  if (outcome.outcome == TeardownOutcome::Destroyed) {
    release_confirmed();
  } else {
    failed_ = outcome;
    retire();
  }
}

void BackingCharge::release_confirmed() noexcept {
  {
    const std::lock_guard lock(state_->mutex);
    state_->release({bytes_, used_, embedded_, funding_}, retiring_);
  }
  bytes_ = 0;
  used_ = 0;
  embedded_ = 0;
  retiring_ = false;
  failed_.reset();
  state_.reset();
}

Result<void> BackingCharge::reconcile(Teardown completion) noexcept {
  if (!state_ || !failed_ || completion.outcome != TeardownOutcome::Destroyed) {
    return unexpected_error(Errc::InvalidArgument);
  }
  release_confirmed();
  return {};
}

Result<QuarantineTicket> BackingCharge::quarantine() noexcept {
  if (!state_ || !failed_) {
    return unexpected_error(Errc::InvalidArgument);
  }
  std::size_t slot = 0;
  uint64_t incarnation = 0;
  {
    const std::lock_guard lock(state_->mutex);
    const auto free =
        std::ranges::find_if(state_->records, [](const auto &record) {
          return record.incarnation == 0;
        });
    if (free == state_->records.end() ||
        state_->last_incarnation == max_counter) {
      return unexpected_error(Errc::NoBuffers);
    }
    slot = static_cast<std::size_t>(free - state_->records.begin());
    incarnation = ++state_->last_incarnation;
    *free = {{bytes_, used_, embedded_, funding_}, incarnation, *failed_};
    state_->totals.quarantined += bytes_;
    ++state_->totals.quarantine_records;
  }
  bytes_ = 0;
  used_ = 0;
  embedded_ = 0;
  retiring_ = false;
  failed_.reset();
  return QuarantineTicket(std::move(state_), slot, incarnation);
}

QuarantineTicket::QuarantineTicket(std::shared_ptr<BudgetState> state,
                                   std::size_t slot,
                                   uint64_t incarnation) noexcept
    : state_(std::move(state)), slot_(slot), incarnation_(incarnation) {}

Result<void> QuarantineTicket::reconcile(Teardown completion) const noexcept {
  if (!state_ || completion.outcome != TeardownOutcome::Destroyed) {
    return unexpected_error(Errc::InvalidArgument);
  }
  const std::lock_guard lock(state_->mutex);
  auto &record = state_->records[slot_];
  if (record.incarnation != incarnation_) {
    return unexpected_error(Errc::Canceled);
  }
  state_->release(record.backing, true);
  state_->totals.quarantined -= record.backing.bytes;
  --state_->totals.quarantine_records;
  record = {};
  return {};
}

ProcessMemoryBudget::ProcessMemoryBudget(
    std::shared_ptr<BudgetState> state) noexcept
    : state_(std::move(state)) {}

Result<ProcessMemoryBudget>
ProcessMemoryBudget::create(BudgetBootstrap policy,
                            Reservation *progress) noexcept {
  if (policy.limit == 0 ||
      policy.ledger_allocation_bound < sizeof(BudgetState) ||
      (policy.dedicated_progress != 0 && progress == nullptr) ||
      (progress != nullptr && progress->bytes() != 0)) {
    return unexpected_error(Errc::InvalidArgument);
  }
  const auto fixed =
      MemorySize::add(policy.fixed_backing, policy.ledger_allocation_bound);
  if (!fixed) {
    return std::unexpected(fixed.error());
  }
  const auto reserved = MemorySize::add(*fixed, policy.dedicated_progress);
  if (!reserved) {
    return std::unexpected(reserved.error());
  }
  if (policy.allowance > policy.limit ||
      *reserved > policy.limit - policy.allowance) {
    return unexpected_error(Errc::Overloaded);
  }
  try {
    auto state = std::allocate_shared<BudgetState>(
        LedgerAllocator<BudgetState>{policy.ledger_allocation_bound}, policy,
        *fixed, *reserved);
    if (policy.dedicated_progress != 0) {
      *progress = Reservation(state, FundingClass::DedicatedProgress,
                              policy.dedicated_progress);
    }
    return ProcessMemoryBudget(std::move(state));
  } catch (const std::bad_alloc &) {
    return unexpected_error(Errc::NoBuffers, ENOMEM);
  }
}

BudgetLayout ProcessMemoryBudget::layout() noexcept {
  return {sizeof(BudgetState), alignof(BudgetState), sizeof(QuarantineRecord)};
}

ProcessMemoryBudget::~ProcessMemoryBudget() {
  if (state_) {
    const std::lock_guard lock(state_->mutex);
    state_->close_admission();
    state_->totals.phase = BudgetPhase::Closed;
  }
}

Result<OrdinaryReservations>
ProcessMemoryBudget::reserve(Bytes fixed, Bytes dynamic,
                             ObservationTick now) const noexcept {
  if (!state_) {
    return unexpected_error(Errc::Shutdown);
  }
  const auto total = MemorySize::add(fixed, dynamic);
  if (!total) {
    return std::unexpected(total.error());
  }
  if (*total == 0) {
    return unexpected_error(Errc::InvalidArgument);
  }
  const std::lock_guard lock(state_->mutex);
  state_->advance_time(now);
  auto &totals = state_->totals;
  if (!admits(totals.phase)) {
    return unexpected_error(Errc::Shutdown);
  }
  if (*total > state_->available()) {
    return unexpected_error(Errc::Overloaded);
  }
  // available bounds the sum by L - R - E and by A_e - G_e. Each class
  // and pending are subsets of R, so their increments are also safe.
  totals.reserved += *total;
  totals.pending += *total;
  totals.funding.fixed += fixed;
  totals.funding.dynamic += dynamic;
  totals.epoch.granted += *total;
  state_->revise();
  return OrdinaryReservations{
      fixed == 0 ? Reservation{}
                 : Reservation(state_, FundingClass::Fixed, fixed),
      dynamic == 0 ? Reservation{}
                   : Reservation(state_, FundingClass::Dynamic, dynamic)};
}

Result<void>
ProcessMemoryBudget::enter_runtime(Bytes limit, Bytes mandatory_remaining,
                                   ObservationTick now) const noexcept {
  if (!state_) {
    return unexpected_error(Errc::Shutdown);
  }
  if (limit == 0) {
    return unexpected_error(Errc::InvalidArgument);
  }
  const std::lock_guard lock(state_->mutex);
  state_->advance_time(now);
  auto &totals = state_->totals;
  if (totals.phase != BudgetPhase::Bootstrap) {
    return unexpected_error(Errc::InvalidArgument);
  }
  const Bytes candidate = std::min(totals.limit, limit);
  if (totals.allowance > candidate ||
      totals.reserved > candidate - totals.allowance ||
      mandatory_remaining > candidate - totals.allowance - totals.reserved ||
      state_->pressure() != AdmissionPressure::Normal ||
      mandatory_remaining > state_->epoch_remaining()) {
    return unexpected_error(Errc::Overloaded);
  }
  totals.limit = candidate;
  totals.phase = BudgetPhase::Runtime;
  state_->revise();
  return {};
}

void ProcessMemoryBudget::begin_close() const noexcept {
  if (state_) {
    const std::lock_guard lock(state_->mutex);
    state_->close_admission();
  }
}

Result<void> ProcessMemoryBudget::finish_close() const noexcept {
  if (!state_) {
    return unexpected_error(Errc::Shutdown);
  }
  const std::lock_guard lock(state_->mutex);
  if (admits(state_->totals.phase)) {
    return unexpected_error(Errc::InvalidArgument);
  }
  state_->totals.phase = BudgetPhase::Closed;
  return {};
}

ObservationBasis ProcessMemoryBudget::capture_observation() const noexcept {
  ObservationBasis basis;
  if (state_) {
    const std::lock_guard lock(state_->mutex);
    basis.state_ = state_;
    basis.revision_ = state_->totals.revision;
    basis.epoch_ = state_->totals.epoch.id;
    basis.membership_ = state_->membership;
  }
  return basis;
}

Result<void> ProcessMemoryBudget::observe(const ObservationBasis &basis,
                                          ExternalObservation sample,
                                          ObservationTick now) const noexcept {
  if (!state_) {
    return unexpected_error(Errc::Shutdown);
  }
  const auto source = basis.state_.lock();
  const std::lock_guard lock(state_->mutex);
  auto &totals = state_->totals;
  if (!admits(totals.phase)) {
    return unexpected_error(Errc::Shutdown);
  }
  if (source != state_ || basis.epoch_ != totals.epoch.id ||
      basis.membership_ != state_->membership) {
    return unexpected_error(Errc::Canceled);
  }
  if (sample.membership != basis.membership_) {
    return unexpected_error(Errc::InvalidArgument);
  }
  state_->advance_time(now);
  if (!sample.host_free_bytes || sample.ancestors.size() > max_ancestors ||
      sample.observed_at > now || sample.expires_at <= state_->watermark ||
      (totals.epoch.id != 0 &&
       sample.observed_at <= totals.epoch.observed_at) ||
      (sample.pressure != ObservedPressure::Normal &&
       sample.pressure != ObservedPressure::High)) {
    state_->invalidate_observation();
    return unexpected_error(Errc::InvalidArgument);
  }
  // Financial changes prevent publication but cannot hide a failed sample
  // for the same epoch and membership.
  if (basis.revision_ != totals.revision || totals.revision == max_counter) {
    return unexpected_error(Errc::Canceled);
  }

  AdmissionEpoch epoch{
      .id = totals.epoch.id + 1, // epoch advances at most once per revision
      .observation_revision = basis.revision_,
      .membership = state_->membership,
      .observed_at = sample.observed_at,
      .expires_at = sample.expires_at,
      .authorized = max_counter,
      .pressure = sample.pressure,
  };
  // R + E is bounded by the current internal ceiling. With O_i = 0,
  // the full commitment is withheld at every applicable external boundary.
  const Bytes obligations = totals.reserved + totals.allowance;
  const auto constrain = [&](ExternalLimit reading) {
    const Bytes headroom = saturating_sub(reading.limit, reading.current);
    const Bytes over_limit = saturating_sub(reading.current, reading.limit);
    epoch.authorized =
        std::min(epoch.authorized, saturating_sub(headroom, obligations));
    const auto deficit =
        MemorySize::add(over_limit, saturating_sub(obligations, headroom));
    epoch.deficit = std::max(epoch.deficit, deficit.value_or(max_counter));
    epoch.deficit_overflow |= !deficit.has_value();
  };
  constrain({*sample.host_free_bytes, 0});
  for (const auto reading : sample.ancestors) {
    constrain(reading);
  }
  totals.epoch = epoch;
  state_->observation_valid = true;
  state_->revise();
  return {};
}

Result<void> ProcessMemoryBudget::observation_unavailable(
    const ObservationBasis &basis) const noexcept {
  if (!state_) {
    return unexpected_error(Errc::Shutdown);
  }
  const auto source = basis.state_.lock();
  const std::lock_guard lock(state_->mutex);
  if (!admits(state_->totals.phase)) {
    return unexpected_error(Errc::Shutdown);
  }
  if (source != state_ || basis.epoch_ != state_->totals.epoch.id ||
      basis.membership_ != state_->membership) {
    return unexpected_error(Errc::Canceled);
  }
  state_->invalidate_observation();
  return {};
}

Result<void>
ProcessMemoryBudget::change_membership(uint64_t revision) const noexcept {
  if (!state_) {
    return unexpected_error(Errc::Shutdown);
  }
  const std::lock_guard lock(state_->mutex);
  if (!admits(state_->totals.phase)) {
    return unexpected_error(Errc::Shutdown);
  }
  if (revision <= state_->membership) {
    return unexpected_error(Errc::InvalidArgument);
  }
  state_->membership = revision;
  state_->invalidate_observation();
  return {};
}

BudgetSnapshot
ProcessMemoryBudget::snapshot(ObservationTick now) const noexcept {
  if (!state_) {
    return {};
  }
  const std::lock_guard lock(state_->mutex);
  state_->advance_time(now);
  auto snapshot = state_->totals;
  snapshot.pressure = state_->pressure();
  snapshot.internal_available = state_->internal_available();
  snapshot.available = state_->available();
  if (snapshot.epoch.id != 0) {
    snapshot.observation_age = state_->watermark - snapshot.epoch.observed_at;
  }
  if (state_->fresh()) {
    snapshot.external_available = state_->epoch_remaining();
  }
  return snapshot;
}

} // namespace Coring5
