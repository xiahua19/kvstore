#include "kvstore/storage_backend.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <filesystem>
#include <optional>
#include <utility>

#include "kvstore/crc32c.h"
#include "kvstore/time.h"

namespace kvstore {

namespace {

// [header][value][key]. The value comes first, so that a read needs nothing
// but the entry to find it; the key is there so that a restart can rebuild
// the index by reading the files alone.
//
// A record whose key was removed or overwritten is marked dead by
// replacing its magic, which keeps its length readable, so that the scan at
// start-up steps over it instead of indexing it again.
struct RecordHeader {
    uint32_t magic;
    uint32_t key_length;
    uint32_t value_length;
    uint32_t checksum;
    uint32_t replica_count;
};

constexpr uint32_t kMagic = 0x4b565243;      // "KVRC"
constexpr uint32_t kDeadMagic = 0x4b565244;  // "KVRD"
constexpr size_t kHeaderSize = sizeof(RecordHeader);
constexpr size_t kMaxKeyLength = size_t{1} << 20;
constexpr std::string_view kFilePrefix = "kvstore_";
constexpr std::string_view kFileSuffix = ".bucket";

// strerror is not thread-safe; this is.
std::string ErrorText() {
    char buffer[128];
    return ::strerror_r(errno, buffer, sizeof(buffer));
}

// Both loop, because a disk read or write may be short.
bool WriteAt(int fd, const void* data, size_t size, uint64_t offset) {
    const auto* bytes = static_cast<const uint8_t*>(data);
    while (size > 0) {
        const ssize_t written =
            ::pwrite(fd, bytes, size, static_cast<off_t>(offset));
        if (written < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        bytes += static_cast<size_t>(written);
        size -= static_cast<size_t>(written);
        offset += static_cast<uint64_t>(written);
    }
    return true;
}

bool ReadAt(int fd, void* data, size_t size, uint64_t offset) {
    auto* bytes = static_cast<uint8_t*>(data);
    while (size > 0) {
        const ssize_t got =
            ::pread(fd, bytes, size, static_cast<off_t>(offset));
        if (got < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        // The end of the file: what is there is shorter than a record.
        if (got == 0) {
            return false;
        }
        bytes += static_cast<size_t>(got);
        size -= static_cast<size_t>(got);
        offset += static_cast<uint64_t>(got);
    }
    return true;
}

// The id in "kvstore_<id>.bucket", or nullopt for any other file name.
std::optional<uint64_t> BucketId(const std::string& name) {
    if (!name.starts_with(kFilePrefix) || !name.ends_with(kFileSuffix)) {
        return std::nullopt;
    }
    const std::string_view digits(
        name.data() + kFilePrefix.size(),
        name.size() - kFilePrefix.size() - kFileSuffix.size());
    if (!std::all_of(digits.begin(), digits.end(),
                     [](char c) { return c >= '0' && c <= '9'; })) {
        return std::nullopt;
    }
    uint64_t id = 0;
    for (const char c : digits) {
        id = id * 10 + static_cast<uint64_t>(c - '0');
    }
    return id;
}

// Reads back the records of one bucket file. Stops at the first record
// that is incomplete, which is what a crash in the middle of a write
// leaves behind, and returns the length of the intact part in `bytes`.
// Dead records are stepped over and not returned.
bool ScanBucket(const std::shared_ptr<Bucket>& bucket, int64_t stored_ns,
                std::vector<RestoredRecord>& restored, uint64_t& bytes) {
    struct stat info{};
    if (::fstat(bucket->fd, &info) != 0) {
        return false;
    }
    const auto file_size = static_cast<uint64_t>(info.st_size);
    uint64_t offset = 0;
    while (offset < file_size) {
        RecordHeader header{};
        if (!ReadAt(bucket->fd, &header, kHeaderSize, offset) ||
            (header.magic != kMagic && header.magic != kDeadMagic) ||
            header.key_length == 0 || header.key_length > kMaxKeyLength ||
            header.replica_count == 0 ||
            kHeaderSize + static_cast<uint64_t>(header.key_length) +
                    static_cast<uint64_t>(header.value_length) >
                file_size - offset) {
            break;
        }
        const uint64_t start = offset;
        offset += kHeaderSize + static_cast<uint64_t>(header.key_length) +
                  static_cast<uint64_t>(header.value_length);
        if (header.magic == kDeadMagic) {
            continue;
        }
        std::string key(header.key_length, '\0');
        if (!ReadAt(bucket->fd, key.data(), key.size(),
                    start + kHeaderSize + header.value_length)) {
            break;
        }
        restored.push_back(RestoredRecord{
            std::move(key),
            DiskEntry{bucket, start, header.value_length, header.checksum,
                      header.replica_count, stored_ns}});
    }
    bytes = offset;
    return true;
}

}  // namespace

Bucket::~Bucket() {
    ::close(fd);
}

StorageBackend::StorageBackend(StorageBackendOptions options)
    : options_(std::move(options)) {}

// The buckets, and with them their file descriptors, are complete only
// here, where their deleter is instantiated.
StorageBackend::~StorageBackend() =
    default;  // NOLINT(performance-trivially-destructible)

Expected<std::unique_ptr<StorageBackend>, std::string> StorageBackend::Create(
    StorageBackendOptions options, std::vector<RestoredRecord>& restored) {
    const std::filesystem::path directory(options.path);
    std::error_code error;
    std::filesystem::create_directories(directory, error);
    if (error || !std::filesystem::is_directory(directory)) {
        return Unexpected(
            "cannot use disk directory " + options.path + ": " +
            (error ? error.message() : std::string("not a directory")));
    }

    std::vector<std::pair<uint64_t, std::string>> files;
    for (const auto& entry : std::filesystem::directory_iterator(directory)) {
        const std::string name = entry.path().filename().string();
        if (const std::optional<uint64_t> id = BucketId(name)) {
            files.emplace_back(*id, name);
        }
    }
    std::sort(files.begin(), files.end());

    std::unique_ptr<StorageBackend> backend(
        new StorageBackend(std::move(options)));
    for (const auto& [id, name] : files) {
        const std::string path = (directory / name).string();
        const int fd = ::open(path.c_str(), O_RDWR | O_CLOEXEC);
        if (fd < 0) {
            return Unexpected("cannot open " + path + ": " + ErrorText());
        }
        auto bucket = std::make_shared<Bucket>(id, path, fd);
        // The file's time is the closest there is to when each of its
        // records was written.
        struct stat info{};
        if (::fstat(fd, &info) != 0) {
            return Unexpected("cannot read " + path + ": " + ErrorText());
        }
        const int64_t stored_ns =
            static_cast<int64_t>(info.st_mtim.tv_sec) * 1000000000LL +
            static_cast<int64_t>(info.st_mtim.tv_nsec);
        uint64_t bytes = 0;
        if (!ScanBucket(bucket, stored_ns, restored, bytes)) {
            return Unexpected("cannot read " + path + ": " + ErrorText());
        }
        // Drop the incomplete record at the end, if there is one.
        const auto file_size = static_cast<uint64_t>(info.st_size);
        if (bytes < file_size &&
            ::ftruncate(fd, static_cast<off_t>(bytes)) != 0) {
            return Unexpected("cannot truncate " + path + ": " + ErrorText());
        }
        bucket->bytes = bytes;
        backend->used_bytes_.fetch_add(bytes);
        backend->complete_.push_back(std::move(bucket));
    }
    backend->bucket_count_.store(backend->complete_.size());
    // The last file is where the previous run stopped writing, so that is
    // the one to continue in.
    if (!backend->complete_.empty() &&
        backend->complete_.back()->bytes < backend->options_.bucket_bytes) {
        backend->open_ = std::move(backend->complete_.back());
        backend->complete_.pop_back();
    }
    backend->next_id_ = files.empty() ? 0 : files.back().first + 1;
    return backend;
}

std::shared_ptr<Bucket> StorageBackend::OpenBucket() {
    const std::string name = std::string(kFilePrefix) +
                             std::to_string(next_id_) +
                             std::string(kFileSuffix);
    const std::string path =
        (std::filesystem::path(options_.path) / name).string();
    const int fd =
        ::open(path.c_str(), O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
    if (fd < 0) {
        Fail("create", path, ErrorText());
        return nullptr;
    }
    const uint64_t id = next_id_++;
    bucket_count_.fetch_add(1);
    return std::make_shared<Bucket>(id, path, fd);
}

size_t StorageBackend::EvictOldestBucket() {
    std::shared_ptr<Bucket> bucket = std::move(complete_.front());
    complete_.pop_front();
    // The records stay readable through the descriptors that point into
    // the bucket, until the table drops them.
    ::unlink(bucket->path.c_str());
    bucket->evicted.store(true, std::memory_order_release);
    used_bytes_.fetch_sub(bucket->bytes);
    bucket_count_.fetch_sub(1);
    evicted_buckets_.fetch_add(1);
    evicted_bytes_.fetch_add(bucket->bytes);
    return bucket->bytes;
}

Expected<DiskEntry, ErrorCode> StorageBackend::Append(
    std::string_view key, std::span<const Slice> value, uint32_t checksum,
    uint32_t replica_count) {
    const size_t size = TotalSize(value);
    if (size > UINT32_MAX) {
        return Unexpected(ErrorCode::kObjectTooLarge);
    }
    const uint64_t length = kHeaderSize + key.size() + size;

    std::lock_guard<std::mutex> lock(write_mutex_);
    if (!open_ || open_->bytes + length > options_.bucket_bytes) {
        // A bucket is only evictable once it is complete, and the one
        // just filled is the most recently written of them.
        if (open_) {
            complete_.push_back(std::move(open_));
        }
        while (used_bytes_.load() + length > options_.capacity &&
               !complete_.empty()) {
            EvictOldestBucket();
        }
        if (used_bytes_.load() + length > options_.capacity) {
            return Unexpected(ErrorCode::kNoMemory);
        }
        open_ = OpenBucket();
        if (!open_) {
            return Unexpected(ErrorCode::kIoError);
        }
    }

    Bucket& bucket = *open_;
    const RecordHeader header{kMagic, static_cast<uint32_t>(key.size()),
                              static_cast<uint32_t>(size), checksum,
                              replica_count};
    uint64_t at = bucket.bytes;
    bool written = WriteAt(bucket.fd, &header, kHeaderSize, at);
    at += kHeaderSize;
    written = written && WriteAt(bucket.fd, key.data(), key.size(), at + size);
    for (const Slice& slice : value) {
        written = written && WriteAt(bucket.fd, slice.data, slice.size, at);
        at += slice.size;
    }
    at += key.size();
    if (!written) {
        // Nothing refers to the partial record: the next one overwrites it.
        Fail("write", bucket.path, ErrorText());
        return Unexpected(ErrorCode::kIoError);
    }

    DiskEntry entry{open_,    bucket.bytes,  static_cast<uint32_t>(size),
                    checksum, replica_count, NowNs()};
    bucket.bytes = at;
    used_bytes_.fetch_add(length);
    return entry;
}

Expected<void, ErrorCode> StorageBackend::Read(
    const DiskEntry& entry, std::span<uint8_t> buffer) const {
    if (entry.bucket->evicted.load(std::memory_order_acquire)) {
        return Unexpected(ErrorCode::kKeyNotFound);
    }
    if (buffer.size() < entry.size) {
        return Unexpected(ErrorCode::kBufferTooSmall);
    }
    if (!ReadAt(entry.bucket->fd, buffer.data(), entry.size,
                entry.offset + kHeaderSize)) {
        Fail("read", entry.bucket->path, ErrorText());
        return Unexpected(ErrorCode::kIoError);
    }
    if (Crc32c(0, buffer.data(), entry.size) != entry.checksum) {
        Fail("verify", entry.bucket->path,
             "record at offset " + std::to_string(entry.offset) +
                 " does not match its CRC");
        return Unexpected(ErrorCode::kChecksumMismatch);
    }
    return {};
}

bool StorageBackend::Discard(const DiskEntry& entry) const {
    if (entry.bucket->evicted.load(std::memory_order_acquire)) {
        return true;
    }
    const uint32_t dead = kDeadMagic;
    if (!WriteAt(entry.bucket->fd, &dead, sizeof(dead), entry.offset)) {
        Fail("discard", entry.bucket->path, ErrorText());
        return false;
    }
    return true;
}

size_t StorageBackend::EvictTo(size_t limit_bytes) {
    std::lock_guard<std::mutex> lock(write_mutex_);
    size_t freed = 0;
    while (used_bytes_.load() > limit_bytes && !complete_.empty()) {
        freed += EvictOldestBucket();
    }
    return freed;
}

StorageBackendStats StorageBackend::stats() const {
    std::lock_guard<std::mutex> lock(error_mutex_);
    return StorageBackendStats{used_bytes_.load(),    options_.capacity,
                               bucket_count_.load(),  evicted_buckets_.load(),
                               evicted_bytes_.load(), last_error_};
}

void StorageBackend::Fail(std::string_view operation, const std::string& path,
                          const std::string& detail) const {
    std::lock_guard<std::mutex> lock(error_mutex_);
    last_error_ = std::string(operation) + " " + path + ": " + detail;
}

}  // namespace kvstore
