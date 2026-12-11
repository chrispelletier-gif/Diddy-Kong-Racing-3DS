/*
 * Host test of the Old 3DS send's memory (2026-12-11): the network arena (port/src/plat/net_arena.c, DKR_NET_ARENA_KB)
 * and the largest-block probe (port/src/plat/heap_probe.h).
 *
 * Every Old 3DS results send that failed since 2026-12-01 failed on one 60-64 KB allocation (libcurl's 65536-byte
 * upload buffer, its request buffer, the report's text) while send_errors.txt said "largest block 1484 KB". The heap
 * here is modelled on what really happened: malloc gives nothing of 64 KB or more (-Wl,--wrap=malloc).
 *   1) The probe says so: with no block of 64 KB, heap_probe_largest_kb reports less than 64 KB. (The old probe, malloc
 *      then free at once, is only removed by devkitARM's GCC 16, not by the host's GCC 13: its rule K6 break is in
 *      port/tools/heap_probe_codegen.sh, run in the devkitARM image, which fails with HEAP_PROBE_BREAK=1.)
 *   2) A send's allocations, as libcurl and bugreport.c make them, 20 sends in a row, all fit the 320 KB arena: small
 *      pieces, the 16 KB receive buffer, the 65536-byte upload buffer, the request buffer grown by doubling to 64 KB
 *      (realloc), the 44 KB resend list; nothing left over between sends.
 *   3) Random allocations, frees and reallocs keep every block's bytes and the arena's own count (net_arena_check).
 *   4) Freed neighbours merge: 1 KB blocks filling the arena, all freed, then one block of most of the arena fits.
 *      Built with -DNET_ARENA_BREAK_MERGE (rule K6: one neighbour merged at a time) this part must fail.
 *   gcc -O2 -Wall -Werror -std=gnu99 -Iport/src -o t port/tools/net_arena_test.c port/src/plat/net_arena.c \
 *       -Wl,--wrap=malloc
 */
#include "plat/heap_probe.h"
#include "plat/net_arena.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define LIMIT (64 * 1024)
void *__real_malloc(size_t size);
void *__wrap_malloc(size_t size) {
    return size >= LIMIT ? NULL : __real_malloc(size);
}

static int sFailures;

static void expect(int ok, const char *what) {
    printf("%s: %s\n", ok ? "ok  " : "FAIL", what);
    sFailures += !ok;
}

static unsigned char sArena[320 * 1024];

static void part1(void) {
    unsigned long kb = heap_probe_largest_kb(2000); /* send_errors.txt's "heap free" of run 101 */
    char what[160];
    snprintf(what, sizeof(what), "1: probe with no 64 KB block reports %lu KB (must be < 64)", kb);
    expect(kb < 64, what);
}

/* One send as libcurl and bugreport.c ask for memory; returns how many requests did not fit. */
static int one_send(void) {
    void *small[60], *recv, *upload, *request, *list, *grown;
    size_t size;
    int i, missed = 0;
    for (i = 0; i < 60; i++) { /* Handles, connection, headers, TLS session strings: ~30 KB in all */
        small[i] = net_arena_alloc(64 + (size_t) (i * 37 % 900));
        missed += small[i] == NULL;
    }
    list = net_arena_alloc(44 * 1024);
    recv = net_arena_alloc(16 * 1024 + 1);
    request = net_arena_alloc(256);
    for (size = 512; size <= 64 * 1024 && request != NULL; size *= 2) {
        grown = net_arena_realloc(request, size);
        missed += grown == NULL;
        if (grown != NULL) {
            request = grown;
        }
    }
    upload = net_arena_alloc(65536);
    missed += list == NULL || recv == NULL || request == NULL || upload == NULL;
    if (upload != NULL) {
        memset(upload, 0xA5, 65536);
    }
    net_arena_free(upload);
    net_arena_free(request);
    net_arena_free(recv);
    for (i = 59; i >= 0; i -= 2) {
        net_arena_free(small[i]);
    }
    for (i = 0; i < 60; i += 2) {
        net_arena_free(small[i]);
    }
    net_arena_free(list);
    return missed;
}

static void part2(void) {
    NetArenaStats st;
    int i, missed = 0;
    char what[200];
    net_arena_init(sArena, sizeof(sArena));
    for (i = 0; i < 20; i++) {
        missed += one_send();
    }
    net_arena_stats(&st);
    snprintf(what, sizeof(what), "2: 20 sends in the 320 KB arena: %d requests did not fit, most used %lu KB, %lu KB "
             "in use after", missed, (unsigned long) (st.peak / 1024), (unsigned long) (st.used / 1024));
    expect(missed == 0 && st.used == 0 && net_arena_check(), what);
}

#define SLOTS 64
static void part3(void) {
    void *p[SLOTS] = { 0 };
    size_t n[SLOTS] = { 0 };
    unsigned int seed = 1;
    int step, bad = 0, checks = 0;
    net_arena_init(sArena, sizeof(sArena));
    for (step = 0; step < 200000; step++) {
        int s;
        size_t k;
        seed = seed * 1103515245u + 12345u;
        s = (int) ((seed >> 16) % SLOTS);
        if (p[s] != NULL) { /* Its bytes still there? */
            for (k = 0; k < n[s]; k++) {
                if (((unsigned char *) p[s])[k] != (unsigned char) (s + k)) {
                    bad++;
                    break;
                }
            }
        }
        seed = seed * 1103515245u + 12345u;
        if (p[s] != NULL && (seed >> 30) == 0) {
            net_arena_free(p[s]);
            p[s] = NULL;
        } else {
            size_t want = 1 + (seed >> 8) % ((seed >> 31) ? 2048 : 24000);
            void *q = p[s] == NULL ? net_arena_alloc(want) : net_arena_realloc(p[s], want);
            if (q != NULL) {
                size_t keep = p[s] == NULL ? 0 : (n[s] < want ? n[s] : want);
                for (k = keep; k < want; k++) {
                    ((unsigned char *) q)[k] = (unsigned char) (s + k);
                }
                p[s] = q;
                n[s] = want;
                if (net_arena_usable(q) < want) {
                    bad++;
                }
            }
        }
        if (step % 1000 == 0) {
            checks++;
            bad += !net_arena_check();
        }
    }
    {
        char what[120];
        snprintf(what, sizeof(what), "3: 200000 random allocations, frees and reallocs: %d wrong (%d walks)", bad,
                 checks);
        expect(bad == 0, what);
    }
}

static void part4(void) {
    static void *p[400];
    int count = 0, i;
    void *big;
    net_arena_init(sArena, sizeof(sArena));
    while (count < 400 && (p[count] = net_arena_alloc(1024)) != NULL) {
        count++;
    }
    for (i = 0; i < count; i++) {
        net_arena_free(p[i]);
    }
    big = net_arena_alloc(300 * 1024);
    {
        char what[120];
        snprintf(what, sizeof(what), "4: %d blocks of 1 KB freed, then one of 300 KB: %s", count,
                 big != NULL ? "fits" : "does not fit");
        expect(big != NULL && count > 250, what);
    }
}

int main(void) {
    part1();
    part2();
    part3();
    part4();
    printf("%s\n", sFailures == 0 ? "net arena test: all parts ok" : "net arena test: FAILED");
    return sFailures != 0;
}
