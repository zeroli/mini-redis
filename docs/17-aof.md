# 第 17 步：AOF 追加日志持久化

## 目标
RDB 是"某一时刻的全量快照"，两次快照之间宕机会丢数据。AOF 把每条写命令追加到日志，重启时重放，
最多丢失 1 秒（everysec）甚至 0（always）的数据。对应 Redis `aof.c`。

## 数据流
```
客户端命令 → processCommand → call()
                                 ├─ cmd->proc(c)              执行，可能改写 c->argv
                                 └─ dirty 增加？→ propagate()  → feedAppendOnlyFile() → server.aof_buf（内存）
事件循环 beforeSleep()
   ├─ flushAppendOnlyFile()   aof_buf → write → 按策略 fsync
   └─ handleClientsWithPendingWrites()   之后才把回复发给客户端
```
**先写 AOF、再回复客户端**：客户端看到 OK 时，命令至少已经进入操作系统页缓存。

`call()` 用 `server.dirty` 的变化判断命令是否真的修改了数据：`GET`、`DEL 不存在的键` 都不会写入 AOF。

## 文件格式
就是 RESP 协议本身：
```
*2\r\n$6\r\nSELECT\r\n$1\r\n0\r\n
*3\r\n$3\r\nSET\r\n$1\r\nk\r\n$1\r\nv\r\n
```
切换数据库时自动补一条 SELECT（`server.aof_selected_db` 记录当前库）。

## 确定性改写
重放发生在"未来"，所以依赖时间或随机数的命令必须改写成确定形式：
| 原命令 | 写入 AOF |
|---|---|
| EXPIRE/PEXPIRE/EXPIREAT、SETEX、SET EX/PX | PEXPIREAT / SET ... PXAT（绝对时间） |
| SPOP | SREM key 被弹出的成员（新增 `replaceClientCommandVector`） |
| 惰性/定期删除过期键 | DEL key（`propagateDeletion`） |
| HINCRBYFLOAT | HSET（浮点精度） |

## fsync 策略（appendfsync）
| 策略 | 行为 | 宕机丢失 |
|---|---|---|
| always | 每次 flush 后 fsync | 0 |
| everysec（默认） | 距上次 fsync ≥ 1 秒时 fsync（Redis 交给后台 bio 线程，这里同步） | ≤ 1 秒 |
| no | 交给操作系统 | 取决于 OS（通常 30 秒） |

## 加载
`loadAppendOnlyFile`：用 fd=-1 的伪客户端，分块读入，逐条 `respParseCommand` + `processCommandArgs`，
与真实客户端走同一条执行路径。`server.loading=1` 期间不判定过期、不再次传播。
**尾部不完整**（写到一半宕机）：记录最后一条完整命令的结束偏移，截断文件后继续启动（等价 `aof-load-truncated yes`）。

启动顺序：开启 AOF 且文件存在 → 加载 AOF；否则加载 RDB。若开启 AOF 但文件不存在，基于当前数据生成一个。

## 重写（BGREWRITEAOF）
AOF 会无限增长（100 次 INCR 就是 100 条记录）。重写**不读旧文件**，而是遍历当前数据库，
为每个键生成最短的命令：SET / RPUSH / SADD / HSET / ZADD（每条最多 64 个元素）+ PEXPIREAT。
流程：写临时文件 → fsync → 关闭旧句柄 → rename → 以追加模式重新打开。

自动重写：`aof_current_size > auto-aof-rewrite-min-size` 且相对上次重写增长超过 `auto-aof-rewrite-percentage`。

### 与 Redis 的差异
- Redis 的重写由 fork 子进程完成，期间父进程把新命令写入"重写缓冲"，子进程结束后追加；本项目同步执行，无需该缓冲。
- Redis 7 使用 multi-part AOF（`appendonlydir/` 中的 manifest + base(RDB 格式) + incr 文件）；本项目为经典单文件格式。

## 配置
`appendonly`（可运行期开关，开启时先重写一份完整 AOF）、`appendfsync`、`appendfilename`、
`auto-aof-rewrite-percentage`、`auto-aof-rewrite-min-size`；INFO persistence 增加 aof_* 字段。

## 测试
`tests/test_aof.cpp`：格式与 SELECT、只读/未修改命令不写入、SET EX→PXAT、SPOP→SREM、过期删除写 DEL、
重放恢复所有类型、重写后文件变小且继续追加正确、尾部截断容错。
