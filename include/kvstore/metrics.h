#pragma once

// Metrics without a dependency: counters, gauges and histograms that any
// thread can update, rendered as Prometheus text or JSON. Every metric
// registers itself with a MetricRegistry at construction, so the store
// declares its metrics as plainly as it declares its configuration.

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace kvstore {

class MetricRegistry;

namespace detail {

class MetricBase {
public:
    MetricBase(MetricRegistry& registry, std::string_view name,
               std::string_view help, std::string_view type);
    virtual ~MetricBase();

    MetricBase(const MetricBase&) = delete;
    MetricBase& operator=(const MetricBase&) = delete;

    const std::string& name() const { return name_; }
    virtual void WritePrometheus(std::string& out) const = 0;
    virtual void WriteJson(std::string& out) const = 0;

protected:
    void WriteHeader(std::string& out) const;

private:
    MetricRegistry& registry_;
    std::string name_;
    std::string help_;
    std::string type_;
};

}  // namespace detail

// Metrics that every operation touches sit on their own cache lines, so
// that threads incrementing different counters do not share one.
class alignas(64) Counter final : public detail::MetricBase {
public:
    Counter(MetricRegistry& registry, std::string_view name,
            std::string_view help)
        : detail::MetricBase(registry, name, help, "counter") {}

    void Increment(uint64_t amount = 1) {
        value_.fetch_add(amount, std::memory_order_relaxed);
    }

    uint64_t value() const { return value_.load(std::memory_order_relaxed); }

    void WritePrometheus(std::string& out) const override;
    void WriteJson(std::string& out) const override;

private:
    std::atomic<uint64_t> value_{0};
};

class alignas(64) Gauge final : public detail::MetricBase {
public:
    Gauge(MetricRegistry& registry, std::string_view name,
          std::string_view help)
        : detail::MetricBase(registry, name, help, "gauge") {}

    void Set(int64_t value) { value_.store(value, std::memory_order_relaxed); }
    void Add(int64_t amount) {
        value_.fetch_add(amount, std::memory_order_relaxed);
    }
    int64_t value() const { return value_.load(std::memory_order_relaxed); }

    void WritePrometheus(std::string& out) const override;
    void WriteJson(std::string& out) const override;

private:
    std::atomic<int64_t> value_{0};
};

class alignas(64) Histogram final : public detail::MetricBase {
public:
    Histogram(MetricRegistry& registry, std::string_view name,
              std::string_view help, std::span<const double> upper_bounds);

    void Observe(double value);
    uint64_t count() const { return count_.load(std::memory_order_relaxed); }
    double sum() const {
        return static_cast<double>(sum_ns_.load(std::memory_order_relaxed)) *
               1e-9;
    }

    // Value at `quantile` (0..1), interpolated within its bucket.
    double Percentile(double quantile) const;

    const std::vector<double>& upper_bounds() const { return bounds_; }
    std::vector<uint64_t> bucket_counts() const;

    void WritePrometheus(std::string& out) const override;
    void WriteJson(std::string& out) const override;

private:
    const std::vector<double> bounds_;
    std::vector<std::atomic<uint64_t>> counts_;
    std::atomic<uint64_t> count_{0};
    // Nanoseconds rather than seconds, so that the sum is one fetch_add
    // instead of a compare-and-swap loop under contention.
    std::atomic<uint64_t> sum_ns_{0};
};

// Upper bounds for latency histograms: 1 us, 2 us, ... doubling to 1 s.
std::vector<double> LatencyBounds();

class MetricRegistry {
public:
    MetricRegistry() = default;
    MetricRegistry(const MetricRegistry&) = delete;
    MetricRegistry& operator=(const MetricRegistry&) = delete;

    // Prometheus exposition format.
    std::string ToPrometheus() const;
    // One JSON object: {"name": {...}, ...}.
    std::string ToJson() const;

private:
    friend class detail::MetricBase;
    void Register(detail::MetricBase* metric);
    void Unregister(detail::MetricBase* metric);

    mutable std::mutex mutex_;
    std::vector<detail::MetricBase*> metrics_;
};

// The metrics of one store, with the names the dashboard reads.
struct StoreMetrics {
    MetricRegistry registry;

    Counter puts{registry, "kvstore_put_total", "Objects written."};
    Counter put_bytes{registry, "kvstore_put_bytes_total",
                      "Logical bytes written."};
    Counter gets{registry, "kvstore_get_total", "Objects read."};
    Counter hits{registry, "kvstore_get_hits_total",
                 "Reads that found the object."};
    Counter misses{registry, "kvstore_get_misses_total",
                   "Reads that did not find the object."};
    Counter get_bytes{registry, "kvstore_get_bytes_total",
                      "Logical bytes read."};
    Counter removes{registry, "kvstore_remove_total", "Objects removed."};
    Counter checksum_failures{registry, "kvstore_checksum_failures_total",
                              "Reads whose data failed the CRC check."};
    Counter errors{registry, "kvstore_errors_total",
                   "Operations that returned an error."};
    Counter eviction_runs{registry, "kvstore_eviction_runs_total",
                          "Passes of the evictor."};
    Counter evicted_objects{registry, "kvstore_evicted_objects_total",
                            "Objects removed to free memory."};
    Counter evicted_bytes{registry, "kvstore_evicted_bytes_total",
                          "Bytes removed to free memory."};
    Counter eviction_scanned{registry, "kvstore_eviction_scanned_total",
                             "Objects the evictor examined."};

    Counter offloads{registry, "kvstore_offload_total",
                     "Objects written to the disk tier."};
    Counter offload_bytes{registry, "kvstore_offload_bytes_total",
                          "Value bytes written to the disk tier."};
    Counter offload_dropped{registry, "kvstore_offload_dropped_total",
                            "Objects left without a disk copy: too many "
                            "bytes waiting, or the disk tier is full."};
    Counter offload_superseded{registry, "kvstore_offload_superseded_total",
                               "Copies not written, because the key was "
                               "overwritten since the put."};
    Counter disk_hits{registry, "kvstore_get_disk_hits_total",
                      "Reads that found the object on disk."};
    Gauge offload_pending{registry, "kvstore_offload_pending_objects",
                          "Objects waiting for their disk copy."};
    Counter disk_errors{registry, "kvstore_disk_errors_total",
                        "Disk operations that failed."};
    Counter disk_evicted_objects{registry, "kvstore_disk_evicted_objects_total",
                                 "Objects lost with an evicted disk bucket."};
    Counter disk_evicted_bytes{registry, "kvstore_disk_evicted_bytes_total",
                               "Bytes freed by disk bucket eviction."};

    Gauge objects{registry, "kvstore_objects", "Objects in the table."};
    Gauge used_bytes{registry, "kvstore_used_bytes",
                     "Bytes allocated in all segments."};
    Gauge capacity_bytes{registry, "kvstore_capacity_bytes",
                         "Bytes in all segments."};
    Gauge disk_objects{registry, "kvstore_disk_objects",
                       "Objects with a copy on the disk tier."};
    Gauge disk_used_bytes{registry, "kvstore_disk_used_bytes",
                          "Bytes in the disk tier's bucket files."};
    Gauge disk_capacity_bytes{registry, "kvstore_disk_capacity_bytes",
                              "Bytes the disk tier may fill."};

    Histogram put_latency{registry, "kvstore_put_seconds", "Time a put took.",
                          LatencyBounds()};
    Histogram get_latency{registry, "kvstore_get_seconds", "Time a get took.",
                          LatencyBounds()};
};

}  // namespace kvstore
