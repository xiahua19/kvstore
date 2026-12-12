#pragma once

// Count-Min Sketch for key popularity, as used by Mooncake Store to decide
// which keys are hot. Counters are 8-bit atomics so that every thread can
// record an access without a lock; the estimate is the minimum over the rows,
// which never under-counts and over-counts only when keys collide.

#include <atomic>
#include <cstdint>
#include <string_view>
#include <vector>

#include "kvstore/hash.h"

namespace kvstore {

class CountMinSketch {
public:
    explicit CountMinSketch(size_t width = 1U << 18, size_t depth = 4)
        : cells_(width * depth), width_(width), depth_(depth) {}

    void Add(std::string_view key) {
        for (size_t row = 0; row < depth_; ++row) {
            const size_t index = Cell(key, row);
            uint8_t expected = cells_[index].load(std::memory_order_relaxed);
            while (expected < 0xffU &&
                   !cells_[index].compare_exchange_weak(
                       expected, static_cast<uint8_t>(expected + 1),
                       std::memory_order_relaxed)) {
            }
        }
        // Age the counts: halve them once per `width_` updates so that keys
        // that were hot earlier do not stay hot forever.
        if (updates_.fetch_add(1, std::memory_order_relaxed) % width_ == 0) {
            Decay();
        }
    }

    uint32_t Estimate(std::string_view key) const {
        uint32_t minimum = 0xffU;
        for (size_t row = 0; row < depth_; ++row) {
            const uint32_t count =
                cells_[Cell(key, row)].load(std::memory_order_relaxed);
            minimum = count < minimum ? count : minimum;
        }
        return minimum;
    }

private:
    size_t Cell(std::string_view key, size_t row) const {
        const uint64_t hash = HashBytes(key.data(), key.size(), row + 1);
        return row * width_ + hash % width_;
    }

    // Halves every counter. Races with a concurrent Add may lose that one
    // increment, which is acceptable for an estimate.
    void Decay() {
        for (auto& cell : cells_) {
            uint8_t expected = cell.load(std::memory_order_relaxed);
            while (expected > 0 &&
                   !cell.compare_exchange_weak(
                       expected, static_cast<uint8_t>(expected >> 1),
                       std::memory_order_relaxed)) {
            }
        }
    }

    std::vector<std::atomic<uint8_t>> cells_;
    const size_t width_;
    const size_t depth_;
    std::atomic<uint64_t> updates_{0};
};

}  // namespace kvstore
