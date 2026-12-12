#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

namespace kvstore {

// A non-owning view of a byte range, the unit of every value transfer. A
// value is a sequence of slices so that a caller can write scattered buffers
// without first copying them into one contiguous buffer.
struct Slice {
    const void* data = nullptr;
    size_t size = 0;

    Slice() = default;
    Slice(const void* pointer, size_t length) : data(pointer), size(length) {}
    explicit Slice(std::string_view text)
        : data(text.data()), size(text.size()) {}
};

struct MutableSlice {
    void* data = nullptr;
    size_t size = 0;

    MutableSlice() = default;
    MutableSlice(void* pointer, size_t length) : data(pointer), size(length) {}
    explicit MutableSlice(std::span<uint8_t> bytes)
        : data(bytes.data()), size(bytes.size()) {}
};

inline size_t TotalSize(std::span<const Slice> slices) {
    size_t total = 0;
    for (const auto& slice : slices) {
        total += slice.size;
    }
    return total;
}

}  // namespace kvstore
