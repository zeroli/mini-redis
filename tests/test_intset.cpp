#include "intset.h"
#include "test.h"

using namespace mredis;

TEST(intset, add_sorted_unique) {
    intset* is = intsetNew();
    uint8_t ok;
    int vals[] = {5, 1, 3, 3, -2};
    for (int v : vals) is = intsetAdd(is, v, &ok);
    EXPECT_EQ(intsetLen(is), 4u);
    is = intsetAdd(is, 1, &ok);
    EXPECT_EQ(ok, 0);
    int64_t prev = INT64_MIN, v;
    for (uint32_t i = 0; intsetGet(is, i, &v); i++) {
        EXPECT_TRUE(v > prev);
        prev = v;
    }
    EXPECT_EQ(intsetMin(is), -2);
    EXPECT_EQ(intsetMax(is), 5);
    intsetFree(is);
}

TEST(intset, upgrade_encoding) {
    intset* is = intsetNew();
    is = intsetAdd(is, 32, nullptr);
    EXPECT_EQ(is->encoding, INTSET_ENC_INT16);
    is = intsetAdd(is, 65535, nullptr);
    EXPECT_EQ(is->encoding, INTSET_ENC_INT32);
    is = intsetAdd(is, -4294967295LL, nullptr);  // 负数升级放在开头
    EXPECT_EQ(is->encoding, INTSET_ENC_INT64);
    EXPECT_EQ(intsetMin(is), -4294967295LL);
    EXPECT_TRUE(intsetFind(is, 32));
    EXPECT_TRUE(intsetFind(is, 65535));
    EXPECT_EQ(intsetBlobLen(is), sizeof(intset) + 3 * 8);
    intsetFree(is);
}

TEST(intset, remove_and_find) {
    intset* is = intsetNew();
    for (int i = 0; i < 100; i++) is = intsetAdd(is, i * 2, nullptr);
    EXPECT_TRUE(intsetFind(is, 50));
    EXPECT_FALSE(intsetFind(is, 51));
    EXPECT_FALSE(intsetFind(is, 1LL << 40));  // 编码外的值直接判定不存在
    int ok;
    is = intsetRemove(is, 50, &ok);
    EXPECT_EQ(ok, 1);
    EXPECT_FALSE(intsetFind(is, 50));
    is = intsetRemove(is, 50, &ok);
    EXPECT_EQ(ok, 0);
    EXPECT_EQ(intsetLen(is), 99u);
    EXPECT_TRUE(intsetFind(is, intsetRandom(is)));
    intsetFree(is);
}
