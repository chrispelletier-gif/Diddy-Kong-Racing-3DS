/*
 * The largest block malloc can give now, found by trying (2026-12-11).
 *
 * The old probe (bugreport_3ds.c largest_block_kb, net_3ds.c largest_kb_now) called malloc and freed the block at
 * once. GCC (devkitARM 16.1, -O2 and up) knows malloc and free and removes such a pair as dead code, taking the
 * malloc as successful, so the probe never allocated anything: it printed the heap's total free memory less about
 * 3 KB as "largest block". Every send_errors.txt line since 2026-12-05 ("largest block 1484 KB" next to a 64 KB
 * allocation that failed) came from that. Here malloc and free are called through volatile pointers, which the
 * compiler can't see through. HEAP_PROBE_BREAK (rule K6, host test only) calls them directly, the old way.
 */
#ifndef HEAP_PROBE_H
#define HEAP_PROBE_H
#include <stdlib.h>

/* KB; upToKb: where the search starts (the heap's free total). */
static inline unsigned long heap_probe_largest_kb(unsigned long upToKb) {
#ifndef HEAP_PROBE_BREAK
    static void *(*volatile allocFn)(size_t) = malloc;
    static void (*volatile freeFn)(void *) = free;
#define HEAP_PROBE_ALLOC(n) allocFn(n)
#define HEAP_PROBE_FREE(p) freeFn(p)
#else
#define HEAP_PROBE_ALLOC(n) malloc(n)
#define HEAP_PROBE_FREE(p) free(p)
#endif
    unsigned long low = 0, high = upToKb + 1; /* low fits, high does not */
    while (high - low > 1) {
        unsigned long mid = (low + high) / 2;
        void *p = HEAP_PROBE_ALLOC(mid * 1024);
        if (p != NULL) {
            HEAP_PROBE_FREE(p);
            low = mid;
        } else {
            high = mid;
        }
    }
#undef HEAP_PROBE_ALLOC
#undef HEAP_PROBE_FREE
    return low;
}

#endif
