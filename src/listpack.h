// listpack：Redis 7 中替代 ziplist 的紧凑序列化列表。小 Hash/List/ZSet/Set 都用它。
//
// 整体布局：
//   [total_bytes:4][num_elements:2][entry]...[entry][0xFF]
// 每个 entry：
//   [encoding+data][backlen]
//   backlen 记录 "encoding+data" 的长度，以变长 7bit 编码，从右往左读，因此可以反向遍历。
//
// 与 ziplist 的最大区别：ziplist 每个 entry 记录"前一个 entry 的长度"，
// 前一个 entry 变大可能导致后续所有 entry 的 prevlen 字段变宽——"连锁更新"。
// listpack 只记录自身长度，彻底消除了连锁更新。
#pragma once
#include <cstddef>
#include <cstdint>

namespace mredis {

#define LP_HDR_SIZE 6
#define LP_EOF 0xFF
#define LP_BEFORE 0
#define LP_AFTER 1
#define LP_REPLACE 2
#define LP_INTBUF_SIZE 21

unsigned char* lpNew(size_t capacity);
void lpFree(unsigned char* lp);

unsigned char* lpAppend(unsigned char* lp, const unsigned char* s, uint32_t slen);
unsigned char* lpAppendInteger(unsigned char* lp, long long lval);
unsigned char* lpPrepend(unsigned char* lp, const unsigned char* s, uint32_t slen);
// 在 p 前/后插入，或替换 p。newp 返回新元素位置（realloc 后旧指针失效）。
unsigned char* lpInsertString(unsigned char* lp, const unsigned char* s, uint32_t slen, unsigned char* p,
                              int where, unsigned char** newp);
unsigned char* lpReplace(unsigned char* lp, unsigned char** p, const unsigned char* s, uint32_t slen);
unsigned char* lpDelete(unsigned char* lp, unsigned char* p, unsigned char** newp);
unsigned char* lpDeleteRange(unsigned char* lp, long index, unsigned long num);

unsigned char* lpFirst(unsigned char* lp);
unsigned char* lpLast(unsigned char* lp);
unsigned char* lpNext(unsigned char* lp, unsigned char* p);
unsigned char* lpPrev(unsigned char* lp, unsigned char* p);
unsigned char* lpSeek(unsigned char* lp, long index);  // 支持负索引

// 读取元素：若是字符串返回指针并设置 *slen；若是整数返回 nullptr 并设置 *lval
unsigned char* lpGetValue(unsigned char* p, unsigned int* slen, long long* lval);
// 读取为字符串：整数会被格式化进 intbuf
unsigned char* lpGet(unsigned char* p, int64_t* count, unsigned char* intbuf);

unsigned long lpLength(unsigned char* lp);
size_t lpBytes(unsigned char* lp);
int lpCompare(unsigned char* p, const unsigned char* s, uint32_t slen);
// 从 p 开始查找等于 s 的元素，每比较一次跳过 skip 个元素（Hash 中 skip=1 跳过 value）
unsigned char* lpFind(unsigned char* lp, unsigned char* p, const unsigned char* s, uint32_t slen,
                      unsigned int skip);

}  // namespace mredis
