// rdb.cpp：RDB 快照的写入与加载
//
// Redis 通过 fork() 子进程在后台写快照（利用写时复制得到一致的内存视图）。
// Windows 没有 fork，因此本项目的 BGSAVE 退化为同步保存；文件格式与流程（写临时文件 → rename）保持一致。
#include "zmalloc.h"
#include "rdb.h"

#include <cerrno>
#include <cstring>

#include "crc64.h"
#include "version.h"

namespace mredis {

/* ------------------------- rio：带校验和的读写 ------------------------- */

size_t rioWrite(rio* r, const void* buf, size_t len) {
    r->cksum = crc64(r->cksum, (const unsigned char*)buf, len);
    r->processed_bytes += len;
    return std::fwrite(buf, 1, len, r->fp) == len ? 1 : 0;
}

size_t rioRead(rio* r, void* buf, size_t len) {
    if (std::fread(buf, 1, len, r->fp) != len) return 0;
    r->cksum = crc64(r->cksum, (const unsigned char*)buf, len);
    r->processed_bytes += len;
    return 1;
}

static int rdbSaveType(rio* r, unsigned char type) { return rioWrite(r, &type, 1) ? C_OK : C_ERR; }

static int rdbLoadType(rio* r) {
    unsigned char type;
    return rioRead(r, &type, 1) ? type : -1;
}

// 小端写入 8 字节整数（过期时间、校验和都用这种格式）
static int rdbSaveMillisecondTime(rio* r, long long t) {
    int64_t v = t;
    return rioWrite(r, &v, 8) ? C_OK : C_ERR;
}

/* ------------------------- 长度编码 ------------------------- */

// 00xxxxxx：6 位；01xxxxxx xxxxxxxx：14 位；0x80 + 4 字节大端；0x81 + 8 字节大端
int rdbSaveLen(rio* r, uint64_t len) {
    unsigned char buf[9];
    if (len < (1 << 6)) {
        buf[0] = (unsigned char)((len & 0xFF) | (RDB_6BITLEN << 6));
        return rioWrite(r, buf, 1) ? C_OK : C_ERR;
    }
    if (len < (1 << 14)) {
        buf[0] = (unsigned char)(((len >> 8) & 0xFF) | (RDB_14BITLEN << 6));
        buf[1] = (unsigned char)(len & 0xFF);
        return rioWrite(r, buf, 2) ? C_OK : C_ERR;
    }
    if (len <= UINT32_MAX) {
        buf[0] = RDB_32BITLEN;
        for (int i = 0; i < 4; i++) buf[1 + i] = (unsigned char)(len >> (24 - 8 * i));
        return rioWrite(r, buf, 5) ? C_OK : C_ERR;
    }
    buf[0] = RDB_64BITLEN;
    for (int i = 0; i < 8; i++) buf[1 + i] = (unsigned char)(len >> (56 - 8 * i));
    return rioWrite(r, buf, 9) ? C_OK : C_ERR;
}

// isencoded 非空时，若遇到 11xxxxxx 特殊编码则置 1，并返回编码类型（RDB_ENC_INT*）
uint64_t rdbLoadLen(rio* r, int* isencoded) {
    unsigned char buf[8];
    if (isencoded) *isencoded = 0;
    if (!rioRead(r, buf, 1)) return RDB_LENERR;
    int type = (buf[0] & 0xC0) >> 6;
    if (type == RDB_ENCVAL) {
        if (isencoded) *isencoded = 1;
        return buf[0] & 0x3F;
    }
    if (type == RDB_6BITLEN) return buf[0] & 0x3F;
    if (type == RDB_14BITLEN) {
        unsigned char b2;
        if (!rioRead(r, &b2, 1)) return RDB_LENERR;
        return ((uint64_t)(buf[0] & 0x3F) << 8) | b2;
    }
    int n = buf[0] == RDB_32BITLEN ? 4 : buf[0] == RDB_64BITLEN ? 8 : 0;
    if (!n || !rioRead(r, buf, n)) return RDB_LENERR;
    uint64_t len = 0;
    for (int i = 0; i < n; i++) len = (len << 8) | buf[i];
    return len;
}

/* ------------------------- 字符串 ------------------------- */

// 能放进 32 位的整数用特殊编码保存，省空间（"12345" 只需 3 字节而不是 6 字节）
static int rdbEncodeInteger(long long value, unsigned char* enc) {
    if (value >= INT8_MIN && value <= INT8_MAX) {
        enc[0] = (RDB_ENCVAL << 6) | RDB_ENC_INT8;
        enc[1] = value & 0xFF;
        return 2;
    }
    if (value >= INT16_MIN && value <= INT16_MAX) {
        enc[0] = (RDB_ENCVAL << 6) | RDB_ENC_INT16;
        enc[1] = value & 0xFF;
        enc[2] = (value >> 8) & 0xFF;
        return 3;
    }
    if (value >= INT32_MIN && value <= INT32_MAX) {
        enc[0] = (RDB_ENCVAL << 6) | RDB_ENC_INT32;
        for (int i = 0; i < 4; i++) enc[1 + i] = (value >> (8 * i)) & 0xFF;
        return 5;
    }
    return 0;
}

int rdbSaveRawString(rio* r, const unsigned char* s, size_t len) {
    if (len <= 11 && len > 0) {
        long long value;
        unsigned char enc[5];
        char buf[32];
        // 只有"往返一致"的字符串才能编码成整数（"007" 不行）
        if (string2ll((const char*)s, len, &value) && ll2string(buf, sizeof(buf), value) == (int)len) {
            int enclen = rdbEncodeInteger(value, enc);
            if (enclen > 0) return rioWrite(r, enc, enclen) ? C_OK : C_ERR;
        }
    }
    // Redis 在 rdbcompression 开启且长度 > 20 时会尝试 LZF 压缩，本项目省略
    if (rdbSaveLen(r, len) != C_OK) return C_ERR;
    if (len && !rioWrite(r, s, len)) return C_ERR;
    return C_OK;
}

static int rdbSaveStringObject(rio* r, robj* o) {
    if (o->encoding == OBJ_ENCODING_INT) {
        char buf[32];
        int len = ll2string(buf, sizeof(buf), (long long)(intptr_t)o->ptr);
        return rdbSaveRawString(r, (unsigned char*)buf, len);
    }
    return rdbSaveRawString(r, (unsigned char*)o->ptr, sdslen((sds)o->ptr));
}

sds rdbGenericLoadStringObject(rio* r) {
    int isencoded;
    uint64_t len = rdbLoadLen(r, &isencoded);
    if (len == RDB_LENERR) return nullptr;
    if (isencoded) {
        unsigned char buf[4];
        long long val;
        if (len == RDB_ENC_INT8) {
            if (!rioRead(r, buf, 1)) return nullptr;
            val = (signed char)buf[0];
        } else if (len == RDB_ENC_INT16) {
            if (!rioRead(r, buf, 2)) return nullptr;
            val = (int16_t)(buf[0] | (buf[1] << 8));
        } else if (len == RDB_ENC_INT32) {
            if (!rioRead(r, buf, 4)) return nullptr;
            val = (int32_t)((uint32_t)buf[0] | ((uint32_t)buf[1] << 8) | ((uint32_t)buf[2] << 16) |
                            ((uint32_t)buf[3] << 24));
        } else {
            return nullptr;  // LZF 等未支持
        }
        return sdsfromlonglong(val);
    }
    sds s = sdsnewlen(nullptr, len);
    if (len && !rioRead(r, s, len)) {
        sdsfree(s);
        return nullptr;
    }
    return s;
}

/* ------------------------- 对象 ------------------------- */

int rdbSaveObjectType(rio* r, robj* o) {
    switch (o->type) {
    case OBJ_STRING: return rdbSaveType(r, RDB_TYPE_STRING);
    case OBJ_LIST: return rdbSaveType(r, RDB_TYPE_LIST);
    case OBJ_SET:
        if (o->encoding == OBJ_ENCODING_INTSET) return rdbSaveType(r, RDB_TYPE_SET_INTSET);
        if (o->encoding == OBJ_ENCODING_LISTPACK) return rdbSaveType(r, RDB_TYPE_SET_LISTPACK);
        return rdbSaveType(r, RDB_TYPE_SET);
    case OBJ_HASH:
        return rdbSaveType(r, o->encoding == OBJ_ENCODING_LISTPACK ? RDB_TYPE_HASH_LISTPACK : RDB_TYPE_HASH);
    case OBJ_ZSET:
        return rdbSaveType(r, o->encoding == OBJ_ENCODING_LISTPACK ? RDB_TYPE_ZSET_LISTPACK : RDB_TYPE_ZSET_2);
    }
    return C_ERR;
}

static int saveLpEntry(rio* r, unsigned char* p) {
    unsigned int len;
    long long v;
    unsigned char* s = lpGetValue(p, &len, &v);
    if (s) return rdbSaveRawString(r, s, len);
    char buf[32];
    int l = ll2string(buf, sizeof(buf), v);
    return rdbSaveRawString(r, (unsigned char*)buf, l);
}

int rdbSaveObject(rio* r, robj* o) {
    switch (o->type) {
    case OBJ_STRING: return rdbSaveStringObject(r, o);
    case OBJ_LIST: {
        // Redis 7 保存的是 quicklist 的每个 listpack 节点（RDB_TYPE_LIST_QUICKLIST_2），这里用最简单的逐元素格式
        if (rdbSaveLen(r, listTypeLength(o)) != C_OK) return C_ERR;
        if (o->encoding == OBJ_ENCODING_LISTPACK) {
            unsigned char* lp = (unsigned char*)o->ptr;
            for (unsigned char* p = lpFirst(lp); p; p = lpNext(lp, p))
                if (saveLpEntry(r, p) != C_OK) return C_ERR;
        } else {
            listIter li;
            listRewind((list*)o->ptr, &li);
            listNode* ln;
            while ((ln = listNext(&li))) {
                sds s = (sds)listNodeValue(ln);
                if (rdbSaveRawString(r, (unsigned char*)s, sdslen(s)) != C_OK) return C_ERR;
            }
        }
        return C_OK;
    }
    case OBJ_SET:
    case OBJ_HASH:
    case OBJ_ZSET:
        // 紧凑编码直接把整块内存当作字符串写出：加载时无需逐个插入，这是 Redis 的重要优化
        if (o->encoding == OBJ_ENCODING_INTSET)
            return rdbSaveRawString(r, (unsigned char*)o->ptr, intsetBlobLen((intset*)o->ptr));
        if (o->encoding == OBJ_ENCODING_LISTPACK)
            return rdbSaveRawString(r, (unsigned char*)o->ptr, lpBytes((unsigned char*)o->ptr));
        break;
    }
    if (o->type == OBJ_SET || o->type == OBJ_HASH) {
        dict* d = (dict*)o->ptr;
        if (rdbSaveLen(r, dictSize(d)) != C_OK) return C_ERR;
        dictIterator* di = dictGetIterator(d);
        dictEntry* de;
        int ret = C_OK;
        while (ret == C_OK && (de = dictNext(di))) {
            sds k = (sds)dictGetKey(de);
            ret = rdbSaveRawString(r, (unsigned char*)k, sdslen(k));
            if (ret == C_OK && o->type == OBJ_HASH) {
                sds v = (sds)dictGetVal(de);
                ret = rdbSaveRawString(r, (unsigned char*)v, sdslen(v));
            }
        }
        dictReleaseIterator(di);
        return ret;
    }
    // ZSET skiplist：从尾部（最大分数）开始写，加载时每次插入都落在跳表头部附近，更快
    zskiplist* zsl = ((zset*)o->ptr)->zsl;
    if (rdbSaveLen(r, zsl->length) != C_OK) return C_ERR;
    for (zskiplistNode* ln = zsl->tail; ln; ln = ln->backward) {
        if (rdbSaveRawString(r, (unsigned char*)ln->ele, sdslen(ln->ele)) != C_OK) return C_ERR;
        if (!rioWrite(r, &ln->score, 8)) return C_ERR;  // 二进制 double（小端主机）
    }
    return C_OK;
}

static void sdsfreeVoid(void* p) { sdsfree((sds)p); }

robj* rdbLoadObject(int type, rio* r) {
    if (type == RDB_TYPE_STRING) {
        sds s = rdbGenericLoadStringObject(r);
        return s ? tryObjectEncoding(createObject(OBJ_STRING, s)) : nullptr;
    }
    if (type == RDB_TYPE_SET_INTSET || type == RDB_TYPE_SET_LISTPACK || type == RDB_TYPE_HASH_LISTPACK ||
        type == RDB_TYPE_ZSET_LISTPACK) {
        sds blob = rdbGenericLoadStringObject(r);
        if (!blob) return nullptr;
        size_t len = sdslen(blob);
        void* mem = zmalloc(len);
        std::memcpy(mem, blob, len);
        sdsfree(blob);
        // 基本的完整性检查（Redis 还有 deep sanitization 选项逐项校验）
        if (type == RDB_TYPE_SET_INTSET ? intsetBlobLen((intset*)mem) != len : lpBytes((unsigned char*)mem) != len) {
            zfree(mem);
            return nullptr;
        }
        int otype = type == RDB_TYPE_HASH_LISTPACK ? OBJ_HASH : type == RDB_TYPE_ZSET_LISTPACK ? OBJ_ZSET : OBJ_SET;
        robj* o = createObject(otype, mem);
        o->encoding = type == RDB_TYPE_SET_INTSET ? OBJ_ENCODING_INTSET : OBJ_ENCODING_LISTPACK;
        return o;
    }
    uint64_t len = rdbLoadLen(r, nullptr);
    if (len == RDB_LENERR) return nullptr;
    robj* o = nullptr;
    if (type == RDB_TYPE_LIST) {
        bool big = (long long)len > server.list_max_listpack_size;
        if (big) {
            list* l = listCreate();
            l->free = sdsfreeVoid;
            o = createObject(OBJ_LIST, l);
            o->encoding = OBJ_ENCODING_LINKEDLIST;
        } else {
            o = createListObject();
        }
        for (uint64_t i = 0; i < len; i++) {
            sds s = rdbGenericLoadStringObject(r);
            if (!s) goto err;
            if (big) {
                listAddNodeTail((list*)o->ptr, s);
            } else {
                o->ptr = lpAppend((unsigned char*)o->ptr, (unsigned char*)s, (uint32_t)sdslen(s));
                sdsfree(s);
            }
        }
        return o;
    }
    if (type == RDB_TYPE_SET) {
        for (uint64_t i = 0; i < len; i++) {
            sds s = rdbGenericLoadStringObject(r);
            if (!s) goto err;
            if (!o) o = setTypeCreate(s, len);
            setTypeAdd(o, s);
            sdsfree(s);
        }
        return o ? o : createSetObject();
    }
    if (type == RDB_TYPE_HASH) {
        o = createHashObject();
        hashTypeConvert(o);
        for (uint64_t i = 0; i < len; i++) {
            sds f = rdbGenericLoadStringObject(r);
            sds v = f ? rdbGenericLoadStringObject(r) : nullptr;
            if (v) hashTypeSet(o, f, v);
            sdsfree(f);
            sdsfree(v);
            if (!v) goto err;
        }
        return o;
    }
    if (type == RDB_TYPE_ZSET_2) {
        o = createZsetObject();
        for (uint64_t i = 0; i < len; i++) {
            sds ele = rdbGenericLoadStringObject(r);
            double score;
            if (!ele || !rioRead(r, &score, 8)) {
                sdsfree(ele);
                goto err;
            }
            int flags;
            zsetAdd(o, score, ele, 0, &flags, nullptr);
            sdsfree(ele);
        }
        return o;
    }
    return nullptr;
err:
    if (o) decrRefCount(o);
    return nullptr;
}

/* ------------------------- 整个数据库 ------------------------- */

static int rdbSaveAuxField(rio* r, const char* key, const char* val) {
    if (rdbSaveType(r, RDB_OPCODE_AUX) != C_OK) return C_ERR;
    if (rdbSaveRawString(r, (const unsigned char*)key, std::strlen(key)) != C_OK) return C_ERR;
    return rdbSaveRawString(r, (const unsigned char*)val, std::strlen(val));
}

int rdbSaveRio(rio* r) {
    char magic[16];
    std::snprintf(magic, sizeof(magic), "REDIS%04d", RDB_VERSION);
    if (!rioWrite(r, magic, 9)) return C_ERR;
    char ctime[32];
    std::snprintf(ctime, sizeof(ctime), "%lld", (long long)time(nullptr));
    if (rdbSaveAuxField(r, "redis-ver", MREDIS_VERSION) != C_OK) return C_ERR;
    if (rdbSaveAuxField(r, "redis-bits", sizeof(void*) == 8 ? "64" : "32") != C_OK) return C_ERR;
    if (rdbSaveAuxField(r, "ctime", ctime) != C_OK) return C_ERR;

    for (int j = 0; j < server.dbnum; j++) {
        redisDb* db = &server.db[j];
        if (dictSize(db->dict) == 0) continue;
        if (rdbSaveType(r, RDB_OPCODE_SELECTDB) != C_OK || rdbSaveLen(r, j) != C_OK) return C_ERR;
        // RESIZEDB 让加载方提前把哈希表扩到合适大小，避免加载过程中反复 rehash
        if (rdbSaveType(r, RDB_OPCODE_RESIZEDB) != C_OK || rdbSaveLen(r, dictSize(db->dict)) != C_OK ||
            rdbSaveLen(r, dictSize(db->expires)) != C_OK)
            return C_ERR;
        dictIterator* di = dictGetSafeIterator(db->dict);
        dictEntry* de;
        int ret = C_OK;
        while (ret == C_OK && (de = dictNext(di))) {
            sds keystr = (sds)dictGetKey(de);
            robj* o = (robj*)dictGetVal(de);
            robj key;
            key.type = OBJ_STRING;
            key.encoding = OBJ_ENCODING_RAW;
            key.refcount = 1;
            key.ptr = keystr;
            long long expire = getExpire(db, &key);
            if (expire != -1) ret = rdbSaveType(r, RDB_OPCODE_EXPIRETIME_MS) == C_OK ? rdbSaveMillisecondTime(r, expire) : C_ERR;
            if (ret == C_OK) ret = rdbSaveObjectType(r, o);
            if (ret == C_OK) ret = rdbSaveRawString(r, (unsigned char*)keystr, sdslen(keystr));
            if (ret == C_OK) ret = rdbSaveObject(r, o);
        }
        dictReleaseIterator(di);
        if (ret != C_OK) return C_ERR;
    }
    if (rdbSaveType(r, RDB_OPCODE_EOF) != C_OK) return C_ERR;
    uint64_t cksum = r->cksum;  // 校验和覆盖 EOF 之前（含 EOF）的全部字节
    return rioWrite(r, &cksum, 8) ? C_OK : C_ERR;
}

int rdbLoadRio(rio* r) {
    char buf[10] = {0};
    if (!rioRead(r, buf, 9)) return C_ERR;
    if (std::memcmp(buf, "REDIS", 5) != 0) {
        serverLog(LL_WARNING, "Wrong signature trying to load DB from file");
        return C_ERR;
    }
    int rdbver = std::atoi(buf + 5);
    if (rdbver < 1 || rdbver > RDB_VERSION) {
        serverLog(LL_WARNING, "Can't handle RDB format version %d", rdbver);
        return C_ERR;
    }
    redisDb* db = &server.db[0];
    long long expiretime = -1;
    long long now = mstime();
    while (true) {
        int type = rdbLoadType(r);
        if (type == -1) return C_ERR;
        if (type == RDB_OPCODE_EXPIRETIME_MS) {
            int64_t t;
            if (!rioRead(r, &t, 8)) return C_ERR;
            expiretime = t;
            continue;
        }
        if (type == RDB_OPCODE_EOF) break;
        if (type == RDB_OPCODE_SELECTDB) {
            uint64_t dbid = rdbLoadLen(r, nullptr);
            if (dbid == RDB_LENERR || dbid >= (uint64_t)server.dbnum) {
                serverLog(LL_WARNING, "FATAL: Data file was created with a Redis server configured to handle more "
                                      "than %d databases.", server.dbnum);
                return C_ERR;
            }
            db = &server.db[dbid];
            continue;
        }
        if (type == RDB_OPCODE_RESIZEDB) {
            uint64_t dbsize = rdbLoadLen(r, nullptr), expsize = rdbLoadLen(r, nullptr);
            if (dbsize == RDB_LENERR || expsize == RDB_LENERR) return C_ERR;
            dictExpand(db->dict, (unsigned long)dbsize);
            dictExpand(db->expires, (unsigned long)expsize);
            continue;
        }
        if (type == RDB_OPCODE_AUX) {
            sds k = rdbGenericLoadStringObject(r);
            sds v = k ? rdbGenericLoadStringObject(r) : nullptr;
            if (v) serverLog(LL_VERBOSE, "RDB '%s': %s", k, v);
            sdsfree(k);
            sdsfree(v);
            if (!v) return C_ERR;
            continue;
        }
        sds keystr = rdbGenericLoadStringObject(r);
        if (!keystr) return C_ERR;
        robj* val = rdbLoadObject(type, r);
        if (!val) {
            serverLog(LL_WARNING, "Bad data format loading key '%s' (type %d)", keystr, type);
            sdsfree(keystr);
            return C_ERR;
        }
        robj* key = createObject(OBJ_STRING, keystr);
        // 主节点加载时直接丢弃已过期的键（从节点需要等主节点的 DEL）
        if (expiretime != -1 && expiretime < now) {
            decrRefCount(val);
        } else {
            dbAdd(db, key, val);
            if (expiretime != -1) setExpire(nullptr, db, key, expiretime);
        }
        decrRefCount(key);
        expiretime = -1;
    }
    uint64_t expected = r->cksum, cksum;
    if (!rioRead(r, &cksum, 8)) return C_ERR;
    if (cksum != 0 && cksum != expected) {  // 校验和为 0 表示保存时关闭了校验
        serverLog(LL_WARNING, "Wrong RDB checksum. Aborting now.");
        return C_ERR;
    }
    return C_OK;
}

std::string rdbFullPath() {
    if (server.dir.empty() || server.dir == ".") return server.rdb_filename;
    return server.dir + "/" + server.rdb_filename;
}

// 先写临时文件，成功后再 rename：保证磁盘上的 dump.rdb 总是完整的
int rdbSave(const char* filename) {
    std::string tmpfile = filename;
    tmpfile += ".tmp";
    FILE* fp = std::fopen(tmpfile.c_str(), "wb");
    if (!fp) {
        serverLog(LL_WARNING, "Failed opening the temp RDB file %s for saving: %s", tmpfile.c_str(),
                  std::strerror(errno));
        return C_ERR;
    }
    rio r;
    r.fp = fp;
    int ret = rdbSaveRio(&r);
    if (std::fflush(fp) != 0) ret = C_ERR;
    std::fclose(fp);
    if (ret != C_OK) {
        std::remove(tmpfile.c_str());
        serverLog(LL_WARNING, "Write error saving DB on disk");
        return C_ERR;
    }
    std::remove(filename);  // Windows 的 rename 不能覆盖已存在文件（POSIX rename 是原子替换）
    if (std::rename(tmpfile.c_str(), filename) != 0) {
        std::remove(tmpfile.c_str());
        return C_ERR;
    }
    serverLog(LL_NOTICE, "DB saved on disk");
    server.dirty = 0;
    server.lastsave = time(nullptr);
    server.lastbgsave_status = C_OK;
    return C_OK;
}

int rdbLoad(const char* filename) {
    FILE* fp = std::fopen(filename, "rb");
    if (!fp) return C_ERR;
    rio r;
    r.fp = fp;
    server.loading = 1;
    int ret = rdbLoadRio(&r);
    server.loading = 0;
    std::fclose(fp);
    return ret;
}

/* ------------------------- 命令 ------------------------- */

void saveCommand(client* c) {
    if (rdbSave(rdbFullPath().c_str()) == C_OK) addReply(c, shared.ok);
    else addReplyError(c, "ERR saving DB on disk");
}

void bgsaveCommand(client* c) {
    // 没有 fork：同步完成，但回复与 Redis 相同
    if (rdbSave(rdbFullPath().c_str()) == C_OK) addReplyStatus(c, "Background saving started");
    else {
        server.lastbgsave_status = C_ERR;
        addReplyError(c, "ERR saving DB on disk");
    }
}

void lastsaveCommand(client* c) { addReplyLongLong(c, (long long)server.lastsave); }

// DEBUG RELOAD：保存 → 清空 → 重新加载，用于验证持久化的正确性（Redis 测试套件大量使用）
void debugCommand(client* c) {
    const char* sub = (const char*)c->argv[1]->ptr;
    if (!strcasecmp(sub, "reload")) {
        std::string path = rdbFullPath();
        if (rdbSave(path.c_str()) != C_OK) {
            addReplyError(c, "Error trying to save the DB");
            return;
        }
        emptyData(-1);
        if (rdbLoad(path.c_str()) != C_OK) {
            addReplyError(c, "Error trying to load the RDB dump");
            return;
        }
        addReply(c, shared.ok);
    } else {
        addReplyErrorFormat(c, "unknown subcommand '%s'", sub);
    }
}

}  // namespace mredis
