// adlist：Redis 的通用双端链表（A generic Doubly Linked List）。
// 值是 void*，通过 dup/free/match 三个函数指针实现"多态"——这是 C 语言版的泛型。
// Redis 中用于：客户端列表、回复缓冲块链表、pub/sub 订阅者列表、慢日志等。
#pragma once

namespace mredis {

struct listNode {
    listNode* prev;
    listNode* next;
    void* value;
};

struct listIter {
    listNode* next;
    int direction;
};

struct list {
    listNode* head;
    listNode* tail;
    void* (*dup)(void* ptr);
    void (*free)(void* ptr);
    int (*match)(void* ptr, void* key);
    unsigned long len;
};

#define AL_START_HEAD 0
#define AL_START_TAIL 1

inline unsigned long listLength(const list* l) { return l->len; }
inline listNode* listFirst(const list* l) { return l->head; }
inline listNode* listLast(const list* l) { return l->tail; }
inline void* listNodeValue(const listNode* n) { return n->value; }

list* listCreate();
void listRelease(list* l);
void listEmpty(list* l);
list* listAddNodeHead(list* l, void* value);
list* listAddNodeTail(list* l, void* value);
list* listInsertNode(list* l, listNode* old_node, void* value, int after);
void listDelNode(list* l, listNode* node);
listIter* listGetIterator(list* l, int direction);
listNode* listNext(listIter* iter);
void listReleaseIterator(listIter* iter);
void listRewind(list* l, listIter* li);
void listRewindTail(list* l, listIter* li);
list* listDup(list* orig);
listNode* listSearchKey(list* l, void* key);
listNode* listIndex(list* l, long index);  // 支持负索引
void listRotateTailToHead(list* l);
void listJoin(list* l, list* o);  // 把 o 的节点全部接到 l 尾部，o 变空

}  // namespace mredis
