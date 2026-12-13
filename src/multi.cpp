// multi.cpp —— 事务 MULTI/EXEC/DISCARD 与乐观锁 WATCH（对应 Redis 的 multi.c）
//
// Redis 事务的本质：
//   1. MULTI 之后，命令不执行，只做语法检查（命令是否存在、参数个数）然后入队，回复 +QUEUED；
//   2. EXEC 时一次性顺序执行队列中的全部命令。单线程模型保证执行期间不会穿插其它客户端的命令 —— 这就是“隔离性”；
//   3. 没有回滚：某条命令运行时出错（如 WRONGTYPE），其余命令照常执行；
//   4. WATCH 提供乐观锁（CAS）：被 WATCH 的键在 EXEC 前被任何人修改过，EXEC 返回 nil，整个事务不执行。
#include <cstring>

#include "server.h"

namespace mredis {

/* ------------------------- 命令队列 ------------------------- */

void initClientMultiState(client* c) {
    c->mstate.commands = nullptr;
    c->mstate.count = 0;
}

void freeClientMultiState(client* c) {
    for (int j = 0; j < c->mstate.count; j++) {
        multiCmd* mc = &c->mstate.commands[j];
        for (int i = 0; i < mc->argc; i++) decrRefCount(mc->argv[i]);
        delete[] mc->argv;
    }
    delete[] c->mstate.commands;
    initClientMultiState(c);
}

// 把当前命令（c->argv）追加到事务队列。argv 的所有权转移给队列
void queueMultiCommand(client* c) {
    // 已经确定会失败的事务没必要再占内存
    if (c->flags & CLIENT_DIRTY_EXEC) return;
    multiCmd* cmds = new multiCmd[c->mstate.count + 1];
    for (int j = 0; j < c->mstate.count; j++) cmds[j] = c->mstate.commands[j];
    delete[] c->mstate.commands;
    c->mstate.commands = cmds;
    multiCmd* mc = &cmds[c->mstate.count++];
    mc->cmd = c->cmd;
    mc->argc = c->argc;
    mc->argv = c->argv;
    // 交出 argv 后清空，resetClient 不会再释放它们
    c->argv = nullptr;
    c->argc = 0;
}

void discardTransaction(client* c) {
    freeClientMultiState(c);
    c->flags &= ~(CLIENT_MULTI | CLIENT_DIRTY_CAS | CLIENT_DIRTY_EXEC);
    unwatchAllKeys(c);
}

// 入队阶段发现错误（未知命令、参数个数错误等）：标记事务，EXEC 时直接拒绝
void flagTransaction(client* c) {
    if (c->flags & CLIENT_MULTI) c->flags |= CLIENT_DIRTY_EXEC;
}

void multiCommand(client* c) {
    if (c->flags & CLIENT_MULTI) {
        addReplyError(c, "MULTI calls can not be nested");
        return;
    }
    c->flags |= CLIENT_MULTI;
    addReply(c, shared.ok);
}

void discardCommand(client* c) {
    if (!(c->flags & CLIENT_MULTI)) {
        addReplyError(c, "DISCARD without MULTI");
        return;
    }
    discardTransaction(c);
    addReply(c, shared.ok);
}

void execCommand(client* c) {
    if (!(c->flags & CLIENT_MULTI)) {
        addReplyError(c, "EXEC without MULTI");
        return;
    }
    // 入队时有错误 → EXECABORT；WATCH 的键被改过 → nil（客户端据此重试）
    if (c->flags & (CLIENT_DIRTY_CAS | CLIENT_DIRTY_EXEC)) {
        if (c->flags & CLIENT_DIRTY_EXEC)
            addReply(c, shared.execaborterr);
        else
            addReply(c, shared.null_array);
        discardTransaction(c);
        return;
    }

    // 执行前就取消 WATCH：事务自己修改被 WATCH 的键不应让自己失败，也节省后续 touch 的开销
    unwatchAllKeys(c);

    robj** orig_argv = c->argv;
    int orig_argc = c->argc;
    redisCommand* orig_cmd = c->cmd;

    addReplyArrayLen(c, c->mstate.count);
    for (int j = 0; j < c->mstate.count; j++) {
        multiCmd* mc = &c->mstate.commands[j];
        c->argc = mc->argc;
        c->argv = mc->argv;
        c->cmd = mc->cmd;
        // 每条命令照常经过 call()：统计、AOF 传播都和单独执行一致。
        // 注意：真实 Redis 会在 AOF 里用 MULTI ... EXEC 包裹这些命令，保证重放时的原子性，本项目简化为逐条传播
        call(c, CMD_CALL_FULL);
        // 命令可能改写了 argv（如 EXPIRE → PEXPIREAT），写回队列以便正确释放
        mc->argc = c->argc;
        mc->argv = c->argv;
    }
    c->argv = orig_argv;
    c->argc = orig_argc;
    c->cmd = orig_cmd;
    discardTransaction(c);
}

/* ------------------------- WATCH ------------------------- */

// 客户端侧记录：WATCH 了哪个库的哪个键
struct watchedKey {
    robj* key;
    redisDb* db;
};

static void watchForKey(client* c, robj* key) {
    listIter li;
    listNode* ln;
    listRewind(c->watched_keys, &li);
    while ((ln = listNext(&li))) {
        auto* wk = (watchedKey*)listNodeValue(ln);
        if (wk->db == c->db && equalStringObjects(key, wk->key)) return;  // 已经 WATCH 过
    }
    // 库侧：key → list<client*>，键被修改时能快速找到所有关心它的客户端
    list* clients = (list*)dictFetchValue(c->db->watched_keys, key);
    if (!clients) {
        clients = listCreate();
        incrRefCount(key);
        dictAdd(c->db->watched_keys, key, clients);
    }
    listAddNodeTail(clients, c);

    auto* wk = new watchedKey{key, c->db};
    incrRefCount(key);
    listAddNodeTail(c->watched_keys, wk);
}

void unwatchAllKeys(client* c) {
    if (listLength(c->watched_keys) == 0) return;
    listIter li;
    listNode* ln;
    listRewind(c->watched_keys, &li);
    while ((ln = listNext(&li))) {
        auto* wk = (watchedKey*)listNodeValue(ln);
        list* clients = (list*)dictFetchValue(wk->db->watched_keys, wk->key);
        if (clients) {
            listNode* cn = listSearchKey(clients, c);
            if (cn) listDelNode(clients, cn);
            if (listLength(clients) == 0) dictDelete(wk->db->watched_keys, wk->key);
        }
        decrRefCount(wk->key);
        delete wk;
    }
    listEmpty(c->watched_keys);
}

// 由 signalModifiedKey 调用：所有 WATCH 该键的客户端标记 CLIENT_DIRTY_CAS
void touchWatchedKey(redisDb* db, robj* key) {
    if (!db || dictSize(db->watched_keys) == 0) return;
    list* clients = (list*)dictFetchValue(db->watched_keys, key);
    if (!clients) return;
    listIter li;
    listNode* ln;
    listRewind(clients, &li);
    while ((ln = listNext(&li))) ((client*)listNodeValue(ln))->flags |= CLIENT_DIRTY_CAS;
}

// FLUSHDB/FLUSHALL：该库所有被 WATCH 的键都视为被修改
void touchAllWatchedKeysInDb(redisDb* db) {
    dictIterator* di = dictGetIterator(db->watched_keys);
    dictEntry* de;
    while ((de = dictNext(di))) {
        listIter li;
        listNode* ln;
        listRewind((list*)dictGetVal(de), &li);
        while ((ln = listNext(&li))) ((client*)listNodeValue(ln))->flags |= CLIENT_DIRTY_CAS;
    }
    dictReleaseIterator(di);
}

void watchCommand(client* c) {
    if (c->flags & CLIENT_MULTI) {
        addReplyError(c, "WATCH inside MULTI is not allowed");
        return;
    }
    for (int j = 1; j < c->argc; j++) watchForKey(c, c->argv[j]);
    addReply(c, shared.ok);
}

void unwatchCommand(client* c) {
    unwatchAllKeys(c);
    c->flags &= ~CLIENT_DIRTY_CAS;
    addReply(c, shared.ok);
}

}  // namespace mredis
