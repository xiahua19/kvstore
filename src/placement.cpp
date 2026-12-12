#include "kvstore/placement.h"

#include <algorithm>
#include <numeric>

namespace kvstore {

namespace {

double FreeRatio(const SegmentState& segment) {
    return segment.capacity == 0
               ? 0.0
               : static_cast<double>(segment.capacity - segment.used) /
                     static_cast<double>(segment.capacity);
}

// Sorts the ids by how free their segments are, most free first, with the
// lower id first between equals so that the order is deterministic.
void SortByFreeRatio(std::span<const SegmentState> segments,
                     std::span<uint16_t> ids) {
    std::sort(ids.begin(), ids.end(), [segments](uint16_t a, uint16_t b) {
        const double free_a = FreeRatio(segments[a]);
        const double free_b = FreeRatio(segments[b]);
        if (free_a != free_b) {
            return free_a > free_b;
        }
        return a < b;
    });
}

}  // namespace

void RandomPlacementPolicy::Rank(std::span<const SegmentState> segments,
                                 const PlacementRequest& request, Random& rng,
                                 std::span<uint16_t> order) const {
    (void)request;
    for (size_t i = 0; i < order.size(); ++i) {
        order[i] = segments[i].id;
    }
    // Fisher-Yates shuffle, which needs fewer random numbers than picking
    // each position separately.
    for (size_t i = order.size(); i > 1; --i) {
        std::swap(order[i - 1], order[rng.Next(i)]);
    }
}

void FreeRatioFirstPlacementPolicy::Rank(std::span<const SegmentState> segments,
                                         const PlacementRequest& request,
                                         Random& rng,
                                         std::span<uint16_t> order) const {
    (void)request;
    (void)rng;
    for (size_t i = 0; i < order.size(); ++i) {
        order[i] = segments[i].id;
    }
    SortByFreeRatio(segments, order);
}

void LocalFirstPlacementPolicy::Rank(std::span<const SegmentState> segments,
                                     const PlacementRequest& request,
                                     Random& rng,
                                     std::span<uint16_t> order) const {
    (void)request;
    (void)rng;
    for (size_t i = 0; i < order.size(); ++i) {
        order[i] = segments[i].id;
    }
    SortByFreeRatio(segments, order);
    std::stable_sort(
        order.begin(), order.end(), [segments, this](uint16_t a, uint16_t b) {
            const bool local_a = segments[a].host_id == local_host_id_;
            const bool local_b = segments[b].host_id == local_host_id_;
            return local_a > local_b;
        });
}

std::unique_ptr<PlacementPolicy> CreatePlacementPolicy(
    PlacementPolicyKind kind, const std::string& local_host_id) {
    switch (kind) {
        case PlacementPolicyKind::kRandom:
            return std::make_unique<RandomPlacementPolicy>();
        case PlacementPolicyKind::kFreeRatioFirst:
            return std::make_unique<FreeRatioFirstPlacementPolicy>();
        case PlacementPolicyKind::kLocalFirst:
            return std::make_unique<LocalFirstPlacementPolicy>(local_host_id);
    }
    return std::make_unique<FreeRatioFirstPlacementPolicy>();
}

ReplicaAllocator::ReplicaAllocator(const SegmentRegistry& registry,
                                   std::unique_ptr<PlacementPolicy> policy)
    : registry_(registry), policy_(std::move(policy)) {}

Expected<std::vector<Replica>, ErrorCode> ReplicaAllocator::Allocate(
    const PlacementRequest& request, Random& rng) const {
    // Per-thread buffers: a put must not allocate to choose its segments.
    thread_local std::vector<SegmentState> segments;
    thread_local std::vector<uint16_t> order;
    const std::span<const std::shared_ptr<Segment>> mounted = registry_.All();
    registry_.States(segments);
    if (segments.size() < request.replica_count) {
        return Unexpected(ErrorCode::kNotEnoughSegments);
    }
    bool fits_somewhere = false;
    for (const auto& segment : segments) {
        fits_somewhere =
            fits_somewhere || request.size <= segment.max_object_size;
    }
    if (!fits_somewhere) {
        return Unexpected(ErrorCode::kObjectTooLarge);
    }

    std::vector<Replica> replicas;
    replicas.reserve(request.replica_count);
    order.resize(segments.size());
    policy_->Rank(segments, request, rng, order);
    for (const uint16_t id : order) {
        if (replicas.size() == request.replica_count) {
            break;
        }
        BufferHandle buffer = mounted[id]->allocator().Allocate(request.size);
        if (!buffer) {
            continue;
        }
        ReplicaDescriptor descriptor;
        descriptor.segment_id = id;
        descriptor.offset = buffer->offset;
        descriptor.size = static_cast<uint32_t>(request.size);
        replicas.push_back(Replica{descriptor, std::move(buffer)});
    }
    if (replicas.size() < request.replica_count) {
        return Unexpected(ErrorCode::kNoMemory);
    }
    return replicas;
}

}  // namespace kvstore
