// 第 19 步：事务 MULTI/EXEC/DISCARD 与 WATCH
#include "cmd_helper.h"
#include "test.h"

using namespace mredis;

TEST(multi, queue_and_exec) {
    flushAll();
    FakeClient c;
    EXPECT_EQ(c.str({"MULTI"}), "OK");
    EXPECT_EQ(c.str({"SET", "a", "1"}), "QUEUED");
    EXPECT_EQ(c.str({"INCR", "a"}), "QUEUED");
    EXPECT_EQ(c.str({"GET", "a"}), "QUEUED");
    // 入队阶段不执行
    FakeClient other;
    EXPECT_EQ(other.str({"GET", "a"}), "(nil)");
    EXPECT_EQ(c.str({"EXEC"}), "[OK,2,2]");
    EXPECT_FALSE(c.c->flags & CLIENT_MULTI);
    EXPECT_EQ(c.str({"EXEC"}), "EXEC without MULTI");
}

TEST(multi, runtime_error_does_not_rollback) {
    flushAll();
    FakeClient c;
    c.run({"SET", "s", "str"});
    c.run({"MULTI"});
    c.run({"LPUSH", "s", "x"});  // 运行时 WRONGTYPE
    c.run({"SET", "b", "2"});
    RespValue v = c.run({"EXEC"});
    EXPECT_EQ(v.elems.size(), 2u);
    EXPECT_EQ(v.elems[0].type, '-');
    EXPECT_EQ(c.str({"GET", "b"}), "2");  // 没有回滚，后面的命令照常执行
}

TEST(multi, queue_error_aborts) {
    flushAll();
    FakeClient c;
    c.run({"MULTI"});
    c.run({"SET", "a", "1"});
    EXPECT_EQ(c.run({"NOSUCHCMD"}).type, '-');
    EXPECT_EQ(c.run({"GET"}).type, '-');  // 参数个数错误
    EXPECT_EQ(c.str({"EXEC"}).substr(0, 9), "EXECABORT");
    EXPECT_EQ(c.str({"GET", "a"}), "(nil)");

    c.run({"MULTI"});
    EXPECT_EQ(c.str({"MULTI"}), "MULTI calls can not be nested");
    EXPECT_EQ(c.run({"SAVE"}).type, '-');  // CMD_NO_MULTI
    EXPECT_EQ(c.str({"EXEC"}).substr(0, 9), "EXECABORT");
}

TEST(multi, discard) {
    flushAll();
    FakeClient c;
    EXPECT_EQ(c.str({"DISCARD"}), "DISCARD without MULTI");
    c.run({"MULTI"});
    c.run({"SET", "a", "1"});
    EXPECT_EQ(c.str({"DISCARD"}), "OK");
    EXPECT_EQ(c.str({"GET", "a"}), "(nil)");
}

TEST(multi, watch_cas) {
    flushAll();
    FakeClient c, other;
    c.run({"SET", "bal", "10"});

    // 无人修改：EXEC 成功
    EXPECT_EQ(c.str({"WATCH", "bal"}), "OK");
    c.run({"MULTI"});
    c.run({"INCRBY", "bal", "5"});
    EXPECT_EQ(c.str({"EXEC"}), "[15]");

    // 其他客户端修改了被 WATCH 的键：EXEC 返回 nil
    c.run({"WATCH", "bal"});
    other.run({"SET", "bal", "100"});
    c.run({"MULTI"});
    c.run({"INCRBY", "bal", "5"});
    EXPECT_EQ(c.str({"EXEC"}), "(nil)");
    EXPECT_EQ(c.str({"GET", "bal"}), "100");

    // EXEC 之后 WATCH 自动解除，再修改不影响下一个事务
    other.run({"SET", "bal", "1"});
    c.run({"MULTI"});
    c.run({"INCR", "bal"});
    EXPECT_EQ(c.str({"EXEC"}), "[2]");

    // UNWATCH
    c.run({"WATCH", "bal"});
    EXPECT_EQ(c.str({"UNWATCH"}), "OK");
    other.run({"SET", "bal", "7"});
    c.run({"MULTI"});
    c.run({"GET", "bal"});
    EXPECT_EQ(c.str({"EXEC"}), "[7]");

    // WATCH 不能在 MULTI 内
    c.run({"MULTI"});
    EXPECT_EQ(c.run({"WATCH", "x"}).type, '-');
    c.run({"DISCARD"});
}

TEST(multi, watch_flush_expire_and_other_db) {
    flushAll();
    FakeClient c, other;
    // FLUSHALL 使所有 WATCH 失效
    c.run({"SET", "k", "v"});
    c.run({"WATCH", "k"});
    other.run({"FLUSHALL"});
    c.run({"MULTI"});
    c.run({"PING"});
    EXPECT_EQ(c.str({"EXEC"}), "(nil)");

    // 修改另一个库的同名键不影响
    c.run({"WATCH", "k"});
    other.run({"SELECT", "1"});
    other.run({"SET", "k", "x"});
    c.run({"MULTI"});
    c.run({"PING"});
    EXPECT_EQ(c.str({"EXEC"}), "[PONG]");

    // DEL 也算修改
    c.run({"SET", "k", "v"});
    c.run({"WATCH", "k"});
    other.run({"SELECT", "0"});
    other.run({"DEL", "k"});
    c.run({"MULTI"});
    c.run({"PING"});
    EXPECT_EQ(c.str({"EXEC"}), "(nil)");
}

TEST(multi, free_client_cleans_watch) {
    flushAll();
    FakeClient other;
    {
        FakeClient c;
        c.run({"WATCH", "a", "b"});
        c.run({"MULTI"});
        c.run({"SET", "a", "1"});
    }
    // 客户端释放后修改键不应访问悬空指针
    EXPECT_EQ(other.str({"SET", "a", "2"}), "OK");
    EXPECT_EQ(dictSize(server.db[0].watched_keys), 0u);
}
