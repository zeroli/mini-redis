#include <cstring>

#include "object.h"
#include "test.h"

using namespace mredis;

TEST(object, string_encodings) {
    createSharedIntegers();
    robj* a = tryObjectEncoding(createStringObject("hello", 5));
    EXPECT_EQ(a->encoding, OBJ_ENCODING_EMBSTR);
    // embstr：sds 紧跟在 robj 之后
    EXPECT_TRUE((char*)a->ptr == (char*)(a + 1) + sizeof(sdshdr8));

    std::string big(100, 'x');
    robj* b = tryObjectEncoding(createStringObject(big.data(), big.size()));
    EXPECT_EQ(b->encoding, OBJ_ENCODING_RAW);

    robj* c = tryObjectEncoding(createStringObject("123456789", 9));
    EXPECT_EQ(c->encoding, OBJ_ENCODING_INT);
    long long v;
    EXPECT_EQ(getLongLongFromObject(c, &v), 0);
    EXPECT_EQ(v, 123456789);

    robj* d = tryObjectEncoding(createStringObject("42", 2));
    EXPECT_TRUE(d == shared_integers[42]);  // 小整数共享
    EXPECT_EQ(d->refcount, OBJ_SHARED_REFCOUNT);

    robj* e = tryObjectEncoding(createStringObject("0042", 4));  // 非规范整数不转换
    EXPECT_EQ(e->encoding, OBJ_ENCODING_EMBSTR);

    decrRefCount(a);
    decrRefCount(b);
    decrRefCount(c);
    decrRefCount(d);
    decrRefCount(e);
}

TEST(object, decode_and_compare) {
    robj* i = createStringObjectFromLongLongForValue(-77);
    robj* s = getDecodedObject(i);
    EXPECT_TRUE(sdsEncodedObject(s));
    EXPECT_EQ(std::strcmp((char*)s->ptr, "-77"), 0);
    EXPECT_TRUE(equalStringObjects(i, s));
    EXPECT_EQ(stringObjectLen(i), 3u);
    robj* t = createStringObject("abc", 3);
    EXPECT_TRUE(compareStringObjects(s, t) < 0);  // '-' < 'a'
    double dv;
    robj* f = createStringObject("3.5", 3);
    EXPECT_EQ(getDoubleFromObject(f, &dv), 0);
    EXPECT_EQ(dv, 3.5);
    EXPECT_EQ(getLongLongFromObject(f, nullptr), -1);
    decrRefCount(i);
    decrRefCount(s);
    decrRefCount(t);
    decrRefCount(f);
}

TEST(object, refcount_and_types) {
    robj* o = createStringObject("x", 1);
    incrRefCount(o);
    EXPECT_EQ(o->refcount, 2);
    decrRefCount(o);
    EXPECT_EQ(o->refcount, 1);
    decrRefCount(o);
    robj* objs[] = {createListObject(), createSetObject(), createIntsetObject(), createHashObject(),
                    createZsetObject(), createZsetListpackObject()};
    EXPECT_EQ(std::strcmp(strEncoding(objs[0]->encoding), "listpack"), 0);
    EXPECT_EQ(std::strcmp(strEncoding(objs[4]->encoding), "skiplist"), 0);
    EXPECT_EQ(std::strcmp(strType(objs[3]->type), "hash"), 0);
    for (robj* x : objs) decrRefCount(x);
}
