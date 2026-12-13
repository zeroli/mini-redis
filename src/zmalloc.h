// zmalloc.h —— 带内存统计的分配器封装（对应 Redis 的 zmalloc.c）
//
// Redis 的 maxmemory 依赖“我现在用了多少内存”这个数字：所有分配都必须经过 zmalloc 家族，
// 每次分配/释放时把块大小累加到全局计数 used_memory 上。
// 块大小怎么知道？两种方案：
//   1. 分配器能查询块大小（jemalloc 的 je_malloc_usable_size、glibc 的 malloc_usable_size、
//      Windows CRT 的 _msize）→ 直接查询，统计的是真实占用（含分配器的对齐填充）。Redis 默认走这条路。
//   2. 查询不到 → 在块前面多分配一个 size_t 前缀记录大小（PREFIX_SIZE）。
// 本项目用方案 1。
#pragma once
#include <cstddef>

namespace mredis {

void* zmalloc(size_t size);
void* zcalloc(size_t count, size_t size);
void* zrealloc(void* ptr, size_t size);
void zfree(void* ptr);
size_t zmalloc_size(void* ptr);    // 该块实际占用的字节数
size_t zmalloc_used_memory();      // 当前通过 zmalloc 分配且尚未释放的总字节数

}  // namespace mredis
