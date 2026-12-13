// SDS (Simple Dynamic String)：Redis 的二进制安全动态字符串。
//
// 内存布局（与 Redis 一致）：
//   +--------+-------+-------+---------------------+----+
//   |  len   | alloc | flags |  buf (用户数据)      | \0 |
//   +--------+-------+-------+---------------------+----+
//                             ^
//                             sds 指针指向这里
// sds 本身就是 char*，因此可以直接传给 printf 等 C 函数；
// 通过 s[-1] 读取 flags 得知头部类型，再回退找到 len/alloc。
// 头部按字符串长度选择 8/16/32/64 位，以节省小字符串的内存。
#pragma once
#include <cstddef>
#include <cstdint>

namespace mredis {

using sds = char*;

#define SDS_TYPE_8 1
#define SDS_TYPE_16 2
#define SDS_TYPE_32 3
#define SDS_TYPE_64 4
#define SDS_TYPE_MASK 7

#pragma pack(push, 1)
struct sdshdr8 { uint8_t len; uint8_t alloc; unsigned char flags; char buf[]; };
struct sdshdr16 { uint16_t len; uint16_t alloc; unsigned char flags; char buf[]; };
struct sdshdr32 { uint32_t len; uint32_t alloc; unsigned char flags; char buf[]; };
struct sdshdr64 { uint64_t len; uint64_t alloc; unsigned char flags; char buf[]; };
#pragma pack(pop)

// 预分配策略：小于 1MB 时翻倍，否则每次多给 1MB（与 Redis 相同）
constexpr size_t SDS_MAX_PREALLOC = 1024 * 1024;

sds sdsnewlen(const void* init, size_t len);
sds sdsnew(const char* init);
sds sdsempty();
sds sdsdup(const sds s);
void sdsfree(sds s);

size_t sdslen(const sds s);
size_t sdsavail(const sds s);
size_t sdsalloc(const sds s);
void sdssetlen(sds s, size_t newlen);
size_t sdsAllocSize(const sds s);  // 包含头部的总内存

sds sdsMakeRoomFor(sds s, size_t addlen);  // 保证至少还能追加 addlen 字节
void sdsIncrLen(sds s, ptrdiff_t incr);    // 直接写 buf 后修正长度（用于 read() 进 querybuf）
sds sdsRemoveFreeSpace(sds s);

sds sdscatlen(sds s, const void* t, size_t len);
sds sdscat(sds s, const char* t);
sds sdscatsds(sds s, const sds t);
sds sdscpylen(sds s, const char* t, size_t len);
sds sdscatprintf(sds s, const char* fmt, ...);
sds sdsfromlonglong(long long value);

void sdsrange(sds s, ptrdiff_t start, ptrdiff_t end);  // 原地截取 [start,end]，支持负索引
void sdsclear(sds s);
void sdstoupper(sds s);
void sdstolower(sds s);
int sdscmp(const sds a, const sds b);

}  // namespace mredis
