# 02 adlist：双端链表

## 结构

```
 list { head, tail, len, dup(), free(), match() }
   head ─► [prev|value|next] ◄─► [prev|value|next] ◄─► ... ◄─ tail
```

- `len` 字段让 `LLEN`/`listLength` 为 O(1)。
- `dup/free/match` 是"类型方法"：链表本身不知道 value 是什么，由使用者注入。
  例如 pub/sub 订阅者链表中 value 是 `client*`，就不设置 free；回复缓冲链表中 value 是缓冲块，free 为 `free`。

## 迭代器与安全删除

`listNext` 在返回当前节点**之前**就把 `iter->next` 推进到下一个，因此调用方可以在遍历中
`listDelNode` 当前节点而不破坏迭代——Redis 中大量 "遍历客户端并踢掉超时者" 的代码依赖这个特性。
`listIter` 也可以放在栈上（`listRewind`），避免 malloc。

## Redis 中的用途

| 用途 | 文件 |
|---|---|
| `server.clients` 所有客户端 | server.c |
| `client->reply` 回复缓冲块 | networking.c |
| pub/sub 频道 → 订阅者列表 | pubsub.c |
| `server.clients_pending_write` | networking.c |

> 注意：Redis 3.2 之前 List 类型的底层也是 adlist，之后换成 quicklist（listpack 节点组成的双向链表）。
> 本项目第 12 步中 List 类型的大编码直接复用 adlist，以减少代码量，文档中会说明区别。

## 测试

`tests/test_adlist.cpp`：头尾插入、双向遍历、遍历中删除、负索引、rotate、join、dup、search。
