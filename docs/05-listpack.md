# 05 listpack：紧凑列表

Redis 中元素少、值短的 Hash / List / ZSet / Set 并不使用 dict 或 skiplist，
而是把所有元素**序列化在一块连续内存**里——这就是 listpack（Redis 7 之前是 ziplist）。
它省内存（没有指针、没有 malloc 头部）、对 CPU 缓存友好；代价是插入删除需要 memmove，O(n)。
因此只在元素少时使用，超过阈值（如 `hash-max-listpack-entries 128`）后转换为 dict 等结构。

## 整体布局

```
 +-------------+-------------+--------+--------+-----+------+
 | total_bytes | num_elements| entry1 | entry2 | ... | 0xFF |
 |   4 bytes   |   2 bytes   |        |        |     | EOF  |
 +-------------+-------------+--------+--------+-----+------+
```

`num_elements` 达到 65535 时表示"未知"，`lpLength` 需要遍历计数。

## entry 布局

```
 [ encoding-type + element-data ][ element-tot-len (backlen) ]
```

| 首字节 | 含义 | 总长 |
|---|---|---|
| `0xxxxxxx` | 7 位无符号整数 (0~127) | 1 |
| `10xxxxxx` | 字符串，长度 < 64 | 1+len |
| `110xxxxx yyyyyyyy` | 13 位有符号整数 | 2 |
| `1110xxxx yyyyyyyy` | 字符串，长度 < 4096 | 2+len |
| `11110000` + 4B | 大字符串 | 5+len |
| `11110001/0010/0011/0100` | int16/24/32/64 | 3/4/5/9 |
| `11111111` | EOF | 1 |

插入字符串时先尝试 `string2ll`：`"100"` 会存成 1 字节整数而不是 4 字节字符串。
`string2ll` 是**严格**的（拒绝 `"0123"`、`" 1"`、`"+1"`），保证读出来格式化回去与原串完全一致。

## backlen：反向遍历的关键

backlen 存储 `encoding+data` 的字节数，变长编码，每字节 7 位：

```
 l = 200 → [0000_0001][1100_1000]
             ^ 高位         ^ 最低7位，最高位1表示"左边还有"
```

`lpPrev`：从当前 entry 起点往左一个字节，就是前一个 entry backlen 的最后一字节，
向左解码得到长度 L，再跳过 `L + backlen字节数` 即到达前一个 entry 起点。

## 为什么替代 ziplist：连锁更新

ziplist 中每个 entry 记录的是 **前一个 entry 的长度**（prevlen，1 或 5 字节）。
如果有一串长度恰好 250~253 字节的 entry，在最前面插入一个大 entry，第二个 entry 的 prevlen 从 1 字节变成 5 字节，
它自身变长又导致第三个 entry 的 prevlen 变长……最坏 O(n²)。
listpack 的 backlen 只描述**自己**的长度，修改一个 entry 永远不会影响其他 entry。

## 统一修改原语 `lpInsertRaw`

插入 / 删除 / 替换都归结为：
`realloc（变大时先扩） → memmove 尾部 → memcpy 新 entry → realloc（变小时后缩） → 更新头部`。
由于 realloc 可能移动内存，所有修改 API 都返回新的 lp 指针，并通过 `newp` 返回新位置——调用者**必须**使用返回值。

## 测试

`tests/test_listpack.cpp`：各种编码的正反向遍历、整数紧凑存储、插入/替换/删除/seek、带 skip 的查找（模拟 Hash），
以及 `string2ll` 严格性与 glob 匹配。
