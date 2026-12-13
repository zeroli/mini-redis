// t_hash：哈希类型（对应 Redis t_hash.c）
//
// 编码：
//   * OBJ_ENCODING_LISTPACK  field、value 依次相邻存放：[f1][v1][f2][v2]...，查找是 O(n) 线性扫描；
//   * OBJ_ENCODING_HT        dict(sds field → sds value)。
// 转换条件（满足任一）：field 数 > hash-max-listpack-entries(128)，或任一 field/value 长度 > hash-max-listpack-value(64)。
// 与列表不同，Redis 不会把哈希从 HT 转回 listpack。
#include <climits>
#include <cmath>
#include <cstring>

#include "server.h"

namespace mredis {

/* ------------------------- 编码相关的底层操作 ------------------------- */

static sds lpValueToSds(unsigned char* p) {
    unsigned int len;
    long long v;
    unsigned char* s = lpGetValue(p, &len, &v);
    return s ? sdsnewlen(s, len) : sdsfromlonglong(v);
}

static void addReplyLpValue(client* c, unsigned char* p) {
    unsigned int len;
    long long v;
    unsigned char* s = lpGetValue(p, &len, &v);
    if (s) addReplyBulkCBuffer(c, s, len);
    else addReplyBulkLongLong(c, v);
}

unsigned long hashTypeLength(const robj* o) {
    if (o->encoding == OBJ_ENCODING_LISTPACK) return lpLength((unsigned char*)o->ptr) / 2;
    return dictSize((const dict*)o->ptr);
}

void hashTypeConvert(robj* o) {
    if (o->encoding != OBJ_ENCODING_LISTPACK) return;
    dict* d = dictCreate(&hashDictType);
    unsigned char* lp = (unsigned char*)o->ptr;
    unsigned char* p = lpFirst(lp);
    while (p) {
        sds field = lpValueToSds(p);
        p = lpNext(lp, p);
        sds value = lpValueToSds(p);
        p = lpNext(lp, p);
        dictAdd(d, field, value);
    }
    lpFree(lp);
    o->ptr = d;
    o->encoding = OBJ_ENCODING_HT;
}

// 写入前检查参数长度：任何一个超过 hash-max-listpack-value 就转换为 HT
static void hashTypeTryConversion(robj* o, robj** argv, int start, int end) {
    if (o->encoding != OBJ_ENCODING_LISTPACK) return;
    // 一次写入大量 field 时提前转换，避免先在 listpack 中做大量 O(n) 插入
    if ((end - start + 1) / 2 > server.hash_max_listpack_entries) {
        hashTypeConvert(o);
        return;
    }
    for (int i = start; i <= end; i++) {
        if (sdsEncodedObject(argv[i]) && (long long)sdslen((sds)argv[i]->ptr) > server.hash_max_listpack_value) {
            hashTypeConvert(o);
            return;
        }
    }
}

// listpack 中查找 field，返回 value 的位置（找不到返回 nullptr）
static unsigned char* lpHashFindValue(unsigned char* lp, sds field) {
    unsigned char* fptr = lpFirst(lp);
    if (!fptr) return nullptr;
    fptr = lpFind(lp, fptr, (unsigned char*)field, (uint32_t)sdslen(field), 1);  // skip=1：跳过 value
    return fptr ? lpNext(lp, fptr) : nullptr;
}

bool hashTypeExists(robj* o, sds field) {
    if (o->encoding == OBJ_ENCODING_LISTPACK) return lpHashFindValue((unsigned char*)o->ptr, field) != nullptr;
    return dictFind((dict*)o->ptr, field) != nullptr;
}

// 取值并复制为 sds，不存在返回 nullptr
sds hashTypeGetValue(robj* o, sds field) {
    if (o->encoding == OBJ_ENCODING_LISTPACK) {
        unsigned char* vptr = lpHashFindValue((unsigned char*)o->ptr, field);
        return vptr ? lpValueToSds(vptr) : nullptr;
    }
    dictEntry* de = dictFind((dict*)o->ptr, field);
    return de ? sdsdup((sds)dictGetVal(de)) : nullptr;
}

static void addHashFieldToReply(client* c, robj* o, sds field) {
    if (!o) {
        addReplyNull(c);
        return;
    }
    if (o->encoding == OBJ_ENCODING_LISTPACK) {
        unsigned char* vptr = lpHashFindValue((unsigned char*)o->ptr, field);
        if (vptr) addReplyLpValue(c, vptr);
        else addReplyNull(c);
    } else {
        dictEntry* de = dictFind((dict*)o->ptr, field);
        if (de) addReplyBulkCBuffer(c, dictGetVal(de), sdslen((sds)dictGetVal(de)));
        else addReplyNull(c);
    }
}

// 写入 field=value。返回 1 表示覆盖了已有 field，0 表示新增
int hashTypeSet(robj* o, sds field, sds value) {
    int update = 0;
    if (o->encoding == OBJ_ENCODING_LISTPACK) {
        unsigned char* lp = (unsigned char*)o->ptr;
        unsigned char* vptr = lpHashFindValue(lp, field);
        if (vptr) {
            lp = lpReplace(lp, &vptr, (unsigned char*)value, (uint32_t)sdslen(value));
            update = 1;
        } else {
            lp = lpAppend(lp, (unsigned char*)field, (uint32_t)sdslen(field));
            lp = lpAppend(lp, (unsigned char*)value, (uint32_t)sdslen(value));
        }
        o->ptr = lp;
        // 新增后数量超限则转换
        if (hashTypeLength(o) > (unsigned long)server.hash_max_listpack_entries) hashTypeConvert(o);
    } else {
        dict* d = (dict*)o->ptr;
        dictEntry* de = dictFind(d, field);
        if (de) {
            dictSetVal(d, de, sdsdup(value));  // hashDictType 的 valDestructor 会释放旧值
            update = 1;
        } else {
            dictAdd(d, sdsdup(field), sdsdup(value));
        }
    }
    return update;
}

int hashTypeDelete(robj* o, sds field) {
    if (o->encoding == OBJ_ENCODING_LISTPACK) {
        unsigned char* lp = (unsigned char*)o->ptr;
        unsigned char* fptr = lpFirst(lp);
        if (!fptr) return 0;
        fptr = lpFind(lp, fptr, (unsigned char*)field, (uint32_t)sdslen(field), 1);
        if (!fptr) return 0;
        lp = lpDelete(lp, fptr, &fptr);  // 删除 field，fptr 指向 value
        lp = lpDelete(lp, fptr, nullptr);
        o->ptr = lp;
        return 1;
    }
    return dictDelete((dict*)o->ptr, field) == DICT_OK;
}

static robj* hashTypeLookupWriteOrCreate(client* c, robj* key) {
    robj* o = lookupKeyWrite(c->db, key);
    if (checkType(c, o, OBJ_HASH)) return nullptr;
    if (!o) {
        o = createHashObject();
        dbAdd(c->db, key, o);
    }
    return o;
}

/* ------------------------- 命令 ------------------------- */

// HSET key field value [field value ...]（HMSET 是旧名，回复 OK）
void hsetCommand(client* c) {
    if ((c->argc % 2) == 1) {
        addReplyErrorArity(c);
        return;
    }
    robj* o = hashTypeLookupWriteOrCreate(c, c->argv[1]);
    if (!o) return;
    hashTypeTryConversion(o, c->argv, 2, c->argc - 1);
    int created = 0;
    for (int i = 2; i < c->argc; i += 2)
        created += !hashTypeSet(o, (sds)c->argv[i]->ptr, (sds)c->argv[i + 1]->ptr);
    sds cmdname = (sds)c->argv[0]->ptr;
    if (!strcasecmp(cmdname, "hmset")) addReply(c, shared.ok);
    else addReplyLongLong(c, created);
    signalModifiedKey(c, c->db, c->argv[1]);
    server.dirty += (c->argc - 2) / 2;
}

void hsetnxCommand(client* c) {
    robj* o = hashTypeLookupWriteOrCreate(c, c->argv[1]);
    if (!o) return;
    if (hashTypeExists(o, (sds)c->argv[2]->ptr)) {
        addReply(c, shared.czero);
        return;
    }
    hashTypeTryConversion(o, c->argv, 2, 3);
    hashTypeSet(o, (sds)c->argv[2]->ptr, (sds)c->argv[3]->ptr);
    addReply(c, shared.cone);
    signalModifiedKey(c, c->db, c->argv[1]);
    server.dirty++;
}

void hgetCommand(client* c) {
    robj* o = lookupKeyReadOrReply(c, c->argv[1], shared.null_bulk);
    if (!o || checkType(c, o, OBJ_HASH)) return;
    addHashFieldToReply(c, o, (sds)c->argv[2]->ptr);
}

void hmgetCommand(client* c) {
    // 键不存在时每个 field 都回复 nil，所以这里不用 OrReply 版本
    robj* o = lookupKeyRead(c->db, c->argv[1]);
    if (checkType(c, o, OBJ_HASH)) return;
    addReplyArrayLen(c, c->argc - 2);
    for (int i = 2; i < c->argc; i++) addHashFieldToReply(c, o, (sds)c->argv[i]->ptr);
}

void hdelCommand(client* c) {
    robj* o = lookupKeyWriteOrReply(c, c->argv[1], shared.czero);
    if (!o || checkType(c, o, OBJ_HASH)) return;
    int deleted = 0;
    bool keyremoved = false;
    for (int j = 2; j < c->argc; j++) {
        if (hashTypeDelete(o, (sds)c->argv[j]->ptr)) {
            deleted++;
            if (hashTypeLength(o) == 0) {
                dbDelete(c->db, c->argv[1]);
                keyremoved = true;
                break;
            }
        }
    }
    if (deleted) {
        signalModifiedKey(c, c->db, c->argv[1]);
        server.dirty += deleted;
    }
    (void)keyremoved;
    addReplyLongLong(c, deleted);
}

void hlenCommand(client* c) {
    robj* o = lookupKeyReadOrReply(c, c->argv[1], shared.czero);
    if (!o || checkType(c, o, OBJ_HASH)) return;
    addReplyLongLong(c, (long long)hashTypeLength(o));
}

void hstrlenCommand(client* c) {
    robj* o = lookupKeyReadOrReply(c, c->argv[1], shared.czero);
    if (!o || checkType(c, o, OBJ_HASH)) return;
    sds v = hashTypeGetValue(o, (sds)c->argv[2]->ptr);
    addReplyLongLong(c, v ? (long long)sdslen(v) : 0);
    sdsfree(v);
}

void hexistsCommand(client* c) {
    robj* o = lookupKeyReadOrReply(c, c->argv[1], shared.czero);
    if (!o || checkType(c, o, OBJ_HASH)) return;
    addReply(c, hashTypeExists(o, (sds)c->argv[2]->ptr) ? shared.cone : shared.czero);
}

#define OBJ_HASH_KEY 1
#define OBJ_HASH_VALUE 2

static void genericHgetallCommand(client* c, int flags) {
    robj* o = lookupKeyReadOrReply(c, c->argv[1], shared.emptyarray);
    if (!o || checkType(c, o, OBJ_HASH)) return;
    long per = ((flags & OBJ_HASH_KEY) ? 1 : 0) + ((flags & OBJ_HASH_VALUE) ? 1 : 0);
    addReplyArrayLen(c, (long)hashTypeLength(o) * per);
    if (o->encoding == OBJ_ENCODING_LISTPACK) {
        unsigned char* lp = (unsigned char*)o->ptr;
        unsigned char* p = lpFirst(lp);
        while (p) {
            if (flags & OBJ_HASH_KEY) addReplyLpValue(c, p);
            p = lpNext(lp, p);
            if (flags & OBJ_HASH_VALUE) addReplyLpValue(c, p);
            p = lpNext(lp, p);
        }
    } else {
        dictIterator* di = dictGetIterator((dict*)o->ptr);
        dictEntry* de;
        while ((de = dictNext(di))) {
            if (flags & OBJ_HASH_KEY) addReplyBulkCBuffer(c, dictGetKey(de), sdslen((sds)dictGetKey(de)));
            if (flags & OBJ_HASH_VALUE) addReplyBulkCBuffer(c, dictGetVal(de), sdslen((sds)dictGetVal(de)));
        }
        dictReleaseIterator(di);
    }
}

void hgetallCommand(client* c) { genericHgetallCommand(c, OBJ_HASH_KEY | OBJ_HASH_VALUE); }
void hkeysCommand(client* c) { genericHgetallCommand(c, OBJ_HASH_KEY); }
void hvalsCommand(client* c) { genericHgetallCommand(c, OBJ_HASH_VALUE); }

void hincrbyCommand(client* c) {
    long long incr, value = 0;
    if (getLongLongFromObjectOrReply(c, c->argv[3], &incr, nullptr) != C_OK) return;
    robj* o = hashTypeLookupWriteOrCreate(c, c->argv[1]);
    if (!o) return;
    sds cur = hashTypeGetValue(o, (sds)c->argv[2]->ptr);
    if (cur) {
        bool ok = string2ll(cur, sdslen(cur), &value);
        sdsfree(cur);
        if (!ok) {
            addReplyError(c, "hash value is not an integer");
            return;
        }
    }
    if ((incr < 0 && value < 0 && incr < (LLONG_MIN - value)) ||
        (incr > 0 && value > 0 && incr > (LLONG_MAX - value))) {
        addReplyError(c, "increment or decrement would overflow");
        return;
    }
    value += incr;
    sds newv = sdsfromlonglong(value);
    hashTypeTryConversion(o, c->argv, 2, 2);
    hashTypeSet(o, (sds)c->argv[2]->ptr, newv);
    sdsfree(newv);
    addReplyLongLong(c, value);
    signalModifiedKey(c, c->db, c->argv[1]);
    server.dirty++;
}

void hincrbyfloatCommand(client* c) {
    double incr, value = 0;
    if (getDoubleFromObjectOrReply(c, c->argv[3], &incr, nullptr) != C_OK) return;
    if (std::isnan(incr) || std::isinf(incr)) {
        addReplyError(c, "value is NaN or Infinity");
        return;
    }
    robj* o = hashTypeLookupWriteOrCreate(c, c->argv[1]);
    if (!o) return;
    sds cur = hashTypeGetValue(o, (sds)c->argv[2]->ptr);
    if (cur) {
        bool ok = string2d(cur, sdslen(cur), &value);
        sdsfree(cur);
        if (!ok) {
            addReplyError(c, "hash value is not a float");
            return;
        }
    }
    value += incr;
    if (std::isnan(value) || std::isinf(value)) {
        addReplyError(c, "increment would produce NaN or Infinity");
        return;
    }
    // 与 INCRBYFLOAT 使用相同的格式化（%.17Lg 并去掉多余的 0）
    robj* newobj = createStringObjectFromLongDouble(value);
    sds newv = (sds)newobj->ptr;
    hashTypeTryConversion(o, c->argv, 2, 2);
    hashTypeSet(o, (sds)c->argv[2]->ptr, newv);
    addReplyBulk(c, newobj);
    signalModifiedKey(c, c->db, c->argv[1]);
    server.dirty++;
    // 与 INCRBYFLOAT 相同：传播为 HSET key field <结果>，避免重放时的浮点误差
    robj* hset = createStringObject("HSET", 4);
    rewriteClientCommandVector(c, 4, hset, c->argv[1], c->argv[2], newobj);
    decrRefCount(hset);
    decrRefCount(newobj);
}

}  // namespace mredis
