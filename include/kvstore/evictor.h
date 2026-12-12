#pragma once

// The evictor walks the object table's LRU lists, least recent first, and
// asks the policy which replicas to release until it has freed the requested
// number of bytes. Like Mooncake's evictor, it enforces what no policy may
// override (hard pins and live leases) and runs the loop, while the policy
// only decides.
//
// Runs never overlap: a second caller finds the run mutex held and returns
// at once, because the running pass will see the same memory pressure.
// Each run starts from the shard after the one the previous run stopped at,
// so pressure is spread over the whole table.

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>

#include "kvstore/eviction_policy.h"
#include "kvstore/object_table.h"

namespace kvstore {

struct EvictionReport {
    size_t scanned = 0;
    size_t evicted_objects = 0;
    size_t freed_bytes = 0;
    size_t skipped_pinned = 0;
    size_t skipped_leased = 0;
    size_t deferred = 0;
};

class Evictor {
public:
    Evictor(ObjectTable& table, const EvictionPolicy& policy);

    // Releases up to `goal_bytes`. Objects the policy deferred are taken
    // only if the first pass falls short of the goal.
    EvictionReport EvictBytes(size_t goal_bytes);

private:
    static constexpr size_t kMaxScanPerShard = 256;

    ObjectTable& table_;
    const EvictionPolicy& policy_;
    std::mutex run_mutex_;
    std::atomic<size_t> next_shard_{0};
};

}  // namespace kvstore
