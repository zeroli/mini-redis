#include <cstring>
#include <set>
#include <string>

#include "dict.h"
#include "sds.h"
#include "test.h"

using namespace mredis;

// 测试用 dictType：key 是 sds（dict 拥有），val 是整数
static uint64_t sdsHash(const void* k) { return dictGenHashFunction(k, sdslen((sds)k)); }
static int sdsKeyCmp(dict*, const void* a, const void* b) { return sdscmp((sds)a, (sds)b) == 0; }
static void sdsDtor(dict*, void* k) { sdsfree((sds)k); }
static dictType testType = {sdsHash, nullptr, nullptr, sdsKeyCmp, sdsDtor, nullptr};

static sds key(int i) { return sdsfromlonglong(i); }

TEST(dict, add_find_delete) {
    dict* d = dictCreate(&testType);
    for (int i = 0; i < 1000; i++) EXPECT_EQ(dictAdd(d, key(i), (void*)(intptr_t)i), DICT_OK);
    EXPECT_EQ(dictSize(d), 1000u);
    sds k = key(10);
    EXPECT_EQ(dictAdd(d, k, nullptr), DICT_ERR);  // 重复
    EXPECT_EQ((intptr_t)dictFetchValue(d, k), 10);
    EXPECT_EQ(dictDelete(d, k), DICT_OK);
    EXPECT_TRUE(dictFind(d, k) == nullptr);
    EXPECT_EQ(dictDelete(d, k), DICT_ERR);
    sdsfree(k);
    EXPECT_EQ(dictSize(d), 999u);
    dictRelease(d);
}

TEST(dict, incremental_rehash) {
    dict* d = dictCreate(&testType);
    for (int i = 0; i < 4; i++) dictAdd(d, key(i), nullptr);
    EXPECT_EQ(dictSlots(d), 4u);
    dictAdd(d, key(4), nullptr);  // 负载因子达到 1 → 开始扩容
    EXPECT_TRUE(dictIsRehashing(d));
    // rehash 期间依然能查到全部元素
    for (int i = 0; i < 5; i++) {
        sds k = key(i);
        EXPECT_TRUE(dictFind(d, k) != nullptr);
        sdsfree(k);
    }
    while (dictRehash(d, 1)) {
    }
    EXPECT_FALSE(dictIsRehashing(d));
    EXPECT_EQ(dictSlots(d), 8u);
    dictRelease(d);
}

TEST(dict, replace_and_resize) {
    dict* d = dictCreate(&testType);
    EXPECT_EQ(dictReplace(d, sdsnew("a"), (void*)1), 1);
    sds a = sdsnew("a");
    EXPECT_EQ(dictReplace(d, a, (void*)2), 0);
    EXPECT_EQ((intptr_t)dictFetchValue(d, a), 2);
    sdsfree(a);  // 覆盖时 key 不会被接管
    for (int i = 0; i < 100; i++) dictAdd(d, key(i), nullptr);
    while (dictRehash(d, 100)) {
    }
    for (int i = 0; i < 100; i++) {
        sds k = key(i);
        dictDelete(d, k);
        sdsfree(k);
    }
    EXPECT_EQ(dictResize(d), DICT_OK);
    while (dictRehash(d, 100)) {
    }
    EXPECT_EQ(dictSlots(d), 4u);
    dictRelease(d);
}

TEST(dict, safe_iterator_delete) {
    dict* d = dictCreate(&testType);
    for (int i = 0; i < 100; i++) dictAdd(d, key(i), nullptr);
    dictIterator* it = dictGetSafeIterator(d);
    dictEntry* de;
    int n = 0;
    while ((de = dictNext(it))) {
        dictDelete(d, dictGetKey(de));
        n++;
    }
    dictReleaseIterator(it);
    EXPECT_EQ(n, 100);
    EXPECT_EQ(dictSize(d), 0u);
    dictRelease(d);
}

static void scanCb(void* priv, const dictEntry* de) {
    ((std::set<std::string>*)priv)->insert((sds)de->key);
}

TEST(dict, scan_covers_all_during_rehash) {
    dict* d = dictCreate(&testType);
    for (int i = 0; i < 200; i++) dictAdd(d, key(i), nullptr);
    std::set<std::string> seen;
    unsigned long cursor = 0;
    int round = 0;
    do {
        cursor = dictScan(d, cursor, scanCb, &seen);
        // 扫描过程中继续插入导致扩容，原有 200 个元素仍须全部被扫到
        if (round++ == 3)
            for (int i = 200; i < 600; i++) dictAdd(d, key(i), nullptr);
    } while (cursor != 0);
    for (int i = 0; i < 200; i++) EXPECT_TRUE(seen.count(std::to_string(i)) == 1);
    dictRelease(d);
}

TEST(dict, random_and_sample) {
    dict* d = dictCreate(&testType);
    EXPECT_TRUE(dictGetRandomKey(d) == nullptr);
    for (int i = 0; i < 50; i++) dictAdd(d, key(i), nullptr);
    EXPECT_TRUE(dictGetRandomKey(d) != nullptr);
    dictEntry* des[10];
    unsigned n = dictGetSomeKeys(d, des, 10);
    EXPECT_TRUE(n > 0 && n <= 10);
    dictRelease(d);
}

TEST(dict, siphash_case) {
    const char* a = "Hello";
    const char* b = "hELLO";
    EXPECT_EQ(dictGenCaseHashFunction((const unsigned char*)a, 5), dictGenCaseHashFunction((const unsigned char*)b, 5));
    EXPECT_NE(dictGenHashFunction(a, 5), dictGenHashFunction(b, 5));
}
