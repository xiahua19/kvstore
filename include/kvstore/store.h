#pragma once

// Store: a single-node key-value cache over pre-allocated memory, with an
// optional disk tier behind it.
//
// A put places the value in memory carved out of the segments by the
// replica allocator, copies it through the transfer engine, and publishes
// the object's metadata in the object table. A get looks the object up,
// which refreshes its LRU position and lease, then copies the value out
// through the transfer engine.
//
// With a disk directory configured, every object is also written to it in
// the background. Evicting the object from memory then only demotes it: a
// later read finds it on disk, copies it back into memory, and keeps the
// disk copy for the next time. Memory holds the hot end of the working set
// and disk the rest, without the caller asking for either.
//
// The pieces that Mooncake Store spreads over a cluster are the same pieces
// here with single-node implementations, each behind the interface a
// distributed implementation would fill in:
//
//   segments + replica descriptors   where a replica lives (host, offset)
//   TransferEngine                   how bytes reach a replica
//   PlacementPolicy                  which segments hold the replicas
//   ObjectTable + Lease              what is stored, and for how long
//   Evictor + EvictionPolicy         what gives way when memory runs out
//   StorageBackend                   where an evicted object is kept

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "kvstore/error.h"
#include "kvstore/evictor.h"
#include "kvstore/expected.h"
#include "kvstore/metrics.h"
#include "kvstore/object_meta.h"
#include "kvstore/object_table.h"
#include "kvstore/placement.h"
#include "kvstore/segment.h"
#include "kvstore/slice.h"
#include "kvstore/storage_backend.h"
#include "kvstore/transfer_engine.h"

namespace kvstore {

struct StoreOptions {
    // Total bytes; split evenly over the segments. The capacity of a store
    // is the sum of its segments' capacities.
    size_t capacity = size_t{1} << 30;
    // Each replica of an object goes to a different segment.
    size_t segment_count = 1;
    // Smallest block the allocator carves. Values are rounded up to a
    // power of two multiple of it.
    size_t min_block_size = 64;
    // Each segment is divided into zones of about this size, each with its
    // own allocator lock, so threads that write at the same time do not wait
    // for each other. No object is larger than a zone.
    size_t zone_bytes = BuddyAllocator::kDefaultZoneBytes;
    // Ask for 2 MiB huge pages, falling back to ordinary pages.
    bool huge_pages = true;
    // Host name recorded on every segment; the local-first placement
    // policy compares against it.
    std::string local_host_id = "local";
    // How long a read keeps an object from being evicted. 0 disables
    // leases, so that only hard pins protect an object.
    uint32_t lease_ttl_ms = 0;
    EvictionPolicyKind eviction_policy = EvictionPolicyKind::kLru;
    PlacementPolicyKind placement_policy = PlacementPolicyKind::kFreeRatioFirst;
    // The eviction thread runs while used bytes exceed the high watermark
    // and frees until they fall to the low watermark, both as fractions of
    // the capacity.
    double eviction_high_watermark = 0.90;
    double eviction_low_watermark = 0.80;
    std::chrono::milliseconds eviction_interval{100};
    // Record a CRC-32C on put and verify it on get.
    bool enable_checksum = false;
    // Hash shards of the object table. A power of two.
    size_t table_shard_count = 1024;
    // Threads that copy a large batch in parallel. 1 disables.
    size_t transfer_threads = 4;

    // The disk tier. With a directory set, objects are written to bucket
    // files under it after every put, and a read that finds the key only
    // there brings it back into memory. The directory is created when
    // missing, and the records an earlier run left in it are indexed
    // again. Empty disables the tier.
    std::string disk_path;
    // Bytes the bucket files may fill. Whole buckets are evicted, least
    // recently written first, once the high watermark is passed, down to
    // the low watermark.
    size_t disk_capacity = size_t{16} << 30;
    size_t disk_bucket_bytes = size_t{64} << 20;
    double disk_high_watermark = 0.90;
    double disk_low_watermark = 0.80;
};

struct PutOptions {
    // Number of copies, each in a different segment.
    size_t replica_count = 1;
    // A hard-pinned object is never evicted and Remove() refuses it until
    // the pin is lifted.
    bool hard_pin = false;
};

struct PutRequest {
    std::string_view key;
    std::span<const Slice> value;
    PutOptions options;
};

struct GetRequest {
    std::string_view key;
    std::span<uint8_t> buffer;
};

struct StoreStats {
    size_t objects = 0;
    size_t capacity_bytes = 0;
    size_t used_bytes = 0;
    size_t logical_bytes = 0;
    uint64_t hits = 0;
    uint64_t misses = 0;
    uint64_t evicted_objects = 0;
    double hit_rate = 0.0;
    // The disk tier. Zero when it is off. `disk_objects` counts the keys
    // with a copy on disk, some of which are in memory as well.
    size_t disk_objects = 0;
    size_t disk_used_bytes = 0;
    size_t disk_capacity_bytes = 0;
    uint64_t disk_hits = 0;
    uint64_t disk_evicted_objects = 0;
    // Objects written to memory whose disk copy has not been written yet.
    size_t offload_pending = 0;
    std::vector<SegmentInfo> segments;
};

// A value still in the store's memory. Valid while `keep_alive` is held,
// even if the object is overwritten or evicted in the meantime.
struct ObjectView {
    size_t size = 0;
    uint32_t checksum = 0;
    Slice value;
    BufferHandle keep_alive;

    explicit operator bool() const { return keep_alive != nullptr; }
};

// What Query returns: where the replicas of a key are. Read() then copies
// from one of them, which a remote client can do itself from the descriptor.
struct QueryResult {
    std::shared_ptr<ObjectMeta> meta;
    std::vector<Replica> replicas;
};

class Store {
public:
    static Expected<std::unique_ptr<Store>, std::string> Create(
        StoreOptions options);
    ~Store();

    Store(const Store&) = delete;
    Store& operator=(const Store&) = delete;

    // Replaces any previous value of `key`.
    Expected<void, ErrorCode> Put(std::string_view key, std::string_view value,
                                  const PutOptions& options = {});
    Expected<void, ErrorCode> Put(std::string_view key,
                                  std::span<const Slice> value,
                                  const PutOptions& options = {});
    // Puts every object; the results are in request order. A failed put
    // does not stop the ones after it.
    std::vector<Expected<void, ErrorCode>> BatchPut(
        std::span<const PutRequest> requests);

    // Returns a copy of the value.
    Expected<std::string, ErrorCode> Get(std::string_view key);
    // Copies the value into `buffer`, which must be at least the value's
    // size; there is no intermediate copy.
    Expected<size_t, ErrorCode> GetInto(std::string_view key,
                                        std::span<uint8_t> buffer);
    // Returns a view of the value in place, without copying.
    Expected<ObjectView, ErrorCode> GetView(std::string_view key);
    // Gets every key into its buffer; the results are in request order.
    std::vector<Expected<size_t, ErrorCode>> BatchGet(
        std::span<GetRequest> requests);

    // Removes the key. Fails with kObjectPinned while it is hard pinned.
    Expected<void, ErrorCode> Remove(std::string_view key);
    // Removes the objects whose key starts with `prefix`, except pinned
    // ones. Returns how many were removed.
    size_t RemoveByPrefix(std::string_view prefix);
    size_t RemoveAll() { return RemoveByPrefix(""); }

    // True when the key exists; like a read, it refreshes the key's LRU
    // position and lease without copying the value.
    bool Touch(std::string_view key);
    bool SetHardPin(std::string_view key, bool pinned);

    // The two halves of a read, for a client that wants to choose the
    // replica or move the data itself.
    Expected<QueryResult, ErrorCode> Query(std::string_view key);
    Expected<size_t, ErrorCode> Read(const Replica& replica,
                                     std::span<MutableSlice> destination);

    std::vector<ObjectInfo> List(std::string_view prefix,
                                 size_t limit = 1000) const;

    StoreStats Stats() const;
    const StoreOptions& options() const { return options_; }
    const StoreMetrics& metrics() const { return metrics_; }
    // For a component that adds a metric of its own to the registry.
    StoreMetrics& mutable_metrics() { return metrics_; }
    const ObjectTable& table() const { return table_; }
    const SegmentRegistry& segments() const { return registry_; }

    // Frees memory now, outside the background thread. Returns what was
    // released; an empty report means another eviction is running.
    EvictionReport EvictBytes(size_t goal_bytes);

private:
    explicit Store(StoreOptions options);

    // Must be called once by Create, before the store is returned.
    Expected<void, std::string> MountSegments();
    void StartEvictionThread();
    void StopEvictionThread();
    void EvictionLoop();
    void WakeEviction();
    Expected<std::vector<Replica>, ErrorCode> AllocateReplicas(
        size_t size, size_t replica_count);
    // Looks the key up, counts the hit or miss, and returns the replicas to
    // read from; kKeyNotFound when the key is in neither tier. A key that
    // is only on disk is brought back into memory first.
    Expected<ObjectLookup, ErrorCode> LookupForRead(std::string_view key);
    // Reads the key's disk copy, an entry LookupForRead just found, into
    // memory and promotes it. kKeyNotFound when another thread changed the
    // key while it was being read.
    Expected<ObjectLookup, ErrorCode> LoadFromDisk(std::string_view key,
                                                   const DiskEntry& entry);

    // One object on its way to the disk tier. `source` holds the value's
    // memory until the record is written, so that eviction in the meantime
    // cannot recycle it under the write. `stale` is a disk copy whose key
    // was overwritten or removed; it is marked dead first. An item without
    // `meta` carries nothing but a dead mark.
    struct Offload {
        std::shared_ptr<ObjectMeta> meta;
        BufferHandle source;
        uint32_t checksum = 0;
        uint32_t replica_count = 1;
        std::optional<DiskEntry> stale;
    };

    Expected<void, std::string> OpenDiskTier();
    void StartOffloadThread();
    void StopOffloadThread();
    void OffloadLoop();
    // Queues the object for the disk tier, or counts it as dropped when
    // too many bytes or objects are waiting already.
    void EnqueueOffload(const std::shared_ptr<ObjectMeta>& meta,
                        const BufferHandle& source, uint32_t checksum,
                        uint32_t replica_count, std::optional<DiskEntry> stale);
    // Puts `work` on the ring, and wakes the disk thread if it is parked.
    // False when the store is stopping or the ring is full.
    bool QueueOffload(Offload& work);
    // Marks the record dead, on the disk thread's time: only when the ring
    // is full is the mark written by the caller.
    void MarkDead(const DiskEntry& entry);
    void WriteOffload(const Offload& work);
    // Evicts disk buckets when the disk tier is past its high watermark,
    // and drops the index entries of every bucket evicted so far.
    void TrimDisk();
    void CountError(ErrorCode code);
    void RefreshGauges() const;

    const StoreOptions options_;
    const int64_t lease_ttl_ns_;
    size_t capacity_ = 0;

    // Declared so that dependents are destroyed first: the table drops
    // every replica handle before the segments are unmapped, and the cold
    // entries close their bucket files before the backend goes.
    SegmentRegistry registry_;
    std::unique_ptr<StorageBackend> backend_;
    ObjectTable table_;
    std::unique_ptr<TransferEngine> engine_;
    std::unique_ptr<EvictionPolicy> eviction_policy_;
    ReplicaAllocator allocator_;
    Evictor evictor_;
    mutable StoreMetrics metrics_;

    std::mutex wake_mutex_;
    std::condition_variable wake_cv_;
    bool wake_requested_ = false;
    bool stopping_ = false;
    std::thread eviction_thread_;

    // Guards the queue and what is counted below it. The pending bytes are
    // reserved before the lock is taken, so that a put the disk tier cannot
    // keep up with never waits for it.
    std::mutex offload_mutex_;
    std::condition_variable offload_cv_;
    std::vector<Offload> offload_queue_;  // a ring, sized when the tier opens
    size_t offload_head_ = 0;             // guarded by offload_mutex_
    size_t offload_size_ = 0;             // guarded by offload_mutex_
    // True while the disk thread waits on the condition variable, which is
    // the only time a put has to wake it.
    bool offload_parked_ = false;
    std::atomic<size_t> offload_pending_bytes_{0};
    std::atomic<size_t> offload_pending_objects_{0};
    size_t offload_pending_limit_ = 0;
    bool offload_stopping_ = false;
    std::thread offload_thread_;
    // What the backend had evicted when TrimDisk last dropped the entries
    // of evicted buckets from the index.
    uint64_t disk_buckets_evicted_ = 0;
    uint64_t disk_bytes_evicted_ = 0;
};

}  // namespace kvstore
