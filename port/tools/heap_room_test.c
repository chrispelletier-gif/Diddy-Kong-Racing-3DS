/*
 * DKR_O3DS_HEAP_ROOM (src/plat/heap_room.h): a long Old 3DS session of level loads in a model of the console's C heap,
 * sized and filled from lean run 10's census (#745, build 15, at its last menu load after 10.5 h):
 *   heap 31,343 KB = 29,926 KB in use + 1,417 KB free; held for the whole run: ROM copy 12,288 KB, game pool
 *   8,192 KB, socket buffer 512 KB, one more 1 MB+ block (2,430 KB), 5 blocks of 256 KB-1 MB (2,080 KB), 18 of
 *   64-256 KB (1,792 KB); the rest churns with the levels: ~700 textures (684 blocks of 1-16 KB = 2,422 KB, 15 of
 *   16-64 KB = 449 KB) and ~3,900 small blocks under 1 KB (272 KB).
 * The model is first-fit with neighbours merged (src/plat/net_arena.c); newlib's dlmalloc is best-fit by size bins,
 * so the counts are the model's, not the console's: what the test holds is the difference between the two pool sizes.
 *   1) The defaults: Old 3DS + room 1 -> pool 4096 KB, room 2 -> also ROM trim 2; room 0 and the New 3DS keep 8192 KB
 *      and no trim.
 *   2) 400 level loads (a 10.5 h lean run is ~300) with room 0 (the build 15 layout): decodes fail and the largest free piece ends far below a
 *      32 KB decode, as on #745 (if the model stops showing the failure, the test says so: it no longer tests much).
 *   3) The same 400 loads with room 1: no decode fails, the largest free piece at every load's end is at least 1 MB,
 *      and no level's pool need (1.8-3.2 MB, as measured) overflows the 4 MB pool.
 * Rule K6: built with -DHEAP_ROOM_BREAK (the switch ignored: the pool stays 8192 KB) part 3 must fail.
 *   gcc -O2 -Wall -Werror -std=gnu99 -Iport/src -o t port/tools/heap_room_test.c port/src/plat/net_arena.c && ./t
 */
#include "plat/heap_room.h"
#include "plat/net_arena.h"

#include <stdio.h>
#include <stdlib.h>

#define KB 1024u
#define HEAP_KB 31343u
#define LEVELS 400
#define MAX_TEX 1400
#define MAX_SMALL 8000

static int sFailed;
static unsigned int sSeed;

static unsigned int rnd(void) {
    sSeed = sSeed * 1103515245u + 12345u;
    return (sSeed >> 8) & 0xFFFFFF;
}

static void check(int ok, const char *what) {
    if (!ok) {
        printf("  FAIL: %s\n", what);
        sFailed++;
    }
}

/* A decode's size, width x height x 4 with at most 8,192 texels (TMEM): mostly small (the census's 1-16 KB blocks
   average 3.6 KB), now and then 16 or 32 KB (sky, track walls, portraits). */
static size_t texture_size(void) {
    unsigned int r = rnd() % 100;
    if (r < 1) {
        return 32 * KB; /* 64x128 */
    }
    if (r < 3) {
        return 16 * KB; /* 64x64 */
    }
    if (r < 18) {
        return 8 * KB; /* 32x64 */
    }
    if (r < 48) {
        return 4 * KB; /* 32x32 */
    }
    if (r < 78) {
        return 2 * KB; /* 16x32 */
    }
    return KB; /* 16x16 */
}

typedef struct Session {
    unsigned long failed, failedBig, overflowed;
    size_t smallestLargest; /* The smallest "largest free piece" at a load's end (after load 20) */
    size_t lastLargest, lastFree;
} Session;

static void session(int room, Session *out) {
    static unsigned char heap[HEAP_KB * KB];
    static void *tex[MAX_TEX], *small[MAX_SMALL], *over[64];
    int nTex = 0, nSmall = 0, nOver = 0, lv, i;
    unsigned int poolKb = (unsigned int) heap_room_pool_kb(1, room, 8192);
    static const unsigned int fixedKb[] = { 12288, 0, 512, 2430, 416, 416, 416, 416, 416, 100, 100, 100, 100, 100, 100,
                                            100, 100, 100, 100, 100, 100, 100, 100, 100, 92, 92, 92 };
    sSeed = 2026;
    net_arena_init(heap, sizeof(heap));
    out->failed = out->failedBig = out->overflowed = 0;
    out->smallestLargest = sizeof(heap);
    for (i = 0; i < (int) (sizeof(fixedKb) / sizeof(fixedKb[0])); i++) {
        unsigned int kb = i == 1 ? poolKb : fixedKb[i];
        if (net_arena_alloc(kb * KB - 16) == NULL) {
            check(0, "the start-up blocks don't fit the model heap");
        }
    }
    for (lv = 0; lv < LEVELS; lv++) {
        NetArenaStats st;
        unsigned int needKb = 1800 + rnd() % 1400; /* The pool at a load's end: 1.8-3.2 MB (#745, P88) */
        int count = 600 + (int) (rnd() % 200);
        for (i = 0; i < nOver; i++) {
            net_arena_free(over[i]);
        }
        nOver = 0;
        if (needKb > poolKb) { /* memory.c's overflow: what the pool can't fit, from the C heap (16 KB slots) */
            unsigned int k;
            out->overflowed++;
            for (k = poolKb; k < needKb && nOver < 64; k += 16) {
                over[nOver] = net_arena_alloc(16 * KB);
                nOver += over[nOver] != NULL;
            }
        }
        for (i = 0; i < nTex; i++) { /* The level's textures go; about 1 in 10 stay (fonts, HUD, menus) */
            if (rnd() % 10 != 0 || i >= 80) {
                net_arena_free(tex[i]);
                tex[i--] = tex[--nTex];
            }
        }
        for (i = 0; i < nSmall; i++) { /* Small blocks (records, lists, strings): half churn each load */
            if (rnd() % 2 == 0) {
                net_arena_free(small[i]);
                small[i--] = small[--nSmall];
            }
        }
        for (i = 0; i < count; i++) {
            size_t size = texture_size();
            void *p = net_arena_alloc(size);
            int s;
            for (s = 0; s < 6 && nSmall < MAX_SMALL; s++) { /* Each texture's records and the level's small data */
                small[nSmall] = net_arena_alloc(16 + rnd() % 112);
                nSmall += small[nSmall] != NULL;
            }
            if (p == NULL) {
                out->failed++;
                out->failedBig += size >= 16 * KB;
            } else if (nTex < MAX_TEX) {
                tex[nTex++] = p;
            } else {
                net_arena_free(p);
            }
            if (i % 8 == 7 && nTex > 10) { /* The cache's evictions during the race */
                int k = (int) (rnd() % (unsigned int) nTex);
                net_arena_free(tex[k]);
                tex[k] = tex[--nTex];
            }
        }
        net_arena_stats(&st);
        if (lv >= 20 && st.largest < out->smallestLargest) {
            out->smallestLargest = st.largest;
        }
        out->lastLargest = st.largest;
        out->lastFree = st.size - st.used;
    }
    check(net_arena_check(), "the model heap's blocks no longer chain");
}

static void report(const char *name, const Session *s) {
    printf("%s: %lu decodes failed (%lu of 16-32 KB), largest free piece down to %lu KB, at the end %lu KB free with "
           "the largest %lu KB, %lu loads overflowed the pool\n",
           name, s->failed, s->failedBig, (unsigned long) (s->smallestLargest / KB), (unsigned long) (s->lastFree / KB),
           (unsigned long) (s->lastLargest / KB), s->overflowed);
}

int main(void) {
    Session off, on;
    printf("1) defaults\n");
    check(heap_room_pool_kb(1, 1, 8192) == 4096, "Old 3DS room 1: pool 4096 KB");
    check(heap_room_pool_kb(1, 2, 8192) == 4096, "Old 3DS room 2: pool 4096 KB");
    check(heap_room_pool_kb(1, 0, 8192) == 8192, "Old 3DS room 0: pool 8192 KB");
    check(heap_room_pool_kb(0, 1, 8192) == 8192, "New 3DS: pool 8192 KB whatever the switch");
    check(heap_room_rom_trim(1, 2) == 2 && heap_room_rom_trim(1, 1) == 0 && heap_room_rom_trim(1, 0) == 0,
          "Old 3DS ROM trim 2 only with room 2");
    check(heap_room_rom_trim(0, 2) == 0, "New 3DS: no ROM trim whatever the switch");

    session(0, &off);
    report("2) room 0 (pool 8192 KB, build 15)", &off);
    check(off.failed > 0 && off.smallestLargest < 32 * KB,
          "the model no longer shows #745's failure with the old pool (it would no longer test the fix)");

    session(1, &on);
    report("3) room 1 (Old 3DS pool 4096 KB)", &on);
    check(on.failed == 0, "room 1: a texture decode failed");
    check(on.smallestLargest >= 1024 * KB, "room 1: the largest free piece fell under 1 MB");
    check(on.overflowed == 0, "room 1: a level's pool need overflowed the 4 MB pool");

    printf("heap room test: %s\n", sFailed ? "FAILED" : "all parts ok");
    return sFailed != 0;
}
