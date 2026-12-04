// zlib streams inflated in memory (miniz's tinfl, third_party/miniz), and Yaz0
#pragma once
#include <stddef.h>
#include <stdint.h>

// The zlib stream (RFC 1950) at src, n bytes or fewer (bytes after its end are left alone): its data, malloc'd,
// *out its size. NULL if it isn't one, or is cut off.
uint8_t *rt_inflate(const void *src, size_t n, size_t *out);
// A Yaz0 file (Nintendo's LZ77: the game's .szs archives), n bytes: its data, malloc'd, *out its size. NULL if it isn't
// one, or is cut off.
uint8_t *rt_yaz0(const uint8_t *in, size_t n, size_t *out);
