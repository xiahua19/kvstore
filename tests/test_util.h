#pragma once

// A test is a free function registered by KVTEST and run by test_main.cpp.
// A failed expectation reports its file and line and lets the test go on,
// so that one run shows every failure.

#include <unistd.h>

#include <cstdio>
#include <filesystem>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include "kvstore/error.h"

namespace kvtest {

struct Test {
    const char* file;
    const char* name;
    void (*fn)();
};

std::vector<Test>& Tests();
int& FailureCount();

struct Registrar {
    Registrar(const char* file, const char* name, void (*fn)()) {
        Tests().push_back(Test{file, name, fn});
    }
};

inline void Fail(const char* file, int line, const std::string& what) {
    ++FailureCount();
    std::printf("  FAILED %s:%d: %s\n", file, line, what.c_str());
    std::fflush(stdout);
}

template <typename T>
std::string Show(const T& value) {
    if constexpr (requires { std::to_string(value); }) {
        return std::to_string(value);
    } else if constexpr (requires {
                             std::string_view(kvstore::ToString(value));
                         }) {
        return std::string(kvstore::ToString(value));
    } else {
        return "?";
    }
}

template <typename A, typename B>
void ExpectEq(const char* file, int line, const char* expression, const A& a,
              const B& b) {
    if (!(a == b)) {
        Fail(file, line,
             std::string(expression) + ": " + Show(a) + " != " + Show(b));
    }
}

// A directory under /tmp for a test to write to, removed with whatever
// the test left in it.
class TempDir {
public:
    explicit TempDir(const char* name) {
        path_ = "/tmp/kvstore_test_" + std::string(name) + "_" +
                std::to_string(::getpid());
        std::filesystem::remove_all(path_);
    }

    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;

    ~TempDir() {
        std::error_code error;
        std::filesystem::remove_all(path_, error);
    }

    const std::string& path() const { return path_; }

private:
    std::string path_;
};

}  // namespace kvtest

#define KVTEST(name)                                                       \
    void name();                                                           \
    static ::kvtest::Registrar kv_registrar_##name(__FILE__, #name, name); \
    void name()

#define KV_EXPECT(condition)                                             \
    do {                                                                 \
        if (!(condition)) {                                              \
            ::kvtest::Fail(__FILE__, __LINE__, "expected: " #condition); \
        }                                                                \
    } while (0)

#define KV_EXPECT_EQ(a, b)                                          \
    do {                                                            \
        ::kvtest::ExpectEq(__FILE__, __LINE__, #a " == " #b, a, b); \
    } while (0)

// The expression is an Expected that must hold `code`.
#define KV_EXPECT_ERR(expression, code)                            \
    do {                                                           \
        auto&& kv_result = (expression);                           \
        if (kv_result) {                                           \
            ::kvtest::Fail(__FILE__, __LINE__,                     \
                           "expected an error from " #expression); \
        } else {                                                   \
            KV_EXPECT_EQ(kv_result.error(), (code));               \
        }                                                          \
    } while (0)
