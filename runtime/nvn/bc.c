// BC textures decoded on the CPU (runtime/nvn/bc.h)
#include <string.h>

#include "bc.h"

#define BCDEC_IMPLEMENTATION
#define BCDEC_STATIC
#define BCDEC_BC4BC5_PRECISE  // (signed BC4 / BC5 too)
#include "../../third_party/bcdec/bcdec.h"

int bc_kind_of(int f) {
    if (f >= 131 && f <= 134) return BC_1;  // BC1_RGB / BC1_RGBA, UNORM / SRGB
    if (f == 135 || f == 136) return BC_2;
    if (f == 137 || f == 138) return BC_3;
    if (f == 139) return BC_4U;
    if (f == 140) return BC_4S;
    if (f == 141) return BC_5U;
    if (f == 142) return BC_5S;
    if (f == 143) return BC_6U;
    if (f == 144) return BC_6S;
    if (f == 145 || f == 146) return BC_7;
    return BC_NONE;
}

int bc_srgb(int f) { return f == 132 || f == 134 || f == 136 || f == 138 || f == 146; }

int bc_target_format(int kind, int srgb) {
    switch (kind) {
    case BC_4U: return 9;    // R8_UNORM
    case BC_4S: return 10;   // R8_SNORM
    case BC_5U: return 16;   // R8G8_UNORM
    case BC_5S: return 17;   // R8G8_SNORM
    case BC_6U: case BC_6S: return 97;  // R16G16B16A16_SFLOAT
    default: return srgb ? 43 : 37;     // R8G8B8A8_SRGB / _UNORM
    }
}

int bc_texel_bytes(int kind) {
    switch (kind) {
    case BC_4U: case BC_4S: return 1;
    case BC_5U: case BC_5S: return 2;
    case BC_6U: case BC_6S: return 8;
    default: return 4;
    }
}

int bc_block_bytes(int kind) { return kind == BC_1 || kind == BC_4U || kind == BC_4S ? 8 : 16; }

void bc_decode(int kind, const uint8_t *blocks, uint32_t w, uint32_t h, uint8_t *out) {
    uint32_t wb = (w + 3) / 4, hb = (h + 3) / 4, tb = (uint32_t)bc_texel_bytes(kind), bb = (uint32_t)bc_block_bytes(kind);
    uint8_t tile[4 * 4 * 8];      // one block's texels, in the output's layout
    uint16_t half[4 * 4 * 3];     // (BC6H: RGB halves, alpha added after)
    for (uint32_t by = 0; by < hb; by++) {
        for (uint32_t bx = 0; bx < wb; bx++) {
            const uint8_t *blk = blocks + ((uint64_t)by * wb + bx) * bb;
            switch (kind) {
            case BC_1: bcdec_bc1(blk, tile, 16); break;
            case BC_2: bcdec_bc2(blk, tile, 16); break;
            case BC_3: bcdec_bc3(blk, tile, 16); break;
            case BC_7: bcdec_bc7(blk, tile, 16); break;
            case BC_4U: case BC_4S: bcdec_bc4(blk, tile, 4, kind == BC_4S); break;
            case BC_5U: case BC_5S: bcdec_bc5(blk, tile, 8, kind == BC_5S); break;
            case BC_6U: case BC_6S: {
                bcdec_bc6h_half(blk, half, 12, kind == BC_6S);  // (pitch in halves)
                uint16_t *t16 = (uint16_t *)tile;
                for (int i = 0; i < 16; i++)
                    t16[i * 4 + 0] = half[i * 3 + 0], t16[i * 4 + 1] = half[i * 3 + 1], t16[i * 4 + 2] = half[i * 3 + 2],
                    t16[i * 4 + 3] = 0x3C00;  // (alpha 1.0)
                break;
            }
            default: memset(tile, 0, sizeof tile);
            }
            uint32_t cw = w - bx * 4 < 4 ? w - bx * 4 : 4, ch = h - by * 4 < 4 ? h - by * 4 : 4;
            for (uint32_t y = 0; y < ch; y++)  // (the image's edge: only the texels inside it)
                memcpy(out + ((uint64_t)(by * 4 + y) * w + bx * 4) * tb, tile + y * 4 * tb, cw * tb);
        }
    }
}
