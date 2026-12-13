#include "test.h"

int main(int argc, char** argv) {
    // 可选参数：只运行名字包含该子串的用例
    std::string filter = argc > 1 ? argv[1] : "";
    int run = 0;
    for (auto& c : mtest::registry()) {
        if (!filter.empty() && std::string(c.name).find(filter) == std::string::npos) continue;
        int before = mtest::failures();
        c.fn();
        ++run;
        std::printf("[%s] %s\n", mtest::failures() == before ? " OK " : "FAIL", c.name);
    }
    std::printf("%d tests, %d failures\n", run, mtest::failures());
    return mtest::failures() == 0 ? 0 : 1;
}
