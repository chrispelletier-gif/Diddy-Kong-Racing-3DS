/*
 * PC test of the third top screen buffer's rules (src/gfx/gfx_triple_pick.h; P93, DKR_O3DS_60_TRIPLE): over random
 * presentation patterns, a frame must never be drawn into a buffer that is on screen, may be on screen, or was
 * presented last; and with an Old 3DS's three inside libctru's two buffers, no frame of either kind may be written
 * over the picture on screen as frames go between libctru's way (3D) and ours.
 * The 60 Hz picture's frames (DKR_INTERP60, two pictures each, gpu_interp.inc) are mixed in: neither picture may be
 * written over the one on screen or waiting to be.
 *   gcc -Wall -Werror -std=gnu99 -Iport/src -o /tmp/triple_pick_test port/tools/triple_pick_test.c
 *   /tmp/triple_pick_test            "N compared, 0 wrong", exit 0
 *   /tmp/triple_pick_test --break    (rule K6) the pick broken on purpose, and the picture on screen left in libctru's back
 *                                    buffer: must report wrong, exit 0 if it does
 */
#include <stdio.h>
#include <string.h>

#include "gfx/gfx_triple_pick.h"

int main(int argc, char **argv) {
    int broken = argc > 1 && strcmp(argv[1], "--break") == 0;
    unsigned int seed = 1, compared = 0, wrong = 0, waited = 0;
    int shown = -1, maybe = -1, presented = -1, frame, chance;
    // Every pace from "each frame ends after the last was shown" (30 fps) to "every frame ends before" (uncapped).
    for (chance = 0; chance <= 100; chance += 5) {
        shown = maybe = presented = -1;
        for (frame = 0; frame < 5000; frame++) {
            int pending, buf;
            seed = seed * 1664525u + 1013904223u;
            pending = presented >= 0 && (int) ((seed >> 16) % 100) < chance;
            if (presented >= 0 && !pending) { // triple_free: the last present reached the screen
                shown = presented;
                maybe = -1;
            }
            buf = triple_pick(shown, maybe, presented, broken);
            if (buf < 0) { // triple_choose: all three in use, so it waits for the screen and picks again
                waited++;
                shown = presented;
                maybe = -1;
                pending = 0;
                buf = triple_pick(shown, maybe, presented, broken);
            }
            compared++;
            if (buf < 0 || triple_pick_wrong(buf, shown, maybe, presented)) {
                wrong++;
                buf = buf < 0 ? 0 : buf;
            }
            triple_pick_present(buf, pending, &shown, &maybe, &presented);
        }
    }
    // An Old 3DS's three inside libctru's two buffers (regions: bit 0 the first's first half, bit 1 the second's
    // first half, bit 2 the first's second half, bit 3 the second's second half). Frames go between libctru's way
    // (3D: both halves of its back buffer) and ours as the 3D slider moves; nothing may be written into a region of
    // the picture on screen or of the one waiting to be. As gfx_c3d.c triple_choose, triple_borrow_leave do it.
    {
        static const int region[3] = { 1, 2, 4 };
        int screen = 0, pend = 0;                  // The truth: regions on screen, and of the present not yet taken
        int libBack = 0, ours = 0, entering = 0, libFits = 0, stereo = 0, interp = 0, pairs = 0, written;
        compared += 3;
        wrong += !triple_pick_fits(1, 0, 0);
        wrong += triple_pick_fits(1, 1, 0) || triple_pick_fits(1, 0, 1);
        wrong += !triple_pick_fits(0, 1, 1);
        shown = maybe = presented = -1;
#define LAND() (screen = pend ? pend : screen, pend = 0)
#define PRESENT(r) (screen = (pend && ((seed >> 9) & 1)) ? pend : screen, pend = (r))
        for (frame = 0; frame < 200000; frame++) {
            int fits, mine = 0, buf = -1;
            seed = seed * 1664525u + 1013904223u;
            if ((seed >> 16) % 50 == 0) {
                stereo = !stereo; // (the slider; 800 pixels is the same case)
            }
            if ((seed >> 20) % 3 != 0) {
                LAND(); // A VBlank passed since the last frame's present
            }
            if ((seed >> 12) % 70 == 0) {
                interp = !interp; // (a camera cut, or the mode turned on or off)
            }
            fits = triple_pick_fits(1, 0, stereo);
            if (fits && interp && triple_pick_pair_ok(1, ours, entering)) { // interp_hand_over
                int a, b;
                if (presented >= 0 && !pend) {
                    shown = presented;
                    maybe = -1;
                }
                if (!triple_pick_pair(shown, maybe, presented, broken, &a, &b)) { // interp_pick_buffers waits
                    LAND();
                    shown = presented;
                    maybe = -1;
                    wrong += !triple_pick_pair(shown, maybe, presented, broken, &a, &b);
                }
                compared += 2;
                pairs++;
                wrong += a == b || (region[a] & (screen | pend)) != 0;
                triple_pick_present(a, pend != 0, &shown, &maybe, &presented);
                PRESENT(region[a]); // The in-between picture, and the real one drawn before or after it is shown
                wrong += (region[b] & (screen | pend)) != 0;
                LAND(); // interp_vblank: the real one is presented once the in-between one is on screen
                triple_pick_present(b, 0, &shown, &maybe, &presented);
                PRESENT(region[b]);
                continue;
            }
            if (fits && entering) {
                LAND(); // triple_poll(triple_shown)
                shown = presented = 2;
                maybe = -1;
                entering = 0;
            }
            if (fits && !entering && !ours && triple_pick_enter_ok(libFits)) {
                shown = maybe = presented = -1;
                entering = ours = mine = 1;
                buf = 2;
            } else if (fits && ours) {
                if (presented >= 0 && !pend) {
                    shown = presented;
                    maybe = -1;
                }
                buf = triple_pick(shown, maybe, presented, 0);
                if (buf < 0) {
                    LAND();
                    shown = presented;
                    maybe = -1;
                    buf = triple_pick(shown, maybe, presented, 0);
                }
                mine = buf >= 0;
            }
            if (mine) {
                written = region[buf];
                compared++;
                wrong += (written & (screen | pend)) != 0;
                triple_pick_present(buf, pend != 0, &shown, &maybe, &presented);
                PRESENT(written);
                continue;
            }
            if (ours) { // triple_borrow_leave
                LAND();
                if (presented >= 0) {
                    shown = presented;
                    maybe = -1;
                }
                if (triple_pick_leave_conflict(shown, libBack) && !broken) { // (--break: the picture left there)
                    int dest = triple_pick_leave_dest(libBack);
                    compared++;
                    wrong += (region[dest] & (screen | pend)) != 0;
                    PRESENT(region[dest]);
                    LAND();
                    shown = presented = dest;
                }
                ours = entering = 0;
                libFits = 0;
            }
            libFits = fits ? libFits + 1 : 0;
            LAND(); // wait_for_present
            written = (libBack ? 2 : 1) | (stereo ? (libBack ? 8 : 4) : 0);
            compared++;
            wrong += (written & (screen | pend)) != 0;
            PRESENT(written);
            libBack ^= 1;
        }
        wrong += pairs < 1000; // (never empty)
    }
    printf("third buffer rules: %u compared, %u wrong (%u frames waited for the screen)%s\n", compared, wrong, waited,
           broken ? " (broken on purpose)" : "");
    if (broken) {
        return wrong > 0 ? 0 : 1;
    }
    return wrong > 0 ? 1 : 0;
}
