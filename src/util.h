// util：数字与字符串互转等工具函数（对应 Redis util.c）
#pragma once
#include <cstddef>

namespace mredis {

// 严格转换：不允许前导空格、前导 0（"0" 除外）、"+" 号，且不能溢出。
// 这保证 "整数 → 字符串 → 整数" 往返一致，Redis 才敢把 "123" 存成整数编码。
int string2ll(const char* s, size_t slen, long long* value);
int string2l(const char* s, size_t slen, long* value);
int ll2string(char* dst, size_t dstlen, long long svalue);
int string2d(const char* s, size_t slen, double* dp);
int d2string(char* buf, size_t len, double value);  // 用 %.17g，inf 输出 "inf"
// glob 风格匹配（KEYS / PSUBSCRIBE / SCAN MATCH 使用），支持 * ? [abc] [^a] [a-z] \x
int stringmatchlen(const char* pattern, int patternLen, const char* string, int stringLen, int nocase);
long long ustime();  // 当前 Unix 时间（微秒）
long long mstime();  // 当前 Unix 时间（毫秒）

}  // namespace mredis
