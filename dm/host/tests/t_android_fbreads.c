// vka_fbreads.h: only what was sampled before a game barrier orders a later clear. vka_rectake.h: a record is the one taken, whatever the game writes over it
#include <assert.h>
#include <stdio.h>
#include "../../gfx/vk_android/vka_fbreads.h"
#include "../../gfx/vk_android/vka_rectake.h"
int main(void) {
    vkfb_reads r = {0};
    vkfb_sample(&r, 0, 3, 0, 3); assert(!r.sampled);          // levels 0-2 of a target drawn at 3
    vkfb_sample(&r, 2, 1, 1, 1); assert(r.sampled == 4 && !r.ordered);   // no barrier yet: a clear may stay in the pass
    vkfb_order(&r); assert(r.ordered == 4);
    vkfb_sample(&r, 1, 0, 0, 1); assert(r.ordered == 4);       // sampled after the barrier
    vkfb_pool(&r, 9); vkfb_order(&r); assert(r.ordered == 0x1ff);
    r = (vkfb_reads){0}; vkfb_pool(&r, 0); assert(!r.sampled);
    struct { int x; unsigned long long ind; } rec = {1, 0}, t;
    vka_rec_take(&t, &rec, sizeof t); assert(!vka_rec_moved(&t, &rec, sizeof t));
    rec.ind = 0x1000; assert(!t.ind && vka_rec_moved(&t, &rec, sizeof t));
    puts("t_android_fbreads: ok"); return 0;
}
