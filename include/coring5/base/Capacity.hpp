#pragma once

#include <cstdint>

namespace Coring5 {

inline constexpr uint32_t kMaxWorkers = 1024;
inline constexpr uint32_t kCpuIdCount = 4096;
inline constexpr uint32_t kMaxListenersPerWorker = 1024;
// Linux 6.1 io_uring limits without IORING_SETUP_CLAMP.
inline constexpr uint32_t kDefaultRingSqEntries = 2048;
inline constexpr uint32_t kDefaultRingCqEntries = 8192;
inline constexpr uint32_t kMaxRingSqEntries = 32768;
inline constexpr uint32_t kMaxRingCqEntries = 2 * kMaxRingSqEntries;
inline constexpr uint32_t kMaxProvidedBuffers = 32768;
inline constexpr uint32_t kMaxReceiveBufferBytes = 1U << 20;
inline constexpr uint32_t kMaxTlsSlots = 64;
inline constexpr uint32_t kHttp1HeaderSlots = 128;
inline constexpr uint32_t kMaxHttp1StageBytes = 8U << 20;
inline constexpr uint32_t kMaxRespondBodyBytes = 1U << 20;
inline constexpr uint32_t kMaxLocationBytes = 8192;

} // namespace Coring5
