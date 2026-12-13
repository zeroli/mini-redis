# 第 12 步：列表（List）

标签：`step-12-list`

对应 Redis 源码：`t_list.c`（命令与 `listType*` 抽象）、`quicklist.c`（本项目用 adlist 替代）。

## 1. 两种编码

| 编码 | 何时使用 | 结构 |
|---|---|---|
| `listpack` | 元素个数 ≤ `list-max-listpack-size`（默认 128）且总字节 ≤ 8KB | 一整块连续内存（第 5 步） |
| `linkedlist` | 超过上述阈值 | adlist 双向链表，每个节点值是一个 sds |

```
listpack:   [total_bytes][num][ "a" ][ 123 ][ "hello" ]...[0xFF]      ← 连续内存、无指针
linkedlist: head ⇄ node("a") ⇄ node("123") ⇄ node("hello") ⇄ tail   ← 每个节点两个指针 + 一次 malloc
```

小列表用 listpack 的理由：

* 每个元素只多 1~几个字节的头部，远少于链表节点的 2 个指针 + malloc 开销；
* 连续内存对 CPU 缓存友好，小数据量下 O(n) 的遍历往往比指针追逐更快；
* 整数（如 `123`）直接以整数编码存储，读出时用 `lpGetValue` 还原，所以 `lpEntryToSds` 需要处理两种情况。

> **真实 Redis 用 quicklist**：一个双向链表，每个节点是一个 listpack（默认 8KB）。它同时拥有
> 链表 O(1) 头尾插入和 listpack 的紧凑性。本项目为了突出“编码转换”这一核心思想，
> 大编码直接使用 adlist，代价是大列表的内存开销更大。

## 2. 编码转换

```cpp
// 写入之前：预判写入后是否超限
listTypeTryConversionAppend(o, argv, start, end);   // listpack → linkedlist

// 删除之后：缩小到阈值一半以下时转回
listTypeTryConvertBack(o);                          // linkedlist → listpack
```

* 转换在**写入之前**完成，这样后续的 push 只需要面对一种编码。
* Redis 7.2 才加入“缩回 listpack”的逻辑。阈值取一半是为了防止列表大小在边界附近来回波动时反复转换（抖动）。
* `OBJECT ENCODING key` 可以观察当前编码，测试 `list.encoding_conversion` 演示了整个过程。

## 3. 命令实现要点

| 命令 | 要点 |
|---|---|
| LPUSH/RPUSH/LPUSHX/RPUSHX | 键不存在时创建 listpack 编码的空列表（X 版本则什么都不做） |
| LPOP/RPOP [count] | 弹空后**删除键**——Redis 中不存在空的集合类型键 |
| LRANGE | 先规范化负索引；链表编码下从离起点更近的一端开始定位 |
| LINDEX/LSET | listpack 用 `lpSeek`（支持负索引），链表用 `listIndex` |
| LREM | count>0 从头、<0 从尾、=0 全部；listpack 删除会 realloc，因此从尾部删除时按下标重新定位 |
| LTRIM | 转换为“左边删 ltrim 个、右边删 rtrim 个” |
| LINSERT | 找不到 pivot 返回 -1 |
| LMOVE/RPOPLPUSH | 先检查目标键类型再弹出，保证出错时源列表不变；src==dst 时实现“旋转” |

### 为什么 listpack 的修改总是写成 `o->ptr = lpXxx(lp, ...)`

listpack 是一整块内存，插入/删除都可能 `realloc`，返回的新指针可能与旧指针不同。
这与 sds 的 `s = sdscat(s, ...)` 是同一个模式。任何指向 listpack 内部的指针（如 `p`）在修改后也会失效，
所以 `lpDelete` 通过 `newp` 参数返回删除位置在新内存中的地址。

## 4. 未实现

* 阻塞命令 BLPOP/BRPOP/BLMOVE（需要客户端阻塞/唤醒机制，`blocked.c`）。
* LPOS、LMPOP。
