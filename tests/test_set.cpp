// 第 14 步：集合类型
#include <algorithm>

#include "cmd_helper.h"
#include "test.h"

using namespace mredis;

// 集合无序：排序后比较
static std::string sorted(const RespValue& v) {
    std::vector<std::string> items;
    for (auto& e : v.elems) items.push_back(e.str);
    std::sort(items.begin(), items.end());
    std::string s = "[";
    for (size_t i = 0; i < items.size(); i++) s += (i ? "," : "") + items[i];
    return s + "]";
}

TEST(set, basic_commands) {
    flushAll();
    FakeClient fc;
    EXPECT_EQ(fc.run({"SADD", "s", "a", "b", "c", "a"}).integer, 3);
    EXPECT_EQ(fc.run({"SADD", "s", "c", "d"}).integer, 1);
    EXPECT_EQ(fc.run({"SCARD", "s"}).integer, 4);
    EXPECT_EQ(fc.run({"SISMEMBER", "s", "a"}).integer, 1);
    EXPECT_EQ(fc.run({"SISMEMBER", "s", "z"}).integer, 0);
    EXPECT_EQ(fc.str({"SMISMEMBER", "s", "a", "z", "d"}), "[1,0,1]");
    EXPECT_EQ(sorted(fc.run({"SMEMBERS", "s"})), "[a,b,c,d]");
    EXPECT_EQ(fc.run({"SREM", "s", "a", "z"}).integer, 1);
    EXPECT_EQ(fc.run({"SMOVE", "s", "t", "b"}).integer, 1);
    EXPECT_EQ(fc.run({"SMOVE", "s", "t", "b"}).integer, 0);
    EXPECT_EQ(sorted(fc.run({"SMEMBERS", "t"})), "[b]");
    EXPECT_EQ(fc.run({"SREM", "s", "c", "d"}).integer, 2);
    EXPECT_EQ(fc.run({"EXISTS", "s"}).integer, 0);
    EXPECT_EQ(fc.str({"SMEMBERS", "nokey"}), "[]");
}

TEST(set, pop_randmember) {
    flushAll();
    FakeClient fc;
    fc.run({"SADD", "s", "1", "2", "3", "4", "5"});
    std::string one = fc.str({"SRANDMEMBER", "s"});
    EXPECT_TRUE(one >= "1" && one <= "5");
    RespValue v = fc.run({"SRANDMEMBER", "s", "3"});
    EXPECT_EQ(v.elems.size(), 3u);
    std::set<std::string> uniq;
    for (auto& e : v.elems) uniq.insert(e.str);
    EXPECT_EQ(uniq.size(), 3u);  // 正数 count：不重复
    EXPECT_EQ(fc.run({"SRANDMEMBER", "s", "10"}).elems.size(), 5u);
    EXPECT_EQ(fc.run({"SRANDMEMBER", "s", "-10"}).elems.size(), 10u);  // 负数：允许重复
    EXPECT_EQ(fc.run({"SCARD", "s"}).integer, 5);
    std::string popped = fc.str({"SPOP", "s"});
    EXPECT_EQ(fc.run({"SISMEMBER", "s", popped}).integer, 0);
    EXPECT_EQ(fc.run({"SPOP", "s", "10"}).elems.size(), 4u);
    EXPECT_EQ(fc.run({"EXISTS", "s"}).integer, 0);
    EXPECT_EQ(fc.str({"SPOP", "s"}), "(nil)");
    EXPECT_EQ(fc.str({"SRANDMEMBER", "s"}), "(nil)");
}

TEST(set, algebra) {
    flushAll();
    FakeClient fc;
    fc.run({"SADD", "a", "1", "2", "3", "x"});
    fc.run({"SADD", "b", "2", "3", "4"});
    fc.run({"SADD", "c", "3", "4", "5"});
    EXPECT_EQ(sorted(fc.run({"SINTER", "a", "b"})), "[2,3]");
    EXPECT_EQ(sorted(fc.run({"SINTER", "a", "b", "c"})), "[3]");
    EXPECT_EQ(sorted(fc.run({"SINTER", "a", "nokey"})), "[]");
    EXPECT_EQ(sorted(fc.run({"SUNION", "a", "b", "nokey"})), "[1,2,3,4,x]");
    EXPECT_EQ(sorted(fc.run({"SDIFF", "a", "b", "c"})), "[1,x]");
    EXPECT_EQ(sorted(fc.run({"SDIFF", "nokey", "a"})), "[]");
    EXPECT_EQ(fc.run({"SINTERSTORE", "dst", "a", "b"}).integer, 2);
    EXPECT_EQ(sorted(fc.run({"SMEMBERS", "dst"})), "[2,3]");
    EXPECT_EQ(fc.run({"SUNIONSTORE", "dst", "b", "c"}).integer, 4);
    EXPECT_EQ(fc.run({"SDIFFSTORE", "dst", "a", "a"}).integer, 0);
    EXPECT_EQ(fc.run({"EXISTS", "dst"}).integer, 0);  // 空结果删除目标键
    // 目标键可以是任意类型，会被覆盖
    fc.run({"SET", "str", "v"});
    EXPECT_EQ(fc.run({"SUNIONSTORE", "str", "a"}).integer, 4);
    EXPECT_EQ(fc.str({"TYPE", "str"}), "set");
    // 源键类型错误
    fc.run({"SET", "str2", "v"});
    EXPECT_EQ(fc.run({"SINTER", "a", "str2"}).type, '-');
}

TEST(set, encodings) {
    flushAll();
    FakeClient fc;
    fc.run({"SADD", "ints", "1", "2", "-100"});
    EXPECT_EQ(fc.str({"OBJECT", "ENCODING", "ints"}), "intset");
    // 出现非整数：intset → listpack
    fc.run({"SADD", "ints", "hello"});
    EXPECT_EQ(fc.str({"OBJECT", "ENCODING", "ints"}), "listpack");
    EXPECT_EQ(sorted(fc.run({"SMEMBERS", "ints"})), "[-100,1,2,hello]");
    EXPECT_EQ(fc.run({"SISMEMBER", "ints", "-100"}).integer, 1);
    // 长元素：listpack → hashtable
    fc.run({"SADD", "ints", std::string(65, 'x')});
    EXPECT_EQ(fc.str({"OBJECT", "ENCODING", "ints"}), "hashtable");
    EXPECT_EQ(fc.run({"SCARD", "ints"}).integer, 5);
    // 整数过多：intset → hashtable
    fc.run({"CONFIG", "SET", "set-max-intset-entries", "4"});
    fc.run({"SADD", "many", "1", "2", "3", "4"});
    EXPECT_EQ(fc.str({"OBJECT", "ENCODING", "many"}), "intset");
    fc.run({"SADD", "many", "5"});
    EXPECT_EQ(fc.str({"OBJECT", "ENCODING", "many"}), "hashtable");
    EXPECT_EQ(fc.run({"SISMEMBER", "many", "5"}).integer, 1);
    fc.run({"CONFIG", "SET", "set-max-intset-entries", "512"});
    // 字符串集合一开始就用 listpack；超过数量阈值转换
    fc.run({"CONFIG", "SET", "set-max-listpack-entries", "3"});
    fc.run({"SADD", "strs", "a", "b", "c"});
    EXPECT_EQ(fc.str({"OBJECT", "ENCODING", "strs"}), "listpack");
    fc.run({"SADD", "strs", "d"});
    EXPECT_EQ(fc.str({"OBJECT", "ENCODING", "strs"}), "hashtable");
    fc.run({"CONFIG", "SET", "set-max-listpack-entries", "128"});
    // SINTER 结果中的整数使用 intset
    fc.run({"SADD", "x", "1", "2", "a"});
    fc.run({"SADD", "y", "1", "2", "b"});
    fc.run({"SINTERSTORE", "z", "x", "y"});
    EXPECT_EQ(fc.str({"OBJECT", "ENCODING", "z"}), "intset");
}
