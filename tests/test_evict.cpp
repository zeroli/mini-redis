// 第 20 步：内存统计与 maxmemory 淘汰
#include "cmd_helper.h"
#include "test.h"
#include "zmalloc.h"

using namespace mredis;

static robj* valueOf(const std::string& key) {
    sds k = sdsnew(key.c_str());
    robj* o = (robj*)dictFetchValue(server.db[0].dict, k);
    sdsfree(k);
    return o;
}

static void resetMemoryConfig(FakeClient& fc) {
    fc.run({"CONFIG", "SET", "maxmemory", "0"});
    fc.run({"CONFIG", "SET", "maxmemory-policy", "noeviction"});
    fc.run({"CONFIG", "SET", "maxmemory-samples", "5"});
}

// 写入 n 个键，返回平均每个键占用的字节数
static size_t fillKeys(FakeClient& fc, const char* prefix, int n, bool with_ttl = false) {
    size_t before = zmalloc_used_memory();
    std::string val(100, 'x');
    for (int i = 0; i < n; i++) {
        std::string k = prefix + std::to_string(i);
        if (with_ttl)
            fc.run({"SET", k, val, "EX", std::to_string(1000 + i)});
        else
            fc.run({"SET", k, val});
    }
    return (zmalloc_used_memory() - before) / n;
}

TEST(evict, zmalloc_accounting) {
    size_t before = zmalloc_used_memory();
    void* p = zmalloc(1000);
    EXPECT_TRUE(zmalloc_used_memory() >= before + 1000);
    p = zrealloc(p, 5000);
    EXPECT_TRUE(zmalloc_used_memory() >= before + 5000);
    zfree(p);
    EXPECT_EQ(zmalloc_used_memory(), before);
    // new/delete 同样计入
    auto* v = new std::vector<char>(4096);
    EXPECT_TRUE(zmalloc_used_memory() >= before + 4096);
    delete v;
    EXPECT_EQ(zmalloc_used_memory(), before);
}

TEST(evict, config_and_info) {
    flushAll();
    FakeClient fc;
    EXPECT_EQ(fc.str({"CONFIG", "SET", "maxmemory", "1mb"}), "OK");
    EXPECT_EQ(fc.str({"CONFIG", "GET", "maxmemory"}), "[maxmemory,1048576]");
    EXPECT_EQ(fc.str({"CONFIG", "SET", "maxmemory", "0"}), "OK");
    EXPECT_EQ(fc.run({"CONFIG", "SET", "maxmemory-policy", "bogus"}).type, '-');
    EXPECT_EQ(fc.str({"CONFIG", "SET", "maxmemory-policy", "allkeys-lru"}), "OK");
    std::string info = fc.str({"INFO", "memory"});
    EXPECT_TRUE(info.find("used_memory:") != std::string::npos);
    EXPECT_TRUE(info.find("maxmemory_policy:allkeys-lru") != std::string::npos);
    resetMemoryConfig(fc);
}

TEST(evict, noeviction_rejects_denyoom) {
    flushAll();
    FakeClient fc;
    fc.run({"SET", "a", "1"});
    // 把上限设在当前用量之下：noeviction 删不动，写命令返回 OOM，读和 DEL 仍可用
    fc.run({"CONFIG", "SET", "maxmemory", std::to_string(zmalloc_used_memory() / 2)});
    EXPECT_EQ(fc.str({"SET", "b", "2"}).substr(0, 3), "OOM");
    EXPECT_EQ(fc.str({"GET", "a"}), "1");
    EXPECT_EQ(fc.str({"DEL", "a"}), "1");
    // 事务里遇到 OOM 也会让 EXEC 失败
    fc.run({"MULTI"});
    fc.run({"SET", "c", "3"});
    EXPECT_EQ(fc.str({"EXEC"}).substr(0, 9), "EXECABORT");
    resetMemoryConfig(fc);
}

TEST(evict, allkeys_lru_keeps_recent_keys) {
    flushAll();
    FakeClient fc;
    size_t per = fillKeys(fc, "k", 200);
    // 前 100 个键“很久没访问”，后 100 个刚访问过
    unsigned int now = LRU_CLOCK();
    for (int i = 0; i < 100; i++) valueOf("k" + std::to_string(i))->lru = (now - 1000) & LRU_CLOCK_MAX;
    long long evicted_before = server.stat_evictedkeys;

    fc.run({"CONFIG", "SET", "maxmemory-policy", "allkeys-lru"});
    fc.run({"CONFIG", "SET", "maxmemory-samples", "64"});
    fc.run({"CONFIG", "SET", "maxmemory", std::to_string(zmalloc_used_memory() - 50 * per)});

    long long evicted = server.stat_evictedkeys - evicted_before;
    EXPECT_TRUE(evicted >= 40 && evicted <= 100);
    EXPECT_TRUE(zmalloc_used_memory() <= (size_t)server.maxmemory + 4096);
    // 被淘汰的都应该是旧键
    for (int i = 100; i < 200; i++) EXPECT_EQ(fc.str({"EXISTS", "k" + std::to_string(i)}), "1");
    // 淘汰后写命令可以继续执行（会继续淘汰旧键腾出空间）
    EXPECT_EQ(fc.str({"SET", "new", "v"}), "OK");
    resetMemoryConfig(fc);
}

TEST(evict, volatile_ttl_and_volatile_only) {
    flushAll();
    FakeClient fc;
    fillKeys(fc, "p", 50);                // 没有 TTL 的键永远不会被 volatile-* 淘汰
    size_t per = fillKeys(fc, "t", 50, true);  // t0 的 TTL 最短
    fc.run({"CONFIG", "SET", "maxmemory-policy", "volatile-ttl"});
    fc.run({"CONFIG", "SET", "maxmemory-samples", "64"});
    fc.run({"CONFIG", "SET", "maxmemory", std::to_string(zmalloc_used_memory() - 10 * per)});
    EXPECT_EQ(fc.str({"EXISTS", "t0"}), "0");
    EXPECT_EQ(fc.str({"EXISTS", "t49"}), "1");
    for (int i = 0; i < 50; i++) EXPECT_EQ(fc.str({"EXISTS", "p" + std::to_string(i)}), "1");

    // 上限低到把所有带 TTL 的键删光也不够：之后写命令 OOM
    fc.run({"CONFIG", "SET", "maxmemory", std::to_string(zmalloc_used_memory() - 100 * per)});
    EXPECT_EQ(fc.str({"DBSIZE"}), "50");
    EXPECT_EQ(fc.str({"SET", "x", "y"}).substr(0, 3), "OOM");
    resetMemoryConfig(fc);
}

TEST(evict, lfu_counter_and_eviction) {
    flushAll();
    FakeClient fc;
    fc.run({"CONFIG", "SET", "maxmemory-policy", "allkeys-lfu"});
    fc.run({"SET", "hot", "v"});
    // 新键从 LFU_INIT_VAL 开始
    EXPECT_EQ(fc.str({"OBJECT", "FREQ", "hot"}), "5");
    for (int i = 0; i < 200; i++) fc.run({"GET", "hot"});
    long long freq = std::stoll(fc.str({"OBJECT", "FREQ", "hot"}));
    EXPECT_TRUE(freq > 5 && freq < 20);  // 对数计数：200 次访问只增长了几
    EXPECT_EQ(fc.run({"OBJECT", "IDLETIME", "hot"}).type, '-');

    size_t per = fillKeys(fc, "c", 100);
    for (int i = 0; i < 50; i++)
        for (int j = 0; j < 30; j++) fc.run({"GET", "c" + std::to_string(i)});
    fc.run({"CONFIG", "SET", "maxmemory-samples", "64"});
    fc.run({"CONFIG", "SET", "maxmemory", std::to_string(zmalloc_used_memory() - 30 * per)});
    EXPECT_EQ(fc.str({"EXISTS", "hot"}), "1");
    for (int i = 0; i < 50; i++) EXPECT_EQ(fc.str({"EXISTS", "c" + std::to_string(i)}), "1");
    resetMemoryConfig(fc);
    EXPECT_EQ(fc.run({"OBJECT", "FREQ", "hot"}).type, '-');
}
