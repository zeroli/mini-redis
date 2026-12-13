// server.h：全局服务器状态、客户端、数据库与命令表定义（对应 Redis server.h）。
// 与 Redis 一样，这是一个"汇总"头文件：命令实现文件只需包含它。
#pragma once
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <string>
#include <vector>

#include "adlist.h"
#include "ae.h"
#include "dict.h"
#include "intset.h"
#include "listpack.h"
#include "object.h"
#include "resp.h"
#include "sds.h"
#include "util.h"

namespace mredis {

#define C_OK 0
#define C_ERR -1

#define CONFIG_DEFAULT_DBNUM 16
#define CONFIG_DEFAULT_HZ 10
#define CONFIG_DEFAULT_PORT 6379
#define CONFIG_BINDADDR_DEFAULT "127.0.0.1"
#define PROTO_IOBUF_LEN (1024 * 16)
#define PROTO_REPLY_CHUNK_BYTES (16 * 1024)
#define CONFIG_DEFAULT_MAX_CLIENTS 10000

/* 日志级别 */
#define LL_DEBUG 0
#define LL_VERBOSE 1
#define LL_NOTICE 2
#define LL_WARNING 3

/* 客户端标志 */
#define CLIENT_MULTI (1 << 3)             // 处于 MULTI 上下文
#define CLIENT_DIRTY_CAS (1 << 5)         // WATCH 的键被修改，EXEC 将失败
#define CLIENT_CLOSE_AFTER_REPLY (1 << 6)  // 回复发送完毕后关闭（QUIT、协议错误）
#define CLIENT_CLOSE_ASAP (1 << 10)       // 下一次 beforeSleep 中异步释放
#define CLIENT_DIRTY_EXEC (1 << 12)       // MULTI 中有命令入队失败，EXEC 将失败
#define CLIENT_PUBSUB (1 << 18)           // 订阅模式
#define CLIENT_PENDING_WRITE (1 << 21)    // 已在 clients_pending_write 队列中
#define CLIENT_FAKE (1 << 30)             // 无连接的伪客户端（AOF 加载、单元测试）

/* 命令标志 */
#define CMD_WRITE (1 << 0)
#define CMD_READONLY (1 << 1)
#define CMD_DENYOOM (1 << 2)   // 可能增加内存，超过 maxmemory 时拒绝
#define CMD_ADMIN (1 << 4)
#define CMD_PUBSUB (1 << 5)
#define CMD_FAST (1 << 14)
#define CMD_NO_MULTI (1 << 24)       // 不能在 MULTI 中使用
#define CMD_ALLOW_IN_SUBSCRIBE (1 << 25)  // 订阅模式下允许执行（SUBSCRIBE/PING/QUIT...）

/* call() 标志 */
#define CMD_CALL_NONE 0
#define CMD_CALL_PROPAGATE_AOF (1 << 0)
#define CMD_CALL_FULL CMD_CALL_PROPAGATE_AOF

/* lookupKey 标志 */
#define LOOKUP_NONE 0
#define LOOKUP_NOTOUCH (1 << 0)  // 不更新 LRU（OBJECT IDLETIME 等）
#define LOOKUP_WRITE (1 << 3)

/* maxmemory 策略：高 8 位区分具体策略，低位是可组合的特征标志（与 Redis 编码一致） */
#define MAXMEMORY_FLAG_LRU (1 << 0)
#define MAXMEMORY_FLAG_LFU (1 << 1)
#define MAXMEMORY_FLAG_ALLKEYS (1 << 2)
#define MAXMEMORY_VOLATILE_LRU ((0 << 8) | MAXMEMORY_FLAG_LRU)
#define MAXMEMORY_VOLATILE_LFU ((1 << 8) | MAXMEMORY_FLAG_LFU)
#define MAXMEMORY_VOLATILE_TTL (2 << 8)
#define MAXMEMORY_VOLATILE_RANDOM (3 << 8)
#define MAXMEMORY_ALLKEYS_LRU ((4 << 8) | MAXMEMORY_FLAG_LRU | MAXMEMORY_FLAG_ALLKEYS)
#define MAXMEMORY_ALLKEYS_LFU ((5 << 8) | MAXMEMORY_FLAG_LFU | MAXMEMORY_FLAG_ALLKEYS)
#define MAXMEMORY_ALLKEYS_RANDOM ((6 << 8) | MAXMEMORY_FLAG_ALLKEYS)
#define MAXMEMORY_NO_EVICTION (7 << 8)

#define EVICT_OK 0
#define EVICT_FAIL 1
#define LFU_INIT_VAL 5

struct client;
using redisCommandProc = void(client* c);

struct redisCommand {
    const char* declared_name;
    redisCommandProc* proc;
    int arity;  // 正数：参数个数必须相等；负数：至少 -arity 个（含命令名）
    int flags;
    long long calls;
    long long microseconds;
};

struct redisDb {
    struct dict* dict;   // 键空间：sds → robj（成员名与类型同名，故后续需写 struct dict）
    struct dict* expires;       // 过期表：sds(共享键空间的 key) → 毫秒时间戳
    struct dict* watched_keys;  // WATCH：robj key → list<client*>
    int id;
    long long avg_ttl;
    unsigned long expires_cursor;  // 定期过期扫描的游标
};

// MULTI 队列中的一条命令
struct multiCmd {
    robj** argv;
    int argc;
    redisCommand* cmd;
};

struct multiState {
    multiCmd* commands = nullptr;
    int count = 0;
};

struct client {
    uint64_t id = 0;
    int fd = -1;
    int flags = 0;
    redisDb* db = nullptr;
    robj* name = nullptr;
    sds querybuf = nullptr;
    size_t qb_pos = 0;  // querybuf 中已经解析的位置
    RespParser parser;
    int argc = 0;
    robj** argv = nullptr;
    redisCommand* cmd = nullptr;
    redisCommand* lastcmd = nullptr;
    sds reply = nullptr;  // 输出缓冲（Redis 中是 16KB 静态 buf + reply 链表，这里简化为一个 sds）
    size_t sentlen = 0;
    long long ctime = 0;
    long long lastinteraction = 0;
    listNode* client_list_node = nullptr;
    char ip[46] = {0};
    int port = 0;
    // 事务
    multiState mstate;
    list* watched_keys = nullptr;  // watchedKey*
    // 发布订阅
    dict* pubsub_channels = nullptr;  // channel robj → NULL
    list* pubsub_patterns = nullptr;  // pattern robj
};

// 预先编码好的常用回复，避免每次重新格式化
struct sharedObjectsStruct {
    robj *crlf, *ok, *err, *emptybulk, *czero, *cone, *pong, *queued, *null_bulk, *null_array, *emptyarray,
        *wrongtypeerr, *nokeyerr, *syntaxerr, *outofrangeerr, *noautherr, *oomerr, *execaborterr, *noscripterr,
        *messagebulk, *pmessagebulk, *subscribebulk, *unsubscribebulk, *psubscribebulk, *punsubscribebulk,
        *del, *unlink, *rpop, *lpop, *lpush, *rpush, *pexpireat, *set, *select[16], *mbulkhdr[32], *bulkhdr[32];
};

/* 配置项 */
enum ConfigType { CFG_BOOL, CFG_INT, CFG_LL, CFG_SIZE, CFG_STRING, CFG_ENUM };
struct configEnum {
    const char* name;
    int val;
};
struct standardConfig {
    const char* name;
    ConfigType type;
    void* ptr;
    long long min, max;
    const configEnum* enums;
};

struct redisServer {
    /* 通用 */
    int port;
    std::string bindaddr;
    int hz;
    int verbosity;
    aeEventLoop* el = nullptr;
    int ipfd = -1;
    redisDb* db = nullptr;
    int dbnum;
    dict* commands = nullptr;
    int shutdown_asap = 0;
    long long cronloops = 0;
    int loading = 0;
    /* 客户端 */
    list* clients = nullptr;
    list* clients_to_close = nullptr;
    list* clients_pending_write = nullptr;
    client* current_client = nullptr;
    uint64_t next_client_id = 1;
    int maxclients;
    /* 统计 */
    long long dirty = 0;  // 上次保存后的修改次数
    long long stat_numcommands = 0;
    long long stat_numconnections = 0;
    long long stat_expiredkeys = 0;
    long long stat_evictedkeys = 0;
    size_t stat_peak_memory = 0;  // used_memory 历史峰值
    long long stat_keyspace_hits = 0;
    long long stat_keyspace_misses = 0;
    long long stat_rejected_conn = 0;
    time_t stat_starttime = 0;
    /* 缓存的时间，每次事件循环更新，避免频繁系统调用 */
    long long ustime = 0;
    long long mstime = 0;
    time_t unixtime = 0;
    unsigned int lruclock = 0;
    /* 编码转换阈值（与 redis.conf 同名） */
    long long list_max_listpack_size;
    long long hash_max_listpack_entries;
    long long hash_max_listpack_value;
    long long set_max_intset_entries;
    long long set_max_listpack_entries;
    long long set_max_listpack_value;
    long long zset_max_listpack_entries;
    long long zset_max_listpack_value;
    /* 过期 */
    int active_expire_enabled;
    /* RDB */
    std::string rdb_filename;
    std::string dir;
    long long lastsave = 0;
    int lastbgsave_status = C_OK;
    std::vector<std::pair<long long, long long>> saveparams;  // save <seconds> <changes>
    std::string save_config;                                  // "save" 配置的原始字符串
    /* AOF */
    int aof_enabled;
    int aof_fsync;
    std::string aof_filename;
    sds aof_buf = nullptr;
    FILE* aof_fp = nullptr;
    int aof_selected_db = -1;  // AOF 中最后一次 SELECT 的库，切库时需补写 SELECT
    int aof_fd = -1;
    long long aof_last_fsync = 0;
    long long aof_current_size = 0;
    long long aof_rewrite_base_size = 0;
    int aof_rewrite_perc;
    long long aof_rewrite_min_size;
    /* 发布订阅 */
    dict* pubsub_channels = nullptr;  // channel → list<client*>
    dict* pubsub_patterns = nullptr;  // pattern → list<client*>
    /* 内存与淘汰 */
    long long maxmemory;
    int maxmemory_policy;
    int maxmemory_samples;
    int lfu_log_factor;
    int lfu_decay_time;
};

extern redisServer server;
extern sharedObjectsStruct shared;

/* ------------------------- server.cpp ------------------------- */
void initServerConfig();
void initServer();
int listenToPort();
void serverLog(int level, const char* fmt, ...);
redisCommand* lookupCommand(robj** argv, int argc);
redisCommand* lookupCommandByCString(const char* s);
int processCommand(client* c);
void call(client* c, int flags);
void updateCachedTime();
long long serverCron(aeEventLoop* el, long long id, void* clientData);
void beforeSleep(aeEventLoop* el);
int prepareForShutdown();
int parseSaveParams(const char* value);
void loadDataFromDisk();
standardConfig* lookupConfig(const char* name);
int configSetValue(standardConfig* cfg, const char* value, std::string& err);
sds configGetValue(standardConfig* cfg);

/* ------------------------- networking.cpp ------------------------- */
client* createClient(int fd);
void freeClient(client* c);
void freeClientAsync(client* c);
void freeClientsInAsyncFreeQueue();
void resetClient(client* c);
void freeClientArgv(client* c);
void processInputBuffer(client* c);
void processCommandArgs(client* c, std::vector<robj*>& args);  // 用一组参数执行一条命令（伪客户端使用）
void acceptTcpHandler(aeEventLoop* el, int fd, void* privdata, int mask);
void readQueryFromClient(aeEventLoop* el, int fd, void* privdata, int mask);
int writeToClient(client* c, int handler_installed);
int handleClientsWithPendingWrites();
void addReply(client* c, robj* obj);
void addReplySds(client* c, sds s);
void addReplyProto(client* c, const char* s, size_t len);
void addReplyError(client* c, const char* err);
void addReplyErrorFormat(client* c, const char* fmt, ...);
void addReplyErrorArity(client* c);
void addReplyStatus(client* c, const char* status);
void addReplyLongLong(client* c, long long ll);
void addReplyBulk(client* c, robj* obj);
void addReplyBulkCBuffer(client* c, const void* p, size_t len);
void addReplyBulkCString(client* c, const char* s);
void addReplyBulkSds(client* c, sds s);  // 会释放 s
void addReplyBulkLongLong(client* c, long long ll);
void addReplyDouble(client* c, double d);
void addReplyNull(client* c);
void addReplyNullArray(client* c);
void addReplyArrayLen(client* c, long length);
size_t addReplyDeferredLen(client* c);  // 返回占位偏移，稍后用 setDeferredArrayLen 填写
void setDeferredArrayLen(client* c, size_t offset, long length);
void rewriteClientCommandVector(client* c, int argc, ...);  // 改写 argv（用于 AOF 传播，如 EXPIRE→PEXPIREAT）
void replaceClientCommandVector(client* c, int argc, robj** argv);

/* ------------------------- db.cpp ------------------------- */
robj* lookupKey(redisDb* db, robj* key, int flags);
robj* lookupKeyRead(redisDb* db, robj* key);
robj* lookupKeyWrite(redisDb* db, robj* key);
robj* lookupKeyReadOrReply(client* c, robj* key, robj* reply);
robj* lookupKeyWriteOrReply(client* c, robj* key, robj* reply);
void dbAdd(redisDb* db, robj* key, robj* val);
void dbOverwrite(redisDb* db, robj* key, robj* val);
#define SETKEY_KEEPTTL 1
void setKey(client* c, redisDb* db, robj* key, robj* val, int flags);
int dbExists(redisDb* db, robj* key);
int dbDelete(redisDb* db, robj* key);
robj* dbRandomKey(redisDb* db);
robj* dbUnshareStringValue(redisDb* db, robj* key, robj* o);
long long emptyData(int dbnum);
int selectDb(client* c, int id);
void signalModifiedKey(client* c, redisDb* db, robj* key);
void signalFlushedDb(int dbid);
int checkType(client* c, robj* o, int type);
int getLongLongFromObjectOrReply(client* c, robj* o, long long* target, const char* msg);
int getLongFromObjectOrReply(client* c, robj* o, long* target, const char* msg);
int getDoubleFromObjectOrReply(client* c, robj* o, double* target, const char* msg);
int getPositiveLongFromObjectOrReply(client* c, robj* o, long* target, const char* msg);
long long dbTotalServerKeyCount();

/* ------------------------- expire.cpp ------------------------- */
void setExpire(client* c, redisDb* db, robj* key, long long when);
long long getExpire(redisDb* db, robj* key);
int removeExpire(redisDb* db, robj* key);
int expireIfNeeded(redisDb* db, robj* key);
int keyIsExpired(redisDb* db, robj* key);
void activeExpireCycle();
void deleteExpiredKeyAndPropagate(redisDb* db, robj* keyobj);
#define UNIT_SECONDS 0
#define UNIT_MILLISECONDS 1
void expireGenericCommand(client* c, long long basetime, int unit);
void expireCommand(client* c);
void pexpireCommand(client* c);
void expireatCommand(client* c);
void pexpireatCommand(client* c);
void ttlCommand(client* c);
void pttlCommand(client* c);
void expiretimeCommand(client* c);
void pexpiretimeCommand(client* c);
void persistCommand(client* c);
void getexCommand(client* c);

/* ------------------------- 命令实现 ------------------------- */
void pingCommand(client* c);
void echoCommand(client* c);
void commandCommand(client* c);
void infoCommand(client* c);
void configCommand(client* c);
void clientCommand(client* c);
void quitCommand(client* c);
void shutdownCommand(client* c);
void timeCommand(client* c);
// db.cpp
void delCommand(client* c);
void existsCommand(client* c);
void selectCommand(client* c);
void dbsizeCommand(client* c);
void flushdbCommand(client* c);
void flushallCommand(client* c);
void keysCommand(client* c);
void scanCommand(client* c);
void typeCommand(client* c);
void renameCommand(client* c);
void renamenxCommand(client* c);
void randomkeyCommand(client* c);
void objectCommand(client* c);
// t_string.cpp
void setCommand(client* c);
void setnxCommand(client* c);
void setexCommand(client* c);
void psetexCommand(client* c);
void getCommand(client* c);
void getdelCommand(client* c);
void getsetCommand(client* c);
void msetCommand(client* c);
void msetnxCommand(client* c);
void mgetCommand(client* c);
void appendCommand(client* c);
void strlenCommand(client* c);
void incrCommand(client* c);
void decrCommand(client* c);
void incrbyCommand(client* c);
void decrbyCommand(client* c);
void incrbyfloatCommand(client* c);
void getrangeCommand(client* c);
void setrangeCommand(client* c);
// t_list.cpp
unsigned long listTypeLength(const robj* o);
void lpushCommand(client* c);
void rpushCommand(client* c);
void lpushxCommand(client* c);
void rpushxCommand(client* c);
void lpopCommand(client* c);
void rpopCommand(client* c);
void llenCommand(client* c);
void lrangeCommand(client* c);
void lindexCommand(client* c);
void lsetCommand(client* c);
void lremCommand(client* c);
void ltrimCommand(client* c);
void linsertCommand(client* c);
void lmoveCommand(client* c);
void rpoplpushCommand(client* c);
// t_hash.cpp
unsigned long hashTypeLength(const robj* o);
void hashTypeConvert(robj* o);
int hashTypeSet(robj* o, sds field, sds value);
sds hashTypeGetValue(robj* o, sds field);
void hsetCommand(client* c);
void hsetnxCommand(client* c);
void hgetCommand(client* c);
void hmgetCommand(client* c);
void hdelCommand(client* c);
void hlenCommand(client* c);
void hstrlenCommand(client* c);
void hexistsCommand(client* c);
void hgetallCommand(client* c);
void hkeysCommand(client* c);
void hvalsCommand(client* c);
void hincrbyCommand(client* c);
void hincrbyfloatCommand(client* c);
// t_set.cpp
robj* setTypeCreate(sds value, size_t size_hint);
unsigned long setTypeSize(const robj* o);
int setTypeAdd(robj* o, sds value);
int setTypeRemove(robj* o, sds value);
int setTypeIsMember(robj* o, sds value);
void saddCommand(client* c);
void sremCommand(client* c);
void sismemberCommand(client* c);
void smismemberCommand(client* c);
void scardCommand(client* c);
void smembersCommand(client* c);
void smoveCommand(client* c);
void spopCommand(client* c);
void srandmemberCommand(client* c);
void sinterCommand(client* c);
void sinterstoreCommand(client* c);
void sunionCommand(client* c);
void sunionstoreCommand(client* c);
void sdiffCommand(client* c);
void sdiffstoreCommand(client* c);
// t_zset.cpp
unsigned long zsetLength(const robj* zobj);
void zsetConvert(robj* zobj);
int zsetScore(robj* zobj, sds ele, double* score);
int zsetAdd(robj* zobj, double score, sds ele, int in_flags, int* out_flags, double* newscore);
int zsetDel(robj* zobj, sds ele);
long zsetRank(robj* zobj, sds ele, int reverse);
void zaddCommand(client* c);
void zincrbyCommand(client* c);
void zremCommand(client* c);
void zcardCommand(client* c);
void zscoreCommand(client* c);
void zmscoreCommand(client* c);
void zrankCommand(client* c);
void zrevrankCommand(client* c);
void zrangeCommand(client* c);
void zrevrangeCommand(client* c);
void zrangebyscoreCommand(client* c);
void zrevrangebyscoreCommand(client* c);
void zcountCommand(client* c);
void zpopminCommand(client* c);
void zpopmaxCommand(client* c);

/* pubsub.cpp */
int clientSubscriptionsCount(client* c);
int pubsubPublishMessage(robj* channel, robj* message);
void pubsubFreeClient(client* c);
void subscribeCommand(client* c);
void unsubscribeCommand(client* c);
void psubscribeCommand(client* c);
void punsubscribeCommand(client* c);
void publishCommand(client* c);
void pubsubCommand(client* c);

/* multi.cpp */
void initClientMultiState(client* c);
void freeClientMultiState(client* c);
void queueMultiCommand(client* c);
void discardTransaction(client* c);
void flagTransaction(client* c);
void unwatchAllKeys(client* c);
void touchWatchedKey(redisDb* db, robj* key);
void touchAllWatchedKeysInDb(redisDb* db);
void multiCommand(client* c);
void execCommand(client* c);
void discardCommand(client* c);
void watchCommand(client* c);
void unwatchCommand(client* c);

/* evict.cpp */
void updateKeyAccess(robj* o);
unsigned long long estimateObjectIdleTime(robj* o);  // 毫秒
unsigned long LFUDecrAndReturn(robj* o);
size_t freeMemoryGetNotCountedMemory();
int performEvictions();

}  // namespace mredis
