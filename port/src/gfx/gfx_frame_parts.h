#ifndef GFX_FRAME_PARTS_H
#define GFX_FRAME_PARTS_H

/*
 * P57 E (DKR_FRAME_PARTS_CHECK): the self-check of the backend's frame start/end parts (gfx_backend.h GFXB_FPART_*).
 * The parts are timed by marks inside gfxb_start_frame and gfxb_end_frame; gfx_split.c times the same two calls as one
 * bucket of its own ("frame start/end"). On the same frames their sums must agree: what lies outside the parts is
 * only the records' few lines around the two calls. A gap means a path the marks miss (an early return, a part left
 * out), and parts larger than the bucket mean one counted twice.
 * drop >= 0 leaves that part out of the sum (the check broken on purpose, rule K6). Returns TRUE if they agree;
 * *outside gets the bucket's ticks less the parts' (negative: the parts are larger).
 * The allowance is 5% of the bucket or floorTicks, whichever is larger. The records' own lines cost a fixed ~0.04 ms a
 * frame, so once the queue helper (DKR_FE_QUEUE_HELPER) shrank the bucket from ~4 ms to ~0.8 ms, 5% alone said WRONG
 * on rows with nothing missing (Old 3DS run 77, 18 races). Callers pass 0.06 ms a frame (GFX_FRAME_PARTS_FLOOR_US).
 */
#define GFX_FRAME_PARTS_FLOOR_US 60
static inline int gfx_frame_parts_agree(unsigned long long bucket, const unsigned long long *parts, int count, int drop,
                                        unsigned long long floorTicks, long long *outside) {
    unsigned long long sum = 0;
    long long gap, size;
    int k;
    for (k = 0; k < count; k++) {
        if (k != drop) {
            sum += parts[k];
        }
    }
    gap = (long long) bucket - (long long) sum;
    *outside = gap;
    size = gap < 0 ? -gap : gap;
    // Within max(5% of the bucket, the floor): the records' own lines
    return (unsigned long long) size <= (bucket / 20 > floorTicks ? bucket / 20 : floorTicks);
}

/* The largest part (where the check's break leaves one out, so the break always shows). */
static inline int gfx_frame_parts_largest(const unsigned long long *parts, int count) {
    int k, best = 0;
    for (k = 1; k < count; k++) {
        if (parts[k] > parts[best]) {
            best = k;
        }
    }
    return best;
}

#endif
