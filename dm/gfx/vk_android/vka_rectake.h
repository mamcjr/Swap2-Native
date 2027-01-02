// Command records the replay reads more than once, copied out of the game's command memory first. The replay follows the game on a thread of its own; a game that records over a
// list still being replayed changes a record between two reads. An indirect dispatch whose argument address read 0 when its buffer was looked up and not 0 when its group
// counts were copied gave the driver a copy from a null buffer, which closes the app (seen in Ocarina of Time by 3decker-NX, 4073fc866; the idea is theirs, the code is not).
// Vulkan-free: t_android_fbreads.c runs it
#ifndef VKA_RECTAKE_H
#define VKA_RECTAKE_H
#include <stddef.h>
#include <string.h>
#define VKA_REC_FENCE() __asm__ volatile("" ::: "memory")   // (the compiler may not read the record again in place of the copy)
static inline void vka_rec_take(void *to, const void *rec, size_t n) { memcpy(to, rec, n); VKA_REC_FENCE(); }
static inline int vka_rec_moved(const void *taken, const void *rec, size_t n) { VKA_REC_FENCE(); return memcmp(taken, rec, n) != 0; }
#endif
