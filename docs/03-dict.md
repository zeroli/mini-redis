# 03 dict：哈希表与渐进式 rehash

dict 是 Redis 的"心脏"：整个键空间 (`redisDb.dict`)、过期表 (`redisDb.expires`)、
Hash/Set/ZSet 的大编码、命令表、pub/sub 频道表……全部是 dict。

## 结构（Redis 7 的布局）

```
dict
 ├─ type ──► dictType { hashFunction, keyDup, valDup, keyCompare, keyDestructor, valDestructor }
 ├─ ht_table[0] ──► [b0][b1][b2][b3]        ht_size_exp[0]=2, ht_used[0]
 │                    │
 │                    └► entry{key,v,next} ─► entry ─► NULL     (拉链法，头插)
 ├─ ht_table[1]  ──► 仅在 rehash 期间存在
 ├─ rehashidx    ──► -1 表示没有 rehash；否则表示 0 号表中下一个要搬的桶
 └─ pauserehash  ──► 安全迭代器/SCAN 期间 > 0，禁止 rehash
```

`dictEntry.v` 是一个 union：可以存指针，也可以直接存 int64/double（过期表直接存毫秒时间戳，省一次分配）。

## 扩容与缩容

- **扩容**：`used >= size`（负载因子 ≥ 1）时扩为 `>= used+1` 的最小 2 的幂。
  若存在 fork 子进程（`dict_can_resize=false`），只有负载因子 > 5 时才强制扩容，以减少写时复制的内存页。
- **缩容**：由上层（serverCron 中的 `tryResizeHashTables`）在填充率 < 10% 时调用 `dictResize`。

## 渐进式 rehash

一次性搬迁百万级的桶会阻塞事件循环。Redis 的做法：

1. 分配 1 号表，`rehashidx = 0`；
2. 此后每次 `dictAdd/dictFind/dictDelete` 调用 `dictRehashStep` 搬 **1 个桶**；
3. serverCron 中调用 `dictRehashMilliseconds(d, 1)`，在空闲时每次最多花 1ms 批量搬迁；
4. rehash 期间：**查找** 两张表都查；**新增** 只插 1 号表（保证 0 号表单调变空）；
5. 0 号表搬空后，1 号表成为 0 号表。

`dictRehash(d, n)` 最多访问 `n*10` 个空桶就返回，防止在稀疏表上空转。

## 迭代器

- **安全迭代器**：首次 `dictNext` 时 `pauserehash++`，因此遍历时可以删除元素（如 `FLUSHDB`、`KEYS` 中过期删除）。
- **非安全迭代器**：不暂停 rehash，开始时记录**指纹**（表指针、大小、元素数的哈希），
  释放时比较，若被修改则断言失败——用来捕获误用。

## SCAN：反向二进制迭代

游标不是简单的桶下标递增，而是**对游标的二进制位反转后 +1 再反转**，即从高位开始递增。
设表大小从 8 扩到 16：旧桶 `i` 的元素只会落到新桶 `i` 和 `i + 8`。
按"高位先变"的顺序，这两个新桶都在已经访问过的游标之后，所以扩容时 **不会漏**；
缩容时可能重复返回，SCAN 的语义允许重复。

rehash 期间则先扫小表的桶 `v & m0`，再扫大表中所有由它"扩展"出来的桶。

## 随机采样

- `dictGetRandomKey`：随机选非空桶，再在链中随机选一个（不完全均匀）。
- `dictGetSomeKeys`：从随机位置连续扫描，快速拿到 N 个样本——**近似 LRU 淘汰** 和 **定期过期** 都基于它。

## 哈希函数

Redis 使用 **SipHash-1-2**，以随机种子防止 Hash Flooding 攻击（攻击者构造大量冲突键使哈希表退化为链表）。
`siphash_nocase` 用于命令表等大小写不敏感的场景。

## 测试

`tests/test_dict.cpp`：增删查、扩容中的查找、replace、缩容、安全迭代器中删除、
**SCAN 在扫描过程中发生扩容仍覆盖全部元素**、随机采样、大小写无关哈希。
