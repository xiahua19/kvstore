#pragma once

#include <atomic>
#include <cstdint>
#include <list>
#include <memory>
#include <string>
#include <vector>

#include "kvstore/allocator.h"
#include "kvstore/lease.h"
#include "kvstore/segment.h"

namespace kvstore {

struct ObjectMeta;
using ObjectList = std::list<std::shared_ptr<ObjectMeta>>;

// One copy of an object: where it is, and the handle that keeps it there.
struct Replica {
    ReplicaDescriptor descriptor;
    BufferHandle buffer;
};

// Metadata of one object. The replicas and the LRU position are protected by
// the lock of the shard that holds the object; everything a reader needs
// outside that lock is atomic.
struct ObjectMeta {
    ObjectMeta(std::string object_key, size_t object_size,
               uint32_t object_checksum, std::vector<Replica> object_replicas,
               bool pinned, int64_t now_ns)
        : key(std::move(object_key)),
          size(object_size),
          checksum(object_checksum),
          replicas(std::move(object_replicas)),
          hard_pinned(pinned),
          created_ns(now_ns) {
        last_access_ns.store(now_ns, std::memory_order_relaxed);
    }

    // Bytes the replicas occupy, after rounding to allocator blocks.
    size_t MemoryUsage() const {
        size_t total = 0;
        for (const auto& replica : replicas) {
            total += replica.buffer->size;
        }
        return total;
    }

    const std::string key;
    const size_t size;              // logical size, as written
    const uint32_t checksum;        // CRC-32C, 0 when checksums are off
    std::vector<Replica> replicas;  // guarded by the shard lock
    Lease lease;                    // lock-free
    std::atomic<int64_t> last_access_ns{0};
    std::atomic<bool> hard_pinned{false};
    const int64_t created_ns;
    // Set when the key is removed by name. It tells a disk copy that was
    // still being written apart from an object that was only evicted, whose
    // copy is still wanted. Guarded by the shard lock.
    bool removed = false;
    ObjectList::iterator lru_position;  // guarded by the shard lock
};

}  // namespace kvstore
