#include "zmalloc.h"
#include "object.h"

#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "adlist.h"
#include "intset.h"
#include "listpack.h"
#include "util.h"

namespace mredis {

robj* shared_integers[OBJ_SHARED_INTEGERS];

// LRU 时钟：毫秒级时间截断到 24 位（约 194 天一个循环）
unsigned int LRU_CLOCK() { return (unsigned int)((mstime() / LRU_CLOCK_RESOLUTION) & LRU_CLOCK_MAX); }

robj* createObject(int type, void* ptr) {
    robj* o = (robj*)zmalloc(sizeof(robj));
    o->type = type;
    o->encoding = OBJ_ENCODING_RAW;
    o->ptr = ptr;
    o->refcount = 1;
    o->lru = objectInitialLru();
    return o;
}

void createSharedIntegers() {
    if (shared_integers[0]) return;
    for (long long j = 0; j < OBJ_SHARED_INTEGERS; j++) {
        robj* o = createObject(OBJ_STRING, (void*)(intptr_t)j);
        o->encoding = OBJ_ENCODING_INT;
        shared_integers[j] = makeObjectShared(o);
    }
}

robj* makeObjectShared(robj* o) {
    o->refcount = OBJ_SHARED_REFCOUNT;
    return o;
}

robj* createRawStringObject(const char* ptr, size_t len) { return createObject(OBJ_STRING, sdsnewlen(ptr, len)); }

// embstr：一次 malloc 同时容纳 robj、sdshdr8 与字符串内容，缓存友好、少一次分配。
// 它是只读的：任何修改（APPEND/SETRANGE）都会先转换为 raw。
robj* createEmbeddedStringObject(const char* ptr, size_t len) {
    robj* o = (robj*)zmalloc(sizeof(robj) + sizeof(sdshdr8) + len + 1);
    sdshdr8* sh = (sdshdr8*)(o + 1);
    o->type = OBJ_STRING;
    o->encoding = OBJ_ENCODING_EMBSTR;
    o->ptr = sh + 1;
    o->refcount = 1;
    o->lru = objectInitialLru();
    sh->len = (uint8_t)len;
    sh->alloc = (uint8_t)len;
    sh->flags = SDS_TYPE_8;
    if (ptr) std::memcpy(sh->buf, ptr, len);
    else std::memset(sh->buf, 0, len);
    sh->buf[len] = '\0';
    return o;
}

robj* createStringObject(const char* ptr, size_t len) {
    if (len <= OBJ_ENCODING_EMBSTR_SIZE_LIMIT) return createEmbeddedStringObject(ptr, len);
    return createRawStringObject(ptr, len);
}

robj* createStringObjectFromLongLongForValue(long long value) {
    robj* o = createObject(OBJ_STRING, (void*)(intptr_t)value);
    o->encoding = OBJ_ENCODING_INT;
    return o;
}

robj* createStringObjectFromLongLong(long long value) {
    if (value >= 0 && value < OBJ_SHARED_INTEGERS && shared_integers[0]) {
        incrRefCount(shared_integers[value]);
        return shared_integers[value];
    }
    return createStringObjectFromLongLongForValue(value);
}

robj* createStringObjectFromLongDouble(double value) {
    char buf[128];
    int len = d2string(buf, sizeof(buf), value);
    return createStringObject(buf, len);
}

robj* dupStringObject(const robj* o) {
    switch (o->encoding) {
        case OBJ_ENCODING_RAW: return createRawStringObject((char*)o->ptr, sdslen((sds)o->ptr));
        case OBJ_ENCODING_EMBSTR: return createEmbeddedStringObject((char*)o->ptr, sdslen((sds)o->ptr));
        default: return createStringObjectFromLongLongForValue((long long)(intptr_t)o->ptr);
    }
}

robj* createListObject() {
    robj* o = createObject(OBJ_LIST, lpNew(0));
    o->encoding = OBJ_ENCODING_LISTPACK;
    return o;
}

robj* createSetObject() {
    robj* o = createObject(OBJ_SET, dictCreate(&setDictType));
    o->encoding = OBJ_ENCODING_HT;
    return o;
}

robj* createIntsetObject() {
    robj* o = createObject(OBJ_SET, intsetNew());
    o->encoding = OBJ_ENCODING_INTSET;
    return o;
}

robj* createSetListpackObject() {
    robj* o = createObject(OBJ_SET, lpNew(0));
    o->encoding = OBJ_ENCODING_LISTPACK;
    return o;
}

robj* createHashObject() {
    robj* o = createObject(OBJ_HASH, lpNew(0));
    o->encoding = OBJ_ENCODING_LISTPACK;
    return o;
}

robj* createZsetObject() {
    zset* zs = (zset*)zmalloc(sizeof(zset));
    zs->d = dictCreate(&zsetDictType);
    zs->zsl = zslCreate();
    robj* o = createObject(OBJ_ZSET, zs);
    o->encoding = OBJ_ENCODING_SKIPLIST;
    return o;
}

robj* createZsetListpackObject() {
    robj* o = createObject(OBJ_ZSET, lpNew(0));
    o->encoding = OBJ_ENCODING_LISTPACK;
    return o;
}

/* ------------------------- 释放 ------------------------- */

static void freeStringObject(robj* o) {
    if (o->encoding == OBJ_ENCODING_RAW) sdsfree((sds)o->ptr);
}

static void freeListObject(robj* o) {
    if (o->encoding == OBJ_ENCODING_LISTPACK) lpFree((unsigned char*)o->ptr);
    else listRelease((list*)o->ptr);
}

static void freeSetObject(robj* o) {
    switch (o->encoding) {
        case OBJ_ENCODING_HT: dictRelease((dict*)o->ptr); break;
        case OBJ_ENCODING_INTSET: intsetFree((intset*)o->ptr); break;
        case OBJ_ENCODING_LISTPACK: lpFree((unsigned char*)o->ptr); break;
    }
}

static void freeZsetObject(robj* o) {
    if (o->encoding == OBJ_ENCODING_SKIPLIST) {
        zset* zs = (zset*)o->ptr;
        dictRelease(zs->d);  // zsetDictType 不释放 key，由 skiplist 统一释放
        zslFree(zs->zsl);
        zfree(zs);
    } else {
        lpFree((unsigned char*)o->ptr);
    }
}

static void freeHashObject(robj* o) {
    if (o->encoding == OBJ_ENCODING_HT) dictRelease((dict*)o->ptr);
    else lpFree((unsigned char*)o->ptr);
}

void incrRefCount(robj* o) {
    if (o->refcount != OBJ_SHARED_REFCOUNT) o->refcount++;
}

void decrRefCount(robj* o) {
    if (o->refcount == OBJ_SHARED_REFCOUNT) return;
    if (o->refcount == 1) {
        switch (o->type) {
            case OBJ_STRING: freeStringObject(o); break;
            case OBJ_LIST: freeListObject(o); break;
            case OBJ_SET: freeSetObject(o); break;
            case OBJ_ZSET: freeZsetObject(o); break;
            case OBJ_HASH: freeHashObject(o); break;
        }
        zfree(o);  // embstr 的字符串内容与 robj 在同一块内存，一并释放
    } else {
        o->refcount--;
    }
}

void decrRefCountVoid(void* o) { decrRefCount((robj*)o); }

/* ------------------------- 字符串编码优化 ------------------------- */

// 对即将存入数据库的字符串值尝试更省内存的编码：
//   1. 能表示为 long long 且长度 <= 20：共享整数 或 INT 编码（ptr 直接存值，省掉 sds）
//   2. 长度 <= 44：转换为 embstr
//   3. 否则若 sds 空闲空间超过 10%，收缩
robj* tryObjectEncoding(robj* o) {
    if (!sdsEncodedObject(o)) return o;
    if (o->refcount > 1) return o;  // 被多处引用时不能原地修改
    sds s = (sds)o->ptr;
    size_t len = sdslen(s);
    long long value;
    if (len <= 20 && string2ll(s, len, &value)) {
        if (value >= 0 && value < OBJ_SHARED_INTEGERS && shared_integers[0]) {
            decrRefCount(o);
            return shared_integers[value];
        }
        if (o->encoding == OBJ_ENCODING_RAW) {
            sdsfree(s);
            o->encoding = OBJ_ENCODING_INT;
            o->ptr = (void*)(intptr_t)value;
            return o;
        }
        // embstr 不能原地改为 INT（内存是一块），新建对象
        decrRefCount(o);
        return createStringObjectFromLongLongForValue(value);
    }
    if (len <= OBJ_ENCODING_EMBSTR_SIZE_LIMIT) {
        if (o->encoding == OBJ_ENCODING_EMBSTR) return o;
        robj* emb = createEmbeddedStringObject(s, len);
        decrRefCount(o);
        return emb;
    }
    if (o->encoding == OBJ_ENCODING_RAW && sdsavail(s) > len / 10) o->ptr = sdsRemoveFreeSpace(s);
    return o;
}

robj* getDecodedObject(robj* o) {
    if (sdsEncodedObject(o)) {
        incrRefCount(o);
        return o;
    }
    char buf[32];
    int n = ll2string(buf, sizeof(buf), (long long)(intptr_t)o->ptr);
    return createStringObject(buf, n);
}

const char* objectGetStringView(robj* o, char* buf, size_t buflen, size_t* len) {
    if (sdsEncodedObject(o)) {
        *len = sdslen((sds)o->ptr);
        return (const char*)o->ptr;
    }
    *len = ll2string(buf, buflen, (long long)(intptr_t)o->ptr);
    return buf;
}

size_t stringObjectLen(robj* o) {
    if (sdsEncodedObject(o)) return sdslen((sds)o->ptr);
    char buf[32];
    return ll2string(buf, sizeof(buf), (long long)(intptr_t)o->ptr);
}

int getLongLongFromObject(robj* o, long long* target) {
    long long value;
    if (o == nullptr) {
        value = 0;
    } else if (sdsEncodedObject(o)) {
        if (!string2ll((sds)o->ptr, sdslen((sds)o->ptr), &value)) return -1;
    } else if (o->encoding == OBJ_ENCODING_INT) {
        value = (long long)(intptr_t)o->ptr;
    } else {
        return -1;
    }
    if (target) *target = value;
    return 0;
}

int getDoubleFromObject(const robj* o, double* target) {
    double value;
    if (o == nullptr) {
        value = 0;
    } else if (sdsEncodedObject(o)) {
        if (!string2d((sds)o->ptr, sdslen((sds)o->ptr), &value)) return -1;
    } else {
        value = (double)(long long)(intptr_t)o->ptr;
    }
    *target = value;
    return 0;
}

int compareStringObjects(robj* a, robj* b) {
    if (a == b) return 0;
    char b1[32], b2[32];
    size_t l1, l2;
    const char* s1 = objectGetStringView(a, b1, sizeof(b1), &l1);
    const char* s2 = objectGetStringView(b, b2, sizeof(b2), &l2);
    int c = std::memcmp(s1, s2, l1 < l2 ? l1 : l2);
    if (c) return c;
    return l1 == l2 ? 0 : (l1 < l2 ? -1 : 1);
}

int equalStringObjects(robj* a, robj* b) {
    if (a->encoding == OBJ_ENCODING_INT && b->encoding == OBJ_ENCODING_INT) return a->ptr == b->ptr;
    return compareStringObjects(a, b) == 0;
}

const char* strEncoding(int encoding) {
    switch (encoding) {
        case OBJ_ENCODING_RAW: return "raw";
        case OBJ_ENCODING_INT: return "int";
        case OBJ_ENCODING_HT: return "hashtable";
        case OBJ_ENCODING_LINKEDLIST: return "linkedlist";
        case OBJ_ENCODING_INTSET: return "intset";
        case OBJ_ENCODING_SKIPLIST: return "skiplist";
        case OBJ_ENCODING_EMBSTR: return "embstr";
        case OBJ_ENCODING_LISTPACK: return "listpack";
    }
    return "unknown";
}

const char* strType(int type) {
    switch (type) {
        case OBJ_STRING: return "string";
        case OBJ_LIST: return "list";
        case OBJ_SET: return "set";
        case OBJ_ZSET: return "zset";
        case OBJ_HASH: return "hash";
    }
    return "none";
}

/* ------------------------- dictType 定义 ------------------------- */

uint64_t dictSdsHash(const void* key) { return dictGenHashFunction(key, sdslen((sds)key)); }
uint64_t dictSdsCaseHash(const void* key) { return dictGenCaseHashFunction((const unsigned char*)key, sdslen((sds)key)); }
int dictSdsKeyCompare(dict*, const void* a, const void* b) {
    size_t l1 = sdslen((sds)a), l2 = sdslen((sds)b);
    return l1 == l2 && std::memcmp(a, b, l1) == 0;
}
int dictSdsKeyCaseCompare(dict*, const void* a, const void* b) {
    size_t l1 = sdslen((sds)a), l2 = sdslen((sds)b);
    if (l1 != l2) return 0;
    for (size_t i = 0; i < l1; i++)
        if (std::tolower(((const unsigned char*)a)[i]) != std::tolower(((const unsigned char*)b)[i])) return 0;
    return 1;
}
void dictSdsDestructor(dict*, void* val) { sdsfree((sds)val); }
void dictObjectDestructor(dict*, void* val) {
    if (val) decrRefCount((robj*)val);
}

static uint64_t dictObjHash(const void* key) {
    char buf[32];
    size_t len;
    const char* s = objectGetStringView((robj*)key, buf, sizeof(buf), &len);
    return dictGenHashFunction(s, len);
}
static int dictObjKeyCompare(dict*, const void* a, const void* b) {
    return equalStringObjects((robj*)a, (robj*)b);
}
static void dictListDestructor(dict*, void* val) { listRelease((list*)val); }

dictType dbDictType = {dictSdsHash, nullptr, nullptr, dictSdsKeyCompare, dictSdsDestructor, dictObjectDestructor};
dictType keyptrDictType = {dictSdsHash, nullptr, nullptr, dictSdsKeyCompare, nullptr, nullptr};
dictType setDictType = {dictSdsHash, nullptr, nullptr, dictSdsKeyCompare, dictSdsDestructor, nullptr};
dictType zsetDictType = {dictSdsHash, nullptr, nullptr, dictSdsKeyCompare, nullptr, nullptr};
dictType hashDictType = {dictSdsHash, nullptr, nullptr, dictSdsKeyCompare, dictSdsDestructor, dictSdsDestructor};
dictType commandTableDictType = {dictSdsCaseHash, nullptr, nullptr, dictSdsKeyCaseCompare, dictSdsDestructor, nullptr};
dictType objectKeyPointerValueDictType = {dictObjHash, nullptr, nullptr, dictObjKeyCompare, dictObjectDestructor, nullptr};
dictType keylistDictType = {dictObjHash, nullptr, nullptr, dictObjKeyCompare, dictObjectDestructor, dictListDestructor};

}  // namespace mredis
