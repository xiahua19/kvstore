#pragma once

#include <atomic>

#if defined(__x86_64__)
#include <immintrin.h>
#define KV_PAUSE() _mm_pause()
#elif defined(__aarch64__) || defined(__arm__)
#define KV_PAUSE() __asm__ __volatile__("yield")
#else
#define KV_PAUSE()
#endif

namespace kvstore {

// A spin lock for critical sections that are a few dozen instructions long,
// such as a hash shard. Threads that fail to acquire spin on a load before
// retrying, so the cache line is not written by every waiter.
class SpinLock {
public:
    SpinLock() = default;
    SpinLock(const SpinLock&) = delete;
    SpinLock& operator=(const SpinLock&) = delete;

    void lock() {
        if (!locked_.exchange(true, std::memory_order_acquire)) {
            return;
        }
        while (true) {
            while (locked_.load(std::memory_order_relaxed)) {
                KV_PAUSE();
            }
            if (!locked_.exchange(true, std::memory_order_acquire)) {
                return;
            }
        }
    }

    bool try_lock() {
        return !locked_.exchange(true, std::memory_order_acquire);
    }

    void unlock() { locked_.store(false, std::memory_order_release); }

private:
    std::atomic<bool> locked_{false};
};

}  // namespace kvstore
