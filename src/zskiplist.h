// zskiplist：有序集合(ZSet)大编码的核心结构（Redis 中位于 t_zset.c / server.h）。
// 按 (score, ele) 排序；每个节点的每一层都记录 span（跨越的节点数），从而支持 O(log n) 的排名查询。
#pragma once
#include "sds.h"

namespace mredis {

constexpr int ZSKIPLIST_MAXLEVEL = 32;
constexpr double ZSKIPLIST_P = 0.25;  // 每升一层的概率，平均每节点 1.33 个指针

struct zskiplistNode {
    sds ele;
    double score;
    zskiplistNode* backward;  // 只有第 0 层有后退指针，用于 ZREVRANGE
    struct zskiplistLevel {
        zskiplistNode* forward;
        unsigned long span;  // 到 forward 节点之间跨越了多少个节点
    } level[];
};

struct zskiplist {
    zskiplistNode *header, *tail;
    unsigned long length;
    int level;
};

// 分数区间，minex/maxex 为 1 表示开区间（ZRANGEBYSCORE key (1 5）
struct zrangespec {
    double min, max;
    int minex, maxex;
};

zskiplist* zslCreate();
void zslFree(zskiplist* zsl);
zskiplistNode* zslInsert(zskiplist* zsl, double score, sds ele);  // 调用者保证 ele 不存在；ele 所有权转移
// 删除成功返回 1；node 非空时节点不释放而是通过 *node 返回
int zslDelete(zskiplist* zsl, double score, sds ele, zskiplistNode** node);
zskiplistNode* zslUpdateScore(zskiplist* zsl, double curscore, sds ele, double newscore);
unsigned long zslGetRank(zskiplist* zsl, double score, sds ele);  // 1-based，0 表示不存在
zskiplistNode* zslGetElementByRank(zskiplist* zsl, unsigned long rank);  // 1-based
int zslIsInRange(zskiplist* zsl, zrangespec* range);
zskiplistNode* zslFirstInRange(zskiplist* zsl, zrangespec* range);
zskiplistNode* zslLastInRange(zskiplist* zsl, zrangespec* range);
int zslValueGteMin(double value, zrangespec* spec);
int zslValueLteMax(double value, zrangespec* spec);
int zslRandomLevel();
void zslFreeNode(zskiplistNode* node);

}  // namespace mredis
