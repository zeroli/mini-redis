#include <climits>
#include <cstring>
#include <string>
#include <vector>

#include "listpack.h"
#include "test.h"
#include "util.h"

using namespace mredis;

static std::string lpStr(unsigned char* p) {
    unsigned char buf[LP_INTBUF_SIZE];
    int64_t len;
    unsigned char* s = lpGet(p, &len, buf);
    return std::string((char*)s, (size_t)len);
}

static unsigned char* app(unsigned char* lp, const std::string& s) {
    return lpAppend(lp, (const unsigned char*)s.data(), (uint32_t)s.size());
}

TEST(listpack, append_iterate_both_ways) {
    unsigned char* lp = lpNew(0);
    std::vector<std::string> vals = {"hello", "1", "-1", "127", "4095", "-4096", "70000",
                                     "-9000000000", std::string(100, 'x'), std::string(5000, 'y'), "world"};
    for (auto& v : vals) lp = app(lp, v);
    EXPECT_EQ(lpLength(lp), vals.size());
    size_t i = 0;
    for (unsigned char* p = lpFirst(lp); p; p = lpNext(lp, p)) EXPECT_EQ(lpStr(p), vals[i++]);
    EXPECT_EQ(i, vals.size());
    for (unsigned char* p = lpLast(lp); p; p = lpPrev(lp, p)) EXPECT_EQ(lpStr(p), vals[--i]);
    EXPECT_EQ(i, 0u);
    lpFree(lp);
}

TEST(listpack, integers_are_compact) {
    unsigned char* lp = lpNew(0);
    lp = app(lp, "100");  // 7bit uint: 1 å­—èŠ‚ç¼–ç  + 1 å­—èŠ‚ backlen
    EXPECT_EQ(lpBytes(lp), (size_t)LP_HDR_SIZE + 1 + 2);
    unsigned int slen;
    long long v;
    EXPECT_TRUE(lpGetValue(lpFirst(lp), &slen, &v) == nullptr);
    EXPECT_EQ(v, 100);
    lp = lpAppendInteger(lp, -123456789012LL);
    EXPECT_TRUE(lpGetValue(lpLast(lp), &slen, &v) == nullptr);
    EXPECT_EQ(v, -123456789012LL);
    lpFree(lp);
}

TEST(listpack, insert_replace_delete_seek) {
    unsigned char* lp = lpNew(0);
    for (int i = 0; i < 5; i++) lp = app(lp, std::to_string(i));
    lp = lpPrepend(lp, (const unsigned char*)"head", 4);
    EXPECT_EQ(lpStr(lpSeek(lp, 0)), "head");
    EXPECT_EQ(lpStr(lpSeek(lp, -1)), "4");
    unsigned char* p = lpSeek(lp, 2);  // "1"
    lp = lpInsertString(lp, (const unsigned char*)"mid", 3, p, LP_AFTER, &p);
    EXPECT_EQ(lpStr(p), "mid");
    lp = lpReplace(lp, &p, (const unsigned char*)"a-much-longer-replacement", 25);
    EXPECT_EQ(lpStr(lpSeek(lp, 3)), "a-much-longer-replacement");
    lp = lpDelete(lp, p, &p);
    EXPECT_EQ(lpStr(p), "2");
    lp = lpDeleteRange(lp, 0, 2);
    EXPECT_EQ(lpLength(lp), 4u);  // head 0 1 2 3 4 删除前两个
    EXPECT_EQ(lpStr(lpFirst(lp)), "1");
    EXPECT_TRUE(lpSeek(lp, 10) == nullptr);
    lpFree(lp);
}

TEST(listpack, find_with_skip) {
    // æ¨¡æ‹Ÿ Hashï¼šfield1 value1 field2 value2 ...ï¼ŒæŸ¥æ‰¾ field æ—¶è·³è¿‡ value
    unsigned char* lp = lpNew(0);
    lp = app(lp, "name");
    lp = app(lp, "age");  // value æ°å¥½ç­‰äºŽä¸‹ä¸€ä¸ª field å
    lp = app(lp, "age");
    lp = app(lp, "30");
    unsigned char* p = lpFind(lp, lpFirst(lp), (const unsigned char*)"age", 3, 1);
    EXPECT_TRUE(p == lpSeek(lp, 2));
    EXPECT_EQ(lpStr(lpNext(lp, p)), "30");
    EXPECT_TRUE(lpFind(lp, lpFirst(lp), (const unsigned char*)"30", 2, 0) == lpSeek(lp, 3));
    EXPECT_TRUE(lpCompare(lpSeek(lp, 3), (const unsigned char*)"30", 2));
    lpFree(lp);
}

TEST(util, string2ll_strict) {
    long long v;
    EXPECT_TRUE(string2ll("123", 3, &v) && v == 123);
    EXPECT_TRUE(string2ll("-9223372036854775808", 20, &v) && v == LLONG_MIN);
    EXPECT_FALSE(string2ll("0123", 4, &v));
    EXPECT_FALSE(string2ll(" 1", 2, &v));
    EXPECT_FALSE(string2ll("9223372036854775808", 19, &v));
    EXPECT_TRUE(stringmatchlen("h?llo*", 6, "hello world", 11, 0));
    EXPECT_TRUE(stringmatchlen("[a-c]x", 6, "bx", 2, 0));
    EXPECT_FALSE(stringmatchlen("[^a-c]x", 7, "bx", 2, 0));
}
