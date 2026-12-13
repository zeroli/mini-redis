#include "dict.h"

#include <cassert>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <random>

namespace mredis {

static bool dict_can_resize = true;
void dictSetResizeEnabled(bool enable) { dict_can_resize = enable; }

static uint8_t dict_hash_function_seed[16];
void dictSetHashFunctionSeed(const uint8_t* seed) { std::memcpy(dict_hash_function_seed, seed, 16); }

uint64_t dictGenHashFunction(const void* key, size_t len) {
    return siphash((const uint8_t*)key, len, dict_hash_function_seed);
}
uint64_t dictGenCaseHashFunction(const unsigned char* buf, size_t len) {
    return siphash_nocase(buf, len, dict_hash_function_seed);
}

static unsigned long randomULong() {
    static std::mt19937_64 rng(0x5eed);
    return (unsigned long)rng();
}

/* ------------------------------ 基础操作 ------------------------------ */

static void resetTable(dict* d, int i) {
    d->ht_table[i] = nullptr;
    d->ht_size_exp[i] = -1;
    d->ht_used[i] = 0;
}

dict* dictCreate(dictType* type) {
    dict* d = (dict*)std::malloc(sizeof(dict));
    d->type = type;
    resetTable(d, 0);
    resetTable(d, 1);
    d->rehashidx = -1;
    d->pauserehash = 0;
    return d;
}

static inline uint64_t dictHashKey(dict* d, const void* key) { return d->type->hashFunction(key); }
static inline bool dictCompareKeys(dict* d, const void* a, const void* b) {
    return d->type->keyCompare ? d->type->keyCompare(d, a, b) : a == b;
}
static inline void dictFreeKey(dict* d, dictEntry* e) {
    if (d->type->keyDestructor) d->type->keyDestructor(d, e->key);
}
static inline void dictFreeVal(dict* d, dictEntry* e) {
    if (d->type->valDestructor) d->type->valDestructor(d, e->v.val);
}

void dictSetVal(dict* d, dictEntry* de, void* val) {
    de->v.val = d->type->valDup ? d->type->valDup(d, val) : val;
}

static signed char nextExp(unsigned long size) {
    signed char e = DICT_HT_INITIAL_EXP;
    if (size >= (1ul << (sizeof(long) * 8 - 2))) return sizeof(long) * 8 - 1;
    while ((1ul << e) < size) e++;
    return e;
}

// 分配新表：若 0 号表为空直接作为 0 号表，否则作为 1 号表并开始 rehash
static int dictExpandInternal(dict* d, unsigned long size) {
    if (dictIsRehashing(d) || d->ht_used[0] > size) return DICT_ERR;
    signed char exp = nextExp(size);
    if (exp == d->ht_size_exp[0]) return DICT_ERR;
    size_t n = (size_t)1 << exp;
    dictEntry** table = (dictEntry**)std::calloc(n, sizeof(dictEntry*));
    if (d->ht_table[0] == nullptr) {
        d->ht_size_exp[0] = exp;
        d->ht_used[0] = 0;
        d->ht_table[0] = table;
        return DICT_OK;
    }
    d->ht_size_exp[1] = exp;
    d->ht_used[1] = 0;
    d->ht_table[1] = table;
    d->rehashidx = 0;
    return DICT_OK;
}

int dictExpand(dict* d, unsigned long size) { return dictExpandInternal(d, size); }

int dictResize(dict* d) {
    if (!dict_can_resize || dictIsRehashing(d)) return DICT_ERR;
    unsigned long minimal = d->ht_used[0];
    if (minimal < (1ul << DICT_HT_INITIAL_EXP)) minimal = 1ul << DICT_HT_INITIAL_EXP;
    return dictExpandInternal(d, minimal);
}

// 负载因子 >= 1 时扩容为 used+1 的下一个 2 的幂；禁止 resize 时，负载因子超过 5 也强制扩容
static int dictExpandIfNeeded(dict* d) {
    if (dictIsRehashing(d)) return DICT_OK;
    if (DICTHT_SIZE(d->ht_size_exp[0]) == 0) return dictExpandInternal(d, 1ul << DICT_HT_INITIAL_EXP);
    unsigned long size = DICTHT_SIZE(d->ht_size_exp[0]);
    if (d->ht_used[0] >= size &&
        (dict_can_resize || d->ht_used[0] / size > DICT_FORCE_RESIZE_RATIO)) {
        return dictExpandInternal(d, d->ht_used[0] + 1);
    }
    return DICT_OK;
}

/* ------------------------------ 渐进式 rehash ------------------------------ */

// 搬迁 n 个非空桶。为避免长时间扫描空桶，最多访问 n*10 个空桶就返回。
int dictRehash(dict* d, int n) {
    int empty_visits = n * 10;
    if (!dictIsRehashing(d)) return 0;
    while (n-- && d->ht_used[0] != 0) {
        assert(DICTHT_SIZE(d->ht_size_exp[0]) > (unsigned long)d->rehashidx);
        while (d->ht_table[0][d->rehashidx] == nullptr) {
            d->rehashidx++;
            if (--empty_visits == 0) return 1;
        }
        dictEntry* de = d->ht_table[0][d->rehashidx];
        while (de) {
            dictEntry* next = de->next;
            uint64_t h = dictHashKey(d, de->key) & DICTHT_SIZE_MASK(d->ht_size_exp[1]);
            de->next = d->ht_table[1][h];
            d->ht_table[1][h] = de;
            d->ht_used[0]--;
            d->ht_used[1]++;
            de = next;
        }
        d->ht_table[0][d->rehashidx] = nullptr;
        d->rehashidx++;
    }
    // 全部搬完：1 号表变成 0 号表
    if (d->ht_used[0] == 0) {
        std::free(d->ht_table[0]);
        d->ht_table[0] = d->ht_table[1];
        d->ht_used[0] = d->ht_used[1];
        d->ht_size_exp[0] = d->ht_size_exp[1];
        resetTable(d, 1);
        d->rehashidx = -1;
        return 0;
    }
    return 1;
}

static long long timeInMilliseconds() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

int dictRehashMilliseconds(dict* d, int ms) {
    if (d->pauserehash > 0) return 0;
    long long start = timeInMilliseconds();
    int rehashes = 0;
    while (dictRehash(d, 100)) {
        rehashes += 100;
        if (timeInMilliseconds() - start > ms) break;
    }
    return rehashes;
}

// 每次查找/增删时"顺带"搬一个桶——这就是"渐进式"的含义
static void dictRehashStep(dict* d) {
    if (d->pauserehash == 0) dictRehash(d, 1);
}

/* ------------------------------ 增删查 ------------------------------ */

// 返回 key 应插入的桶下标；若已存在则返回 -1 并通过 existing 带回
static long dictKeyIndex(dict* d, const void* key, uint64_t hash, dictEntry** existing) {
    if (existing) *existing = nullptr;
    if (dictExpandIfNeeded(d) == DICT_ERR) return -1;
    unsigned long idx = 0;
    for (int table = 0; table <= 1; table++) {
        idx = hash & DICTHT_SIZE_MASK(d->ht_size_exp[table]);
        for (dictEntry* he = d->ht_table[table][idx]; he; he = he->next) {
            if (key == he->key || dictCompareKeys(d, key, he->key)) {
                if (existing) *existing = he;
                return -1;
            }
        }
        if (!dictIsRehashing(d)) break;
    }
    return (long)idx;  // rehash 中则落在 1 号表
}

dictEntry* dictAddRaw(dict* d, void* key, dictEntry** existing) {
    if (dictIsRehashing(d)) dictRehashStep(d);
    long index = dictKeyIndex(d, key, dictHashKey(d, key), existing);
    if (index == -1) return nullptr;
    // rehash 期间新元素只插入 1 号表，保证 0 号表只减不增
    int t = dictIsRehashing(d) ? 1 : 0;
    dictEntry* entry = (dictEntry*)std::malloc(sizeof(dictEntry));
    entry->next = d->ht_table[t][index];
    d->ht_table[t][index] = entry;
    d->ht_used[t]++;
    entry->key = d->type->keyDup ? d->type->keyDup(d, key) : key;
    entry->v.val = nullptr;
    return entry;
}

int dictAdd(dict* d, void* key, void* val) {
    dictEntry* e = dictAddRaw(d, key, nullptr);
    if (!e) return DICT_ERR;
    dictSetVal(d, e, val);
    return DICT_OK;
}

dictEntry* dictAddOrFind(dict* d, void* key) {
    dictEntry* existing;
    dictEntry* e = dictAddRaw(d, key, &existing);
    return e ? e : existing;
}

int dictReplace(dict* d, void* key, void* val) {
    dictEntry *existing, *e = dictAddRaw(d, key, &existing);
    if (e) {
        dictSetVal(d, e, val);
        return 1;
    }
    // 先设置新值再释放旧值：新旧值可能是同一个引用计数对象
    dictEntry aux = *existing;
    dictSetVal(d, existing, val);
    dictFreeVal(d, &aux);
    return 0;
}

static dictEntry* dictGenericDelete(dict* d, const void* key, bool nofree) {
    if (dictSize(d) == 0) return nullptr;
    if (dictIsRehashing(d)) dictRehashStep(d);
    uint64_t h = dictHashKey(d, key);
    for (int table = 0; table <= 1; table++) {
        uint64_t idx = h & DICTHT_SIZE_MASK(d->ht_size_exp[table]);
        dictEntry *he = d->ht_table[table] ? d->ht_table[table][idx] : nullptr, *prev = nullptr;
        while (he) {
            if (key == he->key || dictCompareKeys(d, key, he->key)) {
                if (prev) prev->next = he->next;
                else d->ht_table[table][idx] = he->next;
                d->ht_used[table]--;
                if (!nofree) {
                    dictFreeUnlinkedEntry(d, he);
                    he = nullptr;
                }
                return nofree ? he : (dictEntry*)1;
            }
            prev = he;
            he = he->next;
        }
        if (!dictIsRehashing(d)) break;
    }
    return nullptr;
}

int dictDelete(dict* d, const void* key) { return dictGenericDelete(d, key, false) ? DICT_OK : DICT_ERR; }
dictEntry* dictUnlink(dict* d, const void* key) { return dictGenericDelete(d, key, true); }

void dictFreeUnlinkedEntry(dict* d, dictEntry* he) {
    if (!he) return;
    dictFreeKey(d, he);
    dictFreeVal(d, he);
    std::free(he);
}

dictEntry* dictFind(dict* d, const void* key) {
    if (dictSize(d) == 0) return nullptr;
    if (dictIsRehashing(d)) dictRehashStep(d);
    uint64_t h = dictHashKey(d, key);
    for (int table = 0; table <= 1; table++) {
        uint64_t idx = h & DICTHT_SIZE_MASK(d->ht_size_exp[table]);
        for (dictEntry* he = d->ht_table[table] ? d->ht_table[table][idx] : nullptr; he; he = he->next)
            if (key == he->key || dictCompareKeys(d, key, he->key)) return he;
        if (!dictIsRehashing(d)) return nullptr;
    }
    return nullptr;
}

void* dictFetchValue(dict* d, const void* key) {
    dictEntry* he = dictFind(d, key);
    return he ? dictGetVal(he) : nullptr;
}

static void dictClearTable(dict* d, int t) {
    for (unsigned long i = 0; i < DICTHT_SIZE(d->ht_size_exp[t]) && d->ht_used[t] > 0; i++) {
        dictEntry* he = d->ht_table[t][i];
        while (he) {
            dictEntry* next = he->next;
            dictFreeKey(d, he);
            dictFreeVal(d, he);
            std::free(he);
            d->ht_used[t]--;
            he = next;
        }
    }
    std::free(d->ht_table[t]);
    resetTable(d, t);
}

void dictEmpty(dict* d) {
    dictClearTable(d, 0);
    dictClearTable(d, 1);
    d->rehashidx = -1;
    d->pauserehash = 0;
}

void dictRelease(dict* d) {
    if (!d) return;
    dictEmpty(d);
    std::free(d);
}

/* ------------------------------ 迭代器 ------------------------------ */

// 指纹：把两张表的指针、大小、元素数混合成一个 64 位数。非安全迭代器开始和结束时比较。
static unsigned long long dictFingerprint(dict* d) {
    unsigned long long integers[6] = {
        (unsigned long long)(uintptr_t)d->ht_table[0], (unsigned long long)d->ht_size_exp[0],
        d->ht_used[0], (unsigned long long)(uintptr_t)d->ht_table[1],
        (unsigned long long)d->ht_size_exp[1], d->ht_used[1]};
    unsigned long long hash = 0;
    for (auto v : integers) {
        hash += v;
        hash = (~hash) + (hash << 21);
        hash = hash ^ (hash >> 24);
        hash = (hash + (hash << 3)) + (hash << 8);
        hash = hash ^ (hash >> 14);
        hash = (hash + (hash << 2)) + (hash << 4);
        hash = hash ^ (hash >> 28);
        hash = hash + (hash << 31);
    }
    return hash;
}

dictIterator* dictGetIterator(dict* d) {
    dictIterator* it = (dictIterator*)std::malloc(sizeof(dictIterator));
    it->d = d;
    it->table = 0;
    it->index = -1;
    it->safe = 0;
    it->entry = it->nextEntry = nullptr;
    it->fingerprint = 0;
    return it;
}

dictIterator* dictGetSafeIterator(dict* d) {
    dictIterator* it = dictGetIterator(d);
    it->safe = 1;
    return it;
}

dictEntry* dictNext(dictIterator* it) {
    while (true) {
        if (it->entry == nullptr) {
            if (it->index == -1 && it->table == 0) {
                if (it->safe) it->d->pauserehash++;
                else it->fingerprint = dictFingerprint(it->d);
            }
            it->index++;
            if (it->index >= (long)DICTHT_SIZE(it->d->ht_size_exp[it->table])) {
                if (dictIsRehashing(it->d) && it->table == 0) {
                    it->table++;
                    it->index = 0;
                } else {
                    break;
                }
            }
            it->entry = it->d->ht_table[it->table][it->index];
        } else {
            it->entry = it->nextEntry;
        }
        if (it->entry) {
            it->nextEntry = it->entry->next;  // 预存 next，允许删除当前节点
            return it->entry;
        }
    }
    return nullptr;
}

void dictReleaseIterator(dictIterator* it) {
    if (!(it->index == -1 && it->table == 0)) {
        if (it->safe) it->d->pauserehash--;
        else assert(it->fingerprint == dictFingerprint(it->d) && "dict modified during unsafe iteration");
    }
    std::free(it);
}

/* ------------------------------ 随机与采样 ------------------------------ */

// 先随机选一个非空桶，再在链表中随机选一个元素（因此并非完全均匀，Redis 亦然）
dictEntry* dictGetRandomKey(dict* d) {
    if (dictSize(d) == 0) return nullptr;
    if (dictIsRehashing(d)) dictRehashStep(d);
    dictEntry* he;
    if (dictIsRehashing(d)) {
        unsigned long s0 = DICTHT_SIZE(d->ht_size_exp[0]);
        do {
            // 0 号表中 rehashidx 之前的桶已经为空
            unsigned long h = d->rehashidx + (randomULong() % (dictSlots(d) - d->rehashidx));
            he = (h >= s0) ? d->ht_table[1][h - s0] : d->ht_table[0][h];
        } while (!he);
    } else {
        unsigned long m = DICTHT_SIZE_MASK(d->ht_size_exp[0]);
        do {
            he = d->ht_table[0][randomULong() & m];
        } while (!he);
    }
    int listlen = 0;
    for (dictEntry* p = he; p; p = p->next) listlen++;
    int idx = (int)(randomULong() % listlen);
    while (idx--) he = he->next;
    return he;
}

// 从随机位置开始连续扫描若干桶，取最多 count 个元素。不保证无重复，但非常快。
// 近似 LRU 淘汰与定期过期都依赖它。
unsigned int dictGetSomeKeys(dict* d, dictEntry** des, unsigned int count) {
    if (dictSize(d) < count) count = (unsigned int)dictSize(d);
    unsigned long maxsteps = count * 10;
    for (unsigned int j = 0; j < count; j++) {
        if (dictIsRehashing(d)) dictRehashStep(d);
        else break;
    }
    int tables = dictIsRehashing(d) ? 2 : 1;
    unsigned long maxsizemask = DICTHT_SIZE_MASK(d->ht_size_exp[0]);
    if (tables > 1 && maxsizemask < DICTHT_SIZE_MASK(d->ht_size_exp[1]))
        maxsizemask = DICTHT_SIZE_MASK(d->ht_size_exp[1]);
    unsigned long i = randomULong() & maxsizemask;
    unsigned long emptylen = 0;
    unsigned int stored = 0;
    while (stored < count && maxsteps--) {
        for (int j = 0; j < tables; j++) {
            if (tables == 2 && j == 0 && i < (unsigned long)d->rehashidx) {
                if (i >= DICTHT_SIZE(d->ht_size_exp[1])) i = d->rehashidx;
                else continue;
            }
            if (i >= DICTHT_SIZE(d->ht_size_exp[j])) continue;
            dictEntry* he = d->ht_table[j][i];
            if (he == nullptr) {
                emptylen++;
                if (emptylen >= 5 && emptylen > count) {
                    i = randomULong() & maxsizemask;
                    emptylen = 0;
                }
            } else {
                emptylen = 0;
                while (he) {
                    *des++ = he;
                    he = he->next;
                    if (++stored == count) return stored;
                }
            }
        }
        i = (i + 1) & maxsizemask;
    }
    return stored;
}

/* ------------------------------ SCAN ------------------------------ */

static unsigned long rev(unsigned long v) {
    unsigned long s = 8 * sizeof(v), mask = ~0ul;
    while ((s >>= 1) > 0) {
        mask ^= (mask << s);
        v = ((v >> s) & mask) | ((v << s) & ~mask);
    }
    return v;
}

// 反向二进制迭代：游标的高位先递增。表扩大时，旧桶 i 的元素只会散到 i 与 i|新高位，
// 这些新桶在反向顺序中都排在已访问游标之后，因此不会漏掉；缩小时最多重复返回。
unsigned long dictScan(dict* d, unsigned long v, dictScanFunction* fn, void* privdata) {
    if (dictSize(d) == 0) return 0;
    d->pauserehash++;
    if (!dictIsRehashing(d)) {
        unsigned long m0 = DICTHT_SIZE_MASK(d->ht_size_exp[0]);
        for (dictEntry* de = d->ht_table[0][v & m0]; de;) {
            dictEntry* next = de->next;
            fn(privdata, de);
            de = next;
        }
        v |= ~m0;
        v = rev(v);
        v++;
        v = rev(v);
    } else {
        int t0 = 0, t1 = 1;
        if (DICTHT_SIZE(d->ht_size_exp[t0]) > DICTHT_SIZE(d->ht_size_exp[t1])) std::swap(t0, t1);
        unsigned long m0 = DICTHT_SIZE_MASK(d->ht_size_exp[t0]);
        unsigned long m1 = DICTHT_SIZE_MASK(d->ht_size_exp[t1]);
        for (dictEntry* de = d->ht_table[t0][v & m0]; de;) {
            dictEntry* next = de->next;
            fn(privdata, de);
            de = next;
        }
        // 大表中所有"扩展自"小表该桶的桶
        do {
            for (dictEntry* de = d->ht_table[t1][v & m1]; de;) {
                dictEntry* next = de->next;
                fn(privdata, de);
                de = next;
            }
            v |= ~m1;
            v = rev(v);
            v++;
            v = rev(v);
        } while (v & (m0 ^ m1));
    }
    d->pauserehash--;
    return v;
}

/* ------------------------------ SipHash-1-2 ------------------------------ */

#define ROTL(x, b) (uint64_t)(((x) << (b)) | ((x) >> (64 - (b))))
#define U8TO64_LE(p)                                                                      \
    (((uint64_t)((p)[0])) | ((uint64_t)((p)[1]) << 8) | ((uint64_t)((p)[2]) << 16) |      \
     ((uint64_t)((p)[3]) << 24) | ((uint64_t)((p)[4]) << 32) | ((uint64_t)((p)[5]) << 40) | \
     ((uint64_t)((p)[6]) << 48) | ((uint64_t)((p)[7]) << 56))
#define SIPROUND           \
    do {                   \
        v0 += v1;          \
        v1 = ROTL(v1, 13); \
        v1 ^= v0;          \
        v0 = ROTL(v0, 32); \
        v2 += v3;          \
        v3 = ROTL(v3, 16); \
        v3 ^= v2;          \
        v0 += v3;          \
        v3 = ROTL(v3, 21); \
        v3 ^= v0;          \
        v2 += v1;          \
        v1 = ROTL(v1, 17); \
        v1 ^= v2;          \
        v2 = ROTL(v2, 32); \
    } while (0)

static uint64_t siphashImpl(const uint8_t* in, size_t inlen, const uint8_t* k, bool nocase) {
    auto lower = [nocase](uint8_t c) -> uint8_t {
        return (nocase && c >= 'A' && c <= 'Z') ? (uint8_t)(c + 32) : c;
    };
    uint64_t v0 = 0x736f6d6570736575ULL, v1 = 0x646f72616e646f6dULL;
    uint64_t v2 = 0x6c7967656e657261ULL, v3 = 0x7465646279746573ULL;
    uint64_t k0 = U8TO64_LE(k), k1 = U8TO64_LE(k + 8);
    uint64_t b = ((uint64_t)inlen) << 56;
    v3 ^= k1;
    v2 ^= k0;
    v1 ^= k1;
    v0 ^= k0;
    const uint8_t* end = in + inlen - (inlen % 8);
    for (; in != end; in += 8) {
        uint8_t t[8];
        for (int i = 0; i < 8; i++) t[i] = lower(in[i]);
        uint64_t m = U8TO64_LE(t);
        v3 ^= m;
        SIPROUND;  // c = 1
        v0 ^= m;
    }
    int left = inlen & 7;
    for (int i = left - 1; i >= 0; i--) b |= ((uint64_t)lower(in[i])) << (8 * i);
    v3 ^= b;
    SIPROUND;
    v0 ^= b;
    v2 ^= 0xff;
    SIPROUND;  // d = 2
    SIPROUND;
    return v0 ^ v1 ^ v2 ^ v3;
}

uint64_t siphash(const uint8_t* in, size_t inlen, const uint8_t* k) { return siphashImpl(in, inlen, k, false); }
uint64_t siphash_nocase(const uint8_t* in, size_t inlen, const uint8_t* k) {
    return siphashImpl(in, inlen, k, true);
}

}  // namespace mredis
