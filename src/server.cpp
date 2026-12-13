// server：全局状态、命令表、命令分发、定时任务、配置与基础命令（对应 Redis server.c / config.c）
#include "anet.h"  // Windows 下必须先于其它头文件包含 winsock2.h

#include <cctype>
#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "aof.h"
#include "rdb.h"
#include "server.h"
#include "version.h"
#include "zmalloc.h"

namespace mredis {

redisServer server;
sharedObjectsStruct shared;

/* ------------------------- 日志 ------------------------- */

void serverLog(int level, const char* fmt, ...) {
    if (level < server.verbosity) return;
    static const char marks[] = ".-*#";
    char msg[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    time_t now = time(nullptr);
    char tbuf[64];
    strftime(tbuf, sizeof(tbuf), "%d %b %Y %H:%M:%S", localtime(&now));
    fprintf(stderr, "%s %c %s\n", tbuf, marks[level & 3], msg);
}

/* ------------------------- 共享对象 ------------------------- */

static robj* makeShared(const char* s) { return makeObjectShared(createRawStringObject(s, strlen(s))); }

// 预先构造常用回复（Redis 的 createSharedObjects）。共享对象 refcount 为 INT_MAX，永不释放
static void createSharedObjects() {
    shared.crlf = makeShared("\r\n");
    shared.ok = makeShared("+OK\r\n");
    shared.err = makeShared("-ERR\r\n");
    shared.emptybulk = makeShared("$0\r\n\r\n");
    shared.czero = makeShared(":0\r\n");
    shared.cone = makeShared(":1\r\n");
    shared.pong = makeShared("+PONG\r\n");
    shared.queued = makeShared("+QUEUED\r\n");
    shared.null_bulk = makeShared("$-1\r\n");
    shared.null_array = makeShared("*-1\r\n");
    shared.emptyarray = makeShared("*0\r\n");
    shared.wrongtypeerr = makeShared("-WRONGTYPE Operation against a key holding the wrong kind of value\r\n");
    shared.nokeyerr = makeShared("-ERR no such key\r\n");
    shared.syntaxerr = makeShared("-ERR syntax error\r\n");
    shared.outofrangeerr = makeShared("-ERR index out of range\r\n");
    shared.noautherr = makeShared("-NOAUTH Authentication required.\r\n");
    shared.oomerr = makeShared("-OOM command not allowed when used memory > 'maxmemory'.\r\n");
    shared.execaborterr = makeShared("-EXECABORT Transaction discarded because of previous errors.\r\n");
    shared.noscripterr = makeShared("-NOSCRIPT No matching script.\r\n");
    shared.messagebulk = makeShared("$7\r\nmessage\r\n");
    shared.pmessagebulk = makeShared("$8\r\npmessage\r\n");
    shared.subscribebulk = makeShared("$9\r\nsubscribe\r\n");
    shared.unsubscribebulk = makeShared("$11\r\nunsubscribe\r\n");
    shared.psubscribebulk = makeShared("$10\r\npsubscribe\r\n");
    shared.punsubscribebulk = makeShared("$12\r\npunsubscribe\r\n");
    shared.del = makeShared("DEL");
    shared.unlink = makeShared("UNLINK");
    shared.rpop = makeShared("RPOP");
    shared.lpop = makeShared("LPOP");
    shared.lpush = makeShared("LPUSH");
    shared.rpush = makeShared("RPUSH");
    shared.pexpireat = makeShared("PEXPIREAT");
    shared.set = makeShared("SET");
    char buf[64];
    for (int j = 0; j < 16; j++) {
        snprintf(buf, sizeof(buf), "%d", j);
        shared.select[j] = makeShared(buf);
    }
    for (int j = 0; j < 32; j++) {
        snprintf(buf, sizeof(buf), "*%d\r\n", j);
        shared.mbulkhdr[j] = makeShared(buf);
        snprintf(buf, sizeof(buf), "$%d\r\n", j);
        shared.bulkhdr[j] = makeShared(buf);
    }
    createSharedIntegers();
}

/* ------------------------- 命令表 ------------------------- */

// 与 Redis 7 之前的 redisCommandTable 一样：名字、实现、arity、标志
static redisCommand redisCommandTable[] = {
    {"ping", pingCommand, -1, CMD_FAST | CMD_ALLOW_IN_SUBSCRIBE, 0, 0},
    {"echo", echoCommand, 2, CMD_FAST, 0, 0},
    {"command", commandCommand, -1, 0, 0, 0},
    {"info", infoCommand, -1, 0, 0, 0},
    {"config", configCommand, -2, CMD_ADMIN, 0, 0},
    {"client", clientCommand, -2, CMD_ADMIN, 0, 0},
    {"quit", quitCommand, -1, CMD_FAST | CMD_ALLOW_IN_SUBSCRIBE, 0, 0},
    {"shutdown", shutdownCommand, -1, CMD_ADMIN | CMD_NO_MULTI, 0, 0},
    {"time", timeCommand, 1, CMD_FAST, 0, 0},
    // rdb.cpp
    {"save", saveCommand, 1, CMD_ADMIN | CMD_NO_MULTI, 0, 0},
    {"bgsave", bgsaveCommand, -1, CMD_ADMIN, 0, 0},
    // aof.cpp
    {"bgrewriteaof", bgrewriteaofCommand, 1, CMD_ADMIN | CMD_NO_MULTI, 0, 0},
    {"lastsave", lastsaveCommand, 1, CMD_FAST, 0, 0},
    {"debug", debugCommand, -2, CMD_ADMIN, 0, 0},
    // db.cpp
    {"del", delCommand, -2, CMD_WRITE, 0, 0},
    {"unlink", delCommand, -2, CMD_WRITE | CMD_FAST, 0, 0},
    {"exists", existsCommand, -2, CMD_READONLY | CMD_FAST, 0, 0},
    {"select", selectCommand, 2, CMD_FAST, 0, 0},
    {"dbsize", dbsizeCommand, 1, CMD_READONLY | CMD_FAST, 0, 0},
    {"flushdb", flushdbCommand, -1, CMD_WRITE, 0, 0},
    {"flushall", flushallCommand, -1, CMD_WRITE, 0, 0},
    {"keys", keysCommand, 2, CMD_READONLY, 0, 0},
    {"scan", scanCommand, -2, CMD_READONLY, 0, 0},
    {"type", typeCommand, 2, CMD_READONLY | CMD_FAST, 0, 0},
    {"rename", renameCommand, 3, CMD_WRITE, 0, 0},
    {"renamenx", renamenxCommand, 3, CMD_WRITE | CMD_FAST, 0, 0},
    {"randomkey", randomkeyCommand, 1, CMD_READONLY, 0, 0},
    {"object", objectCommand, -2, CMD_READONLY, 0, 0},
    // t_string.cpp
    {"set", setCommand, -3, CMD_WRITE | CMD_DENYOOM, 0, 0},
    {"setnx", setnxCommand, 3, CMD_WRITE | CMD_DENYOOM | CMD_FAST, 0, 0},
    {"get", getCommand, 2, CMD_READONLY | CMD_FAST, 0, 0},
    {"getdel", getdelCommand, 2, CMD_WRITE | CMD_FAST, 0, 0},
    {"getset", getsetCommand, 3, CMD_WRITE | CMD_DENYOOM | CMD_FAST, 0, 0},
    {"mset", msetCommand, -3, CMD_WRITE | CMD_DENYOOM, 0, 0},
    {"msetnx", msetnxCommand, -3, CMD_WRITE | CMD_DENYOOM, 0, 0},
    {"mget", mgetCommand, -2, CMD_READONLY | CMD_FAST, 0, 0},
    {"append", appendCommand, 3, CMD_WRITE | CMD_DENYOOM | CMD_FAST, 0, 0},
    {"strlen", strlenCommand, 2, CMD_READONLY | CMD_FAST, 0, 0},
    {"incr", incrCommand, 2, CMD_WRITE | CMD_DENYOOM | CMD_FAST, 0, 0},
    {"decr", decrCommand, 2, CMD_WRITE | CMD_DENYOOM | CMD_FAST, 0, 0},
    {"incrby", incrbyCommand, 3, CMD_WRITE | CMD_DENYOOM | CMD_FAST, 0, 0},
    {"decrby", decrbyCommand, 3, CMD_WRITE | CMD_DENYOOM | CMD_FAST, 0, 0},
    {"incrbyfloat", incrbyfloatCommand, 3, CMD_WRITE | CMD_DENYOOM | CMD_FAST, 0, 0},
    {"getrange", getrangeCommand, 4, CMD_READONLY, 0, 0},
    {"setrange", setrangeCommand, 4, CMD_WRITE | CMD_DENYOOM, 0, 0},
    {"setex", setexCommand, 4, CMD_WRITE | CMD_DENYOOM, 0, 0},
    {"psetex", psetexCommand, 4, CMD_WRITE | CMD_DENYOOM, 0, 0},
    {"getex", getexCommand, -2, CMD_WRITE | CMD_FAST, 0, 0},
    // expire.cpp
    {"expire", expireCommand, -3, CMD_WRITE | CMD_FAST, 0, 0},
    {"pexpire", pexpireCommand, -3, CMD_WRITE | CMD_FAST, 0, 0},
    {"expireat", expireatCommand, -3, CMD_WRITE | CMD_FAST, 0, 0},
    {"pexpireat", pexpireatCommand, -3, CMD_WRITE | CMD_FAST, 0, 0},
    {"ttl", ttlCommand, 2, CMD_READONLY | CMD_FAST, 0, 0},
    {"pttl", pttlCommand, 2, CMD_READONLY | CMD_FAST, 0, 0},
    {"expiretime", expiretimeCommand, 2, CMD_READONLY | CMD_FAST, 0, 0},
    {"pexpiretime", pexpiretimeCommand, 2, CMD_READONLY | CMD_FAST, 0, 0},
    {"persist", persistCommand, 2, CMD_WRITE | CMD_FAST, 0, 0},
    // t_list.cpp
    {"lpush", lpushCommand, -3, CMD_WRITE | CMD_DENYOOM | CMD_FAST, 0, 0},
    {"rpush", rpushCommand, -3, CMD_WRITE | CMD_DENYOOM | CMD_FAST, 0, 0},
    {"lpushx", lpushxCommand, -3, CMD_WRITE | CMD_DENYOOM | CMD_FAST, 0, 0},
    {"rpushx", rpushxCommand, -3, CMD_WRITE | CMD_DENYOOM | CMD_FAST, 0, 0},
    {"lpop", lpopCommand, -2, CMD_WRITE | CMD_FAST, 0, 0},
    {"rpop", rpopCommand, -2, CMD_WRITE | CMD_FAST, 0, 0},
    {"llen", llenCommand, 2, CMD_READONLY | CMD_FAST, 0, 0},
    {"lrange", lrangeCommand, 4, CMD_READONLY, 0, 0},
    {"lindex", lindexCommand, 3, CMD_READONLY, 0, 0},
    {"lset", lsetCommand, 4, CMD_WRITE | CMD_DENYOOM, 0, 0},
    {"lrem", lremCommand, 4, CMD_WRITE, 0, 0},
    {"ltrim", ltrimCommand, 4, CMD_WRITE, 0, 0},
    {"linsert", linsertCommand, 5, CMD_WRITE | CMD_DENYOOM, 0, 0},
    {"lmove", lmoveCommand, 5, CMD_WRITE | CMD_DENYOOM, 0, 0},
    {"rpoplpush", rpoplpushCommand, 3, CMD_WRITE | CMD_DENYOOM, 0, 0},
    // t_hash.cpp
    {"hset", hsetCommand, -4, CMD_WRITE | CMD_DENYOOM | CMD_FAST, 0, 0},
    {"hmset", hsetCommand, -4, CMD_WRITE | CMD_DENYOOM | CMD_FAST, 0, 0},
    {"hsetnx", hsetnxCommand, 4, CMD_WRITE | CMD_DENYOOM | CMD_FAST, 0, 0},
    {"hget", hgetCommand, 3, CMD_READONLY | CMD_FAST, 0, 0},
    {"hmget", hmgetCommand, -3, CMD_READONLY | CMD_FAST, 0, 0},
    {"hdel", hdelCommand, -3, CMD_WRITE | CMD_FAST, 0, 0},
    {"hlen", hlenCommand, 2, CMD_READONLY | CMD_FAST, 0, 0},
    {"hstrlen", hstrlenCommand, 3, CMD_READONLY | CMD_FAST, 0, 0},
    {"hexists", hexistsCommand, 3, CMD_READONLY | CMD_FAST, 0, 0},
    {"hgetall", hgetallCommand, 2, CMD_READONLY, 0, 0},
    {"hkeys", hkeysCommand, 2, CMD_READONLY, 0, 0},
    {"hvals", hvalsCommand, 2, CMD_READONLY, 0, 0},
    {"hincrby", hincrbyCommand, 4, CMD_WRITE | CMD_DENYOOM | CMD_FAST, 0, 0},
    {"hincrbyfloat", hincrbyfloatCommand, 4, CMD_WRITE | CMD_DENYOOM | CMD_FAST, 0, 0},
    // t_set.cpp
    {"sadd", saddCommand, -3, CMD_WRITE | CMD_DENYOOM | CMD_FAST, 0, 0},
    {"srem", sremCommand, -3, CMD_WRITE | CMD_FAST, 0, 0},
    {"sismember", sismemberCommand, 3, CMD_READONLY | CMD_FAST, 0, 0},
    {"smismember", smismemberCommand, -3, CMD_READONLY | CMD_FAST, 0, 0},
    {"scard", scardCommand, 2, CMD_READONLY | CMD_FAST, 0, 0},
    {"smembers", smembersCommand, 2, CMD_READONLY, 0, 0},
    {"smove", smoveCommand, 4, CMD_WRITE | CMD_FAST, 0, 0},
    {"spop", spopCommand, -2, CMD_WRITE | CMD_FAST, 0, 0},
    {"srandmember", srandmemberCommand, -2, CMD_READONLY, 0, 0},
    {"sinter", sinterCommand, -2, CMD_READONLY, 0, 0},
    {"sinterstore", sinterstoreCommand, -3, CMD_WRITE | CMD_DENYOOM, 0, 0},
    {"sunion", sunionCommand, -2, CMD_READONLY, 0, 0},
    {"sunionstore", sunionstoreCommand, -3, CMD_WRITE | CMD_DENYOOM, 0, 0},
    {"sdiff", sdiffCommand, -2, CMD_READONLY, 0, 0},
    {"sdiffstore", sdiffstoreCommand, -3, CMD_WRITE | CMD_DENYOOM, 0, 0},
    // t_zset.cpp
    {"zadd", zaddCommand, -4, CMD_WRITE | CMD_DENYOOM | CMD_FAST, 0, 0},
    {"zincrby", zincrbyCommand, 4, CMD_WRITE | CMD_DENYOOM | CMD_FAST, 0, 0},
    {"zrem", zremCommand, -3, CMD_WRITE | CMD_FAST, 0, 0},
    {"zcard", zcardCommand, 2, CMD_READONLY | CMD_FAST, 0, 0},
    {"zscore", zscoreCommand, 3, CMD_READONLY | CMD_FAST, 0, 0},
    {"zmscore", zmscoreCommand, -3, CMD_READONLY | CMD_FAST, 0, 0},
    {"zrank", zrankCommand, 3, CMD_READONLY | CMD_FAST, 0, 0},
    {"zrevrank", zrevrankCommand, 3, CMD_READONLY | CMD_FAST, 0, 0},
    {"zrange", zrangeCommand, -4, CMD_READONLY, 0, 0},
    {"zrevrange", zrevrangeCommand, -4, CMD_READONLY, 0, 0},
    {"zrangebyscore", zrangebyscoreCommand, -4, CMD_READONLY, 0, 0},
    {"zrevrangebyscore", zrevrangebyscoreCommand, -4, CMD_READONLY, 0, 0},
    {"zcount", zcountCommand, 4, CMD_READONLY | CMD_FAST, 0, 0},
    {"zpopmin", zpopminCommand, -2, CMD_WRITE | CMD_FAST, 0, 0},
    {"zpopmax", zpopmaxCommand, -2, CMD_WRITE | CMD_FAST, 0, 0},
    // pubsub.cpp
    {"subscribe", subscribeCommand, -2, CMD_PUBSUB | CMD_ALLOW_IN_SUBSCRIBE, 0, 0},
    {"unsubscribe", unsubscribeCommand, -1, CMD_PUBSUB | CMD_ALLOW_IN_SUBSCRIBE, 0, 0},
    {"psubscribe", psubscribeCommand, -2, CMD_PUBSUB | CMD_ALLOW_IN_SUBSCRIBE, 0, 0},
    {"punsubscribe", punsubscribeCommand, -1, CMD_PUBSUB | CMD_ALLOW_IN_SUBSCRIBE, 0, 0},
    {"publish", publishCommand, 3, CMD_PUBSUB | CMD_FAST, 0, 0},
    {"pubsub", pubsubCommand, -2, CMD_PUBSUB, 0, 0},
    // multi.cpp
    {"multi", multiCommand, 1, CMD_FAST | CMD_NO_MULTI, 0, 0},
    {"exec", execCommand, 1, CMD_NO_MULTI, 0, 0},
    {"discard", discardCommand, 1, CMD_FAST | CMD_NO_MULTI, 0, 0},
    {"watch", watchCommand, -2, CMD_FAST | CMD_NO_MULTI, 0, 0},
    {"unwatch", unwatchCommand, 1, CMD_FAST, 0, 0},
};

static void populateCommandTable() {
    for (auto& cmd : redisCommandTable) dictAdd(server.commands, sdsnew(cmd.declared_name), &cmd);
}

redisCommand* lookupCommandByCString(const char* s) {
    sds name = sdsnew(s);
    auto* cmd = (redisCommand*)dictFetchValue(server.commands, name);
    sdsfree(name);
    return cmd;
}

redisCommand* lookupCommand(robj** argv, int argc) {
    if (argc == 0 || !sdsEncodedObject(argv[0])) return nullptr;
    return (redisCommand*)dictFetchValue(server.commands, argv[0]->ptr);
}

/* ------------------------- 命令执行 ------------------------- */

// call()：真正执行命令，负责统计，并把改变了数据的命令传播到 AOF
void call(client* c, int flags) {
    long long dirty = server.dirty;
    long long start = ustime();
    c->cmd->proc(c);
    long long duration = ustime() - start;
    dirty = server.dirty - dirty;
    // 用 dirty 判断命令是否真的修改了数据（如 DEL 不存在的键不传播）；
    // 此时的 argv 可能已被命令改写为确定性形式（EXPIRE→PEXPIREAT、SPOP→SREM 等）
    // EXEC 内部的每条命令已经各自传播过了，EXEC 本身不再传播
    if ((flags & CMD_CALL_PROPAGATE_AOF) && dirty > 0 && c->cmd->proc != execCommand)
        propagate(c->db->id, c->argv, c->argc);
    c->lastcmd = c->cmd;
    c->cmd->calls++;
    c->cmd->microseconds += duration;
    server.stat_numcommands++;
}

// processCommand()：查表、检查 arity，再交给 call()。返回 C_ERR 表示客户端已被释放
int processCommand(client* c) {
    sds name = (sds)c->argv[0]->ptr;
    if (!strcasecmp(name, "quit")) {
        addReply(c, shared.ok);
        c->flags |= CLIENT_CLOSE_AFTER_REPLY;
        return C_OK;
    }
    c->cmd = lookupCommand(c->argv, c->argc);
    if (!c->cmd) {
        flagTransaction(c);
        sds args = sdsempty();
        for (int i = 1; i < c->argc && sdslen(args) < 128; i++)
            args = sdscatprintf(args, "'%.*s' ", (int)(128 - sdslen(args)), (char*)c->argv[i]->ptr);
        addReplyErrorFormat(c, "unknown command '%.128s', with args beginning with: %s", name, args);
        sdsfree(args);
        return C_OK;
    }
    if ((c->cmd->arity > 0 && c->cmd->arity != c->argc) || (c->argc < -c->cmd->arity)) {
        flagTransaction(c);
        addReplyErrorArity(c);
        return C_OK;
    }
    // RESP2 下订阅状态的连接只能执行订阅相关命令（以及 PING/QUIT）
    if ((c->flags & CLIENT_PUBSUB) && !(c->cmd->flags & CMD_ALLOW_IN_SUBSCRIBE)) {
        addReplyErrorFormat(c,
                            "Can't execute '%s': only (P|S)SUBSCRIBE / (P|S)UNSUBSCRIBE / PING / QUIT / RESET are "
                            "allowed in this context",
                            c->cmd->declared_name);
        return C_OK;
    }
    // 内存超限：先尝试淘汰；淘汰不动时拒绝可能增加内存的命令（读命令、DEL 等仍可执行，用来自救）
    if (server.maxmemory && !server.loading) {
        int out_of_memory = performEvictions() == EVICT_FAIL;
        if (out_of_memory && (c->cmd->flags & CMD_DENYOOM)) {
            flagTransaction(c);
            addReply(c, shared.oomerr);
            return C_OK;
        }
    }
    // MULTI 上下文：除了控制事务本身的几条命令，其余一律入队而不执行
    if (c->flags & CLIENT_MULTI) {
        auto p = c->cmd->proc;
        if (p != execCommand && p != discardCommand && p != multiCommand && p != watchCommand) {
            if (c->cmd->flags & CMD_NO_MULTI) {
                flagTransaction(c);
                addReplyErrorFormat(c, "Command not allowed inside a transaction");
                return C_OK;
            }
            queueMultiCommand(c);
            addReply(c, shared.queued);
            return C_OK;
        }
    }
    call(c, CMD_CALL_FULL);
    return C_OK;
}

/* ------------------------- 时间与定时任务 ------------------------- */

void updateCachedTime() {
    server.ustime = ustime();
    server.mstime = server.ustime / 1000;
    server.unixtime = (time_t)(server.mstime / 1000);
}

// 渐进式 rehash 之外，cron 还要主动帮“没有访问流量”的字典完成 rehash，并在过空时缩容
static void databasesCron() {
    // 定期删除过期键（主动过期），可以用 CONFIG SET active-expire-enabled no 关闭以观察惰性删除
    if (server.active_expire_enabled) activeExpireCycle();
    for (int j = 0; j < server.dbnum; j++) {
        redisDb* db = &server.db[j];
        dict* ds[2] = {db->dict, db->expires};
        for (dict* d : ds) {
            unsigned long size = dictSlots(d), used = dictSize(d);
            if (!dictIsRehashing(d) && size > 4 && used * 100 / size < 10) dictResize(d);
            if (dictIsRehashing(d)) dictRehashMilliseconds(d, 1);
        }
    }
}

long long serverCron(aeEventLoop* el, long long, void*) {
    updateCachedTime();
    server.lruclock = LRU_CLOCK();
    if (zmalloc_used_memory() > server.stat_peak_memory) server.stat_peak_memory = zmalloc_used_memory();
    databasesCron();
    // 自动快照：满足任一 save <seconds> <changes> 条件即保存
    for (auto& sp : server.saveparams) {
        if (server.dirty >= sp.second && server.unixtime - server.lastsave > sp.first) {
            serverLog(LL_NOTICE, "%lld changes in %lld seconds. Saving...", sp.second, sp.first);
            rdbSave(rdbFullPath().c_str());
            break;
        }
    }
    freeClientsInAsyncFreeQueue();
    aofCron();
    if (server.shutdown_asap) {
        if (prepareForShutdown() == C_OK) aeStop(el);
        server.shutdown_asap = 0;
    }
    server.cronloops++;
    return 1000 / server.hz;
}

// 每次进入多路复用等待前调用：先把 AOF 缓冲写入文件，再写回复——
// 这样客户端收到 OK 时，命令至少已经进入了操作系统的页缓存
void beforeSleep(aeEventLoop*) {
    flushAppendOnlyFile(0);
    handleClientsWithPendingWrites();
    freeClientsInAsyncFreeQueue();
}

int prepareForShutdown() {
    serverLog(LL_WARNING, "User requested shutdown...");
    if (server.ipfd != -1) {
        aeDeleteFileEvent(server.el, server.ipfd, AE_READABLE);
        anetClose(server.ipfd);
        server.ipfd = -1;
    }
    if (server.aof_fp) {
        serverLog(LL_NOTICE, "Calling fsync() on the AOF file.");
        stopAppendOnly();
    }
    // 配置了 save 规则时，退出前做一次同步快照
    if (!server.saveparams.empty()) {
        serverLog(LL_NOTICE, "Saving the final RDB snapshot before exiting.");
        if (rdbSave(rdbFullPath().c_str()) != C_OK) {
            serverLog(LL_WARNING, "Error trying to save the DB, can't exit.");
            return C_ERR;
        }
    }
    serverLog(LL_WARNING, "Redis is now ready to exit, bye bye...");
    return C_OK;
}

/* ------------------------- 初始化 ------------------------- */

void initServerConfig() {
    server.port = CONFIG_DEFAULT_PORT;
    server.bindaddr = CONFIG_BINDADDR_DEFAULT;
    server.hz = CONFIG_DEFAULT_HZ;
    server.verbosity = LL_NOTICE;
    server.dbnum = CONFIG_DEFAULT_DBNUM;
    server.maxclients = CONFIG_DEFAULT_MAX_CLIENTS;
    server.list_max_listpack_size = 128;
    server.hash_max_listpack_entries = 128;
    server.hash_max_listpack_value = 64;
    server.set_max_intset_entries = 512;
    server.set_max_listpack_entries = 128;
    server.set_max_listpack_value = 64;
    server.zset_max_listpack_entries = 128;
    server.zset_max_listpack_value = 64;
    server.active_expire_enabled = 1;
    server.rdb_filename = "dump.rdb";
    server.dir = ".";
    server.save_config = "3600 1 300 100 60 10000";
    parseSaveParams(server.save_config.c_str());
    server.aof_enabled = 0;
    server.aof_fsync = 1;  // everysec
    server.aof_filename = "appendonly.aof";
    server.aof_rewrite_perc = 100;
    server.aof_rewrite_min_size = 64 * 1024 * 1024;
    server.maxmemory = 0;
    server.maxmemory_policy = MAXMEMORY_NO_EVICTION;
    server.maxmemory_samples = 5;
    server.lfu_log_factor = 10;
    server.lfu_decay_time = 1;
    server.commands = dictCreate(&commandTableDictType);
    populateCommandTable();
}

// 初始化运行期结构，但不监听端口：单元测试可以只调用到这里
void initServer() {
    updateCachedTime();
    server.clients = listCreate();
    server.clients_to_close = listCreate();
    server.clients_pending_write = listCreate();
    createSharedObjects();
    server.aof_buf = sdsempty();
    server.el = aeCreateEventLoop();
    server.db = new redisDb[server.dbnum];
    for (int j = 0; j < server.dbnum; j++) {
        server.db[j].dict = dictCreate(&dbDictType);
        server.db[j].expires = dictCreate(&keyptrDictType);
        server.db[j].watched_keys = dictCreate(&keylistDictType);
        server.db[j].id = j;
        server.db[j].avg_ttl = 0;
        server.db[j].expires_cursor = 0;
    }
    server.pubsub_channels = dictCreate(&keylistDictType);
    server.pubsub_patterns = dictCreate(&keylistDictType);
    server.stat_starttime = time(nullptr);
    server.lastsave = time(nullptr);
    server.lruclock = LRU_CLOCK();
}

// "save" 配置："<seconds> <changes> ..."，空字符串表示关闭自动快照
int parseSaveParams(const char* value) {
    std::vector<std::pair<long long, long long>> params;
    std::vector<long long> nums;
    const char* p = value;
    while (*p) {
        while (*p == ' ') p++;
        if (!*p) break;
        char* end;
        long long v = std::strtoll(p, &end, 10);
        if (end == p || (*end && *end != ' ')) return C_ERR;
        nums.push_back(v);
        p = end;
    }
    if (nums.size() % 2) return C_ERR;
    for (size_t i = 0; i < nums.size(); i += 2) {
        if (nums[i] < 1 || nums[i + 1] < 0) return C_ERR;
        params.push_back({nums[i], nums[i + 1]});
    }
    server.saveparams = params;
    return C_OK;
}

// 启动时加载持久化数据：开启 AOF 且文件存在时优先用 AOF（它通常比 RDB 更新）
void loadDataFromDisk() {
    long long start = ustime();
    std::string aofpath = aofFullPath();
    FILE* probe = server.aof_enabled ? std::fopen(aofpath.c_str(), "rb") : nullptr;
    if (probe) {
        std::fclose(probe);
        if (loadAppendOnlyFile(aofpath.c_str()) == C_OK)
            serverLog(LL_NOTICE, "DB loaded from append only file: %.3f seconds", (double)(ustime() - start) / 1000000);
        else
            serverLog(LL_WARNING, "Fatal error loading the AOF.");
    } else if (rdbLoad(rdbFullPath().c_str()) == C_OK)
        serverLog(LL_NOTICE, "DB loaded from disk: %.3f seconds", (double)(ustime() - start) / 1000000);
    else if (errno != ENOENT)
        serverLog(LL_WARNING, "Fatal error loading the DB. Exiting.");
}

int listenToPort() {
    char err[256];
    anetInit();
    int fd = anetTcpServer(err, server.port, server.bindaddr.c_str(), 511);
    if (fd == -1) {
        serverLog(LL_WARNING, "Could not create server TCP listening socket %s:%d: %s", server.bindaddr.c_str(),
                  server.port, err);
        return C_ERR;
    }
    anetNonBlock(nullptr, fd);
    server.ipfd = fd;
    return C_OK;
}

/* ------------------------- 配置表 ------------------------- */

static configEnum loglevelEnum[] = {
    {"debug", LL_DEBUG}, {"verbose", LL_VERBOSE}, {"notice", LL_NOTICE}, {"warning", LL_WARNING}, {nullptr, 0}};
static configEnum aofFsyncEnum[] = {
    {"no", AOF_FSYNC_NO}, {"everysec", AOF_FSYNC_EVERYSEC}, {"always", AOF_FSYNC_ALWAYS}, {nullptr, 0}};
static configEnum maxmemoryPolicyEnum[] = {{"volatile-lru", MAXMEMORY_VOLATILE_LRU},
                                           {"volatile-lfu", MAXMEMORY_VOLATILE_LFU},
                                           {"volatile-random", MAXMEMORY_VOLATILE_RANDOM},
                                           {"volatile-ttl", MAXMEMORY_VOLATILE_TTL},
                                           {"allkeys-lru", MAXMEMORY_ALLKEYS_LRU},
                                           {"allkeys-lfu", MAXMEMORY_ALLKEYS_LFU},
                                           {"allkeys-random", MAXMEMORY_ALLKEYS_RANDOM},
                                           {"noeviction", MAXMEMORY_NO_EVICTION},
                                           {nullptr, 0}};

// 解析带单位的内存大小："100mb"、"1gb"、"512k"（k=1000，kb=1024，与 Redis memtoll 一致）
static bool memtoll(const char* p, long long* out) {
    char* end;
    long long v = strtoll(p, &end, 10);
    if (end == p) return false;
    long long mul = 1;
    if (*end) {
        if (!strcasecmp(end, "b")) mul = 1;
        else if (!strcasecmp(end, "k")) mul = 1000;
        else if (!strcasecmp(end, "kb")) mul = 1024;
        else if (!strcasecmp(end, "m")) mul = 1000LL * 1000;
        else if (!strcasecmp(end, "mb")) mul = 1024LL * 1024;
        else if (!strcasecmp(end, "g")) mul = 1000LL * 1000 * 1000;
        else if (!strcasecmp(end, "gb")) mul = 1024LL * 1024 * 1024;
        else return false;
    }
    *out = v * mul;
    return true;
}

// 每项配置描述其类型和存储位置，CONFIG GET/SET 与命令行参数共用同一张表（Redis 7 config.c 的思路）
static standardConfig configs[] = {
    {"port", CFG_INT, &server.port, 0, 65535, nullptr},
    {"bind", CFG_STRING, &server.bindaddr, 0, 0, nullptr},
    {"hz", CFG_INT, &server.hz, 1, 500, nullptr},
    {"databases", CFG_INT, &server.dbnum, 1, 16, nullptr},
    {"loglevel", CFG_ENUM, &server.verbosity, 0, 0, loglevelEnum},
    {"maxclients", CFG_INT, &server.maxclients, 1, INT_MAX, nullptr},
    {"list-max-listpack-size", CFG_LL, &server.list_max_listpack_size, 1, LLONG_MAX, nullptr},
    {"hash-max-listpack-entries", CFG_LL, &server.hash_max_listpack_entries, 0, LLONG_MAX, nullptr},
    {"hash-max-listpack-value", CFG_LL, &server.hash_max_listpack_value, 0, LLONG_MAX, nullptr},
    {"set-max-intset-entries", CFG_LL, &server.set_max_intset_entries, 0, LLONG_MAX, nullptr},
    {"set-max-listpack-entries", CFG_LL, &server.set_max_listpack_entries, 0, LLONG_MAX, nullptr},
    {"set-max-listpack-value", CFG_LL, &server.set_max_listpack_value, 0, LLONG_MAX, nullptr},
    {"zset-max-listpack-entries", CFG_LL, &server.zset_max_listpack_entries, 0, LLONG_MAX, nullptr},
    {"zset-max-listpack-value", CFG_LL, &server.zset_max_listpack_value, 0, LLONG_MAX, nullptr},
    {"dir", CFG_STRING, &server.dir, 0, 0, nullptr},
    {"dbfilename", CFG_STRING, &server.rdb_filename, 0, 0, nullptr},
    {"save", CFG_STRING, &server.save_config, 0, 0, nullptr},
    {"active-expire-enabled", CFG_BOOL, &server.active_expire_enabled, 0, 1, nullptr},
    {"appendonly", CFG_BOOL, &server.aof_enabled, 0, 1, nullptr},
    {"appendfsync", CFG_ENUM, &server.aof_fsync, 0, 0, aofFsyncEnum},
    {"appendfilename", CFG_STRING, &server.aof_filename, 0, 0, nullptr},
    {"auto-aof-rewrite-percentage", CFG_INT, &server.aof_rewrite_perc, 0, INT_MAX, nullptr},
    {"auto-aof-rewrite-min-size", CFG_LL, &server.aof_rewrite_min_size, 0, LLONG_MAX, nullptr},
    {"maxmemory", CFG_LL, &server.maxmemory, 0, LLONG_MAX, nullptr},
    {"maxmemory-policy", CFG_ENUM, &server.maxmemory_policy, 0, 0, maxmemoryPolicyEnum},
    {"maxmemory-samples", CFG_INT, &server.maxmemory_samples, 1, 64, nullptr},
    {"lfu-log-factor", CFG_INT, &server.lfu_log_factor, 0, INT_MAX, nullptr},
    {"lfu-decay-time", CFG_INT, &server.lfu_decay_time, 0, INT_MAX, nullptr},
};

standardConfig* lookupConfig(const char* name) {
    for (auto& cfg : configs)
        if (!strcasecmp(cfg.name, name)) return &cfg;
    return nullptr;
}

int configSetValue(standardConfig* cfg, const char* value, std::string& err) {
    long long ll;
    switch (cfg->type) {
    case CFG_STRING:
        if (cfg->ptr == &server.save_config && parseSaveParams(value) != C_OK) {
            err = "Invalid save parameters";
            return C_ERR;
        }
        *(std::string*)cfg->ptr = value;
        return C_OK;
    case CFG_BOOL:
        if (!strcasecmp(value, "yes")) ll = 1;
        else if (!strcasecmp(value, "no")) ll = 0;
        else {
            err = "argument must be 'yes' or 'no'";
            return C_ERR;
        }
        // 运行期开关 AOF：开启时先基于当前数据重写出完整 AOF（server.db 为空说明还在启动参数解析阶段）
        if (cfg->ptr == &server.aof_enabled && server.db && ll != *(int*)cfg->ptr) {
            if (ll && startAppendOnly() != C_OK) {
                err = "Unable to turn on AOF. Check server logs.";
                return C_ERR;
            }
            if (!ll) stopAppendOnly();
        }
        *(int*)cfg->ptr = (int)ll;
        return C_OK;
    case CFG_ENUM:
        for (const configEnum* e = cfg->enums; e->name; e++) {
            if (!strcasecmp(e->name, value)) {
                *(int*)cfg->ptr = e->val;
                return C_OK;
            }
        }
        err = "argument(s) must be one of the following: ...";
        return C_ERR;
    default:
        if (!string2ll(value, strlen(value), &ll) && !(cfg->ptr == &server.maxmemory && memtoll(value, &ll))) {
            err = "argument couldn't be parsed into an integer";
            return C_ERR;
        }
        if (ll < cfg->min || ll > cfg->max) {
            err = "argument must be between " + std::to_string(cfg->min) + " and " + std::to_string(cfg->max) +
                  " inclusive";
            return C_ERR;
        }
        if (cfg->type == CFG_INT) *(int*)cfg->ptr = (int)ll;
        else *(long long*)cfg->ptr = ll;
        // 调小 maxmemory 时立即淘汰，而不是等下一条命令
        if (cfg->ptr == &server.maxmemory && server.db) {
            if (server.maxmemory && (size_t)server.maxmemory < zmalloc_used_memory())
                serverLog(LL_WARNING, "WARNING: the new maxmemory value set via CONFIG SET is smaller than the "
                                      "current memory usage. This will result in key eviction.");
            performEvictions();
        }
        return C_OK;
    }
}

sds configGetValue(standardConfig* cfg) {
    switch (cfg->type) {
    case CFG_STRING: return sdsnew(((std::string*)cfg->ptr)->c_str());
    case CFG_BOOL: return sdsnew(*(int*)cfg->ptr ? "yes" : "no");
    case CFG_ENUM:
        for (const configEnum* e = cfg->enums; e->name; e++)
            if (e->val == *(int*)cfg->ptr) return sdsnew(e->name);
        return sdsempty();
    case CFG_INT: return sdsfromlonglong(*(int*)cfg->ptr);
    default: return sdsfromlonglong(*(long long*)cfg->ptr);
    }
}

// CONFIG GET pattern [pattern ...] | CONFIG SET name value [name value ...] | CONFIG RESETSTAT
void configCommand(client* c) {
    sds sub = (sds)c->argv[1]->ptr;
    if (!strcasecmp(sub, "get") && c->argc >= 3) {
        size_t lenpos = addReplyDeferredLen(c);
        long n = 0;
        for (auto& cfg : configs) {
            for (int i = 2; i < c->argc; i++) {
                sds pat = (sds)c->argv[i]->ptr;
                if (stringmatchlen(pat, (int)sdslen(pat), cfg.name, (int)strlen(cfg.name), 1)) {
                    addReplyBulkCString(c, cfg.name);
                    addReplyBulkSds(c, configGetValue(&cfg));
                    n += 2;
                    break;
                }
            }
        }
        setDeferredArrayLen(c, lenpos, n);
    } else if (!strcasecmp(sub, "set") && c->argc >= 4 && c->argc % 2 == 0) {
        for (int i = 2; i < c->argc; i += 2) {
            sds name = (sds)c->argv[i]->ptr;
            standardConfig* cfg = lookupConfig(name);
            std::string err;
            if (!cfg) {
                addReplyErrorFormat(c, "Unknown option or number of arguments for CONFIG SET - '%s'", name);
                return;
            }
            if (!strcasecmp(cfg->name, "databases") || !strcasecmp(cfg->name, "port") ||
                !strcasecmp(cfg->name, "bind")) {
                addReplyErrorFormat(c, "CONFIG SET failed (possibly related to argument '%s') - can't set immutable config", name);
                return;
            }
            if (configSetValue(cfg, (sds)c->argv[i + 1]->ptr, err) != C_OK) {
                addReplyErrorFormat(c, "CONFIG SET failed (possibly related to argument '%s') - %s", name, err.c_str());
                return;
            }
        }
        addReply(c, shared.ok);
    } else if (!strcasecmp(sub, "resetstat") && c->argc == 2) {
        server.stat_numcommands = server.stat_numconnections = server.stat_expiredkeys = 0;
        server.stat_evictedkeys = server.stat_keyspace_hits = server.stat_keyspace_misses = 0;
        server.stat_rejected_conn = 0;
        for (auto& cmd : redisCommandTable) cmd.calls = cmd.microseconds = 0;
        addReply(c, shared.ok);
    } else {
        addReplyErrorFormat(c, "unknown subcommand or wrong number of arguments for '%s'", sub);
    }
}

/* ------------------------- 基础命令 ------------------------- */

void pingCommand(client* c) {
    if (c->argc > 2) {
        addReplyErrorArity(c);
        return;
    }
    if (c->argc == 1) addReply(c, shared.pong);
    else addReplyBulk(c, c->argv[1]);
}

void echoCommand(client* c) { addReplyBulk(c, c->argv[1]); }

void timeCommand(client* c) {
    long long us = ustime();
    addReplyArrayLen(c, 2);
    addReplyBulkLongLong(c, us / 1000000);
    addReplyBulkLongLong(c, us % 1000000);
}

// COMMAND COUNT | COMMAND（返回命令名列表的简化版）
void commandCommand(client* c) {
    if (c->argc == 2 && !strcasecmp((sds)c->argv[1]->ptr, "count")) {
        addReplyLongLong(c, (long long)dictSize(server.commands));
        return;
    }
    if (c->argc == 1) {
        addReplyArrayLen(c, (long)dictSize(server.commands));
        dictIterator* di = dictGetIterator(server.commands);
        dictEntry* de;
        while ((de = dictNext(di))) {
            auto* cmd = (redisCommand*)dictGetVal(de);
            addReplyArrayLen(c, 2);
            addReplyBulkCString(c, cmd->declared_name);
            addReplyLongLong(c, cmd->arity);
        }
        dictReleaseIterator(di);
        return;
    }
    addReplyErrorFormat(c, "unknown subcommand '%s'", (sds)c->argv[1]->ptr);
}

// 1048576 → "1.00M"
static void bytesToHuman(char* buf, size_t len, size_t n) {
    double d = (double)n;
    if (n < 1024) snprintf(buf, len, "%zuB", n);
    else if (n < 1024 * 1024) snprintf(buf, len, "%.2fK", d / 1024);
    else if (n < 1024ULL * 1024 * 1024) snprintf(buf, len, "%.2fM", d / (1024 * 1024));
    else snprintf(buf, len, "%.2fG", d / (1024.0 * 1024 * 1024));
}

static sds genRedisInfoString(const char* section) {
    bool all = !strcasecmp(section, "all") || !strcasecmp(section, "default") || !strcasecmp(section, "everything");
    sds info = sdsempty();
    int sections = 0;
    auto want = [&](const char* name) { return all || !strcasecmp(section, name); };
    if (want("server")) {
        if (sections++) info = sdscat(info, "\r\n");
        info = sdscatprintf(info,
                            "# Server\r\nredis_version:%s\r\nmini_redis:1\r\nprocess_id:%d\r\ntcp_port:%d\r\n"
                            "uptime_in_seconds:%lld\r\nhz:%d\r\n",
                            MREDIS_VERSION, 0, server.port, (long long)(time(nullptr) - server.stat_starttime),
                            server.hz);
    }
    if (want("clients")) {
        if (sections++) info = sdscat(info, "\r\n");
        info = sdscatprintf(info, "# Clients\r\nconnected_clients:%lu\r\nmaxclients:%d\r\n",
                            listLength(server.clients), server.maxclients);
    }
    if (want("memory")) {
        if (sections++) info = sdscat(info, "\r\n");
        size_t used = zmalloc_used_memory();
        if (used > server.stat_peak_memory) server.stat_peak_memory = used;
        char hused[32], hpeak[32], hmax[32];
        bytesToHuman(hused, sizeof(hused), used);
        bytesToHuman(hpeak, sizeof(hpeak), server.stat_peak_memory);
        bytesToHuman(hmax, sizeof(hmax), (size_t)server.maxmemory);
        const char* policy = "";
        for (const configEnum* e = maxmemoryPolicyEnum; e->name; e++)
            if (e->val == server.maxmemory_policy) policy = e->name;
        info = sdscatprintf(info,
                            "# Memory\r\nused_memory:%zu\r\nused_memory_human:%s\r\nused_memory_peak:%zu\r\n"
                            "used_memory_peak_human:%s\r\nmaxmemory:%lld\r\nmaxmemory_human:%s\r\n"
                            "maxmemory_policy:%s\r\nmem_not_counted_for_evict:%zu\r\n",
                            used, hused, server.stat_peak_memory, hpeak, server.maxmemory, hmax, policy,
                            freeMemoryGetNotCountedMemory());
    }
    if (want("persistence")) {
        if (sections++) info = sdscat(info, "\r\n");
        info = sdscatprintf(info,
                            "# Persistence\r\nloading:%d\r\nrdb_changes_since_last_save:%lld\r\n"
                            "rdb_last_save_time:%lld\r\nrdb_last_bgsave_status:%s\r\n"
                            "aof_enabled:%d\r\naof_current_size:%lld\r\naof_base_size:%lld\r\n",
                            server.loading, server.dirty, (long long)server.lastsave,
                            server.lastbgsave_status == C_OK ? "ok" : "err", server.aof_enabled,
                            server.aof_current_size, server.aof_rewrite_base_size);
    }
    if (want("stats")) {
        if (sections++) info = sdscat(info, "\r\n");
        info = sdscatprintf(info,
                            "# Stats\r\ntotal_connections_received:%lld\r\ntotal_commands_processed:%lld\r\n"
                            "rejected_connections:%lld\r\nexpired_keys:%lld\r\nevicted_keys:%lld\r\n"
                            "keyspace_hits:%lld\r\nkeyspace_misses:%lld\r\n",
                            server.stat_numconnections, server.stat_numcommands, server.stat_rejected_conn,
                            server.stat_expiredkeys, server.stat_evictedkeys, server.stat_keyspace_hits,
                            server.stat_keyspace_misses);
    }
    if (want("keyspace")) {
        if (sections++) info = sdscat(info, "\r\n");
        info = sdscat(info, "# Keyspace\r\n");
        for (int j = 0; j < server.dbnum; j++) {
            unsigned long keys = dictSize(server.db[j].dict), vkeys = dictSize(server.db[j].expires);
            if (keys || vkeys)
                info = sdscatprintf(info, "db%d:keys=%lu,expires=%lu,avg_ttl=%lld\r\n", j, keys, vkeys,
                                    server.db[j].avg_ttl);
        }
    }
    return info;
}

void infoCommand(client* c) {
    const char* section = c->argc >= 2 ? (const char*)c->argv[1]->ptr : "default";
    if (c->argc > 2) {
        addReply(c, shared.syntaxerr);
        return;
    }
    sds info = genRedisInfoString(section);
    addReplyBulkSds(c, info);
}

// CLIENT ID | SETNAME name | GETNAME | LIST | KILL ID id
void clientCommand(client* c) {
    sds sub = (sds)c->argv[1]->ptr;
    if (!strcasecmp(sub, "id") && c->argc == 2) {
        addReplyLongLong(c, (long long)c->id);
    } else if (!strcasecmp(sub, "setname") && c->argc == 3) {
        sds name = (sds)c->argv[2]->ptr;
        for (size_t i = 0; i < sdslen(name); i++) {
            if (name[i] < '!' || name[i] > '~') {
                addReplyError(c, "Client names cannot contain spaces, newlines or special characters.");
                return;
            }
        }
        if (c->name) decrRefCount(c->name);
        c->name = nullptr;
        if (sdslen(name)) {
            c->name = c->argv[2];
            incrRefCount(c->name);
        }
        addReply(c, shared.ok);
    } else if (!strcasecmp(sub, "getname") && c->argc == 2) {
        if (c->name) addReplyBulk(c, c->name);
        else addReplyNull(c);
    } else if (!strcasecmp(sub, "list") && c->argc == 2) {
        sds o = sdsempty();
        listIter li;
        listRewind(server.clients, &li);
        listNode* ln;
        while ((ln = listNext(&li))) {
            auto* cl = (client*)listNodeValue(ln);
            o = sdscatprintf(o, "id=%llu addr=%s:%d fd=%d name=%s age=%lld idle=%lld db=%d cmd=%s\n",
                             (unsigned long long)cl->id, cl->ip, cl->port, cl->fd,
                             cl->name ? (char*)cl->name->ptr : "", (long long)(server.unixtime - cl->ctime),
                             (long long)(server.unixtime - cl->lastinteraction), cl->db ? cl->db->id : 0,
                             cl->lastcmd ? cl->lastcmd->declared_name : "NULL");
        }
        addReplyBulkSds(c, o);
    } else if (!strcasecmp(sub, "kill") && c->argc == 4 && !strcasecmp((sds)c->argv[2]->ptr, "id")) {
        long long id;
        if (getLongLongFromObjectOrReply(c, c->argv[3], &id, nullptr) != C_OK) return;
        listIter li;
        listRewind(server.clients, &li);
        listNode* ln;
        long long killed = 0;
        while ((ln = listNext(&li))) {
            auto* cl = (client*)listNodeValue(ln);
            if ((long long)cl->id == id) {
                if (cl == c) cl->flags |= CLIENT_CLOSE_AFTER_REPLY;
                else freeClientAsync(cl);
                killed++;
            }
        }
        addReplyLongLong(c, killed);
    } else {
        addReplyErrorFormat(c, "unknown subcommand or wrong number of arguments for '%s'", sub);
    }
}

void quitCommand(client* c) {
    addReply(c, shared.ok);
    c->flags |= CLIENT_CLOSE_AFTER_REPLY;
}

// 真实 Redis 会立即退出进程；这里设置标志，由 serverCron 完成清理并停止事件循环
void shutdownCommand(client* c) {
    server.shutdown_asap = 1;
    addReply(c, shared.ok);
}

}  // namespace mredis
