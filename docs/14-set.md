# 第 14 步：集合类型（t_set）

## 目标
实现 Redis 的 Set 类型，对应源码 `src/t_set.c`。

## 三种编码
| 编码 | 条件 | 说明 |
|------|------|------|
| intset | 所有元素都是整数且数量 ≤ `set-max-intset-entries`(512) | 有序整数数组，二分查找 |
| listpack | 含非整数，数量 ≤ `set-max-listpack-entries`(128) 且元素长度 ≤ `set-max-listpack-value`(64) | 紧凑线性存储，O(n) 查找 |
| hashtable | 其余情况 | dict，key 为 sds，value 为空 |

转换方向（只升不降）：
- intset 遇到非整数 → listpack（若规模允许）否则 → hashtable
- intset 超过数量 → hashtable
- listpack 超过数量或元素过长 → hashtable

`setTypeCreate(value, size_hint)` 根据第一个元素和预估规模选择初始编码，SINTERSTORE 等结果集也因此能用上 intset。

## 统一抽象
- `setTypeAdd / setTypeRemove / setTypeIsMember / setTypeSize`
- 迭代器 `setTypeIterator`：屏蔽编码差异，`setTypeNextObject` 返回 sds 副本
- `setTypeRandomElement`：随机取元素

## 命令
SADD SREM SISMEMBER SMISMEMBER SCARD SMEMBERS SMOVE SPOP SRANDMEMBER
SINTER(STORE) SUNION(STORE) SDIFF(STORE)

## 实现要点
- **SINTER**：按集合大小升序排序，遍历最小集合，逐个检查是否在其余集合中；任一源键不存在则结果为空。
- **SUNION/SDIFF**：构造临时结果集；SDIFF 从第一个集合出发依次删除后续集合元素。
- **\*STORE**：结果为空时删除目标键；目标键原类型无关，直接覆盖。
- **SRANDMEMBER count**：正数不重复（本实现用部分 Fisher-Yates 洗牌，与 Redis 按比例分情况的策略不同），负数允许重复。
- **SPOP**：本步尚未改写为 SREM 传播，第 17 步（AOF）补充。

## 测试
`tests/test_set.cpp`：基本命令、SPOP/SRANDMEMBER 语义、集合运算及 STORE、编码转换。
