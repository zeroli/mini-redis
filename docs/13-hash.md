# 第 13 步：哈希（Hash）

标签：`step-13-hash`

对应 Redis 源码：`t_hash.c`。

## 1. 两种编码

| 编码 | 条件 | 布局 |
|---|---|---|
| `listpack` | field 数 ≤ `hash-max-listpack-entries`(128) **且** 所有 field/value 长度 ≤ `hash-max-listpack-value`(64) | `[f1][v1][f2][v2]...` 相邻存放 |
| `hashtable` | 任一条件不满足 | `dict`：sds field → sds value（`hashDictType`，两者都由 dict 释放） |

```
HSET user name redis ver 7
listpack: [hdr]["name"]["redis"]["ver"][7][EOF]      ← 7 以整数编码存储
```

### 为什么小哈希用 listpack 反而更快

查找是 O(n) 的线性扫描，但 n ≤ 128 时：

* 全部数据在一两条 cache line 内，扫描几乎都命中 CPU 缓存；
* dict 每个元素需要一个 `dictEntry`（24 字节）+ 两个 sds 头 + 桶数组，内存可能多出数倍；
* Redis 实例里绝大多数哈希都很小（例如存储一个对象的几个属性），省下的内存非常可观。

### 在 listpack 中按 field 查找

```cpp
fptr = lpFind(lp, lpFirst(lp), field, len, /*skip=*/1);
vptr = lpNext(lp, fptr);
```

`lpFind` 的 `skip` 参数表示“每比较一个元素后跳过几个”，skip=1 恰好只比较 field 而跳过 value。
这是第 5 步实现 listpack 时就预留的能力。

## 2. 编码转换时机

```cpp
hashTypeTryConversion(o, argv, start, end);  // 写入前：参数过长 → 转换
hashTypeSet(o, field, value);                // 写入后：数量超限 → 转换
```

* 长度检查放在写入**之前**：避免把一个很长的字符串先写进 listpack 再搬出来。
* 数量检查放在写入**之后**：只有真正新增了 field 才会增加数量。
* **只升级不降级**：与列表不同，Redis 不会把哈希从 hashtable 转回 listpack。

## 3. 命令

| 命令 | 说明 |
|---|---|
| HSET key f v [f v ...] | 返回新增的 field 数；HMSET 是同一实现，回复 OK |
| HSETNX / HGET / HMGET / HEXISTS / HSTRLEN / HLEN | |
| HDEL | 删空后删除键 |
| HGETALL / HKEYS / HVALS | 两种编码分别遍历 |
| HINCRBY / HINCRBYFLOAT | HINCRBYFLOAT 传播时改写为 `HSET key field <结果>` |

## 4. 小结：robj 编码的统一模式

到这里你应该能看出 Redis 每种类型的固定套路：

```
xxxTypeTryConversion()   写入前检查，必要时升级编码
xxxTypeSet/Get/Delete()  对两种编码分别实现的底层操作
xxxCommand()             只调用 xxxType* 接口，不关心编码
```

命令层与编码层分离，接下来的集合（第 14 步）与有序集合（第 15 步）也是同样的结构。

## 5. 未实现

HSCAN、HRANDFIELD，以及 Redis 7.4 新增的 field 级过期（HEXPIRE 等）。
