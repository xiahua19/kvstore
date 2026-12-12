# kvstore

[简体中文](README.zh-CN.md) | English

A single-machine KV store: hot data in memory, cold data on disk. It implements, inside one process, each layer of abstraction that Mooncake Store uses across a cluster — segment and replica descriptors, transfer engine, placement policy, sharded object table, lease and eviction, disk storage backend — with the interfaces between layers defined the way a distributed implementation needs them. Going distributed means replacing the implementations behind the interfaces, not the call paths above them.

- **Zero dependencies**: only a C++23 compiler and CMake 3.20 are required; no RDMA hardware or third-party libraries.
- **Interfaces**: a C++ library, a command-line benchmark, and an HTTP service with a web console.
- **Data plane**: values live in pre-mapped memory carved up by a buddy allocator; reads can be zero-copy (`GetView`) or copy into the caller's buffer (`GetInto`).
- **Hot/cold tiering**: an optional disk tier. Every object gets one background copy written to a bucket file on disk, and is evicted outright when memory is tight; reading a key that exists only on disk copies it back into memory. Data on disk survives a process restart.
- **Reliability mechanisms**: multiple replicas, leases, hard pin, two eviction policies (LRU and Frequency), and optional CRC-32C checksums.
- **Observability**: metrics in Prometheus text format, plus a console page showing memory and disk usage, segments, objects, and operations.

## Directory layout

```
kvstore/
├── CMakeLists.txt
├── .clang-format / .clang-tidy
├── include/kvstore/          public headers, one per component
│   ├── store.h               Store: Put / Get / Batch / Remove / Query / Read
│   ├── segment.h             Segment, ReplicaDescriptor, SegmentRegistry
│   ├── allocator.h           BuddyAllocator
│   ├── transfer_engine.h     TransferEngine interface and LocalTransferEngine
│   ├── placement.h           PlacementPolicy and ReplicaAllocator
│   ├── object_table.h        sharded object table, one LRU list per shard
│   ├── object_meta.h         ObjectMeta、Lease
│   ├── evictor.h             Evictor: watermark eviction and EvictBytes
│   ├── storage_backend.h     StorageBackend: disk tier, append/read back/whole-bucket eviction
│   ├── eviction_policy.h     EvictionPolicy: LRU, Frequency
│   ├── count_min_sketch.h    Count-Min Sketch for the Frequency policy
│   ├── metrics.h             counters, gauges, histograms and the registry
│   ├── expected.h / error.h  Expected<T, E> and ErrorCode
│   ├── http_server.h / json.h  HTTP server and JSON read/write
│   └── hash.h / slice.h / sync.h / thread_pool.h / time.h / crc32c.h
├── src/                      implementations of the components above
├── apps/
│   ├── kvstore_server.cpp    HTTP service and console
│   └── kvstore_bench.cpp     benchmark program
├── web/                      console page (index.html, app.js, style.css)
├── scripts/bench.sh          runs the benchmark matrix and prints a Markdown table
└── tests/                    unit tests
```

The project does not depend on any Mooncake source files; you can copy it out on its own and build it.

## Build

Requires a compiler with C++23 support (GCC 12+ or Clang 17+).

```bash
cmake -S kvstore -B kvstore/build -G Ninja -DCMAKE_BUILD_TYPE=Release
ninja -C kvstore/build
./kvstore/build/bin/kvstore_tests
```

The `KVSTORE_BUILD_TESTS`, `KVSTORE_BUILD_BENCH`, and `KVSTORE_BUILD_SERVER` options all default to `ON`; turning any of them off shortens build time. The build produces `build/compile_commands.json` for clang-tidy.

## Quick start

Start the service with 1 GiB of memory and open <http://localhost:8080/>:

```bash
./kvstore/build/bin/kvstore_server --port 8080 --capacity 1GiB
```

```bash
curl -X PUT --data-binary 'hello world' localhost:8080/api/kv/greeting
curl localhost:8080/api/kv/greeting            # hello world
curl localhost:8080/api/stats                  # config, occupancy and metrics
curl -X POST --data 1048576 localhost:8080/api/evict
curl -X DELETE localhost:8080/api/kv/greeting
curl localhost:8080/metrics                    # Prometheus format
```

Add `--disk-path` to enable the disk tier; objects are also written into that directory and can be read back after the service restarts:

```bash
./kvstore/build/bin/kvstore_server --port 8080 --capacity 1GiB --disk-path /tmp/kvstore-data
curl -X PUT --data-binary 'hello world' localhost:8080/api/kv/greeting
# stop the service, start it again with the same options, then:
curl localhost:8080/api/kv/greeting            # hello world, this time read back from disk
```

Using it from C++:

```cpp
#include "kvstore/store.h"

kvstore::StoreOptions options;
options.capacity = size_t{1} << 30;
options.segment_count = 2;
options.disk_path = "/tmp/kvstore-data";  // empty means memory only
auto store = kvstore::Store::Create(options);
if (!store) {
    // store.error() explains why memory could not be acquired
}

kvstore::PutOptions put;
put.replica_count = 2;  // needs at least two segments
store.value()->Put("key", std::string(4096, 'x'), put);

// Zero-copy: the view stays valid until keep_alive is released, even if the object is overwritten or evicted.
auto view = store.value()->GetView("key");
std::string_view value(static_cast<const char*>(view->value.data),
                       view->value.size);

// The two halves of a read: query replica locations first, then read from the chosen replica.
auto where = store.value()->Query("key");
std::string buffer(where->meta->size, '\0');
std::array<kvstore::MutableSlice, 1> into{kvstore::MutableSlice(
    reinterpret_cast<uint8_t*>(buffer.data()), buffer.size())};
store.value()->Read(where->replicas[0], into);
```

Every operation that can fail returns `kvstore::Expected<T, kvstore::ErrorCode>`; the error type returned by `Store::Create` is `std::string`, explaining why memory could not be acquired. The library does not throw exceptions.

## Architecture

### A Put and a Get

```
Put(key, value)
  ObjectTable      finds the old object (if any), prepares to release its replicas after replacement
  ReplicaAllocator placement policy ranks segments, allocates a block in each chosen segment
  TransferEngine   Write: copies the value into each replica
  ObjectTable      publishes new metadata (size, checksum, lease, LRU position); old replicas are then released
  StorageBackend   disk thread appends the value to a bucket file in the background; Put does not wait

Get(key)
  ObjectTable      looks up metadata, refreshes LRU position and lease, records a hit or miss
  TransferEngine   Read: copies out of the first replica (GetInto), or returns a view of the replica (GetView)
  StorageBackend   if not in memory but on disk: reads the record, copies back and publishes, then follows the path above
```

### Mapping to Mooncake Store

| Mooncake Store | kvstore | What to replace when going distributed |
|---|---|---|
| Segment, `ReplicaDescriptor` (mountpoint, segment id, offset, size) | `Segment` and `ReplicaDescriptor` with the same names | Behind `Segment`, use remotely registered memory regions instead |
| Transfer Engine batch reads and writes | The `TransferEngine` interface, implemented locally as in-process copies | Implement the same interface with RDMA or TCP; look up the peer address from `segment_id` |
| Placement policies (random, free-ratio-first, local-first) | Three implementations of `PlacementPolicy` | `SegmentState`'s `host_id` becomes a real machine identifier |
| Sharded object table + per-shard LRU | `ObjectTable`, 1024 shards by default | A metadata service or shard owners |
| Leases, hard pin, high/low watermark eviction | `Lease`, `Evictor` | The same interface, executed independently by each node |
| Storage backend on local disks: append-only bucket files, eviction by whole bucket | `StorageBackend`, bucket files in a local directory | Put bucket files on local SSDs, a shared filesystem, or object storage; the interface is unchanged |
| Tiered storage: objects in memory written to disk, read back from disk after eviction | Cold entries in the object table, the disk thread, promotion on read | Each node manages its own disks; read-through is performed by the node owning that key's shard |
| `EvictionPolicy::Decide` returns the indices of replicas to release | Interface with the same name, two policies: LRU and Frequency | No change needed |

## Key design

### Segments and replica descriptors

A `Segment` is a contiguous region of memory mapped in this process, managed by one buddy allocator. `ReplicaDescriptor{segment_id, offset, size}` says where a replica lives. The `Store` layers above only pass descriptors around, never pointers into segment memory — this is the prerequisite for swapping out the transport mechanism.

Each replica of an object lives in a different `Segment`. When `segment_count` is greater than 1, total capacity is divided evenly among them; a Put with `replica_count` exceeding `segment_count` returns `kNotEnoughSegments`.

### Partitioned buddy allocator

`BuddyAllocator` splits each segment into **zones** of roughly `zone_bytes` each; every zone is an independent buddy tree with its own spinlock, so threads only wait on each other when they hit the same zone.

- **Thread affinity**: on its first allocation a thread is assigned a fixed starting zone, and every later allocation searches from there, moving on to the next zone only when it is full. A given thread's writes therefore concentrate on a few zones, reducing lock contention and making buddy coalescing more local.
- **Metadata inside free blocks**: free blocks at each level are linked by an intrusive doubly linked list whose pointers are written into the first 8 bytes of the free block itself; each tree node uses just one bit to record whether it is free. A 64 MiB zone with a 64-byte minimum block therefore needs 256 KiB of metadata, about 1/256 of the zone size, allocated on the heap rather than inside the segment.
- **Largest block available right after coalescing**: each zone uses a bitmask to record which levels still have free blocks; allocation takes the smallest block that satisfies the request, and release coalesces upward along the buddy tree.
- **Object size cap is one zone**: zones do not coalesce with each other, so **a single object cannot exceed one zone** (64 MiB by default, see `--zone-bytes`); exceeding it returns `kObjectTooLarge`. Each segment's cap is visible in `StoreStats::segments[i].max_object_size` and in the console.
- **Rounding up**: value sizes are rounded up to a power-of-two multiple of the minimum block (64 bytes by default), so a 3000-byte object occupies 4096 bytes, and `used_bytes` reports the rounded-up usage.

There can be at most 64 zones. The last zone takes all remaining space, so no capacity is wasted when it is not an integer multiple of `zone_bytes`.

### Lock-free segment list and placement policies

The segment list does not change while running. `SegmentRegistry` publishes the current list snapshot through an atomic pointer, so readers take no locks; adding a segment creates a new list and publishes it, and the old list is kept around to be freed in one go later.

A placement policy writes segment indices in priority order into a caller-provided array via `Rank(segments, request, rng, order)`, without allocating memory. The `SegmentState` used for ranking is a read-only view of segment state containing only the fields the policy needs (index, `host_id`, capacity, used, and per-object size cap), filled once by the registry into a thread-local buffer.

| Policy | Order |
|---|---|
| `random` | Random shuffle |
| `free-ratio-first` (default) | Higher free ratio first, smaller index first on ties |
| `local-first` | `host_id` equal to the local host first, then sorted by free ratio within each group |

### Sharded object table

`ObjectTable` is a hash table sharded by the key's hash, with 1024 shards by default, one spinlock per shard, and its own LRU list for the objects belonging to that shard. A single Put or Get locks only one shard. LRU order is local to each shard, so the global eviction order is approximate across shards; tests set the shard count to 1 to get a deterministic global order.

Metadata `ObjectMeta` holds a `BufferHandle` for each replica; when an object is overwritten or evicted the handles are released and the memory returns to the allocator. A value being read is kept alive by `ObjectView::keep_alive`: it holds a reference to the handle, so after the object is removed from the table that memory is not reallocated until the last reference disappears.

### Leases, hard pin, and eviction

- **Hard pin** (`PutOptions::hard_pin`, `SetHardPin`): the object is never evicted and `Remove` returns `kObjectPinned`, until it is unpinned.
- **Lease**（`lease_ttl_ms`, default 0 = off）: every Put and every read extends the object's lease to "now + TTL". Objects whose lease has not expired are not evicted.
- **Background eviction**: checks every 100 ms, and is also woken immediately when a Put fails for lack of memory; it starts releasing when used memory exceeds the high watermark (90% by default) and stops when it drops to the low watermark (80% by default).
- **Synchronous eviction on write**: when a segment is full, Put first synchronously evicts at least enough space for the object, then retries the allocation once; if there is still not enough it returns `kNoMemory` and wakes background eviction at the same time.
- **`EvictBytes(n)`**: immediately tries to release n bytes and returns how much was released and how many objects were skipped because their lease had not expired or they were pinned. Returns an empty report if an eviction is already in progress.

During eviction `Evictor` takes objects one by one from the LRU end, skips pinned objects and those with unexpired leases first, then asks `EvictionPolicy::Decide` which replicas to release:

- **LRU**: release all replicas of the object.
- **Frequency**: uses a Count-Min Sketch (4 rows, 2^18 counters per row, counts halved periodically to adapt to changes in access patterns) to record read counts. Keys that have been read at least 4 times are deferred in the first pass and released only in a second pass if the first pass did not free enough.

### Disk tier (hot/cold tiering)

Once `disk_path` is set, a background thread writes one copy of every object to disk after its Put; when the in-memory replicas are evicted, the copy on disk remains. A key therefore has three states: memory only, one copy in memory and one on disk, disk only.

```
Put ──► in-memory replicas ──► ring queue ──► disk thread ──► bucket file (append-only)
            │ memory pressure, evicted
            ▼
       disk-only replica ──Get──► read back into memory (promotion), disk copy is kept
```

Memory is the hot end, disk the cold end; callers do not need to specify which tier an object goes into.

**Write path**

- **Put does no I/O**. Put only places the object into a fixed-size ring queue (65536 entries, allocated once when the disk tier is enabled); the disk thread writes the record. Put latency therefore includes no disk work, just one enqueue.
- **Reserve memory before enqueueing, lock-free**. Values waiting to be written must stay in memory, so their byte count is reserved with an atomic counter, capped at 25% of memory capacity. Objects exceeding the cap are not queued and are counted in `kvstore_offload_dropped_total`; they have no disk copy once evicted. This way Put never waits for a slow disk, and values waiting to be written cannot fill up memory; the cost is that when writes persistently outpace the disk, some objects have no disk copy.
- **Invalidation records also go to the disk thread**. When a key is overwritten or deleted, its old disk record must be invalidated, or the old value would come back after a restart. Invalidation is just rewriting 4 bytes of the magic number in the record header; it goes through the same queue as record writes and is ordered before the new record. Only when the queue is full does the calling thread write it synchronously.
- **Drain the queue on clean shutdown**. On `Store` destruction, the disk thread writes out all remaining records in the queue before exiting. If the process is killed forcibly, objects not yet written from the queue have no disk copy, and if they were already evicted from memory they are misses after restart.

**Read path**

- When reading a key that exists only on disk, the calling thread reads the record and verifies the CRC, allocates a replica in memory, copies the value in, and publishes it as an in-memory object; this step is called **promotion**. The disk copy is not deleted, so it does not need to be rewritten the next time the object is evicted.
- Reads after promotion are identical to ordinary reads. The value read matches the in-memory value; you never see half new and half old.

**Consistency**

- Each shard of the object table has a cold index (a mapping from key to disk location), sharing the shard's lock with its objects.
- When a key is overwritten or deleted, its cold entry is removed immediately. Before the new value reaches disk, the key exists only in memory; if it is evicted during that window, the read is a miss rather than the old value.
- If an object is overwritten or deleted while it is being written to disk, the disk thread notices after finishing the write that it is no longer the current object and invalidates the record it just wrote. An object that was merely evicted is unaffected and still gets its disk copy.

**Restart recovery**

- At startup all bucket files in the directory are scanned to rebuild the cold index. When there are multiple records for the same key, the later one wins: records pass through the same queue to disk in Put order, so file order is write order.
- Partially written records (the process crashed during a write) are truncated, and records marked invalid are skipped.
- Only data on disk survives; objects still in memory and not yet written to disk are lost.

**Disk space**

- Records are appended to bucket files and a bucket is sealed once full. The record format is `[20-byte header][value][key]`; the header contains the magic number, key and value lengths, CRC-32C, and replica count. Every record on disk carries a CRC regardless of `enable_checksum`, verified on read.
- When disk usage exceeds the high watermark (90% by default), the oldest whole buckets are evicted in write order until usage drops to the low watermark (80% by default). The bucket currently being written is never evicted.
- Space occupied by an invalidated record is reclaimed only when the whole bucket is evicted. With frequent invalidations and overwrites, the disk tier therefore holds less live data than `disk_used_bytes` suggests.
- The storage backend itself keeps no key index; it only reads and writes records by location and reclaims space by bucket. The key index lives in the object table. This is the same division of responsibility as Mooncake Store's bucket storage backend.

### Transfer engine

`TransferEngine` has only four operations: `Write`, `Read`, `WriteBatch`, `ReadBatch`, taking replica descriptors and lists of `Slice`s, so a value can be scattered across multiple memory regions. `LocalTransferEngine` copies within the process; when the total byte count of a batch reaches 8 MiB and multiple transfer threads are configured, the thread pool copies in parallel.

### Metrics

Metrics are registered with the registry at construction time; `/metrics` outputs Prometheus text format and the `metrics` field of `/api/stats` outputs the same content (JSON). They include: Put/Get counts and latency distributions (histograms), hits and misses, bytes read and written, Remove count, eviction count, numbers and bytes of objects scanned and evicted, checksum failures, counts of the various error types, the current object count, capacity and used bytes, and the server's total HTTP requests.

Disk tier metrics: `kvstore_offload_total` and `kvstore_offload_bytes_total` (objects written to disk and value bytes), `kvstore_offload_dropped_total` (objects not written to disk), `kvstore_offload_superseded_total` (records invalidated because they were overwritten before being written), `kvstore_offload_pending_objects` (objects waiting to be written), `kvstore_get_disk_hits_total` (number of read-backs from disk), `kvstore_disk_evicted_objects_total` and `kvstore_disk_evicted_bytes_total` (objects and bytes lost to bucket eviction), `kvstore_disk_errors_total` (read/write failures), and three gauges: `kvstore_disk_objects`, `kvstore_disk_used_bytes`, `kvstore_disk_capacity_bytes`.

## Configuration

### `kvstore_server` options

| Option | Default | Description |
|---|---|---|
| `--port N` | 8080 | HTTP port |
| `--capacity SIZE` | 1GiB | Total memory, divided evenly among segments |
| `--segments N` | 1 | Number of segments; each replica occupies one |
| `--zone-bytes SIZE` | 64MiB | Allocator zone size; a single object cannot exceed it |
| `--min-block SIZE` | 64 | Minimum allocation block; value sizes are rounded up to a power-of-two multiple of it |
| `--lease-ttl-ms N` | 0 | Lease granted by read operations; 0 means no leases |
| `--eviction-policy NAME` | lru | `lru` or `frequency` |
| `--placement NAME` | free-ratio-first | `random`, `free-ratio-first`, `local-first` |
| `--high-watermark R` | 0.9 | Occupancy ratio at which eviction starts |
| `--low-watermark R` | 0.8 | Occupancy ratio at which eviction stops |
| `--transfer-threads N` | 4 | Threads used for large batch copies; 1 means no thread pool |
| `--checksum` | off | Record CRC-32C on write, verify on read |
| `--no-huge-pages` | off | Do not request 2 MiB huge pages; falls back to ordinary pages when unavailable |
| `--disk-path DIR` | off | Directory for the disk tier, created if absent. When set, every object gets one background copy written to disk |
| `--disk-capacity SIZE` | 16GiB | Bytes available to the disk tier; buckets are evicted past the high watermark |
| `--bucket-bytes SIZE` | 64MiB | Size of one bucket file. Larger means fewer open files and coarser eviction |
| `--disk-high-watermark RATIO` | 0.9 | Disk-tier occupancy ratio at which eviction starts |
| `--disk-low-watermark RATIO` | 0.8 | Disk-tier occupancy ratio at which eviction stops |

`SIZE` can be a byte count or carry a `K`, `M`, `G`, `T` suffix (`KiB`, `MiB`, etc. also work), computed as powers of 2.

When used through C++, these options are fields of `kvstore::StoreOptions` with the same meaning. Two more fields exist only in `StoreOptions`: `table_shard_count` (object table shard count, default 1024, must be a nonzero power of 2) and `eviction_interval` (background check interval, default 100 ms).

**Checks at creation time**: `Store::Create` fails with a reason if capacity is 0, the low watermark is not below the high watermark, the shard count is 0, or a single segment's capacity is less than 16 bytes. The low watermark must be strictly below the high watermark, otherwise background eviction cannot tell when to stop. With `disk_path` set, disk capacity and bucket size must be greater than 0, disk watermarks must satisfy 0 < low < high ≤ 1, and the directory must be creatable or already be a directory; otherwise creation fails as well.

## HTTP API

| Method and path | Description |
|---|---|
| `GET /` | Console page |
| `GET /api/stats` | Configuration, usage, hit rate, and metrics |
| `GET /api/objects?prefix=&limit=` | Object list, sorted by key, at most 200 by default |
| `PUT /api/kv/<key>` | Write; the request body is the value |
| `GET /api/kv/<key>` | Read; the response body is the value |
| `DELETE /api/kv/<key>` | Delete |
| `POST /api/evict` | The request body is the number of bytes to release; returns the eviction result |
| `GET /metrics` | Prometheus text format |

Error codes: 404 for a missing key, 409 for a pinned object, 507 for insufficient memory, 400 for a bad argument or not enough segments, 413 for an object larger than a zone or a buffer that is too small, 500 for a checksum mismatch or a disk read/write failure.

Disk-tier fields in `/api/stats`: `disk_objects` (keys with a replica on disk), `disk_used_bytes`, `disk_capacity_bytes`, `disk_hits` (number of read-backs from disk), `disk_evicted_objects` (objects lost to bucket eviction), and `offload_pending` (objects waiting to be written). With the disk tier off, the first four are 0.

## C++ API

| Operation | Description |
|---|---|
| `Put(key, value, options)` | Overwrite an existing value |
| `BatchPut(requests)` | Write one by one; results returned in request order, one failure does not affect the rest |
| `Get(key)` | Return a copy of the value |
| `GetInto(key, buffer)` | Copy into the caller's buffer with no intermediate copy; returns `kBufferTooSmall` if the buffer is too small |
| `GetView(key)` | Return a view into the stored value, without copying |
| `BatchGet(requests)` | Batch read into each buffer |
| `Remove` / `RemoveByPrefix` / `RemoveAll` | Delete; pinned objects are not removed |
| `Touch(key)` | Refresh LRU position and lease without reading the value |
| `SetHardPin(key, pinned)` | Pin or unpin |
| `Query(key)` / `Read(replica, slices)` | The two halves of a read: query replica locations, then read from a specified replica |
| `List(prefix, limit)` | Object info list sorted by key; `ObjectInfo::in_memory` and `on_disk` say which tier the object is on |
| `Stats()` / `metrics()` | Statistics snapshot and metrics registry |
| `EvictBytes(bytes)` | Evict immediately |

The value cap is one zone's size (64 MiB by default) and also cannot exceed 4 GiB. An empty key returns `kInvalidArgument`. With the disk tier enabled, disk read/write failures return `kIoError`; such failures are neither ignored nor allowed to crash the process.

## Console

`GET /` returns a single-page console refreshed every two seconds:

- **Overview**: capacity, used memory, object count, hit rate, eviction count.
- **Disk tier**: used capacity, objects on disk, disk hits; shows "off" when disabled.
- **Operations table**: write, read, and delete by key.
- **Object table**: key, size, replica count, time alive, time since last access, whether pinned, and whether the object is in memory, on disk, or both.
- **Segment table**: per-segment capacity, used, largest available block, per-object size cap, and whether huge pages are used.
- **Configuration**: all currently effective parameters.

The pages are served directly by the server (`/`, `/app.js`, `/style.css`); no separate static file server is needed.

## Performance

### Method

`scripts/bench.sh` runs all scenarios in the tables below. For each scenario, all threads first write the working set, then run for 3 seconds with reads and writes split evenly and keys chosen uniformly at random within the working set:

```bash
scripts/bench.sh build 3
```

`kvstore_bench` can also be run on its own; add `--json` to output one line of JSON, and `scripts/bench_report.py` turns it into one row of the table. The disk-tier-related options are `--disk-path DIR` (enable the disk tier, writing under DIR), `--disk-capacity SIZE`, and `--cold-reads` (write every key to disk first, then clear memory and read each key once). For example:

```bash
./build/bin/kvstore_bench --threads 4 --value-size 1024 --keys 500000 --seconds 3 \
    --disk-path /tmp/kvstore-bench
```

**Test environment**: AMD EPYC 9754 (KVM virtual machine), GCC 12.3, `-O3`. The container has 64 logical CPUs but a cgroup limit of 16 CPUs, so thread counts were tested only up to 16. Storage is 1 GiB, the working set about 600 MB, everything hits, and no eviction or errors occurred. The disk tier writes to a temporary directory on the local machine. Default configuration: 1 segment, single replica, LRU, `free-ratio-first`. Latencies are p50 and p99 of a single operation; for batch scenarios they are the latency of each batch call.

### Results

| Scenario | Description |
|---|---|
| `value` | Four value sizes from 128 B to 256 KiB, 1 to 16 threads |
| `put-only` / `get-only` | Write only or read only |
| `batch` | 16 or 64 keys per `BatchPut` / `BatchGet` call |
| `checksum` | CRC-32C enabled |
| `replicas=2x` | Two replicas per object, two segments |
| `segments` | 4 segments |
| `frequency` | Frequency eviction policy |

| Scenario | Value | Threads | Total ops/s | put ops/s | put MB/s | put p50/p99 µs | get ops/s | get MB/s | get p50/p99 µs | Hit rate | Evictions | Errors |
|---|---|---:|---:|---:|---:|---|---:|---:|---|---:|---:|---:|
| value | 128 B | 1 | 485,065 | 242,737 | 30 | 1.9 / 2.9 | 242,328 | 30 | 1.4 / 2.2 | 100.0% | 0 | 0 |
| value | 128 B | 4 | 1,290,273 | 644,295 | 79 | 3.3 / 4.8 | 645,978 | 79 | 2.0 / 3.0 | 100.0% | 0 | 0 |
| value | 128 B | 8 | 2,186,949 | 1,093,060 | 133 | 4.1 / 6.0 | 1,093,889 | 134 | 2.3 / 3.4 | 100.0% | 0 | 0 |
| value | 128 B | 16 | 3,599,168 | 1,799,926 | 220 | 5.3 / 7.7 | 1,799,241 | 220 | 2.7 / 4.0 | 100.0% | 0 | 0 |
| value | 1 KiB | 1 | 444,855 | 222,707 | 218 | 2.1 / 3.0 | 222,148 | 217 | 1.6 / 2.3 | 100.0% | 0 | 0 |
| value | 1 KiB | 4 | 1,098,799 | 548,699 | 536 | 4.1 / 6.2 | 550,101 | 537 | 2.3 / 3.2 | 100.0% | 0 | 0 |
| value | 1 KiB | 8 | 2,081,781 | 1,040,668 | 1,016 | 4.4 / 6.4 | 1,041,114 | 1,017 | 2.4 / 3.5 | 100.0% | 0 | 0 |
| value | 1 KiB | 16 | 3,425,360 | 1,713,048 | 1,673 | 5.6 / 8.1 | 1,712,313 | 1,672 | 2.8 / 4.1 | 100.0% | 0 | 0 |
| value | 16 KiB | 1 | 300,725 | 150,615 | 2,353 | 3.2 / 4.3 | 150,111 | 2,346 | 2.6 / 3.5 | 100.0% | 0 | 0 |
| value | 16 KiB | 4 | 821,094 | 410,102 | 6,408 | 5.3 / 11.7 | 410,992 | 6,422 | 3.3 / 4.5 | 100.0% | 0 | 0 |
| value | 16 KiB | 8 | 1,567,898 | 783,776 | 12,246 | 5.7 / 12.4 | 784,122 | 12,252 | 3.5 / 4.7 | 100.0% | 0 | 0 |
| value | 16 KiB | 16 | 2,800,591 | 1,400,680 | 21,886 | 6.6 / 13.4 | 1,399,911 | 21,874 | 3.8 / 5.3 | 100.0% | 0 | 0 |
| value | 256 KiB | 1 | 42,190 | 21,134 | 5,284 | 29.1 / 41.5 | 21,056 | 5,264 | 17.2 / 28.4 | 100.0% | 0 | 0 |
| value | 256 KiB | 4 | 164,884 | 82,423 | 20,606 | 22.3 / 123.8 | 82,461 | 20,615 | 18.2 / 30.5 | 100.0% | 0 | 0 |
| value | 256 KiB | 8 | 307,314 | 153,971 | 38,493 | 24.6 / 132.8 | 153,342 | 38,336 | 19.6 / 37.2 | 100.0% | 0 | 0 |
| value | 256 KiB | 16 | 496,603 | 248,655 | 62,164 | 31.1 / 148.2 | 247,948 | 61,987 | 24.4 / 47.8 | 100.0% | 0 | 0 |
| put-only | 1 KiB | 16 | 2,276,280 | 2,276,280 | 2,223 | 6.5 / 9.4 | 0 | 0 | 0.0 / 0.0 | 0.0% | 0 | 0 |
| get-only | 1 KiB | 16 | 5,894,544 | 0 | 0 | 0.0 / 0.0 | 5,894,544 | 5,756 | 2.3 / 3.3 | 100.0% | 0 | 0 |
| batch=16 | 1 KiB | 16 | 3,648,301 | 1,826,177 | 1,783 | 91.2 / 111.1 | 1,822,124 | 1,779 | 45.5 / 58.4 | 100.0% | 0 | 0 |
| batch=64 | 1 KiB | 16 | 3,705,152 | 1,862,101 | 1,818 | 357.6 / 420.2 | 1,843,051 | 1,800 | 182.7 / 204.6 | 100.0% | 0 | 0 |
| checksum | 16 KiB | 16 | 2,174,121 | 1,087,403 | 16,991 | 8.0 / 15.1 | 1,086,718 | 16,980 | 5.6 / 7.1 | 100.0% | 0 | 0 |
| replicas=2x | 1 KiB | 16 | 3,096,171 | 1,548,358 | 1,512 | 6.7 / 10.7 | 1,547,813 | 1,512 | 2.7 / 3.9 | 100.0% | 0 | 0 |
| segments | 1 KiB | 16 | 3,288,730 | 1,644,681 | 1,606 | 6.0 / 8.9 | 1,644,049 | 1,606 | 2.8 / 4.1 | 100.0% | 0 | 0 |
| frequency | 1 KiB | 16 | 3,215,927 | 1,608,212 | 1,570 | 5.6 / 8.1 | 1,607,715 | 1,570 | 3.5 / 5.0 | 100.0% | 0 | 0 |

Disk tier (same parameters as the 1 KiB `value` rows above, plus `--disk-path` to enable the disk tier):

| Scenario | Value | Threads | Total ops/s | put p50/p99 µs | get p50/p99 µs | Hit rate | Written to disk | Not written to disk | Disk reads | Disk evictions | Errors |
|---|---|---:|---:|---|---|---:|---:|---:|---:|---:|---:|
| disk | 1 KiB | 1 | 331,908 | 3.2 / 12.3 | 1.6 / 2.4 | 100.0% | 371,858 | 64,501 | 0 | 0 | 0 |
| disk | 1 KiB | 4 | 972,784 | 4.6 / 15.6 | 2.1 / 3.1 | 100.0% | 337,571 | 961,165 | 0 | 0 | 0 |
| disk | 1 KiB | 16 | 2,384,357 | 7.6 / 34.9 | 2.6 / 3.9 | 100.0% | 257,911 | 2,997,616 | 0 | 0 | 0 |
| cold-read | 1 KiB | 1 | 410,217 | 0.0 / 0.0 | 2.3 / 3.8 | 100.0% | 0 | 0 | 400,000 | 0 | 0 |
| cold-read | 1 KiB | 4 | 695,428 | 0.0 / 0.0 | 5.2 / 9.6 | 100.0% | 0 | 0 | 400,000 | 0 | 0 |
| cold-read | 1 KiB | 16 | 2,002,715 | 0.0 / 0.0 | 7.2 / 14.5 | 100.0% | 0 | 0 | 400,000 | 0 | 0 |

In the `disk` scenario every object gets one background copy written to disk. "Written to disk" is the number of records finished during the measurement, and "not written to disk" is the number of puts that were not queued; see "Disk tier overhead" below. The `cold-read` scenario first writes 400,000 keys one by one to disk and clears memory, then reads each key once, so all 400,000 reads are served from disk; rather than running for 3 seconds, it stops when the reads are done.

### Interpretation

- **Throughput scales with thread count**: with 1 KiB values, from 440,000 ops/s on a single thread to 3,430,000 ops/s on 16 threads, with p99 latency staying under 8.1 µs.
- **Reads are cheaper than writes**: read-only reaches 5,890,000 ops/s on 16 threads, about 2.6× the write-only figure (2,280,000). A read is a table lookup plus one copy; a write also allocates memory, copies the value into replicas, and publishes new metadata.
- **Large values are memory-bandwidth bound**: with 256 KiB values at 16 threads, reads plus writes total about 124 GB/s, and total throughput improves only about 60% from 8 to 16 threads.
- **Batching gives limited gains**: 16 keys per call yields about 6% higher total throughput than individual operations, 64 keys about 8%, and per-operation latency amortized is close to a single operation. The overhead of a single operation is already small; batching only saves call-level overhead.
- **Checksums have a cost**: with CRC-32C enabled, throughput for 16 KiB values is about 22% lower than without it, because every write and read recomputes the checksum over the entire value.
- **Replicas have a cost, more segments do not**: with two replicas each value is allocated twice and copied twice, and total throughput drops about 10%; 4 segments differ from the default single segment by about 4%, within the noise range given below.
- **Frequency policy is close to LRU**: the frequency policy adds one Count-Min Sketch update on the read path, and total throughput is about 6% lower.

Noise level: with the disk tier added, the full matrix was run twice in a row on the same machine; the median throughput difference across scenarios was 1.4%, 90% of scenarios were within 4.3%, and the maximum was 9.6% (256 KiB, 4 threads). The table above uses the first run; differences between configurations should be read with this magnitude as the noise floor. Runs separated by a longer interval differ more: an earlier measurement gave 4,040,000 ops/s for 1 KiB at 16 threads, 18% higher than this one, even though the Put path changes between the two measurements were only a few conditions that never held with the disk tier off.

### Disk tier overhead

`disk` compared with the 1 KiB `value` rows:

| Threads | Disk tier off ops/s | Disk tier on ops/s | Total throughput change | put p50 / p99 µs (off → on) | get p50 / p99 µs (off → on) | Records written per second by the disk thread | Puts without a disk copy |
|---:|---:|---:|---:|---|---|---:|---:|
| 1 | 444,855 | 331,908 | −25% | 2.1 / 3.0 → 3.2 / 12.3 | 1.6 / 2.3 → 1.6 / 2.4 | 124,000 | 15% |
| 4 | 1,098,799 | 972,784 | −12% | 4.1 / 6.2 → 4.6 / 15.6 | 2.3 / 3.2 → 2.1 / 3.1 | 113,000 | 74% |
| 16 | 3,425,360 | 2,384,357 | −30% | 5.6 / 8.1 → 7.6 / 34.9 | 2.8 / 4.1 → 2.6 / 3.9 | 86,000 | 92% |

- **Put does not wait for disk, and read latency is unaffected.** Tracing a run with the disk tier enabled (400,000 puts) with `strace` shows all `pwrite` calls for writes coming from the disk thread, none from client threads. Read p50 and p99 differ from the disk-tier-off case by less than 0.3 µs.
- **The cost is on Put.** Put p50 rises by about 1 to 2 µs, from enqueueing and reserving memory for values waiting to be written. p99 rises to 12 to 35 µs; that overhead has not been broken down further into specific causes.
- **The disk thread is the bottleneck and drops when it cannot keep up.** On this machine the disk thread writes 86,000 to 124,000 records per second, about 1 KiB each; each record takes three writes (header, value, key) plus CRC computation. Puts run 1.8 to 20 times faster, and the excess puts have no disk copy: about 15% with one thread, about 92% with 16. Such objects cannot be read back after eviction. If write speed persistently exceeds the disk, reduce put concurrency or accept that only some objects have a disk copy.
- **Reading back from disk.** In the `cold-read` scenario, one thread reads back 410,000 objects per second with p50 of 2.3 µs and p99 of 3.8 µs; 16 threads reach 2,000,000 per second with p50 of 7.2 µs. One read-back consists of one `pread`, CRC verification, allocating a replica in memory, and one copy.
- **These numbers do not represent a physical disk.** Records are read back soon after being written, so the data sits in the OS page cache and disk seek time was never measured. Writing does not call `fsync`, so what is written is the page cache.
- **Allocator overhead on multithreaded read-back.** Objects read back are all newly inserted, so the heap grows. Tracing a two-thread `cold-read` run (400,000 keys) with `strace`, one thread called `mprotect` 22,569 times during the read phase and the other not once: glibc grows non-main-thread arenas page by page, and each growth calls `mprotect`, which holds the process-wide mmap lock exclusively. That is why read-back throughput with 2 threads (390,000 ops/s) is close to 1 thread (410,000), and only rises again with more threads. This is glibc behavior when the heap keeps growing and is unrelated to the disk tier; in the mixed read/write scenarios in the table above, objects are repeatedly overwritten, the heap does not grow, and this does not occur.

### Impact of the zoned allocator

Write-only, 1 KiB values, 500,000 keys, one 1 GiB segment; Put throughput before and after introducing zones and thread affinity:

| Threads | Put ops/s before | Put ops/s after |
|---:|---:|---:|
| 1 | 426,000 | 411,000 |
| 4 | — | 928,000 |
| 8 | 630,000 | 1,794,000 |
| 16 | — | 2,276,000 |

Before the change the whole segment had a single allocator lock and all threads' writes queued on it, so throughput improved only about 50% from 1 thread to 8 threads. After the change each thread has its own starting zone, reaching 4.4× the single-thread figure at 8 threads.

The "after" numbers come from the final code: 1, 4, and 8 threads each ran 3 times with the median taken, and 16 threads comes from the `put-only` row above. The "before" numbers are single measurements made with the same parameters during development, before Put statistics were separated out, so they only illustrate the trend. One thread is slightly slower than before because each allocation adds a zone lookup.

## Extending to a distributed system

When extending kvstore to multiple machines, every layer has a well-defined replacement point:

1. **`Segment`**: each node's segments register into a global directory, `SegmentRegistry` reads the segments of all nodes from the directory, and `SegmentState::host_id` is filled with a real machine identifier. Placement, allocation, and query code above are unchanged.
2. **`TransferEngine`**: implement `Write`, `Read`, and the batch operations with RDMA or TCP; `segment_id` in `ReplicaDescriptor` is used to look up the peer's address, and `offset` is the peer's offset. `Query` and `Read` are already separated, so the client can do `Read` itself without going through the server.
3. **`ObjectTable`**: shard by key across nodes, or hand it to a metadata service. The interface operations are lookup, insert, delete by key, and prefix listing.
4. **`Evictor`**: each node runs the same logic against its own segments. When releasing a replica on a remote node, send a release request to that node via `ReplicaDescriptor`.
5. **`Store`**: the external interface is unchanged. The semantics of `PutOptions::replica_count` are already "how many distinct segments to write to".
6. **`StorageBackend`**: the interface is append a record, read by location, invalidate a record, and reclaim by capacity, with bucket files in a local directory. Moving bucket files to a shared filesystem, a remote node, or object storage leaves the cold index, disk thread, and promotion logic above unchanged.

## Tests and code style

```bash
./build/bin/kvstore_tests
```

66 unit tests covering the allocator (rounding, splitting, coalescing, zone isolation, multithreading), the three placement policies, the object table, lease and eviction ordering, pinning, checksums, batch ordering, multithreaded reads and writes, the HTTP server, the disk backend (record format, whole-bucket eviction, restart recovery, corruption detection), and hot/cold tiering (read-back from disk after eviction, no stale value after overwrite or delete, disk full, restart recovery, concurrent read/write consistency, draining the queue on shutdown). Tests always wait for state changes with polling under a timeout; there are no fixed-duration sleeps.

Code is checked with `.clang-format` (based on the Google style) and `.clang-tidy`, and compiled with `-Wall -Wextra -Wpedantic -Wshadow`. Comments in `.clang-tidy` explain which checks are disabled and why.

## Known limitations

- A single object cannot exceed one zone (64 MiB by default). Larger objects require raising `--zone-bytes`, and the larger the zone, the more often threads contend for the same lock.
- In-memory data is not durable: there is no write-ahead log and no `fsync`. On a clean shutdown, objects waiting in the queue to be written are flushed; on a forced kill they have no disk copy yet, and if they were already evicted from memory they are misses after restart.
- The disk tier does not guarantee a disk copy for every object. An object is not written to disk — and only counted in `kvstore_offload_dropped_total` — when puts outpace the disk thread, when bytes waiting to be written exceed 25% of memory capacity, or when the queue already holds 65536 entries.
- Invalidating a record does not reclaim its space; that happens only when the whole bucket is evicted. The disk tier evicts by bucket regardless of key hotness: when the disk fills up, even data read later in the oldest bucket is lost.
- The bucket currently being written is never evicted, so disk usage can exceed `disk_capacity` by at most one bucket (64 MiB by default). The number of open file descriptors is roughly disk capacity divided by bucket size, 256 by default.
- Invalidation marks are written asynchronously by the disk thread. If the process crashes before the mark is written, an old value that was already overwritten or deleted may be read back after restart. Only keys not yet processed in the queue at crash time are affected; a clean shutdown drains the queue first.
- `Touch` and `SetHardPin` only apply to objects in memory and return false for keys that exist only on disk.
- There is no write queueing when memory is low: Put performs one synchronous eviction and retries, and returns `kNoMemory` if nothing can be released.
- There is no encryption or access control; the HTTP server should be used only on a trusted network.
- Console and benchmark results depend on the machine and configuration; the numbers above were measured under a 16-CPU limit. The console's disk-tier display has only been checked against the fields returned by `/api/stats`, not verified in a browser.
