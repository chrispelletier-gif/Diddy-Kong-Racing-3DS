/*
 * P75 U3: host test of the frame governor's arithmetic (port/src/gfx/gfx_governor_rule.h), run by CI. The governor
 * only balances real cores on a 3DS, so its sample and rule run here on made-up frames (ms):
 *  1. Core 1 limits, uncapped: frame 22, core 1 busy 20, core 0 never idle, the walk blocked 6 ms on the frame slot.
 *     c0 = 16 < c1: the remote share must go down from 128. Rule K6 (planner review 2026-12-01): with the walk's
 *     waits left out of the sample (the bug), c0 = 22 > c1 + 1 and the share goes up: the test must see that.
 *  2. Core 0 limits: frame 33.4, core 0 idle 4, no walk waits, core 1 busy 18: c0 29.4, the share goes up.
 *  3. Balanced within 1 ms: both stay. 4. Core 1 longer with the share at 0: the sound bias goes up once, then waits
 *     8 frames. 5. A bad sample (idle growth > wall, or negative) is skipped.
 * Exit status 0 when all of them come out as they should.
 */
#include <stdio.h>
#include "gfx/gfx_governor_rule.h"

#define MS 1000000ULL

/* Runs n frames of the same made-up frame from share/bias; returns the share after. */
static unsigned int frames(int n, unsigned long long wall, long long idle, unsigned long long walkWait,
                           unsigned long long core1, int shareOn, int biasOn, unsigned int share, int *bias, int *biasMoves) {
    unsigned int c0 = 0, c1 = 0, s;
    int i, wait = 0, b = *bias;
    for (i = 0; i < n; i++) {
        if (gov_c0_sample(wall, idle, walkWait, &s)) {
            c0 = gov_smooth(c0, s);
        }
        c1 = gov_smooth(c1, (unsigned int) (core1 / 1000));
        wait -= wait > 0;
        {
            int before = b;
            gov_rule(c0, c1, shareOn, biasOn, &share, &b, &wait);
            *biasMoves += b != before;
        }
    }
    *bias = b;
    return share;
}

int main(void) {
    int bad = 0, bias = 0, moves = 0;
    unsigned int share, broken, c0;
    share = frames(4, 22 * MS, 0, 6 * MS, 20 * MS, 1, 0, 128, &bias, &moves);
    printf("governor: core 1 limits, walk waits 6 ms: share 128 -> %u (want lower)\n", share);
    bad += share >= 128;
    broken = frames(4, 22 * MS, 0, 0, 20 * MS, 1, 0, 128, &bias, &moves);
    printf("governor (broken on purpose: the walk's waits left out): share 128 -> %u (must go up: %s)\n", broken,
           broken > 128 ? "WRONG reported" : "NOT reported");
    bad += broken <= 128;
    share = frames(4, 33400000ULL, 4 * MS, 0, 18 * MS, 1, 0, 128, &bias, &moves);
    printf("governor: core 0 limits: share 128 -> %u (want higher)\n", share);
    bad += share <= 128;
    share = frames(4, 20 * MS, 1500000, 0, 18 * MS, 1, 0, 128, &bias, &moves);
    printf("governor: balanced (d 0.5 ms): share 128 -> %u (want 128)\n", share);
    bad += share != 128;
    bias = 0, moves = 0;
    share = frames(9, 20 * MS, 0, 0, 25 * MS, 1, 1, 0, &bias, &moves);
    printf("governor: core 1 longer, share used up, 9 frames: share %u, bias %d, bias moves %d (want 0, 2, 2)\n", share,
           bias, moves);
    bad += share != 0 || bias != 2 || moves != 2;
    bad += gov_c0_sample(10 * MS, 11 * (long long) MS, 0, &c0) != 0;
    bad += gov_c0_sample(10 * MS, -5, 0, &c0) != 0;
    bad += gov_c0_sample(10 * MS, 2 * (long long) MS, 1 * MS, &c0) != 1 || c0 != 7000;
    printf("governor: bad samples skipped, good sample 10 - 2 - 1 = %u us\n", c0);
    if (bad) {
        printf("governor test FAILED (%d)\n", bad);
        return 1;
    }
    printf("governor test: rule ok, the break reported\n");
    return 0;
}
