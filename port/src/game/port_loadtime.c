/*
 * Level load timing. load_level_game / load_level_menu call port_load_begin and port_load_end around the load, and
 * the steps inside it call port_load_step with their name when they finish, so the log gets one line per load:
 *
 *   level load 12 (game): 812 ms: rest 3, track 420, objects 210, racers 95, shadows 40, hud 4; first frame +180 ms
 *
 * "first frame" is how long after the load the renderer finished the first frame drawn after it (texture decoding at
 * load, P8, happens there). The tracks menu's loads of the track under the cursor run on the game's background thread
 * and say "background". When a race was picked in the tracks menu, the line also says how long the player has waited
 * since pressing A on the track and on the last option. A game frame that takes more than LONG_FRAME_MS is logged too.
 * Always on: a load is rare and the marks cost a clock read each.
 */
#include <ultra64.h>
#include "types.h"
#include "port.h"
#include "plat/plat.h"
#include "gfx/gfx_split.h"

#define MAX_STEPS 12
#define LONG_FRAME_MS 150

static const char *sStepName[MAX_STEPS];
static unsigned long long sStepNs[MAX_STEPS];
static s32 sStepCount;
static unsigned long long sLoadStartNs;
static unsigned long long sLastMarkNs;
static s32 sActive;
static char sLine[320];
static volatile s32 sWaitFirstFrame;
static unsigned long long sLoadEndNs;
static s32 sLoadWasGame;
static unsigned long long sPickNs[2]; // Tracks menu: A on the track, A on the last option (0 = none).
static unsigned long long sLastGameFrameNs;
static unsigned long long sBgQueuedNs; // When the tracks menu asked for a background load.
static s32 sBgStartDelayMs;           // How long the background load then took to start, or -1.
/* P53 (DKR_LOAD_PREWARM, default on): this load decodes its textures as it goes, on the renderer thread between
 * frames (port_rcp_textures_now after each step, and a wait for the uploads at the end), while the screen is black,
 * instead of at the first frames after it (the race start's iris used to open on three slow frames). 0 = as before.
 * Not for the tracks menu's background loads, which must not block on the renderer. */
static s32 sPrewarmLoad;
#define START_FRAMES 90 // P53: the race start's frames measured (race_start_frame)
static u32 sLastLoadMs, sLastTexturesMs; // P85: the last level load's ms and its textures step's (port_load_last)
static s32 sStartFrames = -1; // Frames measured so far; -1 none (0: the next frame start is the baseline)
static unsigned long long sStartPrevNs, sStartExcessNs, sStartWorstNs;
s32 bgload_active(void);
static s32 same_name(const char *a, const char *b);

/* The step's textures, timed as a step of their own ("textures"). */
static void prewarm_step(s32 drain) {
    unsigned long long start, now;
    s32 i;
    if (!sPrewarmLoad || bgload_active()) {
        return;
    }
    start = plat_time_ns();
    port_rcp_textures_now(drain);
    now = plat_time_ns();
    for (i = 0; i < sStepCount; i++) {
        if (same_name(sStepName[i], "textures")) {
            break;
        }
    }
    if (i == sStepCount && sStepCount < MAX_STEPS) {
        sStepName[sStepCount] = "textures";
        sStepNs[sStepCount++] = 0;
    }
    if (i < sStepCount) {
        sStepNs[i] += now - start;
    }
    sLastMarkNs = now;
}

/* The tracks menu asked the background thread to load a track (bgload_start). */
void port_load_bg_queued(void) {
    sBgQueuedNs = plat_time_ns();
}

void port_load_begin(void) {
    sBgStartDelayMs = -1;
    if (sBgQueuedNs != 0) {
        sBgStartDelayMs = (s32) ((plat_time_ns() - sBgQueuedNs) / 1000000ULL);
        sBgQueuedNs = 0;
    }
    sStepCount = 0;
    gfx_load_vram_check_clear(); // P85: a race's chk cells count only its own load's VRAM copy check
    sLoadStartNs = sLastMarkNs = plat_time_ns();
    sActive = TRUE;
    sPrewarmLoad = plat_switch("DKR_LOAD_PREWARM", 1) != 0 && !bgload_active();
}

static s32 same_name(const char *a, const char *b) {
    while (*a != '\0' && *a == *b) {
        a++;
        b++;
    }
    return *a == *b;
}

void port_load_step(const char *name) {
    unsigned long long now;
    s32 i;
    if (!sActive) {
        return;
    }
    now = plat_time_ns();
    for (i = 0; i < sStepCount; i++) {
        if (same_name(sStepName[i], name)) {
            break;
        }
    }
    if (i == sStepCount) {
        if (sStepCount == MAX_STEPS) {
            sLastMarkNs = now;
            prewarm_step(FALSE);
            return;
        }
        sStepName[sStepCount] = name;
        sStepNs[sStepCount++] = 0;
    }
    sStepNs[i] += now - sLastMarkNs;
    sLastMarkNs = now;
    prewarm_step(FALSE);
}

void port_load_end(s32 levelId, const char *kind) {
    unsigned long long now;
    s32 len;
    s32 i;
    if (!sActive) {
        return;
    }
    port_load_step("rest");
    if (kind[0] == 'g' && port_race_hud_loaded()) {
        port_load_step("bests"); // P58: a time trial's best run read here, behind black
    }
    prewarm_step(TRUE); // The uploads done too, so the first frame has none
    {
        // P85 (DKR_LOAD_SD_OVERLAP): the test run's SD writes, started before the load, finished behind black
        unsigned long long mark = plat_time_ns();
        if (kind[0] != 'b' && port_autorun_load_end() && sStepCount < MAX_STEPS) {
            sStepName[sStepCount] = "bench SD";
            sStepNs[sStepCount++] = plat_time_ns() - mark;
            sLastMarkNs = plat_time_ns();
        }
    }
    sActive = FALSE;
    now = plat_time_ns();
    if (kind[0] != 'b') {
        // P85: the test run's "ld" cells (port_load_last)
        sLastLoadMs = (u32) ((now - sLoadStartNs) / 1000000ULL);
        sLastTexturesMs = 0;
        for (i = 0; i < sStepCount; i++) {
            if (same_name(sStepName[i], "textures")) {
                sLastTexturesMs = (u32) ((sStepNs[i] + 500000ULL) / 1000000ULL);
            }
        }
    }
    len = plat_snprintf(sLine, sizeof(sLine), "level load %d (%s): %d ms:", (int) levelId, kind,
                        (int) ((now - sLoadStartNs) / 1000000ULL));
    for (i = 0; i < sStepCount && len < (s32) sizeof(sLine) - 1; i++) {
        len += plat_snprintf(sLine + len, sizeof(sLine) - len, "%s %s %d", i ? "," : "", sStepName[i],
                             (int) ((sStepNs[i] + 500000ULL) / 1000000ULL));
    }
    if (sBgStartDelayMs >= 0 && kind[0] == 'b' && len < (s32) sizeof(sLine) - 1) {
        len += plat_snprintf(sLine + len, sizeof(sLine) - len, " (started %d ms after it was asked for)",
                             (int) sBgStartDelayMs);
    }
    sLoadEndNs = now;
    sLoadWasGame = kind[0] == 'g';
    if (sLoadWasGame) {
        sStartFrames = 0;
        sStartExcessNs = sStartWorstNs = 0;
    }
    sWaitFirstFrame = TRUE;
}

/* Tracks menu: the player pressed A on a track (step 0) or on the last option before the race loads (step 1). */
void port_load_pick(s32 step) {
    sPickNs[step] = plat_time_ns();
    if (step == 0) {
        sPickNs[1] = 0;
    }
}

/*
 * Tracks menu, every frame: whether it is holding a step (zooming in on the track, or starting the race) until the
 * background load of the track under the cursor is done. Logs how long it held once it lets go.
 */
void port_load_menu_held(s32 held) {
    static unsigned long long sHeldSinceNs;
    unsigned long long now;
    if (held && sHeldSinceNs == 0) {
        sHeldSinceNs = plat_time_ns();
    } else if (!held && sHeldSinceNs != 0) {
        now = plat_time_ns();
        if (now - sHeldSinceNs > 30000000ULL) {
            plat_log("tracks menu waited %d ms for the background load", (int) ((now - sHeldSinceNs) / 1000000ULL));
        }
        sHeldSinceNs = 0;
    }
}

/*
 * P53: the race start's pacing, for the test run's results (start_excess_ms, start_worst_ms). Over the first
 * START_FRAMES game frames after a "game" load (the load's own frame left out), the time frames ran over the frame
 * cap's period (only frames that missed a retrace: over 1.25 periods), and the longest frame.
 */

static void race_start_frame(unsigned long long now) {
    unsigned long long period, cap;
    if (sStartFrames < 0 || sStartFrames > START_FRAMES) {
        return;
    }
    if (sStartFrames > 0) {
        period = now - sStartPrevNs;
        cap = (unsigned long long) plat_frame_retraces() * 1000000000ULL / 60ULL;
        if (period * 4 > cap * 5) {
            sStartExcessNs += period - cap;
        }
        if (period > sStartWorstNs) {
            sStartWorstNs = period;
        }
    }
    sStartPrevNs = now;
    sStartFrames++;
}

/* P85: the last level load (not the tracks menu's background ones): its ms, and its "textures" step's. */
void port_load_last(u32 *totalMs, u32 *texturesMs) {
    *totalMs = sLastLoadMs;
    *texturesMs = sLastTexturesMs;
}

void port_race_start_stats(float *excessMs, float *worstMs) {
    *excessMs = sStartFrames > 1 ? sStartExcessNs / 1e6f : 0.0f;
    *worstMs = sStartFrames > 1 ? sStartWorstNs / 1e6f : 0.0f;
}

/* Game thread, at the top of every frame: logs a frame that took much longer than it should. */
void port_load_game_frame(s32 gameMode, s32 levelId) {
    unsigned long long now = plat_time_ns();
    race_start_frame(now);
    if (sLastGameFrameNs != 0 && now - sLastGameFrameNs > LONG_FRAME_MS * 1000000ULL) {
        plat_log("long game frame: %d ms (mode %d, level %d)", (int) ((now - sLastGameFrameNs) / 1000000ULL),
                 (int) gameMode, (int) levelId);
    }
    sLastGameFrameNs = now;
}

/* Renderer: a frame has been handed to the GPU. The first one after a load finishes the load's log line. */
void port_gfx_log_cache(void);

void port_mempool_stats(u32 *used, u32 *largestFree, u32 *slotsUsed);
s32 port_native_heap_on(void);
void port_native_heap_stats(u32 *blocks, u32 *bytes, u32 *peakBytes, u32 *peakBlocks);

void port_load_frame_done(void) {
    unsigned long long now;
    if (sWaitFirstFrame) {
        sWaitFirstFrame = FALSE;
        now = plat_time_ns();
        if (sLoadWasGame && sPickNs[0] != 0) {
            plat_log("%s; first frame +%d ms; %d ms since A on the track, %d ms since A on the last option", sLine,
                     (int) ((now - sLoadEndNs) / 1000000ULL), (int) ((now - sPickNs[0]) / 1000000ULL),
                     sPickNs[1] != 0 ? (int) ((now - sPickNs[1]) / 1000000ULL) : -1);
            sPickNs[0] = sPickNs[1] = 0;
        } else {
            plat_log("%s; first frame +%d ms", sLine, (int) ((now - sLoadEndNs) / 1000000ULL));
        }
        port_rom_trim(); // P88 DKR_ROM_TRIM: once the DSP voices hold every sample (os_pi.c)
        plat_log_memory("after the load");
        if (port_rom_trim_level() != 0) {
            static u32 sFileReadsBefore;
            u32 kept, sdReads, sdBytes, wrong, checked, fileReads;
            port_rom_trim_stats(&kept, &sdReads, &sdBytes, &wrong, &checked, &fileReads);
            char check[112];
            check[0] = '\0';
            if (checked != 0) {
                // The card reads this load made for the check and dropped bytes (DKR_ROM_FILE_WINDOW, #720)
                plat_snprintf(check, sizeof(check), "; check: %lu %s, %lu KB checked; %lu card reads this load",
                              (unsigned long) wrong, wrong ? "WRONG" : "wrong", (unsigned long) (checked / 1024),
                              (unsigned long) (fileReads - sFileReadsBefore));
            }
            sFileReadsBefore = fileReads;
            plat_log(
                "ROM after the load: %lu KB kept (trim %d), %lu reads of dropped bytes from the SD card (%lu KB)%s",
                (unsigned long) (kept / 1024), (int) port_rom_trim_level(), (unsigned long) sdReads,
                (unsigned long) (sdBytes / 1024), check);
        }
        {
            u32 used, big, slots;
            port_mempool_stats(&used, &big, &slots);
            extern u32 gPortPoolPeakUsed;
            extern u32 gPortPoolHighWater, gPortPoolTopReserve, gPortMainPoolSize;
            u32 port_pool_hwm_check(void);
            void port_pool_overflow_stats(u32 *count, u32 *bytes, u32 *failed);
            u32 spills, spillBytes, spillFailed;
            static s32 sHwmCheck = -1;
            char check[48];
            if (sHwmCheck < 0) {
                sHwmCheck = plat_switch("DKR_POOL_HWM_CHECK", 0); // 2 is the K6 break (port_main.c)
            }
            check[0] = '\0';
            if (sHwmCheck != 0) {
                u32 wrong = port_pool_hwm_check();
                plat_snprintf(check, sizeof(check), "; check: %lu %s", (unsigned long) wrong,
                              wrong ? "WRONG" : "wrong");
            }
            port_pool_overflow_stats(&spills, &spillBytes, &spillFailed);
            plat_log("game pool after the load: %lu KB used, largest free block %lu KB, %lu slots; most used at a load "
                     "%lu KB; needs %lu KB of %lu (high water %lu + top %lu), %lu overflowed to the heap (%lu KB, %lu "
                     "failed)%s",
                     (unsigned long) (used / 1024), (unsigned long) (big / 1024), (unsigned long) slots,
                     (unsigned long) (gPortPoolPeakUsed / 1024),
                     (unsigned long) ((gPortPoolHighWater + gPortPoolTopReserve + 1023) / 1024),
                     (unsigned long) (gPortMainPoolSize / 1024), (unsigned long) (gPortPoolHighWater / 1024),
                     (unsigned long) (gPortPoolTopReserve / 1024), (unsigned long) spills,
                     (unsigned long) (spillBytes / 1024), (unsigned long) spillFailed, check);
            if (port_native_heap_on()) {
                u32 blocks, bytes, peakBytes, peakBlocks;
                port_native_heap_stats(&blocks, &bytes, &peakBytes, &peakBlocks);
                plat_log("native heap after the load: %lu blocks, %lu KB (at most %lu blocks, %lu KB so far)",
                         (unsigned long) blocks, (unsigned long) (bytes / 1024), (unsigned long) peakBlocks,
                         (unsigned long) (peakBytes / 1024));
            }
        }
        port_gfx_log_cache();
    }
}
