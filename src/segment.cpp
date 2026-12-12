#include "kvstore/segment.h"

#include <sys/mman.h>

#include <cstring>
#include <utility>

namespace kvstore {

namespace {

struct Mapping {
    uint8_t* base = nullptr;
    size_t size = 0;
    bool huge_pages = false;
};

// Tries a 2 MiB huge page mapping first when asked to, then falls back to an
// ordinary anonymous mapping backed by transparent huge pages. MAP_POPULATE
// faults the pages in here so that the first objects do not pay for them.
Expected<Mapping, std::string> MapMemory(size_t size, bool try_huge_pages) {
    if (try_huge_pages) {
        void* base = mmap(
            nullptr, size, PROT_READ | PROT_WRITE,
            MAP_PRIVATE | MAP_ANONYMOUS | MAP_POPULATE | MAP_HUGETLB, -1, 0);
        if (base != MAP_FAILED) {
            return Mapping{static_cast<uint8_t*>(base), size, true};
        }
    }
    void* base = mmap(nullptr, size, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS | MAP_POPULATE, -1, 0);
    if (base == MAP_FAILED) {
        return Unexpected("mmap failed for a " + std::to_string(size) +
                          " byte segment: " + std::strerror(errno));
    }
#ifdef MADV_HUGEPAGE
    madvise(base, size, MADV_HUGEPAGE);
#endif
    return Mapping{static_cast<uint8_t*>(base), size, false};
}

}  // namespace

Expected<std::shared_ptr<Segment>, std::string> Segment::Create(
    uint16_t id, const SegmentOptions& options) {
    if (options.size == 0) {
        return Unexpected("segment " + options.name + " has zero size");
    }
    Expected<Mapping, std::string> mapping =
        MapMemory(options.size, options.huge_pages);
    if (!mapping) {
        return Unexpected(mapping.error());
    }
    // The allocator keeps its free lists inside the arena, so its block size
    // must be at least 16 bytes regardless of what the caller asked for.
    const size_t min_block = options.min_block < 16 ? 16 : options.min_block;
    auto* segment = new Segment(id, options, mapping->base, mapping->size,
                                mapping->huge_pages, min_block);
    return std::shared_ptr<Segment>(segment);
}

Segment::Segment(uint16_t id, SegmentOptions options, uint8_t* base,
                 size_t mapped_size, bool huge_pages, size_t min_block)
    : id_(id),
      options_(std::move(options)),
      base_(base),
      mapped_size_(mapped_size),
      huge_pages_(huge_pages),
      host_id_(options_.host_id),
      allocator_(base, options_.size, min_block, options_.zone_bytes),
      size_(allocator_.capacity()) {}

Segment::~Segment() {
    munmap(base_, mapped_size_);
}

SegmentInfo Segment::info() const {
    const BuddyAllocator::Stats stats = allocator_.stats();
    SegmentInfo info;
    info.id = id_;
    info.name = name();
    info.host_id = host_id_;
    info.capacity = stats.capacity;
    info.used = stats.used;
    info.largest_free_region = stats.largest_free_region;
    info.max_object_size = allocator_.max_object_size();
    info.huge_pages = huge_pages_;
    return info;
}

SegmentState Segment::state() const {
    return SegmentState{id_, host_id_, allocator_.capacity(), allocator_.used(),
                        allocator_.max_object_size()};
}

const SegmentRegistry::SegmentList& SegmentRegistry::EmptyList() {
    static const SegmentList empty;
    return empty;
}

void SegmentRegistry::Add(const std::shared_ptr<Segment>& segment) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto list = std::make_unique<SegmentList>();
    const std::span<const std::shared_ptr<Segment>> current = All();
    list->segments.reserve(current.size() + 1);
    list->segments.assign(current.begin(), current.end());
    list->segments.push_back(segment);
    current_.store(list.get(), std::memory_order_release);
    lists_.push_back(std::move(list));
}

std::span<const std::shared_ptr<Segment>> SegmentRegistry::All() const {
    return current_.load(std::memory_order_acquire)->segments;
}

std::shared_ptr<Segment> SegmentRegistry::Get(uint16_t id) const {
    const std::span<const std::shared_ptr<Segment>> segments = All();
    if (id >= segments.size()) {
        return nullptr;
    }
    return segments[id];
}

void SegmentRegistry::States(std::vector<SegmentState>& out) const {
    out.clear();
    for (const auto& segment : All()) {
        out.push_back(segment->state());
    }
}

std::vector<SegmentInfo> SegmentRegistry::Snapshot() const {
    std::vector<SegmentInfo> infos;
    for (const auto& segment : All()) {
        infos.push_back(segment->info());
    }
    return infos;
}

size_t SegmentRegistry::TotalCapacity() const {
    size_t total = 0;
    for (const auto& segment : All()) {
        total += segment->allocator().capacity();
    }
    return total;
}

size_t SegmentRegistry::TotalUsed() const {
    size_t total = 0;
    for (const auto& segment : All()) {
        total += segment->allocator().used();
    }
    return total;
}

size_t SegmentRegistry::size() const {
    return All().size();
}

}  // namespace kvstore
