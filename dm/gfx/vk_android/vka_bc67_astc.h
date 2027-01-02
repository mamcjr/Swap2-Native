// BC7 and BC6H (unsigned) blocks -> ASTC 4x4 blocks, for GPUs that sample ASTC but not BC (ARM Mali, Samsung Xclipse): the same 4x4 footprint in the same 16 bytes, where the
// decode into RGBA8 took 64 (4x) and into RGBA16F 128 (8x). Not texel for texel like BC1's: each block is decoded (bcdec) and fitted again (vka_bc67_astc.c)
#pragma once
#include <stddef.h>
#include <stdint.h>

// n BC7 blocks -> n LDR ASTC 4x4 blocks (UNORM or SRGB as the source is). Thread safe
void bc7_to_astc(const uint8_t *bc7, uint8_t *astc, uint64_t n);
// n unsigned BC6H blocks -> n HDR ASTC 4x4 blocks (ASTC_4x4_SFLOAT); alpha reads 1. Thread safe
void bc6h_to_astc(const uint8_t *bc6h, uint8_t *astc, uint64_t n);
// rows block rows of bx blocks (src_pitch and dst_pitch bytes a row), BC6H when hdr, else BC7; a large upload on several threads
void bc67_astc_rows(int hdr, const uint8_t *src, size_t src_pitch, uint32_t bx, uint32_t rows, uint8_t *dst, size_t dst_pitch);
