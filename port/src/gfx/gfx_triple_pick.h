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

/* The 60 Hz picture (DKR_INTERP60): the buffers of a frame's two pictures. Both are written before the second is
 * presented, so neither may be the one on screen, one that may be, or the one presented last. 0: wait. */
static inline int triple_pick_pair(int shown, int maybe, int presented, int broken, int *a, int *b) {
    int i, n = 0, got[2] = { 0, 0 };
    for (i = 0; i < 3 && n < 2; i++) {
        if (broken || (i != shown && i != maybe && i != presented)) {
            got[n++] = i;
        }
    }
    *a = got[0];
    *b = got[1];
    return n == 2;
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

/*
 * DKR_O3DS_60_TRIPLE (P93): an Old 3DS's three are inside libctru's two buffers, each two pictures in size: 0 is the
 * first half of libctru's first, 1 the first half of its second, 2 the second half of its first. They hold one 400
 * pixel picture: a frame that is 800 pixels across or in 3D goes libctru's way, into all of its back buffer.
 */
static inline int triple_pick_fits(int half, int wide, int stereo) {
    return !half || (!wide && !stereo);
}

/* Frames of ours may start again once libctru's last two frames were 400 pixel pictures: then no picture that can
 * still be on screen uses a second half, and the first frame of ours goes into buffer 2. */
static inline int triple_pick_enter_ok(int libFitsInARow) {
    return libFitsInARow >= 2;
}

/* Whether a frame may be two pictures of ours (DKR_INTERP60): with borrowed buffers, once a frame of ours is known to
 * be on screen, as until then the buffer libctru showed last may be. */
static inline int triple_pick_pair_ok(int borrowed, int ours, int entering) {
    return !borrowed || (ours && !entering);
}

/* Before a frame of libctru's into its back buffer (0 its first, 1 its second): whether the picture on screen (shown,
 * one of our three, or -1) is inside it, and the buffer outside it that the picture is moved to. */
static inline int triple_pick_leave_conflict(int shown, int back) {
    return shown >= 0 && (shown == back || (shown == 2 && back == 0));
}
static inline int triple_pick_leave_dest(int back) {
    return back == 0 ? 1 : 0;
}
#endif
