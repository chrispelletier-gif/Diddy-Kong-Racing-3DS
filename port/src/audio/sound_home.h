#ifndef SOUND_HOME_H
#define SOUND_HOME_H
/*
 * DKR_HOME_SOUND (default 1 on both consoles; 0 = as build 16): the HOME menu froze an Old 3DS inside libctru's DSP
 * sleep (#747, build 16: the step trace's last line was "the DSP goes to sleep next"). libctru's ndsp hook
 * (ndspFinalize) tells the DSP to stop and then waits, with no time limit, for its answer; the DSP answers between
 * frames, and only moves to its next frame when the ndsp thread hands it one. The ndsp thread runs our callback first,
 * and with DKR_NDSP_CORE (P73, Old 3DS default since 2026-12-01) the callback hands its work to a helper on core 1 and
 * waits for it. The share of core 1 drops to 5% on the way to the HOME menu (plat_3ds_quit_point), and the guard
 * before that drop was a blind 10 ms sleep: a hand-over still running then (a callback started just before the flag,
 * or a slow one) waits for a helper that hardly runs any more, the ndsp thread hands the DSP no frame, and the DSP never
 * answers the sleep request. 0.3 had no helper, so HOME worked there.
 *
 * Now the hand-over is a two-sided handshake: the ndsp thread marks a callback in flight before it reads whether it
 * may hand over (sound_home_enter), and the way to the HOME menu (and the DSP's own sleep hook, which runs before
 * ndsp's) sets the hold first and then waits until no callback is in flight (sound_home_settle), so no hand-over can
 * be running or start once the share drops or the DSP is told to sleep. tools/sound_home_test.c models the order with
 * threads, the helper starved once the share is gone; its K6 (--break) uses the old blind sleep and must freeze.
 */

/* ndsp thread, before the callback decides where to run: nonzero if it may hand over (no hold). */
static inline int sound_home_enter(volatile int *inFlight, const volatile int *hold) {
    *inFlight = 1;
    __sync_synchronize(); // (the mark before the hold is read: settle sees one or the other)
    return !*hold;
}

/* ndsp thread, once the callback has returned (from the helper too). */
static inline void sound_home_leave(volatile int *inFlight) {
    __sync_synchronize();
    *inFlight = 0;
}

/* The way to the HOME menu or sleep, after it has set the hold: waits until no callback is in flight. Returns the
 * milliseconds waited, or -1 if one was still in flight after maxMs. */
static inline int sound_home_settle(const volatile int *inFlight, int maxMs, void (*sleepMs)(void)) {
    int ms = 0;
    __sync_synchronize(); // (the hold before the mark is read)
    while (*inFlight) {
        if (ms >= maxMs) {
            return -1;
        }
        sleepMs();
        ms++;
    }
    return ms;
}

#endif
