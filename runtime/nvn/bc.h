// BC (DXT / BCn) textures decoded on the CPU, for GPUs that can't sample them - most phone GPUs (Mali, PowerVR, some
// Adreno drivers) have no BC formats, and nearly all of 3D World's textures are BC1-BC7 (issue #12). Like ASTC on
// desktop GPUs (runtime/nvn/astc.c): the texture becomes an uncompressed image and its blocks are decoded on upload.
// The decoder: third_party/bcdec (MIT or Unlicense).
#pragma once
#include <stdint.h>

enum { BC_NONE, BC_1, BC_2, BC_3, BC_4U, BC_4S, BC_5U, BC_5S, BC_6U, BC_6S, BC_7 };

// The kind of a VkFormat value (VK_FORMAT_BC1_RGB_UNORM_BLOCK = 131 .. VK_FORMAT_BC7_SRGB_BLOCK = 146), BC_NONE if not BC
int bc_kind_of(int vk_format);
int bc_srgb(int vk_format);  // one of the sRGB BC formats
// The uncompressed VkFormat value a kind decodes into (R8G8B8A8 for BC1/2/3/7 - srgb kept -, R8 for BC4, R8G8 for BC5,
// R16G16B16A16_SFLOAT for BC6H), and its bytes per texel
int bc_target_format(int kind, int srgb);
int bc_texel_bytes(int kind);
int bc_block_bytes(int kind);  // 8 (BC1, BC4) or 16
// Decodes a w x h image whose blocks are in rows (ceil(w/4) per row, ceil(h/4) rows) into out (w x h texels, tightly
// packed, bc_texel_bytes each)
void bc_decode(int kind, const uint8_t *blocks, uint32_t w, uint32_t h, uint8_t *out);
