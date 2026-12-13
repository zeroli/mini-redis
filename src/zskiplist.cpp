#include "zmalloc.h"
#include "zskiplist.h"

#include <cstdlib>
#include <random>

namespace mredis {

static zskiplistNode* zslCreateNode(int level, double score, sds ele) {
    auto* zn = (zskiplistNode*)zmalloc(sizeof(zskiplistNode) + level * sizeof(zskiplistNode::zskiplistLevel));
    zn->score = score;
    zn->ele = ele;
    return zn;
}

zskiplist* zslCreate() {
    auto* zsl = (zskiplist*)zmalloc(sizeof(zskiplist));
    zsl->level = 1;
    zsl->length = 0;
    // header 是哨兵节点，拥有最大层数，不存数据
    zsl->header = zslCreateNode(ZSKIPLIST_MAXLEVEL, 0, nullptr);
    for (int j = 0; j < ZSKIPLIST_MAXLEVEL; j++) {
        zsl->header->level[j].forward = nullptr;
        zsl->header->level[j].span = 0;
    }
    zsl->header->backward = nullptr;
    zsl->tail = nullptr;
    return zsl;
}

void zslFreeNode(zskiplistNode* node) {
    sdsfree(node->ele);
    zfree(node);
}

void zslFree(zskiplist* zsl) {
    zskiplistNode* node = zsl->header->level[0].forward;
    zfree(zsl->header);
    while (node) {
        zskiplistNode* next = node->level[0].forward;
        zslFreeNode(node);
        node = next;
    }
    zfree(zsl);
}

// 幂次定律：层数为 k 的概率是 P^(k-1)*(1-P)
int zslRandomLevel() {
    static std::mt19937 rng(20240101);
    static const unsigned threshold = (unsigned)(ZSKIPLIST_P * 0xFFFF);
    int level = 1;
    while ((rng() & 0xFFFF) < threshold) level++;
    return level < ZSKIPLIST_MAXLEVEL ? level : ZSKIPLIST_MAXLEVEL;
}

// 排序规则：先比 score，score 相同再按 ele 字典序
static inline bool lessThan(zskiplistNode* n, double score, sds ele) {
    return n->score < score || (n->score == score && sdscmp(n->ele, ele) < 0);
}

zskiplistNode* zslInsert(zskiplist* zsl, double score, sds ele) {
    zskiplistNode* update[ZSKIPLIST_MAXLEVEL];
    unsigned long rank[ZSKIPLIST_MAXLEVEL];  // rank[i]：第 i 层 update[i] 的排名
    zskiplistNode* x = zsl->header;
    for (int i = zsl->level - 1; i >= 0; i--) {
        rank[i] = i == (zsl->level - 1) ? 0 : rank[i + 1];
        while (x->level[i].forward && lessThan(x->level[i].forward, score, ele)) {
            rank[i] += x->level[i].span;
            x = x->level[i].forward;
        }
        update[i] = x;
    }
    int level = zslRandomLevel();
    if (level > zsl->level) {
        for (int i = zsl->level; i < level; i++) {
            rank[i] = 0;
            update[i] = zsl->header;
            update[i]->level[i].span = zsl->length;
        }
        zsl->level = level;
    }
    x = zslCreateNode(level, score, ele);
    for (int i = 0; i < level; i++) {
        x->level[i].forward = update[i]->level[i].forward;
        update[i]->level[i].forward = x;
        // 新节点在第 0 层的排名是 rank[0]+1，据此拆分原来的 span
        x->level[i].span = update[i]->level[i].span - (rank[0] - rank[i]);
        update[i]->level[i].span = (rank[0] - rank[i]) + 1;
    }
    // 更高的层没有被拆分，只是多跨越了一个节点
    for (int i = level; i < zsl->level; i++) update[i]->level[i].span++;
    x->backward = (update[0] == zsl->header) ? nullptr : update[0];
    if (x->level[0].forward) x->level[0].forward->backward = x;
    else zsl->tail = x;
    zsl->length++;
    return x;
}

static void zslDeleteNode(zskiplist* zsl, zskiplistNode* x, zskiplistNode** update) {
    for (int i = 0; i < zsl->level; i++) {
        if (update[i]->level[i].forward == x) {
            update[i]->level[i].span += x->level[i].span - 1;
            update[i]->level[i].forward = x->level[i].forward;
        } else {
            update[i]->level[i].span -= 1;
        }
    }
    if (x->level[0].forward) x->level[0].forward->backward = x->backward;
    else zsl->tail = x->backward;
    while (zsl->level > 1 && zsl->header->level[zsl->level - 1].forward == nullptr) zsl->level--;
    zsl->length--;
}

int zslDelete(zskiplist* zsl, double score, sds ele, zskiplistNode** node) {
    zskiplistNode* update[ZSKIPLIST_MAXLEVEL];
    zskiplistNode* x = zsl->header;
    for (int i = zsl->level - 1; i >= 0; i--) {
        while (x->level[i].forward && lessThan(x->level[i].forward, score, ele)) x = x->level[i].forward;
        update[i] = x;
    }
    x = x->level[0].forward;
    if (x && score == x->score && sdscmp(x->ele, ele) == 0) {
        zslDeleteNode(zsl, x, update);
        if (!node) zslFreeNode(x);
        else *node = x;
        return 1;
    }
    return 0;
}

// 若新分数不改变节点位置则原地修改，否则删除后重新插入（复用 ele）
zskiplistNode* zslUpdateScore(zskiplist* zsl, double curscore, sds ele, double newscore) {
    zskiplistNode* update[ZSKIPLIST_MAXLEVEL];
    zskiplistNode* x = zsl->header;
    for (int i = zsl->level - 1; i >= 0; i--) {
        while (x->level[i].forward && lessThan(x->level[i].forward, curscore, ele)) x = x->level[i].forward;
        update[i] = x;
    }
    x = x->level[0].forward;
    if ((x->backward == nullptr || x->backward->score < newscore) &&
        (x->level[0].forward == nullptr || x->level[0].forward->score > newscore)) {
        x->score = newscore;
        return x;
    }
    zslDeleteNode(zsl, x, update);
    zskiplistNode* newnode = zslInsert(zsl, newscore, x->ele);
    x->ele = nullptr;
    zslFreeNode(x);
    return newnode;
}

unsigned long zslGetRank(zskiplist* zsl, double score, sds ele) {
    unsigned long rank = 0;
    zskiplistNode* x = zsl->header;
    for (int i = zsl->level - 1; i >= 0; i--) {
        while (x->level[i].forward &&
               (x->level[i].forward->score < score ||
                (x->level[i].forward->score == score && sdscmp(x->level[i].forward->ele, ele) <= 0))) {
            rank += x->level[i].span;
            x = x->level[i].forward;
        }
        if (x->ele && x->score == score && sdscmp(x->ele, ele) == 0) return rank;
    }
    return 0;
}

zskiplistNode* zslGetElementByRank(zskiplist* zsl, unsigned long rank) {
    unsigned long traversed = 0;
    zskiplistNode* x = zsl->header;
    for (int i = zsl->level - 1; i >= 0; i--) {
        while (x->level[i].forward && (traversed + x->level[i].span) <= rank) {
            traversed += x->level[i].span;
            x = x->level[i].forward;
        }
        if (traversed == rank) return x;
    }
    return nullptr;
}

int zslValueGteMin(double value, zrangespec* spec) { return spec->minex ? (value > spec->min) : (value >= spec->min); }
int zslValueLteMax(double value, zrangespec* spec) { return spec->maxex ? (value < spec->max) : (value <= spec->max); }

int zslIsInRange(zskiplist* zsl, zrangespec* range) {
    if (range->min > range->max || (range->min == range->max && (range->minex || range->maxex))) return 0;
    zskiplistNode* x = zsl->tail;
    if (x == nullptr || !zslValueGteMin(x->score, range)) return 0;
    x = zsl->header->level[0].forward;
    if (x == nullptr || !zslValueLteMax(x->score, range)) return 0;
    return 1;
}

zskiplistNode* zslFirstInRange(zskiplist* zsl, zrangespec* range) {
    if (!zslIsInRange(zsl, range)) return nullptr;
    zskiplistNode* x = zsl->header;
    for (int i = zsl->level - 1; i >= 0; i--)
        while (x->level[i].forward && !zslValueGteMin(x->level[i].forward->score, range)) x = x->level[i].forward;
    x = x->level[0].forward;
    return zslValueLteMax(x->score, range) ? x : nullptr;
}

zskiplistNode* zslLastInRange(zskiplist* zsl, zrangespec* range) {
    if (!zslIsInRange(zsl, range)) return nullptr;
    zskiplistNode* x = zsl->header;
    for (int i = zsl->level - 1; i >= 0; i--)
        while (x->level[i].forward && zslValueLteMax(x->level[i].forward->score, range)) x = x->level[i].forward;
    return zslValueGteMin(x->score, range) ? x : nullptr;
}

}  // namespace mredis
