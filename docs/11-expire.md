# 第 11 步：键过期 —— 惰性删除 + 定期删除

标签：`step-11-expire`

对应 Redis 源码：`expire.c`（命令与 `activeExpireCycle`）、`db.c`（`expireIfNeeded`、`setExpire`）。

## 1. 过期时间存在哪里

```
redisDb.dict     :  "k"(sds) ──► robj("v")
redisDb.expires  :  同一个 sds ──► int64 毫秒时间戳（存在 dictEntry.v.s64 中，不额外分配）
```

* 过期时间是**绝对时间（Unix 毫秒）**。`EXPIRE k 10` 在内部被换算为 `now + 10000`。
* `expires` 的 key 直接指向 `dict` 中的 sds，所以 `dbDelete` 必须先删 `expires`（见第 10 步）。
* 没有 TTL 的键不会出现在 `expires` 中，因此 `INFO keyspace` 可以显示 `expires=N`。

## 2. 两种删除策略

### 2.1 惰性删除（lazy expire）

```cpp
robj* lookupKey(redisDb* db, robj* key, int flags) {
    if (expireIfNeeded(db, key)) return nullptr;   // ← 每次访问前检查
    ...
}
```

所有读写命令都经过 `lookupKey*`，因此一个已过期的键**永远不会被客户端看到**。
`KEYS` 会遍历整个字典，它只用 `keyIsExpired` 跳过过期键而不删除；`RANDOMKEY` 抽到过期键会删除后重抽。

缺点：一个过期后再也没人访问的键会一直占用内存，所以还需要……

### 2.2 定期删除（active expire）

`serverCron` → `databasesCron` → `activeExpireCycle()`，每秒 `hz` 次：

```
for 每个 db（跨调用记住进度 current_db）:
    do {
        用 expires_cursor 继续 dictScan 过期表，取约 20 个键
        删除其中已过期的，统计 expired / sampled
        顺便用未过期键的剩余 TTL 更新 avg_ttl
        每 16 轮检查一次耗时，超过 (1000/hz ms) × 25% 就退出
    } while (expired / sampled > 10%)   // 过期键还很多就继续扫这个 db
```

几个值得注意的设计：

* **按游标扫描而不是随机抽样**（Redis 6.0 起）。旧版本用 `dictGetRandomKey` 随机抽取，可能长时间抽不中某些键；
  用 `dictScan` 的游标顺序扫描，保证在有限轮数内覆盖全部键。游标保存在 `db->expires_cursor` 中。
* **自适应**：如果抽样中超过 10% 已过期，说明这个 db 里“垃圾”很多，就接着扫；否则换下一个 db。
* **时间上限**：单线程模型下不能让清理阻塞命令处理，因此每次最多占用一个 cron 周期的 25%。
* `dictScan` 的回调中不能删除元素，所以先收集一批，再在回调外删除。

可以用 `CONFIG SET active-expire-enabled no` 关闭定期删除，然后用 `DBSIZE` 观察过期键仍然占着位置，
`GET` 一下它才消失。单元测试 `expire.lazy_expire` 正是这么验证的。

## 3. 命令

| 命令 | 说明 |
|---|---|
| EXPIRE / PEXPIRE key ttl [NX\|XX\|GT\|LT] | 相对时间（秒/毫秒） |
| EXPIREAT / PEXPIREAT key ts [...] | 绝对时间 |
| TTL / PTTL | 剩余时间；-1 无 TTL；-2 键不存在 |
| EXPIRETIME / PEXPIRETIME | 绝对过期时间（Redis 7） |
| PERSIST | 移除 TTL |
| SET ... EX/PX/EXAT/PXAT/KEEPTTL | 设置值的同时设置 TTL |
| SETEX / PSETEX | 等价于 SET EX / SET PX |
| GETEX key [EX\|PX\|EXAT\|PXAT\|PERSIST] | 读取同时修改 TTL |

`NX/XX/GT/LT`（Redis 7）：NX 只在没有 TTL 时设置，XX 只在已有 TTL 时设置，GT/LT 只在新 TTL 更大/更小时设置；
“没有 TTL” 被视为无穷大。

## 4. 命令改写：为持久化与复制做准备

过期相关命令在执行后会改写 `c->argv`，以便第 17 步写入 AOF 时得到**确定的**结果：

| 原命令 | 传播为 |
|---|---|
| `EXPIRE k 10` | `PEXPIREAT k 1700000010000` |
| `SET k v EX 10` | `SET k v PXAT 1700000010000` |
| `EXPIRE k -1`（时间已过） | `DEL k` |

如果 AOF 里记的是相对时间，服务器重启后重放时 TTL 会被“延长”加载所花的时间。

## 5. 与 Redis 的差异

* Redis 有 FAST 与 SLOW 两种主动过期模式，FAST 在 `beforeSleep` 中以 1ms 为上限运行；这里只实现了 SLOW 模式。
* Redis 7 对 `TTL` 使用“命令执行开始时刻”的快照时间，保证同一命令内（尤其是 Lua 脚本内）时间一致；
  这里直接使用当前时间。
* 从库不主动删除过期键（等待主库的 DEL），本项目没有复制功能。
