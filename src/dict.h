// dict：Redis 的哈希表实现，是整个 Redis 最核心的数据结构。
// 键空间、过期字典、Hash/Set/ZSet 的大编码都是它。
//
// 关键设计：
//  1. 两张表 ht_table[0]/[1]，扩容/缩容时进行"渐进式 rehash"：
//     不一次性搬迁所有桶，而是在每次增删查时顺带搬一个桶，并由 serverCron 定时搬一批，
//     从而避免大字典 rehash 导致的长时间阻塞。
//  2. 拉链法解决冲突，新节点插在链表头（O(1)）。
//  3. 表大小总是 2 的幂，用 hash & mask 取桶。
//  4. dictType 提供 hash/比较/复制/析构 回调，实现 C 风格泛型。
//  5. dictScan 使用"反向二进制迭代"游标，保证 rehash 期间也不漏元素。
#pragma once
#include <cstddef>
#include <cstdint>

namespace mredis {

#define DICT_OK 0
#define DICT_ERR 1

struct dictEntry {
    void* key;
    union {
        void* val;
        uint64_t u64;
        int64_t s64;
        double d;
    } v;
    dictEntry* next;
};

struct dict;

struct dictType {
    uint64_t (*hashFunction)(const void* key);
    void* (*keyDup)(dict* d, const void* key);
    void* (*valDup)(dict* d, const void* obj);
    int (*keyCompare)(dict* d, const void* key1, const void* key2);  // 相等返回非 0
    void (*keyDestructor)(dict* d, void* key);
    void (*valDestructor)(dict* d, void* obj);
};

struct dict {
    dictType* type;
    dictEntry** ht_table[2];
    unsigned long ht_used[2];
    signed char ht_size_exp[2];  // 表大小 = 1<<exp，-1 表示空表
    long rehashidx;              // -1 表示没有在 rehash
    int16_t pauserehash;         // >0 时暂停 rehash（安全迭代器存在时）
};

// 安全迭代器(safe=1)：允许遍历中删除，期间暂停 rehash。
// 非安全迭代器：只读，通过 fingerprint 检测遍历中是否被修改（Redis 中会 assert）。
struct dictIterator {
    dict* d;
    long index;
    int table, safe;
    dictEntry *entry, *nextEntry;
    unsigned long long fingerprint;
};

using dictScanFunction = void(void* privdata, const dictEntry* de);

constexpr int DICT_HT_INITIAL_EXP = 2;  // 初始 4 个桶
constexpr unsigned long DICT_FORCE_RESIZE_RATIO = 5;

#define DICTHT_SIZE(exp) ((exp) == -1 ? 0 : (unsigned long)1 << (exp))
#define DICTHT_SIZE_MASK(exp) ((exp) == -1 ? 0 : (DICTHT_SIZE(exp)) - 1)

inline unsigned long dictSize(const dict* d) { return d->ht_used[0] + d->ht_used[1]; }
inline unsigned long dictSlots(const dict* d) {
    return DICTHT_SIZE(d->ht_size_exp[0]) + DICTHT_SIZE(d->ht_size_exp[1]);
}
inline bool dictIsRehashing(const dict* d) { return d->rehashidx != -1; }
inline void* dictGetKey(const dictEntry* de) { return de->key; }
inline void* dictGetVal(const dictEntry* de) { return de->v.val; }
inline int64_t dictGetSignedIntegerVal(const dictEntry* de) { return de->v.s64; }
inline double dictGetDoubleVal(const dictEntry* de) { return de->v.d; }
void dictSetVal(dict* d, dictEntry* de, void* val);
inline void dictSetSignedIntegerVal(dictEntry* de, int64_t v) { de->v.s64 = v; }
inline void dictSetDoubleVal(dictEntry* de, double v) { de->v.d = v; }

// 子进程存在时（BGSAVE）Redis 会禁止 resize 以减少写时复制；此处保留开关
void dictSetResizeEnabled(bool enable);

dict* dictCreate(dictType* type);
void dictRelease(dict* d);
void dictEmpty(dict* d);
int dictExpand(dict* d, unsigned long size);
int dictResize(dict* d);  // 缩小到刚好容纳所有元素
int dictAdd(dict* d, void* key, void* val);
dictEntry* dictAddRaw(dict* d, void* key, dictEntry** existing);
dictEntry* dictAddOrFind(dict* d, void* key);
int dictReplace(dict* d, void* key, void* val);  // 新增返回 1，覆盖返回 0
int dictDelete(dict* d, const void* key);
dictEntry* dictUnlink(dict* d, const void* key);  // 摘下但不释放，调用者用完再 free
void dictFreeUnlinkedEntry(dict* d, dictEntry* he);
dictEntry* dictFind(dict* d, const void* key);
void* dictFetchValue(dict* d, const void* key);
int dictRehash(dict* d, int n);  // 最多搬 n 个桶，返回 1 表示还没搬完
int dictRehashMilliseconds(dict* d, int ms);

dictIterator* dictGetIterator(dict* d);
dictIterator* dictGetSafeIterator(dict* d);
dictEntry* dictNext(dictIterator* iter);
void dictReleaseIterator(dictIterator* iter);

dictEntry* dictGetRandomKey(dict* d);
unsigned int dictGetSomeKeys(dict* d, dictEntry** des, unsigned int count);
unsigned long dictScan(dict* d, unsigned long v, dictScanFunction* fn, void* privdata);

// SipHash-1-2，与 Redis 相同，防止哈希洪水攻击
void dictSetHashFunctionSeed(const uint8_t* seed);
uint64_t dictGenHashFunction(const void* key, size_t len);
uint64_t dictGenCaseHashFunction(const unsigned char* buf, size_t len);
uint64_t siphash(const uint8_t* in, size_t inlen, const uint8_t* k);
uint64_t siphash_nocase(const uint8_t* in, size_t inlen, const uint8_t* k);

}  // namespace mredis
