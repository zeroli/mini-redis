#include "anet.h"
#include "ae.h"
#include "test.h"

#include <cstring>
#include <string>

using namespace mredis;

struct TimerState {
    int fired = 0;
    long long firstAt = 0;
};

static long long timerProc(aeEventLoop* el, long long, void* data) {
    auto* st = (TimerState*)data;
    if (st->fired++ == 0) st->firstAt = getMonotonicUs();
    if (st->fired == 3) {
        aeStop(el);
        return AE_NOMORE;
    }
    return 10;  // 10ms 后再次触发
}

static int finalized = 0;
static void finalizer(aeEventLoop*, void*) { finalized++; }

TEST(ae, timer_events) {
    aeEventLoop* el = aeCreateEventLoop();
    TimerState st;
    long long start = getMonotonicUs();
    aeCreateTimeEvent(el, 20, timerProc, &st, finalizer);
    aeMain(el);
    EXPECT_EQ(st.fired, 3);
    EXPECT_TRUE(st.firstAt - start >= 19000);  // 至少等待了约 20ms
    aeProcessEvents(el, AE_TIME_EVENTS | AE_DONT_WAIT);  // 真正摘除已标记删除的定时器
    EXPECT_EQ(finalized, 1);
    EXPECT_TRUE(el->timeEventHead == nullptr);
    aeDeleteEventLoop(el);
}

static int beforeSleepCalls = 0;
static void beforeSleep(aeEventLoop*) { beforeSleepCalls++; }

TEST(ae, delete_timer_and_before_sleep) {
    aeEventLoop* el = aeCreateEventLoop();
    TimerState st;
    long long id = aeCreateTimeEvent(el, 0, timerProc, &st, nullptr);
    EXPECT_EQ(aeDeleteTimeEvent(el, id), AE_OK);
    aeSetBeforeSleepProc(el, beforeSleep);
    aeProcessEvents(el, AE_ALL_EVENTS | AE_DONT_WAIT | AE_CALL_BEFORE_SLEEP);
    EXPECT_EQ(st.fired, 0);
    EXPECT_EQ(beforeSleepCalls, 1);
    EXPECT_EQ(aeDeleteTimeEvent(el, 12345), AE_ERR);
    aeDeleteEventLoop(el);
}

// 一个回显服务器：accept → 读取 → 写回 → 停止
struct EchoState {
    int listenfd = -1, connfd = -1;
    std::string received;
};

static void echoRead(aeEventLoop* el, int fd, void* data, int) {
    auto* st = (EchoState*)data;
    char buf[64];
    int n = anetRead(fd, buf, sizeof(buf));
    if (n > 0) {
        st->received.append(buf, n);
        anetWrite(fd, buf, n);
        aeDeleteFileEvent(el, fd, AE_READABLE);
        aeStop(el);
    }
}

static void acceptHandler(aeEventLoop* el, int fd, void* data, int) {
    auto* st = (EchoState*)data;
    st->connfd = anetTcpAccept(nullptr, fd, nullptr, 0, nullptr);
    anetNonBlock(nullptr, st->connfd);
    aeCreateFileEvent(el, st->connfd, AE_READABLE, echoRead, st);
}

TEST(ae, file_events_echo) {
    char err[ANET_ERR_LEN];
    EchoState st;
    st.listenfd = anetTcpServer(err, 0, "127.0.0.1", 16);
    EXPECT_TRUE(st.listenfd >= 0);
    int port = anetSockPort(st.listenfd);
    aeEventLoop* el = aeCreateEventLoop();
    aeCreateFileEvent(el, st.listenfd, AE_READABLE, acceptHandler, &st);
    int cfd = anetTcpConnect(err, "127.0.0.1", port);
    EXPECT_TRUE(cfd >= 0);
    anetWrite(cfd, "ping", 4);
    // 防止测试卡死：2 秒超时定时器
    aeCreateTimeEvent(el, 2000, [](aeEventLoop* l, long long, void*) -> long long { aeStop(l); return AE_NOMORE; },
                      nullptr, nullptr);
    aeMain(el);
    EXPECT_EQ(st.received, "ping");
    char buf[8] = {0};
    EXPECT_EQ(anetRead(cfd, buf, 4), 4);
    EXPECT_EQ(std::string(buf), "ping");
    anetClose(cfd);
    anetClose(st.connfd);
    anetClose(st.listenfd);
    aeDeleteEventLoop(el);
}
