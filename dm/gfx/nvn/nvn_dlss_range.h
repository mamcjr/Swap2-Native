// The input sizes nvnDlssNetworkBuilderGetOptimalSettings answers (hle_nvn.c): the optimal one (the output over the method's factor) and the range a game may render in.
// Without a range (lower_div 0: no dlss_input_range in the profile) both bounds are the optimal size. With one it goes from ceil(out / lower_div) to ceil(out / upper_div),
// widened if need be to hold the optimal size. From Banana Native 33fd93a4 (MIT). Free of NVN, for dm/host/tests/t_nvn_dlssrange.c
#ifndef NVN_DLSS_RANGE_H
#define NVN_DLSS_RANGE_H
#include <stdio.h>

typedef struct { int opt_w, opt_h, lo_w, lo_h, hi_w, hi_h; } nvn_dlss_sizes;   // lo: the smallest input, hi: the largest

static inline int nvn_dlss_cdiv(int v, int d) { return (v + d - 1) / d; }
static inline int nvn_dlss_range_ok(int lower_div, int upper_div) { return upper_div >= 1 && lower_div >= upper_div && lower_div <= 16; }
// w x h: the network's output; factor: output / input of its method; lower_div >= upper_div >= 1, or lower_div 0: no range
static inline nvn_dlss_sizes nvn_dlss_sizes_of(int w, int h, int factor, int lower_div, int upper_div) {
    nvn_dlss_sizes s;
    s.opt_w = s.lo_w = s.hi_w = nvn_dlss_cdiv(w, factor); s.opt_h = s.lo_h = s.hi_h = nvn_dlss_cdiv(h, factor);
    if (!nvn_dlss_range_ok(lower_div, upper_div)) return s;
    int lw = nvn_dlss_cdiv(w, lower_div), lh = nvn_dlss_cdiv(h, lower_div), uw = nvn_dlss_cdiv(w, upper_div), uh = nvn_dlss_cdiv(h, upper_div);
    if (lw < s.lo_w) s.lo_w = lw;
    if (lh < s.lo_h) s.lo_h = lh;
    if (uw > s.hi_w) s.hi_w = uw;
    if (uh > s.hi_h) s.hi_h = uh;
    return s;
}
// DM_NVN_DLSS_RANGE=<lower>,<upper> in place of the profile's pair in *lo, *up; "0": no range. 0 when the text is neither (the profile's pair stays)
static inline int nvn_dlss_range_env(const char *e, int *lo, int *up) {
    int a = 0, b = 0; char junk;
    int n = sscanf(e, "%d,%d%c", &a, &b, &junk);
    if (n == 1 && a == 0 && e[0] == '0' && !e[1]) { *lo = *up = 0; return 1; }
    if (n != 2 || !nvn_dlss_range_ok(a, b)) return 0;
    *lo = a; *up = b; return 1;
}
#endif
