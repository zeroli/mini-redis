// 第 15 步：有序集合
#include "cmd_helper.h"
#include "test.h"

using namespace mredis;

TEST(zset, basic_commands) {
    flushAll();
    FakeClient fc;
    EXPECT_EQ(fc.run({"ZADD", "z", "1", "a", "2", "b", "3", "c"}).integer, 3);
    EXPECT_EQ(fc.run({"ZADD", "z", "1.5", "a"}).integer, 0);
    EXPECT_EQ(fc.run({"ZCARD", "z"}).integer, 3);
    EXPECT_EQ(fc.str({"ZSCORE", "z", "a"}), "1.5");
    EXPECT_EQ(fc.str({"ZSCORE", "z", "nope"}), "(nil)");
    EXPECT_EQ(fc.str({"ZMSCORE", "z", "b", "nope"}), "[2,(nil)]");
    EXPECT_EQ(fc.str({"ZRANGE", "z", "0", "-1"}), "[a,b,c]");
    EXPECT_EQ(fc.str({"ZRANGE", "z", "0", "0", "WITHSCORES"}), "[a,1.5]");
    EXPECT_EQ(fc.str({"ZREVRANGE", "z", "0", "1"}), "[c,b]");
    EXPECT_EQ(fc.run({"ZRANK", "z", "c"}).integer, 2);
    EXPECT_EQ(fc.run({"ZREVRANK", "z", "c"}).integer, 0);
    EXPECT_EQ(fc.str({"ZINCRBY", "z", "10", "a"}), "11.5");
    EXPECT_EQ(fc.str({"ZRANGE", "z", "0", "-1"}), "[b,c,a]");
    EXPECT_EQ(fc.run({"ZREM", "z", "a", "x"}).integer, 1);
    EXPECT_EQ(fc.str({"ZPOPMIN", "z"}), "[b,2]");
    EXPECT_EQ(fc.str({"ZPOPMAX", "z", "5"}), "[c,3]");
    EXPECT_EQ(fc.run({"EXISTS", "z"}).integer, 0);
    fc.run({"SET", "s", "v"});
    EXPECT_EQ(fc.run({"ZADD", "s", "1", "a"}).type, '-');
}

TEST(zset, zadd_flags) {
    flushAll();
    FakeClient fc;
    fc.run({"ZADD", "z", "5", "a"});
    EXPECT_EQ(fc.run({"ZADD", "z", "NX", "1", "a", "1", "b"}).integer, 1);
    EXPECT_EQ(fc.str({"ZSCORE", "z", "a"}), "5");
    EXPECT_EQ(fc.run({"ZADD", "z", "XX", "7", "a", "1", "c"}).integer, 0);
    EXPECT_EQ(fc.str({"ZSCORE", "z", "a"}), "7");
    EXPECT_EQ(fc.str({"ZSCORE", "z", "c"}), "(nil)");
    EXPECT_EQ(fc.run({"ZADD", "z", "GT", "CH", "3", "a"}).integer, 0);
    EXPECT_EQ(fc.run({"ZADD", "z", "GT", "CH", "9", "a"}).integer, 1);
    EXPECT_EQ(fc.run({"ZADD", "z", "LT", "CH", "0", "b"}).integer, 1);
    EXPECT_EQ(fc.str({"ZADD", "z", "INCR", "1", "a"}), "10");
    EXPECT_EQ(fc.str({"ZADD", "z", "NX", "INCR", "1", "a"}), "(nil)");
    EXPECT_EQ(fc.run({"ZADD", "z", "NX", "XX", "1", "a"}).type, '-');
    EXPECT_EQ(fc.run({"ZADD", "z", "1", "a", "notnum", "b"}).type, '-');
    EXPECT_EQ(fc.run({"ZADD", "z"}).type, '-');
    EXPECT_EQ(fc.run({"ZADD", "nokey", "XX", "1", "a"}).integer, 0);
    EXPECT_EQ(fc.run({"EXISTS", "nokey"}).integer, 0);
}

static void checkRanges(FakeClient& fc) {
    EXPECT_EQ(fc.str({"ZRANGEBYSCORE", "z", "2", "4"}), "[m2,m3,m4]");
    EXPECT_EQ(fc.str({"ZRANGEBYSCORE", "z", "(2", "4"}), "[m3,m4]");
    EXPECT_EQ(fc.str({"ZRANGEBYSCORE", "z", "-inf", "+inf", "LIMIT", "1", "2"}), "[m1,m2]");
    EXPECT_EQ(fc.str({"ZRANGEBYSCORE", "z", "1", "(2", "WITHSCORES"}), "[m1,1]");
    EXPECT_EQ(fc.str({"ZREVRANGEBYSCORE", "z", "4", "(2"}), "[m4,m3]");
    EXPECT_EQ(fc.str({"ZREVRANGEBYSCORE", "z", "+inf", "-inf", "LIMIT", "0", "2"}), "[m9,m8]");
    EXPECT_EQ(fc.run({"ZCOUNT", "z", "(0", "5"}).integer, 5);
    EXPECT_EQ(fc.run({"ZCOUNT", "z", "100", "200"}).integer, 0);
    EXPECT_EQ(fc.str({"ZREVRANGE", "z", "0", "2"}), "[m9,m8,m7]");
    EXPECT_EQ(fc.str({"ZRANGE", "z", "-2", "-1"}), "[m8,m9]");
    EXPECT_EQ(fc.run({"ZRANK", "z", "m5"}).integer, 5);
    EXPECT_EQ(fc.run({"ZREVRANK", "z", "m5"}).integer, 4);
    EXPECT_EQ(fc.run({"ZRANGEBYSCORE", "z", "x", "1"}).type, '-');
}

TEST(zset, ranges_both_encodings) {
    flushAll();
    FakeClient fc;
    for (int i = 9; i >= 0; i--) fc.run({"ZADD", "z", std::to_string(i), "m" + std::to_string(i)});
    EXPECT_EQ(fc.str({"OBJECT", "ENCODING", "z"}), "listpack");
    checkRanges(fc);
    // 超过阈值转为 skiplist，结果应一致
    fc.run({"CONFIG", "SET", "zset-max-listpack-entries", "10"});
    fc.run({"ZADD", "z", "1000", "big"});
    fc.run({"ZREM", "z", "big"});
    fc.run({"CONFIG", "SET", "zset-max-listpack-entries", "128"});
    EXPECT_EQ(fc.str({"OBJECT", "ENCODING", "z"}), "skiplist");
    checkRanges(fc);
    // 长 member 直接创建 skiplist
    fc.run({"ZADD", "long", "1", std::string(100, 'x')});
    EXPECT_EQ(fc.str({"OBJECT", "ENCODING", "long"}), "skiplist");
}

TEST(zset, skiplist_score_update) {
    flushAll();
    FakeClient fc;
    fc.run({"CONFIG", "SET", "zset-max-listpack-entries", "0"});
    fc.run({"ZADD", "z", "1", "a", "2", "b", "3", "c"});
    EXPECT_EQ(fc.str({"OBJECT", "ENCODING", "z"}), "skiplist");
    fc.run({"ZADD", "z", "10", "a"});
    EXPECT_EQ(fc.str({"ZRANGE", "z", "0", "-1", "WITHSCORES"}), "[b,2,c,3,a,10]");
    EXPECT_EQ(fc.str({"ZSCORE", "z", "a"}), "10");
    fc.run({"ZINCRBY", "z", "-20", "a"});
    EXPECT_EQ(fc.str({"ZRANGE", "z", "0", "0"}), "[a]");
    EXPECT_EQ(fc.run({"ZREM", "z", "a", "b", "c"}).integer, 3);
    EXPECT_EQ(fc.run({"EXISTS", "z"}).integer, 0);
    fc.run({"CONFIG", "SET", "zset-max-listpack-entries", "128"});
}
