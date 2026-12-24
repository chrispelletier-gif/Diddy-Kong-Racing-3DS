/*
 * P75 U3/U4: host test of the sound callback's core per DSP frame (DKR_NDSP_CORE 2, port/src/audio/sound_core.h) and
 * its self-check (DKR_NDSP_CORE_CHECK), run by CI. The callback only runs on a 3DS, so the choice and the check's
 * counting run here on a simulated race: 2000 DSP frames with core 1's backend mid-frame 60% of the time, core 0 idle
 * 40%, and the governor's bias stepping 0..8. Expected: each reason as the rules say; the bias's share of the both-busy
 * callbacks on core 0 exact over each 8; the check ok. Rule K6: one reason left out (DKR_NDSP_CORE_CHECK 2) and a frame
 * run on the wrong core must each report WRONG. Exit status 0 when all of them come out as they should.
 */
#include <stdio.h>
#include "audio/sound_core.h"

static unsigned int sRand = 1u;
static unsigned int rnd(unsigned int n) {
    sRand = sRand * 1103515245u + 12345u;
    return (sRand >> 16) % n;
}

/* One simulated race; misplaceAt >= 0 runs that callback's frame on the other core. Returns the check's verdict. */
static int race(const char *label, int breakArmed, int misplaceAt, int *rulesBad) {
    SoundCoreCounts now = { { 0 }, 0, 0 }, at = now;
    unsigned int onCore[2] = { 0, 0 }, busy = 0, busyToCore0[9] = { 0 }, busyAll[9] = { 0 };
    int i, wrong;
    for (i = 0; i < 2000; i++) {
        int backend = rnd(10) < 6, idle0 = rnd(10) < 4, bias = (i / 250) % 9;
        unsigned int b0 = onCore[0], b1 = onCore[1];
        int reason = sound_core_choose(backend, idle0, bias, &busy), core1 = sound_core_is_core1(reason);
        if (!backend && reason != SOUND_CORE1_IDLE) {
            *rulesBad += 1;
        } else if (backend && idle0 && reason != SOUND_CORE0_IDLE) {
            *rulesBad += 1;
        } else if (backend && !idle0) {
            busyAll[bias]++;
            busyToCore0[bias] += reason == SOUND_BUSY_CORE0;
        }
        onCore[i == misplaceAt ? !core1 : core1]++; // The DSP frame runs on the chosen core (or, broken, the other)
        sound_core_count(&now, reason, b0, b1, onCore[0], onCore[1], &breakArmed);
    }
    for (i = 0; i <= 8; i++) {
        // The counter runs on through the bias changes, so a share is exact to within one partial 8 at each end.
        int want = (int) (busyAll[i] * i / 8), got = (int) busyToCore0[i];
        if (got < want - 2 || got > want + 2) {
            printf("sound core: bias %d sent %d of %u both-busy callbacks to core 0, want %d\n", i, got, busyAll[i], want);
            *rulesBad += 1;
        }
    }
    wrong = sound_core_wrong(&now, &at);
    printf("sound core check%s: %u chosen (core 1 idle %u, core 0 idle %u, both busy to core 1 %u, to core 0 %u), "
           "%u misplaced, %s\n",
           label, now.chosen, now.reasons[0],
           now.reasons[1], now.reasons[2], now.reasons[3], now.misplaced, wrong ? "WRONG" : "ok");
    return wrong;
}

/*
 * P91 (DKR_NDSP_CORE_3D, DKR_NDSP_CORE_3D_CHECK): a simulated race of 2000 DSP frames, 3D for the middle 1000, with
 * DKR_NDSP_CORE mode and DKR_NDSP_CORE_3D mode3d. Each callback runs where its mode puts it; the check counts the 3D
 * frames' callbacks on the wrong core. Returns that count, *seen the callbacks checked, *in2dMoved the 2D callbacks
 * that left their own mode's core (must stay 0: the switch may not touch 2D frames).
 */
static int race3d(int mode, int mode3d, int breakArmed, unsigned int *seen, int *in2dMoved) {
    unsigned int onCore[2] = { 0, 0 };
    int i, wrong = 0;
    *seen = 0;
    *in2dMoved = 0;
    for (i = 0; i < 2000; i++) {
        int stereo = i >= 500 && i < 1500, want, used = sound_core_3d_mode(mode, mode3d, stereo, &want, &breakArmed);
        unsigned int b0 = onCore[0], b1 = onCore[1];
        onCore[used == 1]++; // (Modes 0 and 1 only: 2 is the choice tested above)
        if (!stereo && (want != -1 || used != mode)) {
            *in2dMoved += 1;
        }
        if (want == 0 || want == 1) {
            *seen += 1;
            wrong += sound_core_3d_wrong(want, onCore[0] - b0, onCore[1] - b1, 1);
        }
    }
    return wrong;
}

int main(void) {
    int rulesBad = 0, ok, broken, misplaced;
    unsigned int seen3d, seenOff;
    int moved, moved2, moved3, wrong3d = race3d(1, 0, 0, &seen3d, &moved);
    int broken3d = race3d(1, 0, 1, &seen3d, &moved2), off3d = race3d(1, -1, 0, &seenOff, &moved3);
    printf("sound core 3D check: %u compared, %d on the wrong core; broken on purpose: %d wrong; switch off: %u "
           "compared; 2D callbacks moved %d\n", seen3d, wrong3d, broken3d, seenOff, moved + moved2 + moved3);
    if (wrong3d != 0 || broken3d != 1 || seen3d != 1000 || seenOff != 0 || off3d != 0 || moved + moved2 + moved3 != 0 ||
        sound_core_3d_wrong(1, 1, 0, 0) || !sound_core_3d_wrong(1, 1, 0, 1) || !sound_core_3d_wrong(0, 0, 0, 1)) {
        printf("sound core 3D test FAILED\n");
        return 1;
    }
    ok = !race("", 0, -1, &rulesBad);
    broken = race(" (broken on purpose: one reason left out)", 1, -1, &rulesBad); // K6
    misplaced = race(" (broken on purpose: a frame on the other core)", 0, 777, &rulesBad);
    if (rulesBad || !ok || !broken || !misplaced) {
        printf("sound core test FAILED: rules %d, check ok %d, broken reported %d, misplaced reported %d\n", rulesBad, ok,
               broken, misplaced);
        return 1;
    }
    printf("sound core test: choice rules hold, check ok, both breaks reported WRONG\n");
    return 0;
}
