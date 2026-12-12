// kvstore_server: runs a store and serves the dashboard and the REST API
// over HTTP.
//
//   GET    /                         dashboard
//   GET    /metrics                  Prometheus exposition
//   GET    /style.css                the dashboard's stylesheet
//   GET    /api/stats                configuration, occupancy and metrics,
//                                     of the memory and the disk tier
//   GET    /api/objects?prefix=&limit=
//   PUT    /api/kv/<key>             body is the value
//   GET    /api/kv/<key>             the value
//   DELETE /api/kv/<key>
//   POST   /api/evict                body: bytes to free

#include <csignal>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <memory>
#include <string>
#include <thread>

#include "kvstore/http_server.h"
#include "kvstore/json.h"
#include "kvstore/store.h"
#include "kvstore/web_assets.h"

namespace {

using kvstore::ErrorCode;
using kvstore::Expected;
using kvstore::HttpRequest;
using kvstore::HttpResponse;
using kvstore::Json;
using kvstore::Store;
using kvstore::Unexpected;
using Clock = std::chrono::steady_clock;

std::atomic<bool> g_stop{false};

void OnSignal(int) {
    g_stop.store(true);
}

struct Config {
    uint16_t port = 8080;
    kvstore::StoreOptions store;
};

void PrintUsage() {
    std::cout
        << "usage: kvstore_server [options]\n"
           "  --port N                 HTTP port (default 8080)\n"
           "  --capacity SIZE          total memory, e.g. 1GiB (default 1GiB)\n"
           "  --segments N             number of segments (default 1)\n"
           "  --min-block SIZE         smallest allocator block (default 64)\n"
           "  --zone-bytes SIZE        independently locked zones of a "
           "segment;\n"
           "                           no object is larger (default 67108864)\n"
           "  --lease-ttl-ms N         lease a read grants; 0 = none (default "
           "0)\n"
           "  --eviction-policy NAME   lru | frequency (default lru)\n"
           "  --placement NAME         random | free-ratio-first | "
           "local-first\n"
           "                           (default free-ratio-first)\n"
           "  --high-watermark RATIO   eviction starts above this (default "
           "0.9)\n"
           "  --low-watermark RATIO    eviction stops below this (default "
           "0.8)\n"
           "  --transfer-threads N     threads for large batch copies (default "
           "4)\n"
           "  --disk-path DIR          keep a copy of every object in bucket\n"
           "                           files under DIR, and read it back when\n"
           "                           memory has evicted it (default: off)\n"
           "  --disk-capacity SIZE     bytes the disk tier may fill (default "
           "16GiB)\n"
           "  --bucket-bytes SIZE      size of a disk bucket file, the unit "
           "of\n"
           "                           disk eviction (default 67108864)\n"
           "  --disk-high-watermark RATIO\n"
           "  --disk-low-watermark RATIO\n"
           "                           disk eviction starts above the high "
           "one\n"
           "                           and stops below the low one (default "
           "0.9 / 0.8)\n"
           "  --checksum               store and verify CRC-32C\n"
           "  --no-huge-pages          do not ask for huge pages\n"
           "  --help                   show this help\n";
}

// Accepts a plain byte count or a number with a K/M/G/T (or KiB/MiB/...)
// suffix, in powers of two.
bool ParseSize(const std::string& text, size_t& out) {
    errno = 0;
    char* end = nullptr;
    double number = std::strtod(text.c_str(), &end);
    if (end == text.c_str() || number < 0 || errno != 0) {
        return false;
    }
    std::string unit;
    while (*end != '\0') {
        unit.push_back(static_cast<char>(std::tolower(*end++)));
    }
    // "b" is an optional suffix: K, KB, KiB, MiB, GiB, TiB.
    if (!unit.empty() && unit.back() == 'b') {
        unit.pop_back();
    }
    size_t multiplier = 1;
    if (!unit.empty() && unit != "i") {
        if (unit.size() > 2 || (unit.size() == 2 && unit[1] != 'i')) {
            return false;
        }
        const size_t prefix = std::string_view("kmgt").find(unit.front());
        if (prefix == std::string_view::npos) {
            return false;
        }
        multiplier = size_t{1} << (10 * (prefix + 1));
    }
    out = static_cast<size_t>(number * static_cast<double>(multiplier));
    return true;
}

bool ParseDouble(const std::string& text, double& out) {
    errno = 0;
    char* end = nullptr;
    out = std::strtod(text.c_str(), &end);
    return end != text.c_str() && *end == '\0' && errno == 0;
}

// 0 = ok, 1 = error, 2 = help requested.
int ParseArgs(int argc, char** argv, Config& config) {
    auto next = [&](int& i, std::string& value) {
        if (i + 1 >= argc) {
            std::cerr << "missing value for " << argv[i] << "\n";
            return false;
        }
        value = argv[++i];
        return true;
    };
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        std::string value;
        if (arg == "--help") {
            return 2;
        }
        if (arg == "--checksum") {
            config.store.enable_checksum = true;
        } else if (arg == "--no-huge-pages") {
            config.store.huge_pages = false;
        } else if (arg == "--port" && next(i, value)) {
            config.port =
                static_cast<uint16_t>(std::strtoul(value.c_str(), nullptr, 10));
        } else if (arg == "--capacity" && next(i, value)) {
            if (!ParseSize(value, config.store.capacity)) {
                std::cerr << "bad size: " << value << "\n";
                return 1;
            }
        } else if (arg == "--min-block" && next(i, value)) {
            if (!ParseSize(value, config.store.min_block_size)) {
                std::cerr << "bad size: " << value << "\n";
                return 1;
            }
        } else if (arg == "--zone-bytes" && next(i, value)) {
            if (!ParseSize(value, config.store.zone_bytes)) {
                std::cerr << "bad size: " << value << "\n";
                return 1;
            }
        } else if (arg == "--disk-path" && next(i, value)) {
            config.store.disk_path = value;
        } else if (arg == "--disk-capacity" && next(i, value)) {
            if (!ParseSize(value, config.store.disk_capacity)) {
                std::cerr << "bad size: " << value << "\n";
                return 1;
            }
        } else if (arg == "--bucket-bytes" && next(i, value)) {
            if (!ParseSize(value, config.store.disk_bucket_bytes)) {
                std::cerr << "bad size: " << value << "\n";
                return 1;
            }
        } else if (arg == "--disk-high-watermark" && next(i, value)) {
            if (!ParseDouble(value, config.store.disk_high_watermark)) {
                std::cerr << "bad ratio: " << value << "\n";
                return 1;
            }
        } else if (arg == "--disk-low-watermark" && next(i, value)) {
            if (!ParseDouble(value, config.store.disk_low_watermark)) {
                std::cerr << "bad ratio: " << value << "\n";
                return 1;
            }
        } else if (arg == "--segments" && next(i, value)) {
            config.store.segment_count =
                std::strtoul(value.c_str(), nullptr, 10);
        } else if (arg == "--transfer-threads" && next(i, value)) {
            config.store.transfer_threads =
                std::strtoul(value.c_str(), nullptr, 10);
        } else if (arg == "--lease-ttl-ms" && next(i, value)) {
            config.store.lease_ttl_ms =
                static_cast<uint32_t>(std::strtoul(value.c_str(), nullptr, 10));
        } else if (arg == "--high-watermark" && next(i, value)) {
            if (!ParseDouble(value, config.store.eviction_high_watermark)) {
                std::cerr << "bad ratio: " << value << "\n";
                return 1;
            }
        } else if (arg == "--low-watermark" && next(i, value)) {
            if (!ParseDouble(value, config.store.eviction_low_watermark)) {
                std::cerr << "bad ratio: " << value << "\n";
                return 1;
            }
        } else if (arg == "--eviction-policy" && next(i, value)) {
            if (value == "lru") {
                config.store.eviction_policy =
                    kvstore::EvictionPolicyKind::kLru;
            } else if (value == "frequency") {
                config.store.eviction_policy =
                    kvstore::EvictionPolicyKind::kFrequency;
            } else {
                std::cerr << "unknown eviction policy: " << value << "\n";
                return 1;
            }
        } else if (arg == "--placement" && next(i, value)) {
            if (value == "random") {
                config.store.placement_policy =
                    kvstore::PlacementPolicyKind::kRandom;
            } else if (value == "free-ratio-first") {
                config.store.placement_policy =
                    kvstore::PlacementPolicyKind::kFreeRatioFirst;
            } else if (value == "local-first") {
                config.store.placement_policy =
                    kvstore::PlacementPolicyKind::kLocalFirst;
            } else {
                std::cerr << "unknown placement policy: " << value << "\n";
                return 1;
            }
        } else {
            std::cerr << "unknown option: " << arg << "\n";
            return 1;
        }
    }
    return 0;
}

int StatusFor(ErrorCode code) {
    switch (code) {
        case ErrorCode::kKeyNotFound:
            return 404;
        case ErrorCode::kObjectPinned:
            return 409;
        case ErrorCode::kNoMemory:
            return 507;
        case ErrorCode::kObjectTooLarge:
        case ErrorCode::kBufferTooSmall:
            return 413;
        case ErrorCode::kInvalidArgument:
            return 400;
        case ErrorCode::kNotEnoughSegments:
            return 400;
        case ErrorCode::kChecksumMismatch:
            return 500;
        case ErrorCode::kUnavailable:
            return 503;
        case ErrorCode::kInternal:
        case ErrorCode::kIoError:
            return 500;
    }
    return 500;
}

HttpResponse HandleKey(Store& store, const HttpRequest& request,
                       const std::string& key) {
    if (key.empty()) {
        return HttpResponse::Error(400, "empty key");
    }
    if (request.method == "PUT") {
        Expected<void, ErrorCode> put = store.Put(key, request.body);
        if (!put) {
            return HttpResponse::Error(
                StatusFor(put.error()),
                std::string(kvstore::ToString(put.error())));
        }
        return HttpResponse::Json("{\"status\":\"ok\"}");
    }
    if (request.method == "GET") {
        Expected<std::string, ErrorCode> value = store.Get(key);
        if (!value) {
            return HttpResponse::Error(
                StatusFor(value.error()),
                std::string(kvstore::ToString(value.error())));
        }
        return HttpResponse::OctetStream(std::move(value).value());
    }
    if (request.method == "DELETE") {
        Expected<void, ErrorCode> removed = store.Remove(key);
        if (!removed) {
            return HttpResponse::Error(
                StatusFor(removed.error()),
                std::string(kvstore::ToString(removed.error())));
        }
        return HttpResponse::Json("{\"status\":\"ok\"}");
    }
    return HttpResponse::Error(405, "method not allowed");
}

Json ObjectsJson(Store& store, const HttpRequest& request) {
    size_t limit = 200;
    const std::string limit_text = request.Query("limit");
    if (!limit_text.empty()) {
        limit =
            static_cast<size_t>(std::strtoul(limit_text.c_str(), nullptr, 10));
    }
    const int64_t now = kvstore::NowNs();
    Json array = Json::Array();
    for (const kvstore::ObjectInfo& info :
         store.List(request.Query("prefix"), limit)) {
        Json item = Json::Object();
        item["key"] = info.key;
        item["size"] = info.size;
        item["replicas"] = info.replica_count;
        item["age_seconds"] = static_cast<double>(now - info.created_ns) / 1e9;
        item["seconds_since_access"] =
            static_cast<double>(now - info.last_access_ns) / 1e9;
        item["lease_remaining_ms"] =
            info.lease_deadline_ns == 0 || info.lease_deadline_ns <= now
                ? 0
                : static_cast<double>(info.lease_deadline_ns - now) / 1e6;
        item["hard_pinned"] = info.hard_pinned;
        item["in_memory"] = info.in_memory;
        item["on_disk"] = info.on_disk;
        array.Push(std::move(item));
    }
    return array;
}

std::string StatsJson(Store& store, Clock::time_point start) {
    const kvstore::StoreOptions& options = store.options();
    const kvstore::StoreStats stats = store.Stats();

    Json config = Json::Object();
    config["capacity_bytes"] = options.capacity;
    config["segment_count"] = options.segment_count;
    config["min_block_size"] = options.min_block_size;
    config["zone_bytes"] = options.zone_bytes;
    config["lease_ttl_ms"] = static_cast<uint64_t>(options.lease_ttl_ms);
    config["eviction_policy"] =
        options.eviction_policy == kvstore::EvictionPolicyKind::kLru
            ? "lru"
            : "frequency";
    config["placement_policy"] =
        options.placement_policy == kvstore::PlacementPolicyKind::kRandom
            ? "random"
            : (options.placement_policy ==
                       kvstore::PlacementPolicyKind::kLocalFirst
                   ? "local-first"
                   : "free-ratio-first");
    config["eviction_high_watermark"] = options.eviction_high_watermark;
    config["eviction_low_watermark"] = options.eviction_low_watermark;
    config["enable_checksum"] = options.enable_checksum;
    config["disk_path"] = options.disk_path;
    config["disk_capacity_bytes"] = options.disk_capacity;
    config["disk_bucket_bytes"] = options.disk_bucket_bytes;
    config["disk_high_watermark"] = options.disk_high_watermark;
    config["disk_low_watermark"] = options.disk_low_watermark;

    Json state = Json::Object();
    state["objects"] = stats.objects;
    state["capacity_bytes"] = stats.capacity_bytes;
    state["used_bytes"] = stats.used_bytes;
    state["logical_bytes"] = stats.logical_bytes;
    state["hits"] = stats.hits;
    state["misses"] = stats.misses;
    state["hit_rate"] = stats.hit_rate;
    state["evicted_objects"] = stats.evicted_objects;
    state["disk_objects"] = stats.disk_objects;
    state["disk_used_bytes"] = stats.disk_used_bytes;
    state["disk_capacity_bytes"] = stats.disk_capacity_bytes;
    state["disk_hits"] = stats.disk_hits;
    state["disk_evicted_objects"] = stats.disk_evicted_objects;
    state["offload_pending"] = stats.offload_pending;

    Json segments = Json::Array();
    for (const kvstore::SegmentInfo& segment : stats.segments) {
        Json item = Json::Object();
        item["id"] = segment.id;
        item["name"] = segment.name;
        item["host_id"] = segment.host_id;
        item["capacity"] = segment.capacity;
        item["used"] = segment.used;
        item["largest_free_region"] = segment.largest_free_region;
        item["max_object_size"] = segment.max_object_size;
        item["huge_pages"] = segment.huge_pages;
        segments.Push(std::move(item));
    }

    Json top = Json::Object();
    top["uptime_seconds"] =
        std::chrono::duration<double>(Clock::now() - start).count();
    top["config"] = std::move(config);
    top["stats"] = std::move(state);
    top["segments"] = std::move(segments);
    std::string out = top.Dump();
    // The registry renders its own object; splice it in as the last member.
    out.pop_back();
    out.append(",\"metrics\":");
    out.append(store.metrics().registry.ToJson());
    out.push_back('}');
    return out;
}

HttpResponse Handle(Store& store, const HttpRequest& request,
                    Clock::time_point start) {
    const std::string& path = request.path;
    if (request.method == "GET") {
        if (path == "/" || path == "/index.html") {
            return HttpResponse::Html(std::string(kvstore::web::kIndexHtml));
        }
        if (path == "/app.js") {
            HttpResponse script =
                HttpResponse::Text(std::string(kvstore::web::kAppJs));
            script.content_type = "application/javascript";
            return script;
        }
        if (path == "/style.css") {
            HttpResponse style =
                HttpResponse::Text(std::string(kvstore::web::kStyleCss));
            style.content_type = "text/css; charset=utf-8";
            return style;
        }
        if (path == "/metrics") {
            store.Stats();  // refreshes the gauges
            return HttpResponse::Text(store.metrics().registry.ToPrometheus());
        }
        if (path == "/api/stats") {
            return HttpResponse::Json(StatsJson(store, start));
        }
        if (path == "/api/objects") {
            return HttpResponse::Json(ObjectsJson(store, request).Dump());
        }
    }
    constexpr std::string_view kKeyPrefix = "/api/kv/";
    if (path.starts_with(kKeyPrefix)) {
        return HandleKey(store, request, path.substr(kKeyPrefix.size()));
    }
    if (request.method == "POST" && path == "/api/evict") {
        const size_t bytes = std::strtoull(request.body.c_str(), nullptr, 10);
        const kvstore::EvictionReport report = store.EvictBytes(bytes);
        Json result = Json::Object();
        result["evicted_objects"] = report.evicted_objects;
        result["freed_bytes"] = report.freed_bytes;
        result["scanned"] = report.scanned;
        result["skipped_leased"] = report.skipped_leased;
        result["skipped_pinned"] = report.skipped_pinned;
        return HttpResponse::Json(result.Dump());
    }
    return HttpResponse::Error(404, "not found");
}

}  // namespace

int main(int argc, char** argv) {
    Config config;
    const int parsed = ParseArgs(argc, argv, config);
    if (parsed == 2) {
        PrintUsage();
        return 0;
    }
    if (parsed != 0) {
        PrintUsage();
        return 1;
    }

    std::signal(SIGINT, OnSignal);
    std::signal(SIGTERM, OnSignal);

    Expected<std::unique_ptr<Store>, std::string> store =
        Store::Create(config.store);
    if (!store) {
        std::cerr << "kvstore_server: " << store.error() << "\n";
        return 1;
    }
    const Clock::time_point start = Clock::now();
    kvstore::Counter http_requests(store.value()->mutable_metrics().registry,
                                   "kvstore_http_requests_total",
                                   "HTTP requests served.");

    kvstore::HttpServer server(
        [&store, &http_requests, &start](const HttpRequest& request) {
            http_requests.Increment();
            return Handle(*store.value(), request, start);
        });
    Expected<void, std::string> started = server.Start(config.port);
    if (!started) {
        std::cerr << "kvstore_server: " << started.error() << "\n";
        return 1;
    }

    const kvstore::StoreStats stats = store.value()->Stats();
    std::cout << "kvstore server\n"
              << "  dashboard : http://localhost:" << server.port() << "/\n"
              << "  metrics   : http://localhost:" << server.port()
              << "/metrics\n"
              << "  capacity  : " << stats.capacity_bytes << " bytes in "
              << stats.segments.size() << " segment(s)\n"
              << (config.store.disk_path.empty()
                      ? "  disk tier : off\n"
                      : "  disk tier : " + config.store.disk_path + ", " +
                            std::to_string(stats.disk_capacity_bytes) +
                            " bytes\n")
              << "  policy    : eviction="
              << (config.store.eviction_policy ==
                          kvstore::EvictionPolicyKind::kLru
                      ? "lru"
                      : "frequency")
              << " placement=" <<
        [&config] {
            switch (config.store.placement_policy) {
                case kvstore::PlacementPolicyKind::kRandom:
                    return "random";
                case kvstore::PlacementPolicyKind::kLocalFirst:
                    return "local-first";
                case kvstore::PlacementPolicyKind::kFreeRatioFirst:
                    return "free-ratio-first";
            }
            return "";
        }() << "\n"
              << "press Ctrl-C to stop\n";

    while (!g_stop.load()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }
    std::cout << "stopping\n";
    server.Stop();
    return 0;
}
