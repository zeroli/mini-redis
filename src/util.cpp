#include "util.h"

#include <cctype>
#include <cerrno>
#include <chrono>
#include <climits>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace mredis {

int string2ll(const char* s, size_t slen, long long* value) {
    const char* p = s;
    size_t plen = 0;
    int negative = 0;
    unsigned long long v;
    if (plen == slen || slen >= 21) return 0;
    if (slen == 1 && p[0] == '0') {
        if (value) *value = 0;
        return 1;
    }
    if (p[0] == '-') {
        negative = 1;
        p++;
        plen++;
        if (plen == slen) return 0;
    }
    if (p[0] >= '1' && p[0] <= '9') {
        v = p[0] - '0';
        p++;
        plen++;
    } else {
        return 0;
    }
    while (plen < slen && p[0] >= '0' && p[0] <= '9') {
        if (v > (ULLONG_MAX / 10)) return 0;
        v *= 10;
        if (v > (ULLONG_MAX - (p[0] - '0'))) return 0;
        v += p[0] - '0';
        p++;
        plen++;
    }
    if (plen < slen) return 0;
    if (negative) {
        if (v > ((unsigned long long)(-(LLONG_MIN + 1)) + 1)) return 0;
        if (value) *value = (long long)(0ULL - v);
    } else {
        if (v > LLONG_MAX) return 0;
        if (value) *value = (long long)v;
    }
    return 1;
}

int string2l(const char* s, size_t slen, long* lval) {
    long long llval;
    if (!string2ll(s, slen, &llval)) return 0;
    if (llval < LONG_MIN || llval > LONG_MAX) return 0;
    *lval = (long)llval;
    return 1;
}

int ll2string(char* dst, size_t dstlen, long long v) {
    int n = std::snprintf(dst, dstlen, "%lld", v);
    return (n < 0 || (size_t)n >= dstlen) ? 0 : n;
}

int string2d(const char* s, size_t slen, double* dp) {
    char buf[256];
    if (slen == 0 || slen >= sizeof(buf) || std::isspace((unsigned char)s[0])) return 0;
    std::memcpy(buf, s, slen);
    buf[slen] = '\0';
    char* eptr;
    errno = 0;
    double v = std::strtod(buf, &eptr);
    if (eptr[0] != '\0' || (errno == ERANGE && (v == HUGE_VAL || v == -HUGE_VAL || v == 0)) || std::isnan(v))
        return 0;
    if (dp) *dp = v;
    return 1;
}

int d2string(char* buf, size_t len, double value) {
    if (std::isinf(value)) return std::snprintf(buf, len, value > 0 ? "inf" : "-inf");
    if (value == 0) return std::snprintf(buf, len, "0");
    // 能精确表示为整数的就按整数输出，与 Redis 行为一致（ZSCORE 返回 "1" 而非 "1.0"）
    if (value > -4503599627370496.0 && value < 4503599627370496.0 && value == (double)(long long)value)
        return ll2string(buf, len, (long long)value);
    return std::snprintf(buf, len, "%.17g", value);
}

static inline int lowerIf(int c, int nocase) { return nocase ? std::tolower(c) : c; }

int stringmatchlen(const char* pattern, int patternLen, const char* string, int stringLen, int nocase) {
    while (patternLen && stringLen) {
        switch (pattern[0]) {
            case '*':
                while (patternLen > 1 && pattern[1] == '*') {
                    pattern++;
                    patternLen--;
                }
                if (patternLen == 1) return 1;
                while (stringLen) {
                    if (stringmatchlen(pattern + 1, patternLen - 1, string, stringLen, nocase)) return 1;
                    string++;
                    stringLen--;
                }
                return 0;
            case '?':
                string++;
                stringLen--;
                break;
            case '[': {
                pattern++;
                patternLen--;
                int nott = pattern[0] == '^';
                if (nott) {
                    pattern++;
                    patternLen--;
                }
                int match = 0;
                while (patternLen) {
                    if (pattern[0] == '\\' && patternLen >= 2) {
                        pattern++;
                        patternLen--;
                        if (pattern[0] == string[0]) match = 1;
                    } else if (pattern[0] == ']') {
                        break;
                    } else if (patternLen >= 3 && pattern[1] == '-') {
                        int start = lowerIf((unsigned char)pattern[0], nocase);
                        int end = lowerIf((unsigned char)pattern[2], nocase);
                        int c = lowerIf((unsigned char)string[0], nocase);
                        if (start > end) std::swap(start, end);
                        pattern += 2;
                        patternLen -= 2;
                        if (c >= start && c <= end) match = 1;
                    } else if (lowerIf((unsigned char)pattern[0], nocase) ==
                               lowerIf((unsigned char)string[0], nocase)) {
                        match = 1;
                    }
                    pattern++;
                    patternLen--;
                }
                if (patternLen == 0) {  // 没有闭合的 ]，视为到达结尾
                    pattern--;
                    patternLen++;
                }
                if (nott) match = !match;
                if (!match) return 0;
                string++;
                stringLen--;
                break;
            }
            case '\\':
                if (patternLen >= 2) {
                    pattern++;
                    patternLen--;
                }
                // fallthrough
            default:
                if (lowerIf((unsigned char)pattern[0], nocase) != lowerIf((unsigned char)string[0], nocase))
                    return 0;
                string++;
                stringLen--;
                break;
        }
        pattern++;
        patternLen--;
        if (stringLen == 0) {
            while (patternLen && *pattern == '*') {
                pattern++;
                patternLen--;
            }
            break;
        }
    }
    return patternLen == 0 && stringLen == 0;
}

long long ustime() {
    using namespace std::chrono;
    return duration_cast<microseconds>(system_clock::now().time_since_epoch()).count();
}
long long mstime() { return ustime() / 1000; }

}  // namespace mredis
