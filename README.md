# mini-redis

用 C++17 从零实现的教学型 Redis，用来学习现代 Redis（7.x）的内部构造。
模块划分、数据结构和函数名尽量与 Redis 源码保持一致，读完再去读 Redis 源码可以"对号入座"。

## 特性

- 底层数据结构：sds、adlist、dict（渐进式 rehash）、intset、listpack、skiplist
- redisObject：类型 + 编码 + 引用计数 + LRU/LFU，int / embstr / raw 字符串编码，各类型紧凑编码与自动转换
- 网络：ae 单线程事件循环（select）、RESP2 协议、pipeline
- 数据类型：String、List、Hash、Set、ZSet 及常用命令
- 过期：惰性删除 + 自适应定期删除
- 持久化：RDB 快照（兼容 RDB v11 格式与 CRC64）、AOF（三种 fsync 策略、加载、重写、自动重写）
- Pub/Sub：频道与模式订阅
- 事务：MULTI / EXEC / DISCARD / WATCH
- 内存：zmalloc 统计、maxmemory、8 种淘汰策略（近似 LRU 淘汰池、LFU 对数计数器）

## 构建与运行

```
cmake -S . -B build -G "MinGW Makefiles"
cmake --build build -j
build/unit_tests
build/mini-redis-server --port 6379 --appendonly yes --maxmemory 100mb --maxmemory-policy allkeys-lru
```

之后可以用 `redis-cli -p 6379` 连接。

## 学习路线

`docs/00-architecture.md` 是总体架构和计划。每一步都有一个 git tag 和一篇文档：

| tag | 文档 |
|---|---|
| step-00-skeleton | [00-architecture](docs/00-architecture.md) |
| step-01-sds ~ step-06-skiplist | [01-sds](docs/01-sds.md) [02-adlist](docs/02-adlist.md) [03-dict](docs/03-dict.md) [04-intset](docs/04-intset.md) [05-listpack](docs/05-listpack.md) [06-skiplist](docs/06-skiplist.md) |
| step-07-object ~ step-09-ae | [07-object](docs/07-object.md) [08-resp](docs/08-resp.md) [09-ae](docs/09-ae.md) |
| step-10-server ~ step-11-expire | [10-server](docs/10-server.md) [11-expire](docs/11-expire.md) |
| step-12-list ~ step-15-zset | [12-list](docs/12-list.md) [13-hash](docs/13-hash.md) [14-set](docs/14-set.md) [15-zset](docs/15-zset.md) |
| step-16-rdb ~ step-17-aof | [16-rdb](docs/16-rdb.md) [17-aof](docs/17-aof.md) |
| step-18-pubsub ~ step-20-evict | [18-pubsub](docs/18-pubsub.md) [19-multi](docs/19-multi.md) [20-evict](docs/20-evict.md) |

推荐方式：`git checkout step-NN-xxx`，用 `git diff <上一步 tag> <这一步 tag>` 看这一步新增了什么，再对照文档阅读。
