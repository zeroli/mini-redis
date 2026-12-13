// crc64：RDB 文件尾部的校验和（对应 Redis crc64.c，Jones 多项式，反射形式）。
#pragma once
#include <cstddef>
#include <cstdint>

namespace mredis {

uint64_t crc64(uint64_t crc, const unsigned char* s, size_t l);

}  // namespace mredis
