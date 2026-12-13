// pubsub.cpp —— 发布/订阅（对应 Redis 的 pubsub.c）
//
// 两套索引，双向维护：
//   服务器侧：server.pubsub_channels  channel → list<client*>（PUBLISH 时 O(1) 找到订阅者）
//             server.pubsub_patterns  pattern → list<client*>（PUBLISH 时需要遍历所有模式做 glob 匹配）
//   客户端侧：c->pubsub_channels（dict，channel → NULL）、c->pubsub_patterns（list<pattern>）
//             用于 UNSUBSCRIBE 无参数时“退订全部”、断开连接时清理、以及计算订阅数。
// 发布/订阅与键空间完全无关：不属于任何 db，也不会写入 RDB/AOF。
#include <cstring>
#include <vector>

#include "server.h"
#include "util.h"

namespace mredis {

// 客户端当前订阅总数（频道 + 模式）
int clientSubscriptionsCount(client* c) {
    return (int)(dictSize(c->pubsub_channels) + listLength(c->pubsub_patterns));
}

// 订阅/退订确认消息：["subscribe", channel, 当前订阅数]
static void addReplyPubsubAck(client* c, robj* kind, robj* channel) {
    addReplyArrayLen(c, 3);
    addReply(c, kind);
    if (channel)
        addReplyBulk(c, channel);
    else
        addReplyNull(c);
    addReplyLongLong(c, clientSubscriptionsCount(c));
}

static void updatePubsubFlag(client* c) {
    if (clientSubscriptionsCount(c) > 0)
        c->flags |= CLIENT_PUBSUB;
    else
        c->flags &= ~CLIENT_PUBSUB;
}

// 在 server 侧的 key → list<client*> 字典中加入/删除一个客户端
static void serverIndexAdd(dict* d, robj* key, client* c) {
    dictEntry* de = dictFind(d, key);
    list* clients;
    if (!de) {
        clients = listCreate();
        incrRefCount(key);
        dictAdd(d, key, clients);
    } else {
        clients = (list*)dictGetVal(de);
    }
    listAddNodeTail(clients, c);
}

static void serverIndexDel(dict* d, robj* key, client* c) {
    dictEntry* de = dictFind(d, key);
    if (!de) return;
    list* clients = (list*)dictGetVal(de);
    listNode* ln = listSearchKey(clients, c);
    if (ln) listDelNode(clients, ln);
    // 没有订阅者了就删除整个条目，避免频道字典无限增长
    if (listLength(clients) == 0) dictDelete(d, key);
}

/* ------------------------- 频道 ------------------------- */

// 返回 1 表示新订阅成功，0 表示已订阅
int pubsubSubscribeChannel(client* c, robj* channel) {
    int retval = 0;
    if (dictAdd(c->pubsub_channels, channel, nullptr) == DICT_OK) {
        retval = 1;
        incrRefCount(channel);
        serverIndexAdd(server.pubsub_channels, channel, c);
    }
    updatePubsubFlag(c);
    addReplyPubsubAck(c, shared.subscribebulk, channel);
    return retval;
}

int pubsubUnsubscribeChannel(client* c, robj* channel, int notify) {
    int retval = 0;
    incrRefCount(channel);  // channel 可能正是字典里的键，删除前先保护一下
    if (dictFind(c->pubsub_channels, channel)) {
        retval = 1;
        serverIndexDel(server.pubsub_channels, channel, c);
        dictDelete(c->pubsub_channels, channel);
    }
    updatePubsubFlag(c);
    if (notify) addReplyPubsubAck(c, shared.unsubscribebulk, channel);
    decrRefCount(channel);
    return retval;
}

int pubsubUnsubscribeAllChannels(client* c, int notify) {
    int count = 0;
    // 先收集再删除：删除时会修改正在遍历的字典
    std::vector<robj*> channels;
    dictIterator* di = dictGetIterator(c->pubsub_channels);
    dictEntry* de;
    while ((de = dictNext(di))) {
        robj* ch = (robj*)dictGetKey(de);
        incrRefCount(ch);
        channels.push_back(ch);
    }
    dictReleaseIterator(di);
    for (robj* ch : channels) {
        count += pubsubUnsubscribeChannel(c, ch, notify);
        decrRefCount(ch);
    }
    // 一个都没订阅时 Redis 仍然回复一条 channel 为 nil 的退订消息
    if (notify && count == 0) addReplyPubsubAck(c, shared.unsubscribebulk, nullptr);
    return count;
}

/* ------------------------- 模式 ------------------------- */

int pubsubSubscribePattern(client* c, robj* pattern) {
    int retval = 0;
    if (!listSearchKey(c->pubsub_patterns, pattern)) {
        retval = 1;
        incrRefCount(pattern);
        listAddNodeTail(c->pubsub_patterns, pattern);
        serverIndexAdd(server.pubsub_patterns, pattern, c);
    }
    updatePubsubFlag(c);
    addReplyPubsubAck(c, shared.psubscribebulk, pattern);
    return retval;
}

int pubsubUnsubscribePattern(client* c, robj* pattern, int notify) {
    int retval = 0;
    incrRefCount(pattern);
    listNode* ln = listSearchKey(c->pubsub_patterns, pattern);
    if (ln) {
        retval = 1;
        listDelNode(c->pubsub_patterns, ln);
        serverIndexDel(server.pubsub_patterns, pattern, c);
    }
    updatePubsubFlag(c);
    if (notify) addReplyPubsubAck(c, shared.punsubscribebulk, pattern);
    decrRefCount(pattern);
    return retval;
}

int pubsubUnsubscribeAllPatterns(client* c, int notify) {
    int count = 0;
    while (listLength(c->pubsub_patterns)) {
        robj* pat = (robj*)listNodeValue(listFirst(c->pubsub_patterns));
        count += pubsubUnsubscribePattern(c, pat, notify);
    }
    if (notify && count == 0) addReplyPubsubAck(c, shared.punsubscribebulk, nullptr);
    return count;
}

/* ------------------------- 发布 ------------------------- */

// 把消息投递给所有订阅者，返回接收到消息的客户端数量
int pubsubPublishMessage(robj* channel, robj* message) {
    int receivers = 0;
    listIter li;
    listNode* ln;

    // 1. 精确匹配的频道：一次字典查找
    dictEntry* de = dictFind(server.pubsub_channels, channel);
    if (de) {
        listRewind((list*)dictGetVal(de), &li);
        while ((ln = listNext(&li))) {
            client* c = (client*)listNodeValue(ln);
            addReplyArrayLen(c, 3);
            addReply(c, shared.messagebulk);
            addReplyBulk(c, channel);
            addReplyBulk(c, message);
            receivers++;
        }
    }

    // 2. 模式：必须遍历每一个模式做 glob 匹配，模式越多 PUBLISH 越慢
    robj* ch = getDecodedObject(channel);
    dictIterator* di = dictGetIterator(server.pubsub_patterns);
    while ((de = dictNext(di))) {
        robj* pat = (robj*)dictGetKey(de);
        if (!stringmatchlen((char*)pat->ptr, (int)sdslen((sds)pat->ptr), (char*)ch->ptr, (int)sdslen((sds)ch->ptr), 0))
            continue;
        listRewind((list*)dictGetVal(de), &li);
        while ((ln = listNext(&li))) {
            client* c = (client*)listNodeValue(ln);
            addReplyArrayLen(c, 4);
            addReply(c, shared.pmessagebulk);
            addReplyBulk(c, pat);
            addReplyBulk(c, channel);
            addReplyBulk(c, message);
            receivers++;
        }
    }
    dictReleaseIterator(di);
    decrRefCount(ch);
    return receivers;
}

// 客户端断开时调用：清理两侧索引
void pubsubFreeClient(client* c) {
    pubsubUnsubscribeAllChannels(c, 0);
    pubsubUnsubscribeAllPatterns(c, 0);
}

/* ------------------------- 命令 ------------------------- */

void subscribeCommand(client* c) {
    if (c->flags & CLIENT_MULTI) {
        addReplyError(c, "SUBSCRIBE isn't allowed in this context");
        return;
    }
    for (int j = 1; j < c->argc; j++) pubsubSubscribeChannel(c, c->argv[j]);
}

void unsubscribeCommand(client* c) {
    if (c->argc == 1)
        pubsubUnsubscribeAllChannels(c, 1);
    else
        for (int j = 1; j < c->argc; j++) pubsubUnsubscribeChannel(c, c->argv[j], 1);
}

void psubscribeCommand(client* c) {
    if (c->flags & CLIENT_MULTI) {
        addReplyError(c, "PSUBSCRIBE isn't allowed in this context");
        return;
    }
    for (int j = 1; j < c->argc; j++) pubsubSubscribePattern(c, c->argv[j]);
}

void punsubscribeCommand(client* c) {
    if (c->argc == 1)
        pubsubUnsubscribeAllPatterns(c, 1);
    else
        for (int j = 1; j < c->argc; j++) pubsubUnsubscribePattern(c, c->argv[j], 1);
}

void publishCommand(client* c) {
    addReplyLongLong(c, pubsubPublishMessage(c->argv[1], c->argv[2]));
}

// PUBSUB CHANNELS [pattern] | NUMSUB [channel ...] | NUMPAT
void pubsubCommand(client* c) {
    const char* sub = (const char*)c->argv[1]->ptr;
    if (!strcasecmp(sub, "channels") && (c->argc == 2 || c->argc == 3)) {
        sds pat = c->argc == 3 ? (sds)c->argv[2]->ptr : nullptr;
        std::vector<robj*> out;
        dictIterator* di = dictGetIterator(server.pubsub_channels);
        dictEntry* de;
        while ((de = dictNext(di))) {
            robj* ch = (robj*)dictGetKey(de);
            robj* dec = getDecodedObject(ch);
            if (!pat || stringmatchlen(pat, (int)sdslen(pat), (char*)dec->ptr, (int)sdslen((sds)dec->ptr), 0))
                out.push_back(ch);
            decrRefCount(dec);
        }
        dictReleaseIterator(di);
        addReplyArrayLen(c, (long)out.size());
        for (robj* ch : out) addReplyBulk(c, ch);
    } else if (!strcasecmp(sub, "numsub") && c->argc >= 2) {
        addReplyArrayLen(c, (long)(c->argc - 2) * 2);
        for (int j = 2; j < c->argc; j++) {
            list* l = (list*)dictFetchValue(server.pubsub_channels, c->argv[j]);
            addReplyBulk(c, c->argv[j]);
            addReplyLongLong(c, l ? (long long)listLength(l) : 0);
        }
    } else if (!strcasecmp(sub, "numpat") && c->argc == 2) {
        addReplyLongLong(c, (long long)dictSize(server.pubsub_patterns));
    } else {
        addReplyErrorFormat(c, "unknown subcommand or wrong number of arguments for '%s'", sub);
    }
}

}  // namespace mredis
