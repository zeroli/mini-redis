#include "resp.h"

#include <cctype>
#include <cstdio>
#include <cstring>

#include "util.h"

namespace mredis {

void RespParser::reset() {
    for (robj* o : argv) decrRefCount(o);
    argv.clear();
    reqtype = 0;
    multibulklen = 0;
    bulklen = -1;
    err.clear();
}

static int hexDigitToInt(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    c = (char)std::tolower((unsigned char)c);
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
}

bool splitArgs(const char* line, std::vector<std::string>& out) {
    const char* p = line;
    out.clear();
    while (true) {
        while (*p && std::isspace((unsigned char)*p)) p++;
        if (!*p) return true;
        bool inq = false, insq = false, done = false;
        std::string cur;
        while (!done) {
            if (inq) {
                if (*p == '\\' && *(p + 1) == 'x' && hexDigitToInt(p[2]) >= 0 && hexDigitToInt(p[3]) >= 0) {
                    cur.push_back((char)(hexDigitToInt(p[2]) * 16 + hexDigitToInt(p[3])));
                    p += 3;
                } else if (*p == '\\' && *(p + 1)) {
                    p++;
                    switch (*p) {
                        case 'n': cur.push_back('\n'); break;
                        case 'r': cur.push_back('\r'); break;
                        case 't': cur.push_back('\t'); break;
                        case 'b': cur.push_back('\b'); break;
                        case 'a': cur.push_back('\a'); break;
                        default: cur.push_back(*p); break;
                    }
                } else if (*p == '"') {
                    // 闭合引号后必须是空白或结尾
                    if (*(p + 1) && !std::isspace((unsigned char)*(p + 1))) return false;
                    done = true;
                } else if (!*p) {
                    return false;  // 引号未闭合
                } else {
                    cur.push_back(*p);
                }
            } else if (insq) {
                if (*p == '\\' && *(p + 1) == '\'') {
                    p++;
                    cur.push_back('\'');
                } else if (*p == '\'') {
                    if (*(p + 1) && !std::isspace((unsigned char)*(p + 1))) return false;
                    done = true;
                } else if (!*p) {
                    return false;
                } else {
                    cur.push_back(*p);
                }
            } else {
                switch (*p) {
                    case ' ': case '\n': case '\r': case '\t': case '\0': done = true; break;
                    case '"': inq = true; break;
                    case '\'': insq = true; break;
                    default: cur.push_back(*p); break;
                }
            }
            if (*p) p++;
        }
        out.push_back(std::move(cur));
    }
}

// inline 协议：读一整行，按空白分割
static RespParseResult parseInline(RespParser* p, sds qb, size_t* pos) {
    char* start = qb + *pos;
    size_t avail = sdslen(qb) - *pos;
    char* newline = (char*)std::memchr(start, '\n', avail);
    if (!newline) {
        if (avail > PROTO_INLINE_MAX_SIZE) {
            p->err = "Protocol error: too big inline request";
            return RESP_PARSE_ERR;
        }
        return RESP_PARSE_INCOMPLETE;
    }
    size_t linelen = newline - start;
    if (linelen && start[linelen - 1] == '\r') linelen--;
    std::string line(start, linelen);
    std::vector<std::string> args;
    if (!splitArgs(line.c_str(), args)) {
        p->err = "Protocol error: unbalanced quotes in request";
        return RESP_PARSE_ERR;
    }
    *pos += (newline - start) + 1;
    for (auto& a : args) p->argv.push_back(createStringObject(a.data(), a.size()));
    return RESP_PARSE_OK;  // 空行时 argv 为空，调用者忽略即可
}

// 读取一行 "<prefix><number>\r\n"，成功返回 1，不完整返回 0，格式错误返回 -1
static int readLengthLine(sds qb, size_t* pos, char prefix, long long* out, size_t maxline) {
    char* start = qb + *pos;
    size_t avail = sdslen(qb) - *pos;
    char* nl = (char*)std::memchr(start, '\r', avail);
    if (!nl) return avail > maxline ? -1 : 0;
    if ((size_t)(nl - start) + 1 >= avail) return 0;  // 还没收到 '\n'
    if (start[0] != prefix) return -2;
    if (!string2ll(start + 1, nl - (start + 1), out)) return -1;
    *pos += (nl - start) + 2;
    return 1;
}

static RespParseResult parseMultibulk(RespParser* p, sds qb, size_t* pos) {
    if (p->multibulklen == 0) {
        long long ll;
        int r = readLengthLine(qb, pos, '*', &ll, PROTO_INLINE_MAX_SIZE);
        if (r == 0) return RESP_PARSE_INCOMPLETE;
        if (r < 0 || ll > PROTO_MAX_MULTIBULK_LEN) {
            p->err = "Protocol error: invalid multibulk length";
            return RESP_PARSE_ERR;
        }
        if (ll <= 0) return RESP_PARSE_OK;  // "*0\r\n" 或 "*-1\r\n"：空命令
        p->multibulklen = (long)ll;
        p->argv.reserve(ll);
    }
    while (p->multibulklen) {
        if (p->bulklen == -1) {
            long long ll;
            int r = readLengthLine(qb, pos, '$', &ll, PROTO_INLINE_MAX_SIZE);
            if (r == 0) return RESP_PARSE_INCOMPLETE;
            if (r == -2) {
                p->err = std::string("Protocol error: expected '$', got '") + qb[*pos] + "'";
                return RESP_PARSE_ERR;
            }
            if (r < 0 || ll < 0 || ll > PROTO_MAX_BULK_LEN) {
                p->err = "Protocol error: invalid bulk length";
                return RESP_PARSE_ERR;
            }
            p->bulklen = ll;
        }
        if (sdslen(qb) - *pos < (size_t)p->bulklen + 2) return RESP_PARSE_INCOMPLETE;
        // Redis 对大参数（>=32KB）有一个优化：直接把 querybuf 本身变成 argv 的 sds 避免拷贝，此处省略
        p->argv.push_back(createStringObject(qb + *pos, (size_t)p->bulklen));
        *pos += (size_t)p->bulklen + 2;
        p->bulklen = -1;
        p->multibulklen--;
    }
    return RESP_PARSE_OK;
}

RespParseResult respParseCommand(RespParser* p, sds querybuf, size_t* qb_pos) {
    if (*qb_pos >= sdslen(querybuf)) return RESP_PARSE_INCOMPLETE;
    if (!p->reqtype) p->reqtype = querybuf[*qb_pos] == '*' ? PROTO_REQ_MULTIBULK : PROTO_REQ_INLINE;
    RespParseResult r = p->reqtype == PROTO_REQ_MULTIBULK ? parseMultibulk(p, querybuf, qb_pos)
                                                          : parseInline(p, querybuf, qb_pos);
    if (r == RESP_PARSE_OK) p->reqtype = 0;
    return r;
}

/* ------------------------- 回复编码 ------------------------- */

sds respAddSimpleString(sds s, const char* str) {
    s = sdscatlen(s, "+", 1);
    s = sdscat(s, str);
    return sdscatlen(s, "\r\n", 2);
}

sds respAddError(sds s, const char* err) {
    s = sdscatlen(s, "-", 1);
    // 错误码约定为全大写单词（ERR / WRONGTYPE / NOSCRIPT…）
    const char* sp = std::strchr(err, ' ');
    bool hasCode = sp && sp != err;
    for (const char* c = err; hasCode && c < sp; c++)
        if (!std::isupper((unsigned char)*c)) hasCode = false;
    if (!hasCode) s = sdscat(s, "ERR ");
    // 错误信息中不能有换行，替换为空格
    size_t start = sdslen(s);
    s = sdscat(s, err);
    for (size_t i = start; i < sdslen(s); i++)
        if (s[i] == '\r' || s[i] == '\n') s[i] = ' ';
    return sdscatlen(s, "\r\n", 2);
}

sds respAddInteger(sds s, long long v) { return sdscatprintf(s, ":%lld\r\n", v); }

sds respAddBulk(sds s, const char* p, size_t len) {
    s = sdscatprintf(s, "$%zu\r\n", len);
    s = sdscatlen(s, p, len);
    return sdscatlen(s, "\r\n", 2);
}

sds respAddBulkObject(sds s, robj* o) {
    char buf[32];
    size_t len;
    const char* p = objectGetStringView(o, buf, sizeof(buf), &len);
    return respAddBulk(s, p, len);
}

sds respAddNullBulk(sds s) { return sdscatlen(s, "$-1\r\n", 5); }
sds respAddArrayLen(sds s, long len) { return sdscatprintf(s, "*%ld\r\n", len); }
sds respAddNullArray(sds s) { return sdscatlen(s, "*-1\r\n", 5); }

sds respAddDouble(sds s, double d) {
    char buf[128];
    int len = d2string(buf, sizeof(buf), d);
    return respAddBulk(s, buf, len);
}

/* ------------------------- 回复解码 ------------------------- */

long respDecodeReply(const char* buf, size_t len, RespValue& out) {
    if (len == 0) return 0;
    const char* nl = (const char*)std::memchr(buf, '\r', len);
    if (!nl || (size_t)(nl - buf) + 2 > len) return 0;
    long line = (long)(nl - buf) + 2;
    out = RespValue();
    out.type = buf[0];
    std::string body(buf + 1, nl - buf - 1);
    switch (buf[0]) {
        case '+':
        case '-': out.str = body; return line;
        case ':':
            if (!string2ll(body.data(), body.size(), &out.integer)) return -1;
            return line;
        case '$': {
            long long n;
            if (!string2ll(body.data(), body.size(), &n)) return -1;
            if (n < 0) {
                out.isNull = true;
                return line;
            }
            if ((size_t)line + n + 2 > len) return 0;
            out.str.assign(buf + line, (size_t)n);
            return line + (long)n + 2;
        }
        case '*': {
            long long n;
            if (!string2ll(body.data(), body.size(), &n)) return -1;
            if (n < 0) {
                out.isNull = true;
                return line;
            }
            long consumed = line;
            for (long long i = 0; i < n; i++) {
                RespValue e;
                long r = respDecodeReply(buf + consumed, len - consumed, e);
                if (r <= 0) return r;
                consumed += r;
                out.elems.push_back(std::move(e));
            }
            return consumed;
        }
    }
    return -1;
}

}  // namespace mredis
