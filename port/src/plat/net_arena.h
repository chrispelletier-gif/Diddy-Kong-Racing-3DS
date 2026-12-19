/*
 * DKR_NET_ARENA (Old 3DS, 2026-12-11): a block of memory taken once at start-up, before the game cuts the C heap
 * into pieces, that libcurl's allocations come from (net_3ds.c, curl_global_init_mem).
 *
 * Why: every Old 3DS results send that failed since 2026-12-01 failed on one allocation of 60-64 KB (libcurl's
 * 65536-byte upload buffer, its request buffer, the report's text) while the log said the heap had 1.5-2.3 MB "in one
 * block". That "largest block" number was never measured: GCC removes a malloc whose block is only freed again, so
 * the probe's every try "succeeded" and it printed the heap's total free memory less 3 KB (heap_probe.h). After a bench
 * the heap really is cut into pieces too small for those requests, so anything the send takes from it at send time
 * can fail, however much is free in total.
 *
 * A first-fit allocator over one block, blocks merged with their free neighbours when freed. No lock of its own (the
 * caller holds one); shared by the 3DS and the host test (port/tools/net_arena_test.c).
 */
#ifndef NET_ARENA_H
#define NET_ARENA_H
#include <stddef.h>

typedef struct NetArenaStats {
    size_t size;      /* Bytes in the arena */
    size_t used;      /* Bytes in blocks given out now (headers included) */
    size_t peak;      /* The most used at once */
    size_t largest;   /* The largest block it could give now */
    unsigned long allocs, misses; /* Requests served, requests it could not fit (the caller falls back to malloc) */
} NetArenaStats;

/* Takes over [memory, memory + bytes). 0 bytes or NULL turns the arena off. */
void net_arena_init(void *memory, size_t bytes);
/* NULL when it does not fit (the caller then uses malloc). */
void *net_arena_alloc(size_t size);
/* Whether p came from the arena. */
int net_arena_owns(const void *p);
void net_arena_free(void *p);
/* For a block of the arena: grows it in place when the next block is free, else moves it within the arena; NULL
   (the block left as it was) when it does not fit. */
void *net_arena_realloc(void *p, size_t size);
/* The bytes a block of the arena can hold. */
size_t net_arena_usable(const void *p);
void net_arena_stats(NetArenaStats *out);
/* Walks every block: 1 when the headers chain from start to end and the byte counts agree (the host test's check). */
int net_arena_check(void);

#endif
