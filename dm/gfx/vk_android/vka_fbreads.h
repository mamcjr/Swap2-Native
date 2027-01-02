// The open pass's attachments its draws sampled, by their place in vka_tex.c's set (up to nine image and level pairs): sampled, and those of them sampled before a game
// barrier that was taken inside the pass. A clear inside a pass follows the draws' rasterization order only, so a vertex shader of an earlier draw may still read the level:
// where a barrier came in between, the clear goes outside the pass. From Banana Native c6a81d55 and dd2453b1 (MIT). Vulkan-free: t_android_fbreads.c runs it
#ifndef VKA_FBREADS_H
#define VKA_FBREADS_H
typedef struct { unsigned sampled, ordered; } vkfb_reads;
static inline void vkfb_sample(vkfb_reads *r, unsigned slot, unsigned level, unsigned base, unsigned count) { if (level >= base && level - base < count) r->sampled |= 1u << slot; }
static inline void vkfb_pool(vkfb_reads *r, unsigned count) { r->sampled |= (1u << count) - 1; }   // a shader that reads the texture pool: any of them
static inline void vkfb_order(vkfb_reads *r) { r->ordered |= r->sampled; }
#endif
