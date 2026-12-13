# 07 redisObject：类型、编码与引用计数

到目前为止我们实现的都是"裸"数据结构。Redis 的键空间 `dict` 中，value 永远是一个 `robj*`，
它为所有数据结构提供统一的外壳。

## 结构

```c
struct robj {
    unsigned type:4;      // STRING / LIST / SET / ZSET / HASH
    unsigned encoding:4;  // 具体实现
    unsigned lru:24;      // LRU 时间戳 或 LFU(8bit 计数 + 16bit 时间)
    int refcount;
    void *ptr;
};                        // 共 16 字节
```

## 类型 × 编码

| type | 小编码 | 大编码 | 转换条件（Redis 默认值） |
|---|---|---|---|
| STRING | `int` / `embstr` | `raw` | 能否解析为整数；长度 ≤ 44 |
| LIST | `listpack` | `linkedlist`（Redis 为 quicklist） | `list-max-listpack-size` |
| SET | `intset` / `listpack` | `hashtable` | `set-max-intset-entries 512` / `set-max-listpack-entries 128` |
| HASH | `listpack` | `hashtable` | `hash-max-listpack-entries 128` / `-value 64` |
| ZSET | `listpack` | `skiplist`(dict+zskiplist) | `zset-max-listpack-entries 128` / `-value 64` |

`TYPE key` 返回 type，`OBJECT ENCODING key` 返回 encoding（第 10 步实现命令）。

## 字符串的三种编码

1. **int**：`ptr` 本身就存储整数值，不分配 sds。`SET counter 100` 之后 `INCR` 直接在指针上算。
2. **embstr**：一次 `malloc` 放下 `robj + sdshdr8 + 内容 + \0`。
   为什么是 44？jemalloc 的 64 字节桶：`64 - 16(robj) - 3(sdshdr8) - 1('\0') = 44`。
   embstr 只读，修改时先转换为 raw。
3. **raw**：robj 与 sds 分开分配。

`tryObjectEncoding` 在值入库前调用，依次尝试 共享整数 → int → embstr → 收缩 raw 的空闲空间。

## 共享对象

`0 ~ 9999` 的整数对象在启动时创建并设置 `refcount = INT_MAX`，`incr/decrRefCount` 对它们无效。
上百万个值为 `1` 的键只占一份 value 内存。
（注意：开启 maxmemory 且策略为 LRU/LFU 时 Redis 不使用共享整数，因为每个键需要独立的 lru 字段——第 20 步处理。）

## 引用计数

- 命令参数 `argv[i]` 是 robj，存入数据库时 `incrRefCount` 即可"转移"而无需复制。
- `decrRefCount` 降为 0 时按 type/encoding 释放底层结构。

## dictType 集合

本步骤同时定义了后续各模块使用的 dictType（Redis 中在 server.c）：

| 名称 | key | val | 说明 |
|---|---|---|---|
| `dbDictType` | sds（拥有） | robj | 键空间 |
| `keyptrDictType` | sds（**与键空间共享**，不释放） | int64 毫秒 | 过期表 |
| `setDictType` | sds | NULL | Set |
| `zsetDictType` | sds（与 skiplist 共享） | `double*` 指向节点 score | ZSet |
| `hashDictType` | sds | sds | Hash |
| `commandTableDictType` | sds，大小写不敏感 | redisCommand* | 命令表 |

## 测试

`tests/test_object.cpp`：embstr 内存连续性、int/raw/共享整数编码选择、非规范整数不转换、
解码与比较、引用计数、各类型对象的创建与释放。
