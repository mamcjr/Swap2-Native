// The DLSS input sizes GetOptimalSettings answers (dm/gfx/nvn/nvn_dlss_range.h; hle_nvn.c): without a range the optimal size alone, with one ceil(output / lower_div) to
// ceil(output / upper_div), always holding the optimal size; and DM_NVN_DLSS_RANGE's text
#include <stdio.h>
#include "../../gfx/nvn/nvn_dlss_range.h"

static int fails;
static void want(const char *what, nvn_dlss_sizes s, int ow, int oh, int lw, int lh, int hw, int hh) {
    if (s.opt_w == ow && s.opt_h == oh && s.lo_w == lw && s.lo_h == lh && s.hi_w == hw && s.hi_h == hh) return;
    fails++; printf("FAIL %s: %dx%d, %dx%d to %dx%d\n", what, s.opt_w, s.opt_h, s.lo_w, s.lo_h, s.hi_w, s.hi_h);
}
static void env(const char *e, int ok, int lo, int up) {   // over a profile's 4 1
    int a = 4, b = 1, r = nvn_dlss_range_env(e, &a, &b);
    if (r != ok || a != (ok ? lo : 4) || b != (ok ? up : 1)) { fails++; printf("FAIL \"%s\": %d, %d %d\n", e, r, a, b); }
}
int main(void) {
    want("no range", nvn_dlss_sizes_of(1536, 864, 2, 0, 0), 768, 432, 768, 432, 768, 432);
    want("no range, rounded up", nvn_dlss_sizes_of(2560, 1441, 3, 0, 0), 854, 481, 854, 481, 854, 481);
    want("Requiem, 3 2", nvn_dlss_sizes_of(1536, 864, 2, 3, 2), 768, 432, 512, 288, 768, 432);
    want("Xenoblade Chronicles, 4 1", nvn_dlss_sizes_of(1536, 864, 2, 4, 1), 768, 432, 384, 216, 1536, 864);   // (it renders at 1024x576)
    want("a factor above lower_div", nvn_dlss_sizes_of(1920, 1080, 3, 2, 1), 640, 360, 640, 360, 1920, 1080);
    want("a factor below upper_div", nvn_dlss_sizes_of(1920, 1080, 1, 4, 2), 1920, 1080, 480, 270, 1920, 1080);
    want("out of order", nvn_dlss_sizes_of(1536, 864, 2, 1, 3), 768, 432, 768, 432, 768, 432);
    want("upper 0", nvn_dlss_sizes_of(1536, 864, 2, 3, 0), 768, 432, 768, 432, 768, 432);
    env("3,2", 1, 3, 2); env("0", 1, 0, 0); env("2,2", 1, 2, 2); env("2,3", 0, 0, 0); env("3", 0, 0, 0); env("3,2x", 0, 0, 0); env("17,1", 0, 0, 0); env("", 0, 0, 0);
    if (!fails) printf("t_nvn_dlssrange: ok\n");
    return fails != 0;
}
