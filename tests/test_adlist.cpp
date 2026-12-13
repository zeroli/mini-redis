#include <cstdint>

#include "adlist.h"
#include "test.h"

using namespace mredis;

static void* iv(intptr_t v) { return (void*)v; }
static intptr_t vi(void* p) { return (intptr_t)p; }

TEST(adlist, push_and_iterate) {
    list* l = listCreate();
    listAddNodeTail(l, iv(2));
    listAddNodeHead(l, iv(1));
    listAddNodeTail(l, iv(3));
    EXPECT_EQ(listLength(l), 3u);
    listIter it;
    listRewind(l, &it);
    intptr_t expect = 1;
    listNode* n;
    while ((n = listNext(&it))) EXPECT_EQ(vi(n->value), expect++);
    listRewindTail(l, &it);
    while ((n = listNext(&it))) EXPECT_EQ(vi(n->value), --expect);
    listRelease(l);
}

TEST(adlist, insert_delete_index) {
    list* l = listCreate();
    for (int i = 0; i < 5; i++) listAddNodeTail(l, iv(i));
    listInsertNode(l, listIndex(l, 0), iv(100), 1);  // 在 0 之后
    EXPECT_EQ(vi(listIndex(l, 1)->value), 100);
    EXPECT_EQ(vi(listIndex(l, -1)->value), 4);
    EXPECT_TRUE(listIndex(l, 99) == nullptr);
    // 遍历中删除
    listIter it;
    listRewind(l, &it);
    listNode* n;
    while ((n = listNext(&it)))
        if (vi(n->value) % 2 == 0) listDelNode(l, n);
    EXPECT_EQ(listLength(l), 2u);
    EXPECT_EQ(vi(listFirst(l)->value), 1);
    EXPECT_EQ(vi(listLast(l)->value), 3);
    listRelease(l);
}

TEST(adlist, rotate_join_search_dup) {
    list* a = listCreate();
    list* b = listCreate();
    for (int i = 0; i < 3; i++) listAddNodeTail(a, iv(i));
    for (int i = 3; i < 5; i++) listAddNodeTail(b, iv(i));
    listRotateTailToHead(a);  // 2 0 1
    EXPECT_EQ(vi(listFirst(a)->value), 2);
    listJoin(a, b);
    EXPECT_EQ(listLength(a), 5u);
    EXPECT_EQ(listLength(b), 0u);
    EXPECT_TRUE(listSearchKey(a, iv(4)) == listLast(a));
    list* c = listDup(a);
    EXPECT_EQ(listLength(c), 5u);
    listRelease(a);
    listRelease(b);
    listRelease(c);
}
