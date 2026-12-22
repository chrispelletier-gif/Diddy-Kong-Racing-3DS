#ifndef GFX_TRIPLE_PICK_H
#define GFX_TRIPLE_PICK_H
/*
 * The third top screen buffer's rules (3ds/gfx_c3d.c triple_free, triple_present_buf), apart from the console so that
 * a PC test can run them (tools/triple_pick_test.c). A frame may be drawn into a buffer only if it is not on screen
 * (shown), not one that may have reached the screen (maybe) and not the one presented last (presented): the screen
 * reads the first, may be reading the second, and takes the third at the next VBlank.
 */

/* The buffer a frame goes into, or -1 when all three are in use. broken (a check's K6 setting): the buffer on screen
 * and the one presented last may be picked. */
static inline int triple_pick(int shown, int maybe, int presented, int broken) {
    int i;
    for (i = 0; i < 3; i++) {
        if (((i != shown && i != presented) || broken) && i != maybe) {
            return i;
        }
    }
    return -1;
}

/* A presented buffer the screen had, may have had, or was about to take: a tear. */
static inline int triple_pick_wrong(int buf, int shown, int maybe, int presented) {
    return buf == shown || buf == maybe || buf == presented;
}

/* What presenting buf does to the three, given whether the last present was still waiting for its VBlank. */
static inline void triple_pick_present(int buf, int pending, int *shown, int *maybe, int *presented) {
    if (pending) {
        *maybe = *presented; // Replaced, unless the screen took it just now.
    } else {
        *shown = *presented;
        *maybe = -1;
    }
    *presented = buf;
}

/* DKR_O3DS_60_TRIPLE (P93): an Old 3DS's buffers for the 60 fps mode hold one 400 pixel picture, half of the 800 pixel
 * or two-eye size (full). A frame that is 800 pixels across or in 3D can't use them. */
static inline unsigned int triple_pick_bytes(int half, unsigned int full) {
    return half ? full / 2 : full;
}
static inline int triple_pick_fits(int half, int wide, int stereo) {
    return !half || (!wide && !stereo);
}
#endif
