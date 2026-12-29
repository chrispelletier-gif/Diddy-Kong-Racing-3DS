/*
 * Per-stage frame profiler (see plat/profile.h for the stages).
 *
 *   DKR_PROFILE=1   Shows the profiler on the bottom screen (updated every second) and logs a summary line every
 *                   few seconds. The Settings menu's Profiler row on the bottom screen does the same, and is
 *                   remembered in profiler.txt in the data directory. The unattended test run (DKR_AUTORUN) profiles
 *                   and logs too, but only shows the readout if one of those is on.
 * While it is off, the stages and counters are still collected (prof_recording) for the flight recorder
 * (port/src/plat/recorder.c), which keeps every frame's row; only the readout, the log lines and the renderer's parts
 * (prof_part, which reads the clock around every draw) wait for it.
 *
 * Each stage has exactly one writer thread, which keeps a running total in microseconds; readers take the difference
 * between two snapshots, so nothing is ever reset under a writer's feet. 32-bit totals are read and written in one
 * go on every target, and wrap after 71 minutes, far longer than any window.
 */
#include <ultra64.h>
#include <string.h>
#include "types.h"
#include "port.h"
#include "plat/plat.h"
#include "plat/profile.h"
#include "plat/recorder.h"
#include "gfx/gfx_split.h"
#include "gfx/gfx_frame_parts.h"
#include "port_drawtag.h"
#include "plat/bottom_screen.h"

#define USER_FILE "profiler.txt"

static s32 sEnabled = -1;      // DKR_PROFILE.
static volatile s32 sUserOn;   // The bottom screen button.
static s32 sGameThreadOn;      // Whether the game thread is timing its frames (from the top of one): 2 while the
                               // readout is on too.

/* Running totals (only ever increased, by the stage's own thread). */
static volatile u32 sTotalUs[PROF_STAGE_COUNT];
static unsigned long long sTotalNs[PROF_STAGE_COUNT]; // Private to each stage's writer.
static volatile u32 sCounters[PROF_COUNTER_COUNT];
static volatile u32 sRenderedFrames;

/* Per-window maxima kept by the renderer thread; a window start asks for them to be cleared. */
static volatile u32 sRenderMaxUs[PROF_WINDOW_COUNT];
static volatile u32 sGpuMaxUs[PROF_WINDOW_COUNT];
static volatile u32 sMaxClearRequest[PROF_WINDOW_COUNT];
static u32 sMaxCleared[PROF_WINDOW_COUNT];
/* The renderer's waits and texture work during the current task. */
static unsigned long long sTaskGpuWaitNs;
static unsigned long long sTaskTextureNs;

/* Game thread state. */
static unsigned long long sMarkNs[4];
static unsigned long long sLogicStartNs;
static unsigned long long sLogicNs; // Logic time of the current frame.
static u32 sBuildUs;                // Logic + scene time of the current frame.
static unsigned long long sLastFrameEndNs;
static u32 sGameFrames;

/*
 * DKR_PROF_SHARED_CORE (default 1; 0 = the old numbers): on an Old 3DS the renderer's display list walk runs on the
 * game's core above every game thread, so whatever of it lands while the game builds a frame was counted as the game's
 * scene (and logic) time, and again as the renderer's (rdp). With the switch on, that time is taken out of logic and
 * scene and kept as PROF_SHARED_CORE ("renderer on the game core"), so scene is the game's own work; the game core's
 * load (logic + scene + shared) and the profiler's "held back by" answer stay as they were. Read at each frame's start.
 */
static s32 sSharedOn;
static unsigned long long sOtherAtLoopNs;  // shared_core_now() at the frame's start
static unsigned long long sOtherAtLogicNs; // and at the start of the logic window running now
static unsigned long long sLogicOtherNs;   // Other threads' time inside this frame's logic windows
static unsigned long long sFrameSharedNs;  // This frame's shared time (at PROF_MARK_BUILT), for the flight recorder

extern volatile int gPortSoundPlayersCore;
extern volatile unsigned long long gPortSoundPlayersNs, gPortSoundPlayersStartNs, gPortWalkTotalNs, gPortWalkStartNs;

/* What other threads on the game's core have run so far: the walk on an Old 3DS (a New 3DS's walk has a core of its
 * own), and the N64 sound players when they run on the game's core (0) of a 3DS. Unlike the sections' sec_other_now()
 * the players are left out when their core is unknown (-1: a PC, where they run on another host core), so PC and New
 * 3DS numbers stay as they were. */
static unsigned long long shared_core_now(unsigned long long now) {
    unsigned long long total = 0;
    if (plat_old_3ds()) {
        unsigned long long walkStart = gPortWalkStartNs;
        total = gPortWalkTotalNs;
        if (walkStart != 0 && now > walkStart) {
            total += now - walkStart;
        }
    }
    if (gPortSoundPlayersCore == 0) {
        unsigned long long playersStart = gPortSoundPlayersStartNs;
        total += gPortSoundPlayersNs;
        if (playersStart != 0 && now > playersStart) {
            total += now - playersStart;
        }
    }
    return total;
}

/* The frame time histogram behind the 1% low, and where a frame stops counting as one, two, three or more retraces (half a
 * retrace past each, so a late vblank doesn't move a frame up a group). */
#define PERIOD_BIN_US 500
#define PERIOD_BINS 256
#define PACED_60_US 25000
#define PACED_30_US 41667
#define PACED_20_US 58333

typedef struct Window {
    u32 startTotalUs[PROF_STAGE_COUNT];
    u32 startCounters[PROF_COUNTER_COUNT];
    u32 startRenderedFrames;
    u32 startGameFrames;
    unsigned long long startNs;
    unsigned long long startIdleNs;
    unsigned long long startRenderIdleNs;
    unsigned long long startBackendNs;
    unsigned long long startSound1Ns; // the sound callback's time on core 1 (gPortSoundCore1Ns)
    // Game thread statistics, kept per window directly.
    u32 rateFrames[PROF_RATE_BUCKETS];
    u32 worstFrameUs;
    u32 worstBuildUs;
    u32 hitches;
    u32 pacedFrames[4];
    // Frame to frame steadiness: the sum of the changes in period between consecutive game frames, how many were
    // summed, the last period and its pace bucket, and how often the pace (60/30/20/slower) changed.
    unsigned long long jitterSumUs;
    u32 jitterCount, lastPeriodUs, lastPace, paceChanges;
    u32 periodBins[PERIOD_BINS]; // Game frame periods in half milliseconds, the last bin taking all longer ones.
    // P56: the CPU counters' totals (plat_pmu_totals) and the clock reads at the window's start.
    PlatPmuSample startPmu[PLAT_PMU_SLOTS];
    unsigned int startPmuFrames[PLAT_PMU_SLOTS];
    u32 startClockReads;
} Window;

static Window sWindows[PROF_WINDOW_COUNT];
/* P73 (DKR_NDSP_CORE, audio_ndsp.c): the sound callback's own time on core 1 (defined with the core window, below). */
extern volatile unsigned long long gPortSoundCore1Ns;
/* The host's core 1 check (prof_core1_test, DKR_PROF_CORE1_TEST): stands in for the two-core renderer's backend, which
 * a PC doesn't run, so the PROFILER page's core 1 and the core window's are fed the same made-up race. */
static s32 sCore1Test;
static unsigned long long sCore1TestBackendNs;
static unsigned long long core1_backend_ns(void) {
    return sCore1Test ? sCore1TestBackendNs : gfx_split_backend_busy_ns();
}
static s32 core1_split(void) {
    return sCore1Test || gfx_split_active();
}
static char sStatus[320]; /* a test run's lines (port_autorun.c show_status): room for the longest bench row's name */
static s32 sOverlayShown; // The readout is on the bottom screen.
static s32 sLogCounter;

static void user_file_path(char *path, s32 size) {
    plat_snprintf(path, size, "%s/" USER_FILE, plat_data_dir());
}

/* The first call's read of the Profiler row's file and DKR_PROFILE, out of prof_enabled: the renderer asks it at
 * every draw. */
static PLAT_COLD void read_profile_setting(void) {
    char path[256];
    char text[16];
    int length;
    user_file_path(path, sizeof(path));
    length = plat_load_file_start(path, text, sizeof(text) - 1);
    text[length > 0 ? length : 0] = '\0';
    sUserOn = PLAT_DEBUG_TOOLS && text[0] == '1'; // A player's build has no Profiler row to turn it off.
    sEnabled = plat_getenv("DKR_PROFILE") != NULL;
}

/* On with DKR_PROFILE, the Settings menu's Profiler row, and during the unattended test run (which can start and stop at any time).
 * Out of line: one copy next to the renderer's per-draw code, rather than one in each of its callers. */
PLAT_HOT PLAT_NOINLINE int prof_enabled(void) {
    if (__builtin_expect(sEnabled < 0, 0)) {
        read_profile_setting();
    }
    return sEnabled || sUserOn || port_autorun_enabled();
}

int prof_recording(void) {
    return TRUE;
}

int prof_user_enabled(void) {
    prof_enabled();
    return sUserOn;
}

void prof_set_user_enabled(int on) {
    char path[256];
    prof_enabled();
    sUserOn = on != 0;
    user_file_path(path, sizeof(path));
    plat_save_file(path, on ? "1\n" : "0\n", 2);
}

volatile int gProfWalkCore = PROF_WALK_IDLE;
volatile unsigned long long gProfSoundInWalkNs;

/* P72 B (profile.h): a sound callback that preempted the timed walk on its core */
void prof_sound_in_walk(unsigned long long ns) {
    int core = gProfWalkCore;
    if (core != PROF_WALK_IDLE && core == plat_core_id()) {
        gProfSoundInWalkNs += ns;
    }
}

void prof_add(int stage, unsigned long long ns) {
    if (stage == PROF_GPU_WAIT) {
        if (!gfx_split_active()) { // Else the waits are the second renderer thread's, not the walk's
            sTaskGpuWaitNs += ns;
        }
    } else if (stage == PROF_TEXTURE) {
        sTaskTextureNs += ns;
    }
    sTotalNs[stage] += ns;
    sTotalUs[stage] = (u32) (sTotalNs[stage] / 1000);
    if (stage == PROF_GPU_DRAW) {
        s32 w;
        // Cleared together with the renderer maximum, in prof_render_frame (the same thread).
        for (w = 0; w < PROF_WINDOW_COUNT; w++) {
            if ((u32) (ns / 1000) > sGpuMaxUs[w]) {
                sGpuMaxUs[w] = (u32) (ns / 1000);
            }
        }
    }
}

void prof_count(int counter, unsigned int n) {
    sCounters[counter] += n;
}

static unsigned long long sPartNs[PROF_PART_COUNT];
static unsigned long long sPartLoggedNs[PROF_PART_COUNT];
static u32 sPartLoggedFrames;
static unsigned long long sTaskTimerNs; // This display list's walk clock reads (PROF_PART_WALK_TIMER)

void prof_part(int part, unsigned long long ns) {
    sPartNs[part] += ns;
    if (part == PROF_PART_WALK_TIMER) {
        sTaskTimerNs += ns;
    }
}

unsigned long long prof_clock_read_cost(void) {
    static unsigned long long sCost;
    if (sCost == 0) {
        // The fastest of a few tries, so a thread switch in one doesn't count.
        s32 attempt, i;
        for (attempt = 0; attempt < 8; attempt++) {
            unsigned long long start = plat_ticks(), cost;
            for (i = 0; i < 32; i++) {
                (void) plat_ticks();
            }
            cost = (plat_ticks() - start) * 256 / 33;
            if (attempt == 0 || cost < sCost) {
                sCost = cost;
            }
        }
        if (sCost == 0) {
            sCost = 1;
        }
        port_log("profiler: a clock read takes %llu ns", (sCost * 1000000000ULL / 256) / plat_ticks_per_second());
    }
    return sCost;
}

void prof_render_task(unsigned long long totalNs) {
    unsigned long long busyNs;
    s32 w;
    // Whatever the task spent neither waiting for the GPU nor on textures was display list work.
    busyNs = totalNs > sTaskGpuWaitNs ? totalNs - sTaskGpuWaitNs : 0;
    // Nor timing the walk's parts, so the renderer's time reads the same with or without them.
    busyNs = busyNs > sTaskTimerNs ? busyNs - sTaskTimerNs : 0;
    sTaskTimerNs = 0;
    prof_add(PROF_RDP, busyNs > sTaskTextureNs ? busyNs - sTaskTextureNs : 0);
    sTaskGpuWaitNs = 0;
    sTaskTextureNs = 0;
    sRenderedFrames++;
    for (w = 0; w < PROF_WINDOW_COUNT; w++) {
        u32 request = sMaxClearRequest[w];
        if (sMaxCleared[w] != request) {
            sMaxCleared[w] = request;
            sRenderMaxUs[w] = 0;
            sGpuMaxUs[w] = 0;
        }
        if ((u32) (busyNs / 1000) > sRenderMaxUs[w]) {
            sRenderMaxUs[w] = (u32) (busyNs / 1000);
        }
    }
}

void prof_logic_begin(void) {
    sLogicStartNs = plat_time_ns();
    if (sSharedOn) {
        sOtherAtLogicNs = shared_core_now(sLogicStartNs);
    }
}

void prof_logic_end(void) {
    unsigned long long now = plat_time_ns(), spent = now - sLogicStartNs;
    sLogicNs += spent;
    if (sSharedOn) {
        unsigned long long other = shared_core_now(now);
        other = other > sOtherAtLogicNs ? other - sOtherAtLogicNs : 0;
        sLogicOtherNs += other < spent ? other : spent; // (64-bit reads of another core's counters may tear)
    }
}

void prof_window_start(int window) {
    Window *w = &sWindows[window];
    s32 i;
    for (i = 0; i < PROF_STAGE_COUNT; i++) {
        w->startTotalUs[i] = sTotalUs[i];
    }
    for (i = 0; i < PROF_COUNTER_COUNT; i++) {
        w->startCounters[i] = sCounters[i];
    }
    for (i = 0; i < PROF_RATE_BUCKETS; i++) {
        w->rateFrames[i] = 0;
    }
    bzero(w->pacedFrames, sizeof(w->pacedFrames));
    bzero(w->periodBins, sizeof(w->periodBins));
    w->jitterSumUs = 0;
    w->jitterCount = w->lastPeriodUs = w->paceChanges = 0;
    w->lastPace = 0xFF;
    w->startRenderedFrames = sRenderedFrames;
    w->startGameFrames = sGameFrames;
    w->startNs = plat_time_ns();
    w->startIdleNs = plat_idle_ns();
    w->startRenderIdleNs = plat_render_idle_ns();
    w->startBackendNs = core1_backend_ns();
    w->startSound1Ns = gPortSoundCore1Ns;
    w->worstFrameUs = 0;
    w->worstBuildUs = 0;
    w->hitches = 0;
    for (i = 0; i < PLAT_PMU_SLOTS; i++) {
        plat_pmu_totals(i, &w->startPmu[i], &w->startPmuFrames[i]);
    }
    w->startClockReads = plat_clock_reads();
    {
        unsigned int replaced, gap;
        plat_shown_stats(window, TRUE, &replaced, &gap);
    }
    sMaxClearRequest[window]++;
}

/* P56: the window's CPU counters, pictures shown and clock reads (profile.h ProfCpuStats). */
static void cpu_window_read(int window, const Window *w, ProfCpuStats *out) {
    s32 i;
    bzero(out, sizeof(*out));
    for (i = 0; i < PLAT_PMU_SLOTS; i++) {
        PlatPmuSample now;
        unsigned int frames;
        plat_pmu_totals(i, &now, &frames);
        out->pmuFrames[i] = frames - w->startPmuFrames[i];
        if (i == PLAT_PMU_GAME && out->pmuFrames[i] > 0) {
            // The kind the window's frames were counted with (not DKR_PMU now: a bench row's switches are gone by
            // the time its results are written)
            out->pmuKind = now.kind;
        }
        out->cycles[i] = now.cycles - w->startPmu[i].cycles;
        out->fetchStall[i] = now.pmn0 - w->startPmu[i].pmn0;
        out->pmn1[i] = now.pmn1 - w->startPmu[i].pmn1;
    }
    out->shownMeasured = plat_shown_stats(window, FALSE, &out->replaced, &out->longestShownGapUs);
    out->clockReads = plat_clock_reads() - w->startClockReads;
}

/* P56: the summary's line for the CPU counters (DKR_PMU), the sound callback and the clock reads, a game frame each. */
static const char *cpu_line(const ProfStats *s) {
    static char line[192];
    s32 at = 0;
    line[0] = '\0';
    if (s->cpu.pmuKind >= 5 && s->cpu.pmuFrames[0]) {
        // P64: kinds 5 and 6 count events, not stalls: micro TLB (PMN0) and main TLB (PMN1) misses a game frame
        at +=
            plat_snprintf(line + at, sizeof(line) - at, "TLB misses a frame: game core %s micro %.1fk, main %.1fk",
                          s->cpu.pmuKind == 5 ? "data" : "instruction",
                          s->cpu.fetchStall[0] / 1e3 / s->cpu.pmuFrames[0], s->cpu.pmn1[0] / 1e3 / s->cpu.pmuFrames[0]);
        if (s->cpu.pmuFrames[1]) {
            at += plat_snprintf(line + at, sizeof(line) - at, "; render core %.1fk, %.1fk",
                                s->cpu.fetchStall[1] / 1e3 / s->cpu.pmuFrames[1],
                                s->cpu.pmn1[1] / 1e3 / s->cpu.pmuFrames[1]);
        }
        at += plat_snprintf(line + at, sizeof(line) - at, "\n");
    } else if (s->cpu.pmuKind && s->cpu.pmuFrames[0]) {
        // P60 A1: PMN0 is the fetch stall for DKR_PMU 1 and 2, the data hazard stall for 3, the load/store unit full
        // stall for 4 (plat.h plat_pmu_on)
        static const char *const sStallNames[5] = { "fetch", "fetch", "fetch", "data", "load/store full" };
        at += plat_snprintf(line + at, sizeof(line) - at, "%s stall: game core %d%%",
                            sStallNames[s->cpu.pmuKind >= 1 && s->cpu.pmuKind <= 4 ? s->cpu.pmuKind : 0],
                            s->cpu.cycles[0] ? (int) (s->cpu.fetchStall[0] * 100 / s->cpu.cycles[0]) : 0);
        if (s->cpu.pmuKind == 3 && s->cpu.pmn1[0]) {
            // PMN1 counted the instructions executed: cycles per instruction
            at += plat_snprintf(line + at, sizeof(line) - at, " (%.2f cycles an instruction)",
                                (double) s->cpu.cycles[0] / s->cpu.pmn1[0]);
        }
        if (s->cpu.pmuFrames[1]) {
            at += plat_snprintf(line + at, sizeof(line) - at, " render core %d%%",
                                s->cpu.cycles[1] ? (int) (s->cpu.fetchStall[1] * 100 / s->cpu.cycles[1]) : 0);
            if (s->cpu.pmuKind == 3 && s->cpu.pmn1[1]) {
                at += plat_snprintf(line + at, sizeof(line) - at, " (%.2f)", (double) s->cpu.cycles[1] / s->cpu.pmn1[1]);
            }
        }
        at += plat_snprintf(line + at, sizeof(line) - at, "\n");
    }
    plat_snprintf(line + at, sizeof(line) - at, "sound callback %.2f ms, clock reads %u a frame\n",
                  s->counters[PROF_SOUND_CALLBACKS] && s->gameFrames
                      ? s->stageNs[PROF_SOUND_CALLBACK] / 1e6 / s->gameFrames : 0.0,
                  s->gameFrames ? s->cpu.clockReads / s->gameFrames : 0);
    return line;
}

/* The frame time that the slowest 1% of a window's game frames took at least: the middle of the half-millisecond bin
 * the 99th percentile lands in. */
static u32 low1_frame_us(const Window *w) {
    u32 total = 0, seen = 0, slowest;
    s32 i;
    for (i = 0; i < PERIOD_BINS; i++) {
        total += w->periodBins[i];
    }
    if (total == 0) {
        return 0;
    }
    slowest = (total + 99) / 100;
    for (i = PERIOD_BINS - 1; i > 0; i--) {
        seen += w->periodBins[i];
        if (seen >= slowest) {
            break;
        }
    }
    return i * PERIOD_BIN_US + PERIOD_BIN_US / 2;
}

void prof_window_read(int window, ProfStats *out) {
    Window *w = &sWindows[window];
    s32 i;
    for (i = 0; i < PROF_STAGE_COUNT; i++) {
        out->stageNs[i] = (unsigned long long) (u32) (sTotalUs[i] - w->startTotalUs[i]) * 1000;
    }
    for (i = 0; i < PROF_COUNTER_COUNT; i++) {
        out->counters[i] = sCounters[i] - w->startCounters[i];
    }
    for (i = 0; i < PROF_RATE_BUCKETS; i++) {
        out->rateFrames[i] = w->rateFrames[i];
    }
    out->gameFrames = sGameFrames - w->startGameFrames;
    out->renderedFrames = sRenderedFrames - w->startRenderedFrames;
    out->elapsedNs = plat_time_ns() - w->startNs;
    out->idleNs = plat_idle_ns() - w->startIdleNs;
    out->renderIdleNs = plat_render_idle_ns() - w->startRenderIdleNs;
    out->backendBusyNs = core1_backend_ns() - w->startBackendNs;
    out->sound1Ns = gPortSoundCore1Ns - w->startSound1Ns;
    out->worstFrameUs = w->worstFrameUs;
    out->worstBuildUs = w->worstBuildUs;
    out->hitches = w->hitches;
    out->low1FrameUs = low1_frame_us(w);
    for (i = 0; i < 4; i++) {
        out->pacedFrames[i] = w->pacedFrames[i];
    }
    out->jitterUs = w->jitterCount ? (unsigned int) (w->jitterSumUs / w->jitterCount) : 0;
    out->paceChanges = w->paceChanges;
    cpu_window_read(window, w, &out->cpu);
    if (sMaxCleared[window] == sMaxClearRequest[window]) {
        out->worstRenderUs = sRenderMaxUs[window];
        out->worstGpuUs = sGpuMaxUs[window];
    } else {
        out->worstRenderUs = 0; // Nothing rendered since the window started.
        out->worstGpuUs = 0;
    }
}

static double per_frame_ms(const ProfStats *s, s32 stage, u32 frames) {
    return frames ? s->stageNs[stage] / 1e6 / frames : 0.0;
}

/* P54 step 0: the renderer core's busy ms a game frame, as the uncapped table counts it (core_frame): the two-core
 * renderer's backend when it runs (an Old 3DS's system core), else a New 3DS's renderer whole (an Old 3DS without the
 * split has its renderer on the game's core, counted there). */
static int port_prof_core_page(void);

/* DKR_PROF_CORE_PAGE: core 1's busy ms a game frame on an Old 3DS with the two-core renderer: the backend and the sound
 * callback when it runs there (DKR_NDSP_CORE 1), as the core window counts it (core_frame's sCore1SumUs). The host's
 * check broken on purpose (DKR_PROF_CORE1_TEST=2, rule K6) leaves the sound out, and must then report a mismatch. */
static double core1_ms(const ProfStats *s) {
    unsigned long long ns = s->backendBusyNs + (sCore1Test == 2 ? 0 : s->sound1Ns);
    return s->gameFrames ? ns / 1e6 / s->gameFrames : 0.0;
}

static double renderer_core_ms(const ProfStats *s) {
    if (core1_split()) {
        if (port_prof_core_page()) {
            return core1_ms(s); // (with the sound callback: the spare line and the limit agree with the core window)
        }
        return s->gameFrames ? s->backendBusyNs / 1e6 / s->gameFrames : 0.0;
    }
    return plat_old_3ds() ? 0.0
                          : per_frame_ms(s, PROF_RDP, s->renderedFrames) + per_frame_ms(s, PROF_TEXTURE, s->renderedFrames);
}

/* The game core's ms a game frame: the game's logic and scene and the renderer's time there (an Old 3DS's walk). */
static double game_core_ms(const ProfStats *s) {
    return per_frame_ms(s, PROF_LOGIC, s->gameFrames) + per_frame_ms(s, PROF_SCENE, s->gameFrames) +
           per_frame_ms(s, PROF_SHARED_CORE, s->gameFrames);
}

/* The cap's period in ms (one retrace a game frame at 60 fps, two at 30). */
static double cap_period_ms(void) {
    return 1000.0 / 60.0 * (plat_frame_retraces() > 0 ? plat_frame_retraces() : 1);
}

const char *prof_limit(const ProfStats *s) {
    double game = game_core_ms(s); // (the game core's whole load, as before the split)
    double gpu = per_frame_ms(s, PROF_GPU_DRAW, s->renderedFrames);
    if (port_prof_cores()) {
        double render = renderer_core_ms(s), period = cap_period_ms();
        if (game < period * 0.9 && render < period * 0.9 && gpu < period * 0.9) {
            return "retrace";
        }
        if (gpu > game && gpu > render) {
            return "GPU";
        }
        return (game >= render) ? "game core" : "renderer core";
    } else {
        double render = per_frame_ms(s, PROF_RDP, s->renderedFrames) + per_frame_ms(s, PROF_TEXTURE, s->renderedFrames);
        if (gpu > game && gpu > render) {
            return "GPU";
        }
        return (game >= render) ? "game CPU" : "renderer CPU";
    }
}

void prof_set_status(const char *text) {
    s32 i = 0;
    if (text != NULL) {
        for (; text[i] != '\0' && i < (s32) sizeof(sStatus) - 1; i++) {
            sStatus[i] = text[i];
        }
    }
    sStatus[i] = '\0';
}

static int percent(u32 part, u32 whole) {
    return whole ? (int) (((unsigned long long) part * 100 + whole / 2) / whole) : 0;
}

/*
 * The draw mix and the object mix (profile.h): the game thread's build time per kind and per object kind, the object
 * logic's time, and the scene counts, as the game draws; taken with the renderer's once a second into the last
 * second's (the monitor and the log lines) and the window's (a test run's race). The clock is only read on timed
 * frames (sGameTimed): while the profiler is on, and on an Old 3DS, whose clock reads are system calls, one frame in 8.
 */
static s32 sGameTimed;
static u32 sGameFrameCount;
static unsigned long long sKindBuildNs[PROF_KINDS];
/* v30 game core sections (port_drawtag.h PORT_SEC_*): this run of timed frames' time per section. v31: timed every
 * frame (not every 8th on the Old 3DS: 2 dozen clock reads a frame), from one frame's start to the next (the waits and
 * the code after the frame's end too), and the slowest frame's sections kept apart: what a 50 ms frame spent its time
 * on, where the average hides it. */
static unsigned long long sSecNs[PORT_SEC_COUNT], sSecStartNs, sSecFrameNs[PORT_SEC_COUNT], sSecWorstNs[PORT_SEC_COUNT];
static unsigned long long sSecWorstTotal;
static u32 sSecFrames;
static s32 sSecNow;
static const char *const sSecNames[PORT_SEC_COUNT] = {
    "top", "game", "logic", "after logic", "waves", "shadows", "prelude", "sky", "view", "segments",
    "sort", "objects", "late", "weather", "hud", "game tail", "sound", "tail", "render wait", "vsync",
    "end: racer detail", "end: note", "end: autorun", "end: race HUD", "end: loop", "profiler",
};
/* v31: the N64 sound players' frames (audiomgr.c port_native_audio_frame, on their own thread): time and count. */
extern volatile unsigned long long gPortSoundPlayersNs;
extern volatile unsigned int gPortSoundPlayersFrames;
extern volatile int gPortSoundPlayersCore;
extern volatile unsigned long long gPortSoundPlayersStartNs, gPortWalkTotalNs, gPortWalkStartNs;
static unsigned long long sSecOtherNs[PORT_SEC_COUNT], sSecWorstOtherNs[PORT_SEC_COUNT], sSecOtherLast;
static unsigned long long sSecOtherSumNs[PORT_SEC_COUNT];
/* The same, never reset by the log lines: the core window's (prof_core_window_start) per-race breakdown. */
static unsigned long long sSecRunNs[PORT_SEC_COUNT], sSecRunOtherNs[PORT_SEC_COUNT];
static u32 sSecRunFrames;
static s32 sOverlayDue, sIdleLog = -1; // v32 DKR_PROF_IDLE_LOG: the readout waits for the next frame's BUILT mark

/* The walk's time so far (and the sound players' when they share the game's core): what other threads on the game's
 * core have run, so a section's time can be split into the game's own and theirs. */
static unsigned long long sec_other_now(unsigned long long now) {
    unsigned long long walkStart = gPortWalkStartNs, total = 0;
    if (plat_old_3ds()) { // (A New 3DS's walk has a core of its own)
        total = gPortWalkTotalNs;
        if (walkStart != 0 && now > walkStart) {
            total += now - walkStart;
        }
    }
    if (gPortSoundPlayersCore != 1) {
        unsigned long long playersStart = gPortSoundPlayersStartNs;
        total += gPortSoundPlayersNs;
        if (playersStart != 0 && now > playersStart) {
            total += now - playersStart;
        }
    }
    return total;
}

/*
 * P61 M1 (DKR_PMU 1-6): the CPU counters per game core section, on timed frames (sGameTimed: an Old 3DS's 1 in 8) with
 * the counters on. A sample (three system calls) at each section change; what the game's core counted in between
 * (the game, and an Old 3DS's walk and sound players there) goes to the section. The "top" section holds the walk, so
 * walk, logic and scene build each get their own stall share and events. Whatever DKR_PMU kind is on is summed.
 */
static unsigned long long sSecPmu[PORT_SEC_COUNT][3], sSecPmuRun[PORT_SEC_COUNT][3];
static u32 sSecPmuFrames, sSecPmuRunFrames;
static s32 sSecPmuHave, sSecPmuKind;
static PlatPmuSample sSecPmuLast;
static s32 prof_lean_now(void);

/*
 * P93 (DKR_PMU_SECTIONS=1, default 0, debug builds): the cache misses of every game core section in one race, to decide
 * whether laying the hot code out again is worth it. DKR_PMU counts one kind of event a race, and two Whale Bay races
 * differ too much (300 to 850 racer triangles a frame) to set one's instruction misses beside another's data misses;
 * and its frames are the ones the draw mix also times, whose hundreds of clock reads (system calls) use the caches
 * themselves. Here one frame in 3 is counted and the kinds take turns (sTurnKinds), so each kind gets every 15th
 * frame: no common factor with the 2, 4 and 8 frame patterns (karts at 30, shadows in turns), so no kind sees only one
 * half of them. While it is on, neither the game nor the walk times its draw kinds (gPortPmuTurns): those columns of
 * the race's draw mix read 0. The cost of a reading itself is measured beside it (a second one straight after the
 * frame's first). The self-check is part of it (chk "cpu counters"): each frame's sections must add up to its first
 * and last readings, for all three counters. DKR_PMU_SECTIONS=2 leaves one section out a frame (rule K6).
 */
#define TURN_EVERY 3
#define TURN_KINDS 5
static const u8 sTurnKinds[TURN_KINDS] = { 1, 2, 3, 4, 6 };
static unsigned long long sTurnSum[TURN_KINDS][PORT_SEC_COUNT][3], sTurnCost[TURN_KINDS][3], sTurnFrameSum[3];
static u32 sTurnFrames[TURN_KINDS], sTurnReads[TURN_KINDS], sTurnWrong, sTurnFrame;
static s32 sTurn = -1; // This frame's place in sTurnKinds (-1: not a counted frame)
static PlatPmuSample sTurnFirst;
volatile int gPortPmuTurns; // (profile.h)

/* A section's end on a counted frame (d: what the core counted in it). */
static PLAT_COLD void turn_section(const unsigned long long *d) {
    s32 i;
    sTurnReads[sTurn]++;
    if (gPortPmuTurns == 2 && sSecNow == PORT_SEC_LOGIC) {
        return; // Broken on purpose
    }
    for (i = 0; i < 3; i++) {
        sTurnSum[sTurn][sSecNow][i] += d[i];
        sTurnFrameSum[i] += d[i];
    }
}

/* A counted frame's end (its last section is in): the check. */
static PLAT_COLD void turn_frame_done(void) {
    s32 wrong = sSecPmuLast.cycles - sTurnFirst.cycles != sTurnFrameSum[0] ||
                sSecPmuLast.pmn0 - sTurnFirst.pmn0 != sTurnFrameSum[1] ||
                sSecPmuLast.pmn1 - sTurnFirst.pmn1 != sTurnFrameSum[2];
    sTurnWrong += wrong;
    plat_check_report("cpu counters", wrong);
    sTurn = -1;
    sSecPmuHave = FALSE;
}

/* A frame's start with DKR_PMU_SECTIONS on: whether it is counted, and as which kind. */
static PLAT_COLD void turn_frame_start(void) {
    PlatPmuSample second;
    s32 turn;
    if (++sTurnFrame % TURN_EVERY != 0 || !prof_enabled() || prof_lean_now()) {
        return;
    }
    turn = sTurnFrame / TURN_EVERY % TURN_KINDS;
    if (!plat_pmu_turn(sTurnKinds[turn])) {
        return;
    }
    plat_pmu_sample(&sTurnFirst);
    plat_pmu_sample(&second);
    sTurnCost[turn][0] += second.cycles - sTurnFirst.cycles;
    sTurnCost[turn][1] += second.pmn0 - sTurnFirst.pmn0;
    sTurnCost[turn][2] += second.pmn1 - sTurnFirst.pmn1;
    sTurnFrames[turn]++;
    sTurnFirst = sSecPmuLast = second;
    __builtin_memset(sTurnFrameSum, 0, sizeof(sTurnFrameSum));
    sTurn = turn;
    sSecPmuHave = TRUE;
}

/* A race's start (prof_core_window_start). */
static void turn_window_start(void) {
    __builtin_memset(sTurnSum, 0, sizeof(sTurnSum));
    __builtin_memset(sTurnCost, 0, sizeof(sTurnCost));
    __builtin_memset(sTurnFrames, 0, sizeof(sTurnFrames));
    __builtin_memset(sTurnReads, 0, sizeof(sTurnReads));
    sTurnWrong = 0;
}

/* One value of a section's row: counter i of the kind at turn, a frame, in units of div. */
static double turn_value(s32 turn, s32 sec, s32 i, double div) {
    return sTurnFrames[turn] ? sTurnSum[turn][sec][i] / div / sTurnFrames[turn] : 0.0;
}

int prof_pmu_sections(char *out, int size) {
    static const char *const sKinds[TURN_KINDS] = { "I-cache", "D-cache reads", "data waits", "load/store full",
                                                    "I page lookups" };
    s32 k, t, i, at = 0;
    out[0] = '\0';
    for (t = 0; t < TURN_KINDS; t++) {
        if (sTurnFrames[t] == 0) {
            return 0;
        }
    }
    at += plat_snprintf(
        out, size,
        "cache misses by section, a frame (%lu frames counted, %lu wrong): section | M cycles "
        "| I-cache misses k | fetch stall M cycles | D-cache read misses k | D-cache write misses k | "
        "data stall M cycles | load/store full M cycles | M instructions | I micro TLB misses k | main "
        "TLB misses k\n",
        (unsigned long) (sTurnFrames[0] + sTurnFrames[1] + sTurnFrames[2] + sTurnFrames[3] + sTurnFrames[4]),
        (unsigned long) sTurnWrong);
    for (k = 0; k < PORT_SEC_COUNT && at < size; k++) {
        double cycles = 0.0;
        for (t = 0; t < TURN_KINDS; t++) {
            cycles += turn_value(t, k, 0, 1e6) / TURN_KINDS;
        }
        if (cycles < 0.01) {
            continue;
        }
        // (The fetch stall is counted by both kinds 1 and 2; the first's goes with its misses.)
        at += plat_snprintf(out + at, size - at,
                            "  %s | %.3f | %.2f | %.3f | %.2f | %.2f | %.3f | %.3f | %.3f | %.2f | "
                            "%.2f\n",
                            sSecNames[k], cycles, turn_value(0, k, 2, 1e3), turn_value(0, k, 1, 1e6),
                            turn_value(1, k, 2, 1e3), turn_value(3, k, 2, 1e3), turn_value(2, k, 1, 1e6),
                            turn_value(3, k, 1, 1e6), turn_value(2, k, 2, 1e6), turn_value(4, k, 1, 1e3),
                            turn_value(4, k, 2, 1e3));
    }
    for (t = 0; t < TURN_KINDS && at < size; t++) {
        unsigned long long cycles = 0;
        for (i = 0; i < PORT_SEC_COUNT; i++) {
            cycles += sTurnSum[t][i][0];
        }
        at += plat_snprintf(out + at, size - at,
                            "  turn %s: %lu frames, %.3f M cycles a frame, %.1f readings a frame at "
                            "%.0f cycles, %.0f and %.1f events each (inside the sections above)\n",
                            sKinds[t], (unsigned long) sTurnFrames[t], cycles / 1e6 / sTurnFrames[t],
                            (double) sTurnReads[t] / sTurnFrames[t], (double) sTurnCost[t][0] / sTurnFrames[t],
                            (double) sTurnCost[t][1] / sTurnFrames[t], (double) sTurnCost[t][2] / sTurnFrames[t]);
    }
    return at < size ? at : size - 1;
}

static PLAT_COLD void sec_pmu_sample(void) {
    PlatPmuSample now;
    plat_pmu_sample(&now);
    // (A delta that went backwards, the counters reset by a change of kind, is dropped.)
    if (now.cycles >= sSecPmuLast.cycles && now.pmn0 >= sSecPmuLast.pmn0 && now.pmn1 >= sSecPmuLast.pmn1) {
        unsigned long long d[3] = {now.cycles - sSecPmuLast.cycles, now.pmn0 - sSecPmuLast.pmn0,
                                   now.pmn1 - sSecPmuLast.pmn1};
        s32 i;
        if (sTurn >= 0) {
            turn_section(d);
            sSecPmuLast = now;
            return;
        }
        for (i = 0; i < 3; i++) {
            sSecPmu[sSecNow][i] += d[i];
            sSecPmuRun[sSecNow][i] += d[i];
        }
    }
    sSecPmuLast = now;
}

/* "top 2.41/18%/9.1k, logic ..." for sums over frames (the sections with 0.01 M cycles a frame or more). */
static s32 sec_pmu_format(unsigned long long (*sum)[3], u32 frames, char *out, s32 size) {
    s32 k, n = 0;
    out[0] = '\0';
    for (k = 0; k < PORT_SEC_COUNT && n < size - 48 && frames > 0; k++) {
        if (sum[k][0] < 10000ULL * frames) {
            continue;
        }
        n += plat_snprintf(out + n, size - n, "%s%s %.2f/%d%%/%.1fk", n ? ", " : "", sSecNames[k],
                           sum[k][0] / 1e6 / frames, (int) (sum[k][1] * 100 / sum[k][0]), sum[k][2] / 1e3 / frames);
    }
    return n;
}

static const char *sec_pmu_kind_name(s32 kind) {
    switch (kind) {
        case 1:
            return "M cycles/instruction fetch stall/k I-cache misses";
        case 2:
            return "M cycles/instruction fetch stall/k D-cache read misses";
        case 5:
            return "M cycles/data micro TLB misses per 100 cycles/k main TLB misses";
        case 6:
            return "M cycles/instruction micro TLB misses per 100 cycles/k main TLB misses";
        default:
            return "M cycles/PMN0 share/k PMN1 events";
    }
}

/*
 * P74 (DKR_LATE_PARTS, 2026-11-29, owner via proposals/3ds-old3ds-core-usage-breakdown.md item 8): the game core's
 * "late" section (tracks.c render_scene after the object loops: the see-through track, the water waves' drawing, the
 * particle and see-through object pass) split into parts, because Whale Bay's is 1.07 ms a frame against Jungle Falls'
 * 0.28 and the waves' update (0.06) is timed apart. tracks.c marks each part (PORT_LATE_PART: one clock read ends the
 * running part and starts the next; the pass's objects one read each); the parts are wall time (an Old 3DS's walk and
 * sound callback inside, as the section's own number). Off by default (a clock read per drawn object); the bench row
 * turns it on. The self-check (DKR_LATE_PARTS_CHECK, 1 by default with the parts, 2 broken on purpose: the largest
 * part left out of the sum, rule K6; 0 off): on the same frames the parts must add up to the section's own time within
 * 5% (gfx_frame_parts_agree); what lies outside is only the marks' own lines at the section's two ends.
 */
static const char *const sLateNames[PORT_LATE_PARTS] = {
    "see-through track", "waves drawn", "set-up", "loop", "particles", "see-through objects", "object shadows",
    "water effects", "shields/magnets", "end (void check)",
};
static unsigned long long sLateNs[PORT_LATE_PARTS], sLateStart, sLateCheckNs;
static unsigned long long sLateFrameParts[PORT_LATE_PARTS];
static s32 sLateOpen = -1; // The part running (-1: none)
static u32 sLateFrames, sLateFramesOff, sLateCount[PORT_LATE_PARTS];

int port_late_begin(void) {
    if (sSecStartNs == 0 || sSecNow != PORT_SEC_LATE || plat_switch("DKR_LATE_PARTS", 0) == 0) {
        sLateOpen = -1;
        return FALSE;
    }
    sLateStart = plat_time_ns();
    sLateOpen = PORT_LATE_SEGMENTS;
    sLateCount[PORT_LATE_SEGMENTS]++;
    return TRUE;
}

void port_late_part(int part) {
    unsigned long long now;
    if (sLateOpen < 0) {
        return;
    }
    now = plat_time_ns();
    sLateFrameParts[sLateOpen] += now - sLateStart;
    sLateStart = now;
    if (part < 0 || part >= PORT_LATE_PARTS) {
        part = PORT_LATE_END;
    }
    sLateOpen = part;
    sLateCount[part]++;
}

/* The end of the last part (tracks.c, the late pass's last line): the section closes at the next port_game_section. */
void port_late_done(void) {
    unsigned long long now;
    if (sLateOpen < 0) {
        return;
    }
    now = plat_time_ns();
    sLateFrameParts[sLateOpen] += now - sLateStart;
    sLateOpen = PORT_LATE_PARTS; // Closed; late_close_frame pairs it with the section's time
}

/* port_game_section closing the late section (spent: its wall time this time round): the parts against it. */
static void late_close_frame(unsigned long long spent) {
    unsigned long long sum = 0;
    s32 k;
    if (sLateOpen != PORT_LATE_PARTS) { // A late section without its last mark (a path the marks miss): count it all
        port_late_done();
    }
    for (k = 0; k < PORT_LATE_PARTS; k++) {
        sum += sLateFrameParts[k];
        sLateNs[k] += sLateFrameParts[k];
        sLateFrameParts[k] = 0;
    }
    sLateCheckNs += spent;
    sLateFrames++;
    // Frames whose parts miss the section by more than 5% and 20 us (the marks' own reads are a few us)
    if ((sum > spent ? sum - spent : spent - sum) > spent / 20 + 20000ULL) {
        sLateFramesOff++;
    }
    sLateOpen = -1;
}

/* The per-race line (prof_core_breakdown; reset 1 starts the window), "" (0) when the parts weren't on. */
static int late_parts_window(int reset, char *out, int size) {
    static unsigned long long sAtNs[PORT_LATE_PARTS], sAtCheck;
    static u32 sAtFrames, sAtOff;
    unsigned long long delta[PORT_LATE_PARTS], total;
    long long outside;
    u32 frames;
    s32 k, at, check, drop = -1, agree;
    if (reset) {
        __builtin_memcpy(sAtNs, sLateNs, sizeof(sAtNs));
        sAtCheck = sLateCheckNs;
        sAtFrames = sLateFrames;
        sAtOff = sLateFramesOff;
        return 0;
    }
    frames = sLateFrames - sAtFrames;
    if (size <= 0) {
        return 0;
    }
    out[0] = '\0';
    if (frames == 0) {
        return 0;
    }
    for (k = 0; k < PORT_LATE_PARTS; k++) {
        delta[k] = sLateNs[k] - sAtNs[k];
    }
    total = sLateCheckNs - sAtCheck;
    at = plat_snprintf(out, size, "late parts (ms a frame; section %.3f):", total / 1e6 / frames);
    for (k = 0; k < PORT_LATE_PARTS && at < size; k++) {
        at += plat_snprintf(out + at, size - at, "%s %s %.3f", k ? "," : "", sLateNames[k], delta[k] / 1e6 / frames);
    }
    check = plat_switch("DKR_LATE_PARTS_CHECK", 1);
    if (check != 0 && at < size) {
        if (check == 2) {
            drop = gfx_frame_parts_largest(delta, PORT_LATE_PARTS); // Broken on purpose (rule K6)
        }
        // Floor 0: the late section keeps the plain 5% allowance (the 0.06 ms floor is for the frame start/end bucket).
        agree = gfx_frame_parts_agree(total, delta, PORT_LATE_PARTS, drop, 0, &outside) &&
                (drop >= 0 || sLateFramesOff - sAtOff <= frames / 100);
        plat_check_report("late parts", !agree); // Once a race (the core window): the results' chk columns
        at += plat_snprintf(out + at, size - at,
                            "; check%s: %.3f of %.3f ms outside the parts, %lu of %lu frames off by over 5%%, %s",
                            drop >= 0 ? " (broken on purpose)" : "", outside / 1e6 / frames, total / 1e6 / frames,
                            (unsigned long) (sLateFramesOff - sAtOff), (unsigned long) frames, agree ? "ok" : "WRONG");
    }
    return at < size ? at : size - 1;
}

/*
 * P74 (DKR_SHADOW_COUNT, 2026-11-29, same item): what the shadows and water ripples under objects cost on the game
 * thread (tracks.c shadow_update: 0.73 ms a frame on Whale Bay, 0.97 on Jungle Falls), to decide whether keeping each
 * shadow's ground triangles from the frame before (a cache) could save ~0.3-0.5 ms. Counted per frame: shadows and
 * water effects generated, the segments searched, the ground triangles of the batches looked at, past the grid mask,
 * past the height test, inside the shadow's square ("collected": they go to the clipper), clipped, emitted (3+
 * corners left); and timed: the whole shadow_update, each shadow_generate, within it the clip and corner merge
 * (func_800304C8 + func_8002FF6C + the merge loop: these stay with a cache) and the mesh build (func_8002F2AC +
 * func_8002F440), the waves' path (func_8002EEEC), and the shading probes of objects without a shadow drawn
 * (func_8002DE30). Search = generate - clip/merge - build - waves. Off by default (two clock reads per collected
 * triangle). Host and console alike: the counts are the same game code, the ms are the console's.
 */
static unsigned long long sShcNs[PORT_SHC_TIMES];
static u32 sShc[PORT_SHC_COUNTS];
static s32 sShcOn;

int port_shadow_count_begin(void) {
    sShcOn = plat_switch("DKR_SHADOW_COUNT", 0) != 0;
    if (sShcOn) {
        sShc[PORT_SHC_UPDATES]++;
    }
    return sShcOn;
}

unsigned long long port_shadow_clock(void) {
    return plat_time_ns();
}

void port_shadow_add(int what, int n) {
    sShc[what] += (u32) n;
}

void port_shadow_time(int what, unsigned long long ns) {
    sShcNs[what] += ns;
}

/* "shadows (DKR_SHADOW_COUNT, a frame): ..." over the given deltas. */
static int shadow_count_format(const u32 *c, const unsigned long long *t, char *out, int size) {
    double f = c[PORT_SHC_UPDATES] ? 1.0 / c[PORT_SHC_UPDATES] : 0.0, ms = f / 1e6;
    u32 gen = c[PORT_SHC_SHADOWS] + c[PORT_SHC_WATER];
    unsigned long long clip = t[PORT_SHC_T_CLIP], build = t[PORT_SHC_T_BUILD], waves = t[PORT_SHC_T_WAVES];
    unsigned long long genNs = t[PORT_SHC_T_GENERATE], rest = clip + build + waves;
    unsigned long long search = genNs > rest ? genNs - rest : 0;
    return plat_snprintf(out, size,
                         "shadows (DKR_SHADOW_COUNT, a frame over %lu frames): %.1f shadows + %.1f water effects, "
                         "%.1f segments searched; ground tris in the batches %.1f, past the grid mask %.1f, past the "
                         "height %.1f, collected (in the square) %.1f, clipped %.1f, emitted %.1f (%.1f corners); a "
                         "shadow: %.1f collected, %.1f emitted; wave path %.1f; shading probes %.1f; ms: shadow_update "
                         "%.3f = generate %.3f (search %.3f, clip+merge %.3f, mesh build %.3f, wave path %.3f) + shading "
                         "probes %.3f + rest %.3f",
                         (unsigned long) c[PORT_SHC_UPDATES], c[PORT_SHC_SHADOWS] * f, c[PORT_SHC_WATER] * f,
                         c[PORT_SHC_SEGS] * f, c[PORT_SHC_TRIS] * f, c[PORT_SHC_TRIS_MASK] * f, c[PORT_SHC_TRIS_Y] * f,
                         c[PORT_SHC_TRIS_BOX] * f, c[PORT_SHC_TRIS_CLIPPED] * f, c[PORT_SHC_TRIS_EMITTED] * f,
                         c[PORT_SHC_CORNERS] * f, gen ? (double) c[PORT_SHC_TRIS_BOX] / gen : 0.0,
                         gen ? (double) c[PORT_SHC_TRIS_EMITTED] / gen : 0.0, c[PORT_SHC_WAVE_SEGS] * f,
                         c[PORT_SHC_PROBES] * f, t[PORT_SHC_T_UPDATE] * ms, genNs * ms, search * ms, clip * ms,
                         build * ms, waves * ms, t[PORT_SHC_T_PROBES] * ms,
                         (t[PORT_SHC_T_UPDATE] > genNs + t[PORT_SHC_T_PROBES]
                              ? t[PORT_SHC_T_UPDATE] - genNs - t[PORT_SHC_T_PROBES]
                              : 0) * ms);
}

/* shadow_update's end (tracks.c): the log line every 600 counted frames (the host run reads these). */
void port_shadow_update_done(unsigned long long ns) {
    static u32 sAtC[PORT_SHC_COUNTS];
    static unsigned long long sAtT[PORT_SHC_TIMES];
    sShcNs[PORT_SHC_T_UPDATE] += ns;
    if (sShc[PORT_SHC_UPDATES] - sAtC[PORT_SHC_UPDATES] >= 600) {
        u32 c[PORT_SHC_COUNTS];
        unsigned long long t[PORT_SHC_TIMES];
        char line[640];
        s32 k;
        for (k = 0; k < PORT_SHC_COUNTS; k++) {
            c[k] = sShc[k] - sAtC[k];
            sAtC[k] = sShc[k];
        }
        for (k = 0; k < PORT_SHC_TIMES; k++) {
            t[k] = sShcNs[k] - sAtT[k];
            sAtT[k] = sShcNs[k];
        }
        shadow_count_format(c, t, line, sizeof(line));
        port_log("%s", line);
    }
}

/* The per-race line (prof_core_breakdown; reset 1 starts the window), "" (0) when nothing was counted. */
static int shadow_count_window(int reset, char *out, int size) {
    static u32 sAtC[PORT_SHC_COUNTS];
    static unsigned long long sAtT[PORT_SHC_TIMES];
    u32 c[PORT_SHC_COUNTS];
    unsigned long long t[PORT_SHC_TIMES];
    s32 k, n;
    if (reset) {
        __builtin_memcpy(sAtC, sShc, sizeof(sAtC));
        __builtin_memcpy(sAtT, sShcNs, sizeof(sAtT));
        return 0;
    }
    if (size <= 0) {
        return 0;
    }
    out[0] = '\0';
    if (sShc[PORT_SHC_UPDATES] == sAtC[PORT_SHC_UPDATES]) {
        return 0;
    }
    for (k = 0; k < PORT_SHC_COUNTS; k++) {
        c[k] = sShc[k] - sAtC[k];
    }
    for (k = 0; k < PORT_SHC_TIMES; k++) {
        t[k] = sShcNs[k] - sAtT[k];
    }
    n = shadow_count_format(c, t, out, size);
    return n < size ? n : size - 1;
}

void port_game_section(int section) {
    unsigned long long now, spent;
    if (sSecStartNs == 0) {
        return;
    }
    if (__builtin_expect(sSecPmuHave, 0)) {
        sec_pmu_sample();
    }
    now = plat_time_ns();
    spent = now - sSecStartNs;
    sSecNs[sSecNow] += spent;
    sSecRunNs[sSecNow] += spent;
    sSecFrameNs[sSecNow] += spent;
    {
        unsigned long long other = sec_other_now(now), inside = other - sSecOtherLast;
        inside = inside < spent ? inside : spent; // (64-bit reads of another core's counters may tear)
        sSecOtherNs[sSecNow] += inside;
        sSecOtherSumNs[sSecNow] += inside;
        sSecRunOtherNs[sSecNow] += inside;
        sSecOtherLast = other;
    }
    if (sSecNow == PORT_SEC_LATE && sLateOpen >= 0) {
        late_close_frame(spent); // P74: the late section's parts against its own time
    }
    sSecStartNs = now;
    sSecNow = section;
}

/* At a frame's start: the last frame's sections, kept if it was the slowest so far. */
static void sec_frame_done(void) {
    unsigned long long total = 0;
    s32 k;
    for (k = 0; k < PORT_SEC_COUNT; k++) {
        total += sSecFrameNs[k];
    }
    if (total > sSecWorstTotal) {
        sSecWorstTotal = total;
        __builtin_memcpy(sSecWorstNs, sSecFrameNs, sizeof(sSecWorstNs));
        __builtin_memcpy(sSecWorstOtherNs, sSecOtherNs, sizeof(sSecWorstOtherNs));
    }
    __builtin_memset(sSecFrameNs, 0, sizeof(sSecFrameNs));
    __builtin_memset(sSecOtherNs, 0, sizeof(sSecOtherNs));
}
static unsigned long long sKindStartNs, sOtherAtStartNs;
/* P54 step 0 (DKR_PROF_CORES): on timed frames, shared_core_now() at the last kind switch, so that the walk's time on
 * the game's core while a kind was built comes off that kind (and its object) and is shown apart (sKindWalkNs). */
static s32 sKindCores;
static unsigned long long sKindOtherNs, sKindWalkNs;
static s32 sKindNow, sObjNow = PROF_OBJ_NONE;
static unsigned long sGameTimedFrames;
static ProfSceneCounts sScene;
static ProfDrawMix sSecondMix, sWindowMix;
static ProfSceneCounts sSecondScene, sWindowScene;
static ProfObjMix sObjLive, sSecondObj, sWindowObj;

static const char *const sKindNames[PORT_DRAW_KINDS] = {
    "menus/other", "track", "racers", "objects", "sky", "see-through", "effects", "shadows", "HUD",
};

/* objects.h BHV_*, in order. */
static const char *const sObjectNames[PROF_OBJ_PARTICLES] = {
    "none", "racer", "scenery", "fish", "animator", "weapon", "smoke", "exit", "audio", "audio line",
    "camera control", "setup point", "dino whale", "checkpoint", "door", "fog changer", "ainode", "weapon balloon",
    "weapon 2", "audio line 2", "unk 14", "unk 15", "bomb explosion", "balloon pop", "unk 18", "unk 19",
    "sky control", "audio reverb", "torch mist", "texture scroll", "modechange", "stopwatch man", "banana",
    "light rgba", "unk 22", "unk 23", "buoy pirate ship", "weather", "bridge whale ramp", "ramp switch",
    "sea monster", "bonus", "unk 2a", "lens flare", "lens flare switch", "collect egg", "egg creator",
    "character flag", "unk 30", "animation", "animated object", "camera animation", "info point", "car animation",
    "character select", "trigger", "vehicle animation", "zipper water", "timetrial ghost", "wave generator",
    "wave power", "butterfly", "park warden", "unk 3f", "world key", "banana spawner", "treasure sucker", "log",
    "lava spurt", "pos arrow", "hit tester", "midi fade", "hit tester 2", "effect box", "trophy cabinet", "bubbler",
    "fly coin", "golden balloon", "laser bolt", "laser gun", "park warden 2", "animated object 2", "zipper ground",
    "override pos", "wizpig ship", "animated object 3", "animated object 4", "taj telepoint", "silver coin", "boost",
    "warden smoke", "unk 5b", "unk 5c", "zipper air", "unk 5e", "dynamic light object 2", "snowball", "snowball 2",
    "teleport", "rocket signpost", "rocket signpost 2", "snowball 3", "snowball 4", "hit tester 3", "hit tester 4",
    "range trigger", "unk 6a", "boss hazard trigger", "fireball octoweapon", "frog", "silver coin 2", "tt door",
    "midi fade point", "door opener", "unk 72", "pig rocketeer", "fireball octoweapon 2", "level name",
    "midi channel set", "wizpig ghosts", "unk 78", "unk 79", "unk 7a", "unk 7b", "unk 7c", "unk 7d", "unk 7e",
    "unk 7f",
};

const char *prof_kind_name(int kind) {
    return kind >= 0 && kind < PORT_DRAW_KINDS ? sKindNames[kind] : "?";
}

const char *prof_object_name(int bucket) {
    return bucket == PROF_OBJ_PARTICLES ? "particles" : bucket >= 0 && bucket < PROF_OBJ_PARTICLES ? sObjectNames[bucket] : "?";
}

int port_skip_game_kind(int kind) {
    static int epoch = -1;
    static u32 mask;
    if (epoch != gPlatSwitchEpoch) {
        epoch = gPlatSwitchEpoch;
        mask = (u32) plat_switch("DKR_SKIP_GAME_KINDS", 0);
    }
    return (mask >> kind) & 1;
}

int port_native_mesh_for(int isRacer) {
    static int epoch = -1;
    static u32 mask;
    if (epoch != gPlatSwitchEpoch) {
        epoch = gPlatSwitchEpoch;
        mask = (u32) plat_switch("DKR_NATIVE_MESH", 0);
    }
    return (mask >> (isRacer ? 0 : 1)) & 1;
}

unsigned int gPortLevelLoads;

/* DKR_SHADOWS_FIRST (tracks.c render_scene's objects): 1 on, 0 off; default on for the Old 3DS, whose renderer pays
 * per draw. */
/* P54 step 0: DKR_PROF_CORES (default 1) shows the time by core: the graph and hitch causes give the renderer's walk on
 * the game's core (Old 3DS) as the renderer, the limit names the busiest core, and the draw mix takes the walk out of
 * the kind being built. 0 = the view before (the walk counted with the game's scene). */
int port_prof_cores(void) {
    static int epoch = -1, on;
    if (epoch != gPlatSwitchEpoch) {
        epoch = gPlatSwitchEpoch;
        on = plat_switch("DKR_PROF_CORES", 1) != 0;
    }
    return on;
}

/* DKR_PROF_CORE_PAGE (owner 2026-12-02: game core "over 100%" with the renderer "60-80% idle" in an uncapped
 * run; default 1 on an Old 3DS, 0 elsewhere): the PROFILER page's per cents are of the real frame time (the window's
 * mean frame period), not of the cap's budget (16.7 ms uncapped); with the two-core renderer its "render" line (the
 * walk, which runs on core 0 and is already the game line's "+ renderer on this core") becomes core 1's: the backend
 * and the sound callback there; and its idle line gives core 0's meter and core 1's idle worked out from core 1's busy
 * time (core 1 has no meter). 0 = the page before. Display only. */
static int port_prof_core_page(void) {
    static int epoch = -1, on;
    if (epoch != gPlatSwitchEpoch) {
        epoch = gPlatSwitchEpoch;
        on = plat_switch("DKR_PROF_CORE_PAGE", plat_old_3ds() ? 1 : 0) != 0;
    }
    return on;
}

int port_shadows_first(void) {
    static int epoch = -1, on;
    if (epoch != gPlatSwitchEpoch) {
        epoch = gPlatSwitchEpoch;
        on = plat_switch("DKR_SHADOWS_FIRST", plat_old_3ds() ? 1 : 0) != 0;
    }
    return on;
}

int port_native_track(void) {
    static int epoch = -1, on;
    if (epoch != gPlatSwitchEpoch) {
        epoch = gPlatSwitchEpoch;
        on = plat_switch("DKR_NATIVE_TRACK", plat_old_3ds()) != 0; // Old 3DS default: run 54, see gfx_rdp.c
    }
    return on;
}

void port_draw_kind_game(int kind, int object) {
    unsigned long long now;
    if (object >= 0 && object < PROF_OBJ_BUCKETS) {
        sObjLive.objs[object].drawn++;
        sScene.objectsDrawn++;
    }
    if (sKindStartNs == 0) {
        return; // Not a timed frame
    }
    now = plat_time_ns();
    {
        unsigned long long spent = now - sKindStartNs;
        if (sKindCores) {
            unsigned long long other = shared_core_now(now), walk = other > sKindOtherNs ? other - sKindOtherNs : 0;
            walk = walk < spent ? walk : spent; // (64-bit reads of another core's counters may tear)
            sKindOtherNs = other;
            sKindWalkNs += walk;
            spent -= walk;
        }
        sKindBuildNs[sKindNow] += spent;
        if (sObjNow < PROF_OBJ_BUCKETS) {
            sObjLive.objs[sObjNow].buildNs += spent;
        }
    }
    sKindStartNs = now;
    sKindNow = kind & (PROF_KINDS - 1);
    sObjNow = object >= 0 && object < PROF_OBJ_BUCKETS ? object : PROF_OBJ_NONE;
}

unsigned long long prof_object_logic_begin(void) {
    return sGameTimed ? plat_time_ns() : 0;
}

void prof_object_logic_end(int bucket, unsigned long long start) {
    ProfObjStats *o = &sObjLive.objs[bucket < PROF_OBJ_BUCKETS ? bucket : 0];
    o->updates++;
    if (start != 0) {
        o->logicNs += plat_time_ns() - start;
    }
}

void prof_kind_build_take(ProfDrawMix *out) {
    s32 k;
    for (k = 0; k < PROF_KINDS; k++) {
        out->kinds[k].buildNs += sKindBuildNs[k];
        sKindBuildNs[k] = 0;
    }
    out->gameTimedFrames += sGameTimedFrames;
    sGameTimedFrames = 0;
    out->walkNs += sKindWalkNs;
    sKindWalkNs = 0;
}

void prof_scene_frame(int segments, int segmentsAllowed, int segmentsDrawn, int objects) {
    sScene.frames++;
    sScene.segments += segments;
    sScene.segmentsAllowed += segmentsAllowed;
    sScene.segmentsDrawn += segmentsDrawn;
    sScene.objects += objects;
}

void prof_scene_take(ProfSceneCounts *out) {
    *out = sScene;
    bzero(&sScene, sizeof(sScene));
}

static void add_objects(ProfObjMix *to, const ProfObjMix *from) {
    s32 k;
    for (k = 0; k < PROF_OBJ_BUCKETS; k++) {
        ProfObjStats *t = &to->objs[k];
        const ProfObjStats *f = &from->objs[k];
        t->updates += f->updates;
        t->drawn += f->drawn;
        t->tris += f->tris;
        t->logicNs += f->logicNs;
        t->buildNs += f->buildNs;
        t->renderNs += f->renderNs;
    }
    to->frames += from->frames;
    to->timedFrames += from->timedFrames;
    to->renderTimedFrames += from->renderTimedFrames;
}

static void add_mix(ProfDrawMix *to, const ProfDrawMix *from) {
    s32 k;
    for (k = 0; k < PROF_KINDS; k++) {
        ProfKindStats *t = &to->kinds[k];
        const ProfKindStats *f = &from->kinds[k];
        t->draws += f->draws;
        t->tris += f->tris;
        t->verts += f->verts;
        t->renderNs += f->renderNs;
        t->soundNs += f->soundNs;
        t->buildNs += f->buildNs;
        t->audited += f->audited;
        t->offscreen += f->offscreen;
        t->backface += f->backface;
        t->tiny += f->tiny;
        t->areaPx += f->areaPx;
    }
    to->frames += from->frames;
    to->timedFrames += from->timedFrames;
    to->auditedFrames += from->auditedFrames;
    to->gameTimedFrames += from->gameTimedFrames;
    to->walkNs += from->walkNs;
}

static void add_scene(ProfSceneCounts *to, const ProfSceneCounts *from) {
    to->frames += from->frames;
    to->segments += from->segments;
    to->segmentsAllowed += from->segmentsAllowed;
    to->segmentsDrawn += from->segmentsDrawn;
    to->objects += from->objects;
    to->objectsDrawn += from->objectsDrawn;
}

/* Once a second (show_overlay): the renderer's and the game's draw mix into the last second's and the window's. */
static void take_draw_mix(void) {
    bzero(&sSecondMix, sizeof(sSecondMix));
    gfx_draw_mix_take(&sSecondMix);
    prof_kind_build_take(&sSecondMix);
    prof_scene_take(&sSecondScene);
    add_mix(&sWindowMix, &sSecondMix);
    add_scene(&sWindowScene, &sSecondScene);
    sSecondObj = sObjLive;
    bzero(&sObjLive, sizeof(sObjLive));
    sSecondObj.frames = sSecondMix.frames;
    sSecondObj.timedFrames = sSecondMix.gameTimedFrames;
    sSecondObj.renderTimedFrames = sSecondMix.timedFrames;
    gfx_object_mix_take(&sSecondObj);
    add_objects(&sWindowObj, &sSecondObj);
}

const ProfObjMix *prof_object_mix_last_second(void) {
    return &sSecondObj;
}

const ProfObjMix *prof_object_mix_window(void) {
    return &sWindowObj;
}

void prof_draw_mix_last_second(ProfDrawMix *mix, ProfSceneCounts *scene) {
    *mix = sSecondMix;
    *scene = sSecondScene;
}

void prof_draw_mix_window(ProfDrawMix *mix, ProfSceneCounts *scene, int restart) {
    if (mix != NULL) {
        *mix = sWindowMix;
        *scene = sWindowScene;
    }
    if (restart) {
        bzero(&sWindowMix, sizeof(sWindowMix));
        bzero(&sWindowScene, sizeof(sWindowScene));
        bzero(&sWindowObj, sizeof(sWindowObj));
    }
}

/* Per kind a frame: triangles/draws, renderer/game thread ms, of the audited triangles the share wasted (off screen /
 * facing away / tiny) and the overdraw (screen area drawn over the screen's: x1.00 covers it once); then the scene
 * counts. Short, to fit a log line. */
void prof_format_draw_mix(const ProfDrawMix *m, const ProfSceneCounts *scene, char *out, int size) {
    double frames = m->frames ? (double) m->frames : 1.0, timed = m->timedFrames ? (double) m->timedFrames : 1.0;
    double gameTimed = m->gameTimedFrames ? (double) m->gameTimedFrames : 1.0;
    double audited = m->auditedFrames ? (double) m->auditedFrames : 1.0;
    s32 k, at = 0;
    out[0] = '\0';
    for (k = 0; k < PORT_DRAW_KINDS && at < size; k++) {
        const ProfKindStats *s = &m->kinds[k];
        double a = s->audited ? (double) s->audited : 1.0;
        if (s->draws == 0) {
            continue;
        }
        at += plat_snprintf(out + at, size - at, "%s%s %.0f/%.0f %.2f/%.2f %.0f/%.0f/%.0f%% x%.2f", at ? "; " : "",
                            sKindNames[k], s->tris / frames, s->draws / frames, s->renderNs / 1e6 / timed,
                            s->buildNs / 1e6 / gameTimed, s->offscreen * 100.0 / a, s->backface * 100.0 / a,
                            s->tiny * 100.0 / a, s->areaPx / audited / (400.0 * 240.0));
    }
    if (scene->frames > 0 && at < size) {
        at += plat_snprintf(out + at, size - at,
                            "; segments %.1f of %.1f (visibility table %.1f), objects %.1f of %.1f",
                            (double) scene->segmentsDrawn / scene->frames, (double) scene->segments / scene->frames,
                            (double) scene->segmentsAllowed / scene->frames,
                            (double) scene->objectsDrawn / scene->frames, (double) scene->objects / scene->frames);
    }
    {
        /* P72 B: the sound callbacks taken out of the kinds' rdp above (DKR_RDP_NO_SOUND) */
        unsigned long long sound = 0;
        for (k = 0; k < PORT_DRAW_KINDS; k++) {
            sound += m->kinds[k].soundNs;
        }
        if (sound != 0 && at < size) {
            at += plat_snprintf(out + at, size - at, "; sound inside the walk %.2f", sound / 1e6 / timed);
        }
    }
    if (m->walkNs != 0 && at < size) {
        /* P54: taken out of the kinds' build times above (DKR_PROF_CORES) */
        plat_snprintf(out + at, size - at, "; renderer walk on this core %.2f", m->walkNs / 1e6 / gameTimed);
    }
}

/* The costliest object kinds, a frame each: updated/drawn/triangles, logic/build/renderer ms. Short, for a log line. */
void prof_format_object_mix(const ProfObjMix *m, int top, char *out, int size) {
    double frames = m->frames ? (double) m->frames : 1.0, timed = m->timedFrames ? (double) m->timedFrames : 1.0;
    double renderTimed = m->renderTimedFrames ? (double) m->renderTimedFrames : 1.0;
    double cost[PROF_OBJ_BUCKETS];
    u8 picked[PROF_OBJ_BUCKETS];
    s32 k, n, at = 0;
    out[0] = '\0';
    for (k = 0; k < PROF_OBJ_BUCKETS; k++) {
        const ProfObjStats *o = &m->objs[k];
        cost[k] = o->logicNs / timed + o->buildNs / timed + o->renderNs / renderTimed;
        cost[k] += o->tris * 1e-3 / frames; // Orders the untimed by triangles
        picked[k] = o->updates == 0 && o->drawn == 0 && o->tris == 0;
    }
    for (n = 0; n < top && at < size; n++) {
        s32 best = -1;
        for (k = 0; k < PROF_OBJ_BUCKETS; k++) {
            if (!picked[k] && (best < 0 || cost[k] > cost[best])) {
                best = k;
            }
        }
        if (best < 0) {
            break;
        }
        picked[best] = TRUE;
        {
            const ProfObjStats *o = &m->objs[best];
            at += plat_snprintf(out + at, size - at, "%s%s %.0f/%.0f/%.0f %.2f/%.2f/%.2f", at ? "; " : "",
                                prof_object_name(best), o->updates / frames, o->drawn / frames, o->tris / frames,
                                o->logicNs / 1e6 / timed, o->buildNs / 1e6 / timed, o->renderNs / 1e6 / renderTimed);
        }
    }
}

/*
 * The live monitor on the bottom screen while the readout is on: the frame graph (the flight recorder's last frames,
 * each coloured by what took its time) over one of the pages, refreshed once a second. A tap on the graph freezes it
 * (and the page) to read; a tap under it shows the next page.
 */
enum { MON_SUMMARY, MON_TIME, MON_KINDS, MON_OBJECTS, MON_WASTE, MON_PAGES };
/* Lines on a page, its title included: what the bottom screen's grid shows with readable line spacing */
#define MON_LINES 9
static volatile s32 sMonPage, sMonFrozen, sMonDirty;
static char sSummaryText[640];
static const char *const sMonPageNames[MON_PAGES] = { "PROFILER", "FRAME TIME", "DRAW KINDS", "OBJECTS",
                                                                   "WASTE" };

/* A name in n columns: whole words only (cut at the last space that fits), so no name shows half a word. */
static const char *mon_name(const char *name, int n) {
    static char out[24];
    int len = 0, cut;
    while (name[len] != '\0') {
        len++;
    }
    if (len <= n) {
        return name;
    }
    for (cut = n; cut > 0 && name[cut] != ' '; cut--) {
    }
    if (cut == 0) {
        cut = n;
    }
    plat_snprintf(out, sizeof(out), "%.*s", cut, name);
    return out;
}

/* The draw kinds a page has rows for: those drawn this second, the most triangles first when there are too many. */
static s32 mon_kinds_shown(const ProfDrawMix *m, u8 *shown, s32 rows) {
    s32 k, n = 0;
    for (k = 0; k < PORT_DRAW_KINDS; k++) {
        shown[k] = m->kinds[k].draws != 0;
        n += shown[k];
    }
    while (n > rows) {
        s32 worst = -1;
        for (k = 0; k < PORT_DRAW_KINDS; k++) {
            if (shown[k] && (worst < 0 || m->kinds[k].tris < m->kinds[worst].tris)) {
                worst = k;
            }
        }
        shown[worst] = 0;
        n--;
    }
    return n;
}

/*
 * DKR_PROF_TERM (default on, owner 2026-11-15): the bottom screen sets the readout in a small terminal font
 * (bottom_grid.inc gterm_lines), 47 columns by 14 lines, so the five pages fold into three: the whole summary with the
 * graph's key, every draw kind with its wasted triangles, and 12 objects.
 */
enum { TERM_SUMMARY, TERM_KINDS, TERM_OBJECTS, TERM_PAGES, TERM_VERDICT = TERM_PAGES };
#define TERM_LINES 14
#define TERM_COLS 47
/* The tables' rows (shared with prof_term_check, which formats their widest numbers) */
#define TERM_KIND_HEAD "%-9s %4s %3s %5s %4s %3s %3s %3s %4s\n"
// P72 B: the last column is rdp us per triangle (the overdraw it replaced is in the log line and the CSV)
#define TERM_KIND_ROW "%-9s %4.0f %3.0f %5.2f %4.1f %3.0f %3.0f %3.0f %4.1f\n"
#define TERM_SCENE_ROW "segments %.0f/%.0f (table %.0f) objects %.0f/%.0f\n"
#define TERM_OBJ_HEAD "%-12s %3s %3s %5s %6s %6s %6s\n"
#define TERM_OBJ_ROW "%-12.12s %3.0f %3.0f %5.0f %6.2f %6.2f %6.2f\n"
/* A line that may give way when a page has too many (the graph's key: the bars' colours are in the README) */
#define TERM_DROPPABLE '\x01'
/* A line that gives way before the droppable ones (P54: the summary's spare time, before the graph's key) */
#define TERM_DROPPABLE_FIRST '\x02'

/* The PROFILER page's numbers, kept each second, so that the page and prof_term_check format them the same way. */
typedef struct {
    double fps, budget, steady, game, logic, scene, sound, shared, render, tex, gpu, waitGame, waitRender;
    int cap, onTime, late, later, idleGame, idleRender;
    unsigned worst, hitches, tris, draws, loads;
    const char *limit;
    /* P54 DKR_PROF_CORES: each core's ms a frame, for the spare time line (cores 0: no line) */
    double coreGame, coreRender;
    int cores;
    /* P56: the CPU counters' fetch stall per core (%, -1 not measured), the sound callback (ms a game frame, -1 none
     * timed) and the clock reads a game frame */
    int stallGame, stallRender;
    double soundCb;
    unsigned clockReads;
    /* DKR_PROF_CORE_PAGE (0: the page before): the window's mean frame period (ms, the per cents' base), and with the
     * two-core renderer core 1's busy ms a frame and its parts (core1 -1: no core 1 line) and its idle per cent */
    int corePage, idleCore1;
    double period, core1, core1Backend, core1Sound;
} TermNumbers;
static TermNumbers sTermNumbers;

/*
 * The PROFILER page in 47 columns (owner 2026-11-16: lines were cut off, and on an Old 3DS the renderer-on-this-core
 * line pushed the bench's track off the page): render shares the GPU's line, waiting and idle share one, so 11 lines
 * (10 on a New 3DS) leave three for a test run's status even with the graph's key.
 */
/* A part of a frame's time: one decimal, or whole ms from 10 ms when its line would not fit 47 columns. */
static const char *term_ms(char *out, double ms, s32 whole) {
    plat_snprintf(out, 8, whole && (ms >= 9.95 || ms <= -9.95) ? "%.0f" : "%.1f", ms);
    return out;
}

/* The budget left a frame (may be negative), kept within what the spare line's columns hold. */
static double term_spare(double budget, double ms) {
    double spare = budget - ms;
    return spare > 99.9 ? 99.9 : spare < -99.9 ? -99.9 : spare;
}

static int term_summary_text(char *out, int size, const TermNumbers *n) {
    char logic[8], scene[8], sound[8], tex[8], game[64], render[64], spare[64], wait[64], a[8], b[8], c[8];
    s32 whole;
    int at;
    /* DKR_PROF_CORE_PAGE: the per cents of the real frame (an uncapped run's 16.7 ms budget made a 20 ms game core read
     * 120%), and on an Old 3DS with the two-core renderer core 1's line in place of the walk's (on core 0) */
    double base = n->corePage && n->period > 0.05 ? n->period : n->budget;
    s32 core1 = n->corePage && n->core1 >= 0.0;
    /* the game's and the renderer's lines: with decimals if they fit, else the parts of 10 ms or more whole */
    for (whole = 0; whole < 2; whole++) {
        plat_snprintf(game, sizeof(game), "game  %5.1f%4d%% logic %s scene %s sound %s", n->game,
                      (int) (n->game * 100.0 / base + 0.5), term_ms(logic, n->logic, whole),
                      term_ms(scene, n->scene, whole), term_ms(sound, n->sound, whole));
        if (strlen(game) <= TERM_COLS) {
            break;
        }
    }
    for (whole = 0; whole < 2; whole++) {
        if (core1) {
            plat_snprintf(render, sizeof(render), "core 1%5.1f%4d%% backend %s sound %s", n->core1,
                          (int) (n->core1 * 100.0 / base + 0.5), term_ms(tex, n->core1Backend, whole),
                          term_ms(a, n->core1Sound, whole));
        } else {
            plat_snprintf(render, sizeof(render), "render%5.1f%4d%% textures %s, %u loads", n->render,
                          (int) (n->render * 100.0 / base + 0.5), term_ms(tex, n->tex, whole), n->loads);
        }
        if (strlen(render) <= TERM_COLS) {
            break;
        }
    }
    for (whole = 0; whole < 2; whole++) {
        if (core1) {
            /* core 0's idle meter, and core 1's worked out from its busy time (it has no meter) */
            plat_snprintf(wait, sizeof(wait), "wait: game %s GPU %s, idle core 0/1 %d%%/%d%%",
                          term_ms(a, n->waitGame, whole), term_ms(b, n->waitRender, whole), n->idleGame,
                          n->idleCore1);
        } else {
            plat_snprintf(wait, sizeof(wait), "waiting: game %.1f render %.1f, idle %d%% %d%%", n->waitGame,
                          n->waitRender, n->idleGame, n->idleRender);
        }
        if (strlen(wait) <= TERM_COLS) {
            break;
        }
    }
    if (n->corePage) {
        at = plat_snprintf(out, size,
                           "%.1f/%d fps held back by %s\n"
                           "on time %d%%, 1 vsync late %d%%, 2+ late %d%%\n"
                           "worst %u ms, steady %.1f ms, hitches %u\n"
                           "time a frame %.1f ms (%d fps budget %.1f):\n"
                           "%s\n",
                           n->fps, n->cap, n->limit, n->onTime, n->late, n->later, n->worst, n->steady, n->hitches,
                           base, n->cap, n->budget, game);
    } else {
        at = plat_snprintf(out, size,
                           "%.1f/%d fps held back by %s\n"
                           "on time %d%%, 1 vsync late %d%%, 2+ late %d%%\n"
                           "worst %u ms, steady %.1f ms, hitches %u\n"
                           "time a frame, budget %.1f ms:\n"
                           "%s\n",
                           n->fps, n->cap, n->limit, n->onTime, n->late, n->later, n->worst, n->steady, n->hitches,
                           n->budget, game);
    }
    if (n->shared > 0.05) {
        if (core1) { /* (the walk's texture loads, which the render line gave) */
            at += plat_snprintf(out + at, size - at, "      + renderer on this core %.1f, %u loads\n", n->shared,
                                n->loads);
        } else {
            at += plat_snprintf(out + at, size - at, "      + renderer on this core %.1f\n", n->shared);
        }
    }
    at += plat_snprintf(out + at, size - at,
                        "%s\n"
                        "GPU   %5.1f%4d%% for %u tris in %u draws\n"
                        "%s\n",
                        render, n->gpu, (int) (n->gpu * 100.0 / base + 0.5), n->tris, n->draws, wait);
    if (n->cores) {
        /* P54: what each core has left of the budget (the busiest core is the limit); the first line to give way */
        for (whole = 0; whole < 2; whole++) {
            plat_snprintf(spare, sizeof(spare), core1 ? "spare ms: game core %s core 1 %s GPU %s"
                                                      : "spare ms: game core %s renderer %s GPU %s",
                          term_ms(a, term_spare(n->budget, n->coreGame), whole),
                          term_ms(b, term_spare(n->budget, n->coreRender), whole),
                          term_ms(c, term_spare(n->budget, n->gpu), whole));
            if (strlen(spare) <= TERM_COLS) {
                break;
            }
        }
        at += plat_snprintf(out + at, size - at, "%c%s\n", TERM_DROPPABLE_FIRST, spare);
    }
    {
        /* P56: the CPU counters (DKR_PMU), the sound callback and the clock reads; gives way with the spare line */
        char stall[24], cb[8];
        stall[0] = '\0';
        if (n->stallGame >= 0) {
            plat_snprintf(stall, sizeof(stall), n->stallRender >= 0 ? "stall %d%%/%d%%, " : "stall %d%%, ",
                          n->stallGame, n->stallRender);
        }
        if (n->soundCb >= 0.0) {
            term_ms(cb, n->soundCb, 0);
        } else {
            plat_snprintf(cb, sizeof(cb), "-");
        }
        at += plat_snprintf(out + at, size - at, "%c%ssound cb %s, clocks %u\n", TERM_DROPPABLE_FIRST, stall, cb,
                            n->clockReads > 99999 ? 99999 : n->clockReads);
    }
    return at;
}

/*
 * DKR_PROF_VERDICT (default 1; owner 2026-12-02, proposals/3ds-profiler-display-rework.md): a first page that answers
 * how fast against the target, what holds it back and by how much, and what to cut first; today's PROFILER page follows
 * as CORES, then DRAW KINDS and OBJECTS. 0: today's three pages. Display only.
 */
static int port_prof_verdict(void) {
    static int epoch = -1, on;
    if (epoch != gPlatSwitchEpoch) {
        epoch = gPlatSwitchEpoch;
        on = plat_switch("DKR_PROF_VERDICT", 1) != 0;
    }
    return on;
}

/* DKR_PROF_SORT_LIMIT (default 1): DRAW KINDS and OBJECTS sorted by the limit's column, its head in the accent colour,
 * and a footnote row that says so. 0: today's order. */
static int port_prof_sort_limit(void) {
    static int epoch = -1, on;
    if (epoch != gPlatSwitchEpoch) {
        epoch = gPlatSwitchEpoch;
        on = plat_switch("DKR_PROF_SORT_LIMIT", 1) != 0;
    }
    return on;
}

/* The draw kinds' short names (DRAW KINDS, and page 1's core 1 / core 2 parts) */
static const char *const sShort[PORT_DRAW_KINDS] = { "menus", "track", "racers", "objects", "sky",
                                                      "see-thru", "effects", "shadows", "HUD" };

/* Page 1's bars, in order: the game core, the renderer's core (core 1 on an Old 3DS, core 2 on a New 3DS), the GPU */
enum { VP_GAME, VP_CORE, VP_GPU, VP_PARTS };
#define VERDICT_ITEMS 12
typedef struct {
    const char *name;
    double ms;
} VerdictItem;
typedef struct {
    double fps, budget;
    int target, onTime, worst, frames;
    int slowestPct[VP_PARTS];
    double busy[VP_PARTS];          /* ms a frame; busy[VP_CORE] < 0: no such core (an Old 3DS without the split) */
    const char *partName[VP_PARTS]; /* "game core", "core 1" / "core 2", "GPU" */
    VerdictItem items[VP_PARTS][VERDICT_ITEMS]; /* each part's parts, any order (verdict_rows picks the 3 biggest) */
    int itemCount[VP_PARTS];
    unsigned hitches, loads, checksWrong;
    const char *firstWrong;
    int usual;                      /* a switch bench row with the usual race's numbers for this track */
    double usualDelta[VP_PARTS];    /* this race so far minus the usual race (ms, negative = faster) */
} VerdictNumbers;
static VerdictNumbers sVerdict;
/* Rule K6 for the host's verdict test: pick the limit by the smallest busy time (must then be reported) */
static s32 sVerdictBroken;
/* Rule K6 for prof_term_check (DKR_PROF_TERM_CHECK=2): page 1's verdict one column too long (must then fail) */
static s32 sTermBreak;

/* Page 1's rows, each with its line type (bottom_screen.h BS_LINE_*, or term_fit's droppable marks, or 0) */
enum { VR_VERDICT, VR_SLOWEST, VR_KEY, VR_BAR, VR_BAR_LAST = VR_BAR + VP_PARTS - 1, VR_CUT, VR_CUT2, VR_TOP,
       VR_TOP_LAST = VR_TOP + VP_PARTS - 1, VR_USUAL, VR_CHECKS, VR_ROWS };
typedef struct {
    char row[VR_ROWS][64];
    char type[VR_ROWS];
    int limit, next; /* the parts in busy order: L the limit (or the busiest), N the next */
} VerdictRows;

/* A part's name in the cut, top and vs usual rows ("game core" is "game" there) */
static const char *verdict_short(const VerdictNumbers *v, int part) {
    return part == VP_GAME ? "game" : v->partName[part];
}

static int verdict_has(const VerdictNumbers *v, int part) {
    return v->busy[part] >= 0.0;
}

/* The parts that exist, busiest first (ties to the lower index); returns how many. */
static int verdict_order(const VerdictNumbers *v, int *order) {
    int n = 0, i, j;
    for (i = 0; i < VP_PARTS; i++) {
        if (verdict_has(v, i)) {
            order[n++] = i;
        }
    }
    for (i = 1; i < n; i++) {
        for (j = i; j > 0; j--) {
            double a = v->busy[order[j - 1]], b = v->busy[order[j]];
            if (sVerdictBroken ? b < a : b > a) {
                int t = order[j];
                order[j] = order[j - 1];
                order[j - 1] = t;
            }
        }
    }
    return n;
}

/* A row from fixed pieces, kept within the terminal's 47 columns: the pieces after the first are added while they fit. */
static void verdict_add(char *row, const char *piece) {
    size_t at = strlen(row);
    if (at + strlen(piece) <= TERM_COLS) {
        plat_snprintf(row + at, 64 - at, "%s", piece);
    }
}

/* A part's "top" row: its three biggest parts (0.05 ms or more), biggest first, values from column 12; "" if none. */
static void verdict_top(const VerdictNumbers *v, int part, char *row) {
    char label[16], piece[40];
    int used[VERDICT_ITEMS] = { 0 }, k, shown = 0;
    row[0] = '\0';
    for (shown = 0; shown < 3; shown++) {
        int best = -1;
        for (k = 0; k < v->itemCount[part]; k++) {
            if (!used[k] && v->items[part][k].ms >= 0.05 &&
                (best < 0 || v->items[part][k].ms > v->items[part][best].ms)) {
                best = k;
            }
        }
        if (best < 0) {
            break;
        }
        used[best] = 1;
        if (shown == 0) {
            plat_snprintf(label, sizeof(label), "%s top:", verdict_short(v, part));
            plat_snprintf(row, 64, "%-11s %s %.1f", label, v->items[part][best].name, v->items[part][best].ms);
        } else {
            plat_snprintf(piece, sizeof(piece), ", %s %.1f", v->items[part][best].name, v->items[part][best].ms);
            verdict_add(row, piece);
        }
    }
}

/* A signed difference: "-1.2", "+0.3", and "0.0" (not "+0.0") when it rounds to nothing; within the row's columns. */
static const char *verdict_signed(char *out, double ms) {
    ms = ms > 99.9 ? 99.9 : ms < -99.9 ? -99.9 : ms;
    plat_snprintf(out, 8, ms > -0.05 && ms < 0.05 ? "0.0" : "%+.1f", ms);
    return out;
}

/* Page 1's rows (verdict_text joins them; the host's test reads them one by one). The rules, in order:
 * a check went wrong; under 10 frames timed in the second (a load; not 30: an Old 3DS at 29 fps times 29 a second);
 * a part over the budget; no part over but under 98% of the
 * target (spikes); else the target held. */
static void verdict_rows(const VerdictNumbers *v, VerdictRows *r) {
    int order[VP_PARTS], n = verdict_order(v, order), L = order[0], N = n > 1 ? order[1] : -1, i, over = 0;
    double budget = v->budget > 0.05 ? v->budget : 1000.0 / 60.0;
    char piece[48], a[8];
    const char *lname = v->partName[L];
    bzero(r, sizeof(*r));
    r->limit = L;
    r->next = N;
    for (i = 0; i < n; i++) {
        over += v->busy[order[i]] > budget;
    }
    /* row 2, the verdict ("<fps> of <T> fps" when within 10% of the target, "<fps> fps, aim <T>" further off) */
    r->type[VR_VERDICT] = BS_LINE_ACCENT;
    if (v->checksWrong > 0) {
        plat_snprintf(r->row[VR_VERDICT], 64, "CHECK FAILED: %.33s", v->firstWrong != NULL ? v->firstWrong : "?");
        plat_snprintf(r->row[VR_CUT], 64, "numbers not trusted until it is fixed");
    } else if (v->frames < 10) {
        plat_snprintf(r->row[VR_VERDICT], 64, "measuring...");
        return;
    } else if (over > 0) {
        plat_snprintf(r->row[VR_VERDICT], 64, v->fps >= 0.9 * v->target ? "%.1f of %d fps: held back by %s%s"
                                                                          : "%.1f fps, aim %d: held back by %s%s",
                      v->fps, v->target, L == VP_GPU ? "the " : "", lname);
        plat_snprintf(r->row[VR_CUT], 64, "to reach %d: cut %s %.1f ms", v->target, verdict_short(v, L),
                      v->busy[L] - budget);
        for (i = 1; i < n && v->busy[order[i]] > budget; i++) {
            plat_snprintf(piece, sizeof(piece), ", %s %.1f ms", verdict_short(v, order[i]), v->busy[order[i]] - budget);
            verdict_add(r->row[VR_CUT], piece);
        }
    } else {
        if (v->fps < 0.98 * v->target) {
            int late = 100 - v->onTime;
            plat_snprintf(r->row[VR_VERDICT], 64, "%.1f of %d fps: late frames are spikes", v->fps, v->target);
            plat_snprintf(r->row[VR_CUT2], 64, v->loads ? "late %d%%, worst %d ms: %u texture loads"
                                                        : "late %d%%, worst %d ms, hitches %u",
                          late < 0 ? 0 : late, v->worst > 9999 ? 9999 : v->worst,
                          v->loads ? (v->loads > 9999 ? 9999 : v->loads) : (v->hitches > 9999 ? 9999 : v->hitches));
        } else {
            plat_snprintf(r->row[VR_VERDICT], 64, "%d fps held: %s has %.1f ms spare", v->target, lname,
                          budget - v->busy[L]);
        }
        plat_snprintf(r->row[VR_CUT], 64, "spare at %d: %s %.1f ms", v->target, verdict_short(v, L),
                      budget - v->busy[L]);
        if (N >= 0) {
            plat_snprintf(piece, sizeof(piece), ", %s %.1f ms", verdict_short(v, N), budget - v->busy[N]);
            verdict_add(r->row[VR_CUT], piece);
        }
    }
    if (sTermBreak) {
        size_t len = strlen(r->row[VR_VERDICT]); /* (rule K6: one column more, whatever the width) */
        plat_snprintf(r->row[VR_VERDICT] + len, 64 - len, "!");
    }
    /* row 3, which part was the slowest how often (in the spikes case: that no part is over on an average frame) */
    if (v->checksWrong == 0 && over == 0 && v->fps < 0.98 * v->target) {
        plat_snprintf(r->row[VR_SLOWEST], 64, "no part is over budget on an average frame");
    } else if (v->slowestPct[L] >= 60 || N < 0) {
        plat_snprintf(r->row[VR_SLOWEST], 64, "%s was the slowest on %d%% of frames", lname, v->slowestPct[L]);
    } else {
        plat_snprintf(r->row[VR_SLOWEST], 64, "slowest varies: %s %d%%, %s %d%%", verdict_short(v, L),
                      v->slowestPct[L], verdict_short(v, N), v->slowestPct[N]);
    }
    r->type[VR_KEY] = BS_LINE_KEY;
    plat_snprintf(r->row[VR_KEY], 64, "busy ms a frame; white line: %d fps budget", v->target);
    /* the bars, in page order (game core, the renderer's core, GPU); the limit (a part over budget, the longest) gold */
    for (i = 0; i < VP_PARTS; i++) {
        double busy = v->busy[i] > 999.9 ? 999.9 : v->busy[i];
        if (!verdict_has(v, i)) {
            continue;
        }
        r->type[VR_BAR + i] = BS_LINE_BAR;
        plat_snprintf(r->row[VR_BAR + i], 64, "%-11s%5.1f\t%.2f\t%.2f\t%d", v->partName[i], busy, busy, budget,
                      over > 0 && i == L);
    }
    /* the top parts: the limit's (never dropped), the next's, the third's (they give way, the third first) */
    for (i = 0; i < n; i++) {
        verdict_top(v, order[i], r->row[VR_TOP + i]);
        r->type[VR_TOP + i] = i == 0 ? 0 : TERM_DROPPABLE;
    }
    /* a switch bench row: against the usual race on this track, busiest first (never dropped: the bench's answer) */
    if (v->usual) {
        plat_snprintf(r->row[VR_USUAL], 64, "vs usual:   %s %s", verdict_short(v, L), verdict_signed(a, v->usualDelta[L]));
        for (i = 1; i < n; i++) {
            plat_snprintf(piece, sizeof(piece), ", %s %s", verdict_short(v, order[i]),
                          verdict_signed(a, v->usualDelta[order[i]]));
            verdict_add(r->row[VR_USUAL], piece);
        }
    }
    /* the checks, hitches and loads: the first row to give way (the vs usual row takes its place when rows run out) */
    r->type[VR_CHECKS] = TERM_DROPPABLE_FIRST;
    plat_snprintf(r->row[VR_CHECKS], 64, "checks %u wrong, hitches %u, loads %u", v->checksWrong > 9999 ? 9999 : v->checksWrong,
                  v->hitches > 9999 ? 9999 : v->hitches, v->loads > 9999 ? 9999 : v->loads);
}

/* Page 1's body (the title excluded): each row with its line type, rows left empty left out. */
static int verdict_text(char *out, int size, const VerdictNumbers *v) {
    static VerdictRows r;
    int i, at = 0;
    verdict_rows(v, &r);
    for (i = 0; i < VR_ROWS && at < size; i++) {
        if (r.row[i][0] == '\0') {
            continue;
        }
        if (r.type[i] != 0) {
            at += plat_snprintf(out + at, size - at, "%c%s\n", r.type[i], r.row[i]);
        } else {
            at += plat_snprintf(out + at, size - at, "%s\n", r.row[i]);
        }
    }
    return at;
}

/*
 * A page's text fitted to the terminal: each line wrapped at a space to 47 columns (its next rows indented by 2), a
 * test run's progress bar (its colour codes) left out but its per cent put after the line before, then if the rows
 * still outnumber the panel's 14, the droppable lines left out from the last, and only then the last row cut short
 * with "..". Returns how many lines were dropped, plus 100 if a row had to be cut.
 */
/* A fitted row's width in columns: a line type byte is not a column, a bar line is the whole row. */
static s32 term_row_width(const char *row) {
    if (*row == BS_LINE_BAR) {
        return TERM_COLS;
    }
    return (s32) strlen(row) - (*row == BS_LINE_ACCENT || *row == BS_LINE_KEY);
}

static int term_fit(const char *in, char *out, int size) {
    char rows[40][64];
    s8 owner[40], droppable[24];
    s32 nrows = 0, line = 0, at = 0, dropped = 0, cut = 0, i;
    const char *p = in;
    while (*p != '\0' && line < 24) {
        char buf[400];
        s32 len = 0, d = 0;
        char type = 0;
        const char *e = p;
        while (*e != '\0' && *e != '\n') {
            e++;
        }
        if (*p == TERM_DROPPABLE) {
            d = 1;
            p++;
        } else if (*p == TERM_DROPPABLE_FIRST) {
            d = 2;
            p++;
        }
        if (*p == BS_LINE_ACCENT || *p == BS_LINE_BAR || *p == BS_LINE_KEY) {
            type = *p++; /* (bottom_screen.h: kept as each of its rows' first byte) */
        }
        len = (s32) (e - p) < (s32) sizeof(buf) - 1 ? (s32) (e - p) : (s32) sizeof(buf) - 1;
        memcpy(buf, p, (size_t) len);
        buf[len] = '\0';
        p = *e == '\n' ? e + 1 : e;
        if (strchr(buf, '\x1b') != NULL) {
            /* the progress bar: its per cent (after the last colour code) joins the row before if it fits */
            const char *pct = buf, *q;
            for (q = buf; *q != '\0'; q++) {
                if (*q == 'm') {
                    pct = q + 1;
                }
            }
            while (*pct == ' ') {
                pct++;
            }
            if (nrows > 0 && *pct != '\0' && term_row_width(rows[nrows - 1]) + 2 + (s32) strlen(pct) <= TERM_COLS &&
                rows[nrows - 1][0] != BS_LINE_BAR) {
                s32 r = (s32) strlen(rows[nrows - 1]);
                plat_snprintf(rows[nrows - 1] + r, sizeof(rows[0]) - (size_t) r, "  %s", pct);
            }
            continue;
        }
        droppable[line] = (s8) d;
        if (type == BS_LINE_BAR) {
            /* a bar line is one whole row, never wrapped */
            if (nrows < 40) {
                plat_snprintf(rows[nrows], sizeof(rows[nrows]), "%c%s", type, buf);
                owner[nrows++] = (s8) line;
            }
            line++;
            continue;
        }
        {
            /* wrap: as many words as fit, then the rest on rows indented by 2 */
            const char *w = buf;
            s32 indent = 0;
            do {
                s32 room = TERM_COLS - indent, n = (s32) strlen(w), take = n;
                if (nrows >= 40) {
                    break;
                }
                if (n > room) {
                    for (take = room; take > 0 && w[take] != ' '; take--) {
                    }
                    if (take <= 0) {
                        take = room; /* one word longer than the row: cut it */
                    }
                }
                if (type != 0) {
                    plat_snprintf(rows[nrows], sizeof(rows[nrows]), "%c%*s%.*s", type, (int) indent, "", (int) take, w);
                } else {
                    plat_snprintf(rows[nrows], sizeof(rows[nrows]), "%*s%.*s", (int) indent, "", (int) take, w);
                }
                owner[nrows++] = (s8) line;
                w += take;
                while (*w == ' ') {
                    w++;
                }
                indent = 2;
            } while (*w != '\0');
        }
        line++;
    }
    for (i = line - 1; i >= 0 && nrows > TERM_LINES; i--) {
        if (droppable[i] == 2) {
            s32 r, k = 0;
            for (r = 0; r < nrows; r++) {
                if (owner[r] != i) {
                    if (k != r) {
                        memcpy(rows[k], rows[r], sizeof(rows[k]));
                        owner[k] = owner[r];
                    }
                    k++;
                }
            }
            nrows = k;
            dropped++;
        }
    }
    for (i = line - 1; i >= 0 && nrows > TERM_LINES; i--) {
        if (droppable[i] == 1) {
            s32 r, k = 0;
            for (r = 0; r < nrows; r++) {
                if (owner[r] != i) {
                    if (k != r) {
                        memcpy(rows[k], rows[r], sizeof(rows[k]));
                        owner[k] = owner[r];
                    }
                    k++;
                }
            }
            nrows = k;
            dropped++;
        }
    }
    if (nrows > TERM_LINES) {
        s32 n = (s32) strlen(rows[TERM_LINES - 1]), lead = rows[TERM_LINES - 1][0] == BS_LINE_ACCENT ||
                                                             rows[TERM_LINES - 1][0] == BS_LINE_KEY;
        if (rows[TERM_LINES - 1][0] == BS_LINE_BAR) {
            rows[TERM_LINES - 1][0] = ' '; /* (a bar cut short is no bar: its label only) */
            if (strchr(rows[TERM_LINES - 1], '\t') != NULL) {
                *strchr(rows[TERM_LINES - 1], '\t') = '\0';
            }
            n = (s32) strlen(rows[TERM_LINES - 1]);
        }
        if (n > TERM_COLS - 2 + lead) {
            n = TERM_COLS - 2 + lead;
        }
        rows[TERM_LINES - 1][n] = '.';
        rows[TERM_LINES - 1][n + 1] = '.';
        rows[TERM_LINES - 1][n + 2] = '\0';
        nrows = TERM_LINES;
        cut = 1;
    }
    out[0] = '\0';
    for (i = 0; i < nrows; i++) {
        at += plat_snprintf(out + at, size - at, "%s%s", rows[i], i + 1 < nrows ? "\n" : "");
    }
    return dropped + 100 * cut;
}

/*
 * The PC's check (host_main.c, DKR_PROF_TERM_CHECK=1, run by CI): each terminal page with its widest numbers and the
 * longest test run status (port_autorun_longest_status), with and without the Old 3DS's renderer-on-this-core line and
 * with its core 1 page (DKR_PROF_CORE_PAGE), must fit 47 columns by 14 lines with nothing cut and no line lost but the
 * spare line and the graph's key. Returns 0
 * when all fit.
 */
int term_check_verdict(char *report, int size, int *used);
/* term_break (rule K6, DKR_PROF_TERM_CHECK=2): page 1's verdict one column too long; the check must then fail. */
int prof_term_check(char *report, int size, int term_break) {
    static char text[2048], fitted[TERM_LINES * 64 + 1];
    s32 out = 0;
    char status[320];
    TermNumbers n;
    s32 failures = 0, layout, page, at, k;
    s32 which;
    for (which = 0; port_autorun_longest_status(which, 0, status, (int) sizeof(status)); which++) {
    for (layout = 0; layout < 3; layout++) {
        for (page = 0; page < TERM_PAGES; page++) {
            s32 result, rows = 1, width = 0, row = 0;
            const char *c;
            at = plat_snprintf(text, sizeof(text), "%s %d/%d FROZEN  tap: page\n",
                               page == TERM_SUMMARY ? "PROFILER" : page == TERM_KINDS ? "DRAW KINDS" : "OBJECTS",
                               (int) page + 1, TERM_PAGES);
            if (page == TERM_SUMMARY) {
                {
                    static const TermNumbers sZero;
                    n = sZero;
                }
                n.fps = 59.9;
                n.cap = 60;
                n.limit = "renderer core";
                n.cores = 1;
                n.coreGame = n.coreRender = 999.9; /* spare -99.9: the widest */
                n.stallGame = n.stallRender = 100;
                n.soundCb = 99.9;
                n.clockReads = 99999;
                n.onTime = n.late = n.later = n.idleGame = n.idleRender = 100;
                n.worst = 9999;
                n.steady = n.logic = n.scene = n.sound = n.tex = n.waitGame = n.waitRender = 99.9;
                n.budget = 33.3;
                n.game = n.render = n.gpu = 99.9;
                n.shared = layout == 0 ? 0.0 : 99.9;
                if (layout == 2) { /* DKR_PROF_CORE_PAGE with the two-core renderer: the core 1 and idle lines */
                    n.corePage = 1;
                    n.period = n.core1 = n.core1Backend = n.core1Sound = 99.9;
                    n.idleCore1 = 100;
                }
                n.hitches = 9999;
                n.tris = 99999;
                n.draws = 9999;
                n.loads = 9999;
                at += term_summary_text(text + at, (int) sizeof(text) - at, &n);
                plat_snprintf(text + at, sizeof(text) - at, "%cgraph: logic build render textures GPU retrace\n%s",
                              TERM_DROPPABLE, status);
            } else if (page == TERM_KINDS) {
                at += plat_snprintf(text + at, sizeof(text) - at, TERM_KIND_HEAD, "a frame:", "tris", "drw", "rdp",
                                    "bld", "off", "bck", "tny", "us/t");
                for (k = 0; k < PORT_DRAW_KINDS; k++) {
                    at += plat_snprintf(text + at, sizeof(text) - at, TERM_KIND_ROW, "see-thru", 9999.0, 999.0, 99.99,
                                        99.9, 100.0, 100.0, 100.0, 99.9);
                }
                at += plat_snprintf(text + at, sizeof(text) - at, TERM_SCENE_ROW, 999.0, 999.0, 999.0, 999.0, 999.0);
                plat_snprintf(text + at, sizeof(text) - at, "off/bck/tny: %% of tris off screen, culled by\n"
                                                            "the GPU, under a pixel; us/t: rdp us per tri");
            } else {
                at += plat_snprintf(text + at, sizeof(text) - at, TERM_OBJ_HEAD, "a frame:", "upd", "vis", "tris",
                                    "logic", "bld", "rdp");
                for (k = 0; k < TERM_LINES - 2; k++) {
                    at += plat_snprintf(text + at, sizeof(text) - at, TERM_OBJ_ROW, "a long object name", 999.0,
                                        999.0, 99999.0, 99.99, 99.99, 99.99);
                }
            }
            result = term_fit(text, fitted, (int) sizeof(fitted));
            for (c = fitted; *c != '\0'; c++) {
                if (*c == '\n') {
                    rows++;
                    width = 0;
                } else if (++width > TERM_COLS) {
                    row = rows;
                }
            }
            out += plat_snprintf(report + out, size - out, "prof_term_check: status %d, page %d, %s: %d rows%s%s\n%s\n\n",
                   (int) which, (int) page + 1,
                   layout == 2 ? "Old 3DS (core 1 page)" : layout ? "Old 3DS (renderer on this core)" : "New 3DS",
                   (int) rows,
                   result % 100 == 3 ? ", the spare and CPU lines and the graph's key left out"
                   : result % 100 == 2 ? ", the spare and CPU lines left out"
                   : result % 100 ? ", the CPU line left out" : "", result >= 100 ? ", CUT SHORT" : "", fitted);
            /* only the summary's spare line, its CPU counters line (P56) and key may give way (those two first), and
             * only when the status needs their rows */
            if (row != 0 || rows > TERM_LINES || result >= 100 || (page != TERM_SUMMARY && result != 0) ||
                result % 100 > 3) {
                out += plat_snprintf(report + out, size - out, "prof_term_check: FAILED (row %d too wide, or too many rows, or a line lost)\n", (int) row);
                failures++;
            }
            /* a summary line itself (not the status) must not wrap: its numbers are read by column */
            if (page == TERM_SUMMARY) {
                const char *line = text;
                s32 i;
                for (i = 0; *line != '\0'; i++) {
                    const char *e = strchr(line, '\n');
                    s32 len = e != NULL ? (s32) (e - line) : (s32) strlen(line);
                    s32 same = 0;
                    while (same < len && line[same] == status[same]) {
                        same++;
                    }
                    if (same == len) {
                        break;
                    }
                    if (len - (*line == TERM_DROPPABLE || *line == TERM_DROPPABLE_FIRST) > TERM_COLS) {
                        out += plat_snprintf(report + out, size - out, "prof_term_check: FAILED, summary line %d is %d columns: %.*s\n", (int) i, (int) len,
                               (int) len, line);
                        failures++;
                    }
                    if (e == NULL) {
                        break;
                    }
                    line = e + 1;
                }
            }
        }
    }
    }
    {
        int used = (int) out;
        sTermBreak = term_break;
        failures += term_check_verdict(report, size, &used);
        sTermBreak = 0;
        out = used;
    }
    plat_snprintf(report + out, size - out, "prof_term_check: %s\n", failures ? "FAILED" : "every page fits");
    return failures != 0;
}

/*
 * The PC's preview (bottom_preview.c): the PROFILER page for its made-up second (budget 33.3 ms at 30 fps) during the
 * switch bench's longest row, laid out for a New 3DS or, with oldLayout, an Old 3DS whose renderer shares the game's
 * core (the game's 27.0 ms then holds 3.8 of the renderer's, and its scene is that much less).
 */
void prof_term_preview(int oldLayout, char *out, int size) {
    static char text[1536];
    char status[320];
    TermNumbers n = { 29.3, 33.3, 1.8, 27.0, 15.2, 9.8, 2.0, 0.0, 29.0, 0.4, 12.1, 5.0, 2.2,
                      30, 95, 5, 0, 4, 6, 50, 1, 1058, 137, 3, "renderer core", 27.0, 29.0, 1,
                      -1, -1, 0.4, 180 }; /* (P56: CPU counters off) */
    s32 at;
    if (oldLayout) {
        n.scene = 6.0;
        n.shared = 3.8;
        /* DKR_PROF_CORE_PAGE (the Old 3DS default): per cents of the real frame, core 1's line and idle */
        n.corePage = 1;
        n.period = 34.1;
        n.core1 = 25.5;
        n.core1Backend = 20.6;
        n.core1Sound = 4.9;
        n.idleCore1 = 25;
    }
    port_autorun_longest_status(0, 1, status, (int) sizeof(status));
    at = plat_snprintf(text, sizeof(text), "PROFILER 1/%d  tap: page\n", TERM_PAGES);
    at += term_summary_text(text + at, (int) sizeof(text) - at, &n);
    plat_snprintf(text + at, sizeof(text) - at, "%cgraph: logic build render textures GPU retrace\n%s", TERM_DROPPABLE,
                  status);
    term_fit(text, out, size);
}

static s32 mon_term(void) {
    return plat_switch("DKR_PROF_TERM", 1) != 0;
}
static s32 term_pages(void);
static s32 mon_pages(void) {
    return mon_term() ? term_pages() : MON_PAGES;
}

static volatile unsigned long long sLastTapNs; /* P59 C: the last page tap or freeze, for gpu_hang.txt */

void prof_monitor_state(int *shown, int *page, unsigned long long *lastTapNs) {
    *shown = sOverlayShown;
    *page = sMonPage;
    *lastTapNs = sLastTapNs;
}

int prof_monitor_tap(int x, int y) {
    (void) x;
    if (!sOverlayShown) {
        return 0;
    }
    sLastTapNs = plat_time_ns();
    if (y < BS_GRAPH_BOTTOM) {
        sMonFrozen = !sMonFrozen;
    } else {
        sMonPage = (sMonPage + 1) % mon_pages();
    }
    sMonDirty = TRUE;
    return 1;
}

static void show_graph(void) {
    const RecState *rec = rec_state(); // Read in place: a copy would cost an Old 3DS 11 KB.
    unsigned char height[BS_GRAPH_FRAMES], kind[BS_GRAPH_FRAMES];
    u32 count = __atomic_load_n(&rec->frameCount, __ATOMIC_ACQUIRE), first, i;
    s32 n = count < BS_GRAPH_FRAMES ? (s32) count : BS_GRAPH_FRAMES;
    first = count - (u32) n;
    for (i = 0; i < (u32) n; i++) {
        const RecFrame *f = &rec->frames[(first + i) % REC_FRAMES];
        u32 halfMs = (f->periodUs + 250) / 500;
        height[i] = (unsigned char) (halfMs > 255 ? 255 : halfMs);
        kind[i] = (unsigned char) (rec_frame_cause(f) | ((f->flags & REC_FLAG_HITCH) ? BS_GRAPH_HITCH : 0));
    }
    plat_overlay_graph(height, kind, n);
}

/* DKR_PROF_SORT_LIMIT: the tables' sort key by the limit (page 1's busiest part) */
enum { TERM_KEY_NONE, TERM_KEY_GAME, TERM_KEY_RDP, TERM_KEY_TRIS };

/* A column head's word marked as the limit's column: the space before it becomes '^' (bottom_grid.inc draws it as a
 * space and the word in the accent colour), so no column moves. */
static void term_mark_head(char *line, const char *word) {
    size_t n = strlen(word);
    char *p;
    for (p = line + 1; *p != '\0'; p++) {
        size_t k = 0;
        while (k < n && p[k] == word[k]) {
            k++;
        }
        if (p[-1] == ' ' && k == n && (p[n] == ' ' || p[n] == '\n' || p[n] == '\0')) {
            p[-1] = '^';
            return;
        }
    }
}

/* The footnote under a sorted table: which column, and the part that set it. */
static int term_sorted_note(char *out, int size, const char *column, const VerdictNumbers *v, int limit) {
    double budget = v->budget > 0.05 ? v->budget : 1000.0 / 60.0;
    return plat_snprintf(out, size, "sorted by %s: %s%s is the %s\n", column, limit == VP_GPU ? "the " : "",
                         v->partName[limit], v->busy[limit] > budget ? "limit" : "busiest");
}

/* The limit for the tables' sort: page 1's busiest part, and its key. */
static int term_sort_key(const VerdictNumbers *v, int *limit) {
    int order[VP_PARTS];
    verdict_order(v, order);
    *limit = order[0];
    return order[0] == VP_GAME ? TERM_KEY_GAME : order[0] == VP_GPU ? TERM_KEY_TRIS : TERM_KEY_RDP;
}

/* DRAW KINDS: a row per kind drawn; sorted (key != NONE) by the key's column, at most 8 rows, with the footnote. */
static int term_kinds_text(char *text, int size, const ProfDrawMix *m, const ProfSceneCounts *sc, int key,
                           const VerdictNumbers *v, int limit) {
    double frames = m->frames ? (double) m->frames : 1.0, timed = m->timedFrames ? (double) m->timedFrames : 1.0;
    double gameTimed = m->gameTimedFrames ? (double) m->gameTimedFrames : 1.0;
    static const char *const sKeyHead[4] = { "", "bld", "rdp", "tris" };
    u8 shown[PORT_DRAW_KINDS];
    s32 at, k, row;
    /* (sorted: room for the footnote) */
    mon_kinds_shown(m, shown, key != TERM_KEY_NONE ? TERM_LINES - 6 : PORT_DRAW_KINDS);
    at = plat_snprintf(text, size, TERM_KIND_HEAD, "a frame:", "tris", "drw", "rdp", "bld", "off", "bck", "tny", "us/t");
    if (key != TERM_KEY_NONE) {
        term_mark_head(text, sKeyHead[key]);
    }
    for (row = 0; row < PORT_DRAW_KINDS && at < size; row++) {
        const ProfKindStats *st;
        double a;
        s32 best = -1;
        if (key == TERM_KEY_NONE) {
            best = shown[row] ? row : -1;
        } else {
            /* the next by the key, the kinds' order for ties */
            double bestKey = -1.0;
            for (k = 0; k < PORT_DRAW_KINDS; k++) {
                const ProfKindStats *c = &m->kinds[k];
                double value = key == TERM_KEY_GAME ? (double) c->buildNs : key == TERM_KEY_RDP ? (double) c->renderNs
                                                                                                 : (double) c->tris;
                if (shown[k] && value > bestKey) {
                    best = k;
                    bestKey = value;
                }
            }
        }
        if (best < 0) {
            continue;
        }
        shown[best] = 0;
        st = &m->kinds[best];
        a = st->audited ? (double) st->audited : 1.0;
        at += plat_snprintf(text + at, size - at, TERM_KIND_ROW, sShort[best], st->tris / frames, st->draws / frames,
                            st->renderNs / 1e6 / timed, st->buildNs / 1e6 / gameTimed, st->offscreen * 100.0 / a,
                            st->backface * 100.0 / a, st->tiny * 100.0 / a,
                            st->tris > 0 ? st->renderNs / 1e3 / timed / (st->tris / frames) : 0.0);
    }
    if (sc->frames > 0 && at < size) {
        at += plat_snprintf(text + at, size - at, TERM_SCENE_ROW, (double) sc->segmentsDrawn / sc->frames,
                            (double) sc->segments / sc->frames, (double) sc->segmentsAllowed / sc->frames,
                            (double) sc->objectsDrawn / sc->frames, (double) sc->objects / sc->frames);
    }
    if (at < size) {
        at += plat_snprintf(text + at, size - at, "off/bck/tny: %% of tris off screen, culled by\n"
                                                  "the GPU, under a pixel; us/t: rdp us per tri\n");
    }
    if (key != TERM_KEY_NONE && at < size) {
        at += term_sorted_note(text + at, size - at, sKeyHead[key], v, limit);
    }
    return at;
}

/* OBJECTS: the costliest object kinds (12; sorted by the key's column, 11 and the footnote). */
static int term_objects_text(char *text, int size, const ProfObjMix *o, const char *(*name)(int), int key,
                             const VerdictNumbers *v, int limit) {
    static const char *const sKeyHead[4] = { "", "logic", "rdp", "tris" };
    double of = o->frames ? (double) o->frames : 1.0, ot = o->timedFrames ? (double) o->timedFrames : 1.0;
    double ort = o->renderTimedFrames ? (double) o->renderTimedFrames : 1.0;
    static u8 picked[PROF_OBJ_BUCKETS];
    s32 at, k, n, rows = key != TERM_KEY_NONE ? TERM_LINES - 3 : TERM_LINES - 2;
    at = plat_snprintf(text, size, TERM_OBJ_HEAD, "a frame:", "upd", "vis", "tris", "logic", "bld", "rdp");
    if (key != TERM_KEY_NONE) {
        term_mark_head(text, sKeyHead[key]);
    }
    for (k = 0; k < PROF_OBJ_BUCKETS; k++) {
        picked[k] = o->objs[k].updates == 0 && o->objs[k].drawn == 0 && o->objs[k].tris == 0;
    }
    for (n = 0; n < rows && at < size; n++) {
        s32 best = -1;
        double bestKey = -1.0, bestCost = -1.0;
        for (k = 0; k < PROF_OBJ_BUCKETS; k++) {
            const ProfObjStats *b = &o->objs[k];
            /* today's order: the cost (logic, build, renderer, then triangles); sorted: the key first, the cost for ties
             * (the game core's logic with the build as its tie-break) */
            double cost = (b->logicNs + b->buildNs) / ot + b->renderNs / ort + b->tris * 1e-3;
            double value = key == TERM_KEY_GAME ? b->logicNs / ot : key == TERM_KEY_RDP ? b->renderNs / ort
                           : key == TERM_KEY_TRIS                 ? (double) b->tris
                                                                  : 0.0;
            if (picked[k]) {
                continue;
            }
            if (best < 0 || value > bestKey || (value == bestKey && cost > bestCost)) {
                best = k;
                bestKey = value;
                bestCost = cost;
            }
        }
        if (best < 0) {
            break;
        }
        picked[best] = TRUE;
        at += plat_snprintf(text + at, size - at, TERM_OBJ_ROW, mon_name(name(best), 12), o->objs[best].updates / of,
                            o->objs[best].drawn / of, o->objs[best].tris / of, o->objs[best].logicNs / 1e6 / ot,
                            o->objs[best].buildNs / 1e6 / ot, o->objs[best].renderNs / 1e6 / ort);
    }
    if (key != TERM_KEY_NONE && at < size) {
        at += term_sorted_note(text + at, size - at, sKeyHead[key], v, limit);
    }
    return at;
}

/* The terminal's pages in tap order: with DKR_PROF_VERDICT page 1 first and today's PROFILER as CORES. */
static s32 term_pages(void) {
    return port_prof_verdict() ? TERM_PAGES + 1 : TERM_PAGES;
}
static s32 term_page_id(s32 page) {
    return port_prof_verdict() ? (page == 0 ? TERM_VERDICT : page - 1) : page;
}
static const char *term_page_name(s32 id) {
    return id == TERM_VERDICT ? "PROFILER" : id == TERM_SUMMARY ? (port_prof_verdict() ? "CORES" : "PROFILER")
           : id == TERM_KINDS ? "DRAW KINDS" : "OBJECTS";
}

/* A page's text, its title included (the page as shown, before term_fit). */
static int term_page_text(char *text, int size, s32 page, s32 frozen, const VerdictNumbers *v, const TermNumbers *tn,
                          const ProfDrawMix *m, const ProfSceneCounts *sc, const ProfObjMix *o,
                          const char *(*name)(int), const char *status) {
    s32 id = term_page_id(page), key = TERM_KEY_NONE, at;
    int limit = VP_GAME;
    if (port_prof_verdict() && port_prof_sort_limit()) {
        key = term_sort_key(v, &limit);
    }
    at = plat_snprintf(text, size, "%s %d/%d%s  tap: page\n", term_page_name(id), (int) page + 1, (int) term_pages(),
                       frozen ? " FROZEN" : "");
    switch (id) {
        case TERM_VERDICT:
            /* page 1, then the test run's status (only here) */
            at += verdict_text(text + at, size - at, v);
            at += plat_snprintf(text + at, size - at, "%s", status);
            break;
        case TERM_SUMMARY:
            /* the summary, the graph's key (each cause in its bar's colour), then (without page 1) the status */
            at += term_summary_text(text + at, size - at, tn);
            at += plat_snprintf(text + at, size - at, "%cgraph: logic build render textures GPU retrace\n%s",
                                TERM_DROPPABLE, port_prof_verdict() ? "" : status);
            break;
        case TERM_KINDS:
            at += term_kinds_text(text + at, size - at, m, sc, key, v, limit);
            break;
        default:
            at += term_objects_text(text + at, size - at, o, name, key, v, limit);
            break;
    }
    return at;
}

/* The pages in the terminal font (DKR_PROF_TERM): the readout's own spacing lines up its columns. */
static void show_term_page(void) {
    static char text[1536];
    static char fitted[TERM_LINES * 64 + 1];
    term_page_text(text, (int) sizeof(text), sMonPage % term_pages(), sMonFrozen, &sVerdict, &sTermNumbers,
                   &sSecondMix, &sSecondScene, &sSecondObj, prof_object_name, sStatus);
    term_fit(text, fitted, (int) sizeof(fitted));
    plat_overlay_show(fitted);
}

static void show_monitor_page(void) {
    static char text[1024];
    const ProfDrawMix *m = &sSecondMix;
    const ProfSceneCounts *sc = &sSecondScene;
    double frames = m->frames ? (double) m->frames : 1.0, timed = m->timedFrames ? (double) m->timedFrames : 1.0;
    double gameTimed = m->gameTimedFrames ? (double) m->gameTimedFrames : 1.0;
    double audited = m->auditedFrames ? (double) m->auditedFrames : 1.0;
    s32 page = sMonPage % MON_PAGES, at, k;

    if (mon_term()) {
        show_term_page();
        return;
    }
    at = plat_snprintf(text, sizeof(text), "%s %d/%d%s  tap: page\n", sMonPageNames[page], (int) page + 1,
                       MON_PAGES, sMonFrozen ? " FROZEN" : "");
    switch (page) {
        case MON_SUMMARY:
        case MON_TIME: {
            /* the summary in two pages: the frame rate (with the graph's key), then where a frame's time goes */
            const char *split = NULL, *p;
            for (p = sSummaryText; *p != '\0' && split == NULL; p++) {
                if ((p == sSummaryText || p[-1] == '\n') && p[0] == 't' && p[1] == 'i' && p[2] == 'm' && p[3] == 'e' &&
                    p[4] == ' ' && p[5] == 'a') {
                    split = p; /* the line "time a frame, budget ..." */
                }
            }
            if (page == MON_SUMMARY) {
                plat_snprintf(text + at, sizeof(text) - at, "%.*sgraph: green logic cyan build yellow render\n"
                                                            "orange textures red GPU grey retrace; tap: freeze",
                              split != NULL ? (int) (split - sSummaryText) : (int) sizeof(sSummaryText), sSummaryText);
            } else {
                plat_snprintf(text + at, sizeof(text) - at, "%s", split != NULL ? split : "");
            }
            break;
        }
        case MON_KINDS: {
            u8 shown[PORT_DRAW_KINDS];
            mon_kinds_shown(m, shown, MON_LINES - 4);
            at += plat_snprintf(text + at, sizeof(text) - at, "a frame:     tris drw  rdp   bld  waste\n");
            for (k = 0; k < PORT_DRAW_KINDS && at < (s32) sizeof(text); k++) {
                const ProfKindStats *st = &m->kinds[k];
                double a = st->audited ? (double) st->audited : 1.0;
                if (!shown[k]) {
                    continue;
                }
                at += plat_snprintf(text + at, sizeof(text) - at, "%-11.11s %5.0f %3.0f %5.2f %5.2f %4.0f%%\n",
                                    sKindNames[k], st->tris / frames, st->draws / frames, st->renderNs / 1e6 / timed,
                                    st->buildNs / 1e6 / gameTimed,
                                    (st->offscreen + st->backface + st->tiny) * 100.0 / a);
            }
            if (sc->frames > 0 && at < (s32) sizeof(text)) {
                plat_snprintf(text + at, sizeof(text) - at, "segments %.0f/%.0f (table %.0f)\nobjects %.0f/%.0f drawn",
                              (double) sc->segmentsDrawn / sc->frames, (double) sc->segments / sc->frames,
                              (double) sc->segmentsAllowed / sc->frames, (double) sc->objectsDrawn / sc->frames,
                              (double) sc->objects / sc->frames);
            }
            break;
        }
        case MON_OBJECTS: {
            const ProfObjMix *o = &sSecondObj;
            double of = o->frames ? (double) o->frames : 1.0, ot = o->timedFrames ? (double) o->timedFrames : 1.0;
            double ort = o->renderTimedFrames ? (double) o->renderTimedFrames : 1.0;
            u8 picked[PROF_OBJ_BUCKETS];
            s32 n;
            at += plat_snprintf(text + at, sizeof(text) - at, "a frame:    upd vis  tris logic  bld  rdp\n");
            for (k = 0; k < PROF_OBJ_BUCKETS; k++) {
                picked[k] = o->objs[k].updates == 0 && o->objs[k].drawn == 0 && o->objs[k].tris == 0;
            }
            for (n = 0; n < MON_LINES - 2 && at < (s32) sizeof(text); n++) {
                s32 best = -1;
                double bestCost = -1.0;
                for (k = 0; k < PROF_OBJ_BUCKETS; k++) {
                    const ProfObjStats *b = &o->objs[k];
                    double cost = (b->logicNs + b->buildNs) / ot + b->renderNs / ort + b->tris * 1e-3;
                    if (!picked[k] && cost > bestCost) {
                        best = k;
                        bestCost = cost;
                    }
                }
                if (best < 0) {
                    break;
                }
                picked[best] = TRUE;
                at += plat_snprintf(text + at, sizeof(text) - at, "%-10.10s %3.0f %3.0f %5.0f %5.2f %4.2f %4.2f\n",
                                    mon_name(prof_object_name(best), 10), o->objs[best].updates / of, o->objs[best].drawn / of,
                                    o->objs[best].tris / of, o->objs[best].logicNs / 1e6 / ot,
                                    o->objs[best].buildNs / 1e6 / ot, o->objs[best].renderNs / 1e6 / ort);
            }
            break;
        }
        default: {
            u8 shown[PORT_DRAW_KINDS];
            mon_kinds_shown(m, shown, MON_LINES - 4);
            at += plat_snprintf(text + at, sizeof(text) - at, "triangles:    off  back tiny overdraw\n");
            for (k = 0; k < PORT_DRAW_KINDS && at < (s32) sizeof(text); k++) {
                const ProfKindStats *st = &m->kinds[k];
                double a = st->audited ? (double) st->audited : 1.0;
                if (!shown[k]) {
                    continue;
                }
                at += plat_snprintf(text + at, sizeof(text) - at, "%-11.11s %4.0f%% %4.0f%% %3.0f%% x%.2f\n",
                                    sKindNames[k], st->offscreen * 100.0 / a, st->backface * 100.0 / a,
                                    st->tiny * 100.0 / a, st->areaPx / audited / (400.0 * 240.0));
            }
            if (at < (s32) sizeof(text)) {
                plat_snprintf(text + at, sizeof(text) - at, "off: past an edge; back: GPU culls it;\n"
                                                            "tiny: under a pixel; x1 = screen once");
            }
            break;
        }
    }
    plat_overlay_show(text);
}

/* v33: the log lines after the renderer parts line (draw mix, sections, sound players; then objects, renderer
 * lines), in two steps: with DKR_PROF_IDLE_LOG each is one frame's BUILT mark, as all of them at once took ~8 ms of
 * a busy frame's idle time on an Old 3DS (bench #457: 4 game-thread hitches still on the log). */
static u32 sLogFrames;
static double sLogPerFrame[PROF_PART_COUNT];
static s32 sLogWalkTimed, sLogBackendTimed, sLogStep;
static void log_rest(int step) {
    u32 frames = sLogFrames;
    double *perFrame = sLogPerFrame;
    s32 walkTimed = sLogWalkTimed, backendTimed = sLogBackendTimed;
    if (frames > 0) {
        char line[1024];
        if (step == 1) {
                prof_format_draw_mix(&sSecondMix, &sSecondScene, line, sizeof(line));
                port_log("draw mix a frame (tris/draws rdp/build ms, waste off/back/tiny, overdraw): %s", line);
                if (sSecFrames > 0) {
                    s32 k, n = 0;
                    u32 secFrames = sSecFrames;
                    unsigned long long total = 0;
                    for (k = 0; k < PORT_SEC_COUNT; k++) {
                        total += sSecNs[k];
                    }
                    for (k = 0; k < PORT_SEC_COUNT && n < (s32) sizeof(line) - 40; k++) {
                        n += plat_snprintf(line + n, sizeof(line) - n, "%s%s %.2f", k ? ", " : "", sSecNames[k],
                                      sSecNs[k] / 1e6 / sSecFrames);
                        sSecNs[k] = 0;
                    }
                    port_log("game core sections a frame (ms, %.2f in all): %s", total / 1e6 / sSecFrames, line);
                    n = 0;
                    for (k = 0; k < PORT_SEC_COUNT && n < (s32) sizeof(line) - 40; k++) {
                        if (sSecOtherSumNs[k] >= 50000ULL * secFrames) {
                            n += plat_snprintf(line + n, sizeof(line) - n, "%s%s %.2f", n ? ", " : "", sSecNames[k],
                                               sSecOtherSumNs[k] / 1e6 / secFrames);
                        }
                        sSecOtherSumNs[k] = 0;
                    }
                    if (sSecPmuFrames > 0) {
                        if (sec_pmu_format(sSecPmu, sSecPmuFrames, line, sizeof(line)) > 0) {
                            port_log("game core sections (PMU %d, %s a frame, %lu frames): %s", (int) sSecPmuKind,
                                     sec_pmu_kind_name(sSecPmuKind), (unsigned long) sSecPmuFrames, line);
                        }
                        __builtin_memset(sSecPmu, 0, sizeof(sSecPmu));
                        sSecPmuFrames = 0;
                    }
                    port_log("of which the renderer's walk and the sound players on the game's core (ms a frame, 0.05 "
                             "or more): %s", n ? line : "none");
                    sSecFrames = 0;
                    n = 0;
                    for (k = 0; k < PORT_SEC_COUNT && n < (s32) sizeof(line) - 48; k++) {
                        if (sSecWorstNs[k] >= 50000) {
                            n += plat_snprintf(line + n, sizeof(line) - n, "%s%s %.2f", n ? ", " : "", sSecNames[k],
                                               sSecWorstNs[k] / 1e6);
                            if (sSecWorstOtherNs[k] >= 50000) {
                                n += plat_snprintf(line + n, sizeof(line) - n, " (%.2f walk/sound)",
                                                   sSecWorstOtherNs[k] / 1e6);
                            }
                        }
                    }
                    port_log("slowest frame's sections (ms, %.2f in all; 0.05 ms or more; in brackets what the "
                             "renderer's walk and the sound players took of it on the game's core): %s",
                             sSecWorstTotal / 1e6, line);
                    sSecWorstTotal = 0;
                    __builtin_memset(sSecWorstNs, 0, sizeof(sSecWorstNs));
                    {
                        static unsigned long long sLastPlayersNs;
                        static unsigned int sLastPlayersFrames;
                        unsigned long long ns = gPortSoundPlayersNs;
                        unsigned int count = gPortSoundPlayersFrames;
                        if (count != sLastPlayersFrames) {
                            port_log("sound players: %.2f ms a game frame, %.3f ms each of %u (their thread on core %d)",
                                     (ns - sLastPlayersNs) / 1e6 / secFrames,
                                     (ns - sLastPlayersNs) / 1e6 / (count - sLastPlayersFrames),
                                     count - sLastPlayersFrames, gPortSoundPlayersCore);
                        }
                        sLastPlayersNs = ns;
                        sLastPlayersFrames = count;
                    }
                }
        } else {
                prof_format_object_mix(&sSecondObj, 10, line, sizeof(line));
                port_log("objects a frame (updated/drawn/tris logic/build/rdp ms): %s", line);
                {
                    unsigned long rejected, rejectedTris;
                    gfx_walk_reject_take(&rejected, &rejectedTris);
                    if (rejected > 0) {
                        port_log("walk: %lu commands (%lu triangles) a frame dropped wholly off the screen",
                                 rejected / frames, rejectedTris / frames);
                    }
                }
                {
                    unsigned long drawn, declined;
                    gfx_native_mesh_take(&drawn, &declined);
                    if (drawn + declined > 0) {
                        port_log("native meshes (DKR_NATIVE_MESH): %lu batches a frame drawn natively, %lu left to the walk",
                                 drawn / frames, declined / frames);
                    }
                }
                {
                    unsigned long atlas[3];
                    if (gfx_atlas_take(atlas)) {
                        port_log("texture atlas: %lu commands a frame drawn from its pages, %lu textures placed, "
                                 "%lu page sets started again", atlas[0] / frames, atlas[1], atlas[2]);
                    }
                }
                if (gfx_split_active()) {
                    unsigned long long walkWait, busy;
                    unsigned int backendFrames, wakes;
                    gfx_split_take_times(&walkWait, &busy, &backendFrames, &wakes);
                    port_log("two-core renderer: backend busy %.2f ms a frame, woken %.1f times a frame; the walk "
                             "waited %.2f ms a frame for it",
                             backendFrames ? busy / 1e6 / backendFrames : 0.0,
                             backendFrames ? (double) wakes / backendFrames : 0.0, walkWait / 1e6 / frames);
                }
        }
    }
    if (step == 2) {
            // The frame end's waits are shown apart from its work.
            perFrame[PROF_PART_WALK_FRAMEEND] -=
                perFrame[PROF_PART_END_GPU_WAIT] + perFrame[PROF_PART_PRESENT_WAIT];
            if (perFrame[PROF_PART_WALK_FRAMEEND] < 0.0) {
                perFrame[PROF_PART_WALK_FRAMEEND] = 0.0;
            }
            if (!walkTimed) {
                port_log("%s: not timed in parts (DKR_WALK_PARTS=0%s), waits at the frame end: GPU %.2f, screen "
                         "%.2f ms, timer %.2f ms taken out",
                         backendTimed ? "display list walk" : "renderer parts",
                         backendTimed ? "" : ", DKR_DRAW_PARTS=0", perFrame[PROF_PART_END_GPU_WAIT],
                         perFrame[PROF_PART_PRESENT_WAIT], perFrame[PROF_PART_WALK_TIMER]);
            } else {
                port_log("display list walk: %.2f ms (commands %.2f, matrices %.2f, vertices %.2f, triangles %.2f, "
                         "rectangles %.2f, draw state %.2f, texture lookups %.2f, frame end %.2f), waits at the frame "
                         "end: GPU %.2f, screen %.2f ms, timer %.2f ms taken out",
                         perFrame[PROF_PART_WALK_COMMANDS] + perFrame[PROF_PART_WALK_MATRICES] +
                             perFrame[PROF_PART_WALK_VERTICES] + perFrame[PROF_PART_WALK_TRIANGLES] +
                             perFrame[PROF_PART_WALK_RECTS] + perFrame[PROF_PART_WALK_DRAWSTATE] +
                             perFrame[PROF_PART_WALK_TEXTURES] + perFrame[PROF_PART_WALK_FRAMEEND],
                         perFrame[PROF_PART_WALK_COMMANDS], perFrame[PROF_PART_WALK_MATRICES],
                         perFrame[PROF_PART_WALK_VERTICES], perFrame[PROF_PART_WALK_TRIANGLES],
                         perFrame[PROF_PART_WALK_RECTS], perFrame[PROF_PART_WALK_DRAWSTATE],
                         perFrame[PROF_PART_WALK_TEXTURES], perFrame[PROF_PART_WALK_FRAMEEND],
                         perFrame[PROF_PART_END_GPU_WAIT], perFrame[PROF_PART_PRESENT_WAIT],
                         perFrame[PROF_PART_WALK_TIMER]);
            }
    }
}

/*
 * v33 DKR_PROF_LEAN (the switch bench sets it, user 2026-11-07: measure as close to a player's build as can be): with
 * no readout shown, only what a race's results need is kept: the stage times, frame periods, flight recorder and
 * draw mix. Off: the frame's section timing (two dozen clock reads, system calls on an Old 3DS), the readout's text
 * and every log line of the profiler, and the bug reports' frame history (gfx_c3d.c: ~3.9 ms a frame of the Old 3DS
 * renderer's system core time, bench #458).
 */
/*
 * P59 D, DKR_PROF_PAGE_FLIP=N (test runs only, default 0): the readout is shown and its page turns every N game
 * frames, as a tap would, on the results and menu screens too: a stress of the bottom screen's redraws (GPU hang
 * #576 came at one).
 */
static s32 page_flip_every(void) {
    return port_autorun_enabled() ? plat_switch("DKR_PROF_PAGE_FLIP", 0) : 0;
}

static s32 sLean;
static s32 prof_lean_now(void) {
    return sLean && !sEnabled && !sUserOn && page_flip_every() <= 0;
}

static void sec_core_take(ProfCoreStats *out);
static void verdict_fill(VerdictNumbers *v, const ProfStats *s, const ProfCoreStats *sec, int breakSound);
static int verdict_check(const ProfStats *s, const ProfCoreStats *sec, int broken);
static int port_prof_verdict_check(void);

static void show_overlay(void) {
    ProfStats s;
    u32 slow, i;
    double fps;

    sLean = plat_switch("DKR_PROF_LEAN", 0) != 0;
    if (prof_lean_now()) {
        ProfCoreStats sec;
        take_draw_mix();
        sec_core_take(&sec); /* (dropped: so a long lean stretch doesn't pile up) */
        if (sOverlayShown) {
            sOverlayShown = FALSE;
            plat_overlay_graph(NULL, NULL, 0);
            plat_overlay_show("");
        }
        prof_window_start(PROF_WINDOW_OVERLAY);
        return;
    }
    prof_window_read(PROF_WINDOW_OVERLAY, &s);
    take_draw_mix();
    fps = s.elapsedNs ? s.gameFrames * 1e9 / s.elapsedNs : 0.0;
    for (slow = 0, i = 4; i < PROF_RATE_BUCKETS; i++) {
        slow += s.rateFrames[i];
    }
    {
        // In plain terms (user 2026-11-06: the numbers felt arbitrary without context): each time against the frame's
        // budget (the frame rate cap), frames on time / a retrace late / later, and frame to frame steadiness.
        s32 target = plat_frame_retraces() > 0 ? plat_frame_retraces() : 1, late = 0, later = 0, onTime = 0;
        double budget = 1000.0 / 60.0 * target;
        double logic = per_frame_ms(&s, PROF_LOGIC, s.gameFrames), scene = per_frame_ms(&s, PROF_SCENE, s.gameFrames);
        double rdp = per_frame_ms(&s, PROF_RDP, s.renderedFrames), tex = per_frame_ms(&s, PROF_TEXTURE, s.renderedFrames);
        double gpu = per_frame_ms(&s, PROF_GPU_DRAW, s.renderedFrames);
        /* the game core's time a frame: logic, the scene build and the sound mixer, the three listed after it, and
         * (DKR_PROF_SHARED_CORE, an Old 3DS) the renderer's time on that core while the game built the frame */
        double sound = per_frame_ms(&s, PROF_AUDIO, s.gameFrames);
        double shared = per_frame_ms(&s, PROF_SHARED_CORE, s.gameFrames), game = logic + scene + shared + sound;
        char sharedLine[48], renderLine[64], idleLine[64], budgetLine[48];
        /* DKR_PROF_CORE_PAGE: per cents of the window's mean frame period, and with the two-core renderer core 1's
         * line (the backend and the sound callback there) and idle (worked out: core 1 has no idle meter) */
        double period = s.gameFrames ? s.elapsedNs / 1e6 / s.gameFrames : 0.0;
        s32 corePage = port_prof_core_page(), core1On = corePage && core1_split();
        double base = corePage && period > 0.05 ? period : budget;
        double core1 = core1On ? core1_ms(&s) : -1.0;
        double core1Backend = core1On && s.gameFrames ? s.backendBusyNs / 1e6 / s.gameFrames : 0.0;
        s32 idle1 = 0;
        if (core1On && period > 0.05) {
            idle1 = (s32) (100.0 - core1 * 100.0 / period + 0.5);
            idle1 = idle1 < 0 ? 0 : idle1 > 100 ? 100 : idle1;
        }
        sharedLine[0] = '\0';
        if (shared > 0.05) {
            plat_snprintf(sharedLine, sizeof(sharedLine), "  + renderer on this core %.1f\n", shared);
        }
        if (core1On) {
            plat_snprintf(renderLine, sizeof(renderLine), " core 1 %5.1f %3d%% backend %.1f sound %.1f\n", core1,
                          (int) (core1 * 100.0 / base + 0.5), core1Backend, core1 - core1Backend);
            plat_snprintf(idleLine, sizeof(idleLine), "idle: core 0 %d%% core 1 %d%%\n",
                          percent((u32) (s.idleNs / 1000), (u32) (s.elapsedNs / 1000)), (int) idle1);
        } else {
            plat_snprintf(renderLine, sizeof(renderLine), " render %5.1f %3d%% textures %.1f\n", rdp + tex,
                          (int) ((rdp + tex) * 100.0 / base + 0.5), tex);
            plat_snprintf(idleLine, sizeof(idleLine), "idle: game core %d%% render core %d%%\n",
                          percent((u32) (s.idleNs / 1000), (u32) (s.elapsedNs / 1000)),
                          percent((u32) (s.renderIdleNs / 1000), (u32) (s.elapsedNs / 1000)));
        }
        if (corePage) {
            plat_snprintf(budgetLine, sizeof(budgetLine), "time a frame %.1f ms (%d fps budget %.1f):\n", base,
                          (int) (60 / target), budget);
        } else {
            plat_snprintf(budgetLine, sizeof(budgetLine), "time a frame, budget %.1f ms:\n", budget);
        }
        for (i = 0; i < PROF_RATE_BUCKETS; i++) {
            if ((s32) i <= target) {
                onTime += s.rateFrames[i];
            } else if ((s32) i == target + 1) {
                late += s.rateFrames[i];
            } else {
                later += s.rateFrames[i];
            }
        }
        (void) slow;
        plat_snprintf(sSummaryText, sizeof(sSummaryText),
                      "%.1f/%d fps held back by %s\n"
                      "on time %d%%, 1 vsync late %d%%, 2+ late %d%%\n"
                      "worst %u ms (budget %.0f) hitches %u\n"
                      "steady: frame to frame %.1f ms\n"
                      "%s"
                      " game   %5.1f %3d%% logic %.1f scene %.1f sound %.1f\n"
                      "%s"
                      "%s"
                      " GPU    %5.1f %3d%%\n"
                      "waiting: game %.1f render %.1f\n"
                      "%s"
                      "tris %u draws %u texture loads %u\n"
                      "%s"
                      "%s",
                      fps, (int) (60 / target), prof_limit(&s), percent(onTime, s.gameFrames), percent(late, s.gameFrames),
                      percent(later, s.gameFrames), s.worstFrameUs / 1000, budget, s.hitches, s.jitterUs / 1000.0,
                      budgetLine, game, (int) (game * 100.0 / base + 0.5), logic, scene, sound, sharedLine,
                      renderLine, gpu, (int) (gpu * 100.0 / base + 0.5),
                      per_frame_ms(&s, PROF_FRAME_WAIT, s.gameFrames),
                      per_frame_ms(&s, PROF_GPU_WAIT, s.renderedFrames), idleLine,
                      s.renderedFrames ? s.counters[PROF_TRIANGLES] / s.renderedFrames : 0,
                      s.renderedFrames ? s.counters[PROF_DRAWS] / s.renderedFrames : 0, s.counters[PROF_TEXTURE_UPLOADS],
                      cpu_line(&s), sStatus);
        /* the terminal font's page (term_summary_text) formats the same numbers */
        {
            TermNumbers *n = &sTermNumbers;
            n->fps = fps;
            n->cap = (int) (60 / target);
            n->limit = prof_limit(&s);
            n->cores = port_prof_cores();
            n->coreGame = game_core_ms(&s);
            n->coreRender = renderer_core_ms(&s);
            n->onTime = percent(onTime, s.gameFrames);
            n->late = percent(late, s.gameFrames);
            n->later = percent(later, s.gameFrames);
            n->worst = s.worstFrameUs / 1000;
            n->steady = s.jitterUs / 1000.0;
            n->hitches = s.hitches;
            n->budget = budget;
            n->game = game;
            n->logic = logic;
            n->scene = scene;
            n->sound = sound;
            n->shared = shared;
            n->render = rdp + tex;
            n->tex = tex;
            n->gpu = gpu;
            n->waitGame = per_frame_ms(&s, PROF_FRAME_WAIT, s.gameFrames);
            n->waitRender = per_frame_ms(&s, PROF_GPU_WAIT, s.renderedFrames);
            n->idleGame = percent((u32) (s.idleNs / 1000), (u32) (s.elapsedNs / 1000));
            n->idleRender = percent((u32) (s.renderIdleNs / 1000), (u32) (s.elapsedNs / 1000));
            n->tris = s.renderedFrames ? s.counters[PROF_TRIANGLES] / s.renderedFrames : 0;
            n->draws = s.renderedFrames ? s.counters[PROF_DRAWS] / s.renderedFrames : 0;
            n->loads = s.counters[PROF_TEXTURE_UPLOADS];
            /* (counters that read 0 show 0%, not "-") */
            n->stallGame = !s.cpu.pmuKind || !s.cpu.pmuFrames[0] ? -1
                           : s.cpu.cycles[0] ? (int) (s.cpu.fetchStall[0] * 100 / s.cpu.cycles[0]) : 0;
            n->stallRender = !s.cpu.pmuKind || !s.cpu.pmuFrames[1] ? -1
                             : s.cpu.cycles[1] ? (int) (s.cpu.fetchStall[1] * 100 / s.cpu.cycles[1]) : 0;
            n->soundCb = s.counters[PROF_SOUND_CALLBACKS] ? per_frame_ms(&s, PROF_SOUND_CALLBACK, s.gameFrames) : -1.0;
            n->clockReads = s.gameFrames ? s.cpu.clockReads / s.gameFrames : 0;
            n->corePage = corePage;
            n->period = period;
            n->core1 = core1;
            n->core1Backend = core1Backend;
            n->core1Sound = core1On ? core1 - core1Backend : 0.0;
            n->idleCore1 = idle1;
            if (port_prof_verdict() && core1On && n->limit[0] == 'r' /* ("renderer core") */) {
                n->limit = "core 1"; /* (CORES: named as its line; the results file keeps prof_limit's word) */
            }
        }
        /* DKR_PROF_VERDICT: page 1's numbers, the same second */
        {
            ProfCoreStats sec;
            sec_core_take(&sec);
            verdict_fill(&sVerdict, &s, &sec, port_prof_verdict_check() == 2);
            sVerdict.fps = fps;
            sVerdict.onTime = percent(onTime, s.gameFrames);
            if (port_prof_verdict_check()) {
                verdict_check(&s, &sec, port_prof_verdict_check() == 2);
            }
        }
    }
    if (sEnabled || sUserOn || page_flip_every() > 0) {
        sOverlayShown = TRUE;
        if (!sMonFrozen) {
            show_graph();
            show_monitor_page();
        }
    } else if (sOverlayShown) {
        // Only a test run is profiling: it still measures and logs, but the readout stays off (as the Settings menu
        // says), so the bottom screen keeps the race HUD.
        sOverlayShown = FALSE;
        plat_overlay_graph(NULL, NULL, 0);
        plat_overlay_show("");
    }
    if (++sLogCounter % 4 == 0) {
        static unsigned long long sScreenLoggedNs;
        static unsigned long sScreenLoggedDraws;
        static u32 sScreenLoggedFrames, sScreenLoggedWaitUs;
        unsigned long long screenNs = plat_screen_busy_ns();
        unsigned long screenDraws = plat_screen_draws();
        u32 frames = sRenderedFrames - sScreenLoggedFrames, waitUs = gPlatCounters[PLAT_COUNTER_SCREEN_LOCK_WAIT_US];
        unsigned waitMaxUs = plat_screen_lock_wait_max_us(0);
        if (screenDraws != sScreenLoggedDraws && frames > 0) {
            // P36: what drawing the bottom screen costs (on an Old 3DS it shares the game's core). P59 B: and how
            // long the game waited for the screen's lock on the profiler's path (a frame's mean, the longest).
            port_log("bottom screen: %.2f ms a frame at most, %.1f areas drawn a frame, game waited %.2f ms a frame "
                     "(max %.1f ms) for its lock",
                     (screenNs - sScreenLoggedNs) / 1e6 / frames, (double) (screenDraws - sScreenLoggedDraws) / frames,
                     (waitUs - sScreenLoggedWaitUs) / 1e3 / frames, waitMaxUs / 1e3);
        }
        sScreenLoggedNs = screenNs;
        sScreenLoggedDraws = screenDraws;
        sScreenLoggedFrames = sRenderedFrames;
        sScreenLoggedWaitUs = waitUs;
        port_log("profile: %.1f fps (30fps %d%%), worst %u ms, logic %.2f scene %.2f shared %.2f rdp %.2f tex %.2f "
                 "gpu %.2f audio %.2f ms, limit %s, idle game core %d%% render core %d%%",
                 fps, percent(s.rateFrames[2] + s.rateFrames[1], s.gameFrames), s.worstFrameUs / 1000,
                 per_frame_ms(&s, PROF_LOGIC, s.gameFrames), per_frame_ms(&s, PROF_SCENE, s.gameFrames),
                 per_frame_ms(&s, PROF_SHARED_CORE, s.gameFrames),
                 per_frame_ms(&s, PROF_RDP, s.renderedFrames), per_frame_ms(&s, PROF_TEXTURE, s.renderedFrames),
                 per_frame_ms(&s, PROF_GPU_DRAW, s.renderedFrames), per_frame_ms(&s, PROF_AUDIO, s.gameFrames),
                 prof_limit(&s), percent((u32) (s.idleNs / 1000), (u32) (s.elapsedNs / 1000)),
                 percent((u32) (s.renderIdleNs / 1000), (u32) (s.elapsedNs / 1000)));
        {
            // The renderer's parts since the last log line (the counters are the renderer's, read without a lock:
            // a part caught mid-update is off by one draw). The backend's are only timed on the 3DS, and either
            // breakdown can be off (DKR_WALK_PARTS, DKR_DRAW_PARTS: the Old 3DS's defaults, as their clock reads are
            // system calls there), which leaves the renderer's time above whole.
            u32 frames = sRenderedFrames - sPartLoggedFrames;
            double perFrame[PROF_PART_COUNT];
            s32 p, walkTimed = FALSE;
            s32 backendTimed = sPartNs[PROF_PART_BACKEND] != sPartLoggedNs[PROF_PART_BACKEND];
            for (p = 0; p < PROF_PART_COUNT; p++) {
                unsigned long long now = sPartNs[p];
                perFrame[p] = frames ? (now - sPartLoggedNs[p]) / 1e6 / frames : 0.0;
                if (p >= PROF_PART_WALK_COMMANDS && p <= PROF_PART_WALK_FRAMEEND && now != sPartLoggedNs[p]) {
                    walkTimed = TRUE;
                }
                sPartLoggedNs[p] = now;
            }
            sPartLoggedFrames = sRenderedFrames;
            if (backendTimed) {
                port_log("renderer parts: draws %.2f ms (clip %.2f, settings %.2f of which written twice %.2f, "
                         "vertices %.2f), %u tris %u draws a frame",
                         perFrame[PROF_PART_BACKEND], perFrame[PROF_PART_CLIP], perFrame[PROF_PART_STATE],
                         perFrame[PROF_PART_STATE_TWICE], perFrame[PROF_PART_WRITE],
                         s.renderedFrames ? s.counters[PROF_TRIANGLES] / s.renderedFrames : 0,
                         s.renderedFrames ? s.counters[PROF_DRAWS] / s.renderedFrames : 0);
            }
            {
                char mix[2048]; // (walk steps + the waits by kind)
                if (gfx_split_backend_mix(0, mix, sizeof(mix)) > 0) {
                    port_log("%s", mix); // P54 2b-A (DKR_BACKEND_MIX)
                }
                if (gfx_split_frame_parts(0, mix, sizeof(mix)) > 0) {
                    port_log("%s", mix); // P57 E (DKR_FRAME_PARTS), its own line: the log cuts lines at 512
                }
                if (gfx_split_frame_cuts(0, mix, sizeof(mix)) > 0) {
                    port_log("%s", mix); // P57 E step 2 (DKR_FE_*): only when a cut is on
                }
                if (gfx_walk_by8(0, mix, sizeof(mix)) > 0) {
                    port_log("%s", mix); // P87 (DKR_WALK_BY8)
                }
                if (gfx_walk_steps(0, mix, sizeof(mix)) > 0) {
                    // P61 M2 (DKR_WALK_STEPS). P65 added steps, so the line is cut after a step where it would pass the
                    // log's 512 characters; the rest follows on "walk steps (more):" lines.
                    char *at = mix;
                    s32 first = TRUE;
                    while (*at != '\0') {
                        s32 len = (s32) strlen(at), cut = len;
                        if (len > 440) {
                            for (cut = 440; cut > 0 && at[cut - 1] != ','; cut--) {
                            }
                            cut = cut > 0 ? cut : 440;
                        }
                        port_log("%s%.*s", first ? "" : "walk steps (more):", (int) cut, at);
                        at += cut;
                        first = FALSE;
                    }
                }
            }
            sLogFrames = frames;
            __builtin_memcpy(sLogPerFrame, perFrame, sizeof(sLogPerFrame));
            sLogWalkTimed = walkTimed;
            sLogBackendTimed = backendTimed;
            if (sIdleLog > 0) {
                sLogStep = 1; // The next frames' BUILT marks
            } else {
                log_rest(1);
                log_rest(2);
            }
        }
    }
    prof_window_start(PROF_WINDOW_OVERLAY);
}

/*
 * v38: for the flight recorder's slow frames (recorder.c record_slow), called while the frame just ended is recorded:
 * how much of its time the walk and the sound players took on the game's core (an Old 3DS's walk shares it), and, with
 * the profiler's sections timed (not in a lean run), its three longest sections other than the waits.
 */
static unsigned long long sDetailOtherLast, sDetailOther;

int port_rec_frame_detail(char *out, int size) {
    int length = 0, shown, k;
    u8 used[PORT_SEC_COUNT];
    if (size <= 0) {
        return 0;
    }
    out[0] = '\0';
    if (plat_old_3ds()) {
        length += plat_snprintf(out + length, size - length, "; walk/sound under way (working or waiting) %.1f ms",
                                sDetailOther / 1e6);
    }
    if (sSecStartNs == 0) {
        return length < size ? length : size - 1;
    }
    __builtin_memset(used, 0, sizeof(used));
    used[PORT_SEC_RWAIT] = used[PORT_SEC_VSYNC] = 1;
    for (shown = 0; shown < 3 && length < size; shown++) {
        s32 best = -1;
        for (k = 0; k < PORT_SEC_COUNT; k++) {
            if (!used[k] && (best < 0 || sSecFrameNs[k] > sSecFrameNs[best])) {
                best = k;
            }
        }
        if (best < 0 || sSecFrameNs[best] < 500000ULL) {
            break;
        }
        used[best] = 1;
        length += plat_snprintf(out + length, size - length, "%s%s %.1f (%.1f walk/sound)",
                                shown == 0 ? "; longest: " : ", ", sSecNames[best], sSecFrameNs[best] / 1e6,
                                sSecOtherNs[best] / 1e6);
    }
    return length < size ? length : size - 1;
}

/*
 * The uncapped bench (2026-11-17, "how high does the Old 3DS go uncapped, could it reach 60?"): each game frame's busy
 * time on each core, as if nothing waited for a retrace. Frames are pipelined (the game builds one while the renderer
 * draws the one before and the GPU the one before that), so with no cap a frame would take the longest of the three:
 * - the game's core: the game's own logic and scene, plus whatever else ran there since the frame before (an Old 3DS's
 *   display list walk and the sound players on core 0, shared_core_now; with DKR_PROF_SHARED_CORE on, the default, so
 *   that the walk inside the build is not counted twice);
 * - the renderer's core: the two-core renderer's backend (an Old 3DS's system core) when it runs, else (a New 3DS,
 *   whose walk and backend share core 2) the renderer's whole time;
 * - the GPU's drawing.
 * The ceiling is that longest time's frame rate: what the frame rate would be with the cap and the vsync gone and the
 * game logic still stepping by real time. Its 1% low comes from the same per-frame maxima. The waits (render wait,
 * vsync) are not counted anywhere, so the ceiling is the hardware's, not the pacing's.
 */
#define CORE_BIN_US 250
#define CORE_BINS 400 /* to 100 ms */
static u32 sCoreBins[CORE_BINS];
static unsigned long long sCoreSumUs[PROF_CORE_COUNT + 1]; /* game, renderer, GPU, and the per-frame maxima */
static u32 sCoreFrames, sCoreLimit[PROF_CORE_COUNT];
/* DKR_PROF_VERDICT: the same per frame for the profiler's last second (sec_core_take), counted whether or not the
 * bench's core window is on */
/* Its own names (review G): c34973f named its frame count sSecFrames, a second tentative definition of the log
 * sections' count above, so both counted into one variable and each reset the other (log.txt's sections a frame came
 * out ~60x too high, page 1's ms wrong too). */
static u32 sVerdictFrames, sVerdictLimit[PROF_CORE_COUNT];
static unsigned long long sVerdictSumUs[PROF_CORE_COUNT];
static unsigned long long sCoreOtherLast, sCoreBackendLast;
static s32 sCoreOn;
/* P73 (DKR_NDSP_CORE, audio_ndsp.c): the sound callback's own time on core 1 (written there, by the callback), and
 * core 1's busy time a frame with it added to the backend's: sum and worst frame, and the backend's worst alone. */
volatile unsigned long long gPortSoundCore1Ns;
static unsigned long long sCoreSound1Last, sCore1SumUs;
static u32 sCore1WorstUs, sCoreBackendWorstUs;
/*
 * P75 U1, the idle map (DKR_UNISON_MAP, proposals/3ds-old3ds-unified-pipeline-plan.md step U1): over the core window
 * (a race), where each of core 0, core 1 and the GPU spends a frame period, busy or waiting.
 *  - Core 0, the game thread's frame cut into parts that add up to its period (end mark to end mark): the build (logic
 *    and scene, with the walk and the sound preempting it inside), the wait for a free frame slot (render ahead), the
 *    retrace hold (the cap) and the loop's top (end mark to the next start). Busy: the game's own work plus the walk
 *    and other threads on its core (the game core ms); idle the rest.
 *  - Core 1 (the backend, gfx_split_unison): its own work, the sound callback preempting it, its waits for records
 *    inside a frame and the time between frames, adding up to its frame period. Busy: own work plus all of the sound
 *    callback's time on core 1 (inside the backend's frames or not); its GPU and screen waits at the frame end are
 *    inside its own work and shown apart.
 *  - The GPU: its draw time against the game's period.
 * The self-check (DKR_UNISON_MAP_CHECK, 1 by default with the map; 2 broken on purpose, rule K6: each core's largest
 * part left out) wants each core's parts to add up to its period within max(5%, 0.06 ms a frame).
 */
enum { UNI_PERIOD, UNI_BUILD, UNI_SLOT, UNI_HOLD, UNI_TOP, UNI_OWN, UNI_OTHER, UNI_GPU, UNI_COUNT };
static unsigned long long sUniUs[UNI_COUNT];
static u32 sUniFrames, sUniTopUs;
static unsigned long long sUniBackendAt[GFX_SPLIT_UNI_COUNT], sUniSound1At;
static unsigned int sUniBackendFramesAt;
static unsigned long long sUniPartAt[2]; // PROF_PART_END_GPU_WAIT, PROF_PART_PRESENT_WAIT at the window's start
static u32 sUniRenderedAt;
static char sUniLine[640];

static s32 unison_on(void) {
    return plat_switch("DKR_UNISON_MAP", PLAT_DEBUG_TOOLS) != 0;
}

/* The window's start for the breakdown's parts. */
static unsigned long long sCoreSecStart[PORT_SEC_COUNT], sCoreSecOtherStart[PORT_SEC_COUNT], sCorePartStart[PROF_PART_COUNT];
static u32 sCoreSecFramesStart, sCoreRenderedStart;
static unsigned long long sCoreSecPmuStart[PORT_SEC_COUNT][3]; // P61 M1
static u32 sCoreSecPmuFramesStart;

void prof_core_window_start(void) {
    s32 i;
    bzero(sCoreBins, sizeof(sCoreBins));
    bzero(sCoreSumUs, sizeof(sCoreSumUs));
    bzero(sCoreLimit, sizeof(sCoreLimit));
    sCoreFrames = 0;
    sCoreSound1Last = gPortSoundCore1Ns;
    sCore1SumUs = 0;
    sCore1WorstUs = sCoreBackendWorstUs = 0;
    plat_audio_callback_line(1, NULL, 0);
    gfx_governor_line(1, NULL, 0); // P75 U3
    late_parts_window(1, NULL, 0);
    shadow_count_window(1, NULL, 0);
    sCoreOtherLast = shared_core_now(plat_time_ns());
    sCoreBackendLast = core1_backend_ns();
    for (i = 0; i < PORT_SEC_COUNT; i++) {
        sCoreSecStart[i] = sSecRunNs[i];
        sCoreSecOtherStart[i] = sSecRunOtherNs[i];
    }
    for (i = 0; i < PROF_PART_COUNT; i++) {
        sCorePartStart[i] = sPartNs[i];
    }
    sCoreSecFramesStart = sSecRunFrames;
    __builtin_memcpy(sCoreSecPmuStart, sSecPmuRun, sizeof(sCoreSecPmuStart));
    sCoreSecPmuFramesStart = sSecPmuRunFrames;
    turn_window_start();
    gfx_walk_steps(1, NULL, 0); // P61 M2 (from here)
    gfx_walk_by8(1, NULL, 0); // P87
    sCoreRenderedStart = sRenderedFrames;
    gfx_split_backend_mix(1, NULL, 0); // (from here)
    gfx_split_frame_parts(1, NULL, 0);
    gfx_split_frame_cuts(1, NULL, 0);
    bzero(sUniUs, sizeof(sUniUs));
    sUniFrames = 0;
    sUniBackendFramesAt = gfx_split_unison(sUniBackendAt);
    sUniSound1At = gPortSoundCore1Ns;
    sUniPartAt[0] = sPartNs[PROF_PART_END_GPU_WAIT];
    sUniPartAt[1] = sPartNs[PROF_PART_PRESENT_WAIT];
    sUniRenderedAt = sRenderedFrames;
    sUniLine[0] = '\0';
    sCoreOn = TRUE;
}

/* record_frame: one game frame's core times (us). */
static void core_frame(u32 ownUs, u32 renderUs, u32 gpuUs, unsigned long long now, u32 periodUs, u32 buildUs,
                       u32 slotUs, u32 holdUs) {
    unsigned long long other = shared_core_now(now), backend = core1_backend_ns();
    u32 otherUs = other > sCoreOtherLast ? (u32) ((other - sCoreOtherLast) / 1000) : 0;
    u32 backendUs = backend > sCoreBackendLast ? (u32) ((backend - sCoreBackendLast) / 1000) : 0;
    u32 t[PROF_CORE_COUNT], worst;
    s32 i, limit = 0;
    unsigned long long sound1 = gPortSoundCore1Ns;
    u32 sound1Us = sound1 > sCoreSound1Last ? (u32) ((sound1 - sCoreSound1Last) / 1000) : 0;
    sCoreOtherLast = other;
    sCoreBackendLast = backend;
    sCoreSound1Last = sound1;
    t[PROF_CORE_GAME] = ownUs + otherUs;
    t[PROF_CORE_RENDER] = core1_split() ? backendUs : plat_old_3ds() ? 0 : renderUs;
    t[PROF_CORE_GPU] = gpuUs;
    for (i = 1; i < PROF_CORE_COUNT; i++) {
        if (t[i] > t[limit]) {
            limit = i;
        }
    }
    worst = t[limit];
    if (worst != 0) {
        /* DKR_PROF_VERDICT: the last second's set, always counting (page 1's "slowest on n% of frames"), with core 1's
         * sound callback in core 1 as page 1 shows it; the core window's own numbers below stay as they were */
        u32 sec[PROF_CORE_COUNT];
        s32 secLimit = 0;
        for (i = 0; i < PROF_CORE_COUNT; i++) {
            sec[i] = t[i];
        }
        if (core1_split()) {
            sec[PROF_CORE_RENDER] = backendUs + sound1Us;
        }
        for (i = 1; i < PROF_CORE_COUNT; i++) {
            if (sec[i] > sec[secLimit]) {
                secLimit = i;
            }
        }
        for (i = 0; i < PROF_CORE_COUNT; i++) {
            sVerdictSumUs[i] += sec[i];
        }
        sVerdictLimit[secLimit]++;
        sVerdictFrames++;
    }
    if (!sCoreOn) {
        return;
    }
    if (worst == 0) {
        return; // (a frame with nothing timed: a load)
    }
    if (periodUs != 0) { // U1, the idle map (cheap: sums of numbers the frame has anyway)
        sUniUs[UNI_PERIOD] += periodUs;
        sUniUs[UNI_BUILD] += buildUs;
        sUniUs[UNI_SLOT] += slotUs;
        sUniUs[UNI_HOLD] += holdUs;
        sUniUs[UNI_TOP] += sUniTopUs;
        sUniUs[UNI_OWN] += ownUs;
        sUniUs[UNI_OTHER] += otherUs;
        sUniUs[UNI_GPU] += gpuUs;
        sUniFrames++;
    }
    for (i = 0; i < PROF_CORE_COUNT; i++) {
        sCoreSumUs[i] += t[i];
    }
    sCoreSumUs[PROF_CORE_COUNT] += worst;
    if (core1_split()) { // P73: core 1 = the backend, and the sound callback when it runs there
        u32 core1 = backendUs + sound1Us;
        sCore1SumUs += core1;
        sCore1WorstUs = core1 > sCore1WorstUs ? core1 : sCore1WorstUs;
        sCoreBackendWorstUs = backendUs > sCoreBackendWorstUs ? backendUs : sCoreBackendWorstUs;
    }
    sCoreLimit[limit]++;
    sCoreBins[worst / CORE_BIN_US < CORE_BINS ? worst / CORE_BIN_US : CORE_BINS - 1]++;
    sCoreFrames++;
}

/* The profiler's last second of core times (each core's busy ms a frame and how often it was the slowest), started
 * again. Core 1's includes its sound callback (P73), as page 1 shows it. */
static void sec_core_take(ProfCoreStats *out) {
    s32 i;
    bzero(out, sizeof(*out));
    out->frames = sVerdictFrames;
    for (i = 0; i < PROF_CORE_COUNT && sVerdictFrames != 0; i++) {
        out->ms[i] = sVerdictSumUs[i] / 1000.0 / sVerdictFrames;
        out->limitPct[i] = (int) ((sVerdictLimit[i] * 100ULL + sVerdictFrames / 2) / sVerdictFrames);
    }
    bzero(sVerdictSumUs, sizeof(sVerdictSumUs));
    bzero(sVerdictLimit, sizeof(sVerdictLimit));
    sVerdictFrames = 0;
}

/* DKR_PROF_VERDICT_CHECK (test builds, default 0; 2 broken on purpose, rule K6: core 1's sound callback left out of
 * page 1): once a second, page 1's busy ms against the last second's core counters (sec_core_take). */
static int port_prof_verdict_check(void) {
    static int epoch = -1, on;
    if (epoch != gPlatSwitchEpoch) {
        epoch = gPlatSwitchEpoch;
        on = PLAT_DEBUG_TOOLS ? plat_switch("DKR_PROF_VERDICT_CHECK", 0) : 0;
    }
    return on;
}

/* Page 1's numbers from the profiler's last second (s) and the last second's core counters (sec). breakSound (rule K6)
 * leaves core 1's sound callback out of its bar. The frame rate and the on time per cent are show_overlay's. */
static void verdict_fill(VerdictNumbers *v, const ProfStats *s, const ProfCoreStats *sec, int breakSound) {
    const ProfDrawMix *m = &sSecondMix;
    double timed = m->timedFrames ? (double) m->timedFrames : 1.0;
    double logic = per_frame_ms(s, PROF_LOGIC, s->gameFrames), scene = per_frame_ms(s, PROF_SCENE, s->gameFrames);
    double shared = per_frame_ms(s, PROF_SHARED_CORE, s->gameFrames), sound = per_frame_ms(s, PROF_AUDIO, s->gameFrames);
    s32 retraces = plat_frame_retraces() > 0 ? plat_frame_retraces() : 1, k, n;
    unsigned run;
    double usual[VP_PARTS];
    bzero(v, sizeof(*v));
    v->target = 60 / retraces; /* (an uncapped run reports 60) */
    v->budget = 1000.0 / v->target;
    v->worst = (int) (s->worstFrameUs / 1000);
    v->hitches = s->hitches;
    v->loads = s->counters[PROF_TEXTURE_UPLOADS];
    v->frames = (int) sec->frames;
    /* the game core: logic, the scene build, the walk (an Old 3DS's renderer on this core) and the sound mixer */
    v->partName[VP_GAME] = "game core";
    v->busy[VP_GAME] = logic + scene + shared + sound;
    v->items[VP_GAME][0] = (VerdictItem){ "logic", logic };
    v->items[VP_GAME][1] = (VerdictItem){ "walk", shared };
    v->items[VP_GAME][2] = (VerdictItem){ "build", scene };
    v->items[VP_GAME][3] = (VerdictItem){ "sound", sound };
    v->itemCount[VP_GAME] = 4;
    /* the renderer's core: an Old 3DS's core 1 (the two-core renderer's backend by record type, and the sound callback
     * when it runs there), a New 3DS's core 2 (the renderer by draw kind); an Old 3DS without the split has none */
    v->partName[VP_CORE] = plat_old_3ds() ? "core 1" : "core 2";
    if (core1_split()) {
        double parts[GFX_SPLIT_PARTS], backend = s->gameFrames ? s->backendBusyNs / 1e6 / s->gameFrames : 0.0;
        const char *names[GFX_SPLIT_PARTS];
        v->busy[VP_CORE] = breakSound ? backend : core1_ms(s);
        gfx_split_backend_parts(parts, names);
        for (n = 0, k = 0; k < GFX_SPLIT_PARTS; k++) {
            v->items[VP_CORE][n++] = (VerdictItem){ names[k], parts[k] };
        }
        v->items[VP_CORE][n++] = (VerdictItem){ "sound", core1_ms(s) - backend };
        v->itemCount[VP_CORE] = n;
    } else if (plat_old_3ds()) {
        v->busy[VP_CORE] = -1.0;
    } else {
        v->busy[VP_CORE] = renderer_core_ms(s);
        for (n = 0, k = 0; k < PORT_DRAW_KINDS && n < VERDICT_ITEMS; k++) {
            v->items[VP_CORE][n++] = (VerdictItem){ sShort[k], m->kinds[k].renderNs / 1e6 / timed };
        }
        v->itemCount[VP_CORE] = n;
    }
    /* the GPU: its draw time, from its timeline's fills, lists and copies (the PC has none) */
    v->partName[VP_GPU] = "GPU";
    v->busy[VP_GPU] = per_frame_ms(s, PROF_GPU_DRAW, s->renderedFrames);
    v->items[VP_GPU][0] = (VerdictItem){ "fill", per_frame_ms(s, PROF_GPU_FILL, s->renderedFrames) };
    v->items[VP_GPU][1] = (VerdictItem){ "lists", per_frame_ms(s, PROF_GPU_LISTS, s->renderedFrames) };
    v->items[VP_GPU][2] = (VerdictItem){ "copy", per_frame_ms(s, PROF_GPU_COPY, s->renderedFrames) };
    v->itemCount[VP_GPU] = 3;
    v->slowestPct[VP_GAME] = sec->limitPct[PROF_CORE_GAME];
    v->slowestPct[VP_CORE] = sec->limitPct[PROF_CORE_RENDER];
    v->slowestPct[VP_GPU] = sec->limitPct[PROF_CORE_GPU];
    plat_checks_peek(&run, &v->checksWrong, &v->firstWrong);
    v->usual = port_autorun_usual_delta(usual);
    for (k = 0; k < VP_PARTS; k++) {
        v->usualDelta[k] = usual[k];
    }
}

/* DKR_PROF_VERDICT_CHECK: page 1's busy ms against the last second's core counters, within 0.05 ms: the game core
 * (counters' game core and the sound mixer), core 1 / core 2 and the GPU, on a second whose frames all counted alike
 * (no load); reported to plat_check_report. Returns 1 when they differ (-1: not compared). */
static int verdict_check(const ProfStats *s, const ProfCoreStats *sec, int broken) {
    VerdictNumbers v;
    double want[VP_PARTS];
    int k, wrong = 0;
    if (sec->frames < 30 || sec->frames != s->gameFrames || s->renderedFrames != s->gameFrames) {
        return -1;
    }
    verdict_fill(&v, s, sec, broken);
    want[VP_GAME] = sec->ms[PROF_CORE_GAME] + per_frame_ms(s, PROF_AUDIO, s->gameFrames);
    want[VP_CORE] = sec->ms[PROF_CORE_RENDER];
    want[VP_GPU] = sec->ms[PROF_CORE_GPU];
    for (k = 0; k < VP_PARTS; k++) {
        if (verdict_has(&v, k) && (v.busy[k] - want[k] > 0.05 || want[k] - v.busy[k] > 0.05)) {
            wrong = 1;
        }
    }
    plat_check_report("profiler verdict", wrong);
    return wrong;
}

void prof_core_window_read(ProfCoreStats *out) {
    u32 seen = 0, slowest;
    s32 i;
    bzero(out, sizeof(*out));
    out->frames = sCoreFrames;
    if (sCoreFrames == 0) {
        return;
    }
    for (i = 0; i < PROF_CORE_COUNT; i++) {
        out->ms[i] = sCoreSumUs[i] / 1000.0 / sCoreFrames;
        out->limitPct[i] = (int) (sCoreLimit[i] * 100ULL / sCoreFrames);
    }
    out->core1Ms = core1_split() ? sCore1SumUs / 1000.0 / sCoreFrames : 0.0;
    out->ceilingFps = sCoreSumUs[PROF_CORE_COUNT] ? sCoreFrames * 1e6 / sCoreSumUs[PROF_CORE_COUNT] : 0.0;
    slowest = (sCoreFrames + 99) / 100;
    for (i = CORE_BINS - 1; i > 0; i--) {
        seen += sCoreBins[i];
        if (seen >= slowest) {
            break;
        }
    }
    out->ceilingLow1Fps = 1e6 / (i * CORE_BIN_US + CORE_BIN_US / 2);
    // The frames that would make 60 fps: all three cores' parts done in a retrace.
    for (seen = 0, i = 0; i < CORE_BINS && (i + 1) * CORE_BIN_US <= 16667; i++) {
        seen += sCoreBins[i];
    }
    out->ceilingPct60 = (int) (seen * 100ULL / sCoreFrames);
}

/*
 * The PC's core 1 check (host_main.c, DKR_PROF_CORE1_TEST=1, run by CI; DKR_PROF_CORE_PAGE): a made-up race of 600
 * frames whose backend (18-25 ms) and sound callback on core 1 (4-6 ms) stand in for an Old 3DS's, fed both to the
 * PROFILER page's window and to the core window (core_frame, the bench's autorun_cores.txt); the page's core 1 ms a
 * frame must equal the core window's core 1 mean. broken (rule K6) leaves the sound out of the page's sum, which must
 * then be reported as a mismatch. Returns 1 when the two differ.
 */
int prof_core1_test(int broken, char *report, int size) {
    ProfStats s;
    double page, window;
    u32 f, frames = 600;
    int wrong;
    sCore1Test = broken ? 2 : 1;
    prof_window_start(PROF_WINDOW_OVERLAY);
    prof_core_window_start();
    for (f = 0; f < frames; f++) {
        sCore1TestBackendNs += (18000ULL + (f * 37) % 7000) * 1000;
        gPortSoundCore1Ns += (4000ULL + (f * 13) % 2000) * 1000;
        sGameFrames++;
        core_frame(15000, 0, 9000, plat_time_ns(), 0, 0, 0, 0);
    }
    prof_window_read(PROF_WINDOW_OVERLAY, &s);
    page = core1_ms(&s);
    window = sCoreFrames ? sCore1SumUs / 1000.0 / sCoreFrames : 0.0;
    wrong = s.gameFrames != frames || sCoreFrames != frames || page - window > 0.005 || window - page > 0.005;
    plat_snprintf(report, size, "core 1 check%s: page %.3f ms a frame (backend %.3f, sound %.3f), core window %.3f, "
                  "%u/%u frames: %s\n", broken ? " (broken on purpose)" : "", page,
                  s.gameFrames ? s.backendBusyNs / 1e6 / s.gameFrames : 0.0,
                  s.gameFrames ? s.sound1Ns / 1e6 / s.gameFrames : 0.0, window, (unsigned) s.gameFrames,
                  (unsigned) sCoreFrames,
                  wrong ? "MISMATCH" : "same");
    sCore1Test = 0;
    return wrong;
}

/*
 * DKR_PROF_VERDICT's made-up numbers (the approved mockups', proposals/3ds-profiler-display-rework.md: they add up
 * across the pages): 0 Old 3DS uncapped (switch bench row), 1 Old 3DS at 30 fps (spikes), 2 New 3DS at 60 (the GPU).
 */
static void verdict_sample(int which, VerdictNumbers *v) {
    static const VerdictItem sGameOld[4] = { { "logic", 9.6 }, { "walk", 3.8 }, { "build", 3.6 }, { "sound", 2.0 } };
    /* core 1: the backend by record type (19.0) and the sound callback (4.9) */
    static const VerdictItem sCore1[8] = { { "pieces", 1.1 }, { "draws", 5.4 },  { "models", 8.1 }, { "textures", 2.6 },
                                           { "frame", 0.9 },  { "close", 0.5 }, { "other", 0.4 },  { "sound", 4.9 } };
    static const VerdictItem sGameNew[4] = { { "logic", 5.2 }, { "walk", 0.0 }, { "build", 2.9 }, { "sound", 1.0 } };
    static const VerdictItem sCore2[9] = { { "menus", 0.0 },    { "track", 4.1 },   { "racers", 2.6 },
                                           { "objects", 1.1 },  { "sky", 1.2 },     { "see-thru", 0.4 },
                                           { "effects", 0.3 },  { "shadows", 0.8 }, { "HUD", 0.2 } };
    static const VerdictItem sGpuNew[3] = { { "fill", 9.8 }, { "lists", 5.1 }, { "copy", 2.4 } };
    int k;
    bzero(v, sizeof(*v));
    v->partName[VP_GAME] = "game core";
    v->partName[VP_CORE] = which == 2 ? "core 2" : "core 1";
    v->partName[VP_GPU] = "GPU";
    v->frames = which == 0 ? 42 : which == 1 ? 29 : 58;
    if (which < 2) {
        v->fps = which == 0 ? 41.8 : 29.3;
        v->target = which == 0 ? 60 : 30;
        v->onTime = which == 0 ? 62 : 95;
        v->worst = 50;
        v->hitches = 1;
        v->loads = 3;
        v->busy[VP_GAME] = 19.0;
        v->busy[VP_CORE] = 23.9;
        v->busy[VP_GPU] = 12.1;
        v->slowestPct[VP_CORE] = 94;
        v->slowestPct[VP_GAME] = 6;
        for (k = 0; k < 4; k++) {
            v->items[VP_GAME][k] = sGameOld[k];
        }
        v->itemCount[VP_GAME] = 4;
        for (k = 0; k < 8; k++) {
            v->items[VP_CORE][k] = sCore1[k];
        }
        v->itemCount[VP_CORE] = 8;
        v->itemCount[VP_GPU] = 0; /* (no GPU timeline in the sample) */
        if (which == 0) {
            v->usual = 1;
            v->usualDelta[VP_GAME] = 0.3;
            v->usualDelta[VP_CORE] = -1.2;
            v->usualDelta[VP_GPU] = 0.0;
        }
    } else {
        v->fps = 57.9;
        v->target = 60;
        v->onTime = 90;
        v->worst = 34;
        v->busy[VP_GAME] = 9.1;
        v->busy[VP_CORE] = 12.4;
        v->busy[VP_GPU] = 17.3;
        v->slowestPct[VP_GPU] = 71;
        v->slowestPct[VP_CORE] = 25;
        v->slowestPct[VP_GAME] = 4;
        for (k = 0; k < 4; k++) {
            v->items[VP_GAME][k] = sGameNew[k];
        }
        v->itemCount[VP_GAME] = 4;
        for (k = 0; k < 9; k++) {
            v->items[VP_CORE][k] = sCore2[k];
        }
        v->itemCount[VP_CORE] = 9;
        for (k = 0; k < 3; k++) {
            v->items[VP_GPU][k] = sGpuNew[k];
        }
        v->itemCount[VP_GPU] = 3;
    }
    v->budget = 1000.0 / v->target;
}

/* The sample's CORES page (today's PROFILER page, 65406d1), Old 3DS uncapped: the same second as page 1's sample 0. */
static void verdict_sample_cores(TermNumbers *n) {
    bzero(n, sizeof(*n));
    n->fps = 41.8;
    n->cap = 60;
    n->limit = "core 1";
    n->onTime = 62;
    n->late = 31;
    n->later = 7;
    n->worst = 50;
    n->steady = 1.8;
    n->hitches = 1;
    n->budget = 1000.0 / 60.0;
    n->game = 19.0;
    n->logic = 9.6;
    n->scene = 3.6;
    n->sound = 2.0;
    n->shared = 3.8;
    n->loads = 3;
    n->gpu = 12.1;
    n->tris = 1058;
    n->draws = 137;
    n->waitGame = 4.9;
    n->waitRender = 2.2;
    n->idleGame = 20;
    n->idleCore1 = 0;
    n->cores = 1;
    n->coreGame = 19.0;
    n->coreRender = 23.9;
    n->stallGame = n->stallRender = -1;
    n->soundCb = 4.9;
    n->clockReads = 180;
    n->corePage = 1;
    n->period = 23.9;
    n->core1 = 23.9;
    n->core1Backend = 19.0;
    n->core1Sound = 4.9;
}

/* The sample's draw kinds (rdp: the renderer's walk per kind) and scene counts, a frame each */
static void verdict_sample_kinds(ProfDrawMix *m, ProfSceneCounts *sc) {
    /* tris, draws, rdp ms, bld ms, off, bck, tny (% of 100 audited) */
    static const float sKinds[PORT_DRAW_KINDS][7] = {
        { 0, 0, 0, 0, 0, 0, 0 },          { 458, 56, 8.10f, 1.4f, 21, 52, 10 }, { 280, 36, 5.40f, 1.0f, 12, 28, 3 },
        { 238, 28, 2.60f, 0.5f, 58, 30, 6 }, { 38, 10, 1.10f, 0.2f, 40, 31, 0 },  { 22, 6, 0.40f, 0.1f, 18, 30, 2 },
        { 16, 5, 0.30f, 0.1f, 25, 0, 9 },  { 44, 7, 0.90f, 0.2f, 30, 33, 2 },    { 54, 18, 0.20f, 0.1f, 0, 0, 4 },
    };
    int k;
    bzero(m, sizeof(*m));
    bzero(sc, sizeof(*sc));
    m->frames = m->timedFrames = m->gameTimedFrames = m->auditedFrames = 1;
    for (k = 0; k < PORT_DRAW_KINDS; k++) {
        ProfKindStats *st = &m->kinds[k];
        st->tris = (unsigned long) sKinds[k][0];
        st->draws = (unsigned long) sKinds[k][1];
        st->renderNs = (unsigned long long) (sKinds[k][2] * 1e6 + 0.5);
        st->buildNs = (unsigned long long) (sKinds[k][3] * 1e6 + 0.5);
        st->audited = 100;
        st->offscreen = (unsigned long) sKinds[k][4];
        st->backface = (unsigned long) sKinds[k][5];
        st->tiny = (unsigned long) sKinds[k][6];
    }
    sc->frames = 1;
    sc->segmentsDrawn = 11;
    sc->segments = 24;
    sc->segmentsAllowed = 17;
    sc->objectsDrawn = 13;
    sc->objects = 62;
}

static const char *const sSampleObjNames[11] = { "racer",    "scenery", "dino whale", "weapon",     "exit", "animator",
                                                 "fish",     "door",    "banana",     "checkpoint", "audio" };
static const char *verdict_sample_obj_name(int bucket) {
    return bucket >= 0 && bucket < 11 ? sSampleObjNames[bucket] : "?";
}

/* The sample's objects (their racer and objects rows add up to the kinds'), a frame each */
static void verdict_sample_objects(ProfObjMix *o) {
    /* updates, drawn, tris, logic ms, bld ms, rdp ms */
    static const float sObjs[11][6] = {
        { 8, 4, 280, 5.10f, 1.00f, 5.40f }, { 22, 5, 30, 1.00f, 0.25f, 1.30f }, { 1, 1, 166, 0.80f, 0.10f, 0.60f },
        { 3, 2, 18, 0.40f, 0.05f, 0.25f },  { 2, 1, 24, 0.30f, 0.03f, 0.20f },  { 6, 3, 40, 0.20f, 0.04f, 0.15f },
        { 5, 5, 20, 0.10f, 0.02f, 0.08f },  { 2, 2, 16, 0.05f, 0.01f, 0.02f },  { 14, 0, 0, 0.70f, 0.00f, 0.00f },
        { 12, 0, 0, 0.70f, 0.00f, 0.00f },  { 9, 0, 0, 0.15f, 0.00f, 0.00f },
    };
    int k;
    bzero(o, sizeof(*o));
    o->frames = o->timedFrames = o->renderTimedFrames = 1;
    for (k = 0; k < 11; k++) {
        ProfObjStats *b = &o->objs[k];
        b->updates = (unsigned long) sObjs[k][0];
        b->drawn = (unsigned long) sObjs[k][1];
        b->tris = (unsigned long) sObjs[k][2];
        b->logicNs = (unsigned long long) (sObjs[k][3] * 1e6 + 0.5);
        b->buildNs = (unsigned long long) (sObjs[k][4] * 1e6 + 0.5);
        b->renderNs = (unsigned long long) (sObjs[k][5] * 1e6 + 0.5);
    }
}

/*
 * The PC's preview (bottom_preview.c) of DKR_PROF_VERDICT's pages for the samples above: 0-2 page 1 (Old 3DS uncapped,
 * Old 3DS 30 fps, New 3DS 60), 3 CORES, 4 DRAW KINDS, 5 OBJECTS (3-5: the Old 3DS uncapped second), fitted. Returns 0
 * when which is past the last.
 */
int prof_verdict_preview(int which, char *out, int size) {
    static const char *const sStatus[3] = { "SWITCH BENCH 22  race 12/42  ok 11 bad 0\nWhale Bay, full governor, uncapped (60 cap)",
                                            "QUICK TEST  race 3/9  ok 2 bad 0\nWhale Bay, 3 laps, usual settings",
                                            "SWITCH BENCH 1  race 4/36  ok 3 bad 0\nJungle Falls, usual settings" };
    static char text[1536];
    static VerdictNumbers v;
    static TermNumbers n;
    static ProfDrawMix m;
    static ProfSceneCounts sc;
    static ProfObjMix o;
    if (which < 0 || which > 5) {
        return 0;
    }
    verdict_sample(which < 3 ? which : 0, &v);
    verdict_sample_cores(&n);
    verdict_sample_kinds(&m, &sc);
    verdict_sample_objects(&o);
    term_page_text(text, (int) sizeof(text), which < 3 ? 0 : which - 2, 0, &v, &n, &m, &sc, &o,
                   verdict_sample_obj_name, sStatus[which < 3 ? which : 0]);
    term_fit(text, out, size);
    return 1;
}

/* Whether two rows differ (the test's string compare) */
static int text_differs(const char *a, const char *b) {
    while (*a != '\0' && *a == *b) {
        a++;
        b++;
    }
    return *a != *b;
}

/* Whether the first n characters differ */
static int text_differs_n(const char *a, const char *b, size_t n) {
    size_t k;
    for (k = 0; k < n; k++) {
        if (a[k] != b[k]) {
            return 1;
        }
    }
    return 0;
}

/* A "12.3" in a row, read back */
static double text_ms(const char *p) {
    double v = 0.0, scale = 0.1;
    for (; *p >= '0' && *p <= '9'; p++) {
        v = v * 10 + (*p - '0');
    }
    if (*p == '.') {
        for (p++; *p >= '0' && *p <= '9'; p++, scale /= 10) {
            v += (*p - '0') * scale;
        }
    }
    return v;
}

/* A row's place in VerdictRows for the host's test (the rows the cases check) */
static const char *verdict_test_row(const VerdictRows *r, int row) {
    return row == VR_TOP ? r->row[VR_TOP] : r->row[row];
}

/*
 * The PC's verdict test (host_main.c, DKR_PROF_VERDICT_TEST=1, run by CI): page 1's rules against hand-worked answers
 * (the three mockups, a check gone wrong, a load, the cores taking turns, the target held): rows 2, 3, 8 and the
 * limit's top row; every part's top items add up to no more than its busy time; and core 1 on page 1 against the last
 * second's core counters (DKR_PROF_VERDICT_CHECK's comparison) for a made-up second. broken (rule K6) picks the limit
 * by the smallest busy time and leaves core 1's sound callback out of page 1: both must be reported. Returns the number
 * of mismatches.
 */
int prof_verdict_test(int broken, char *report, int size) {
    static const char *const sWant[7][4] = {
        { "41.8 fps, aim 60: held back by core 1", "core 1 was the slowest on 94% of frames",
          "to reach 60: cut core 1 7.2 ms, game 2.3 ms", "core 1 top: models 8.1, draws 5.4, sound 4.9" },
        { "29.3 of 30 fps: late frames are spikes", "no part is over budget on an average frame",
          "spare at 30: core 1 9.4 ms, game 14.3 ms", "core 1 top: models 8.1, draws 5.4, sound 4.9" },
        { "57.9 of 60 fps: held back by the GPU", "GPU was the slowest on 71% of frames", "to reach 60: cut GPU 0.6 ms",
          "GPU top:    fill 9.8, lists 5.1, copy 2.4" },
        { "CHECK FAILED: rdp sound", "core 1 was the slowest on 94% of frames", "numbers not trusted until it is fixed",
          "core 1 top: models 8.1, draws 5.4, sound 4.9" },
        { "measuring...", "", "", "" },
        { "48.0 fps, aim 60: held back by game core", "slowest varies: game 55%, core 1 41%",
          "to reach 60: cut game 2.3 ms, core 1 1.8 ms", "game top:   logic 9.6, walk 3.8, build 3.6" },
        { "60 fps held: core 2 has 4.3 ms spare", "core 2 was the slowest on 80% of frames",
          "spare at 60: core 2 4.3 ms, GPU 6.7 ms", "core 2 top: track 4.1, racers 2.6, sky 1.2" },
    };
    static const int sRows[4] = { VR_VERDICT, VR_SLOWEST, VR_CUT, VR_TOP };
    static VerdictRows r;
    VerdictNumbers v;
    int c, k, i, wrong = 0, out = 0, order[VP_PARTS];
    sVerdictBroken = broken;
    for (c = 0; c < 7; c++) {
        verdict_sample(c == 2 || c == 6 ? 2 : c == 1 ? 1 : 0, &v);
        if (c == 3) {
            v.checksWrong = 1;
            v.firstWrong = "rdp sound";
        } else if (c == 4) {
            v.frames = 5;
        } else if (c == 5) {
            v.fps = 48.0;
            v.busy[VP_GAME] = 19.0;
            v.busy[VP_CORE] = 18.5;
            v.busy[VP_GPU] = 10.0;
            v.slowestPct[VP_GAME] = 55;
            v.slowestPct[VP_CORE] = 41;
            v.slowestPct[VP_GPU] = 4;
        } else if (c == 6) {
            v.fps = 60.0;
            v.busy[VP_GPU] = 10.0;
            v.itemCount[VP_GPU] = 0;
            v.slowestPct[VP_CORE] = 80;
            v.slowestPct[VP_GPU] = 15;
        }
        verdict_rows(&v, &r);
        for (k = 0; k < 4; k++) {
            const char *got = verdict_test_row(&r, sRows[k]);
            if (text_differs(got, sWant[c][k])) {
                wrong++;
                out += plat_snprintf(report + out, size - out, "verdict case %d row %d: \"%s\", want \"%s\"\n", c,
                                     sRows[k] == VR_VERDICT ? 2 : sRows[k] == VR_SLOWEST ? 3 : sRows[k] == VR_CUT ? 8 : 9,
                                     got, sWant[c][k]);
            }
        }
        /* every part's top items add up to no more than its busy time */
        verdict_order(&v, order);
        for (i = 0; i < VP_PARTS; i++) {
            double sum = 0.0;
            const char *p = r.row[VR_TOP + i];
            k = order[i];
            if (*p == '\0') {
                continue;
            }
            p += 11; /* (the values start on column 12, after "<part> top:") */
            for (; *p != '\0'; p++) {
                if (*p == ' ' && p[1] >= '0' && p[1] <= '9') {
                    sum += text_ms(p + 1);
                }
            }
            if (sum > v.busy[k] + 0.05 + 1e-9) {
                wrong++;
                out += plat_snprintf(report + out, size - out, "verdict case %d: %s's top items %.1f > busy %.1f\n", c,
                                     v.partName[k], sum, v.busy[k]);
            }
        }
    }
    sVerdictBroken = 0;
    /* core 1 on page 1 against the last second's core counters, a made-up second of an Old 3DS's split */
    {
        ProfStats s;
        ProfCoreStats sec;
        u32 f, frames = 60;
        double page, counted;
        sCore1Test = 1;
        prof_window_start(PROF_WINDOW_OVERLAY);
        sec_core_take(&sec); /* (from here) */
        for (f = 0; f < frames; f++) {
            sCore1TestBackendNs += (18000ULL + (f * 37) % 7000) * 1000;
            gPortSoundCore1Ns += (4000ULL + (f * 13) % 2000) * 1000;
            sGameFrames++;
            core_frame(15000, 0, 9000, plat_time_ns(), 0, 0, 0, 0);
        }
        prof_window_read(PROF_WINDOW_OVERLAY, &s);
        sec_core_take(&sec);
        verdict_fill(&v, &s, &sec, broken);
        page = v.busy[VP_CORE];
        counted = sec.ms[PROF_CORE_RENDER];
        if (sec.frames != frames || page - counted > 0.05 || counted - page > 0.05) {
            wrong++;
            out += plat_snprintf(report + out, size - out, "verdict check: page 1's core 1 %.3f ms, counters %.3f (%u "
                                 "frames): MISMATCH\n", page, counted, (unsigned) sec.frames);
        } else {
            out += plat_snprintf(report + out, size - out, "verdict check: page 1's core 1 %.3f ms, counters %.3f: same\n",
                                 page, counted);
        }
        sCore1Test = 0;
    }
    plat_snprintf(report + out, size - out, "prof_verdict_test%s: %d wrong\n", broken ? " (broken on purpose)" : "",
                  wrong);
    return wrong;
}

/* The widest names for the term check */
static const char *term_check_obj_name(int bucket) {
    (void) bucket;
    return "a long object name";
}

/*
 * prof_term_check's part for DKR_PROF_VERDICT (rule K6: DKR_PROF_TERM_CHECK=2 makes page 1's verdict one column too
 * long, which must fail): page 1 in every case (over budget with every part over, spikes, held, a check gone wrong, a
 * load, the cores taking turns), with and without the vs usual row, for an Old 3DS with core 1, a New 3DS and an Old
 * 3DS without the split, with the widest numbers and each longest test run status, must fit 47 x 14 with nothing cut,
 * no row wrapped, and no row lost but the checks row and the next parts' top rows; CORES (no status) and the sorted
 * DRAW KINDS and OBJECTS with their footnote must fit with nothing lost. Returns the failures.
 */
int term_check_verdict(char *report, int size, int *used) {
    static char text[2048], fitted[TERM_LINES * 64 + 1], status[320];
    static VerdictRows r;
    static ProfDrawMix m;
    static ProfObjMix o;
    ProfSceneCounts sc;
    TermNumbers tn;
    VerdictNumbers v;
    int out = *used, failures = 0, which, console, c, usual, k, cases = 0, page;
    for (which = 0; port_autorun_longest_status(which, 0, status, (int) sizeof(status)); which++) {
        for (console = 0; console < 3; console++) {
            for (c = 0; c < 6; c++) {
                for (usual = 0; usual < 2; usual++) {
                    const char *row;
                    int rows = 0, bad = 0, at, result;
                    bzero(&v, sizeof(v));
                    v.partName[VP_GAME] = "game core";
                    v.partName[VP_CORE] = console == 1 ? "core 2" : "core 1";
                    v.partName[VP_GPU] = "GPU";
                    v.target = c == 1 || c == 2 ? 20 : 60; /* (20 fps: the widest spare, 50.0 ms) */
                    v.budget = 1000.0 / v.target;
                    v.fps = c == 1 ? 19.9 : c == 2 ? 20.0 : 99.9;
                    v.frames = c == 4 ? 0 : 60;
                    v.worst = v.hitches = v.loads = 9999;
                    v.onTime = 0;
                    v.checksWrong = c == 3 ? 9999 : 0;
                    v.firstWrong = "a check name thirty-three columns";
                    for (k = 0; k < VP_PARTS; k++) {
                        static const char *const sNames[VP_PARTS][3] = { { "logic", "build", "sound" },
                                                                         { "textures", "see-thru", "shadows" },
                                                                         { "lists", "fill", "copy" } };
                        int i;
                        v.busy[k] = c == 1 || c == 2 ? 0.0 : 999.9;
                        v.slowestPct[k] = c == 5 ? (k == 0 ? 59 : 41) : 100;
                        v.usualDelta[k] = -99.9;
                        for (i = 0; i < 3; i++) {
                            v.items[k][i] = (VerdictItem){ sNames[k][i], 99.9 };
                        }
                        v.itemCount[k] = 3;
                    }
                    if (console == 2) {
                        v.busy[VP_CORE] = -1.0;
                    }
                    v.usual = usual;
                    verdict_rows(&v, &r);
                    at = plat_snprintf(text, sizeof(text), "PROFILER 1/4 FROZEN  tap: page\n");
                    at += verdict_text(text + at, (int) sizeof(text) - at, &v);
                    plat_snprintf(text + at, sizeof(text) - at, "%s", status);
                    result = term_fit(text, fitted, (int) sizeof(fitted));
                    /* every row within 47 columns, at most 14, nothing cut */
                    for (row = fitted; *row != '\0';) {
                        const char *e = strchr(row, '\n');
                        char one[64];
                        plat_snprintf(one, sizeof(one), "%.*s", e != NULL ? (int) (e - row) : (int) strlen(row), row);
                        bad |= term_row_width(one) > TERM_COLS;
                        rows++;
                        row = e != NULL ? e + 1 : row + strlen(row);
                    }
                    bad |= rows > TERM_LINES || result >= 100;
                    /* each of page 1's rows on one row of its own (no wrap), and every row that may not give way there */
                    for (k = 0; k < VR_ROWS; k++) {
                        char want[66];
                        const char *f;
                        int found = 0;
                        size_t n;
                        if (r.row[k][0] == '\0') {
                            continue;
                        }
                        bad |= (int) strlen(r.row[k]) > (r.type[k] == BS_LINE_BAR ? 63 : TERM_COLS);
                        if (r.type[k] == TERM_DROPPABLE || r.type[k] == TERM_DROPPABLE_FIRST) {
                            continue;
                        }
                        if (r.type[k] != 0) {
                            plat_snprintf(want, sizeof(want), "%c%s", r.type[k], r.row[k]);
                        } else {
                            plat_snprintf(want, sizeof(want), "%s", r.row[k]);
                        }
                        n = strlen(want);
                        for (f = fitted; *f != '\0' && !found;) {
                            const char *e = strchr(f, '\n');
                            size_t len = e != NULL ? (size_t) (e - f) : strlen(f);
                            found = len == n && !text_differs_n(f, want, n);
                            f = e != NULL ? e + 1 : f + len;
                        }
                        bad |= !found;
                    }
                    cases++;
                    if (bad) {
                        failures++;
                        out += plat_snprintf(report + out, size - out,
                                             "prof_term_check: FAILED, page 1, status %d, %s, case %d%s:\n%s\n\n",
                                             which, console == 0 ? "Old 3DS" : console == 1 ? "New 3DS" : "Old 3DS (no split)",
                                             c, usual ? ", vs usual" : "", fitted);
                    }
                }
            }
        }
    }
    /* CORES (no status: nothing may give way), DRAW KINDS and OBJECTS sorted, with the widest numbers */
    bzero(&tn, sizeof(tn));
    tn.fps = 59.9;
    tn.cap = 60;
    tn.limit = "renderer core";
    tn.cores = 1;
    tn.coreGame = tn.coreRender = 999.9;
    tn.stallGame = tn.stallRender = 100;
    tn.soundCb = 99.9;
    tn.clockReads = 99999;
    tn.onTime = tn.late = tn.later = tn.idleGame = tn.idleRender = tn.idleCore1 = 100;
    tn.worst = tn.hitches = tn.draws = tn.loads = 9999;
    tn.tris = 99999;
    tn.steady = tn.logic = tn.scene = tn.sound = tn.tex = tn.waitGame = tn.waitRender = 99.9;
    tn.budget = 33.3;
    tn.game = tn.render = tn.gpu = tn.shared = 99.9;
    tn.corePage = 1;
    tn.period = tn.core1 = tn.core1Backend = tn.core1Sound = 99.9;
    bzero(&m, sizeof(m));
    m.frames = m.timedFrames = m.gameTimedFrames = 1;
    for (k = 0; k < PORT_DRAW_KINDS; k++) {
        m.kinds[k] = (ProfKindStats){ 999, 9999, 0, 99990000ULL, 0, 99900000ULL, 100, 100, 100, 100, 0.0f };
    }
    bzero(&sc, sizeof(sc));
    sc.frames = 1;
    sc.segments = sc.segmentsAllowed = sc.segmentsDrawn = sc.objects = sc.objectsDrawn = 999;
    bzero(&o, sizeof(o));
    o.frames = o.timedFrames = o.renderTimedFrames = 1;
    for (k = 0; k < PROF_OBJ_BUCKETS; k++) {
        o.objs[k] = (ProfObjStats){ 999, 999, 99999, 99990000ULL, 99990000ULL, 99990000ULL };
    }
    for (console = 0; console < VP_PARTS; console++) {
        bzero(&v, sizeof(v));
        v.partName[VP_GAME] = "game core";
        v.partName[VP_CORE] = "core 1";
        v.partName[VP_GPU] = "GPU";
        v.target = 60;
        v.budget = 1000.0 / 60.0;
        v.busy[console] = 99.9; /* (each part the limit in turn: each sort key) */
        for (page = 1; page < 4; page++) {
            int rows = 1, bad = 0, result;
            const char *f;
            term_page_text(text, (int) sizeof(text), page, 1, &v, &tn, &m, &sc, &o, term_check_obj_name, status);
            result = term_fit(text, fitted, (int) sizeof(fitted));
            for (f = fitted; *f != '\0'; f++) {
                rows += *f == '\n';
            }
            for (f = fitted; *f != '\0';) {
                const char *e = strchr(f, '\n');
                char one[64];
                plat_snprintf(one, sizeof(one), "%.*s", e != NULL ? (int) (e - f) : (int) strlen(f), f);
                bad |= term_row_width(one) > TERM_COLS;
                f = e != NULL ? e + 1 : f + strlen(f);
            }
            bad |= rows > TERM_LINES || result != 0;
            cases++;
            if (bad) {
                failures++;
                out += plat_snprintf(report + out, size - out, "prof_term_check: FAILED, page %d, limit %d:\n%s\n\n",
                                     page + 1, console, fitted);
            }
        }
    }
    out += plat_snprintf(report + out, size - out, "prof_term_check: DKR_PROF_VERDICT, %d pages checked, %d failed%s\n",
                         cases, failures, sTermBreak ? " (page 1's verdict one column too long on purpose)" : "");
    *used = out;
    return failures;
}

void prof_unison_map(char *cells, int size) {
    static const char *const sGameNames[4] = { "build", "slot wait", "retrace hold", "loop top" };
    static const char *const sBackNames[4] = { "own", "sound", "record wait", "between" };
    unsigned long long back[GFX_SPLIT_UNI_COUNT], game[4], core1[4], sound1;
    unsigned int backFrames;
    u32 rendered = sRenderedFrames - sUniRenderedAt;
    double n0, n1, period0, period1, busy0, busy1, gpuWait, screenWait, sound1Ms;
    long long outside0, outside1;
    s32 k, at = 0, check, drop0 = -1, drop1 = -1, agree0, agree1;
    sUniLine[0] = '\0';
    if (!unison_on() || sUniFrames == 0) {
        plat_snprintf(cells, size, ",umap,-,-,-,-,-,-,-,-");
        return;
    }
    backFrames = gfx_split_unison(back) - sUniBackendFramesAt;
    for (k = 0; k < GFX_SPLIT_UNI_COUNT; k++) {
        back[k] -= sUniBackendAt[k];
    }
    sound1 = gPortSoundCore1Ns - sUniSound1At;
    n0 = sUniFrames;
    n1 = backFrames;
    period0 = sUniUs[UNI_PERIOD] / 1e3 / n0;
    busy0 = (sUniUs[UNI_OWN] + sUniUs[UNI_OTHER]) / 1e3 / n0;
    game[0] = sUniUs[UNI_BUILD];
    game[1] = sUniUs[UNI_SLOT];
    game[2] = sUniUs[UNI_HOLD];
    game[3] = sUniUs[UNI_TOP];
    at += plat_snprintf(sUniLine + at, sizeof(sUniLine) - at,
                        "idle map (ms a frame): core 0 period %.2f, busy %.2f (game %.2f, walk and others %.2f), idle "
                        "%.2f; game thread:",
                        period0, busy0, sUniUs[UNI_OWN] / 1e3 / n0, sUniUs[UNI_OTHER] / 1e3 / n0,
                        period0 > busy0 ? period0 - busy0 : 0.0);
    for (k = 0; k < 4; k++) {
        at += plat_snprintf(sUniLine + at, sizeof(sUniLine) - at, "%s %s %.2f", k ? "," : "", sGameNames[k],
                            game[k] / 1e3 / n0);
    }
    gpuWait = rendered ? (sPartNs[PROF_PART_END_GPU_WAIT] - sUniPartAt[0]) / 1e6 / rendered : 0.0;
    screenWait = rendered ? (sPartNs[PROF_PART_PRESENT_WAIT] - sUniPartAt[1]) / 1e6 / rendered : 0.0;
    sound1Ms = sound1 / 1e6 / n0;
    if (backFrames > 0) {
        for (k = 0; k < 4; k++) {
            core1[k] = back[GFX_SPLIT_UNI_OWN + k];
        }
        period1 = back[GFX_SPLIT_UNI_PERIOD] / 1e6 / n1;
        busy1 = back[GFX_SPLIT_UNI_OWN] / 1e6 / n1 + sound1Ms;
        at += plat_snprintf(sUniLine + at, sizeof(sUniLine) - at,
                            "; core 1 period %.2f, busy %.2f (backend %.2f of which GPU wait %.2f and screen "
                            "wait %.2f, sound callback %.2f), idle %.2f; backend:",
                            period1, busy1, back[GFX_SPLIT_UNI_OWN] / 1e6 / n1, gpuWait, screenWait, sound1Ms,
                            period1 > busy1 ? period1 - busy1 : 0.0);
        for (k = 0; k < 4; k++) {
            at += plat_snprintf(sUniLine + at, sizeof(sUniLine) - at, "%s %s %.2f", k ? "," : "", sBackNames[k],
                                core1[k] / 1e6 / n1);
        }
    } else {
        period1 = busy1 = 0.0;
        at += plat_snprintf(sUniLine + at, sizeof(sUniLine) - at, "; core 1: no backend frames (one-core renderer)");
    }
    at += plat_snprintf(sUniLine + at, sizeof(sUniLine) - at, "; GPU busy %.2f, idle %.2f",
                        sUniUs[UNI_GPU] / 1e3 / n0,
                        period0 > sUniUs[UNI_GPU] / 1e3 / n0 ? period0 - sUniUs[UNI_GPU] / 1e3 / n0 : 0.0);
    check = plat_switch("DKR_UNISON_MAP_CHECK", 1);
    if (check != 0) {
        if (check == 2) { // Broken on purpose (rule K6): each core's largest part left out
            drop0 = gfx_frame_parts_largest(game, 4);
            drop1 = gfx_frame_parts_largest(core1, 4);
        }
        agree0 = gfx_frame_parts_agree(sUniUs[UNI_PERIOD], game, 4, drop0,
                                       (unsigned long long) GFX_FRAME_PARTS_FLOOR_US * sUniFrames, &outside0);
        agree1 = backFrames == 0 ||
                 gfx_frame_parts_agree(back[GFX_SPLIT_UNI_PERIOD], core1, 4, drop1,
                                       (unsigned long long) GFX_FRAME_PARTS_FLOOR_US * 1000ULL * backFrames, &outside1);
        if (backFrames == 0) {
            outside1 = 0;
        }
        plat_check_report("idle map", !(agree0 && agree1)); // Once a race: the results' chk columns
        at += plat_snprintf(sUniLine + at, sizeof(sUniLine) - at,
                            "; check%s: core 0 %.3f, core 1 %.3f ms a frame outside the parts, %s",
                            check == 2 ? " (broken on purpose)" : "", outside0 / 1e3 / n0,
                            backFrames ? outside1 / 1e6 / n1 : 0.0, agree0 && agree1 ? "ok" : "WRONG");
    }
    plat_snprintf(cells, size, ",umap,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f", period0, busy0,
                  period0 > busy0 ? period0 - busy0 : 0.0, busy1, period1 > busy1 ? period1 - busy1 : 0.0,
                  backFrames ? back[GFX_SPLIT_UNI_RECORD_WAIT] / 1e6 / n1 : 0.0, sUniUs[UNI_GPU] / 1e3 / n0,
                  period0 > sUniUs[UNI_GPU] / 1e3 / n0 ? period0 - sUniUs[UNI_GPU] / 1e3 / n0 : 0.0);
}

int prof_core_breakdown(char *out, int size) {
    u32 secFrames = sSecRunFrames - sCoreSecFramesStart, rendered = sRenderedFrames - sCoreRenderedStart;
    double part[PROF_PART_COUNT];
    s32 length = 0, k, n;
    for (k = 0; k < PROF_PART_COUNT; k++) {
        part[k] = rendered ? (sPartNs[k] - sCorePartStart[k]) / 1e6 / rendered : 0.0;
    }
    if (secFrames > 0) {
        length += plat_snprintf(out + length, size - length, "game core sections (ms a frame; [walk/sound inside]):");
        for (k = 0, n = 0; k < PORT_SEC_COUNT && length < size; k++) {
            double ms = (sSecRunNs[k] - sCoreSecStart[k]) / 1e6 / secFrames;
            double other = (sSecRunOtherNs[k] - sCoreSecOtherStart[k]) / 1e6 / secFrames;
            if (ms < 0.05) {
                continue;
            }
            length += plat_snprintf(out + length, size - length, "%s %s %.2f", n++ ? "," : "", sSecNames[k], ms);
            if (other >= 0.05 && length < size) {
                length += plat_snprintf(out + length, size - length, " [%.2f]", other);
            }
        }
    } else {
        length += plat_snprintf(out, size, "game core sections: not timed (lean profiling)");
    }
    if (length < size && sSecPmuRunFrames != sCoreSecPmuFramesStart) {
        /* P61 M1: the CPU counters per section (DKR_PMU) */
        unsigned long long sum[PORT_SEC_COUNT][3];
        char line[600];
        s32 i;
        for (k = 0; k < PORT_SEC_COUNT; k++) {
            for (i = 0; i < 3; i++) {
                sum[k][i] = sSecPmuRun[k][i] - sCoreSecPmuStart[k][i];
            }
        }
        if (sec_pmu_format(sum, sSecPmuRunFrames - sCoreSecPmuFramesStart, line, sizeof(line)) > 0) {
            length += plat_snprintf(out + length, size - length, "; game core sections (PMU %d, %s a frame): %s",
                                    (int) sSecPmuKind, sec_pmu_kind_name(sSecPmuKind), line);
        }
    }
    if (length < size - 2) {
        /* P87: the walk by frame of 8 (DKR_WALK_BY8) */
        s32 at = length;
        length += plat_snprintf(out + length, size - length, "; ");
        if (gfx_walk_by8(1, out + length, size - length) == 0) {
            length = at;
            out[length] = '\0';
        } else {
            length += (s32) strlen(out + length);
        }
    }
    if (length < size - 2) {
        /* P61 M2: the walk's steps (DKR_WALK_STEPS), all kinds */
        s32 at = length;
        length += plat_snprintf(out + length, size - length, "; ");
        if (gfx_walk_steps(1, out + length, size - length) == 0) {
            length = at;
            out[length] = '\0';
        } else {
            length += (s32) strlen(out + length);
        }
    }
    if (length < size && part[PROF_PART_WALK_COMMANDS] + part[PROF_PART_WALK_VERTICES] + part[PROF_PART_WALK_TRIANGLES] > 0.0) {
        length += plat_snprintf(out + length, size - length,
                                "; walk parts (ms a frame): commands %.2f, matrices %.2f, vertices %.2f, triangles %.2f, "
                                "rectangles %.2f, draw state %.2f, texture lookups %.2f, frame end %.2f",
                                part[PROF_PART_WALK_COMMANDS], part[PROF_PART_WALK_MATRICES],
                                part[PROF_PART_WALK_VERTICES], part[PROF_PART_WALK_TRIANGLES],
                                part[PROF_PART_WALK_RECTS], part[PROF_PART_WALK_DRAWSTATE],
                                part[PROF_PART_WALK_TEXTURES], part[PROF_PART_WALK_FRAMEEND]);
    }
    if (length < size && part[PROF_PART_BACKEND] > 0.0) {
        length += plat_snprintf(out + length, size - length,
                                "; draw parts (ms a frame): draws %.2f (clipping %.2f, GPU settings %.2f of which "
                                "written twice %.2f, vertex/index writes %.2f)",
                                part[PROF_PART_BACKEND], part[PROF_PART_CLIP], part[PROF_PART_STATE],
                                part[PROF_PART_STATE_TWICE], part[PROF_PART_WRITE]);
    }
    if (length < size) {
        length += plat_snprintf(out + length, size - length, "; frame end waits: GPU %.2f, screen %.2f",
                                part[PROF_PART_END_GPU_WAIT], part[PROF_PART_PRESENT_WAIT]);
    }
    if (length < size - 2) {
        /* P54 2b-A: the renderer core's time by record type (DKR_BACKEND_MIX) */
        s32 at = length;
        length += plat_snprintf(out + length, size - length, "; ");
        if (gfx_split_backend_mix(1, out + length, size - length) == 0) {
            length = at;
            out[length] = '\0';
        } else {
            length += (s32) strlen(out + length);
        }
    }
    if (length < size - 2) {
        /* P57 E: the frame start/end bucket's parts and their check (DKR_FRAME_PARTS) */
        s32 at = length;
        length += plat_snprintf(out + length, size - length, "; ");
        if (gfx_split_frame_parts(1, out + length, size - length) == 0) {
            length = at;
            out[length] = '\0';
        } else {
            length += (s32) strlen(out + length);
        }
    }
    if (length < size - 2 && sCoreFrames > 0 && sCore1SumUs > 0) {
        /* P73: core 1's busy time with the sound callback (DKR_NDSP_CORE 1 puts it there) */
        length += plat_snprintf(out + length, size - length,
                                "; core 1 busy with the sound callback (ms a frame): mean %.2f, worst %.2f (backend alone "
                                "worst %.2f)",
                                sCore1SumUs / 1000.0 / sCoreFrames, sCore1WorstUs / 1000.0, sCoreBackendWorstUs / 1000.0);
    }
    if (length < size - 2) {
        /* P73: the sound callback's cores, hand-overs and the DSP's dropped frames */
        s32 at = length;
        length += plat_snprintf(out + length, size - length, "; ");
        if (plat_audio_callback_line(0, out + length, size - length) == 0) {
            length = at;
            out[length] = '\0';
        } else {
            length += (s32) strlen(out + length);
        }
    }
    if (length < size - 2) {
        /* P75 U3: the frame governor (remote share, sound bias) and the sound callback's reasons (DKR_NDSP_CORE 2) */
        s32 at = length;
        length += plat_snprintf(out + length, size - length, "; ");
        if (gfx_governor_line(0, out + length, size - length) == 0) {
            length = at;
            out[length] = '\0';
        } else {
            length += (s32) strlen(out + length);
        }
    }
    if (length < size - 2) {
        /* P74 (DKR_LATE_PARTS): the late section's parts and their check */
        s32 at = length;
        length += plat_snprintf(out + length, size - length, "; ");
        if (late_parts_window(0, out + length, size - length) == 0) {
            length = at;
            out[length] = '\0';
        } else {
            length += (s32) strlen(out + length);
        }
    }
    if (length < size - 2) {
        /* P74 (DKR_SHADOW_COUNT): shadows generated, ground triangles searched and clipped, search vs clip ms */
        s32 at = length;
        length += plat_snprintf(out + length, size - length, "; ");
        if (shadow_count_window(0, out + length, size - length) == 0) {
            length = at;
            out[length] = '\0';
        } else {
            length += (s32) strlen(out + length);
        }
    }
    if (length < size - 2 && sUniLine[0] != '\0') {
        /* P75 U1: the idle map (prof_unison_map, made at the race's end before its checks were taken) */
        length += plat_snprintf(out + length, size - length, "; %s", sUniLine);
        sUniLine[0] = '\0';
    }
    if (length < size - 2) {
        /* P57 E step 2: the frame start/end cuts and their checks (DKR_FE_*), when one is on */
        s32 at = length;
        length += plat_snprintf(out + length, size - length, "; ");
        if (gfx_split_frame_cuts(1, out + length, size - length) == 0) {
            length = at;
            out[length] = '\0';
        } else {
            length += (s32) strlen(out + length);
        }
    }
    return length < size ? length : size - 1;
}

/* The flight recorder's row for the frame just ended: the game thread's stages, and what the renderer, the GPU and
 * the sound did since the row before (from the running totals). */
static void record_frame(u32 periodUs, u32 buildUs, int updateRate, unsigned long long now) {
    static u32 sLastTotalUs[PROF_STAGE_COUNT], sLastCounters[PROF_COUNTER_COUNT];
    u32 totals[PROF_STAGE_COUNT], counters[PROF_COUNTER_COUNT];
    u32 logicUs = (u32) ((sLogicNs - sLogicOtherNs) / 1000), sharedUs = (u32) (sFrameSharedNs / 1000);
    RecFrame row;
    s32 i;

    for (i = 0; i < PROF_STAGE_COUNT; i++) {
        totals[i] = sTotalUs[i];
    }
    for (i = 0; i < PROF_COUNTER_COUNT; i++) {
        counters[i] = sCounters[i];
    }
    bzero(&row, sizeof(row));
    row.periodUs = periodUs;
    row.logicUs = logicUs;
    row.sceneUs = buildUs > logicUs + sharedUs ? buildUs - logicUs - sharedUs : 0;
    row.sharedUs = sharedUs;
    row.renderWaitUs = (u32) ((sMarkNs[PROF_MARK_WAITED] - sMarkNs[PROF_MARK_BUILT]) / 1000);
    row.vsyncUs = (u32) ((now - sMarkNs[PROF_MARK_WAITED]) / 1000);
    row.rdpUs = totals[PROF_RDP] - sLastTotalUs[PROF_RDP];
    row.texUs = totals[PROF_TEXTURE] - sLastTotalUs[PROF_TEXTURE];
    row.gpuUs = totals[PROF_GPU_DRAW] - sLastTotalUs[PROF_GPU_DRAW];
    row.gpuWaitUs = totals[PROF_GPU_WAIT] - sLastTotalUs[PROF_GPU_WAIT];
    row.audioUs = totals[PROF_AUDIO] - sLastTotalUs[PROF_AUDIO];
    row.tris = counters[PROF_TRIANGLES] - sLastCounters[PROF_TRIANGLES];
    row.draws = (unsigned short) (counters[PROF_DRAWS] - sLastCounters[PROF_DRAWS]);
    row.texDecodes = (unsigned short) (counters[PROF_TEXTURE_UPLOADS] - sLastCounters[PROF_TEXTURE_UPLOADS]);
    row.rate = (signed char) updateRate;
    row.flags = prof_enabled() ? REC_FLAG_PROFILER : 0;
    for (i = 0; i < PROF_STAGE_COUNT; i++) {
        sLastTotalUs[i] = totals[i];
    }
    for (i = 0; i < PROF_COUNTER_COUNT; i++) {
        sLastCounters[i] = counters[i];
    }
    {
        unsigned long long other = sec_other_now(now);
        sDetailOther = other > sDetailOtherLast ? other - sDetailOtherLast : 0;
        sDetailOtherLast = other;
    }
    core_frame(row.logicUs + row.sceneUs, row.rdpUs + row.texUs, row.gpuUs, now, periodUs, buildUs, row.renderWaitUs,
               row.vsyncUs);
    rec_game_frame(&row);
    {
        static u32 sFlipFrames;
        s32 every = page_flip_every();
        if (every > 0 && sOverlayShown && ++sFlipFrames >= (u32) every) {
            sFlipFrames = 0;
            prof_monitor_tap(0, BS_GRAPH_BOTTOM); /* a tap under the graph: the next page */
        }
    }
    if (sMonDirty && sOverlayShown) {
        // A tap on the monitor: show it now rather than at the next second.
        sMonDirty = FALSE;
        show_monitor_page();
    }
}

void prof_game_mark(int mark, int updateRate) {
    unsigned long long now;
    s32 w, shown = prof_enabled();

    if (!shown && sGameThreadOn == 2) {
        // Turned off: clear the readout, and start its window afresh if it is turned on again.
        sGameThreadOn = TRUE;
        sWindows[PROF_WINDOW_OVERLAY].startNs = 0;
        sOverlayShown = FALSE;
        plat_overlay_graph(NULL, NULL, 0);
        plat_overlay_show("");
    }
    if (!sGameThreadOn) {
        // The first frame: start at its top, so no stage is timed from a stale mark.
        if (mark != PROF_MARK_LOOP_START) {
            return;
        }
        sGameThreadOn = TRUE;
    }
    now = plat_time_ns();
    sMarkNs[mark] = now;
    switch (mark) {
        case PROF_MARK_LOOP_START:
            // P56 K2 (DKR_PMU): the game's core counted once a game frame, here (everything it ran in the frame).
            if (__builtin_expect(plat_pmu_on() != 0, 0)) {
                plat_pmu_frame(PLAT_PMU_GAME);
            }
            plat_vfp_frame("game"); // P60 A2: logs the VFP mode once; DKR_VFP_RUNFAST
            sLogicNs = 0;
            sSharedOn = plat_switch("DKR_PROF_SHARED_CORE", 1) != 0;
            sLogicOtherNs = 0;
            sOtherAtLoopNs = sSharedOn ? shared_core_now(now) : 0;
            sKindNow = PORT_DRAW_OTHER;
            sObjNow = PROF_OBJ_NONE;
            sGameFrameCount++;
            gPortPmuTurns = plat_switch("DKR_PMU_SECTIONS", 0);
            sGameTimed = prof_enabled() && !gPortPmuTurns && (!plat_old_3ds() || sGameFrameCount % 8 == 0);
            sGameTimedFrames += sGameTimed;
            sKindStartNs = sGameTimed ? now : 0;
            sKindCores = sGameTimed && sSharedOn && port_prof_cores();
            sKindOtherNs = sKindCores ? shared_core_now(now) : 0;
            if (sSecStartNs != 0) {
                port_game_section(PORT_SEC_TOP); // The last frame's code after its end
                sec_frame_done();
            }
            if (__builtin_expect(sTurn >= 0, 0)) {
                turn_frame_done();
            }
            // P61 M1: this frame's sections counted too (timed frames with DKR_PMU on).
            sSecPmuKind = sGameTimed && !prof_lean_now() ? plat_pmu_on() : 0;
            sSecPmuHave = sSecPmuKind != 0;
            if (__builtin_expect(sSecPmuHave, 0)) {
                plat_pmu_sample(&sSecPmuLast);
                sSecPmuFrames++;
                sSecPmuRunFrames++;
            } else if (__builtin_expect(gPortPmuTurns, 0)) {
                turn_frame_start();
            }
            sSecStartNs = prof_enabled() && !prof_lean_now() ? now : 0;
            sSecOtherLast = sec_other_now(now);
            sSecNow = PORT_SEC_TOP;
            sSecFrames += sSecStartNs != 0;
            sSecRunFrames += sSecStartNs != 0;
            sOtherAtStartNs = sKindBuildNs[PORT_DRAW_OTHER];
            break;
        case PROF_MARK_BUILT: {
            unsigned long long build = now - sMarkNs[PROF_MARK_LOOP_START];
            sBuildUs = (u32) (build / 1000);
            port_game_section(PORT_SEC_RWAIT);
            if (sKindStartNs != 0) {
                // The last kind ends here; the logic ran under "menus/other" and is shown apart.
                unsigned long long other;
                port_draw_kind_game(PORT_DRAW_OTHER, -1);
                other = sKindBuildNs[PORT_DRAW_OTHER];
                other -= other >= sOtherAtStartNs ? sOtherAtStartNs : 0; // (A take may have emptied it since.)
                {
                    /* with the walk already taken out of the kinds (sKindCores), only the logic's own time is */
                    unsigned long long logic = sLogicNs;
                    if (sKindCores) {
                        logic -= sLogicOtherNs < logic ? sLogicOtherNs : logic;
                    }
                    sKindBuildNs[PORT_DRAW_OTHER] -= other > logic ? logic : other;
                }
                sKindStartNs = 0;
            }
            if (sSharedOn) {
                // Other threads' time on the game's core during the build, taken out of logic (what landed inside
                // its windows) and scene (the rest), and shown apart.
                unsigned long long other = shared_core_now(now), logicOther = sLogicOtherNs, logic, scene;
                other = other > sOtherAtLoopNs ? other - sOtherAtLoopNs : 0;
                other = other < build ? other : build;
                logicOther = logicOther < sLogicNs ? logicOther : sLogicNs;
                logicOther = logicOther < other ? logicOther : other;
                logic = sLogicNs - logicOther;
                scene = build > sLogicNs + (other - logicOther) ? build - sLogicNs - (other - logicOther) : 0;
                prof_add(PROF_LOGIC, logic);
                prof_add(PROF_SCENE, scene);
                prof_add(PROF_SHARED_CORE, other);
                sFrameSharedNs = other;
                sLogicOtherNs = logicOther; // (record_frame's logic: the game's own)
            } else {
                prof_add(PROF_LOGIC, sLogicNs);
                prof_add(PROF_SCENE, build > sLogicNs ? build - sLogicNs : 0);
                sFrameSharedNs = 0;
                sLogicOtherNs = 0;
            }
            for (w = 0; w < PROF_WINDOW_COUNT; w++) {
                if (build / 1000 > sWindows[w].worstBuildUs) {
                    sWindows[w].worstBuildUs = (u32) (build / 1000);
                }
            }
            if (sOverlayDue) {
                // v32: the once-a-second readout (and every 4th second's log lines, ~8 ms on an Old 3DS: the slowest
                // frame of every bench #456 log, and 8 of its 12 game-thread hitches) here, with the frame built: the
                // game's core would only wait for the screen now (13 ms on average on an Old 3DS).
                sOverlayDue = 0;
                port_game_section(PORT_SEC_PROFILER);
                show_overlay();
                port_game_section(PORT_SEC_RWAIT);
                sMarkNs[PROF_MARK_BUILT] = plat_time_ns(); // The waits after it are timed without it
            } else if (sLogStep != 0) {
                port_game_section(PORT_SEC_PROFILER);
                log_rest(sLogStep);
                sLogStep = sLogStep == 1 ? 2 : 0;
                port_game_section(PORT_SEC_RWAIT);
                sMarkNs[PROF_MARK_BUILT] = plat_time_ns();
            }
            break;
        }
        case PROF_MARK_WAITED:
            port_game_section(PORT_SEC_VSYNC);
            prof_add(PROF_FRAME_WAIT, now - sMarkNs[PROF_MARK_BUILT]);
            break;
        case PROF_MARK_END: {
            u32 periodUs = sLastFrameEndNs ? (u32) ((now - sLastFrameEndNs) / 1000) : 0;
            // U1: the loop's top, from the last frame's end mark to this frame's start
            sUniTopUs = sLastFrameEndNs && sMarkNs[PROF_MARK_LOOP_START] > sLastFrameEndNs
                            ? (u32) ((sMarkNs[PROF_MARK_LOOP_START] - sLastFrameEndNs) / 1000)
                            : 0;
            prof_add(PROF_VSYNC, now - sMarkNs[PROF_MARK_WAITED]);
            port_game_section(PORT_SEC_END_LOD);
            sLastFrameEndNs = now;
            sGameFrames++;
            if (updateRate < 0) {
                updateRate = 0;
            }
            if (updateRate >= PROF_RATE_BUCKETS) {
                updateRate = PROF_RATE_BUCKETS - 1;
            }
            for (w = 0; w < PROF_WINDOW_COUNT; w++) {
                Window *win = &sWindows[w];
                win->rateFrames[updateRate]++;
                if (periodUs > win->worstFrameUs) {
                    win->worstFrameUs = periodUs;
                }
                if (periodUs > 50000) {
                    win->hitches++;
                }
                if (periodUs != 0) {
                    win->periodBins[periodUs / PERIOD_BIN_US < PERIOD_BINS ? periodUs / PERIOD_BIN_US : PERIOD_BINS - 1]++;
                    u32 pace = periodUs < PACED_60_US ? 0 : periodUs < PACED_30_US ? 1 : periodUs < PACED_20_US ? 2 : 3;
                    win->pacedFrames[pace]++;
                    if (win->lastPeriodUs != 0) {
                        win->jitterSumUs += periodUs > win->lastPeriodUs ? periodUs - win->lastPeriodUs
                                                                         : win->lastPeriodUs - periodUs;
                        win->jitterCount++;
                    }
                    if (win->lastPace != 0xFF && pace != win->lastPace) {
                        win->paceChanges++;
                    }
                    win->lastPeriodUs = periodUs;
                    win->lastPace = pace;
                }
            }
            record_frame(periodUs, sBuildUs, updateRate, now);
            if (!shown) {
                break;
            }
            sGameThreadOn = 2; // The readout is in use.
            if (sWindows[PROF_WINDOW_OVERLAY].startNs == 0) {
                prof_window_start(PROF_WINDOW_OVERLAY);
            } else if (now - sWindows[PROF_WINDOW_OVERLAY].startNs >= 1000000000ULL && !sOverlayDue) {
                if (sIdleLog < 0 || (sGameFrames & 0xFF) == 0) {
                    sIdleLog = plat_switch("DKR_PROF_IDLE_LOG", plat_old_3ds()) != 0; // The bench may change it
                }
                if (sIdleLog) {
                    sOverlayDue = 1; // At the next frame's BUILT mark
                } else {
                    show_overlay();
                }
            }
            break;
        }
    }
}
