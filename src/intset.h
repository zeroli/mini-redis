// intset：有序、无重复的整数数组，用于元素全是整数且数量较少的 Set（SADD 1 2 3）。
// 内存布局：[encoding:4][length:4][contents...]，contents 按 encoding（2/4/8 字节）紧凑排列，小端存储。
// 插入一个超出当前编码范围的整数时触发"升级"：整块数组改用更宽的编码（永不降级）。
#pragma once
#include <cstddef>
#include <cstdint>

namespace mredis {

#define INTSET_ENC_INT16 (sizeof(int16_t))
#define INTSET_ENC_INT32 (sizeof(int32_t))
#define INTSET_ENC_INT64 (sizeof(int64_t))

struct intset {
    uint32_t encoding;
    uint32_t length;
    int8_t contents[];
};

intset* intsetNew();
intset* intsetAdd(intset* is, int64_t value, uint8_t* success);
intset* intsetRemove(intset* is, int64_t value, int* success);
uint8_t intsetFind(intset* is, int64_t value);
int64_t intsetRandom(intset* is);
uint8_t intsetGet(intset* is, uint32_t pos, int64_t* value);
uint32_t intsetLen(const intset* is);
size_t intsetBlobLen(intset* is);
int64_t intsetMax(intset* is);
int64_t intsetMin(intset* is);
void intsetFree(intset* is);

}  // namespace mredis
