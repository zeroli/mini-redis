#include <cstdio>

#include "version.h"

int main() {
    std::printf("mini-redis %s\n", mredis::version());
    return 0;
}
