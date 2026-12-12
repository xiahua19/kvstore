#pragma once

// The data plane: it moves bytes between caller buffers and replicas.
// Everything above it works with replica descriptors, never with pointers
// into segments, which is what lets the store change its transport.
//
// LocalTransferEngine copies inside this process. A distributed version
// implements the same four operations over an RDMA or TCP transport, using
// the segment id to find the remote endpoint and the offset as the remote
// address, and overrides the batch operations to submit one batch per
// destination segment as Mooncake's Transfer Engine does.

#include <cstdint>
#include <memory>
#include <span>
#include <string_view>

#include "kvstore/error.h"
#include "kvstore/expected.h"
#include "kvstore/segment.h"
#include "kvstore/slice.h"

namespace kvstore {

struct WriteRequest {
    ReplicaDescriptor destination;
    std::span<const Slice> source;
};

struct ReadRequest {
    ReplicaDescriptor source;
    std::span<MutableSlice> destination;
};

class TransferEngine {
public:
    virtual ~TransferEngine() = default;

    // Copies `source` into the replica. The slices must total the replica's
    // size, or the result is kInvalidArgument.
    virtual Expected<void, ErrorCode> Write(const WriteRequest& request) = 0;

    // Copies the replica into `destination`, whose slices must total the
    // replica's size.
    virtual Expected<void, ErrorCode> Read(const ReadRequest& request) = 0;

    // Copies every request. The default applies the single-request
    // operation in order and stops at the first failure.
    virtual Expected<void, ErrorCode> WriteBatch(
        std::span<const WriteRequest> requests);
    virtual Expected<void, ErrorCode> ReadBatch(
        std::span<const ReadRequest> requests);

    virtual std::string_view name() const = 0;
};

class SegmentRegistry;
class ThreadPool;

class LocalTransferEngine final : public TransferEngine {
public:
    // With `threads` greater than one, a batch of at least two copies that
    // totals 8 MiB or more is split over that many worker threads.
    explicit LocalTransferEngine(const SegmentRegistry& registry,
                                 size_t threads = 1);
    ~LocalTransferEngine() override;

    Expected<void, ErrorCode> Write(const WriteRequest& request) override;
    Expected<void, ErrorCode> Read(const ReadRequest& request) override;
    Expected<void, ErrorCode> WriteBatch(
        std::span<const WriteRequest> requests) override;
    Expected<void, ErrorCode> ReadBatch(
        std::span<const ReadRequest> requests) override;
    std::string_view name() const override { return "local"; }

private:
    const SegmentRegistry& registry_;
    std::unique_ptr<ThreadPool> workers_;
};

}  // namespace kvstore
