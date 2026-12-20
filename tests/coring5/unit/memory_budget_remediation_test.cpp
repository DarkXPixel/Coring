#include "coring5/runtime/MemoryBudget.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <barrier>
#include <cstdio>
#include <gtest/gtest.h>
#include <pthread.h>
#include <semaphore>
#include <thread>

namespace {

struct UnlockPause {
  std::binary_semaphore unlocked{0};
  std::binary_semaphore resume{0};
};

thread_local UnlockPause *pause_on_unlock = nullptr;

} // namespace

extern "C" int __real_pthread_mutex_unlock(pthread_mutex_t *mutex);
extern "C" int __wrap_pthread_mutex_unlock(pthread_mutex_t *mutex) {
  const int result = __real_pthread_mutex_unlock(mutex);
  if (auto *pause = std::exchange(pause_on_unlock, nullptr)) {
    pause->unlocked.release();
    pause->resume.acquire();
  }
  return result;
}

namespace Coring5 {
namespace {

constexpr Bytes baseline = 1024;
constexpr Teardown destroyed{TeardownOutcome::Destroyed, {Errc::Ok, 0}};

ExternalObservation sample(ObservationTick tick, Bytes free,
                           uint64_t membership = 1) {
  return {membership, tick, tick + 10, baseline + free, {}};
}

template <class T> Errc code(const Result<T> &result) {
  return result ? Errc::Ok : result.error().code;
}

TEST(MemoryBudget, FailureAfterFinancialChangeBlocksGrowthAndPreservesCredit) {
  for (const bool release : {false, true}) {
    for (const bool missing_host : {false, true}) {
      SCOPED_TRACE(::testing::Message() << "release=" << release
                                        << " missing_host=" << missing_host);
      auto budget =
          ProcessMemoryBudget::create({baseline + 100, 0, 0, baseline, 0, 1});
      ASSERT_TRUE(budget && budget->observe(budget->capture_observation(),
                                            sample(1, 40), 1));
      auto initial = budget->reserve(7, 3, 1);
      ASSERT_TRUE(initial);
      auto charge = std::move(initial->fixed).materialize();
      const auto basis = budget->capture_observation();
      if (release) {
        ASSERT_TRUE(charge.destroy([] noexcept { return destroyed; }));
      } else {
        auto extra = budget->reserve(4, 0, 2);
        ASSERT_TRUE(extra);
        initial->fixed = std::move(extra->fixed);
      }
      EXPECT_EQ(code(budget->observe(basis, sample(2, 80), 2)), Errc::Canceled);
      EXPECT_EQ(budget->snapshot(2).epoch.id, 1);
      auto malformed = sample(2, 80);
      malformed.host_free_bytes.reset();
      EXPECT_EQ(code(missing_host ? budget->observe(basis, malformed, 2)
                                  : budget->observation_unavailable(basis)),
                missing_host ? Errc::InvalidArgument : Errc::Ok);
      const auto blocked = budget->snapshot(2);
      EXPECT_EQ(blocked.available, 0);
      EXPECT_EQ(blocked.pressure, AdmissionPressure::Unavailable);
      EXPECT_FALSE(blocked.external_available);
      EXPECT_EQ(blocked.epoch.authorized, 40);
      EXPECT_EQ(blocked.epoch.granted, release ? 10 : 14);
      EXPECT_EQ(code(budget->reserve(0, 1, 2)), Errc::Overloaded);

      const auto before_repeated_failure = budget->capture_observation();
      EXPECT_EQ(code(budget->observation_unavailable(basis)), Errc::Ok);
      EXPECT_EQ(
          code(budget->observe(before_repeated_failure, sample(3, 80), 3)),
          Errc::Canceled);
      auto pending = std::move(initial->dynamic).materialize();
      EXPECT_EQ(budget->snapshot(3).epoch.granted, blocked.epoch.granted);
      ASSERT_TRUE(pending.destroy([] noexcept { return destroyed; }));
      if (!release) {
        ASSERT_TRUE(charge.destroy([] noexcept { return destroyed; }));
      }
      initial->fixed.cancel();
      const auto after_release = budget->snapshot(3);
      EXPECT_EQ(after_release.reserved, baseline);
      EXPECT_EQ(after_release.epoch.granted, blocked.epoch.granted);
      EXPECT_EQ(after_release.available, 0);

      ASSERT_TRUE(
          budget->observe(budget->capture_observation(), sample(4, 20), 4));
      EXPECT_EQ(budget->snapshot(4).available, 20);
      EXPECT_EQ(budget->snapshot(4).epoch.granted, 0);
      EXPECT_EQ(code(budget->observation_unavailable(basis)), Errc::Canceled);
      EXPECT_EQ(code(budget->observe(basis, malformed, 4)), Errc::Canceled);
      EXPECT_EQ(budget->snapshot(4).available, 20);
    }
  }
}

TEST(MemoryBudget, FailurePrecedenceAcrossMembershipAndClosing) {
  auto budget =
      ProcessMemoryBudget::create({baseline + 40, 0, 0, baseline, 0, 1});
  ASSERT_TRUE(budget);
  const auto bootstrap = budget->capture_observation();
  ASSERT_TRUE(budget->observation_unavailable(bootstrap));
  EXPECT_EQ(code(budget->observe(bootstrap, sample(1, 40), 1)), Errc::Canceled);
  ASSERT_TRUE(budget->observe(budget->capture_observation(), sample(1, 40), 1));
  auto credits = budget->reserve(0, 7, 1);
  ASSERT_TRUE(credits);
  const auto old_membership = budget->capture_observation();
  ASSERT_TRUE(budget->change_membership(2));
  // The epoch ID is unchanged until publication. Membership alone makes
  // this in-flight result obsolete.
  EXPECT_EQ(code(budget->observation_unavailable(old_membership)),
            Errc::Canceled);
  EXPECT_EQ(budget->snapshot(1).epoch.id, 1);
  ASSERT_TRUE(
      budget->observe(budget->capture_observation(), sample(2, 40, 2), 2));
  auto unrelated_sample = sample(3, 40);
  unrelated_sample.host_free_bytes.reset();
  EXPECT_EQ(
      code(budget->observe(budget->capture_observation(), unrelated_sample, 3)),
      Errc::InvalidArgument);
  EXPECT_EQ(budget->snapshot(3).available, 33);
  ASSERT_TRUE(budget->observation_unavailable(budget->capture_observation()));
  EXPECT_EQ(code(budget->reserve(0, 1, 3)), Errc::Overloaded);
  budget->begin_close();
  auto backing = std::move(credits->dynamic).materialize();
  ASSERT_TRUE(backing.destroy([] noexcept { return destroyed; }));
  ASSERT_TRUE(budget->finish_close());
  EXPECT_EQ(code(budget->reserve(0, 1, 3)), Errc::Shutdown);
  EXPECT_EQ(
      code(budget->observation_unavailable(budget->capture_observation())),
      Errc::Shutdown);
  EXPECT_EQ(budget->snapshot(3).committed, baseline);
}

// A small external sequential specification. Each history has one pending
// four-byte owner, one proposed grant and one publication attempt. Enumerate
// legal event orders instead of sharing the production revision or headroom
// code.
enum class Event : unsigned { Release, Grant, Publish, Fail };
struct Interval {
  unsigned start{};
  unsigned end{};
};

TEST(MemoryBudgetConcurrency, ObservationFailureHistoriesMatchSequentialModel) {
  constexpr unsigned histories = 96;
  for (unsigned attempt = 0; attempt < histories; ++attempt) {
    SCOPED_TRACE(attempt);
    auto budget =
        ProcessMemoryBudget::create({baseline + 12, 0, 0, baseline, 0, 1});
    ASSERT_TRUE(budget && budget->observe(budget->capture_observation(),
                                          sample(1, 12), 1));
    auto prior = budget->reserve(0, 4, 1);
    ASSERT_TRUE(prior);
    const auto basis = budget->capture_observation();
    const bool missing_host = attempt % 2 != 0;
    auto malformed = sample(2, 9);
    malformed.host_free_bytes.reset();

    std::array<Interval, 4> intervals{};
    std::array<Errc, 4> outcomes{};
    std::optional<Result<OrdinaryReservations>> grant;
    std::barrier start(5);
    std::atomic<unsigned> clock{};
    const auto call = [&](Event event, auto operation) {
      const auto index = static_cast<unsigned>(event);
      start.arrive_and_wait();
      intervals[index].start = ++clock;
      outcomes[index] = operation();
      intervals[index].end = ++clock;
    };
    std::jthread a([&] {
      call(Event::Release, [&] {
        prior->dynamic.cancel();
        return Errc::Ok;
      });
    });
    std::jthread b([&] {
      call(Event::Grant, [&] {
        grant.emplace(budget->reserve(0, 7, 2));
        return code(*grant);
      });
    });
    std::jthread c([&] {
      call(Event::Publish,
           [&] { return code(budget->observe(basis, sample(2, 9), 2)); });
    });
    std::jthread d([&] {
      call(Event::Fail, [&] {
        return code(missing_host ? budget->observe(basis, malformed, 2)
                                 : budget->observation_unavailable(basis));
      });
    });
    start.arrive_and_wait();
    a.join();
    b.join();
    c.join();
    d.join();

    const auto snapshot = budget->snapshot(2);
    std::array<unsigned, 4> order{0, 1, 2, 3};
    bool matched = false;
    do {
      bool consistent = true;
      for (std::size_t i = 0; i < order.size(); ++i) {
        for (std::size_t j = i + 1; j < order.size(); ++j) {
          consistent &= intervals[order[i]].start < intervals[order[j]].end;
        }
      }
      if (!consistent) {
        continue;
      }

      bool initial_owner = true;
      bool new_owner = false;
      bool invalidated = false;
      bool replaced = false;
      // Publication can succeed only before a change to the original owners
      // or a failure. The original observation sold four of its twelve cells.
      std::array<Errc, 4> expected{};
      for (unsigned index : order) {
        switch (static_cast<Event>(index)) {
        case Event::Release:
          initial_owner = false;
          break;
        case Event::Grant:
          // If publication won, it observed four outstanding cells and its
          // nine-cell host bound permits five new cells. Seven would not fit.
          if (invalidated || replaced) {
            expected[index] = Errc::Overloaded;
          } else {
            new_owner = true;
          }
          break;
        case Event::Publish:
          if (invalidated || !initial_owner || new_owner) {
            expected[index] = Errc::Canceled;
          } else {
            replaced = true;
          }
          break;
        case Event::Fail:
          if (replaced) {
            expected[index] = Errc::Canceled;
          } else {
            expected[index] = missing_host ? Errc::InvalidArgument : Errc::Ok;
            invalidated = true;
          }
          break;
        }
      }
      const Bytes pending = new_owner ? 7 : 0;
      matched |=
          expected == outcomes && snapshot.pending == pending &&
          snapshot.reserved == baseline + pending &&
          snapshot.funding.dynamic == pending &&
          snapshot.committed == baseline &&
          snapshot.epoch.id == (replaced ? 2 : 1) &&
          snapshot.epoch.authorized == (replaced ? 5 : 12) &&
          snapshot.epoch.granted == (replaced    ? 0
                                     : new_owner ? 11
                                                 : 4) &&
          snapshot.available == (replaced ? 5 : 0) &&
          snapshot.pressure == (replaced ? AdmissionPressure::Normal
                                         : AdmissionPressure::Unavailable);
    } while (!matched && std::next_permutation(order.begin(), order.end()));
    ASSERT_TRUE(matched) << "grant=" << static_cast<int>(outcomes[1])
                         << " publish=" << static_cast<int>(outcomes[2])
                         << " failure=" << static_cast<int>(outcomes[3]);
  }
  std::printf(
      "%u release/grant/publication/failure histories are linearizable\n",
      histories);
}

TEST(MemoryBudgetConcurrency, AbandonmentPublishesAtFirstUnlock) {
  for (const bool already_retiring : {false, true}) {
    SCOPED_TRACE(already_retiring);
    auto budget =
        ProcessMemoryBudget::create({baseline + 20, 0, 0, baseline, 0, 1});
    ASSERT_TRUE(budget && budget->observe(budget->capture_observation(),
                                          sample(1, 20), 1));
    auto credits = budget->reserve(7, 2, 1);
    ASSERT_TRUE(credits);
    auto unrelated = std::move(credits->dynamic).materialize();
    auto owner = std::make_unique<BackingCharge>(
        std::move(credits->fixed).materialize());
    if (already_retiring) {
      owner->retire();
    }
    const auto before = budget->snapshot(1);
    EXPECT_EQ(before.retiring, already_retiring ? 7 : 0);
    EXPECT_EQ(before.abandoned, 0);
    EXPECT_EQ(before.available, 11);

    UnlockPause pause;
    std::jthread drop([&] {
      pause_on_unlock = &pause;
      if (already_retiring) {
        // Replacing a non-empty owning handle destroys its old charge.
        owner = std::make_unique<BackingCharge>(Reservation{}.materialize());
      } else {
        owner.reset();
      }
    });
    pause.unlocked.acquire();
    std::barrier start(3);
    BudgetSnapshot observed;
    std::optional<Result<OrdinaryReservations>> grant;
    std::jthread inspect([&] {
      start.arrive_and_wait();
      observed = budget->snapshot(1);
    });
    std::jthread reserve([&] {
      start.arrive_and_wait();
      grant.emplace(budget->reserve(0, 1, 1));
    });
    start.arrive_and_wait();
    inspect.join();
    reserve.join();
    const auto released = unrelated.destroy([] noexcept { return destroyed; });
    const auto after_release = budget->snapshot(1);
    pause.resume.release();
    drop.join();

    EXPECT_EQ(observed.retiring, 7);
    EXPECT_EQ(observed.abandoned, 7);
    EXPECT_EQ(observed.revision, before.revision + 1);
    EXPECT_EQ(observed.available, 0);
    EXPECT_EQ(observed.pressure, AdmissionPressure::Retained);
    EXPECT_EQ(code(*grant), Errc::Overloaded);
    EXPECT_TRUE(released);
    EXPECT_EQ(after_release.reserved, baseline + 7);
    EXPECT_EQ(after_release.committed, baseline + 7);
    EXPECT_EQ(after_release.retiring, 7);
    EXPECT_EQ(after_release.abandoned, 7);
    EXPECT_EQ(after_release.epoch.granted, 9);
  }
  std::puts("first-unlock histories: active drop and already-retiring owner "
            "replacement");
}

TEST(MemoryBudget, LiveBackingAbandonmentDuringClosingAndAfterFacade) {
  static_assert(!std::is_move_assignable_v<BackingCharge>);
  static_assert(std::is_nothrow_move_constructible_v<BackingCharge>);
  static_assert(std::is_nothrow_destructible_v<BackingCharge>);
  std::optional<BackingCharge> late;
  {
    auto budget =
        ProcessMemoryBudget::create({baseline + 20, 0, 0, baseline, 0, 1});
    ASSERT_TRUE(budget && budget->observe(budget->capture_observation(),
                                          sample(1, 20), 1));
    auto credits = budget->reserve(7, 3, 1);
    ASSERT_TRUE(credits);
    late.emplace(std::move(credits->dynamic).materialize());
    std::optional<BackingCharge> owner(std::move(credits->fixed).materialize());
    budget->begin_close();
    owner.reset();
    const auto closing = budget->snapshot(1);
    EXPECT_EQ(closing.phase, BudgetPhase::Closing);
    EXPECT_EQ(closing.abandoned, 7);
    EXPECT_EQ(closing.retiring, 7);
    EXPECT_EQ(closing.committed, baseline + 10);
    EXPECT_EQ(code(budget->reserve(0, 1, 1)), Errc::Shutdown);
  }
  // With the facade gone the charge owns the last strong state reference.
  late.reset();
}

} // namespace
} // namespace Coring5
