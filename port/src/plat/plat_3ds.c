/* Nintendo 3DS (libctru) implementation of the platform layer. */
#include "plat.h"
#include "recorder.h"
#include "profile.h"
#include "bottom_screen.h"
#include "screen_home.h"
#include "setup_screen.h"
#include "settings.h"

#include <3ds.h>
#include <malloc.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void plat_log_drain(void);
extern u32 __ctru_heap_size;
extern void (*__system_retAddr)(void);

/*
 * All emulated N64 threads run on the application core so that, like on the N64, only one of them executes
 * at any time and a higher priority thread preempts a lower priority one as soon as it becomes ready.
 * 3DS thread priorities run from 0x18 (highest) to 0x3F (lowest), and the main thread normally sits at 0x30.
 */
#define PRIO_HARDWARE 0x19
#define PRIO_RCP 0x1A
/* The sound on the system core: below the system's services there (see plat_init). */
#define PRIO_SYSCORE_AUDIO 0x30
/* The renderer on an Old 3DS's system core: below the system's services there too. */
#define PRIO_SYSCORE_RCP 0x30
#define PRIO_GAME_HIGHEST 0x1B
#define PRIO_GAME_LOWEST 0x3F

struct PlatThread {
    Thread handle;
    PlatThreadFunc func;
    void *arg;
    const char *name;
};

static PlatThread *volatile sSplitBackend; // The two-core renderer's second thread (PLAT_THREAD_RCP2), once made
static int sSplitBackendPrio;
static int sSplitBackendOnGameCore;
static int split_backend_prio(void);

struct PlatSem {
    LightSemaphore sem;
};

static LightLock sKernelLock;
static LightLock sIntLock;
static __thread void *sCurrentOsThread;
static int sRcpCore;
static int sAudioCore;
static int sSyscoreShare; // The system core's share lent to the renderer (percent), when it runs there.
/* Set while the renderer has given that share back (5%: HOME menu, sleep, a network hold such as the results send,
 * plat_3ds_quit_point), so the sound callback's helper is not used meanwhile (plat_3ds_syscore_share reads 0). */
static volatile int sSyscoreAway;
static LightLock sConsoleLock;
/* v30 (DKR_BS_COPY_LOCK, default 1; 0 = old): the screen thread copies its picture to the framebuffer under a lock
 * of its own, so the game thread's HUD and menu updates (which take sConsoleLock) never wait for a copy and cache
 * flush done by that low-priority thread, which the walk can hold off for a whole frame on an Old 3DS. */
static LightLock sCopyLock;
static int sCopyLockOn = -1;
static int sNew3DS;

static void watchdog_start(void);

static int prio_from_n64(int n64Priority) {
    int prio;
    // N64 priorities: 0 (idle) to 255 (max). The game itself uses 0..150 plus a couple of OS threads at 254/255.
    if (n64Priority >= 150) {
        return PRIO_GAME_HIGHEST;
    }
    // Above the game's main thread (10) are its audio manager (12) and scheduler (13). When the renderer shares their
    // core (an Old 3DS with the renderer on the game's core) it held them up for a whole display list walk (~30 ms
    // there): the sound's small lead over the output ran out, and the audio manager then makes its frames up to 15%
    // longer to catch up, which played the music fast. Both run briefly once a frame, so there they go above the
    // renderer (DKR_SOUND_ABOVE_RENDERER=0 = old).
    if (n64Priority > 10 && sRcpCore == 0 && plat_switch("DKR_SOUND_ABOVE_RENDERER", 1)) {
        return PRIO_HARDWARE;
    }
    prio = PRIO_GAME_LOWEST - n64Priority;
    if (prio < PRIO_GAME_HIGHEST + 1) {
        prio = PRIO_GAME_HIGHEST + 1;
    }
    return prio;
}

void plat_init(void) {
    bool isNew3DS = false;

    LightLock_Init(&sKernelLock);
    LightLock_Init(&sIntLock);

    // On a New 3DS the extra cores are free for us, so the emulated RCP gets a core of its own.
    // DKR_SINGLE_CORE=1 keeps everything on the application core, as on an Old 3DS.
    APT_CheckNew3DS(&isNew3DS);
    sNew3DS = isNew3DS;
    if (isNew3DS) {
        osSetSpeedupEnable(true);
    }
    sRcpCore = (isNew3DS && plat_getenv("DKR_SINGLE_CORE") == NULL) ? 2 : 0;
    // An Old 3DS has no core of its own to give the renderer, but the system core lends an application a share of
    // its time. The Tools page's "Old 3DS renderer" setting (or DKR_O3DS_RENDER=0-3) moves the renderer there with
    // a share of 30, 50 or 80 percent (roadmap O8): it takes the renderer's ~32 ms off the game's core. The system's
    // own services, the GPU's among them, slow down as the share grows, so it is a bench setting for now.
    if (!isNew3DS && plat_getenv("DKR_SINGLE_CORE") == NULL) {
        static const int sShares[4] = { 0, 30, 50, 80 };
        const char *env = plat_getenv("DKR_O3DS_RENDER");
        int mode = env != NULL ? atoi(env) : settings_get("o3ds_render", 0);
        if (mode > 0 && mode < 4) {
            Result res = APT_SetAppCpuTimeLimit(sShares[mode]);
            plat_log("system core time limit %d%%: %s (0x%08lX)", sShares[mode], R_SUCCEEDED(res) ? "ok" : "failed",
                     (unsigned long) res);
            if (R_SUCCEEDED(res)) {
                sRcpCore = 1;
                sSyscoreShare = sShares[mode];
            }
        }
    }
    plat_status("%s, renderer on core %d", isNew3DS ? "New 3DS" : "Old 3DS", sRcpCore);
    // The scheduler cannot start the next frame while an audio task is running, so audio tasks must finish quickly:
    // they run next to the renderer, at a higher priority than it. The Sound page's "Mixing core" setting can move
    // them to the system core instead (roadmap P9), which only gives an application a share of its time (at the
    // default share they took several times longer), so the share is raised first (DKR_SYSCORE_LIMIT, percent).
    // The system's own services, the GPU's among them, run there too: at the renderer's priority the sound held
    // them up and frame times doubled (bug report #78), so there it runs below them (DKR_SYSCORE_PRIO).
    // With the renderer on the system core the sound stays on the game's core (the DSP voices barely use it).
    // On an Old 3DS it moves the audio task (the DSP voices' event work) at a 50% share by default. The game's audio
    // manager (n64thread4) stays on core 0: the N64 OS emulation (os_core.c) relies on every game thread sharing one
    // core with strict priorities, and the sound lists it edits are shared with the game thread.
    sAudioCore = sRcpCore == 1 ? 0 : sRcpCore;
    if (sRcpCore != 1 && settings_get("sound_core", 0) && plat_getenv("DKR_SINGLE_CORE") == NULL) {
        const char *env = plat_getenv("DKR_SYSCORE_LIMIT");
        int limit = env != NULL ? atoi(env) : isNew3DS ? 80 : 50;
        Result res = APT_SetAppCpuTimeLimit(limit);
        if (R_SUCCEEDED(res)) {
            sAudioCore = 1;
        }
        plat_log("system core time limit %d%%: %s (0x%08lX)", limit, R_SUCCEEDED(res) ? "ok" : "failed",
                 (unsigned long) res);
    }
    plat_status("Sound mixed on core %d", sAudioCore);
    watchdog_start();
    {
        // citro3d is set up (and the GPU self test run) on the main thread, as in SM64's 3DS port.
        extern void gfxb_init(void);
        gfxb_init();
    }
}

/*
 * With DKR_PROFILE set, a lowest priority thread on the application core measures how much time is left over.
 * It spins in short slices and counts how long each slice took. On a New 3DS a second one does the same on the
 * renderer's core: the game core is nearly always idle there, since the renderer and the sound run elsewhere.
 */
static volatile unsigned long long sIdleNs, sRenderIdleNs;

static void idle_meter(void *arg) {
    volatile unsigned long long *counter = arg;
    for (;;) {
        unsigned long long start = plat_time_ns(), now;
        do {
            now = plat_time_ns();
        } while (now - start < 200000ULL);
        // A slice that took much longer than 0.2ms means higher priority threads ran in between.
        *counter += 200000ULL;
    }
}

static void start_idle_meters(void) {
    static int sStarted;
    if (!sStarted) {
        sStarted = 1;
        threadCreate(idle_meter, (void *) &sIdleNs, 4096, 0x3F, 0, true);
        // Not on the system core: spinning there would use up the time it lends the renderer.
        if (sRcpCore > 1) {
            threadCreate(idle_meter, (void *) &sRenderIdleNs, 4096, 0x3F, sRcpCore, true);
        }
    }
}

int plat_renderer_syscore_share(void) {
    return sRcpCore == 1 ? sSyscoreShare : 0;
}

/*
 * The two-core renderer going on or off (gfx_split.c). With the renderer on the game's core its second half runs on
 * the system core, which needs a share of that core (DKR_SPLIT_SHARE, 80% by default): raised while it is on, and put
 * back as it was when it goes off, so the switch bench's other races run with the system's services as usual.
 */
void plat_split_render_cores(int on) {
    static int sRaised, sFailedShare = -1;
    static u32 sBefore;
    if (sRcpCore != 0) {
        return;
    }
    if (on && sRaised) {
        // Called every frame while split: the switch bench changes the share between races (DKR_SPLIT_SHARE).
        int share = plat_switch("DKR_SPLIT_SHARE", 80);
        if (share != sSyscoreShare && share != sFailedShare && share >= 5 && share <= 89) {
            Result res = APT_SetAppCpuTimeLimit(share);
            plat_log("system core time limit %d%% for the two-core renderer: %s (0x%08lX)", share,
                     R_SUCCEEDED(res) ? "ok" : "failed", (unsigned long) res);
            if (R_SUCCEEDED(res)) {
                sSyscoreShare = share;
            } else {
                sFailedShare = share; // Not asked again every frame: only for another share
            }
        }
    } else if (on) {
        int share = plat_switch("DKR_SPLIT_SHARE", 80);
        Result res;
        if (share == sFailedShare) {
            return; // Refused before (the renderer works on core 0 meanwhile): not every frame again
        }
        if (R_FAILED(APT_GetAppCpuTimeLimit(&sBefore))) {
            sBefore = 0;
        }
        res = APT_SetAppCpuTimeLimit(share);
        plat_log("system core time limit %d%% for the two-core renderer (was %lu%%): %s (0x%08lX)", share,
                 (unsigned long) sBefore, R_SUCCEEDED(res) ? "ok" : "failed", (unsigned long) res);
        if (R_SUCCEEDED(res)) {
            sRaised = 1;
            sSyscoreShare = share;
            sSyscoreAway = 0; // F1: the sound callback's helper may run there again
            plat_audio_home_release(1);
        } else {
            sFailedShare = share;
        }
    } else if (!on && sRaised) {
        Result res;
        // F1 (proposals/3ds-multicore-checklist-audit.md): as in plat_3ds_quit_point, the sound callback's helper
        // (DKR_NDSP_CORE) stops before the share drops, and a DSP frame already handed over finishes at the full share.
        sSyscoreAway = 1;
        if (plat_switch("DKR_HOME_SOUND", 1) != 0) {
            plat_audio_home_settle(1, 100); // No hand-over in flight or starting (audio/sound_home.h)
        } else if (plat_switch("DKR_NDSP_CORE", 1) != 0) {
            svcSleepThread(10 * 1000 * 1000);
        }
        res = APT_SetAppCpuTimeLimit(sBefore >= 5 ? sBefore : 5);
        plat_log("system core time limit back to %lu%%: %s (0x%08lX)", (unsigned long) (sBefore >= 5 ? sBefore : 5),
                 R_SUCCEEDED(res) ? "ok" : "failed", (unsigned long) res);
        sRaised = 0;
        sSyscoreShare = 0;
    }
}

/* P73 (DKR_NDSP_CORE, audio_ndsp.c): the system core's share the application has now (percent; 0 when none was
 * asked for), which the sound callback's helper there needs. */
int plat_3ds_syscore_share(void) {
    return sSyscoreAway ? 0 : sSyscoreShare;
}

/* The Sound page's results label (audio_ndsp.c). */
int plat_3ds_audio_on_system_core(void) {
    return sAudioCore == 1;
}

unsigned long long plat_idle_ns(void) {
    start_idle_meters();
    return sIdleNs;
}

unsigned long long plat_render_idle_ns(void) {
    start_idle_meters();
    return sRcpCore > 1 ? sRenderIdleNs : sIdleNs;
}

void plat_shutdown(void) {
}

/* In bugreport_3ds.c: writes crash.txt if the thread crashes. */
void bugreport_watch_thread(const char *name);

static volatile int sQuitting;
static volatile int sRendererParked;
static volatile int sPauseRequested; // sAwayPause || sNetHold
static volatile int sAwayPause;      // HOME menu or sleep (plat_3ds_pause_renderer)
static volatile int sNetHold;        // A network transfer (plat_3ds_hold_game_for_net)
static volatile int sRendererPaused;
static ScreenHome sScreenHome; // DKR_HOME_BOTTOM
static void screen_home_begin(void);
static void screen_home_wait(void);
static void screen_home_end(void);

/*
 * Called by the renderer between frames (with the GPU idle) and while it waits for the GPU. Holds it while
 * the application is suspended (see plat_3ds_pause_renderer), and parks it for good once the application is closing
 * (see plat_3ds_exit).
 */
void plat_3ds_quit_point(int parkedState) {
    if (parkedState == PLAT_3DS_PARKED_GPU_IDLE && sPauseRequested && !sQuitting) {
        // A renderer (or half of one) on an Old 3DS's system core gives its share of that core back while the game is away: the share
        // holds even while the renderer waits, and slowed the HOME menu, whose services run there.
        int lent = sSyscoreShare > 0; // The renderer's, or the two-core renderer's second half's
        if (lent) {
            Result res;
            // The sound callback's helper there (DKR_NDSP_CORE 1/2, audio_ndsp.c) stops first: at 5% it starved, and
            // the DSP looped its last frames while the results send froze (722cc89, 2026-12-01). One DSP frame (4.9 ms)
            // or two lets a callback already handed over finish at the full share.
            sSyscoreAway = 1;
            if (plat_switch("DKR_HOME_SOUND", 1) != 0) {
                // DKR_HOME_SOUND (audio/sound_home.h): waits until no hand-over is in flight, and none can start.
                char line[96];
                int ms = plat_audio_home_settle(1, 100);
                snprintf(line, sizeof(line), "sound callback %s before the system core's share drops (%d ms)",
                         ms >= 0 ? "settled" : "STILL WAITING", ms);
                if (sAwayPause) { // (Not for a network hold: the trace file means "on the way to HOME")
                    plat_3ds_home_trace(line);
                }
            } else {
                svcSleepThread(10 * 1000 * 1000);
            }
            res = APT_SetAppCpuTimeLimit(5);
            plat_log("system core time limit 5%% while away: %s (0x%08lX)", R_SUCCEEDED(res) ? "ok" : "failed",
                     (unsigned long) res);
        }
        while (sPauseRequested && !sQuitting) {
            sRendererPaused = 1;
            svcSleepThread(1000000);
        }
        sRendererPaused = 0;
        if (lent && !sQuitting) {
            Result res = APT_SetAppCpuTimeLimit(sSyscoreShare);
            plat_log("system core time limit %d%% again: %s (0x%08lX)", sSyscoreShare, R_SUCCEEDED(res) ? "ok" : "failed",
                     (unsigned long) res);
            if (R_SUCCEEDED(res)) {
                sSyscoreAway = 0; // The share is back: the sound callback may go there again
                plat_audio_home_release(1);
            }
        }
    }
    if (!sQuitting) {
        return;
    }
    sRendererParked = parkedState;
    for (;;) {
        svcSleepThread(1000000000LL);
    }
}

int plat_3ds_renderer_paused(void) {
    return sRendererPaused;
}

int plat_3ds_renderer_should_park(void) {
    return sPauseRequested || sQuitting;
}

/*
 * DKR_HOME_SAFE (default 1 on both consoles; 0 = as build 14). The HOME menu froze the console from the title screen
 * (build 13, both consoles, #740). Three holes in the way there and back, closed here, in main_3ds.c and in
 * gfx_c3d.c:
 *  - Back from the HOME menu, libctru calls the application's hooks newest first: ours (added last, in main) released
 *    the renderer before citro3d's own hook had marked its GPU state to be sent again. The HOME menu leaves its own
 *    shaders and registers in the GPU; a frame drawn in that moment (the renderer, above the main thread, woke within
 *    the millisecond) bound the same program as before, which citro3d then does not send again, and ran on the HOME
 *    menu's shader code. Now the renderer is released by the main loop, once aptMainLoop has returned: every hook has
 *    run, citro3d's included, and the DSP is back.
 *  - A load's GPU copies (the title screen's scenes load textures at every camera cut) went on while the HOME hook
 *    waited, and the hook gave up after 2 s: they now stop between two copies, with the GPU idle
 *    (plat_3ds_away_requested, gfx_c3d.c vc_issue_run and the one-by-one copies).
 *  - A frame's start drew a pending capture or changed the screen mode (GPU work) before its HOME check: the renderer
 *    now stops first thing in a frame (plat_3ds_away_point).
 * Each step logs a line and waits for it to reach the SD card (plat_3ds_home_trace), so a freeze's report says where.
 */
int plat_3ds_home_safe(void) {
    static int sEpoch = -1, sOn;
    if (sEpoch != gPlatSwitchEpoch) {
        sEpoch = gPlatSwitchEpoch;
        sOn = plat_switch("DKR_HOME_SAFE", 1) != 0;
    }
    return sOn;
}

int plat_3ds_away_requested(void) {
    return sAwayPause && !sQuitting && plat_3ds_home_safe();
}

/* With the GPU idle or finishing work already handed to it (citro3d's own HOME hook waits for that): the HOME menu or
 * sleep waited out here. Not for a network hold, which keeps stopping at the frame start as before. */
void plat_3ds_away_point(void) {
    if (plat_3ds_away_requested()) {
        plat_3ds_quit_point(PLAT_3DS_PARKED_GPU_IDLE);
    }
}

/*
 * Each step goes in the log and, before going on, in sdmc:/3ds/dkr/home_trace.txt (opened, written and closed here, so
 * the card holds it even if the console locks at the next step). The log alone was not enough: past its first
 * LOG_BOOT_LINES lines log.txt is only written with the debug flag file, and waiting for the writer thread had no time
 * limit (on a New 3DS it is not raised, and sits below the game's threads). The file is begun at a trip's first step
 * and removed when the renderer goes on again (plat_3ds_home_trace_end); one left behind is the last run's freeze, and
 * bugreport_boot moves it to last_home_trace.txt for the report. Called from the main thread and from libctru's APT
 * thread (the DSP's sleep), never both at once (APT waits for each).
 */
static volatile int sHomeTraceBegun;
/*
 * DKR_HOME_TRACE_BACK (default 1, both consoles; 0 = build 18): each trace line is an open, append and close on the SD
 * card, 80-170 ms apart on an Old 3DS (#747, #753), and the way back ran four of them inside libctru's resume (the DSP's
 * wake and the restore hooks) before the game got its screens again. With 1, the lines of the way back go to log.txt
 * only; the file still ends with the way there, whose last line says the way back had begun, so a freeze there still
 * says where. The way there, where every freeze so far happened, is unchanged.
 */
static volatile int sHomeTraceBack;
void plat_3ds_home_trace_back(void) {
    sHomeTraceBack = 1;
}

void plat_3ds_home_trace(const char *what) {
    FILE *file;
    static int sBackOn = -1;
    if (!plat_3ds_home_safe()) {
        return;
    }
    plat_log("home menu: %s", what);
    if (!sHomeTraceBegun) {
        sHomeTraceBack = 0; // A new way to the HOME menu or sleep
    }
    if (sBackOn < 0) {
        sBackOn = plat_switch("DKR_HOME_TRACE_BACK", 1) != 0;
    }
    if (sHomeTraceBack && sBackOn && sHomeTraceBegun) {
        return;
    }
    file = fopen("sdmc:/3ds/dkr/home_trace.txt", sHomeTraceBegun ? "a" : "w");
    sHomeTraceBegun = 1;
    if (file != NULL) {
        fprintf(file, "%llu ms: %s\n", plat_time_ns() / 1000000ULL, what);
        fclose(file);
    }
}

void plat_3ds_home_trace_end(void) {
    if (sHomeTraceBegun) {
        sHomeTraceBegun = 0;
        remove("sdmc:/3ds/dkr/home_trace.txt");
    }
}

/*
 * The HOME menu takes the GPU away while the application is suspended. The renderer kept drawing frames meanwhile,
 * and the GPU hung when the game was resumed. So it waits at the start of a frame, with the GPU idle, until the
 * application is restored.
 */
void plat_3ds_pause_renderer(int pause) {
    unsigned long long start = plat_time_ns();
    int was = sAwayPause;
    if (pause && !was) {
        plat_audio_home_inline(1); // DKR_HOME_SOUND: the sound callback stays on its own thread until the DSP woke
        screen_home_begin();       // (Before the renderer's wait, which a copy under way mostly ends in)
    }
    sAwayPause = pause;
    sPauseRequested = sAwayPause || sNetHold;
    if (!pause) {
        if (was) {
            plat_audio_home_inline(0); // (Its trace line before the trace file is removed)
            screen_home_end();
        }
        if (was && plat_3ds_home_safe()) {
            plat_3ds_home_trace("the renderer goes on");
            plat_3ds_home_trace_end();
        }
        return;
    }
    while (!sRendererPaused && plat_time_ns() - start < 2000000000ULL) {
        svcSleepThread(1000000);
    }
    if (!was) {
        screen_home_wait();
    }
    if (!was && plat_3ds_home_safe()) {
        char line[128];
        snprintf(line, sizeof(line), "renderer %s after %u ms (%s)", sRendererPaused ? "stopped" : "NOT stopped",
                 (unsigned) ((plat_time_ns() - start) / 1000000ULL), gPlatGfxStage != NULL ? gPlatGfxStage : "-");
        plat_3ds_home_trace(line);
    }
}

/*
 * DKR_NET_HOLD (default 1 on an Old 3DS, 0 on a New 3DS): a bug report's upload or an update's download holds the game
 * while it runs, as the HOME menu does. On an Old 3DS the race keeps both cores busy: the game's core, where the TLS
 * work, gzip and SHA-256 run, and the system core, whose share the two-core renderer raises to 80% while the
 * network's own services (sockets, Wi-Fi) run there too. Held, the renderer stops at the start of a frame (the game
 * and its sound wait for it) and gives the system core's share back (plat_3ds_quit_point), so the transfer gets both
 * cores. A race is paused first, as START would, so it does not carry on the moment the transfer ends. Not during a
 * test run (its progress reports go out between races, and a held race would spoil its timings). The bottom screen's
 * own thread still draws the progress. Calls nest: the last release lets the game go.
 *
 * DKR_NET_HOLD_RUN (default 1 on an Old 3DS): a test run's results (the end-of-run send, Send test results again and
 * Send test 6x, bugreport_3ds.c) hold the game too, test run or not. The races are over when they go, so the pause
 * costs nothing, and the game, the two-core renderer and the sound no longer run beside a 1.6 MB compress and TLS
 * upload on the game's core. The send used to rely on the test run having switched itself off a moment earlier (a
 * race between two threads); now it is asked for. Progress reports in the middle of a long run keep the old way.
 */
long port_autorun_enabled(void);
static volatile int sNetResults; // plat_3ds_net_results_send

void plat_3ds_net_results_send(int on) {
    sNetResults = on;
}

int plat_3ds_hold_game_for_net(int hold) {
    static LightLock sHoldLock = 1; // Unlocked
    static int sHolds, sHolding;
    int held;
    LightLock_Lock(&sHoldLock);
    if (hold) {
        int results = sNetResults && plat_switch("DKR_NET_HOLD_RUN", !sNew3DS) != 0;
        if (sHolds++ == 0 && plat_switch("DKR_NET_HOLD", !sNew3DS) != 0 && (results || !port_autorun_enabled())) {
            unsigned long long start = plat_time_ns();
            plat_log("network: holding the game while it runs (DKR_NET_HOLD%s)", results ? ", results send" : "");
            plat_request_game_pause();
            svcSleepThread(100 * 1000 * 1000); // A few frames for a race to take the pause
            sHolding = 1;
            sNetHold = 1;
            sPauseRequested = 1;
            while (!sRendererPaused && plat_time_ns() - start < 2000000000ULL) {
                svcSleepThread(1000000);
            }
        }
    } else if (sHolds > 0 && --sHolds == 0 && sHolding) {
        sHolding = 0;
        sNetHold = 0;
        sPauseRequested = sAwayPause;
        plat_log("network: game released");
    }
    held = sHolding;
    LightLock_Unlock(&sHoldLock);
    return held;
}

void port_audio_output_exit(void);
void gfxb_3ds_shutdown(void);

/*
 * Ends the application. Returning from main would unmap the heap while the game's threads still run on it (their
 * stacks live there too), which crashed the whole system on exit. Instead the renderer is stopped, the sound and the
 * GPU are shut down, APT is told the application has closed, and the process ends, which stops every thread at once.
 */
void plat_3ds_exit(void) {
    unsigned long long start = plat_time_ns();

    sQuitting = 1;
    plat_pmu_exit(); // P56: the CPU counters unlocked for the next application
    plat_log_drain();
    while (sRendererParked == 0 && plat_time_ns() - start < 1000000000ULL) {
        svcSleepThread(1000000);
    }
    port_audio_output_exit();
    // Nothing may use the bottom screen console once the screens are gone: hold its lock for good.
    LightLock_Lock(&sConsoleLock);
    LightLock_Lock(&sCopyLock); // And no copy may be under way (DKR_BS_COPY_LOCK)
    if (sRendererParked == PLAT_3DS_PARKED_GPU_IDLE) {
        gfxb_3ds_shutdown();
    }
    if (sRendererParked != 0) {
        gfxExit();
    }
    {
        // When the system closed the application, aptExit leaves the last step, telling the HOME menu the
        // application has closed, to the exit code (which would run it after freeing the heap). Without it the HOME
        // menu crashed when it next launched something. It also ends the process.
        void (*before)(void) = __system_retAddr;
        aptExit();
        if (__system_retAddr != before && __system_retAddr != NULL) {
            __system_retAddr();
        }
    }
    svcExitProcess();
}

static void thread_entry(void *arg) {
    PlatThread *thread = (PlatThread *) arg;
    bugreport_watch_thread(thread->name);
    thread->func(thread->arg);
}

PlatThread *plat_thread_create(PlatThreadFunc func, void *arg, int n64Priority, int kind, const char *name) {
    PlatThread *thread = calloc(1, sizeof(PlatThread));
    int prio, core;
    size_t stackSize = 64 * 1024;

    thread->func = func;
    thread->arg = arg;
    thread->name = name;
    switch (kind) {
        case PLAT_THREAD_HARDWARE:
            prio = PRIO_HARDWARE;
            core = 0;
            stackSize = 16 * 1024;
            break;
        case PLAT_THREAD_RCP:
            prio = PRIO_RCP;
            core = sRcpCore;
            if (core == 1) {
                const char *env = plat_getenv("DKR_SYSCORE_RCP_PRIO");
                prio = env != NULL ? (int) strtol(env, NULL, 0) : PRIO_SYSCORE_RCP;
            }
            stackSize = 128 * 1024;
            break;
        case PLAT_THREAD_AUDIO:
            // Above the renderer: 3DS threads of equal priority never preempt each other, so an audio task that
            // arrives while a frame is being drawn would otherwise wait for the whole frame and the sound would
            // run dry.
            prio = PRIO_HARDWARE;
            core = sAudioCore;
            if (core == 1) {
                const char *env = plat_getenv("DKR_SYSCORE_PRIO");
                prio = env != NULL ? (int) strtol(env, NULL, 0) : PRIO_SYSCORE_AUDIO;
            }
            stackSize = 64 * 1024;
            break;
        case PLAT_THREAD_RCP2:
            // The other core from the walk's: the system core when the renderer is on the game's (its share raised
            // to DKR_SPLIT_SHARE, 80% by default, unless the sound already holds one), else the game's core, where
            // it goes above the game as the renderer does.
            stackSize = 64 * 1024;
            if (sRcpCore == 1 || sRcpCore == 2) {
                // A New 3DS's walk has core 2 to itself, and its game core is mostly idle in races (#168: 80%), so
                // the backend goes there rather than onto the system core's limited share: below the game
                // (plat_split_backend_priority), which it held up by most of its own time when above it (#383:
                // Central Area logic 12.7 ms a frame with the backend 12.7 ms busy, 47-52 fps).
                core = 0;
                prio = split_backend_prio();
                sSplitBackendOnGameCore = 1;
            } else {
                // The share was raised first (plat_split_render_cores).
                core = 1;
                // Below the audio task when that is on the system core too (Mixing core System): threads of equal
                // priority never preempt each other, and a backend behind by a frame would hold the sound up.
                prio = PRIO_SYSCORE_AUDIO + 1;
            }
            break;
        case PLAT_THREAD_RCP2_SYS:
            // On the system core with its share raised (plat_split_syscore_share), below the system's services there
            // (the GPU's among them: above them the frame times doubled, #78).
            stackSize = 64 * 1024;
            core = 1;
            prio = PRIO_SYSCORE_AUDIO + 1;
            break;
        case PLAT_THREAD_RCP_SOLO:
            // R5: the frame's dispatcher and GPU commands together, where the two-core renderer's second thread
            // goes (its share raised first by plat_split_render_cores), at that thread's priority: below the
            // system's services there, so core 0 runs only the game.
            stackSize = 128 * 1024;
            core = 1;
            prio = PRIO_SYSCORE_AUDIO + 1;
            break;
        default:
            prio = prio_from_n64(n64Priority);
            core = 0;
            break;
    }
    thread->handle = threadCreate(thread_entry, thread, stackSize, prio, core, true);
    if (kind == PLAT_THREAD_RCP2) {
        sSplitBackend = thread;
        sSplitBackendPrio = prio;
    }
    if (thread->handle == NULL && kind == PLAT_THREAD_AUDIO && core != sRcpCore) {
        plat_log("thread %s: core %d unavailable, using the renderer's core %d", name, core, sRcpCore);
        core = sAudioCore = sRcpCore;
        thread->handle = threadCreate(thread_entry, thread, stackSize, prio, core, true);
    }
    if (thread->handle == NULL && core != 0) {
        plat_log("thread %s: core %d unavailable, using core 0", name, core);
        if (kind == PLAT_THREAD_RCP) {
            sRcpCore = 0;
            sSyscoreShare = 0;
            prio = PRIO_RCP;
        }
        if (kind == PLAT_THREAD_RCP2 || kind == PLAT_THREAD_RCP2_SYS) {
            prio = kind == PLAT_THREAD_RCP2_SYS ? split_backend_prio() : PRIO_RCP;
        }
        if (kind == PLAT_THREAD_RCP_SOLO) {
            prio = PRIO_RCP; // As the renderer's usual thread there
        }
        core = 0;
        thread->handle = threadCreate(thread_entry, thread, stackSize, prio, 0, true);
    }
    plat_log("thread %s: priority 0x%X, core %d", name, prio, core);
    if (thread->handle == NULL) {
        plat_fatal("Could not create thread %s", name);
    }
    return thread;
}

/*
 * The two-core renderer's backend on a New 3DS's game core (DKR_SPLIT_BELOW_GAME): 1 (default) just below the
 * game's main thread (N64 priority 10), so the game's frame comes first and the backend has the core whenever the
 * game waits; 0 above the game, as before.
 */
static int split_backend_prio(void) {
    return plat_switch("DKR_SPLIT_BELOW_GAME", 1) ? PRIO_GAME_LOWEST - 10 + 1 : PRIO_RCP;
}

int plat_frame_solo_thread(void) {
    return sRcpCore == 0;
}

int plat_split_syscore_possible(void) {
    return sRcpCore == 2 && sAudioCore != 1;
}

/* The system core's share for the backend there (DKR_SPLIT_SHARE, 80% by default), and back as it was. */
int plat_split_syscore_share(int on) {
    static int sRaised;
    static u32 sBefore;
    if (on && !sRaised) {
        const char *env = plat_getenv("DKR_SPLIT_SHARE");
        int share = env != NULL ? atoi(env) : 80;
        Result res;
        if (R_FAILED(APT_GetAppCpuTimeLimit(&sBefore))) {
            sBefore = 0;
        }
        res = APT_SetAppCpuTimeLimit(share);
        plat_log("system core time limit %d%% for the renderer's second thread (was %lu%%): %s (0x%08lX)", share,
                 (unsigned long) sBefore, R_SUCCEEDED(res) ? "ok" : "failed", (unsigned long) res);
        if (R_FAILED(res)) {
            return 0;
        }
        sRaised = 1;
        sSyscoreShare = share;
    } else if (!on && sRaised) {
        Result res = APT_SetAppCpuTimeLimit(sBefore >= 5 ? sBefore : 5);
        plat_log("system core time limit back to %lu%%: %s (0x%08lX)", (unsigned long) (sBefore >= 5 ? sBefore : 5),
                 R_SUCCEEDED(res) ? "ok" : "failed", (unsigned long) res);
        sRaised = 0;
        sSyscoreShare = 0;
    }
    return 1;
}

/*
 * v31 (DKR_PLAYERS_SYSCORE): a call made on the system core, for code whose own thread would otherwise run it on the
 * game's core (the N64 sound players' frame: audiomgr.c). The caller waits for it (so it is still one thread's work,
 * run elsewhere), with osThread the N64 thread it runs as. 0 when the system core can't take it: the caller runs it.
 * Only on an Old 3DS while the two-core renderer has the system core's share raised.
 */
static LightEvent sSysCallGo, sSysCallDone;
static void (*volatile sSysCallFn)(void);
static void *volatile sSysCallOsThread;
static int sSysCallState; // 0 not tried, 1 running, -1 unavailable

static void syscall_thread(void *arg) {
    (void) arg;
    for (;;) {
        LightEvent_Wait(&sSysCallGo);
        plat_set_current_os_thread(sSysCallOsThread);
        sSysCallFn();
        LightEvent_Signal(&sSysCallDone);
    }
}

int plat_core_id(void) {
    return svcGetProcessorID();
}

int plat_syscore_call(void (*fn)(void), void *osThread) {
    if (sSysCallState == 0) {
        // v32: not decided before the system core lends its time (the two-core renderer raises the share as a race's
        // frames start): v31 asked at start-up, found no share and gave up for good, so the sound players never moved
        // (bench #456's row tested nothing).
        if (!sNew3DS && sSyscoreShare <= 0) {
            return 0;
        }
        sSysCallState = -1;
        if (!sNew3DS && sSyscoreShare > 0) {
            LightEvent_Init(&sSysCallGo, RESET_ONESHOT);
            LightEvent_Init(&sSysCallDone, RESET_ONESHOT);
            // Above the renderer's backend there (PRIO_SYSCORE_AUDIO + 1): a short call it waits behind, as the sound
            // players are above the game on its own core.
            if (threadCreate(syscall_thread, NULL, 64 * 1024, PRIO_SYSCORE_AUDIO, 1, true) != NULL) {
                sSysCallState = 1;
            }
        }
        plat_log("system core calls (DKR_PLAYERS_SYSCORE): %s", sSysCallState > 0 ? "on core 1" : "unavailable");
    }
    if (sSysCallState < 0 || sSyscoreShare <= 0) {
        return 0;
    }
    sSysCallFn = fn;
    sSysCallOsThread = osThread;
    LightEvent_Signal(&sSysCallGo);
    LightEvent_Wait(&sSysCallDone);
    return 1;
}

void plat_split_backend_priority(void) {
    PlatThread *thread = sSplitBackend;
    int prio;
    if (thread == NULL || thread->handle == NULL || !sSplitBackendOnGameCore) {
        return;
    }
    prio = split_backend_prio();
    if (prio != sSplitBackendPrio) {
        sSplitBackendPrio = prio;
        svcSetThreadPriority(threadGetHandle(thread->handle), prio);
        plat_log("two-core renderer: its second thread %s the game", prio == PRIO_RCP ? "above" : "below");
    }
}

void plat_thread_set_priority(PlatThread *thread, int n64Priority) {
    Handle handle = (thread != NULL) ? threadGetHandle(thread->handle) : CUR_THREAD_HANDLE;
    svcSetThreadPriority(handle, prio_from_n64(n64Priority));
}

void plat_thread_park(void) {
    for (;;) {
        svcSleepThread(1000000000LL);
    }
}

void plat_set_current_os_thread(void *thread) {
    sCurrentOsThread = thread;
}

void *plat_get_current_os_thread(void) {
    return sCurrentOsThread;
}

unsigned long long plat_time_ns(void) {
    // The system tick runs at SYSCLOCK_ARM11 (268MHz).
    unsigned long long ticks = svcGetSystemTick();
#if PLAT_DEBUG_TOOLS
    // P56 K9: how often the clock is read (each read is a system call on an Old 3DS). Only plat_time_ns: plat_ticks
    // and the backend's own svcGetSystemTick calls are not counted
    // (each thread counts in its own slot: plat.h plat_count_clock_read).
    plat_count_clock_read();
#endif
    // v27: no 64-bit divides (two library calls of ~150 cycles each; the profiler asks dozens of times a frame, the
    // game thread around every racer and object update). Each thread keeps the whole seconds it last saw; the rest
    // of a second (under 2^29 ticks) becomes nanoseconds by a fixed-point multiply, under a nanosecond from the
    // divide. DKR_TIME_DIVIDE=1 (env.txt) is the old way.
    static int sDivide = -1;
    static __thread unsigned long long sSecondTicks, sSeconds;
    static __thread int sHaveSecond;
    unsigned long long rest;
    if (sDivide < 0) {
        const char *env = plat_getenv("DKR_TIME_DIVIDE");
        sDivide = env != NULL && atoi(env) != 0;
    }
    if (!sDivide) {
        if (!sHaveSecond || ticks < sSecondTicks || ticks - sSecondTicks >= 4ULL * SYSCLOCK_ARM11) {
            sSeconds = ticks / SYSCLOCK_ARM11;
            sSecondTicks = sSeconds * SYSCLOCK_ARM11;
            sHaveSecond = 1;
        }
        while (ticks - sSecondTicks >= SYSCLOCK_ARM11) {
            sSecondTicks += SYSCLOCK_ARM11;
            sSeconds++;
        }
        rest = ticks - sSecondTicks;
        // 1e9 / SYSCLOCK_ARM11 in 32.32 fixed point (3.7298 ns a tick).
        return sSeconds * 1000000000ULL + ((rest * 16019311343ULL) >> 32);
    }
    return (ticks / SYSCLOCK_ARM11) * 1000000000ULL + ((ticks % SYSCLOCK_ARM11) * 1000000000ULL) / SYSCLOCK_ARM11;
}

unsigned long long plat_ticks(void) {
    return svcGetSystemTick();
}

unsigned long long plat_ticks_per_second(void) {
    return SYSCLOCK_ARM11;
}

void plat_sleep_ns(unsigned long long ns) {
    svcSleepThread((s64) ns);
}

void plat_klock(void) {
    LightLock_Lock(&sKernelLock);
}

void plat_kunlock(void) {
    LightLock_Unlock(&sKernelLock);
}

/*
 * The kernel lock's waits without libctru's condition variable, which can lose a
 * broadcast. Its waiter counts itself in the variable and unlocks the lock before it reaches the kernel's wait; a
 * broadcast in that gap zeroes the count and wakes no one, and when another waiter has counted itself in by the time
 * the first one reaches the kernel, the count is below zero again, so the first sleeps on, until its bound (4 ms).
 * Lean quick test #467 (Old 3DS): 45 such wakes in the last race's 35 s, every one 4.2-5.7 ms after the retrace that
 * should have woken the game (the walk idle meanwhile): the 38-39 ms worst frame of every track.
 * Here a waiter counts itself under the lock, reads the variable's broadcast count and sleeps only while the count is
 * unchanged, which the kernel checks as it puts it to sleep (ARBITRATION_WAIT_IF_LESS_THAN count + 1), so a broadcast
 * at any moment after the read wakes it. (Kept on after the switch bench: libctru's waits had 10-34 late wakes a race.)
 */
typedef struct KCond {
    volatile s32 count;   // Broadcasts so far (wraps; a waiter at the wrap just wakes early)
    volatile s32 waiters; // Under the kernel lock
} KCond;
static KCond sKernelK, sKeyedK[PLAT_KEYED_CONDS];

/* Returns whether it timed out (with no broadcast since it started). */
static int kcond_wait(KCond *k, s64 ns) {
    s32 count;
    Result rc;
    k->waiters++;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    count = __atomic_load_n(&k->count, __ATOMIC_SEQ_CST);
    LightLock_Unlock(&sKernelLock);
    rc = syncArbitrateAddressWithTimeout((s32 *) &k->count, ARBITRATION_WAIT_IF_LESS_THAN_TIMEOUT,
                                         (s32) ((u32) count + 1), ns);
    LightLock_Lock(&sKernelLock);
    k->waiters--;
    return R_DESCRIPTION(rc) == RD_TIMEOUT && __atomic_load_n(&k->count, __ATOMIC_SEQ_CST) == count;
}

static void kcond_broadcast(KCond *k) {
    __atomic_add_fetch(&k->count, 1, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&k->waiters, __ATOMIC_SEQ_CST) > 0) {
        syncArbitrateAddress((s32 *) &k->count, ARBITRATION_SIGNAL, -1);
    }
}

/*
 * Bounded, as every caller loops on its condition: a broadcast the condition variable loses then costs a few
 * milliseconds instead of a frozen game (see QUEUE_WAIT_NS in os_core.c).
 */
void plat_kwait(void) {
    kcond_wait(&sKernelK, 4000000LL);
}

int plat_kwait_timeout(unsigned long long ns) {
    return kcond_wait(&sKernelK, (s64) ns);
}

void plat_kbroadcast(void) {
    kcond_broadcast(&sKernelK);
}

int plat_kwait_on_timeout(const void *key, unsigned long long ns) {
    return kcond_wait(&sKeyedK[PLAT_KEY_SLOT(key)], (s64) ns);
}

void plat_kbroadcast_on(const void *key) {
    kcond_broadcast(&sKeyedK[PLAT_KEY_SLOT(key)]);
}

void plat_intlock_lock(void) {
    LightLock_Lock(&sIntLock);
}

void plat_intlock_unlock(void) {
    LightLock_Unlock(&sIntLock);
}

PlatSem *plat_sem_create(int initial) {
    PlatSem *sem = calloc(1, sizeof(PlatSem));
    LightSemaphore_Init(&sem->sem, initial, 0x7FFF);
    return sem;
}

void plat_sem_post(PlatSem *sem) {
    LightSemaphore_Release(&sem->sem, 1);
}

void plat_sem_wait(PlatSem *sem) {
    LightSemaphore_Acquire(&sem->sem, 1);
}

int plat_sem_try_wait(PlatSem *sem) {
    return LightSemaphore_TryAcquire(&sem->sem, 1) == 0;
}

/*
 * libctru's GSP event thread (gspInit: priority 0x1A, the process's own core, a 4 KB stack) is what wakes a thread
 * waiting for a retrace (gspWaitForVBlank), runs citro3d's next GPU command list when one ends and its swap at a frame's
 * end. 0x1A is also the walk's priority (PRIO_RCP), and on an Old 3DS the walk shares that core: 3DS threads of equal
 * priority never preempt each other, so a retrace that came while the walk ran reached the VI thread only when the
 * walk next waited. When that was the retrace that ends a frame, the game's frame ran late (lean quick test #462:
 * five 38.7-39 ms frames each followed by a 28 ms one in an EverFrost Peak race, the worst frame of nearly every race
 * 39 ms). DKR_GSP_PRIO (v35, roadmap P50): 1 (default on an Old 3DS) raises that thread to 0x18, above the VI thread
 * and the walk; 0x18-0x3F sets that priority; 0 leaves libctru's 0x1A (old). Read again every 64 retraces (the bench
 * changes it), and found by wrapping threadCreate (-Wl,--wrap=threadCreate): gspInit is its only caller with that
 * priority, core and stack.
 */
#define GSP_EVENT_PRIO 0x1A
static Thread sGspEventThread;
static int sGspPrio = -1;

Thread __real_threadCreate(ThreadFunc entry, void *arg, size_t stack_size, int prio, int core_id, bool detached);
__attribute__((used)) Thread __wrap_threadCreate(ThreadFunc entry, void *arg, size_t stack_size, int prio, int core_id,
                                                 bool detached) {
    Thread thread = __real_threadCreate(entry, arg, stack_size, prio, core_id, detached);
    if (sGspEventThread == NULL && prio == GSP_EVENT_PRIO && core_id == -2 && stack_size == 0x1000) {
        sGspEventThread = thread;
    }
    return thread;
}

static void gsp_priority_update(void) {
    int want;
    if (sGspEventThread == NULL) {
        return;
    }
    want = plat_switch("DKR_GSP_PRIO", plat_old_3ds());
    want = want == 0 ? GSP_EVENT_PRIO : want == 1 ? 0x18 : want < 0x18 ? 0x18 : want > 0x3F ? 0x3F : want;
    if (want != sGspPrio) {
        Result res = svcSetThreadPriority(threadGetHandle(sGspEventThread), want);
        sGspPrio = want;
        plat_log("GPU events thread: priority 0x%X%s", want, R_FAILED(res) ? " (refused)" : "");
    }
}

/*
 * Retraces that reached the VI thread late (v35): more than 3 ms after the time the ones before put them at. Counted
 * (late_retraces in the test run's results) and each put in the flight recorder, to see whether anything still
 * holds them up. The time is set again by every retrace that came within 1 ms (the screen's rate is not exactly
 * VBLANK_US), and after a pause (the HOME menu, a load) of more than 8 retraces.
 */
#define VBLANK_US 16714u
static u64 sVblankRefTick;

void plat_wait_vblank(void) {
    static unsigned int calls;
    u64 now;
    gspWaitForVBlank();
    now = svcGetSystemTick();
    if (sVblankRefTick != 0) {
        u32 sinceUs = (u32) ((now - sVblankRefTick) / (SYSCLOCK_ARM11 / 1000000));
        u32 n = (sinceUs + VBLANK_US / 2) / VBLANK_US;
        s32 lateUs = (s32) sinceUs - (s32) ((n != 0 ? n : 1) * VBLANK_US);
        if (n > 8 || lateUs < 1000) {
            sVblankRefTick = now;
        } else if (lateUs > 3000) {
            gPlatCounters[PLAT_COUNTER_LATE_RETRACES]++;
            rec_event("retrace %.1f ms late (GPU events thread priority 0x%X)", lateUs / 1000.0,
                      sGspPrio >= 0 ? sGspPrio : GSP_EVENT_PRIO);
        }
    } else {
        sVblankRefTick = now;
    }
    if ((calls++ & 63) == 0) {
        gsp_priority_update();
    }
}

const char *const *plat_rom_search_dirs(void) {
    static const char *const sDirs[] = { "sdmc:/3ds/dkr", "sdmc:/3ds", "sdmc:", NULL };
    return sDirs;
}

const char *plat_data_dir(void) {
    return "sdmc:/3ds/dkr";
}

/*
 * The start-up is always logged to sdmc:/3ds/dkr/log.txt (the first LOG_BOOT_LINES lines), so there is something to
 * look at if the game does not start. Creating sdmc:/3ds/dkr/debug keeps logging after that.
 */
#define LOG_BOOT_LINES 200

static LightLock sLogLock;
/* P57 A1 (plat_log_waits): this thread's waits for the log lock or for room in the writer's queue, of 2 ms or more. */
#define LOG_WAIT_COUNTED_NS 2000000ULL
static __thread unsigned int tLogWaits;
static __thread unsigned long long tLogWaitNs;

static void log_wait_add(unsigned long long ns) {
    if (ns >= LOG_WAIT_COUNTED_NS) {
        tLogWaits++;
        tLogWaitNs += ns;
    }
}

void plat_log_waits(unsigned int *count, unsigned long long *ns) {
    *count = tLogWaits;
    *ns = tLogWaitNs;
}

/* The log lock, with the wait counted when it is held by another thread. */
static void log_lock(void) {
    if (LightLock_TryLock(&sLogLock) != 0) { // Nonzero: another thread holds it
        unsigned long long start = plat_time_ns();
        LightLock_Lock(&sLogLock);
        log_wait_add(plat_time_ns() - start);
    }
}
static int sLogLines;
static int sLogDebug;
static volatile int sLogAsync; // Start-up lines written by the writer thread (from when the ROM is loaded)
static int sLogLockReady;
static int sLockReady_hook(void) {
    return sLogLockReady;
}
static FILE *sLogCopy;

/* Every line also goes into a ring buffer, for bug reports: the file stops after the start-up lines. */
#define LOG_RING_SIZE (48 * 1024)
static char sLogRing[LOG_RING_SIZE];
static unsigned int sLogRingEnd; // Total bytes ever written; the ring holds the last LOG_RING_SIZE of them.

static void ring_add(const char *text, int length) {
    int i;
    for (i = 0; i < length; i++) {
        sLogRing[(sLogRingEnd + i) % LOG_RING_SIZE] = text[i];
    }
    sLogRingEnd += length;
}

unsigned int plat_log_total(void) {
    return sLogRingEnd;
}

/* Also used by the crash handler, without the lock: it must not wait for a thread that may have crashed holding it. */
int plat_log_recent(char *out, int size) {
    unsigned int end = sLogRingEnd, start, i;
    unsigned int available = (end < LOG_RING_SIZE) ? end : LOG_RING_SIZE - 256;
    if (size <= 0) {
        return 0;
    }
    if (available > (unsigned int) size - 1) {
        available = size - 1;
    }
    start = end - available;
    for (i = 0; i < available; i++) {
        out[i] = sLogRing[(start + i) % LOG_RING_SIZE];
    }
    out[available] = '\0';
    // Start at a whole line.
    if (start > 0) {
        char *newline = strchr(out, '\n');
        if (newline != NULL) {
            memmove(out, newline + 1, strlen(newline + 1) + 1);
        }
    }
    return strlen(out);
}

#if PLAT_DEBUG_TOOLS
#include "log_tail.h"
extern volatile unsigned int gPortRaceFrames;
static LogTailGate sTailGate;
static int sTailBusy;

/*
 * DKR_LOG_TAIL (debug builds; default 1, 0 = none): the last LOG_TAIL_LINES log lines in log_tail.txt, for the next
 * start's "did not exit normally" report. log.txt stops after the start-up lines, and a freeze the watchdog can't see
 * leaves no hang log (#756 had neither). Written only when lines were logged since the last write, and never in a race
 * on a timer: from the watchdog once a second only while no race frame ran (menus, loads, results, pause, the HOME
 * menu; log_tail.h), on a stall, and on the way to the HOME menu or sleep. Each write's time is logged on the first
 * write and on each new worst. A second caller while one writes leaves it to that one.
 */
void plat_3ds_log_tail_write(const char *why) {
    static char sTail[16 * 1024];
    static int sOn = -1;
    static unsigned int sWorstUs;
    unsigned int total, us;
    int length, start;
    u64 began;
    FILE *file;
    if (sOn < 0) {
        sOn = plat_switch("DKR_LOG_TAIL", 1) != 0;
    }
    if (!sOn || __atomic_exchange_n(&sTailBusy, 1, __ATOMIC_ACQUIRE)) {
        return;
    }
    total = plat_log_total();
    if (log_tail_changed(&sTailGate, total)) {
        began = svcGetSystemTick();
        length = plat_log_recent(sTail, sizeof(sTail));
        start = log_tail_start(sTail, length, LOG_TAIL_LINES);
        file = fopen("sdmc:/3ds/dkr/log_tail.txt", "w");
        if (file != NULL) {
            fwrite(sTail + start, 1, length - start, file);
            fclose(file);
        }
        us = (unsigned int) ((svcGetSystemTick() - began) / (SYSCLOCK_ARM11 / 1000000));
        sTailGate.written = total;
        if (us > sWorstUs) {
            sWorstUs = us;
            plat_log("log tail: %d lines written in %u us (%s%s)", LOG_TAIL_LINES, us, why,
                     file != NULL ? "" : ", could not open the file");
            // That line is not a change worth another write on its own.
            sTailGate.written = plat_log_total();
        }
    }
    __atomic_store_n(&sTailBusy, 0, __ATOMIC_RELEASE);
}

/* The watchdog's once-a-second look (log_tail.h: only while no race frame ran since the last look). */
static void log_tail_tick(void) {
    if (log_tail_idle_due(&sTailGate, plat_log_total(), gPortRaceFrames)) {
        plat_3ds_log_tail_write("menu or load");
    }
}
#else
void plat_3ds_log_tail_write(const char *why) {
    (void) why;
}
#endif


/*
 * Log lines past the start-up ones (a snapshot's file with a line for every draw, or log.txt once "debug" exists)
 * and the snapshot's other files are written by a thread of their own at the lowest priority, so the renderer that
 * produces them never waits for the SD card. Lines collect in chunks; a full chunk becomes a job. Jobs run in order.
 * At most WRITE_PENDING_MAX bytes wait; past that the producer waits for the writer to catch up.
 */
#define LOG_CHUNK_SIZE (16 * 1024)
#define WRITE_PENDING_MAX (2 * 1024 * 1024)
#define LOG_CHUNK_MAX_AGE_NS 1000000000ULL

enum { JOB_WRITE, JOB_CLOSE, JOB_SAVE };

/* Queued saves that failed (plat_saves_failed). */
static unsigned int sSaveFailures;

typedef struct WriteJob {
    struct WriteJob *next;
    int kind;
    FILE *file;
    char *data; /* Owned. */
    unsigned int size;
    unsigned long long queuedNs; /* P57 A1: saves say when they were queued and when they ran, on the timeline. */
    char path[256];
} WriteJob;

typedef struct LogChunk {
    FILE *file;
    char *data;
    unsigned int length;
    unsigned long long started;
} LogChunk;

static LightLock sJobLock;
static LightSemaphore sJobSemaphore;
static WriteJob *sJobHead, *sJobTail;
static volatile unsigned int sJobsPending;  /* Queued or running. */
static volatile unsigned int sBytesPending;
static int sWriterState; /* 0 not started, 1 running, -1 could not start. */
static Thread sWriter;
static LogChunk sLogChunk, sCopyChunk;

static void run_job(WriteJob *job) {
    switch (job->kind) {
        case JOB_WRITE:
            if (job->file != NULL) {
                fwrite(job->data, 1, job->size, job->file);
                fflush(job->file);
            }
            break;
        case JOB_CLOSE:
            if (job->file != NULL) {
                fclose(job->file);
            }
            break;
        case JOB_SAVE: {
            unsigned long long start = plat_time_ns();
            if (!plat_save_file(job->path, job->data, job->size)) {
                __atomic_add_fetch(&sSaveFailures, 1, __ATOMIC_RELEASE);
            }
            if (job->queuedNs != 0) {
                rec_event("SD save job %s: queued at %llu, ran %llu..%llu", job->path, job->queuedNs / 1000000ULL,
                          start / 1000000ULL, plat_time_ns() / 1000000ULL);
            }
            break;
        }
    }
    free(job->data);
    __sync_fetch_and_sub(&sBytesPending, job->size);
    __sync_fetch_and_sub(&sJobsPending, 1);
}

static void writer_thread(void *arg) {
    (void) arg;
    for (;;) {
        WriteJob *job;
        LightSemaphore_Acquire(&sJobSemaphore, 1);
        LightLock_Lock(&sJobLock);
        job = sJobHead;
        sJobHead = job->next;
        if (sJobHead == NULL) {
            sJobTail = NULL;
        }
        LightLock_Unlock(&sJobLock);
        run_job(job);
        free(job);
    }
}

/* Queues a job (taking its data). Without a writer thread, or without memory for the job, it is run here. */
static void queue_job(int kind, FILE *file, char *data, unsigned int size, const char *path) {
    WriteJob *job;
    static int sInit;

    if (!sInit) {
        sInit = 1;
        LightLock_Init(&sJobLock);
        LightSemaphore_Init(&sJobSemaphore, 0, 0x7FFF);
    }
    if (sWriterState == 0) {
        // Below every game thread, on the game's core (the renderer has its own on a New 3DS).
        sWriter = threadCreate(writer_thread, NULL, 16 * 1024, 0x3E, 0, true);
        sWriterState = sWriter != NULL ? 1 : -1;
    }
    if (sWriterState > 0 && sBytesPending > WRITE_PENDING_MAX) {
        unsigned long long start = plat_time_ns();
        while (sWriterState > 0 && sBytesPending > WRITE_PENDING_MAX) {
            svcSleepThread(2000000);
        }
        log_wait_add(plat_time_ns() - start);
    }
    job = calloc(1, sizeof(*job));
    if (job == NULL) {
        WriteJob here = { 0 };
        here.kind = kind;
        here.file = file;
        here.data = data;
        here.size = size;
        if (path != NULL) {
            snprintf(here.path, sizeof(here.path), "%s", path);
        }
        __sync_fetch_and_add(&sBytesPending, size);
        __sync_fetch_and_add(&sJobsPending, 1);
        run_job(&here);
        return;
    }
    job->kind = kind;
    job->file = file;
    job->data = data;
    job->size = size;
    job->queuedNs = plat_time_ns();
    if (path != NULL) {
        snprintf(job->path, sizeof(job->path), "%s", path);
    }
    __sync_fetch_and_add(&sBytesPending, size);
    __sync_fetch_and_add(&sJobsPending, 1);
    if (sWriterState < 0) {
        run_job(job);
        free(job);
        return;
    }
    LightLock_Lock(&sJobLock);
    if (sJobTail != NULL) {
        sJobTail->next = job;
    } else {
        sJobHead = job;
    }
    sJobTail = job;
    LightLock_Unlock(&sJobLock);
    LightSemaphore_Release(&sJobSemaphore, 1);
}

static void chunk_flush(LogChunk *chunk) {
    if (chunk->data != NULL && chunk->length > 0) {
        queue_job(JOB_WRITE, chunk->file, chunk->data, chunk->length, NULL);
        chunk->data = NULL;
        chunk->length = 0;
    }
}

/* Adds a line to the chunk for file (flushing it when it is full or old). With the lock held. */
static void chunk_add(LogChunk *chunk, FILE *file, const char *line, int length) {
    unsigned long long now = plat_time_ns();
    if (chunk->file != file) {
        chunk_flush(chunk);
        chunk->file = file;
    }
    if (chunk->data != NULL && chunk->length + length > LOG_CHUNK_SIZE) {
        chunk_flush(chunk);
    }
    if (chunk->data == NULL) {
        chunk->data = malloc(LOG_CHUNK_SIZE);
        chunk->length = 0;
        chunk->started = now;
        if (chunk->data == NULL) {
            return; /* The line is in the ring buffer all the same. */
        }
    }
    if (length > LOG_CHUNK_SIZE) {
        length = LOG_CHUNK_SIZE;
    }
    memcpy(chunk->data + chunk->length, line, length);
    chunk->length += length;
    if (now - chunk->started > LOG_CHUNK_MAX_AGE_NS) {
        chunk_flush(chunk);
    }
}

/* Waits until everything queued so far is on the SD card (a snapshot's log is complete only then). */
void plat_log_drain(void) {
    if (sLockReady_hook()) {
        LightLock_Lock(&sLogLock);
        chunk_flush(&sLogChunk);
        chunk_flush(&sCopyChunk);
        LightLock_Unlock(&sLogLock);
    }
    // On an Old 3DS the game keeps its core busy in races and on the overworld, so the writer, below every game
    // thread there, would never run and a bug report waited for it for ever. It is raised until it has caught up.
    int raised = 0;
    if (sJobsPending > 0 && sWriterState > 0 && plat_old_3ds()) {
        raised = R_SUCCEEDED(svcSetThreadPriority(threadGetHandle(sWriter), 0x18));
    }
    while (sJobsPending > 0 && sWriterState > 0) {
        svcSleepThread(5000000);
    }
    if (raised) {
        svcSetThreadPriority(threadGetHandle(sWriter), 0x3E);
    }
}

void plat_saves_drain(void) {
    plat_log_drain();
}

unsigned int plat_saves_failed(void) {
    return __atomic_load_n(&sSaveFailures, __ATOMIC_ACQUIRE);
}

/* Saves a file on the writer thread; data comes from malloc and is freed there. */
void plat_save_file_later(const char *path, void *data, unsigned int size) {
    queue_job(JOB_SAVE, NULL, data, size, path);
}

static FILE *log_file(void) {
    static int sChecked;
    static FILE *sFile;
    if (!sChecked) {
        FILE *flag = fopen("sdmc:/3ds/dkr/debug", "rb");
        sChecked = 1;
        if (flag != NULL) {
            fclose(flag);
            sLogDebug = 1;
        }
        sFile = fopen("sdmc:/3ds/dkr/log.txt", "w");
    }
    if (!sLogDebug && sLogLines >= LOG_BOOT_LINES) {
        if (sFile != NULL && sLogLines == LOG_BOOT_LINES) {
            // Said in the file, so that its end is not taken for the moment the game stopped.
            static const char sEnds[] = "(log.txt ends here; bug reports carry the latest lines, and a hang saves "
                                        "them to hang_log.txt)\n";
            char *copy = sLogAsync ? malloc(sizeof(sEnds) - 1) : NULL;
            if (copy != NULL) {
                memcpy(copy, sEnds, sizeof(sEnds) - 1);
                queue_job(JOB_WRITE, sFile, copy, sizeof(sEnds) - 1, NULL);
            } else {
                fputs(sEnds, sFile);
                fflush(sFile);
            }
            sLogLines++;
        }
        return NULL;
    }
    return sFile;
}

static void log_line(const char *prefix, const char *text) {
    FILE *file;
    if (!sLogLockReady) {
        // The first line is logged from the main thread before any other thread exists.
        LightLock_Init(&sLogLock);
        sLogLockReady = 1;
    }
    log_lock();
    {
        char line[600];
        int length = snprintf(line, sizeof(line), "%7llu %s%s\n", plat_time_ns() / 1000000ULL, prefix, text);
        ring_add(line, length < (int) sizeof(line) ? length : (int) sizeof(line) - 1);
    }
    if (sLogCopy == NULL) {
        // The flight recorder's timeline too, but not a snapshot's draws (those have their own file).
        rec_log_line(prefix, text);
    }
    file = log_file();
    if (file != NULL) {
        char line[600];
        int length = snprintf(line, sizeof(line), "%7llu %s%s\n", plat_time_ns() / 1000000ULL, prefix, text);
        if (length >= (int) sizeof(line)) {
            length = sizeof(line) - 1;
        }
        if (sLogLines < LOG_BOOT_LINES && !sLogAsync) {
            // The start-up lines go to the card at once: they are what is left if the game never gets going.
            fwrite(line, 1, length, file);
            fflush(file);
        } else if (sLogLines < LOG_BOOT_LINES) {
            // Once the game runs, each of these lines still goes to the card at once, but on the writer thread: an
            // fflush takes about 7 ms, and a profile report is 7 lines, so the game thread lost ~50 ms a time.
            char *copy = malloc(length);
            chunk_flush(&sLogChunk);
            if (copy != NULL) {
                memcpy(copy, line, length);
                queue_job(JOB_WRITE, file, copy, length, NULL);
            }
        } else {
            chunk_add(&sLogChunk, file, line, length);
        }
        sLogLines++;
    }
    if (sLogCopy != NULL) {
        char line[600];
        int length = snprintf(line, sizeof(line), "%7llu %s%s\n", plat_time_ns() / 1000000ULL, prefix, text);
        if (length >= (int) sizeof(line)) {
            length = sizeof(line) - 1;
        }
        chunk_add(&sCopyChunk, sLogCopy, line, length);
    }
    LightLock_Unlock(&sLogLock);
}

void plat_log_keep(void) {
    sLogDebug = 1;
}

/* Snapshots get a log file of their own: some ways of copying files off the SD card kept serving an old log.txt. */
extern volatile u32 gPortAudioEventsDropped, gPortAudioQueueEmpty;

void plat_log_copy_to(const char *path) {
    FILE *file = (path != NULL) ? fopen(path, "w") : NULL;
    FILE *old;
    LightLock_Lock(&sLogLock);
    chunk_flush(&sCopyChunk);
    old = sLogCopy;
    sLogCopy = file;
    LightLock_Unlock(&sLogLock);
    if (old != NULL) {
        queue_job(JOB_CLOSE, old, NULL, 0, NULL); /* After its lines. */
    }
    if (file != NULL) {
        struct mallinfo info = mallinfo();
        plat_log("free memory: gpu %lu KB, heap %lu KB; texture failures %u, sound gaps %u, drops %u, sound events "
                 "dropped %lu, empty sound queues %lu",
                 (unsigned long) (linearSpaceFree() / 1024),
                 (unsigned long) ((info.fordblks + (__ctru_heap_size - info.arena)) / 1024),
                 gPlatCounters[PLAT_COUNTER_TEXTURE_FAILED], gPlatCounters[PLAT_COUNTER_AUDIO_UNDERRUN],
                 gPlatCounters[PLAT_COUNTER_AUDIO_DROPPED], (unsigned long) gPortAudioEventsDropped,
                 (unsigned long) gPortAudioQueueEmpty);
    }
}

unsigned int plat_heap_free_kb(void) {
    struct mallinfo info = mallinfo();
    return (unsigned int) ((info.fordblks + (__ctru_heap_size - info.arena)) / 1024);
}

void plat_log_memory(const char *when) {
    struct mallinfo info = mallinfo();
    plat_heap_census(when);
    plat_log("memory %s: gpu free %lu KB, heap free %lu KB (in use %lu KB), texture failures %u (%u for want of heap)",
             when,
             (unsigned long) (linearSpaceFree() / 1024),
             (unsigned long) ((info.fordblks + (__ctru_heap_size - info.arena)) / 1024),
             (unsigned long) (info.uordblks / 1024), gPlatCounters[PLAT_COUNTER_TEXTURE_FAILED],
             gPlatCounters[PLAT_COUNTER_TEXTURE_NO_HEAP]);
}

/*
 * P88 heap census (plat.h). newlib's malloc is dlmalloc: its chunks run without gaps from the first one (at
 * __malloc_sbrk_base) to the "top" chunk (__malloc_av_[2]); heap_walk.h walks them, holding malloc's lock so no
 * thread changes them meanwhile. The text is built under the lock in a static buffer (nothing allocated), then logged.
 */
#include "heap_walk.h"
extern void *__malloc_av_[];
extern char *__malloc_sbrk_base;
extern void __malloc_lock(struct _reent *);
extern void __malloc_unlock(struct _reent *);

#define HEAP_NAMES 16
static const void *sHeapNameBlock[HEAP_NAMES];
static const char *sHeapNameText[HEAP_NAMES];

void plat_heap_name(const void *block, const char *name) {
    int i, empty = -1;
    for (i = 0; i < HEAP_NAMES; i++) {
        if (sHeapNameBlock[i] == block || (block == NULL && sHeapNameText[i] == name)) {
            sHeapNameBlock[i] = block;
            sHeapNameText[i] = block != NULL ? name : NULL;
            return;
        }
        if (sHeapNameBlock[i] == NULL && empty < 0) {
            empty = i;
        }
    }
    if (block != NULL && empty >= 0) {
        sHeapNameBlock[empty] = block;
        sHeapNameText[empty] = name;
    }
}

static const char *heap_block_name(uintptr_t data) {
    int i;
    for (i = 0; i < HEAP_NAMES; i++) {
        if (sHeapNameBlock[i] != NULL && (uintptr_t) sHeapNameBlock[i] >= data &&
            (uintptr_t) sHeapNameBlock[i] < data + 64) { /* memalign's block starts a little before what it gives */
            return sHeapNameText[i];
        }
    }
    return NULL;
}

typedef struct HeapCensus {
    HeapWalk walk;
    struct mallinfo info;
    unsigned long untouchedKb; /* Heap memory malloc has not asked sbrk for yet */
    int checked, wrong;
} HeapCensus;

static int heap_census_take(HeapCensus *c) {
    uintptr_t base, top;
    int check = plat_switch("DKR_HEAP_CENSUS_CHECK", 1);
    __malloc_lock(_REENT);
    c->info = mallinfo(); /* Takes the same (recursive) lock */
    base = (uintptr_t) __malloc_sbrk_base;
    top = (uintptr_t) __malloc_av_[2];
    if (base == (uintptr_t) -1 || base == 0 || top < base) {
        __malloc_unlock(_REENT);
        return 0;
    }
    base = (base + 7) & ~(uintptr_t) 7;
    heap_walk(base, top, check == 2, &c->walk);
    __malloc_unlock(_REENT);
    c->untouchedKb = (unsigned long) ((__ctru_heap_size - c->info.arena) / 1024);
    c->checked = check != 0;
    /* malloc's totals: arena = every byte taken from sbrk, fordblks = free (bins + top). */
    c->wrong = c->checked && (!c->walk.ok || c->walk.freeBytes != (uint32_t) c->info.fordblks ||
                              c->walk.usedBytes + c->walk.freeBytes != (uint32_t) c->info.arena);
    return 1;
}

static void heap_census_biggest(const HeapCensus *c, char *out, size_t size) {
    size_t used = 0;
    int i;
    out[0] = '\0';
    for (i = 0; i < HEAP_WALK_BIG && c->walk.bigSize[i] != 0 && used + 1 < size; i++) {
        const char *name = heap_block_name(c->walk.bigAddr[i]);
        int n = snprintf(out + used, size - used, "%s%s %lu KB", i > 0 ? ", " : "", name != NULL ? name : "?",
                         (unsigned long) (c->walk.bigSize[i] / 1024));
        if (n < 0) {
            break;
        }
        used += (size_t) n;
    }
}

int plat_heap_census_text(char *out, unsigned int size) {
    HeapCensus c;
    char big[160];
    if (size > 0) {
        out[0] = '\0';
    }
    if (size == 0 || !plat_switch("DKR_HEAP_CENSUS", 1) || !heap_census_take(&c)) {
        return 0;
    }
    heap_census_biggest(&c, big, sizeof(big));
    snprintf(out, size, "heap walk: %lu KB in use in %lu blocks, %lu KB free in %lu pieces, largest free %lu KB, "
                        "top %lu KB + %lu KB untouched; biggest %s%s",
             (unsigned long) (c.walk.usedBytes / 1024), (unsigned long) c.walk.usedCount,
             (unsigned long) (c.walk.freeBytes / 1024), (unsigned long) c.walk.freeCount,
             (unsigned long) (c.walk.largestFree / 1024), (unsigned long) (c.walk.topBytes / 1024), c.untouchedKb, big,
             c.wrong ? " (walk check WRONG)" : "");
    return 1;
}

void plat_heap_census(const char *when) {
    static const char *const sClass[HEAP_WALK_CLASSES] = { "<1K", "<16K", "<64K", "<256K", "<1M", "1M+" };
    HeapCensus c;
    char big[200], classes[200];
    size_t used = 0;
    int i;
    if (!plat_switch("DKR_HEAP_CENSUS", 1)) {
        return;
    }
    if (!heap_census_take(&c)) {
        plat_log("heap census %s: malloc has not started", when);
        return;
    }
    heap_census_biggest(&c, big, sizeof(big));
    classes[0] = '\0';
    for (i = 0; i < HEAP_WALK_CLASSES && used + 1 < sizeof(classes); i++) {
        int n = snprintf(classes + used, sizeof(classes) - used, "%s%s %lu x %lu KB", i > 0 ? ", " : "", sClass[i],
                         (unsigned long) c.walk.classCount[i], (unsigned long) (c.walk.classBytes[i] / 1024));
        if (n < 0) {
            break;
        }
        used += (size_t) n;
    }
    plat_log("heap census %s: %lu KB in use in %lu blocks, %lu KB free in %lu pieces, largest free %lu KB, top %lu KB "
             "+ %lu KB untouched (could give %lu KB in one block); check: %s",
             when, (unsigned long) (c.walk.usedBytes / 1024), (unsigned long) c.walk.usedCount,
             (unsigned long) (c.walk.freeBytes / 1024), (unsigned long) c.walk.freeCount,
             (unsigned long) (c.walk.largestFree / 1024), (unsigned long) (c.walk.topBytes / 1024), c.untouchedKb,
             (unsigned long) ((c.walk.largestFree > c.walk.topBytes ? c.walk.largestFree / 1024
                                                                    : c.walk.topBytes / 1024 + c.untouchedKb)),
             !c.checked ? "off" : !c.wrong ? "0 wrong (walk matches malloc's totals)"
                          : !c.walk.ok    ? "WRONG (the walk met a broken block)"
                                          : "WRONG (the walk does not match malloc's totals)");
    plat_log("heap census %s: in use by size %s; biggest %s", when, classes, big);
}

void plat_log(const char *fmt, ...) {
    char buffer[512];
    va_list args;
    va_start(args, fmt);
    vsnprintf(buffer, sizeof(buffer), fmt, args);
    va_end(args);
    svcOutputDebugString(buffer, strlen(buffer));
    log_line("", buffer);
#ifdef PORT_DEBUG_CONSOLE
    printf("%s\n", buffer);
#endif
}

/*
 * The bottom screen (bottom_screen.c draws it): the logo, the controls and the newest status messages, or the Settings
 * menu (menu_3ds.c) while it is open; under them the buttons (update_3ds.c) and the watchdog's two lines. The calls
 * here change what it shows; a thread of its own draws the changed areas into sImage and copies them to the screen,
 * so the game's threads never wait for the drawing. Until that thread starts (plat_rom_loaded), the caller draws.
 */
static u16 sImage[BS_WIDTH * BS_HEIGHT];
static LightEvent sScreenEvent, sScreenSysEvent;
static LightLock sDrawLock;
static volatile int sScreenSysStarted;
static volatile int sScreenThreadStarted;
static volatile unsigned long long sScreenBusyNs; // Time its thread has spent drawing (the profiler's P36 line)
static volatile unsigned long sScreenDraws;       // Areas it has drawn

int plat_old_3ds(void) {
    static int sOld = -1;
    if (sOld < 0) {
        bool isNew3DS = false;
        APT_CheckNew3DS(&isNew3DS);
        sOld = !isNew3DS;
    }
    return sOld;
}

unsigned long long plat_screen_busy_ns(void) {
    return sScreenBusyNs;
}

unsigned long plat_screen_draws(void) {
    return sScreenDraws;
}

/*
 * P59 B: the game's waits for the console lock on the profiler's path (plat_overlay_show, plat_overlay_graph,
 * plat_3ds_set_buttons). The screen's thread copies the whole State under it (bs_take_changes); on the system core
 * at the lowest priority the backend can preempt it there, and the game then waits (the hitch log's "profiler" part).
 */
static volatile unsigned sLockWaitMaxUs[2];

unsigned plat_screen_lock_wait_max_us(int reader) {
    unsigned us = sLockWaitMaxUs[reader & 1];
    sLockWaitMaxUs[reader & 1] = 0;
    return us;
}

static void console_lock_timed(void) {
    unsigned long long start = plat_time_ns();
    unsigned us;
    LightLock_Lock(&sConsoleLock);
    us = (unsigned) ((plat_time_ns() - start) / 1000);
    gPlatCounters[PLAT_COUNTER_SCREEN_LOCK_WAIT_US] += us;
    if (us > sLockWaitMaxUs[0]) {
        sLockWaitMaxUs[0] = us;
    }
    if (us > sLockWaitMaxUs[1]) {
        sLockWaitMaxUs[1] = us;
    }
}

/* P59 C: what the screen's threads are doing, for gpu_hang.txt (plat_screen_hang_info) */
static volatile int sDrawingArea = -1, sDrawingSys;
static volatile unsigned long long sDrawStartNs, sLastDrawEndNs, sLastScreenFlushNs;
static volatile u32 sLastScreenFlushFrom, sLastScreenFlushSize;

/* Copies rows of the image to the framebuffer, which is the screen turned on its side (the console lock is held). */
static void screen_copy(int first, int end) {
    u16 width, height;
    u16 *fb = (u16 *) gfxGetFramebuffer(GFX_BOTTOM, GFX_LEFT, &width, &height);
    int x, y;
    if ((u32) fb >= OS_VRAM_VADDR && (u32) fb < OS_VRAM_VADDR + OS_VRAM_SIZE) {
        return; // DKR_VRAM_SCREEN=1 (a test): the CPU may not write VRAM, so the bottom screen stays blank.
    }
    for (x = 0; x < BS_WIDTH; x++) {
        u16 *column = fb + x * 240 + 239;
        for (y = first; y < end; y++) {
            column[-y] = sImage[y * BS_WIDTH + x];
        }
    }
    // Nothing else flushes the bottom screen's framebuffer from the CPU cache. v31 (DKR_BS_SVC_FLUSH, Old 3DS): only
    // the columns' part these rows wrote, by a system call on this core instead of a request to the GPU service
    // (which runs on the system core, where the renderer's backend is short of time): the rows of one area are a
    // run inside every column, so the flush covers the first to the last column's run.
    {
        static int sSvc = -1, sEpoch = -1;
        if (sEpoch != gPlatSwitchEpoch) {
            sEpoch = gPlatSwitchEpoch;
            sSvc = plat_switch("DKR_BS_SVC_FLUSH", !sNew3DS) != 0;
        }
        if (sSvc && end > first) {
            u32 from = (u32) (fb + 239 - (end - 1)), to = (u32) (fb + (BS_WIDTH - 1) * 240 + 239 - first + 1);
            sLastScreenFlushFrom = from;
            sLastScreenFlushSize = to - from;
            svcFlushProcessDataCache(CUR_PROCESS_HANDLE, from, to - from);
        } else {
            sLastScreenFlushFrom = (u32) fb;
            sLastScreenFlushSize = width * height * 2;
            GSPGPU_FlushDataCache(fb, width * height * 2);
        }
        sLastScreenFlushNs = plat_time_ns();
    }
}

/* Draws what changed. Only one thread at a time: the screen's own, or before it starts the caller (lock held). */
static void screen_draw(unsigned changes) {
    int area;
    changes |= screen_home_take(&sScreenHome);
    for (area = 0; area < BS_AREA_COUNT; area++) {
        if (changes & (1 << area)) {
            int first, end;
            bs_draw(sImage, area);
            bs_area_rows(area, &first, &end);
            if (screen_home_enter(&sScreenHome, area)) {
                screen_copy(first, end);
                screen_home_leave(&sScreenHome);
            }
        }
    }
}

/* After a change (the console lock is held). */
static void screen_changed(void) {
    if (sScreenThreadStarted) {
        // DKR_BS_SYSCORE (v30, Old 3DS, default 1; 0 = old): the screen is drawn by its thread on the system core,
        // in the time the renderer's backend leaves there, so its drawing no longer evicts the game core's caches.
        static int sEpoch = -1, sSys;
        if (sEpoch != gPlatSwitchEpoch) {
            sEpoch = gPlatSwitchEpoch;
            sSys = sScreenSysStarted && plat_switch("DKR_BS_SYSCORE", 1) != 0;
            sCopyLockOn = plat_switch("DKR_BS_COPY_LOCK", 1) != 0;
        }
        LightEvent_Signal(sSys ? &sScreenSysEvent : &sScreenEvent);
    } else {
        screen_draw(bs_take_changes());
    }
}

static void screen_home_sleep(void) {
    svcSleepThread(1000000);
}

/* DKR_HOME_BOTTOM (screen_home.h), the main thread: hold the copies, wait out one under way, let them go again. */
static void screen_home_begin(void) {
    sScreenHome.hold = plat_switch("DKR_HOME_BOTTOM", 1) != 0;
}
static void screen_home_wait(void) {
    if (sScreenHome.hold) {
        int ms = screen_home_settle(&sScreenHome, 200, screen_home_sleep);
        plat_log("home menu: bottom screen %s (%d ms)", ms >= 0 ? "held" : "STILL BEING DRAWN", ms);
    }
}
static void screen_home_end(void) {
    if (sScreenHome.hold) {
        sScreenHome.hold = 0;
        LightLock_Lock(&sConsoleLock);
        screen_changed();
        LightLock_Unlock(&sConsoleLock);
    }
}

static int sCeiling; /* DKR_BS_LOCK_CEILING, read by the system core's screen thread */

int bugreport_thread_list(char *out, int size);

/* Whether a lock is held now: tried and given back at once (only for gpu_hang.txt, long after the hang began). */
static const char *lock_held(LightLock *lock) {
    if (LightLock_TryLock(lock) == 0) {
        LightLock_Unlock(lock);
        return "free";
    }
    return "held";
}

void plat_screen_hang_info(char *out, int size) {
    static const char *const sAreas[BS_AREA_COUNT] = { "top", "buttons", "status" };
    unsigned long long now, lastTap = 0;
    int area = sDrawingArea, shown = 0, page = 0, length;
    now = plat_time_ns();
    prof_monitor_state(&shown, &page, &lastTap);
    length = snprintf(out, size, "  bottom screen: %s", area >= 0 && area < BS_AREA_COUNT ? "drawing the " : "not drawing");
    if (area >= 0 && area < BS_AREA_COUNT && length < size) {
        length += snprintf(out + length, size - length, "%s area on the %s core for %.1f ms", sAreas[area],
                           sDrawingSys ? "system" : "game", (now - sDrawStartNs) / 1e6);
    }
    if (length < size) {
        length += snprintf(out + length, size - length,
                           "; last draw done %.1f ms ago; last flush %08lX +%lu bytes %.1f ms ago; console lock %s, "
                           "copy lock %s, draw lock %s; lock ceiling %s\n"
                           "  profiler readout %s, page %d, last tap %s%.1f ms ago\n",
                           sLastDrawEndNs ? (now - sLastDrawEndNs) / 1e6 : -1.0, (unsigned long) sLastScreenFlushFrom,
                           (unsigned long) sLastScreenFlushSize,
                           sLastScreenFlushNs ? (now - sLastScreenFlushNs) / 1e6 : -1.0, lock_held(&sConsoleLock),
                           lock_held(&sCopyLock), sScreenThreadStarted ? lock_held(&sDrawLock) : "-",
                           sCeiling ? "on" : "off", shown ? "shown" : "off", page, lastTap ? "" : "never, ",
                           lastTap ? (now - lastTap) / 1e6 : 0.0);
    }
    if (length < size) {
        length += bugreport_thread_list(out + length, size - length);
    }
}

static void screen_thread(void *arg) {
    LightEvent *event = arg != NULL ? &sScreenSysEvent : &sScreenEvent;
    bugreport_watch_thread(arg != NULL ? "screen (system core)" : "screen");
    for (;;) {
        unsigned changes;
        LightEvent_Wait(event);
        if (sScreenHome.hold) {
            continue; // DKR_HOME_BOTTOM: what changed stays noted, and screen_home_end wakes this thread again
        }
        LightLock_Lock(&sDrawLock); // One of the two threads at a time (DKR_BS_SYSCORE changes between races)
        // P59 B, DKR_BS_LOCK_CEILING (default 1 on an Old 3DS, 0 on a New 3DS): the system core's screen thread runs
        // at 0x3E, under the backend (0x31), which could preempt it while it holds the console lock to copy the
        // State, leaving the game to wait for it. While it holds the lock it runs at 0x30, above the backend; it
        // draws at 0x3E as before.
        if (arg != NULL) {
            static int sEpoch = -1;
            if (sEpoch != gPlatSwitchEpoch) {
                sEpoch = gPlatSwitchEpoch;
                sCeiling = plat_switch("DKR_BS_LOCK_CEILING", !sNew3DS) != 0;
            }
        }
        if (arg != NULL && sCeiling) {
            svcSetThreadPriority(CUR_THREAD_HANDLE, 0x30);
        }
        LightLock_Lock(&sConsoleLock);
        changes = bs_take_changes() | screen_home_take(&sScreenHome);
        LightLock_Unlock(&sConsoleLock);
        if (arg != NULL && sCeiling) {
            svcSetThreadPriority(CUR_THREAD_HANDLE, 0x3E);
        }
        // Drawn without the lock, from the copy taken; only the copy to the screen holds it (see plat_3ds_exit).
        if (changes != 0) {
            unsigned long long start = plat_time_ns();
            int area;
            for (area = 0; area < BS_AREA_COUNT; area++) {
                if (changes & (1 << area)) {
                    int first, end;
                    sDrawStartNs = plat_time_ns();
                    sDrawingSys = arg != NULL;
                    sDrawingArea = area;
                    bs_draw(sImage, area);
                    bs_area_rows(area, &first, &end);
                    if (screen_home_enter(&sScreenHome, area)) { // (DKR_HOME_BOTTOM: held for the HOME menu)
                        LightLock *lock = sCopyLockOn ? &sCopyLock : &sConsoleLock;
                        LightLock_Lock(lock);
                        screen_copy(first, end);
                        LightLock_Unlock(lock);
                        screen_home_leave(&sScreenHome);
                    }
                    sScreenDraws++;
                    sDrawingArea = -1;
                    sLastDrawEndNs = plat_time_ns();
                }
            }
            // Includes any time other threads took the core meanwhile: on the game's core at a low priority, this
            // is an upper bound.
            sScreenBusyNs += plat_time_ns() - start;
        }
        LightLock_Unlock(&sDrawLock);
    }
}

/*
 * The drawing thread runs at a low priority next to the renderer (on its core on a New 3DS, which waits on the GPU
 * much of the time; on the game's core when an Old 3DS lends the renderer the system core's time), so the screen is
 * only drawn when nothing else needs that core.
 */
static void screen_thread_start(int core) {
    LightLock_Lock(&sConsoleLock);
    LightEvent_Init(&sScreenEvent, RESET_ONESHOT);
    LightEvent_Init(&sScreenSysEvent, RESET_ONESHOT);
    LightLock_Init(&sDrawLock);
    if (threadCreate(screen_thread, NULL, 16 * 1024, 0x3E, core, true) != NULL) {
        sScreenThreadStarted = 1;
        LightEvent_Signal(&sScreenEvent);
    } else {
        plat_log("bottom screen: could not create its thread");
    }
    // Old 3DS: a second thread on the system core (DKR_BS_SYSCORE), lowest but one priority there too.
    if (!sNew3DS && core == 0 && threadCreate(screen_thread, (void *) 1, 16 * 1024, 0x3E, 1, true) != NULL) {
        sScreenSysStarted = 1;
    }
    LightLock_Unlock(&sConsoleLock);
}

/* First thing in main, before plat_init. */
/* A look (settings "bottomstyle" 0-7) as the screen's style and colour variant: 4-7 are Carbon, Jungle, Sunset and
   Daylight. The grid layouts (O1h redo) are on unless DKR_BOTTOM_GRID=0 in env.txt. */
static void apply_bottom_look(int look) {
    static const unsigned char sStyleOf[8] = { 0, 1, 2, 3, 2, 3, 1, 1 }, sVariantOf[8] = { 0, 0, 0, 0, 1, 2, 3, 4 };
    if (look < 0 || look > 7) {
        look = 0;
    }
    bs_set_variant(sVariantOf[look]);
    bs_set_style(sStyleOf[look]);
}

static void apply_bottom_grid(void) {
    const char *env = plat_getenv("DKR_BOTTOM_GRID");
    bs_set_grid(env == NULL || atoi(env) != 0);
}

void plat_3ds_console_init(void) {
    LightLock_Init(&sConsoleLock);
    LightLock_Init(&sCopyLock);
    gfxSetScreenFormat(GFX_BOTTOM, GSP_RGB565_OES);
    gfxSetDoubleBuffering(GFX_BOTTOM, false);
    gfxSwapBuffersGpu();
    gspWaitForVBlank();
    LightLock_Lock(&sConsoleLock);
    bs_init(consoleGetDefault()->font.gfx);
    apply_bottom_grid();
    /* the player's look from the first frame (settings.txt is on the SD card, readable before the ROM is) */
    apply_bottom_look(settings_get("bottomstyle", 0));
    screen_changed();
    LightLock_Unlock(&sConsoleLock);
}

/*
 * The ROM is loaded (port_boot, before the game's threads start): the screen gets the game's fonts and pictures, and
 * from now on its own thread draws it.
 */
void plat_rom_loaded(void) {
    LightLock_Lock(&sConsoleLock);
    bs_load_assets();
    apply_bottom_look(settings_get("bottomstyle", 0));
    screen_changed();
    LightLock_Unlock(&sConsoleLock);
    sCopyLockOn = plat_switch("DKR_BS_COPY_LOCK", 1) != 0;
    screen_thread_start(sRcpCore == 1 ? 0 : sRcpCore);
    sLogAsync = !plat_switch("DKR_LOG_SYNC", 0);
}

/* The buttons (see bs_set_buttons). */
void plat_3ds_set_buttons(const char *const *labels, int count) {
    console_lock_timed();
    bs_set_buttons(labels, count);
    screen_changed();
    LightLock_Unlock(&sConsoleLock);
}

/* A line of text in place of the buttons. */
void plat_3ds_panel_text(const char *text) {
    LightLock_Lock(&sConsoleLock);
    bs_set_panel_text(text);
    screen_changed();
    LightLock_Unlock(&sConsoleLock);
}

/* The Settings menu's page, or NULL when it closes. */
void plat_3ds_menu_draw(const BsMenu *menu) {
    LightLock_Lock(&sConsoleLock);
    bs_show_menu(menu);
    screen_changed();
    LightLock_Unlock(&sConsoleLock);
}

void update_3ds_race_changed(int racing);

/*
 * The race HUD (race_hud.h), from the game thread once a frame, or NULL after a race (a menu's companion between
 * races). The screen's thread draws the newest one when it gets to it; the panel's buttons change (Pause joins
 * Settings) when a race starts or ends.
 */
int plat_race_hud_screen(void) {
    return 1;
}

/* Whether the bottom screen shows something over the race HUD (the Settings menu, the profiler's lines). */
int plat_race_hud_covered(void) {
    return bs_race_hud_covered();
}

/* Whether a HUD only differs from the last one drawn in what moves every frame (the timer and the map). */
static int same_standing(const RaceHud *a, const RaceHud *b) {
    int i;
    if (a->mode != b->mode || a->position != b->position || a->lap != b->lap || a->item != b->item ||
        a->itemLevel != b->itemLevel || a->itemCount != b->itemCount || a->bananas != b->bananas ||
        a->finished != b->finished || a->silverCoins != b->silverCoins || a->racersLeft != b->racersLeft ||
        a->balloons != b->balloons || a->racerCount != b->racerCount) {
        return 0;
    }
    for (i = 0; i < a->racerCount && i < RACE_HUD_RACERS; i++) {
        if (a->racers[i].score != b->racers[i].score || a->racers[i].carrying != b->racers[i].carrying ||
            a->racers[i].out != b->racers[i].out) {
            return 0;
        }
    }
    return 1;
}

/* A copy of the bottom screen as last drawn (RGB565, 320x240), for the Tools page's screen picture. */
void plat_3ds_bottom_picture(unsigned short *out) {
    LightLock_Lock(&sConsoleLock);
    memcpy(out, sImage, sizeof(sImage));
    LightLock_Unlock(&sConsoleLock);
}

/* The bottom screen's look (Race HUD page, port_race_hud.c). */
void plat_set_bottom_style(int style) {
    LightLock_Lock(&sConsoleLock);
    apply_bottom_look(style);
    screen_changed();
    LightLock_Unlock(&sConsoleLock);
}

void plat_set_race_hud(const RaceHud *hud) {
    static int sShown, sRacing, sEpoch = -1;
    static u64 sIntervalNs = 66000000ULL;
    static RaceHud sLast;
    static u64 sLastNs;
    u64 now = svcGetSystemTick() / (SYSCLOCK_ARM11 / 1000000) * 1000;
    int racing = hud != NULL && hud->mode < RACE_HUD_MODE_FIRST_MENU;
    if (sEpoch != gPlatSwitchEpoch) {
        // DKR_BS_HUD_MS (P36, a switch bench entry): the race HUD's redraw interval. On an Old 3DS the screen's thread
        // shares the game's core.
        int ms = plat_switch("DKR_BS_HUD_MS", 66);
        sEpoch = gPlatSwitchEpoch;
        sIntervalNs = (u64) (ms > 0 ? ms : 66) * 1000000ULL;
    }
    if (hud != NULL && sShown) {
        // A menu's companion only changes with what the menu has highlighted. In a race, the timer and the map move
        // every frame; 15 redraws a second is plenty for them, which keeps the screen's thread from taking much of
        // its core. A change of place, lap, item, bananas or scores is drawn straight away.
        if (!racing ? memcmp(hud, &sLast, sizeof(*hud)) == 0
                    : now - sLastNs < sIntervalNs && same_standing(hud, &sLast)) {
            return;
        }
    }
    // DKR_BS_COPY_LOCK: a race HUD update that finds the screen thread holding the lock (it can be held off by the
    // walk with it) tries again next frame instead of waiting.
    // The choice is made once: screen_changed() on another thread (the watchdog's status lines) can rewrite
    // sCopyLockOn between two looks, which would leave the lock untaken here and then released.
    if (sCopyLockOn > 0 && racing && sShown && hud != NULL) {
        if (LightLock_TryLock(&sConsoleLock) != 0) {
            return;
        }
    } else {
        LightLock_Lock(&sConsoleLock);
    }
    sShown = hud != NULL;
    if (hud != NULL) {
        sLast = *hud;
        sLastNs = now;
    }
    bs_set_race_hud(hud);
    screen_changed();
    LightLock_Unlock(&sConsoleLock);
    if (racing != sRacing) {
        sRacing = racing;
        update_3ds_race_changed(sRacing);
    }
}

/*
 * The first-run setup (port_setup.c, setup_screen.h): the game thread's pages, drawn over the whole screen, buttons
 * and all; while they show, every tap goes to them (plat_3ds_setup_touch), and the game thread takes it.
 */
static volatile int sSetupShown;
static volatile int sSetupTap = SETUP_HIT_NONE;

int plat_first_run_setup(void) {
    return 1;
}

int plat_system_french(void) {
    u8 language = CFG_LANGUAGE_EN;
    if (R_SUCCEEDED(cfguInit())) {
        CFGU_GetSystemLanguage(&language);
        cfguExit();
    }
    return language == CFG_LANGUAGE_FR;
}

int plat_can_60fps(void) {
    return sNew3DS;
}

void plat_set_setup_screen(const SetupScreen *screen) {
    LightLock_Lock(&sConsoleLock);
    bs_set_setup(screen);
    sSetupShown = screen != NULL;
    screen_changed();
    LightLock_Unlock(&sConsoleLock);
}

int plat_take_setup_tap(void) {
    int tap = sSetupTap;
    sSetupTap = SETUP_HIT_NONE;
    return tap;
}

/* Debug: the First-run setup row closes the Settings menu so that the setup has the screen (update_3ds.c). */
static volatile int sCloseMenu;

void plat_request_close_menu(void) {
    sCloseMenu = 1;
}

int plat_3ds_take_close_menu(void) {
    int closing = sCloseMenu;
    sCloseMenu = 0;
    return closing;
}

/* A touch (update_3ds_touch): nonzero if the setup is showing, which takes it. */
int plat_3ds_setup_touch(int x, int y) {
    int hit;
    if (!sSetupShown) {
        return 0;
    }
    LightLock_Lock(&sConsoleLock);
    hit = bs_setup_hit(x, y);
    LightLock_Unlock(&sConsoleLock);
    if (hit != SETUP_HIT_NONE) {
        sSetupTap = hit;
    }
    return 1;
}

/* The profiler's readout, under the messages. */
void plat_overlay_show(const char *text) {
    console_lock_timed();
    bs_set_overlay(text);
    screen_changed();
    LightLock_Unlock(&sConsoleLock);
}

void plat_overlay_graph(const unsigned char *halfMs, const unsigned char *kinds, int count) {
    console_lock_timed();
    bs_set_frame_graph(halfMs, kinds, count);
    screen_changed();
    LightLock_Unlock(&sConsoleLock);
}

int plat_overlay_tap(int x, int y) {
    int shown;
    LightLock_Lock(&sConsoleLock);
    shown = bs_race_hud_covered();
    LightLock_Unlock(&sConsoleLock);
    return shown && prof_monitor_tap(x, y);
}

/* A line among the status messages that is not logged (the bug report's question at start). */
void plat_3ds_console_line(const char *text) {
    LightLock_Lock(&sConsoleLock);
    bs_add_message(text);
    screen_changed();
    LightLock_Unlock(&sConsoleLock);
}

void plat_3ds_console_clear(void) {
    LightLock_Lock(&sConsoleLock);
    bs_clear_messages();
    screen_changed();
    LightLock_Unlock(&sConsoleLock);
}

void plat_status(const char *fmt, ...) {
    char buffer[256];
    va_list args;
    va_start(args, fmt);
    va_list french;
    va_copy(french, args);
    vsnprintf(buffer, sizeof(buffer), fmt, args);
    va_end(args);
    log_line("", buffer);
    // The log stays English; the bottom screen shows the game's language (port_text).
    if (port_text_french()) {
        char shown[256];
        vsnprintf(shown, sizeof(shown), port_text(fmt), french);
        plat_3ds_console_line(port_text(shown));
    } else {
        plat_3ds_console_line(buffer);
    }
    va_end(french);
}

static void status_lines(const char *first, const char *second) {
    LightLock_Lock(&sConsoleLock);
    bs_set_status_line(0, first);
    bs_set_status_line(1, second);
    screen_changed();
    LightLock_Unlock(&sConsoleLock);
}

/*
 * The watchdog shows the progress counters (plat.h) at the bottom of the bottom screen once a second, and logs them
 * every few seconds for the first minute. Its thread has the highest priority an application can use, so it keeps
 * running even if a game thread never yields; if its line stops updating, the whole system is stuck (for example
 * the GPU).
 */
long port_autorun_enabled(void);
void port_describe_game_state(char *buffer, long size);
extern volatile unsigned long gPortEventsDropped;
extern volatile unsigned long gPortEventsWaiting;
void port_describe_sched(char *buffer, long size);
void port_describe_threads(char *buffer, long size);
void port_describe_rcp(char *buffer, long size);

/*
 * What every part of the emulated N64 is doing, logged 3 seconds into a stall (so a bug report sent soon after has it)
 * and again with the hang log: the game's stage, the scheduler, the RCP workers, the queue each N64 thread is blocked
 * on, and how busy the cores were over the last second (busy cores with nothing moving mean a thread is spinning;
 * idle ones mean the threads are waiting on each other).
 */
static void log_stall_state(int seconds, unsigned idlePct, unsigned renderIdlePct) {
    char text[512];
    snprintf(text, sizeof(text), "stalled %d s: game core idle %u%%, render core idle %u%%, %lu done messages waiting, "
             "%lu event messages lost, %lu sound events dropped, %lu empty sound queues\n", seconds, idlePct,
             renderIdlePct, gPortEventsWaiting, gPortEventsDropped, (unsigned long) gPortAudioEventsDropped,
             (unsigned long) gPortAudioQueueEmpty);
    log_line("watchdog: ", text);
    port_describe_game_state(text, sizeof(text));
    log_line("watchdog: ", text);
    port_describe_sched(text, sizeof(text));
    log_line("watchdog: ", text);
    port_describe_rcp(text, sizeof(text));
    log_line("watchdog: ", text);
    port_describe_threads(text, sizeof(text));
    log_line("watchdog: ", text);
}

/*
 * A renderer that has drawn nothing for 20 seconds (outside the HOME menu) is taken as a hang: the recent log is saved
 * to hang_log.txt, which the bug report on the next launch sends, and during the unattended test run the hang is
 * written down for the next launch to record (port_autorun.c). Both files go again if drawing resumes.
 */
/* The flight recorder as it is, 3 and 20 seconds into a stall: a freeze that ends with the power button leaves it
 * for the next start's report (bugreport_3ds.c). Removed if drawing resumes. */
static void save_recording(void) {
#if PLAT_DEBUG_TOOLS
    char path[256];
    snprintf(path, sizeof(path), "%s/hang_rec.bin", plat_data_dir());
    plat_save_file(path, rec_state(), sizeof(RecState));
#endif
}

static void check_for_hang(int framesDrawn, int *stalledSeconds, int *written, unsigned idlePct,
                           unsigned renderIdlePct) {
    static char sRecent[40 * 1024];
    char path[256], logPath[256], text[160];
    snprintf(path, sizeof(path), "%s/autorun_hang.txt", plat_data_dir());
    snprintf(logPath, sizeof(logPath), "%s/hang_log.txt", plat_data_dir());
    if (framesDrawn || sPauseRequested) {
        if (*stalledSeconds >= 3) {
            char recPath[256];
            snprintf(recPath, sizeof(recPath), "%s/hang_rec.bin", plat_data_dir());
            remove(recPath);
        }
        *stalledSeconds = 0;
        if (*written) {
            *written = 0;
            remove(path);
            remove(logPath);
        }
        return;
    }
    // Idle meters are not started here: they spin at the idle thread's priority and would starve it during start-up.
    if (++*stalledSeconds == 3) {
        log_stall_state(*stalledSeconds, idlePct, renderIdlePct);
        save_recording();
        plat_3ds_log_tail_write("stall");
    }
    if (*stalledSeconds == 20) {
        snprintf(text, sizeof(text), "renderer stuck while %s (gfx %u/%u, vi %u)\n",
                 gPlatGfxStage != NULL ? gPlatGfxStage : "-", gPlatCounters[PLAT_COUNTER_GFX_QUEUED],
                 gPlatCounters[PLAT_COUNTER_GFX_DONE], gPlatCounters[PLAT_COUNTER_VI]);
        log_line("watchdog: ", text);
        log_stall_state(*stalledSeconds, idlePct, renderIdlePct);
        *written = 1;
        if (port_autorun_enabled()) {
            plat_save_file(path, text, strlen(text));
        }
        plat_save_file(logPath, sRecent, plat_log_recent(sRecent, sizeof(sRecent)));
        save_recording();
        plat_3ds_log_tail_write("stall");
    }
}

/*
 * DKR_HOME_WATCH (default 1, both consoles; 0 = none): insurance lines in the HOME trace from the watchdog's thread,
 * past every hook of ours (proposals/3ds-code-review-0.4.md): when the GPU right goes (libctru's GSPGPU_ReleaseRight,
 * after the DSP's sleep), when the application is no longer active (APT_JumpToHomeMenu), then every 5 s "still
 * alive while away". A report that ends after "the DSP is asleep" then says how far libctru got, and whether the
 * application's threads still ran. Only while the game is away for the HOME menu or sleep (the trace file means that).
 */
static void home_watch(void) {
    static int sWasRight = 1, sWasActive = 1, sAwaySeconds, sOn = -1, sEpoch;
    int right, active;
    if (sOn < 0 || sEpoch != gPlatSwitchEpoch) { // (read again when a bench row changes it: Bench 39)
        sEpoch = gPlatSwitchEpoch;
        sOn = plat_switch("DKR_HOME_WATCH", 1) != 0;
    }
    if (!sOn || !sAwayPause) {
        sWasRight = sWasActive = 1;
        sAwaySeconds = 0;
        return;
    }
    right = gspHasGpuRight();
    active = aptIsActive();
    if (sWasRight && !right) {
        plat_3ds_home_trace("watchdog: the GPU right is gone (libctru released it for the HOME menu)");
    }
    if (sWasActive && !active) {
        plat_3ds_home_trace("watchdog: the application is no longer active (the HOME menu has it)");
    }
    sWasRight = right;
    sWasActive = active;
    if (++sAwaySeconds % 5 == 0) {
        char line[96];
        snprintf(line, sizeof(line), "watchdog: still alive while away (%d s, GPU right %s, %s)", sAwaySeconds,
                 right ? "held" : "gone", active ? "active" : "not active");
        plat_3ds_home_trace(line);
    }
}

static void watchdog(void *arg) {
    unsigned int last[PLAT_COUNTER_COUNT];
    int seconds = 0, stalledSeconds = 0, hangWritten = 0;
    unsigned long long lastIdle = 0, lastRenderIdle = 0;

    (void) arg;
    memset(last, 0, sizeof(last));
    for (;;) {
        char line[2][64];
        unsigned int now[PLAT_COUNTER_COUNT];
        int i;

        svcSleepThread(1000000000LL);
        seconds++;
        home_watch();
#if PLAT_DEBUG_TOOLS
        log_tail_tick();
#endif
        for (i = 0; i < PLAT_COUNTER_COUNT; i++) {
            now[i] = gPlatCounters[i];
        }
        snprintf(line[0], sizeof(line[0]), "%3ds vi%+4d gfx %u/%u aud%+4d sys%+3d", seconds,
                 (int) (now[PLAT_COUNTER_VI] - last[PLAT_COUNTER_VI]), now[PLAT_COUNTER_GFX_QUEUED],
                 now[PLAT_COUNTER_GFX_DONE], (int) (now[PLAT_COUNTER_AUDIO] - last[PLAT_COUNTER_AUDIO]),
                 (int) (now[PLAT_COUNTER_MAIN] - last[PLAT_COUNTER_MAIN]));
        // Sound gaps and drops, textures without memory, free GPU (linear) and CPU (heap) memory in tenths of a MB.
        {
            // v31 (DKR_WATCHDOG_LIGHT, Old 3DS): the free memory is counted every 5th second (when it is logged), not
            // every second. Counting walks the heap's free lists with its lock held at the highest priority on the
            // game's core, so the game (and any malloc it makes) waits for it; how long it takes is logged when over
            // 0.5 ms.
            static unsigned long sGpuFree, sHeapFree;
            static int sLight = -1;
            if (sLight < 0 || seconds % 5 == 0) {
                sLight = plat_switch("DKR_WATCHDOG_LIGHT", !sNew3DS) != 0;
            }
            if (!sLight || seconds % 5 == 0 || seconds <= 1) {
                unsigned long long start = plat_time_ns(), spent;
                struct mallinfo info = mallinfo();
                sGpuFree = linearSpaceFree() / (1024 * 1024 / 10);
                sHeapFree = (info.fordblks + (__ctru_heap_size - info.arena)) / (1024 * 1024 / 10);
                spent = plat_time_ns() - start;
                if (spent > 500000) {
                    rec_event("watchdog: counting free memory took %.2f ms", spent / 1e6);
                }
            }
            snprintf(line[1], sizeof(line[1]), "gap %u drop %u textures %u GPU %lu.%luM heap %lu.%luM",
                     now[PLAT_COUNTER_AUDIO_UNDERRUN], now[PLAT_COUNTER_AUDIO_DROPPED],
                     now[PLAT_COUNTER_TEXTURE_FAILED], sGpuFree / 10, sGpuFree % 10, sHeapFree / 10, sHeapFree % 10);
        }
        {
            // A full sound event queue loses events (and, before the fix in csplayer.c, froze the game).
            static u32 sLoggedDropped, sLoggedEmpty;
            u32 dropped = gPortAudioEventsDropped, empty = gPortAudioQueueEmpty;
            if (dropped != sLoggedDropped || empty != sLoggedEmpty) {
                char text[96];
                snprintf(text, sizeof(text), "sound events dropped %lu, empty sound queues %lu\n",
                         (unsigned long) dropped, (unsigned long) empty);
                log_line("watchdog: ", text);
                sLoggedDropped = dropped;
                sLoggedEmpty = empty;
            }
        }
        {
            // Idle time is only counted while the profiler runs (a test run turns it on); 0 otherwise.
            unsigned long long idle = sIdleNs, renderIdle = sRcpCore > 1 ? sRenderIdleNs : sIdleNs;
            unsigned idlePct = lastIdle != 0 ? (unsigned) ((idle - lastIdle) / 10000000ULL) : 0;
            unsigned renderIdlePct = lastRenderIdle != 0 ? (unsigned) ((renderIdle - lastRenderIdle) / 10000000ULL) : 0;
            lastIdle = idle;
            lastRenderIdle = renderIdle;
            check_for_hang(now[PLAT_COUNTER_GFX_DONE] != last[PLAT_COUNTER_GFX_DONE], &stalledSeconds, &hangWritten,
                           idlePct, renderIdlePct);
        }
        memcpy(last, now, sizeof(last));

        // The status lines at the bottom of the screen, cut to fit.
        line[0][39] = line[1][39] = '\0';
        status_lines(line[0], line[1]);

        if (seconds % 5 == 0 && seconds <= 60) {
            log_line("watchdog: ", line[0]);
            log_line("watchdog: ", line[1]);
        } else if (seconds % 5 == 0) {
            // After the first minute only the flight recorder's timeline gets them (the log file would grow).
            rec_event("watchdog: %s", line[0]);
            rec_event("watchdog: %s", line[1]);
        }
    }
}

static void watchdog_start(void) {
    if (threadCreate(watchdog, NULL, 8 * 1024, 0x18, 0, true) == NULL) {
        plat_log("watchdog: could not create its thread");
    }
}

void plat_fatal(const char *fmt, ...) {
    static PrintConsole sTopConsole;
    char buffer[512];
    va_list args;

    va_start(args, fmt);
    vsnprintf(buffer, sizeof(buffer), fmt, args);
    va_end(args);
    svcOutputDebugString(buffer, strlen(buffer));
    log_line("FATAL: ", buffer);

    // Shown as text on the top screen (the system error dialog does not appear in every emulator).
    consoleInit(GFX_TOP, &sTopConsole);
    printf("\x1b[2J\x1b[2;1H\x1b[31mDiddy Kong Racing could not start\x1b[0m\n\n%s\n\n\nPress START to exit.\n", buffer);

    if (threadGetCurrent() != NULL) {
        // Not the main thread: the main loop keeps the application responsive.
        for (;;) {
            svcSleepThread(1000000000LL);
        }
    }
    while (aptMainLoop()) {
        hidScanInput();
        if (hidKeysDown() & KEY_START) {
            break;
        }
        gfxFlushBuffers();
        gfxSwapBuffers();
        gspWaitForVBlank();
    }
    gfxExit();
    exit(1);
}

/* The 60 fps step check runs only in the host build (port/host/host_stepdiff.c). */
void plat_step_diff(int updateRate, void (*step)(long), void (*reinput)(long), int context) {
    (void) updateRate;
    (void) step;
    (void) reinput;
    (void) context;
}
