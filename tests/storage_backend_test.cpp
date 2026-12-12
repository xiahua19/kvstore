#include <array>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "kvstore/crc32c.h"
#include "kvstore/storage_backend.h"
#include "test_util.h"

namespace {

using kvstore::DiskEntry;
using kvstore::ErrorCode;
using kvstore::Expected;
using kvstore::RestoredRecord;
using kvstore::Slice;
using kvstore::StorageBackend;
using kvstore::StorageBackendOptions;

std::span<uint8_t> Bytes(std::string& text) {
    return {reinterpret_cast<uint8_t*>(text.data()), text.size()};
}

std::unique_ptr<StorageBackend> Open(const std::string& path, size_t capacity,
                                     size_t bucket_bytes,
                                     std::vector<RestoredRecord>& restored) {
    StorageBackendOptions options;
    options.path = path;
    options.capacity = capacity;
    options.bucket_bytes = bucket_bytes;
    Expected<std::unique_ptr<StorageBackend>, std::string> backend =
        StorageBackend::Create(options, restored);
    KV_EXPECT(backend);
    if (!backend) {
        return nullptr;
    }
    return std::move(backend).value();
}

KVTEST(StorageBackendWritesAndReadsRecords) {
    kvtest::TempDir dir("backend");
    std::vector<RestoredRecord> restored;
    std::unique_ptr<StorageBackend> backend =
        Open(dir.path(), 1 << 20, 64 << 10, restored);
    KV_EXPECT_EQ(restored.size(), size_t{0});

    // A value may be scattered over several slices.
    const std::string a = "hello ";
    const std::string b = "world";
    const std::array<Slice, 2> value{Slice(a), Slice(b)};
    const uint32_t checksum = kvstore::Crc32c(0, value);
    const Expected<DiskEntry, ErrorCode> entry =
        backend->Append("key", value, checksum, 2);
    KV_EXPECT(entry);
    KV_EXPECT_EQ(entry->size, uint32_t{11});
    KV_EXPECT_EQ(entry->replica_count, uint32_t{2});
    std::string buffer(11, '\0');
    KV_EXPECT(backend->Read(*entry, Bytes(buffer)));
    KV_EXPECT_EQ(buffer, std::string("hello world"));
    // [header][value][key], all on disk.
    KV_EXPECT_EQ(backend->stats().used_bytes, size_t{20 + 11 + 3});

    std::string small(10, '\0');
    KV_EXPECT_ERR(backend->Read(*entry, Bytes(small)),
                  ErrorCode::kBufferTooSmall);

    // A record is checked against the CRC it was written with, whatever
    // the store's checksum setting was.
    const Expected<DiskEntry, ErrorCode> corrupt =
        backend->Append("bad", value, checksum ^ 1U, 1);
    KV_EXPECT(corrupt);
    KV_EXPECT_ERR(backend->Read(*corrupt, Bytes(buffer)),
                  ErrorCode::kChecksumMismatch);
    KV_EXPECT(backend->stats().last_error.find("offset") != std::string::npos);
}

// Records go to the bucket being filled until it is full, and when the disk
// tier is full the bucket that was filled first is evicted as a whole.
KVTEST(StorageBackendEvictsTheOldestBucketWhenTheDiskIsFull) {
    kvtest::TempDir dir("backend-full");
    std::vector<RestoredRecord> restored;
    std::unique_ptr<StorageBackend> backend =
        Open(dir.path(), 8192, 4096, restored);

    // Two records of 20 + 1500 + 5 bytes fit in a bucket of 4096, and two
    // full buckets plus the one being filled stay within 8192 bytes.
    const std::string value(1500, 'v');
    const uint32_t checksum = kvstore::Crc32c(0, value.data(), value.size());
    const std::array<Slice, 1> slices{Slice(value)};
    std::array<DiskEntry, 8> entries;
    for (size_t i = 0; i < entries.size(); ++i) {
        const Expected<DiskEntry, ErrorCode> entry =
            backend->Append("key-" + std::to_string(i), slices, checksum, 1);
        KV_EXPECT(entry);
        entries[i] = std::move(entry).value();
    }
    const kvstore::StorageBackendStats stats = backend->stats();
    KV_EXPECT_EQ(stats.used_bytes, size_t{6 * (20 + 1500 + 5)});
    KV_EXPECT_EQ(stats.buckets, size_t{3});
    KV_EXPECT_EQ(stats.evicted_buckets, uint64_t{1});
    KV_EXPECT_EQ(stats.evicted_bytes, uint64_t{2 * (20 + 1500 + 5)});
    KV_EXPECT(entries[0].bucket->evicted);

    std::string buffer(1500, '\0');
    KV_EXPECT_ERR(backend->Read(entries[0], Bytes(buffer)),
                  ErrorCode::kKeyNotFound);
    KV_EXPECT_ERR(backend->Read(entries[1], Bytes(buffer)),
                  ErrorCode::kKeyNotFound);
    for (size_t i = 2; i < entries.size(); ++i) {
        KV_EXPECT(backend->Read(entries[i], Bytes(buffer)));
        KV_EXPECT_EQ(buffer, value);
    }

    // Down to a limit: the two complete buckets go, the one still open
    // stays because its records could not be placed anywhere else.
    KV_EXPECT_EQ(backend->EvictTo(3000), size_t{4 * (20 + 1500 + 5)});
    KV_EXPECT_EQ(backend->stats().used_bytes, size_t{2 * (20 + 1500 + 5)});
    KV_EXPECT_EQ(backend->EvictTo(0), size_t{0});
    KV_EXPECT_ERR(backend->Read(entries[2], Bytes(buffer)),
                  ErrorCode::kKeyNotFound);
    KV_EXPECT(backend->Read(entries[7], Bytes(buffer)));
}

KVTEST(StorageBackendRestoresWhatAnEarlierRunLeft) {
    kvtest::TempDir dir("backend-restore");
    std::vector<RestoredRecord> restored;
    std::unique_ptr<StorageBackend> first =
        Open(dir.path(), 1 << 20, 64 << 10, restored);
    const std::string a = "0123456789";
    const std::string c(3000, 'c');
    KV_EXPECT(first->Append("a", std::array<Slice, 1>{Slice(a)},
                            kvstore::Crc32c(0, a.data(), a.size()), 1));
    // An empty value is a record like any other.
    const Expected<DiskEntry, ErrorCode> b =
        first->Append("b", std::array<Slice, 1>{Slice("")}, 0, 2);
    KV_EXPECT(b);
    KV_EXPECT(first->Append("c", std::array<Slice, 1>{Slice(c)},
                            kvstore::Crc32c(0, c.data(), c.size()), 1));
    // A discarded record is not indexed again, and still takes its space.
    KV_EXPECT(first->Discard(*b));
    std::string empty;
    KV_EXPECT(first->Read(*b, Bytes(empty)));
    const size_t written = first->stats().used_bytes;
    first.reset();

    // A crash in the middle of a write leaves a partial record at the end
    // of the last file, and the directory may hold files of its own.
    const std::string bucket_file = dir.path() + "/kvstore_0.bucket";
    {
        std::ofstream tail(bucket_file, std::ios::app);
        tail << "garbage";
        std::ofstream other(dir.path() + "/notes.txt");
        other << "not a bucket";
    }

    std::vector<RestoredRecord> found;
    std::unique_ptr<StorageBackend> second =
        Open(dir.path(), 1 << 20, 64 << 10, found);
    KV_EXPECT_EQ(found.size(), size_t{2});
    KV_EXPECT_EQ(found[0].key, std::string("a"));
    KV_EXPECT_EQ(found[1].key, std::string("c"));
    std::string buffer(3000, '\0');
    KV_EXPECT(second->Read(found[0].entry, Bytes(buffer)));
    KV_EXPECT_EQ(std::string_view(buffer.data(), found[0].entry.size), a);
    KV_EXPECT(second->Read(found[1].entry, Bytes(buffer)));
    KV_EXPECT_EQ(std::string_view(buffer.data(), found[1].entry.size), c);

    // The partial record is cut off, and the run continues in the file the
    // previous one stopped in, because it is not full.
    KV_EXPECT_EQ(std::filesystem::file_size(bucket_file), written);
    KV_EXPECT_EQ(second->stats().used_bytes, written);
    KV_EXPECT_EQ(second->stats().buckets, size_t{1});
    const Expected<DiskEntry, ErrorCode> next =
        second->Append("d", std::array<Slice, 1>{Slice(a)},
                       kvstore::Crc32c(0, a.data(), a.size()), 1);
    KV_EXPECT(next);
    KV_EXPECT_EQ(next->bucket->id, uint64_t{0});
    KV_EXPECT(std::filesystem::exists(dir.path() + "/notes.txt"));
}

KVTEST(StorageBackendRefusesAPathThatIsNotADirectory) {
    kvtest::TempDir dir("backend-not-a-directory");
    KV_EXPECT(std::filesystem::create_directories(dir.path()));
    const std::string file = dir.path() + "/plain";
    {
        std::ofstream out(file);
    }
    StorageBackendOptions options;
    options.path = file;
    std::vector<RestoredRecord> restored;
    Expected<std::unique_ptr<StorageBackend>, std::string> backend =
        StorageBackend::Create(options, restored);
    KV_EXPECT(!backend);
    KV_EXPECT(!backend.error().empty());
}

}  // namespace
