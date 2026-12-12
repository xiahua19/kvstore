#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <fstream>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "kvstore/object_table.h"
#include "kvstore/storage_backend.h"
#include "kvstore/store.h"
#include "test_util.h"

namespace {

using kvstore::ErrorCode;
using kvstore::Expected;
using kvstore::Store;
using kvstore::StoreOptions;

constexpr std::chrono::milliseconds kDiskTimeout{10000};

std::string Value(char fill, size_t size) {
    std::string value(size, fill);
    return value;
}

StoreOptions DiskOptions(const std::string& path) {
    StoreOptions options;
    options.capacity = size_t{1} << 20;
    options.disk_path = path;
    options.disk_capacity = size_t{1} << 20;
    options.disk_bucket_bytes = size_t{256} << 10;
    return options;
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

// Waits until `keys` of the store have a copy on disk.
bool WaitForDiskCopies(const Store& store, size_t keys) {
    return WaitFor([&] { return store.Stats().disk_objects >= keys; },
                   kDiskTimeout);
}

// Waits until `count` objects have been written to disk. Unlike the number
// of keys on disk it does not fall when the disk tier evicts.
bool WaitForOffloads(const Store& store, size_t count) {
    return WaitFor([&] { return store.metrics().offloads.value() >= count; },
                   kDiskTimeout);
}

// Drops every object from memory that may be dropped.
void EvictMemory(Store& store) {
    store.EvictBytes(size_t{1} << 40);
}

KVTEST(DiskTierKeepsWhatMemoryEvicts) {
    kvtest::TempDir dir("tiering-keep");
    std::unique_ptr<Store> store = MakeStore(DiskOptions(dir.path()));
    KV_EXPECT(store->Put("a", Value('a', 1000)));
    KV_EXPECT(store->Put("b", Value('b', 1000)));
    KV_EXPECT(store->Put("c", Value('c', 1000)));
    KV_EXPECT(WaitForDiskCopies(*store, 3));
    KV_EXPECT_EQ(store->Stats().disk_used_bytes, size_t{3 * (20 + 1000 + 1)});
    // Nothing is on the disk tier until the background copy is written, and
    // the object stays in memory after it.
    KV_EXPECT_EQ(store->Stats().objects, size_t{3});

    EvictMemory(*store);
    KV_EXPECT(WaitFor([&] { return store->Stats().objects == 0; },
                      std::chrono::seconds{1}));
    KV_EXPECT_EQ(store->Stats().disk_objects, size_t{3});
    const std::vector<kvstore::ObjectInfo> cold = store->List("", 10);
    KV_EXPECT_EQ(cold.size(), size_t{3});
    for (const kvstore::ObjectInfo& info : cold) {
        KV_EXPECT(!info.in_memory);
        KV_EXPECT(info.on_disk);
        KV_EXPECT_EQ(info.size, size_t{1000});
    }

    // A read of a key that is only on disk brings it back into memory and
    // counts as a hit; the disk copy stays for the next eviction.
    Expected<std::string, ErrorCode> b = store->Get("b");
    KV_EXPECT(b);
    KV_EXPECT_EQ(*b, Value('b', 1000));
    kvstore::StoreStats stats = store->Stats();
    KV_EXPECT_EQ(stats.disk_hits, uint64_t{1});
    KV_EXPECT_EQ(stats.hits, uint64_t{1});
    KV_EXPECT_EQ(stats.misses, uint64_t{0});
    KV_EXPECT_EQ(stats.objects, size_t{1});
    KV_EXPECT_EQ(stats.disk_objects, size_t{3});
    const std::vector<kvstore::ObjectInfo> mixed = store->List("", 10);
    KV_EXPECT_EQ(mixed[1].key, std::string("b"));
    KV_EXPECT(mixed[1].in_memory);
    KV_EXPECT(mixed[1].on_disk);

    // The second read is served from memory, and after another eviction
    // the disk copy serves it again.
    KV_EXPECT_EQ(*store->Get("b"), Value('b', 1000));
    KV_EXPECT_EQ(store->Stats().disk_hits, uint64_t{1});
    EvictMemory(*store);
    const kvstore::ObjectView view = *store->GetView("b");
    KV_EXPECT_EQ(std::string_view(static_cast<const char*>(view.value.data),
                                  view.value.size),
                 std::string_view(Value('b', 1000)));
    std::string buffer(1000, '\0');
    Expected<size_t, ErrorCode> into = store->GetInto(
        "c", std::span<uint8_t>(reinterpret_cast<uint8_t*>(buffer.data()),
                                buffer.size()));
    KV_EXPECT(into);
    KV_EXPECT_EQ(*into, size_t{1000});
    KV_EXPECT_EQ(buffer, Value('c', 1000));
    KV_EXPECT_EQ(store->Stats().disk_hits, uint64_t{3});
}

// An object is on its way to the disk tier from the put on. Whatever the
// caller does to the key in the meantime wins over that copy.
KVTEST(DiskTierNeverServesAValueTheCallerReplaced) {
    kvtest::TempDir dir("tiering-replace");
    std::unique_ptr<Store> store = MakeStore(DiskOptions(dir.path()));
    KV_EXPECT(store->Put("key", Value('1', 2000)));
    KV_EXPECT(WaitForDiskCopies(*store, 1));
    EvictMemory(*store);

    // Overwriting a key drops the disk copy of the value it replaces at
    // once, so the key is nowhere until the new value reaches disk.
    KV_EXPECT(store->Put("key", Value('2', 3000)));
    KV_EXPECT_EQ(store->Stats().disk_objects, size_t{0});
    KV_EXPECT(WaitForDiskCopies(*store, 1));
    EvictMemory(*store);
    Expected<std::string, ErrorCode> read = store->Get("key");
    KV_EXPECT(read);
    KV_EXPECT_EQ(*read, Value('2', 3000));

    // A key removed while its copy was still being written does not come
    // back, whichever of the two happened first.
    for (int i = 0; i < 20; ++i) {
        KV_EXPECT(store->Put("gone", Value('g', 500)));
        KV_EXPECT(store->Remove("gone"));
    }
    KV_EXPECT(WaitFor([&] { return store->Stats().disk_used_bytes >= 5000; },
                      kDiskTimeout));
    KV_EXPECT_ERR(store->Get("gone"), ErrorCode::kKeyNotFound);
    KV_EXPECT_EQ(store->Stats().disk_objects, size_t{1});
    KV_EXPECT_EQ(*store->Get("key"), Value('2', 3000));
}

KVTEST(DiskTierRemovesWhatTheCallerRemoves) {
    kvtest::TempDir dir("tiering-remove");
    std::unique_ptr<Store> store = MakeStore(DiskOptions(dir.path()));
    KV_EXPECT(store->Put("p/a", Value('a', 1000)));
    KV_EXPECT(store->Put("p/b", Value('b', 1000)));
    KV_EXPECT(store->Put("c", Value('c', 1000)));
    KV_EXPECT(WaitForDiskCopies(*store, 3));
    EvictMemory(*store);

    // All three are on disk only, so a removal has nothing to hold on to.
    KV_EXPECT(store->Remove("p/a"));
    KV_EXPECT_ERR(store->Get("p/a"), ErrorCode::kKeyNotFound);
    KV_EXPECT_EQ(store->Stats().disk_objects, size_t{2});

    KV_EXPECT_EQ(*store->Get("c"), Value('c', 1000));
    KV_EXPECT_EQ(store->RemoveByPrefix("p/"), size_t{1});
    KV_EXPECT_ERR(store->Get("p/b"), ErrorCode::kKeyNotFound);
    KV_EXPECT_EQ(store->Stats().disk_objects, size_t{1});
    // The one in memory and on disk is removed from both.
    KV_EXPECT_EQ(store->RemoveAll(), size_t{1});
    KV_EXPECT_ERR(store->Get("c"), ErrorCode::kKeyNotFound);
    KV_EXPECT_EQ(store->Stats().disk_objects, size_t{0});
}

// The disk tier is bounded too: past its high watermark the buckets that
// were written first are evicted, which takes their keys with it.
KVTEST(DiskTierEvictsTheOldestObjectsWhenItIsFull) {
    kvtest::TempDir dir("tiering-full");
    StoreOptions options = DiskOptions(dir.path());
    options.disk_capacity = size_t{64} << 10;
    options.disk_bucket_bytes = size_t{16} << 10;
    std::unique_ptr<Store> store = MakeStore(options);

    // A record is 20 + 5 + 4000 bytes and a bucket holds four of them.
    // Writing one object at a time keeps the order of the disk copies the
    // order of the puts.
    const std::string value = Value('v', 4000);
    constexpr size_t kObjects = 24;
    for (size_t i = 0; i < kObjects; ++i) {
        KV_EXPECT(store->Put("key-" + std::to_string(i), value));
        KV_EXPECT(WaitForOffloads(*store, i + 1));
    }
    KV_EXPECT(WaitFor(
        [&] { return store->Stats().disk_evicted_objects == kObjects / 2; },
        kDiskTimeout));
    EvictMemory(*store);

    const kvstore::StoreStats stats = store->Stats();
    KV_EXPECT_EQ(stats.objects, size_t{0});
    KV_EXPECT_EQ(stats.disk_objects, kObjects / 2);
    KV_EXPECT(stats.disk_used_bytes <= size_t{64} << 10);
    for (size_t i = 0; i < kObjects; ++i) {
        const Expected<std::string, ErrorCode> read =
            store->Get("key-" + std::to_string(i));
        if (i < kObjects / 2) {
            KV_EXPECT_ERR(read, ErrorCode::kKeyNotFound);
        } else {
            KV_EXPECT(read);
            KV_EXPECT_EQ(*read, value);
        }
    }
}

// What reached the disk tier is there for the next run: it is indexed
// again at start-up and read back like any other disk copy.
KVTEST(DiskTierRestoresWhatAnEarlierRunLeft) {
    kvtest::TempDir dir("tiering-restore");
    const StoreOptions options = DiskOptions(dir.path());
    const std::string value = Value('r', 5000);
    {
        std::unique_ptr<Store> store = MakeStore(options);
        KV_EXPECT(store->Put("kept", value));
        KV_EXPECT(store->Put("evicted", Value('e', 1000)));
        KV_EXPECT(store->Put("removed", Value('x', 1000)));
        KV_EXPECT(WaitForDiskCopies(*store, 3));
        KV_EXPECT(store->Remove("removed"));
        EvictMemory(*store);
        KV_EXPECT(store->Get("kept"));
    }

    std::unique_ptr<Store> store = MakeStore(options);
    const kvstore::StoreStats stats = store->Stats();
    KV_EXPECT_EQ(stats.objects, size_t{0});
    KV_EXPECT_EQ(stats.disk_objects, size_t{2});
    KV_EXPECT_EQ(stats.disk_capacity_bytes, options.disk_capacity);
    const std::vector<kvstore::ObjectInfo> listed = store->List("", 10);
    KV_EXPECT_EQ(listed.size(), size_t{2});
    KV_EXPECT_EQ(listed[0].key, std::string("evicted"));
    KV_EXPECT_EQ(listed[1].key, std::string("kept"));

    Expected<std::string, ErrorCode> kept = store->Get("kept");
    KV_EXPECT(kept);
    KV_EXPECT_EQ(*kept, value);
    KV_EXPECT_EQ(store->Stats().disk_hits, uint64_t{1});
    KV_EXPECT_ERR(store->Get("removed"), ErrorCode::kKeyNotFound);
    // A copy written by this run goes on top of the restored ones.
    KV_EXPECT(store->Put("new", Value('n', 1000)));
    KV_EXPECT(WaitForDiskCopies(*store, 3));
    EvictMemory(*store);
    KV_EXPECT_EQ(*store->Get("new"), Value('n', 1000));
    KV_EXPECT_EQ(*store->Get("evicted"), Value('e', 1000));

    // The second run wrote another value under a key that already had a
    // record. The next one finds the later one.
    KV_EXPECT(store->Put("kept", Value('K', 2000)));
    KV_EXPECT(WaitForDiskCopies(*store, 3));

    std::unique_ptr<Store> again = MakeStore(options);
    KV_EXPECT_EQ(*again->Get("kept"), Value('K', 2000));
    KV_EXPECT_EQ(again->Stats().disk_objects, size_t{3});
}

KVTEST(DiskTierRejectsOptionsItCannotUse) {
    kvtest::TempDir dir("tiering-options");
    StoreOptions options = DiskOptions(dir.path());
    options.disk_capacity = 0;
    KV_EXPECT(!Store::Create(options));
    options = DiskOptions(dir.path());
    options.disk_bucket_bytes = 0;
    KV_EXPECT(!Store::Create(options));
    options = DiskOptions(dir.path());
    options.disk_low_watermark = options.disk_high_watermark;
    KV_EXPECT(!Store::Create(options));
    // A path that cannot hold bucket files is refused before any memory
    // is mapped.
    KV_EXPECT(std::filesystem::create_directories(dir.path()));
    options = DiskOptions(dir.path() + "/plain");
    {
        std::ofstream out(options.disk_path);
    }
    Expected<std::unique_ptr<Store>, std::string> store =
        Store::Create(options);
    KV_EXPECT(!store);
    KV_EXPECT(!store.error().empty());
    // A store without a disk directory behaves as before.
    std::unique_ptr<Store> memory_only = MakeStore(StoreOptions{});
    KV_EXPECT(memory_only);
    if (memory_only) {
        KV_EXPECT_EQ(memory_only->Stats().disk_objects, size_t{0});
    }
}

// Every disk record carries a CRC, so a copy that went bad is reported
// and not returned as a value, even with the store's checksums off.
KVTEST(DiskTierDetectsACorruptRecord) {
    kvtest::TempDir dir("tiering-corrupt");
    std::unique_ptr<Store> store = MakeStore(DiskOptions(dir.path()));
    const std::string value = Value('v', 3000);
    KV_EXPECT(store->Put("key", value));
    KV_EXPECT(WaitForDiskCopies(*store, 1));
    EvictMemory(*store);

    // The record is the first in the first bucket file: a 20-byte header,
    // then the value.
    const std::string file = dir.path() + "/kvstore_0.bucket";
    std::fstream record(file, std::ios::in | std::ios::out | std::ios::binary);
    KV_EXPECT(record.good());
    record.seekp(20 + static_cast<std::streamoff>(value.size() / 2));
    record.put('X');
    record.close();

    KV_EXPECT_ERR(store->Get("key"), ErrorCode::kChecksumMismatch);
    KV_EXPECT_EQ(store->metrics().checksum_failures.value(), uint64_t{1});
    KV_EXPECT_EQ(store->Stats().objects, size_t{0});
}

// The object table is what keeps the two tiers consistent. Every change
// to a key's disk copy is one step under the shard lock with the change
// to the key itself.
KVTEST(ObjectTableTracksTheDiskCopyOfAKey) {
    kvstore::ObjectTable table(1);
    const auto make = [](const std::string& key) {
        return std::make_shared<kvstore::ObjectMeta>(
            key, 10, 0, std::vector<kvstore::Replica>{}, false, 0);
    };
    // The bucket is never read here; its descriptor is deliberately left
    // invalid and its file is never opened.
    const auto bucket = std::make_shared<kvstore::Bucket>(0, "unused", -1);
    const kvstore::DiskEntry entry{bucket, 0, 10, 0, 1, 0};

    // An object evicted from memory before its copy was written still
    // gets it, and the key comes back from it.
    const std::shared_ptr<kvstore::ObjectMeta> evicted = make("evicted");
    KV_EXPECT(table.Insert(evicted) == nullptr);
    std::vector<kvstore::BufferHandle> released;
    std::vector<std::shared_ptr<kvstore::ObjectMeta>> gone;
    const auto release_nothing =
        [](const kvstore::ObjectMeta&) -> std::optional<std::vector<size_t>> {
        return std::vector<size_t>{};
    };
    table.EvictOldest(
        0, release_nothing, [](size_t) { return false; }, 1, released, gone);
    KV_EXPECT_EQ(gone.size(), size_t{1});
    KV_EXPECT(!table.FindCold("evicted"));
    KV_EXPECT(table.PublishCold(evicted, entry));
    KV_EXPECT_EQ(table.stats().cold, size_t{1});
    const std::shared_ptr<kvstore::ObjectMeta> back = make("evicted");
    KV_EXPECT(table.Promote(back, entry));
    KV_EXPECT_EQ(table.Peek("evicted"), back);
    // The disk copy stays, and the object is counted once in each tier.
    KV_EXPECT(table.FindCold("evicted"));
    KV_EXPECT_EQ(table.stats().objects, size_t{1});

    // A removed object does not come back.
    const std::shared_ptr<kvstore::ObjectMeta> removed = make("removed");
    table.Insert(removed);
    KV_EXPECT(table.Erase("removed"));
    KV_EXPECT(!table.PublishCold(removed, entry));
    KV_EXPECT(!table.FindCold("removed"));
    // Nor does the value an overwrite replaced.
    const std::shared_ptr<kvstore::ObjectMeta> old = make("replaced");
    const std::shared_ptr<kvstore::ObjectMeta> current = make("replaced");
    table.Insert(old);
    table.Insert(current);
    KV_EXPECT(!table.PublishCold(old, entry));
    KV_EXPECT(table.PublishCold(current, entry));

    // An entry whose bucket was evicted counts as no copy at all.
    table.RestoreCold("stale", kvstore::DiskEntry{bucket, 1, 10, 0, 1, 0});
    KV_EXPECT_EQ(table.stats().cold, size_t{3});
    bucket->evicted.store(true);
    // Finding one drops it from the index; a sweep drops the rest.
    KV_EXPECT(!table.FindCold("stale"));
    KV_EXPECT_EQ(table.SweepCold(), size_t{2});
    KV_EXPECT_EQ(table.stats().cold, size_t{0});
    // Nothing is left to promote from.
    const std::shared_ptr<kvstore::ObjectMeta> late = make("evicted");
    KV_EXPECT(!table.Promote(late, entry));
}

// Puts, gets and removals go on while objects move between the tiers in
// both directions and the disk tier evicts. Whatever a get returns must be
// a value that was put under that key.
KVTEST(DiskTierStaysConsistentUnderConcurrentUse) {
    kvtest::TempDir dir("tiering-concurrent");
    StoreOptions options = DiskOptions(dir.path());
    options.disk_capacity = size_t{256} << 10;
    options.disk_bucket_bytes = size_t{64} << 10;
    std::unique_ptr<Store> store = MakeStore(options);

    constexpr int kKeys = 512;
    constexpr int kGenerations = 4;
    constexpr size_t kValueSize = 2000;
    std::vector<std::string> values;
    for (int key = 0; key < kKeys; ++key) {
        for (int generation = 0; generation < kGenerations; ++generation) {
            const std::string head = "key-" + std::to_string(key) + "-" +
                                     std::to_string(generation) + ":";
            values.push_back(head + Value('v', kValueSize - head.size()));
        }
    }
    const auto valid = [&](int key, const std::string& text) {
        if (text.size() != kValueSize) {
            return false;
        }
        for (int generation = 0; generation < kGenerations; ++generation) {
            if (text == values[static_cast<size_t>(key) * kGenerations +
                               static_cast<size_t>(generation)]) {
                return true;
            }
        }
        return false;
    };

    std::atomic<int> failures{0};
    const auto worker = [&](int id) {
        for (int step = 0; step < 3000; ++step) {
            const int key = (step * 7 + id * 53) % kKeys;
            const std::string name = "key-" + std::to_string(key);
            const int generation = (step + id) % kGenerations;
            const std::string& value =
                values[static_cast<size_t>(key) * kGenerations +
                       static_cast<size_t>(generation)];
            switch (step % 3) {
                case 0: {
                    // A put may run out of memory while the objects
                    // evicted for it still wait for the disk tier.
                    const Expected<void, ErrorCode> put =
                        store->Put(name, value);
                    if (!put && put.error() != ErrorCode::kNoMemory) {
                        ++failures;
                    }
                    break;
                }
                case 1: {
                    const Expected<std::string, ErrorCode> read =
                        store->Get(name);
                    if (read && !valid(key, *read)) {
                        ++failures;
                    }
                    break;
                }
                default:
                    static_cast<void>(store->Remove(name));
                    break;
            }
        }
    };
    std::vector<std::thread> threads;
    threads.reserve(4);
    for (int id = 0; id < 4; ++id) {
        threads.emplace_back(worker, id);
    }
    for (std::thread& thread : threads) {
        thread.join();
    }
    KV_EXPECT_EQ(failures.load(), 0);

    // What is left answers with a value that was put under its key.
    std::array<std::optional<std::string>, kKeys> before;
    for (int key = 0; key < kKeys; ++key) {
        const std::string name = "key-" + std::to_string(key);
        const Expected<std::string, ErrorCode> read = store->Get(name);
        KV_EXPECT(read || read.error() == ErrorCode::kKeyNotFound);
        if (read) {
            KV_EXPECT(valid(key, *read));
            before[static_cast<size_t>(key)] = *read;
        }
    }

    // Closing the store completes the writes still queued for the disk.
    // After that, a restart brings back what was there at the close, or
    // nothing when an object never got its disk copy. A value or a key the
    // caller had replaced or removed does not come back, though many puts
    // were dropped from a full queue.
    store.reset();
    store = MakeStore(options);
    KV_EXPECT_EQ(store->Stats().objects, size_t{0});
    for (int key = 0; key < kKeys; ++key) {
        const std::string name = "key-" + std::to_string(key);
        const Expected<std::string, ErrorCode> read = store->Get(name);
        const std::optional<std::string>& latest =
            before[static_cast<size_t>(key)];
        if (latest) {
            KV_EXPECT(!read || *read == *latest);
        } else {
            KV_EXPECT(!read);
        }
    }
}

KVTEST(DiskTierWritesWhatIsQueuedWhenTheStoreCloses) {
    kvtest::TempDir dir("tiering-close");
    constexpr int kKeys = 2000;
    StoreOptions options = DiskOptions(dir.path());
    options.capacity = size_t{8} << 20;
    options.disk_capacity = size_t{8} << 20;
    {
        options.capacity = size_t{8} << 20;
        options.disk_capacity = size_t{8} << 20;
        std::unique_ptr<Store> store = MakeStore(options);
        for (int key = 0; key < kKeys; ++key) {
            const std::string name = "key-" + std::to_string(key);
            KV_EXPECT(store->Put(name, Value('q', 1000)));
        }
        // The disk thread is still behind here: what it has not written
        // is written before the store is gone.
        KV_EXPECT(store->Stats().offload_pending > 0);
    }
    std::unique_ptr<Store> store = MakeStore(options);
    KV_EXPECT_EQ(store->Stats().disk_objects, size_t{kKeys});
    for (int key = 0; key < kKeys; ++key) {
        const std::string name = "key-" + std::to_string(key);
        const Expected<std::string, ErrorCode> read = store->Get(name);
        KV_EXPECT(read);
        if (read) {
            KV_EXPECT_EQ(*read, Value('q', 1000));
        }
    }
}

}  // namespace
