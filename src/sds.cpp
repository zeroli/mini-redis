#include "zmalloc.h"
#include "sds.h"

#include <cctype>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace mredis {

static inline int sdsHdrSize(char type) {
    switch (type & SDS_TYPE_MASK) {
        case SDS_TYPE_8: return sizeof(sdshdr8);
        case SDS_TYPE_16: return sizeof(sdshdr16);
        case SDS_TYPE_32: return sizeof(sdshdr32);
        case SDS_TYPE_64: return sizeof(sdshdr64);
    }
    return 0;
}

// 根据长度选择能容纳它的最小头部类型
static inline char sdsReqType(size_t len) {
    if (len < 1 << 8) return SDS_TYPE_8;
    if (len < 1 << 16) return SDS_TYPE_16;
    if (len < (1ull << 32)) return SDS_TYPE_32;
    return SDS_TYPE_64;
}

#define SDS_HDR(T, s) ((sdshdr##T*)((s) - sizeof(sdshdr##T)))

size_t sdslen(const sds s) {
    unsigned char flags = s[-1];
    switch (flags & SDS_TYPE_MASK) {
        case SDS_TYPE_8: return SDS_HDR(8, s)->len;
        case SDS_TYPE_16: return SDS_HDR(16, s)->len;
        case SDS_TYPE_32: return SDS_HDR(32, s)->len;
        case SDS_TYPE_64: return SDS_HDR(64, s)->len;
    }
    return 0;
}

size_t sdsalloc(const sds s) {
    unsigned char flags = s[-1];
    switch (flags & SDS_TYPE_MASK) {
        case SDS_TYPE_8: return SDS_HDR(8, s)->alloc;
        case SDS_TYPE_16: return SDS_HDR(16, s)->alloc;
        case SDS_TYPE_32: return SDS_HDR(32, s)->alloc;
        case SDS_TYPE_64: return SDS_HDR(64, s)->alloc;
    }
    return 0;
}

static void sdssetalloc(sds s, size_t a) {
    unsigned char flags = s[-1];
    switch (flags & SDS_TYPE_MASK) {
        case SDS_TYPE_8: SDS_HDR(8, s)->alloc = (uint8_t)a; break;
        case SDS_TYPE_16: SDS_HDR(16, s)->alloc = (uint16_t)a; break;
        case SDS_TYPE_32: SDS_HDR(32, s)->alloc = (uint32_t)a; break;
        case SDS_TYPE_64: SDS_HDR(64, s)->alloc = a; break;
    }
}

void sdssetlen(sds s, size_t l) {
    unsigned char flags = s[-1];
    switch (flags & SDS_TYPE_MASK) {
        case SDS_TYPE_8: SDS_HDR(8, s)->len = (uint8_t)l; break;
        case SDS_TYPE_16: SDS_HDR(16, s)->len = (uint16_t)l; break;
        case SDS_TYPE_32: SDS_HDR(32, s)->len = (uint32_t)l; break;
        case SDS_TYPE_64: SDS_HDR(64, s)->len = l; break;
    }
}

size_t sdsavail(const sds s) { return sdsalloc(s) - sdslen(s); }

static sds sdsInit(char type, size_t len, size_t alloc) {
    int hdrlen = sdsHdrSize(type);
    char* sh = (char*)zmalloc(hdrlen + alloc + 1);
    sds s = sh + hdrlen;
    s[-1] = type;
    sdssetlen(s, len);
    sdssetalloc(s, alloc);
    return s;
}

sds sdsnewlen(const void* init, size_t len) {
    sds s = sdsInit(sdsReqType(len), len, len);
    if (init && len) std::memcpy(s, init, len);
    else if (len) std::memset(s, 0, len);
    s[len] = '\0';
    return s;
}

sds sdsnew(const char* init) { return sdsnewlen(init, init ? std::strlen(init) : 0); }
sds sdsempty() { return sdsnewlen("", 0); }
sds sdsdup(const sds s) { return sdsnewlen(s, sdslen(s)); }

void sdsfree(sds s) {
    if (!s) return;
    zfree(s - sdsHdrSize(s[-1]));
}

size_t sdsAllocSize(const sds s) { return sdsHdrSize(s[-1]) + sdsalloc(s) + 1; }

// 当头部类型不变时用 realloc 原地扩容；否则需要新分配并搬迁
static sds sdsResize(sds s, size_t newalloc) {
    char oldtype = s[-1] & SDS_TYPE_MASK;
    char type = sdsReqType(newalloc);
    size_t len = sdslen(s);
    int oldhdr = sdsHdrSize(oldtype);
    if (type == oldtype) {
        char* sh = (char*)zrealloc(s - oldhdr, oldhdr + newalloc + 1);
        s = sh + oldhdr;
    } else {
        sds ns = sdsInit(type, len, newalloc);
        std::memcpy(ns, s, len + 1);
        zfree(s - oldhdr);
        s = ns;
    }
    sdssetalloc(s, newalloc);
    return s;
}

sds sdsMakeRoomFor(sds s, size_t addlen) {
    if (sdsavail(s) >= addlen) return s;
    size_t newlen = sdslen(s) + addlen;
    if (newlen < SDS_MAX_PREALLOC) newlen *= 2;
    else newlen += SDS_MAX_PREALLOC;
    return sdsResize(s, newlen);
}

sds sdsRemoveFreeSpace(sds s) { return sdsResize(s, sdslen(s)); }

void sdsIncrLen(sds s, ptrdiff_t incr) {
    size_t len = sdslen(s) + incr;
    sdssetlen(s, len);
    s[len] = '\0';
}

sds sdscatlen(sds s, const void* t, size_t len) {
    size_t cur = sdslen(s);
    s = sdsMakeRoomFor(s, len);
    std::memcpy(s + cur, t, len);
    sdssetlen(s, cur + len);
    s[cur + len] = '\0';
    return s;
}

sds sdscat(sds s, const char* t) { return sdscatlen(s, t, std::strlen(t)); }
sds sdscatsds(sds s, const sds t) { return sdscatlen(s, t, sdslen(t)); }

sds sdscpylen(sds s, const char* t, size_t len) {
    if (sdsalloc(s) < len) s = sdsMakeRoomFor(s, len - sdslen(s));
    std::memcpy(s, t, len);
    s[len] = '\0';
    sdssetlen(s, len);
    return s;
}

sds sdscatprintf(sds s, const char* fmt, ...) {
    va_list ap, cpy;
    va_start(ap, fmt);
    va_copy(cpy, ap);
    int n = std::vsnprintf(nullptr, 0, fmt, cpy);
    va_end(cpy);
    size_t cur = sdslen(s);
    s = sdsMakeRoomFor(s, n + 1);
    std::vsnprintf(s + cur, n + 1, fmt, ap);
    va_end(ap);
    sdssetlen(s, cur + n);
    return s;
}

sds sdsfromlonglong(long long v) {
    char buf[32];
    int n = std::snprintf(buf, sizeof(buf), "%lld", v);
    return sdsnewlen(buf, n);
}

void sdsrange(sds s, ptrdiff_t start, ptrdiff_t end) {
    ptrdiff_t len = (ptrdiff_t)sdslen(s);
    if (len == 0) return;
    if (start < 0) start = len + start < 0 ? 0 : len + start;
    if (end < 0) end = len + end < 0 ? 0 : len + end;
    ptrdiff_t newlen = (start > end) ? 0 : (end - start) + 1;
    if (newlen != 0) {
        if (start >= len) newlen = 0;
        else if (end >= len) newlen = len - start;
    }
    if (start && newlen) std::memmove(s, s + start, newlen);
    s[newlen] = 0;
    sdssetlen(s, newlen);
}

void sdsclear(sds s) {
    sdssetlen(s, 0);
    s[0] = '\0';
}

void sdstoupper(sds s) {
    for (size_t i = 0, n = sdslen(s); i < n; i++) s[i] = (char)std::toupper((unsigned char)s[i]);
}
void sdstolower(sds s) {
    for (size_t i = 0, n = sdslen(s); i < n; i++) s[i] = (char)std::tolower((unsigned char)s[i]);
}

int sdscmp(const sds a, const sds b) {
    size_t l1 = sdslen(a), l2 = sdslen(b);
    int c = std::memcmp(a, b, l1 < l2 ? l1 : l2);
    if (c) return c;
    return l1 == l2 ? 0 : (l1 < l2 ? -1 : 1);
}

}  // namespace mredis
