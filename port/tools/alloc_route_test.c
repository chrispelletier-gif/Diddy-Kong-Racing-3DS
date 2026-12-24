/*
 * DKR_TLS_ARENA (src/plat/alloc_route.h): the TLS library's calloc and free on the sending thread, with the network
 * arena (src/plat/net_arena.c) and a heap cut up as run 109's ("mbedTLS: ssl_init failed", largest block 20 KB): one
 * free piece of 20 KB, the rest small, so the first record buffer fits and the second does not.
 *   1) A routed TLS set-up (two 16,717-byte record buffers, then 40 certificate pieces of 300-1,500 bytes) gets every
 *      block, from the arena, zeroed.
 *   2) Their frees all go back to the arena (in use 0 after) and the heap is never handed one of its blocks.
 *   3) Not routed (another thread, or the switch off): the heap's calloc, so the record buffers fail as on run 109.
 *   4) A routed calloc the arena can't fit falls back to the heap, and its free goes to the heap.
 * Rule K6: built with -DALLOC_ROUTE_BREAK_CALLOC part 1 must fail; with -DALLOC_ROUTE_BREAK_FREE part 2 must fail.
 *   gcc -Wall -Werror -std=gnu99 -Iport/src -o t port/tools/alloc_route_test.c port/src/plat/net_arena.c && ./t
 */
#include "plat/alloc_route.h"
#include "plat/net_arena.h"

#include <stdio.h>
#include <stdlib.h>

#define HEAP_LARGEST 20480 /* The cut-up heap's largest free piece: one of them, every other piece under 4 KB */
#define TLS_RECORD 16717   /* mbedtls 2.28: 16384 bytes of content plus header, IV and MAC room */

static unsigned char sArenaMemory[64 * 1024];
static void *sHeapBlocks[256];
static int sHeapCount, sForeignFrees, sFailed, sBigPieceTaken;

static void *heap_calloc(size_t count, size_t size) {
    void *p;
    if (count * size > HEAP_LARGEST || sHeapCount == 256 || (count * size > 4096 && sBigPieceTaken)) {
        return NULL;
    }
    sBigPieceTaken |= count * size > 4096; // (Not given back by its free: the test frees it last)
    p = calloc(count, size);
    sHeapBlocks[sHeapCount++] = p;
    return p;
}

static void heap_free(void *p) {
    int i;
    for (i = 0; i < sHeapCount; i++) {
        if (sHeapBlocks[i] == p) {
            free(p);
            sHeapBlocks[i] = sHeapBlocks[--sHeapCount];
            return;
        }
    }
    sForeignFrees++; // Not the heap's: on the console this corrupts the heap
}

static const AllocRoute sRoute = { net_arena_alloc, net_arena_owns, net_arena_free, heap_calloc, heap_free };

static void check(int ok, const char *what) {
    if (!ok) {
        printf("  FAIL: %s\n", what);
        sFailed++;
    }
}

static int all_zero(const unsigned char *p, size_t n) {
    size_t i;
    for (i = 0; i < n; i++) {
        if (p[i] != 0) {
            return 0;
        }
    }
    return 1;
}

int main(void) {
    void *blocks[42];
    NetArenaStats st;
    int i, before;

    net_arena_init(sArenaMemory, sizeof(sArenaMemory));
    memset(sArenaMemory + 4096, 0xAB, 32768); // Old contents, which calloc must clear

    printf("1) routed TLS set-up in a heap cut to 20 KB pieces:\n");
    before = sFailed;
    blocks[0] = alloc_route_calloc(&sRoute, 1, 1, TLS_RECORD);
    blocks[1] = alloc_route_calloc(&sRoute, 1, 1, TLS_RECORD);
    check(blocks[0] != NULL && blocks[1] != NULL, "both record buffers");
    for (i = 0; i < 2; i++) {
        check(blocks[i] != NULL && net_arena_owns(blocks[i]) && all_zero(blocks[i], TLS_RECORD),
              "record buffer in the arena, zeroed");
    }
    for (i = 2; i < 42; i++) {
        blocks[i] = alloc_route_calloc(&sRoute, 1, 1, 300 + (size_t) (i * 29) % 1200);
        check(blocks[i] != NULL, "a certificate piece");
    }
    printf("  %s\n", sFailed != before ? "FAILED" : "ok");

    printf("2) every free back to the arena, none to the heap:\n");
    before = sFailed;
    for (i = 41; i >= 0; i -= 2) {
        alloc_route_free(&sRoute, blocks[i]);
    }
    for (i = 40; i >= 0; i -= 2) {
        alloc_route_free(&sRoute, blocks[i]);
    }
    net_arena_stats(&st);
    check(st.used == 0, "arena in use 0 after the frees");
    check(sForeignFrees == 0, "the heap was handed none of the arena's blocks");
    check(net_arena_check(), "arena headers chain");
    printf("  %s\n", sFailed != before ? "FAILED" : "ok");

    printf("3) not routed: the heap's calloc (the second record buffer fails, as on run 109):\n");
    before = sFailed;
    blocks[0] = alloc_route_calloc(&sRoute, 0, 1, TLS_RECORD);
    blocks[1] = alloc_route_calloc(&sRoute, 0, 1, TLS_RECORD);
    check(blocks[0] != NULL && !net_arena_owns(blocks[0]), "first record buffer from the 20 KB piece");
    check(blocks[1] == NULL, "second record buffer fails (ssl_init failed)");
    alloc_route_free(&sRoute, blocks[0]);
    blocks[0] = alloc_route_calloc(&sRoute, 0, 4, 100);
    check(blocks[0] != NULL && !net_arena_owns(blocks[0]), "small calloc from the heap");
    alloc_route_free(&sRoute, blocks[0]);
    check(sHeapCount == 0 && sForeignFrees == 0, "the frees went to the heap");
    printf("  %s\n", sFailed != before ? "FAILED" : "ok");

    printf("4) routed but the arena is full: the heap, and back to it:\n");
    before = sFailed;
    blocks[0] = alloc_route_calloc(&sRoute, 1, 1, 63 * 1024); // Most of the arena
    blocks[1] = alloc_route_calloc(&sRoute, 1, 1, 3000);      // Doesn't fit any more: a small heap piece
    check(blocks[0] != NULL && net_arena_owns(blocks[0]), "big block in the arena");
    check(blocks[1] != NULL && !net_arena_owns(blocks[1]), "the next from the heap");
    alloc_route_free(&sRoute, blocks[1]);
    alloc_route_free(&sRoute, blocks[0]);
    net_arena_stats(&st);
    check(sHeapCount == 0 && sForeignFrees == 0 && st.used == 0, "each free to where it came from");
    check(alloc_route_calloc(&sRoute, 1, (size_t) -1, 16) == NULL, "count * size overflow refused");
    printf("  %s\n", sFailed != before ? "FAILED" : "ok");

    printf("alloc route test: %s\n", sFailed ? "FAILED" : "all parts ok");
    return sFailed != 0;
}
