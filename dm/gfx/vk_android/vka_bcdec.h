// BC1-BC7 textures on a GPU without them (textureCompressionBC off: every ARM Mali and Samsung Xclipse; vka_tex.c fmt_of_slow): the blocks are converted on the CPU where
// they were copied to the GPU as they are. Two ways:
//   Transcoded, when the GPU has the target format (vka_bc_transcode_kind): BC1 / BC3 / BC7 into ASTC 4x4 and unsigned BC6H into ASTC 4x4 HDR (the same 16 bytes a block; BC1
//   twice its 8), BC4 / BC5 into EAC R11 / RG11 (the same size). BC1, BC3, BC4 and BC5 keep their texels (nearly) exactly; BC7 and BC6H are fitted again (vka_bc67_astc.c)
//   Decoded (vka_bc_kind): BC1 / BC2 / BC3 / BC7 into RGBA8 (their sRGB forms through the image's sRGB view, as for an RGBA8 texture), BC4 into R8 and BC5 into RG8 (UNORM or
//   SNORM, which sample as the compressed formats do: 0 in the channels they lack, 1 in alpha), BC6H into RGBA16F with alpha 1, or unsigned BC6H into E5B9G9R9 (half of it)
//   on a GPU without ASTC HDR. The image takes 4 (BC7, BC3, BC5) to 8 (BC1, BC4, BC6H) times the blocks' memory
// A vka_fmt keeps the blocks' own layout (bw, bh, bpb: what the game's storage and its copies are made of) and says the converted form in dec and tb (the decoded texel's
// bytes) or dec_blk (the transcoded block's). The decoder is bcdec (dm/third_party/bcdec, MIT or public domain), the one DroidPlay Core uses for the same purpose.
// Cost: CPU time at each upload
#pragma once
#include <stdint.h>
#include <string.h>
#define BCDEC_STATIC
#define BCDEC_BC4BC5_PRECISE
#define BCDEC_IMPLEMENTATION
#include "../../third_party/bcdec/bcdec.h"
#include "vka_bc1_astc.h"
#include "vka_bc3_astc.h"
#include "vka_bc_eac.h"
#include "vka_bc67_astc.h"

enum {
    VKA_BC1 = 1, VKA_BC2, VKA_BC3, VKA_BC4U, VKA_BC4S, VKA_BC5U, VKA_BC5S, VKA_BC6U, VKA_BC6S, VKA_BC7, VKA_BC6U_E5,
    VKA_BC7_ASTC, VKA_BC6U_ASTC, VKA_BC1_ASTC, VKA_BC3_ASTC, VKA_BC4U_EAC, VKA_BC4S_EAC, VKA_BC5U_EAC, VKA_BC5S_EAC
};

// Compressed block transcode for a BC VkFormat on a GPU with ASTC / ETC2 but without BC (ARM Mali, Samsung Xclipse):
// keeps 4x4 blocks (2-4x less image memory than decoding to RGBA8 / R8 / RG8). 0 = no transcoder for this format
static inline int vka_bc_transcode_kind(VkFormat f, VkFormat *to, uint8_t *dec_blk) {
    switch (f) {
    case VK_FORMAT_BC1_RGB_UNORM_BLOCK: case VK_FORMAT_BC1_RGB_SRGB_BLOCK:
    case VK_FORMAT_BC1_RGBA_UNORM_BLOCK: case VK_FORMAT_BC1_RGBA_SRGB_BLOCK:
        *to = VK_FORMAT_ASTC_4x4_UNORM_BLOCK; *dec_blk = 16; return VKA_BC1_ASTC;
    case VK_FORMAT_BC3_UNORM_BLOCK: case VK_FORMAT_BC3_SRGB_BLOCK:
        *to = VK_FORMAT_ASTC_4x4_UNORM_BLOCK; *dec_blk = 16; return VKA_BC3_ASTC;
    case VK_FORMAT_BC4_UNORM_BLOCK: *to = VK_FORMAT_EAC_R11_UNORM_BLOCK; *dec_blk = 8; return VKA_BC4U_EAC;
    case VK_FORMAT_BC4_SNORM_BLOCK: *to = VK_FORMAT_EAC_R11_SNORM_BLOCK; *dec_blk = 8; return VKA_BC4S_EAC;
    case VK_FORMAT_BC5_UNORM_BLOCK: *to = VK_FORMAT_EAC_R11G11_UNORM_BLOCK; *dec_blk = 16; return VKA_BC5U_EAC;
    case VK_FORMAT_BC5_SNORM_BLOCK: *to = VK_FORMAT_EAC_R11G11_SNORM_BLOCK; *dec_blk = 16; return VKA_BC5S_EAC;
    case VK_FORMAT_BC7_UNORM_BLOCK: case VK_FORMAT_BC7_SRGB_BLOCK: *to = VK_FORMAT_ASTC_4x4_UNORM_BLOCK; *dec_blk = 16; return VKA_BC7_ASTC;
    case VK_FORMAT_BC6H_UFLOAT_BLOCK: *to = VK_FORMAT_ASTC_4x4_SFLOAT_BLOCK; *dec_blk = 16; return VKA_BC6U_ASTC;
    default: return 0;
    }
}

// Transcode block rows [0, rows) of bx BC blocks (src_pitch bytes a block row) into bx ASTC/EAC blocks per row (dst_pitch bytes a block row)
static inline void vka_bc_transcode_rows(int dec, const uint8_t *src, size_t src_pitch, uint32_t bx, uint32_t rows, uint8_t *dst, size_t dst_pitch) {
    if (dec == VKA_BC7_ASTC || dec == VKA_BC6U_ASTC) { bc67_astc_rows(dec == VKA_BC6U_ASTC, src, src_pitch, bx, rows, dst, dst_pitch); return; }
    for (uint32_t y = 0; y < rows; y++) {
        const uint8_t *s = src + (size_t)y * src_pitch;
        uint8_t *d = dst + (size_t)y * dst_pitch;
        switch (dec) {
        case VKA_BC1_ASTC: bc1_to_astc(s, d, bx); break;
        case VKA_BC3_ASTC: bc3_to_astc(s, d, bx); break;
        case VKA_BC4U_EAC: bc4_to_eac(s, d, bx, 0); break;
        case VKA_BC4S_EAC: bc4_to_eac(s, d, bx, 1); break;
        case VKA_BC5U_EAC: bc5_to_eac(s, d, bx, 0); break;
        case VKA_BC5S_EAC: bc5_to_eac(s, d, bx, 1); break;
        default: break;
        }
    }
}

// Three finite halves >= 0 as E5B9G9R9 (VK_FORMAT_E5B9G9R9_UFLOAT_PACK32): 9 bits each under the largest one's exponent, nearest; a half's exponent range fits (its
// subnormals come out as multiples of 2^-24, as they are)
static inline uint32_t vka_e5b9g9r9(const uint16_t h[3]) {
    uint32_t m[3]; int mx = 0; for (int k = 1; k < 3; k++) if (h[k] > h[mx]) mx = k;
    int e = h[mx] >> 10 > 1 ? h[mx] >> 10 : 1;   // (the shared exponent: a component is m * 2^(e - 24), and a half with exponent field x is (1024 + f) * 2^(x - 25))
    for (;; e++) {
        int over = 0;
        for (int k = 0; k < 3; k++) { const int x = h[k] >> 10; const uint32_t v = x ? 1024u | (h[k] & 1023) : (uint32_t)h[k]; const int sh = e - (x ? x : 1) + 1; m[k] = sh > 12 ? 0 : (v + (1u << (sh - 1))) >> sh; over |= m[k] > 511; }
        if (!over) break;
        if (e == 31) { for (int k = 0; k < 3; k++) if (m[k] > 511) m[k] = 511; break; }   // (65408 is the format's largest)
    }
    return m[0] | m[1] << 9 | m[2] << 18 | (uint32_t)e << 27;
}

// The decode a BC VkFormat takes (0 = not BC) with the image's format and its texel's bytes
static inline int vka_bc_kind(VkFormat f, VkFormat *to, uint8_t *tb) {
    switch (f) {
    case VK_FORMAT_BC1_RGB_UNORM_BLOCK: case VK_FORMAT_BC1_RGB_SRGB_BLOCK: case VK_FORMAT_BC1_RGBA_UNORM_BLOCK: case VK_FORMAT_BC1_RGBA_SRGB_BLOCK: *to = VK_FORMAT_R8G8B8A8_UNORM; *tb = 4; return VKA_BC1;
    case VK_FORMAT_BC2_UNORM_BLOCK: case VK_FORMAT_BC2_SRGB_BLOCK: *to = VK_FORMAT_R8G8B8A8_UNORM; *tb = 4; return VKA_BC2;
    case VK_FORMAT_BC3_UNORM_BLOCK: case VK_FORMAT_BC3_SRGB_BLOCK: *to = VK_FORMAT_R8G8B8A8_UNORM; *tb = 4; return VKA_BC3;
    case VK_FORMAT_BC4_UNORM_BLOCK: *to = VK_FORMAT_R8_UNORM; *tb = 1; return VKA_BC4U;
    case VK_FORMAT_BC4_SNORM_BLOCK: *to = VK_FORMAT_R8_SNORM; *tb = 1; return VKA_BC4S;
    case VK_FORMAT_BC5_UNORM_BLOCK: *to = VK_FORMAT_R8G8_UNORM; *tb = 2; return VKA_BC5U;
    case VK_FORMAT_BC5_SNORM_BLOCK: *to = VK_FORMAT_R8G8_SNORM; *tb = 2; return VKA_BC5S;
    case VK_FORMAT_BC6H_UFLOAT_BLOCK: *to = VK_FORMAT_R16G16B16A16_SFLOAT; *tb = 8; return VKA_BC6U;
    case VK_FORMAT_BC6H_SFLOAT_BLOCK: *to = VK_FORMAT_R16G16B16A16_SFLOAT; *tb = 8; return VKA_BC6S;
    case VK_FORMAT_BC7_UNORM_BLOCK: case VK_FORMAT_BC7_SRGB_BLOCK: *to = VK_FORMAT_R8G8B8A8_UNORM; *tb = 4; return VKA_BC7;
    default: return 0;
    }
}
static inline uint32_t vka_bc_block_bytes(int dec) { return dec == VKA_BC1 || dec == VKA_BC4U || dec == VKA_BC4S ? 8 : 16; }
static inline uint32_t vka_bc_texel_bytes(int dec) { return dec == VKA_BC4U || dec == VKA_BC4S ? 1 : dec == VKA_BC5U || dec == VKA_BC5S ? 2 : dec == VKA_BC6U || dec == VKA_BC6S ? 8 : 4; }   // (VKA_BC6U_E5: 4)

// Block rows [0, rows) of bx blocks, src_pitch bytes a block row, into texels: 4 * rows rows of 4 * bx texels, dst_pitch bytes a texel row (at least 4 * bx texels)
static inline void vka_bc_rows(int dec, const uint8_t *src, size_t src_pitch, uint32_t bx, uint32_t rows, uint8_t *dst, size_t dst_pitch) {
    const uint32_t bb = vka_bc_block_bytes(dec), tb = vka_bc_texel_bytes(dec);
    for (uint32_t y = 0; y < rows; y++) {
        const uint8_t *s = src + (size_t)y * src_pitch; uint8_t *d = dst + (size_t)y * 4 * dst_pitch;
        for (uint32_t x = 0; x < bx; x++, s += bb, d += 4 * tb) {
            switch (dec) {
            case VKA_BC1: bcdec_bc1(s, d, (int)dst_pitch); break;
            case VKA_BC2: bcdec_bc2(s, d, (int)dst_pitch); break;
            case VKA_BC3: bcdec_bc3(s, d, (int)dst_pitch); break;
            case VKA_BC7: bcdec_bc7(s, d, (int)dst_pitch); break;
            case VKA_BC4U: bcdec_bc4(s, d, (int)dst_pitch, 0); break;
            case VKA_BC4S: bcdec_bc4(s, d, (int)dst_pitch, 1); break;
            case VKA_BC5U: bcdec_bc5(s, d, (int)dst_pitch, 0); break;
            case VKA_BC5S: bcdec_bc5(s, d, (int)dst_pitch, 1); break;
            case VKA_BC6U_E5: {
                uint16_t h[4 * 4 * 3]; bcdec_bc6h_half(s, h, 4 * 3, 0);
                for (int r = 0; r < 4; r++) for (int c = 0; c < 4; c++) { const uint32_t v = vka_e5b9g9r9(h + (r * 4 + c) * 3); memcpy(d + (size_t)r * dst_pitch + 4 * c, &v, 4); }
                break; }
            case VKA_BC6U: case VKA_BC6S: {   // three halves a texel from the decoder; the image has four (alpha 1.0)
                uint16_t h[4 * 4 * 3]; bcdec_bc6h_half(s, h, 4 * 3, dec == VKA_BC6S);
                for (int r = 0; r < 4; r++) { uint16_t *o = (uint16_t *)(void *)(d + (size_t)r * dst_pitch);
                    for (int c = 0; c < 4; c++) { o[4 * c] = h[(r * 4 + c) * 3]; o[4 * c + 1] = h[(r * 4 + c) * 3 + 1]; o[4 * c + 2] = h[(r * 4 + c) * 3 + 2]; o[4 * c + 3] = 0x3C00; } }
                break; }
            default: break;
            }
        }
    }
}
