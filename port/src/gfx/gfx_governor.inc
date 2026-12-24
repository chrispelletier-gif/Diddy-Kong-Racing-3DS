/*
 * P75 U3 + U4, the Old 3DS frame governor (2026-12-01, proposals/3ds-old3ds-core-balance-u3-plan.md). Included by
 * gfx_rdp.c after ordered_remote_ok. Two levers and a small controller; nothing drawn changes, nor its order.
 *
 * Lever A, the remote share (DKR_REMOTE_SHARE, DKR_REMOTE_AUTO): with the buckets on the backend (sRemote,
 * DKR_NATIVE_REMOTE != 0), each native record the backend could make the vertices of (native_record's first remote
 * branch) goes there only while the frame's sent/all vertices stay under the share (remote_share_take); the others are
 * made by the walk, whose finished vertices still go to the backend's buckets (the walk-done send) or, for a draw whose
 * order matters, into the walk's own batch, as with NR 1. sShare256 256 is NR 3 as before (no counters touched).
 *   DKR_REMOTE_SHARE  0..256 a fixed share (default 256); -1 (test value) a new pseudo-random share every frame.
 *   DKR_REMOTE_AUTO   1: the controller sets the share each frame (needs DKR_NATIVE_REMOTE != 0; logs once if not).
 *   DKR_REMOTE_AUTO_CHECK 1: counts remote sends made while the walk's batch still held draws (must be 0: the batch is
 *     flushed before a send) and frames whose sent/all is off the share by more than one record (must be 0); log
 *     "remote share check: ...", plat_check_report("remote share"). 2 (rule K6): once a frame the flush before a remote
 *     send is skipped while a batch waits; must report wrong (and change the frames).
 * Lever B, the sound callback's core per DSP frame (DKR_NDSP_CORE 2, 3ds/audio_ndsp.c): core 1 when its backend is not
 * mid-frame, core 0 when it is idle (plat_core0_idle), else gPlatSoundBias8 of 8 to core 0, which this sets.
 *
 * The controller (gfx_governor_frame, once a frame on the walk's thread at the frame set-up): c0 is core 0's busy time
 * over the last frame (wall time minus gPlatCore0IdleNs's growth: the game waiting and the walk not running), c1 core
 * 1's backend busy time a frame (gfx_split_backend_busy_ns / _frames, the sound helper's preemption included), both
 * smoothed x = (3x + new) / 4, in us. d = c0 - c1: over 1 ms (core 0 the longer) takes the sound back off core 0 first,
 * then raises the share; under 0 (core 1 the longer) lowers the share, then, past -1 ms with the share used up, moves
 * sound to core 0, slowly; between 0 and 1 ms both stay. The share moves at most 26/256 a frame, the bias once every 8
 * frames. A race start (switch epoch) puts both at 0. Old 3DS only (both switches read as off on a New 3DS).
 * Per race: "governor: ..." (gfx_governor_line, autorun_cores.txt) and the results' gov columns (gfx_governor_cells).
 */
static unsigned int sShare256 = 256;        // 0..256: the part of eligible vertices whose maths go to the backend this frame
static unsigned int sShareAll, sShareSent;  // This frame's eligible vertices seen and sent (reset at the frame's start)
static unsigned int sShareMaxTotal;         // This frame's largest eligible record (the check's tolerance)
static s32 sShareFixed = 256;      // DKR_REMOTE_SHARE
static s32 sRemoteAuto, sRemoteAutoCheck, sSoundAuto; // DKR_REMOTE_AUTO, _CHECK, DKR_NDSP_CORE == 2
static s32 sGovEpoch = -1;
static s32 sShareBreakArmed;       // K6: this frame's flush before a send not yet skipped
static unsigned int sShareFlushWrong, sShareFramesWrong, sShareFramesChecked, sShareWrongSeen, sShareLogFrame;
static unsigned int sGovRand = 12345u;
static unsigned long long sGovLastNs, sGovLastBusyNs, sGovLastWalkWaitNs;
static long long sGovLastIdleNs;
static unsigned int sGovLastFrames, sGovC0, sGovC1, sGovBiasWait;
/* The per-race window (gfx_governor_line reset 1) */
static unsigned int sGovSkips; // c0 samples skipped (gov_c0_sample: idle growth < 0 or > wall)
static unsigned int sShareOrderedKept, sShareOrderedSent; // DKR_REMOTE_AUTO_CHECK: order-dependent records by path
static unsigned int sGovFrames, sGovShareSum, sGovShareMin = 256, sGovShareMax, sGovShareChanges, sGovBiasSum;
static unsigned long long sGovC0Sum, sGovC1Sum;

static inline s32 remote_share_take(s32 total, s32 ordered) {
    s32 take;
    if (sShare256 >= 256 && !sRemoteAutoCheck) {
        return TRUE; // NR 3 as before
    }
    sShareAll += (unsigned int) total;
    if ((unsigned int) total > sShareMaxTotal) {
        sShareMaxTotal = (unsigned int) total;
    }
    take = sShareSent * 256u < sShare256 * sShareAll; // Keeps sent/all at the share, spread through the frame
    if (take) {
        sShareSent += (unsigned int) total;
    }
    if (UNLIKELY(sRemoteAutoCheck) && ordered) {
        sShareOrderedSent += take != 0;
        sShareOrderedKept += take == 0;
    }
    return take;
}

/* The remote send's flush of the walk's waiting batch, with the check's count and its break (K6). */
static inline void remote_share_flush(void) {
    if (UNLIKELY(sRemoteAutoCheck >= 2) && sShareBreakArmed) {
        sShareBreakArmed = FALSE; // Broken on purpose: this frame's first waiting batch is drawn after the send
    } else {
        flush_cpu_batch();
    }
}
static inline void remote_share_sent(void) {
    if (UNLIKELY(sRemoteAutoCheck) && sBatchCount > 0) {
        sShareFlushWrong++;
    }
}

/* The last frame's share check (DKR_REMOTE_AUTO_CHECK), at the next frame's start. */
static NOINLINE COLD void remote_share_check_frame(void) {
    unsigned long long want = (unsigned long long) sShare256 * sShareAll, got = (unsigned long long) sShareSent * 256u;
    unsigned long long off = want > got ? want - got : got - want;
    unsigned int wrong = sShareFlushWrong;
    if (sShareAll == 0) {
        return;
    }
    sShareFramesChecked++;
    if (off > (unsigned long long) sShareMaxTotal * 256u) {
        sShareFramesWrong++;
    }
    plat_check_report("remote share", sShareFramesWrong + wrong != sShareWrongSeen);
    if (sShareFramesWrong + wrong != 0 && sShareWrongSeen == 0) {
        plat_log("remote share check: first wrong by frame %u (%u sends with a batch waiting, %u frames off the share; "
                 "share %u/256, sent %u of %u vertices)",
                 (unsigned int) sFrameCount, wrong, sShareFramesWrong, sShare256, sShareSent, sShareAll);
    }
    sShareWrongSeen = sShareFramesWrong + wrong;
    if (sShareFramesChecked - sShareLogFrame >= 600) {
        sShareLogFrame = sShareFramesChecked;
        plat_log("remote share check: %u frames checked, %u wrong (%u sends with a batch waiting, %u frames off the "
                 "share); order-dependent records %u kept on the walk, %u sent%s",
                 sShareFramesChecked, sShareFramesWrong + wrong, wrong, sShareFramesWrong, sShareOrderedKept,
                 sShareOrderedSent,
                 sRemoteAutoCheck >= 2 ? " (broken on purpose)" : "");
    }
}

static NOINLINE COLD void governor_rule(void) {
    int bias = gPlatSoundBias8, wait = (int) sGovBiasWait;
    gov_rule(sGovC0, sGovC1, sRemoteAuto && sRemote, sSoundAuto, &sShare256, &bias, &wait);
    gPlatSoundBias8 = bias;
    sGovBiasWait = (unsigned int) wait;
}

/* Once a frame, on the walk's thread, after native_remote_take (sRemote is this frame's). */
static NOINLINE COLD void gfx_governor_frame(void) { // (Out of port_gfx_run_frame: the hot walk set)
    unsigned long long now, busy, walkWait;
    long long idle;
    unsigned int frames, prevShare = sShare256;
    if (sGovEpoch != gPlatSwitchEpoch) {
        s32 share = plat_switch("DKR_REMOTE_SHARE", 256);
        s32 autoOn = plat_old_3ds() && plat_switch("DKR_REMOTE_AUTO", 0) != 0;
        sGovEpoch = gPlatSwitchEpoch;
        sRemoteAutoCheck = plat_old_3ds() ? plat_switch("DKR_REMOTE_AUTO_CHECK", 0) : 0;
        sSoundAuto = plat_old_3ds() && plat_switch("DKR_NDSP_CORE", 1) == 2;
        sShareFixed = !plat_old_3ds() ? 256 : share < 0 ? -1 : share > 256 ? 256 : share;
        if (autoOn && !sRemoteAuto && sNativeRemote == 0) {
            plat_log("remote share: DKR_REMOTE_AUTO needs DKR_NATIVE_REMOTE != 0 (the buckets on the backend); off");
        }
        sRemoteAuto = autoOn && sNativeRemote != 0;
        sShare256 = sRemoteAuto ? 0 : sShareFixed >= 0 ? (unsigned int) sShareFixed : 0; // A race starts at share 0
        gPlatSoundBias8 = 0;
        sGovBiasWait = 0;
        sGovC0 = sGovC1 = 0;
        sGovLastNs = 0;
        prevShare = sShare256;
    } else if (UNLIKELY(sRemoteAutoCheck)) {
        remote_share_check_frame();
    }
    sShareAll = sShareSent = sShareMaxTotal = 0;
    sShareBreakArmed = TRUE;
    if (!sRemoteAuto && !sSoundAuto) {
        if (sShareFixed < 0) {
            sGovRand = sGovRand * 1103515245u + 12345u;
            sShare256 = (sGovRand >> 16) % 257u; // Test value: a new share every frame (the host frame compare)
        }
        sGovLastNs = 0;
        goto stats;
    }
#ifndef __arm__
    // The self-check in a repeatable run (CI "Remote share check"): scripted times, core 0 the longer for 32 frames and
    // then core 1, so the share goes all the way up and down in every run. With the PC's own times it was chance
    // whether the share moved at all (0 to 39 order-dependent records sent of 14,210; one run of 7 failed at 0).
    if (sRemoteAutoCheck && plat_getenv("DKR_LOCKSTEP") != NULL) {
        static unsigned int sScripted;
        int up = (sScripted++ / 32) % 2 == 0;
        sGovC0 = up ? 20000 : 15000;
        sGovC1 = up ? 15000 : 20000;
        governor_rule();
        goto stats;
    }
#endif
    // The inputs: core 0's busy time over the last frame (the walk's bit is set, so the idle sum is whole), core 1's.
    now = plat_time_ns();
    idle = gPlatCore0IdleNs;
    busy = gfx_split_backend_busy_ns();
    frames = gfx_split_backend_frames();
    walkWait = gfx_split_walk_waited_ns();
    if (sGovLastNs != 0 && now - sGovLastNs < 200000000ULL) { // (Not across a load)
        unsigned int c0;
        if (gov_c0_sample(now - sGovLastNs, idle - sGovLastIdleNs, walkWait - sGovLastWalkWaitNs, &c0)) {
            sGovC0 = gov_smooth(sGovC0, c0);
        } else {
            sGovSkips++;
        }
        if (frames != sGovLastFrames) {
            sGovC1 = gov_smooth(sGovC1, (unsigned int) ((busy - sGovLastBusyNs) / 1000 / (frames - sGovLastFrames)));
        }
        if (sGovBiasWait > 0) {
            sGovBiasWait--;
        }
        if (sGovC0 != 0 && sGovC1 != 0) {
            governor_rule();
        }
        sGovC0Sum += sGovC0;
        sGovC1Sum += sGovC1;
    }
    sGovLastNs = now;
    sGovLastIdleNs = idle;
    sGovLastBusyNs = busy;
    sGovLastWalkWaitNs = walkWait;
    sGovLastFrames = frames;
stats:
    sGovFrames++;
    sGovShareSum += sShare256;
    sGovShareMin = sShare256 < sGovShareMin ? sShare256 : sGovShareMin;
    sGovShareMax = sShare256 > sGovShareMax ? sShare256 : sGovShareMax;
    sGovShareChanges += sShare256 != prevShare;
    sGovBiasSum += (unsigned int) gPlatSoundBias8;
}

/* The per-race line (port_profile.c prof_core_breakdown; reset 1 starts the window): "" when neither lever is on. */
int gfx_governor_line(int reset, char *out, int size) {
    unsigned int cb[5];
    int n;
    if (reset) {
        sGovFrames = sGovShareSum = sGovShareMax = sGovShareChanges = sGovBiasSum = sGovSkips = 0;
        sGovShareMin = 256;
        sGovC0Sum = sGovC1Sum = 0;
        return 0;
    }
    if (size > 0) {
        out[0] = '\0';
    }
    if (size <= 0 || sGovFrames == 0 || (!sRemoteAuto && !sSoundAuto && sShareFixed == 256)) {
        return 0;
    }
    plat_audio_callback_reasons(cb);
    n = plat_snprintf(out, size,
                      "governor (DKR_REMOTE_AUTO %d, DKR_REMOTE_SHARE %d, DKR_NDSP_CORE %d): remote share mean %.0f%% "
                      "(min %u, max %u of 256, changes %u), sound bias mean %.2f/8, core 0 / core 1 mean %.2f / %.2f "
                      "ms, core 0 samples skipped %u; callbacks: core 1 idle %u, core 0 idle %u, both busy to core 1 %u, to core 0 %u, helper off %u",
                      (int) sRemoteAuto, (int) sShareFixed, sSoundAuto ? 2 : (int) plat_switch("DKR_NDSP_CORE", 1),
                      sGovShareSum * 100.0 / 256.0 / sGovFrames, sGovShareMin, sGovShareMax, sGovShareChanges,
                      (double) sGovBiasSum / sGovFrames, sGovC0Sum / 1000.0 / sGovFrames,
                      sGovC1Sum / 1000.0 / sGovFrames, sGovSkips, cb[0], cb[1], cb[2], cb[3], cb[4]);
    return n < size ? n : size - 1;
}

/* The results' gov columns (port_autorun.c record_result, appended at the end): ",gov,share_pct,bias8,cb..." */
int gfx_governor_cells(char *out, int size) {
    unsigned int cb[5];
    plat_audio_callback_reasons(cb);
    if (sGovFrames == 0 || (!sRemoteAuto && !sSoundAuto && sShareFixed == 256)) {
        return plat_snprintf(out, size, ",gov,-,-,%u,%u,%u,%u", cb[0], cb[1], cb[2], cb[3]);
    }
    return plat_snprintf(out, size, ",gov,%.1f,%.2f,%u,%u,%u,%u", sGovShareSum * 100.0 / 256.0 / sGovFrames,
                         (double) sGovBiasSum / sGovFrames, cb[0], cb[1], cb[2], cb[3]);
}
