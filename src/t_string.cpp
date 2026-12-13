// t_string：字符串类型命令（对应 Redis t_string.c）
#include <cmath>
#include <cstring>

#include "server.h"

namespace mredis {

#define OBJ_NO_FLAGS 0
#define OBJ_SET_NX (1 << 0)
#define OBJ_SET_XX (1 << 1)
#define OBJ_KEEPTTL (1 << 4)
#define OBJ_SET_GET (1 << 5)

static int checkStringLength(client* c, long long size) {
    if (size > 512LL * 1024 * 1024) {
        addReplyError(c, "string exceeds maximum allowed size (proto-max-bulk-len)");
        return C_ERR;
    }
    return C_OK;
}

// GET 的通用实现：键不存在回复 nil，类型不对回复 WRONGTYPE
static int getGenericCommand(client* c) {
    robj* o = lookupKeyReadOrReply(c, c->argv[1], shared.null_bulk);
    if (!o) return C_OK;
    if (checkType(c, o, OBJ_STRING)) return C_ERR;
    addReplyBulk(c, o);
    return C_OK;
}

// SET 的核心逻辑；第 11 步会在这里加入 expire 参数
static void setGenericCommand(client* c, int flags, robj* key, robj* val, robj* ok_reply, robj* abort_reply) {
    if (flags & OBJ_SET_GET) {
        if (getGenericCommand(c) == C_ERR) return;
    }
    bool found = lookupKeyWrite(c->db, key) != nullptr;
    if ((flags & OBJ_SET_NX && found) || (flags & OBJ_SET_XX && !found)) {
        if (!(flags & OBJ_SET_GET)) addReply(c, abort_reply ? abort_reply : shared.null_bulk);
        return;
    }
    setKey(c, c->db, key, val, (flags & OBJ_KEEPTTL) ? SETKEY_KEEPTTL : 0);
    server.dirty++;
    if (!(flags & OBJ_SET_GET)) addReply(c, ok_reply ? ok_reply : shared.ok);
}

// SET key value [NX|XX] [GET] [KEEPTTL]
void setCommand(client* c) {
    int flags = OBJ_NO_FLAGS;
    for (int j = 3; j < c->argc; j++) {
        sds a = (sds)c->argv[j]->ptr;
        if (!strcasecmp(a, "nx") && !(flags & OBJ_SET_XX)) flags |= OBJ_SET_NX;
        else if (!strcasecmp(a, "xx") && !(flags & OBJ_SET_NX)) flags |= OBJ_SET_XX;
        else if (!strcasecmp(a, "get")) flags |= OBJ_SET_GET;
        else if (!strcasecmp(a, "keepttl")) flags |= OBJ_KEEPTTL;
        else {
            addReply(c, shared.syntaxerr);
            return;
        }
    }
    // 尝试把值编码为 INT / EMBSTR 以节省内存
    c->argv[2] = tryObjectEncoding(c->argv[2]);
    setGenericCommand(c, flags, c->argv[1], c->argv[2], nullptr, nullptr);
}

void setnxCommand(client* c) {
    c->argv[2] = tryObjectEncoding(c->argv[2]);
    setGenericCommand(c, OBJ_SET_NX, c->argv[1], c->argv[2], shared.cone, shared.czero);
}

void getCommand(client* c) { getGenericCommand(c); }

void getdelCommand(client* c) {
    if (getGenericCommand(c) == C_ERR) return;
    if (dbDelete(c->db, c->argv[1])) {
        signalModifiedKey(c, c->db, c->argv[1]);
        server.dirty++;
    }
}

void getsetCommand(client* c) {
    if (getGenericCommand(c) == C_ERR) return;
    c->argv[2] = tryObjectEncoding(c->argv[2]);
    setKey(c, c->db, c->argv[1], c->argv[2], 0);
    server.dirty++;
}

static void msetGenericCommand(client* c, int nx) {
    if ((c->argc % 2) == 0) {
        addReplyErrorArity(c);
        return;
    }
    if (nx) {
        for (int j = 1; j < c->argc; j += 2) {
            if (lookupKeyWrite(c->db, c->argv[j])) {
                addReply(c, shared.czero);
                return;
            }
        }
    }
    for (int j = 1; j < c->argc; j += 2) {
        c->argv[j + 1] = tryObjectEncoding(c->argv[j + 1]);
        setKey(c, c->db, c->argv[j], c->argv[j + 1], 0);
    }
    server.dirty += (c->argc - 1) / 2;
    addReply(c, nx ? shared.cone : shared.ok);
}

void msetCommand(client* c) { msetGenericCommand(c, 0); }
void msetnxCommand(client* c) { msetGenericCommand(c, 1); }

void mgetCommand(client* c) {
    addReplyArrayLen(c, c->argc - 1);
    for (int j = 1; j < c->argc; j++) {
        robj* o = lookupKeyRead(c->db, c->argv[j]);
        if (!o || o->type != OBJ_STRING) addReplyNull(c);
        else addReplyBulk(c, o);
    }
}

void appendCommand(client* c) {
    size_t totlen;
    robj* o = lookupKeyWrite(c->db, c->argv[1]);
    if (!o) {
        c->argv[2] = tryObjectEncoding(c->argv[2]);
        dbAdd(c->db, c->argv[1], c->argv[2]);
        incrRefCount(c->argv[2]);
        totlen = stringObjectLen(c->argv[2]);
    } else {
        if (checkType(c, o, OBJ_STRING)) return;
        robj* append = c->argv[2];
        if (checkStringLength(c, (long long)(stringObjectLen(o) + sdslen((sds)append->ptr))) != C_OK) return;
        // 原地追加需要独占的 raw sds
        o = dbUnshareStringValue(c->db, c->argv[1], o);
        o->ptr = sdscatlen((sds)o->ptr, append->ptr, sdslen((sds)append->ptr));
        totlen = sdslen((sds)o->ptr);
    }
    signalModifiedKey(c, c->db, c->argv[1]);
    server.dirty++;
    addReplyLongLong(c, (long long)totlen);
}

void strlenCommand(client* c) {
    robj* o = lookupKeyReadOrReply(c, c->argv[1], shared.czero);
    if (!o || checkType(c, o, OBJ_STRING)) return;
    addReplyLongLong(c, (long long)stringObjectLen(o));
}

static void incrDecrCommand(client* c, long long incr) {
    long long value, oldvalue;
    robj* o = lookupKeyWrite(c->db, c->argv[1]);
    if (checkType(c, o, OBJ_STRING)) return;
    if (o) {
        if (getLongLongFromObjectOrReply(c, o, &value, nullptr) != C_OK) return;
    } else {
        value = 0;
    }
    oldvalue = value;
    if ((incr < 0 && oldvalue < 0 && incr < (LLONG_MIN - oldvalue)) ||
        (incr > 0 && oldvalue > 0 && incr > (LLONG_MAX - oldvalue))) {
        addReplyError(c, "increment or decrement would overflow");
        return;
    }
    value += incr;
    robj* newobj;
    // 小优化（同 Redis）：独占的 INT 编码对象直接改值，避免分配新对象；
    // 共享整数范围内则直接使用共享对象
    if (o && o->refcount == 1 && o->encoding == OBJ_ENCODING_INT && (value < 0 || value >= OBJ_SHARED_INTEGERS)) {
        o->ptr = (void*)(intptr_t)value;
        newobj = o;
    } else {
        newobj = createStringObjectFromLongLong(value);
        if (o) dbOverwrite(c->db, c->argv[1], newobj);
        else dbAdd(c->db, c->argv[1], newobj);
    }
    signalModifiedKey(c, c->db, c->argv[1]);
    server.dirty++;
    addReplyLongLong(c, value);
}

void incrCommand(client* c) { incrDecrCommand(c, 1); }
void decrCommand(client* c) { incrDecrCommand(c, -1); }

void incrbyCommand(client* c) {
    long long incr;
    if (getLongLongFromObjectOrReply(c, c->argv[2], &incr, nullptr) != C_OK) return;
    incrDecrCommand(c, incr);
}

void decrbyCommand(client* c) {
    long long incr;
    if (getLongLongFromObjectOrReply(c, c->argv[2], &incr, nullptr) != C_OK) return;
    if (incr == LLONG_MIN) {
        addReplyError(c, "decrement would overflow");
        return;
    }
    incrDecrCommand(c, -incr);
}

void incrbyfloatCommand(client* c) {
    double incr, value;
    robj* o = lookupKeyWrite(c->db, c->argv[1]);
    if (checkType(c, o, OBJ_STRING)) return;
    if (o) {
        if (getDoubleFromObjectOrReply(c, o, &value, nullptr) != C_OK) return;
    } else {
        value = 0;
    }
    if (getDoubleFromObjectOrReply(c, c->argv[2], &incr, nullptr) != C_OK) return;
    value += incr;
    if (std::isnan(value) || std::isinf(value)) {
        addReplyError(c, "increment would produce NaN or Infinity");
        return;
    }
    robj* newobj = createStringObjectFromLongDouble(value);
    if (o) dbOverwrite(c->db, c->argv[1], newobj);
    else dbAdd(c->db, c->argv[1], newobj);
    signalModifiedKey(c, c->db, c->argv[1]);
    server.dirty++;
    addReplyBulk(c, newobj);
    // Redis 在这里把命令改写为 SET key <结果>，保证 AOF 重放时不受浮点精度影响
    rewriteClientCommandVector(c, 3, shared.set, c->argv[1], newobj);
}

void getrangeCommand(client* c) {
    long long start, end;
    if (getLongLongFromObjectOrReply(c, c->argv[2], &start, nullptr) != C_OK) return;
    if (getLongLongFromObjectOrReply(c, c->argv[3], &end, nullptr) != C_OK) return;
    robj* o = lookupKeyReadOrReply(c, c->argv[1], shared.emptybulk);
    if (!o || checkType(c, o, OBJ_STRING)) return;
    char buf[32];
    size_t strlen_;
    const char* str = objectGetStringView(o, buf, sizeof(buf), &strlen_);
    long long len = (long long)strlen_;
    if (start < 0 && end < 0 && start > end) {
        addReply(c, shared.emptybulk);
        return;
    }
    if (start < 0) start = len + start;
    if (end < 0) end = len + end;
    if (start < 0) start = 0;
    if (end < 0) end = 0;
    if (end >= len) end = len - 1;
    if (start > end || len == 0) addReply(c, shared.emptybulk);
    else addReplyBulkCBuffer(c, str + start, (size_t)(end - start + 1));
}

void setrangeCommand(client* c) {
    long long offset;
    sds value = (sds)c->argv[3]->ptr;
    if (getLongLongFromObjectOrReply(c, c->argv[2], &offset, nullptr) != C_OK) return;
    if (offset < 0) {
        addReplyError(c, "offset is out of range");
        return;
    }
    robj* o = lookupKeyWrite(c->db, c->argv[1]);
    if (!o) {
        if (sdslen(value) == 0) {
            addReply(c, shared.czero);
            return;
        }
        if (checkStringLength(c, offset + (long long)sdslen(value)) != C_OK) return;
        o = createObject(OBJ_STRING, sdsnewlen(nullptr, (size_t)offset + sdslen(value)));
        dbAdd(c->db, c->argv[1], o);
    } else {
        if (checkType(c, o, OBJ_STRING)) return;
        size_t olen = stringObjectLen(o);
        if (sdslen(value) == 0) {
            addReplyLongLong(c, (long long)olen);
            return;
        }
        if (checkStringLength(c, offset + (long long)sdslen(value)) != C_OK) return;
        o = dbUnshareStringValue(c->db, c->argv[1], o);
    }
    // 扩容并以 0 字节填充空洞（Redis 中的 sdsgrowzero）
    size_t need = (size_t)offset + sdslen(value), cur = sdslen((sds)o->ptr);
    if (need > cur) {
        o->ptr = sdsMakeRoomFor((sds)o->ptr, need - cur);
        memset((char*)o->ptr + cur, 0, need - cur + 1);
        sdsIncrLen((sds)o->ptr, (ssize_t)(need - cur));
    }
    memcpy((char*)o->ptr + offset, value, sdslen(value));
    signalModifiedKey(c, c->db, c->argv[1]);
    server.dirty++;
    addReplyLongLong(c, (long long)sdslen((sds)o->ptr));
}

}  // namespace mredis
