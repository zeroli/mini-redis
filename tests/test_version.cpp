#include <cstring>

#include "test.h"
#include "version.h"

TEST(version, not_empty) { EXPECT_TRUE(std::strlen(mredis::version()) > 0); }
