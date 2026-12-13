// aof.cpp：AOF（Append Only File）持久化
//
// 思路：把每条"改变了数据"的写命令按 RESP 协议格式追加到文件末尾，重启时像客户端一样重放。
//   call() → propagate() → feedAppendOnlyFile()：命令追加到内存中的 server.aof_buf
//   beforeSleep() → flushAppendOnlyFile()：在给客户端回复之前，把 aof_buf 写入文件，并按策略 fsync
//
// 为保证重放结果确定，非确定/相对时间的命令在传播前被改写：
//   EXPIRE/SETEX/SET EX → PEXPIREAT/SET PXAT（绝对时间）；SPOP → SREM；过期删除 → DEL。
//
// 简化：Redis 7 使用 multi-part AOF（manifest + base RDB + incr AOF），重写由 fork 子进程完成；
// 本项目采用 Redis 6 之前的单文件格式，BGREWRITEAOF 同步执行（Windows 无 fork）。
#include "aof.h"

#include <cerrno>
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#ifdef _WIN32
#include <io.h>
#else
#include <unistd.h>
#endif

namespace mredis {

static int fsyncFile(FILE* fp) {
    std::fflush(fp);
#ifdef _WIN32
    return _commit(_fileno(fp));
#else
    return fsync(fileno(fp));
#endif
}

std::string aofFullPath() {
    if (server.dir.empty() || server.dir == ".") return server.aof_filename;
    return server.dir + "/" + server.aof_filename;
}

/* ------------------------- 追加 ------------------------- */

// 把命令编码为 RESP 数组：*<argc>\r\n$<len>\r\n<arg>\r\n...
sds catAppendOnlyGenericCommand(sds dst, int argc, robj** argv) {
    dst = sdscatprintf(dst, "*%d\r\n", argc);
    for (int j = 0; j < argc; j++) {
        char buf[32];
        const char* s;
        size_t len;
        s = objectGetStringView(argv[j], buf, sizeof(buf), &len);
        dst = sdscatprintf(dst, "$%zu\r\n", len);
        dst = sdscatlen(dst, s, len);
        dst = sdscatlen(dst, "\r\n", 2);
    }
    return dst;
}

void feedAppendOnlyFile(int dictid, robj** argv, int argc) {
    // 与上一条命令不在同一个库时先补一条 SELECT
    if (dictid != server.aof_selected_db) {
        char seldb[16];
        std::snprintf(seldb, sizeof(seldb), "%d", dictid);
        server.aof_buf = sdscatprintf(server.aof_buf, "*2\r\n$6\r\nSELECT\r\n$%zu\r\n%s\r\n", std::strlen(seldb), seldb);
        server.aof_selected_db = dictid;
    }
    server.aof_buf = catAppendOnlyGenericCommand(server.aof_buf, argc, argv);
}

// 命令传播的统一入口（Redis 中还会传播给从节点，本项目只有 AOF）
void propagate(int dbid, robj** argv, int argc) {
    if (server.aof_enabled && server.aof_fp && !server.loading) feedAppendOnlyFile(dbid, argv, argc);
}

void propagateDeletion(redisDb* db, robj* key) {
    robj* argv[2] = {shared.del, key};
    propagate(db->id, argv, 2);
}

// force=1 时无条件写出并（按策略）fsync，用于关闭/测试
void flushAppendOnlyFile(int force) {
    if (!server.aof_fp) return;
    if (sdslen(server.aof_buf) > 0) {
        size_t n = std::fwrite(server.aof_buf, 1, sdslen(server.aof_buf), server.aof_fp);
        if (n != sdslen(server.aof_buf)) {
            serverLog(LL_WARNING, "Error writing to the AOF file: %s", std::strerror(errno));
            return;  // 保留缓冲，下次重试
        }
        std::fflush(server.aof_fp);  // 进入内核页缓存（相当于 write(2)）
        server.aof_current_size += (long long)n;
        sdsclear(server.aof_buf);
    }
    // fsync 策略：always 每次都刷盘；everysec 每秒一次（Redis 放在后台 bio 线程做，这里同步执行）；no 交给操作系统
    if (server.aof_fsync == AOF_FSYNC_ALWAYS ||
        (server.aof_fsync == AOF_FSYNC_EVERYSEC && (force || server.mstime - server.aof_last_fsync >= 1000))) {
        fsyncFile(server.aof_fp);
        server.aof_last_fsync = server.mstime;
    }
}

/* ------------------------- 加载 ------------------------- */

// 用一个伪客户端重放 AOF 中的命令：按 64KB 分块读入，逐条解析并走正常的命令执行路径。
// 自己记录"最后一条完整命令的结束位置"，以便在文件尾部不完整时精确截断。
int loadAppendOnlyFile(const char* filename) {
    FILE* fp = std::fopen(filename, "rb");
    if (!fp) return C_ERR;
    client* fake = createClient(-1);
    server.loading = 1;
    long long valid_bytes = 0;  // 已完整执行的命令占用的字节数
    int ret = C_OK;
    bool incomplete = false;
    sds buf = sdsempty();
    char chunk[65536];
    size_t n;
    while ((n = std::fread(chunk, 1, sizeof(chunk), fp)) > 0) {
        buf = sdscatlen(buf, chunk, n);
        size_t pos = 0;
        while (pos < sdslen(buf)) {
            size_t start = pos;
            RespParseResult r = respParseCommand(&fake->parser, buf, &pos);
            if (r == RESP_PARSE_INCOMPLETE) {
                // 丢弃半条命令的解析状态，等读入更多数据后从命令起点重新解析
                fake->parser.reset();
                pos = start;
                break;
            }
            if (r == RESP_PARSE_ERR) {
                serverLog(LL_WARNING, "Bad file format reading the append only file");
                ret = C_ERR;
                break;
            }
            valid_bytes += (long long)(pos - start);
            if (fake->parser.argv.empty()) continue;
            processCommandArgs(fake, fake->parser.argv);
            sdsclear(fake->reply);  // 伪客户端的回复没有意义，及时丢弃
        }
        if (ret != C_OK) break;
        sdsrange(buf, (ptrdiff_t)pos, -1);
    }
    incomplete = ret == C_OK && sdslen(buf) > 0;
    sdsfree(buf);
    std::fclose(fp);
    if (incomplete) {
        // 末尾是不完整的命令（例如写到一半宕机）：与 aof-load-truncated yes 一样截断后继续
        serverLog(LL_WARNING, "AOF loaded anyway because aof-load-truncated is enabled, truncating to %lld bytes",
                  valid_bytes);
        std::error_code ec;
        std::filesystem::resize_file(filename, (uintmax_t)valid_bytes, ec);
    }
    server.loading = 0;
    freeClient(fake);
    return ret;
}

/* ------------------------- 重写 ------------------------- */

// 每条批量命令最多携带的元素数（与 Redis AOF_REWRITE_ITEMS_PER_CMD 一致）
#define AOF_REWRITE_ITEMS_PER_CMD 64

static sds lpEntrySds(unsigned char* p) {
    unsigned int len;
    long long v;
    unsigned char* s = lpGetValue(p, &len, &v);
    return s ? sdsnewlen(s, len) : sdsfromlonglong(v);
}

// 把元素以 "CMD key e1 e2 ..." 的形式分批写出
static sds emitBatched(sds out, const char* cmd, sds key, std::vector<sds>& items, int per_item) {
    size_t i = 0;
    while (i < items.size()) {
        size_t batch = std::min(items.size() - i, (size_t)AOF_REWRITE_ITEMS_PER_CMD * per_item);
        out = sdscatprintf(out, "*%zu\r\n$%zu\r\n%s\r\n$%zu\r\n", batch + 2, std::strlen(cmd), cmd, sdslen(key));
        out = sdscatlen(out, key, sdslen(key));
        out = sdscatlen(out, "\r\n", 2);
        for (size_t j = i; j < i + batch; j++) {
            out = sdscatprintf(out, "$%zu\r\n", sdslen(items[j]));
            out = sdscatlen(out, items[j], sdslen(items[j]));
            out = sdscatlen(out, "\r\n", 2);
        }
        i += batch;
    }
    for (sds s : items) sdsfree(s);
    items.clear();
    return out;
}

// 根据当前数据生成"最短"的命令序列：一个键只需一条（或几条批量）命令
static sds rewriteObject(sds out, sds key, robj* o) {
    std::vector<sds> items;
    switch (o->type) {
    case OBJ_STRING: {
        char buf[32];
        size_t len;
        const char* s = objectGetStringView(o, buf, sizeof(buf), &len);
        items.push_back(sdsnewlen(s, len));
        return emitBatched(out, "SET", key, items, 1);
    }
    case OBJ_LIST:
        if (o->encoding == OBJ_ENCODING_LISTPACK) {
            unsigned char* lp = (unsigned char*)o->ptr;
            for (unsigned char* p = lpFirst(lp); p; p = lpNext(lp, p)) items.push_back(lpEntrySds(p));
        } else {
            listIter li;
            listRewind((list*)o->ptr, &li);
            listNode* ln;
            while ((ln = listNext(&li))) items.push_back(sdsdup((sds)listNodeValue(ln)));
        }
        return emitBatched(out, "RPUSH", key, items, 1);
    case OBJ_SET:
        if (o->encoding == OBJ_ENCODING_INTSET) {
            intset* is = (intset*)o->ptr;
            int64_t v;
            for (uint32_t i = 0; intsetGet(is, i, &v); i++) items.push_back(sdsfromlonglong(v));
        } else if (o->encoding == OBJ_ENCODING_LISTPACK) {
            unsigned char* lp = (unsigned char*)o->ptr;
            for (unsigned char* p = lpFirst(lp); p; p = lpNext(lp, p)) items.push_back(lpEntrySds(p));
        } else {
            dictIterator* di = dictGetIterator((dict*)o->ptr);
            dictEntry* de;
            while ((de = dictNext(di))) items.push_back(sdsdup((sds)dictGetKey(de)));
            dictReleaseIterator(di);
        }
        return emitBatched(out, "SADD", key, items, 1);
    case OBJ_HASH:
        if (o->encoding == OBJ_ENCODING_LISTPACK) {
            unsigned char* lp = (unsigned char*)o->ptr;
            for (unsigned char* p = lpFirst(lp); p; p = lpNext(lp, p)) items.push_back(lpEntrySds(p));
        } else {
            dictIterator* di = dictGetIterator((dict*)o->ptr);
            dictEntry* de;
            while ((de = dictNext(di))) {
                items.push_back(sdsdup((sds)dictGetKey(de)));
                items.push_back(sdsdup((sds)dictGetVal(de)));
            }
            dictReleaseIterator(di);
        }
        return emitBatched(out, "HSET", key, items, 2);
    case OBJ_ZSET:
        // ZADD 的参数顺序是 score member，与存储顺序相反
        if (o->encoding == OBJ_ENCODING_LISTPACK) {
            unsigned char* lp = (unsigned char*)o->ptr;
            for (unsigned char* p = lpFirst(lp); p; p = lpNext(lp, lpNext(lp, p))) {
                items.push_back(lpEntrySds(lpNext(lp, p)));
                items.push_back(lpEntrySds(p));
            }
        } else {
            for (zskiplistNode* ln = ((zset*)o->ptr)->zsl->header->level[0].forward; ln; ln = ln->level[0].forward) {
                char buf[128];
                int len = d2string(buf, sizeof(buf), ln->score);
                items.push_back(sdsnewlen(buf, len));
                items.push_back(sdsdup(ln->ele));
            }
        }
        return emitBatched(out, "ZADD", key, items, 2);
    }
    return out;
}

int rewriteAppendOnlyFile(const char* filename) {
    std::string tmpfile = std::string(filename) + ".rewrite.tmp";
    FILE* fp = std::fopen(tmpfile.c_str(), "wb");
    if (!fp) {
        serverLog(LL_WARNING, "Opening the temp file for AOF rewrite failed: %s", std::strerror(errno));
        return C_ERR;
    }
    sds out = sdsempty();
    bool ok = true;
    long long now = mstime();
    for (int j = 0; j < server.dbnum && ok; j++) {
        redisDb* db = &server.db[j];
        if (dictSize(db->dict) == 0) continue;
        out = sdscatprintf(out, "*2\r\n$6\r\nSELECT\r\n$%d\r\n%d\r\n", j < 10 ? 1 : 2, j);
        dictIterator* di = dictGetSafeIterator(db->dict);
        dictEntry* de;
        while ((de = dictNext(di))) {
            sds key = (sds)dictGetKey(de);
            robj keyobj;
            keyobj.type = OBJ_STRING;
            keyobj.encoding = OBJ_ENCODING_RAW;
            keyobj.refcount = 1;
            keyobj.ptr = key;
            long long expire = getExpire(db, &keyobj);
            if (expire != -1 && expire < now) continue;  // 已过期的键不必写入
            out = rewriteObject(out, key, (robj*)dictGetVal(de));
            if (expire != -1) {
                char ts[32];
                int tslen = ll2string(ts, sizeof(ts), expire);
                out = sdscatprintf(out, "*3\r\n$9\r\nPEXPIREAT\r\n$%zu\r\n", sdslen(key));
                out = sdscatlen(out, key, sdslen(key));
                out = sdscatprintf(out, "\r\n$%d\r\n%s\r\n", tslen, ts);
            }
            // 分块写出，避免整个数据集都堆在内存中
            if (sdslen(out) > 1024 * 1024) {
                ok = std::fwrite(out, 1, sdslen(out), fp) == sdslen(out);
                sdsclear(out);
            }
        }
        dictReleaseIterator(di);
    }
    if (ok && sdslen(out)) ok = std::fwrite(out, 1, sdslen(out), fp) == sdslen(out);
    sdsfree(out);
    if (ok) ok = fsyncFile(fp) == 0;
    std::fclose(fp);
    if (!ok) {
        std::remove(tmpfile.c_str());
        serverLog(LL_WARNING, "Error writing the rewritten AOF file");
        return C_ERR;
    }
    // 关闭旧文件句柄 → 用新文件替换 → 重新以追加方式打开
    bool reopen = server.aof_fp != nullptr;
    if (reopen) {
        flushAppendOnlyFile(1);
        std::fclose(server.aof_fp);
        server.aof_fp = nullptr;
    }
    std::remove(filename);
    if (std::rename(tmpfile.c_str(), filename) != 0) {
        serverLog(LL_WARNING, "Error renaming the rewritten AOF file");
        return C_ERR;
    }
    std::error_code ec;
    server.aof_current_size = (long long)std::filesystem::file_size(filename, ec);
    server.aof_rewrite_base_size = server.aof_current_size;
    if (reopen) {
        server.aof_fp = std::fopen(filename, "ab");
        server.aof_selected_db = -1;  // 新文件需要重新写 SELECT
    }
    serverLog(LL_NOTICE, "AOF rewrite terminated with success");
    return C_OK;
}

/* ------------------------- 开关 ------------------------- */

// CONFIG SET appendonly yes：先用当前数据集生成一个完整的 AOF，再开始追加
int startAppendOnly() {
    std::string path = aofFullPath();
    if (rewriteAppendOnlyFile(path.c_str()) != C_OK) return C_ERR;
    server.aof_fp = std::fopen(path.c_str(), "ab");
    if (!server.aof_fp) return C_ERR;
    server.aof_selected_db = -1;
    sdsclear(server.aof_buf);
    server.aof_last_fsync = server.mstime;
    return C_OK;
}

void stopAppendOnly() {
    if (!server.aof_fp) return;
    flushAppendOnlyFile(1);
    std::fclose(server.aof_fp);
    server.aof_fp = nullptr;
    sdsclear(server.aof_buf);
}

// 启动时：数据已加载完毕，打开（或基于当前数据创建）AOF 文件
int openAppendOnlyFileOnStartup() {
    if (!server.aof_enabled) return C_OK;
    std::string path = aofFullPath();
    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) return startAppendOnly();
    server.aof_fp = std::fopen(path.c_str(), "ab");
    if (!server.aof_fp) return C_ERR;
    server.aof_current_size = (long long)std::filesystem::file_size(path, ec);
    server.aof_rewrite_base_size = server.aof_current_size;
    server.aof_selected_db = -1;
    return C_OK;
}

// serverCron 中调用：文件相对上次重写增长超过 auto-aof-rewrite-percentage 时自动重写
void aofCron() {
    if (!server.aof_fp) return;
    flushAppendOnlyFile(0);
    if (server.aof_rewrite_perc && server.aof_current_size > server.aof_rewrite_min_size) {
        long long base = server.aof_rewrite_base_size ? server.aof_rewrite_base_size : 1;
        long long growth = (server.aof_current_size * 100 / base) - 100;
        if (growth >= server.aof_rewrite_perc) {
            serverLog(LL_NOTICE, "Starting automatic rewriting of AOF on %lld%% growth", growth);
            rewriteAppendOnlyFile(aofFullPath().c_str());
        }
    }
}

void bgrewriteaofCommand(client* c) {
    if (rewriteAppendOnlyFile(aofFullPath().c_str()) == C_OK)
        addReplyStatus(c, "Background append only file rewriting started");
    else
        addReplyError(c, "ERR rewriting the AOF");
}

}  // namespace mredis
