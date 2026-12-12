#include "kvstore/allocator.h"

#include <algorithm>
#include <bit>
#include <new>
#include <optional>

namespace kvstore {

namespace {

constexpr size_t kMinAllowedBlock = 16;
// More zones than this only add per-write work: the round-robin start and
// the stats scans walk them all.
constexpr size_t kMaxZones = 64;
constexpr size_t kUnassignedSlot = static_cast<size_t>(-1);

struct ZoneLayout {
    size_t count;
    size_t span;        // bytes per zone, except the last one
    size_t max_object;  // size of the largest zone
};

// Every zone but the last covers the largest power of two of blocks that
// leaves blocks for all of them; the last takes what remains, so no space is
// lost whatever the arena size. Zones are aligned to their own size because
// that size is a power of two.
ZoneLayout PlanZones(size_t size, size_t min_block, size_t zone_bytes) {
    const size_t blocks = size / min_block;
    ZoneLayout layout{};
    layout.count =
        std::clamp(std::min(size / std::max(zone_bytes, size_t{1}), blocks),
                   size_t{1}, kMaxZones);
    layout.span = std::bit_floor(blocks / layout.count) * min_block;
    layout.max_object =
        std::max(layout.span, size - layout.span * (layout.count - 1));
    return layout;
}

}  // namespace

// Nodes are numbered heap-wise: the root, which spans the whole zone, is 1
// and the children of `node` are 2*node and 2*node+1. A node at `level`
// (block size 2^level * min_block) therefore starts at index
// 2^(max_level - level), and 0 is never a valid node, which leaves it for
// the end-of-list marker.
class BuddyAllocator::Zone {
public:
    Zone(uint8_t* base, size_t offset, size_t size, size_t min_block)
        : base_(base),
          offset_(offset),
          size_(size),
          min_block_(min_block),
          max_level_(size < min_block ? 0
                                      : static_cast<uint32_t>(std::bit_width(
                                            size / min_block - 1))) {
        // The tree is complete for 2^max_level blocks; blocks beyond `size_`
        // simply never become free, which lets the zone be any size.
        const size_t node_count = static_cast<size_t>(2) << max_level_;
        free_bits_.assign((node_count + 7) / 8, 0);
        heads_.assign(max_level_ + 1, 0);

        // Mark free exactly the buddy blocks that tile [0, size_): the binary
        // decomposition of the block count, least significant block first,
        // gives blocks that are aligned to their own size.
        uint64_t remaining = size_ / min_block_;
        uint32_t level = 0;
        size_t at = 0;
        while (remaining > 0) {
            if (remaining & 1U) {
                PushFree(NodeAt(at, level), level);
                at += min_block_ << level;
            }
            remaining >>= 1;
            ++level;
        }
        RefreshLargestFree();
    }

    Zone(const Zone&) = delete;
    Zone& operator=(const Zone&) = delete;

    // Offset of the zone from the arena base.
    size_t offset() const { return offset_; }
    size_t size() const { return size_; }
    size_t largest_free() const {
        return largest_free_.load(std::memory_order_relaxed);
    }

    // Offset from the zone start of a free block of 2^level * min_block
    // bytes, or nullopt when the zone has none.
    std::optional<size_t> Allocate(uint32_t level) {
        if (level > max_level_) {
            return std::nullopt;
        }
        size_t at = 0;
        {
            std::lock_guard<SpinLock> lock(lock_);
            const uint64_t candidates = nonempty_mask_ >> level;
            if (candidates == 0) {
                return std::nullopt;
            }
            // Take the smallest free block that is large enough and split
            // it down.
            uint32_t source =
                level + static_cast<uint32_t>(std::countr_zero(candidates));
            uint32_t node = heads_[source];
            PopFree(node, source);
            while (source > level) {
                --source;
                node <<= 1;
                PushFree(node + 1, source);
            }
            RefreshLargestFree();
            at = OffsetOf(node, level);
        }
        return at;
    }

    void Release(size_t at, uint32_t level) {
        uint32_t node = NodeAt(at, level);
        {
            std::lock_guard<SpinLock> lock(lock_);
            PushFree(node, level);
            while (level < max_level_) {
                const uint32_t buddy = node ^ 1U;
                if (!IsFree(buddy)) {
                    break;
                }
                PopFree(buddy, level);
                PopFree(node, level);
                node >>= 1;
                ++level;
                PushFree(node, level);
            }
            RefreshLargestFree();
        }
    }

private:
    size_t OffsetOf(uint32_t node, uint32_t level) const {
        return static_cast<size_t>(node - (1U << (max_level_ - level))) *
               (min_block_ << level);
    }

    uint32_t NodeAt(size_t at, uint32_t level) const {
        return static_cast<uint32_t>((1U << (max_level_ - level)) +
                                     at / (min_block_ << level));
    }

    uint32_t* Links(uint32_t node, uint32_t level) {
        return reinterpret_cast<uint32_t*>(base_ + offset_ +
                                           OffsetOf(node, level));
    }

    bool IsFree(uint32_t node) const {
        return (free_bits_[node >> 3] & (1U << (node & 7U))) != 0;
    }

    void SetFree(uint32_t node) {
        free_bits_[node >> 3] =
            static_cast<uint8_t>(free_bits_[node >> 3] | (1U << (node & 7U)));
    }

    void ClearFree(uint32_t node) {
        free_bits_[node >> 3] =
            static_cast<uint8_t>(free_bits_[node >> 3] & ~(1U << (node & 7U)));
    }

    // The three below are called with the lock held.
    void PushFree(uint32_t node, uint32_t level) {
        uint32_t* links = Links(node, level);
        const uint32_t head = heads_[level];
        links[0] = 0;
        links[1] = head;
        if (head != 0) {
            Links(head, level)[0] = node;
        }
        heads_[level] = node;
        SetFree(node);
        nonempty_mask_ |= 1ULL << level;
    }

    void PopFree(uint32_t node, uint32_t level) {
        uint32_t* links = Links(node, level);
        const uint32_t previous = links[0];
        const uint32_t next = links[1];
        if (previous != 0) {
            Links(previous, level)[1] = next;
        } else {
            heads_[level] = next;
        }
        if (next != 0) {
            Links(next, level)[0] = previous;
        }
        ClearFree(node);
        if (heads_[level] == 0) {
            nonempty_mask_ &= ~(1ULL << level);
        }
    }

    void RefreshLargestFree() {
        // Free blocks are always coalesced, so the largest one sits at the
        // highest non-empty level.
        const size_t largest =
            nonempty_mask_ == 0
                ? 0
                : min_block_ << (63 - std::countl_zero(nonempty_mask_));
        largest_free_.store(largest, std::memory_order_relaxed);
    }

    uint8_t* const base_;
    const size_t offset_;
    const size_t size_;
    const size_t min_block_;
    const uint32_t max_level_;
    std::vector<uint8_t> free_bits_;
    std::vector<uint32_t> heads_;
    uint64_t nonempty_mask_ = 0;

    // The critical section is a few dozen instructions and never blocks, so
    // waiting threads spin instead of sleeping.
    SpinLock lock_;

    // Written under the lock by whichever thread changed the free lists.
    std::atomic<size_t> largest_free_{0};
};

BuddyAllocator::BuddyAllocator(uint8_t* base, size_t size, size_t min_block,
                               size_t zone_bytes)
    : base_(base),
      size_(size - size % std::max(min_block, kMinAllowedBlock)),
      min_block_(std::max(min_block, kMinAllowedBlock)) {
    const ZoneLayout layout = PlanZones(size_, min_block_, zone_bytes);
    zone_span_ = layout.span;
    max_object_size_ = layout.max_object;
    zones_.reserve(layout.count);
    for (size_t i = 0; i < layout.count; ++i) {
        const size_t offset = i * zone_span_;
        zones_.push_back(std::make_unique<Zone>(
            base_, offset, i + 1 == layout.count ? size_ - offset : zone_span_,
            min_block_));
    }
}

// The zones are complete only here, where their deleter is instantiated.
BuddyAllocator::~BuddyAllocator() = default;

uint32_t BuddyAllocator::LevelFor(size_t size) const {
    if (size == 0) {
        size = 1;
    }
    const uint64_t blocks =
        (static_cast<uint64_t>(size) + min_block_ - 1) / min_block_;
    return static_cast<uint32_t>(std::bit_width(blocks - 1));
}

size_t BuddyAllocator::RoundedSize(size_t size) const {
    return min_block_ << LevelFor(size);
}

BuddyAllocator::Zone& BuddyAllocator::ZoneFor(size_t offset) {
    return *zones_[std::min(offset / zone_span_, zones_.size() - 1)];
}

BufferHandle BuddyAllocator::Allocate(size_t size) {
    if (size == 0) {
        size = 1;
    }
    if (size > max_object_size_) {
        return nullptr;
    }
    const uint32_t level = LevelFor(size);
    const size_t rounded = min_block_ << level;

    const size_t count = zones_.size();
    // Each thread keeps to the zone it was given on its first allocation,
    // so its zone's free lists stay in its cache and threads that write at
    // the same time work on different zones.
    thread_local size_t slot = kUnassignedSlot;
    if (slot == kUnassignedSlot) {
        slot = next_slot_.fetch_add(1, std::memory_order_relaxed);
    }
    const size_t start = slot % count;
    for (size_t i = 0; i < count; ++i) {
        Zone& zone = *zones_[(start + i) % count];
        if (rounded > zone.size()) {
            continue;
        }
        const std::optional<size_t> at = zone.Allocate(level);
        if (!at) {
            continue;
        }
        used_.fetch_add(rounded, std::memory_order_relaxed);
        allocation_count_.fetch_add(1, std::memory_order_relaxed);
        auto* buffer = new AllocatedBuffer{base_, zone.offset() + *at, rounded};
        return {buffer, [this](AllocatedBuffer* owned) {
                    Release(owned);
                    delete owned;
                }};
    }
    return nullptr;
}

void BuddyAllocator::Release(AllocatedBuffer* buffer) {
    Zone& zone = ZoneFor(buffer->offset);
    zone.Release(buffer->offset - zone.offset(), LevelFor(buffer->size));
    used_.fetch_sub(buffer->size, std::memory_order_relaxed);
    allocation_count_.fetch_sub(1, std::memory_order_relaxed);
}

size_t BuddyAllocator::used() const {
    return used_.load(std::memory_order_relaxed);
}

size_t BuddyAllocator::largest_free_region() const {
    size_t largest = 0;
    for (const auto& zone : zones_) {
        largest = std::max(largest, zone->largest_free());
    }
    return largest;
}

size_t BuddyAllocator::allocation_count() const {
    return allocation_count_.load(std::memory_order_relaxed);
}

BuddyAllocator::Stats BuddyAllocator::stats() const {
    // Used bytes are counted in whole blocks, so what is not used is free.
    const size_t used_bytes = used();
    return Stats{size_, used_bytes, size_ - used_bytes, largest_free_region(),
                 allocation_count()};
}

}  // namespace kvstore
