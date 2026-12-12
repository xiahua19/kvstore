#pragma once

// The object index: a sharded hash map where every shard also owns the
// least-recently-used list of its objects. One spin lock per shard guards
// both, so a lookup, the LRU touch and the lease update are one atomic step
// with respect to eviction of the same key, and the data-plane copy happens
// after the lock is released, with the replica handles keeping the memory
// alive. This is the single-node form of Mooncake's sharded metadata and
// its per-key locks.
//
// The same shard lock also covers the cold index of the shard: for every
// key that has a copy on the disk tier, where that copy is. A key is in
// memory, on disk, or both, and it leaves the memory index when it is
// evicted and the cold index only when it is removed or overwritten, so an
// object that was written through to disk survives its eviction. This is
// where Mooncake's master keeps the memory and disk replicas of one object
// together.

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "kvstore/hash.h"
#include "kvstore/object_meta.h"
#include "kvstore/storage_backend.h"
#include "kvstore/sync.h"

namespace kvstore {

struct ObjectInfo {
    std::string key;
    size_t size = 0;
    size_t replica_count = 0;
    int64_t created_ns = 0;
    int64_t last_access_ns = 0;
    int64_t lease_deadline_ns = 0;
    bool hard_pinned = false;
    // An object is in memory, or only on the disk tier, or in both.
    bool in_memory = true;
    bool on_disk = false;
};

struct ObjectStats {
    size_t objects = 0;        // in memory
    size_t logical_bytes = 0;  // sum of the logical sizes of those
    size_t cold = 0;           // keys with a copy on the disk tier
};

struct EraseResult {
    // The objects that were in memory; the caller drops them after the
    // call, which frees their memory outside the shard locks. Their disk
    // copies are dropped too, and count as part of the same object.
    std::vector<std::shared_ptr<ObjectMeta>> memory;
    // Keys that were only on the disk tier.
    size_t cold = 0;

    size_t count() const { return memory.size() + cold; }
};

// What a lookup hands to the data plane: the metadata and copies of the
// replica handles, taken under the shard lock so that they stay valid after
// it is released.
struct ObjectLookup {
    std::shared_ptr<ObjectMeta> meta;
    std::vector<Replica> replicas;

    explicit operator bool() const { return meta != nullptr; }
};

struct TransparentStringHash {
    using is_transparent = void;
    size_t operator()(std::string_view key) const { return HashKey(key); }
};

struct TransparentStringEqual {
    using is_transparent = void;
    bool operator()(std::string_view a, std::string_view b) const {
        return a == b;
    }
};

class ObjectTable {
public:
    explicit ObjectTable(size_t shard_count = 1024);
    ObjectTable(const ObjectTable&) = delete;
    ObjectTable& operator=(const ObjectTable&) = delete;

    // Looks the key up and records the access: moves it to the recent end
    // of its shard's LRU list, refreshes the access time and, when
    // `lease_ttl_ns` is positive, extends its lease.
    ObjectLookup Lookup(std::string_view key, int64_t now_ns,
                        int64_t lease_ttl_ns);

    // Looks the key up without recording an access.
    std::shared_ptr<ObjectMeta> Peek(std::string_view key) const;

    bool SetHardPin(std::string_view key, bool pinned);

    // Publishes a new version of a key, which also drops the disk copy of
    // the version it replaces. Returns the version it replaced, if any; the
    // caller drops it after the call, which releases its memory outside the
    // shard lock.
    std::shared_ptr<ObjectMeta> Insert(std::shared_ptr<ObjectMeta> meta);

    // Removes `key`, from memory and from the cold index, unless its
    // object is hard pinned. Returns whether the key was there.
    bool Erase(std::string_view key);
    EraseResult EraseByPrefix(std::string_view prefix);
    EraseResult EraseAll();

    std::vector<ObjectInfo> List(std::string_view prefix, size_t limit) const;

    // The disk copy of `key`, or nullopt when it has none. An entry whose
    // bucket has been evicted from disk is dropped here and counts as none.
    std::optional<DiskEntry> FindCold(std::string_view key);
    // Records `entry` as the disk copy of `meta`'s key, unless the key has
    // been overwritten or removed since `meta` was written. An object that
    // was only evicted from memory meanwhile does get its disk copy. Returns
    // whether the entry was recorded.
    bool PublishCold(const std::shared_ptr<ObjectMeta>& meta, DiskEntry entry);
    // The disk copies of the keys with the prefix, except those of hard
    // pinned objects. A key with several records on disk, an overwritten
    // one whose old record was not discarded, appears once with the latest.
    std::vector<DiskEntry> ColdEntries(std::string_view prefix) const;
    // Indexes a record found on disk at start-up, which starts out as a
    // key that is on disk only. A later record of the same key replaces an
    // earlier one, because records reach disk in the order they were put.
    void RestoreCold(std::string key, DiskEntry entry);
    // Brings a key back into memory with `meta`, unless the key is already
    // in memory or its disk copy is no longer `entry`, which means it was
    // overwritten meanwhile. The disk copy itself stays, so that the object
    // survives its next eviction. Returns whether `meta` was stored.
    bool Promote(const std::shared_ptr<ObjectMeta>& meta,
                 const DiskEntry& entry);
    // Drops the cold entries whose bucket was evicted from disk. Returns
    // how many there were.
    size_t SweepCold();

    ObjectStats stats() const;
    size_t shard_count() const { return shards_.size(); }

    // Visits the least recently used objects of one shard, oldest first,
    // holding only that shard's lock. `decide` returns the replica indices
    // to release, or nullopt to leave the object alone. Released replicas
    // and objects left without replicas are moved into `released` and
    // `evicted`; the caller drops them after the lock is released. Stops
    // once `done(bytes released so far)` is true or `max_scan` objects were
    // visited. Returns the bytes released.
    template <typename Decide, typename Done>
    size_t EvictOldest(size_t shard_index, Decide&& decide, Done&& done,
                       size_t max_scan, std::vector<BufferHandle>& released,
                       std::vector<std::shared_ptr<ObjectMeta>>& evicted);

private:
    struct Shard {
        mutable SpinLock mutex;
        std::unordered_map<std::string, std::shared_ptr<ObjectMeta>,
                           TransparentStringHash, TransparentStringEqual>
            objects;
        ObjectList lru;  // front = least recently used
        std::unordered_map<std::string, DiskEntry, TransparentStringHash,
                           TransparentStringEqual>
            cold;
    };

    size_t ShardFor(std::string_view key) const {
        return static_cast<size_t>(HashKey(key)) & (shards_.size() - 1);
    }
    // Called with the shard lock held.
    void AddToShard(Shard& shard, const std::shared_ptr<ObjectMeta>& meta);
    void RemoveFromShard(Shard& shard, const std::shared_ptr<ObjectMeta>& meta);
    bool EraseColdLocked(Shard& shard, std::string_view key);
    ObjectLookup LookupInternal(Shard& shard, std::string_view key,
                                int64_t now_ns, int64_t lease_ttl_ns,
                                bool touch) const;

    std::vector<std::unique_ptr<Shard>> shards_;
    std::atomic<size_t> object_count_{0};
    std::atomic<size_t> logical_bytes_{0};
    std::atomic<size_t> cold_count_{0};
};

template <typename Decide, typename Done>
size_t ObjectTable::EvictOldest(
    size_t shard_index, Decide&& decide, Done&& done, size_t max_scan,
    std::vector<BufferHandle>& released,
    std::vector<std::shared_ptr<ObjectMeta>>& evicted) {
    Shard& shard = *shards_[shard_index];
    size_t freed = 0;
    size_t scanned = 0;

    std::lock_guard<SpinLock> lock(shard.mutex);
    for (auto it = shard.lru.begin();
         it != shard.lru.end() && scanned < max_scan && !done(freed);
         ++scanned) {
        auto current = it++;
        const std::optional<std::vector<size_t>> plan = decide(**current);
        if (!plan) {
            continue;
        }
        ObjectMeta& meta = **current;
        // Release from the highest index so that the remaining indices stay
        // valid while the vector is compacted.
        std::vector<size_t> indices = *plan;
        std::sort(indices.begin(), indices.end(), std::greater<>());
        for (size_t index : indices) {
            if (index >= meta.replicas.size()) {
                continue;
            }
            freed += meta.replicas[index].buffer->size;
            released.push_back(std::move(meta.replicas[index].buffer));
            meta.replicas.erase(meta.replicas.begin() +
                                static_cast<ptrdiff_t>(index));
        }
        if (meta.replicas.empty()) {
            evicted.push_back(*current);
            RemoveFromShard(shard, *current);
        }
    }
    return freed;
}

}  // namespace kvstore
