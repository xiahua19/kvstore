#pragma once

#include <cstdint>
#include <string_view>

namespace kvstore {

// Error codes returned through Expected<T, ErrorCode>. The names follow the
// Mooncake Store codes where the meaning is the same.
enum class ErrorCode : uint8_t {
    kInvalidArgument = 1,
    kKeyNotFound,
    kObjectPinned,
    kNoMemory,
    kObjectTooLarge,
    kNotEnoughSegments,
    kBufferTooSmall,
    kChecksumMismatch,
    kUnavailable,
    kInternal,
    kIoError,
};

constexpr std::string_view ToString(ErrorCode code) {
    switch (code) {
        case ErrorCode::kInvalidArgument:
            return "INVALID_ARGUMENT";
        case ErrorCode::kKeyNotFound:
            return "KEY_NOT_FOUND";
        case ErrorCode::kObjectPinned:
            return "OBJECT_PINNED";
        case ErrorCode::kNoMemory:
            return "NO_MEMORY";
        case ErrorCode::kObjectTooLarge:
            return "OBJECT_TOO_LARGE";
        case ErrorCode::kNotEnoughSegments:
            return "NOT_ENOUGH_SEGMENTS";
        case ErrorCode::kBufferTooSmall:
            return "BUFFER_TOO_SMALL";
        case ErrorCode::kChecksumMismatch:
            return "CHECKSUM_MISMATCH";
        case ErrorCode::kUnavailable:
            return "UNAVAILABLE";
        case ErrorCode::kInternal:
            return "INTERNAL";
        case ErrorCode::kIoError:
            return "IO_ERROR";
    }
    return "UNKNOWN";
}

}  // namespace kvstore
