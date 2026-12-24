/* Nintendo 3DS frontend: system setup and the main (APT) loop. */
#include <3ds.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#include "dim_3ds.h"
#include "exbanner_3ds.h"
#include "menu_3ds.h"
#include "plat/controls.h"
#include "plat/options.h"
#include "plat/plat.h"

void port_boot(void);
void port_si_flush(void);
int bugreport_boot(void);
void bugreport_start(void);
void bugreport_reserve_network(void);
void bugreport_clean_exit(void);
void bugreport_watch_thread(const char *name);
void plat_3ds_console_init(void);
void plat_3ds_console_line(const char *text);
void plat_3ds_console_clear(void);
void update_3ds_start(const char *selfPath);
/* The Sound page (audio_ndsp.c). */
int sound_option_count(void);
const char *sound_option_label(int i);
void sound_option_value(int i, char *out, int size);
void sound_option_change(int i, int step);
int sound_option_in_race(int i);
const char *sound_option_hint(int i);
int port_autorun_enabled(void);
/* The Camera page (port_camera.c). */
int race_hud_option_count(void);
const char *race_hud_option_label(int i);
void race_hud_option_value(int i, char *out, int size);
void race_hud_option_change(int i, int step);
const char *race_hud_option_hint(int i);
int camera_option_count(void);
const char *camera_option_label(int i);
void camera_option_value(int i, char *out, int size);
void camera_option_change(int i, int step);
const char *camera_option_hint(int i);
int port_modern_camera(void);
/* The Start-up page (port_intro.c). */
int intro_option_count(void);
const char *intro_option_label(int i);
void intro_option_value(int i, char *out, int size);
void intro_option_change(int i, int step);
const char *intro_option_hint(int i);
int intro_option_in_race(int i);
/* The Saves page (saves_3ds.c). */
int saves_option_count(void);
const char *saves_option_label(int i);
void saves_option_value(int i, char *out, int size);
void saves_option_change(int i, int step);
const char *saves_option_hint(int i);

static volatile int sQuitRequested;

void plat_request_quit(void) {
    sQuitRequested = 1;
}

/*
 * Leaving the game for the HOME menu or closing the lid. Saves are written to the SD card shortly after the game makes
 * them; make sure none are lost. The renderer must not draw while the HOME menu has the GPU or the console sleeps (the
 * GPU hung when it did), so it waits at the start of a frame, which also holds the game and its sound, until the game
 * is back. And a race is paused, as START would, so it does not carry on the moment the game comes back.
 */
static aptHookCookie sAptCookie;
static void apt_hook(APT_HookType hook, void *param) {
    (void) param;
    switch (hook) {
        case APTHOOK_ONSUSPEND:
        case APTHOOK_ONSLEEP:
            plat_log("%s: pausing", hook == APTHOOK_ONSLEEP ? "sleep" : "home menu");
            plat_3ds_home_trace(hook == APTHOOK_ONSLEEP ? "(sleep) saves, then the renderer" : "saves, then the renderer");
            port_si_flush();
            plat_request_game_pause();
            plat_3ds_pause_renderer(1);
            dim_3ds_away(1); // the player's brightness back while away
            // DKR_DIM_SESSION (dim_3ds.c): the system needs gsp::Lcd on the way; none of ours may be open now.
            plat_3ds_home_trace(dim_3ds_session_open() ? "gsp::Lcd STILL HELD by dim mode (DKR_DIM_SESSION 0)"
                                                       : "gsp::Lcd not held (dim mode)");
            plat_3ds_log_tail_write(hook == APTHOOK_ONSLEEP ? "sleep" : "home menu");
            break;
        case APTHOOK_ONRESTORE:
        case APTHOOK_ONWAKEUP:
            // DKR_HOME_SAFE (plat_3ds.c): the renderer waits for the main loop, once every hook has run (citro3d's
            // marks its GPU state to be sent again after ours). 0: released here, as before.
            if (!plat_3ds_home_safe()) {
                plat_3ds_pause_renderer(0);
            }
            dim_3ds_away(0);
            plat_3ds_home_trace_back();
            plat_3ds_home_trace(hook == APTHOOK_ONWAKEUP ? "(sleep) back, citro3d's restore next"
                                                         : "back, citro3d's restore next");
            break;
        case APTHOOK_ONEXIT:
            port_si_flush();
            dim_3ds_away(1);
            plat_pmu_exit(); // P56: the CPU counters unlocked even if the exit doesn't reach plat_3ds_exit
            break;
        default:
            break;
    }
}

/*
 * DKR_HOME_SAFE (plat_3ds.c): hooked before citro3d (C3D_Init, in port_boot), so libctru calls it after citro3d's
 * own hook both ways: the step lines then say whether citro3d's wait for the GPU queue (on the way to the HOME menu)
 * and its restore (on the way back) were passed. DKR_HOME_GAS (gfx_c3d.c) needs that order too.
 */
void gfxb_3ds_home_restored(void);
void gfxb_3ds_home_picture(void);
#if PLAT_DEBUG_TOOLS
void gfxb_3ds_home_check_out(void); // DKR_HOME_VRAM_CHECK (gpu_home_check.inc)
void gfxb_3ds_home_check_back(void);
void gfxb_3ds_home_check_tick(void);
#endif
static aptHookCookie sAptLastCookie;
static void apt_hook_last(APT_HookType hook, void *param) {
    (void) param;
    switch (hook) {
        case APTHOOK_ONSUSPEND:
            // (One line: each costs an SD card write, up to 170 ms on an Old 3DS)
            plat_3ds_home_trace("citro3d's GPU queue is idle: the picture to main memory (New 3DS), then the GPU and "
                                "screens go to the HOME menu");
            gfxb_3ds_home_picture(); // DKR_HOME_PICTURE (gfx_c3d.c)
#if PLAT_DEBUG_TOOLS
            gfxb_3ds_home_check_out();
#endif
            break;
        case APTHOOK_ONRESTORE:
            gfxb_3ds_home_restored();
#if PLAT_DEBUG_TOOLS
            gfxb_3ds_home_check_back();
#endif
            plat_3ds_home_trace_back();
            plat_3ds_home_trace("citro3d's state restored; sound next, then the renderer");
            break;
        default:
            break;
    }
}

/* Sleep holds; while any is held, closing the lid does not put the console to sleep. */
static LightLock sSleepLock = 1; // Unlocked.
static int sSleepHolds;

/*
 * Network transfers (bug reports, updates) would lose their connection in sleep mode, so they keep the console awake
 * while they run.
 */
void plat_3ds_hold_sleep(int hold) {
    LightLock_Lock(&sSleepLock);
    sSleepHolds += hold ? 1 : -1;
    aptSetSleepAllowed(sSleepHolds <= 0);
    LightLock_Unlock(&sSleepLock);
}

int plat_main_loop_iteration(void) {
    if (!aptMainLoop() || sQuitRequested) {
        return 0;
    }
    // Back in the foreground (not every way back calls the restore hook).
    plat_3ds_pause_renderer(0);
    {
        // An unattended test run keeps going with the lid closed (the screens turn off, the race does not stop).
        static int sTestRunHold;
        int testRun = port_autorun_enabled() != 0;
        if (testRun != sTestRunHold) {
            sTestRunHold = testRun;
            plat_3ds_hold_sleep(testRun);
        }
    }
    // The game runs on its own threads; the main thread only has to keep servicing APT (home menu, sleep).
    svcSleepThread(16 * 1000 * 1000);
    dim_3ds_tick();
#if PLAT_DEBUG_TOOLS
    gfxb_3ds_home_check_tick();
#endif
    gPlatCounters[PLAT_COUNTER_MAIN]++;
    {
        // For the start-up log: shows whether the main thread still gets to run (it is the lowest priority one).
        static int sIterations;
        if (++sIterations % 120 == 0 && sIterations <= 120 * 15) {
            plat_log("main thread alive");
        }
    }
    return 1;
}

/* The same settings in the game's own Options and pause menus (plat/options.h, src/menu.c). */
static void add_game_menu_options(void) {
    static const OptionsSection sCamera = { camera_option_count, camera_option_label, camera_option_value,
                                            camera_option_change, camera_option_hint, NULL };
    static const OptionsSection sSound = { sound_option_count, sound_option_label, sound_option_value,
                                           sound_option_change, sound_option_hint, sound_option_in_race };
    static const OptionsSection sControls = { controls_option_count, controls_option_label, controls_option_value,
                                              controls_option_change, NULL, NULL };
    static const OptionsSection sRaceHud = { race_hud_option_count, race_hud_option_label, race_hud_option_value,
                                             race_hud_option_change, race_hud_option_hint, NULL };
    static const OptionsSection sIntro = { intro_option_count, intro_option_label, intro_option_value,
                                           intro_option_change, intro_option_hint, intro_option_in_race };
    menu_3ds_add_options();
    options_add(OPTIONS_SCREEN, &sRaceHud);
    options_add(OPTIONS_GENERAL, &sIntro);
    options_add(OPTIONS_CAMERA, &sCamera);
    options_add(OPTIONS_AUDIO, &sSound);
    options_add(OPTIONS_CONTROLS, &sControls);
}

#ifndef PORT_POOL_IN_BSS
#include <3ds/allocator/mappable.h>
#define P88_POOL_BYTES (8U * 1024 * 1024) /* PORT_MAIN_POOL_SIZE; port_main.c checks they match */
/*
 * P88: the game pool (8 MB) used to be a .bss array; it is now malloc'd from the C heap (port_main.c). libctru splits
 * the memory left after the program in two, half C heap and half linear (GPU) memory, so without this the 8 MB the .bss
 * no longer takes would go half to each. This is libctru's own __system_allocateHeaps with one change: the linear
 * size is worked out as if the 8 MB were still taken, so the linear memory is exactly as before and the C heap gets
 * the whole 8 MB back (the pool lands in it). PORT_POOL_IN_BSS=1 keeps the array and libctru's own function.
 */
extern char *fake_heap_start, *fake_heap_end;
extern u32 __ctru_heap, __ctru_heap_size, __ctru_linear_heap, __ctru_linear_heap_size;

static u32 libctru_auto_linear(u32 remaining) { /* libctru's split when neither size is set */
    u32 linear = (remaining / 2) & ~0xFFFU;
    u32 heap = remaining - linear;
    if (heap > 24U * 1024 * 1024) {
        linear = remaining - 24U * 1024 * 1024;
        if (linear > 32U * 1024 * 1024) {
            linear = 32U * 1024 * 1024;
        }
    }
    return linear;
}

void __system_allocateHeaps(void) {
    Handle reslimit = 0;
    ResourceLimitType type = RESLIMIT_COMMIT;
    s64 maxCommit = 0, currentCommit = 0;
    u32 remaining;
    if (R_FAILED(svcGetResourceLimit(&reslimit, CUR_PROCESS_HANDLE))) {
        svcBreak(USERBREAK_PANIC);
    }
    svcGetResourceLimitLimitValues(&maxCommit, reslimit, &type, 1);
    svcGetResourceLimitCurrentValues(&currentCommit, reslimit, &type, 1);
    svcCloseHandle(reslimit);
    remaining = (u32) (maxCommit - currentCommit) & ~0xFFFU;
    if (__ctru_heap_size + __ctru_linear_heap_size > remaining) {
        svcBreak(USERBREAK_PANIC);
    }
    if (__ctru_heap_size == 0 && __ctru_linear_heap_size == 0) {
        u32 pool = P88_POOL_BYTES;
        __ctru_linear_heap_size = libctru_auto_linear(remaining > pool ? remaining - pool : remaining);
        __ctru_heap_size = remaining - __ctru_linear_heap_size;
    } else if (__ctru_heap_size == 0) {
        __ctru_heap_size = remaining - __ctru_linear_heap_size;
    } else if (__ctru_linear_heap_size == 0) {
        __ctru_linear_heap_size = remaining - __ctru_heap_size;
    }
    if (R_FAILED(svcControlMemory(&__ctru_heap, OS_HEAP_AREA_BEGIN, 0x0, __ctru_heap_size, MEMOP_ALLOC,
                                  MEMPERM_READ | MEMPERM_WRITE))) {
        svcBreak(USERBREAK_PANIC);
    }
    if (R_FAILED(svcControlMemory(&__ctru_linear_heap, 0x0, 0x0, __ctru_linear_heap_size, MEMOP_ALLOC_LINEAR,
                                  MEMPERM_READ | MEMPERM_WRITE))) {
        svcBreak(USERBREAK_PANIC);
    }
    mappableInit(OS_MAP_AREA_BEGIN, OS_MAP_AREA_END);
    fake_heap_start = (char *) __ctru_heap;
    fake_heap_end = fake_heap_start + __ctru_heap_size;
}
#endif

/*
 * P88 Memory saver test (Test run page, menu_3ds.c): the next start, once, runs with the memory the game holds cut
 * down, then the quick test, whose results report carries the log's census lines. The game pool 4 MB instead of 8
 * (DKR_POOL_KB; a full pool overflows to the C heap) with its high-water check, the ROM copy trimmed after each load
 * (DKR_ROM_TRIM 2: the padding and, once the DSP voices hold every sample, the sound data) with its byte check, and
 * the heap census at each load's end. Boot-only switches, so a restart.
 */
static void memtest_path(char *out, size_t size) {
    snprintf(out, size, "%s/memtest_armed.txt", plat_data_dir());
}

/* Build 11 #720: the test's lines (its settings at each start) also go in memtest_log.txt, which the results report
 * attaches: the log's tail sent with a long quick test no longer reaches back to the start-up line. Started again
 * when the test is armed. */
static void memtest_note(int fresh, const char *line) {
    char path[256];
    FILE *file;
    plat_log("%s", line);
    snprintf(path, sizeof(path), "%s/memtest_log.txt", plat_data_dir());
    file = fopen(path, fresh ? "w" : "a");
    if (file != NULL) {
        time_t now = time(NULL);
        char when[32];
        strftime(when, sizeof(when), "%Y-%m-%d %H:%M:%S", localtime(&now));
        fprintf(file, "%s %s\n", when, line);
        fclose(file);
    }
}

void memtest_arm(void) {
    char path[256];
    memtest_path(path, sizeof(path));
    plat_save_file(path, "1\n", 2);
    memtest_note(1, "Memory saver test: armed by the Test run button, runs at the next start");
}

void port_autorun_request(long start);

/*
 * Build 11: the file now stays while the quick test runs ("running n"), so a start that resumes the quick test after a
 * freeze or power-off runs with the same settings (build 10 resumed it with the usual ones). Up to 3 such starts,
 * then the settings are dropped (a crash at start-up does not repeat for ever); a start with no test run going
 * removes the file. DKR_MEMTEST_RESUME=0 is the old way (removed at the first start).
 */
static void memtest_boot(void) {
    char path[256], text[32];
    int length, resumes = 0, resume = plat_switch("DKR_MEMTEST_RESUME", 1) != 0;
    FILE *file;
    memtest_path(path, sizeof(path));
    file = fopen(path, "r");
    if (file == NULL) {
        return;
    }
    length = (int) fread(text, 1, sizeof(text) - 1, file);
    fclose(file);
    text[length > 0 ? length : 0] = '\0';
    if (strncmp(text, "running", 7) == 0) {
        resumes = atoi(text + 7) + 1;
        if (!resume || resumes > 3 || !port_autorun_enabled()) {
            remove(path);
            memtest_note(0, resumes > 3 ? "Memory saver test: settings dropped after 3 resumed starts"
                                        : "Memory saver test: over");
            return;
        }
    }
    if (resume) {
        char state[32];
        int n = snprintf(state, sizeof(state), "running %d\n", resumes);
        plat_save_file(path, state, (unsigned int) n);
    } else {
        remove(path);
    }
    plat_override_switch("DKR_POOL_KB", 4096);
    plat_override_switch("DKR_POOL_HWM_CHECK", 1);
    plat_override_switch("DKR_ROM_TRIM", 2);
    plat_override_switch("DKR_ROM_TRIM_CHECK", 1);
    plat_override_switch("DKR_HEAP_CENSUS", 1);
    plat_override_switch("DKR_HEAP_CENSUS_CHECK", 1);
    if (resumes > 0) {
        char line[160];
        snprintf(line, sizeof(line),
                 "Memory saver test: pool 4096 KB, ROM trim 2, checks on (ROM check %s, file windows %d); the quick "
                 "test carries on (start %d)",
                 plat_switch("DKR_ROM_CHECK_MEM", 1) ? "in memory" : "against the SD card",
                 plat_switch("DKR_ROM_FILE_WINDOW", 4), resumes + 1);
        memtest_note(0, line);
        return;
    }
    {
        char line[160];
        snprintf(line, sizeof(line),
                 "Memory saver test: pool 4096 KB, ROM trim 2, checks on (ROM check %s, file windows %d); the quick "
                 "test starts at the title",
                 plat_switch("DKR_ROM_CHECK_MEM", 1) ? "in memory" : "against the SD card",
                 plat_switch("DKR_ROM_FILE_WINDOW", 4));
        memtest_note(0, line);
    }
    port_autorun_request(3);
}

int main(int argc, char **argv) {

    {
        /* DKR_VRAM_SCREEN=1 puts the screens' buffers in VRAM instead of FCRAM, a test for the white line. Off by
         * default: on a New 3DS the CPU may not write there (a data abort drawing the bottom screen), so with it the
         * bottom screen stays blank. */
        const char *env = plat_getenv("DKR_VRAM_SCREEN");
        gfxInit(GSP_BGR8_OES, GSP_BGR8_OES, env != NULL && atoi(env) != 0);
    }
    gfxSet3D(false);
    aptHook(&sAptLastCookie, apt_hook_last, NULL); // Before citro3d's (port_boot): runs after it
    hidInit();
    mkdir("sdmc:/3ds", 0777);
    mkdir(plat_data_dir(), 0777);
    plat_3ds_console_init();
    bugreport_watch_thread("main");
    // Offers to report the last run if it did not end normally. Must come before anything is logged.
    if (bugreport_boot()) {
        plat_3ds_console_clear();
    }
    // The bottom screen shows the controls itself (plat/bottom_screen.c).
    plat_3ds_console_line("Saves and settings: sdmc:/3ds/dkr/");
    // The network's buffer, before the game fills the heap (Old 3DS, DKR_NET_SOC_KEEP; debug builds).
    bugreport_reserve_network();
    memtest_boot();

    port_boot();
    dim_3ds_init(); // Dim mode (Screen page): the player's brightness read before any change
    // Loaded here, before the menu's thread can read or change them.
    controls_init();
    menu_3ds_add_page("Controls", controls_option_count, controls_option_label, controls_option_value,
                      controls_option_change);
    // Each page with its rows' hints (shown under the rows), as the game's own menus show them.
    menu_3ds_add_page_hint("Sound", sound_option_count, sound_option_label, sound_option_value, sound_option_change,
                           sound_option_hint, NULL);
    port_modern_camera();
    menu_3ds_add_page_hint("Race HUD", race_hud_option_count, race_hud_option_label, race_hud_option_value,
                           race_hud_option_change, race_hud_option_hint, NULL);
    menu_3ds_add_page_hint("Camera", camera_option_count, camera_option_label, camera_option_value,
                           camera_option_change, camera_option_hint, NULL);
    menu_3ds_add_page_hint("Start-up", intro_option_count, intro_option_label, intro_option_value, intro_option_change,
                           intro_option_hint, NULL);
    menu_3ds_add_page_hint("Saves", saves_option_count, saves_option_label, saves_option_value, saves_option_change,
                           saves_option_hint, "Saved as N64 dkr.eep and dkr.mpk");
    add_game_menu_options();
    exbanner_3ds_clear_test();
    bugreport_start();
    // The Homebrew Launcher passes the path of the .3dsx as argv[0].
    update_3ds_start(argc > 0 ? argv[0] : NULL);
    aptHook(&sAptCookie, apt_hook, NULL);
    while (plat_main_loop_iteration()) {
    }
    port_si_flush();
    dim_3ds_away(1);
    bugreport_clean_exit();
    plat_3ds_exit();
}
