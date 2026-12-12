#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>

#include "kvstore/time.h"

namespace kvstore {

// A lock-free shared deadline for one object. A read extends the deadline to
// now + ttl with a compare-and-swap, so the eviction thread can test
// IsExpired() without taking any lock. The same design as Mooncake's Lease.
class Lease {
public:
    // Extends the deadline to now + ttl. Never shortens an existing lease.
    void Grant(int64_t ttl_ns) {
        if (ttl_ns <= 0) {
            return;
        }
        const int64_t new_deadline = NowNs() + ttl_ns;
        int64_t current = deadline_ns_.load(std::memory_order_relaxed);
        while (current < new_deadline &&
               !deadline_ns_.compare_exchange_weak(current, new_deadline,
                                                   std::memory_order_relaxed)) {
        }
    }

    void Clear() { deadline_ns_.store(0, std::memory_order_relaxed); }

    bool IsExpired(int64_t now_ns) const {
        return now_ns >= deadline_ns_.load(std::memory_order_relaxed);
    }

    int64_t deadline_ns() const {
        return deadline_ns_.load(std::memory_order_relaxed);
    }

    static constexpr int64_t MsToNs(std::chrono::milliseconds ttl) {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(ttl)
            .count();
    }

private:
    std::atomic<int64_t> deadline_ns_{0};
};

}  // namespace kvstore
