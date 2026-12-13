// zmalloc.cpp —— 见 zmalloc.h
#include "zmalloc.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <new>

#if defined(_WIN32)
#include <malloc.h>
#define mr_malloc_size(p) _msize(p)
#elif defined(__APPLE__)
#include <malloc/malloc.h>
#define mr_malloc_size(p) malloc_size(p)
#else
#include <malloc.h>
#define mr_malloc_size(p) malloc_usable_size(p)
#endif

namespace mredis {

// Redis 6 起后台线程（lazyfree、IO 线程）也会分配内存，所以计数是原子的
static std::atomic<size_t> used_memory{0};

static void zmalloc_oom(size_t size) {
    std::fprintf(stderr, "zmalloc: Out of memory trying to allocate %zu bytes\n", size);
    std::abort();
}

void* zmalloc(size_t size) {
    void* p = std::malloc(size ? size : 1);
    if (!p) zmalloc_oom(size);
    used_memory.fetch_add(mr_malloc_size(p), std::memory_order_relaxed);
    return p;
}

void* zcalloc(size_t count, size_t size) {
    void* p = std::calloc(count ? count : 1, size ? size : 1);
    if (!p) zmalloc_oom(count * size);
    used_memory.fetch_add(mr_malloc_size(p), std::memory_order_relaxed);
    return p;
}

void* zrealloc(void* ptr, size_t size) {
    if (!ptr) return zmalloc(size);
    size_t old = mr_malloc_size(ptr);
    void* p = std::realloc(ptr, size ? size : 1);
    if (!p) zmalloc_oom(size);
    used_memory.fetch_sub(old, std::memory_order_relaxed);
    used_memory.fetch_add(mr_malloc_size(p), std::memory_order_relaxed);
    return p;
}

void zfree(void* ptr) {
    if (!ptr) return;
    used_memory.fetch_sub(mr_malloc_size(ptr), std::memory_order_relaxed);
    std::free(ptr);
}

size_t zmalloc_size(void* ptr) { return mr_malloc_size(ptr); }

size_t zmalloc_used_memory() { return used_memory.load(std::memory_order_relaxed); }

}  // namespace mredis

// C++ 部分（client、std::vector、std::string 等）用 new 分配，同样纳入统计：替换全局 operator new/delete
void* operator new(size_t size) { return mredis::zmalloc(size); }
void* operator new[](size_t size) { return mredis::zmalloc(size); }
void* operator new(size_t size, const std::nothrow_t&) noexcept { return mredis::zmalloc(size); }
void* operator new[](size_t size, const std::nothrow_t&) noexcept { return mredis::zmalloc(size); }
void operator delete(void* p) noexcept { mredis::zfree(p); }
void operator delete[](void* p) noexcept { mredis::zfree(p); }
void operator delete(void* p, size_t) noexcept { mredis::zfree(p); }
void operator delete[](void* p, size_t) noexcept { mredis::zfree(p); }
