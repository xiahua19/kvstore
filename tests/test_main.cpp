#include <chrono>
#include <cstdio>
#include <cstring>

#include "test_util.h"

int main(int argc, char** argv) {
    const char* filter = argc > 1 ? argv[1] : nullptr;
    int run = 0;
    const auto start = std::chrono::steady_clock::now();
    for (const kvtest::Test& test : kvtest::Tests()) {
        if (filter != nullptr && std::strstr(test.name, filter) == nullptr) {
            continue;
        }
        ++run;
        std::printf("[ RUN      ] %s\n", test.name);
        std::fflush(stdout);
        test.fn();
    }
    const double seconds =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - start)
            .count();
    std::printf("%s: %d tests ran, %d failure(s) in %.2fs\n",
                kvtest::FailureCount() == 0 ? "PASSED" : "FAILED", run,
                kvtest::FailureCount(), seconds);
    return kvtest::FailureCount() == 0 ? 0 : 1;
}

namespace kvtest {

std::vector<Test>& Tests() {
    static std::vector<Test> tests;
    return tests;
}

int& FailureCount() {
    static int failures = 0;
    return failures;
}

}  // namespace kvtest
