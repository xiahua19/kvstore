#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "kvstore/store.h"
#include "test_util.h"

namespace {

using kvstore::ErrorCode;
using kvstore::Expected;
using kvstore::Store;
using kvstore::StoreOptions;

std::string Value(char fill, size_t size) {
    return std::string(size, fill);
}

std::unique_ptr<Store> MakeStore(StoreOptions options) {
    options.huge_pages = false;
    Expected<std::unique_ptr<Store>, std::string> store =
        Store::Create(options);
    KV_EXPECT(store);
    if (!store) {
        return nullptr;
    }
    return std::move(store).value();
}

// Polls until `condition` holds or the deadline passes.
template <typename Condition>
bool WaitFor(Condition&& condition, std::chrono::milliseconds timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (condition()) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return condition();
}

KVTEST(StoreRejectsBadOptions) {
    StoreOptions options;
    options.capacity = 0;
    KV_EXPECT(!Store::Create(options));
    options.capacity = 1 << 20;
    options.eviction_low_watermark = 0.95;
    KV_EXPECT(!Store::Create(options));
    options.eviction_low_watermark = 0.8;
    options.table_shard_count = 0;
    KV_EXPECT(!Store::Create(options));
}

KVTEST(StoreRoundTripsAValueThroughEveryReadPath) {
    std::unique_ptr<Store> store = MakeStore(StoreOptions{});
    const std::string value = Value('v', 100000);
    KV_EXPECT(store->Put("key", value));

    Expected<std::string, ErrorCode> copy = store->Get("key");
    KV_EXPECT(copy);
    KV_EXPECT_EQ(*copy, value);

    std::string buffer(100000, '\0');
    Expected<size_t, ErrorCode> into = store->GetInto(
        "key", std::span<uint8_t>(reinterpret_cast<uint8_t*>(buffer.data()),
                                  buffer.size()));
    KV_EXPECT(into);
    KV_EXPECT_EQ(*into, value.size());
    KV_EXPECT_EQ(buffer, value);

    Expected<kvstore::ObjectView, ErrorCode> view = store->GetView("key");
    KV_EXPECT(view);
    KV_EXPECT_EQ(view->size, value.size());
    KV_EXPECT_EQ(std::string_view(static_cast<const char*>(view->value.data),
                                  view->value.size),
                 std::string_view(value));
    KV_EXPECT(view->keep_alive != nullptr);

    Expected<kvstore::QueryResult, ErrorCode> query = store->Query("key");
    KV_EXPECT(query);
    KV_EXPECT_EQ(query->replicas.size(), size_t{1});
    std::string remote(100000, '\0');
    std::array<kvstore::MutableSlice, 1> slices{kvstore::MutableSlice(
        reinterpret_cast<uint8_t*>(remote.data()), remote.size())};
    KV_EXPECT_EQ(*store->Read(query->replicas[0], slices), value.size());
    KV_EXPECT_EQ(remote, value);

    const kvstore::StoreStats stats = store->Stats();
    KV_EXPECT_EQ(stats.objects, size_t{1});
    KV_EXPECT_EQ(stats.hits, uint64_t{4});
    KV_EXPECT_EQ(stats.misses, uint64_t{0});
    KV_EXPECT_EQ(stats.logical_bytes, value.size());
    KV_EXPECT_EQ(stats.used_bytes, size_t{131072});
}

KVTEST(StoreGetViewStaysValidAfterAnOverwrite) {
    std::unique_ptr<Store> store = MakeStore(StoreOptions{});
    KV_EXPECT(store->Put("key", Value('a', 4096)));
    Expected<kvstore::ObjectView, ErrorCode> view = store->GetView("key");
    KV_EXPECT(view);
    KV_EXPECT(store->Put("key", Value('b', 4096)));
    KV_EXPECT_EQ(*store->Get("key"), Value('b', 4096));
    const std::string_view before(static_cast<const char*>(view->value.data),
                                  view->value.size);
    KV_EXPECT_EQ(before, std::string_view(Value('a', 4096)));
}

KVTEST(StoreReportsAMissingKey) {
    std::unique_ptr<Store> store = MakeStore(StoreOptions{});
    KV_EXPECT_ERR(store->Get("missing"), ErrorCode::kKeyNotFound);
    KV_EXPECT_ERR(store->Remove("missing"), ErrorCode::kKeyNotFound);
    KV_EXPECT(!store->Touch("missing"));
    KV_EXPECT(!store->SetHardPin("missing", true));
    const kvstore::StoreStats stats = store->Stats();
    KV_EXPECT_EQ(stats.misses, uint64_t{1});
    KV_EXPECT_EQ(stats.hit_rate, 0.0);
}

KVTEST(StoreRejectsABadKeyOrValueSize) {
    std::unique_ptr<Store> store = MakeStore(StoreOptions{});
    KV_EXPECT_ERR(store->Put("", "x"), ErrorCode::kInvalidArgument);
    KV_EXPECT_ERR(store->Put("big", Value('x', (1u << 30) + 1)),
                  ErrorCode::kObjectTooLarge);
    KV_EXPECT(store->Put("fits", Value('x', 1 << 20)));
    std::string small(10, '\0');
    KV_EXPECT_ERR(
        store->GetInto(
            "fits", std::span<uint8_t>(reinterpret_cast<uint8_t*>(small.data()),
                                       small.size())),
        ErrorCode::kBufferTooSmall);
}

// A zone is the largest block a segment can hand out, so the limit on the
// size of an object is the zone size, not the capacity.
KVTEST(StoreRejectsObjectsLargerThanAZone) {
    StoreOptions options;
    options.capacity = size_t{8} << 20;
    options.zone_bytes = size_t{1} << 20;
    std::unique_ptr<Store> store = MakeStore(options);
    KV_EXPECT_EQ(store->Stats().segments[0].max_object_size, size_t{1} << 20);
    KV_EXPECT_ERR(store->Put("too-big", Value('x', (size_t{1} << 20) + 1)),
                  ErrorCode::kObjectTooLarge);
    KV_EXPECT(store->Put("fits", Value('x', 1 << 20)));
    KV_EXPECT_EQ(store->Stats().segments[0].used, size_t{1} << 20);
}

KVTEST(StoreOverwriteFreesTheOldValue) {
    std::unique_ptr<Store> store = MakeStore(StoreOptions{});
    KV_EXPECT(store->Put("key", Value('a', 1 << 20)));
    const size_t used = store->Stats().used_bytes;
    KV_EXPECT_EQ(used, size_t{1} << 20);
    KV_EXPECT(store->Put("key", Value('b', 1 << 20)));
    KV_EXPECT_EQ(store->Stats().used_bytes, used);
    KV_EXPECT_EQ(*store->Get("key"), Value('b', 1 << 20));
    KV_EXPECT_EQ(store->Stats().objects, size_t{1});
    KV_EXPECT(store->Remove("key"));
    KV_EXPECT_EQ(store->Stats().used_bytes, size_t{0});
}

KVTEST(StoreHandlesBatchesInRequestOrder) {
    std::unique_ptr<Store> store = MakeStore(StoreOptions{});
    const std::string a = Value('a', 100);
    const std::string b = Value('b', 200);
    const kvstore::Slice a_slice(a.data(), a.size());
    const kvstore::Slice b_slice(b.data(), b.size());
    const std::array<kvstore::PutRequest, 3> puts{{
        kvstore::PutRequest{
            "a", std::span<const kvstore::Slice>(&a_slice, 1), {}},
        kvstore::PutRequest{
            "", std::span<const kvstore::Slice>(&b_slice, 1), {}},
        kvstore::PutRequest{
            "b", std::span<const kvstore::Slice>(&b_slice, 1), {}},
    }};
    const std::vector<Expected<void, ErrorCode>> written =
        store->BatchPut(puts);
    KV_EXPECT(written[0]);
    KV_EXPECT(!written[1]);
    KV_EXPECT(written[2]);

    std::string out_a(100, '\0');
    std::string out_b(200, '\0');
    std::array<kvstore::GetRequest, 2> gets{{
        kvstore::GetRequest{
            "b", std::span<uint8_t>(reinterpret_cast<uint8_t*>(out_b.data()),
                                    out_b.size())},
        kvstore::GetRequest{
            "a", std::span<uint8_t>(reinterpret_cast<uint8_t*>(out_a.data()),
                                    out_a.size())},
    }};
    const std::vector<Expected<size_t, ErrorCode>> read = store->BatchGet(gets);
    KV_EXPECT(read[0]);
    KV_EXPECT(read[1]);
    KV_EXPECT_EQ(out_a, a);
    KV_EXPECT_EQ(out_b, b);
}

KVTEST(StorePutsEachReplicaInItsOwnSegment) {
    StoreOptions options;
    options.capacity = size_t{4} << 20;
    options.segment_count = 4;
    std::unique_ptr<Store> store = MakeStore(options);
    kvstore::PutOptions put;
    put.replica_count = 3;
    KV_EXPECT(store->Put("key", Value('r', 3000), put));

    Expected<kvstore::QueryResult, ErrorCode> query = store->Query("key");
    KV_EXPECT(query);
    KV_EXPECT_EQ(query->replicas.size(), size_t{3});
    std::vector<bool> segments(4, false);
    for (const kvstore::Replica& replica : query->replicas) {
        segments[replica.descriptor.segment_id] = true;
        // The descriptor carries the value's size; the allocator rounds
        // what it carves out to a power of two.
        KV_EXPECT_EQ(replica.descriptor.size, uint32_t{3000});
    }
    KV_EXPECT_EQ(segments[0] + segments[1] + segments[2] + segments[3], 3);
    KV_EXPECT_EQ(store->Stats().used_bytes, size_t{3} * 4096);

    kvstore::PutOptions too_many;
    too_many.replica_count = 5;
    KV_EXPECT_ERR(store->Put("other", Value('r', 10), too_many),
                  ErrorCode::kNotEnoughSegments);
}

KVTEST(StoreDetectsACorruptedValue) {
    StoreOptions options;
    options.enable_checksum = true;
    std::unique_ptr<Store> store = MakeStore(options);
    KV_EXPECT(store->Put("key", Value('c', 5000)));
    KV_EXPECT_EQ(*store->Get("key"), Value('c', 5000));

    // Flip one byte of the replica in place, as a bit flip in memory would.
    const kvstore::Replica replica = store->Query("key")->replicas[0];
    uint8_t* byte =
        store->segments().Get(replica.descriptor.segment_id)->base() +
        replica.descriptor.offset + 2500;
    *byte ^= 0xff;
    KV_EXPECT_ERR(store->Get("key"), ErrorCode::kChecksumMismatch);
    KV_EXPECT_EQ(store->Stats().objects, size_t{1});
}

KVTEST(StoreEvictsTheLeastRecentlyUsedObjectUnderPressure) {
    StoreOptions options;
    options.capacity = 1 << 20;
    // One shard, so that eviction order is the global read order.
    options.table_shard_count = 1;
    options.eviction_interval = std::chrono::milliseconds(10);
    std::unique_ptr<Store> store = MakeStore(options);
    // 16 objects of 64 KiB fill the store; the eviction thread frees down
    // to the low watermark, so the oldest ones make room for the newest.
    for (int i = 0; i < 16; ++i) {
        KV_EXPECT(store->Put("key" + std::to_string(i), Value('0' + i, 60000)));
    }
    KV_EXPECT(
        WaitFor([&] { return store->Stats().used_bytes <= size_t{900000}; },
                std::chrono::seconds(5)));
    const kvstore::StoreStats stats = store->Stats();
    KV_EXPECT(stats.evicted_objects > 0);
    KV_EXPECT(stats.objects < 16);

    // The newest object is there, the oldest is gone.
    KV_EXPECT_EQ(*store->Get("key15"), Value('0' + 15, 60000));
    KV_EXPECT(!store->Get("key0"));
    KV_EXPECT_EQ(store->Stats().evicted_objects, stats.evicted_objects);

    // Every surviving object still reads back intact.
    for (const kvstore::ObjectInfo& info : store->List("", 1000)) {
        Expected<std::string, ErrorCode> value = store->Get(info.key);
        KV_EXPECT(value);
        if (value) {
            KV_EXPECT_EQ(value->size(), size_t{60000});
        }
    }
}

KVTEST(StoreEvictionHonoursReadOrder) {
    StoreOptions options;
    options.capacity = 1 << 20;
    // One shard, so that eviction order is the global read order.
    options.table_shard_count = 1;
    std::unique_ptr<Store> store = MakeStore(options);
    for (int i = 0; i < 8; ++i) {
        KV_EXPECT(store->Put("key" + std::to_string(i), Value('a', 1 << 16)));
    }
    // Reading key1 makes key0 the least recently used object.
    KV_EXPECT(store->Touch("key1"));
    const kvstore::EvictionReport report = store->EvictBytes(2 << 16);
    KV_EXPECT_EQ(report.evicted_objects, size_t{2});
    KV_EXPECT_EQ(report.freed_bytes, size_t{2} << 16);
    KV_EXPECT(!store->Get("key0"));
    KV_EXPECT(!store->Get("key2"));
    KV_EXPECT(store->Touch("key1"));
}

KVTEST(StoreNeverEvictsAPinnedObject) {
    StoreOptions options;
    options.capacity = 1 << 20;
    std::unique_ptr<Store> store = MakeStore(options);
    kvstore::PutOptions pinned;
    pinned.hard_pin = true;
    KV_EXPECT(store->Put("pinned", Value('p', 1 << 16), pinned));
    for (int i = 0; i < 7; ++i) {
        KV_EXPECT(store->Put("key" + std::to_string(i), Value('k', 1 << 16)));
    }
    KV_EXPECT_EQ(store->EvictBytes(1 << 20).evicted_objects, size_t{7});
    KV_EXPECT_EQ(*store->Get("pinned"), Value('p', 1 << 16));
    KV_EXPECT_EQ(store->Stats().objects, size_t{1});

    KV_EXPECT_ERR(store->Remove("pinned"), ErrorCode::kObjectPinned);
    KV_EXPECT(store->SetHardPin("pinned", false));
    KV_EXPECT(store->Remove("pinned"));
}

KVTEST(StoreALeaseProtectsAnObjectUntilItRunsOut) {
    StoreOptions options;
    options.capacity = 1 << 20;
    options.lease_ttl_ms = 150;
    std::unique_ptr<Store> store = MakeStore(options);
    KV_EXPECT(store->Put("leased", Value('l', 1 << 16)));
    KV_EXPECT(store->Put("other", Value('o', 1 << 16)));

    // A put leases its object too, so right after writing nothing can go.
    const kvstore::EvictionReport fresh = store->EvictBytes(1 << 20);
    KV_EXPECT_EQ(fresh.skipped_leased, size_t{2});
    KV_EXPECT_EQ(fresh.evicted_objects, size_t{0});

    // Once both leases have run out, a read renews only what it read.
    const int64_t put_deadline = store->List("leased", 1)[0].lease_deadline_ns;
    KV_EXPECT(WaitFor([&] { return kvstore::NowNs() > put_deadline; },
                      std::chrono::seconds(5)));
    KV_EXPECT(store->Touch("leased"));
    const kvstore::EvictionReport first = store->EvictBytes(1 << 20);
    KV_EXPECT_EQ(first.skipped_leased, size_t{1});
    KV_EXPECT_EQ(first.evicted_objects, size_t{1});
    KV_EXPECT(!store->Get("other"));
    KV_EXPECT(store->Touch("leased"));

    const int64_t deadline = store->List("leased", 1)[0].lease_deadline_ns;
    KV_EXPECT(WaitFor([&] { return kvstore::NowNs() > deadline; },
                      std::chrono::seconds(5)));
    const kvstore::EvictionReport second = store->EvictBytes(1 << 20);
    KV_EXPECT_EQ(second.evicted_objects, size_t{1});
    KV_EXPECT_EQ(store->Stats().objects, size_t{0});
}

KVTEST(StoreRemovesByPrefix) {
    std::unique_ptr<Store> store = MakeStore(StoreOptions{});
    for (const char* key : {"a/1", "a/2", "b/1", "a/3"}) {
        KV_EXPECT(store->Put(key, key));
    }
    KV_EXPECT_EQ(store->RemoveByPrefix("a/"), size_t{3});
    KV_EXPECT_EQ(store->Stats().objects, size_t{1});
    KV_EXPECT_EQ(*store->Get("b/1"), std::string("b/1"));
    KV_EXPECT_EQ(store->RemoveAll(), size_t{1});
}

KVTEST(StoreListsObjectsInKeyOrder) {
    std::unique_ptr<Store> store = MakeStore(StoreOptions{});
    for (const char* key : {"x", "n2", "n1", "m"}) {
        KV_EXPECT(store->Put(key, key));
    }
    const std::vector<kvstore::ObjectInfo> all = store->List("", 1000);
    KV_EXPECT_EQ(all.size(), size_t{4});
    KV_EXPECT_EQ(all[0].key, std::string("m"));
    KV_EXPECT_EQ(all[1].key, std::string("n1"));
    KV_EXPECT_EQ(all[2].key, std::string("n2"));
    KV_EXPECT_EQ(all[3].key, std::string("x"));
    KV_EXPECT_EQ(all[0].size, size_t{1});
    KV_EXPECT_EQ(store->List("n", 1000).size(), size_t{2});
    KV_EXPECT_EQ(store->List("", 2).size(), size_t{2});
}

KVTEST(StoreServesManyThreadsAtOnce) {
    StoreOptions options;
    options.capacity = size_t{64} << 20;
    options.enable_checksum = true;
    std::unique_ptr<Store> store = MakeStore(options);
    constexpr int kThreads = 8;
    constexpr int kKeysPerThread = 300;
    std::atomic<int> mismatches{0};
    std::vector<std::thread> threads;
    for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back([&, t] {
            const std::string prefix = "t" + std::to_string(t) + "/";
            for (int i = 0; i < kKeysPerThread; ++i) {
                const std::string key = prefix + std::to_string(i);
                const std::string value =
                    Value(static_cast<char>('a' + t), 1000 + i);
                if (!store->Put(key, value)) {
                    mismatches.fetch_add(1);
                }
            }
            for (int round = 0; round < 3; ++round) {
                for (int i = 0; i < kKeysPerThread; ++i) {
                    const std::string key = prefix + std::to_string(i);
                    const std::string value =
                        Value(static_cast<char>('a' + t), 1000 + i);
                    Expected<std::string, ErrorCode> got = store->Get(key);
                    if (!got || *got != value) {
                        mismatches.fetch_add(1);
                    }
                }
            }
        });
    }
    for (std::thread& thread : threads) {
        thread.join();
    }
    KV_EXPECT_EQ(mismatches.load(), 0);
    KV_EXPECT_EQ(store->Stats().objects, size_t{kThreads} * kKeysPerThread);
    KV_EXPECT(store->Stats().evicted_objects == 0);
}

KVTEST(StoreExposesItsMetrics) {
    std::unique_ptr<Store> store = MakeStore(StoreOptions{});
    KV_EXPECT(store->Put("key", "value"));
    KV_EXPECT(store->Get("key"));
    KV_EXPECT(!store->Get("gone"));
    // Gauges are refreshed by Stats().
    store->Stats();
    const std::string text = store->metrics().registry.ToPrometheus();
    KV_EXPECT(text.find("kvstore_put_total 1\n") != std::string::npos);
    KV_EXPECT(text.find("kvstore_get_hits_total 1\n") != std::string::npos);
    KV_EXPECT(text.find("kvstore_get_misses_total 1\n") != std::string::npos);
    KV_EXPECT(text.find("kvstore_objects 1\n") != std::string::npos);
    KV_EXPECT(text.find("kvstore_put_seconds_bucket") != std::string::npos);
    KV_EXPECT(!store->metrics().registry.ToJson().empty());
}

}  // namespace
