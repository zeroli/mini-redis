#include <cstring>

#include "sds.h"
#include "test.h"

using namespace mredis;

TEST(sds, new_and_len) {
    sds s = sdsnew("hello");
    EXPECT_EQ(sdslen(s), 5u);
    EXPECT_EQ(std::strcmp(s, "hello"), 0);
    EXPECT_EQ(s[-1] & SDS_TYPE_MASK, SDS_TYPE_8);
    sdsfree(s);
}

TEST(sds, binary_safe) {
    sds s = sdsnewlen("a\0b", 3);
    EXPECT_EQ(sdslen(s), 3u);
    EXPECT_EQ(s[1], '\0');
    sdsfree(s);
}

TEST(sds, cat_and_prealloc) {
    sds s = sdsempty();
    for (int i = 0; i < 100; i++) s = sdscat(s, "x");
    EXPECT_EQ(sdslen(s), 100u);
    EXPECT_TRUE(sdsavail(s) > 0);  // 预分配导致有空闲
    s = sdsRemoveFreeSpace(s);
    EXPECT_EQ(sdsavail(s), 0u);
    sdsfree(s);
}

TEST(sds, header_upgrade) {
    sds s = sdsnew("a");
    std::string big(300, 'z');
    s = sdscatlen(s, big.data(), big.size());
    EXPECT_EQ(s[-1] & SDS_TYPE_MASK, SDS_TYPE_16);  // 超过 255 升级为 16 位头部
    EXPECT_EQ(sdslen(s), 301u);
    EXPECT_EQ(s[0], 'a');
    EXPECT_EQ(s[300], 'z');
    sdsfree(s);
}

TEST(sds, printf_range_case) {
    sds s = sdscatprintf(sdsempty(), "%d-%s", 42, "ab");
    EXPECT_EQ(std::strcmp(s, "42-ab"), 0);
    sdsrange(s, 1, -2);
    EXPECT_EQ(std::strcmp(s, "2-a"), 0);
    sdstoupper(s);
    EXPECT_EQ(std::strcmp(s, "2-A"), 0);
    sdsfree(s);
    sds n = sdsfromlonglong(-123);
    EXPECT_EQ(std::strcmp(n, "-123"), 0);
    sdsfree(n);
}

TEST(sds, cmp_and_incrlen) {
    sds a = sdsnew("abc"), b = sdsnew("abd");
    EXPECT_TRUE(sdscmp(a, b) < 0);
    a = sdsMakeRoomFor(a, 10);
    std::memcpy(a + 3, "de", 2);
    sdsIncrLen(a, 2);
    EXPECT_EQ(std::strcmp(a, "abcde"), 0);
    sdsfree(a);
    sdsfree(b);
}
