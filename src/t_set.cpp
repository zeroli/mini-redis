// t_set：集合类型（对应 Redis t_set.c）
//
// 三种编码：
//   * OBJ_ENCODING_INTSET    所有元素都是整数，且个数 ≤ set-max-intset-entries(512)：有序整数数组，二分查找；
//   * OBJ_ENCODING_LISTPACK  元素少且短（≤128 个、每个 ≤64 字节）：无序紧凑数组，线性查找（Redis 7.2 新增）；
//   * OBJ_ENCODING_HT        dict(sds → NULL)。
// 升级路径：intset → listpack → hashtable，或 intset → hashtable（整数太多时）。
#include <algorithm>
#include <cstring>
#include <random>
#include <vector>

#include "server.h"

namespace mredis {

static std::mt19937_64& setRng() {
    static std::mt19937_64 rng(std::random_device{}());
    return rng;
}

/* ------------------------- 创建与编码转换 ------------------------- */

static bool sdsIsInt(sds s, long long* v) { return string2ll(s, sdslen(s), v) != 0; }

// 根据第一个元素和预计大小选择最紧凑的初始编码
robj* setTypeCreate(sds value, size_t size_hint) {
    long long v;
    if (sdsIsInt(value, &v) && size_hint <= (size_t)server.set_max_intset_entries) return createIntsetObject();
    if (size_hint <= (size_t)server.set_max_listpack_entries) return createSetListpackObject();
    robj* o = createSetObject();
    dictExpand((dict*)o->ptr, (unsigned long)size_hint);
    return o;
}

unsigned long setTypeSize(const robj* o) {
    switch (o->encoding) {
    case OBJ_ENCODING_INTSET: return intsetLen((const intset*)o->ptr);
    case OBJ_ENCODING_LISTPACK: return lpLength((unsigned char*)o->ptr);
    default: return dictSize((const dict*)o->ptr);
    }
}

/* ------------------------- 迭代器：屏蔽三种编码的差异 ------------------------- */

struct setTypeIterator {
    robj* subject;
    int encoding;
    uint32_t ii = 0;              // intset 下标
    unsigned char* lpi = nullptr;  // listpack 当前位置
    dictIterator* di = nullptr;
};

static void setTypeInitIterator(setTypeIterator* si, robj* o) {
    si->subject = o;
    si->encoding = o->encoding;
    si->ii = 0;
    si->lpi = nullptr;
    si->di = nullptr;
    if (o->encoding == OBJ_ENCODING_HT) si->di = dictGetIterator((dict*)o->ptr);
    else if (o->encoding == OBJ_ENCODING_LISTPACK) si->lpi = lpFirst((unsigned char*)o->ptr);
}

static void setTypeReleaseIterator(setTypeIterator* si) {
    if (si->di) dictReleaseIterator(si->di);
}

// 返回下一个元素的 sds 副本（调用者释放），结束返回 nullptr
static sds setTypeNextObject(setTypeIterator* si) {
    switch (si->encoding) {
    case OBJ_ENCODING_INTSET: {
        int64_t v;
        if (!intsetGet((intset*)si->subject->ptr, si->ii++, &v)) return nullptr;
        return sdsfromlonglong(v);
    }
    case OBJ_ENCODING_LISTPACK: {
        if (!si->lpi) return nullptr;
        unsigned int len;
        long long v;
        unsigned char* s = lpGetValue(si->lpi, &len, &v);
        si->lpi = lpNext((unsigned char*)si->subject->ptr, si->lpi);
        return s ? sdsnewlen(s, len) : sdsfromlonglong(v);
    }
    default: {
        dictEntry* de = dictNext(si->di);
        return de ? sdsdup((sds)dictGetKey(de)) : nullptr;
    }
    }
}

// 把集合转换为 listpack 或 hashtable
static void setTypeConvert(robj* o, int enc) {
    if (o->encoding == enc) return;
    setTypeIterator si;
    setTypeInitIterator(&si, o);
    sds ele;
    if (enc == OBJ_ENCODING_HT) {
        dict* d = dictCreate(&setDictType);
        dictExpand(d, setTypeSize(o));
        while ((ele = setTypeNextObject(&si))) dictAdd(d, ele, nullptr);
        setTypeReleaseIterator(&si);
        if (o->encoding == OBJ_ENCODING_INTSET) intsetFree((intset*)o->ptr);
        else lpFree((unsigned char*)o->ptr);
        o->ptr = d;
    } else {  // intset → listpack
        unsigned char* lp = lpNew(0);
        while ((ele = setTypeNextObject(&si))) {
            lp = lpAppend(lp, (unsigned char*)ele, (uint32_t)sdslen(ele));
            sdsfree(ele);
        }
        setTypeReleaseIterator(&si);
        intsetFree((intset*)o->ptr);
        o->ptr = lp;
    }
    o->encoding = enc;
}

/* ------------------------- 增删查 ------------------------- */

static unsigned char* lpSetFind(unsigned char* lp, sds value) {
    unsigned char* p = lpFirst(lp);
    return p ? lpFind(lp, p, (unsigned char*)value, (uint32_t)sdslen(value), 0) : nullptr;
}

// 添加成功返回 1，已存在返回 0
int setTypeAdd(robj* o, sds value) {
    long long llval;
    if (o->encoding == OBJ_ENCODING_HT) {
        dict* d = (dict*)o->ptr;
        if (dictFind(d, value)) return 0;
        dictAdd(d, sdsdup(value), nullptr);
        return 1;
    }
    if (o->encoding == OBJ_ENCODING_INTSET) {
        if (sdsIsInt(value, &llval)) {
            uint8_t success = 0;
            o->ptr = intsetAdd((intset*)o->ptr, llval, &success);
            if (success && intsetLen((intset*)o->ptr) > (uint32_t)server.set_max_intset_entries)
                setTypeConvert(o, OBJ_ENCODING_HT);  // 整数太多：直接升级为 hashtable
            return success;
        }
        // 出现非整数元素：根据大小选择 listpack 或 hashtable
        if (intsetLen((intset*)o->ptr) + 1 <= (uint32_t)server.set_max_listpack_entries &&
            (long long)sdslen(value) <= server.set_max_listpack_value)
            setTypeConvert(o, OBJ_ENCODING_LISTPACK);
        else
            setTypeConvert(o, OBJ_ENCODING_HT);
        return setTypeAdd(o, value);
    }
    // listpack
    unsigned char* lp = (unsigned char*)o->ptr;
    if (lpSetFind(lp, value)) return 0;
    if (lpLength(lp) < (unsigned long)server.set_max_listpack_entries &&
        (long long)sdslen(value) <= server.set_max_listpack_value) {
        o->ptr = lpAppend(lp, (unsigned char*)value, (uint32_t)sdslen(value));
    } else {
        setTypeConvert(o, OBJ_ENCODING_HT);
        dictAdd((dict*)o->ptr, sdsdup(value), nullptr);
    }
    return 1;
}

int setTypeRemove(robj* o, sds value) {
    long long llval;
    switch (o->encoding) {
    case OBJ_ENCODING_HT: return dictDelete((dict*)o->ptr, value) == DICT_OK;
    case OBJ_ENCODING_INTSET: {
        if (!sdsIsInt(value, &llval)) return 0;
        int success = 0;
        o->ptr = intsetRemove((intset*)o->ptr, llval, &success);
        return success;
    }
    default: {
        unsigned char* lp = (unsigned char*)o->ptr;
        unsigned char* p = lpSetFind(lp, value);
        if (!p) return 0;
        o->ptr = lpDelete(lp, p, nullptr);
        return 1;
    }
    }
}

int setTypeIsMember(robj* o, sds value) {
    long long llval;
    switch (o->encoding) {
    case OBJ_ENCODING_HT: return dictFind((dict*)o->ptr, value) != nullptr;
    case OBJ_ENCODING_INTSET: return sdsIsInt(value, &llval) && intsetFind((intset*)o->ptr, llval);
    default: return lpSetFind((unsigned char*)o->ptr, value) != nullptr;
    }
}

// 随机取一个元素（副本）
static sds setTypeRandomElement(robj* o) {
    switch (o->encoding) {
    case OBJ_ENCODING_INTSET: return sdsfromlonglong(intsetRandom((intset*)o->ptr));
    case OBJ_ENCODING_LISTPACK: {
        unsigned char* lp = (unsigned char*)o->ptr;
        unsigned char* p = lpSeek(lp, (long)(setRng()() % lpLength(lp)));
        unsigned int len;
        long long v;
        unsigned char* s = lpGetValue(p, &len, &v);
        return s ? sdsnewlen(s, len) : sdsfromlonglong(v);
    }
    default: return sdsdup((sds)dictGetKey(dictGetRandomKey((dict*)o->ptr)));
    }
}

static void addReplySetMembers(client* c, robj* o) {
    addReplyArrayLen(c, (long)setTypeSize(o));
    setTypeIterator si;
    setTypeInitIterator(&si, o);
    sds ele;
    while ((ele = setTypeNextObject(&si))) addReplyBulkSds(c, ele);
    setTypeReleaseIterator(&si);
}

/* ------------------------- 单集合命令 ------------------------- */

void saddCommand(client* c) {
    robj* set = lookupKeyWrite(c->db, c->argv[1]);
    if (checkType(c, set, OBJ_SET)) return;
    if (!set) {
        set = setTypeCreate((sds)c->argv[2]->ptr, (size_t)(c->argc - 2));
        dbAdd(c->db, c->argv[1], set);
    }
    int added = 0;
    for (int j = 2; j < c->argc; j++) added += setTypeAdd(set, (sds)c->argv[j]->ptr);
    if (added) {
        signalModifiedKey(c, c->db, c->argv[1]);
        server.dirty += added;
    }
    addReplyLongLong(c, added);
}

void sremCommand(client* c) {
    robj* set = lookupKeyWriteOrReply(c, c->argv[1], shared.czero);
    if (!set || checkType(c, set, OBJ_SET)) return;
    int deleted = 0;
    for (int j = 2; j < c->argc; j++) {
        if (setTypeRemove(set, (sds)c->argv[j]->ptr)) {
            deleted++;
            if (setTypeSize(set) == 0) {
                dbDelete(c->db, c->argv[1]);
                break;
            }
        }
    }
    if (deleted) {
        signalModifiedKey(c, c->db, c->argv[1]);
        server.dirty += deleted;
    }
    addReplyLongLong(c, deleted);
}

void sismemberCommand(client* c) {
    robj* set = lookupKeyReadOrReply(c, c->argv[1], shared.czero);
    if (!set || checkType(c, set, OBJ_SET)) return;
    addReply(c, setTypeIsMember(set, (sds)c->argv[2]->ptr) ? shared.cone : shared.czero);
}

void smismemberCommand(client* c) {
    robj* set = lookupKeyRead(c->db, c->argv[1]);
    if (checkType(c, set, OBJ_SET)) return;
    addReplyArrayLen(c, c->argc - 2);
    for (int j = 2; j < c->argc; j++)
        addReply(c, set && setTypeIsMember(set, (sds)c->argv[j]->ptr) ? shared.cone : shared.czero);
}

void scardCommand(client* c) {
    robj* set = lookupKeyReadOrReply(c, c->argv[1], shared.czero);
    if (!set || checkType(c, set, OBJ_SET)) return;
    addReplyLongLong(c, (long long)setTypeSize(set));
}

void smembersCommand(client* c) {
    robj* set = lookupKeyReadOrReply(c, c->argv[1], shared.emptyarray);
    if (!set || checkType(c, set, OBJ_SET)) return;
    addReplySetMembers(c, set);
}

void smoveCommand(client* c) {
    robj* src = lookupKeyWrite(c->db, c->argv[1]);
    robj* dst = lookupKeyWrite(c->db, c->argv[2]);
    sds ele = (sds)c->argv[3]->ptr;
    if (!src) {
        addReply(c, shared.czero);
        return;
    }
    if (checkType(c, src, OBJ_SET) || checkType(c, dst, OBJ_SET)) return;
    if (src == dst) {
        addReply(c, setTypeIsMember(src, ele) ? shared.cone : shared.czero);
        return;
    }
    if (!setTypeRemove(src, ele)) {
        addReply(c, shared.czero);
        return;
    }
    if (setTypeSize(src) == 0) dbDelete(c->db, c->argv[1]);
    if (!dst) {
        dst = setTypeCreate(ele, 1);
        dbAdd(c->db, c->argv[2], dst);
    }
    setTypeAdd(dst, ele);
    signalModifiedKey(c, c->db, c->argv[1]);
    signalModifiedKey(c, c->db, c->argv[2]);
    server.dirty++;
    addReply(c, shared.cone);
}

// SPOP key [count]
void spopCommand(client* c) {
    if (c->argc > 3) {
        addReplyErrorArity(c);
        return;
    }
    long count = 1;
    bool hascount = c->argc == 3;
    if (hascount && getPositiveLongFromObjectOrReply(c, c->argv[2], &count, "value is out of range, must be positive") != C_OK)
        return;
    robj* set = lookupKeyWriteOrReply(c, c->argv[1], hascount ? shared.emptyarray : shared.null_bulk);
    if (!set || checkType(c, set, OBJ_SET)) return;
    long size = (long)setTypeSize(set);
    if (count > size) count = size;
    if (hascount) addReplyArrayLen(c, count);
    // 随机结果不能直接重放：传播时把 SPOP 改写为确定性的 SREM key m1 m2 ...
    robj** propargv = new robj*[count + 2];
    propargv[0] = createStringObject("SREM", 4);
    propargv[1] = c->argv[1];
    incrRefCount(c->argv[1]);
    for (long i = 0; i < count; i++) {
        sds ele = setTypeRandomElement(set);
        setTypeRemove(set, ele);
        propargv[i + 2] = createStringObject(ele, sdslen(ele));
        addReplyBulkSds(c, ele);
    }
    if (count) replaceClientCommandVector(c, (int)count + 2, propargv);
    else {
        for (int j = 0; j < 2; j++) decrRefCount(propargv[j]);
        delete[] propargv;
    }
    if (setTypeSize(set) == 0) dbDelete(c->db, c->argv[1]);
    if (count) {
        signalModifiedKey(c, c->db, c->argv[1]);
        server.dirty += count;
    }
}

// SRANDMEMBER key [count]：count>0 返回不重复元素，count<0 允许重复
void srandmemberCommand(client* c) {
    if (c->argc > 3) {
        addReplyErrorArity(c);
        return;
    }
    long count = 0;
    bool hascount = c->argc == 3;
    if (hascount && getLongFromObjectOrReply(c, c->argv[2], &count, nullptr) != C_OK) return;
    robj* set = lookupKeyReadOrReply(c, c->argv[1], hascount ? shared.emptyarray : shared.null_bulk);
    if (!set || checkType(c, set, OBJ_SET)) return;
    if (!hascount) {
        addReplyBulkSds(c, setTypeRandomElement(set));
        return;
    }
    if (count < 0) {
        addReplyArrayLen(c, -count);
        for (long i = 0; i < -count; i++) addReplyBulkSds(c, setTypeRandomElement(set));
        return;
    }
    if ((unsigned long)count >= setTypeSize(set)) {
        addReplySetMembers(c, set);
        return;
    }
    // 取出全部元素后部分洗牌（Fisher-Yates 的前 count 步）
    std::vector<sds> all;
    setTypeIterator si;
    setTypeInitIterator(&si, set);
    sds ele;
    while ((ele = setTypeNextObject(&si))) all.push_back(ele);
    setTypeReleaseIterator(&si);
    for (long i = 0; i < count; i++) {
        size_t j = i + (size_t)(setRng()() % (all.size() - i));
        std::swap(all[i], all[j]);
    }
    addReplyArrayLen(c, count);
    for (size_t i = 0; i < all.size(); i++) {
        if ((long)i < count) addReplyBulkSds(c, all[i]);
        else sdsfree(all[i]);
    }
}

/* ------------------------- 集合运算 ------------------------- */

// 将运算结果回复给客户端，或者存入 dstkey（结果为空时删除 dstkey）
static void replyOrStoreSet(client* c, robj* dstset, robj* dstkey) {
    if (!dstkey) {
        addReplySetMembers(c, dstset);
    } else {
        unsigned long size = setTypeSize(dstset);
        if (size > 0) {
            setKey(c, c->db, dstkey, dstset, 0);
        } else if (dbDelete(c->db, dstkey)) {
            signalModifiedKey(c, c->db, dstkey);
        }
        server.dirty++;
        addReplyLongLong(c, (long long)size);
    }
    decrRefCount(dstset);
}

// 交集：按基数从小到大排序，遍历最小的集合，逐个检查是否属于其余所有集合 —— O(N*M)，N 为最小集合大小
static void sinterGenericCommand(client* c, robj** setkeys, int setnum, robj* dstkey) {
    std::vector<robj*> sets;
    for (int j = 0; j < setnum; j++) {
        robj* s = dstkey ? lookupKeyWrite(c->db, setkeys[j]) : lookupKeyRead(c->db, setkeys[j]);
        if (checkType(c, s, OBJ_SET)) return;
        if (!s) {
            // 任一集合不存在，交集必为空
            replyOrStoreSet(c, createIntsetObject(), dstkey);
            return;
        }
        sets.push_back(s);
    }
    std::sort(sets.begin(), sets.end(), [](robj* a, robj* b) { return setTypeSize(a) < setTypeSize(b); });
    robj* dstset = createIntsetObject();
    setTypeIterator si;
    setTypeInitIterator(&si, sets[0]);
    sds ele;
    while ((ele = setTypeNextObject(&si))) {
        bool inall = true;
        for (size_t j = 1; j < sets.size() && inall; j++) inall = setTypeIsMember(sets[j], ele);
        if (inall) setTypeAdd(dstset, ele);
        sdsfree(ele);
    }
    setTypeReleaseIterator(&si);
    replyOrStoreSet(c, dstset, dstkey);
}

#define SET_OP_UNION 0
#define SET_OP_DIFF 1

static void sunionDiffGenericCommand(client* c, robj** setkeys, int setnum, robj* dstkey, int op) {
    std::vector<robj*> sets(setnum, nullptr);
    for (int j = 0; j < setnum; j++) {
        robj* s = dstkey ? lookupKeyWrite(c->db, setkeys[j]) : lookupKeyRead(c->db, setkeys[j]);
        if (checkType(c, s, OBJ_SET)) return;
        sets[j] = s;
    }
    robj* dstset = createIntsetObject();
    for (int j = 0; j < setnum; j++) {
        if (!sets[j]) continue;
        if (op == SET_OP_DIFF && j > 0 && setTypeSize(dstset) == 0) break;  // 已经为空，不必继续减
        setTypeIterator si;
        setTypeInitIterator(&si, sets[j]);
        sds ele;
        while ((ele = setTypeNextObject(&si))) {
            if (op == SET_OP_UNION || j == 0) setTypeAdd(dstset, ele);
            else setTypeRemove(dstset, ele);
            sdsfree(ele);
        }
        setTypeReleaseIterator(&si);
    }
    replyOrStoreSet(c, dstset, dstkey);
}

void sinterCommand(client* c) { sinterGenericCommand(c, c->argv + 1, c->argc - 1, nullptr); }
void sinterstoreCommand(client* c) { sinterGenericCommand(c, c->argv + 2, c->argc - 2, c->argv[1]); }
void sunionCommand(client* c) { sunionDiffGenericCommand(c, c->argv + 1, c->argc - 1, nullptr, SET_OP_UNION); }
void sunionstoreCommand(client* c) {
    sunionDiffGenericCommand(c, c->argv + 2, c->argc - 2, c->argv[1], SET_OP_UNION);
}
void sdiffCommand(client* c) { sunionDiffGenericCommand(c, c->argv + 1, c->argc - 1, nullptr, SET_OP_DIFF); }
void sdiffstoreCommand(client* c) { sunionDiffGenericCommand(c, c->argv + 2, c->argc - 2, c->argv[1], SET_OP_DIFF); }

}  // namespace mredis
