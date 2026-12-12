#pragma once

#include <chrono>
#include <cstdint>

namespace kvstore {

// Wall-clock nanoseconds since the epoch. Leases and last-access times are
// stored this way (rather than as a monotonic clock) so that they can be
// serialized into remote metadata when the store grows beyond one node.
inline int64_t NowNs() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

}  // namespace kvstore
