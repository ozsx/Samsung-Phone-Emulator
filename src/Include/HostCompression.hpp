#pragma once
#ifdef __APPLE__
#include <compression.h>
#else
#include <lz4.h>
#include <climits>
#include <cstddef>
static constexpr int COMPRESSION_LZ4_RAW = 0;
inline size_t compression_decode_buffer(unsigned char* dst, size_t capacity, const unsigned char* src, size_t bytes, void*, int)
{
    if (capacity > INT_MAX || bytes > INT_MAX) return 0;
    const int result = LZ4_decompress_safe(reinterpret_cast<const char*>(src), reinterpret_cast<char*>(dst), bytes, capacity);
    return result < 0 ? 0 : static_cast<size_t>(result);
}
inline size_t compression_encode_buffer(unsigned char* dst, size_t capacity, const unsigned char* src, size_t bytes, void*, int)
{
    if (capacity > INT_MAX || bytes > INT_MAX) return 0;
    return LZ4_compress_default(reinterpret_cast<const char*>(src), reinterpret_cast<char*>(dst), bytes, capacity);
}
#endif
