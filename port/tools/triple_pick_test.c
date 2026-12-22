/*
 * PC test of the third top screen buffer's rules (src/gfx/gfx_triple_pick.h; P93, DKR_O3DS_60_TRIPLE): over random
 * presentation patterns, a frame must never be drawn into a buffer that is on screen, may be on screen, or was
 * presented last; and the 60 fps mode's half-size buffers must only take 400 pixel, 2D frames.
 *   gcc -Wall -Werror -std=gnu99 -Iport/src -o /tmp/triple_pick_test port/tools/triple_pick_test.c
 *   /tmp/triple_pick_test            "N compared, 0 wrong", exit 0
 *   /tmp/triple_pick_test --break    (rule K6) the pick broken on purpose: must report wrong picks, exit 0 if it does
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
    // The half-size buffers: 288,000 bytes of the 576,000, and no 800 pixel or 3D frame in them.
    compared += 6;
    wrong += triple_pick_bytes(1, 576000) != 288000;
    wrong += triple_pick_bytes(0, 576000) != 576000;
    wrong += !triple_pick_fits(1, 0, 0);
    wrong += triple_pick_fits(1, 1, 0) && !broken;
    wrong += triple_pick_fits(1, 0, 1) && !broken;
    wrong += !triple_pick_fits(0, 1, 1);
    printf("third buffer rules: %u compared, %u wrong (%u frames waited for the screen)%s\n", compared, wrong, waited,
           broken ? " (broken on purpose)" : "");
    if (broken) {
        return wrong > 0 ? 0 : 1;
    }
    return wrong > 0 ? 1 : 0;
}
