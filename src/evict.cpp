// evict.cpp —— maxmemory 与键淘汰（对应 Redis 的 evict.c，以及 object.c/db.c 中的 LRU/LFU 维护）
//
// 触发时机：processCommand 执行每条命令之前（以及 CONFIG SET maxmemory 调小时）调用 performEvictions()，
// 只要 used_memory 超过 maxmemory 就按策略删键，直到降到限制以下或者无键可删。
// 删不动时，带 CMD_DENYOOM 标志的命令（可能增加内存的写命令）被拒绝并返回 -OOM，读命令和 DEL 仍然可以执行。
//
// 每个 robj 都有 24 位的 lru 字段，根据策略有两种解释：
//   LRU：最近一次访问时的 LRU 时钟（秒级，24 位约 194 天回绕一次）
//   LFU：高 16 位是“最近一次衰减时间”（分钟，ldt），低 8 位是对数访问计数器（0~255）
//
// 近似 LRU/LFU：Redis 不维护全局链表（每个键多两个指针太贵），而是每次随机采样 maxmemory-samples 个键，
// 放进一个按“空闲度”排序的淘汰池（16 个槽位），每次淘汰池中最“该死”的那个。池在多次调用间保留，
// 相当于把以前采样到的好候选攒起来，以很小的代价逼近真实 LRU。
#include <algorithm>
#include <climits>
#include <cmath>
#include <cstdlib>
#include <cstring>

#include "aof.h"
#include "server.h"
#include "zmalloc.h"

namespace mredis {

/* ------------------------- LRU ------------------------- */

// 对象空闲了多少毫秒。注意时钟回绕处理
unsigned long long estimateObjectIdleTime(robj* o) {
    unsigned long long lruclock = LRU_CLOCK();
    if (lruclock >= o->lru) return (lruclock - o->lru) * LRU_CLOCK_RESOLUTION;
    return (lruclock + (LRU_CLOCK_MAX - o->lru)) * LRU_CLOCK_RESOLUTION;
}

/* ------------------------- LFU ------------------------- */

// 分钟级时间，取低 16 位（约 45 天回绕）
static unsigned long LFUGetTimeInMinutes() { return (unsigned long)((server.unixtime / 60) & 65535); }

static unsigned long LFUTimeElapsed(unsigned long ldt) {
    unsigned long now = LFUGetTimeInMinutes();
    if (now >= ldt) return now - ldt;
    return 65535 - ldt + now;
}

// 对数递增：计数越大，再加 1 的概率越小。p = 1 / ((counter - LFU_INIT_VAL) * lfu_log_factor + 1)
// lfu-log-factor=10 时，大约 100 万次访问才能把计数推到 255，8 位就能区分很大的访问量级
static uint8_t LFULogIncr(uint8_t counter) {
    if (counter == 255) return 255;
    double r = (double)rand() / RAND_MAX;
    double baseval = counter - LFU_INIT_VAL;
    if (baseval < 0) baseval = 0;
    double p = 1.0 / (baseval * server.lfu_log_factor + 1);
    if (r < p) counter++;
    return counter;
}

// 衰减：每过 lfu-decay-time 分钟计数减 1。惰性计算 —— 只在访问或采样时才算，不需要后台任务
unsigned long LFUDecrAndReturn(robj* o) {
    unsigned long ldt = o->lru >> 8;
    unsigned long counter = o->lru & 255;
    unsigned long num_periods = server.lfu_decay_time ? LFUTimeElapsed(ldt) / server.lfu_decay_time : 0;
    if (num_periods) counter = (num_periods > counter) ? 0 : counter - num_periods;
    return counter;
}

static void updateLFU(robj* o) {
    unsigned long counter = LFUDecrAndReturn(o);
    counter = LFULogIncr((uint8_t)counter);
    o->lru = (unsigned)((LFUGetTimeInMinutes() << 8) | counter);
}

// 新键的计数从 LFU_INIT_VAL(5) 开始而不是 0：否则刚写入的键马上就会被淘汰，没有机会积累访问次数
unsigned int objectInitialLru() {
    if (server.maxmemory_policy & MAXMEMORY_FLAG_LFU) return (unsigned)((LFUGetTimeInMinutes() << 8) | LFU_INIT_VAL);
    return LRU_CLOCK();
}

// lookupKey 中调用：记录一次访问
void updateKeyAccess(robj* o) {
    if (server.maxmemory_policy & MAXMEMORY_FLAG_LFU)
        updateLFU(o);
    else
        o->lru = LRU_CLOCK();
}

/* ------------------------- 淘汰池 ------------------------- */

#define EVPOOL_SIZE 16

// 按 idle 升序排列，越靠右越应该被淘汰
struct evictionPoolEntry {
    unsigned long long idle;
    sds key;  // 自己持有的拷贝（采样到的键可能在下次使用前已被删除）
    int dbid;
};

static evictionPoolEntry EvictionPoolLRU[EVPOOL_SIZE];

static void evictionPoolEmptySlot(int k) {
    sdsfree(EvictionPoolLRU[k].key);
    EvictionPoolLRU[k].key = nullptr;
    EvictionPoolLRU[k].idle = 0;
}

// 从 sampledict 采样若干键，计算“该淘汰程度”，插入淘汰池
static void evictionPoolPopulate(int dbid, dict* sampledict, dict* keydict) {
    const int maxsamples = 64;
    dictEntry* samples[maxsamples];
    unsigned int count = dictGetSomeKeys(sampledict, samples,
                                         (unsigned)std::min(server.maxmemory_samples, maxsamples));
    for (unsigned int j = 0; j < count; j++) {
        dictEntry* de = samples[j];
        sds key = (sds)dictGetKey(de);
        unsigned long long idle;
        if (server.maxmemory_policy == MAXMEMORY_VOLATILE_TTL) {
            // 越早过期越该淘汰：用“最大值 - 过期时间”转换成越大越该淘汰
            idle = ULLONG_MAX - (unsigned long long)dictGetSignedIntegerVal(de);
        } else {
            robj* o = (sampledict == keydict) ? (robj*)dictGetVal(de) : (robj*)dictFetchValue(keydict, key);
            if (!o) continue;
            if (server.maxmemory_policy & MAXMEMORY_FLAG_LRU)
                idle = estimateObjectIdleTime(o);
            else
                idle = 255 - LFUDecrAndReturn(o);  // LFU：频率越低越该淘汰
        }

        // 找插入位置：第一个 idle 不小于当前值的槽位
        int k = 0;
        while (k < EVPOOL_SIZE && EvictionPoolLRU[k].key && EvictionPoolLRU[k].idle < idle) k++;
        // 同一个键已在池中则跳过
        bool dup = false;
        for (int i = 0; i < EVPOOL_SIZE; i++)
            if (EvictionPoolLRU[i].key && EvictionPoolLRU[i].dbid == dbid && !strcmp(EvictionPoolLRU[i].key, key))
                dup = true;
        if (dup) continue;

        if (k == 0 && EvictionPoolLRU[EVPOOL_SIZE - 1].key) {
            continue;  // 池已满且比池中所有候选都“新”，不值得放入
        } else if (k < EVPOOL_SIZE && !EvictionPoolLRU[k].key) {
            // 插入到空槽位（右侧都是空的）
        } else {
            if (!EvictionPoolLRU[EVPOOL_SIZE - 1].key) {
                // 右侧还有空位：整体右移腾出 k
                std::memmove(EvictionPoolLRU + k + 1, EvictionPoolLRU + k,
                             sizeof(EvictionPoolLRU[0]) * (EVPOOL_SIZE - k - 1));
            } else {
                // 池满：丢弃最左边（最不该淘汰的）那个，左移腾出 k-1
                k--;
                sdsfree(EvictionPoolLRU[0].key);
                std::memmove(EvictionPoolLRU, EvictionPoolLRU + 1, sizeof(EvictionPoolLRU[0]) * k);
            }
        }
        EvictionPoolLRU[k].key = sdsdup(key);
        EvictionPoolLRU[k].idle = idle;
        EvictionPoolLRU[k].dbid = dbid;
    }
}

/* ------------------------- 内存统计 ------------------------- */

// 不计入淘汰判断的内存：AOF 缓冲。否则淘汰键 → 产生 DEL 传播 → AOF 缓冲变大 → 需要淘汰更多，形成正反馈
size_t freeMemoryGetNotCountedMemory() {
    size_t overhead = 0;
    if (server.aof_buf) overhead += sdsAllocSize(server.aof_buf);
    return overhead;
}

static size_t usedMemoryForEviction() {
    size_t used = zmalloc_used_memory();
    size_t overhead = freeMemoryGetNotCountedMemory();
    return used > overhead ? used - overhead : 0;
}

/* ------------------------- 执行淘汰 ------------------------- */

// 选出一个要淘汰的键，返回 sds 拷贝（调用者释放），并写出所属 db
static sds pickKeyToEvict(int* dbid_out) {
    int policy = server.maxmemory_policy;
    if (policy & (MAXMEMORY_FLAG_LRU | MAXMEMORY_FLAG_LFU) || policy == MAXMEMORY_VOLATILE_TTL) {
        for (int tries = 0; tries < 16; tries++) {
            unsigned long total_keys = 0;
            for (int i = 0; i < server.dbnum; i++) {
                redisDb* db = &server.db[i];
                dict* d = (policy & MAXMEMORY_FLAG_ALLKEYS) ? db->dict : db->expires;
                if (dictSize(d)) {
                    evictionPoolPopulate(i, d, db->dict);
                    total_keys += dictSize(d);
                }
            }
            if (!total_keys) return nullptr;
            // 从右往左（最该淘汰）找一个仍然存在的键
            for (int k = EVPOOL_SIZE - 1; k >= 0; k--) {
                if (!EvictionPoolLRU[k].key) continue;
                int dbid = EvictionPoolLRU[k].dbid;
                redisDb* db = &server.db[dbid];
                dict* d = (policy & MAXMEMORY_FLAG_ALLKEYS) ? db->dict : db->expires;
                bool exists = dictFind(d, EvictionPoolLRU[k].key) != nullptr;
                sds key = EvictionPoolLRU[k].key;
                EvictionPoolLRU[k].key = nullptr;
                EvictionPoolLRU[k].idle = 0;
                if (exists) {
                    *dbid_out = dbid;
                    return key;
                }
                sdsfree(key);  // 采样后已被删除的“幽灵”候选
            }
        }
        return nullptr;
    }
    if (policy == MAXMEMORY_ALLKEYS_RANDOM || policy == MAXMEMORY_VOLATILE_RANDOM) {
        static int next_db = 0;  // 轮流从各个库中随机选，避免总是淘汰同一个库
        for (int i = 0; i < server.dbnum; i++) {
            int j = (++next_db) % server.dbnum;
            redisDb* db = &server.db[j];
            dict* d = (policy == MAXMEMORY_ALLKEYS_RANDOM) ? db->dict : db->expires;
            if (dictSize(d)) {
                dictEntry* de = dictGetRandomKey(d);
                *dbid_out = j;
                return sdsdup((sds)dictGetKey(de));
            }
        }
    }
    return nullptr;
}

// 返回 EVICT_OK 表示内存已在限制以内，EVICT_FAIL 表示删不动了（noeviction 或无可淘汰的键）
int performEvictions() {
    if (!server.maxmemory) return EVICT_OK;
    if (usedMemoryForEviction() <= (size_t)server.maxmemory) return EVICT_OK;
    if (server.maxmemory_policy == MAXMEMORY_NO_EVICTION) return EVICT_FAIL;

    while (usedMemoryForEviction() > (size_t)server.maxmemory) {
        int dbid = 0;
        sds bestkey = pickKeyToEvict(&dbid);
        if (!bestkey) return EVICT_FAIL;
        redisDb* db = &server.db[dbid];
        robj* keyobj = createStringObject(bestkey, sdslen(bestkey));
        // 和过期删除一样，淘汰也要以 DEL 的形式传播到 AOF，保证重放结果一致
        propagateDeletion(db, keyobj);
        dbDelete(db, keyobj);
        signalModifiedKey(nullptr, db, keyobj);
        server.stat_evictedkeys++;
        decrRefCount(keyobj);
        sdsfree(bestkey);
    }
    return EVICT_OK;
}

}  // namespace mredis
