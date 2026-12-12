#pragma once

#include <cstdint>
#include <cstring>
#include <random>
#include <string_view>

namespace kvstore {

// A 64-bit hash for keys. It is deterministic across processes so that a
// later distributed version can route a key to a shard or a node from the
// hash alone.
inline uint64_t Mix64(uint64_t x) {
    x ^= x >> 33;
    x *= 0xff51afd7ed558ccdULL;
    x ^= x >> 33;
    x *= 0xc4ceb9fe1a85ec53ULL;
    x ^= x >> 33;
    return x;
}

inline uint64_t HashBytes(const void* data, size_t size,
                          uint64_t seed = 0x9e3779b97f4a7c15ULL) {
    const auto* bytes = static_cast<const uint8_t*>(data);
    uint64_t hash =
        seed ^ (static_cast<uint64_t>(size) * 0xc2b2ae3d27d4eb4fULL);
    while (size >= 8) {
        uint64_t word;
        std::memcpy(&word, bytes, sizeof(word));
        hash = Mix64(hash ^ word);
        bytes += sizeof(word);
        size -= sizeof(word);
    }
    if (size > 0) {
        uint64_t word = 0;
        std::memcpy(&word, bytes, size);
        hash = Mix64(hash ^ (word << 32));
    }
    return hash;
}

inline uint64_t HashKey(std::string_view key) {
    return HashBytes(key.data(), key.size());
}

// xorshift64* generator. Every random choice in the store goes through this
// class so that a seeded store behaves reproducibly in tests.
class Random {
public:
    explicit Random(uint64_t seed = 0x2545f4914f6cdd1dULL)
        : state_(Mix64(seed)) {}

    uint64_t Next() {
        state_ ^= state_ >> 12;
        state_ ^= state_ << 25;
        state_ ^= state_ >> 27;
        return state_ * 0x2545f4914f6cdd1dULL;
    }

    // Uniform in [0, bound). `bound` must be positive.
    size_t Next(size_t bound) {
        return static_cast<size_t>((static_cast<__uint128_t>(Next()) *
                                    static_cast<__uint128_t>(bound)) >>
                                   64);
    }

    static Random FromEntropy() { return Random(std::random_device{}()); }

private:
    uint64_t state_;
};

}  // namespace kvstore
