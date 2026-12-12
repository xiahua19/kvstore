#include <string>
#include <utility>

#include "kvstore/error.h"
#include "kvstore/expected.h"
#include "test_util.h"

namespace {

using kvstore::ErrorCode;
using kvstore::Expected;
using kvstore::Unexpected;

KVTEST(ExpectedHoldsAValue) {
    const Expected<int, ErrorCode> value(7);
    KV_EXPECT(value);
    KV_EXPECT(value.has_value());
    KV_EXPECT_EQ(*value, 7);
    KV_EXPECT_EQ(value.value(), 7);
}

KVTEST(ExpectedHoldsAnError) {
    const Expected<int, ErrorCode> error(Unexpected{ErrorCode::kNoMemory});
    KV_EXPECT(!error);
    KV_EXPECT(!error.has_value());
    KV_EXPECT_EQ(error.error(), ErrorCode::kNoMemory);
}

KVTEST(ExpectedConvertsItsValue) {
    const Expected<long, ErrorCode> wide(3);  // int widens to long
    KV_EXPECT(wide);
    KV_EXPECT_EQ(*wide, 3);
}

KVTEST(ExpectedIsMovable) {
    Expected<std::string, ErrorCode> text(std::string("abc"));
    Expected<std::string, ErrorCode> moved = std::move(text);
    KV_EXPECT_EQ(*moved, std::string("abc"));
}

KVTEST(ExpectedMapsAFunctionOverItsValue) {
    const Expected<int, ErrorCode> value(2);
    const Expected<std::string, ErrorCode> mapped =
        value.map([](int n) { return std::to_string(n * 10); });
    KV_EXPECT(mapped);
    KV_EXPECT_EQ(*mapped, std::string("20"));

    const Expected<int, ErrorCode> error(Unexpected{ErrorCode::kKeyNotFound});
    const Expected<std::string, ErrorCode> passed =
        error.map([](int n) { return std::to_string(n); });
    KV_EXPECT(!passed);
    KV_EXPECT_EQ(passed.error(), ErrorCode::kKeyNotFound);
}

KVTEST(ExpectedChainsWithAndThen) {
    const auto half = [](int n) -> Expected<int, ErrorCode> {
        if (n % 2 != 0) {
            return Unexpected{ErrorCode::kInvalidArgument};
        }
        return n / 2;
    };
    const Expected<int, ErrorCode> even(8);
    const Expected<int, ErrorCode> twice = even.and_then(half).and_then(half);
    KV_EXPECT(twice);
    KV_EXPECT_EQ(*twice, 2);

    const Expected<int, ErrorCode> odd(3);
    const Expected<int, ErrorCode> stopped = odd.and_then(half);
    KV_EXPECT(!stopped);
    KV_EXPECT_EQ(stopped.error(), ErrorCode::kInvalidArgument);
}

KVTEST(ExpectedRecoversWithOrElse) {
    const Expected<int, ErrorCode> error(Unexpected{ErrorCode::kNoMemory});
    const Expected<int, ErrorCode> recovered =
        error.or_else([](ErrorCode code) -> Expected<int, ErrorCode> {
            return code == ErrorCode::kNoMemory ? Expected<int, ErrorCode>(1)
                                                : Unexpected(code);
        });
    KV_EXPECT(recovered);
    KV_EXPECT_EQ(*recovered, 1);
}

KVTEST(ExpectedValueOrFallsBack) {
    const Expected<int, ErrorCode> value(5);
    const Expected<int, ErrorCode> error(Unexpected{ErrorCode::kKeyNotFound});
    KV_EXPECT_EQ(value.value_or(0), 5);
    KV_EXPECT_EQ(error.value_or(-1), -1);
}

KVTEST(ExpectedVoidCarriesOnlyAnError) {
    const kvstore::Expected<void, ErrorCode> ok;
    KV_EXPECT(ok);
    const kvstore::Expected<void, ErrorCode> failed(
        Unexpected{ErrorCode::kObjectPinned});
    KV_EXPECT(!failed);
    KV_EXPECT_EQ(failed.error(), ErrorCode::kObjectPinned);
}

KVTEST(ErrorCodesRoundTripThroughNames) {
    KV_EXPECT_EQ(kvstore::ToString(ErrorCode::kKeyNotFound),
                 std::string_view("KEY_NOT_FOUND"));
    KV_EXPECT(!kvstore::ToString(ErrorCode::kInternal).empty());
}

}  // namespace
