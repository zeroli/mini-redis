// 第 16 步：RDB 持久化
#include <cstdio>
#include <cstring>

#include "cmd_helper.h"
#include "crc64.h"
#include "rdb.h"
#include "test.h"

using namespace mredis;

static const char* kRdbFile = "test-mredis-dump.rdb";

TEST(rdb, crc64_vector) {
    // Redis crc64.c 自带的测试向量
    EXPECT_EQ(crc64(0, (const unsigned char*)"123456789", 9), 0xe9c6d914c4b8d9caULL);
}

TEST(rdb, length_and_string_encoding) {
    FILE* fp = std::fopen(kRdbFile, "wb");
    rio w;
    w.fp = fp;
    uint64_t lens[] = {0, 63, 64, 16383, 16384, 4294967295ULL, 4294967296ULL};
    for (uint64_t l : lens) rdbSaveLen(&w, l);
    const char* strs[] = {"0", "-128", "32767", "-2147483648", "2147483648", "007", "hello", ""};
    for (const char* s : strs) rdbSaveRawString(&w, (const unsigned char*)s, std::strlen(s));
    std::fclose(fp);

    fp = std::fopen(kRdbFile, "rb");
    rio r;
    r.fp = fp;
    for (uint64_t l : lens) EXPECT_EQ(rdbLoadLen(&r, nullptr), l);
    for (const char* s : strs) {
        sds got = rdbGenericLoadStringObject(&r);
        EXPECT_TRUE(got != nullptr);
        EXPECT_EQ(std::string(got, sdslen(got)), std::string(s));
        sdsfree(got);
    }
    EXPECT_EQ(w.cksum, r.cksum);
    std::fclose(fp);
    std::remove(kRdbFile);
}

TEST(rdb, debug_reload_all_types) {
    flushAll();
    FakeClient fc;
    fc.run({"CONFIG", "SET", "dbfilename", kRdbFile});
    fc.run({"SET", "str", "hello"});
    fc.run({"SET", "int", "12345"});
    fc.run({"SET", "big", std::string(1000, 'x')});
    fc.run({"SET", "ttl", "v", "PX", "100000"});
    fc.run({"RPUSH", "list", "a", "1", "b"});
    fc.run({"SADD", "intset", "1", "2", "3"});
    fc.run({"SADD", "lpset", "a", "b"});
    fc.run({"HSET", "hash", "f1", "v1", "f2", "2"});
    fc.run({"ZADD", "zset", "1.5", "a", "2", "b"});
    fc.run({"SELECT", "3"});
    fc.run({"SET", "indb3", "yes"});
    fc.run({"SELECT", "0"});
    // 大编码
    fc.run({"CONFIG", "SET", "list-max-listpack-size", "2"});
    fc.run({"CONFIG", "SET", "hash-max-listpack-entries", "1"});
    fc.run({"CONFIG", "SET", "set-max-listpack-entries", "1"});
    fc.run({"CONFIG", "SET", "zset-max-listpack-entries", "1"});
    fc.run({"RPUSH", "biglist", "a", "b", "c", "d"});
    fc.run({"HSET", "bighash", "f1", "v1", "f2", "v2"});
    fc.run({"SADD", "bigset", "x", "y", "z"});
    fc.run({"ZADD", "bigzset", "3", "c", "1", "a", "2", "b"});

    EXPECT_EQ(fc.str({"DEBUG", "RELOAD"}), "OK");
    fc.run({"CONFIG", "SET", "list-max-listpack-size", "128"});
    fc.run({"CONFIG", "SET", "hash-max-listpack-entries", "128"});
    fc.run({"CONFIG", "SET", "set-max-listpack-entries", "128"});
    fc.run({"CONFIG", "SET", "zset-max-listpack-entries", "128"});

    EXPECT_EQ(fc.str({"GET", "str"}), "hello");
    EXPECT_EQ(fc.str({"GET", "int"}), "12345");
    EXPECT_EQ(fc.str({"OBJECT", "ENCODING", "int"}), "int");
    EXPECT_EQ(fc.run({"STRLEN", "big"}).integer, 1000);
    EXPECT_TRUE(fc.run({"PTTL", "ttl"}).integer > 0);
    EXPECT_EQ(fc.str({"LRANGE", "list", "0", "-1"}), "[a,1,b]");
    EXPECT_EQ(fc.str({"OBJECT", "ENCODING", "intset"}), "intset");
    EXPECT_EQ(fc.run({"SCARD", "intset"}).integer, 3);
    EXPECT_EQ(fc.str({"OBJECT", "ENCODING", "lpset"}), "listpack");
    EXPECT_EQ(fc.str({"HGET", "hash", "f2"}), "2");
    EXPECT_EQ(fc.str({"OBJECT", "ENCODING", "hash"}), "listpack");
    EXPECT_EQ(fc.str({"ZRANGE", "zset", "0", "-1", "WITHSCORES"}), "[a,1.5,b,2]");
    EXPECT_EQ(fc.str({"LRANGE", "biglist", "0", "-1"}), "[a,b,c,d]");
    EXPECT_EQ(fc.str({"OBJECT", "ENCODING", "biglist"}), "linkedlist");
    EXPECT_EQ(fc.str({"HGET", "bighash", "f2"}), "v2");
    EXPECT_EQ(fc.str({"OBJECT", "ENCODING", "bighash"}), "hashtable");
    EXPECT_EQ(fc.run({"SISMEMBER", "bigset", "z"}).integer, 1);
    EXPECT_EQ(fc.str({"ZRANGE", "bigzset", "0", "-1"}), "[a,b,c]");
    EXPECT_EQ(fc.str({"OBJECT", "ENCODING", "bigzset"}), "skiplist");
    EXPECT_EQ(fc.run({"DBSIZE"}).integer, 13);
    fc.run({"SELECT", "3"});
    EXPECT_EQ(fc.str({"GET", "indb3"}), "yes");
    fc.run({"SELECT", "0"});
    std::remove(kRdbFile);
}

TEST(rdb, expired_keys_skipped_and_corruption_detected) {
    flushAll();
    FakeClient fc;
    fc.run({"CONFIG", "SET", "dbfilename", kRdbFile});
    fc.run({"SET", "a", "1"});
    fc.run({"SET", "gone", "1", "PX", "1"});
    fc.run({"CONFIG", "SET", "active-expire-enabled", "no"});
    EXPECT_EQ(fc.str({"SAVE"}), "OK");
    EXPECT_EQ(server.dirty, 0);
    EXPECT_TRUE(fc.run({"LASTSAVE"}).integer > 0);
    // 等待过期后加载：过期键不会被载入
    long long until = mstime() + 5;
    while (mstime() < until) {}
    emptyData(-1);
    EXPECT_EQ(rdbLoad(kRdbFile), C_OK);
    EXPECT_EQ(fc.run({"DBSIZE"}).integer, 1);
    // 篡改一个字节：校验和不匹配
    FILE* fp = std::fopen(kRdbFile, "r+b");
    std::fseek(fp, 12, SEEK_SET);
    int ch = std::fgetc(fp);
    std::fseek(fp, 12, SEEK_SET);
    std::fputc(ch ^ 0xFF, fp);
    std::fclose(fp);
    emptyData(-1);
    EXPECT_EQ(rdbLoad(kRdbFile), C_ERR);
    std::remove(kRdbFile);
    fc.run({"CONFIG", "SET", "active-expire-enabled", "yes"});
    fc.run({"CONFIG", "SET", "dbfilename", "dump.rdb"});
    EXPECT_EQ(fc.run({"CONFIG", "SET", "save", "1 2 3"}).type, '-');
    EXPECT_EQ(fc.str({"CONFIG", "SET", "save", ""}), "OK");
    EXPECT_EQ(server.saveparams.size(), 0u);
}
