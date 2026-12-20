#include "coring5/runtime/MemoryPlan.hpp"

#include <gtest/gtest.h>
#include <limits>

namespace Coring5 {
namespace {

namespace Plan = MemoryPlan;
using Plan::CostBasis;
using namespace MemorySize;
constexpr Bytes max_bytes = std::numeric_limits<Bytes>::max();
constexpr auto max_slots = std::numeric_limits<uint32_t>::max();

constexpr Plan::ArrayLayout known_array(Bytes stride, Bytes prefix = 0) {
  return {stride, prefix, 1, max_slots, CostBasis::Exact, true};
}

static_assert(add(10, 5) == 15);
static_assert(!subtract(0, 1));
static_assert(align_up(max_bytes, 1) == max_bytes);
static_assert(narrow<uint32_t>(max_slots) == max_slots);

template <class To, class From>
concept Narrowable = requires(From value) { narrow<To>(value); };

static_assert(Narrowable<unsigned, char> && Narrowable<unsigned, wchar_t>);
static_assert(Narrowable<char8_t, char32_t> && Narrowable<bool, int>);
static_assert(!Narrowable<int, unsigned> && !Narrowable<double, unsigned>);
static_assert(!Narrowable<unsigned, float> &&
              !Narrowable<unsigned, const char *>);
static_assert(narrow<unsigned>(char{42}) == 42);
static_assert(narrow<unsigned>(L'A') == static_cast<unsigned>(L'A'));
static_assert(narrow<unsigned>(true) == 1 && narrow<unsigned>(false) == 0);
static_assert(narrow<bool>(0) == false && narrow<bool>(1) == true);
static_assert(!narrow<bool>(2) && !narrow<bool>(-1));
static_assert(narrow<unsigned char>(255) == 255);
static_assert(!narrow<unsigned char>(256) && !narrow<unsigned char>(-1));
static_assert(narrow<char8_t>(char32_t{255}) == char8_t{255});
static_assert(!narrow<char8_t>(char32_t{256}));
static_assert(!narrow<uint64_t>(std::numeric_limits<int64_t>::min()));
static_assert(narrow<uint64_t>(std::numeric_limits<int64_t>::max()) ==
              static_cast<uint64_t>(std::numeric_limits<int64_t>::max()));
static_assert(narrow<uint64_t>(max_bytes) == max_bytes);

TEST(MemorySizing, RepresentationBoundaries) {
  EXPECT_EQ(add(max_bytes - 1, 1), max_bytes);
  EXPECT_EQ(add(max_bytes, 1).error_or(Error{Errc::Ok}).code, Errc::TooLarge);
  EXPECT_EQ(subtract(max_bytes, max_bytes), 0);
  EXPECT_EQ(subtract(1, 2).error_or(Error{Errc::Ok}).code, Errc::TooLarge);
  EXPECT_EQ(multiply(max_bytes, 0), 0);
  EXPECT_EQ(multiply(max_bytes, 2).error_or(Error{Errc::Ok}).code,
            Errc::TooLarge);
  EXPECT_EQ(align_up(17, 16), 32);
  EXPECT_EQ(align_up(17, 0).error_or(Error{Errc::Ok}).code,
            Errc::InvalidArgument);
  EXPECT_EQ(align_up(17, 3).error_or(Error{Errc::Ok}).code,
            Errc::InvalidArgument);
  EXPECT_EQ(align_up(max_bytes - 7, 8), max_bytes - 7);
  EXPECT_EQ(align_up(max_bytes - 6, 8).error_or(Error{Errc::Ok}).code,
            Errc::TooLarge);
  EXPECT_EQ(page_round(0, 4096), 0);
  EXPECT_EQ(page_round(5001, 4096), 8192);
  EXPECT_EQ(from_kib(64), 65536);
  EXPECT_EQ(from_mib(max_bytes / MiB + 1).error_or(Error{Errc::Ok}).code,
            Errc::TooLarge);
  EXPECT_EQ(from_kib(max_bytes / KiB + 1).error_or(Error{Errc::Ok}).code,
            Errc::TooLarge);
  EXPECT_EQ(
      narrow<uint32_t>(Bytes{max_slots} + 1).error_or(Error{Errc::Ok}).code,
      Errc::TooLarge);
  EXPECT_EQ(narrow<uint32_t>(-1).error_or(Error{Errc::Ok}).code,
            Errc::TooLarge);
  EXPECT_EQ(array_bytes(3, 5, 1, 16, 3), 16);
  EXPECT_EQ(array_bytes(3, 5, 2, 16, 3), 32);
  EXPECT_EQ(array_bytes(4, 5, 2, 16, 3).error_or(Error{Errc::Ok}).code,
            Errc::TooLarge);
  EXPECT_EQ(array_bytes(1, max_bytes, 1, 1, 3).error_or(Error{Errc::Ok}).code,
            Errc::TooLarge);
  EXPECT_EQ(saturating_sub(1, 2), 0);
}

TEST(MemorySizing, VerifiedOwnerLayoutsAndMetadata) {
  const auto pool = Plan::pool(32, known_array(9872), known_array(4));
  ASSERT_TRUE(pool);
  EXPECT_EQ(pool->bytes, 316032);
  EXPECT_TRUE(pool->external_uncertainty);
  EXPECT_EQ(pool->basis, CostBasis::Exact);
  EXPECT_EQ(Plan::pool(Bytes{max_slots} + 1, known_array(1), known_array(4))
                .error_or(Error{Errc::Ok})
                .code,
            Errc::TooLarge);
  const auto empty = Plan::arrays(0, known_array(296, 8));
  ASSERT_TRUE(empty);
  EXPECT_EQ(empty->bytes, 8);
  const auto relay = Plan::relay(MiB + 4095, 4096, known_array(4), 4096);
  ASSERT_TRUE(relay);
  EXPECT_EQ(relay->bytes, 1049600);
  const auto stage = Plan::stage(32, 20480, 16512, known_array(4), 4096);
  ASSERT_TRUE(stage);
  EXPECT_EQ(stage->bytes, 3297920);
  const auto wider_response = Plan::stage(1, 10, 4097, known_array(4), 4096);
  ASSERT_TRUE(wider_response);
  EXPECT_EQ(wider_response->bytes, 24606);
  EXPECT_EQ(Plan::chunks(max_slots, 4096, known_array(4), 4096)
                .error_or(Error{Errc::Ok})
                .code,
            Errc::TooLarge);
  EXPECT_EQ(Plan::stage(max_bytes, 20480, 16512, known_array(4), 4096)
                .error_or(Error{Errc::Ok})
                .code,
            Errc::TooLarge);

  const auto closed = Plan::arrays(32, known_array(12));
  const auto ready = Plan::arrays(32, known_array(8));
  const auto timer = Plan::arrays(1024, known_array(40));
  ASSERT_TRUE(closed && ready && timer);
  EXPECT_EQ(closed->bytes + ready->bytes + timer->bytes, 41600);

  EXPECT_EQ(Plan::arrays(0, {}).error_or(Error{Errc::Ok}).code,
            Errc::Unsupported);
  EXPECT_EQ(Plan::fixed_metadata(std::nullopt, CostBasis::Exact, false)
                .error_or(Error{Errc::Ok})
                .code,
            Errc::Unsupported);
  const auto wrapper = Plan::fixed_metadata(256, CostBasis::UpperBound, false);
  ASSERT_TRUE(wrapper);
  const auto subtotal = Plan::combine(*wrapper, *pool);
  ASSERT_TRUE(subtotal);
  EXPECT_EQ(subtotal->basis, CostBasis::UpperBound);
  EXPECT_EQ(subtotal->bytes, 316288);
  EXPECT_TRUE(subtotal->external_uncertainty);
  EXPECT_EQ(Plan::combine({max_bytes, CostBasis::Exact, false}, *wrapper)
                .error_or(Error{Errc::Ok})
                .code,
            Errc::TooLarge);
}

TEST(MemorySizing, RingMappingIdentitiesAndProvidedBuffers) {
  using Mapping = Plan::RingLayout::Mapping;
  Plan::RingLayout layout{Mapping::Shared, 128, 256, 0,
                          std::nullopt,    64,  64,  16};
  const auto shared = Plan::ring(layout, 4096);
  ASSERT_TRUE(shared);
  EXPECT_EQ(shared->sq.bytes, 8192);
  EXPECT_FALSE(shared->cq);
  EXPECT_EQ(shared->sqes.bytes, 8192);
  EXPECT_EQ(shared->total.bytes, 16384);
  EXPECT_TRUE(shared->total.external_uncertainty);

  layout.mapping = Mapping::Separate;
  EXPECT_EQ(Plan::ring(layout, 4096).error_or(Error{Errc::Ok}).code,
            Errc::InvalidArgument);
  layout.sq_prefix_bytes = 64;
  layout.sq_array_offset = 64;
  const auto separate = Plan::ring(layout, 4096);
  ASSERT_TRUE(separate && separate->cq);
  EXPECT_EQ(separate->sq.bytes, 4096);
  EXPECT_EQ(separate->cq->bytes, 8192);
  EXPECT_EQ(separate->total.bytes, 20480);
  layout.cqe_bytes = 32;
  EXPECT_EQ(Plan::ring(layout, 4096).error_or(Error{Errc::Ok}).code,
            Errc::Unsupported);
  layout.cqe_bytes = 16;
  layout.cq_entries_offset = max_bytes;
  EXPECT_EQ(Plan::ring(layout, 4096).error_or(Error{Errc::Ok}).code,
            Errc::TooLarge);

  const auto buffers = Plan::provided_buffers(64, 4096, 4096);
  ASSERT_TRUE(buffers);
  EXPECT_EQ(buffers->descriptors.bytes, 4096);
  EXPECT_EQ(buffers->payload.bytes, 262144);
  EXPECT_EQ(
      Plan::provided_buffers(1, 4096, 4096).error_or(Error{Errc::Ok}).code,
      Errc::InvalidArgument);
  EXPECT_FALSE(Plan::provided_buffers(65536, 4096, 4096));
}

TEST(MemorySizing, VerifiedTlsInputsWithoutLibraryDependency) {
  const auto control = Plan::tls_control(2, {16 * MiB, 96}, 4096);
  ASSERT_TRUE(control);
  EXPECT_EQ(control->bytes, 16 * MiB + 4096);
  const Plan::TlsWorkerLayout layout{2 * MiB, 256 * KiB, 32768,
                                     65536,   16384,     known_array(296, 8)};
  const auto worker = Plan::tls_worker(3, 65536, layout, 4096);
  ASSERT_TRUE(worker);
  EXPECT_EQ(worker->arena.bytes, 2 * MiB + 768 * KiB);
  EXPECT_EQ(worker->wire.bytes, 409600);
  EXPECT_EQ(worker->slots.bytes, 896);
  EXPECT_EQ(Plan::tls_worker(3, max_bytes, layout, 4096)
                .error_or(Error{Errc::Ok})
                .code,
            Errc::TooLarge);
  EXPECT_EQ(Plan::tls_control(0, {}, 4096).error_or(Error{Errc::Ok}).code,
            Errc::Unsupported);
}

} // namespace
} // namespace Coring5
