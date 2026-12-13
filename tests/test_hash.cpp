// 第 13 步：哈希类型
#include "cmd_helper.h"
#include "test.h"

using namespace mredis;

TEST(hash, basic_commands) {
    flushAll();
    FakeClient fc;
    EXPECT_EQ(fc.run({"HSET", "h", "name", "redis", "ver", "7"}).integer, 2);
    EXPECT_EQ(fc.run({"HSET", "h", "ver", "8", "lang", "c"}).integer, 1);  // 只统计新增的 field
    EXPECT_EQ(fc.str({"HGET", "h", "ver"}), "8");
    EXPECT_EQ(fc.str({"HGET", "h", "nope"}), "(nil)");
    EXPECT_EQ(fc.str({"HGET", "nokey", "f"}), "(nil)");
    EXPECT_EQ(fc.str({"HMGET", "h", "name", "nope", "lang"}), "[redis,(nil),c]");
    EXPECT_EQ(fc.str({"HMGET", "nokey", "a", "b"}), "[(nil),(nil)]");
    EXPECT_EQ(fc.run({"HLEN", "h"}).integer, 3);
    EXPECT_EQ(fc.run({"HSTRLEN", "h", "name"}).integer, 5);
    EXPECT_EQ(fc.run({"HEXISTS", "h", "lang"}).integer, 1);
    EXPECT_EQ(fc.run({"HEXISTS", "h", "x"}).integer, 0);
    EXPECT_EQ(fc.str({"HGETALL", "h"}), "[name,redis,ver,8,lang,c]");
    EXPECT_EQ(fc.str({"HKEYS", "h"}), "[name,ver,lang]");
    EXPECT_EQ(fc.str({"HVALS", "h"}), "[redis,8,c]");
    EXPECT_EQ(fc.run({"HSETNX", "h", "name", "x"}).integer, 0);
    EXPECT_EQ(fc.run({"HSETNX", "h", "new", "x"}).integer, 1);
    EXPECT_EQ(fc.str({"HMSET", "h", "a", "1"}), "OK");
    EXPECT_EQ(fc.run({"HDEL", "h", "a", "new", "nope"}).integer, 2);
    EXPECT_EQ(fc.run({"HDEL", "h", "name", "ver", "lang"}).integer, 3);
    EXPECT_EQ(fc.run({"EXISTS", "h"}).integer, 0);  // 删空后键消失
    EXPECT_EQ(fc.run({"HSET", "h", "a"}).type, '-');
    EXPECT_EQ(fc.str({"HGETALL", "nokey"}), "[]");
}

TEST(hash, incr) {
    flushAll();
    FakeClient fc;
    EXPECT_EQ(fc.run({"HINCRBY", "h", "n", "5"}).integer, 5);
    EXPECT_EQ(fc.run({"HINCRBY", "h", "n", "-7"}).integer, -2);
    fc.run({"HSET", "h", "s", "abc"});
    EXPECT_EQ(fc.str({"HINCRBY", "h", "s", "1"}), "ERR hash value is not an integer");
    EXPECT_EQ(fc.run({"HINCRBY", "h", "n", "x"}).type, '-');
    EXPECT_EQ(fc.str({"HINCRBYFLOAT", "h", "f", "10.5"}), "10.5");
    EXPECT_EQ(fc.str({"HINCRBYFLOAT", "h", "f", "0.1"}), "10.6");
    EXPECT_EQ(fc.str({"HGET", "h", "f"}), "10.6");
    fc.run({"HSET", "h", "big", "9223372036854775807"});
    EXPECT_EQ(fc.run({"HINCRBY", "h", "big", "1"}).type, '-');
}

TEST(hash, encoding_conversion) {
    flushAll();
    FakeClient fc;
    fc.run({"CONFIG", "SET", "hash-max-listpack-entries", "4"});
    for (int i = 0; i < 4; i++) fc.run({"HSET", "h", "f" + std::to_string(i), std::to_string(i)});
    EXPECT_EQ(fc.str({"OBJECT", "ENCODING", "h"}), "listpack");
    fc.run({"HSET", "h", "f4", "4"});
    EXPECT_EQ(fc.str({"OBJECT", "ENCODING", "h"}), "hashtable");
    // 转换后数据完整
    EXPECT_EQ(fc.run({"HLEN", "h"}).integer, 5);
    EXPECT_EQ(fc.str({"HGET", "h", "f2"}), "2");
    EXPECT_EQ(fc.run({"HINCRBY", "h", "f2", "10"}).integer, 12);
    EXPECT_EQ(fc.run({"HSET", "h", "f2", "x"}).integer, 0);
    EXPECT_EQ(fc.str({"HGET", "h", "f2"}), "x");
    EXPECT_EQ(fc.run({"HGETALL", "h"}).elems.size(), 10u);
    // HT 不会转回 listpack
    fc.run({"HDEL", "h", "f0", "f1", "f2"});
    EXPECT_EQ(fc.str({"OBJECT", "ENCODING", "h"}), "hashtable");
    // 长 value 触发转换
    fc.run({"HSET", "h2", "k", "short"});
    EXPECT_EQ(fc.str({"OBJECT", "ENCODING", "h2"}), "listpack");
    fc.run({"HSET", "h2", "k2", std::string(65, 'v')});
    EXPECT_EQ(fc.str({"OBJECT", "ENCODING", "h2"}), "hashtable");
    EXPECT_EQ(fc.str({"HGET", "h2", "k"}), "short");
    fc.run({"CONFIG", "SET", "hash-max-listpack-entries", "128"});
}

TEST(hash, wrongtype) {
    flushAll();
    FakeClient fc;
    fc.run({"SET", "s", "v"});
    EXPECT_EQ(fc.run({"HSET", "s", "f", "v"}).type, '-');
    EXPECT_EQ(fc.run({"HGET", "s", "f"}).type, '-');
    EXPECT_EQ(fc.run({"HGETALL", "s"}).type, '-');
    fc.run({"HSET", "h", "f", "v"});
    EXPECT_EQ(fc.str({"TYPE", "h"}), "hash");
    EXPECT_EQ(fc.run({"GET", "h"}).type, '-');
}
