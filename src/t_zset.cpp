// t_zset：有序集合类型（对应 Redis t_zset.c）
//
// 编码：
//   * OBJ_ENCODING_LISTPACK  [ele1][score1][ele2][score2]...，按 (score, ele) 升序排列；
//                            score 能表示为整数时以整数编码存储，否则存成字符串。查找/插入 O(n)。
//   * OBJ_ENCODING_SKIPLIST  zset{dict, zskiplist}：dict 负责 O(1) 的 member→score 查询，
//                            skiplist 负责按序遍历与 O(log n) 排名；两者共享同一个 member sds，
//                            dict 的 value 指向跳表节点内的 score 字段。
// 转换条件（满足任一）：元素数 > zset-max-listpack-entries(128)，或 member 长度 > zset-max-listpack-value(64)。
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "zmalloc.h"
#include "server.h"

namespace mredis {

#define ZADD_IN_INCR (1 << 0)
#define ZADD_IN_NX (1 << 1)
#define ZADD_IN_XX (1 << 2)
#define ZADD_IN_GT (1 << 3)
#define ZADD_IN_LT (1 << 4)
#define ZADD_OUT_NOP (1 << 0)
#define ZADD_OUT_NAN (1 << 1)
#define ZADD_OUT_ADDED (1 << 2)
#define ZADD_OUT_UPDATED (1 << 3)

/* ------------------------- listpack 编码辅助（Redis 中的 zzl* 系列） ------------------------- */

static sds zzlGetSds(unsigned char* p) {
    unsigned int len;
    long long v;
    unsigned char* s = lpGetValue(p, &len, &v);
    return s ? sdsnewlen(s, len) : sdsfromlonglong(v);
}

static double zzlGetScore(unsigned char* p) {
    unsigned int len;
    long long v;
    unsigned char* s = lpGetValue(p, &len, &v);
    if (!s) return (double)v;
    char buf[128];
    std::memcpy(buf, s, len);
    buf[len] = '\0';
    return std::strtod(buf, nullptr);
}

// 与 listpack 中的元素做字典序比较
static int zzlCompareElements(unsigned char* p, sds ele) {
    sds cur = zzlGetSds(p);
    int cmp = sdscmp(cur, ele);
    sdsfree(cur);
    return cmp;
}

// 追加或在 eptr 之前插入一对 (ele, score)
static unsigned char* zzlInsertAt(unsigned char* lp, unsigned char* eptr, sds ele, double score) {
    char scorebuf[128];
    int scorelen = d2string(scorebuf, sizeof(scorebuf), score);
    if (!eptr) {
        lp = lpAppend(lp, (unsigned char*)ele, (uint32_t)sdslen(ele));
        lp = lpAppend(lp, (unsigned char*)scorebuf, (uint32_t)scorelen);
    } else {
        unsigned char* newp;
        lp = lpInsertString(lp, (unsigned char*)ele, (uint32_t)sdslen(ele), eptr, LP_BEFORE, &newp);
        unsigned char* sptr = lpNext(lp, newp);
        lp = lpInsertString(lp, (unsigned char*)scorebuf, (uint32_t)scorelen, sptr, LP_BEFORE, &newp);
    }
    return lp;
}

// 找到第一个排在 (score, ele) 之后的位置插入，保持有序
static unsigned char* zzlInsert(unsigned char* lp, sds ele, double score) {
    unsigned char* eptr = lpFirst(lp);
    while (eptr) {
        unsigned char* sptr = lpNext(lp, eptr);
        double s = zzlGetScore(sptr);
        if (s > score || (s == score && zzlCompareElements(eptr, ele) > 0)) break;
        eptr = lpNext(lp, sptr);
    }
    return zzlInsertAt(lp, eptr, ele, score);
}

static unsigned char* zzlFind(unsigned char* lp, sds ele, double* score) {
    unsigned char* eptr = lpFirst(lp);
    while (eptr) {
        unsigned char* sptr = lpNext(lp, eptr);
        if (lpCompare(eptr, (unsigned char*)ele, (uint32_t)sdslen(ele))) {
            if (score) *score = zzlGetScore(sptr);
            return eptr;
        }
        eptr = lpNext(lp, sptr);
    }
    return nullptr;
}

static unsigned char* zzlDelete(unsigned char* lp, unsigned char* eptr) {
    unsigned char* p;
    lp = lpDelete(lp, eptr, &p);
    lp = lpDelete(lp, p, &p);
    return lp;
}

/* ------------------------- 通用 zset 接口 ------------------------- */

unsigned long zsetLength(const robj* zobj) {
    if (zobj->encoding == OBJ_ENCODING_LISTPACK) return lpLength((unsigned char*)zobj->ptr) / 2;
    return ((const zset*)zobj->ptr)->zsl->length;
}

// listpack → skiplist
void zsetConvert(robj* zobj) {
    if (zobj->encoding != OBJ_ENCODING_LISTPACK) return;
    unsigned char* lp = (unsigned char*)zobj->ptr;
    zset* zs = (zset*)zmalloc(sizeof(zset));
    zs->d = dictCreate(&zsetDictType);
    zs->zsl = zslCreate();
    unsigned char* eptr = lpFirst(lp);
    while (eptr) {
        unsigned char* sptr = lpNext(lp, eptr);
        sds ele = zzlGetSds(eptr);
        zskiplistNode* node = zslInsert(zs->zsl, zzlGetScore(sptr), ele);
        dictAdd(zs->d, ele, &node->score);
        eptr = lpNext(lp, sptr);
    }
    lpFree(lp);
    zobj->ptr = zs;
    zobj->encoding = OBJ_ENCODING_SKIPLIST;
}

// 根据首个元素和预计规模创建对象
static robj* zsetTypeCreate(size_t size_hint, size_t ele_len) {
    if ((long long)size_hint <= server.zset_max_listpack_entries &&
        (long long)ele_len <= server.zset_max_listpack_value)
        return createZsetListpackObject();
    return createZsetObject();
}

int zsetScore(robj* zobj, sds ele, double* score) {
    if (zobj->encoding == OBJ_ENCODING_LISTPACK) return zzlFind((unsigned char*)zobj->ptr, ele, score) != nullptr;
    dictEntry* de = dictFind(((zset*)zobj->ptr)->d, ele);
    if (!de) return 0;
    *score = *(double*)dictGetVal(de);
    return 1;
}

// 添加或更新元素（ZADD/ZINCRBY 的核心）。返回 0 表示出错（结果为 NaN）。
int zsetAdd(robj* zobj, double score, sds ele, int in_flags, int* out_flags, double* newscore) {
    int incr = in_flags & ZADD_IN_INCR, nx = in_flags & ZADD_IN_NX, xx = in_flags & ZADD_IN_XX;
    int gt = in_flags & ZADD_IN_GT, lt = in_flags & ZADD_IN_LT;
    *out_flags = 0;
    if (std::isnan(score)) {
        *out_flags = ZADD_OUT_NAN;
        return 0;
    }
    if (zobj->encoding == OBJ_ENCODING_LISTPACK) {
        unsigned char* lp = (unsigned char*)zobj->ptr;
        double curscore;
        unsigned char* eptr = zzlFind(lp, ele, &curscore);
        if (eptr) {
            if (nx) {
                *out_flags |= ZADD_OUT_NOP;
                return 1;
            }
            if (incr) {
                score += curscore;
                if (std::isnan(score)) {
                    *out_flags |= ZADD_OUT_NAN;
                    return 0;
                }
            }
            if ((lt && score >= curscore) || (gt && score <= curscore)) {
                *out_flags |= ZADD_OUT_NOP;
                return 1;
            }
            if (newscore) *newscore = score;
            if (score != curscore) {
                lp = zzlDelete(lp, eptr);
                zobj->ptr = zzlInsert(lp, ele, score);
                *out_flags |= ZADD_OUT_UPDATED;
            }
            return 1;
        }
        if (xx) {
            *out_flags |= ZADD_OUT_NOP;
            return 1;
        }
        if ((long long)zsetLength(zobj) + 1 > server.zset_max_listpack_entries ||
            (long long)sdslen(ele) > server.zset_max_listpack_value) {
            zsetConvert(zobj);  // 落入下面的 skiplist 分支
        } else {
            zobj->ptr = zzlInsert(lp, ele, score);
            if (newscore) *newscore = score;
            *out_flags |= ZADD_OUT_ADDED;
            return 1;
        }
    }
    zset* zs = (zset*)zobj->ptr;
    dictEntry* de = dictFind(zs->d, ele);
    if (de) {
        if (nx) {
            *out_flags |= ZADD_OUT_NOP;
            return 1;
        }
        double curscore = *(double*)dictGetVal(de);
        if (incr) {
            score += curscore;
            if (std::isnan(score)) {
                *out_flags |= ZADD_OUT_NAN;
                return 0;
            }
        }
        if ((lt && score >= curscore) || (gt && score <= curscore)) {
            *out_flags |= ZADD_OUT_NOP;
            return 1;
        }
        if (newscore) *newscore = score;
        if (score != curscore) {
            zskiplistNode* node = zslUpdateScore(zs->zsl, curscore, (sds)dictGetKey(de), score);
            dictSetVal(zs->d, de, &node->score);  // 节点可能被重建，更新指针
            *out_flags |= ZADD_OUT_UPDATED;
        }
        return 1;
    }
    if (xx) {
        *out_flags |= ZADD_OUT_NOP;
        return 1;
    }
    sds e = sdsdup(ele);
    zskiplistNode* node = zslInsert(zs->zsl, score, e);
    dictAdd(zs->d, e, &node->score);
    if (newscore) *newscore = score;
    *out_flags |= ZADD_OUT_ADDED;
    return 1;
}

int zsetDel(robj* zobj, sds ele) {
    if (zobj->encoding == OBJ_ENCODING_LISTPACK) {
        unsigned char* eptr = zzlFind((unsigned char*)zobj->ptr, ele, nullptr);
        if (!eptr) return 0;
        zobj->ptr = zzlDelete((unsigned char*)zobj->ptr, eptr);
        return 1;
    }
    zset* zs = (zset*)zobj->ptr;
    dictEntry* de = dictFind(zs->d, ele);
    if (!de) return 0;
    double score = *(double*)dictGetVal(de);
    sds key = (sds)dictGetKey(de);
    dictDelete(zs->d, ele);           // dict 不释放 key
    zslDelete(zs->zsl, score, key, nullptr);  // 跳表释放节点与 ele
    return 1;
}

// 返回 0-based 排名，-1 表示不存在
long zsetRank(robj* zobj, sds ele, int reverse) {
    unsigned long llen = zsetLength(zobj);
    if (zobj->encoding == OBJ_ENCODING_LISTPACK) {
        unsigned char* lp = (unsigned char*)zobj->ptr;
        unsigned char* eptr = lpFirst(lp);
        long rank = 0;
        while (eptr) {
            if (lpCompare(eptr, (unsigned char*)ele, (uint32_t)sdslen(ele)))
                return reverse ? (long)llen - 1 - rank : rank;
            eptr = lpNext(lp, lpNext(lp, eptr));
            rank++;
        }
        return -1;
    }
    zset* zs = (zset*)zobj->ptr;
    dictEntry* de = dictFind(zs->d, ele);
    if (!de) return -1;
    unsigned long rank = zslGetRank(zs->zsl, *(double*)dictGetVal(de), (sds)dictGetKey(de));
    return reverse ? (long)(llen - rank) : (long)(rank - 1);
}

// 统一的 (ele, score) 有序快照。范围命令先确定区间再取元素。
struct ZItem {
    sds ele;
    double score;
};

// 取排名区间 [start, end]（0-based，已校正）的元素
static void zsetRangeByRank(robj* zobj, long start, long end, int reverse, std::vector<ZItem>& out) {
    long llen = (long)zsetLength(zobj);
    long n = end - start + 1;
    if (zobj->encoding == OBJ_ENCODING_LISTPACK) {
        unsigned char* lp = (unsigned char*)zobj->ptr;
        long idx = reverse ? llen - 1 - start : start;
        unsigned char* eptr = lpSeek(lp, idx * 2);
        while (n-- > 0 && eptr) {
            unsigned char* sptr = lpNext(lp, eptr);
            out.push_back({zzlGetSds(eptr), zzlGetScore(sptr)});
            eptr = reverse ? lpPrev(lp, eptr) : lpNext(lp, sptr);
            if (reverse && eptr) eptr = lpPrev(lp, eptr);
        }
        return;
    }
    zskiplist* zsl = ((zset*)zobj->ptr)->zsl;
    zskiplistNode* ln = zslGetElementByRank(zsl, reverse ? llen - start : start + 1);
    while (n-- > 0 && ln) {
        out.push_back({sdsdup(ln->ele), ln->score});
        ln = reverse ? ln->backward : ln->level[0].forward;
    }
}

// 取分数区间内的元素，支持 LIMIT offset count（count<0 表示不限）
static void zsetRangeByScore(robj* zobj, zrangespec* range, int reverse, long offset, long count,
                             std::vector<ZItem>& out) {
    if (zobj->encoding == OBJ_ENCODING_LISTPACK) {
        // listpack 规模小，直接线性扫描收集后再按方向截取
        unsigned char* lp = (unsigned char*)zobj->ptr;
        std::vector<unsigned char*> hits;
        for (unsigned char* eptr = lpFirst(lp); eptr; eptr = lpNext(lp, lpNext(lp, eptr))) {
            double s = zzlGetScore(lpNext(lp, eptr));
            if (zslValueGteMin(s, range) && zslValueLteMax(s, range)) hits.push_back(eptr);
        }
        long total = (long)hits.size();
        for (long i = offset; i < total && count != 0; i++, count--) {
            unsigned char* eptr = hits[reverse ? total - 1 - i : i];
            out.push_back({zzlGetSds(eptr), zzlGetScore(lpNext(lp, eptr))});
        }
        return;
    }
    zskiplist* zsl = ((zset*)zobj->ptr)->zsl;
    zskiplistNode* ln = reverse ? zslLastInRange(zsl, range) : zslFirstInRange(zsl, range);
    while (ln && offset-- > 0) ln = reverse ? ln->backward : ln->level[0].forward;
    while (ln && count != 0) {
        if (reverse ? !zslValueGteMin(ln->score, range) : !zslValueLteMax(ln->score, range)) break;
        out.push_back({sdsdup(ln->ele), ln->score});
        ln = reverse ? ln->backward : ln->level[0].forward;
        count--;
    }
}

static void replyItems(client* c, std::vector<ZItem>& items, int withscores) {
    addReplyArrayLen(c, (long)items.size() * (withscores ? 2 : 1));
    for (auto& it : items) {
        addReplyBulkSds(c, it.ele);  // 释放 ele
        if (withscores) addReplyDouble(c, it.score);
    }
}

// 解析 "1.5" / "(1.5" / "-inf" / "+inf"
static int zslParseRangeItem(robj* o, double* val, int* ex) {
    const char* s = (const char*)o->ptr;
    char* eptr;
    *ex = 0;
    if (s[0] == '(') {
        *ex = 1;
        s++;
    }
    *val = std::strtod(s, &eptr);
    return (*eptr == '\0' && !std::isnan(*val) && *s) ? C_OK : C_ERR;
}

static int zslParseRange(robj* min, robj* max, zrangespec* spec) {
    if (zslParseRangeItem(min, &spec->min, &spec->minex) != C_OK) return C_ERR;
    if (zslParseRangeItem(max, &spec->max, &spec->maxex) != C_OK) return C_ERR;
    return C_OK;
}

/* ------------------------- 命令 ------------------------- */

// ZADD key [NX|XX] [GT|LT] [CH] [INCR] score member [score member ...]
static void zaddGenericCommand(client* c, int flags) {
    int ch = 0, scoreidx = 2;
    while (scoreidx < c->argc) {
        const char* opt = (const char*)c->argv[scoreidx]->ptr;
        if (!strcasecmp(opt, "nx")) flags |= ZADD_IN_NX;
        else if (!strcasecmp(opt, "xx")) flags |= ZADD_IN_XX;
        else if (!strcasecmp(opt, "gt")) flags |= ZADD_IN_GT;
        else if (!strcasecmp(opt, "lt")) flags |= ZADD_IN_LT;
        else if (!strcasecmp(opt, "ch")) ch = 1;
        else if (!strcasecmp(opt, "incr")) flags |= ZADD_IN_INCR;
        else break;
        scoreidx++;
    }
    int incr = flags & ZADD_IN_INCR;
    int elements = c->argc - scoreidx;
    if (elements % 2 || elements == 0) {
        addReply(c, shared.syntaxerr);
        return;
    }
    elements /= 2;
    if ((flags & ZADD_IN_NX) && (flags & ZADD_IN_XX)) {
        addReplyError(c, "XX and NX options at the same time are not compatible");
        return;
    }
    if (((flags & ZADD_IN_GT) && (flags & ZADD_IN_LT)) ||
        ((flags & ZADD_IN_NX) && (flags & (ZADD_IN_GT | ZADD_IN_LT)))) {
        addReplyError(c, "GT, LT, and/or NX options at the same time are not compatible");
        return;
    }
    if (incr && elements > 1) {
        addReplyError(c, "INCR option supports a single increment-element pair");
        return;
    }
    // 先解析所有分数，保证出错时不做任何修改（原子性）
    std::vector<double> scores(elements);
    for (int j = 0; j < elements; j++)
        if (getDoubleFromObjectOrReply(c, c->argv[scoreidx + j * 2], &scores[j], nullptr) != C_OK) return;

    robj* zobj = lookupKeyWrite(c->db, c->argv[1]);
    if (checkType(c, zobj, OBJ_ZSET)) return;
    if (!zobj) {
        if (flags & ZADD_IN_XX) {
            if (incr) addReplyNull(c);
            else addReply(c, shared.czero);
            return;
        }
        zobj = zsetTypeCreate(elements, sdslen((sds)c->argv[scoreidx + 1]->ptr));
        dbAdd(c->db, c->argv[1], zobj);
    }
    int added = 0, updated = 0, processed = 0;
    double score = 0;
    for (int j = 0; j < elements; j++) {
        double newscore;
        int retflags;
        sds ele = (sds)c->argv[scoreidx + 1 + j * 2]->ptr;
        if (!zsetAdd(zobj, scores[j], ele, flags, &retflags, &newscore)) {
            addReplyError(c, "resulting score is not a number (NaN)");
            goto cleanup;
        }
        if (retflags & ZADD_OUT_ADDED) added++;
        if (retflags & ZADD_OUT_UPDATED) updated++;
        if (!(retflags & ZADD_OUT_NOP)) processed++;
        score = newscore;
    }
    if (incr) {
        if (processed) addReplyDouble(c, score);
        else addReplyNull(c);
    } else {
        addReplyLongLong(c, ch ? added + updated : added);
    }
cleanup:
    if (zsetLength(zobj) == 0) dbDelete(c->db, c->argv[1]);
    if (added || updated) {
        signalModifiedKey(c, c->db, c->argv[1]);
        server.dirty += added + updated;
    }
}

void zaddCommand(client* c) { zaddGenericCommand(c, 0); }
void zincrbyCommand(client* c) { zaddGenericCommand(c, ZADD_IN_INCR); }

void zremCommand(client* c) {
    robj* zobj = lookupKeyWriteOrReply(c, c->argv[1], shared.czero);
    if (!zobj || checkType(c, zobj, OBJ_ZSET)) return;
    int deleted = 0;
    for (int j = 2; j < c->argc; j++) {
        if (zsetDel(zobj, (sds)c->argv[j]->ptr)) deleted++;
        if (zsetLength(zobj) == 0) {
            dbDelete(c->db, c->argv[1]);
            break;
        }
    }
    if (deleted) {
        signalModifiedKey(c, c->db, c->argv[1]);
        server.dirty += deleted;
    }
    addReplyLongLong(c, deleted);
}

void zcardCommand(client* c) {
    robj* zobj = lookupKeyReadOrReply(c, c->argv[1], shared.czero);
    if (!zobj || checkType(c, zobj, OBJ_ZSET)) return;
    addReplyLongLong(c, (long long)zsetLength(zobj));
}

void zscoreCommand(client* c) {
    robj* zobj = lookupKeyReadOrReply(c, c->argv[1], shared.null_bulk);
    if (!zobj || checkType(c, zobj, OBJ_ZSET)) return;
    double score;
    if (zsetScore(zobj, (sds)c->argv[2]->ptr, &score)) addReplyDouble(c, score);
    else addReplyNull(c);
}

void zmscoreCommand(client* c) {
    robj* zobj = lookupKeyRead(c->db, c->argv[1]);
    if (checkType(c, zobj, OBJ_ZSET)) return;
    addReplyArrayLen(c, c->argc - 2);
    for (int j = 2; j < c->argc; j++) {
        double score;
        if (zobj && zsetScore(zobj, (sds)c->argv[j]->ptr, &score)) addReplyDouble(c, score);
        else addReplyNull(c);
    }
}

static void zrankGenericCommand(client* c, int reverse) {
    robj* zobj = lookupKeyReadOrReply(c, c->argv[1], shared.null_bulk);
    if (!zobj || checkType(c, zobj, OBJ_ZSET)) return;
    long rank = zsetRank(zobj, (sds)c->argv[2]->ptr, reverse);
    if (rank >= 0) addReplyLongLong(c, rank);
    else addReplyNull(c);
}

void zrankCommand(client* c) { zrankGenericCommand(c, 0); }
void zrevrankCommand(client* c) { zrankGenericCommand(c, 1); }

// ZRANGE key start stop [WITHSCORES] / ZREVRANGE
static void zrangeGenericCommand(client* c, int reverse) {
    int withscores = 0;
    if (c->argc == 5 && !strcasecmp((const char*)c->argv[4]->ptr, "withscores")) withscores = 1;
    else if (c->argc != 4) {
        addReply(c, shared.syntaxerr);
        return;
    }
    long start, end;
    if (getLongFromObjectOrReply(c, c->argv[2], &start, nullptr) != C_OK ||
        getLongFromObjectOrReply(c, c->argv[3], &end, nullptr) != C_OK)
        return;
    robj* zobj = lookupKeyReadOrReply(c, c->argv[1], shared.emptyarray);
    if (!zobj || checkType(c, zobj, OBJ_ZSET)) return;
    long llen = (long)zsetLength(zobj);
    if (start < 0) start += llen;
    if (end < 0) end += llen;
    if (start < 0) start = 0;
    if (start > end || start >= llen) {
        addReply(c, shared.emptyarray);
        return;
    }
    if (end >= llen) end = llen - 1;
    std::vector<ZItem> items;
    zsetRangeByRank(zobj, start, end, reverse, items);
    replyItems(c, items, withscores);
}

void zrangeCommand(client* c) { zrangeGenericCommand(c, 0); }
void zrevrangeCommand(client* c) { zrangeGenericCommand(c, 1); }

// ZRANGEBYSCORE key min max [WITHSCORES] [LIMIT offset count]；ZREVRANGEBYSCORE key max min ...
static void zrangebyscoreGenericCommand(client* c, int reverse) {
    zrangespec range;
    robj* minobj = c->argv[reverse ? 3 : 2];
    robj* maxobj = c->argv[reverse ? 2 : 3];
    if (zslParseRange(minobj, maxobj, &range) != C_OK) {
        addReplyError(c, "min or max is not a float");
        return;
    }
    int withscores = 0;
    long offset = 0, limit = -1;
    for (int j = 4; j < c->argc; j++) {
        const char* opt = (const char*)c->argv[j]->ptr;
        if (!strcasecmp(opt, "withscores")) {
            withscores = 1;
        } else if (!strcasecmp(opt, "limit") && j + 2 < c->argc) {
            if (getLongFromObjectOrReply(c, c->argv[j + 1], &offset, nullptr) != C_OK ||
                getLongFromObjectOrReply(c, c->argv[j + 2], &limit, nullptr) != C_OK)
                return;
            j += 2;
        } else {
            addReply(c, shared.syntaxerr);
            return;
        }
    }
    robj* zobj = lookupKeyReadOrReply(c, c->argv[1], shared.emptyarray);
    if (!zobj || checkType(c, zobj, OBJ_ZSET)) return;
    if (offset < 0) {
        addReply(c, shared.emptyarray);
        return;
    }
    std::vector<ZItem> items;
    zsetRangeByScore(zobj, &range, reverse, offset, limit, items);
    replyItems(c, items, withscores);
}

void zrangebyscoreCommand(client* c) { zrangebyscoreGenericCommand(c, 0); }
void zrevrangebyscoreCommand(client* c) { zrangebyscoreGenericCommand(c, 1); }

// ZCOUNT key min max：skiplist 下用两次排名查询相减，O(log n)
void zcountCommand(client* c) {
    zrangespec range;
    if (zslParseRange(c->argv[2], c->argv[3], &range) != C_OK) {
        addReplyError(c, "min or max is not a float");
        return;
    }
    robj* zobj = lookupKeyReadOrReply(c, c->argv[1], shared.czero);
    if (!zobj || checkType(c, zobj, OBJ_ZSET)) return;
    long long count = 0;
    if (zobj->encoding == OBJ_ENCODING_LISTPACK) {
        std::vector<ZItem> items;
        zsetRangeByScore(zobj, &range, 0, 0, -1, items);
        count = (long long)items.size();
        for (auto& it : items) sdsfree(it.ele);
    } else {
        zskiplist* zsl = ((zset*)zobj->ptr)->zsl;
        zskiplistNode* first = zslFirstInRange(zsl, &range);
        if (first) {
            zskiplistNode* last = zslLastInRange(zsl, &range);
            count = (long long)(zslGetRank(zsl, last->score, last->ele) - zslGetRank(zsl, first->score, first->ele) + 1);
        }
    }
    addReplyLongLong(c, count);
}

// ZPOPMIN/ZPOPMAX key [count]
static void zpopGenericCommand(client* c, int reverse) {
    long count = 1;
    if (c->argc > 3) {
        addReply(c, shared.syntaxerr);
        return;
    }
    if (c->argc == 3 && getPositiveLongFromObjectOrReply(c, c->argv[2], &count, nullptr) != C_OK) return;
    robj* zobj = lookupKeyWriteOrReply(c, c->argv[1], shared.emptyarray);
    if (!zobj || checkType(c, zobj, OBJ_ZSET)) return;
    long llen = (long)zsetLength(zobj);
    if (count > llen) count = llen;
    std::vector<ZItem> items;
    if (count > 0) zsetRangeByRank(zobj, 0, count - 1, reverse, items);
    for (auto& it : items) zsetDel(zobj, it.ele);
    if (zsetLength(zobj) == 0) dbDelete(c->db, c->argv[1]);
    if (!items.empty()) {
        signalModifiedKey(c, c->db, c->argv[1]);
        server.dirty += (long long)items.size();
    }
    replyItems(c, items, 1);
}

void zpopminCommand(client* c) { zpopGenericCommand(c, 0); }
void zpopmaxCommand(client* c) { zpopGenericCommand(c, 1); }

}  // namespace mredis
