// 第 11 步：键过期（惰性删除 + 定期删除）
#include <chrono>
#include <thread>

#include "cmd_helper.h"
#include "test.h"

using namespace mredis;

static void sleepMs(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

TEST(expire, expire_ttl_persist) {
    flushAll();
    FakeClient fc;
    fc.run({"SET", "k", "v"});
    EXPECT_EQ(fc.run({"TTL", "k"}).integer, -1);
    EXPECT_EQ(fc.run({"TTL", "nokey"}).integer, -2);
    EXPECT_EQ(fc.run({"EXPIRE", "k", "100"}).integer, 1);
    EXPECT_EQ(fc.run({"TTL", "k"}).integer, 100);
    long long pttl = fc.run({"PTTL", "k"}).integer;
    EXPECT_TRUE(pttl > 99000 && pttl <= 100000);
    EXPECT_EQ(fc.run({"EXPIRE", "nokey", "100"}).integer, 0);
    EXPECT_EQ(fc.run({"PERSIST", "k"}).integer, 1);
    EXPECT_EQ(fc.run({"PERSIST", "k"}).integer, 0);
    EXPECT_EQ(fc.run({"TTL", "k"}).integer, -1);
    // 绝对时间
    long long at = mstime() / 1000 + 1000;
    EXPECT_EQ(fc.run({"EXPIREAT", "k", std::to_string(at)}).integer, 1);
    EXPECT_EQ(fc.run({"EXPIRETIME", "k"}).integer, at);
    EXPECT_EQ(fc.run({"PEXPIRETIME", "k"}).integer, at * 1000);
    // SET 默认清除 TTL；KEEPTTL 保留
    fc.run({"SET", "k", "v2", "KEEPTTL"});
    EXPECT_TRUE(fc.run({"TTL", "k"}).integer > 0);
    fc.run({"SET", "k", "v3"});
    EXPECT_EQ(fc.run({"TTL", "k"}).integer, -1);
    EXPECT_EQ(fc.run({"EXPIRE", "k", "abc"}).type, '-');
}

TEST(expire, nx_xx_gt_lt) {
    flushAll();
    FakeClient fc;
    fc.run({"SET", "k", "v"});
    EXPECT_EQ(fc.run({"EXPIRE", "k", "100", "XX"}).integer, 0);
    EXPECT_EQ(fc.run({"EXPIRE", "k", "100", "NX"}).integer, 1);
    EXPECT_EQ(fc.run({"EXPIRE", "k", "200", "NX"}).integer, 0);
    EXPECT_EQ(fc.run({"EXPIRE", "k", "50", "GT"}).integer, 0);
    EXPECT_EQ(fc.run({"EXPIRE", "k", "200", "GT"}).integer, 1);
    EXPECT_EQ(fc.run({"EXPIRE", "k", "300", "LT"}).integer, 0);
    EXPECT_EQ(fc.run({"EXPIRE", "k", "10", "LT"}).integer, 1);
    EXPECT_EQ(fc.run({"TTL", "k"}).integer, 10);
    EXPECT_EQ(fc.run({"EXPIRE", "k", "10", "NX", "XX"}).type, '-');
}

TEST(expire, past_time_deletes_immediately) {
    flushAll();
    FakeClient fc;
    fc.run({"SET", "k", "v"});
    EXPECT_EQ(fc.run({"EXPIRE", "k", "-1"}).integer, 1);
    EXPECT_EQ(fc.run({"EXISTS", "k"}).integer, 0);
}

TEST(expire, lazy_expire) {
    flushAll();
    FakeClient fc;
    server.active_expire_enabled = 0;
    fc.run({"SET", "k", "v", "PX", "5"});
    EXPECT_EQ(dictSize(fc.c->db->expires), 1u);
    sleepMs(20);
    // 还没被访问：键仍然在字典里
    EXPECT_EQ(dictSize(fc.c->db->dict), 1u);
    long long before = server.stat_expiredkeys;
    EXPECT_EQ(fc.str({"GET", "k"}), "(nil)");
    EXPECT_EQ(dictSize(fc.c->db->dict), 0u);
    EXPECT_EQ(dictSize(fc.c->db->expires), 0u);
    EXPECT_EQ(server.stat_expiredkeys, before + 1);
    // KEYS 跳过过期键
    fc.run({"SET", "a", "1", "PX", "5"});
    fc.run({"SET", "b", "1"});
    sleepMs(20);
    EXPECT_EQ(fc.str({"KEYS", "*"}), "[b]");
    EXPECT_EQ(fc.str({"RANDOMKEY"}), "b");
    server.active_expire_enabled = 1;
}

TEST(expire, active_expire_cycle) {
    flushAll();
    FakeClient fc;
    for (int i = 0; i < 500; i++) fc.run({"SET", "tmp:" + std::to_string(i), "v", "PX", "5"});
    for (int i = 0; i < 100; i++) fc.run({"SET", "keep:" + std::to_string(i), "v", "EX", "1000"});
    for (int i = 0; i < 100; i++) fc.run({"SET", "noexp:" + std::to_string(i), "v"});
    sleepMs(20);
    // 多次调用（模拟 serverCron），过期键应被逐步清理干净，而且不需要任何访问
    for (int i = 0; i < 50 && dictSize(fc.c->db->dict) > 200; i++) activeExpireCycle();
    EXPECT_EQ(dictSize(fc.c->db->dict), 200u);
    EXPECT_EQ(dictSize(fc.c->db->expires), 100u);
    EXPECT_TRUE(fc.c->db->avg_ttl > 0);
}

TEST(expire, set_ex_px_setex_getex) {
    flushAll();
    FakeClient fc;
    EXPECT_EQ(fc.str({"SET", "k", "v", "EX", "100"}), "OK");
    EXPECT_EQ(fc.run({"TTL", "k"}).integer, 100);
    EXPECT_EQ(fc.run({"SET", "k", "v", "EX", "0"}).type, '-');
    EXPECT_EQ(fc.run({"SET", "k", "v", "EX", "10", "PX", "10"}).type, '-');
    EXPECT_EQ(fc.run({"SET", "k", "v", "EX"}).type, '-');
    EXPECT_EQ(fc.str({"SET", "k", "v", "PXAT", std::to_string(mstime() + 50000)}), "OK");
    EXPECT_TRUE(fc.run({"PTTL", "k"}).integer > 49000);
    EXPECT_EQ(fc.str({"SETEX", "s", "100", "v"}), "OK");
    EXPECT_EQ(fc.run({"TTL", "s"}).integer, 100);
    EXPECT_EQ(fc.str({"PSETEX", "p", "100000", "v"}), "OK");
    EXPECT_EQ(fc.run({"TTL", "p"}).integer, 100);
    EXPECT_EQ(fc.run({"SETEX", "s", "-1", "v"}).type, '-');
    fc.run({"SET", "g", "val"});
    EXPECT_EQ(fc.str({"GETEX", "g", "EX", "100"}), "val");
    EXPECT_EQ(fc.run({"TTL", "g"}).integer, 100);
    EXPECT_EQ(fc.str({"GETEX", "g", "PERSIST"}), "val");
    EXPECT_EQ(fc.run({"TTL", "g"}).integer, -1);
    EXPECT_EQ(fc.str({"GETEX", "nokey"}), "(nil)");
    EXPECT_EQ(fc.run({"GETEX", "g", "EX", "1", "PERSIST"}).type, '-');
}

TEST(expire, rename_keeps_ttl_and_info) {
    flushAll();
    FakeClient fc;
    fc.run({"SET", "a", "v", "EX", "100"});
    fc.run({"RENAME", "a", "b"});
    EXPECT_EQ(fc.run({"TTL", "b"}).integer, 100);
    EXPECT_TRUE(fc.str({"INFO", "keyspace"}).find("db0:keys=1,expires=1") != std::string::npos);
    fc.run({"DEL", "b"});
    EXPECT_EQ(dictSize(fc.c->db->expires), 0u);
}
