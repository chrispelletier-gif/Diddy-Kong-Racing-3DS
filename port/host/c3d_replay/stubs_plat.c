/*
 * The platform (port/src/plat) and profiler functions the 3DS backend calls, for the replay on the PC. Switches
 * (plat_switch) read environment variables like the game's do, with no settings file: the replay runs with each
 * switch's default unless the caller sets it, and plat_old_3ds() is REPLAY_OLD3DS (port/tools/backend_replay.py runs
 * both). Logs go to stderr, never into the replay's output.
 */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <3ds.h>

#include "plat/plat.h"
#include "plat/profile.h"
#include "plat/settings.h"
#include "replay.h"

volatile unsigned int gPlatCounters[PLAT_COUNTER_COUNT];
volatile int gPortTexLateRun; // port_autorun.c (the replay sets DKR_TEX_LATE_CHECK itself)
const char *volatile gPlatGfxStage;
volatile int gPlatSnapshotRequested;
volatile int gPlatSnapshotSaved;
volatile int gPlatSwitchEpoch;

int replay_old_3ds(void) {
    const char *v = getenv("REPLAY_OLD3DS");
    return v != NULL && atoi(v) != 0;
}

void replay_log(const char *fmt, ...) {
    va_list ap;
    if (getenv("REPLAY_QUIET") != NULL) {
        return;
    }
    va_start(ap, fmt);
    fputs("replay: ", stderr);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
}

int plat_old_3ds(void) {
    return replay_old_3ds();
}

const char *plat_getenv(const char *name) {
    return getenv(name);
}

/* REPLAY_SWITCH_LIST=file: every switch the backend reads, as "name fallback value" (the host build's
 * DKR_SWITCH_LIST; port/tools/release_switch_check.py compares a debug backend's list with a player's build's). */
int plat_switch(const char *name, int fallback) {
    static FILE *sList;
    static int sListState;
    const char *v = getenv(name);
    int value = v != NULL && v[0] != '\0' ? atoi(v) : fallback;
    if (sListState == 0) {
        const char *path = getenv("REPLAY_SWITCH_LIST");
        sList = path != NULL && path[0] != '\0' ? fopen(path, "a") : NULL;
        sListState = 1;
    }
    if (sList != NULL) {
        fprintf(sList, "%s %d %d\n", name, fallback, value);
        fflush(sList);
    }
    return value;
}

int settings_get(const char *key, int fallback) {
    (void) key;
    return fallback;
}
void settings_set(const char *key, int value) {
    (void) key;
    (void) value;
}

static void vlog(const char *fmt, va_list ap) {
    char line[1024];
    vsnprintf(line, sizeof(line), fmt, ap);
    replay_log("%s", line);
}
void plat_log(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vlog(fmt, ap);
    va_end(ap);
}
void plat_status(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vlog(fmt, ap);
    va_end(ap);
}
int plat_snprintf(char *buf, size_t size, const char *fmt, ...) {
    va_list ap;
    int n;
    va_start(ap, fmt);
    n = vsnprintf(buf, size, fmt, ap);
    va_end(ap);
    return n;
}
int plat_log_recent(char *out, int size) {
    if (size > 0) {
        out[0] = '\0';
    }
    return 0;
}
void plat_log_copy_to(const char *path) {
    (void) path;
}

/* A clock that moves 50 us each read: time based choices come out the same from run to run. */
static unsigned long long sNs;
unsigned long long plat_time_ns(void) {
    sNs += 50000;
    return sNs;
}
unsigned long long plat_ticks(void) {
    return plat_time_ns();
}
unsigned long long plat_ticks_per_second(void) {
    return 1000000000ULL;
}
extern void svcSleepThread(long long ns); // stubs_ctru.c: the GPU goes on meanwhile (REPLAY_SCREENS)
void plat_sleep_ns(unsigned long long ns) {
    svcSleepThread((long long) ns);
}

const char *plat_data_dir(void) {
    const char *d = getenv("REPLAY_DATA_DIR");
    return d != NULL ? d : "/nonexistent";
}
int plat_save_file(const char *path, const void *data, unsigned int size) {
    (void) path;
    (void) data;
    (void) size;
    return 0;
}
void plat_save_file_later(const char *path, void *data, unsigned int size) {
    (void) path;
    (void) data;
    (void) size;
}
int plat_load_file_start(const char *path, void *data, unsigned int size) {
    (void) path;
    (void) data;
    (void) size;
    return 0;
}
int plat_get_game_note(PlatGameNote *out) {
    (void) out;
    return 0;
}
void plat_format_game_note(const PlatGameNote *note, char *out, int size) {
    (void) note;
    if (size > 0) {
        out[0] = '\0';
    }
}

/* The settings the game would read from settings.txt: their defaults (plat_common.c). */
static int sFps60 = -1;
int plat_60fps_setting(void) {
    if (sFps60 < 0) {
        sFps60 = plat_switch("DKR_60FPS", 0) != 0;
    }
    return sFps60;
}
void plat_set_60fps_setting(int on) {
    sFps60 = on;
}
int plat_frame_retraces(void) {
    int pinned = plat_switch("DKR_FPS_PIN", 0);
    if (pinned == 20 || pinned == 30 || pinned == 60) {
        return 60 / pinned;
    }
    return plat_60fps_setting() ? 1 : 2;
}
int plat_frame_step(void) {
    return plat_frame_retraces();
}
/* The Old 3DS 60 fps mode (plat.h): off in the replay, whose recorded frames say what was drawn. */
volatile int gPlatStereoFrames;
int plat_o3ds_60_mode(void) {
    return 0;
}
int plat_o3ds_60_live(void) {
    return 0;
}
float plat_camera_near(void) {
    return plat_aspect_scale() > 1.0f ? 2.5f : 10.0f;
}
int plat_gpu_maths_setting(void) {
    return GFX_SURVEY_DEFAULT ? 3 : 0;
}
int plat_stereo_once_setting(void) {
    return 1;
}

/*
 * REPLAY_SCREENS=1 (stubs_ctru.c; backend_replay.py picture): REPLAY_HOME_EVERY=n opens the HOME menu every n frames,
 * in turn at a frame's top, with the last frame's jobs still queued, and at its end (gfxb_end_frame's stop).
 * REPLAY_HOME_LATE=1: every trip comes between a frame's start and its end instead, the renderer not stopped (it missed
 * plat_3ds_pause_renderer's 2 s).
 * REPLAY_SLIDER_AT=n raises the 3D slider at the n-th frame; REPLAY_SLIDER_EVERY=n moves it up or down every n frames.
 */
static int sScreensEnd; // 1: the HOME menu asked for while a frame is made
static int sScreensLate; // 1: opened before this frame's end
static int sScreensMid;  // 1: that trip, the renderer not stopped
void replay_apt_hooks(APT_HookType type);

void plat_3ds_quit_point(int parkedState) {
    if (parkedState == 1 && sScreensEnd == 1) { // PLAT_3DS_PARKED_GPU_IDLE
        sScreensEnd = 0;
        replay_apt_hooks(APTHOOK_ONSUSPEND);
        replay_screens_home();
        replay_apt_hooks(APTHOOK_ONRESTORE);
    }
}

/*
 * The replay's "home" check (backend_replay.py home; DKR_HOME_SAFE, plat_3ds.c): REPLAY_AWAY_AT_COPY=n asks for the
 * HOME menu's pause right after the load's n-th GPU copy, as libctru's hook would while a load copies textures to
 * VRAM. From then on no copy may be handed to the GPU until the renderer stops for it (plat_3ds_away_point, which
 * here counts as the HOME menu closing at once); the frame being drawn may end. replay_away_line prints what
 * happened; "home_wrong 1" if a copy went through first or the renderer never stopped.
 */
static int sAwayAt = -2;
static int sAwayOn, sAwayStopped;
static unsigned int sAwayCopies, sAwayJobsBefore;

static void away_read(void) {
    if (sAwayAt == -2) {
        const char *env = getenv("REPLAY_AWAY_AT_COPY");
        sAwayAt = env != NULL ? atoi(env) : -1;
    }
}

/*
 * REPLAY_HOME_AT=n (backend_replay.py home; DKR_HOME_GAS, gfx_c3d.c): at the top of the n-th frame the renderer stops,
 * and every APT hook runs for the HOME menu and back, citro3d's own included (REPLAY_HOME_LID=1: for sleep and back).
 * replay_home_line prints the karts copied up to then and since, and citro3d's flags left at the end of the frame after.
 */
static int sHomeAt = -1, sHomeFrame, sHomeNow, sHomeDone;
static unsigned int sHomeHits, sHomeFlags;
static aptHookCookie sHomeCookie;
extern struct {
    gxCmdQueue_s gxQueue;
    u32 *cmdBuf;
    size_t cmdBufSize;
    float cmdBufUsage;
    u32 flags;
} __C3D_Context; // citro3d's (internal.h), as far as its flags
void gfxb_3ds_home_restored(void) __attribute__((weak));
void gfxb_3ds_home_picture(void) __attribute__((weak));
void gfxb_3ds_home_check_out(void) __attribute__((weak)); // DKR_HOME_VRAM_CHECK (gpu_home_check.inc)
void gfxb_3ds_home_check_back(void) __attribute__((weak));
int plat_3ds_renderer_paused(void) {
    return !sScreensMid;
}
void gfxb_kart_chunk_stats(unsigned int out[7]) __attribute__((weak));
void replay_apt_hooks(APT_HookType type);

static unsigned int home_hits(void) {
    unsigned int k[7] = { 0 };
    if (gfxb_kart_chunk_stats != NULL) {
        gfxb_kart_chunk_stats(k);
    }
    return k[0];
}

static void home_last_hook(APT_HookType hook, void *param) { // main_3ds.c apt_hook_last
    (void) param;
    if (hook == APTHOOK_ONSUSPEND && gfxb_3ds_home_picture != NULL && replay_screen_model()) {
        gfxb_3ds_home_picture();
        if (gfxb_3ds_home_check_out != NULL) {
            gfxb_3ds_home_check_out();
        }
    }
    if (hook == APTHOOK_ONRESTORE && gfxb_3ds_home_restored != NULL) {
        gfxb_3ds_home_restored();
        if (gfxb_3ds_home_check_back != NULL && replay_screen_model()) {
            gfxb_3ds_home_check_back();
        }
    }
}

/* Before the backend starts citro3d, as main_3ds.c does, so that the hook runs after citro3d's. */
void replay_home_init(void) {
    const char *env = getenv("REPLAY_HOME_AT");
    sHomeAt = env != NULL ? atoi(env) : -1;
    aptHook(&sHomeCookie, home_last_hook, NULL);
}

void replay_home_frame_start(void) {
    const char *slider = getenv("REPLAY_SLIDER_AT"), *every = getenv("REPLAY_HOME_EVERY");
    sHomeNow = ++sHomeFrame == sHomeAt;
    if (slider != NULL && sHomeFrame == atoi(slider)) {
        OS_SharedConfig->slider_3d = 1.0f;
    }
    if (getenv("REPLAY_SLIDER_EVERY") != NULL && sHomeFrame % atoi(getenv("REPLAY_SLIDER_EVERY")) == 0) {
        OS_SharedConfig->slider_3d = OS_SharedConfig->slider_3d > 0.0f ? 0.0f : 1.0f;
    }
    sScreensEnd = sScreensLate = 0;
    if (every != NULL && getenv("REPLAY_HOME_LATE") != NULL) {
        sScreensLate = replay_screen_model() && sHomeFrame % atoi(every) == 0;
    } else if (every != NULL && replay_screen_model() && sHomeFrame % atoi(every) == 0) {
        if (sHomeFrame / atoi(every) % 2) {
            sHomeNow = 1;
        } else {
            sScreensEnd = 1;
        }
    }
}

void replay_home_frame_mid(void) {
    if (sScreensLate) {
        sScreensLate = 0;
        sScreensMid = 1;
        replay_apt_hooks(APTHOOK_ONSUSPEND);
        replay_screens_home();
        replay_apt_hooks(APTHOOK_ONRESTORE);
        sScreensMid = 0;
    }
}

void replay_home_frame_end(void) {
    replay_screens_report();
    if (sHomeDone && sHomeFrame == sHomeAt + 1) {
        sHomeFlags = __C3D_Context.flags;
    }
}

void replay_home_line(void) {
    if (sHomeAt > 0) {
        printf("return_done %d return_flags %u return_hits_before %u return_hits_after %u ", sHomeDone, sHomeFlags,
               sHomeHits, home_hits() - sHomeHits);
    }
}

static int sFrameCopies;

/* gfx_c3d.c promote_textures: copies queued in the frame being drawn (which may end before the renderer stops). */
void replay_frame_copies(int on) {
    // REPLAY_AWAY_AT_PROMOTE=n (A3, DKR_HOME_QUEUE): the HOME menu asked during the n-th frame that moves textures to
    // VRAM (promote_textures), so the renderer stops at a frame's top with more moves to come.
    static int sAt = -2, sPromotes;
    if (sAt == -2) {
        const char *env = getenv("REPLAY_AWAY_AT_PROMOTE");
        sAt = env != NULL ? atoi(env) : -1;
    }
    away_read();
    if (on && sAt > 0 && ++sPromotes == sAt && !sAwayStopped) {
        sAwayOn = 1;
        if (sAwayAt <= 0) {
            sAwayAt = 1; // (The report line is printed)
            sAwayCopies = 1;
        }
    }
    sFrameCopies = on;
}

/* From the GX job stubs (stubs_ctru.c): copy nonzero for a texture copy. */
void replay_away_job(int copy) {
    away_read();
    if (sAwayOn && copy && !sFrameCopies) {
        sAwayJobsBefore++; // A load's copy handed to the GPU after the HOME menu asked (the frame being drawn ends)
    }
    if (copy && sAwayAt > 0 && ++sAwayCopies == (unsigned int) sAwayAt && !sAwayStopped) {
        sAwayOn = 1;
    }
}

int plat_3ds_renderer_should_park(void) {
    return sAwayOn || sScreensEnd == 1;
}
int plat_3ds_home_safe(void) {
    return plat_switch("DKR_HOME_SAFE", 1) != 0;
}
int plat_3ds_away_requested(void) {
    return (sAwayOn || sHomeNow) && plat_3ds_home_safe();
}
void replay_queue_suspend(void);
unsigned int replay_queue_dropped(void);
void plat_3ds_away_point(void) {
    if (sHomeNow) {
        const char *lid = getenv("REPLAY_HOME_LID");
        int sleep = lid != NULL && atoi(lid) != 0;
        sHomeNow = 0;
        sHomeDone = 1;
        sHomeHits = home_hits();
        replay_apt_hooks(sleep ? APTHOOK_ONSLEEP : APTHOOK_ONSUSPEND);
        if (!sleep) {
            replay_screens_home();
        }
        replay_apt_hooks(sleep ? APTHOOK_ONWAKEUP : APTHOOK_ONRESTORE);
    }
    if (plat_3ds_away_requested()) {
        if (replay_screen_model()) { // Between a load's copies: the whole trip (backend_replay.py picture)
            replay_apt_hooks(APTHOOK_ONSUSPEND);
            replay_screens_home();
            replay_apt_hooks(APTHOOK_ONRESTORE);
        }
        replay_queue_suspend(); // citro3d's HOME hook stops the GPU queue (and clears what never started)
        sAwayOn = 0; // Back from the HOME menu at once
        sAwayStopped = 1;
    }
}
void plat_3ds_home_trace(const char *what) {
    (void) what;
}

void replay_away_line(void) {
    away_read();
    if (sAwayAt <= 0) {
        return;
    }
    printf("home_dropped %u ", replay_queue_dropped());
    printf("home_asked_after_copy %d home_copies %u home_stopped %d home_jobs_before_stop %u home_wrong %d ", sAwayAt,
           sAwayCopies, sAwayStopped, sAwayJobsBefore,
           sAwayCopies >= (unsigned int) sAwayAt && (!sAwayStopped || sAwayJobsBefore > 0));
}

/* The two-core renderer: on the 3DS the backend runs on its own core (DKR_SPLIT_RENDER, on by default). */
int gfx_split_active(void) {
    return plat_switch("REPLAY_SPLIT", 1);
}

/*
 * The two-core renderer's call records (gfx_split.c), as DKR_WALK_VERTS (PR #563) queues a draw the walk made: here
 * the record runs as soon as it is committed, on the one thread, in the order the walk made it. Records over a
 * quarter of the 3DS's ring are refused, as there.
 */
#define REPLAY_CALL_BYTES (256 * 1024)
static void (*sCallFn)(void *);
static unsigned long long sCallRoom[REPLAY_CALL_BYTES / 8];

void *gfx_split_call_reserve(void (*fn)(void *), unsigned int bytes) {
    if (bytes > REPLAY_CALL_BYTES) {
        return NULL;
    }
    sCallFn = fn;
    return sCallRoom;
}

void gfx_split_call_commit(void *payload) {
    sCallFn(payload);
}

void gfx_split_call_commit_shrink(void *payload, unsigned int bytes) {
    (void) bytes;
    sCallFn(payload);
}

void bugreport_request(void) {
}

/* The profiler is off: nothing is timed. */
int prof_enabled(void) {
    return 0;
}
int prof_recording(void) {
    return 0;
}
void prof_add(int stage, unsigned long long ns) {
    (void) stage;
    (void) ns;
}
void prof_part(int part, unsigned long long ns) {
    (void) part;
    (void) ns;
}
unsigned long long prof_clock_read_cost(void) {
    return 0;
}
const char *prof_kind_name(int kind) {
    (void) kind;
    return "kind";
}

/* P56 K2 (#567): the backend reads the CPU counters at frame start on the renderer's core; none here. */
int plat_pmu_on(void) {
    return 0;
}
void plat_pmu_frame(int slot) {
    (void) slot;
}

/* P59 C: no bottom screen in the replay */
void plat_screen_hang_info(char *out, int size) {
    snprintf(out, (size_t) size, "  bottom screen: n/a\n");
}

/* P59 E: the self-checks' totals are the test run's; the replay only reports them */
void plat_check_report(const char *name, int wrong) {
    static int sSaid;
    if (wrong && sSaid < 4) {
        sSaid++;
        plat_log("check reported wrong: %s", name); // (build 11: the first few, so a host test can see a report)
    }
}

/* P60 A2: the VFP mode is the 3DS's only. */
void plat_vfp_frame(const char *thread) {
    (void) thread;
}

/* P53 round 3: the backend's timeline events (race-start VRAM copies) go nowhere in the replay. */
void rec_event(const char *fmt, ...) {
    (void) fmt;
}

/* Graphics upgrades (gfx_backend.h): the walk's sharpness bias and the last finished picture (src/gfx/gx_screen.c),
 * neither of which a replay has: no bias, and the picture never wanted. */
float gGfxSharpBias;
volatile int gGfxScreenWant, gGfxScreenReady;
unsigned int *gfx_screen_begin(void) {
    return NULL;
}
void gfx_screen_end(void) {
}
