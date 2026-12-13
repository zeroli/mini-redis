#include <cstring>

#include "resp.h"
#include "test.h"

using namespace mredis;

static std::string argStr(robj* o) { return std::string((char*)o->ptr, sdslen((sds)o->ptr)); }

TEST(resp, multibulk_complete) {
    RespParser p;
    sds qb = sdsnew("*3\r\n$3\r\nSET\r\n$1\r\nk\r\n$5\r\nv\r\nx!\r\n");  // 值中含 \r\n，二进制安全
    size_t pos = 0;
    EXPECT_EQ(respParseCommand(&p, qb, &pos), RESP_PARSE_OK);
    EXPECT_EQ(p.argv.size(), 3u);
    EXPECT_EQ(argStr(p.argv[0]), "SET");
    EXPECT_EQ(argStr(p.argv[2]), "v\r\nx!");
    EXPECT_EQ(pos, sdslen(qb));
    p.reset();
    sdsfree(qb);
}

TEST(resp, multibulk_byte_by_byte) {
    // 模拟 TCP 每次只到达一个字节：解析器必须能在任意位置暂停与恢复
    const char* cmd = "*2\r\n$4\r\nECHO\r\n$11\r\nhello world\r\n";
    RespParser p;
    sds qb = sdsempty();
    size_t pos = 0;
    RespParseResult r = RESP_PARSE_INCOMPLETE;
    for (size_t i = 0; i < std::strlen(cmd); i++) {
        qb = sdscatlen(qb, cmd + i, 1);
        r = respParseCommand(&p, qb, &pos);
        if (i + 1 < std::strlen(cmd)) EXPECT_EQ(r, RESP_PARSE_INCOMPLETE);
    }
    EXPECT_EQ(r, RESP_PARSE_OK);
    EXPECT_EQ(argStr(p.argv[1]), "hello world");
    sdsfree(qb);
}

TEST(resp, pipeline_and_inline) {
    RespParser p;
    sds qb = sdsnew("PING\r\nset \"a b\" 'c'\n*1\r\n$4\r\nPING\r\n");
    size_t pos = 0;
    EXPECT_EQ(respParseCommand(&p, qb, &pos), RESP_PARSE_OK);
    EXPECT_EQ(p.argv.size(), 1u);
    p.reset();
    EXPECT_EQ(respParseCommand(&p, qb, &pos), RESP_PARSE_OK);
    EXPECT_EQ(p.argv.size(), 3u);
    EXPECT_EQ(argStr(p.argv[1]), "a b");
    EXPECT_EQ(argStr(p.argv[2]), "c");
    p.reset();
    EXPECT_EQ(respParseCommand(&p, qb, &pos), RESP_PARSE_OK);
    EXPECT_EQ(argStr(p.argv[0]), "PING");
    p.reset();
    EXPECT_EQ(respParseCommand(&p, qb, &pos), RESP_PARSE_INCOMPLETE);
    sdsfree(qb);
}

TEST(resp, protocol_errors) {
    RespParser p;
    size_t pos = 0;
    sds qb = sdsnew("*1\r\n+PING\r\n");
    EXPECT_EQ(respParseCommand(&p, qb, &pos), RESP_PARSE_ERR);
    EXPECT_TRUE(p.err.find("expected '$'") != std::string::npos);
    p.reset();
    sdsfree(qb);
    pos = 0;
    qb = sdsnew("*abc\r\n");
    EXPECT_EQ(respParseCommand(&p, qb, &pos), RESP_PARSE_ERR);
    p.reset();
    sdsfree(qb);
    pos = 0;
    qb = sdsnew("set \"unterminated\r\n");
    EXPECT_EQ(respParseCommand(&p, qb, &pos), RESP_PARSE_ERR);
    sdsfree(qb);
}

TEST(resp, encode_and_decode) {
    sds s = sdsempty();
    s = respAddArrayLen(s, 5);
    s = respAddSimpleString(s, "OK");
    s = respAddError(s, "unknown command");
    s = respAddInteger(s, -5);
    s = respAddBulk(s, "hi", 2);
    s = respAddNullBulk(s);
    EXPECT_EQ(std::string(s), "*5\r\n+OK\r\n-ERR unknown command\r\n:-5\r\n$2\r\nhi\r\n$-1\r\n");
    RespValue v;
    EXPECT_EQ(respDecodeReply(s, sdslen(s), v), (long)sdslen(s));
    EXPECT_EQ(v.elems.size(), 5u);
    EXPECT_EQ(v.elems[1].str, "ERR unknown command");
    EXPECT_EQ(v.elems[2].integer, -5);
    EXPECT_TRUE(v.elems[4].isNull);
    EXPECT_EQ(respDecodeReply(s, sdslen(s) - 1, v), 0);  // 不完整
    sds e = respAddError(sdsempty(), "WRONGTYPE Operation against a key");
    EXPECT_EQ(std::string(e), "-WRONGTYPE Operation against a key\r\n");
    sdsfree(s);
    sdsfree(e);
}
