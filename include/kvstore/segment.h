#pragma once

// A segment is one contiguous arena of memory with its own allocator, and
// is the unit of placement: a replica lives in exactly one segment. On this
// node a segment is an anonymous memory mapping; in a distributed store a
// segment additionally names the host and transport endpoint that serve it,
// and a replica descriptor is enough to address it from any process.

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "kvstore/allocator.h"
#include "kvstore/expected.h"

namespace kvstore {

struct SegmentOptions {
    std::string name;
    size_t size = 0;
    size_t min_block = 64;
    // See BuddyAllocator: zones are the independently locked parts of the
    // segment, and no object is larger than one.
    size_t zone_bytes = BuddyAllocator::kDefaultZoneBytes;
    bool huge_pages = true;
    std::string host_id;
};

struct SegmentInfo {
    uint16_t id = 0;
    std::string name;
    std::string host_id;
    size_t capacity = 0;
    size_t used = 0;
    size_t largest_free_region = 0;
    size_t max_object_size = 0;
    bool huge_pages = false;
};

// Occupancy of one segment as the placement policies see it. It borrows the
// segment's host id and allocates nothing, so gathering it for every write
// costs one atomic load per segment. The host id stays valid because mounted
// segments are never removed.
struct SegmentState {
    uint16_t id = 0;
    std::string_view host_id;
    size_t capacity = 0;
    size_t used = 0;
    // Largest object the segment can hold.
    size_t max_object_size = 0;
};

// Addresses one replica inside one segment. Plain data, so it can travel in
// an RPC or be stored in remote metadata.
struct ReplicaDescriptor {
    uint16_t segment_id = 0;
    uint64_t offset = 0;
    uint32_t size = 0;
};

class Segment {
public:
    static Expected<std::shared_ptr<Segment>, std::string> Create(
        uint16_t id, const SegmentOptions& options);
    ~Segment();

    Segment(const Segment&) = delete;
    Segment& operator=(const Segment&) = delete;

    uint16_t id() const { return id_; }
    const std::string& name() const { return options_.name; }
    const std::string& host_id() const { return host_id_; }
    uint8_t* base() const { return base_; }
    size_t size() const { return size_; }
    bool huge_pages() const { return huge_pages_; }
    BuddyAllocator& allocator() { return allocator_; }
    const BuddyAllocator& allocator() const { return allocator_; }

    uint8_t* Resolve(size_t offset) const { return base_ + offset; }
    SegmentState state() const;
    SegmentInfo info() const;

private:
    Segment(uint16_t id, SegmentOptions options, uint8_t* base,
            size_t mapped_size, bool huge_pages, size_t min_block);

    // Declaration order is construction order: the allocator is built
    // before `size_`, which is read from it.
    const uint16_t id_;
    const SegmentOptions options_;
    uint8_t* const base_;
    const size_t mapped_size_;
    const bool huge_pages_;
    const std::string host_id_;
    BuddyAllocator allocator_;
    const size_t size_;
};

// All segments mounted into the store. Every read and write resolves its
// segments through the registry, so readers take no lock: they load an
// immutable list that Add republishes. Mounted segments are never removed
// and superseded lists are kept until the registry is destroyed, so a list
// a reader has loaded stays valid for as long as it uses it.
class SegmentRegistry {
public:
    SegmentRegistry() = default;
    SegmentRegistry(const SegmentRegistry&) = delete;
    SegmentRegistry& operator=(const SegmentRegistry&) = delete;

    // `segment->id()` must equal its position in the registry.
    void Add(const std::shared_ptr<Segment>& segment);

    // The segments in id order.
    std::span<const std::shared_ptr<Segment>> All() const;
    std::shared_ptr<Segment> Get(uint16_t id) const;
    // Replaces `out` with the state of every segment, in id order. The caller
    // supplies the vector so that a writer thread can reuse its buffer.
    void States(std::vector<SegmentState>& out) const;
    std::vector<SegmentInfo> Snapshot() const;
    size_t TotalCapacity() const;
    size_t TotalUsed() const;
    size_t size() const;

private:
    // One immutable generation of the segment list.
    struct SegmentList {
        std::vector<std::shared_ptr<Segment>> segments;
    };

    static const SegmentList& EmptyList();

    // Held by Add alone.
    std::mutex mutex_;
    std::vector<std::unique_ptr<SegmentList>> lists_;
    std::atomic<const SegmentList*> current_{&EmptyList()};
};

}  // namespace kvstore
