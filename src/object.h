// redisObject（robj）：Redis 中所有"值"的统一外壳（对应 server.h 中的 redisObject 与 object.c）。
//
//   struct redisObject {
//       unsigned type:4;      // 逻辑类型：STRING/LIST/SET/ZSET/HASH，TYPE 命令看到的就是它
//       unsigned encoding:4;  // 底层编码：同一类型可以有多种实现，OBJECT ENCODING 看到的就是它
//       unsigned lru:24;      // LRU 时钟或 LFU 计数（第 20 步淘汰使用）
//       int refcount;         // 引用计数，共享对象为 INT_MAX
//       void *ptr;            // 指向具体数据结构；INT 编码时直接存整数值
//   };
//
// "类型与编码分离"是 Redis 节省内存的关键：小对象用紧凑编码，变大后自动转换。
#pragma once
#include <climits>
#include <cstddef>
#include <cstdint>

#include "dict.h"
#include "sds.h"
#include "zskiplist.h"

namespace mredis {

// 逻辑类型（数值与 RDB 中的类型不同）
#define OBJ_STRING 0
#define OBJ_LIST 1
#define OBJ_SET 2
#define OBJ_ZSET 3
#define OBJ_HASH 4

// 编码
#define OBJ_ENCODING_RAW 0         // 独立分配的 sds
#define OBJ_ENCODING_INT 1         // ptr 中直接存 long long
#define OBJ_ENCODING_HT 2          // dict
#define OBJ_ENCODING_LINKEDLIST 4  // adlist（Redis 中现为 quicklist，本项目简化）
#define OBJ_ENCODING_INTSET 6
#define OBJ_ENCODING_SKIPLIST 7  // zset = dict + skiplist
#define OBJ_ENCODING_EMBSTR 8    // robj 与 sds 一次分配、内存连续
#define OBJ_ENCODING_LISTPACK 11

#define LRU_BITS 24
#define LRU_CLOCK_MAX ((1 << LRU_BITS) - 1)
#define LRU_CLOCK_RESOLUTION 1000  // LRU 时钟精度：毫秒

#define OBJ_SHARED_REFCOUNT INT_MAX
#define OBJ_SHARED_INTEGERS 10000
#define OBJ_ENCODING_EMBSTR_SIZE_LIMIT 44  // 64 字节 jemalloc 桶 - robj(16) - sdshdr8(3) - '\0'(1)

struct robj {
    unsigned type : 4;
    unsigned encoding : 4;
    unsigned lru : LRU_BITS;
    int refcount;
    void* ptr;
};

// ZSet 大编码：dict(member→score 指针) + skiplist(有序)，两者共享 member sds
struct zset {
    dict* d;
    zskiplist* zsl;
};

inline bool sdsEncodedObject(const robj* o) {
    return o->encoding == OBJ_ENCODING_RAW || o->encoding == OBJ_ENCODING_EMBSTR;
}

extern robj* shared_integers[OBJ_SHARED_INTEGERS];
void createSharedIntegers();

robj* createObject(int type, void* ptr);
robj* createRawStringObject(const char* ptr, size_t len);
robj* createEmbeddedStringObject(const char* ptr, size_t len);
robj* createStringObject(const char* ptr, size_t len);  // <=44 字节用 embstr，否则 raw
robj* createStringObjectFromLongLong(long long value);  // 优先使用共享整数
robj* createStringObjectFromLongLongForValue(long long value);  // 不使用共享对象（maxmemory 下需要独立 lru）
robj* createStringObjectFromLongDouble(double value);
robj* dupStringObject(const robj* o);
robj* tryObjectEncoding(robj* o);
robj* getDecodedObject(robj* o);  // 返回 sds 编码版本（引用计数+1 或新对象）
size_t stringObjectLen(robj* o);
int getLongLongFromObject(robj* o, long long* target);
int getDoubleFromObject(const robj* o, double* target);
int compareStringObjects(robj* a, robj* b);
int equalStringObjects(robj* a, robj* b);
// 将字符串对象写成 sds 形式到 buf（INT 编码时格式化），返回指针与长度
const char* objectGetStringView(robj* o, char* buf, size_t buflen, size_t* len);

robj* createListObject();        // listpack 编码
robj* createSetObject();         // dict 编码
robj* createIntsetObject();
robj* createSetListpackObject();
robj* createHashObject();        // listpack 编码
robj* createZsetObject();        // skiplist 编码
robj* createZsetListpackObject();

void incrRefCount(robj* o);
void decrRefCount(robj* o);
void decrRefCountVoid(void* o);
robj* makeObjectShared(robj* o);

const char* strEncoding(int encoding);
const char* strType(int type);

unsigned int LRU_CLOCK();
// 新对象 lru 字段的初始值：LRU 策略下为当前时钟，LFU 策略下为 (分钟时间<<8 | LFU_INIT_VAL)。定义在 evict.cpp
unsigned int objectInitialLru();

// 常用 dictType（对应 server.c 中的同名定义）
uint64_t dictSdsHash(const void* key);
uint64_t dictSdsCaseHash(const void* key);
int dictSdsKeyCompare(dict* d, const void* a, const void* b);
int dictSdsKeyCaseCompare(dict* d, const void* a, const void* b);
void dictSdsDestructor(dict* d, void* val);
void dictObjectDestructor(dict* d, void* val);

extern dictType dbDictType;        // 键空间：sds → robj
extern dictType keyptrDictType;    // 过期表：sds(与键空间共享，不释放) → int64
extern dictType setDictType;       // Set：sds → NULL
extern dictType zsetDictType;      // ZSet：sds(与 skiplist 共享) → double*
extern dictType hashDictType;      // Hash：sds → sds
extern dictType commandTableDictType;  // 命令表：大小写不敏感
extern dictType objectKeyPointerValueDictType;  // robj → 任意指针（pubsub、watch 使用）
extern dictType keylistDictType;   // robj → list*

}  // namespace mredis
