# 第 10 步：服务器骨架 —— 客户端、命令分发、键空间与字符串命令

标签：`step-10-server`

这一步把前面所有零件（sds、dict、robj、RESP、ae）组装成一个**能用 redis-cli 连接的服务器**。
对应 Redis 源码中的 `server.c`、`networking.c`、`db.c`、`t_string.c`、`config.c`。

## 1. 一条命令的完整旅程

```
客户端 socket 可读
  └─ ae 回调 readQueryFromClient()          networking.cpp
       └─ read() 追加到 c->querybuf
       └─ processInputBuffer()
            └─ respParseCommand()           resp.cpp（支持 pipeline，一次可解析多条）
            └─ processCommandArgs()
                 └─ processCommand()         server.cpp：查命令表、检查 arity
                      └─ call()              server.cpp：执行 proc、统计耗时
                           └─ xxxCommand()  db.cpp / t_string.cpp
                                └─ addReply*()  写入 c->reply，客户端挂入 clients_pending_write
beforeSleep()（下一次 select 前）
  └─ handleClientsWithPendingWrites()        直接 write()，写不完才注册 AE_WRITABLE
```

关键设计（与 Redis 相同）：

* **回复不立刻写 socket**。命令只把数据追加到输出缓冲，并把客户端放入 `clients_pending_write`。
  事件循环在进入多路复用等待前（`beforeSleep`）统一写出。这样一次 pipeline 的多个回复只需一次
  `write()` 系统调用，而且大部分情况下不必注册可写事件。
* **单线程**：所有命令串行执行，命令天然原子，无需加锁。
* **伪客户端**：`createClient(-1)` 创建没有连接的客户端，回复只留在缓冲中。
  单元测试、以后的 AOF 加载都用它来执行命令。

## 2. 命令表

`server.cpp` 中的 `redisCommandTable` 是一个静态数组，启动时放入 `server.commands`
（一个大小写不敏感的 dict，见 `commandTableDictType`）：

| 字段 | 含义 |
|---|---|
| name | 命令名 |
| proc | 实现函数 `void xxxCommand(client*)` |
| arity | 正数：参数个数必须相等；负数：至少 `-arity` 个（含命令名本身） |
| flags | `CMD_WRITE`、`CMD_READONLY`、`CMD_DENYOOM`、`CMD_FAST`... 供 MULTI、淘汰、订阅模式等检查 |

Redis 7 改为由 `commands/*.json` 生成命令表并支持子命令，这里保留了 Redis 6 的经典形式，更易读。

## 3. 键空间 `redisDb`

```cpp
struct redisDb {
    dict* dict;          // key(sds) → value(robj*)
    dict* expires;       // key(sds，与 dict 共享同一块内存) → 过期时间(ms)
    dict* watched_keys;  // WATCH 使用（第 19 步）
    int id;
};
```

* `dbAdd` 复制一份 key 的 sds 作为字典 key；值对象的引用计数由数据库“接管”。
* `expires` 字典不复制 key，而是直接指向 `dict` 中的 sds（`keyptrDictType` 不释放 key），
  所以 `dbDelete` **必须先删 expires 再删 dict**，否则会出现悬空指针。
* `setKey` 是高层“写入”：覆盖时默认清除 TTL（这正是 `SET` 会清除过期时间的原因），并调用
  `signalModifiedKey`。该函数当前为空，第 19 步会在这里让 WATCH 失效。
* `lookupKey` 每次访问都会更新 `robj->lru`，这是近似 LRU 淘汰的数据来源（第 20 步）。
  `OBJECT IDLETIME`、`TYPE` 使用 `LOOKUP_NOTOUCH`，不影响空闲时间。

### SCAN 为什么不会漏键

`SCAN` 直接使用第 3 步实现的 `dictScan`，游标按**反向二进制位**递增。即使扫描期间哈希表扩容或缩容，
已经访问过的桶也不会再被跳过（可能重复，但不会遗漏）。`MATCH`/`TYPE` 过滤发生在**取出键之后**，
所以一次 SCAN 可能返回 0 个元素而游标不为 0，这与 Redis 行为一致。

## 4. 字符串命令要点

* **编码选择**：`SET` 前调用 `tryObjectEncoding`。能解析为整数的值用 INT 编码（0~9999 直接使用共享对象），
  ≤44 字节用 EMBSTR，否则 RAW。可以用 `OBJECT ENCODING` 观察：
  ```
  SET a 123        → int
  SET b hello      → embstr
  APPEND b " world" → raw（embstr 只读，修改前先“去共享”）
  ```
* **dbUnshareStringValue**：`APPEND`/`SETRANGE` 需要原地修改 sds。如果对象被共享（refcount>1）或者不是
  RAW 编码，就先复制一个独占的 RAW 对象替换进数据库。这是一种写时复制（copy-on-write）。
* **INCR 原地修改**：如果旧值是独占的 INT 编码对象，并且新值不在共享整数范围内，就直接改 `ptr` 中的整数，
  不再分配新对象。
* **INCRBYFLOAT 的命令改写**：执行后用 `rewriteClientCommandVector` 把命令改成 `SET key <结果>`。
  这样以后 AOF 重放时得到的是精确的结果，不受不同平台浮点运算差异的影响。

## 5. 配置系统

`configs[]` 表描述每个配置项的名字、类型、存储位置与取值范围。命令行参数 `--port 6380`、
`CONFIG GET hash-*`（支持 glob）、`CONFIG SET hz 20` 都使用同一张表。这是 Redis 7 `config.c` 的
`standardConfig` 思想的简化版。`port`/`bind`/`databases` 不能在运行期修改。

## 6. serverCron

`serverCron` 是一个时间事件，每秒执行 `hz` 次：

1. `updateCachedTime()`：缓存当前时间，命令中使用 `server.mstime` 而不是反复调用系统时钟。
2. 更新 LRU 时钟。
3. `databasesCron()`：
   * 键空间填充率低于 10% 时调用 `dictResize` 缩容；
   * 每次花 1ms 帮正在 rehash 的字典往前推进。没有访问流量的字典靠这里完成 rehash。
4. 释放异步关闭的客户端；处理 `SHUTDOWN`/Ctrl+C 设置的 `shutdown_asap`。

第 11 步会在这里加入主动过期，第 16/17 步加入自动 BGSAVE 和 AOF 刷盘。

## 7. 已实现的命令

| 类别 | 命令 |
|---|---|
| 服务器 | PING ECHO INFO COMMAND CONFIG(GET/SET/RESETSTAT) CLIENT(ID/SETNAME/GETNAME/LIST/KILL) QUIT SHUTDOWN TIME |
| 键 | DEL UNLINK EXISTS SELECT DBSIZE FLUSHDB FLUSHALL KEYS SCAN TYPE RENAME RENAMENX RANDOMKEY OBJECT |
| 字符串 | SET(NX/XX/GET/KEEPTTL) SETNX GET GETDEL GETSET MSET MSETNX MGET APPEND STRLEN INCR DECR INCRBY DECRBY INCRBYFLOAT GETRANGE SETRANGE |

`SET` 的 EX/PX 选项以及 SETEX/PSETEX 在第 11 步（过期）中加入。

## 8. 运行与测试

```powershell
cmake --build build
.\build\mini-redis-server.exe --port 6379
# 另开终端
redis-cli -p 6379 set k hi
```

单元测试中的 `tests/cmd_helper.h` 提供 `FakeClient`：

```cpp
FakeClient fc;
EXPECT_EQ(fc.str({"SET", "k", "v"}), "OK");
EXPECT_EQ(fc.run({"INCR", "n"}).integer, 1);
```

它通过 `processCommandArgs` 走与真实连接完全相同的分发路径，再用 `respDecodeReply` 解码回复。
`tests/test_server.cpp` 覆盖了命令分发、配置、键空间和全部字符串命令。

## 与 Redis 的差异

* 输出缓冲是一个 sds，Redis 是“16KB 固定 buf + reply 链表”。
* 没有 RESP3、ACL、多线程 I/O、客户端输出缓冲限制。
* `SHUTDOWN` 通过标志位让 cron 停止事件循环，而不是立即 `exit()`。
