// t_list：列表类型（对应 Redis t_list.c）
//
// 编码：
//   * OBJ_ENCODING_LISTPACK   元素少且小时使用，一整块连续内存，缓存友好、无指针开销；
//   * OBJ_ENCODING_LINKEDLIST 元素多时使用 adlist 双向链表（节点值为 sds）。
//     真实 Redis 使用 quicklist（由多个 listpack 组成的双向链表），兼顾两者优点，本项目简化为 adlist。
// Redis 7.2 起支持双向转换：列表缩小到阈值一半以下时会转回 listpack，这里同样实现了。
#include <cstring>

#include "server.h"

namespace mredis {

#define LIST_HEAD 0
#define LIST_TAIL 1
#define LIST_MAX_LISTPACK_BYTES 8192  // 对应 list-max-listpack-size -2（8KB）

static void sdsfreeVoid(void* p) { sdsfree((sds)p); }

/* ------------------------- 元素访问辅助 ------------------------- */

// listpack 中的整数是按整数编码存储的，读取时需要转换回字符串
static sds lpEntryToSds(unsigned char* p) {
    unsigned int len;
    long long v;
    unsigned char* s = lpGetValue(p, &len, &v);
    return s ? sdsnewlen(s, len) : sdsfromlonglong(v);
}

static void addReplyLpEntry(client* c, unsigned char* p) {
    unsigned int len;
    long long v;
    unsigned char* s = lpGetValue(p, &len, &v);
    if (s) addReplyBulkCBuffer(c, s, len);
    else addReplyBulkLongLong(c, v);
}

static bool lpEntryEquals(unsigned char* p, sds s) {
    unsigned int len;
    long long v;
    unsigned char* str = lpGetValue(p, &len, &v);
    if (str) return len == sdslen(s) && memcmp(str, s, len) == 0;
    long long sv;
    return string2ll(s, sdslen(s), &sv) && sv == v;
}

/* ------------------------- 编码转换 ------------------------- */

static void listTypeConvertToLinkedList(robj* o) {
    list* l = listCreate();
    l->free = sdsfreeVoid;
    unsigned char* lp = (unsigned char*)o->ptr;
    for (unsigned char* p = lpFirst(lp); p; p = lpNext(lp, p)) listAddNodeTail(l, lpEntryToSds(p));
    lpFree(lp);
    o->ptr = l;
    o->encoding = OBJ_ENCODING_LINKEDLIST;
}

static void listTypeConvertToListpack(robj* o) {
    list* l = (list*)o->ptr;
    unsigned char* lp = lpNew(0);
    listIter li;
    listRewind(l, &li);
    listNode* ln;
    while ((ln = listNext(&li))) {
        sds s = (sds)listNodeValue(ln);
        lp = lpAppend(lp, (unsigned char*)s, (uint32_t)sdslen(s));
    }
    listRelease(l);
    o->ptr = lp;
    o->encoding = OBJ_ENCODING_LISTPACK;
}

// 即将写入 argv[start..end] 前检查：数量或字节数超限就先转为链表
static void listTypeTryConversionAppend(robj* o, robj** argv, int start, int end) {
    if (o->encoding != OBJ_ENCODING_LISTPACK) return;
    size_t add_bytes = 0;
    for (int i = start; i <= end; i++) add_bytes += sdslen((sds)argv[i]->ptr);
    if (lpLength((unsigned char*)o->ptr) + (end - start + 1) > (unsigned long)server.list_max_listpack_size ||
        lpBytes((unsigned char*)o->ptr) + add_bytes > LIST_MAX_LISTPACK_BYTES)
        listTypeConvertToLinkedList(o);
}

// 删除元素后检查：缩小到阈值一半以下时转回 listpack（留一半余量避免在边界反复转换）
static void listTypeTryConvertBack(robj* o) {
    if (o->encoding != OBJ_ENCODING_LINKEDLIST) return;
    list* l = (list*)o->ptr;
    if (listLength(l) > (unsigned long)server.list_max_listpack_size / 2) return;
    size_t bytes = 0;
    listIter li;
    listRewind(l, &li);
    listNode* ln;
    while ((ln = listNext(&li))) bytes += sdslen((sds)listNodeValue(ln));
    if (bytes > LIST_MAX_LISTPACK_BYTES / 2) return;
    listTypeConvertToListpack(o);
}

/* ------------------------- 基本操作 ------------------------- */

unsigned long listTypeLength(const robj* o) {
    if (o->encoding == OBJ_ENCODING_LISTPACK) return lpLength((unsigned char*)o->ptr);
    return listLength((list*)o->ptr);
}

static void listTypePush(robj* o, robj* value, int where) {
    sds s = (sds)value->ptr;
    if (o->encoding == OBJ_ENCODING_LISTPACK) {
        unsigned char* lp = (unsigned char*)o->ptr;
        o->ptr = where == LIST_HEAD ? lpPrepend(lp, (unsigned char*)s, (uint32_t)sdslen(s))
                                    : lpAppend(lp, (unsigned char*)s, (uint32_t)sdslen(s));
    } else {
        if (where == LIST_HEAD) listAddNodeHead((list*)o->ptr, sdsdup(s));
        else listAddNodeTail((list*)o->ptr, sdsdup(s));
    }
}

// 弹出一个元素并以 sds 返回（调用者负责释放），空列表返回 nullptr
static sds listTypePop(robj* o, int where) {
    if (o->encoding == OBJ_ENCODING_LISTPACK) {
        unsigned char* lp = (unsigned char*)o->ptr;
        unsigned char* p = where == LIST_HEAD ? lpFirst(lp) : lpLast(lp);
        if (!p) return nullptr;
        sds v = lpEntryToSds(p);
        o->ptr = lpDelete(lp, p, nullptr);
        return v;
    }
    list* l = (list*)o->ptr;
    listNode* ln = where == LIST_HEAD ? listFirst(l) : listLast(l);
    if (!ln) return nullptr;
    sds v = (sds)listNodeValue(ln);
    ln->value = nullptr;  // 所有权转移给调用者，避免 listDelNode 释放
    listDelNode(l, ln);
    return v;
}

/* ------------------------- 命令 ------------------------- */

static void pushGenericCommand(client* c, int where, int xx) {
    robj* lobj = lookupKeyWrite(c->db, c->argv[1]);
    if (checkType(c, lobj, OBJ_LIST)) return;
    if (!lobj) {
        if (xx) {
            addReply(c, shared.czero);
            return;
        }
        lobj = createListObject();
        dbAdd(c->db, c->argv[1], lobj);
    }
    listTypeTryConversionAppend(lobj, c->argv, 2, c->argc - 1);
    for (int j = 2; j < c->argc; j++) listTypePush(lobj, c->argv[j], where);
    addReplyLongLong(c, (long long)listTypeLength(lobj));
    signalModifiedKey(c, c->db, c->argv[1]);
    server.dirty += c->argc - 2;
}

void lpushCommand(client* c) { pushGenericCommand(c, LIST_HEAD, 0); }
void rpushCommand(client* c) { pushGenericCommand(c, LIST_TAIL, 0); }
void lpushxCommand(client* c) { pushGenericCommand(c, LIST_HEAD, 1); }
void rpushxCommand(client* c) { pushGenericCommand(c, LIST_TAIL, 1); }

void llenCommand(client* c) {
    robj* o = lookupKeyReadOrReply(c, c->argv[1], shared.czero);
    if (!o || checkType(c, o, OBJ_LIST)) return;
    addReplyLongLong(c, (long long)listTypeLength(o));
}

// 修改后的收尾：空列表删除键，否则尝试缩回 listpack
static void listElementsRemoved(client* c, robj* key, robj* o) {
    if (listTypeLength(o) == 0) dbDelete(c->db, key);
    else listTypeTryConvertBack(o);
    signalModifiedKey(c, c->db, key);
}

// LPOP/RPOP key [count]
static void popGenericCommand(client* c, int where) {
    long count = 0;
    bool hascount = c->argc == 3;
    if (c->argc > 3) {
        addReplyErrorArity(c);
        return;
    }
    if (hascount && getPositiveLongFromObjectOrReply(c, c->argv[2], &count, "value is out of range, must be positive") != C_OK)
        return;
    robj* o = lookupKeyWriteOrReply(c, c->argv[1], hascount ? shared.null_array : shared.null_bulk);
    if (!o || checkType(c, o, OBJ_LIST)) return;
    if (hascount && count == 0) {
        addReply(c, shared.emptyarray);
        return;
    }
    if (!hascount) {
        addReplyBulkSds(c, listTypePop(o, where));
        server.dirty++;
    } else {
        long n = (long)listTypeLength(o);
        if (count > n) count = n;
        addReplyArrayLen(c, count);
        for (long i = 0; i < count; i++) addReplyBulkSds(c, listTypePop(o, where));
        server.dirty += count;
    }
    listElementsRemoved(c, c->argv[1], o);
}

void lpopCommand(client* c) { popGenericCommand(c, LIST_HEAD); }
void rpopCommand(client* c) { popGenericCommand(c, LIST_TAIL); }

void lrangeCommand(client* c) {
    long start, end;
    if (getLongFromObjectOrReply(c, c->argv[2], &start, nullptr) != C_OK ||
        getLongFromObjectOrReply(c, c->argv[3], &end, nullptr) != C_OK)
        return;
    robj* o = lookupKeyReadOrReply(c, c->argv[1], shared.emptyarray);
    if (!o || checkType(c, o, OBJ_LIST)) return;
    long llen = (long)listTypeLength(o);
    if (start < 0) start += llen;
    if (end < 0) end += llen;
    if (start < 0) start = 0;
    if (start > end || start >= llen) {
        addReply(c, shared.emptyarray);
        return;
    }
    if (end >= llen) end = llen - 1;
    long rangelen = end - start + 1;
    addReplyArrayLen(c, rangelen);
    if (o->encoding == OBJ_ENCODING_LISTPACK) {
        unsigned char* lp = (unsigned char*)o->ptr;
        unsigned char* p = lpSeek(lp, start);
        while (rangelen--) {
            addReplyLpEntry(c, p);
            p = lpNext(lp, p);
        }
    } else {
        // 从离起点更近的一端定位（listIndex 支持负索引）
        listNode* ln = start > llen / 2 ? listIndex((list*)o->ptr, start - llen) : listIndex((list*)o->ptr, start);
        while (rangelen--) {
            sds s = (sds)listNodeValue(ln);
            addReplyBulkCBuffer(c, s, sdslen(s));
            ln = ln->next;
        }
    }
}

void lindexCommand(client* c) {
    long index;
    if (getLongFromObjectOrReply(c, c->argv[2], &index, nullptr) != C_OK) return;
    robj* o = lookupKeyReadOrReply(c, c->argv[1], shared.null_bulk);
    if (!o || checkType(c, o, OBJ_LIST)) return;
    if (o->encoding == OBJ_ENCODING_LISTPACK) {
        unsigned char* p = lpSeek((unsigned char*)o->ptr, index);
        if (p) addReplyLpEntry(c, p);
        else addReplyNull(c);
    } else {
        listNode* ln = listIndex((list*)o->ptr, index);
        if (ln) addReplyBulkCBuffer(c, listNodeValue(ln), sdslen((sds)listNodeValue(ln)));
        else addReplyNull(c);
    }
}

void lsetCommand(client* c) {
    long index;
    if (getLongFromObjectOrReply(c, c->argv[2], &index, nullptr) != C_OK) return;
    robj* o = lookupKeyWriteOrReply(c, c->argv[1], shared.nokeyerr);
    if (!o || checkType(c, o, OBJ_LIST)) return;
    sds value = (sds)c->argv[3]->ptr;
    listTypeTryConversionAppend(o, c->argv, 3, 3);  // 新值很大时可能需要先转换
    if (o->encoding == OBJ_ENCODING_LISTPACK) {
        unsigned char* lp = (unsigned char*)o->ptr;
        unsigned char* p = lpSeek(lp, index);
        if (!p) {
            addReply(c, shared.outofrangeerr);
            return;
        }
        o->ptr = lpReplace(lp, &p, (unsigned char*)value, (uint32_t)sdslen(value));
    } else {
        listNode* ln = listIndex((list*)o->ptr, index);
        if (!ln) {
            addReply(c, shared.outofrangeerr);
            return;
        }
        sdsfree((sds)ln->value);
        ln->value = sdsdup(value);
    }
    addReply(c, shared.ok);
    signalModifiedKey(c, c->db, c->argv[1]);
    server.dirty++;
}

// LREM key count element：count>0 从头删 count 个，<0 从尾删，=0 全删
void lremCommand(client* c) {
    long toremove;
    if (getLongFromObjectOrReply(c, c->argv[2], &toremove, nullptr) != C_OK) return;
    robj* o = lookupKeyWriteOrReply(c, c->argv[1], shared.czero);
    if (!o || checkType(c, o, OBJ_LIST)) return;
    sds ele = (sds)c->argv[3]->ptr;
    long removed = 0;
    if (o->encoding == OBJ_ENCODING_LISTPACK) {
        unsigned char* lp = (unsigned char*)o->ptr;
        if (toremove >= 0) {
            unsigned char* p = lpFirst(lp);
            while (p) {
                if (lpEntryEquals(p, ele)) {
                    lp = lpDelete(lp, p, &p);  // p 指向被删元素的下一个
                    if (++removed == toremove) break;
                } else {
                    p = lpNext(lp, p);
                }
            }
        } else {
            // 删除会导致 listpack 重新分配，所以从尾部扫描时用下标定位
            for (long idx = (long)lpLength(lp) - 1; idx >= 0; idx--) {
                unsigned char* p = lpSeek(lp, idx);
                if (lpEntryEquals(p, ele)) {
                    lp = lpDelete(lp, p, nullptr);
                    if (++removed == -toremove) break;
                }
            }
        }
        o->ptr = lp;
    } else {
        list* l = (list*)o->ptr;
        listIter li;
        if (toremove >= 0) listRewind(l, &li);
        else listRewindTail(l, &li);
        listNode* ln;
        while ((ln = listNext(&li))) {
            sds s = (sds)listNodeValue(ln);
            if (sdslen(s) == sdslen(ele) && memcmp(s, ele, sdslen(s)) == 0) {
                listDelNode(l, ln);  // 迭代器已指向下一个节点，可以安全删除当前节点
                removed++;
                if (toremove && removed == (toremove > 0 ? toremove : -toremove)) break;
            }
        }
    }
    if (removed) {
        server.dirty += removed;
        listElementsRemoved(c, c->argv[1], o);
    }
    addReplyLongLong(c, removed);
}

void ltrimCommand(client* c) {
    long start, end;
    if (getLongFromObjectOrReply(c, c->argv[2], &start, nullptr) != C_OK ||
        getLongFromObjectOrReply(c, c->argv[3], &end, nullptr) != C_OK)
        return;
    robj* o = lookupKeyWriteOrReply(c, c->argv[1], shared.ok);
    if (!o || checkType(c, o, OBJ_LIST)) return;
    long llen = (long)listTypeLength(o);
    if (start < 0) start += llen;
    if (end < 0) end += llen;
    if (start < 0) start = 0;
    long ltrim, rtrim;
    if (start > end || start >= llen) {
        ltrim = llen;  // 结果为空
        rtrim = 0;
    } else {
        if (end >= llen) end = llen - 1;
        ltrim = start;
        rtrim = llen - end - 1;
    }
    if (o->encoding == OBJ_ENCODING_LISTPACK) {
        unsigned char* lp = (unsigned char*)o->ptr;
        lp = lpDeleteRange(lp, 0, (unsigned long)ltrim);
        if (rtrim) lp = lpDeleteRange(lp, -rtrim, (unsigned long)rtrim);
        o->ptr = lp;
    } else {
        list* l = (list*)o->ptr;
        for (long j = 0; j < ltrim; j++) listDelNode(l, listFirst(l));
        for (long j = 0; j < rtrim; j++) listDelNode(l, listLast(l));
    }
    server.dirty += ltrim + rtrim;
    listElementsRemoved(c, c->argv[1], o);
    addReply(c, shared.ok);
}

// LINSERT key BEFORE|AFTER pivot element
void linsertCommand(client* c) {
    int where;
    sds pos = (sds)c->argv[2]->ptr;
    if (!strcasecmp(pos, "after")) where = LIST_TAIL;
    else if (!strcasecmp(pos, "before")) where = LIST_HEAD;
    else {
        addReply(c, shared.syntaxerr);
        return;
    }
    robj* o = lookupKeyWriteOrReply(c, c->argv[1], shared.czero);
    if (!o || checkType(c, o, OBJ_LIST)) return;
    sds pivot = (sds)c->argv[3]->ptr;
    sds value = (sds)c->argv[4]->ptr;
    listTypeTryConversionAppend(o, c->argv, 4, 4);
    bool inserted = false;
    if (o->encoding == OBJ_ENCODING_LISTPACK) {
        unsigned char* lp = (unsigned char*)o->ptr;
        for (unsigned char* p = lpFirst(lp); p; p = lpNext(lp, p)) {
            if (lpEntryEquals(p, pivot)) {
                o->ptr = lpInsertString(lp, (unsigned char*)value, (uint32_t)sdslen(value), p,
                                        where == LIST_TAIL ? LP_AFTER : LP_BEFORE, nullptr);
                inserted = true;
                break;
            }
        }
    } else {
        list* l = (list*)o->ptr;
        listIter li;
        listRewind(l, &li);
        listNode* ln;
        while ((ln = listNext(&li))) {
            sds s = (sds)listNodeValue(ln);
            if (sdslen(s) == sdslen(pivot) && memcmp(s, pivot, sdslen(s)) == 0) {
                listInsertNode(l, ln, sdsdup(value), where == LIST_TAIL);
                inserted = true;
                break;
            }
        }
    }
    if (!inserted) {
        addReplyLongLong(c, -1);
        return;
    }
    signalModifiedKey(c, c->db, c->argv[1]);
    server.dirty++;
    addReplyLongLong(c, (long long)listTypeLength(o));
}

static int getListPositionFromObjectOrReply(client* c, robj* arg, int* position) {
    sds s = (sds)arg->ptr;
    if (!strcasecmp(s, "right")) *position = LIST_TAIL;
    else if (!strcasecmp(s, "left")) *position = LIST_HEAD;
    else {
        addReply(c, shared.syntaxerr);
        return C_ERR;
    }
    return C_OK;
}

// LMOVE 的核心：从 src 的 wherefrom 端弹出，推入 dst 的 whereto 端（src 与 dst 可以相同，实现“旋转”）
static void lmoveGenericCommand(client* c, int wherefrom, int whereto) {
    robj* sobj = lookupKeyWriteOrReply(c, c->argv[1], shared.null_bulk);
    if (!sobj || checkType(c, sobj, OBJ_LIST)) return;
    robj* dobj = lookupKeyWrite(c->db, c->argv[2]);
    if (checkType(c, dobj, OBJ_LIST)) return;
    sds value = listTypePop(sobj, wherefrom);
    robj* vobj = createStringObject(value, sdslen(value));
    sdsfree(value);
    if (!dobj) {
        dobj = createListObject();
        dbAdd(c->db, c->argv[2], dobj);
    }
    robj* tmp[1] = {vobj};
    listTypeTryConversionAppend(dobj, tmp, 0, 0);
    listTypePush(dobj, vobj, whereto);
    signalModifiedKey(c, c->db, c->argv[2]);
    addReplyBulk(c, vobj);
    decrRefCount(vobj);
    listElementsRemoved(c, c->argv[1], sobj);
    server.dirty++;
}

void lmoveCommand(client* c) {
    int wherefrom, whereto;
    if (getListPositionFromObjectOrReply(c, c->argv[3], &wherefrom) != C_OK) return;
    if (getListPositionFromObjectOrReply(c, c->argv[4], &whereto) != C_OK) return;
    lmoveGenericCommand(c, wherefrom, whereto);
}

void rpoplpushCommand(client* c) { lmoveGenericCommand(c, LIST_TAIL, LIST_HEAD); }

}  // namespace mredis
