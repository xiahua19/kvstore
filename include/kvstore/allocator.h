#pragma once

// Buddy offset allocator, cut into zones. It carves variable-size objects
// out of one contiguous arena and coalesces neighbouring free blocks, so
// that memory freed by small objects is available to large ones. It plays
// the role of Mooncake's offset allocator / cachelib allocator, reduced to
// what one node needs:
//
// - The arena is cut into blocks of `min_block` bytes. A block of
//   2^level * min_block bytes is a node of a binary tree; the two children
//   of a node are each other's buddies.
// - Free blocks are chained in per-level intrusive lists that live in the
//   free block itself, so there is no per-block metadata on the heap.
// - One bit per node records whether it is free; a level bitmask finds the
//   smallest level that can satisfy a request in one instruction. Nodes are
//   numbered heap-wise (root 1, children 2n and 2n+1), so a block's buddy is
//   its index with the last bit flipped.
// - The arena is divided into zones of at most `zone_bytes`, and each zone
//   is a buddy system of its own with its own lock. A writer starts from the
//   next zone in round-robin order, so threads writing at the same time
//   rarely share a tree. The price is that no object is larger than a zone.
//
// Blocks are handed out as BufferHandle, a shared_ptr whose deleter returns
// the block. A reader that holds a handle therefore keeps the memory alive
// even while the evictor removes the object that owns it.

#include <atomic>
#include <cstdint>
#include <memory>
#include <vector>

#include "kvstore/sync.h"

namespace kvstore {

struct AllocatedBuffer {
    uint8_t* base = nullptr;  // base of the owning segment
    size_t offset = 0;        // from the segment base
    size_t size = 0;          // size after rounding to a block

    uint8_t* data() const { return base + offset; }
};

using BufferHandle = std::shared_ptr<AllocatedBuffer>;

class BuddyAllocator {
public:
    // Default zone size: objects up to 64 MiB, sixteen zones per GiB.
    static constexpr size_t kDefaultZoneBytes = size_t{64} << 20;

    struct Stats {
        size_t capacity;
        size_t used;
        size_t free_bytes;
        size_t largest_free_region;
        size_t allocation_count;
    };

    // `base` must stay valid for the lifetime of the allocator and of every
    // handle it hands out. `size` may be any multiple of `min_block`.
    // `zone_bytes` caps the size of a zone; a segment smaller than that is
    // a single zone.
    BuddyAllocator(uint8_t* base, size_t size, size_t min_block,
                   size_t zone_bytes = kDefaultZoneBytes);
    ~BuddyAllocator();
    BuddyAllocator(const BuddyAllocator&) = delete;
    BuddyAllocator& operator=(const BuddyAllocator&) = delete;

    // Returns nullptr when no free block is large enough, which is always
    // the case for a size above max_object_size().
    [[nodiscard]] BufferHandle Allocate(size_t size);

    // Size that `size` would occupy after rounding.
    [[nodiscard]] size_t RoundedSize(size_t size) const;

    // Lock-free: each field is an atomic snapshot, so the fields of one Stats
    // may come from slightly different moments. Placement reads this on every
    // write, which is why it must not wait for a zone lock.
    Stats stats() const;
    size_t capacity() const { return size_; }
    size_t min_block() const { return min_block_; }
    size_t used() const;
    size_t largest_free_region() const;
    size_t allocation_count() const;
    // Largest object the arena can hold, which is the size of its largest
    // zone.
    size_t max_object_size() const { return max_object_size_; }

private:
    // One buddy system over a contiguous part of the arena. Everything it
    // touches is private to the zone, so two zones never contend.
    class Zone;

    void Release(AllocatedBuffer* buffer);
    uint32_t LevelFor(size_t size) const;
    Zone& ZoneFor(size_t offset);

    uint8_t* const base_;
    const size_t size_;
    const size_t min_block_;
    size_t zone_span_;  // bytes per zone, except the last one
    size_t max_object_size_;
    std::vector<std::unique_ptr<Zone>> zones_;

    // One counter for the whole arena, so that a reader does not have to
    // visit every zone on each write.
    alignas(64) std::atomic<size_t> used_{0};
    std::atomic<size_t> allocation_count_{0};
    // Hands out the zone slots, one per thread on its first allocation.
    std::atomic<size_t> next_slot_{0};
};

}  // namespace kvstore
