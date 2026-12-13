/*
 * DKR_TLS_ARENA (default 1; Old 3DS, where the network arena is on; 2026-12-13): the TLS library's memory from the
 * network arena kept at start-up.
 *
 * Run 109 (build 10, Old 3DS): the results send failed with "mbedTLS: ssl_init failed" while the heap's largest free
 * piece was 20 KB. libcurl's own memory comes from the arena (curl_global_init_mem, net_3ds.c), but mbedTLS (the
 * portlibs build has no MBEDTLS_PLATFORM_MEMORY, so no hook) calls calloc and free itself: mbedtls_ssl_setup takes its
 * two record buffers (about 16.7 KB each) and the handshake its certificates from the cut-up heap.
 *
 * libc's calloc is an object of its own, and malloc and free are another (libc.a: calloc.o; malloc.o defines only
 * malloc and free), so the game defines all three (3ds/alloc_3ds.c), each calling libc's _r function as libc's does.
 * A calloc made on the thread sending (between net_3ds_begin and net_3ds_end) comes from the arena when it fits;
 * free gives a block of the arena back to it, and anything else to the heap. Nothing else changes: malloc is libc's,
 * and a calloc on any other thread, or with the switch off, is libc's. realloc is libc's own object and is not
 * replaced: neither mbedTLS nor the send code reallocs what it callocs (the send's StrBufs and libcurl use realloc on
 * malloc'd or hook memory).
 *
 * The decisions are here, header only, so port/tools/alloc_route_test.c tests the same code on the PC.
 */
#ifndef ALLOC_ROUTE_H
#define ALLOC_ROUTE_H

#include <stddef.h>
#include <string.h>

typedef struct AllocRoute {
    void *(*arenaAlloc)(size_t size); /* NULL when it does not fit */
    int (*arenaOwns)(const void *p);
    void (*arenaFree)(void *p);
    void *(*heapCalloc)(size_t count, size_t size);
    void (*heapFree)(void *p);
} AllocRoute;

/* calloc: from the arena when routed and it fits, else the heap's. */
static inline void *alloc_route_calloc(const AllocRoute *route, int routed, size_t count, size_t size) {
    void *p;
    if (size != 0 && count > (size_t) -1 / size) {
        return NULL;
    }
#ifdef ALLOC_ROUTE_BREAK_CALLOC
    routed = 0; // Rule K6: never routed, so the TLS buffers come from the cut-up heap (alloc_route_test part 1 fails)
#endif
    if (routed && count * size > 0) {
        p = route->arenaAlloc(count * size);
        if (p != NULL) {
            memset(p, 0, count * size);
            return p;
        }
    }
    return route->heapCalloc(count, size);
}

/* free: a block of the arena back to it, anything else to the heap. */
static inline void alloc_route_free(const AllocRoute *route, void *p) {
    if (p == NULL) {
        return;
    }
#ifndef ALLOC_ROUTE_BREAK_FREE
    if (route->arenaOwns(p)) {
        route->arenaFree(p);
        return;
    }
#endif // (Rule K6: ALLOC_ROUTE_BREAK_FREE gives the arena's blocks to the heap; alloc_route_test part 2 fails)
    route->heapFree(p);
}

#endif
