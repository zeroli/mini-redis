# 第 20 步：内存统计（zmalloc）与 maxmemory 淘汰

对应 Redis 源码：`src/zmalloc.c`、`src/evict.c`，以及 `object.c`/`db.c` 中 LRU/LFU 字段的维护。

## 1. zmalloc：知道自己用了多少内存

maxmemory 的前提是有一个可靠的 `used_memory`。Redis 把所有分配都包在 zmalloc 家族中：

```cpp
void* zmalloc(size_t size) {
    void* p = malloc(size);
    used_memory += malloc_usable_size(p);   // 记的是真实块大小（含分配器的对齐填充）
    return p;
}
```

- 块大小来源：jemalloc 的 `je_malloc_usable_size` / glibc 的 `malloc_usable_size` / Windows CRT 的 `_msize`。
  查询不到时 Redis 退化为在块前加一个 `size_t` 前缀（PREFIX_SIZE）。
- 计数是原子变量：Redis 的 lazyfree 和 IO 线程也会分配内存。
- 本步把 sds、dict、adlist、listpack、intset、skiplist、robj 中所有 `std::malloc/realloc/free` 替换成 `zmalloc/zrealloc/zfree`，
  并替换全局 `operator new/delete`，让 `client`、`std::vector` 等 C++ 分配也计入。
- `INFO memory` 输出 `used_memory`、`used_memory_peak`（serverCron 中更新峰值）、`maxmemory`、`maxmemory_policy`。

真实 Redis 还有 `used_memory_rss`（操作系统视角）和 `mem_fragmentation_ratio = rss / used_memory`，用来观察碎片；本项目省略。

## 2. 触发点与 OOM

```
processCommand
  └─ if (maxmemory) performEvictions()
        ├─ used <= maxmemory → 继续
        ├─ 按策略循环删键，直到 used <= maxmemory
        └─ 删不动（noeviction / volatile-* 下没有带 TTL 的键）→ EVICT_FAIL
             └─ 命令带 CMD_DENYOOM → -OOM command not allowed...（在 MULTI 中还会让 EXEC 失败）
```

- 只拒绝 **可能增加内存** 的命令（SET、LPUSH……）；GET、DEL 仍然可以执行，用户可以手动删键自救。
- `CONFIG SET maxmemory` 调小时立即淘汰。
- AOF 缓冲不计入（`freeMemoryGetNotCountedMemory`）：淘汰会产生 DEL 传播，让 AOF 缓冲变大；
  如果计入，就会为了腾 AOF 缓冲继续淘汰，形成正反馈。Redis 对复制积压缓冲也是同样的处理。
- 淘汰与过期一样，以 `DEL` 的形式传播到 AOF，并 `signalModifiedKey`，让 WATCH 该键的事务失效。

## 3. 八种策略

| 策略 | 候选集 | 排序依据 |
|------|--------|----------|
| noeviction（默认） | — | 不淘汰，写命令 OOM |
| allkeys-lru / volatile-lru | 所有键 / 带 TTL 的键 | 空闲时间最长 |
| allkeys-lfu / volatile-lfu | 同上 | 访问频率最低 |
| allkeys-random / volatile-random | 同上 | 随机 |
| volatile-ttl | 带 TTL 的键 | 最快过期 |

策略值的编码与 Redis 相同：高位区分策略，低位是 `MAXMEMORY_FLAG_LRU/LFU/ALLKEYS` 特征位，代码中用位运算判断“是不是 LFU 类策略”。

## 4. 24 位 lru 字段的两种用法

```
LRU 模式:  [         LRU 时钟（秒，24 位）         ]
LFU 模式:  [ ldt：上次衰减时间（分钟，16 位） | counter(8) ]
```

### LRU

`lookupKey` 每次访问写入 `LRU_CLOCK()`；空闲时间 = 当前时钟 − lru（处理 24 位回绕）。`OBJECT IDLETIME` 就是它。

### LFU：对数计数 + 时间衰减

- **对数递增**：`p = 1 / ((counter - 5) * lfu_log_factor + 1)`，以概率 p 加 1。
  `lfu-log-factor=10` 时，大约 100 万次访问才能把计数推到 255，8 位就能区分很大的访问量级。
- **衰减**：每过 `lfu-decay-time` 分钟计数减 1。惰性计算，只在访问或采样时根据 ldt 算出该减多少，不需要后台任务。
- **初始值 5**（LFU_INIT_VAL）：如果从 0 开始，新写入的键会立刻成为最该淘汰的，根本没机会积累访问次数。
- `OBJECT FREQ` 返回衰减后的计数；只有 LFU 策略下可用，`OBJECT IDLETIME` 则只在非 LFU 策略下可用。

这就是为什么 `createObject` 不再直接写 `LRU_CLOCK()`，而是调用 `objectInitialLru()` 按当前策略初始化。

## 5. 近似 LRU：采样 + 淘汰池

精确 LRU 需要一条全局双向链表，每个键多 16 字节指针，每次访问都要移动节点。Redis 选择近似：

```
evictionPoolPopulate：
  对每个 db，用 dictGetSomeKeys 随机取 maxmemory-samples 个键（默认 5）
  计算 idle（LRU：空闲毫秒；LFU：255 - counter；TTL：ULLONG_MAX - 过期时间）
  插入 16 个槽位、按 idle 升序的淘汰池
     ├─ 池满且比池中所有候选都“新” → 丢弃
     ├─ 池未满 → 右移腾位置插入
     └─ 池满 → 丢掉最左边（最不该淘汰）的，左移腾位置插入
pickKeyToEvict：
  从池的最右端开始取，确认该键仍然存在（可能已被删除），删除之
```

关键在于**池在多次调用之间保留**：之前采样到的好候选会留下来，相当于用很小的代价累积了大量样本。
Redis 官方测试显示 samples=10 时已经非常接近真实 LRU。池中存的是 key 的 sds 拷贝 + dbid，
因为采样到的键在下次使用前可能已被删除或改写。

random 策略不需要池：轮流选库，`dictGetRandomKey` 随机取一个键。

## 6. 配置

| 配置 | 说明 |
|------|------|
| `maxmemory` | 字节数，支持 `100mb`、`1gb` 等单位；0 表示不限制 |
| `maxmemory-policy` | 见第 3 节 |
| `maxmemory-samples` | 每个库每次采样数，1~64 |
| `lfu-log-factor` | 对数计数因子，越大计数增长越慢 |
| `lfu-decay-time` | 每过多少分钟计数减 1，0 表示不衰减 |

## 7. 测试

`tests/test_evict.cpp`：
- zmalloc/zrealloc/zfree 与 new/delete 的计数；
- 配置单位解析、非法策略、INFO memory；
- noeviction 下写命令 OOM、读命令和 DEL 正常、MULTI 中的 OOM 让 EXEC 失败；
- allkeys-lru：手动把一半键的 lru 设为“很久以前”，调小 maxmemory 后被淘汰的都是旧键；
- volatile-ttl：TTL 最短的键先淘汰，没有 TTL 的键不动，删光后 OOM；
- LFU：初始频率 5、对数增长、热键在淘汰中存活。

端到端：`--maxmemory 2mb --maxmemory-policy allkeys-lru` 启动，pipeline 写入 5000 个 1KB 的值，
`used_memory` 稳定在 2MB 以下，`evicted_keys` 约 3200。
