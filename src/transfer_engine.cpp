#include "kvstore/transfer_engine.h"

#include <algorithm>
#include <cstring>
#include <future>
#include <vector>

#include "kvstore/segment.h"
#include "kvstore/thread_pool.h"

namespace kvstore {

namespace {

// Batches below this size are cheaper to copy inline than to hand out.
constexpr size_t kParallelBatchBytes = 8U << 20;

uint8_t* Resolve(const SegmentRegistry& registry,
                 const ReplicaDescriptor& replica) {
    const std::span<const std::shared_ptr<Segment>> segments = registry.All();
    if (replica.segment_id >= segments.size()) {
        return nullptr;
    }
    const Segment& segment = *segments[replica.segment_id];
    if (replica.offset + replica.size > segment.size()) {
        return nullptr;
    }
    return segment.Resolve(replica.offset);
}

size_t TotalSize(std::span<MutableSlice> slices) {
    size_t total = 0;
    for (const auto& slice : slices) {
        total += slice.size;
    }
    return total;
}

// Copies `requests` in order. A large batch is split into contiguous groups
// that run on the worker threads; the last group runs on the calling thread
// so that it does useful work instead of waiting.
template <typename Request, typename SizeOf, typename CopyOne>
Expected<void, ErrorCode> RunBatch(std::span<const Request> requests,
                                   ThreadPool* workers, SizeOf size_of,
                                   CopyOne copy_one) {
    size_t total = 0;
    for (const auto& request : requests) {
        total += size_of(request);
    }
    if (workers == nullptr || requests.size() < 2 ||
        total < kParallelBatchBytes) {
        for (const auto& request : requests) {
            Expected<void, ErrorCode> result = copy_one(request);
            if (!result) {
                return result;
            }
        }
        return {};
    }

    const size_t groups = std::min(workers->thread_count(), requests.size());
    const size_t per_group = (requests.size() + groups - 1) / groups;
    std::vector<std::future<Expected<void, ErrorCode>>> pending;
    pending.reserve(groups - 1);
    for (size_t first = 0; first < requests.size(); first += per_group) {
        const size_t last = std::min(first + per_group, requests.size());
        auto run = [requests, first, last, size_of, copy_one]() {
            return RunBatch(requests.subspan(first, last - first), nullptr,
                            size_of, copy_one);
        };
        if (last == requests.size()) {
            Expected<void, ErrorCode> result = run();
            if (!result) {
                return result;
            }
            continue;
        }
        // The pool takes copyable callables; a packaged_task is move-only,
        // so it travels behind a shared_ptr.
        auto task =
            std::make_shared<std::packaged_task<Expected<void, ErrorCode>()>>(
                run);
        pending.push_back(task->get_future());
        workers->Submit([task]() { (*task)(); });
    }
    for (auto& future : pending) {
        Expected<void, ErrorCode> result = future.get();
        if (!result) {
            return result;
        }
    }
    return {};
}

}  // namespace

Expected<void, ErrorCode> TransferEngine::WriteBatch(
    std::span<const WriteRequest> requests) {
    for (const auto& request : requests) {
        Expected<void, ErrorCode> result = Write(request);
        if (!result) {
            return result;
        }
    }
    return {};
}

Expected<void, ErrorCode> TransferEngine::ReadBatch(
    std::span<const ReadRequest> requests) {
    for (const auto& request : requests) {
        Expected<void, ErrorCode> result = Read(request);
        if (!result) {
            return result;
        }
    }
    return {};
}

LocalTransferEngine::LocalTransferEngine(const SegmentRegistry& registry,
                                         size_t threads)
    : registry_(registry) {
    if (threads > 1) {
        workers_ = std::make_unique<ThreadPool>(threads);
    }
}

LocalTransferEngine::~LocalTransferEngine() = default;

Expected<void, ErrorCode> LocalTransferEngine::Write(
    const WriteRequest& request) {
    if (TotalSize(request.source) != request.destination.size) {
        return Unexpected(ErrorCode::kInvalidArgument);
    }
    uint8_t* target = Resolve(registry_, request.destination);
    if (target == nullptr) {
        return Unexpected(ErrorCode::kInvalidArgument);
    }
    for (const auto& slice : request.source) {
        std::memcpy(target, slice.data, slice.size);
        target += slice.size;
    }
    return {};
}

Expected<void, ErrorCode> LocalTransferEngine::Read(
    const ReadRequest& request) {
    if (TotalSize(request.destination) != request.source.size) {
        return Unexpected(ErrorCode::kInvalidArgument);
    }
    uint8_t* source = Resolve(registry_, request.source);
    if (source == nullptr) {
        return Unexpected(ErrorCode::kInvalidArgument);
    }
    for (const auto& slice : request.destination) {
        std::memcpy(slice.data, source, slice.size);
        source += slice.size;
    }
    return {};
}

Expected<void, ErrorCode> LocalTransferEngine::WriteBatch(
    std::span<const WriteRequest> requests) {
    return RunBatch(
        requests, workers_.get(),
        [](const WriteRequest& request) { return request.destination.size; },
        [this](const WriteRequest& request) { return Write(request); });
}

Expected<void, ErrorCode> LocalTransferEngine::ReadBatch(
    std::span<const ReadRequest> requests) {
    return RunBatch(
        requests, workers_.get(),
        [](const ReadRequest& request) { return request.source.size; },
        [this](const ReadRequest& request) { return Read(request); });
}

}  // namespace kvstore
