/*
 * Host test of the model/mesh parts' self-check (port/src/gfx/gfx_model_parts.h, DKR_MSPLIT_CHECK), run by CI. The
 * parts only exist on the 3DS backend, so the check's arithmetic is tested here on Old 3DS shapes: run 50 race 15
 * (Whale Bay, parts 3.28 of a 3.77 ms bucket) must pass; the 2026-11-29 bug (run 52 race 6: parts 12.09 of 8.76 ms,
 * menus and loads before the race counted in) must fail, and so must a row with no model records whose parts still
 * hold draws (run 52 race 2, "previous defaults": 0.48 ms of parts against a bucket of 0); a race without model draws
 * passes; and the check broken on purpose (rule K6: the parts since start-up, here ten races' worth) must fail.
 * Exit status 0 when all five come out as they should.
 */
#include <stdio.h>
#include "gfx/gfx_model_parts.h"

static int bad;

static void expect(const char *what, unsigned long long bucketUs, unsigned long long partsUs, int want) {
    const unsigned long long ms = 268111ULL; // Old 3DS clock ticks a millisecond
    const unsigned int frames = 300;
    unsigned long long bucket = bucketUs * ms / 1000 * frames, parts = partsUs * ms / 1000 * frames;
    int agree = gfx_model_parts_agree(bucket, parts, frames, ms);
    printf("model parts check, %s: parts %.2f of %.2f ms, %s\n", what, partsUs / 1000.0, bucketUs / 1000.0,
           agree ? "ok" : "WRONG");
    if (agree != want) {
        printf("FAIL: %s should say %s\n", what, want ? "ok" : "WRONG");
        bad = 1;
    }
}

int main(void) {
    expect("parts that add up (run 50 race 15)", 3770, 3280, 1);
    expect("the old reader's menus counted in (run 52 race 6)", 8760, 12090, 0);
    expect("parts with no model records (run 52 race 2)", 0, 480, 0);
    expect("no model draws at all", 0, 0, 1);
    expect("broken on purpose (the parts since start-up)", 3770, 3280 * 10, 0);
    return bad;
}
