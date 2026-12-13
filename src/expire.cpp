// expire：键过期（对应 Redis expire.c 与 db.c 中的 expireIfNeeded）
//
// Redis 组合使用两种策略删除过期键：
//   1. 惰性删除：每次访问键之前检查（expireIfNeeded），访问不到的键不会被删除；
//   2. 定期删除：serverCron 中调用 activeExpireCycle，在限定时间内抽样扫描过期表。
#include <climits>
#include <cstring>
#include <vector>
#include "aof.h"
#include "server.h"

namespace mredis {

#define ACTIVE_EXPIRE_CYCLE_KEYS_PER_LOOP 20  // 每轮每个 db 抽查的键数
#define ACTIVE_EXPIRE_CYCLE_SLOW_TIME_PERC 25  // 每次 cron 最多占用 CPU 的百分比
#define ACTIVE_EXPIRE_CYCLE_ACCEPTABLE_STALE 10  // 过期比例低于 10% 就不再继续扫描该 db

int keyIsExpired(redisDb* db, robj* key) {
    long long when = getExpire(db, key);
    if (when < 0) return 0;
    if (server.loading) return 0;  // 加载 RDB/AOF 期间不删除，交给加载完成后处理
    return mstime() > when;
}

// 删除一个过期键，并向 AOF 追加一条 DEL：重放时不依赖时间也能得到一致结果
void deleteExpiredKeyAndPropagate(redisDb* db, robj* keyobj) {
    dbDelete(db, keyobj);
    server.stat_expiredkeys++;
    propagateDeletion(db, keyobj);
    signalModifiedKey(nullptr, db, keyobj);
}

// 惰性删除：返回 1 表示键已过期并被删除
int expireIfNeeded(redisDb* db, robj* key) {
    if (!keyIsExpired(db, key)) return 0;
    deleteExpiredKeyAndPropagate(db, key);
    return 1;
}

/* ------------------------- 定期删除 ------------------------- */

static void expireScanCallback(void* privdata, const dictEntry* de) {
    auto* sampled = (std::vector<std::pair<sds, long long>>*)privdata;
    sampled->push_back({(sds)dictGetKey(de), dictGetSignedIntegerVal(de)});
}

// 对应 Redis 6+ 的 activeExpireCycle(ACTIVE_EXPIRE_CYCLE_SLOW)：
//   * 用 expires_cursor 按桶扫描过期表（而不是随机抽样），保证最终能扫完所有键；
//   * 某个 db 里过期键比例高于 10% 就继续扫描它；
//   * 整体耗时不超过 1000/hz 毫秒的 25%，避免阻塞事件循环。
void activeExpireCycle() {
    static int current_db = 0;  // 跨调用记住扫描进度
    long long start = ustime();
    long long timelimit = 1000000LL * ACTIVE_EXPIRE_CYCLE_SLOW_TIME_PERC / server.hz / 100;
    if (timelimit <= 0) timelimit = 1;
    bool timelimit_exit = false;
    int dbs_per_call = server.dbnum;

    for (int j = 0; j < dbs_per_call && !timelimit_exit; j++) {
        redisDb* db = &server.db[current_db % server.dbnum];
        current_db++;
        unsigned long expired, sampled;
        int iteration = 0;
        do {
            unsigned long num = dictSize(db->expires);
            if (num == 0) {
                db->avg_ttl = 0;
                break;
            }
            long long now = mstime();
            long long ttl_sum = 0;
            int ttl_samples = 0;
            expired = sampled = 0;
            if (num > ACTIVE_EXPIRE_CYCLE_KEYS_PER_LOOP) num = ACTIVE_EXPIRE_CYCLE_KEYS_PER_LOOP;
            // 扫描空桶也计入成本，防止过期表很稀疏时空转
            unsigned long max_buckets = num * 20, checked_buckets = 0;
            std::vector<std::pair<sds, long long>> batch;
            while (sampled < num && checked_buckets < max_buckets) {
                batch.clear();
                db->expires_cursor = dictScan(db->expires, db->expires_cursor, expireScanCallback, &batch);
                checked_buckets++;
                // dictScan 回调中不能删除，先收集再处理
                for (auto& kv : batch) {
                    sampled++;
                    if (now > kv.second) {
                        robj* keyobj = createStringObject(kv.first, sdslen(kv.first));
                        deleteExpiredKeyAndPropagate(db, keyobj);
                        decrRefCount(keyobj);
                        expired++;
                    } else {
                        ttl_sum += kv.second - now;
                        ttl_samples++;
                    }
                }
                if (db->expires_cursor == 0) break;
            }
            if (ttl_samples) {
                long long avg = ttl_sum / ttl_samples;
                // 平滑：新样本只占 2% 权重（与 Redis 相同）
                db->avg_ttl = db->avg_ttl == 0 ? avg : (db->avg_ttl / 50) * 49 + (avg / 50);
            }
            if ((++iteration & 0xf) == 0 && ustime() - start > timelimit) {
                timelimit_exit = true;
                break;
            }
        } while (sampled == 0 || expired * 100 / sampled > ACTIVE_EXPIRE_CYCLE_ACCEPTABLE_STALE);
    }
}

/* ------------------------- 命令 ------------------------- */

// EXPIRE/PEXPIRE/EXPIREAT/PEXPIREAT 的通用实现。basetime 为 0 表示绝对时间；unit 为秒或毫秒
// 选项（Redis 7）：NX 仅在无 TTL 时设置，XX 仅在已有 TTL 时设置，GT/LT 仅在新 TTL 更大/更小时设置
void expireGenericCommand(client* c, long long basetime, int unit) {
    robj* key = c->argv[1];
    long long when;
    if (getLongLongFromObjectOrReply(c, c->argv[2], &when, nullptr) != C_OK) return;
    int nx = 0, xx = 0, gt = 0, lt = 0;
    for (int j = 3; j < c->argc; j++) {
        sds a = (sds)c->argv[j]->ptr;
        if (!strcasecmp(a, "nx")) nx = 1;
        else if (!strcasecmp(a, "xx")) xx = 1;
        else if (!strcasecmp(a, "gt")) gt = 1;
        else if (!strcasecmp(a, "lt")) lt = 1;
        else {
            addReplyErrorFormat(c, "Unsupported option %s", a);
            return;
        }
    }
    if (nx && (xx || gt || lt)) {
        addReplyError(c, "NX and XX, GT or LT options at the same time are not compatible");
        return;
    }
    if (gt && lt) {
        addReplyError(c, "GT and LT options at the same time are not compatible");
        return;
    }
    if (unit == UNIT_SECONDS) {
        if (when > LLONG_MAX / 1000 || when < LLONG_MIN / 1000) {
            addReplyErrorFormat(c, "invalid expire time in '%s' command", c->cmd->declared_name);
            return;
        }
        when *= 1000;
    }
    if (when > LLONG_MAX - basetime) {
        addReplyErrorFormat(c, "invalid expire time in '%s' command", c->cmd->declared_name);
        return;
    }
    when += basetime;

    if (lookupKeyWrite(c->db, key) == nullptr) {
        addReply(c, shared.czero);
        return;
    }
    long long current = getExpire(c->db, key);
    if (nx && current != -1) {
        addReply(c, shared.czero);
        return;
    }
    if (xx && current == -1) {
        addReply(c, shared.czero);
        return;
    }
    // 无 TTL 视为无穷大
    if (gt && (current == -1 || when <= current)) {
        addReply(c, shared.czero);
        return;
    }
    if (lt && current != -1 && when >= current) {
        addReply(c, shared.czero);
        return;
    }

    if (when <= mstime() && !server.loading) {
        // 过期时间已经过去：直接删除，传播为 DEL
        dbDelete(c->db, key);
        server.dirty++;
        signalModifiedKey(c, c->db, key);
        rewriteClientCommandVector(c, 2, shared.del, key);
        addReply(c, shared.cone);
        return;
    }
    setExpire(c, c->db, key, when);
    signalModifiedKey(c, c->db, key);
    server.dirty++;
    // 统一改写为 PEXPIREAT 绝对时间，AOF 重放时不会因为加载耗时而延长 TTL
    robj* whenobj = createStringObjectFromLongLong(when);
    rewriteClientCommandVector(c, 3, shared.pexpireat, key, whenobj);
    decrRefCount(whenobj);
    addReply(c, shared.cone);
}

void expireCommand(client* c) { expireGenericCommand(c, mstime(), UNIT_SECONDS); }
void pexpireCommand(client* c) { expireGenericCommand(c, mstime(), UNIT_MILLISECONDS); }
void expireatCommand(client* c) { expireGenericCommand(c, 0, UNIT_SECONDS); }
void pexpireatCommand(client* c) { expireGenericCommand(c, 0, UNIT_MILLISECONDS); }

// output_ms：PTTL/PEXPIRETIME 返回毫秒；output_abs：EXPIRETIME 返回绝对时间
static void ttlGenericCommand(client* c, int output_ms, int output_abs) {
    if (lookupKey(c->db, c->argv[1], LOOKUP_NOTOUCH) == nullptr) {
        addReplyLongLong(c, -2);
        return;
    }
    long long expire = getExpire(c->db, c->argv[1]);
    if (expire == -1) {
        addReplyLongLong(c, -1);
        return;
    }
    long long ttl = output_abs ? expire : expire - mstime();
    if (ttl < 0) ttl = 0;
    addReplyLongLong(c, output_ms ? ttl : (ttl + 500) / 1000);
}

void ttlCommand(client* c) { ttlGenericCommand(c, 0, 0); }
void pttlCommand(client* c) { ttlGenericCommand(c, 1, 0); }
void expiretimeCommand(client* c) { ttlGenericCommand(c, 0, 1); }
void pexpiretimeCommand(client* c) { ttlGenericCommand(c, 1, 1); }

void persistCommand(client* c) {
    if (lookupKeyWrite(c->db, c->argv[1]) && removeExpire(c->db, c->argv[1])) {
        signalModifiedKey(c, c->db, c->argv[1]);
        server.dirty++;
        addReply(c, shared.cone);
    } else {
        addReply(c, shared.czero);
    }
}

}  // namespace mredis
