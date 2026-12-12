#include "kvstore/metrics.h"

#include <algorithm>
#include <cstdio>

namespace kvstore {

namespace {

void Append(std::string& out, std::string_view text) {
    out.append(text);
}

void AppendNumber(std::string& out, double value) {
    char buffer[32];
    std::snprintf(buffer, sizeof(buffer), "%g", value);
    out.append(buffer);
}

}  // namespace

namespace detail {

MetricBase::MetricBase(MetricRegistry& registry, std::string_view name,
                       std::string_view help, std::string_view type)
    : registry_(registry), name_(name), help_(help), type_(type) {
    registry_.Register(this);
}

MetricBase::~MetricBase() {
    registry_.Unregister(this);
}

void MetricBase::WriteHeader(std::string& out) const {
    Append(out, "# HELP ");
    Append(out, name_);
    Append(out, " ");
    Append(out, help_);
    Append(out, "\n# TYPE ");
    Append(out, name_);
    Append(out, " ");
    Append(out, type_);
    Append(out, "\n");
}

}  // namespace detail

void MetricRegistry::Register(detail::MetricBase* metric) {
    std::lock_guard<std::mutex> lock(mutex_);
    metrics_.push_back(metric);
}

void MetricRegistry::Unregister(detail::MetricBase* metric) {
    std::lock_guard<std::mutex> lock(mutex_);
    metrics_.erase(std::remove(metrics_.begin(), metrics_.end(), metric),
                   metrics_.end());
}

std::string MetricRegistry::ToPrometheus() const {
    std::vector<detail::MetricBase*> snapshot;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        snapshot = metrics_;
    }
    std::string out;
    for (const auto* metric : snapshot) {
        metric->WritePrometheus(out);
    }
    return out;
}

std::string MetricRegistry::ToJson() const {
    std::vector<detail::MetricBase*> snapshot;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        snapshot = metrics_;
    }
    std::string out = "{";
    for (size_t i = 0; i < snapshot.size(); ++i) {
        if (i > 0) {
            out.push_back(',');
        }
        out.push_back('"');
        out.append(snapshot[i]->name());
        out.append("\":");
        snapshot[i]->WriteJson(out);
    }
    out.push_back('}');
    return out;
}

void Counter::WritePrometheus(std::string& out) const {
    WriteHeader(out);
    Append(out, name());
    Append(out, " ");
    AppendNumber(out, static_cast<double>(value()));
    out.push_back('\n');
}

void Counter::WriteJson(std::string& out) const {
    Append(out, "{\"type\":\"counter\",\"value\":");
    AppendNumber(out, static_cast<double>(value()));
    out.push_back('}');
}

void Gauge::WritePrometheus(std::string& out) const {
    WriteHeader(out);
    Append(out, name());
    Append(out, " ");
    AppendNumber(out, static_cast<double>(value()));
    out.push_back('\n');
}

void Gauge::WriteJson(std::string& out) const {
    Append(out, "{\"type\":\"gauge\",\"value\":");
    AppendNumber(out, static_cast<double>(value()));
    out.push_back('}');
}

std::vector<double> LatencyBounds() {
    std::vector<double> bounds;
    // 1us, 2us, ... 512ms as powers of two, then 1s.
    double bound = 1e-6;
    for (int i = 0; i < 20; ++i, bound *= 2.0) {
        bounds.push_back(bound);
    }
    bounds.push_back(1.0);
    return bounds;
}

Histogram::Histogram(MetricRegistry& registry, std::string_view name,
                     std::string_view help,
                     std::span<const double> upper_bounds)
    : detail::MetricBase(registry, name, help, "histogram"),
      bounds_(upper_bounds.begin(), upper_bounds.end()),
      counts_(bounds_.size() + 1) {}

void Histogram::Observe(double value) {
    // Linear search: latency histograms have about twenty buckets, which is
    // faster than a binary search with branch misprediction.
    size_t index = bounds_.size();
    for (size_t i = 0; i < bounds_.size(); ++i) {
        if (value <= bounds_[i]) {
            index = i;
            break;
        }
    }
    counts_[index].fetch_add(1, std::memory_order_relaxed);
    count_.fetch_add(1, std::memory_order_relaxed);
    sum_ns_.fetch_add(static_cast<uint64_t>(std::max(0.0, value) * 1e9),
                      std::memory_order_relaxed);
}

std::vector<uint64_t> Histogram::bucket_counts() const {
    std::vector<uint64_t> counts(bounds_.size() + 1);
    for (size_t i = 0; i <= bounds_.size(); ++i) {
        counts[i] = counts_[i].load(std::memory_order_relaxed);
    }
    return counts;
}

double Histogram::Percentile(double quantile) const {
    const uint64_t total = count();
    if (total == 0) {
        return 0.0;
    }
    quantile = std::clamp(quantile, 0.0, 1.0);
    const uint64_t target = std::max<uint64_t>(
        1, static_cast<uint64_t>(quantile * static_cast<double>(total)));
    uint64_t seen = 0;
    for (size_t i = 0; i <= bounds_.size(); ++i) {
        const uint64_t in_bucket = counts_[i].load(std::memory_order_relaxed);
        if (seen + in_bucket < target) {
            seen += in_bucket;
            continue;
        }
        const double lower = i == 0 ? 0.0 : bounds_[i - 1];
        if (i == bounds_.size()) {
            return bounds_.back();
        }
        const double fraction =
            static_cast<double>(target - seen) / static_cast<double>(in_bucket);
        return lower + fraction * (bounds_[i] - lower);
    }
    return bounds_.back();
}

void Histogram::WritePrometheus(std::string& out) const {
    WriteHeader(out);
    uint64_t cumulative = 0;
    for (size_t i = 0; i < bounds_.size(); ++i) {
        cumulative += counts_[i].load(std::memory_order_relaxed);
        Append(out, name());
        Append(out, "_bucket{le=\"");
        AppendNumber(out, bounds_[i]);
        Append(out, "\"} ");
        AppendNumber(out, static_cast<double>(cumulative));
        out.push_back('\n');
    }
    cumulative += counts_[bounds_.size()].load(std::memory_order_relaxed);
    Append(out, name());
    Append(out, "_bucket{le=\"+Inf\"} ");
    AppendNumber(out, static_cast<double>(cumulative));
    Append(out, "\n");
    Append(out, name());
    Append(out, "_sum ");
    AppendNumber(out, sum());
    Append(out, "\n");
    Append(out, name());
    Append(out, "_count ");
    AppendNumber(out, static_cast<double>(cumulative));
    out.push_back('\n');
}

void Histogram::WriteJson(std::string& out) const {
    Append(out, "{\"type\":\"histogram\",\"count\":");
    AppendNumber(out, static_cast<double>(count()));
    Append(out, ",\"sum\":");
    AppendNumber(out, sum());
    Append(out, ",\"mean\":");
    AppendNumber(out,
                 count() == 0 ? 0.0 : sum() / static_cast<double>(count()));
    Append(out, ",\"p50\":");
    AppendNumber(out, Percentile(0.50));
    Append(out, ",\"p90\":");
    AppendNumber(out, Percentile(0.90));
    Append(out, ",\"p99\":");
    AppendNumber(out, Percentile(0.99));
    Append(out, ",\"p999\":");
    AppendNumber(out, Percentile(0.999));
    out.push_back('}');
}

}  // namespace kvstore
