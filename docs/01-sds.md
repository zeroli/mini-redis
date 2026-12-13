# 01 SDS：简单动态字符串

## 为什么 Redis 不直接用 C 字符串

C 字符串（以 `\0` 结尾的 `char*`）有三个问题：

1. 求长度是 O(n)；
2. 不能包含 `\0`，无法存二进制数据（图片、序列化数据）；
3. 每次追加都可能 realloc，且容易缓冲区溢出。

Redis 的 SDS 在字符串前面放一个**头部**记录 `len`（已用）和 `alloc`（已分配），
同时**仍然保证末尾有 `\0`**，于是 sds 指针可以直接当 `char*` 用。

## 内存布局

```
 sdshdr8:  [len:1][alloc:1][flags:1][ b u f ... ][\0]
                                    ^ sds 指针
```

`flags` 的低 3 位是类型 `SDS_TYPE_8/16/32/64`。拿到一个 sds，读 `s[-1]` 就知道头部有多大，
从而向前找到 `len/alloc`。小字符串用 8 位头部只占 3 字节开销，这就是"多种头部"设计的意义。
结构体使用 `#pragma pack(1)`（Redis 用 `__attribute__((packed))`）避免对齐填充，保证 `s[-1]` 正好是 flags。

## 关键函数

| 函数 | 说明 |
|---|---|
| `sdsnewlen` | 按长度选择头部类型并分配 |
| `sdsMakeRoomFor` | **空间预分配**：新长度 < 1MB 时翻倍，否则多给 1MB；若头部类型需要变化则重新分配搬迁 |
| `sdsIncrLen` | 先 `sdsMakeRoomFor` 再直接往 `s+len` 里 `read()`，最后修正长度——网络层读 querybuf 就用这个技巧，避免一次拷贝 |
| `sdsRemoveFreeSpace` | 惰性空间释放的反面：主动收缩 |
| `sdsrange` | 原地截取，支持负索引（GETRANGE/处理完的 querybuf 都会用到） |

## 惰性空间释放

缩短字符串时（如 `sdsrange`、`sdsclear`）只改 `len`，不还内存，下次追加时直接复用。

## 测试

`tests/test_sds.cpp`：二进制安全、预分配、头部从 8 位升级到 16 位、range、大小写、比较等。

## 与 Redis 源码对照

- `sds.h` 中的 `sdshdr5` 本项目省略（Redis 中它只用于键名且不可扩容）。
- Redis 使用 `s_malloc_usable` 获取 jemalloc 实际可用大小来进一步利用空间，本项目直接 `malloc`。
