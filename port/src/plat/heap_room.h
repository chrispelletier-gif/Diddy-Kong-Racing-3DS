/*
 * DKR_O3DS_HEAP_ROOM (Old 3DS, 2026-12-18, lean run 10 #745): room in the C heap for a long session.
 *
 * #745 (build 15, 10.5 h) ended its last menu load with 1449 KB of the heap free, the largest piece 25 KB, and 4813
 * texture decodes failed (gfx_rdp.c decode_into_cache: a decode takes width x height x 4 bytes, up to 32 KB, from the
 * heap; the GPU-side path logs its failures and none were logged). That is not hours of slow damage: #713 (build 10)
 * already had 1708 KB free in 932 pieces, the largest 17 KB, 31 minutes in, and P88's 200-race run found no leak. The
 * heap is ~95% full from the first race (ROM copy 12 MB, game pool 8 MB, socket buffer, sound), so the textures' own
 * churn cuts what is left into pieces smaller than a decode.
 *
 * The game pool is the slack: 8192 KB, of which a level needs at most ~3.2 MB (#745 "needs 3184 KB of 8192", P88's
 * 200 races at most 2.9 MB); what a smaller pool can't fit overflows to the C heap (memory.c), a cost in speed, never
 * a crash. The P88 memory saver test ran with 4096 KB on hardware (#716: 5279 KB in one piece after the load, the pool
 * needing 1806 KB, 0 overflowed).
 *   0  the old sizes (pool 8192 KB)
 *   1  Old 3DS pool 4096 KB: ~4 MB more heap for the textures, nothing read from the SD card
 *   2  also ROM trim 2 (the ROM copy's padding and the start-up-only sound data, ~4.7 MB; dropped bytes are read
 *      back from the card if ever asked for)
 * DKR_POOL_KB / DKR_ROM_TRIM set by hand still win. The New 3DS is never changed. Host test:
 * port/tools/heap_room_test.c (rule K6: -DHEAP_ROOM_BREAK, the switch ignored, must fail).
 */
#ifndef HEAP_ROOM_H
#define HEAP_ROOM_H

#define HEAP_ROOM_POOL_KB 4096

/* The default of DKR_POOL_KB. */
static inline int heap_room_pool_kb(int old3ds, int room, int fullKb) {
#ifdef HEAP_ROOM_BREAK
    (void) old3ds;
    (void) room;
    return fullKb;
#else
    return old3ds && room > 0 && fullKb > HEAP_ROOM_POOL_KB ? HEAP_ROOM_POOL_KB : fullKb;
#endif
}

/* The default of DKR_ROM_TRIM. */
static inline int heap_room_rom_trim(int old3ds, int room) {
    return old3ds && room >= 2 ? 2 : 0;
}

#endif
