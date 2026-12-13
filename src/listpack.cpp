#include "listpack.h"

#include <cassert>
#include <cstdlib>
#include <cstring>

#include "util.h"

namespace mredis {

/* ------------------------- 编码类型常量（与 Redis 一致）------------------------- */
#define LP_ENCODING_7BIT_UINT 0
#define LP_ENCODING_7BIT_UINT_MASK 0x80
#define LP_ENCODING_6BIT_STR 0x80
#define LP_ENCODING_6BIT_STR_MASK 0xC0
#define LP_ENCODING_13BIT_INT 0xC0
#define LP_ENCODING_13BIT_INT_MASK 0xE0
#define LP_ENCODING_12BIT_STR 0xE0
#define LP_ENCODING_12BIT_STR_MASK 0xF0
#define LP_ENCODING_16BIT_INT 0xF1
#define LP_ENCODING_24BIT_INT 0xF2
#define LP_ENCODING_32BIT_INT 0xF3
#define LP_ENCODING_64BIT_INT 0xF4
#define LP_ENCODING_32BIT_STR 0xF0

#define LP_NUMELE_UNKNOWN 65535

static uint32_t lpGetTotalBytes(const unsigned char* lp) {
    return (uint32_t)lp[0] | (uint32_t)lp[1] << 8 | (uint32_t)lp[2] << 16 | (uint32_t)lp[3] << 24;
}
static void lpSetTotalBytes(unsigned char* lp, uint32_t v) {
    lp[0] = v & 0xff;
    lp[1] = (v >> 8) & 0xff;
    lp[2] = (v >> 16) & 0xff;
    lp[3] = (v >> 24) & 0xff;
}
static uint32_t lpGetNumElements(const unsigned char* lp) { return (uint32_t)lp[4] | (uint32_t)lp[5] << 8; }
static void lpSetNumElements(unsigned char* lp, uint32_t v) {
    lp[4] = v & 0xff;
    lp[5] = (v >> 8) & 0xff;
}

unsigned char* lpNew(size_t capacity) {
    unsigned char* lp = (unsigned char*)std::malloc(capacity > LP_HDR_SIZE + 1 ? capacity : LP_HDR_SIZE + 1);
    lpSetTotalBytes(lp, LP_HDR_SIZE + 1);
    lpSetNumElements(lp, 0);
    lp[LP_HDR_SIZE] = LP_EOF;
    return lp;
}

void lpFree(unsigned char* lp) { std::free(lp); }
size_t lpBytes(unsigned char* lp) { return lpGetTotalBytes(lp); }

/* ------------------------- backlen 编码 ------------------------- */

// 返回编码 l 需要的字节数；buf 非空时写入。最右字节含最低 7 位，高位 1 表示左边还有字节。
static unsigned long lpEncodeBacklen(unsigned char* buf, uint64_t l) {
    if (l <= 127) {
        if (buf) buf[0] = (unsigned char)l;
        return 1;
    } else if (l < 16383) {
        if (buf) {
            buf[0] = (unsigned char)(l >> 7);
            buf[1] = (unsigned char)((l & 127) | 128);
        }
        return 2;
    } else if (l < 2097151) {
        if (buf) {
            buf[0] = (unsigned char)(l >> 14);
            buf[1] = (unsigned char)(((l >> 7) & 127) | 128);
            buf[2] = (unsigned char)((l & 127) | 128);
        }
        return 3;
    } else if (l < 268435455) {
        if (buf) {
            buf[0] = (unsigned char)(l >> 21);
            buf[1] = (unsigned char)(((l >> 14) & 127) | 128);
            buf[2] = (unsigned char)(((l >> 7) & 127) | 128);
            buf[3] = (unsigned char)((l & 127) | 128);
        }
        return 4;
    }
    if (buf) {
        buf[0] = (unsigned char)(l >> 28);
        buf[1] = (unsigned char)(((l >> 21) & 127) | 128);
        buf[2] = (unsigned char)(((l >> 14) & 127) | 128);
        buf[3] = (unsigned char)(((l >> 7) & 127) | 128);
        buf[4] = (unsigned char)((l & 127) | 128);
    }
    return 5;
}

// p 指向 backlen 的最后一个字节，向左解码
static uint64_t lpDecodeBacklen(const unsigned char* p) {
    uint64_t val = 0, shift = 0;
    while (true) {
        val |= (uint64_t)(p[0] & 127) << shift;
        if (!(p[0] & 128)) break;
        shift += 7;
        p--;
    }
    return val;
}

/* ------------------------- entry 编码 ------------------------- */

// 把整数编码到 buf，返回 encoding+data 的长度
static uint32_t lpEncodeInt(unsigned char* buf, long long v) {
    if (v >= 0 && v <= 127) {
        buf[0] = (unsigned char)v;
        return 1;
    } else if (v >= -4096 && v <= 4095) {
        uint64_t uv = v < 0 ? ((uint64_t)1 << 13) + v : (uint64_t)v;  // 13 位补码
        buf[0] = (unsigned char)((uv >> 8) | LP_ENCODING_13BIT_INT);
        buf[1] = (unsigned char)(uv & 0xff);
        return 2;
    }
    int bytes;
    unsigned char enc;
    if (v >= -32768 && v <= 32767) {
        bytes = 2;
        enc = LP_ENCODING_16BIT_INT;
    } else if (v >= -8388608 && v <= 8388607) {
        bytes = 3;
        enc = LP_ENCODING_24BIT_INT;
    } else if (v >= -2147483648LL && v <= 2147483647LL) {
        bytes = 4;
        enc = LP_ENCODING_32BIT_INT;
    } else {
        bytes = 8;
        enc = LP_ENCODING_64BIT_INT;
    }
    uint64_t uv = (uint64_t)v;
    buf[0] = enc;
    for (int i = 0; i < bytes; i++) buf[1 + i] = (unsigned char)((uv >> (8 * i)) & 0xff);
    return 1 + bytes;
}

static uint32_t lpEncodeStrHeader(unsigned char* buf, uint32_t len) {
    if (len < 64) {
        buf[0] = (unsigned char)(len | LP_ENCODING_6BIT_STR);
        return 1;
    } else if (len < 4096) {
        buf[0] = (unsigned char)((len >> 8) | LP_ENCODING_12BIT_STR);
        buf[1] = (unsigned char)(len & 0xff);
        return 2;
    }
    buf[0] = LP_ENCODING_32BIT_STR;
    for (int i = 0; i < 4; i++) buf[1 + i] = (unsigned char)((len >> (8 * i)) & 0xff);
    return 5;
}

// 当前 entry 的 encoding+data 长度
static uint32_t lpCurrentEncodedSize(const unsigned char* p) {
    unsigned char b = p[0];
    if ((b & LP_ENCODING_7BIT_UINT_MASK) == LP_ENCODING_7BIT_UINT) return 1;
    if ((b & LP_ENCODING_6BIT_STR_MASK) == LP_ENCODING_6BIT_STR) return 1 + (b & 0x3f);
    if ((b & LP_ENCODING_13BIT_INT_MASK) == LP_ENCODING_13BIT_INT) return 2;
    if ((b & LP_ENCODING_12BIT_STR_MASK) == LP_ENCODING_12BIT_STR) return 2 + (((b & 0xf) << 8) | p[1]);
    switch (b) {
        case LP_ENCODING_16BIT_INT: return 3;
        case LP_ENCODING_24BIT_INT: return 4;
        case LP_ENCODING_32BIT_INT: return 5;
        case LP_ENCODING_64BIT_INT: return 9;
        case LP_ENCODING_32BIT_STR:
            return 5 + ((uint32_t)p[1] | (uint32_t)p[2] << 8 | (uint32_t)p[3] << 16 | (uint32_t)p[4] << 24);
        case LP_EOF: return 1;
    }
    assert(0 && "bad listpack encoding");
    return 0;
}

// entry 总长度（含 backlen）
static uint32_t lpEntrySize(const unsigned char* p) {
    uint32_t l = lpCurrentEncodedSize(p);
    return l + (uint32_t)lpEncodeBacklen(nullptr, l);
}

/* ------------------------- 遍历 ------------------------- */

static unsigned char* lpSkip(unsigned char* p) { return p + lpEntrySize(p); }

unsigned char* lpFirst(unsigned char* lp) {
    unsigned char* p = lp + LP_HDR_SIZE;
    return p[0] == LP_EOF ? nullptr : p;
}

unsigned char* lpNext(unsigned char* lp, unsigned char* p) {
    p = lpSkip(p);
    return p[0] == LP_EOF ? nullptr : p;
}

unsigned char* lpPrev(unsigned char* lp, unsigned char* p) {
    if (p - lp == LP_HDR_SIZE) return nullptr;
    p--;  // 前一个 entry 的 backlen 最后一个字节
    uint64_t prevlen = lpDecodeBacklen(p);
    prevlen += lpEncodeBacklen(nullptr, prevlen);
    return p - prevlen + 1;
}

unsigned char* lpLast(unsigned char* lp) {
    unsigned char* p = lp + lpGetTotalBytes(lp) - 1;  // EOF
    return lpPrev(lp, p);
}

unsigned long lpLength(unsigned char* lp) {
    uint32_t n = lpGetNumElements(lp);
    if (n != LP_NUMELE_UNKNOWN) return n;
    // 元素数超过 65534 时头部不再记录，需要遍历计数
    unsigned long count = 0;
    for (unsigned char* p = lpFirst(lp); p; p = lpNext(lp, p)) count++;
    if (count < LP_NUMELE_UNKNOWN) lpSetNumElements(lp, (uint32_t)count);
    return count;
}

unsigned char* lpSeek(unsigned char* lp, long index) {
    long n = (long)lpLength(lp);
    if (index < 0) index = n + index;
    if (index < 0 || index >= n) return nullptr;
    unsigned char* p;
    // 从更近的一端开始走
    if (index < n / 2) {
        p = lpFirst(lp);
        while (index--) p = lpNext(lp, p);
    } else {
        p = lpLast(lp);
        index = n - 1 - index;
        while (index--) p = lpPrev(lp, p);
    }
    return p;
}

/* ------------------------- 读取 ------------------------- */

unsigned char* lpGetValue(unsigned char* p, unsigned int* slen, long long* lval) {
    unsigned char b = p[0];
    uint64_t uval;
    int bits;
    if ((b & LP_ENCODING_7BIT_UINT_MASK) == LP_ENCODING_7BIT_UINT) {
        *lval = b & 0x7f;
        return nullptr;
    } else if ((b & LP_ENCODING_6BIT_STR_MASK) == LP_ENCODING_6BIT_STR) {
        *slen = b & 0x3f;
        return p + 1;
    } else if ((b & LP_ENCODING_13BIT_INT_MASK) == LP_ENCODING_13BIT_INT) {
        uval = ((uint64_t)(b & 0x1f) << 8) | p[1];
        bits = 13;
    } else if ((b & LP_ENCODING_12BIT_STR_MASK) == LP_ENCODING_12BIT_STR) {
        *slen = ((b & 0xf) << 8) | p[1];
        return p + 2;
    } else if (b == LP_ENCODING_32BIT_STR) {
        *slen = (uint32_t)p[1] | (uint32_t)p[2] << 8 | (uint32_t)p[3] << 16 | (uint32_t)p[4] << 24;
        return p + 5;
    } else {
        int bytes = b == LP_ENCODING_16BIT_INT ? 2 : b == LP_ENCODING_24BIT_INT ? 3 : b == LP_ENCODING_32BIT_INT ? 4 : 8;
        uval = 0;
        for (int i = 0; i < bytes; i++) uval |= (uint64_t)p[1 + i] << (8 * i);
        bits = bytes * 8;
    }
    // 符号扩展：把 bits 位补码还原为 int64
    if (bits < 64) {
        uint64_t mask = (uint64_t)1 << (bits - 1);
        if (uval & mask) uval |= ~(((uint64_t)1 << bits) - 1);
    }
    *lval = (long long)uval;
    return nullptr;
}

unsigned char* lpGet(unsigned char* p, int64_t* count, unsigned char* intbuf) {
    unsigned int slen;
    long long lval;
    unsigned char* s = lpGetValue(p, &slen, &lval);
    if (s) {
        *count = slen;
        return s;
    }
    if (!intbuf) {
        *count = lval;
        return nullptr;
    }
    *count = ll2string((char*)intbuf, LP_INTBUF_SIZE, lval);
    return intbuf;
}

int lpCompare(unsigned char* p, const unsigned char* s, uint32_t slen) {
    unsigned int vlen;
    long long lval;
    unsigned char* v = lpGetValue(p, &vlen, &lval);
    if (v) return vlen == slen && std::memcmp(v, s, slen) == 0;
    long long sval;
    return string2ll((const char*)s, slen, &sval) && sval == lval;
}

unsigned char* lpFind(unsigned char* lp, unsigned char* p, const unsigned char* s, uint32_t slen,
                      unsigned int skip) {
    // 预先把 s 转成整数一次，避免每个整数 entry 都重新解析
    long long sval = 0;
    bool sIsInt = string2ll((const char*)s, slen, &sval);
    unsigned int skipcnt = 0;
    while (p) {
        if (skipcnt == 0) {
            unsigned int vlen;
            long long lval;
            unsigned char* v = lpGetValue(p, &vlen, &lval);
            if (v ? (vlen == slen && std::memcmp(v, s, slen) == 0) : (sIsInt && lval == sval)) return p;
            skipcnt = skip;
        } else {
            skipcnt--;
        }
        p = lpNext(lp, p);
    }
    return nullptr;
}

/* ------------------------- 修改 ------------------------- */

// 通用插入/删除/替换：entbuf 为编码好的完整 entry（含 backlen），为 nullptr 表示删除 p
static unsigned char* lpInsertRaw(unsigned char* lp, const unsigned char* entbuf, uint32_t entlen,
                                  unsigned char* p, int where, unsigned char** newp) {
    if (where == LP_AFTER) {
        p = lpSkip(p);
        where = LP_BEFORE;
    }
    size_t poff = p - lp;
    uint32_t old_total = lpGetTotalBytes(lp);
    uint32_t replaced = (where == LP_REPLACE) ? lpEntrySize(p) : 0;
    uint32_t new_total = old_total + entlen - replaced;
    if (new_total > old_total) lp = (unsigned char*)std::realloc(lp, new_total);
    std::memmove(lp + poff + entlen, lp + poff + replaced, old_total - poff - replaced);
    if (new_total < old_total) lp = (unsigned char*)std::realloc(lp, new_total);
    if (entbuf) std::memcpy(lp + poff, entbuf, entlen);
    lpSetTotalBytes(lp, new_total);
    uint32_t num = lpGetNumElements(lp);
    if (num != LP_NUMELE_UNKNOWN) {
        if (where == LP_BEFORE) num++;
        else if (!entbuf) num--;
        lpSetNumElements(lp, num);
    }
    if (newp) *newp = (lp[poff] == LP_EOF) ? nullptr : lp + poff;
    return lp;
}

// 编码一个完整 entry：能解析为整数的字符串按整数存储（节省空间）
static unsigned char* lpEncodeEntry(const unsigned char* s, uint32_t slen, uint32_t* outlen,
                                    unsigned char* small) {
    long long v;
    unsigned char* buf;
    uint32_t enclen;
    if (string2ll((const char*)s, slen, &v)) {
        buf = small;
        enclen = lpEncodeInt(buf, v);
    } else {
        size_t need = 5 + (size_t)slen + 5;
        buf = need <= 64 ? small : (unsigned char*)std::malloc(need);
        enclen = lpEncodeStrHeader(buf, slen);
        std::memcpy(buf + enclen, s, slen);
        enclen += slen;
    }
    *outlen = enclen + (uint32_t)lpEncodeBacklen(buf + enclen, enclen);
    return buf;
}

unsigned char* lpInsertString(unsigned char* lp, const unsigned char* s, uint32_t slen, unsigned char* p,
                              int where, unsigned char** newp) {
    unsigned char small[64];
    uint32_t len;
    unsigned char* buf = lpEncodeEntry(s, slen, &len, small);
    lp = lpInsertRaw(lp, buf, len, p, where, newp);
    if (buf != small) std::free(buf);
    return lp;
}

unsigned char* lpAppend(unsigned char* lp, const unsigned char* s, uint32_t slen) {
    unsigned char* eof = lp + lpGetTotalBytes(lp) - 1;
    return lpInsertString(lp, s, slen, eof, LP_BEFORE, nullptr);
}

unsigned char* lpAppendInteger(unsigned char* lp, long long lval) {
    unsigned char buf[16];
    uint32_t enclen = lpEncodeInt(buf, lval);
    enclen += (uint32_t)lpEncodeBacklen(buf + enclen, enclen);
    unsigned char* eof = lp + lpGetTotalBytes(lp) - 1;
    return lpInsertRaw(lp, buf, enclen, eof, LP_BEFORE, nullptr);
}

unsigned char* lpPrepend(unsigned char* lp, const unsigned char* s, uint32_t slen) {
    return lpInsertString(lp, s, slen, lp + LP_HDR_SIZE, LP_BEFORE, nullptr);
}

unsigned char* lpReplace(unsigned char* lp, unsigned char** p, const unsigned char* s, uint32_t slen) {
    return lpInsertString(lp, s, slen, *p, LP_REPLACE, p);
}

unsigned char* lpDelete(unsigned char* lp, unsigned char* p, unsigned char** newp) {
    return lpInsertRaw(lp, nullptr, 0, p, LP_REPLACE, newp);
}

unsigned char* lpDeleteRange(unsigned char* lp, long index, unsigned long num) {
    unsigned char* p = lpSeek(lp, index);
    while (p && num--) lp = lpDelete(lp, p, &p);
    return lp;
}

}  // namespace mredis
