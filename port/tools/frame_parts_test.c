/*
 * P57 E: host test of the frame start/end parts' self-check (port/src/gfx/gfx_frame_parts.h), run by CI. The parts
 * only exist on the 3DS backend, so the check's arithmetic is tested here on run 54's shape (3.9 ms in 15 parts):
 * parts that add up pass; the check broken on purpose (rule K6: the largest part left out) and a part counted twice
 * must both fail. Then run 77's queue-helper shape (0.04 of 0.80 ms outside, over 5% but under the 0.06 ms floor) must
 * pass, and 0.10 of 0.80 ms (over the floor) and its largest part left out must fail.
 * Exit status 0 when all of them come out as they should.
 */
#include <stdio.h>
#include "gfx/gfx_frame_parts.h"

int main(void) {
    const unsigned long long ms = 268111ULL; // Old 3DS clock ticks a millisecond
    unsigned long long parts[15] = { 1, 2, 40, 1, 3, 20, 30, 1, 7, 1, 60, 20, 10, 180, 6 }, sum = 0, bucket;
    const unsigned long long floor = ms * GFX_FRAME_PARTS_FLOOR_US / 1000; // One frame's 0.06 ms
    unsigned long long small[3] = { 2, 4, 70 }; // Queue helper on: C3D_FrameEnd 0.04 ms, the bucket ~0.8 ms
    long long outside;
    int k, ok, broken, twice, helperOk, helperGap, helperBroken, bad = 0;
    for (k = 0; k < 15; k++) {
        parts[k] *= ms / 100;
        sum += parts[k];
    }
    bucket = sum + ms * 3 / 100; // 0.03 ms of the records' own lines outside the parts
    ok = gfx_frame_parts_agree(bucket, parts, 15, -1, floor, &outside);
    printf("frame parts check: %.2f of %.2f ms outside the parts, %s\n", (double) outside / ms, (double) bucket / ms,
           ok ? "ok" : "WRONG");
    broken = gfx_frame_parts_agree(bucket, parts, 15, gfx_frame_parts_largest(parts, 15), floor, &outside);
    printf("frame parts check (broken on purpose): %.2f ms outside the parts, %s\n", (double) outside / ms,
           broken ? "ok" : "WRONG");
    parts[13] *= 2;
    twice = gfx_frame_parts_agree(bucket, parts, 15, -1, floor, &outside);
    printf("frame parts check (a part counted twice): %.2f ms outside the parts, %s\n", (double) outside / ms,
           twice ? "ok" : "WRONG");
    for (k = 0; k < 3; k++) {
        small[k] *= ms / 100;
    }
    helperOk = gfx_frame_parts_agree(ms * 80 / 100, small, 3, -1, floor, &outside);
    printf("frame parts check (queue helper, 0.04 ms outside): %.2f of 0.80 ms outside the parts, %s\n",
           (double) outside / ms, helperOk ? "ok" : "WRONG");
    helperGap = gfx_frame_parts_agree(ms * 86 / 100, small, 3, -1, floor, &outside);
    printf("frame parts check (queue helper, 0.10 ms outside): %.2f ms outside the parts, %s\n", (double) outside / ms,
           helperGap ? "ok" : "WRONG");
    helperBroken = gfx_frame_parts_agree(ms * 80 / 100, small, 3, gfx_frame_parts_largest(small, 3), floor, &outside);
    printf("frame parts check (queue helper, broken on purpose): %.2f ms outside the parts, %s\n",
           (double) outside / ms, helperBroken ? "ok" : "WRONG");
    if (!helperOk) {
        printf("FAIL: the queue helper's small bucket with only the records' lines outside was reported wrong\n");
        bad = 1;
    }
    if (helperGap || helperBroken) {
        printf("FAIL: a gap over the 0.06 ms floor in a small bucket was not reported\n");
        bad = 1;
    }
    if (!ok) {
        printf("FAIL: parts that add up were reported wrong\n");
        bad = 1;
    }
    if (broken) {
        printf("FAIL: the check broken on purpose (largest part left out) reported nothing\n");
        bad = 1;
    }
    if (twice) {
        printf("FAIL: a part counted twice was not reported\n");
        bad = 1;
    }
    return bad;
}
