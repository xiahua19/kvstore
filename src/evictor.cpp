#include "kvstore/evictor.h"

#include <optional>
#include <utility>
#include <vector>

#include "kvstore/time.h"

namespace kvstore {

Evictor::Evictor(ObjectTable& table, const EvictionPolicy& policy)
    : table_(table), policy_(policy) {}

EvictionReport Evictor::EvictBytes(size_t goal_bytes) {
    EvictionReport report;
    std::unique_lock<std::mutex> run(run_mutex_, std::try_to_lock);
    if (!run.owns_lock()) {
        return report;
    }

    const int64_t now = NowNs();
    const size_t shard_count = table_.shard_count();
    const size_t start = next_shard_.fetch_add(1) % shard_count;

    for (int pass = 0; pass < 2 && report.freed_bytes < goal_bytes; ++pass) {
        const bool fallback = pass == 1;
        for (size_t i = 0; i < shard_count && report.freed_bytes < goal_bytes;
             ++i) {
            std::vector<BufferHandle> released;
            std::vector<std::shared_ptr<ObjectMeta>> evicted;
            report.freed_bytes += table_.EvictOldest(
                (start + i) % shard_count,
                [&](const ObjectMeta& object)
                    -> std::optional<std::vector<size_t>> {
                    ++report.scanned;
                    // The fallback pass revisits what the first one
                    // skipped, so only the first pass counts objects.
                    if (object.hard_pinned) {
                        if (!fallback) {
                            ++report.skipped_pinned;
                        }
                        return std::nullopt;
                    }
                    if (!object.lease.IsExpired(now)) {
                        if (!fallback) {
                            ++report.skipped_leased;
                        }
                        return std::nullopt;
                    }
                    EvictionDecision decision = policy_.Decide(
                        EvictionCandidate{object, now, fallback});
                    if (!decision) {
                        if (decision.error() == SkipReason::kDeferred) {
                            ++report.deferred;
                        }
                        return std::nullopt;
                    }
                    return std::move(decision).value();
                },
                [&report, goal_bytes](size_t freed_in_shard) {
                    return report.freed_bytes + freed_in_shard >= goal_bytes;
                },
                kMaxScanPerShard, released, evicted);
            report.evicted_objects += evicted.size();
            // `released` and `evicted` go out of scope here, with no shard
            // lock held, so the memory is returned outside the lock.
        }
    }
    return report;
}

}  // namespace kvstore
