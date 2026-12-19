/*
 * P88 heap census: a walk over a dlmalloc-style heap (newlib's malloc on the 3DS), shared by the census
 * (heap_census.c) and its host test (tools/heap_walk_test.c). Each chunk is [prev_size][size | PREV_INUSE][data...];
 * a chunk is in use when the chunk after it has PREV_INUSE set; the last chunk is the "top", always free. A size that
 * makes no sense (a foreign sbrk's fencepost, a smashed header) stops the walk with ok = 0.
 */
#ifndef HEAP_WALK_H
#define HEAP_WALK_H
#include <stdint.h>

#define HEAP_WALK_CLASSES 6 /* < 1 KB, < 16 KB, < 64 KB, < 256 KB, < 1 MB, 1 MB and up */
#define HEAP_WALK_BIG 6     /* The biggest blocks in use, kept with their addresses */

typedef struct HeapWalk {
    int ok;
    uint32_t usedBytes, usedCount, freeBytes, freeCount, largestFree, topBytes;
    uint32_t classBytes[HEAP_WALK_CLASSES], classCount[HEAP_WALK_CLASSES];
    uintptr_t bigAddr[HEAP_WALK_BIG]; /* Of the data, as malloc returned it */
    uint32_t bigSize[HEAP_WALK_BIG];
} HeapWalk;

static inline uint32_t heap_walk_word(uintptr_t p) {
    return *(const volatile uint32_t *) p;
}

static inline int heap_walk_class(uint32_t size) {
    return size < 1024 ? 0 : size < 16384 ? 1 : size < 65536 ? 2 : size < 262144 ? 3 : size < 1048576 ? 4 : 5;
}

/* base: the first chunk; top: the top chunk. skipLast (rule K6's break) leaves the chunk before the top out. */
static inline void heap_walk(uintptr_t base, uintptr_t top, int skipLast, HeapWalk *w) {
    uintptr_t p = base;
    int i, j;
    for (i = 0; i < (int) sizeof(*w); i++) {
        ((unsigned char *) w)[i] = 0;
    }
    w->ok = 1;
    while (p < top) {
        uint32_t size = heap_walk_word(p + 4) & ~3U, inUse;
        uintptr_t next = p + size;
        if (size < 16 || (size & 7) != 0 || next > top) {
            w->ok = 0;
            return;
        }
        if (skipLast && next == top) {
            break;
        }
        inUse = heap_walk_word(next + 4) & 1U;
        if (inUse) {
            int c = heap_walk_class(size);
            w->usedBytes += size;
            w->usedCount++;
            w->classBytes[c] += size;
            w->classCount[c]++;
            for (i = 0; i < HEAP_WALK_BIG; i++) {
                if (size > w->bigSize[i]) {
                    for (j = HEAP_WALK_BIG - 1; j > i; j--) {
                        w->bigSize[j] = w->bigSize[j - 1];
                        w->bigAddr[j] = w->bigAddr[j - 1];
                    }
                    w->bigSize[i] = size;
                    w->bigAddr[i] = p + 8;
                    break;
                }
            }
        } else {
            w->freeBytes += size;
            w->freeCount++;
            if (size > w->largestFree) {
                w->largestFree = size;
            }
        }
        p = next;
    }
    w->topBytes = heap_walk_word(top + 4) & ~3U;
    w->freeBytes += w->topBytes;
    w->freeCount++;
}
#endif
