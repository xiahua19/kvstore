#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "kvstore/hash.h"
#include "kvstore/placement.h"
#include "test_util.h"

namespace {

using kvstore::ErrorCode;
using kvstore::PlacementPolicyKind;
using kvstore::SegmentRegistry;

// Three segments on two hosts: 0 and 2 on "a", 1 on "b".
void FillRegistry(SegmentRegistry& registry) {
    const char* hosts[] = {"a", "b", "a"};
    for (uint16_t i = 0; i < 3; ++i) {
        kvstore::SegmentOptions options;
        options.name = "segment-" + std::to_string(i);
        options.size = size_t{1} << 16;
        options.huge_pages = false;
        options.host_id = hosts[i];
        auto segment = kvstore::Segment::Create(i, options);
        KV_EXPECT(segment);
        registry.Add(segment.value());
    }
}

KVTEST(RandomPlacementUsesEverySegment) {
    SegmentRegistry registry;
    FillRegistry(registry);
    const kvstore::ReplicaAllocator allocator(
        registry,
        kvstore::CreatePlacementPolicy(PlacementPolicyKind::kRandom, "a"));
    kvstore::Random rng(7);
    int seen[3] = {0, 0, 0};
    for (int i = 0; i < 300; ++i) {
        auto replicas =
            allocator.Allocate(kvstore::PlacementRequest{64, 1}, rng);
        KV_EXPECT(replicas);
        if (replicas) {
            seen[replicas.value()[0].descriptor.segment_id] = 1;
        }
    }
    KV_EXPECT_EQ(seen[0] + seen[1] + seen[2], 3);
}

KVTEST(FreeRatioFirstFillsTheEmptiestSegment) {
    SegmentRegistry registry;
    FillRegistry(registry);
    const kvstore::ReplicaAllocator allocator(
        registry, kvstore::CreatePlacementPolicy(
                      PlacementPolicyKind::kFreeRatioFirst, "a"));
    kvstore::Random rng(7);
    int counts[3] = {0, 0, 0};
    std::vector<kvstore::Replica> held;
    for (int i = 0; i < 30; ++i) {
        auto replicas =
            allocator.Allocate(kvstore::PlacementRequest{64, 1}, rng);
        KV_EXPECT(replicas);
        if (replicas) {
            held.push_back(replicas.value()[0]);
            ++counts[replicas.value()[0].descriptor.segment_id];
        }
    }
    KV_EXPECT_EQ(counts[0], 10);
    KV_EXPECT_EQ(counts[1], 10);
    KV_EXPECT_EQ(counts[2], 10);
}

KVTEST(LocalFirstStaysOnTheLocalHost) {
    SegmentRegistry registry;
    FillRegistry(registry);
    const kvstore::ReplicaAllocator allocator(
        registry,
        kvstore::CreatePlacementPolicy(PlacementPolicyKind::kLocalFirst, "b"));
    kvstore::Random rng(7);
    for (int i = 0; i < 50; ++i) {
        auto replicas =
            allocator.Allocate(kvstore::PlacementRequest{64, 1}, rng);
        KV_EXPECT(replicas);
        if (replicas) {
            KV_EXPECT_EQ(replicas.value()[0].descriptor.segment_id,
                         uint16_t{1});
        }
    }
}

KVTEST(ReplicasLandInDistinctSegments) {
    SegmentRegistry registry;
    FillRegistry(registry);
    const kvstore::ReplicaAllocator allocator(
        registry, kvstore::CreatePlacementPolicy(
                      PlacementPolicyKind::kFreeRatioFirst, "a"));
    kvstore::Random rng(7);
    auto replicas = allocator.Allocate(kvstore::PlacementRequest{64, 3}, rng);
    KV_EXPECT(replicas);
    if (replicas) {
        KV_EXPECT_EQ(replicas.value().size(), size_t{3});
        for (size_t i = 0; i < replicas.value().size(); ++i) {
            for (size_t j = i + 1; j < replicas.value().size(); ++j) {
                KV_EXPECT(replicas.value()[i].descriptor.segment_id !=
                          replicas.value()[j].descriptor.segment_id);
            }
        }
    }
}

KVTEST(PlacementReportsWhyItCouldNotPlace) {
    SegmentRegistry registry;
    FillRegistry(registry);
    const kvstore::ReplicaAllocator allocator(
        registry, kvstore::CreatePlacementPolicy(
                      PlacementPolicyKind::kFreeRatioFirst, "a"));
    kvstore::Random rng(7);
    KV_EXPECT_ERR(allocator.Allocate(kvstore::PlacementRequest{64, 4}, rng),
                  ErrorCode::kNotEnoughSegments);
    KV_EXPECT_ERR(allocator.Allocate(
                      kvstore::PlacementRequest{(size_t{1} << 16) + 1, 1}, rng),
                  ErrorCode::kObjectTooLarge);
    // Each segment is 64K; three replicas of 32K fit, a fourth object of
    // 64K in one segment does not, because that segment is half full.
    auto big = allocator.Allocate(kvstore::PlacementRequest{1 << 15, 3}, rng);
    KV_EXPECT(big);
    KV_EXPECT_ERR(
        allocator.Allocate(kvstore::PlacementRequest{1 << 16, 1}, rng),
        ErrorCode::kNoMemory);
}

KVTEST(PoliciesRankEverySegmentExactlyOnce) {
    SegmentRegistry registry;
    FillRegistry(registry);
    std::vector<kvstore::SegmentState> segments;
    registry.States(segments);
    kvstore::Random rng(3);
    for (const PlacementPolicyKind kind :
         {PlacementPolicyKind::kRandom, PlacementPolicyKind::kFreeRatioFirst,
          PlacementPolicyKind::kLocalFirst}) {
        const auto policy = kvstore::CreatePlacementPolicy(kind, "a");
        std::vector<uint16_t> order(segments.size(), 0);
        policy->Rank(segments, kvstore::PlacementRequest{64, 1}, rng, order);
        KV_EXPECT_EQ(order.size(), segments.size());
        std::vector<bool> seen(segments.size(), false);
        for (const uint16_t id : order) {
            seen[id] = true;
        }
        for (const bool got : seen) {
            KV_EXPECT(got);
        }
        KV_EXPECT(!policy->name().empty());
    }
}

// Placement reads SegmentState on every write, so it has to track the
// allocator without a lock in the way.
KVTEST(SegmentStateTracksAllocations) {
    SegmentRegistry registry;
    FillRegistry(registry);
    std::vector<kvstore::SegmentState> segments;
    registry.States(segments);
    KV_EXPECT_EQ(segments.size(), size_t{3});
    KV_EXPECT_EQ(segments[1].id, uint16_t{1});
    KV_EXPECT_EQ(segments[1].host_id, std::string_view("b"));
    KV_EXPECT_EQ(segments[1].used, size_t{0});
    KV_EXPECT_EQ(segments[1].max_object_size, size_t{1} << 16);

    kvstore::BufferHandle held = registry.Get(1)->allocator().Allocate(1000);
    KV_EXPECT(held != nullptr);
    registry.States(segments);
    KV_EXPECT_EQ(segments[1].used, size_t{1024});
    KV_EXPECT_EQ(segments[0].used, size_t{0});

    held.reset();
    registry.States(segments);
    KV_EXPECT_EQ(segments[1].used, size_t{0});
}

}  // namespace
