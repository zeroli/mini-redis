# 06 跳表 zskiplist

ZSet 需要同时支持：按 member 查 score（O(1)）、按 score 范围查（O(log n)）、按排名查（O(log n)）。
Redis 的方案是 **dict + skiplist** 双结构：dict 负责 member→score，skiplist 负责有序。
两者共享同一个 member sds（第 12 步实现）。

## 为什么是跳表而不是平衡树

antirez 的原话总结：实现简单、范围查询天然（第 0 层就是有序链表）、
通过调整 P 可以权衡内存、并发修改容易推理。性能与红黑树相当。

## 结构

```
 level 3: header ───────────────────────────► [30] ─────────────► NULL
 level 2: header ─────────► [10] ───────────► [30] ─────────────► NULL
 level 1: header ─► [5] ──► [10] ─► [20] ───► [30] ─► [40] ─────► NULL
 level 0: header ─► [5] ──► [10] ─► [20] ─► [25] ─► [30] ─► [40] ─► NULL
                     ◄── backward ──
```

每个 `level[i]` 除了 `forward` 还有 `span`：从当前节点沿该层走到 forward 跨过多少个第 0 层节点。
**查找路径上 span 之和就是排名**——这是 ZRANK / ZRANGE 能做到 O(log n) 的原因。

## 关键细节

- **排序键是 (score, ele)**：同分时按 member 字典序，因此删除/查找需要同时给出 score 和 ele。
- **随机层数**：P = 0.25，最大 32 层。期望每节点 1/(1-P) ≈ 1.33 个指针。
- **插入时维护 span**：记录每层的 `update[i]`（最后一个小于新节点的节点）和 `rank[i]`（其排名），
  新节点在第 i 层的 span = `update[i].span - (rank[0] - rank[i])`，前驱的 span = `rank[0] - rank[i] + 1`。
  高于新节点层数的层只需 `span++`。
- **zslUpdateScore**：ZINCRBY 等频繁修改分数的场景，若新分数仍在前驱和后继之间，直接原地改，避免删除重建。
- **区间**：`zrangespec{min,max,minex,maxex}` 对应 `ZRANGEBYSCORE key (1 5` 这样的开闭区间语法。

## 测试

`tests/test_skiplist.cpp`：乱序插入后有序、每个节点 rank 正确、按排名取元素、同分字典序、
删除、原地更新与移动更新、开区间范围查询。
