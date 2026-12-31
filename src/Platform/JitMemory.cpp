#include "JitMemory.hpp"

#ifdef __APPLE__
#include <libkern/OSCacheControl.h>
#endif
#include <pthread.h>
#include <sys/mman.h>

bool JitMemory::Create(JitMemory::Region& region, Types::U64 bytes)
{
    region.base = nullptr;
    region.bytes = 0;
    region.used = 0;

#ifdef __APPLE__
    constexpr int flags = MAP_PRIVATE | MAP_ANON | MAP_JIT;
#else
    constexpr int flags = MAP_PRIVATE | MAP_ANONYMOUS;
#endif
    void* mapping = mmap(nullptr, bytes, PROT_READ | PROT_WRITE | PROT_EXEC, flags, -1, 0);

    if (mapping == MAP_FAILED) return false;

    region.base = static_cast<Types::U8*>(mapping);
    region.bytes = bytes;

    return true;
}

void JitMemory::Destroy(JitMemory::Region& region)
{
    if (region.base != nullptr) munmap(region.base, region.bytes);

    region.base = nullptr;
    region.bytes = 0;
    region.used = 0;
}

void JitMemory::BeginWrite()
{
#ifdef __APPLE__
    pthread_jit_write_protect_np(0);
#endif
}

void JitMemory::EndWrite(void* start, Types::U64 bytes)
{
#ifdef __APPLE__
    pthread_jit_write_protect_np(1);

    if (bytes != 0) sys_icache_invalidate(start, bytes);
#else
    if (bytes != 0) __builtin___clear_cache(static_cast<char*>(start), static_cast<char*>(start) + bytes);
#endif
}
