// ae：Redis 自带的极简事件库（A simple Event driven programming library）。
// 单线程 Reactor：一个循环里先等待 I/O 就绪（select/epoll/kqueue），再处理到期的定时器。
// Redis 根据平台选择 ae_epoll.c / ae_kqueue.c / ae_evport.c / ae_select.c，
// 本项目只实现 ae_select（跨平台，Windows 也可用）。
#pragma once
#include <unordered_map>
#include <vector>

namespace mredis {

#define AE_OK 0
#define AE_ERR -1

#define AE_NONE 0
#define AE_READABLE 1
#define AE_WRITABLE 2
#define AE_BARRIER 4  // 同一 fd 先写后读（用于 fsync=always 场景，保证回复前已落盘）

#define AE_FILE_EVENTS (1 << 0)
#define AE_TIME_EVENTS (1 << 1)
#define AE_ALL_EVENTS (AE_FILE_EVENTS | AE_TIME_EVENTS)
#define AE_DONT_WAIT (1 << 2)
#define AE_CALL_BEFORE_SLEEP (1 << 3)
#define AE_CALL_AFTER_SLEEP (1 << 4)

#define AE_NOMORE -1
#define AE_DELETED_EVENT_ID -1

struct aeEventLoop;

using aeFileProc = void(aeEventLoop* el, int fd, void* clientData, int mask);
// 返回值：AE_NOMORE 表示删除该定时器，否则表示多少毫秒后再次触发
using aeTimeProc = long long(aeEventLoop* el, long long id, void* clientData);
using aeEventFinalizerProc = void(aeEventLoop* el, void* clientData);
using aeBeforeSleepProc = void(aeEventLoop* el);

struct aeFileEvent {
    int mask = AE_NONE;
    aeFileProc* rfileProc = nullptr;
    aeFileProc* wfileProc = nullptr;
    void* clientData = nullptr;
};

struct aeTimeEvent {
    long long id;
    long long when;  // 单调时钟，微秒
    aeTimeProc* timeProc;
    aeEventFinalizerProc* finalizerProc;
    void* clientData;
    aeTimeEvent* prev;
    aeTimeEvent* next;
    int refcount;  // 回调执行期间 >0，防止在回调里删除自身导致悬空
};

struct aeFiredEvent {
    int fd;
    int mask;
};

struct aeEventLoop {
    // Redis 用数组 events[setsize] 以 fd 为下标；Windows 的 SOCKET 值不连续，这里用哈希表
    std::unordered_map<int, aeFileEvent> events;
    std::vector<aeFiredEvent> fired;
    long long timeEventNextId = 0;
    aeTimeEvent* timeEventHead = nullptr;
    int stop = 0;
    aeBeforeSleepProc* beforesleep = nullptr;
    aeBeforeSleepProc* aftersleep = nullptr;
    int flags = 0;
};

aeEventLoop* aeCreateEventLoop();
void aeDeleteEventLoop(aeEventLoop* el);
void aeStop(aeEventLoop* el);
int aeCreateFileEvent(aeEventLoop* el, int fd, int mask, aeFileProc* proc, void* clientData);
void aeDeleteFileEvent(aeEventLoop* el, int fd, int mask);
int aeGetFileEvents(aeEventLoop* el, int fd);
long long aeCreateTimeEvent(aeEventLoop* el, long long milliseconds, aeTimeProc* proc, void* clientData,
                            aeEventFinalizerProc* finalizerProc);
int aeDeleteTimeEvent(aeEventLoop* el, long long id);
int aeProcessEvents(aeEventLoop* el, int flags);  // 返回处理的事件数
void aeMain(aeEventLoop* el);
void aeSetBeforeSleepProc(aeEventLoop* el, aeBeforeSleepProc* beforesleep);
void aeSetAfterSleepProc(aeEventLoop* el, aeBeforeSleepProc* aftersleep);
long long getMonotonicUs();

}  // namespace mredis
