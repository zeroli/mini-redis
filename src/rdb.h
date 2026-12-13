// rdb：快照持久化（对应 Redis rdb.c / rdb.h / rio.c）
//
// 文件格式：
//   "REDIS0011"                               魔数 + 版本号
//   FA <aux-key> <aux-val> ...                 辅助字段（redis-ver、ctime 等）
//   FE <dbid>  FB <db-size> <expires-size>     SELECTDB / RESIZEDB
//   [FC <8 字节毫秒过期时间>] <type> <key> <value>   每个键值对
//   ...
//   FF <8 字节 CRC64>                          EOF + 校验和（小端）
#pragma once
#include <cstdint>
#include <cstdio>

#include "server.h"

namespace mredis {

#define RDB_VERSION 11

/* 值类型（与 Redis 取值一致） */
#define RDB_TYPE_STRING 0
#define RDB_TYPE_LIST 1
#define RDB_TYPE_SET 2
#define RDB_TYPE_HASH 4
#define RDB_TYPE_ZSET_2 5         // score 以二进制 double 存储
#define RDB_TYPE_SET_INTSET 11    // 直接存 intset 内存块
#define RDB_TYPE_HASH_LISTPACK 16  // 直接存 listpack 内存块
#define RDB_TYPE_ZSET_LISTPACK 17
#define RDB_TYPE_SET_LISTPACK 20

/* 操作码 */
#define RDB_OPCODE_AUX 250
#define RDB_OPCODE_RESIZEDB 251
#define RDB_OPCODE_EXPIRETIME_MS 252
#define RDB_OPCODE_SELECTDB 254
#define RDB_OPCODE_EOF 255

/* 长度编码：最高两位决定格式 */
#define RDB_6BITLEN 0
#define RDB_14BITLEN 1
#define RDB_32BITLEN 0x80
#define RDB_64BITLEN 0x81
#define RDB_ENCVAL 3  // 11xxxxxx：特殊编码的字符串（整数）
#define RDB_ENC_INT8 0
#define RDB_ENC_INT16 1
#define RDB_ENC_INT32 2
#define RDB_LENERR UINT64_MAX

// rio：带校验和的 I/O 抽象（Redis 中 rio 可以是文件、内存缓冲或 socket，这里只实现文件）
struct rio {
    FILE* fp = nullptr;
    uint64_t cksum = 0;
    size_t processed_bytes = 0;
};

size_t rioWrite(rio* r, const void* buf, size_t len);
size_t rioRead(rio* r, void* buf, size_t len);

int rdbSaveLen(rio* r, uint64_t len);
uint64_t rdbLoadLen(rio* r, int* isencoded);
int rdbSaveRawString(rio* r, const unsigned char* s, size_t len);
sds rdbGenericLoadStringObject(rio* r);  // 失败返回 nullptr
int rdbSaveObjectType(rio* r, robj* o);
int rdbSaveObject(rio* r, robj* o);
robj* rdbLoadObject(int type, rio* r);

int rdbSaveRio(rio* r);
int rdbLoadRio(rio* r);
int rdbSave(const char* filename);
int rdbLoad(const char* filename);
std::string rdbFullPath();

void saveCommand(client* c);
void bgsaveCommand(client* c);
void lastsaveCommand(client* c);
void debugCommand(client* c);

}  // namespace mredis
