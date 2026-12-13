#include "anet.h"  // 必须最先包含：Windows 下要在 winsock2.h 之前定义 FD_SETSIZE
#include "ae.h"

#include <chrono>
#include <thread>

namespace mredis {

long long getMonotonicUs() {
    using namespace std::chrono;
    return duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count();
}

aeEventLoop* aeCreateEventLoop() { return new aeEventLoop(); }

void aeDeleteEventLoop(aeEventLoop* el) {
    aeTimeEvent* te = el->timeEventHead;
    while (te) {
        aeTimeEvent* next = te->next;
        if (te->finalizerProc) te->finalizerProc(el, te->clientData);
        delete te;
        te = next;
    }
    delete el;
}

void aeStop(aeEventLoop* el) { el->stop = 1; }

int aeCreateFileEvent(aeEventLoop* el, int fd, int mask, aeFileProc* proc, void* clientData) {
    aeFileEvent& fe = el->events[fd];
    fe.mask |= mask;
    if (mask & AE_READABLE) fe.rfileProc = proc;
    if (mask & AE_WRITABLE) fe.wfileProc = proc;
    fe.clientData = clientData;
    return AE_OK;
}

void aeDeleteFileEvent(aeEventLoop* el, int fd, int mask) {
    auto it = el->events.find(fd);
    if (it == el->events.end()) return;
    // 删除 WRITABLE 时顺带去掉 BARRIER
    if (mask & AE_WRITABLE) mask |= AE_BARRIER;
    it->second.mask &= ~mask;
    if (it->second.mask == AE_NONE) el->events.erase(it);
}

int aeGetFileEvents(aeEventLoop* el, int fd) {
    auto it = el->events.find(fd);
    return it == el->events.end() ? AE_NONE : it->second.mask;
}

/* ------------------------- 定时器 ------------------------- */

long long aeCreateTimeEvent(aeEventLoop* el, long long milliseconds, aeTimeProc* proc, void* clientData,
                            aeEventFinalizerProc* finalizerProc) {
    auto* te = new aeTimeEvent();
    te->id = el->timeEventNextId++;
    te->when = getMonotonicUs() + milliseconds * 1000;
    te->timeProc = proc;
    te->finalizerProc = finalizerProc;
    te->clientData = clientData;
    te->prev = nullptr;
    te->next = el->timeEventHead;
    te->refcount = 0;
    if (te->next) te->next->prev = te;
    el->timeEventHead = te;
    return te->id;
}

// 仅做标记，真正的摘除在 processTimeEvents 中进行（可能正处于遍历中）
int aeDeleteTimeEvent(aeEventLoop* el, long long id) {
    for (aeTimeEvent* te = el->timeEventHead; te; te = te->next) {
        if (te->id == id) {
            te->id = AE_DELETED_EVENT_ID;
            return AE_OK;
        }
    }
    return AE_ERR;
}

// 定时器链表是无序的，查找最近的定时器为 O(N)。Redis 中定时器只有 serverCron 等寥寥几个，足够了。
static long long usUntilEarliestTimer(aeEventLoop* el) {
    aeTimeEvent* earliest = nullptr;
    for (aeTimeEvent* te = el->timeEventHead; te; te = te->next)
        if (!earliest || te->when < earliest->when) earliest = te;
    if (!earliest) return -1;
    long long now = getMonotonicUs();
    return now >= earliest->when ? 0 : earliest->when - now;
}

static int processTimeEvents(aeEventLoop* el) {
    int processed = 0;
    long long maxId = el->timeEventNextId - 1;  // 本轮新建的定时器下一轮再处理
    long long now = getMonotonicUs();
    aeTimeEvent* te = el->timeEventHead;
    while (te) {
        if (te->id == AE_DELETED_EVENT_ID) {
            aeTimeEvent* next = te->next;
            if (te->refcount) {  // 仍在回调中（递归调用了 aeProcessEvents），稍后再删
                te = next;
                continue;
            }
            if (te->prev) te->prev->next = te->next;
            else el->timeEventHead = te->next;
            if (te->next) te->next->prev = te->prev;
            if (te->finalizerProc) te->finalizerProc(el, te->clientData);
            delete te;
            te = next;
            continue;
        }
        if (te->id > maxId) {
            te = te->next;
            continue;
        }
        if (te->when <= now) {
            long long id = te->id;
            te->refcount++;
            long long retval = te->timeProc(el, id, te->clientData);
            te->refcount--;
            processed++;
            now = getMonotonicUs();
            if (retval != AE_NOMORE) te->when = now + retval * 1000;
            else te->id = AE_DELETED_EVENT_ID;
        }
        te = te->next;
    }
    return processed;
}

/* ------------------------- select 后端（对应 ae_select.c） ------------------------- */

static int aeApiPoll(aeEventLoop* el, long long timeoutUs) {
    fd_set rfds, wfds;
    FD_ZERO(&rfds);
    FD_ZERO(&wfds);
    int maxfd = -1;
    for (auto& kv : el->events) {
        if (kv.second.mask & AE_READABLE) FD_SET(kv.first, &rfds);
        if (kv.second.mask & AE_WRITABLE) FD_SET(kv.first, &wfds);
        if (kv.first > maxfd) maxfd = kv.first;
    }
    el->fired.clear();
    if (maxfd == -1) {
        // Winsock 的 select 不允许三个集合都为空，没有 fd 时直接睡眠
        if (timeoutUs > 0) std::this_thread::sleep_for(std::chrono::microseconds(timeoutUs));
        else if (timeoutUs < 0) std::this_thread::sleep_for(std::chrono::milliseconds(100));
        return 0;
    }
    timeval tv, *tvp = nullptr;
    if (timeoutUs >= 0) {
        tv.tv_sec = (long)(timeoutUs / 1000000);
        tv.tv_usec = (long)(timeoutUs % 1000000);
        tvp = &tv;
    }
    int retval = select(maxfd + 1, &rfds, &wfds, nullptr, tvp);
    if (retval <= 0) return 0;
    for (auto& kv : el->events) {
        int mask = 0;
        if ((kv.second.mask & AE_READABLE) && FD_ISSET(kv.first, &rfds)) mask |= AE_READABLE;
        if ((kv.second.mask & AE_WRITABLE) && FD_ISSET(kv.first, &wfds)) mask |= AE_WRITABLE;
        if (mask) el->fired.push_back({kv.first, mask});
    }
    return (int)el->fired.size();
}

// 一次事件循环迭代：
//   1. beforesleep（Redis 在这里处理待写回复、AOF 刷盘等）
//   2. 计算最近定时器的到期时间作为 select 超时
//   3. 等待并分发 I/O 事件：默认先读后写；带 AE_BARRIER 时先写后读
//   4. 处理到期定时器
int aeProcessEvents(aeEventLoop* el, int flags) {
    int processed = 0;
    if (!(flags & AE_TIME_EVENTS) && !(flags & AE_FILE_EVENTS)) return 0;
    if ((flags & AE_CALL_BEFORE_SLEEP) && el->beforesleep) el->beforesleep(el);

    long long timeoutUs = -1;
    if (flags & AE_DONT_WAIT) timeoutUs = 0;
    else if (flags & AE_TIME_EVENTS) timeoutUs = usUntilEarliestTimer(el);

    int numevents = aeApiPoll(el, timeoutUs);
    if ((flags & AE_CALL_AFTER_SLEEP) && el->aftersleep) el->aftersleep(el);

    if (flags & AE_FILE_EVENTS) {
        std::vector<aeFiredEvent> fired = el->fired;  // 回调中可能修改 events/fired
        for (int j = 0; j < numevents; j++) {
            int fd = fired[j].fd, mask = fired[j].mask;
            auto it = el->events.find(fd);
            if (it == el->events.end()) continue;
            bool invert = it->second.mask & AE_BARRIER;
            int fired_count = 0;
            if (!invert && (it->second.mask & mask & AE_READABLE)) {
                it->second.rfileProc(el, fd, it->second.clientData, mask);
                fired_count++;
            }
            it = el->events.find(fd);  // 回调可能删除了该 fd
            if (it != el->events.end() && (it->second.mask & mask & AE_WRITABLE)) {
                if (!fired_count || it->second.wfileProc != it->second.rfileProc) {
                    it->second.wfileProc(el, fd, it->second.clientData, mask);
                    fired_count++;
                }
            }
            it = el->events.find(fd);
            if (invert && it != el->events.end() && (it->second.mask & mask & AE_READABLE)) {
                if (!fired_count || it->second.wfileProc != it->second.rfileProc)
                    it->second.rfileProc(el, fd, it->second.clientData, mask);
            }
            processed++;
        }
    }
    if (flags & AE_TIME_EVENTS) processed += processTimeEvents(el);
    return processed;
}

void aeMain(aeEventLoop* el) {
    el->stop = 0;
    while (!el->stop) aeProcessEvents(el, AE_ALL_EVENTS | AE_CALL_BEFORE_SLEEP | AE_CALL_AFTER_SLEEP);
}

void aeSetBeforeSleepProc(aeEventLoop* el, aeBeforeSleepProc* beforesleep) { el->beforesleep = beforesleep; }
void aeSetAfterSleepProc(aeEventLoop* el, aeBeforeSleepProc* aftersleep) { el->aftersleep = aftersleep; }

}  // namespace mredis
