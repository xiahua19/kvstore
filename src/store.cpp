#include "kvstore/store.h"

#include <algorithm>
#include <array>
#include <utility>

#include "kvstore/crc32c.h"
#include "kvstore/hash.h"
#include "kvstore/time.h"

namespace kvstore {

namespace {

using Clock = std::chrono::steady_clock;

double SecondsSince(Clock::time_point start) {
    return std::chrono::duration<double>(Clock::now() - start).count();
}

// When memory is full, a put frees room for its own object plus this share
// of the capacity, so that the next put does not immediately do the same.
constexpr double kInlineEvictionSlack = 0.05;
// Objects waiting for the disk tier still hold their memory. Waiting for
// more than this share of the capacity would leave the evictor too little
// to free, so beyond it a put is not offloaded at all.
constexpr double kOffloadPendingShare = 0.25;
// After the queue runs empty the disk thread keeps looking for work this
// long before it parks, because parking it and having a put wake it again
// costs that put more than the put itself. While it polls, a put only
// queues its object.
// The ring of objects waiting for the disk tier. A put never allocates on
// their behalf, and a disk tier that is far behind holds at most this many
// objects and dead marks; the rest are left without a disk copy.
constexpr size_t kOffloadQueueEntries = size_t{1} << 16;
constexpr std::chrono::milliseconds kOffloadIdleGrace{2};
constexpr std::chrono::microseconds kOffloadPoll{50};

}  // namespace

Store::Store(StoreOptions options)
    : options_(std::move(options)),
      lease_ttl_ns_(
          Lease::MsToNs(std::chrono::milliseconds(options_.lease_ttl_ms))),
      table_(options_.table_shard_count),
      engine_(std::make_unique<LocalTransferEngine>(registry_,
                                                    options_.transfer_threads)),
      eviction_policy_(CreateEvictionPolicy(options_.eviction_policy)),
      allocator_(registry_, CreatePlacementPolicy(options_.placement_policy,
                                                  options_.local_host_id)),
      evictor_(table_, *eviction_policy_) {}

Store::~Store() {
    StopOffloadThread();
    StopEvictionThread();
    // The table's destructor runs after this and drops every replica
    // handle while the segments are still mapped.
}

Expected<std::unique_ptr<Store>, std::string> Store::Create(
    StoreOptions options) {
    if (options.capacity == 0 || options.segment_count == 0) {
        return Unexpected(
            std::string("capacity and segment_count must be positive"));
    }
    if (options.capacity / options.segment_count < 16) {
        return Unexpected(std::string("each segment needs at least 16 bytes"));
    }
    if (options.eviction_low_watermark <= 0.0 ||
        options.eviction_low_watermark >= options.eviction_high_watermark ||
        options.eviction_high_watermark > 1.0) {
        return Unexpected(std::string(
            "eviction watermarks must satisfy 0 < low < high <= 1"));
    }
    if (options.table_shard_count == 0) {
        return Unexpected(std::string("table_shard_count must be positive"));
    }
    if (!options.disk_path.empty()) {
        if (options.disk_capacity == 0 || options.disk_bucket_bytes == 0) {
            return Unexpected(
                std::string("disk_capacity and disk_bucket_bytes must be "
                            "positive"));
        }
        if (options.disk_low_watermark <= 0.0 ||
            options.disk_low_watermark >= options.disk_high_watermark ||
            options.disk_high_watermark > 1.0) {
            return Unexpected(std::string(
                "disk watermarks must satisfy 0 < low < high <= 1"));
        }
    }

    auto store = std::unique_ptr<Store>(new Store(std::move(options)));
    Expected<void, std::string> mounted = store->MountSegments();
    if (!mounted) {
        return Unexpected(mounted.error());
    }
    Expected<void, std::string> disk = store->OpenDiskTier();
    if (!disk) {
        return Unexpected(disk.error());
    }
    store->StartEvictionThread();
    store->StartOffloadThread();
    return store;
}

Expected<void, std::string> Store::OpenDiskTier() {
    if (options_.disk_path.empty()) {
        return {};
    }
    StorageBackendOptions options;
    options.path = options_.disk_path;
    options.capacity = options_.disk_capacity;
    options.bucket_bytes = options_.disk_bucket_bytes;
    std::vector<RestoredRecord> restored;
    Expected<std::unique_ptr<StorageBackend>, std::string> backend =
        StorageBackend::Create(options, restored);
    if (!backend) {
        return Unexpected(backend.error());
    }
    backend_ = std::move(backend).value();
    // What an earlier run left on disk is the cold tier it starts with.
    for (RestoredRecord& record : restored) {
        table_.RestoreCold(std::move(record.key), std::move(record.entry));
    }
    offload_pending_limit_ = static_cast<size_t>(
        static_cast<double>(capacity_) * kOffloadPendingShare);
    return {};
}

Expected<void, std::string> Store::MountSegments() {
    const size_t segment_size = options_.capacity / options_.segment_count;
    for (size_t i = 0; i < options_.segment_count; ++i) {
        SegmentOptions segment;
        segment.name = "segment-" + std::to_string(i);
        segment.size = segment_size;
        segment.min_block = options_.min_block_size;
        segment.zone_bytes = options_.zone_bytes;
        segment.huge_pages = options_.huge_pages;
        segment.host_id = options_.local_host_id;
        Expected<std::shared_ptr<Segment>, std::string> created =
            Segment::Create(static_cast<uint16_t>(i), segment);
        if (!created) {
            return Unexpected(created.error());
        }
        registry_.Add(created.value());
    }
    capacity_ = registry_.TotalCapacity();
    RefreshGauges();
    return {};
}

Expected<std::vector<Replica>, ErrorCode> Store::AllocateReplicas(
    size_t size, size_t replica_count) {
    thread_local Random rng = Random::FromEntropy();
    const PlacementRequest request{size, replica_count};

    Expected<std::vector<Replica>, ErrorCode> replicas =
        allocator_.Allocate(request, rng);
    if (replicas || replicas.error() != ErrorCode::kNoMemory) {
        return replicas;
    }
    // The segments are full. Free room for this object, then try once
    // more; if that is still not enough the put fails and the eviction
    // thread keeps working on the watermark.
    EvictBytes(size + static_cast<size_t>(static_cast<double>(capacity_) *
                                          kInlineEvictionSlack));
    WakeEviction();
    return allocator_.Allocate(request, rng);
}

Expected<void, ErrorCode> Store::Put(std::string_view key,
                                     std::string_view value,
                                     const PutOptions& options) {
    const std::array<Slice, 1> slices{Slice(value)};
    return Put(key, std::span<const Slice>(slices), options);
}

Expected<void, ErrorCode> Store::Put(std::string_view key,
                                     std::span<const Slice> value,
                                     const PutOptions& options) {
    const Clock::time_point start = Clock::now();
    if (key.empty()) {
        CountError(ErrorCode::kInvalidArgument);
        return Unexpected(ErrorCode::kInvalidArgument);
    }
    const size_t size = TotalSize(value);
    const uint32_t checksum = options_.enable_checksum ? Crc32c(0, value) : 0;

    Expected<std::vector<Replica>, ErrorCode> allocated =
        AllocateReplicas(size, options.replica_count);
    if (!allocated) {
        CountError(allocated.error());
        return Unexpected(allocated.error());
    }
    std::vector<Replica> replicas = std::move(allocated).value();

    // Write every replica before publishing: a reader that finds the
    // object must find all of its copies complete.
    std::vector<WriteRequest> writes;
    writes.reserve(replicas.size());
    for (const auto& replica : replicas) {
        writes.push_back(WriteRequest{replica.descriptor, value});
    }
    Expected<void, ErrorCode> written = engine_->WriteBatch(writes);
    if (!written) {
        CountError(written.error());
        return Unexpected(written.error());
    }

    // The disk tier reads the value through this handle, which keeps the
    // memory allocated even once the object is evicted.
    const BufferHandle source = replicas.front().buffer;
    auto meta = std::make_shared<ObjectMeta>(std::string(key), size, checksum,
                                             std::move(replicas),
                                             options.hard_pin, NowNs());
    meta->lease.Grant(lease_ttl_ns_);
    // The disk copy of the value being replaced is dead from here on. Its
    // dead mark is written by the disk thread, ahead of the new value's
    // record, so that a put does no I/O.
    std::optional<DiskEntry> stale;
    if (backend_) {
        stale = table_.FindCold(key);
    }
    // The object Insert replaced is dropped at the end of this statement,
    // with no lock held, which releases its memory.
    table_.Insert(meta);
    if (backend_) {
        EnqueueOffload(meta, source, checksum,
                       static_cast<uint32_t>(options.replica_count),
                       std::move(stale));
    }

    metrics_.puts.Increment();
    metrics_.put_bytes.Increment(size);
    metrics_.put_latency.Observe(SecondsSince(start));
    return {};
}

std::vector<Expected<void, ErrorCode>> Store::BatchPut(
    std::span<const PutRequest> requests) {
    std::vector<Expected<void, ErrorCode>> results;
    results.reserve(requests.size());
    for (const auto& request : requests) {
        results.push_back(Put(request.key, request.value, request.options));
    }
    return results;
}

Expected<ObjectLookup, ErrorCode> Store::LookupForRead(std::string_view key) {
    metrics_.gets.Increment();
    // Two rounds, because a disk copy may be replaced while it is being
    // read; the second round then finds whatever replaced it.
    for (int round = 0; round < 2; ++round) {
        ObjectLookup lookup = table_.Lookup(key, NowNs(), lease_ttl_ns_);
        if (lookup) {
            metrics_.hits.Increment();
            eviction_policy_->OnAccess(key);
            return lookup;
        }
        if (!backend_) {
            break;
        }
        // Only a key that has a disk copy can come back, so only that key
        // goes round a second time.
        const std::optional<DiskEntry> entry = table_.FindCold(key);
        if (!entry) {
            break;
        }
        Expected<ObjectLookup, ErrorCode> cold = LoadFromDisk(key, *entry);
        if (cold) {
            metrics_.hits.Increment();
            metrics_.disk_hits.Increment();
            eviction_policy_->OnAccess(key);
            return cold;
        }
        if (cold.error() != ErrorCode::kKeyNotFound) {
            CountError(cold.error());
            return Unexpected(cold.error());
        }
    }
    metrics_.misses.Increment();
    return Unexpected(ErrorCode::kKeyNotFound);
}

Expected<ObjectLookup, ErrorCode> Store::LoadFromDisk(std::string_view key,
                                                      const DiskEntry& entry) {
    std::string value(entry.size, '\0');
    Expected<void, ErrorCode> read = backend_->Read(
        entry, std::span<uint8_t>(reinterpret_cast<uint8_t*>(value.data()),
                                  value.size()));
    if (!read) {
        if (read.error() == ErrorCode::kChecksumMismatch) {
            metrics_.checksum_failures.Increment();
        }
        // A record whose bucket was evicted meanwhile is an ordinary miss;
        // anything else is a fault the caller gets to see.
        if (read.error() != ErrorCode::kKeyNotFound) {
            CountError(read.error());
        }
        return Unexpected(read.error());
    }

    Expected<std::vector<Replica>, ErrorCode> allocated =
        AllocateReplicas(entry.size, entry.replica_count);
    if (!allocated) {
        CountError(allocated.error());
        return Unexpected(allocated.error());
    }
    std::vector<Replica> replicas = std::move(allocated).value();
    const std::array<Slice, 1> slices{Slice(value.data(), value.size())};
    std::vector<WriteRequest> writes;
    writes.reserve(replicas.size());
    for (const auto& replica : replicas) {
        writes.push_back(WriteRequest{replica.descriptor, slices});
    }
    Expected<void, ErrorCode> written = engine_->WriteBatch(writes);
    if (!written) {
        CountError(written.error());
        return Unexpected(written.error());
    }

    auto meta = std::make_shared<ObjectMeta>(
        std::string(key), entry.size,
        options_.enable_checksum ? entry.checksum : 0, std::move(replicas),
        false, NowNs());
    meta->lease.Grant(lease_ttl_ns_);
    if (!table_.Promote(meta, entry)) {
        return Unexpected(ErrorCode::kKeyNotFound);
    }
    ObjectLookup lookup;
    lookup.replicas = meta->replicas;
    lookup.meta = std::move(meta);
    return lookup;
}

Expected<size_t, ErrorCode> Store::GetInto(std::string_view key,
                                           std::span<uint8_t> buffer) {
    const Clock::time_point start = Clock::now();
    Expected<ObjectLookup, ErrorCode> found = LookupForRead(key);
    if (!found) {
        return Unexpected(found.error());
    }
    const ObjectLookup& lookup = found.value();
    const size_t size = lookup.meta->size;
    if (buffer.size() < size) {
        CountError(ErrorCode::kBufferTooSmall);
        return Unexpected(ErrorCode::kBufferTooSmall);
    }
    std::array<MutableSlice, 1> destination{MutableSlice(buffer.data(), size)};
    Expected<size_t, ErrorCode> read =
        Read(lookup.replicas[0], std::span<MutableSlice>(destination));
    if (!read) {
        return read;
    }
    if (lookup.meta->checksum != 0 &&
        Crc32c(0, buffer.data(), size) != lookup.meta->checksum) {
        metrics_.checksum_failures.Increment();
        CountError(ErrorCode::kChecksumMismatch);
        return Unexpected(ErrorCode::kChecksumMismatch);
    }
    metrics_.get_bytes.Increment(size);
    metrics_.get_latency.Observe(SecondsSince(start));
    return size;
}

Expected<std::string, ErrorCode> Store::Get(std::string_view key) {
    Expected<ObjectView, ErrorCode> view = GetView(key);
    if (!view) {
        return Unexpected(view.error());
    }
    if (view->checksum != 0 &&
        Crc32c(0, view->value.data, view->value.size) != view->checksum) {
        metrics_.checksum_failures.Increment();
        CountError(ErrorCode::kChecksumMismatch);
        return Unexpected(ErrorCode::kChecksumMismatch);
    }
    return std::string(static_cast<const char*>(view->value.data),
                       view->value.size);
}

Expected<ObjectView, ErrorCode> Store::GetView(std::string_view key) {
    const Clock::time_point start = Clock::now();
    Expected<ObjectLookup, ErrorCode> found = LookupForRead(key);
    if (!found) {
        return Unexpected(found.error());
    }
    const ObjectLookup& lookup = found.value();
    const Replica& replica = lookup.replicas[0];
    metrics_.get_bytes.Increment(lookup.meta->size);
    metrics_.get_latency.Observe(SecondsSince(start));

    ObjectView view;
    view.size = lookup.meta->size;
    view.checksum = lookup.meta->checksum;
    view.value = Slice(replica.buffer->data(), view.size);
    view.keep_alive = replica.buffer;
    return view;
}

std::vector<Expected<size_t, ErrorCode>> Store::BatchGet(
    std::span<GetRequest> requests) {
    std::vector<Expected<size_t, ErrorCode>> results;
    results.reserve(requests.size());
    for (const auto& request : requests) {
        results.push_back(GetInto(request.key, request.buffer));
    }
    return results;
}

Expected<void, ErrorCode> Store::Remove(std::string_view key) {
    const std::shared_ptr<ObjectMeta> meta = table_.Peek(key);
    if (meta && meta->hard_pinned) {
        CountError(ErrorCode::kObjectPinned);
        return Unexpected(ErrorCode::kObjectPinned);
    }
    if (backend_) {
        // The entry leaves the index here and its record is marked dead by
        // the disk thread, which keeps the I/O off the caller's path.
        const std::optional<DiskEntry> cold = table_.FindCold(key);
        if (cold) {
            MarkDead(*cold);
        }
    }
    if (!table_.Erase(key)) {
        CountError(ErrorCode::kKeyNotFound);
        return Unexpected(ErrorCode::kKeyNotFound);
    }
    metrics_.removes.Increment();
    return {};
}

size_t Store::RemoveByPrefix(std::string_view prefix) {
    if (backend_) {
        for (const DiskEntry& entry : table_.ColdEntries(prefix)) {
            MarkDead(entry);
        }
    }
    const EraseResult removed = table_.EraseByPrefix(prefix);
    metrics_.removes.Increment(removed.count());
    return removed.count();
}

bool Store::Touch(std::string_view key) {
    return static_cast<bool>(table_.Lookup(key, NowNs(), lease_ttl_ns_));
}

bool Store::SetHardPin(std::string_view key, bool pinned) {
    return table_.SetHardPin(key, pinned);
}

Expected<QueryResult, ErrorCode> Store::Query(std::string_view key) {
    Expected<ObjectLookup, ErrorCode> found = LookupForRead(key);
    if (!found) {
        return Unexpected(found.error());
    }
    QueryResult result;
    result.meta = found->meta;
    result.replicas = std::move(found->replicas);
    return result;
}

Expected<size_t, ErrorCode> Store::Read(const Replica& replica,
                                        std::span<MutableSlice> destination) {
    Expected<void, ErrorCode> read =
        engine_->Read(ReadRequest{replica.descriptor, destination});
    if (!read) {
        CountError(read.error());
        return Unexpected(read.error());
    }
    return replica.descriptor.size;
}

std::vector<ObjectInfo> Store::List(std::string_view prefix,
                                    size_t limit) const {
    return table_.List(prefix, limit);
}

StoreStats Store::Stats() const {
    RefreshGauges();
    StoreStats stats;
    const ObjectStats objects = table_.stats();
    stats.objects = objects.objects;
    stats.logical_bytes = objects.logical_bytes;
    stats.capacity_bytes = capacity_;
    stats.used_bytes = registry_.TotalUsed();
    stats.hits = metrics_.hits.value();
    stats.misses = metrics_.misses.value();
    stats.evicted_objects = metrics_.evicted_objects.value();
    if (backend_) {
        stats.disk_objects = objects.cold;
        stats.disk_used_bytes = backend_->stats().used_bytes;
        stats.disk_capacity_bytes = options_.disk_capacity;
        stats.disk_hits = metrics_.disk_hits.value();
        stats.disk_evicted_objects = metrics_.disk_evicted_objects.value();
        stats.offload_pending =
            static_cast<size_t>(metrics_.offload_pending.value());
    }
    const uint64_t gets = stats.hits + stats.misses;
    stats.hit_rate =
        gets == 0 ? 0.0
                  : static_cast<double>(stats.hits) / static_cast<double>(gets);
    stats.segments = registry_.Snapshot();
    return stats;
}

EvictionReport Store::EvictBytes(size_t goal_bytes) {
    const EvictionReport report = evictor_.EvictBytes(goal_bytes);
    metrics_.eviction_runs.Increment();
    metrics_.eviction_scanned.Increment(report.scanned);
    metrics_.evicted_objects.Increment(report.evicted_objects);
    metrics_.evicted_bytes.Increment(report.freed_bytes);
    RefreshGauges();
    return report;
}

void Store::CountError(ErrorCode code) {
    if (code != ErrorCode::kKeyNotFound) {
        metrics_.errors.Increment();
    }
}

void Store::RefreshGauges() const {
    metrics_.objects.Set(static_cast<int64_t>(table_.stats().objects));
    metrics_.used_bytes.Set(static_cast<int64_t>(registry_.TotalUsed()));
    metrics_.capacity_bytes.Set(static_cast<int64_t>(capacity_));
    if (backend_) {
        const StorageBackendStats disk = backend_->stats();
        metrics_.disk_objects.Set(static_cast<int64_t>(table_.stats().cold));
        metrics_.disk_used_bytes.Set(static_cast<int64_t>(disk.used_bytes));
        metrics_.disk_capacity_bytes.Set(
            static_cast<int64_t>(disk.capacity_bytes));
        metrics_.offload_pending.Set(static_cast<int64_t>(
            offload_pending_objects_.load(std::memory_order_relaxed)));
    }
}

// Puts `work` at the end of the ring and wakes the disk thread if it is
// parked. False when the store is stopping or the ring is full, in which
// case `work` is left as it was.
bool Store::QueueOffload(Offload& work) {
    bool wake = false;
    {
        std::lock_guard<std::mutex> lock(offload_mutex_);
        if (offload_stopping_ || offload_size_ == offload_queue_.size()) {
            return false;
        }
        offload_queue_[(offload_head_ + offload_size_) %
                       offload_queue_.size()] = std::move(work);
        ++offload_size_;
        wake = offload_parked_;
        offload_parked_ = false;
    }
    if (wake) {
        offload_cv_.notify_one();
    }
    return true;
}

void Store::MarkDead(const DiskEntry& entry) {
    Offload work;
    work.stale = entry;
    // The ring has no room for the mark: nothing else will write it.
    if (!QueueOffload(work) && !backend_->Discard(entry)) {
        metrics_.disk_errors.Increment();
    }
}

void Store::EnqueueOffload(const std::shared_ptr<ObjectMeta>& meta,
                           const BufferHandle& source, uint32_t checksum,
                           uint32_t replica_count,
                           std::optional<DiskEntry> stale) {
    // Reserve the memory first, without the queue's lock: when the disk is
    // behind, this is the only step of the offload that most puts reach.
    size_t pending = offload_pending_bytes_.load(std::memory_order_relaxed);
    while (pending + source->size <= offload_pending_limit_) {
        if (offload_pending_bytes_.compare_exchange_weak(
                pending, pending + source->size, std::memory_order_relaxed)) {
            break;
        }
    }
    if (pending + source->size > offload_pending_limit_) {
        metrics_.offload_dropped.Increment();
        if (stale) {
            MarkDead(*stale);
        }
        return;
    }
    Offload work{meta, source, checksum, replica_count, std::move(stale)};
    if (QueueOffload(work)) {
        offload_pending_objects_.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    // The disk tier is slower than memory. Rather than hold back the put,
    // or hold the memory, leave this object without a disk copy.
    offload_pending_bytes_.fetch_sub(source->size, std::memory_order_relaxed);
    metrics_.offload_dropped.Increment();
    if (work.stale) {
        MarkDead(*work.stale);
    }
}

void Store::WriteOffload(const Offload& work) {
    // The record of the value this one replaces is dead from the moment
    // its key left the cold index; the mark keeps a restart from indexing
    // it again, and is written ahead of the record that replaces it.
    if (work.stale && !backend_->Discard(*work.stale)) {
        metrics_.disk_errors.Increment();
    }
    if (!work.meta) {
        return;
    }
    // The key holds another value by now, which sees to its own disk
    // copy: this record would only be marked dead right after the write.
    const std::shared_ptr<ObjectMeta> current = table_.Peek(work.meta->key);
    if (current && current != work.meta) {
        metrics_.offload_superseded.Increment();
        return;
    }
    // A record always carries a CRC, so with checksums off it is computed
    // here, off the put's path.
    const uint32_t checksum =
        work.checksum != 0 ? work.checksum
                           : Crc32c(0, work.source->data(), work.meta->size);
    const std::array<Slice, 1> value{
        Slice(work.source->data(), work.meta->size)};
    Expected<DiskEntry, ErrorCode> appended =
        backend_->Append(work.meta->key, value, checksum, work.replica_count);
    if (!appended) {
        if (appended.error() == ErrorCode::kNoMemory) {
            metrics_.offload_dropped.Increment();
        } else {
            metrics_.disk_errors.Increment();
        }
        return;
    }
    metrics_.offloads.Increment();
    metrics_.offload_bytes.Increment(work.meta->size);
    // An object overwritten or removed since the put is not recorded: its
    // record is marked dead so that a restart does not index it again.
    const DiskEntry entry = std::move(appended).value();
    if (!table_.PublishCold(work.meta, entry)) {
        MarkDead(entry);
    }
}

void Store::TrimDisk() {
    const auto high =
        static_cast<size_t>(static_cast<double>(options_.disk_capacity) *
                            options_.disk_high_watermark);
    if (backend_->used_bytes() > high) {
        const auto low =
            static_cast<size_t>(static_cast<double>(options_.disk_capacity) *
                                options_.disk_low_watermark);
        backend_->EvictTo(low);
    }
    // Buckets evicted here and buckets the backend evicted to fit a record
    // both take their records out of the index.
    const uint64_t evicted = backend_->evicted_buckets();
    if (evicted == disk_buckets_evicted_) {
        return;
    }
    disk_buckets_evicted_ = evicted;
    const uint64_t bytes = backend_->stats().evicted_bytes;
    metrics_.disk_evicted_bytes.Increment(bytes - disk_bytes_evicted_);
    disk_bytes_evicted_ = bytes;
    // The keys whose disk copy was in one of those buckets.
    metrics_.disk_evicted_objects.Increment(table_.SweepCold());
}

void Store::OffloadLoop() {
    // What one pass takes off the queue before it writes. A larger number
    // leaves the queue's lock to the puts for longer, and delays the stop
    // of the thread by as many writes.
    constexpr size_t kOffloadBatch = 64;
    std::vector<Offload> batch;
    Clock::time_point poll_until = Clock::time_point::max();
    while (true) {
        size_t batch_bytes = 0;
        size_t batch_objects = 0;
        {
            std::unique_lock<std::mutex> lock(offload_mutex_);
            // Once stopping is set, nothing more is queued: what is on the
            // ring is written, then the thread exits.
            while (offload_size_ == 0 && !offload_stopping_) {
                if (Clock::now() < poll_until) {
                    lock.unlock();
                    std::this_thread::sleep_for(kOffloadPoll);
                    lock.lock();
                    continue;
                }
                offload_parked_ = true;
                offload_cv_.wait(lock, [this] {
                    return offload_stopping_ || offload_size_ != 0;
                });
            }
            if (offload_size_ == 0) {
                return;
            }
            offload_parked_ = false;
            // Take a whole batch under one lock: taking one object at a
            // time put this thread in the queue's lock behind every put.
            while (offload_size_ != 0 && batch.size() < kOffloadBatch) {
                Offload& work = offload_queue_[offload_head_];
                if (work.meta) {
                    batch_bytes += work.source->size;
                    ++batch_objects;
                }
                batch.push_back(std::move(work));
                offload_head_ = (offload_head_ + 1) % offload_queue_.size();
                --offload_size_;
            }
        }
        for (const Offload& work : batch) {
            WriteOffload(work);
        }
        // Written or not, these objects hold their memory no longer.
        offload_pending_bytes_.fetch_sub(batch_bytes,
                                         std::memory_order_relaxed);
        offload_pending_objects_.fetch_sub(batch_objects,
                                           std::memory_order_relaxed);
        batch.clear();
        TrimDisk();
        poll_until = Clock::now() + kOffloadIdleGrace;
    }
}

void Store::StartOffloadThread() {
    if (backend_) {
        offload_queue_.resize(kOffloadQueueEntries);
        offload_thread_ = std::thread([this] { OffloadLoop(); });
    }
}

void Store::StopOffloadThread() {
    {
        std::lock_guard<std::mutex> lock(offload_mutex_);
        offload_stopping_ = true;
    }
    offload_cv_.notify_all();
    if (offload_thread_.joinable()) {
        offload_thread_.join();
    }
}

void Store::StartEvictionThread() {
    eviction_thread_ = std::thread([this] { EvictionLoop(); });
}

void Store::StopEvictionThread() {
    {
        std::lock_guard<std::mutex> lock(wake_mutex_);
        stopping_ = true;
    }
    wake_cv_.notify_all();
    if (eviction_thread_.joinable()) {
        eviction_thread_.join();
    }
}

void Store::WakeEviction() {
    {
        std::lock_guard<std::mutex> lock(wake_mutex_);
        wake_requested_ = true;
    }
    wake_cv_.notify_all();
}

void Store::EvictionLoop() {
    while (true) {
        std::unique_lock<std::mutex> lock(wake_mutex_);
        wake_cv_.wait_for(lock, options_.eviction_interval,
                          [this] { return wake_requested_ || stopping_; });
        wake_requested_ = false;
        const bool stopping = stopping_;
        lock.unlock();
        if (stopping) {
            return;
        }

        const size_t used = registry_.TotalUsed();
        const double high = options_.eviction_high_watermark;
        const double low = options_.eviction_low_watermark;
        if (capacity_ > 0 &&
            static_cast<double>(used) > high * static_cast<double>(capacity_)) {
            const auto target =
                static_cast<size_t>(low * static_cast<double>(capacity_));
            EvictBytes(used > target ? used - target : 0);
        }
    }
}

}  // namespace kvstore
