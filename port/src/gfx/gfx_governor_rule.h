#ifndef GFX_GOVERNOR_RULE_H
#define GFX_GOVERNOR_RULE_H
/*
 * P75 U3: the frame governor's arithmetic (gfx_governor.inc), plain C so the host test (port/tools/governor_test.c)
 * runs the same code. All times in ns in, us out.
 *
 * gov_c0_sample: core 0's busy time over the last walk frame = the wall time minus core 0's idle time (the game waiting
 * and the walk not running) minus the walk's own waits inside its frame (gfx_split_walk_waited_ns: the frame slot, ring
 * room and drains), which happen with its bit set. Without that last term an uncapped race limited by core 1 has the
 * walk blocked on the frame slot for most of its frame, c0 grows to the whole period, and the rule would raise the
 * remote share: more work for core 1 exactly when it is the bottleneck (planner review 2026-12-01). (When the game runs
 * while the walk waits, that game time is left out too: c0 errs low, towards less work for core 1.) Returns 0 (skip
 * the sample) when the idle growth is negative or larger than the wall time: the walk preempted the game between its
 * state change and its clock read (plat_core0_set).
 */
static inline int gov_c0_sample(unsigned long long wallNs, long long idleGrowthNs, unsigned long long walkWaitNs,
                                unsigned int *c0Us) {
    unsigned long long out;
    if (idleGrowthNs < 0 || (unsigned long long) idleGrowthNs > wallNs) {
        return 0;
    }
    out = (unsigned long long) idleGrowthNs + walkWaitNs;
    *c0Us = (unsigned int) ((wallNs > out ? wallNs - out : 0) / 1000);
    return 1;
}

/* x = (3x + new) / 4, the first sample taken as is. */
static inline unsigned int gov_smooth(unsigned int x, unsigned int sample) {
    return x == 0 ? sample : (3u * x + sample) / 4u;
}

/*
 * The rule, once a frame: d = c0 - c1 (us). Over 1 ms (core 0 the longer): first the sound back off core 0 (bias down),
 * then more remote share; under 0 (core 1 the longer): less remote share, then past -1 ms with the share used up, more
 * sound to core 0; 0..1 ms: both stay. The share moves 26/256 a frame; the bias once every 8 frames (*biasWait, counted
 * down by the caller). shareOn / biasOn: whether each lever may move.
 */
static inline void gov_rule(unsigned int c0, unsigned int c1, int shareOn, int biasOn, unsigned int *share256,
                            int *bias, int *biasWait) {
    int d = (int) c0 - (int) c1, biasOk = biasOn && *biasWait == 0, biasNew = *bias;
    if (d > 1000) {
        if (*bias > 0) {
            biasNew = biasOk ? *bias - 1 : *bias;
        } else if (shareOn && *share256 < 256) {
            *share256 = *share256 + 26 > 256 ? 256 : *share256 + 26;
        }
    } else if (d < 0) {
        if (shareOn && *share256 > 0) {
            *share256 = *share256 > 26 ? *share256 - 26 : 0;
        } else if (d < -1000 && *bias < 8 && biasOk) {
            biasNew = *bias + 1;
        }
    }
    if (biasNew != *bias) {
        *bias = biasNew;
        *biasWait = 8;
    }
}
#endif
