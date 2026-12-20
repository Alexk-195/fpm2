// @file_purpose Runs every registered unit test and reports the result as the process exit code.
#include "check.h"

int main() {
    for (const auto& c : testing::cases()) {
        int before = testing::failures();
        c.fn();
        std::printf("%s %s\n", testing::failures() == before ? "ok  " : "FAIL", c.name);
    }
    if (testing::failures()) std::printf("%d check(s) FAILED\n", testing::failures());
    else std::printf("all %zu tests passed\n", testing::cases().size());
    return testing::failures() ? 1 : 0;
}
