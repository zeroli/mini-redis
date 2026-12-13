#include "zmalloc.h"
#include "intset.h"

#include <cstdlib>
#include <cstring>
#include <random>

namespace mredis {

// 本项目假定运行在小端机器上（x86/ARM 默认），Redis 中有 memrev 系列宏处理大端
static uint8_t valueEncoding(int64_t v) {
    if (v < INT32_MIN || v > INT32_MAX) return INTSET_ENC_INT64;
    if (v < INT16_MIN || v > INT16_MAX) return INTSET_ENC_INT32;
    return INTSET_ENC_INT16;
}

static int64_t getEncoded(intset* is, int pos, uint8_t enc) {
    if (enc == INTSET_ENC_INT64) {
        int64_t v;
        std::memcpy(&v, (int64_t*)is->contents + pos, 8);
        return v;
    } else if (enc == INTSET_ENC_INT32) {
        int32_t v;
        std::memcpy(&v, (int32_t*)is->contents + pos, 4);
        return v;
    }
    int16_t v;
    std::memcpy(&v, (int16_t*)is->contents + pos, 2);
    return v;
}

static int64_t getAt(intset* is, int pos) { return getEncoded(is, pos, (uint8_t)is->encoding); }

static void setAt(intset* is, int pos, int64_t value) {
    if (is->encoding == INTSET_ENC_INT64) {
        ((int64_t*)is->contents)[pos] = value;
    } else if (is->encoding == INTSET_ENC_INT32) {
        ((int32_t*)is->contents)[pos] = (int32_t)value;
    } else {
        ((int16_t*)is->contents)[pos] = (int16_t)value;
    }
}

intset* intsetNew() {
    intset* is = (intset*)zmalloc(sizeof(intset));
    is->encoding = INTSET_ENC_INT16;
    is->length = 0;
    return is;
}

void intsetFree(intset* is) { zfree(is); }

static intset* intsetResize(intset* is, uint32_t len) {
    return (intset*)zrealloc(is, sizeof(intset) + (size_t)len * is->encoding);
}

// 二分查找。找到返回 1 并设置 pos；否则返回 0，pos 为应插入的位置
static uint8_t intsetSearch(intset* is, int64_t value, uint32_t* pos) {
    int min = 0, max = (int)is->length - 1, mid = -1;
    int64_t cur = -1;
    if (is->length == 0) {
        if (pos) *pos = 0;
        return 0;
    }
    // 快速路径：比最大值大或比最小值小
    if (value > getAt(is, max)) {
        if (pos) *pos = is->length;
        return 0;
    } else if (value < getAt(is, 0)) {
        if (pos) *pos = 0;
        return 0;
    }
    while (max >= min) {
        mid = ((unsigned int)min + (unsigned int)max) >> 1;
        cur = getAt(is, mid);
        if (value > cur) min = mid + 1;
        else if (value < cur) max = mid - 1;
        else break;
    }
    if (value == cur) {
        if (pos) *pos = mid;
        return 1;
    }
    if (pos) *pos = min;
    return 0;
}

// 升级：新值必然比所有现有值都大（正数）或都小（负数），所以要么放末尾要么放开头。
// 从后往前搬迁，避免覆盖还没读取的旧数据。
static intset* intsetUpgradeAndAdd(intset* is, int64_t value) {
    uint8_t curenc = (uint8_t)is->encoding;
    uint8_t newenc = valueEncoding(value);
    int length = (int)is->length;
    int prepend = value < 0 ? 1 : 0;
    is->encoding = newenc;
    is = intsetResize(is, is->length + 1);
    while (length--) setAt(is, length + prepend, getEncoded(is, length, curenc));
    if (prepend) setAt(is, 0, value);
    else setAt(is, is->length, value);
    is->length++;
    return is;
}

static void intsetMoveTail(intset* is, uint32_t from, uint32_t to) {
    uint32_t bytes = (is->length - from) * is->encoding;
    std::memmove(is->contents + to * is->encoding, is->contents + from * is->encoding, bytes);
}

intset* intsetAdd(intset* is, int64_t value, uint8_t* success) {
    uint8_t valenc = valueEncoding(value);
    uint32_t pos;
    if (success) *success = 1;
    if (valenc > is->encoding) return intsetUpgradeAndAdd(is, value);
    if (intsetSearch(is, value, &pos)) {
        if (success) *success = 0;
        return is;
    }
    is = intsetResize(is, is->length + 1);
    if (pos < is->length) intsetMoveTail(is, pos, pos + 1);
    setAt(is, pos, value);
    is->length++;
    return is;
}

intset* intsetRemove(intset* is, int64_t value, int* success) {
    uint32_t pos;
    if (success) *success = 0;
    if (valueEncoding(value) <= is->encoding && intsetSearch(is, value, &pos)) {
        if (success) *success = 1;
        if (pos < is->length - 1) intsetMoveTail(is, pos + 1, pos);
        is->length--;
        is = intsetResize(is, is->length);
    }
    return is;
}

uint8_t intsetFind(intset* is, int64_t value) {
    return valueEncoding(value) <= is->encoding && intsetSearch(is, value, nullptr);
}

int64_t intsetRandom(intset* is) {
    static std::mt19937 rng(12345);
    return getAt(is, (int)(rng() % is->length));
}

uint8_t intsetGet(intset* is, uint32_t pos, int64_t* value) {
    if (pos < is->length) {
        *value = getAt(is, pos);
        return 1;
    }
    return 0;
}

uint32_t intsetLen(const intset* is) { return is->length; }
size_t intsetBlobLen(intset* is) { return sizeof(intset) + (size_t)is->length * is->encoding; }
int64_t intsetMax(intset* is) { return getAt(is, is->length - 1); }
int64_t intsetMin(intset* is) { return getAt(is, 0); }

}  // namespace mredis
