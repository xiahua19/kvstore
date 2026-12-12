#include <atomic>
#include <cstdint>
#include <cstring>
#include <memory>
#include <thread>
#include <vector>

#include "kvstore/allocator.h"
#include "kvstore/hash.h"
#include "test_util.h"

namespace {

using kvstore::BufferHandle;

KVTEST(AllocatorRoundsRequestsUpToBlocks) {
    std::vector<uint8_t> arena(1 << 20);
    kvstore::BuddyAllocator allocator(arena.data(), arena.size(), 64);
    KV_EXPECT_EQ(allocator.RoundedSize(1), size_t{64});
    KV_EXPECT_EQ(allocator.RoundedSize(64), size_t{64});
    KV_EXPECT_EQ(allocator.RoundedSize(65), size_t{128});
    KV_EXPECT_EQ(allocator.RoundedSize(1000), size_t{1024});
}

KVTEST(AllocatorHandsOutDistinctBlocks) {
    std::vector<uint8_t> arena(1 << 20);
    kvstore::BuddyAllocator allocator(arena.data(), arena.size(), 64);
    std::vector<BufferHandle> blocks;
    for (int i = 0; i < 100; ++i) {
        blocks.push_back(allocator.Allocate(100));
        KV_EXPECT(blocks.back() != nullptr);
    }
    for (size_t i = 0; i < blocks.size(); ++i) {
        for (size_t j = i + 1; j < blocks.size(); ++j) {
            const bool disjoint =
                blocks[i]->offset + blocks[i]->size <= blocks[j]->offset ||
                blocks[j]->offset + blocks[j]->size <= blocks[i]->offset;
            KV_EXPECT(disjoint);
        }
    }
    KV_EXPECT_EQ(allocator.used(), size_t{100} * 128);
}

KVTEST(AllocatorSplitsTheSmallestFittingBlock) {
    std::vector<uint8_t> arena(1 << 16);
    kvstore::BuddyAllocator allocator(arena.data(), arena.size(), 64);
    const BufferHandle small = allocator.Allocate(64);
    KV_EXPECT_EQ(small->offset, size_t{0});
    // What is left is one 32K block and one 16K block, not a 48K hole.
    KV_EXPECT_EQ(allocator.largest_free_region(), size_t{1} << 15);
    const BufferHandle half = allocator.Allocate(1 << 15);
    const BufferHandle quarter = allocator.Allocate(1 << 14);
    KV_EXPECT_EQ(half->size, size_t{1} << 15);
    KV_EXPECT_EQ(quarter->size, size_t{1} << 14);
    KV_EXPECT(allocator.Allocate(1 << 14) == nullptr);
}

KVTEST(AllocatorCoalescesBuddiesOnRelease) {
    std::vector<uint8_t> arena(1 << 16);
    kvstore::BuddyAllocator allocator(arena.data(), arena.size(), 64);
    BufferHandle first = allocator.Allocate(1 << 15);
    BufferHandle second = allocator.Allocate(1 << 15);
    KV_EXPECT_EQ(allocator.used(), size_t{1} << 16);
    first = nullptr;
    KV_EXPECT_EQ(allocator.largest_free_region(), size_t{1} << 15);
    second = nullptr;
    KV_EXPECT_EQ(allocator.used(), size_t{0});
    KV_EXPECT_EQ(allocator.largest_free_region(), size_t{1} << 16);
}

KVTEST(AllocatorCoalescesOutOfOrderReleases) {
    std::vector<uint8_t> arena(1 << 12);
    kvstore::BuddyAllocator allocator(arena.data(), arena.size(), 64);
    std::vector<BufferHandle> blocks;
    for (int i = 0; i < 64; ++i) {
        blocks.push_back(allocator.Allocate(64));
    }
    KV_EXPECT_EQ(allocator.used(), size_t{1} << 12);
    // Free every other block: nothing can coalesce yet.
    for (size_t i = 0; i < blocks.size(); i += 2) {
        blocks[i] = nullptr;
    }
    KV_EXPECT_EQ(allocator.largest_free_region(), size_t{64});
    KV_EXPECT(allocator.Allocate(128) == nullptr);
    // The rest join them, and the whole arena comes back as one block.
    for (size_t i = 1; i < blocks.size(); i += 2) {
        blocks[i] = nullptr;
    }
    KV_EXPECT_EQ(allocator.largest_free_region(), size_t{1} << 12);
    KV_EXPECT_EQ(allocator.stats().free_bytes, size_t{1} << 12);
}

KVTEST(AllocatorAcceptsAnyArenaSize) {
    // 1000 blocks of 64 bytes is not a power of two.
    std::vector<uint8_t> arena(64000 + 37);
    kvstore::BuddyAllocator allocator(arena.data(), arena.size(), 64);
    KV_EXPECT_EQ(allocator.capacity(), size_t{64000});
    std::vector<BufferHandle> blocks;
    for (int i = 0; i < 1000; ++i) {
        blocks.push_back(allocator.Allocate(64));
        KV_EXPECT(blocks.back() != nullptr);
    }
    KV_EXPECT_EQ(allocator.used(), size_t{64000});
    KV_EXPECT(allocator.Allocate(64) == nullptr);
    for (auto& block : blocks) {
        block = nullptr;
    }
    KV_EXPECT_EQ(allocator.largest_free_region(), size_t{512} * 64);
}

KVTEST(AllocatorRejectsWhatItCannotHold) {
    std::vector<uint8_t> arena(1 << 12);
    kvstore::BuddyAllocator allocator(arena.data(), arena.size(), 64);
    KV_EXPECT(allocator.Allocate((1 << 12) + 1) == nullptr);
    const BufferHandle all = allocator.Allocate(1 << 12);
    KV_EXPECT(all != nullptr);
    KV_EXPECT_EQ(all->size, size_t{1} << 12);
}

KVTEST(AllocatorDataSurvivesNeighbourChurn) {
    std::vector<uint8_t> arena(1 << 20);
    kvstore::BuddyAllocator allocator(arena.data(), arena.size(), 64);
    // Allocate, fill, free and refill at random; a block's bytes must not
    // be touched while its handle is alive, and must be reusable after.
    std::vector<std::pair<BufferHandle, uint8_t>> live;
    kvstore::Random rng(42);
    size_t live_bytes = 0;
    for (int step = 0; step < 20000; ++step) {
        if (!live.empty() && rng.Next(2) == 0) {
            const size_t victim = rng.Next(live.size());
            std::memset(live[victim].first->data(), 0xCC,
                        live[victim].first->size);
            live_bytes -= live[victim].first->size;
            live[victim] = std::move(live.back());
            live.pop_back();
            continue;
        }
        const size_t size = 1 + rng.Next(4000);
        BufferHandle block = allocator.Allocate(size);
        if (block == nullptr) {
            continue;
        }
        std::memset(block->data(), static_cast<int>(step & 0xff), block->size);
        live.emplace_back(std::move(block), static_cast<uint8_t>(step & 0xff));
        live_bytes += live.back().first->size;
    }
    for (const auto& [block, fill] : live) {
        for (size_t i = 0; i < block->size; ++i) {
            if (block->data()[i] != fill) {
                KV_EXPECT(block->data()[i] == fill);
                break;
            }
        }
    }
    KV_EXPECT_EQ(allocator.used(), live_bytes);
    KV_EXPECT_EQ(allocator.stats().used + allocator.stats().free_bytes,
                 allocator.stats().capacity);
}

// Four zones of 1 MiB: nothing larger than a zone can be allocated, and
// space never moves from one zone to another.
KVTEST(AllocatorZonesAreIndependent) {
    std::vector<uint8_t> arena(size_t{4} << 20);
    kvstore::BuddyAllocator allocator(arena.data(), arena.size(), 64,
                                      size_t{1} << 20);
    KV_EXPECT_EQ(allocator.max_object_size(), size_t{1} << 20);
    KV_EXPECT(allocator.Allocate((size_t{1} << 20) + 1) == nullptr);

    std::vector<BufferHandle> blocks;
    for (int i = 0; i < 4; ++i) {
        blocks.push_back(allocator.Allocate(1 << 20));
        KV_EXPECT(blocks.back() != nullptr);
        KV_EXPECT_EQ(blocks.back()->offset, size_t{i} << 20);
    }
    KV_EXPECT(allocator.Allocate(64) == nullptr);
    KV_EXPECT_EQ(allocator.used(), allocator.capacity());

    blocks[2] = nullptr;
    KV_EXPECT_EQ(allocator.used(), size_t{3} << 20);
    // The other zones are full, so the freed zone is the one reused.
    const BufferHandle again = allocator.Allocate(1 << 20);
    KV_EXPECT(again != nullptr);
    KV_EXPECT_EQ(again->offset, size_t{2} << 20);
}

KVTEST(AllocatorIsSafeAcrossThreads) {
    std::vector<uint8_t> arena(1 << 22);
    kvstore::BuddyAllocator allocator(arena.data(), arena.size(), 64,
                                      size_t{1} << 20);
    std::atomic<int> failures{0};
    std::vector<std::thread> threads;
    for (int t = 0; t < 8; ++t) {
        threads.emplace_back([&, t] {
            kvstore::Random rng(static_cast<uint64_t>(t) + 1);
            std::vector<std::pair<BufferHandle, uint8_t>> live;
            for (int step = 0; step < 4000; ++step) {
                if (!live.empty() && rng.Next(2) == 0) {
                    const size_t victim = rng.Next(live.size());
                    const auto& [block, fill] = live[victim];
                    for (size_t i = 0; i < block->size; ++i) {
                        if (block->data()[i] != fill) {
                            failures.fetch_add(1);
                            break;
                        }
                    }
                    live[victim] = std::move(live.back());
                    live.pop_back();
                } else {
                    const size_t size = 1 + rng.Next(2000);
                    BufferHandle block = allocator.Allocate(size);
                    if (block == nullptr) {
                        continue;
                    }
                    const uint8_t fill =
                        static_cast<uint8_t>(rng.Next(255) + 1);
                    std::memset(block->data(), fill, block->size);
                    live.emplace_back(std::move(block), fill);
                }
            }
        });
    }
    for (auto& thread : threads) {
        thread.join();
    }
    KV_EXPECT_EQ(failures.load(), 0);
    KV_EXPECT_EQ(allocator.used(), size_t{0});
    // Zones do not merge, so the largest free block is one zone.
    KV_EXPECT_EQ(allocator.largest_free_region(), size_t{1} << 20);
    KV_EXPECT_EQ(allocator.allocation_count(), size_t{0});
}

}  // namespace
