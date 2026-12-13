# 00 总体架构与实现计划

mini-redis 是一个用 C++17 编写的教学型 Redis。目标是 **用尽量少的代码复现 Redis 7.x 的核心内部架构**，
而不是追求完整的命令兼容。每个模块的文件名、数据结构名都尽量沿用 Redis 源码（`src/*.c`）中的同名概念，
读完本项目再去读 Redis 源码时能够"对号入座"。

## 1. Redis 的整体结构

```
            客户端 (redis-cli / 任何 RESP 客户端)
                       │  TCP
                       ▼
 ┌──────────── ae 事件循环（单线程 Reactor）───────────────┐
 │  文件事件: accept / read / write     时间事件: serverCron │
 └───────┬───────────────────────────────────────┬─────────┘
         ▼                                       ▼
  networking: client 结构、querybuf        serverCron: 定期过期、
  RESP 协议解析 → argv                     rehash、AOF fsync、统计
         │
         ▼
  命令表 lookupCommand → call() → xxxCommand()
         │                     │
         ▼                     ├─► AOF 追加 (propagate)
  redisDb: dict(键空间) + expires dict
         │
         ▼
  robj (redisObject: type + encoding + lru + refcount + ptr)
    ├─ STRING : int / embstr / raw(sds)
    ├─ LIST   : listpack / quicklist(此处简化为 adlist)
    ├─ HASH   : listpack / dict
    ├─ SET    : intset / listpack / dict
    └─ ZSET   : listpack / skiplist + dict

 持久化: RDB 快照 (SAVE)  +  AOF 追加日志 (appendonly)
 其它:   Pub/Sub、MULTI/EXEC 事务、maxmemory 近似 LRU 淘汰
```

## 2. 源码布局（与 Redis 对照）

| 文件 | 内容 | 对应 Redis |
|---|---|---|
| `src/sds.*` | 二进制安全动态字符串 | `sds.c` |
| `src/adlist.*` | 双端链表 | `adlist.c` |
| `src/dict.*` | 哈希表 + 渐进式 rehash | `dict.c` |
| `src/intset.*` | 有序整数集合 | `intset.c` |
| `src/listpack.*` | 紧凑序列化列表 | `listpack.c` |
| `src/zskiplist.*` | 跳表 | `t_zset.c` 前半部分 |
| `src/object.*` | redisObject 与编码 | `object.c` |
| `src/resp.*` | RESP 协议解析/编码 | `networking.c` 中的 processMultibulkBuffer |
| `src/ae.*` `src/anet.*` | 事件循环、socket 封装 | `ae.c` `ae_select.c` `anet.c` |
| `src/server.*` `src/networking.*` | 服务器状态、client、命令分发 | `server.c` `networking.c` |
| `src/db.*` `src/expire.*` | 键空间、过期 | `db.c` `expire.c` |
| `src/t_string.*` `t_list` `t_hash` `t_set` `t_zset` | 各类型命令 | 同名 |
| `src/rdb.*` `src/aof.*` | 持久化 | 同名 |
| `src/pubsub.*` `src/multi.*` `src/evict.*` `src/zmalloc.*` | 发布订阅、事务、淘汰、内存统计 | 同名 |
| `src/util.*` | string2ll、glob 匹配、时间 | `util.c` |

## 3. 实现计划（每一步 = 一个 commit + 一个 tag + 一篇 docs）

| 步骤 | tag | 内容 |
|---|---|---|
| 00 | `step-00-skeleton` | 工程骨架、CMake、测试框架、本文档 |
| 01 | `step-01-sds` | SDS 动态字符串 |
| 02 | `step-02-adlist` | 双端链表 |
| 03 | `step-03-dict` | 哈希表、渐进式 rehash、SipHash |
| 04 | `step-04-intset` | 整数集合与编码升级 |
| 05 | `step-05-listpack` | listpack 紧凑编码 |
| 06 | `step-06-skiplist` | 跳表 |
| 07 | `step-07-object` | redisObject、引用计数、字符串编码 |
| 08 | `step-08-resp` | RESP2 协议解析与回复编码 |
| 09 | `step-09-ae` | ae 事件循环（select 实现）+ anet |
| 10 | `step-10-server` | server/client/命令表/键空间，字符串与通用键命令 |
| 11 | `step-11-expire` | TTL、惰性删除 + 定期删除 |
| 12 | `step-12-list` | List 类型（listpack ↔ linkedlist） |
| 13 | `step-13-hash` | Hash 类型（listpack ↔ hashtable） |
| 14 | `step-14-set` | Set 类型（intset / listpack ↔ hashtable） |
| 15 | `step-15-zset` | ZSet 类型（listpack ↔ skiplist+dict） |
| 16 | `step-16-rdb` | RDB 快照 SAVE/加载 |
| 17 | `step-17-aof` | AOF 追加、重放、AOF 重写 |
| 18 | `step-18-pubsub` | 发布订阅 |
| 19 | `step-19-multi` | MULTI/EXEC/DISCARD/WATCH |
| 20 | `step-20-evict` | zmalloc 内存统计、maxmemory、近似 LRU / LFU 淘汰 |

## 4. 设计原则

1. **单线程**：与 Redis 一样，命令执行全部在事件循环线程，无锁。
2. **C 风格数据结构 + C++17 便利**：sds/dict/listpack 等保持 Redis 的内存布局思想
   （例如 sds 头部紧贴字符串、listpack 一整块连续内存），对外用少量 C++ 封装。
3. **可测试**：每个模块独立成库函数，`tests/` 中有对应单元测试；
   命令层通过"伪客户端"直接调用 `processCommand` 测试，无需网络。
4. **跨平台**：网络层用 select + BSD socket，Windows 下链接 ws2_32。

## 5. 构建与运行

```
cmake -S . -B build -G "MinGW Makefiles"
cmake --build build -j
build/unit_tests            # 运行全部单元测试
build/mini-redis-server     # 启动服务器（第 10 步后可用 redis-cli 连接）
```

## 6. 完成状态与简化清单

全部 21 步（step-00 ~ step-20）已完成，共 98 个单元测试。`git checkout step-NN-xxx` 可以回到任意一步，
配合 `git diff step-(N-1) step-N` 阅读该步新增的代码，再读 `docs/NN-*.md`。

与真实 Redis 相比的主要简化（各步文档中有详细说明）：

| 方面 | Redis | mini-redis |
|---|---|---|
| List 大编码 | quicklist（listpack 节点的双向链表） | adlist |
| 编码回退 | 部分类型删除元素后可转回紧凑编码 | Hash/ZSet 不回退 |
| BGSAVE / BGREWRITEAOF | fork 子进程 + 写时复制 | 同步执行（Windows 无 fork） |
| AOF | Redis 7 多文件 AOF（base + incr + manifest） | 单文件 AOF，重写时直接替换 |
| 事务的 AOF 传播 | 用 MULTI/EXEC 包裹 | 逐条传播 |
| 协议 | RESP2 + RESP3 | 仅 RESP2 |
| 事件循环 | epoll / kqueue / select | select |
| 内存 | jemalloc + RSS/碎片统计 | 系统 malloc + `_msize`/`malloc_usable_size` |
| 未实现 | 复制、集群、Lua、Stream、ACL、客户端输出缓冲限制 | — |
