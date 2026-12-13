# 第 18 步：发布/订阅（Pub/Sub）

对应 Redis 源码：`src/pubsub.c`。

## 1. 功能

| 命令 | 说明 |
|------|------|
| `SUBSCRIBE ch [ch ...]` | 订阅频道 |
| `UNSUBSCRIBE [ch ...]` | 退订，无参数表示退订全部频道 |
| `PSUBSCRIBE pat [pat ...]` | 按 glob 模式订阅 |
| `PUNSUBSCRIBE [pat ...]` | 退订模式 |
| `PUBLISH ch msg` | 发布，返回收到消息的客户端数 |
| `PUBSUB CHANNELS [pat]` / `NUMSUB [ch ...]` / `NUMPAT` | 内省 |

## 2. 数据结构：双向索引

```
服务器侧（PUBLISH 用）                    客户端侧（退订 / 断开连接用）
server.pubsub_channels                   c->pubsub_channels   dict: channel → NULL
  "news"  → [c1, c3]                     c->pubsub_patterns   list: pattern
  "sport" → [c1]
server.pubsub_patterns
  "news.*" → [c2]
```

- 服务器侧：频道 → 订阅者链表。`PUBLISH` 对频道只需**一次字典查找**，O(N) 于订阅者数。
- 模式没法用哈希查找，`PUBLISH` 必须**遍历所有模式**逐个 `stringmatchlen`。
  所以 Redis 文档说 `PUBLISH` 复杂度是 O(N+M)，M 为模式数量，模式过多会拖慢每次发布。
- 客户端侧：记录自己订阅了什么。`UNSUBSCRIBE` 无参数时据此退订全部；
  连接断开时 `freeClient → pubsubFreeClient` 用它清理服务器侧索引，否则 PUBLISH 会访问已释放的客户端（测试 `free_client_cleans_index` 覆盖）。
- 某频道最后一个订阅者离开时删除整个字典条目，所以 `PUBSUB CHANNELS` 只列出“活跃”频道。

## 3. 消息格式（RESP2）

```
订阅确认  *3  $9 subscribe   $4 news   :1        ← 最后一个是该客户端当前订阅总数
普通消息  *3  $7 message     $4 news   $5 hello
模式消息  *4  $8 pmessage    $6 news.* $7 news.it $2 go
```

`subscribe`/`message` 等字符串都是 `shared.*bulk` 预编码对象，PUBLISH 给一万个客户端时不用重复格式化。

一个连接里没有任何订阅时再 `UNSUBSCRIBE`，Redis 也会回一条 channel 为 nil、计数 0 的消息，这里照做。

## 4. 订阅状态（CLIENT_PUBSUB）

订阅数 > 0 时设置 `CLIENT_PUBSUB` 标志。RESP2 下这个连接已经变成“推送通道”，
`processCommand` 只允许带 `CMD_ALLOW_IN_SUBSCRIBE` 标志的命令（(P)SUBSCRIBE、(P)UNSUBSCRIBE、PING、QUIT），
其它命令返回错误。RESP3 引入了独立的 push 类型（`>`），才允许订阅连接继续执行普通命令；本项目只实现 RESP2。

## 5. 投递语义

- 消息直接 `addReply` 到订阅者输出缓冲，在 `beforeSleep` 中统一写出，**不落盘、不排队、不重试**：
  订阅者不在线就丢失（at-most-once）。需要可靠消息请用 Stream（本项目未实现）。
- 发布/订阅与键空间无关：不属于任何 db（`SELECT` 不影响），不写 RDB/AOF。
- 真实 Redis 对慢订阅者有 `client-output-buffer-limit pubsub 32mb 8mb 60` 保护，超限直接断开；本项目省略。

## 6. 测试

`tests/test_pubsub.cpp`：用两个伪客户端，订阅者的 `c->reply` 就是它“收到”的数据，`drain()` 解码全部消息。
覆盖订阅确认计数、PUBLISH 返回值、模式匹配、订阅状态拒绝普通命令、重复订阅、客户端释放后的索引清理。
