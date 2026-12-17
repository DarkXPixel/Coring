#include "coring5/obs/Metrics.hpp"
#include "coring5/obs/SpscRing.hpp"
#include <gtest/gtest.h>
#include <sstream>
#include <thread>

using namespace Coring5;

TEST(Histogram, QuantilesAreBucketUpperBounds) {
  Log2Histogram h;
  EXPECT_EQ(h.quantile_upper_bound(0.5), 0U);
  for (int i = 0; i < 99; ++i) {
    h.record(1000); // bucket [512,1024)
  }
  h.record(10'000'000); // one outlier ~10ms
  EXPECT_EQ(h.count(), 100U);
  EXPECT_EQ(h.quantile_upper_bound(0.5), 1024U);
  EXPECT_GE(h.quantile_upper_bound(0.999), 10'000'000U);
}

TEST(Histogram, HugeValuesClampToLastBucket) {
  Log2Histogram h;
  h.record(UINT64_MAX);
  EXPECT_EQ(h.count(), 1U);
}

TEST(Metrics, RenderAggregatesShards) {
  std::vector<WorkerMetrics> shards(3);
  for (auto &s : shards) {
    inc(s.accepts, 5);
    inc(s.closes[static_cast<std::size_t>(Errc::Timeout)], 2);
  }
  const auto text = render_metrics(shards);
  EXPECT_NE(text.find("coring_accepts_total 15"), std::string::npos) << text;
  EXPECT_NE(text.find("reason=\"timeout\"} 6"), std::string::npos) << text;
  EXPECT_NE(text.find("coring_stale_events_total 0"), std::string::npos)
      << text;
}

TEST(Metrics, RenderRawLoopHistogramShards) {
  std::vector<WorkerMetrics> shards(2);
  inc(shards[1].accepts, 7);
  shards[0].loop_ns.record(0);
  shards[0].loop_ns.record(1023);
  shards[1].loop_ns.record(1024);
  shards[1].loop_ns.record(UINT64_MAX);

  std::istringstream text(render_loop_histograms(shards));
  std::string header;
  std::getline(text, header);
  ASSERT_EQ(header, "loop-histograms-v1 2 48");
  for (std::size_t worker = 0; worker < shards.size(); ++worker) {
    std::size_t id;
    uint64_t accepts;
    ASSERT_TRUE(text >> id >> accepts);
    EXPECT_EQ(id, worker);
    EXPECT_EQ(accepts, worker == 0 ? 0U : 7U);
    for (std::size_t b = 0; b < Log2Histogram::kBuckets; ++b) {
      uint64_t count;
      ASSERT_TRUE(text >> count);
      const bool recorded =
          worker == 0 ? b == 0 || b == 10 : b == 11 || b == 47;
      EXPECT_EQ(count, recorded ? 1U : 0U);
    }
  }
  std::string extra;
  EXPECT_FALSE(text >> extra);
}

TEST(SpscRing, FullRingDropsInsteadOfBlocking) {
  SpscRing<int, 4> r;
  for (int i = 0; i < 4; ++i) {
    EXPECT_TRUE(r.push(i));
  }
  EXPECT_FALSE(r.push(99));
  EXPECT_EQ(*r.pop(), 0);
  EXPECT_TRUE(r.push(99));
}

TEST(SpscRing, ProducerConsumerPreservesOrder) {
  SpscRing<uint32_t, 1024> r;
  constexpr uint32_t N = 200000;
  std::thread prod([&] {
    for (uint32_t i = 0; i < N;) {
      if (r.push(i)) {
        ++i;
      }
    }
  });
  uint32_t expected = 0;
  while (expected < N) {
    if (auto v = r.pop()) {
      ASSERT_EQ(*v, expected);
      ++expected;
    }
  }
  prod.join();
}

TEST(WorkerCapacity, ConcurrentReadersSeeCompleteOrUnavailableSample) {
  WorkerCapacityShard shard;
  EXPECT_FALSE(shard.read());
  std::jthread writer([&] {
    for (uint64_t gen = 1; gen <= 20000; ++gen) {
      WorkerCapacity value;
      value.generation = gen;
      value.observed_ns = gen * 1000;
      value.listeners = {gen + 1, gen};
      value.listeners_prepared = gen / 2;
      value.listeners_retiring = gen - value.listeners_prepared;
      shard.publish(value);
    }
  });
  for (unsigned i = 0; i < 20000; ++i) {
    if (const auto sample = shard.read()) {
      EXPECT_EQ(sample->observed_ns, sample->generation * 1000);
      EXPECT_EQ(sample->listeners.capacity - sample->listeners.used, 1U);
      EXPECT_EQ(sample->listeners_retiring + sample->listeners_prepared,
                sample->listeners.used);
    }
  }
  writer.join();
  ASSERT_TRUE(shard.read());
  EXPECT_EQ(shard.read()->generation, 20000U);
}
