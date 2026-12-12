#pragma once

#include <cstddef>
#include <cstdint>
#include <span>

#include "kvstore/slice.h"

namespace kvstore {

// CRC-32C (Castagnoli). `crc` is the running value; pass 0 to start.
uint32_t Crc32c(uint32_t crc, const void* data, size_t size);

// CRC over all slices, as if they were one contiguous buffer.
uint32_t Crc32c(uint32_t crc, std::span<const Slice> slices);

}  // namespace kvstore
