// db：键空间操作与通用键命令（对应 Redis db.c）
#include <cstring>

#include "server.h"

namespace mredis {

/* ------------------------- 键空间底层操作 ------------------------- */

static inline sds keySds(robj* key) { return (sds)key->ptr; }  // 命令参数总是 sds 编码

// 查找键。读写都会更新对象的 LRU 时钟，这是近似 LRU 淘汰的数据来源（第 20 步）
robj* lookupKey(redisDb* db, robj* key, int flags) {
    // 惰性删除：任何访问之前先检查是否已过期
    if (expireIfNeeded(db, key)) return nullptr;
    dictEntry* de = dictFind(db->dict, key->ptr);
    if (!de) return nullptr;
    robj* val = (robj*)dictGetVal(de);
    if (!(flags & LOOKUP_NOTOUCH)) updateKeyAccess(val);
    return val;
}

robj* lookupKeyRead(redisDb* db, robj* key) {
    robj* val = lookupKey(db, key, LOOKUP_NONE);
    if (val) server.stat_keyspace_hits++;
    else server.stat_keyspace_misses++;
    return val;
}

robj* lookupKeyWrite(redisDb* db, robj* key) { return lookupKey(db, key, LOOKUP_WRITE); }

robj* lookupKeyReadOrReply(client* c, robj* key, robj* reply) {
    robj* o = lookupKeyRead(c->db, key);
    if (!o) addReply(c, reply);
    return o;
}

robj* lookupKeyWriteOrReply(client* c, robj* key, robj* reply) {
    robj* o = lookupKeyWrite(c->db, key);
    if (!o) addReply(c, reply);
    return o;
}

// 调用者保证 key 不存在；val 的引用计数由数据库接管
void dbAdd(redisDb* db, robj* key, robj* val) {
    sds copy = sdsdup(keySds(key));
    int retval = dictAdd(db->dict, copy, val);
    if (retval != DICT_OK) {
        sdsfree(copy);
        serverLog(LL_WARNING, "dbAdd: key already exists");
    }
}

void dbOverwrite(redisDb* db, robj* key, robj* val) {
    dictEntry* de = dictFind(db->dict, key->ptr);
    robj* old = (robj*)dictGetVal(de);
    dictSetVal(db->dict, de, val);
    decrRefCount(old);
}

// 高层 SET：存在则覆盖否则新增；默认清除 TTL（SET 的语义），KEEPTTL 时保留
void setKey(client* c, redisDb* db, robj* key, robj* val, int flags) {
    if (lookupKeyWrite(db, key) == nullptr) dbAdd(db, key, val);
    else dbOverwrite(db, key, val);
    incrRefCount(val);
    if (!(flags & SETKEY_KEEPTTL)) removeExpire(db, key);
    signalModifiedKey(c, db, key);
}

int dbExists(redisDb* db, robj* key) { return dictFind(db->dict, key->ptr) != nullptr; }

// 过期表的 key 与键空间共享同一个 sds，因此必须先删过期表再删键空间
int dbDelete(redisDb* db, robj* key) {
    if (dictSize(db->expires) > 0) dictDelete(db->expires, key->ptr);
    return dictDelete(db->dict, key->ptr) == DICT_OK;
}

robj* dbRandomKey(redisDb* db) {
    int maxtries = 100;
    while (true) {
        dictEntry* de = dictGetRandomKey(db->dict);
        if (!de) return nullptr;
        sds key = (sds)dictGetKey(de);
        robj* keyobj = createStringObject(key, sdslen(key));
        // 抽到已过期的键就删除后重抽；全部都带 TTL 时限制尝试次数，避免死循环
        if (dictSize(db->expires) && maxtries-- > 0 && expireIfNeeded(db, keyobj)) {
            decrRefCount(keyobj);
            continue;
        }
        return keyobj;
    }
}

// APPEND/SETRANGE 需要原地修改字符串：若被共享或不是 raw 编码，先复制一个独占的 raw 对象
robj* dbUnshareStringValue(redisDb* db, robj* key, robj* o) {
    if (o->refcount != 1 || o->encoding != OBJ_ENCODING_RAW) {
        robj* decoded = getDecodedObject(o);
        o = createRawStringObject((char*)decoded->ptr, sdslen((sds)decoded->ptr));
        decrRefCount(decoded);
        dbOverwrite(db, key, o);
    }
    return o;
}

long long emptyData(int dbnum) {
    long long removed = 0;
    for (int j = 0; j < server.dbnum; j++) {
        if (dbnum != -1 && dbnum != j) continue;
        removed += dictSize(server.db[j].dict);
        dictEmpty(server.db[j].dict);
        dictEmpty(server.db[j].expires);
        server.db[j].avg_ttl = 0;
        server.db[j].expires_cursor = 0;
    }
    return removed;
}

long long dbTotalServerKeyCount() {
    long long total = 0;
    for (int j = 0; j < server.dbnum; j++) total += dictSize(server.db[j].dict);
    return total;
}

int selectDb(client* c, int id) {
    if (id < 0 || id >= server.dbnum) return C_ERR;
    c->db = &server.db[id];
    return C_OK;
}

// 键被修改的通知点：使 WATCH 该键的事务失效（Redis 中这里还会使客户端缓存失效）
void signalModifiedKey(client* c, redisDb* db, robj* key) {
    (void)c;
    touchWatchedKey(db, key);
}

// FLUSHDB/FLUSHALL：dbid 为 -1 表示所有库
void signalFlushedDb(int dbid) {
    for (int j = 0; j < server.dbnum; j++)
        if (dbid == -1 || dbid == j) touchAllWatchedKeysInDb(&server.db[j]);
}

int checkType(client* c, robj* o, int type) {
    if (o && o->type != type) {
        addReply(c, shared.wrongtypeerr);
        return 1;
    }
    return 0;
}

/* ------------------------- 过期表基础操作 ------------------------- */

void setExpire(client* c, redisDb* db, robj* key, long long when) {
    (void)c;
    dictEntry* kde = dictFind(db->dict, key->ptr);
    if (!kde) return;
    // 复用键空间中的 sds 作为过期表的 key，节省内存
    dictEntry* de = dictAddOrFind(db->expires, dictGetKey(kde));
    dictSetSignedIntegerVal(de, when);
}

long long getExpire(redisDb* db, robj* key) {
    if (dictSize(db->expires) == 0) return -1;
    dictEntry* de = dictFind(db->expires, key->ptr);
    return de ? dictGetSignedIntegerVal(de) : -1;
}

int removeExpire(redisDb* db, robj* key) { return dictDelete(db->expires, key->ptr) == DICT_OK; }

/* ------------------------- 参数解析辅助 ------------------------- */

int getLongLongFromObjectOrReply(client* c, robj* o, long long* target, const char* msg) {
    long long value;
    if (getLongLongFromObject(o, &value) != C_OK) {
        addReplyError(c, msg ? msg : "value is not an integer or out of range");
        return C_ERR;
    }
    *target = value;
    return C_OK;
}

int getLongFromObjectOrReply(client* c, robj* o, long* target, const char* msg) {
    long long value;
    if (getLongLongFromObjectOrReply(c, o, &value, msg) != C_OK) return C_ERR;
    if (value < LONG_MIN || value > LONG_MAX) {
        addReplyError(c, msg ? msg : "value is out of range");
        return C_ERR;
    }
    *target = (long)value;
    return C_OK;
}

int getPositiveLongFromObjectOrReply(client* c, robj* o, long* target, const char* msg) {
    if (getLongFromObjectOrReply(c, o, target, msg) != C_OK) return C_ERR;
    if (*target < 0) {
        addReplyError(c, msg ? msg : "value is out of range, must be positive");
        return C_ERR;
    }
    return C_OK;
}

int getDoubleFromObjectOrReply(client* c, robj* o, double* target, const char* msg) {
    double value;
    if (getDoubleFromObject(o, &value) != C_OK) {
        addReplyError(c, msg ? msg : "value is not a valid float");
        return C_ERR;
    }
    *target = value;
    return C_OK;
}

/* ------------------------- 通用键命令 ------------------------- */

void delCommand(client* c) {
    long long deleted = 0;
    for (int j = 1; j < c->argc; j++) {
        if (dbDelete(c->db, c->argv[j])) {
            signalModifiedKey(c, c->db, c->argv[j]);
            server.dirty++;
            deleted++;
        }
    }
    addReplyLongLong(c, deleted);
}

void existsCommand(client* c) {
    long long count = 0;
    for (int j = 1; j < c->argc; j++)
        if (lookupKeyRead(c->db, c->argv[j])) count++;
    addReplyLongLong(c, count);
}

void selectCommand(client* c) {
    long id;
    if (getLongFromObjectOrReply(c, c->argv[1], &id, "invalid DB index") != C_OK) return;
    if (selectDb(c, (int)id) == C_ERR) addReplyError(c, "DB index is out of range");
    else addReply(c, shared.ok);
}

void dbsizeCommand(client* c) { addReplyLongLong(c, (long long)dictSize(c->db->dict)); }

void flushdbCommand(client* c) {
    server.dirty += emptyData(c->db->id);
    signalFlushedDb(c->db->id);
    addReply(c, shared.ok);
}

void flushallCommand(client* c) {
    server.dirty += emptyData(-1);
    signalFlushedDb(-1);
    addReply(c, shared.ok);
}

void keysCommand(client* c) {
    sds pattern = (sds)c->argv[1]->ptr;
    int plen = (int)sdslen(pattern);
    bool allkeys = (pattern[0] == '*' && plen == 1);
    size_t lenpos = addReplyDeferredLen(c);
    long numkeys = 0;
    // 安全迭代器：遍历过程中第 11 步的惰性过期可能删除键
    dictIterator* di = dictGetSafeIterator(c->db->dict);
    dictEntry* de;
    while ((de = dictNext(di))) {
        sds key = (sds)dictGetKey(de);
        if (allkeys || stringmatchlen(pattern, plen, key, (int)sdslen(key), 0)) {
            robj* keyobj = createStringObject(key, sdslen(key));
            bool expired = keyIsExpired(c->db, keyobj);
            decrRefCount(keyobj);
            if (expired) continue;  // KEYS 只跳过过期键，不删除
            addReplyBulkCBuffer(c, key, sdslen(key));
            numkeys++;
        }
    }
    dictReleaseIterator(di);
    setDeferredArrayLen(c, lenpos, numkeys);
}

struct scanData {
    std::vector<sds>* keys;
};

static void scanCallback(void* privdata, const dictEntry* de) {
    auto* keys = (std::vector<sds>*)privdata;
    keys->push_back(sdsdup((sds)dictGetKey(de)));
}

// SCAN cursor [MATCH pattern] [COUNT count] [TYPE type]
void scanCommand(client* c) {
    unsigned long long cursor;
    sds cs = (sds)c->argv[1]->ptr;
    char* eptr;
    cursor = std::strtoull(cs, &eptr, 10);
    if (sdslen(cs) == 0 || *eptr != '\0') {
        addReplyError(c, "invalid cursor");
        return;
    }
    long count = 10;
    sds pat = nullptr;
    const char* typename_ = nullptr;
    for (int i = 2; i < c->argc; i += 2) {
        if (i + 1 >= c->argc) {
            addReply(c, shared.syntaxerr);
            return;
        }
        sds opt = (sds)c->argv[i]->ptr;
        if (!strcasecmp(opt, "count")) {
            if (getLongFromObjectOrReply(c, c->argv[i + 1], &count, nullptr) != C_OK) return;
            if (count < 1) {
                addReply(c, shared.syntaxerr);
                return;
            }
        } else if (!strcasecmp(opt, "match")) {
            pat = (sds)c->argv[i + 1]->ptr;
        } else if (!strcasecmp(opt, "type")) {
            typename_ = (sds)c->argv[i + 1]->ptr;
        } else {
            addReply(c, shared.syntaxerr);
            return;
        }
    }
    std::vector<sds> keys;
    long maxiterations = count * 10;  // 防止稀疏表上长时间空转
    do {
        cursor = dictScan(c->db->dict, (unsigned long)cursor, scanCallback, &keys);
    } while (cursor && maxiterations-- && (long)keys.size() < count);

    addReplyArrayLen(c, 2);
    addReplyBulkLongLong(c, (long long)cursor);
    size_t lenpos = addReplyDeferredLen(c);
    long n = 0;
    for (sds k : keys) {
        bool keep = true;
        if (pat && !stringmatchlen(pat, (int)sdslen(pat), k, (int)sdslen(k), 0)) keep = false;
        if (keep) {
            robj* kobj = createStringObject(k, sdslen(k));
            robj* o = lookupKeyRead(c->db, kobj);
            if (!o) keep = false;  // 已过期
            else if (typename_ && strcasecmp(typename_, strType(o->type))) keep = false;
            decrRefCount(kobj);
        }
        if (keep) {
            addReplyBulkCBuffer(c, k, sdslen(k));
            n++;
        }
        sdsfree(k);
    }
    setDeferredArrayLen(c, lenpos, n);
}

void typeCommand(client* c) {
    robj* o = lookupKey(c->db, c->argv[1], LOOKUP_NOTOUCH);
    addReplyStatus(c, o ? strType(o->type) : "none");
}

static void renameGenericCommand(client* c, int nx) {
    // 同名：Redis 6.2 起直接返回成功（NX 时返回 0）
    bool samekey = sdscmp((sds)c->argv[1]->ptr, (sds)c->argv[2]->ptr) == 0;
    robj* o = lookupKeyWriteOrReply(c, c->argv[1], shared.nokeyerr);
    if (!o) return;
    if (samekey) {
        addReply(c, nx ? shared.czero : shared.ok);
        return;
    }
    incrRefCount(o);
    long long expire = getExpire(c->db, c->argv[1]);
    if (lookupKeyWrite(c->db, c->argv[2]) != nullptr) {
        if (nx) {
            decrRefCount(o);
            addReply(c, shared.czero);
            return;
        }
        dbDelete(c->db, c->argv[2]);
    }
    dbAdd(c->db, c->argv[2], o);
    if (expire != -1) setExpire(c, c->db, c->argv[2], expire);
    dbDelete(c->db, c->argv[1]);
    signalModifiedKey(c, c->db, c->argv[1]);
    signalModifiedKey(c, c->db, c->argv[2]);
    server.dirty++;
    addReply(c, nx ? shared.cone : shared.ok);
}

void renameCommand(client* c) { renameGenericCommand(c, 0); }
void renamenxCommand(client* c) { renameGenericCommand(c, 1); }

void randomkeyCommand(client* c) {
    robj* key = dbRandomKey(c->db);
    if (!key) {
        addReplyNull(c);
        return;
    }
    addReplyBulk(c, key);
    decrRefCount(key);
}

// OBJECT ENCODING|REFCOUNT|IDLETIME|FREQ key
void objectCommand(client* c) {
    sds sub = (sds)c->argv[1]->ptr;
    if (c->argc == 2 && !strcasecmp(sub, "help")) {
        addReplyArrayLen(c, 4);
        addReplyBulkCString(c, "OBJECT ENCODING <key>");
        addReplyBulkCString(c, "OBJECT REFCOUNT <key>");
        addReplyBulkCString(c, "OBJECT IDLETIME <key>");
        addReplyBulkCString(c, "OBJECT FREQ <key>");
        return;
    }
    if (c->argc != 3) {
        addReplyErrorArity(c);
        return;
    }
    robj* o = lookupKey(c->db, c->argv[2], LOOKUP_NOTOUCH);
    if (!o) {
        addReplyNull(c);
        return;
    }
    if (!strcasecmp(sub, "encoding")) {
        addReplyBulkCString(c, strEncoding(o->encoding));
    } else if (!strcasecmp(sub, "refcount")) {
        addReplyLongLong(c, o->refcount);
    } else if (!strcasecmp(sub, "idletime")) {
        if (server.maxmemory_policy & MAXMEMORY_FLAG_LFU) {
            addReplyError(c, "An LFU maxmemory policy is selected, idle time not tracked.");
            return;
        }
        addReplyLongLong(c, (long long)(estimateObjectIdleTime(o) / 1000));
    } else if (!strcasecmp(sub, "freq")) {
        if (!(server.maxmemory_policy & MAXMEMORY_FLAG_LFU)) {
            addReplyError(c, "An LFU maxmemory policy is not selected, access frequency not tracked.");
            return;
        }
        // 读取前先按时间衰减，和 Redis 一致
        addReplyLongLong(c, LFUDecrAndReturn(o));
    } else {
        addReplyErrorFormat(c, "unknown subcommand '%s'", sub);
    }
}

}  // namespace mredis
