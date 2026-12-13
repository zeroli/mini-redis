// networking：客户端连接管理、请求读取与解析、回复缓冲与写回（对应 Redis networking.c）
#include "anet.h"
#include "server.h"

#include <cstdio>
#include <cstring>

namespace mredis {

/* ------------------------- 客户端生命周期 ------------------------- */

client* createClient(int fd) {
    client* c = new client();
    c->id = server.next_client_id++;
    c->fd = fd;
    c->querybuf = sdsempty();
    c->reply = sdsempty();
    c->ctime = c->lastinteraction = server.unixtime;
    c->watched_keys = listCreate();
    c->pubsub_channels = dictCreate(&objectKeyPointerValueDictType);
    c->pubsub_patterns = listCreate();
    c->pubsub_patterns->free = decrRefCountVoid;
    c->pubsub_patterns->match = [](void* a, void* b) -> int { return equalStringObjects((robj*)a, (robj*)b); };
    selectDb(c, 0);
    if (fd != -1) {
        char err[ANET_ERR_LEN];
        anetNonBlock(err, fd);
        anetEnableTcpNoDelay(err, fd);
        aeCreateFileEvent(server.el, fd, AE_READABLE, readQueryFromClient, c);
        listAddNodeTail(server.clients, c);
        c->client_list_node = listLast(server.clients);
    } else {
        c->flags |= CLIENT_FAKE;
    }
    return c;
}

void freeClientArgv(client* c) {
    for (int j = 0; j < c->argc; j++) decrRefCount(c->argv[j]);
    delete[] c->argv;
    c->argv = nullptr;
    c->argc = 0;
    c->cmd = nullptr;
}

// 一条命令执行完毕后重置，为下一条命令做准备
void resetClient(client* c) { freeClientArgv(c); }

void freeClient(client* c) {
    if (server.current_client == c) server.current_client = nullptr;
    if (c->fd != -1) {
        aeDeleteFileEvent(server.el, c->fd, AE_READABLE | AE_WRITABLE);
        anetClose(c->fd);
        c->fd = -1;
    }
    if (c->client_list_node) listDelNode(server.clients, c->client_list_node);
    if (c->flags & CLIENT_PENDING_WRITE) {
        listNode* ln = listSearchKey(server.clients_pending_write, c);
        if (ln) listDelNode(server.clients_pending_write, ln);
    }
    if (c->flags & CLIENT_CLOSE_ASAP) {
        listNode* ln = listSearchKey(server.clients_to_close, c);
        if (ln) listDelNode(server.clients_to_close, ln);
    }
    pubsubFreeClient(c);
    unwatchAllKeys(c);
    freeClientMultiState(c);
    listRelease(c->watched_keys);
    dictRelease(c->pubsub_channels);
    listRelease(c->pubsub_patterns);
    freeClientArgv(c);
    if (c->name) decrRefCount(c->name);
    sdsfree(c->querybuf);
    sdsfree(c->reply);
    delete c;
}

// 在事件处理过程中不能直接 free 当前客户端（调用栈上还在使用），放入队列稍后释放
void freeClientAsync(client* c) {
    if (c->flags & CLIENT_CLOSE_ASAP) return;
    c->flags |= CLIENT_CLOSE_ASAP;
    listAddNodeTail(server.clients_to_close, c);
}

void freeClientsInAsyncFreeQueue() {
    while (listLength(server.clients_to_close)) {
        listNode* ln = listFirst(server.clients_to_close);
        client* c = (client*)listNodeValue(ln);
        c->flags &= ~CLIENT_CLOSE_ASAP;
        listDelNode(server.clients_to_close, ln);
        freeClient(c);
    }
}

void acceptTcpHandler(aeEventLoop*, int fd, void*, int) {
    char cip[46];
    int cport;
    char err[ANET_ERR_LEN];
    int cfd = anetTcpAccept(err, fd, cip, sizeof(cip), &cport);
    if (cfd == ANET_ERR) return;
    if (listLength(server.clients) >= (unsigned long)server.maxclients) {
        const char* msg = "-ERR max number of clients reached\r\n";
        anetWrite(cfd, msg, (int)std::strlen(msg));
        anetClose(cfd);
        server.stat_rejected_conn++;
        return;
    }
    client* c = createClient(cfd);
    std::snprintf(c->ip, sizeof(c->ip), "%s", cip);
    c->port = cport;
    server.stat_numconnections++;
    serverLog(LL_VERBOSE, "Accepted %s:%d", cip, cport);
}

/* ------------------------- 读取与解析 ------------------------- */

void processCommandArgs(client* c, std::vector<robj*>& args) {
    c->argc = (int)args.size();
    c->argv = new robj*[c->argc];
    for (int i = 0; i < c->argc; i++) c->argv[i] = args[i];
    args.clear();
    if (processCommand(c) == C_OK) resetClient(c);
}

// 循环解析 querybuf 中的完整命令并执行（pipeline 中的多条命令在一次 read 后依次处理）
void processInputBuffer(client* c) {
    while (c->qb_pos < sdslen(c->querybuf)) {
        if (c->flags & (CLIENT_CLOSE_AFTER_REPLY | CLIENT_CLOSE_ASAP)) break;
        RespParseResult r = respParseCommand(&c->parser, c->querybuf, &c->qb_pos);
        if (r == RESP_PARSE_INCOMPLETE) break;
        if (r == RESP_PARSE_ERR) {
            addReplyError(c, c->parser.err.c_str());
            c->flags |= CLIENT_CLOSE_AFTER_REPLY;
            c->parser.reset();
            break;
        }
        if (c->parser.argv.empty()) continue;  // 空行
        server.current_client = c;
        processCommandArgs(c, c->parser.argv);
        if (server.current_client == nullptr) return;  // 客户端已在命令中被释放
        server.current_client = nullptr;
    }
    // 统一裁掉已消费部分，而不是每条命令都 memmove
    if (c->qb_pos) {
        sdsrange(c->querybuf, (ptrdiff_t)c->qb_pos, -1);
        c->qb_pos = 0;
    }
}

void readQueryFromClient(aeEventLoop*, int fd, void* privdata, int) {
    client* c = (client*)privdata;
    size_t readlen = PROTO_IOBUF_LEN;
    // 正在读取一个大 bulk 参数时，尽量一次读满剩余部分
    if (c->parser.reqtype == PROTO_REQ_MULTIBULK && c->parser.bulklen >= PROTO_MBULK_BIG_ARG) {
        size_t remaining = (size_t)(c->parser.bulklen + 2) - (sdslen(c->querybuf) - c->qb_pos);
        if (remaining > 0 && remaining < readlen) readlen = remaining;
    }
    size_t qblen = sdslen(c->querybuf);
    c->querybuf = sdsMakeRoomFor(c->querybuf, readlen);
    int nread = anetRead(fd, c->querybuf + qblen, (int)readlen);
    if (nread == 0) {
        serverLog(LL_VERBOSE, "Client closed connection id=%llu", (unsigned long long)c->id);
        freeClient(c);
        return;
    }
    if (nread < 0) {
        if (anetWouldBlock()) return;
        freeClient(c);
        return;
    }
    sdsIncrLen(c->querybuf, nread);  // 直接 read 进 sds 尾部，再修正长度
    c->lastinteraction = server.unixtime;
    processInputBuffer(c);
}

/* ------------------------- 回复缓冲 ------------------------- */

// 返回 C_OK 表示可以写入回复。真实客户端第一次有待写数据时进入 clients_pending_write 队列，
// 在 beforeSleep 中统一写出（而不是每条回复都 write 一次）。
static int prepareClientToWrite(client* c) {
    if (c->flags & CLIENT_CLOSE_ASAP) return C_ERR;
    if (c->fd != -1 && !(c->flags & CLIENT_PENDING_WRITE)) {
        c->flags |= CLIENT_PENDING_WRITE;
        listAddNodeHead(server.clients_pending_write, c);
    }
    return C_OK;
}

void addReplyProto(client* c, const char* s, size_t len) {
    if (prepareClientToWrite(c) != C_OK) return;
    c->reply = sdscatlen(c->reply, s, len);
}

void addReply(client* c, robj* obj) {
    char buf[32];
    size_t len;
    const char* p = objectGetStringView(obj, buf, sizeof(buf), &len);
    addReplyProto(c, p, len);
}

void addReplySds(client* c, sds s) {
    addReplyProto(c, s, sdslen(s));
    sdsfree(s);
}

void addReplyError(client* c, const char* err) {
    if (prepareClientToWrite(c) != C_OK) return;
    c->reply = respAddError(c->reply, err);
}

void addReplyErrorFormat(client* c, const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    char buf[1024];
    std::vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    addReplyError(c, buf);
}

void addReplyErrorArity(client* c) {
    addReplyErrorFormat(c, "wrong number of arguments for '%s' command", c->cmd ? c->cmd->declared_name : "?");
}

void addReplyStatus(client* c, const char* status) {
    if (prepareClientToWrite(c) != C_OK) return;
    c->reply = respAddSimpleString(c->reply, status);
}

void addReplyLongLong(client* c, long long ll) {
    if (ll == 0) addReply(c, shared.czero);
    else if (ll == 1) addReply(c, shared.cone);
    else if (prepareClientToWrite(c) == C_OK) c->reply = respAddInteger(c->reply, ll);
}

void addReplyBulkCBuffer(client* c, const void* p, size_t len) {
    if (prepareClientToWrite(c) != C_OK) return;
    c->reply = respAddBulk(c->reply, (const char*)p, len);
}

void addReplyBulk(client* c, robj* obj) {
    if (prepareClientToWrite(c) != C_OK) return;
    c->reply = respAddBulkObject(c->reply, obj);
}

void addReplyBulkCString(client* c, const char* s) {
    if (!s) addReplyNull(c);
    else addReplyBulkCBuffer(c, s, std::strlen(s));
}

void addReplyBulkSds(client* c, sds s) {
    addReplyBulkCBuffer(c, s, sdslen(s));
    sdsfree(s);
}

void addReplyBulkLongLong(client* c, long long ll) {
    char buf[32];
    int len = ll2string(buf, sizeof(buf), ll);
    addReplyBulkCBuffer(c, buf, len);
}

void addReplyDouble(client* c, double d) {
    if (prepareClientToWrite(c) != C_OK) return;
    c->reply = respAddDouble(c->reply, d);
}

void addReplyNull(client* c) { addReply(c, shared.null_bulk); }
void addReplyNullArray(client* c) { addReply(c, shared.null_array); }

void addReplyArrayLen(client* c, long length) {
    if (length < 32 && length >= 0) addReply(c, shared.mbulkhdr[length]);
    else if (prepareClientToWrite(c) == C_OK) c->reply = respAddArrayLen(c->reply, length);
}

// 事先不知道数组长度时（KEYS、SCAN、ZRANGEBYSCORE…）先记下位置，最后再补上 "*N\r\n"
size_t addReplyDeferredLen(client* c) {
    prepareClientToWrite(c);
    return sdslen(c->reply);
}

void setDeferredArrayLen(client* c, size_t offset, long length) {
    char hdr[32];
    int n = std::snprintf(hdr, sizeof(hdr), "*%ld\r\n", length);
    size_t oldlen = sdslen(c->reply);
    c->reply = sdsMakeRoomFor(c->reply, n);
    std::memmove(c->reply + offset + n, c->reply + offset, oldlen - offset);
    std::memcpy(c->reply + offset, hdr, n);
    sdsIncrLen(c->reply, n);
}

void rewriteClientCommandVector(client* c, int argc, ...) {
    va_list ap;
    va_start(ap, argc);
    robj** argv = new robj*[argc];
    for (int j = 0; j < argc; j++) {
        argv[j] = va_arg(ap, robj*);
        incrRefCount(argv[j]);
    }
    va_end(ap);
    redisCommand* cmd = c->cmd;
    freeClientArgv(c);
    c->argv = argv;
    c->argc = argc;
    c->cmd = cmd;
}

// 用调用者构造好的 argv 数组整体替换（接管数组及其中对象的引用）
void replaceClientCommandVector(client* c, int argc, robj** argv) {
    redisCommand* cmd = c->cmd;
    freeClientArgv(c);
    c->argv = argv;
    c->argc = argc;
    c->cmd = cmd;
}

/* ------------------------- 写回 ------------------------- */

static void sendReplyToClient(aeEventLoop*, int, void* privdata, int) { writeToClient((client*)privdata, 1); }

// 返回 C_ERR 表示客户端已被释放
int writeToClient(client* c, int handler_installed) {
    while (c->sentlen < sdslen(c->reply)) {
        int n = anetWrite(c->fd, c->reply + c->sentlen, (int)(sdslen(c->reply) - c->sentlen));
        if (n <= 0) {
            if (n < 0 && anetWouldBlock()) break;
            freeClientAsync(c);
            return C_ERR;
        }
        c->sentlen += n;
    }
    if (c->sentlen == sdslen(c->reply)) {
        sdsclear(c->reply);
        c->sentlen = 0;
        if (handler_installed) aeDeleteFileEvent(server.el, c->fd, AE_WRITABLE);
        if (c->flags & CLIENT_CLOSE_AFTER_REPLY) {
            freeClientAsync(c);
            return C_ERR;
        }
    }
    return C_OK;
}

// beforeSleep 中调用：先尝试直接写，写不完才注册可写事件
int handleClientsWithPendingWrites() {
    int processed = 0;
    while (listLength(server.clients_pending_write)) {
        listNode* ln = listFirst(server.clients_pending_write);
        client* c = (client*)listNodeValue(ln);
        c->flags &= ~CLIENT_PENDING_WRITE;
        listDelNode(server.clients_pending_write, ln);
        processed++;
        if (writeToClient(c, 0) == C_ERR) continue;
        if (c->sentlen < sdslen(c->reply) && !(aeGetFileEvents(server.el, c->fd) & AE_WRITABLE))
            aeCreateFileEvent(server.el, c->fd, AE_WRITABLE, sendReplyToClient, c);
    }
    return processed;
}

}  // namespace mredis
