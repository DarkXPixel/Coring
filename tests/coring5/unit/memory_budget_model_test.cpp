#include "coring5/runtime/MemoryBudget.hpp"

#include <algorithm>
#include <array>
#include <cstdio>
#include <gtest/gtest.h>
#include <numeric>
#include <random>
#include <vector>

namespace Coring5 {
namespace {

constexpr Bytes baseline = 1024;
constexpr int capacity = 128;
constexpr int margin = 3;
constexpr std::size_t owner_slots = 12;
constexpr Teardown confirmed{TeardownOutcome::Destroyed, {Errc::Ok, 0}};
constexpr Teardown uncertain{TeardownOutcome::Unknown, {Errc::Internal, 0}};

enum class Phase { Empty, Pending, Live, Retiring, Failed, Quarantined };
enum class Origin { Fixed, Dynamic };

struct Credit {
  Phase phase{Phase::Empty};
  Origin origin{Origin::Fixed};
  // One entry per modeled byte. Values record whether that byte is occupied.
  std::vector<bool> cells;
};

struct Owner {
  Reservation pending;
  std::optional<BackingCharge> backing;
  std::optional<QuarantineTicket> quarantine;
};

struct Census {
  int pending{};
  int physical{};
  int fixed{};
  int dynamic{};
  int occupied{};
  int retiring{};
  int quarantined{};
  std::size_t records{};
};

Census count(const std::array<Credit, owner_slots> &owners) {
  Census census;
  for (const auto &owner : owners) {
    for (const bool used : owner.cells) {
      ++(owner.origin == Origin::Fixed ? census.fixed : census.dynamic);
      if (owner.phase == Phase::Pending) {
        ++census.pending;
        continue;
      }
      ++census.physical;
      census.occupied += used ? 1 : 0;
      if (owner.phase != Phase::Live) {
        ++census.retiring;
      }
      if (owner.phase == Phase::Quarantined) {
        ++census.quarantined;
      }
    }
    if (owner.phase == Phase::Quarantined) {
      ++census.records;
    }
  }
  return census;
}

Bytes bytes(int value) { return static_cast<Bytes>(value); }

struct Oracle {
  std::array<Credit, owner_slots> owners;
  std::vector<int> epoch_grants;
  int epoch_commitments{};
  int host_spare{};
  int ancestor_spare{};
  bool high{};
  bool started{};
  bool closing{};
  bool closed{};
  uint64_t epoch{};
  ObservationTick observed{};
  ObservationTick expiry{};

  int spent() const {
    return std::accumulate(epoch_grants.begin(), epoch_grants.end(), 0);
  }

  int authorized() const {
    // Enumerate the largest number of optional byte cells that can coexist
    // with the observed obligations inside both supplied physical boundaries.
    int result = 0;
    for (int extra = 1; extra <= 200; ++extra) {
      if (epoch_commitments + margin + extra <= host_spare &&
          epoch_commitments + margin + extra <= ancestor_spare) {
        result = extra;
      }
    }
    return result;
  }

  int available(ObservationTick now, Census census) const {
    if (!started || closing || closed || high || now >= expiry) {
      return 0;
    }
    int result = 0;
    for (int extra = 1; extra <= capacity; ++extra) {
      if (census.fixed + census.dynamic + margin + extra <= capacity &&
          spent() + extra <= authorized()) {
        result = extra;
      }
    }
    return result;
  }

  void check(const BudgetSnapshot &s, ObservationTick now) const {
    const auto c = count(owners);
    EXPECT_EQ(s.funding.fixed, baseline + bytes(c.fixed));
    EXPECT_EQ(s.funding.dynamic, bytes(c.dynamic));
    EXPECT_EQ(s.funding.dedicated_progress, 0);
    EXPECT_EQ(s.reserved, baseline + bytes(c.fixed + c.dynamic));
    EXPECT_EQ(s.committed, baseline + bytes(c.physical));
    EXPECT_EQ(s.pending, bytes(c.pending));
    EXPECT_EQ(s.used, bytes(c.occupied));
    EXPECT_EQ(s.retiring, bytes(c.retiring));
    EXPECT_EQ(s.quarantined, bytes(c.quarantined));
    EXPECT_EQ(s.quarantine_records, c.records);
    EXPECT_EQ(s.abandoned, 0);
    EXPECT_EQ(s.available, bytes(available(now, c)));
    EXPECT_EQ(s.epoch.id, epoch);
    EXPECT_EQ(s.epoch.authorized, bytes(authorized()));
    EXPECT_EQ(s.epoch.granted, bytes(spent()));
    EXPECT_EQ(s.reserved, s.committed + s.pending);
    EXPECT_LE(s.used, s.committed);
    EXPECT_LE(s.retiring, s.committed);
    EXPECT_LE(s.epoch.granted, s.epoch.authorized);
    EXPECT_LE(s.reserved + s.allowance, s.limit);
    if (started) {
      EXPECT_EQ(s.observation_age, now - observed);
      const int deficit =
          epoch_commitments + margin - std::min(host_spare, ancestor_spare);
      EXPECT_EQ(s.epoch.deficit, bytes(std::max(0, deficit)));
      if (now < expiry) {
        EXPECT_EQ(s.external_available, bytes(authorized() - spent()));
      } else {
        EXPECT_FALSE(s.external_available);
      }
    }
  }
};

enum class Event : std::size_t {
  FixedGrant,
  DynamicGrant,
  Split,
  Transfer,
  Materialize,
  Cancel,
  Occupy,
  Retire,
  Release,
  Failure,
  Quarantine,
  Reconcile,
  Observe,
  Count,
};

struct Coverage {
  std::array<unsigned, static_cast<std::size_t>(Event::Count)> events{};
  unsigned rejected{};
  unsigned deficits{};
  unsigned recoveries{};
  unsigned late_releases{};

  void hit(Event event) { ++events[static_cast<std::size_t>(event)]; }
};

void sequence(uint32_t seed, Coverage &coverage) {
  constexpr unsigned steps = 600;
  std::mt19937 random(seed);
  auto budget = ProcessMemoryBudget::create(
      {baseline + capacity, margin, 0, baseline, 0, 1});
  ASSERT_TRUE(budget);
  Oracle oracle;
  std::array<Owner, owner_slots> actual;
  for (unsigned step = 0; step < steps; ++step) {
    const ObservationTick now = step;
    const auto operation =
        static_cast<Event>(random() % static_cast<std::size_t>(Event::Count));
    const auto from = random() % owner_slots;
    const auto to = random() % owner_slots;
    const int amount = 1 + static_cast<int>(random() % 35);
    auto &source = oracle.owners[from];
    auto &destination = oracle.owners[to];
    auto &owner = actual[from];
    SCOPED_TRACE(::testing::Message()
                 << "seed=" << seed << " step=" << step
                 << " event=" << static_cast<std::size_t>(operation)
                 << " from=" << from << " to=" << to << " amount=" << amount);
    if (step == 450) {
      budget->begin_close();
      oracle.closing = true;
      EXPECT_EQ(budget->snapshot(now).phase, BudgetPhase::Closing);
    }
    if (step == 500) {
      ASSERT_TRUE(budget->finish_close());
      oracle.closed = true;
      EXPECT_EQ(budget->snapshot(now).phase, BudgetPhase::Closed);
    }
    switch (operation) {
    case Event::FixedGrant:
    case Event::DynamicGrant: {
      if (source.phase != Phase::Empty) {
        break;
      }
      const bool fixed = operation == Event::FixedGrant;
      const auto allowed = oracle.available(now, count(oracle.owners));
      auto grant = budget->reserve(fixed ? bytes(amount) : 0,
                                   fixed ? 0 : bytes(amount), now);
      if (amount <= allowed) {
        ASSERT_TRUE(grant);
        owner.pending =
            fixed ? std::move(grant->fixed) : std::move(grant->dynamic);
        source = {Phase::Pending, fixed ? Origin::Fixed : Origin::Dynamic,
                  std::vector<bool>(bytes(amount), false)};
        oracle.epoch_grants.push_back(amount);
        coverage.hit(operation);
      } else {
        ASSERT_FALSE(grant);
        EXPECT_EQ(grant.error().code,
                  oracle.closing ? Errc::Shutdown : Errc::Overloaded);
        ++coverage.rejected;
      }
      break;
    }
    case Event::Split: {
      if (source.phase != Phase::Pending || from == to ||
          (destination.phase != Phase::Empty &&
           destination.phase != Phase::Pending)) {
        break;
      }
      auto part = owner.pending.split(bytes(amount));
      if (bytes(amount) > source.cells.size()) {
        ASSERT_FALSE(part);
        EXPECT_EQ(part.error().code, Errc::InvalidArgument);
        break;
      }
      ASSERT_TRUE(part);
      destination = {Phase::Pending, source.origin,
                     std::vector<bool>(bytes(amount), false)};
      source.cells.erase(source.cells.end() - amount, source.cells.end());
      if (source.cells.empty()) {
        source = {};
      }
      actual[to].pending = std::move(*part);
      coverage.hit(operation);
      break;
    }
    case Event::Transfer:
      if (source.phase == Phase::Pending && from != to &&
          (destination.phase == Phase::Empty ||
           destination.phase == Phase::Pending)) {
        actual[to].pending = std::move(owner.pending);
        destination = std::exchange(source, {});
        coverage.hit(operation);
      }
      break;
    case Event::Materialize:
      if (source.phase == Phase::Pending) {
        owner.backing.emplace(std::move(owner.pending).materialize());
        source.phase = Phase::Live;
        coverage.hit(operation);
      }
      break;
    case Event::Cancel:
      if (source.phase == Phase::Pending) {
        owner.pending.cancel();
        source = {};
        coverage.hit(operation);
      }
      break;
    case Event::Occupy:
      if (source.phase == Phase::Live || source.phase == Phase::Retiring) {
        const auto used = std::min(bytes(amount), source.cells.size());
        ASSERT_TRUE(owner.backing->set_used(used));
        for (std::size_t i = 0; i < source.cells.size(); ++i) {
          source.cells[i] = i < used;
        }
        coverage.hit(operation);
      }
      break;
    case Event::Retire:
      if (source.phase == Phase::Live || source.phase == Phase::Retiring) {
        owner.backing->retire();
        source.phase = Phase::Retiring;
        coverage.hit(operation);
      }
      break;
    case Event::Release:
      if (source.phase == Phase::Live || source.phase == Phase::Retiring) {
        ASSERT_TRUE(owner.backing->destroy([] noexcept { return confirmed; }));
        owner.backing.reset();
        source = {};
        coverage.hit(operation);
        coverage.late_releases += oracle.closing ? 1U : 0U;
      }
      break;
    case Event::Failure:
      if (source.phase == Phase::Live || source.phase == Phase::Retiring) {
        ASSERT_TRUE(owner.backing->destroy([] noexcept { return uncertain; }));
        source.phase = Phase::Failed;
        coverage.hit(operation);
      }
      break;
    case Event::Quarantine:
      if (source.phase == Phase::Failed &&
          count(oracle.owners).records <
              ProcessMemoryBudget::quarantine_capacity) {
        auto ticket = owner.backing->quarantine();
        ASSERT_TRUE(ticket);
        owner.quarantine.emplace(std::move(*ticket));
        owner.backing.reset();
        source.phase = Phase::Quarantined;
        coverage.hit(operation);
      }
      break;
    case Event::Reconcile:
      if (source.phase == Phase::Quarantined) {
        ASSERT_TRUE(owner.quarantine->reconcile(confirmed));
        owner.quarantine.reset();
      } else if (source.phase == Phase::Failed) {
        ASSERT_TRUE(owner.backing->reconcile(confirmed));
        owner.backing.reset();
      } else {
        break;
      }
      source = {};
      coverage.hit(operation);
      coverage.late_releases += oracle.closing ? 1U : 0U;
      break;
    case Event::Observe:
      if (!oracle.closing) {
        const auto c = count(oracle.owners);
        const bool deficit_before =
            oracle.started &&
            oracle.epoch_commitments + margin >
                std::min(oracle.host_spare, oracle.ancestor_spare);
        oracle.epoch_commitments = c.fixed + c.dynamic;
        oracle.host_spare = static_cast<int>(random() % 200);
        oracle.ancestor_spare = static_cast<int>(random() % 200);
        oracle.high = amount < 5;
        oracle.observed = now;
        oracle.expiry = now + static_cast<ObservationTick>(amount);
        const std::array ancestors{
            ExternalLimit{baseline + bytes(oracle.ancestor_spare) + 60, 60}};
        ASSERT_TRUE(budget->observe(
            budget->capture_observation(),
            {1, now, oracle.expiry, baseline + bytes(oracle.host_spare),
             ancestors,
             oracle.high ? ObservedPressure::High : ObservedPressure::Normal},
            now));
        oracle.started = true;
        ++oracle.epoch;
        oracle.epoch_grants.clear();
        coverage.hit(operation);
        if (oracle.epoch_commitments + margin >
            std::min(oracle.host_spare, oracle.ancestor_spare)) {
          ++coverage.deficits;
        } else if (deficit_before) {
          ++coverage.recoveries;
        }
      }
      break;
    case Event::Count:
      std::abort();
    }
    oracle.check(budget->snapshot(now), now);
    for (std::size_t i = 0; i < owner_slots; ++i) {
      if (oracle.owners[i].phase == Phase::Pending) {
        EXPECT_EQ(actual[i].pending.bytes(), oracle.owners[i].cells.size());
      } else {
        EXPECT_EQ(actual[i].pending.bytes(), 0);
      }
    }
    if (::testing::Test::HasFailure()) {
      return;
    }
  }
  // Release all remaining legitimate owners after closing.
  for (std::size_t i = 0; i < owner_slots; ++i) {
    auto &owner = actual[i];
    if (owner.quarantine) {
      ASSERT_TRUE(owner.quarantine->reconcile(confirmed));
    } else if (owner.backing) {
      const auto phase = oracle.owners[i].phase;
      if (phase == Phase::Failed) {
        ASSERT_TRUE(owner.backing->reconcile(confirmed));
      } else {
        ASSERT_TRUE(owner.backing->destroy([] noexcept { return confirmed; }));
      }
    } else {
      owner.pending.cancel();
    }
    oracle.owners[i] = {};
    oracle.check(budget->snapshot(steps), steps);
  }
  std::printf("oracle seed=%u transitions=%u passed\n", seed, steps);
}

TEST(MemoryBudgetOracle, SeededOwnershipAndEpochSequences) {
  constexpr std::array<uint32_t, 8> seeds{
      1, 21, 97, 429, 8289, 0xC041, 0xA110C, 0xB00201,
  };
  Coverage coverage;
  for (const uint32_t seed : seeds) {
    ASSERT_NO_FATAL_FAILURE(sequence(seed, coverage));
    ASSERT_FALSE(::testing::Test::HasFailure());
  }
  for (const auto hits : coverage.events) {
    EXPECT_GT(hits, 0);
  }
  EXPECT_GT(coverage.rejected, 0);
  EXPECT_GT(coverage.deficits, 0);
  EXPECT_GT(coverage.recoveries, 0);
  EXPECT_GT(coverage.late_releases, 0);
}

} // namespace
} // namespace Coring5
