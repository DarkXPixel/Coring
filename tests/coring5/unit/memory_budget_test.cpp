#include "coring5/runtime/MemoryBudget.hpp"

#include <array>
#include <barrier>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <gtest/gtest.h>
#include <limits>
#include <new>
#include <thread>

namespace {
thread_local bool allocation_probe = false;
thread_local bool refuse_allocation = false;
thread_local std::size_t allocation_calls = 0;
thread_local std::size_t allocation_bytes = 0;
} // namespace

extern "C" void *__real__Znwm(std::size_t bytes);
extern "C" void *__wrap__Znwm(std::size_t bytes) {
  if (allocation_probe) {
    ++allocation_calls;
    allocation_bytes = bytes;
  }
  if (refuse_allocation) {
    throw std::bad_alloc{};
  }
  return __real__Znwm(bytes);
}

namespace Coring5 {
namespace {

constexpr Bytes ledger_bound = 1024;
constexpr Bytes max_bytes = std::numeric_limits<Bytes>::max();
constexpr Teardown destroyed{TeardownOutcome::Destroyed, {Errc::Ok, 0}};
constexpr Teardown unknown{TeardownOutcome::Unknown, {Errc::Internal, EIO}};

BudgetBootstrap policy(Bytes capacity, Bytes allowance = 0,
                       Bytes progress = 0) {
  return {ledger_bound + capacity, allowance, 0, ledger_bound, progress, 1};
}

Result<void> observe(ProcessMemoryBudget &budget, ObservationTick tick,
                     Bytes host = max_bytes,
                     std::span<const ExternalLimit> ancestors = {},
                     ObservedPressure pressure = ObservedPressure::Normal) {
  return budget.observe(budget.capture_observation(),
                        {1, tick, tick + 10, host, ancestors, pressure}, tick);
}

void conservation(const BudgetSnapshot &s) {
  EXPECT_EQ(s.reserved,
            s.funding.fixed + s.funding.dynamic + s.funding.dedicated_progress);
  EXPECT_EQ(s.reserved, s.committed + s.pending);
  EXPECT_LE(s.used, s.committed);
  EXPECT_LE(s.retiring, s.committed);
  EXPECT_LE(s.quarantined + s.abandoned, s.retiring);
  EXPECT_LE(s.embedded_progress, s.committed);
  EXPECT_LE(s.epoch.granted, s.epoch.authorized);
  EXPECT_LE(s.reserved, s.limit - s.allowance);
}

TEST(MemoryBudget, ExactBoundaryAndAtomicClasses) {
  auto budget = ProcessMemoryBudget::create(policy(108, 8));
  ASSERT_TRUE(budget);
  EXPECT_EQ(budget->reserve(1, 0, 0).error_or(Error{Errc::Ok}).code,
            Errc::Overloaded);
  ASSERT_TRUE(observe(*budget, 1));
  EXPECT_EQ(budget->reserve(max_bytes, 1, 1).error_or(Error{Errc::Ok}).code,
            Errc::TooLarge);
  EXPECT_EQ(budget->reserve(40, 61, 1).error_or(Error{Errc::Ok}).code,
            Errc::Overloaded);
  const auto rejected = budget->snapshot(1);
  EXPECT_EQ(rejected.reserved, ledger_bound);
  EXPECT_EQ(rejected.pending, 0);
  EXPECT_EQ(rejected.epoch.granted, 0);
  auto grant = budget->reserve(40, 60, 1);
  ASSERT_TRUE(grant);
  EXPECT_EQ(budget->reserve(0, 1, 1).error_or(Error{Errc::Ok}).code,
            Errc::Overloaded);
  const auto exact = budget->snapshot(1);
  EXPECT_EQ(exact.funding.fixed, ledger_bound + 40);
  EXPECT_EQ(exact.funding.dynamic, 60);
  EXPECT_EQ(exact.pending, 100);
  EXPECT_EQ(exact.epoch.granted, 100);
  conservation(exact);
}

TEST(MemoryBudget, StartupAndProtectedFunding) {
  EXPECT_EQ(ProcessMemoryBudget::create(policy(100, 4, 20))
                .error_or(Error{Errc::Ok})
                .code,
            Errc::InvalidArgument);
  Reservation progress;
  auto budget = ProcessMemoryBudget::create(policy(100, 4, 20), &progress);
  ASSERT_TRUE(budget);
  EXPECT_EQ(progress.bytes(), 20);
  EXPECT_EQ(ProcessMemoryBudget::create(policy(100, 4, 20), &progress)
                .error_or(Error{Errc::Ok})
                .code,
            Errc::InvalidArgument);
  ASSERT_TRUE(observe(*budget, 1, max_bytes, {}, ObservedPressure::High));
  EXPECT_EQ(budget->reserve(0, 1, 1).error_or(Error{Errc::Ok}).code,
            Errc::Overloaded);
  auto protected_backing = std::move(progress).materialize();
  EXPECT_FALSE(protected_backing.set_embedded_progress(1));
  ASSERT_TRUE(observe(*budget, 2));
  EXPECT_EQ(budget->reserve(0, 77, 2).error_or(Error{Errc::Ok}).code,
            Errc::Overloaded);
  auto ordinary = budget->reserve(76, 0, 2);
  ASSERT_TRUE(ordinary);
  auto backing = std::move(ordinary->fixed).materialize();
  EXPECT_FALSE(backing.set_embedded_progress(77));
  ASSERT_TRUE(backing.set_embedded_progress(12));
  const auto before = budget->snapshot(2);
  EXPECT_EQ(before.embedded_progress, 12);
  EXPECT_EQ(before.funding.dedicated_progress, 20);
  EXPECT_EQ(before.reserved, ledger_bound + 96);
  EXPECT_EQ(budget->enter_runtime(ledger_bound + 99, 0, 2)
                .error_or(Error{Errc::Ok})
                .code,
            Errc::Overloaded);
  EXPECT_EQ(budget->enter_runtime(ledger_bound + 100, 1, 2)
                .error_or(Error{Errc::Ok})
                .code,
            Errc::Overloaded);
  ASSERT_TRUE(budget->enter_runtime(ledger_bound + 100, 0, 2));
  EXPECT_EQ(budget->snapshot(2).phase, BudgetPhase::Runtime);
  EXPECT_EQ(budget->snapshot(2).committed, before.committed);
  ASSERT_TRUE(backing.destroy([] noexcept { return destroyed; }));
  ASSERT_TRUE(protected_backing.destroy([] noexcept { return destroyed; }));
  conservation(budget->snapshot(2));
}

TEST(MemoryBudget, NearLimitWithoutAllocatingBacking) {
  BudgetBootstrap boot{max_bytes, 1, 0, ledger_bound, 0, 1};
  auto budget = ProcessMemoryBudget::create(boot);
  ASSERT_TRUE(budget);
  ASSERT_TRUE(observe(*budget, 1));
  const Bytes headroom = max_bytes - 1 - ledger_bound;
  EXPECT_EQ(budget->reserve(0, headroom + 1, 1).error_or(Error{Errc::Ok}).code,
            Errc::Overloaded);
  auto grant = budget->reserve(0, headroom, 1);
  ASSERT_TRUE(grant);
  auto huge = std::move(grant->dynamic).materialize();
  ASSERT_TRUE(huge.set_used(headroom));
  const std::array limits{ExternalLimit{0, max_bytes}};
  ASSERT_TRUE(observe(*budget, 2, max_bytes, limits));
  const auto s = budget->snapshot(2);
  EXPECT_EQ(s.epoch.deficit, max_bytes);
  EXPECT_TRUE(s.epoch.deficit_overflow);
  EXPECT_EQ(s.pressure, AdmissionPressure::Deficit);
  conservation(s);
  ASSERT_TRUE(huge.destroy([] noexcept { return destroyed; }));
}

struct TestStorage {
  TestStorage() = default;
  TestStorage(TestStorage &&other) noexcept
      : live(std::exchange(other.live, false)) {}

  bool live{};

  bool allocate(bool fail) noexcept {
    live = !fail;
    return live;
  }

  Teardown free(bool ambiguous) noexcept {
    if (ambiguous) {
      return unknown;
    }
    live = false;
    return destroyed;
  }
};

struct FundedTestStorage {
  TestStorage storage;
  BackingCharge backing;

  static Result<FundedTestStorage> prepare(Reservation credit, bool fail) {
    TestStorage storage;
    if (!storage.allocate(fail)) {
      return unexpected_error(Errc::NoBuffers, ENOMEM);
    }
    return FundedTestStorage{std::move(storage),
                             std::move(credit).materialize()};
  }
};

TEST(MemoryBudget, PhysicalOwnerPartialMaterializationAndRollback) {
  auto budget = ProcessMemoryBudget::create(policy(100));
  ASSERT_TRUE(budget && observe(*budget, 1));
  auto grant = budget->reserve(0, 100, 1);
  ASSERT_TRUE(grant);
  EXPECT_FALSE(grant->dynamic.split(101));
  EXPECT_EQ(grant->dynamic.bytes(), 100);
  auto piece = grant->dynamic.split(72);
  ASSERT_TRUE(piece);
  auto prepared = FundedTestStorage::prepare(std::move(*piece), false);
  ASSERT_TRUE(prepared);
  auto &original = prepared->backing;
  auto backed = std::move(*prepared);
  EXPECT_EQ(original.bytes(), 0);
  EXPECT_EQ(piece->bytes(), 0);
  static_assert(!std::is_move_assignable_v<BackingCharge>);
  EXPECT_EQ(FundedTestStorage::prepare(std::move(grant->dynamic), true)
                .error_or(Error{Errc::Ok})
                .code,
            Errc::NoBuffers);
  EXPECT_TRUE(backed.storage.live);
  EXPECT_EQ(budget->snapshot(1).committed, ledger_bound + 72);
  backed.backing.retire();
  EXPECT_EQ(budget->snapshot(1).retiring, 72);
  ASSERT_TRUE(backed.backing.destroy([&] noexcept {
    // Snapshot also takes the ledger mutex.
    if (budget->snapshot(1).retiring != 72) {
      return unknown;
    }
    return backed.storage.free(false);
  }));
  EXPECT_FALSE(backed.storage.live);
  EXPECT_FALSE(backed.backing.destroy([] noexcept { return destroyed; }));
  EXPECT_EQ(budget->snapshot(1).reserved, ledger_bound);
  conservation(budget->snapshot(1));
}

TEST(MemoryBudget, MoveAssignmentCancelsOldPendingAndFullSplitTransfers) {
  auto budget = ProcessMemoryBudget::create(policy(100));
  ASSERT_TRUE(budget && observe(*budget, 1));
  auto owners = budget->reserve(20, 40, 1);
  ASSERT_TRUE(owners);
  auto part = owners->dynamic.split(40);
  ASSERT_TRUE(part);
  EXPECT_EQ(owners->dynamic.bytes(), 0);
  auto transferred = std::move(*part);
  EXPECT_EQ(part->bytes(), 0);
  owners->fixed = std::move(transferred);
  EXPECT_EQ(transferred.bytes(), 0);
  EXPECT_EQ(owners->fixed.bytes(), 40);
  const auto s = budget->snapshot(1);
  EXPECT_EQ(s.pending, 40);
  EXPECT_EQ(s.funding.fixed, ledger_bound);
  EXPECT_EQ(s.funding.dynamic, 40);
  EXPECT_EQ(s.epoch.granted, 60);
  conservation(s);
}

TEST(MemoryBudget, QuarantineCapacityAndReusedIdentity) {
  auto budget = ProcessMemoryBudget::create(policy(100));
  ASSERT_TRUE(budget && observe(*budget, 1));
  std::array<std::optional<QuarantineTicket>,
             ProcessMemoryBudget::quarantine_capacity>
      tickets;
  std::array<TestStorage, ProcessMemoryBudget::quarantine_capacity> storage;
  for (std::size_t i = 0; i < tickets.size(); ++i) {
    auto credit = budget->reserve(0, 3, 1);
    ASSERT_TRUE(credit);
    ASSERT_TRUE(storage[i].allocate(false));
    auto charge = std::move(credit->dynamic).materialize();
    ASSERT_TRUE(charge.destroy([&] noexcept { return storage[i].free(true); }));
    auto quarantined = charge.quarantine();
    ASSERT_TRUE(quarantined);
    tickets[i].emplace(std::move(*quarantined));
    EXPECT_TRUE(storage[i].live);
  }
  EXPECT_EQ(budget->snapshot(1).quarantined, 24);
  auto extra = budget->reserve(2, 0, 1);
  ASSERT_TRUE(extra);
  TestStorage extra_storage;
  ASSERT_TRUE(extra_storage.allocate(false));
  auto retained = std::move(extra->fixed).materialize();
  ASSERT_TRUE(
      retained.destroy([&] noexcept { return extra_storage.free(true); }));
  EXPECT_EQ(retained.quarantine().error_or(Error{Errc::Ok}).code,
            Errc::NoBuffers);
  EXPECT_EQ(retained.bytes(), 2);

  ASSERT_TRUE(tickets[0]->reconcile(storage[0].free(false)));
  auto next = retained.quarantine();
  ASSERT_TRUE(next);
  EXPECT_EQ(tickets[0]->reconcile(destroyed).error_or(Error{Errc::Ok}).code,
            Errc::Canceled);
  EXPECT_EQ(budget->snapshot(1).quarantined, 23);
  EXPECT_EQ(next->reconcile(unknown).error_or(Error{Errc::Ok}).code,
            Errc::InvalidArgument);
  ASSERT_TRUE(next->reconcile(extra_storage.free(false)));
  EXPECT_EQ(next->reconcile(destroyed).error_or(Error{Errc::Ok}).code,
            Errc::Canceled);
  for (std::size_t i = 1; i < tickets.size(); ++i) {
    ASSERT_TRUE(tickets[i]->reconcile(storage[i].free(false)));
  }
  EXPECT_EQ(budget->snapshot(1).reserved, ledger_bound);
}

TEST(MemoryBudget, AbandonmentNeverReturnsLiveCredit) {
  auto budget = ProcessMemoryBudget::create(policy(100));
  ASSERT_TRUE(budget && observe(*budget, 1));
  auto grant = budget->reserve(0, 10, 1);
  ASSERT_TRUE(grant);
  {
    auto backing = std::move(grant->dynamic).materialize();
    EXPECT_EQ(backing.bytes(), 10);
  }
  const auto s = budget->snapshot(1);
  EXPECT_EQ(s.abandoned, 10);
  EXPECT_EQ(s.committed, ledger_bound + 10);
  EXPECT_EQ(s.retiring, 10);
  EXPECT_EQ(s.pressure, AdmissionPressure::Retained);
  EXPECT_EQ(budget->reserve(1, 0, 1).error_or(Error{Errc::Ok}).code,
            Errc::Overloaded);
  conservation(s);
}

TEST(MemoryBudget, ClosingAndReleaseAfterFacadeDestruction) {
  Reservation progress;
  auto budget = ProcessMemoryBudget::create(policy(100, 0, 5), &progress);
  ASSERT_TRUE(budget && observe(*budget, 1));
  ASSERT_TRUE(budget->enter_runtime(ledger_bound + 95, 10, 1));
  auto grant = budget->reserve(20, 35, 1);
  ASSERT_TRUE(grant);
  auto active = std::move(grant->dynamic).materialize();
  auto failed = std::move(grant->fixed).materialize();
  ASSERT_TRUE(failed.destroy([] noexcept { return unknown; }));
  auto ticket = failed.quarantine();
  ASSERT_TRUE(ticket);
  budget->begin_close();
  auto s = budget->snapshot(1);
  EXPECT_EQ(s.phase, BudgetPhase::Closing);
  EXPECT_EQ(s.funding.dedicated_progress, 5);
  progress.cancel();
  EXPECT_EQ(budget->snapshot(1).funding.dedicated_progress, 0);
  EXPECT_EQ(budget->reserve(1, 0, 1).error_or(Error{Errc::Ok}).code,
            Errc::Shutdown);
  ASSERT_TRUE(budget->finish_close());
  EXPECT_EQ(budget->snapshot(1).phase, BudgetPhase::Closed);
  {
    auto owner = std::move(*budget);
  }
  ASSERT_TRUE(ticket->reconcile(destroyed));
  ASSERT_TRUE(active.destroy([] noexcept { return destroyed; }));
  EXPECT_EQ(ticket->reconcile(destroyed).error_or(Error{Errc::Ok}).code,
            Errc::Canceled);
}

TEST(MemoryBudget, ExternalVectorsAThroughF) {
  constexpr Bytes GiB = 1024 * MemorySize::MiB;
  // Include the ledger in R, exactly as with any other fixed owner.
  auto budget = ProcessMemoryBudget::create(policy(20 * GiB));
  ASSERT_TRUE(budget && observe(*budget, 0));
  auto owned = budget->reserve(GiB, 2 * GiB - ledger_bound, 0);
  ASSERT_TRUE(owned);
  auto resident = std::move(owned->fixed).materialize();
  const std::array a{ExternalLimit{4 * GiB, 2 * GiB}};
  ASSERT_TRUE(observe(*budget, 1, max_bytes, a));
  EXPECT_EQ(budget->snapshot(1).epoch.deficit, GiB);
  EXPECT_EQ(budget->snapshot(1).available, 0);

  const std::array b{ExternalLimit{8 * GiB, 3 * GiB}};
  ASSERT_TRUE(observe(*budget, 2, max_bytes, b));
  EXPECT_EQ(budget->snapshot(2).available, 2 * GiB);
  auto one = budget->reserve(0, GiB, 2);
  ASSERT_TRUE(one);
  EXPECT_EQ(budget->snapshot(2).available, GiB);
  EXPECT_EQ(budget->reserve(0, 2 * GiB, 2).error_or(Error{Errc::Ok}).code,
            Errc::Overloaded);
  auto two = budget->reserve(0, GiB, 2);
  ASSERT_TRUE(two);
  EXPECT_EQ(budget->snapshot(2).available, 0);
  ASSERT_TRUE(observe(*budget, 3, max_bytes, b));
  EXPECT_EQ(budget->snapshot(3).epoch.authorized, 0);

  auto lazy = std::move(two->dynamic).materialize();
  EXPECT_EQ(budget->snapshot(3).epoch.granted, 0);
  const std::array c{ExternalLimit{8 * GiB, 5 * GiB}};
  ASSERT_TRUE(observe(*budget, 4, max_bytes, c));
  EXPECT_EQ(budget->snapshot(4).epoch.deficit, 2 * GiB);
  const std::array d{ExternalLimit{8 * GiB, 5 * GiB + 3 * GiB / 4}};
  ASSERT_TRUE(observe(*budget, 5, max_bytes, d));
  EXPECT_EQ(budget->snapshot(5).epoch.deficit, 2 * GiB + 3 * GiB / 4);
  // Raise the child's headroom so the tighter parent's effect is visible
  // with zero attribution.
  const std::array e{ExternalLimit{12 * GiB, 5 * GiB},
                     ExternalLimit{13 * GiB, 15 * GiB / 2}};
  ASSERT_TRUE(observe(*budget, 6, max_bytes, e));
  EXPECT_EQ(budget->snapshot(6).available, GiB / 2);
  const std::array f{ExternalLimit{4 * GiB, 0}};
  ASSERT_TRUE(observe(*budget, 7, max_bytes, f));
  const auto reduced = budget->snapshot(7);
  EXPECT_EQ(reduced.reserved, 5 * GiB);
  EXPECT_EQ(reduced.epoch.deficit, GiB);
  EXPECT_EQ(budget->reserve(0, 1, 7).error_or(Error{Errc::Ok}).code,
            Errc::Overloaded);
  ASSERT_TRUE(resident.destroy([] noexcept { return destroyed; }));
  ASSERT_TRUE(lazy.destroy([] noexcept { return destroyed; }));
  EXPECT_EQ(budget->snapshot(7).available, 0);
  ASSERT_TRUE(observe(*budget, 8, max_bytes, f));
  EXPECT_EQ(budget->snapshot(8).available, GiB);
}

TEST(MemoryBudget, DelayedPhysicalObservationVectorG) {
  constexpr Bytes GiB = 1024 * MemorySize::MiB;
  auto budget = ProcessMemoryBudget::create(policy(10 * GiB));
  ASSERT_TRUE(budget && observe(*budget, 0));
  auto grant = budget->reserve(2 * GiB, 4 * GiB - ledger_bound, 0);
  ASSERT_TRUE(grant);
  auto dropping = std::move(grant->fixed).materialize();
  const std::array delayed{ExternalLimit{8 * GiB, 5 * GiB}};
  ASSERT_TRUE(observe(*budget, 1, max_bytes, delayed));
  EXPECT_EQ(budget->snapshot(1).epoch.deficit, 3 * GiB);
  ASSERT_TRUE(dropping.destroy([] noexcept { return destroyed; }));
  EXPECT_EQ(budget->snapshot(1).epoch.deficit, 3 * GiB);
  EXPECT_EQ(budget->snapshot(1).reserved, 4 * GiB);
  ASSERT_TRUE(observe(*budget, 2, max_bytes, delayed));
  EXPECT_EQ(budget->snapshot(2).epoch.deficit, GiB);
  const std::array recovered{ExternalLimit{8 * GiB, 3 * GiB}};
  ASSERT_TRUE(observe(*budget, 3, max_bytes, recovered));
  EXPECT_EQ(budget->snapshot(3).available, GiB);
}

TEST(MemoryBudget, ReleaseDoesNotRestoreEpochAndExpirationIsExclusive) {
  auto budget = ProcessMemoryBudget::create(policy(100));
  ASSERT_TRUE(budget && observe(*budget, 1, ledger_bound + 30));
  const auto stale = budget->capture_observation();
  auto grant = budget->reserve(0, 20, 1);
  ASSERT_TRUE(grant);
  EXPECT_EQ(budget->snapshot(1).available, 10);
  EXPECT_EQ(budget->observe(stale, {1, 2, 12, ledger_bound + 100, {}}, 2)
                .error_or(Error{Errc::Ok})
                .code,
            Errc::Canceled);
  auto backing = std::move(grant->dynamic).materialize();
  ASSERT_TRUE(backing.destroy([] noexcept { return destroyed; }));
  EXPECT_EQ(budget->snapshot(9).available, 10);
  EXPECT_EQ(budget->reserve(0, 11, 10).error_or(Error{Errc::Ok}).code,
            Errc::Overloaded);
  EXPECT_EQ(budget->snapshot(10).external_available, 10);
  const auto expired = budget->snapshot(11);
  EXPECT_EQ(expired.observation_age, 10);
  EXPECT_EQ(expired.pressure, AdmissionPressure::Unavailable);
  EXPECT_FALSE(expired.external_available);
  EXPECT_EQ(budget->reserve(0, 1, 10).error_or(Error{Errc::Ok}).code,
            Errc::Overloaded);
  ASSERT_TRUE(observe(*budget, 12, ledger_bound + 30));
  EXPECT_EQ(budget->snapshot(12).available, 30);
  EXPECT_EQ(budget->snapshot(12).epoch.granted, 0);
}

TEST(MemoryBudget, InvalidObservationMembershipAndReplay) {
  auto budget = ProcessMemoryBudget::create(policy(100));
  auto other = ProcessMemoryBudget::create(policy(100));
  ASSERT_TRUE(budget && other);
  const auto basis = budget->capture_observation();
  EXPECT_EQ(other->observe(basis, {1, 1, 11, max_bytes, {}}, 1)
                .error_or(Error{Errc::Ok})
                .code,
            Errc::Canceled);
  ASSERT_TRUE(observe(*budget, 1));
  const auto old_membership = budget->capture_observation();
  ASSERT_TRUE(budget->change_membership(2));
  EXPECT_EQ(budget->observe(old_membership, {1, 2, 12, max_bytes, {}}, 2)
                .error_or(Error{Errc::Ok})
                .code,
            Errc::Canceled);
  EXPECT_EQ(
      budget
          ->observe(budget->capture_observation(), {1, 2, 12, max_bytes, {}}, 2)
          .error_or(Error{Errc::Ok})
          .code,
      Errc::InvalidArgument);
  const auto before = budget->capture_observation();
  ASSERT_TRUE(budget->observe(before, {2, 3, 13, max_bytes, {}}, 3));
  EXPECT_EQ(
      budget->observation_unavailable(before).error_or(Error{Errc::Ok}).code,
      Errc::Canceled);
  ASSERT_TRUE(budget->observation_unavailable(budget->capture_observation()));
  EXPECT_EQ(budget->reserve(0, 1, 3).error_or(Error{Errc::Ok}).code,
            Errc::Overloaded);
  EXPECT_EQ(
      budget
          ->observe(budget->capture_observation(), {2, 3, 23, max_bytes, {}}, 4)
          .error_or(Error{Errc::Ok})
          .code,
      Errc::InvalidArgument);
  EXPECT_EQ(budget
                ->observe(budget->capture_observation(),
                          {2, 5, 15, std::nullopt, {}}, 5)
                .error_or(Error{Errc::Ok})
                .code,
            Errc::InvalidArgument);
  EXPECT_EQ(budget->snapshot(5).pressure, AdmissionPressure::Unavailable);
}

TEST(MemoryBudget, AllocationFailureAndObjectLayouts) {
  allocation_calls = 0;
  allocation_probe = true;
  refuse_allocation = true;
  auto failed = ProcessMemoryBudget::create(policy(100));
  refuse_allocation = false;
  allocation_probe = false;
  ASSERT_FALSE(failed);
  EXPECT_EQ(failed.error_or(Error{Errc::Ok}).code, Errc::NoBuffers);
  EXPECT_EQ(failed.error().sys, ENOMEM);
  EXPECT_EQ(allocation_calls, 1);

  allocation_calls = 0;
  allocation_probe = true;
  auto budget = ProcessMemoryBudget::create(policy(100));
  allocation_probe = false;
  ASSERT_TRUE(budget);
  EXPECT_EQ(allocation_calls, 1);
  const auto request_bytes = allocation_bytes;
  const auto layout = ProcessMemoryBudget::layout();
  EXPECT_LE(layout.state_bytes, request_bytes);
  EXPECT_LE(request_bytes, ledger_bound);
  auto too_small = policy(100);
  too_small.ledger_allocation_bound = request_bytes - 1;
  allocation_calls = 0;
  allocation_probe = true;
  auto denied = ProcessMemoryBudget::create(too_small);
  allocation_probe = false;
  EXPECT_FALSE(denied);
  EXPECT_EQ(allocation_calls, 0);

  allocation_probe = true;
  refuse_allocation = true;
  const auto observed = observe(*budget, 1);
  auto grant = budget->reserve(0, 5, 1);
  auto no_heap_path = [&] {
    if (!grant) {
      return false;
    }
    auto piece = grant->dynamic.split(2);
    if (!piece) {
      return false;
    }
    auto backing = std::move(*piece).materialize();
    if (!backing.destroy([] noexcept { return unknown; })) {
      return false;
    }
    auto record = backing.quarantine();
    return record && record->reconcile(destroyed);
  };
  const bool reconciled = no_heap_path();
  budget->begin_close();
  const auto closed = budget->finish_close();
  if (grant) {
    grant->dynamic.cancel();
  }
  refuse_allocation = false;
  allocation_probe = false;
  EXPECT_TRUE(observed && reconciled && closed);
  EXPECT_EQ(allocation_calls, 0);
  std::printf(
      "layout bytes state=%zu (align=%zu) allocation=%zu facade=%zu "
      "reservation=%zu backing=%zu funding=%zu snapshot=%zu basis=%zu "
      "observation=%zu epoch=%zu external_limit=%zu record=%zu ticket=%zu "
      "bootstrap=%zu records=%zu\n",
      layout.state_bytes, layout.state_alignment, request_bytes,
      sizeof(ProcessMemoryBudget), sizeof(Reservation), sizeof(BackingCharge),
      sizeof(FundingTotals), sizeof(BudgetSnapshot), sizeof(ObservationBasis),
      sizeof(ExternalObservation), sizeof(AdmissionEpoch),
      sizeof(ExternalLimit), layout.quarantine_record_bytes,
      sizeof(QuarantineTicket), sizeof(BudgetBootstrap),
      ProcessMemoryBudget::quarantine_capacity);
}

TEST(MemoryBudgetConcurrency, SimultaneousAdmissionAndRelease) {
  constexpr std::size_t threads = 12;
  for (int repeat = 0; repeat < 20; ++repeat) {
    auto budget = ProcessMemoryBudget::create(policy(41));
    ASSERT_TRUE(budget && observe(*budget, 1));
    std::barrier start(static_cast<std::ptrdiff_t>(threads + 1));
    std::barrier granted(static_cast<std::ptrdiff_t>(threads + 1));
    std::barrier release(static_cast<std::ptrdiff_t>(threads + 1));
    std::array<std::jthread, threads> workers;
    for (auto &worker : workers) {
      worker = std::jthread([&] {
        start.arrive_and_wait();
        auto grant = budget->reserve(2, 3, 1);
        auto backing = grant ? std::move(grant->dynamic).materialize()
                             : Reservation{}.materialize();
        granted.arrive_and_wait();
        release.arrive_and_wait();
        if (grant) {
          EXPECT_TRUE(backing.destroy([] noexcept { return destroyed; }));
        } else {
          EXPECT_EQ(grant.error_or(Error{Errc::Ok}).code, Errc::Overloaded);
        }
      });
    }
    start.arrive_and_wait();
    granted.arrive_and_wait();
    const auto full = budget->snapshot(1);
    EXPECT_EQ(full.reserved, ledger_bound + 40);
    EXPECT_EQ(full.pending, 16);
    EXPECT_EQ(full.committed, ledger_bound + 24);
    EXPECT_EQ(full.epoch.granted, 40);
    conservation(full);
    release.arrive_and_wait();
    for (auto &worker : workers) {
      worker.join();
    }
    const auto empty = budget->snapshot(1);
    EXPECT_EQ(empty.reserved, ledger_bound);
    EXPECT_EQ(empty.epoch.granted, 40);
    conservation(empty);
  }
}

TEST(MemoryBudgetConcurrency, CloseAndObservationRaceWithGrant) {
  for (int repeat = 0; repeat < 40; ++repeat) {
    auto budget = ProcessMemoryBudget::create(policy(12));
    ASSERT_TRUE(budget && observe(*budget, 1, ledger_bound + 12));
    const auto basis = budget->capture_observation();
    std::barrier start(3);
    std::jthread grant([&] {
      start.arrive_and_wait();
      const auto reservation = budget->reserve(0, 7, 2);
      if (!reservation) {
        EXPECT_EQ(reservation.error_or(Error{Errc::Ok}).code, Errc::Shutdown);
      }
    });
    std::jthread observation([&] {
      start.arrive_and_wait();
      const auto published =
          budget->observe(basis, {1, 2, 12, ledger_bound + 12, {}}, 2);
      if (!published) {
        EXPECT_TRUE(published.error_or(Error{Errc::Ok}).code ==
                        Errc::Canceled ||
                    published.error_or(Error{Errc::Ok}).code == Errc::Shutdown);
      }
    });
    start.arrive_and_wait();
    budget->begin_close();
    EXPECT_EQ(budget->reserve(0, 1, 2).error_or(Error{Errc::Ok}).code,
              Errc::Shutdown);
    grant.join();
    observation.join();
    const auto s = budget->snapshot(2);
    EXPECT_EQ(s.phase, BudgetPhase::Closing);
    EXPECT_EQ(s.reserved, ledger_bound);
    conservation(s);
  }
}

TEST(MemoryBudgetConcurrency, ObservationRaceCannotRefundGrant) {
  for (int repeat = 0; repeat < 40; ++repeat) {
    auto budget = ProcessMemoryBudget::create(policy(20));
    ASSERT_TRUE(budget && observe(*budget, 1, ledger_bound + 12));
    const auto basis = budget->capture_observation();
    std::barrier start(2);
    std::barrier held(2);
    std::barrier release(2);
    std::jthread grant([&] {
      start.arrive_and_wait();
      const auto reservation = budget->reserve(0, 7, 2);
      EXPECT_TRUE(reservation);
      held.arrive_and_wait();
      release.arrive_and_wait();
    });
    start.arrive_and_wait();
    const auto published =
        budget->observe(basis, {1, 2, 12, ledger_bound + 12, {}}, 2);
    held.arrive_and_wait();
    const auto s = budget->snapshot(2);
    EXPECT_EQ(s.epoch.id, published ? 2 : 1);
    if (!published) {
      EXPECT_EQ(published.error_or(Error{Errc::Ok}).code, Errc::Canceled);
    }
    EXPECT_EQ(s.epoch.granted, 7);
    EXPECT_EQ(s.available, 5);
    release.arrive_and_wait();
    grant.join();
    EXPECT_EQ(budget->snapshot(2).available, 5);
  }
}

TEST(MemoryBudgetConcurrency, ConcurrentLateReceiptOnlyConsumesOnce) {
  auto budget = ProcessMemoryBudget::create(policy(100));
  ASSERT_TRUE(budget && observe(*budget, 1));
  auto grant = budget->reserve(0, 10, 1);
  ASSERT_TRUE(grant);
  auto backing = std::move(grant->dynamic).materialize();
  ASSERT_TRUE(backing.destroy([] noexcept { return unknown; }));
  auto ticket = backing.quarantine();
  ASSERT_TRUE(ticket);
  std::array<Result<void>, 2> outcomes;
  std::barrier start(3);
  std::jthread a([&] {
    start.arrive_and_wait();
    outcomes[0] = ticket->reconcile(destroyed);
  });
  std::jthread b([&] {
    start.arrive_and_wait();
    outcomes[1] = ticket->reconcile(destroyed);
  });
  start.arrive_and_wait();
  {
    auto owner = std::move(*budget);
  }
  a.join();
  b.join();
  EXPECT_NE(outcomes[0].has_value(), outcomes[1].has_value());
  for (const auto &outcome : outcomes) {
    if (!outcome) {
      EXPECT_EQ(outcome.error_or(Error{Errc::Ok}).code, Errc::Canceled);
    }
  }
}

} // namespace
} // namespace Coring5
