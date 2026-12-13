# 04 intset：整数集合

当 Set 的所有成员都是整数、且数量不超过 `set-max-intset-entries`（默认 512）时，
Redis 用 intset 而不是 dict 存储——一个 dict 元素至少要 entry(24B)+sds+robj，而 intset 中一个小整数只占 2 字节。

## 布局

```
 [encoding:uint32][length:uint32][ c0 ][ c1 ][ c2 ] ...
                                  └─ 每个元素 encoding 字节（2/4/8），升序、无重复、小端
```

## 操作

- **查找**：二分，O(log n)。若值所需编码比当前编码宽，直接判定"不存在"。
- **插入**：二分找到位置 → realloc 扩大一个元素 → memmove 尾部 → 写入。O(n)，但 n 很小且内存连续，缓存友好。
- **删除**：memmove 覆盖 → realloc 缩小。

## 编码升级（Upgrade）

插入 65535 到 INT16 编码的集合时：

1. 新值必然超出所有已有元素的范围：正数 → 一定是最大，放末尾；负数 → 一定是最小，放开头；
2. 改 encoding，realloc 到 `(len+1) * 4` 字节；
3. **从后往前** 用旧编码读、新编码写，避免覆盖尚未读取的数据；
4. 写入新值。

intset **不会降级**：删掉大整数后仍保持宽编码（简化实现，Redis 亦然）。

## 何时转换为 dict（第 12 步实现）

- 加入非整数成员；
- 成员数超过 `set-max-intset-entries`。

## 测试

`tests/test_intset.cpp`：有序去重、16→32→64 升级（含负数前插）、删除、编码外快速失败、随机取值。
