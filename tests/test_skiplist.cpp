#include <cstdio>
#include <cstring>

#include "test.h"
#include "zskiplist.h"

using namespace mredis;

static sds S(const char* s) { return sdsnew(s); }

TEST(skiplist, insert_order_and_rank) {
    zskiplist* zsl = zslCreate();
    for (int i = 100; i >= 1; i--) {
        char buf[16];
        std::snprintf(buf, sizeof(buf), "m%03d", i);
        zslInsert(zsl, i, S(buf));
    }
    EXPECT_EQ(zsl->length, 100u);
    double prev = 0;
    unsigned long n = 0;
    for (zskiplistNode* x = zsl->header->level[0].forward; x; x = x->level[0].forward) {
        EXPECT_TRUE(x->score > prev);
        prev = x->score;
        n++;
        sds tmp = sdsdup(x->ele);
        EXPECT_EQ(zslGetRank(zsl, x->score, tmp), n);
        sdsfree(tmp);
    }
    EXPECT_EQ(std::strcmp(zslGetElementByRank(zsl, 42)->ele, "m042"), 0);
    EXPECT_TRUE(zslGetElementByRank(zsl, 101) == nullptr);
    // 反向遍历
    EXPECT_EQ(zsl->tail->score, 100);
    EXPECT_EQ(zsl->tail->backward->score, 99);
    zslFree(zsl);
}

TEST(skiplist, same_score_lexical) {
    zskiplist* zsl = zslCreate();
    zslInsert(zsl, 1, S("b"));
    zslInsert(zsl, 1, S("a"));
    zslInsert(zsl, 1, S("c"));
    EXPECT_EQ(std::strcmp(zslGetElementByRank(zsl, 1)->ele, "a"), 0);
    EXPECT_EQ(std::strcmp(zslGetElementByRank(zsl, 3)->ele, "c"), 0);
    zslFree(zsl);
}

TEST(skiplist, delete_and_update) {
    zskiplist* zsl = zslCreate();
    for (int i = 1; i <= 10; i++) zslInsert(zsl, i, sdsfromlonglong(i));
    sds k5 = S("5");
    EXPECT_EQ(zslDelete(zsl, 5, k5, nullptr), 1);
    EXPECT_EQ(zslDelete(zsl, 5, k5, nullptr), 0);
    EXPECT_EQ(zslGetRank(zsl, 5, k5), 0u);
    EXPECT_EQ(zsl->length, 9u);
    sds k3 = S("3");
    zslUpdateScore(zsl, 3, k3, 3.5);  // 位置不变，原地更新
    EXPECT_EQ(zslGetRank(zsl, 3.5, k3), 3u);
    zslUpdateScore(zsl, 3.5, k3, 100);  // 移到末尾
    EXPECT_EQ(zslGetRank(zsl, 100, k3), 9u);
    EXPECT_EQ(zsl->tail->score, 100);
    sdsfree(k3);
    sdsfree(k5);
    zslFree(zsl);
}

TEST(skiplist, range) {
    zskiplist* zsl = zslCreate();
    for (int i = 1; i <= 10; i++) zslInsert(zsl, i, sdsfromlonglong(i));
    zrangespec r{3, 7, 1, 0};  // (3, 7]
    EXPECT_EQ(zslFirstInRange(zsl, &r)->score, 4);
    EXPECT_EQ(zslLastInRange(zsl, &r)->score, 7);
    zrangespec none{20, 30, 0, 0};
    EXPECT_TRUE(zslFirstInRange(zsl, &none) == nullptr);
    zslFree(zsl);
}
