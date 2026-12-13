# 第 15 步：有序集合（t_zset）

## 目标
实现 Redis 的 ZSet 类型，对应源码 `src/t_zset.c`。

## 两种编码
| 编码 | 布局 | 复杂度 |
|------|------|--------|
| listpack | `[ele1][score1][ele2][score2]...`，按 (score, ele) 升序 | 查找/插入 O(n) |
| skiplist | `zset { dict* d; zskiplist* zsl; }` | 查分数 O(1)，插入/排名 O(log n) |

转换条件：元素数 > `zset-max-listpack-entries`(128) 或 member 长度 > `zset-max-listpack-value`(64)。只升不降。

### 为什么是 dict + skiplist？
- `ZSCORE` 需要 member → score 的 O(1) 查询：dict；
- `ZRANGE`/`ZRANK` 需要有序与排名：跳表每层记录 `span`，查找路径上 span 累加即排名；
- 两者**共享同一个 member sds**，dict 的 value 直接指向跳表节点内的 `score` 字段（`&node->score`），
  因此 `zsetDictType` 不释放 key/value，统一由 `zslFree` 释放。
- 分数更新用 `zslUpdateScore`：新分数不改变位置时原地修改，否则删除后重新插入；节点可能变化，所以要 `dictSetVal` 更新指针。

## 核心接口
- `zsetAdd(zobj, score, ele, in_flags, &out_flags, &newscore)`：ZADD/ZINCRBY 共用，处理 NX/XX/GT/LT/INCR；
  NaN（如 `+inf + -inf`）返回错误。
- `zsetDel / zsetScore / zsetRank / zsetLength / zsetConvert`。
- listpack 辅助函数沿用 Redis 命名：`zzlInsert / zzlFind / zzlDelete / zzlGetScore`。

## 命令
ZADD（NX/XX/GT/LT/CH/INCR）ZINCRBY ZREM ZCARD ZSCORE ZMSCORE ZRANK ZREVRANK
ZRANGE / ZREVRANGE（WITHSCORES）ZRANGEBYSCORE / ZREVRANGEBYSCORE（WITHSCORES、LIMIT）ZCOUNT ZPOPMIN ZPOPMAX

## 实现要点
- **ZADD 原子性**：先解析全部 score，任何一个非法就直接报错，不做部分修改。
- **区间语法**：`(1` 表示开区间，`-inf/+inf` 由 strtod 解析。
- **ZCOUNT**：skiplist 下找到首尾节点，两次 `zslGetRank` 相减，O(log n)。
- 简化：Redis 7 的统一 `ZRANGE ... BYSCORE/BYLEX/REV/LIMIT` 语法、ZRANGESTORE、ZUNION/ZINTER、BYLEX 系列未实现。

## 测试
`tests/test_zset.cpp`：基本命令、ZADD 各选项、两种编码下的区间查询结果一致、skiplist 分数更新。
