// crc64 实现：Redis 使用 "Jones" 多项式 0xad93d23594c935a9（反射输入/输出，初值 0）。
// Redis 用查表 + 一次处理 8 字节的优化版本；这里用 256 项查表的经典实现，结果完全一致。
#include "crc64.h"

namespace mredis {

static const uint64_t POLY_REFLECTED = 0x95ac9329ac4bc9b5ULL;  // 0xad93d23594c935a9 按位反转

static uint64_t table[256];
static bool table_ready = false;

static void initTable() {
    for (int i = 0; i < 256; i++) {
        uint64_t crc = (uint64_t)i;
        for (int j = 0; j < 8; j++) crc = (crc & 1) ? (crc >> 1) ^ POLY_REFLECTED : crc >> 1;
        table[i] = crc;
    }
    table_ready = true;
}

uint64_t crc64(uint64_t crc, const unsigned char* s, size_t l) {
    if (!table_ready) initTable();
    for (size_t i = 0; i < l; i++) crc = table[(crc ^ s[i]) & 0xff] ^ (crc >> 8);
    return crc;
}

}  // namespace mredis
