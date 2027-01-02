// BC7 / BC6H -> ASTC 4x4 (vka_bc67_astc.h). Each block is decoded (bcdec) and its texels fitted again with the ASTC layouts closest to what the two BC formats hold:
//   one line of colours (BC7's one-subset modes, BC6H's one region): 16 weight levels, QUANT_192 ends (or 12 levels and byte ends, when that is closer)
//   two lines (BC7's two-subset modes, BC6H's two regions): ASTC's two-partition shape closest to the block's own, 4 levels and QUANT_40 ends (or 3 levels and QUANT_64)
//   BC7 with alpha: one line of RGBA, 8 levels, QUANT_192 ends; when that is not close, alpha on a second weight plane (4 levels, QUANT_48)
// The block's own subsets answer most blocks at once; only a block still far off is searched (the shape from its own colours, two tries).
// BC7 takes CEM 8 / 12 (LDR RGB / RGBA direct), BC6H CEM 11 (HDR RGB direct), fitted in the 16-bit space ASTC interpolates HDR colours in, near the one BC6H uses. That space
// is logarithmic, so an error in a dim channel is weighed by the channel's share of the block's brightest.
// Encoding per the Khronos ASTC specification (C.2); the unit test reads the blocks back with a decoder of its own. Measured on Zelda: Ocarina of Time's baked light
// (200,000 blocks each, 2027-01-02, against bcdec's texels, decoded by Arm's astcenc): BC7 42.7 dB, BC6H 1.8 % rms of the block's brightest (Arm's own encoder, 10 to 20
// times slower, 46 dB and 1.0 %); some 20 and 10 MiB of blocks a second on one Cortex-A78
#include "vka_bc67_astc.h"

#include <pthread.h>
#include <stdatomic.h>
#include <string.h>
#include <unistd.h>
#if defined(__aarch64__)
#include <arm_neon.h>
#endif
#define BCDEC_STATIC
#define BCDEC_IMPLEMENTATION
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunused-function"
#include "../../third_party/bcdec/bcdec.h"
#pragma clang diagnostic pop

typedef float f16 __attribute__((ext_vector_type(16)));
typedef int i16 __attribute__((ext_vector_type(16)));
#if defined(__aarch64__)
static inline float sum16(f16 v) { return vaddvq_f32(vaddq_f32(vaddq_f32(v.s0123, v.s4567), vaddq_f32(v.s89ab, v.scdef))); }
#else
static inline float sum16(f16 v) { float s[8]; f16 t = v; for (int i = 0; i < 8; i++) s[i] = t[i] + t[i + 8]; return (s[0] + s[4]) + (s[1] + s[5]) + (s[2] + s[6]) + (s[3] + s[7]); }
#endif
static inline float max16(f16 v) { return __builtin_reduce_max(v); }
static inline float min16(f16 v) { return __builtin_reduce_min(v); }
static inline f16 sel16(i16 m, f16 a, f16 b) { return (f16)(((i16)a & m) | ((i16)b & ~m)); }

// ---------- integer sequences ----------
typedef struct { uint64_t w[2]; int pos; } bits_t;
static inline void put(bits_t *b, uint64_t v, int n) {   // (n up to 48, the value already within n bits)
    const int p = b->pos & 63, k = b->pos >> 6;
    b->w[k] |= v << p; if (p + n > 64) b->w[k + 1] |= v >> (64 - p);
    b->pos += n;
}
static uint8_t g_trit[243], g_quint[125];
static void put_trits(bits_t *b, const uint8_t *v, int n, int nb) {   // values (trit << nb | nb bits) in groups of five; a short last group leaves out its missing values' bits
    static const uint8_t tb[5] = {2, 2, 1, 2, 1};
    for (int i = 0; i < n; i += 5) { unsigned idx = 0, mul = 1, T; const int k = n - i < 5 ? n - i : 5;
        for (int j = 0; j < k; j++, mul *= 3) idx += (v[i + j] >> nb) * mul;
        T = g_trit[idx];
        for (int j = 0; j < k; j++) { put(b, v[i + j] & ((1u << nb) - 1), nb); put(b, T & ((1u << tb[j]) - 1), tb[j]); T >>= tb[j]; } }
}
static void put_quints(bits_t *b, const uint8_t *v, int n, int nb) {
    static const uint8_t qb[3] = {3, 2, 2};
    for (int i = 0; i < n; i += 3) { unsigned idx = 0, mul = 1, Q; const int k = n - i < 3 ? n - i : 3;
        for (int j = 0; j < k; j++, mul *= 5) idx += (v[i + j] >> nb) * mul;
        Q = g_quint[idx];
        for (int j = 0; j < k; j++) { put(b, v[i + j] & ((1u << nb) - 1), nb); put(b, Q & ((1u << qb[j]) - 1), qb[j]); Q >>= qb[j]; } }
}
static inline uint64_t rbit64(uint64_t v) {
#if defined(__aarch64__)
    __asm__("rbit %0, %1" : "=r"(v) : "r"(v)); return v;
#else
    return __builtin_bitreverse64(v);
#endif
}

// ---------- tables ----------
typedef struct { uint8_t code[256], val[256], hcode[256], hval[256]; } quant_t;   // a value 0..255 -> the nearest code of the range, and what the decoder reads from it; h: with the value's top two bits kept (fields of an HDR end)
static quant_t g_q192, g_q48, g_q40, g_q64;
static float g_st[4096];   // what a channel whose maximum is so many 1/128 octaves below the brightest's is scaled by: its share of it
static uint16_t g_wt[4096]; static uint8_t g_pat[64];   // g_wt: how much an error counts (of 256) in a value so many 1/128 octaves below the block's brightest: as the square of its share of it
static uint16_t g_mask[1024]; static int g_nmask; static uint16_t g_seed[1024];   // the different two-partition shapes (texel 0 in bit 0 is in partition 0 or 1) and a seed that gives each
// BC7's two-subset patterns (BC6H's two regions are the first 32), texel 0 in bit 0
static const uint16_t k_pat[64] = {
    0xCCCC, 0x8888, 0xEEEE, 0xECC8, 0xC880, 0xFEEC, 0xFEC8, 0xEC80, 0xC800, 0xFFEC, 0xFE80, 0xE800, 0xFFE8, 0xFF00, 0xFFF0, 0xF000,
    0xF710, 0x008E, 0x7100, 0x08CE, 0x008C, 0x7310, 0x3100, 0x8CCE, 0x088C, 0x3110, 0x6666, 0x366C, 0x17E8, 0x0FF0, 0x718E, 0x399C,
    0xAAAA, 0xF0F0, 0x5A5A, 0x33CC, 0x3C3C, 0x55AA, 0x9696, 0xA55A, 0x73CE, 0x13C8, 0x324C, 0x3BDC, 0x6996, 0xC33C, 0x9966, 0x0660,
    0x0272, 0x04E4, 0x4E40, 0x2720, 0xC936, 0x936C, 0x39C6, 0x639C, 0x9336, 0x9CC6, 0x817E, 0xE718, 0xCCF0, 0x0FCC, 0x7744, 0xEE22};
// weight levels 0..n-1 in rising order: what each weighs (of 64) and its code
static const uint8_t k_w12[16] = {0, 5, 11, 17, 23, 28, 36, 41, 47, 53, 59, 64}, k_c12[16] = {0, 4, 8, 2, 6, 10, 11, 7, 3, 9, 5, 1};
static const uint8_t k_w16[16] = {0, 4, 8, 12, 17, 21, 25, 29, 35, 39, 43, 47, 52, 56, 60, 64}, k_w3[16] = {0, 32, 64};
static const uint8_t k_w8[16] = {0, 9, 18, 27, 37, 46, 55, 64}, k_w4[16] = {0, 21, 43, 64}, k_id[16] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15};
static unsigned trit_dec(int T) {   // C.2.12
    int t[5], C;
    if ((T >> 2 & 7) == 7) { C = (T >> 5 & 7) << 2 | (T & 3); t[4] = t[3] = 2; }
    else { C = T & 31; if ((T >> 5 & 3) == 3) { t[4] = 2; t[3] = T >> 7 & 1; } else { t[4] = T >> 7 & 1; t[3] = T >> 5 & 3; } }
    if ((C & 3) == 3) { t[2] = 2; t[1] = C >> 4 & 1; t[0] = (C >> 3 & 1) << 1 | (C >> 2 & 1 & ~(C >> 3) & 1); }
    else if ((C >> 2 & 3) == 3) { t[2] = t[1] = 2; t[0] = C & 3; }
    else { t[2] = C >> 4 & 1; t[1] = C >> 2 & 3; t[0] = (C >> 1 & 1) << 1 | (C & 1 & ~(C >> 1) & 1); }
    return (unsigned)(t[0] + 3 * t[1] + 9 * t[2] + 27 * t[3] + 81 * t[4]);
}
static unsigned quint_dec(int Q) {
    int q[3], C;
    if ((Q >> 1 & 3) == 3 && (Q >> 5 & 3) == 0) { q[2] = (Q & 1) << 2 | (Q >> 4 & 1 & ~Q & 1) << 1 | (Q >> 3 & 1 & ~Q & 1); q[1] = q[0] = 4; }
    else { if ((Q >> 1 & 3) == 3) { q[2] = 4; C = (Q >> 3 & 3) << 3 | (~(Q >> 5) & 3) << 1 | (Q & 1); } else { q[2] = Q >> 5 & 3; C = Q & 31; }
        if ((C & 7) == 5) { q[1] = 4; q[0] = C >> 3 & 3; } else { q[1] = C >> 3 & 3; q[0] = C & 7; } }
    return (unsigned)(q[0] + 5 * q[1] + 25 * q[2]);
}
static void quant_make(quant_t *q, int nb, int base, int C, int (*B)(int)) {   // C.2.13: codes (trit or quint) << nb | nb bits
    int un[256]; const int n = base << nb;
    for (int c = 0; c < n; c++) { const int a = (c & 1) ? 0x1FF : 0, T = ((c >> nb) * C + B(c & ((1 << nb) - 1))) ^ a; un[c] = (a & 0x80) | (T >> 2); }
    for (int v = 0; v < 256; v++) { int b = 0; for (int c = 1; c < n; c++) { const int d = un[c] - v, e = un[b] - v; if (d * d < e * e) b = c; } q->code[v] = (uint8_t)b; q->val[v] = (uint8_t)un[b];
        b = -1; for (int c = 0; c < n; c++) { const int d = un[c] - v, e = b < 0 ? 999 : un[b] - v; if (un[c] >> 6 == v >> 6 && d * d < e * e) b = c; } q->hcode[v] = (uint8_t)b; q->hval[v] = (uint8_t)un[b]; }
}
static int b_t6(int v) { const int x = v >> 1; return x << 4 | x >> 4; }                 // fedcb000f
static int b_t4(int v) { const int x = v >> 1; return x << 6 | x; }                      // dcb000dcb
static int b_q3(int v) { const int x = v >> 1; return x << 7 | x << 1 | x >> 1; }        // cb0000cbc
static int part2(uint32_t seed, int x, int y) {   // C.2.21 for two partitions of a 4x4 block
    x <<= 1; y <<= 1; seed += 1024;
    uint32_t r = seed; r ^= r >> 15; r -= r << 17; r += r << 7; r += r << 4; r ^= r >> 5; r += r << 16; r ^= r >> 7; r ^= r >> 3; r ^= r << 6; r ^= r >> 17;
    uint8_t s[8]; for (int i = 0; i < 8; i++) { s[i] = (uint8_t)(r >> 4 * i & 15); s[i] = (uint8_t)(s[i] * s[i]); }
    const int s1 = seed & 1 ? (seed & 2 ? 4 : 5) : 5, s2 = seed & 1 ? 5 : (seed & 2 ? 4 : 5);
    for (int i = 0; i < 8; i++) s[i] = (uint8_t)(s[i] >> (i & 1 ? s2 : s1));
    const int a = (int)(s[0] * (unsigned)x + s[1] * (unsigned)y + (r >> 14)) & 63, b = (int)(s[2] * (unsigned)x + s[3] * (unsigned)y + (r >> 10)) & 63;
    return a >= b ? 0 : 1;
}
static void tables(void) {
    uint8_t seen[243] = {0}, qs[125] = {0};
    for (int T = 0; T < 256; T++) { const unsigned i = trit_dec(T); if (i < 243 && !seen[i]) { seen[i] = 1; g_trit[i] = (uint8_t)T; } }
    for (int Q = 0; Q < 128; Q++) { const unsigned i = quint_dec(Q); if (i < 125 && !qs[i]) { qs[i] = 1; g_quint[i] = (uint8_t)Q; } }
    quant_make(&g_q192, 6, 3, 5, b_t6); quant_make(&g_q48, 4, 3, 22, b_t4); quant_make(&g_q40, 3, 5, 26, b_q3);
    for (int v = 0; v < 256; v++) { int b = 0; for (int c = 1; c < 64; c++) { const int d = (c << 2 | c >> 4) - v, e = (b << 2 | b >> 4) - v; if (d * d < e * e) b = c; } g_q64.code[v] = (uint8_t)b; g_q64.val[v] = (uint8_t)(b << 2 | b >> 4);
        b = v >> 6 << 4; for (int c = b; c < (v >> 6 << 4) + 16; c++) { const int d = (c << 2 | c >> 4) - v, e = (b << 2 | b >> 4) - v; if (d * d < e * e) b = c; } g_q64.hcode[v] = (uint8_t)b; g_q64.hval[v] = (uint8_t)(b << 2 | b >> 4); }
    for (uint32_t s = 0; s < 1024; s++) { uint16_t m = 0; int k = 0; for (int i = 0; i < 16; i++) m |= (uint16_t)(part2(s, i & 3, i >> 2) << i);
        if (!m || m == 0xFFFF) continue;
        while (k < g_nmask && g_mask[k] != m && g_mask[k] != (uint16_t)~m) k++;
        if (k == g_nmask) { g_mask[k] = m; g_seed[k] = (uint16_t)s; g_nmask++; } }
    { double w = 1; for (int i = 0; i < 4096; i++, w *= 0.99459942348363317) g_st[i] = (float)(w > 1 / 32.0 ? w : 1 / 32.0); }   // (2^(-1/128))
    { double w = 256; for (int i = 0; i < 4096; i++, w *= 0.98922801319397548) g_wt[i] = (uint16_t)(w + 1); }   // (2^(-1/64))
    for (int p = 0; p < 64; p++) { int be = 99; for (int k = 0; k < g_nmask && k < 256; k++) { const int d = __builtin_popcount(g_mask[k] ^ k_pat[p]), e = d < 16 - d ? d : 16 - d; if (e < be) { be = e; g_pat[p] = (uint8_t)k; } } }
    while (g_nmask & 15) { g_mask[g_nmask] = g_mask[0]; g_seed[g_nmask] = g_seed[0]; g_nmask++; }   // (whole vectors)
}
static pthread_once_t g_once = PTHREAD_ONCE_INIT;

// ---------- fitting ----------
typedef struct { const uint8_t *w, *code; int n; } lev_t;
static const lev_t L16 = {k_w16, k_id, 16}, L3 = {k_w3, k_id, 3}, L12 = {k_w12, k_c12, 12}, L8 = {k_w8, k_id, 8}, L4 = {k_w4, k_id, 4};
// The nearest level of each texel on the line e0..e1 (in idx), its weight (0..1, in w) and the squared error over the texels of m
static float assign(const f16 *c, int nc, i16 m, const float *e0, const float *e1, const lev_t *L, uint8_t *idx, f16 *w) {
    float dd = 0; f16 t = 0; for (int k = 0; k < nc; k++) { const float d = e1[k] - e0[k]; dd += d * d; t += (c[k] - e0[k]) * d; }
    const float top = (float)(L->n - 1);
    t = dd > 0 ? t * (top / dd) : (f16)0; t = __builtin_elementwise_min(__builtin_elementwise_max(t, (f16)0), (f16)top) + 0.5f;
#if defined(__aarch64__)
    const uint8x16_t q = vcombine_u8(vmovn_u16(vcombine_u16(vmovn_u32(vcvtq_u32_f32(t.s0123)), vmovn_u32(vcvtq_u32_f32(t.s4567)))), vmovn_u16(vcombine_u16(vmovn_u32(vcvtq_u32_f32(t.s89ab)), vmovn_u32(vcvtq_u32_f32(t.scdef)))));
    vst1q_u8(idx, q); const uint8x16_t lw = vqtbl1q_u8(vld1q_u8(L->w), q); const uint16x8_t wl = vmovl_u8(vget_low_u8(lw)), wh = vmovl_u8(vget_high_u8(lw)); f16 ww;
    ww.s0123 = vcvtq_f32_u32(vmovl_u16(vget_low_u16(wl))); ww.s4567 = vcvtq_f32_u32(vmovl_u16(vget_high_u16(wl))); ww.s89ab = vcvtq_f32_u32(vmovl_u16(vget_low_u16(wh))); ww.scdef = vcvtq_f32_u32(vmovl_u16(vget_high_u16(wh)));
#else
    const i16 q = __builtin_convertvector(t, i16); f16 ww; for (int i = 0; i < 16; i++) { const int k = q[i]; idx[i] = (uint8_t)k; ww[i] = L->w[k]; }
#endif
    ww *= 1.0f / 64; *w = ww;
    f16 err = 0; for (int k = 0; k < nc; k++) { const f16 d = c[k] - (e0[k] + ww * (e1[k] - e0[k])); err += d * d; }
    return sum16(sel16(m, err, (f16)0));
}
static inline i16 from16(unsigned m) { static const i16 b = {1, 2, 4, 8, 16, 32, 64, 128, 256, 512, 1024, 2048, 4096, 8192, 16384, 32768}; return ((i16)(int)m & b) != 0; }
static inline unsigned to16(i16 v) { static const i16 b = {1, 2, 4, 8, 16, 32, 64, 128, 256, 512, 1024, 2048, 4096, 8192, 16384, 32768}; return (unsigned)__builtin_reduce_add(v & b); }
static inline int bit16(i16 v) { const unsigned m = to16(v); return m ? __builtin_ctz(m) : 0; }
// The ends of the texels of m along their longest channel's line: the whole answer for texels on one line
static void ends_line(const f16 *c, int nc, i16 m, float *e0, float *e1) {
    float lo[4], hi[4]; int b = 0;
    for (int k = 0; k < nc; k++) { lo[k] = min16(sel16(m, c[k], (f16)1e9f)); hi[k] = max16(sel16(m, c[k], (f16)-1e9f)); if (hi[k] - lo[k] > hi[b] - lo[b]) b = k; }
    const int i0 = bit16(m & (c[b] == lo[b])), i1 = bit16(m & (c[b] == hi[b]));
    for (int k = 0; k < nc; k++) { e0[k] = c[k][i0]; e1[k] = c[k][i1]; }
}
static void ends_axis(const f16 *c, int nc, i16 m, float *e0, float *e1) {   // principal axis (power iteration), its extremes
    const float n = sum16(sel16(m, (f16)1, (f16)0)); float mean[4], cov[4][4], ax[4]; f16 d[4];
    for (int k = 0; k < nc; k++) { mean[k] = sum16(sel16(m, c[k], (f16)0)) / n; d[k] = sel16(m, c[k] - mean[k], (f16)0); }
    for (int i = 0; i < nc; i++) for (int j = i; j < nc; j++) cov[i][j] = cov[j][i] = sum16(d[i] * d[j]);
    int b = 0; for (int k = 1; k < nc; k++) if (cov[k][k] > cov[b][b]) b = k;
    for (int k = 0; k < nc; k++) ax[k] = cov[b][k];
    for (int it = 0; it < 4; it++) { float v[4], mx = 0; for (int i = 0; i < nc; i++) { v[i] = 0; for (int j = 0; j < nc; j++) v[i] += cov[i][j] * ax[j]; const float a = v[i] < 0 ? -v[i] : v[i]; if (a > mx) mx = a; }
        if (mx <= 0) break; for (int i = 0; i < nc; i++) ax[i] = v[i] / mx; }
    float l2 = 0; for (int k = 0; k < nc; k++) l2 += ax[k] * ax[k];
    if (l2 <= 0) { for (int k = 0; k < nc; k++) e0[k] = e1[k] = mean[k]; return; }
    f16 t = 0; for (int k = 0; k < nc; k++) t += d[k] * ax[k];
    const float a = min16(t) / l2, z = max16(t) / l2; for (int k = 0; k < nc; k++) { e0[k] = mean[k] + a * ax[k]; e1[k] = mean[k] + z * ax[k]; }
}
static int ends_lsq(const f16 *c, int nc, i16 m, f16 w, float *e0, float *e1) {   // the ends that fit these weights best
    const f16 z = (f16)0, a = sel16(m, 1 - w, z), b = sel16(m, w, z); const float aa = sum16(a * a), ab = sum16(a * b), bb = sum16(b * b), det = aa * bb - ab * ab;
    if (det < 1e-3f) return 0;
    for (int k = 0; k < nc; k++) { const float ac = sum16(a * c[k]), bc = sum16(b * c[k]); e0[k] = (ac * bb - bc * ab) / det; e1[k] = (bc * aa - ac * ab) / det; }
    return 1;
}
static inline int u8r(float v) { return v <= 0 ? 0 : v >= 255 ? 255 : (int)(v + 0.5f); }

// A fitted line: its endpoint codes (in the order the block stores them), what they decode to and each texel's level
typedef struct { uint8_t v[8], idx[16]; float e0[4], e1[4], err; f16 w; } line_t;
typedef void (*quantize_fn)(const float *e0, const float *e1, int nc, const float *s, line_t *o);   // (s: HDR, what each channel was scaled by)
static inline void ldr_q(const float *e0, const float *e1, int nc, line_t *o, const quant_t *q) {
    int s0 = 0, s1 = 0; uint8_t a[4], b[4], x[4], y[4];
    for (int k = 0; k < nc; k++) { const int i = u8r(e0[k]), j = u8r(e1[k]); a[k] = q ? q->code[i] : (uint8_t)i; b[k] = q ? q->code[j] : (uint8_t)j; x[k] = q ? q->val[i] : (uint8_t)i; y[k] = q ? q->val[j] : (uint8_t)j;
        if (k < 3) { s0 += x[k]; s1 += y[k]; } }
    const int sw = s1 < s0;   // (the decoder contracts blue when the second end is the darker one: store the brighter one second)
    for (int k = 0; k < nc; k++) { o->v[2 * k] = sw ? b[k] : a[k]; o->v[2 * k + 1] = sw ? a[k] : b[k]; o->e0[k] = sw ? y[k] : x[k]; o->e1[k] = sw ? x[k] : y[k]; }
}
static void q_256(const float *a, const float *b, int nc, const float *s, line_t *o) { (void)s; ldr_q(a, b, nc, o, NULL); }
static void q_192(const float *a, const float *b, int nc, const float *s, line_t *o) { (void)s; ldr_q(a, b, nc, o, &g_q192); }
static void q_64(const float *a, const float *b, int nc, const float *s, line_t *o) { (void)s; ldr_q(a, b, nc, o, &g_q64); }
static void q_40(const float *a, const float *b, int nc, const float *s, line_t *o) { (void)s; ldr_q(a, b, nc, o, &g_q40); }

// CEM 11 (HDR RGB direct), the ends as 12-bit values: the brightest channel of the second end, the others and the first end as differences from it; of its eight field splits the
// finest whose fields hold the differences, else each end on its own with 8, 8 and 7 bits
static inline int r12(float v) { return v <= 0 ? 0 : v >= 3967 ? 3967 : (int)(v + 0.5f); }   // (0xF7F: the largest finite half)
static inline int sdiv(int v, int sh) { return sh ? (v + (1 << (sh - 1))) >> sh : v; }
static void hdr_unpack(const uint8_t *v, int *e0, int *e1) {   // C.2.14, HDR RGB direct, 12-bit
    static const uint8_t db[8] = {7, 6, 7, 6, 5, 6, 5, 6};
    const int mv = v[1] >> 7 | (v[2] >> 7) << 1 | (v[3] >> 7) << 2, M = v[4] >> 7 | (v[5] >> 7) << 1, om = 1 << mv, sh = (mv >> 1) ^ 3;
    if (M == 3) { e0[0] = v[0] << 4; e1[0] = v[1] << 4; e0[1] = v[2] << 4; e1[1] = v[3] << 4; e0[2] = (v[4] & 127) << 5; e1[2] = (v[5] & 127) << 5; return; }
    const int b0 = v[2] >> 6 & 1, b1 = v[3] >> 6 & 1, b2 = v[4] >> 6 & 1, b3 = v[5] >> 6 & 1, b4 = v[4] >> 5 & 1, b5 = v[5] >> 5 & 1;
    int A = v[0] | (v[1] & 64) << 2, C = v[1] & 63, B0 = v[2] & 63, B1 = v[3] & 63, D0 = v[4] & 31, D1 = v[5] & 31;
    if (om & 0xA4) A |= b0 << 9;
    if (om & 0x08) A |= b2 << 9;
    if (om & 0x50) A |= b4 << 9 | b5 << 10;
    if (om & 0xA0) A |= b1 << 10;
    if (om & 0xC0) A |= b2 << 11;
    if (om & 0x04) C |= b1 << 6;
    if (om & 0xE8) C |= b3 << 6;
    if (om & 0x20) C |= b2 << 7;
    if (om & 0x5B) { B0 |= b0 << 6; B1 |= b1 << 6; }
    if (om & 0x12) { B0 |= b2 << 7; B1 |= b3 << 7; }
    if (om & 0xAF) { D0 |= b4 << 5; D1 |= b5 << 5; }
    if (om & 0x05) { D0 |= b2 << 6; D1 |= b3 << 6; }
    if (D0 >> (db[mv] - 1)) D0 -= 1 << db[mv];
    if (D1 >> (db[mv] - 1)) D1 -= 1 << db[mv];
    const int g = M == 1 ? 0 : 1, b = M == 2 ? 0 : 2, s[6] = {A, A - B0, A - B1, A - C, A - B0 - C - D0, A - B1 - C - D1}; int z[6];
    for (int i = 0; i < 6; i++) { z[i] = s[i] * (1 << sh); z[i] = z[i] < 0 ? 0 : z[i] > 4095 ? 4095 : z[i]; }
    e1[M] = z[0]; e1[g] = z[1]; e1[b] = z[2]; e0[M] = z[3]; e0[g] = z[4]; e0[b] = z[5];
}
static inline int iabs(int v) { return v < 0 ? -v : v; }
static inline int clampi(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }
// v's codes in the range of q (NULL: bytes), kept in o when they decode closer to the ends x, y than what o holds (dist)
static inline __attribute__((always_inline)) void hdr_take(const int *v, const int *x, const int *y, int top, line_t *o, const quant_t *q, int64_t *dist) {
    uint8_t c[6], u[6]; int a[3], b[3]; int64_t d = 0; for (int i = 0; i < 6; i++) { c[i] = q ? q->hcode[v[i]] : (uint8_t)v[i]; u[i] = q ? q->hval[v[i]] : (uint8_t)v[i]; }
    hdr_unpack(u, a, b); for (int k = 0; k < 3; k++) { const int i = a[k] - x[k], j = b[k] - y[k]; d += (int64_t)(i * i) * g_wt[top - x[k]] + (int64_t)(j * j) * g_wt[top - y[k]]; }
    if (d < *dist) { *dist = d; memcpy(o->v, c, 6); for (int k = 0; k < 3; k++) { o->e0[k] = (float)a[k]; o->e1[k] = (float)b[k]; } }
}
static inline void hdr_q(const float *e0, const float *e1, const float *s, line_t *o, const quant_t *q) {
    static const uint8_t ab[8] = {9, 9, 10, 10, 11, 11, 12, 12}, bb[8] = {7, 8, 6, 7, 8, 6, 7, 6}, cb[8] = {6, 6, 7, 7, 6, 8, 7, 7}, db[8] = {7, 6, 7, 6, 5, 6, 5, 6};
    int64_t dist = INT64_MAX; int x[3], y[3], mx = 0, mn = 0; for (int k = 0; k < 3; k++) { x[k] = r12(e0[k] / s[k]); y[k] = r12(e1[k] / s[k]); mx = y[k] > mx ? y[k] : mx; mn = x[k] > mn ? x[k] : mn; }
    if (mn > mx) for (int k = 0; k < 3; k++) { const int t = x[k]; x[k] = y[k]; y[k] = t; }
    int M = 0; for (int k = 1; k < 3; k++) if (y[k] > y[M]) M = k;
    if (x[M] > y[M]) { M = 0; }   // (the brightest channel falls while another rises: the last resort below)
    const int g = M == 1 ? 0 : 1, b = M == 2 ? 0 : 2;   // (the decoder swaps the major channel with red)
    const int span = y[M] - x[M], dg = y[M] - y[g], dh = y[M] - y[b], top = mx > mn ? mx : mn, e = iabs(dg - (x[M] - x[g])), f = iabs(dh - (x[M] - x[b])); int exact = -1;
    for (int mv = 7; mv >= 0; mv--) { const int sh = (mv >> 1) ^ 3;
        if (y[M] + 8 < ((1 << ab[mv]) << sh) && span + 8 < ((1 << cb[mv]) << sh) && dg + 8 < ((1 << bb[mv]) << sh) && dh + 8 < ((1 << bb[mv]) << sh) && e + 8 < ((1 << (db[mv] - 1)) << sh) && f + 8 < ((1 << (db[mv] - 1)) << sh)) { exact = mv; break; } }
    for (int mv = exact >= 2 ? exact : 7; mv >= 0 && x[M] <= y[M] && y[M] >= y[g] && y[M] >= y[b]; mv--) {
        const int sh = (mv >> 1) ^ 3, lim = (4095 >> sh);
        int A = sdiv(y[M], sh), C, B0, B1, D0, D1; if (A > lim) A = lim;
        if (A >> ab[mv]) continue;
        C = clampi(A - sdiv(x[M], sh), 0, (1 << cb[mv]) - 1);
        const int dl = 1 << (db[mv] - 1), bl = (1 << bb[mv]) - 1;   // (a channel too far below the brightest for the fields is raised to what they hold: it is weighed by how little it gives)
        B0 = clampi(A - sdiv(y[g], sh), 0, bl); B1 = clampi(A - sdiv(y[b], sh), 0, bl); D0 = clampi(A - B0 - C - sdiv(x[g], sh), -dl, dl - 1); D1 = clampi(A - B1 - C - sdiv(x[b], sh), -dl, dl - 1);
        int v0 = A & 255, v1 = (A >> 8 & 1) << 6 | (C & 63) | (mv & 1) << 7, v2 = (B0 & 63) | (mv >> 1 & 1) << 7, v3 = (B1 & 63) | (mv >> 2 & 1) << 7, v4 = D0 & 31, v5 = D1 & 31;
        const int om = 1 << mv; int b0 = 0, b1 = 0, b2 = 0, b3 = 0, b4 = 0, b5 = 0;   // (the six bits whose meaning the split chooses: bit 6 of v2..v5, bit 5 of v4, v5)
        if (om & 0xA4) b0 = A >> 9 & 1;
        if (om & 0x08) b2 = A >> 9 & 1;
        if (om & 0x50) { b4 = A >> 9 & 1; b5 = A >> 10 & 1; }
        if (om & 0xA0) b1 = A >> 10 & 1;
        if (om & 0xC0) b2 = A >> 11 & 1;
        if (om & 0x04) b1 = C >> 6 & 1;
        if (om & 0xE8) b3 = C >> 6 & 1;
        if (om & 0x20) b2 = C >> 7 & 1;
        if (om & 0x5B) { b0 = B0 >> 6 & 1; b1 = B1 >> 6 & 1; }
        if (om & 0x12) { b2 = B0 >> 7 & 1; b3 = B1 >> 7 & 1; }
        if (om & 0xAF) { b4 = D0 >> 5 & 1; b5 = D1 >> 5 & 1; }
        if (om & 0x05) { b2 = D0 >> 6 & 1; b3 = D1 >> 6 & 1; }
        v2 |= b0 << 6; v3 |= b1 << 6; v4 |= b2 << 6 | b4 << 5 | (M & 1) << 7; v5 |= b3 << 6 | b5 << 5 | (M >> 1) << 7;
        hdr_take((const int[6]){v0, v1, v2, v3, v4, v5}, x, y, top, o, q, &dist);
        if (dist < (int64_t)(q ? 256 * 6 : 256 * 3) << (mv == exact ? 2 * sh : 0)) break;
    }
    if (exact < 2 || dist > 256 * 6 * 64) hdr_take((const int[6]){sdiv(x[0], 4), sdiv(y[0], 4), sdiv(x[1], 4), sdiv(y[1], 4), sdiv(x[2], 5) | 128, sdiv(y[2], 5) | 128}, x, y, top, o, q, &dist);
    for (int k = 0; k < 3; k++) { o->e0[k] *= s[k]; o->e1[k] *= s[k]; }
}
static void h_256(const float *a, const float *b, int nc, const float *s, line_t *o) { (void)nc; hdr_q(a, b, s, o, NULL); }
static void h_192(const float *a, const float *b, int nc, const float *s, line_t *o) { (void)nc; hdr_q(a, b, s, o, &g_q192); }
static void h_64(const float *a, const float *b, int nc, const float *s, line_t *o) { (void)nc; hdr_q(a, b, s, o, &g_q64); }
static void h_40(const float *a, const float *b, int nc, const float *s, line_t *o) { (void)nc; hdr_q(a, b, s, o, &g_q40); }

static void fit_line(const f16 *c, int nc, const float *s, i16 m, quantize_fn q, const lev_t *L, float good, line_t *best) {
    float e0[4], e1[4]; line_t t;
    ends_line(c, nc, m, e0, e1); q(e0, e1, nc, s, best); best->err = assign(c, nc, m, best->e0, best->e1, L, best->idx, &best->w);
    if (best->err <= good) return;
    ends_axis(c, nc, m, e0, e1); q(e0, e1, nc, s, &t); t.err = assign(c, nc, m, t.e0, t.e1, L, t.idx, &t.w);
    if (t.err < best->err) *best = t;
    for (int it = 0; it < 2 && best->err > good; it++) {
        if (!ends_lsq(c, nc, m, best->w, e0, e1)) break;
        q(e0, e1, nc, s, &t); t.err = assign(c, nc, m, t.e0, t.e1, L, t.idx, &t.w);
        if (t.err >= best->err) break;
        *best = t; }
}

static inline void finish(uint8_t *out, const bits_t *ep, const bits_t *wt) {   // the weights run backwards from the block's last bit
    const uint64_t lo = ep->w[0] | rbit64(wt->w[1]), hi = ep->w[1] | rbit64(wt->w[0]); memcpy(out, &lo, 8); memcpy(out + 8, &hi, 8);
}
// RGB blocks, LDR and HDR: one line with 16 levels (QUANT_192 ends) or 12 (bytes), or two lines with 4 levels (QUANT_40) or 3 (QUANT_64), whichever is closest
static inline uint64_t pack4(uint64_t x) { x = (x | x >> 4) & 0x00FF00FF00FF00FFull; x = (x | x >> 8) & 0x0000FFFF0000FFFFull; return (x | x >> 16) & 0xFFFFFFFFull; }   // (eight bytes of 4 bits)
typedef struct { int cem; float good, two, bad; quantize_fn q256, q192, q64, q40; } rgb_t;
static int seed_of(unsigned m) {   // the partition shape closest to m
    typedef uint16_t u8v __attribute__((ext_vector_type(8))); int b = 0, be = 99;
    for (int i = 0; i < g_nmask; i += 8) { u8v v; memcpy(&v, g_mask + i, 16); v ^= (uint16_t)m; v -= v >> 1 & 0x5555; v = (v & 0x3333) + (v >> 2 & 0x3333); v = (v + (v >> 4)) & 0x0F0F; v = (v + (v >> 8)) & 31;   // (bits set)
        v = __builtin_elementwise_min(v, (u8v)(16 - v));
        const int lo = __builtin_reduce_min(v); if (lo < be) { be = lo; for (int k = 0; k < 8; k++) if (v[k] == lo) { b = i + k; break; } if (!be) break; } }
    return b;
}
typedef struct { line_t a, b; i16 in; float err; int shape, lev; } two_t;   // two lines: partition 0's, partition 1's, the texels of 1
static inline void line_once(const f16 *c, int nc, const float *s, i16 m, quantize_fn q, const lev_t *L, line_t *o) { float e0[4], e1[4]; ends_line(c, nc, m, e0, e1); q(e0, e1, nc, s, o); o->err = assign(c, nc, m, o->e0, o->e1, L, o->idx, &o->w); }
static void two_lines(const f16 *c, const float *s, const rgb_t *R, int p, int hard, two_t *o) {   // ... in shape p, kept in o when closer
    const i16 in = from16(g_mask[p]); line_t x, y;
    if (hard) { fit_line(c, 3, s, ~in, R->q40, &L4, R->good / 2, &x); fit_line(c, 3, s, in, R->q40, &L4, R->good / 2, &y); } else { line_once(c, 3, s, ~in, R->q40, &L4, &x); line_once(c, 3, s, in, R->q40, &L4, &y); }
    if (x.err + y.err < o->err) { o->err = x.err + y.err; o->a = x; o->b = y; o->shape = p; o->lev = 4; o->in = in; }
}
// pat: the block's own split (one of k_pat), -1 for one line, -2 unknown
static void rgb_block(const f16 *c, const float *s, const rgb_t *R, int pat, int hard, uint8_t *out) {
    const i16 all = (i16)-1; line_t l, r; int nl = 16; two_t o;
    if (pat == -1) line_once(c, 3, s, all, R->q192, &L16, &l); else fit_line(c, 3, s, all, R->q192, &L16, R->two, &l);
    o.err = l.err; o.shape = -1;
    if (l.err > R->two && pat >= 0) two_lines(c, s, R, g_pat[pat], 0, &o);
    if (o.err > R->bad && hard) {   // the search: the other endpoint range, then shapes of the block's own colours
        fit_line(c, 3, s, all, R->q256, &L12, R->good, &r); if (r.err < o.err) { l = r; nl = 12; o.err = r.err; o.shape = -1; }
        float e0[4], e1[4]; ends_axis(c, 3, all, e0, e1); f16 t = 0; for (int k = 0; k < 3; k++) t += c[k] * (e1[k] - e0[k]);
        unsigned m = pat >= 0 ? k_pat[pat] : to16(t > (max16(t) + min16(t)) / 2);
        for (int it = 0, last = -1; it < 2 && m && m != 0xFFFF; it++) {
            const int p = seed_of(m); if (p == last) break; last = p; two_lines(c, s, R, p, 1, &o); if (o.shape < 0) break;
            // (each texel to the line it is closer to: the shape of the next try)
            f16 dx = 0, dy = 0, wx, wy; uint8_t id[16]; assign(c, 3, all, o.a.e0, o.a.e1, &L16, id, &wx); assign(c, 3, all, o.b.e0, o.b.e1, &L16, id, &wy);
            for (int k = 0; k < 3; k++) { const f16 i = c[k] - (o.a.e0[k] + wx * (o.a.e1[k] - o.a.e0[k])), j = c[k] - (o.b.e0[k] + wy * (o.b.e1[k] - o.b.e0[k])); dx += i * i; dy += j * j; }
            m = to16(dy < dx);
        }
        if (o.shape >= 0) { line_t x, y; fit_line(c, 3, s, ~o.in, R->q64, &L3, R->good / 2, &x); fit_line(c, 3, s, o.in, R->q64, &L3, R->good / 2, &y); if (x.err + y.err < o.err) { o.a = x; o.b = y; o.lev = 3; } }
    }
    uint8_t v[16];
    if (o.shape >= 0) {
        bits_t e = {{(o.lev == 4 ? 0x42u : 0x51u) | 1u << 11 | (uint64_t)g_seed[o.shape] << 13 | (uint64_t)(R->cem << 2) << 23, 0}, 29}, w = {{0, 0}, 0};
        memcpy(v, o.a.v, 6); memcpy(v + 6, o.b.v, 6); if (o.lev == 4) put_quints(&e, v, 12, 3); else for (int i = 0; i < 12; i++) put(&e, v[i], 6);
        for (int i = 0; i < 16; i++) v[i] = o.in[i] ? o.b.idx[i] : o.a.idx[i];
        if (o.lev == 4) for (int i = 0; i < 16; i++) put(&w, v[i], 2); else put_trits(&w, v, 16, 0);
        finish(out, &e, &w); return;
    }
    bits_t e = {{(nl == 16 ? 0x242u : 0x251u) | (uint64_t)R->cem << 13, 0}, 17}, w = {{0, 0}, 0};
    if (nl == 16) { put_trits(&e, l.v, 6, 6); uint64_t x; memcpy(&x, l.idx, 8); uint64_t y; memcpy(&y, l.idx + 8, 8); w.w[0] = pack4(x) | pack4(y) << 32; }
    else { for (int i = 0; i < 6; i++) put(&e, l.v[i], 8); for (int i = 0; i < 16; i++) v[i] = k_c12[l.idx[i]]; put_trits(&w, v, 16, 2); }
    finish(out, &e, &w);
}

void bc7_to_astc(const uint8_t *bc, uint8_t *out, uint64_t n) {
    pthread_once(&g_once, tables); const i16 all = (i16)-1;
    for (uint64_t x = 0; x < n; x++, bc += 16, out += 16) {
        uint8_t in[64]; bcdec_bc7(bc, in, 16); f16 c[4]; unsigned amin;
#if defined(__aarch64__)
        const uint8x16x4_t px = vld4q_u8(in); amin = vminvq_u8(px.val[3]);
        for (int k = 0; k < 4; k++) c[k] = __builtin_convertvector((__attribute__((ext_vector_type(16))) uint8_t)px.val[k], f16);
#else
        amin = 255; for (int i = 0; i < 16; i++) { for (int k = 0; k < 4; k++) c[k][i] = in[4 * i + k]; if (in[4 * i + 3] < amin) amin = in[4 * i + 3]; }
#endif
        if (amin == 255) {
            static const rgb_t R = {8, 24, 48, 800, q_256, q_192, q_64, q_40}; const int mode = bc[0] ? __builtin_ctz(bc[0]) : 8; const unsigned b = bc[0] | (unsigned)bc[1] << 8;
            rgb_block(c, NULL, &R, mode == 1 ? (int)(b >> 2 & 63) : mode == 3 ? (int)(b >> 4 & 63) : mode == 7 ? (int)(b >> 8 & 63) : mode == 6 ? -1 : -2, 1, out); continue;
        }
        line_t l; fit_line(c, 4, NULL, all, q_192, &L8, 24, &l);
        if (l.err > 96) {   // alpha on weights of its own
            line_t a, b; const quant_t *q = &g_q48; float e0[4], e1[4];
            // (colour and alpha each on a line of its own; the swap that keeps the brighter end second turns the alpha ends too)
            f16 w; ends_axis(c, 3, all, e0, e1); ldr_q(e0, e1, 3, &a, q); a.err = assign(c, 3, all, a.e0, a.e1, &L4, a.idx, &a.w);
            if (ends_lsq(c, 3, all, a.w, e0, e1)) { line_t t; ldr_q(e0, e1, 3, &t, q); t.err = assign(c, 3, all, t.e0, t.e1, &L4, t.idx, &t.w); if (t.err < a.err) a = t; }
            const int lo = (int)min16(c[3]), hi = (int)max16(c[3]); b.e0[0] = q->val[lo]; b.e1[0] = q->val[hi]; b.v[0] = q->code[lo]; b.v[1] = q->code[hi]; b.err = assign(c + 3, 1, all, b.e0, b.e1, &L4, b.idx, &w);
            if (ends_lsq(c + 3, 1, all, w, e0, e1)) { line_t t; const int i = u8r(e0[0]), j = u8r(e1[0]); t.e0[0] = q->val[i]; t.e1[0] = q->val[j]; t.v[0] = q->code[i]; t.v[1] = q->code[j]; t.err = assign(c + 3, 1, all, t.e0, t.e1, &L4, t.idx, &t.w); if (t.err < b.err) b = t; }
            if (a.err + b.err < l.err) {
                bits_t e = {{0x442u | 12u << 13 | 3ull << 62, 0}, 17}, s = {{0, 0}, 0}; uint8_t v[8]; memcpy(v, a.v, 6); v[6] = b.v[0]; v[7] = b.v[1];
                put_trits(&e, v, 8, 4); for (int i = 0; i < 16; i++) put(&s, (uint64_t)(a.idx[i] | b.idx[i] << 2), 4);
                finish(out, &e, &s); continue;
            }
        }
        bits_t e = {{0x53u | 12u << 13, 0}, 17}, w = {{0, 0}, 0}; put_trits(&e, l.v, 8, 6);
        for (int i = 0; i < 16; i++) put(&w, l.idx[i], 3);
        finish(out, &e, &w);
    }
}

// Halves (finite, >= 0) in the 16-bit space ASTC interpolates HDR colours in (the inverse of C.2.15's conversion), over 16: the scale of the 12-bit ends
static inline f16 lns12(i16 h) {
    h = __builtin_elementwise_min(h, (i16)0x7BFF); const f16 mt = __builtin_convertvector((h & 0x3FF) << 3, f16), ec = __builtin_convertvector(h >> 10, f16);
    return ec * 128 + sel16(mt < 1536, mt * (1 / 48.0f), sel16(mt < 5632, (mt + 512) * (1 / 64.0f), (mt + 2048) * (1 / 80.0f)));
}
void bc6h_to_astc(const uint8_t *bc, uint8_t *out, uint64_t n) {
    pthread_once(&g_once, tables);
    for (uint64_t x = 0; x < n; x++, bc += 16, out += 16) {
        uint16_t in[48]; bcdec_bc6h_half(bc, in, 12, 0); f16 c[3];
#if defined(__aarch64__)
        const uint16x8x3_t p = vld3q_u16(in), q = vld3q_u16(in + 24);
        for (int k = 0; k < 3; k++) { i16 h; h.lo = __builtin_convertvector((__attribute__((ext_vector_type(8))) uint16_t)p.val[k], __typeof__(h.lo)); h.hi = __builtin_convertvector((__attribute__((ext_vector_type(8))) uint16_t)q.val[k], __typeof__(h.hi)); c[k] = lns12(h); }
#else
        for (int k = 0; k < 3; k++) { i16 h; for (int i = 0; i < 16; i++) h[i] = in[3 * i + k]; c[k] = lns12(h); }
#endif
        static const rgb_t R = {11, 48, 512, 20000, h_256, h_192, h_64, h_40};
        float s[3], mx[3], top = 0; for (int k = 0; k < 3; k++) { mx[k] = max16(c[k]); top = mx[k] > top ? mx[k] : top; }
        for (int k = 0; k < 3; k++) { s[k] = g_st[(int)(top - mx[k])]; if (s[k] != 1) c[k] *= s[k]; }   // (a dim channel's error counts by its share of the brightest)
        rgb_block(c, s, &R, (bc[0] & 3) == 3 ? -1 : (int)((bc[9] >> 5 | (unsigned)bc[10] << 3) & 31), top > 640, out);   // (no search in a block all under 2^-10: black)
    }
}

// ---------- block rows on several threads ----------
// A scene's baked light is some 100 MiB of blocks, seconds on one thread: the caller and up to four helper threads take the rows one by one. The helpers are made at the first
// large upload and sleep between uploads; a caller that finds them busy (another thread's upload) does its rows alone
typedef struct { int hdr; const uint8_t *src; size_t sp; uint32_t bx, rows; uint8_t *dst; size_t dp; _Atomic uint32_t next; } job_t;
static pthread_mutex_t g_user = PTHREAD_MUTEX_INITIALIZER, g_m = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_go = PTHREAD_COND_INITIALIZER, g_done = PTHREAD_COND_INITIALIZER;
static job_t *g_job; static uint64_t g_gen; static int g_active, g_helpers = -1;   // (under g_m; g_helpers under g_user)
static void job_run(job_t *j) {
    for (uint32_t y; (y = atomic_fetch_add_explicit(&j->next, 1, memory_order_relaxed)) < j->rows;) (j->hdr ? bc6h_to_astc : bc7_to_astc)(j->src + y * j->sp, j->dst + y * j->dp, j->bx);
}
static void *helper(void *arg) {
    (void)arg;
#if defined(__ANDROID__)
    pthread_setname_np(pthread_self(), "vk-bc-astc");
#endif
    uint64_t seen = 0; pthread_mutex_lock(&g_m);
    for (;;) {
        while (!g_job || g_gen == seen) pthread_cond_wait(&g_go, &g_m);
        job_t *j = g_job; seen = g_gen; g_active++; pthread_mutex_unlock(&g_m);
        job_run(j);
        pthread_mutex_lock(&g_m); if (!--g_active) pthread_cond_signal(&g_done);
    }
    return NULL;
}
void bc67_astc_rows(int hdr, const uint8_t *src, size_t src_pitch, uint32_t bx, uint32_t rows, uint8_t *dst, size_t dst_pitch) {
    job_t j = {hdr, src, src_pitch, bx, rows, dst, dst_pitch, 0};
    if (rows < 2 || (uint64_t)bx * rows < 1024 || pthread_mutex_trylock(&g_user)) { job_run(&j); return; }
    if (g_helpers < 0) { long n = sysconf(_SC_NPROCESSORS_ONLN) - 2; g_helpers = 0;
        for (int i = 0; i < 4 && i < n; i++) { pthread_t t; if (pthread_create(&t, NULL, helper, NULL)) break; pthread_detach(t); g_helpers++; } }
    if (g_helpers) { pthread_mutex_lock(&g_m); g_job = &j; g_gen++; pthread_cond_broadcast(&g_go); pthread_mutex_unlock(&g_m); }
    job_run(&j);
    if (g_helpers) { pthread_mutex_lock(&g_m); g_job = NULL; while (g_active) pthread_cond_wait(&g_done, &g_m); pthread_mutex_unlock(&g_m); }
    pthread_mutex_unlock(&g_user);
}
