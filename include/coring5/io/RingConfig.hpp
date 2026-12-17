#pragma once

#include "coring5/base/Capacity.hpp"
#include <cstdint>

namespace Coring5 {

struct RingConfig {
  uint32_t sq_entries{kDefaultRingSqEntries};
  uint32_t cq_entries{kDefaultRingCqEntries};
  bool defer_taskrun{true};
  bool enforce_min_kernel{true}; // reject kernels older than 6.1
};

} // namespace Coring5
