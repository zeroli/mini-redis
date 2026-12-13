// 第 18 步：发布/订阅
#include "cmd_helper.h"
#include "test.h"

using namespace mredis;

// 把客户端输出缓冲中的全部回复解码成字符串列表，并清空缓冲（模拟“客户端读走了消息”）
static std::vector<std::string> drain(FakeClient& fc) {
    std::vector<std::string> out;
    size_t pos = 0, len = sdslen(fc.c->reply);
    while (pos < len) {
        RespValue v;
        long n = respDecodeReply(fc.c->reply + pos, len - pos, v);
        if (n <= 0) break;
        out.push_back(FakeClient::toStr(v));
        pos += (size_t)n;
    }
    sdsclear(fc.c->reply);
    return out;
}

TEST(pubsub, subscribe_publish_unsubscribe) {
    flushAll();
    FakeClient sub, pub;
    sub.run({"SUBSCRIBE", "news", "sport"});
    auto acks = drain(sub);
    EXPECT_EQ(acks.size(), 2u);
    EXPECT_EQ(acks[0], "[subscribe,news,1]");
    EXPECT_EQ(acks[1], "[subscribe,sport,2]");
    EXPECT_TRUE(sub.c->flags & CLIENT_PUBSUB);

    EXPECT_EQ(pub.str({"PUBLISH", "news", "hello"}), "1");
    EXPECT_EQ(pub.str({"PUBLISH", "nobody", "x"}), "0");
    auto msgs = drain(sub);
    EXPECT_EQ(msgs.size(), 1u);
    EXPECT_EQ(msgs[0], "[message,news,hello]");

    EXPECT_EQ(pub.str({"PUBSUB", "NUMSUB", "news", "zzz"}), "[news,1,zzz,0]");
    EXPECT_EQ(pub.str({"PUBSUB", "CHANNELS", "n*"}), "[news]");

    // 订阅状态下不允许执行普通命令
    auto err = sub.run({"GET", "k"});
    EXPECT_EQ(err.type, '-');
    EXPECT_EQ(sub.str({"PING"}), "PONG");

    sub.run({"UNSUBSCRIBE"});
    auto un = drain(sub);
    EXPECT_EQ(un.size(), 2u);
    EXPECT_TRUE(un[1] == "[unsubscribe,sport,0]" || un[1] == "[unsubscribe,news,0]");
    EXPECT_FALSE(sub.c->flags & CLIENT_PUBSUB);
    EXPECT_EQ(pub.str({"PUBSUB", "CHANNELS"}), "[]");
    EXPECT_EQ(sub.str({"GET", "k"}), "(nil)");

    // 没有任何订阅时 UNSUBSCRIBE 回复 channel 为 nil
    sub.run({"UNSUBSCRIBE"});
    EXPECT_EQ(drain(sub)[0], "[unsubscribe,(nil),0]");
}

TEST(pubsub, patterns) {
    flushAll();
    FakeClient sub, pub;
    sub.run({"PSUBSCRIBE", "news.*", "*"});
    drain(sub);
    EXPECT_EQ(pub.str({"PUBSUB", "NUMPAT"}), "2");
    EXPECT_EQ(pub.str({"PUBLISH", "news.it", "go"}), "2");
    auto msgs = drain(sub);
    EXPECT_EQ(msgs.size(), 2u);
    std::set<std::string> got(msgs.begin(), msgs.end());  // 模式字典的遍历顺序不确定
    EXPECT_TRUE(got.count("[pmessage,news.*,news.it,go]"));
    EXPECT_TRUE(got.count("[pmessage,*,news.it,go]"));

    // 重复订阅不增加计数
    sub.run({"PSUBSCRIBE", "*"});
    EXPECT_EQ(drain(sub)[0], "[psubscribe,*,2]");
    sub.run({"PUNSUBSCRIBE", "*"});
    EXPECT_EQ(drain(sub)[0], "[punsubscribe,*,1]");
    EXPECT_EQ(pub.str({"PUBLISH", "other", "x"}), "0");
}

TEST(pubsub, free_client_cleans_index) {
    flushAll();
    FakeClient pub;
    {
        FakeClient sub;
        sub.run({"SUBSCRIBE", "a"});
        sub.run({"PSUBSCRIBE", "a*"});
        EXPECT_EQ(pub.str({"PUBLISH", "a", "1"}), "2");
    }
    // 订阅者断开后服务器侧索引被清理，PUBLISH 不会访问已释放的客户端
    EXPECT_EQ(pub.str({"PUBLISH", "a", "1"}), "0");
    EXPECT_EQ(pub.str({"PUBSUB", "NUMPAT"}), "0");
    EXPECT_EQ(pub.str({"PUBSUB", "CHANNELS"}), "[]");
}
