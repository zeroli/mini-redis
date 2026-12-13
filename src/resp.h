// RESP（REdis Serialization Protocol）协议的解析与编码。
// Redis 中这部分代码散落在 networking.c：processInlineBuffer / processMultibulkBuffer / addReply*。
// 这里把它抽成独立模块，使其不依赖网络即可单元测试。
//
// 请求（客户端 → 服务器）有两种形式：
//   multibulk：*3\r\n$3\r\nSET\r\n$1\r\nk\r\n$1\r\nv\r\n   （redis-cli 与所有客户端库使用）
//   inline   ：SET k v\r\n                                 （telnet 手敲时使用）
// 回复（服务器 → 客户端，RESP2）：
//   +OK\r\n   -ERR msg\r\n   :123\r\n   $3\r\nfoo\r\n   $-1\r\n   *2\r\n...   *-1\r\n
#pragma once
#include <string>
#include <vector>

#include "object.h"
#include "sds.h"

namespace mredis {

#define PROTO_REQ_INLINE 1
#define PROTO_REQ_MULTIBULK 2
#define PROTO_INLINE_MAX_SIZE (1024 * 64)
#define PROTO_MBULK_BIG_ARG (1024 * 32)
#define PROTO_MAX_BULK_LEN (512ll * 1024 * 1024)
#define PROTO_MAX_MULTIBULK_LEN (1024 * 1024)

enum RespParseResult { RESP_PARSE_OK = 0, RESP_PARSE_INCOMPLETE = 1, RESP_PARSE_ERR = 2 };

// 解析状态需要跨多次 read() 保存：一个命令可能分多个 TCP 包到达
struct RespParser {
    int reqtype = 0;
    long multibulklen = 0;  // 还剩多少个参数没读
    long long bulklen = -1;  // 当前参数的长度，-1 表示还没读到 $len 行
    std::vector<robj*> argv;
    std::string err;

    void reset();  // 释放 argv 并回到初始状态
    ~RespParser() { reset(); }
};

// 从 querybuf[*qb_pos] 开始解析一条命令。
// 返回 OK 时 p->argv 中是完整命令（调用者拿走后需 reset）；qb_pos 前移到已消费位置。
RespParseResult respParseCommand(RespParser* p, sds querybuf, size_t* qb_pos);

// 按 shell 规则分割参数，支持 "..." 与 '...' 以及 \n \xHH 等转义（对应 sdssplitargs）
bool splitArgs(const char* line, std::vector<std::string>& out);

/* ------------------------- 回复编码 ------------------------- */
sds respAddSimpleString(sds s, const char* str);
sds respAddError(sds s, const char* err);  // 自动补 "-"，若 err 不以错误码开头则补 "ERR "
sds respAddInteger(sds s, long long v);
sds respAddBulk(sds s, const char* p, size_t len);
sds respAddBulkObject(sds s, robj* o);
sds respAddNullBulk(sds s);
sds respAddArrayLen(sds s, long len);
sds respAddNullArray(sds s);
sds respAddDouble(sds s, double d);  // RESP2 中以 bulk string 形式返回

/* ------------------------- 回复解码（测试与工具使用） ------------------------- */
struct RespValue {
    char type = 0;  // '+', '-', ':', '$', '*'
    bool isNull = false;
    std::string str;
    long long integer = 0;
    std::vector<RespValue> elems;
};
// 返回消费的字节数；0 表示数据不完整；-1 表示协议错误
long respDecodeReply(const char* buf, size_t len, RespValue& out);

}  // namespace mredis
