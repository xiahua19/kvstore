// kvstore_bench: measures the store's throughput and latency on this
// machine with a mixed put/get workload over a fixed set of keys.
//
//   kvstore_bench --threads 8 --value-size 1024 --keys 1000000 --seconds 5
//
// Every thread picks keys at random and, with probability --put-ratio,
// writes one, otherwise reads one. Latency is measured per call, so with
// --batch N it is the latency of a batch of N keys. --json prints the same
// numbers as one JSON object, which scripts/bench.sh collects.
//
// With --disk-path DIR the disk tier is on, so the run measures what
// writing every object to disk in the background costs the put and get
// paths. With --cold-reads on top of it, every key is first given a disk
// copy, memory is then emptied and each key is read exactly once, so that
// every read copies its value back from disk.

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "kvstore/hash.h"
#include "kvstore/store.h"

namespace {

using Clock = std::chrono::steady_clock;
using kvstore::ErrorCode;
using kvstore::Expected;

struct Settings {
    size_t threads = 8;
    size_t value_size = 1024;
    size_t keys = 1000000;
    double seconds = 5.0;
    double put_ratio = 0.5;
    size_t batch = 1;
    size_t replicas = 1;
    size_t capacity = size_t{1} << 30;
    size_t segments = 1;
    size_t zone_bytes = kvstore::BuddyAllocator::kDefaultZoneBytes;
    kvstore::EvictionPolicyKind policy = kvstore::EvictionPolicyKind::kLru;
    bool checksum = false;
    // The disk tier. Off when the path is empty.
    std::string disk_path;
    size_t disk_capacity = size_t{16} << 30;
    // Give every key a disk copy, empty memory, then read each key once.
    bool cold_reads = false;
    bool json = false;
};

void PrintUsage() {
    std::printf(
        "usage: kvstore_bench [options]\n"
        "  --threads N       client threads (default 8)\n"
        "  --value-size N    bytes per value (default 1024)\n"
        "  --keys N          distinct keys in the working set, all written "
        "before the run (default 1000000)\n"
        "  --seconds N       run length (default 5)\n"
        "  --put-ratio R     share of operations that write (default 0.5)\n"
        "  --batch N         keys per BatchPut or BatchGet call (default 1)\n"
        "  --replicas N      replicas per object (default 1)\n"
        "  --capacity SIZE   store memory in bytes (default 1073741824)\n"
        "  --segments N      segments, each >= --replicas wide (default 1)\n"
        "  --zone-bytes SIZE bytes per allocator zone (default 67108864)\n"
        "  --policy NAME     lru | frequency (default lru)\n"
        "  --checksum        store and verify CRC-32C on every value\n"
        "  --disk-path DIR   keep a copy of every object on disk under DIR\n"
        "  --disk-capacity SIZE bytes the disk tier may fill (default "
        "17179869184)\n"
        "  --cold-reads      with --disk-path: copy every key to disk, evict\n"
        "                    all of memory, then read each key once\n"
        "  --json            print one JSON object instead of a table\n"
        "  --help            show this help\n");
}

bool Parse(size_t& out, const char* text) {
    char* end = nullptr;
    out = std::strtoull(text, &end, 10);
    return end != text && *end == '\0';
}

// Returns false on a bad argument.
bool ParseArgs(int argc, char** argv, Settings& settings) {
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--help") {
            PrintUsage();
            std::exit(0);
        }
        const auto next = [&](const char*& value) {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "missing value for %s\n", argv[i]);
                return false;
            }
            value = argv[++i];
            return true;
        };
        const char* value = nullptr;
        if (arg == "--checksum") {
            settings.checksum = true;
        } else if (arg == "--cold-reads") {
            settings.cold_reads = true;
        } else if (arg == "--json") {
            settings.json = true;
        } else if (arg == "--disk-path" && next(value)) {
            settings.disk_path = value;
        } else if (arg == "--disk-capacity" && next(value)) {
            if (!Parse(settings.disk_capacity, value))
                return false;
        } else if (arg == "--threads" && next(value)) {
            if (!Parse(settings.threads, value))
                return false;
        } else if (arg == "--value-size" && next(value)) {
            if (!Parse(settings.value_size, value))
                return false;
        } else if (arg == "--keys" && next(value)) {
            if (!Parse(settings.keys, value))
                return false;
        } else if (arg == "--batch" && next(value)) {
            if (!Parse(settings.batch, value))
                return false;
        } else if (arg == "--replicas" && next(value)) {
            if (!Parse(settings.replicas, value))
                return false;
        } else if (arg == "--capacity" && next(value)) {
            if (!Parse(settings.capacity, value))
                return false;
        } else if (arg == "--segments" && next(value)) {
            if (!Parse(settings.segments, value))
                return false;
        } else if (arg == "--zone-bytes" && next(value)) {
            if (!Parse(settings.zone_bytes, value))
                return false;
        } else if (arg == "--seconds" && next(value)) {
            settings.seconds = std::strtod(value, nullptr);
        } else if (arg == "--put-ratio" && next(value)) {
            settings.put_ratio = std::strtod(value, nullptr);
        } else if (arg == "--policy" && next(value)) {
            if (std::strcmp(value, "lru") == 0) {
                settings.policy = kvstore::EvictionPolicyKind::kLru;
            } else if (std::strcmp(value, "frequency") == 0) {
                settings.policy = kvstore::EvictionPolicyKind::kFrequency;
            } else {
                std::fprintf(stderr, "unknown policy: %s\n", value);
                return false;
            }
        } else {
            std::fprintf(stderr, "unknown option: %s\n", arg.c_str());
            return false;
        }
    }
    if (settings.threads == 0 || settings.batch == 0 || settings.keys == 0 ||
        settings.seconds <= 0 || settings.replicas == 0 ||
        settings.put_ratio < 0 || settings.put_ratio > 1 ||
        settings.segments < settings.replicas || settings.value_size == 0) {
        std::fprintf(stderr, "invalid settings; see --help\n");
        return false;
    }
    return true;
}

struct Sample {
    size_t ops = 0;    // keys touched
    size_t bytes = 0;  // value bytes moved
    size_t calls = 0;  // put or get calls
    size_t errors = 0;
    size_t hits = 0;
    size_t misses = 0;
    std::vector<uint32_t> latencies_ns;
};

struct Run {
    Sample put;
    Sample get;
    double seconds = 0;
    uint64_t evicted_objects = 0;
    uint64_t objects = 0;
    // Changes of the disk tier's counters over the run.
    uint64_t disk_offloads = 0;
    uint64_t disk_dropped = 0;
    uint64_t disk_hits = 0;
    uint64_t disk_evicted_objects = 0;
};

void Record(Sample& sample, Clock::time_point start, size_t ops, size_t bytes) {
    const uint32_t nanoseconds = static_cast<uint32_t>(std::min<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() -
                                                             start)
            .count(),
        UINT32_MAX));
    sample.latencies_ns.push_back(nanoseconds);
    sample.calls += 1;
    sample.ops += ops;
    sample.bytes += bytes;
}

// Waits until the disk tier has written everything queued. The last object
// is still being written when the queue runs dry, so the queue has to be
// found empty twice. Gives up after a minute, and says so.
void WaitForDiskTier(kvstore::Store& store) {
    int idle = 0;
    for (int waited = 0; waited < 600 && idle < 2; ++waited) {
        idle = store.Stats().offload_pending == 0 ? idle + 1 : 0;
        if (idle < 2) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
    }
    if (idle < 2) {
        std::fprintf(stderr, "kvstore_bench: the disk tier did not drain\n");
    }
}

// Writes every key once, in parallel, so that the measured gets find their
// keys: with a random working set that is only partly written, a miss
// copies nothing and would flatter the read numbers.
void Preload(kvstore::Store& store, std::span<const std::string> keys,
             const Settings& settings) {
    const kvstore::PutOptions put_options{settings.replicas, false};
    const std::string value(settings.value_size, 'p');
    std::vector<std::thread> threads;
    threads.reserve(settings.threads);
    for (size_t t = 0; t < settings.threads; ++t) {
        threads.emplace_back([&, t] {
            for (size_t i = t; i < keys.size(); i += settings.threads) {
                if (!store.Put(keys[i], value, put_options)) {
                    std::fprintf(stderr, "preload: key %zu did not fit\n", i);
                    return;
                }
            }
        });
    }
    for (std::thread& thread : threads) {
        thread.join();
    }
}

std::vector<std::string> MakeKeys(size_t count) {
    std::vector<std::string> keys(count);
    char text[32];
    for (size_t i = 0; i < keys.size(); ++i) {
        std::snprintf(text, sizeof(text), "key-%012zu", i);
        keys[i] = text;
    }
    return keys;
}

// The counters a measured run starts from.
struct Start {
    kvstore::StoreStats stats;
    uint64_t offloads = 0;
    uint64_t dropped = 0;
};

Start Mark(const kvstore::Store& store) {
    Start start;
    start.stats = store.Stats();
    start.offloads = store.metrics().offloads.value();
    start.dropped = store.metrics().offload_dropped.value();
    return start;
}

// Joins the per-thread samples and subtracts the counters of before the
// run, so that a warm-up does not count as eviction or disk traffic.
Run Collect(kvstore::Store& store, const Settings& settings,
            std::vector<Sample>& puts, std::vector<Sample>& gets,
            double seconds, const Start& before) {
    Run run;
    run.seconds = seconds;
    for (size_t t = 0; t < settings.threads; ++t) {
        for (const uint32_t latency : puts[t].latencies_ns) {
            run.put.latencies_ns.push_back(latency);
        }
        for (const uint32_t latency : gets[t].latencies_ns) {
            run.get.latencies_ns.push_back(latency);
        }
        run.put.ops += puts[t].ops;
        run.put.bytes += puts[t].bytes;
        run.put.calls += puts[t].calls;
        run.put.errors += puts[t].errors;
        run.get.ops += gets[t].ops;
        run.get.bytes += gets[t].bytes;
        run.get.calls += gets[t].calls;
        run.get.errors += gets[t].errors;
        run.get.hits += gets[t].hits;
        run.get.misses += gets[t].misses;
    }
    const kvstore::StoreStats after = store.Stats();
    run.evicted_objects = after.evicted_objects - before.stats.evicted_objects;
    run.disk_hits = after.disk_hits - before.stats.disk_hits;
    run.disk_evicted_objects =
        after.disk_evicted_objects - before.stats.disk_evicted_objects;
    run.disk_offloads = store.metrics().offloads.value() - before.offloads;
    run.disk_dropped = store.metrics().offload_dropped.value() - before.dropped;
    run.objects = after.objects;
    return run;
}

// Reads each key once from a store whose memory was emptied, so that every
// read finds its key on disk. The store's memory is used again as the
// values come back.
Run ColdReads(kvstore::Store& store, const std::vector<std::string>& keys,
              const Settings& settings, const Start& before) {
    std::vector<Sample> puts(settings.threads);
    std::vector<Sample> gets(settings.threads);
    std::atomic<size_t> ready{0};
    std::atomic<bool> go{false};
    std::vector<std::thread> threads;
    threads.reserve(settings.threads);
    for (size_t t = 0; t < settings.threads; ++t) {
        threads.emplace_back([&, t] {
            std::vector<uint8_t> buffer(settings.value_size);
            // Every thread reads at the same time, so that the run is not
            // dominated by the threads that were started first.
            ready.fetch_add(1, std::memory_order_acq_rel);
            while (!go.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            for (size_t i = t; i < keys.size(); i += settings.threads) {
                const Clock::time_point start = Clock::now();
                const Expected<size_t, ErrorCode> result = store.GetInto(
                    keys[i], std::span<uint8_t>(buffer.data(), buffer.size()));
                Record(gets[t], start, 1, settings.value_size);
                if (result) {
                    gets[t].hits += 1;
                } else if (result.error() == ErrorCode::kKeyNotFound) {
                    gets[t].misses += 1;
                } else {
                    gets[t].errors += 1;
                }
            }
        });
    }
    while (ready.load(std::memory_order_acquire) < settings.threads) {
        std::this_thread::yield();
    }
    const Clock::time_point start = Clock::now();
    go.store(true, std::memory_order_release);
    for (std::thread& thread : threads) {
        thread.join();
    }
    const double seconds =
        std::chrono::duration<double>(Clock::now() - start).count();
    return Collect(store, settings, puts, gets, seconds, before);
}

// Objects evicted before the run are subtracted, so that a warm-up does not
// count as eviction pressure.
Run Drive(kvstore::Store& store, const Settings& settings,
          const Start& before) {
    std::atomic<int> ready{0};
    std::atomic<bool> go{false};
    std::atomic<bool> stop{false};
    std::vector<Sample> puts(settings.threads);
    std::vector<Sample> gets(settings.threads);
    std::vector<std::thread> threads;
    threads.reserve(settings.threads);

    const std::vector<std::string> keys = MakeKeys(settings.keys);
    const kvstore::PutOptions put_options{settings.replicas, false};

    for (size_t t = 0; t < settings.threads; ++t) {
        threads.emplace_back([&, t] {
            kvstore::Random rng(t * 0x9e3779b97f4a7c15ULL + 12345);
            std::vector<uint8_t> value(settings.value_size);
            for (uint8_t& byte : value) {
                byte = static_cast<uint8_t>(rng.Next());
            }
            std::vector<uint8_t> buffer(settings.value_size);
            const std::array<kvstore::Slice, 1> value_slices{
                kvstore::Slice(value.data(), value.size())};
            const std::span<const kvstore::Slice> value_view = value_slices;
            std::vector<kvstore::PutRequest> put_batch;
            std::vector<kvstore::GetRequest> get_batch;
            std::vector<std::string> chosen(settings.batch);

            ready.fetch_add(1);
            while (!go.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            while (!stop.load(std::memory_order_relaxed)) {
                const bool writing =
                    rng.Next(1000000) <
                    static_cast<size_t>(settings.put_ratio * 1000000);
                for (size_t b = 0; b < settings.batch; ++b) {
                    chosen[b] = keys[rng.Next(keys.size())];
                }
                if (settings.batch == 1) {
                    if (writing) {
                        const Clock::time_point start = Clock::now();
                        const Expected<void, ErrorCode> result = store.Put(
                            chosen[0],
                            std::string_view(
                                reinterpret_cast<const char*>(value.data()),
                                value.size()),
                            put_options);
                        Record(puts[t], start, 1, value.size());
                        if (!result)
                            puts[t].errors += 1;
                    } else {
                        const Clock::time_point start = Clock::now();
                        const Expected<size_t, ErrorCode> result =
                            store.GetInto(chosen[0],
                                          std::span<uint8_t>(buffer.data(),
                                                             buffer.size()));
                        Record(gets[t], start, 1, value.size());
                        if (result) {
                            gets[t].hits += 1;
                        } else if (result.error() == ErrorCode::kKeyNotFound) {
                            gets[t].misses += 1;
                        } else {
                            gets[t].errors += 1;
                        }
                    }
                    continue;
                }

                put_batch.clear();
                get_batch.clear();
                for (const std::string& key : chosen) {
                    put_batch.push_back(
                        kvstore::PutRequest{key, value_view, put_options});
                    get_batch.push_back(kvstore::GetRequest{
                        key, std::span<uint8_t>(buffer.data(), buffer.size())});
                }
                if (writing) {
                    const Clock::time_point start = Clock::now();
                    const std::vector<Expected<void, ErrorCode>> results =
                        store.BatchPut(put_batch);
                    Record(puts[t], start, settings.batch,
                           value.size() * settings.batch);
                    for (const auto& result : results) {
                        if (!result)
                            puts[t].errors += 1;
                    }
                } else {
                    const Clock::time_point start = Clock::now();
                    const std::vector<Expected<size_t, ErrorCode>> results =
                        store.BatchGet(get_batch);
                    Record(gets[t], start, settings.batch,
                           value.size() * settings.batch);
                    for (const auto& result : results) {
                        if (result) {
                            gets[t].hits += 1;
                        } else if (result.error() == ErrorCode::kKeyNotFound) {
                            gets[t].misses += 1;
                        } else {
                            gets[t].errors += 1;
                        }
                    }
                }
            }
        });
    }

    while (ready.load() < static_cast<int>(settings.threads)) {
        std::this_thread::yield();
    }
    const Clock::time_point start = Clock::now();
    go.store(true, std::memory_order_release);
    std::this_thread::sleep_until(
        start + std::chrono::duration_cast<Clock::duration>(
                    std::chrono::duration<double>(settings.seconds)));
    stop.store(true, std::memory_order_relaxed);
    const double seconds =
        std::chrono::duration<double>(Clock::now() - start).count();

    for (std::thread& thread : threads) {
        thread.join();
    }
    return Collect(store, settings, puts, gets, seconds, before);
}

double Percentile(std::vector<uint32_t>& samples, double fraction) {
    if (samples.empty()) {
        return 0;
    }
    const auto rank =
        static_cast<size_t>(fraction * static_cast<double>(samples.size() - 1));
    std::nth_element(samples.begin(), samples.begin() + rank, samples.end());
    return samples[rank] / 1000.0;
}

std::string LatencyText(std::vector<uint32_t>& samples) {
    char text[160];
    std::snprintf(text, sizeof(text),
                  "p50 %8.1fus  p90 %8.1fus  p99 %8.1fus  p999 %8.1fus",
                  Percentile(samples, 0.50), Percentile(samples, 0.90),
                  Percentile(samples, 0.99), Percentile(samples, 0.999));
    return text;
}

void PrintLine(const char* name, const Sample& sample, double seconds) {
    std::printf("  %-6s %14zu ops  %12.0f ops/s  %9.1f MB/s  ", name,
                sample.ops, sample.ops / seconds,
                sample.bytes / seconds / (1024.0 * 1024.0));
    std::vector<uint32_t> samples = sample.latencies_ns;
    std::printf("%s\n", LatencyText(samples).c_str());
}

void Print(const Run& run) {
    std::printf("  %-6s %14zu ops  %12.0f ops/s\n", "total",
                run.put.ops + run.get.ops,
                (run.put.ops + run.get.ops) / run.seconds);
    PrintLine("put", run.put, run.seconds);
    PrintLine("get", run.get, run.seconds);
    std::printf("  hit rate %.2f%%  evicted %zu objects  %zu errors\n",
                run.get.ops == 0
                    ? 0.0
                    : 100.0 * run.get.hits /
                          (run.get.hits + run.get.misses + run.get.errors),
                run.evicted_objects, run.put.errors + run.get.errors);
}

void PrintDisk(const Run& run) {
    std::printf(
        "  disk   %zu objects written, %zu left without a copy, %zu reads "
        "from disk, %zu objects evicted from disk\n",
        run.disk_offloads, run.disk_dropped, run.disk_hits,
        run.disk_evicted_objects);
}

void PrintJson(const Settings& settings, const Run& run) {
    std::vector<uint32_t> put = run.put.latencies_ns;
    std::vector<uint32_t> get = run.get.latencies_ns;
    std::printf(
        "{\"threads\":%zu,\"value_size\":%zu,\"keys\":%zu,\"put_ratio\":%.2f,"
        "\"batch\":%zu,\"replicas\":%zu,\"seconds\":%.2f,"
        "\"ops\":%zu,\"ops_per_second\":%.0f,"
        "\"put_ops\":%zu,\"put_ops_per_second\":%.0f,"
        "\"put_mb_per_second\":%.1f,"
        "\"get_ops\":%zu,\"get_ops_per_second\":%.0f,"
        "\"get_mb_per_second\":%.1f,\"hit_rate\":%.4f,"
        "\"put_p50_us\":%.2f,\"put_p99_us\":%.2f,\"put_p999_us\":%.2f,"
        "\"get_p50_us\":%.2f,\"get_p99_us\":%.2f,\"get_p999_us\":%.2f,"
        "\"evicted_objects\":%zu,\"errors\":%zu,\"objects\":%zu,"
        "\"disk_offloads\":%zu,\"disk_dropped\":%zu,\"disk_hits\":%zu,"
        "\"disk_evicted_objects\":%zu}\n",
        settings.threads, settings.value_size, settings.keys,
        settings.put_ratio, settings.batch, settings.replicas, run.seconds,
        run.put.ops + run.get.ops, (run.put.ops + run.get.ops) / run.seconds,
        run.put.ops, run.put.ops / run.seconds,
        run.put.bytes / run.seconds / 1048576.0, run.get.ops,
        run.get.ops / run.seconds, run.get.bytes / run.seconds / 1048576.0,
        run.get.ops == 0 ? 0.0
                         : static_cast<double>(run.get.hits) /
                               (run.get.hits + run.get.misses + run.get.errors),
        Percentile(put, 0.50), Percentile(put, 0.99), Percentile(put, 0.999),
        Percentile(get, 0.50), Percentile(get, 0.99), Percentile(get, 0.999),
        run.evicted_objects, run.put.errors + run.get.errors, run.objects,
        run.disk_offloads, run.disk_dropped, run.disk_hits,
        run.disk_evicted_objects);
}

}  // namespace

int main(int argc, char** argv) {
    Settings settings;
    if (!ParseArgs(argc, argv, settings)) {
        PrintUsage();
        return 1;
    }

    kvstore::StoreOptions options;
    options.capacity = settings.capacity;
    options.segment_count = settings.segments;
    options.zone_bytes = settings.zone_bytes;
    options.eviction_policy = settings.policy;
    options.enable_checksum = settings.checksum;
    options.huge_pages = true;
    options.disk_path = settings.disk_path;
    options.disk_capacity = settings.disk_capacity;
    if (settings.cold_reads && settings.disk_path.empty()) {
        std::fprintf(stderr, "--cold-reads needs --disk-path\n");
        return 1;
    }
    Expected<std::unique_ptr<kvstore::Store>, std::string> store =
        kvstore::Store::Create(options);
    if (!store) {
        std::fprintf(stderr, "kvstore_bench: %s\n", store.error().c_str());
        return 1;
    }

    // Preload the working set, then warm up: the pages of a fresh mapping
    // are filled on first touch, and the first puts land on pages that
    // the measured run then finds hot.
    const std::vector<std::string> keys = MakeKeys(settings.keys);
    // The store rounds every value up to a power of two of at least 64
    // bytes, and keeps --replicas copies.
    size_t rounded = 64;
    while (rounded < settings.value_size) {
        rounded <<= 1;
    }
    if (settings.keys * rounded * settings.replicas > settings.capacity) {
        std::fprintf(stderr,
                     "kvstore_bench: %zu keys of %zu bytes do not fit in the "
                     "store; lower --keys or raise --capacity\n",
                     settings.keys, settings.value_size);
        return 1;
    }
    Settings warm = settings;
    warm.seconds = 1.0;
    warm.json = false;
    if (settings.cold_reads) {
        // A put is faster than the disk thread, and one that finds the queue
        // full is left without a disk copy, which would be a miss of the
        // cold reads. So the keys go in a round at a time, a round being
        // small enough for the queue, and the queue drains in between.
        constexpr size_t kRound = 16384;
        Settings single = settings;
        single.threads = 1;
        for (size_t at = 0; at < keys.size(); at += kRound) {
            Preload(*store.value(),
                    std::span<const std::string>(keys).subspan(
                        at, std::min(kRound, keys.size() - at)),
                    single);
            WaitForDiskTier(*store.value());
        }
    } else {
        Preload(*store.value(), keys, settings);
        Drive(*store.value(), warm, Mark(*store.value()));
    }

    Run run;
    if (settings.cold_reads) {
        store.value()->EvictBytes(settings.capacity * 2);
        run = ColdReads(*store.value(), keys, settings, Mark(*store.value()));
    } else {
        run = Drive(*store.value(), settings, Mark(*store.value()));
    }
    if (settings.json) {
        PrintJson(settings, run);
        return 0;
    }
    std::printf(
        "kvstore_bench  threads=%zu value_size=%zu keys=%zu put_ratio=%.2f "
        "batch=%zu replicas=%zu checksum=%d duration=%.2fs\n",
        settings.threads, settings.value_size, settings.keys,
        settings.put_ratio, settings.batch, settings.replicas,
        settings.checksum ? 1 : 0, run.seconds);
    Print(run);
    if (!settings.disk_path.empty()) {
        PrintDisk(run);
    }
    return 0;
}
