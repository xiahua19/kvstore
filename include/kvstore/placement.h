#pragma once

// Replica placement: which segments a new object's replicas go to. The
// policy ranks the segments from a snapshot of their occupancy, and the
// allocator walks that order until every replica has a block. On this node
// the segments are local memory zones; the same two classes choose among
// remote hosts once segments carry host ids, which is how Mooncake's
// ReplicaAllocator policies are split.

#include <cstdint>
#include <memory>
#include <string>
#include <span>
#include <string_view>
#include <vector>

#include "kvstore/error.h"
#include "kvstore/expected.h"
#include "kvstore/hash.h"
#include "kvstore/object_meta.h"
#include "kvstore/segment.h"

namespace kvstore {

enum class PlacementPolicyKind : uint8_t {
    kRandom,
    kFreeRatioFirst,
    kLocalFirst,
};

struct PlacementRequest {
    size_t size = 0;
    size_t replica_count = 1;
};

class PlacementPolicy {
public:
    virtual ~PlacementPolicy() = default;

    // Fills `order`, which has one slot per segment, with every segment id
    // in the order to try them for this request.
    virtual void Rank(std::span<const SegmentState> segments,
                      const PlacementRequest& request, Random& rng,
                      std::span<uint16_t> order) const = 0;

    virtual std::string_view name() const = 0;
};

// Spreads objects over the segments regardless of how full they are.
class RandomPlacementPolicy final : public PlacementPolicy {
public:
    void Rank(std::span<const SegmentState> segments,
              const PlacementRequest& request, Random& rng,
              std::span<uint16_t> order) const override;
    std::string_view name() const override { return "random"; }
};

// Prefers the segment with the most free space, which keeps the replicas
// evenly spread as segments fill up.
class FreeRatioFirstPlacementPolicy final : public PlacementPolicy {
public:
    void Rank(std::span<const SegmentState> segments,
              const PlacementRequest& request, Random& rng,
              std::span<uint16_t> order) const override;
    std::string_view name() const override { return "free-ratio-first"; }
};

// Prefers segments on the local host, then the emptiest among them. With
// every segment local this is free-ratio-first.
class LocalFirstPlacementPolicy final : public PlacementPolicy {
public:
    explicit LocalFirstPlacementPolicy(std::string local_host_id)
        : local_host_id_(std::move(local_host_id)) {}

    void Rank(std::span<const SegmentState> segments,
              const PlacementRequest& request, Random& rng,
              std::span<uint16_t> order) const override;
    std::string_view name() const override { return "local-first"; }

private:
    const std::string local_host_id_;
};

std::unique_ptr<PlacementPolicy> CreatePlacementPolicy(
    PlacementPolicyKind kind, const std::string& local_host_id);

// Allocates the replicas of one object, each in a different segment.
class ReplicaAllocator {
public:
    ReplicaAllocator(const SegmentRegistry& registry,
                     std::unique_ptr<PlacementPolicy> policy);

    // Returns kNotEnoughSegments when there are fewer segments than
    // replicas requested, kObjectTooLarge when no segment could hold the
    // object, and kNoMemory when the segments that could hold it are full.
    Expected<std::vector<Replica>, ErrorCode> Allocate(
        const PlacementRequest& request, Random& rng) const;

    const PlacementPolicy& policy() const { return *policy_; }

private:
    const SegmentRegistry& registry_;
    std::unique_ptr<PlacementPolicy> policy_;
};

}  // namespace kvstore
