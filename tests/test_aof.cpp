// 第 17 步：AOF 持久化
#include <cstdio>
#include <fstream>
#include <sstream>

#include "aof.h"
#include "cmd_helper.h"
#include "test.h"

using namespace mredis;

static const char* kAofFile = "test-mredis.aof";

static std::string readFile(const char* path) {
    std::ifstream in(path, std::ios::binary);
    std::stringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

static void enableAof(FakeClient& fc) {
    std::remove(kAofFile);
    fc.run({"CONFIG", "SET", "appendfilename", kAofFile});
    fc.run({"CONFIG", "SET", "appendfsync", "always"});
    EXPECT_EQ(fc.str({"CONFIG", "SET", "appendonly", "yes"}), "OK");
}

static void disableAof(FakeClient& fc) {
    fc.run({"CONFIG", "SET", "appendonly", "no"});
    fc.run({"CONFIG", "SET", "appendfsync", "everysec"});
    std::remove(kAofFile);
}

TEST(aof, feed_format_and_rewrites) {
    flushAll();
    FakeClient fc;
    enableAof(fc);
    fc.run({"SET", "k", "v"});
    fc.run({"GET", "k"});            // 只读：不传播
    fc.run({"DEL", "nokey"});        // 未修改数据：不传播
    fc.run({"SELECT", "2"});
    fc.run({"SET", "a", "1", "EX", "100"});  // 改写为 SET a 1 PXAT <ts>
    fc.run({"SELECT", "0"});
    fc.run({"SADD", "s", "x"});
    fc.run({"SPOP", "s"});            // 改写为 SREM s x
    flushAppendOnlyFile(1);
    std::string aof = readFile(kAofFile);
    EXPECT_TRUE(aof.find("*3\r\n$3\r\nSET\r\n$1\r\nk\r\n$1\r\nv\r\n") != std::string::npos);
    EXPECT_TRUE(aof.find("GET") == std::string::npos);
    EXPECT_TRUE(aof.find("nokey") == std::string::npos);
    EXPECT_TRUE(aof.find("$6\r\nSELECT\r\n$1\r\n2\r\n") != std::string::npos);
    EXPECT_TRUE(aof.find("PXAT") != std::string::npos);
    EXPECT_TRUE(aof.find("$4\r\nSREM\r\n$1\r\ns\r\n$1\r\nx\r\n") != std::string::npos);
    EXPECT_TRUE(aof.find("SPOP") == std::string::npos);
    disableAof(fc);
}

TEST(aof, expired_key_propagates_del) {
    flushAll();
    FakeClient fc;
    enableAof(fc);
    fc.run({"SET", "t", "v", "PX", "1"});
    long long until = mstime() + 5;
    while (mstime() < until) {}
    EXPECT_EQ(fc.str({"GET", "t"}), "(nil)");  // 惰性删除 → DEL
    flushAppendOnlyFile(1);
    std::string aof = readFile(kAofFile);
    EXPECT_TRUE(aof.find("*2\r\n$3\r\nDEL\r\n$1\r\nt\r\n") != std::string::npos);
    disableAof(fc);
}

TEST(aof, load_and_rewrite_roundtrip) {
    flushAll();
    FakeClient fc;
    enableAof(fc);
    for (int i = 0; i < 100; i++) fc.run({"INCR", "counter"});
    fc.run({"RPUSH", "list", "a", "b", "c"});
    fc.run({"LPOP", "list"});
    fc.run({"HSET", "h", "f", "v"});
    fc.run({"ZADD", "z", "1.5", "m"});
    fc.run({"SADD", "set", "1", "2"});
    fc.run({"SET", "ttl", "x", "EX", "1000"});
    fc.run({"SELECT", "5"});
    fc.run({"SET", "in5", "yes"});
    fc.run({"SELECT", "0"});
    flushAppendOnlyFile(1);
    size_t before = readFile(kAofFile).size();

    auto verify = [&]() {
        EXPECT_EQ(fc.str({"GET", "counter"}), "100");
        EXPECT_EQ(fc.str({"LRANGE", "list", "0", "-1"}), "[b,c]");
        EXPECT_EQ(fc.str({"HGET", "h", "f"}), "v");
        EXPECT_EQ(fc.str({"ZSCORE", "z", "m"}), "1.5");
        EXPECT_EQ(fc.run({"SCARD", "set"}).integer, 2);
        EXPECT_TRUE(fc.run({"TTL", "ttl"}).integer > 900);
        fc.run({"SELECT", "5"});
        EXPECT_EQ(fc.str({"GET", "in5"}), "yes");
        fc.run({"SELECT", "0"});
    };
    // 1. 重放原始 AOF
    emptyData(-1);
    EXPECT_EQ(loadAppendOnlyFile(kAofFile), C_OK);
    verify();
    // 2. 重写：100 条 INCR 合并成一条 SET，文件变小，且重放结果相同
    EXPECT_EQ(fc.str({"BGREWRITEAOF"}), "Background append only file rewriting started");
    size_t after = readFile(kAofFile).size();
    EXPECT_TRUE(after < before);
    // 重写后继续追加仍然生效
    fc.run({"SET", "after", "rewrite"});
    flushAppendOnlyFile(1);
    emptyData(-1);
    EXPECT_EQ(loadAppendOnlyFile(kAofFile), C_OK);
    verify();
    EXPECT_EQ(fc.str({"GET", "after"}), "rewrite");
    disableAof(fc);
}

TEST(aof, truncated_tail_is_tolerated) {
    flushAll();
    {
        std::ofstream out(kAofFile, std::ios::binary);
        out << "*3\r\n$3\r\nSET\r\n$1\r\na\r\n$1\r\n1\r\n";
        out << "*3\r\n$3\r\nSET\r\n$1\r\nb\r\n$5\r\nhel";  // 写到一半宕机
    }
    EXPECT_EQ(loadAppendOnlyFile(kAofFile), C_OK);
    FakeClient fc;
    EXPECT_EQ(fc.str({"GET", "a"}), "1");
    EXPECT_EQ(fc.run({"EXISTS", "b"}).integer, 0);
    EXPECT_EQ(readFile(kAofFile), std::string("*3\r\n$3\r\nSET\r\n$1\r\na\r\n$1\r\n1\r\n"));  // 已截断
    std::remove(kAofFile);
}
