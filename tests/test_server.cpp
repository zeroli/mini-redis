// 第 10 步：服务器框架、通用键命令与字符串命令
#include "cmd_helper.h"
#include "test.h"

using namespace mredis;

TEST(server, ping_echo_unknown_arity) {
    flushAll();
    FakeClient fc;
    EXPECT_EQ(fc.str({"PING"}), "PONG");
    EXPECT_EQ(fc.str({"ping", "hi"}), "hi");
    EXPECT_EQ(fc.str({"EcHo", "x y"}), "x y");
    RespValue v = fc.run({"nosuch", "a"});
    EXPECT_EQ(v.type, '-');
    EXPECT_TRUE(v.str.find("unknown command 'nosuch'") != std::string::npos);
    v = fc.run({"get"});
    EXPECT_EQ(v.type, '-');
    EXPECT_TRUE(v.str.find("wrong number of arguments") != std::string::npos);
}

TEST(server, config_get_set) {
    FakeClient fc;
    RespValue v = fc.run({"CONFIG", "GET", "hash-max-*-entries"});
    EXPECT_EQ(v.elems.size(), 2u);
    EXPECT_EQ(v.elems[1].str, "128");
    EXPECT_EQ(fc.str({"CONFIG", "SET", "hz", "20"}), "OK");
    EXPECT_EQ(server.hz, 20);
    EXPECT_EQ(fc.run({"CONFIG", "SET", "hz", "abc"}).type, '-');
    EXPECT_EQ(fc.run({"CONFIG", "SET", "port", "1"}).type, '-');
    EXPECT_EQ(fc.str({"CONFIG", "SET", "loglevel", "warning"}), "OK");
    EXPECT_EQ(fc.run({"CONFIG", "GET", "loglevel"}).elems[1].str, "warning");
    fc.run({"CONFIG", "SET", "hz", "10"});
    server.verbosity = LL_WARNING + 1;
}

TEST(server, info_client_command) {
    flushAll();
    FakeClient fc;
    fc.run({"SET", "a", "1"});
    std::string info = fc.str({"INFO"});
    EXPECT_TRUE(info.find("# Server") != std::string::npos);
    EXPECT_TRUE(info.find("db0:keys=1") != std::string::npos);
    EXPECT_TRUE(fc.str({"INFO", "stats"}).find("# Keyspace") == std::string::npos);
    EXPECT_EQ(fc.str({"CLIENT", "SETNAME", "worker"}), "OK");
    EXPECT_EQ(fc.str({"CLIENT", "GETNAME"}), "worker");
    EXPECT_EQ(fc.run({"CLIENT", "SETNAME", "a b"}).type, '-');
    EXPECT_EQ(fc.run({"CLIENT", "ID"}).integer, (long long)fc.c->id);
    EXPECT_TRUE(fc.run({"COMMAND", "COUNT"}).integer > 30);
    EXPECT_EQ(fc.run({"TIME"}).elems.size(), 2u);
}

TEST(db, del_exists_type_select) {
    flushAll();
    FakeClient fc;
    fc.run({"SET", "a", "1"});
    fc.run({"SET", "b", "2"});
    EXPECT_EQ(fc.run({"EXISTS", "a", "b", "c", "a"}).integer, 3);
    EXPECT_EQ(fc.str({"TYPE", "a"}), "string");
    EXPECT_EQ(fc.str({"TYPE", "zz"}), "none");
    EXPECT_EQ(fc.run({"DEL", "a", "c"}).integer, 1);
    EXPECT_EQ(fc.run({"DBSIZE"}).integer, 1);
    EXPECT_EQ(fc.str({"SELECT", "1"}), "OK");
    EXPECT_EQ(fc.run({"DBSIZE"}).integer, 0);
    EXPECT_EQ(fc.str({"GET", "b"}), "(nil)");
    EXPECT_EQ(fc.run({"SELECT", "16"}).type, '-');
    fc.run({"SET", "x", "y"});
    EXPECT_EQ(fc.str({"FLUSHDB"}), "OK");
    EXPECT_EQ(fc.run({"DBSIZE"}).integer, 0);
    fc.run({"SELECT", "0"});
    EXPECT_EQ(fc.run({"DBSIZE"}).integer, 1);
    fc.run({"FLUSHALL"});
    EXPECT_EQ(fc.run({"DBSIZE"}).integer, 0);
}

TEST(db, keys_scan) {
    flushAll();
    FakeClient fc;
    for (int i = 0; i < 100; i++) fc.run({"SET", "user:" + std::to_string(i), "v"});
    fc.run({"SET", "other", "v"});
    EXPECT_EQ(fc.run({"KEYS", "*"}).elems.size(), 101u);
    EXPECT_EQ(fc.run({"KEYS", "user:1?"}).elems.size(), 10u);
    // 用 SCAN 完整遍历：每个键至少出现一次
    std::string cursor = "0";
    std::set<std::string> seen;
    int rounds = 0;
    do {
        RespValue v = fc.run({"SCAN", cursor, "MATCH", "user:*", "COUNT", "7"});
        cursor = v.elems[0].str;
        for (auto& e : v.elems[1].elems) seen.insert(e.str);
        rounds++;
    } while (cursor != "0");
    EXPECT_EQ(seen.size(), 100u);
    EXPECT_TRUE(rounds > 1);
    EXPECT_EQ(fc.run({"SCAN", "abc"}).type, '-');
    RespValue v = fc.run({"SCAN", "0", "TYPE", "list", "COUNT", "1000"});
    EXPECT_EQ(v.elems[1].elems.size(), 0u);
}

TEST(db, rename_randomkey_object) {
    flushAll();
    FakeClient fc;
    EXPECT_EQ(fc.run({"RANDOMKEY"}).isNull, true);
    fc.run({"SET", "a", "hello"});
    EXPECT_EQ(fc.str({"RANDOMKEY"}), "a");
    EXPECT_EQ(fc.str({"RENAME", "a", "b"}), "OK");
    EXPECT_EQ(fc.str({"GET", "b"}), "hello");
    EXPECT_EQ(fc.run({"EXISTS", "a"}).integer, 0);
    EXPECT_EQ(fc.str({"RENAME", "nokey", "c"}), "ERR no such key");
    fc.run({"SET", "c", "1"});
    EXPECT_EQ(fc.run({"RENAMENX", "b", "c"}).integer, 0);
    EXPECT_EQ(fc.run({"RENAMENX", "b", "d"}).integer, 1);
    EXPECT_EQ(fc.str({"OBJECT", "ENCODING", "c"}), "int");
    EXPECT_EQ(fc.str({"OBJECT", "ENCODING", "d"}), "embstr");
    fc.run({"SET", "big", std::string(50, 'x')});
    EXPECT_EQ(fc.str({"OBJECT", "ENCODING", "big"}), "raw");
    EXPECT_TRUE(fc.run({"OBJECT", "REFCOUNT", "c"}).integer > 1000);  // 共享整数
    EXPECT_TRUE(fc.run({"OBJECT", "ENCODING", "zz"}).isNull);
}

TEST(string, set_get_options) {
    flushAll();
    FakeClient fc;
    EXPECT_EQ(fc.str({"SET", "k", "v"}), "OK");
    EXPECT_EQ(fc.str({"GET", "k"}), "v");
    EXPECT_EQ(fc.str({"SET", "k", "v2", "NX"}), "(nil)");
    EXPECT_EQ(fc.str({"SET", "n", "v", "XX"}), "(nil)");
    EXPECT_EQ(fc.str({"SET", "k", "v3", "XX", "GET"}), "v");
    EXPECT_EQ(fc.str({"GET", "k"}), "v3");
    EXPECT_EQ(fc.run({"SET", "k", "v", "NX", "XX"}).type, '-');
    EXPECT_EQ(fc.run({"SETNX", "k", "x"}).integer, 0);
    EXPECT_EQ(fc.run({"SETNX", "new", "x"}).integer, 1);
    EXPECT_EQ(fc.str({"GETSET", "new", "y"}), "x");
    EXPECT_EQ(fc.str({"GETDEL", "new"}), "y");
    EXPECT_EQ(fc.run({"EXISTS", "new"}).integer, 0);
    EXPECT_EQ(fc.str({"MSET", "a", "1", "b", "2"}), "OK");
    EXPECT_EQ(fc.str({"MGET", "a", "nokey", "b"}), "[1,(nil),2]");
    EXPECT_EQ(fc.run({"MSETNX", "a", "x", "zz", "y"}).integer, 0);
    EXPECT_EQ(fc.run({"MSETNX", "yy", "x", "zz", "y"}).integer, 1);
    EXPECT_EQ(fc.run({"MSET", "a"}).type, '-');
}

TEST(string, append_strlen_range) {
    flushAll();
    FakeClient fc;
    EXPECT_EQ(fc.run({"APPEND", "s", "Hello"}).integer, 5);
    EXPECT_EQ(fc.run({"APPEND", "s", " World"}).integer, 11);
    EXPECT_EQ(fc.str({"OBJECT", "ENCODING", "s"}), "raw");
    EXPECT_EQ(fc.run({"STRLEN", "s"}).integer, 11);
    EXPECT_EQ(fc.run({"STRLEN", "none"}).integer, 0);
    EXPECT_EQ(fc.str({"GETRANGE", "s", "0", "4"}), "Hello");
    EXPECT_EQ(fc.str({"GETRANGE", "s", "-5", "-1"}), "World");
    EXPECT_EQ(fc.str({"GETRANGE", "s", "5", "1"}), "");
    EXPECT_EQ(fc.run({"SETRANGE", "s", "6", "Redis"}).integer, 11);
    EXPECT_EQ(fc.str({"GET", "s"}), "Hello Redis");
    EXPECT_EQ(fc.run({"SETRANGE", "p", "3", "x"}).integer, 4);
    EXPECT_EQ(fc.str({"GET", "p"}), std::string("\0\0\0x", 4));
    // 整数编码的值也能 APPEND（先解码再复制）
    fc.run({"SET", "n", "12"});
    EXPECT_EQ(fc.run({"APPEND", "n", "3"}).integer, 3);
    EXPECT_EQ(fc.str({"GET", "n"}), "123");
    EXPECT_EQ(fc.str({"GETRANGE", "n", "1", "100"}), "23");
}

TEST(string, incr_decr) {
    flushAll();
    FakeClient fc;
    EXPECT_EQ(fc.run({"INCR", "c"}).integer, 1);
    EXPECT_EQ(fc.run({"INCRBY", "c", "99999"}).integer, 100000);
    EXPECT_EQ(fc.str({"OBJECT", "ENCODING", "c"}), "int");
    EXPECT_EQ(fc.run({"DECR", "c"}).integer, 99999);
    EXPECT_EQ(fc.run({"DECRBY", "c", "100000"}).integer, -1);
    fc.run({"SET", "c", "9223372036854775807"});
    EXPECT_EQ(fc.run({"INCR", "c"}).type, '-');
    fc.run({"SET", "s", "abc"});
    EXPECT_EQ(fc.str({"INCR", "s"}), "ERR value is not an integer or out of range");
    EXPECT_EQ(fc.str({"INCRBYFLOAT", "f", "10.5"}), "10.5");
    EXPECT_EQ(fc.str({"INCRBYFLOAT", "f", "0.1"}), "10.6");
    EXPECT_EQ(fc.run({"INCRBYFLOAT", "s", "1"}).type, '-');
}

TEST(string, wrongtype) {
    flushAll();
    FakeClient fc;
    // 第 12 步以前还没有 LPUSH，这里直接往键空间放一个 list 对象
    robj* key = createStringObject("l", 1);
    dbAdd(fc.c->db, key, createListObject());
    decrRefCount(key);
    EXPECT_EQ(fc.str({"GET", "l"}), "WRONGTYPE Operation against a key holding the wrong kind of value");
    EXPECT_EQ(fc.run({"APPEND", "l", "x"}).type, '-');
    EXPECT_EQ(fc.run({"INCR", "l"}).type, '-');
    EXPECT_EQ(fc.str({"MGET", "l"}), "[(nil)]");
    EXPECT_EQ(fc.str({"TYPE", "l"}), "list");
    EXPECT_EQ(fc.str({"SET", "l", "v"}), "OK");  // SET 会覆盖任何类型
    EXPECT_EQ(fc.str({"TYPE", "l"}), "string");
}
