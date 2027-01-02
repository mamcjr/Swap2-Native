// BC7 / unsigned BC6H blocks fitted into ASTC 4x4 (dm/gfx/vk_android/vka_bc67_astc.c) and BC6H into E5B9G9R9 (vka_bcdec.h), for a GPU without BC textures. The ASTC blocks are
// read back with a decoder written here from the specification (C.2), sharing nothing with the encoder: a wrong field shows as a wrong colour, not as agreement with itself
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <vulkan/vulkan_core.h>
#include "../../gfx/vk_android/vka_bcdec.h"

static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

// ---- an ASTC 4x4 decoder for 4x4 weight grids, one or two partitions, CEM 8, 11 and 12 ----
typedef struct { uint8_t b[16]; } blk;
static unsigned bits(const blk *k, int p, int n) { unsigned v = 0; for (int i = 0; i < n; i++) if (p + i < 128) v |= (unsigned)(k->b[(p + i) >> 3] >> ((p + i) & 7) & 1) << i; return v; }
static blk reversed(const blk *k) { blk r = {{0}}; for (int i = 0; i < 128; i++) if (k->b[i >> 3] >> (i & 7) & 1) r.b[(127 - i) >> 3] |= (uint8_t)(1 << ((127 - i) & 7)); return r; }
typedef struct { int levels, trit, quint, nb; } range;
static const range RC[] = {{256, 0, 0, 8}, {192, 1, 0, 6}, {160, 0, 1, 5}, {128, 0, 0, 7}, {96, 1, 0, 5}, {80, 0, 1, 4}, {64, 0, 0, 6}, {48, 1, 0, 4}, {40, 0, 1, 3}, {32, 0, 0, 5}, {24, 1, 0, 3}};
static int ise_bits(const range *r, int n) { return n * r->nb + (r->trit ? (8 * n + 4) / 5 : r->quint ? (7 * n + 2) / 3 : 0); }
static void ise(const blk *k, int p, const range *r, int n, int *digit, int *low) {
    for (int i = 0; i < n;) {
        int m[5] = {0}, T = 0; const int g = r->trit ? 5 : r->quint ? 3 : 1, end = p + ise_bits(r, n) ; (void)end;
        static const int tb[5] = {2, 2, 1, 2, 1}, qb[3] = {3, 2, 2};
        for (int j = 0, at = 0; j < g && i + j < n; j++) { m[j] = (int)bits(k, p, r->nb); p += r->nb; const int x = r->trit ? tb[j] : r->quint ? qb[j] : 0; T |= (int)bits(k, p, x) << at; p += x; at += x; }
        int d[5] = {0};
#define B(v, i) ((v) >> (i) & 1)
        if (r->trit) { int C;
            if ((T >> 2 & 7) == 7) { C = (T >> 5 & 7) << 2 | (T & 3); d[4] = d[3] = 2; } else { C = T & 31; if ((T >> 5 & 3) == 3) { d[4] = 2; d[3] = B(T, 7); } else { d[4] = B(T, 7); d[3] = T >> 5 & 3; } }
            if ((C & 3) == 3) { d[2] = 2; d[1] = B(C, 4); d[0] = B(C, 3) << 1 | (B(C, 2) & !B(C, 3)); } else if ((C >> 2 & 3) == 3) { d[2] = d[1] = 2; d[0] = C & 3; }
            else { d[2] = B(C, 4); d[1] = C >> 2 & 3; d[0] = B(C, 1) << 1 | (B(C, 0) & !B(C, 1)); }
        } else if (r->quint) { int C;
            if ((T >> 1 & 3) == 3 && !(T >> 5 & 3)) { d[2] = B(T, 0) << 2 | (B(T, 4) & !B(T, 0)) << 1 | (B(T, 3) & !B(T, 0)); d[1] = d[0] = 4; }
            else { if ((T >> 1 & 3) == 3) { d[2] = 4; C = (T >> 3 & 3) << 3 | (~(T >> 5) & 3) << 1 | B(T, 0); } else { d[2] = T >> 5 & 3; C = T & 31; }
                if ((C & 7) == 5) { d[1] = 4; d[0] = C >> 3 & 3; } else { d[1] = C >> 3 & 3; d[0] = C & 7; } }
        }
        for (int j = 0; j < g && i + j < n; j++) { digit[i + j] = d[j]; low[i + j] = m[j]; }
        i += g;
    }
}
static int colour_value(const range *r, int d, int m) {   // C.2.13
    if (!r->trit && !r->quint) { int v = 0; for (int s = 8 - r->nb; s > -r->nb; s -= r->nb) v |= s >= 0 ? m << s : m >> -s; return v & 255; }
    const int A = m & 1 ? 0x1FF : 0, x = m >> 1; int Bv, C;
    switch (r->levels) {
    case 192: Bv = x << 4 | x >> 4; C = 5; break;
    case 48: Bv = x << 6 | x; C = 22; break;
    case 40: Bv = x << 7 | x << 1 | x >> 1; C = 26; break;
    default: return -1;
    }
    const int T = (d * C + Bv) ^ A; return (A & 0x80) | T >> 2;
}
static int weight_value(const range *r, int d, int m) {   // C.2.17
    int v;
    if (r->trit && !r->nb) v = d == 0 ? 0 : d == 1 ? 32 : 63;
    else if (r->trit) { const int A = m & 1 ? 0x7F : 0, b = m >> 1; const int T = (d * 23 + (b << 6 | b << 2 | b)) ^ A; v = (A & 0x20) | T >> 2; }   // (12 levels: two bits)
    else v = r->nb == 2 ? m * 21 : r->nb == 3 ? m << 3 | m : m << 2 | m >> 2;
    return v > 32 ? v + 1 : v;
}
static int partition(unsigned seed, int x, int y) {   // C.2.21, two partitions, a small block
    x *= 2; y *= 2; uint32_t n = seed + 1024; n ^= n >> 15; n *= 0xEEDE0891u; n ^= n >> 5; n += n << 16; n ^= n >> 7; n ^= n >> 3; n ^= n << 6; n ^= n >> 17;
    unsigned s[4]; for (int i = 0; i < 4; i++) { s[i] = n >> 4 * i & 15; s[i] *= s[i]; }
    const int k = (int)seed + 1024, s1 = k & 1 ? (k & 2 ? 4 : 5) : 5, s2 = k & 1 ? 5 : (k & 2 ? 4 : 5);   // (two partitions: sh1 = bit 1 ? 4 : 5, sh2 = 5, swapped for an even seed)
    s[0] >>= s1; s[2] >>= s1; s[1] >>= s2; s[3] >>= s2;
    const unsigned a = (s[0] * (unsigned)x + s[1] * (unsigned)y + (n >> 14)) & 63, b = (s[2] * (unsigned)x + s[3] * (unsigned)y + (n >> 10)) & 63;
    return a >= b ? 0 : 1;
}
static int sx(int v, int n) { return v >> (n - 1) & 1 ? v - (1 << n) : v; }
static int c12(int v) { return v < 0 ? 0 : v > 4095 ? 4095 : v; }
static void hdr_ends(const int *v, int *e0, int *e1) {   // C.2.14 mode 11
    const int maj = v[4] >> 7 | (v[5] >> 7) << 1;
    if (maj == 3) { const int a[6] = {v[0] << 4, v[2] << 4, (v[4] & 127) << 5, v[1] << 4, v[3] << 4, (v[5] & 127) << 5}; for (int k = 0; k < 3; k++) { e0[k] = a[k]; e1[k] = a[k + 3]; } return; }
    const int mode = v[1] >> 7 | (v[2] >> 7) << 1 | (v[3] >> 7) << 2; int va = v[0] | B(v[1], 6) << 8, vb0 = v[2] & 63, vb1 = v[3] & 63, vc = v[1] & 63, vd0 = v[4] & 127, vd1 = v[5] & 127;
    static const int dbits[8] = {7, 6, 7, 6, 5, 6, 5, 6}; vd0 = sx(vd0 & ((1 << dbits[mode]) - 1), dbits[mode]); vd1 = sx(vd1 & ((1 << dbits[mode]) - 1), dbits[mode]);
    const int x0 = B(v[2], 6), x1 = B(v[3], 6), x2 = B(v[4], 6), x3 = B(v[5], 6), x4 = B(v[4], 5), x5 = B(v[5], 5), oh = 1 << mode;
    if (oh & 0xA4) va |= x0 << 9;
    if (oh & 0x08) va |= x2 << 9;
    if (oh & 0x50) va |= x4 << 9;
    if (oh & 0x50) va |= x5 << 10;
    if (oh & 0xA0) va |= x1 << 10;
    if (oh & 0xC0) va |= x2 << 11;
    if (oh & 0x04) vc |= x1 << 6;
    if (oh & 0xE8) vc |= x3 << 6;
    if (oh & 0x20) vc |= x2 << 7;
    if (oh & 0x5B) { vb0 |= x0 << 6; vb1 |= x1 << 6; }
    if (oh & 0x12) { vb0 |= x2 << 7; vb1 |= x3 << 7; }
    const int sh = (mode >> 1) ^ 3, q = 1 << sh; va *= q; vb0 *= q; vb1 *= q; vc *= q; vd0 *= q; vd1 *= q;
    e1[0] = c12(va); e1[1] = c12(va - vb0); e1[2] = c12(va - vb1); e0[0] = c12(va - vc); e0[1] = c12(va - vb0 - vc - vd0); e0[2] = c12(va - vb1 - vc - vd1);
    if (maj) { int t = e0[0]; e0[0] = e0[maj]; e0[maj] = t; t = e1[0]; e1[0] = e1[maj]; e1[maj] = t; }
}
// 16 texels of four values: LDR 0..65535, HDR half bits (alpha 1). 0 = not a block this decoder takes
static int astc(const uint8_t *in, int hdr, uint16_t out[64]) {
    blk k; memcpy(k.b, in, 16); const unsigned m = bits(&k, 0, 11); const int parts = (int)bits(&k, 11, 2) + 1;
    if (!(m & 3) || (m >> 2 & 3) || (m >> 5 & 3) != 2 || (m >> 7 & 3) || parts > 2) return 0;   // (a 4x4 grid)
    const int r = (int)((m & 3) << 1 | (m >> 4 & 1)), dual = m >> 10 & 1;
    static const range WR[2][8] = {{{0}, {0}, {2, 0, 0, 1}, {3, 1, 0, 0}, {4, 0, 0, 2}, {0}, {0}, {8, 0, 0, 3}}, {{0}, {0}, {0}, {12, 1, 0, 2}, {16, 0, 0, 4}, {0}, {0}, {0}}};
    const range *wr = &WR[m >> 9 & 1][r]; if (!wr->levels) return 0;
    const int nw = dual ? 32 : 16, wb = ise_bits(wr, nw); int cem, at;
    if (parts == 1) { cem = (int)bits(&k, 13, 4); at = 17; } else { if (bits(&k, 23, 2)) return 0; cem = (int)bits(&k, 25, 4); at = 29; }
    if (cem != 8 && cem != 11 && cem != 12) return 0;
    if ((cem == 11) != hdr) return 0;
    const int per = cem == 12 ? 8 : 6, nv = per * parts, left = 128 - at - wb - (dual ? 2 : 0), ccs = dual ? (int)bits(&k, 128 - wb - 2, 2) : -1;
    const range *cr = NULL; for (size_t i = 0; i < sizeof RC / sizeof *RC && !cr; i++) if (ise_bits(&RC[i], nv) <= left) cr = &RC[i];
    if (!cr) return 0;
    int d[40], l[40], v[16], w[32]; ise(&k, at, cr, nv, d, l); for (int i = 0; i < nv; i++) if ((v[i] = colour_value(cr, d[i], l[i])) < 0) return 0;
    const blk rv = reversed(&k); ise(&rv, 0, wr, nw, d, l); for (int i = 0; i < nw; i++) w[i] = weight_value(wr, d[i], l[i]);
    int e[2][2][4];
    for (int p = 0; p < parts; p++) { const int *c = v + per * p; int *a = e[p][0], *b = e[p][1];
        if (hdr) { hdr_ends(c, a, b); a[3] = b[3] = 0; continue; }
        const int sw = c[1] + c[3] + c[5] < c[0] + c[2] + c[4]; for (int i = 0; i < 4; i++) { a[i] = i < 3 || cem == 12 ? c[2 * i + sw] : 255; b[i] = i < 3 || cem == 12 ? c[2 * i + !sw] : 255; }
        if (sw) for (int i = 0; i < 2; i++) { a[i] = (a[i] + a[2]) >> 1; b[i] = (b[i] + b[2]) >> 1; } }
    for (int i = 0; i < 16; i++) { const int p = parts == 2 ? partition(bits(&k, 13, 10), i & 3, i >> 2) : 0;
        for (int c = 0; c < 4; c++) { const int ww = dual ? w[2 * i + (c == ccs)] : w[i];
            if (!hdr) { const int a = e[p][0][c] * 257, b = e[p][1][c] * 257; out[4 * i + c] = (uint16_t)((a * (64 - ww) + b * ww + 32) >> 6); continue; }
            if (c == 3) { out[4 * i + c] = 0x3C00; continue; }
            const int x = ((e[p][0][c] << 4) * (64 - ww) + (e[p][1][c] << 4) * ww + 32) >> 6, mm = x & 0x7FF, mt = mm < 512 ? 3 * mm : mm < 1536 ? 4 * mm - 512 : 5 * mm - 2048;
            const int h = (x >> 11) << 10 | mt >> 3; out[4 * i + c] = (uint16_t)(h > 0x7BFF ? 0x7BFF : h); } }
    return 1;
}

static double half(unsigned h) { const int e = h >> 10 & 31; return e ? ldexp(1024 + (h & 1023), e - 25) : ldexp(h & 1023, -24); }
static uint32_t rnd(void) { static uint32_t s = 1; s ^= s << 13; s ^= s >> 17; s ^= s << 5; return s; }
typedef struct { uint8_t b[16]; int p; } wr_t;
static void put_(wr_t *w, unsigned v, int n) { for (int i = 0; i < n; i++, w->p++) w->b[w->p >> 3] |= (uint8_t)((v >> i & 1) << (w->p & 7)); }

// rms of a BC7 block's texels against its ASTC block (of 255), -1 = not readable
static double err7(const uint8_t *bc) {
    uint8_t t[64], a[16]; uint16_t o[64]; bcdec_bc7(bc, t, 16); bc7_to_astc(bc, a, 1); if (!astc(a, 0, o)) return -1;
    double e = 0; for (int i = 0; i < 64; i++) { const double d = t[i] - o[i] / 257.0; e += d * d; } return sqrt(e / 64);
}
// ... of a BC6H block, relative to its brightest value; *over: the brightest value read back, relative to it too
static double err6(const uint8_t *bc, double *over) {
    uint16_t t[48], o[64]; uint8_t a[16]; bcdec_bc6h_half(bc, t, 12, 0); bc6h_to_astc(bc, a, 1); if (!astc(a, 1, o)) return -1;
    double mx = ldexp(1, -14), e = 0, top = 0; for (int i = 0; i < 48; i++) if (half(t[i]) > mx) mx = half(t[i]);
    for (int i = 0; i < 16; i++) for (int c = 0; c < 3; c++) { const double x = half(t[3 * i + c]), y = half(o[4 * i + c]); e += (x - y) * (x - y); if (y > top) top = y; }
    *over = top / mx; return sqrt(e / 48) / mx;
}
static void bc7_mode6(uint8_t *b, const int *e0, const int *e1) {   // one line, RGBA, 7 bits and a shared low bit an end, 16 levels
    wr_t w = {{0}, 0}; put_(&w, 64, 7); for (int c = 0; c < 4; c++) { put_(&w, (unsigned)e0[c] >> 1, 7); put_(&w, (unsigned)e1[c] >> 1, 7); } put_(&w, 1, 1); put_(&w, 1, 1);
    for (int i = 0; i < 16; i++) put_(&w, rnd() & (i ? 15 : 7), i ? 4 : 3);
    memcpy(b, w.b, 16);
}
static void bc7_mode3(uint8_t *b, int shape, const int e[4][3]) {   // two lines, RGB, 7 bits and a low bit of its own an end, 4 levels
    wr_t w = {{0}, 0}; put_(&w, 8, 4); put_(&w, (unsigned)shape, 6); for (int c = 0; c < 3; c++) for (int i = 0; i < 4; i++) put_(&w, (unsigned)e[i][c] >> 1, 7);
    for (int i = 0; i < 4; i++) put_(&w, rnd() & 1, 1);
    while (w.p < 128) put_(&w, rnd() & 1, 1);
    memcpy(b, w.b, 16);
}
static void bc6_mode11(uint8_t *b, const int *e0, const int *e1) {   // one region, 10 bits an end, 16 levels
    wr_t w = {{0}, 0}; put_(&w, 3, 5); for (int c = 0; c < 3; c++) put_(&w, (unsigned)e0[c], 10); for (int c = 0; c < 3; c++) put_(&w, (unsigned)e1[c], 10);
    for (int i = 0; i < 16; i++) put_(&w, rnd() & (i ? 15 : 7), i ? 4 : 3);
    memcpy(b, w.b, 16);
}

int main(void) {
    uint8_t b[16]; double over;
    {   // BC7, one line: opaque, then with alpha, ends up to 60 apart
        double s = 0, sa = 0, mx = 0; int bad = 0; const int N = 4000;
        for (int n = 0; n < N; n++) for (int al = 0; al < 2; al++) { int e0[4], e1[4]; for (int c = 0; c < 4; c++) { e0[c] = (int)(rnd() % 196) + 1; e1[c] = e0[c] + (int)(rnd() % 60); } if (!al) e0[3] = e1[3] = 255;
            bc7_mode6(b, e0, e1); const double e = err7(b); if (e < 0) bad++; else { if (al) sa += e * e; else s += e * e; if (e > mx) mx = e; } }
        CHECK(!bad, "BC7 one line: %d blocks not readable as ASTC", bad); CHECK(sqrt(s / N) < 1.2, "BC7 one line, opaque: rms %.2f of 255", sqrt(s / N)); CHECK(sqrt(sa / N) < 2.5, "BC7 one line, alpha: rms %.2f", sqrt(sa / N));
        CHECK(mx < 6, "BC7 one line: worst block %.2f", mx);
    }
    {   // BC7, two lines, each of the 64 shapes: the two colours far apart
        double s = 0, mx = 0; int bad = 0; for (int p = 0; p < 64; p++) for (int n = 0; n < 40; n++) { int e[4][3];
            for (int c = 0; c < 3; c++) { e[0][c] = (int)(rnd() % 90); e[1][c] = e[0][c] + (int)(rnd() % 30); e[2][c] = 130 + (int)(rnd() % 90); e[3][c] = e[2][c] + (int)(rnd() % 30); }
            bc7_mode3(b, p, (const int(*)[3])e); const double r = err7(b); if (r < 0) bad++; else { s += r * r; if (r > mx) mx = r; } }
        CHECK(!bad, "BC7 two lines: %d blocks not readable", bad); CHECK(sqrt(s / 2560) < 9, "BC7 two lines: rms %.2f of 255", sqrt(s / 2560)); CHECK(mx < 45, "BC7 two lines: worst %.2f", mx);
    }
    {   // any bits at all: every mode, reserved ones too, gives a block that reads back
        int bad = 0; for (int n = 0; n < 40000; n++) { for (int i = 0; i < 16; i++) b[i] = (uint8_t)rnd(); if (n & 1) b[0] = (uint8_t)(1u << (n >> 1 & 7)); if (err7(b) < 0) bad++; }
        memset(b, 0, 16); if (err7(b) != 0) bad++;
        CHECK(!bad, "BC7 random blocks: %d not readable", bad);
    }
    {   // BC6H, one region: grey-ish light from dim to bright
        double s = 0, mx = 0, om = 0; int bad = 0; const int N = 8000;
        for (int n = 0; n < N; n++) { int e0[3], e1[3]; const int base = (int)(rnd() % 800) + 100; for (int c = 0; c < 3; c++) { e0[c] = base + (int)(rnd() % 30); e1[c] = base + 30 + (int)(rnd() % 30); }
            bc6_mode11(b, e0, e1); const double e = err6(b, &over); if (e < 0) bad++; else { s += e * e; if (e > mx) mx = e; if (over > om) om = over; } }
        CHECK(!bad, "BC6H one region: %d blocks not readable", bad); CHECK(sqrt(s / N) < 0.03, "BC6H one region: rms %.4f of the brightest", sqrt(s / N)); CHECK(mx < 0.12 && om < 1.2, "BC6H one region: worst %.3f, brightest %.2f of it", mx, om);
    }
    {   // any bits, and near-black blocks: none of the dark ones may come out bright (a rounding that changed an end field's top bits turned black into 2.0). Random bits make
        // channels that run against each other over 30 octaves, which no texture holds and no line follows: few of those may overshoot
        int bad = 0, far = 0; double om = 0; for (int n = 0; n < 60000; n++) { for (int i = 0; i < 16; i++) b[i] = (uint8_t)rnd(); if (n & 1) { for (int i = 1; i < 10; i++) b[i] = 0; b[0] = (uint8_t)((n & 2 ? 3 : 2) | (rnd() & 1) << 5); }
            const double e = err6(b, &over); if (e < 0) bad++; else if (n & 1) { if (over > om) om = over; } else far += over > 1.6; }
        memset(b, 0, 16); b[0] = 3; if (err6(b, &over) != 0) bad++;
        CHECK(!bad, "BC6H random blocks: %d not readable", bad); CHECK(om < 1.6, "BC6H near-black blocks: brightest value %.2f times the block's own", om); CHECK(far < 300, "BC6H random blocks: %d of 30000 over 1.6 times their brightest", far);
    }
    {   // the rows on several threads: the bytes of one thread, the pitches kept, twice (the helpers sleep and wake)
        enum { BX = 200, R = 37, SP = BX * 16 + 48, DP = BX * 16 + 32 }; uint8_t *s = malloc(SP * R), *d = malloc(DP * R), *o = malloc(BX * 16); for (int i = 0; i < SP * R; i++) s[i] = (uint8_t)rnd();
        for (int k = 0; k < 4; k++) { const int dec = k & 1 ? VKA_BC6U_ASTC : VKA_BC7_ASTC; memset(d, 0x5A, DP * R); vka_bc_transcode_rows(dec, s, SP, BX, R, d, DP); int ok = 1;
            for (int y = 0; y < R; y++) { (k & 1 ? bc6h_to_astc : bc7_to_astc)(s + y * SP, o, BX); ok &= !memcmp(o, d + y * DP, BX * 16); for (int i = BX * 16; i < DP; i++) ok &= d[y * DP + i] == 0x5A; }
            CHECK(ok, "rows on several threads, pass %d", k); }
        free(s); free(d); free(o);
    }
    {   // E5B9G9R9: within half a step of the largest component's exponent, over every exponent and at the ends of the range
        int bad = 0; for (int n = 0; n < 200000; n++) { uint16_t h[3]; const int e = (int)(rnd() % 31); h[n % 3] = (uint16_t)(e << 10 | (rnd() & 1023)); h[(n + 1) % 3] = (uint16_t)(rnd() % (h[n % 3] + 1u)); h[(n + 2) % 3] = (uint16_t)(rnd() % (h[n % 3] + 1u));
            const uint32_t v = vka_e5b9g9r9(h); const double u = ldexp(1, (int)(v >> 27) - 24), mx = half(h[n % 3]);
            for (int c = 0; c < 3; c++) { const double x = (v >> 9 * c & 511) * u, y = half(h[c]); if (fabs(x - y) > u / 2 && !(y > 65280)) bad++; } if (mx > ldexp(1, -14) && u / mx > 1 / 255.0) bad++; }
        const uint16_t z[3] = {0, 0, 0}, top[3] = {0x7BFF, 0, 1}; CHECK(!(vka_e5b9g9r9(z) & 0x7FFFFFF), "E5B9G9R9: black"); CHECK(vka_e5b9g9r9(top) == (31u << 27 | 511), "E5B9G9R9: the largest half");
        CHECK(!bad, "E5B9G9R9: %d values off", bad);
        int e0[3] = {300, 320, 340}, e1[3] = {360, 380, 400}; bc6_mode11(b, e0, e1); uint16_t t[48], want[3]; bcdec_bc6h_half(b, t, 12, 0); uint32_t o[6 * 4]; memset(o, 0x5A, sizeof o); vka_bc_rows(VKA_BC6U_E5, b, 16, 1, 1, (uint8_t *)o, 24); int ok = 1;
        for (int i = 0; i < 16; i++) { memcpy(want, t + 3 * i, 6); ok &= o[(i >> 2) * 6 + (i & 3)] == vka_e5b9g9r9(want); } for (int r = 0; r < 4; r++) ok &= o[r * 6 + 4] == 0x5A5A5A5A && o[r * 6 + 5] == 0x5A5A5A5A;
        CHECK(ok, "BC6H into E5B9G9R9: one word a texel, inside the row");
    }
    printf("t_android_bc67: %s\n", fails ? "FAILED" : "ok");
    return fails != 0;
}
