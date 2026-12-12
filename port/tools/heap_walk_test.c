/*
 * P88: host test of the heap census's walk (port/src/plat/heap_walk.h). The 3DS's malloc is newlib's dlmalloc, which
 * the PC can't run, so this lays out a dlmalloc heap by hand (32-bit words: [prev_size][size | PREV_INUSE]) and checks:
 *  1. The walk finds every block: in use and free bytes and counts, the largest free piece, the top, the size classes
 *     and the biggest blocks in order, and in use + free == every byte of the heap (the census's check against
 *     malloc's own totals, mallinfo's arena and fordblks).
 *  2. Rule K6: with skipLast (DKR_HEAP_CENSUS_CHECK=2's break) the walk leaves a block out, and the same check must
 *     say WRONG.
 *  3. A smashed header stops the walk with ok = 0 instead of running off the heap.
 * Exit status 0 when all of them come out as they should.
 */
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include "plat/heap_walk.h"

static uint32_t sHeap[(4 * 1024 * 1024) / 4] __attribute__((aligned(8)));
static uintptr_t sAt;

static void chunk(uint32_t size, int prevInUse) {
    uint32_t *p = (uint32_t *) sAt;
    p[0] = 0;
    p[1] = size | (prevInUse ? 1U : 0U);
    sAt += size;
}

/* The census's check (plat_3ds.c heap_census_take): 1 when the walk disagrees with malloc's totals. */
static int wrong(const HeapWalk *w, uint32_t arena, uint32_t fordblks) {
    return !w->ok || w->freeBytes != fordblks || w->usedBytes + w->freeBytes != arena;
}

int main(void) {
    static const struct { uint32_t size; int used; } sLayout[] = {
        { 24, 1 },          { 40, 0 },           { 8200, 1 },  { 70000, 1 }, { 1056, 0 }, { 300000, 1 },
        { 1200000, 1 },     { 16, 1 },           { 65536, 0 }, { 2000000, 1 }, { 4096, 1 },
    };
    const int n = (int) (sizeof(sLayout) / sizeof(sLayout[0]));
    uint32_t usedBytes = 0, freeBytes = 0, usedCount = 0, freeCount = 0, largest = 0, arena, topSize = 40000;
    uintptr_t base = (uintptr_t) sHeap, top;
    HeapWalk w;
    int i, failures = 0;

    sAt = base;
    for (i = 0; i < n; i++) {
        /* A chunk's PREV_INUSE says whether the chunk before it is in use; the first chunk's is always set. */
        chunk(sLayout[i].size, i == 0 ? 1 : sLayout[i - 1].used);
        if (sLayout[i].used) {
            usedBytes += sLayout[i].size;
            usedCount++;
        } else {
            freeBytes += sLayout[i].size;
            freeCount++;
            largest = sLayout[i].size > largest ? sLayout[i].size : largest;
        }
    }
    top = sAt;
    chunk(topSize, sLayout[n - 1].used);
    freeBytes += topSize;
    freeCount++;
    arena = (uint32_t) (sAt - base);

    /* 1. The whole walk. */
    heap_walk(base, top, 0, &w);
    if (!w.ok || w.usedBytes != usedBytes || w.usedCount != usedCount || w.freeBytes != freeBytes ||
        w.freeCount != freeCount || w.largestFree != largest || w.topBytes != topSize || wrong(&w, arena, freeBytes)) {
        printf("FAIL walk: ok %d, used %u/%u in %u/%u, free %u/%u in %u/%u, largest %u/%u, top %u/%u\n", w.ok,
               w.usedBytes, usedBytes, w.usedCount, usedCount, w.freeBytes, freeBytes, w.freeCount, freeCount,
               w.largestFree, largest, w.topBytes, topSize);
        failures++;
    } else {
        printf("ok   walk: %u bytes in use in %u blocks, %u free in %u pieces, largest free %u, top %u; check: 0 wrong\n",
               w.usedBytes, w.usedCount, w.freeBytes, w.freeCount, w.largestFree, w.topBytes);
    }
    if (w.bigSize[0] != 2000000 || w.bigSize[1] != 1200000 || w.bigSize[2] != 300000 || w.bigSize[3] != 70000 ||
        w.bigAddr[0] != base + 24 + 40 + 8200 + 70000 + 1056 + 300000 + 1200000 + 16 + 65536 + 8) {
        printf("FAIL biggest: %u %u %u %u\n", w.bigSize[0], w.bigSize[1], w.bigSize[2], w.bigSize[3]);
        failures++;
    } else {
        printf("ok   biggest blocks in order, addresses of their data\n");
    }
    if (w.classCount[0] != 2 || w.classCount[1] != 2 || w.classCount[2] != 0 || w.classCount[3] != 1 ||
        w.classCount[4] != 1 || w.classCount[5] != 2 || w.classBytes[5] != 3200000) {
        printf("FAIL classes: %u %u %u %u %u %u\n", w.classCount[0], w.classCount[1], w.classCount[2],
               w.classCount[3], w.classCount[4], w.classCount[5]);
        failures++;
    } else {
        printf("ok   size classes\n");
    }

    /* 2. Rule K6: the break leaves the block before the top out; the check must say WRONG. */
    heap_walk(base, top, 1, &w);
    if (!wrong(&w, arena, freeBytes)) {
        printf("FAIL K6: the walk without its last block still matched malloc's totals\n");
        failures++;
    } else {
        printf("ok   K6 break (skipLast): check says WRONG (used %u of %u)\n", w.usedBytes, usedBytes);
    }

    /* 3. A smashed header (size 3) stops the walk. */
    ((uint32_t *) (base + 24 + 40))[1] = 3 | 1U;
    heap_walk(base, top, 0, &w);
    if (w.ok || !wrong(&w, arena, freeBytes)) {
        printf("FAIL smashed header: walk ok %d\n", w.ok);
        failures++;
    } else {
        printf("ok   smashed header stops the walk (ok 0, check WRONG)\n");
    }

    printf(failures == 0 ? "heap walk test: all passed\n" : "heap walk test: %d FAILED\n", failures);
    return failures != 0;
}
