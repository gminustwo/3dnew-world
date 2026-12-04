// zlib streams inflated in memory, with miniz's tinfl (third_party/miniz: miniz 3.1.2's inflater, MIT): the shipped
// shader list (runtime/nvn/vulkan/exec.c); and Yaz0, the game's .szs archives - where its shader binaries are, the
// course list (runtime/hle/presence.c).
#include <stdlib.h>
#include <string.h>

#include "inflate.h"

#include "../../third_party/miniz/miniz_tinfl.c"

uint8_t *rt_inflate(const void *src, size_t n, size_t *out) {
    *out = 0;
    return tinfl_decompress_mem_to_heap(src, n, out, TINFL_FLAG_PARSE_ZLIB_HEADER);
}

uint8_t *rt_yaz0(const uint8_t *in, size_t n, size_t *out_n) {
    if (n < 16 || memcmp(in, "Yaz0", 4)) return NULL;
    size_t size = (size_t)in[4] << 24 | (size_t)in[5] << 16 | (size_t)in[6] << 8 | in[7], s = 16, o = 0;
    if (size > (512u << 20)) return NULL;
    uint8_t *out = malloc(size ? size : 1);
    if (!out) return NULL;
    while (o < size) {
        if (s >= n) goto bad;
        uint8_t code = in[s++];
        for (int b = 0; b < 8 && o < size; b++, code <<= 1) {
            if (code & 0x80) {
                if (s >= n) goto bad;
                out[o++] = in[s++];
                continue;
            }
            if (s + 1 >= n) goto bad;
            uint32_t b1 = in[s], b2 = in[s + 1];
            s += 2;
            size_t dist = ((b1 & 0xF) << 8 | b2) + 1, len = b1 >> 4;
            if (!len) {
                if (s >= n) goto bad;
                len = in[s++] + 0x12u;
            } else len += 2;
            if (dist > o || len > size - o) goto bad;
            for (size_t i = 0; i < len; i++, o++) out[o] = out[o - dist];
        }
    }
    *out_n = size;
    return out;
bad:
    free(out);
    return NULL;
}
