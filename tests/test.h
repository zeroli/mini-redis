// 极简单元测试框架：TEST 宏自动注册，EXPECT_* 失败时记录但不中断。
#pragma once
#include <cstdio>
#include <functional>
#include <string>
#include <vector>

namespace mtest {

struct Case {
    const char* name;
    std::function<void()> fn;
};

inline std::vector<Case>& registry() {
    static std::vector<Case> r;
    return r;
}
inline int& failures() {
    static int f = 0;
    return f;
}

struct Registrar {
    Registrar(const char* n, std::function<void()> f) { registry().push_back({n, std::move(f)}); }
};

}  // namespace mtest

#define TEST(suite, name)                                                        \
    static void test_##suite##_##name();                                         \
    static mtest::Registrar reg_##suite##_##name(#suite "." #name, test_##suite##_##name); \
    static void test_##suite##_##name()

#define EXPECT_TRUE(c)                                                                  \
    do {                                                                                \
        if (!(c)) {                                                                     \
            std::printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);                  \
            ++mtest::failures();                                                        \
        }                                                                               \
    } while (0)
#define EXPECT_FALSE(c) EXPECT_TRUE(!(c))
#define EXPECT_EQ(a, b) EXPECT_TRUE((a) == (b))
#define EXPECT_NE(a, b) EXPECT_TRUE((a) != (b))
