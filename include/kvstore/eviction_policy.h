#pragma once

// EvictionPolicy decides which replicas of an object eviction may release.
// What no policy can override is enforced by the Evictor before the policy
// is consulted: a hard-pinned object and an object whose lease has not run
// out are left alone.
//
// A policy may also defer an object (kDeferred): take it only if a run cannot
// free enough without it. The evictor makes a second pass with
// EvictionCandidate::fallback set for exactly those objects.

#include <cstdint>
#include <memory>
#include <optional>
#include <string_view>
#include <vector>

#include "kvstore/count_min_sketch.h"
#include "kvstore/expected.h"
#include "kvstore/object_meta.h"

namespace kvstore {

struct EvictionCandidate {
    const ObjectMeta& object;
    int64_t now_ns;
    bool fallback;
};

enum class SkipReason : uint8_t {
    kDeferred,  // the policy takes it only on the fallback pass
    kNothingToRelease,
};

inline constexpr std::string_view ToString(SkipReason reason) {
    switch (reason) {
        case SkipReason::kDeferred:
            return "deferred";
        case SkipReason::kNothingToRelease:
            return "nothing_to_release";
    }
    return "unknown";
}

// Replica indices to release, or the reason the object is skipped.
using EvictionDecision = Expected<std::vector<size_t>, SkipReason>;

inline std::vector<size_t> AllReplicas(const ObjectMeta& object) {
    std::vector<size_t> indices(object.replicas.size());
    for (size_t i = 0; i < indices.size(); ++i) {
        indices[i] = i;
    }
    return indices;
}

enum class EvictionPolicyKind : uint8_t { kLru, kFrequency };

class EvictionPolicy {
public:
    virtual ~EvictionPolicy() = default;

    virtual EvictionDecision Decide(
        const EvictionCandidate& candidate) const = 0;

    // Called once per read of `key`.
    virtual void OnAccess(std::string_view key) { (void)key; }

    virtual std::string_view name() const = 0;
};

// Least recently used: every object it is offered is released in full.
class LruPolicy final : public EvictionPolicy {
public:
    EvictionDecision Decide(const EvictionCandidate& candidate) const override {
        return AllReplicas(candidate.object);
    }
    std::string_view name() const override { return "lru"; }
};

// LRU that defers keys seen often enough to be worth keeping. A key counts
// as hot after it has been read `hot_threshold` times without a long gap,
// because the sketch ages its counts.
class FrequencyPolicy final : public EvictionPolicy {
public:
    explicit FrequencyPolicy(uint32_t hot_threshold = 4)
        : hot_threshold_(hot_threshold) {}

    EvictionDecision Decide(const EvictionCandidate& candidate) const override {
        if (!candidate.fallback &&
            sketch_.Estimate(candidate.object.key) >= hot_threshold_) {
            return Unexpected(SkipReason::kDeferred);
        }
        return AllReplicas(candidate.object);
    }

    void OnAccess(std::string_view key) override { sketch_.Add(key); }

    std::string_view name() const override { return "frequency"; }

private:
    mutable CountMinSketch sketch_;
    const uint32_t hot_threshold_;
};

inline std::unique_ptr<EvictionPolicy> CreateEvictionPolicy(
    EvictionPolicyKind kind) {
    switch (kind) {
        case EvictionPolicyKind::kLru:
            return std::make_unique<LruPolicy>();
        case EvictionPolicyKind::kFrequency:
            return std::make_unique<FrequencyPolicy>();
    }
    return std::make_unique<LruPolicy>();
}

}  // namespace kvstore
