#include "kvstore/crc32c.h"

#include <array>
#include <cstring>

#if defined(__x86_64__)
#include <nmmintrin.h>
#endif

namespace kvstore {
namespace {

constexpr uint32_t kPolynomial = 0x82f63b78;

struct Tables {
    std::array<std::array<uint32_t, 256>, 8> slice;

    Tables() {
        for (uint32_t byte = 0; byte < 256; ++byte) {
            uint32_t crc = byte;
            for (int bit = 0; bit < 8; ++bit) {
                crc = (crc >> 1) ^ (kPolynomial & (0U - (crc & 1U)));
            }
            slice[0][byte] = crc;
        }
        for (size_t table = 1; table < slice.size(); ++table) {
            for (uint32_t byte = 0; byte < 256; ++byte) {
                const uint32_t previous = slice[table - 1][byte];
                slice[table][byte] =
                    (previous >> 8) ^ slice[0][previous & 0xffU];
            }
        }
    }
};

const Tables kTables;

// slicing-by-8 software fallback.
uint32_t Crc32cSoftware(uint32_t crc, const uint8_t* data, size_t size) {
    crc = ~crc;
    while (size >= 8) {
        uint32_t low = 0;
        uint32_t high = 0;
        std::memcpy(&low, data, sizeof(low));
        std::memcpy(&high, data + 4, sizeof(high));
        crc ^= low;
        crc = kTables.slice[7][crc & 0xffU] ^
              kTables.slice[6][(crc >> 8) & 0xffU] ^
              kTables.slice[5][(crc >> 16) & 0xffU] ^
              kTables.slice[4][crc >> 24] ^ kTables.slice[3][high & 0xffU] ^
              kTables.slice[2][(high >> 8) & 0xffU] ^
              kTables.slice[1][(high >> 16) & 0xffU] ^
              kTables.slice[0][high >> 24];
        data += 8;
        size -= 8;
    }
    while (size-- > 0) {
        crc = (crc >> 8) ^ kTables.slice[0][(crc ^ *data++) & 0xffU];
    }
    return ~crc;
}

#if defined(__x86_64__)
__attribute__((target("sse4.2"))) uint32_t Crc32cHardware(uint32_t crc,
                                                          const uint8_t* data,
                                                          size_t size) {
    uint64_t running = crc;
    while (size >= 8) {
        uint64_t word = 0;
        std::memcpy(&word, data, sizeof(word));
        running = _mm_crc32_u64(running, word);
        data += 8;
        size -= 8;
    }
    while (size >= 4) {
        uint32_t word = 0;
        std::memcpy(&word, data, sizeof(word));
        running = _mm_crc32_u32(static_cast<uint32_t>(running), word);
        data += 4;
        size -= 4;
    }
    while (size-- > 0) {
        running = _mm_crc32_u8(static_cast<uint32_t>(running), *data++);
    }
    return static_cast<uint32_t>(running);
}

bool HasHardwareCrc() {
    static const bool supported = __builtin_cpu_supports("sse4.2");
    return supported;
}
#endif

}  // namespace

uint32_t Crc32c(uint32_t crc, const void* data, size_t size) {
    const auto* bytes = static_cast<const uint8_t*>(data);
#if defined(__x86_64__)
    if (HasHardwareCrc()) {
        return Crc32cHardware(crc, bytes, size);
    }
#endif
    return Crc32cSoftware(crc, bytes, size);
}

uint32_t Crc32c(uint32_t crc, std::span<const Slice> slices) {
    for (const auto& slice : slices) {
        crc = Crc32c(crc, slice.data, slice.size);
    }
    return crc;
}

}  // namespace kvstore
