# 第 19 步：事务 MULTI / EXEC / DISCARD 与 WATCH

对应 Redis 源码：`src/multi.c`，以及 `server.c: processCommand` 中的入队逻辑、`db.c: signalModifiedKey`。

## 1. 命令

| 命令 | 说明 |
|------|------|
| `MULTI` | 进入事务上下文（设置 `CLIENT_MULTI`） |
| `EXEC` | 顺序执行队列，返回每条命令的回复组成的数组 |
| `DISCARD` | 丢弃队列，退出事务 |
| `WATCH key [key ...]` | 乐观锁：监视键，被修改则 EXEC 失败 |
| `UNWATCH` | 取消所有监视 |

## 2. 入队：在 processCommand 中完成

```
processCommand
 ├─ 查表失败 / 参数个数错误 → flagTransaction() 设置 CLIENT_DIRTY_EXEC，回复错误
 ├─ CLIENT_MULTI 且命令不是 EXEC/DISCARD/MULTI/WATCH
 │    ├─ 带 CMD_NO_MULTI（SAVE、SHUTDOWN…）→ 错误 + DIRTY_EXEC
 │    └─ queueMultiCommand()：把 argv 所有权转移进 c->mstate，回复 +QUEUED
 └─ 否则 call()
```

入队只做**静态检查**（命令存在、参数个数），不检查类型。所以有两类错误：

| 错误发生在 | 例子 | 结果 |
|-----------|------|------|
| 入队时 | 未知命令、参数个数不对 | EXEC 回复 `-EXECABORT`，整个事务不执行 |
| 执行时 | 对字符串 LPUSH（WRONGTYPE） | 该条返回错误，**其余命令照常执行，不回滚** |

Redis 不支持回滚的理由：执行时错误只可能是编程错误（类型用错），回滚会让实现复杂且变慢。

## 3. EXEC：原子性来自单线程

`execCommand` 把队列中的每条命令依次装回 `c->argv/argc/cmd`，调用 `call()`。
由于整个 EXEC 在一次事件处理中完成，中间不会有其它客户端的命令穿插 —— 这就是 Redis 事务的隔离性。

几个细节：
- 执行前先 `unwatchAllKeys`：事务自己修改被 WATCH 的键不应让自己失败。
- `call()` 可能改写 argv（如 EXPIRE → PEXPIREAT），执行后写回队列，保证 `freeClientMultiState` 释放正确的对象。
- 每条命令独立经过 `call()`，统计和 AOF 传播与单独执行一致；`call()` 对 EXEC 本身不再传播。
- **简化**：真实 Redis 在 AOF 中用 `MULTI ... EXEC` 包裹事务内的写命令，这样 AOF 末尾被截断时，
  `redis-check-aof` 能识别出不完整的事务并整体丢弃。本项目逐条传播，崩溃时可能只重放事务的一部分。

## 4. WATCH：乐观锁（CAS）

双向索引，和 Pub/Sub 的结构如出一辙：

```
db->watched_keys   dict: key → list<client*>      （键被修改时找到所有观察者）
c->watched_keys    list: watchedKey{key, db}      （UNWATCH / EXEC / 断开时清理）
```

失效路径：

```
任何写命令 → signalModifiedKey(c, db, key) → touchWatchedKey(db, key)
                                              → 每个观察者 flags |= CLIENT_DIRTY_CAS
FLUSHDB/FLUSHALL → signalFlushedDb(dbid) → touchAllWatchedKeysInDb(db)
过期删除 → deleteExpiredKeyAndPropagate → signalModifiedKey
```

EXEC 看到 `CLIENT_DIRTY_CAS` 就回复 nil（空数组），客户端据此重试。典型用法：

```
WATCH balance
val = GET balance
MULTI
SET balance val-10
EXEC        → nil 表示有人抢先改了，重来
```

这里所有命令都已在前面的步骤中调用 `signalModifiedKey`，所以这一步只需要把 `db.cpp` 里的桩函数接到 `touchWatchedKey` 上。
WATCH 是按 (db, key) 区分的：另一个库的同名键被修改不会影响。

## 5. 与其它模块的交互

- `freeClient` 调用 `unwatchAllKeys` 和 `freeClientMultiState`，避免库侧索引残留悬空的 client 指针。
- `SUBSCRIBE` 在事务里会入队，但执行时因 `CLIENT_MULTI` 被拒绝。
- WATCH 在 MULTI 内调用报错；MULTI 不能嵌套。

## 6. 测试

`tests/test_multi.cpp`：入队与执行、运行时错误不回滚、入队错误 EXECABORT、CMD_NO_MULTI、DISCARD、
WATCH 成功/失败/自动解除/UNWATCH、FLUSHALL 与 DEL 触发失效、跨库互不影响、客户端释放后清理索引。
