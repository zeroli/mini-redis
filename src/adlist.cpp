#include "adlist.h"

#include <cstdlib>

namespace mredis {

list* listCreate() {
    list* l = (list*)std::malloc(sizeof(list));
    l->head = l->tail = nullptr;
    l->len = 0;
    l->dup = nullptr;
    l->free = nullptr;
    l->match = nullptr;
    return l;
}

void listEmpty(list* l) {
    listNode* cur = l->head;
    while (cur) {
        listNode* next = cur->next;
        if (l->free) l->free(cur->value);
        std::free(cur);
        cur = next;
    }
    l->head = l->tail = nullptr;
    l->len = 0;
}

void listRelease(list* l) {
    if (!l) return;
    listEmpty(l);
    std::free(l);
}

list* listAddNodeHead(list* l, void* value) {
    listNode* n = (listNode*)std::malloc(sizeof(listNode));
    n->value = value;
    n->prev = nullptr;
    n->next = l->head;
    if (l->head) l->head->prev = n;
    else l->tail = n;
    l->head = n;
    l->len++;
    return l;
}

list* listAddNodeTail(list* l, void* value) {
    listNode* n = (listNode*)std::malloc(sizeof(listNode));
    n->value = value;
    n->next = nullptr;
    n->prev = l->tail;
    if (l->tail) l->tail->next = n;
    else l->head = n;
    l->tail = n;
    l->len++;
    return l;
}

list* listInsertNode(list* l, listNode* old, void* value, int after) {
    listNode* n = (listNode*)std::malloc(sizeof(listNode));
    n->value = value;
    if (after) {
        n->prev = old;
        n->next = old->next;
        if (l->tail == old) l->tail = n;
    } else {
        n->next = old;
        n->prev = old->prev;
        if (l->head == old) l->head = n;
    }
    if (n->prev) n->prev->next = n;
    if (n->next) n->next->prev = n;
    l->len++;
    return l;
}

void listDelNode(list* l, listNode* node) {
    if (node->prev) node->prev->next = node->next;
    else l->head = node->next;
    if (node->next) node->next->prev = node->prev;
    else l->tail = node->prev;
    if (l->free) l->free(node->value);
    std::free(node);
    l->len--;
}

listIter* listGetIterator(list* l, int direction) {
    listIter* it = (listIter*)std::malloc(sizeof(listIter));
    if (direction == AL_START_HEAD) listRewind(l, it);
    else listRewindTail(l, it);
    return it;
}

void listReleaseIterator(listIter* it) { std::free(it); }

void listRewind(list* l, listIter* li) {
    li->next = l->head;
    li->direction = AL_START_HEAD;
}
void listRewindTail(list* l, listIter* li) {
    li->next = l->tail;
    li->direction = AL_START_TAIL;
}

// 迭代器先保存 next 再返回当前节点，因此遍历时删除当前节点是安全的
listNode* listNext(listIter* it) {
    listNode* cur = it->next;
    if (cur) it->next = it->direction == AL_START_HEAD ? cur->next : cur->prev;
    return cur;
}

list* listDup(list* orig) {
    list* copy = listCreate();
    copy->dup = orig->dup;
    copy->free = orig->free;
    copy->match = orig->match;
    listIter it;
    listRewind(orig, &it);
    listNode* n;
    while ((n = listNext(&it))) {
        void* v = copy->dup ? copy->dup(n->value) : n->value;
        listAddNodeTail(copy, v);
    }
    return copy;
}

listNode* listSearchKey(list* l, void* key) {
    listIter it;
    listRewind(l, &it);
    listNode* n;
    while ((n = listNext(&it))) {
        if (l->match ? l->match(n->value, key) : n->value == key) return n;
    }
    return nullptr;
}

listNode* listIndex(list* l, long index) {
    listNode* n;
    if (index < 0) {
        index = (-index) - 1;
        n = l->tail;
        while (index-- && n) n = n->prev;
    } else {
        n = l->head;
        while (index-- && n) n = n->next;
    }
    return n;
}

void listRotateTailToHead(list* l) {
    if (l->len <= 1) return;
    listNode* tail = l->tail;
    l->tail = tail->prev;
    l->tail->next = nullptr;
    l->head->prev = tail;
    tail->prev = nullptr;
    tail->next = l->head;
    l->head = tail;
}

void listJoin(list* l, list* o) {
    if (o->len == 0) return;
    o->head->prev = l->tail;
    if (l->tail) l->tail->next = o->head;
    else l->head = o->head;
    l->tail = o->tail;
    l->len += o->len;
    o->head = o->tail = nullptr;
    o->len = 0;
}

}  // namespace mredis
