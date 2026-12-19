#ifndef HENGEVM_JIT_REGION_H
#define HENGEVM_JIT_REGION_H

#include <stddef.h>
#include <stdint.h>

/* One executable region for translated blocks. Blocks are appended and never
   freed one by one. It can be reset in full or recycled one bank at a time.

   Two shapes. macOS: one MAP_JIT mapping, made writable per thread while code
   is copied in (rw_diff is 0). iOS: an executable mapping a debugger granted
   (StikDebug or the built-in helper) plus a writable alias of the same pages
   made with vm_remap; code is written through base + rw_diff and runs at base.
   Everything outside this file and the final copy in the translator sees only
   the executable addresses. HV_JIT_SPLIT=1 makes the macOS build use the iOS
   shape, to test it. */
typedef struct HvJitRegion {
    uint32_t *base;     /* executable addresses */
    intptr_t rw_diff;   /* writable alias = base + rw_diff (bytes), or 0 */
    size_t capacity;    /* in instructions */
    size_t used;        /* instructions reserved in the active bank */
    size_t limit;       /* in instructions; 0: all of it (HV_JIT_CAP: a smaller cache in the same region, to compare) */
    size_t bank_words;  /* 0: unbanked; otherwise the size of each of the equal banks */
    uint32_t bank;      /* the bank accepting new translations */
    int owned;          /* mapped here (closed here) rather than handed in */
} HvJitRegion;

#define HV_JIT_BANKS 4u

static inline uint32_t hv_jit_bank_count(const HvJitRegion *region) {
    return region->bank_words ? HV_JIT_BANKS : 1;
}

static inline uint32_t hv_jit_code_bank(const HvJitRegion *region, const uint32_t *code) {
    return region->bank_words ? (uint32_t)(((uintptr_t)code - (uintptr_t)region->base) /
                                           (region->bank_words * sizeof(uint32_t))) : 0;
}

int hv_jit_region_open(HvJitRegion *region, size_t bytes);
/* Use memory the host already has: rx executable, rw a writable alias of it (or rx itself on macOS MAP_JIT). */
int hv_jit_region_attach(HvJitRegion *region, void *rx, void *rw, size_t bytes);
void hv_jit_region_close(HvJitRegion *region);
/* Select the four-bank layout before any translations. Returns 0 on success. */
int hv_jit_enable_recycling(HvJitRegion *region);

/* Copy `words` instructions to start (an executable address) and make them runnable. */
void hv_jit_write(HvJitRegion *region, uint32_t *start, const void *src, size_t bytes);
void hv_jit_finish(HvJitRegion *region, uint32_t *start, size_t words);
/* hv_jit_finish for two ranges at once (a block's hot and cold parts): one wait for the instruction caches, not two. */
void hv_jit_finish2(HvJitRegion *region, uint32_t *a, size_t na, uint32_t *b, size_t nb);
/* After rewriting one B (an unconditional branch) as another B, which a CPU may run as it changes (Arm allows it for
   B): the instruction caches drop the line without waiting for them all to have done so. A CPU still running the old
   branch takes the way the old one went (chaining: the exit's stub, which follows the slot) until its cache lets go. */
void hv_jit_finish_branch(HvJitRegion *region, uint32_t *word);
void hv_jit_finish_words(HvJitRegion *region, uint32_t *const *words, size_t count);

/* Space for `words` instructions, or NULL when the region is full. */
uint32_t *hv_jit_reserve(HvJitRegion *region, size_t words);
void hv_jit_reset(HvJitRegion *region);

#endif
