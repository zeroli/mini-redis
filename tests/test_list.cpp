// 第 12 步：列表类型
#include "cmd_helper.h"
#include "test.h"

using namespace mredis;

TEST(list, push_pop_range) {
    flushAll();
    FakeClient fc;
    EXPECT_EQ(fc.run({"RPUSH", "l", "a", "b", "c"}).integer, 3);
    EXPECT_EQ(fc.run({"LPUSH", "l", "z"}).integer, 4);
    EXPECT_EQ(fc.str({"LRANGE", "l", "0", "-1"}), "[z,a,b,c]");
    EXPECT_EQ(fc.str({"LRANGE", "l", "1", "2"}), "[a,b]");
    EXPECT_EQ(fc.str({"LRANGE", "l", "-2", "100"}), "[b,c]");
    EXPECT_EQ(fc.str({"LRANGE", "l", "5", "10"}), "[]");
    EXPECT_EQ(fc.str({"LRANGE", "none", "0", "-1"}), "[]");
    EXPECT_EQ(fc.str({"OBJECT", "ENCODING", "l"}), "listpack");
    EXPECT_EQ(fc.str({"LPOP", "l"}), "z");
    EXPECT_EQ(fc.str({"RPOP", "l"}), "c");
    EXPECT_EQ(fc.run({"LLEN", "l"}).integer, 2);
    EXPECT_EQ(fc.str({"RPOP", "l", "5"}), "[b,a]");
    // 弹空后键被删除
    EXPECT_EQ(fc.run({"EXISTS", "l"}).integer, 0);
    EXPECT_EQ(fc.str({"LPOP", "l"}), "(nil)");
    EXPECT_TRUE(fc.run({"LPOP", "l", "2"}).isNull);
    EXPECT_EQ(fc.run({"LPUSHX", "l", "x"}).integer, 0);
    EXPECT_EQ(fc.run({"EXISTS", "l"}).integer, 0);
    // listpack 中整数以整数编码存储，读出时应还原为字符串
    fc.run({"RPUSH", "n", "123", "-5", "abc"});
    EXPECT_EQ(fc.str({"LRANGE", "n", "0", "-1"}), "[123,-5,abc]");
    EXPECT_EQ(fc.run({"LPOP", "n", "0"}).elems.size(), 0u);
}

TEST(list, index_set_insert_rem_trim) {
    flushAll();
    FakeClient fc;
    fc.run({"RPUSH", "l", "a", "b", "a", "c", "a"});
    EXPECT_EQ(fc.str({"LINDEX", "l", "1"}), "b");
    EXPECT_EQ(fc.str({"LINDEX", "l", "-1"}), "a");
    EXPECT_EQ(fc.str({"LINDEX", "l", "10"}), "(nil)");
    EXPECT_EQ(fc.str({"LSET", "l", "1", "B"}), "OK");
    EXPECT_EQ(fc.str({"LSET", "l", "10", "x"}), "ERR index out of range");
    EXPECT_EQ(fc.str({"LSET", "none", "0", "x"}), "ERR no such key");
    EXPECT_EQ(fc.run({"LINSERT", "l", "BEFORE", "c", "x"}).integer, 6);
    EXPECT_EQ(fc.run({"LINSERT", "l", "AFTER", "c", "y"}).integer, 7);
    EXPECT_EQ(fc.run({"LINSERT", "l", "AFTER", "nope", "y"}).integer, -1);
    EXPECT_EQ(fc.str({"LRANGE", "l", "0", "-1"}), "[a,B,a,x,c,y,a]");
    EXPECT_EQ(fc.run({"LREM", "l", "-1", "a"}).integer, 1);
    EXPECT_EQ(fc.str({"LRANGE", "l", "0", "-1"}), "[a,B,a,x,c,y]");
    EXPECT_EQ(fc.run({"LREM", "l", "0", "a"}).integer, 2);
    EXPECT_EQ(fc.str({"LRANGE", "l", "0", "-1"}), "[B,x,c,y]");
    EXPECT_EQ(fc.str({"LTRIM", "l", "1", "-2"}), "OK");
    EXPECT_EQ(fc.str({"LRANGE", "l", "0", "-1"}), "[x,c]");
    EXPECT_EQ(fc.str({"LTRIM", "l", "5", "10"}), "OK");
    EXPECT_EQ(fc.run({"EXISTS", "l"}).integer, 0);
}

TEST(list, lmove_rpoplpush) {
    flushAll();
    FakeClient fc;
    fc.run({"RPUSH", "src", "1", "2", "3"});
    EXPECT_EQ(fc.str({"RPOPLPUSH", "src", "dst"}), "3");
    EXPECT_EQ(fc.str({"LMOVE", "src", "dst", "LEFT", "RIGHT"}), "1");
    EXPECT_EQ(fc.str({"LRANGE", "dst", "0", "-1"}), "[3,1]");
    // 同一个键：旋转
    EXPECT_EQ(fc.str({"LMOVE", "dst", "dst", "LEFT", "RIGHT"}), "3");
    EXPECT_EQ(fc.str({"LRANGE", "dst", "0", "-1"}), "[1,3]");
    EXPECT_EQ(fc.str({"LMOVE", "src", "dst", "LEFT", "LEFT"}), "2");
    EXPECT_EQ(fc.run({"EXISTS", "src"}).integer, 0);
    EXPECT_EQ(fc.str({"LMOVE", "src", "dst", "LEFT", "LEFT"}), "(nil)");
    EXPECT_EQ(fc.run({"LMOVE", "dst", "dst", "UP", "LEFT"}).type, '-');
    fc.run({"SET", "s", "v"});
    EXPECT_EQ(fc.run({"RPOPLPUSH", "dst", "s"}).type, '-');
    EXPECT_EQ(fc.run({"LLEN", "dst"}).integer, 3);  // 类型错误时不能已经弹出元素
}

TEST(list, encoding_conversion) {
    flushAll();
    FakeClient fc;
    fc.run({"CONFIG", "SET", "list-max-listpack-size", "8"});
    for (int i = 0; i < 8; i++) fc.run({"RPUSH", "l", std::to_string(i)});
    EXPECT_EQ(fc.str({"OBJECT", "ENCODING", "l"}), "listpack");
    fc.run({"RPUSH", "l", "8"});
    EXPECT_EQ(fc.str({"OBJECT", "ENCODING", "l"}), "linkedlist");
    // 两种编码下命令行为一致
    EXPECT_EQ(fc.str({"LRANGE", "l", "6", "-1"}), "[6,7,8]");
    EXPECT_EQ(fc.str({"LINDEX", "l", "-3"}), "6");
    fc.run({"LSET", "l", "0", "zero"});
    fc.run({"LINSERT", "l", "AFTER", "zero", "half"});
    EXPECT_EQ(fc.str({"LRANGE", "l", "0", "2"}), "[zero,half,1]");
    EXPECT_EQ(fc.run({"LREM", "l", "1", "half"}).integer, 1);
    // 缩小到阈值一半（4）以下后转回 listpack
    fc.run({"LTRIM", "l", "0", "4"});
    EXPECT_EQ(fc.str({"OBJECT", "ENCODING", "l"}), "linkedlist");
    fc.run({"RPOP", "l"});
    EXPECT_EQ(fc.str({"OBJECT", "ENCODING", "l"}), "listpack");
    EXPECT_EQ(fc.str({"LRANGE", "l", "0", "-1"}), "[zero,1,2,3]");
    // 大元素也会触发转换（总字节数超过 8KB）
    fc.run({"RPUSH", "big", std::string(9000, 'x')});
    EXPECT_EQ(fc.str({"OBJECT", "ENCODING", "big"}), "linkedlist");
    fc.run({"CONFIG", "SET", "list-max-listpack-size", "128"});
}

TEST(list, wrongtype_and_arity) {
    flushAll();
    FakeClient fc;
    fc.run({"SET", "s", "v"});
    EXPECT_EQ(fc.run({"LPUSH", "s", "x"}).type, '-');
    EXPECT_EQ(fc.run({"LRANGE", "s", "0", "-1"}).type, '-');
    EXPECT_EQ(fc.run({"LPUSH", "l"}).type, '-');
    EXPECT_EQ(fc.run({"LPOP", "l", "-1"}).type, '-');
    EXPECT_EQ(fc.str({"TYPE", "s"}), "string");
    fc.run({"RPUSH", "l", "a"});
    EXPECT_EQ(fc.str({"TYPE", "l"}), "list");
}
