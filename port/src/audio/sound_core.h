#ifndef SOUND_CORE_H
#define SOUND_CORE_H
/*
 * P75 U3/U4 (DKR_NDSP_CORE 2, proposals/3ds-old3ds-core-balance-u3-plan.md section 2, lever B): the core of each DSP
 * frame's sound callback, chosen per callback, and its self-check (DKR_NDSP_CORE_CHECK). Plain C, so the host test
 * (port/tools/sound_core_test.c) runs the same code as 3ds/audio_ndsp.c.
 *   1. core 1's backend not mid-frame (gGfxSplitBackendWorking 0): core 1, idle, so free;
 *   2. else core 0 idle (plat_core0_idle: the game waiting, the walk not running): core 0, free;
 *   3. else both busy: bias8 of every 8 such callbacks to core 0 (the frame governor's gPlatSoundBias8), the rest to
 *      core 1 (a counter modulo 8).
 * The helper off (it couldn't start, or the system core lends under NDSP_HELPER_MIN_SHARE): core 0, counted apart.
 */
enum { SOUND_CORE1_IDLE, SOUND_CORE0_IDLE, SOUND_BUSY_CORE1, SOUND_BUSY_CORE0, SOUND_HELPER_OFF, SOUND_REASONS };

static inline int sound_core_choose(int backendWorking, int core0Idle, int bias8, unsigned int *busyCount) {
    if (!backendWorking) {
        return SOUND_CORE1_IDLE;
    }
    if (core0Idle) {
        return SOUND_CORE0_IDLE;
    }
    *busyCount = (*busyCount + 1u) & 7u;
    return (int) *busyCount < bias8 ? SOUND_BUSY_CORE0 : SOUND_BUSY_CORE1;
}

static inline int sound_core_is_core1(int reason) {
    return reason == SOUND_CORE1_IDLE || reason == SOUND_BUSY_CORE1;
}

/*
 * The check's counts (written by the callback's thread after each chosen callback, in one stretch with no wait, so a
 * reader on the game's core sees them whole): reasons[] by reason, chosen the callbacks chosen, misplaced those whose
 * DSP frame did not run exactly once on the chosen core (the frames by core, before and after: before0/1, after0/1).
 * breakArmed (DKR_NDSP_CORE_CHECK 2, rule K6): this one callback's reason is left out of reasons[].
 */
typedef struct SoundCoreCounts {
    unsigned int reasons[SOUND_REASONS];
    unsigned int chosen, misplaced;
} SoundCoreCounts;

static inline void sound_core_count(SoundCoreCounts *c, int reason, unsigned int before0, unsigned int before1,
                                    unsigned int after0, unsigned int after1, int *breakArmed) {
    int core1 = sound_core_is_core1(reason);
    if (after0 - before0 != (unsigned int) !core1 || after1 - before1 != (unsigned int) core1) {
        c->misplaced++;
    }
    if (*breakArmed) {
        *breakArmed = 0; // Broken on purpose: this callback's reason not counted
    } else {
        c->reasons[reason]++;
    }
    c->chosen++;
}

/* A window's verdict (now minus at): wrong when the reasons don't add up to the callbacks chosen, or one misplaced. */
static inline int sound_core_wrong(const SoundCoreCounts *now, const SoundCoreCounts *at) {
    unsigned int sum = 0;
    int i;
    for (i = 0; i < SOUND_REASONS; i++) {
        sum += now->reasons[i] - at->reasons[i];
    }
    return sum != now->chosen - at->chosen || now->misplaced != at->misplaced;
}
#endif
