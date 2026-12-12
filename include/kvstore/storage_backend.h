#pragma once

// The disk tier. Values evicted from memory are appended as records to
// bucket files, and the object table remembers where each one landed. The
// backend itself keeps no index: it writes records, reads them back by
// location, and reclaims space a whole bucket at a time, least recently
// written first. This is the single-node form of Mooncake's bucket storage
// backend; a distributed implementation would put the buckets on a shared
// or remote filesystem behind the same interface.
//
// Every record carries a CRC-32C, whatever the store's checksum setting,
// because a disk copy outlives the memory it was written from.

#include <atomic>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "kvstore/error.h"
#include "kvstore/expected.h"
#include "kvstore/slice.h"

namespace kvstore {

struct StorageBackendOptions {
    // Directory of the bucket files. Created when missing.
    std::string path;
    // Bytes on disk the buckets may fill before whole buckets are evicted.
    // The bucket being written may overrun it by less than one bucket.
    size_t capacity = size_t{16} << 30;
    // Size of a bucket file. A larger value means fewer open files and
    // coarser eviction; a record never spans two buckets.
    size_t bucket_bytes = size_t{64} << 20;
};

// One bucket file. The cold entries written into it hold a reference to
// it, so the descriptor stays open, and the records readable, while a
// reader still needs them after the bucket was evicted.
struct Bucket {
    Bucket(uint64_t bucket_id, std::string bucket_path, int descriptor)
        : id(bucket_id), path(std::move(bucket_path)), fd(descriptor) {}

    Bucket(const Bucket&) = delete;
    Bucket& operator=(const Bucket&) = delete;

    ~Bucket();

    const uint64_t id;
    const std::string path;
    const int fd;
    // Bytes written to the file. Guarded by the backend's write lock.
    uint64_t bytes = 0;
    std::atomic<bool> evicted{false};
};

// Where a value is on disk. `offset` is that of the record's header. A
// record lives until its bucket is evicted, even once nothing refers to it.
struct DiskEntry {
    std::shared_ptr<Bucket> bucket;
    uint64_t offset = 0;
    uint32_t size = 0;
    uint32_t checksum = 0;
    // Copies the object had in memory when it was written, so that a read
    // brings it back with the same number.
    uint32_t replica_count = 1;
    int64_t stored_ns = 0;

    bool operator==(const DiskEntry& other) const {
        return bucket == other.bucket && offset == other.offset;
    }
};

struct StorageBackendStats {
    size_t used_bytes = 0;
    size_t capacity_bytes = 0;
    size_t buckets = 0;
    uint64_t evicted_buckets = 0;
    uint64_t evicted_bytes = 0;
    // The last I/O failure, with the file and operation it happened on.
    std::string last_error;
};

// A record found in the bucket files at start-up, not counting the ones
// that were discarded.
struct RestoredRecord {
    std::string key;
    DiskEntry entry;
};

class StorageBackend {
public:
    // Opens the directory, and returns in `restored` the records that an
    // earlier run left there, so that the caller can index them again.
    static Expected<std::unique_ptr<StorageBackend>, std::string> Create(
        StorageBackendOptions options, std::vector<RestoredRecord>& restored);

    ~StorageBackend();

    StorageBackend(const StorageBackend&) = delete;
    StorageBackend& operator=(const StorageBackend&) = delete;

    // Appends `key` and `value` as one record. Evicts complete buckets to
    // stay within the capacity, and fails with kNoMemory when that is not
    // enough.
    Expected<DiskEntry, ErrorCode> Append(std::string_view key,
                                          std::span<const Slice> value,
                                          uint32_t checksum,
                                          uint32_t replica_count);
    // Reads the record into `buffer` and checks its CRC. kKeyNotFound when
    // the record's bucket was evicted since the entry was taken,
    // kChecksumMismatch when the record is corrupt, kIoError otherwise.
    Expected<void, ErrorCode> Read(const DiskEntry& entry,
                                   std::span<uint8_t> buffer) const;

    // Evicts complete buckets, least recently written first, until at most
    // `limit_bytes` are used. Returns the bytes removed.
    size_t EvictTo(size_t limit_bytes);

    // Marks the record dead: its bytes stay until the bucket is evicted,
    // but a later start-up does not index it again. Returns false when the
    // mark could not be written, in which case the record stays.
    bool Discard(const DiskEntry& entry) const;

    StorageBackendStats stats() const;
    // The two counters a caller checks on every write; stats() also builds
    // the text of the last error.
    size_t used_bytes() const {
        return used_bytes_.load(std::memory_order_relaxed);
    }
    uint64_t evicted_buckets() const {
        return evicted_buckets_.load(std::memory_order_relaxed);
    }
    const StorageBackendOptions& options() const { return options_; }

private:
    explicit StorageBackend(StorageBackendOptions options);

    // Both called with write_mutex_ held.
    std::shared_ptr<Bucket> OpenBucket();
    size_t EvictOldestBucket();
    // Records what an I/O failure was and where it happened.
    void Fail(std::string_view operation, const std::string& path,
              const std::string& detail) const;

    const StorageBackendOptions options_;

    // Serializes appends, bucket creation and eviction, and guards the
    // structures below. Reads take no lock: an entry's bucket cannot be
    // closed or reused under it.
    std::mutex write_mutex_;
    // The bucket being appended to; null once the previous one is full.
    std::shared_ptr<Bucket> open_;
    // Complete buckets, in the order they were filled.
    std::deque<std::shared_ptr<Bucket>> complete_;
    uint64_t next_id_ = 0;

    std::atomic<size_t> used_bytes_{0};
    std::atomic<size_t> bucket_count_{0};
    std::atomic<uint64_t> evicted_buckets_{0};
    std::atomic<uint64_t> evicted_bytes_{0};
    mutable std::mutex error_mutex_;
    mutable std::string last_error_;
};

}  // namespace kvstore
