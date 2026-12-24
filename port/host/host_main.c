/*
 * Host (PC) frontend used to test the port without 3DS hardware.
 * It runs the game headless with a software renderer that can dump frames to image files.
 *
 * Environment variables:
 *   DKR_DATA_DIR    directory containing baserom.z64 and save files (default: current directory)
 *   DKR_FRAMES      exit after rendering this many frames (default: run forever)
 *   DKR_DUMP_EVERY  write every Nth frame to DKR_DUMP_DIR/frame_XXXXX.ppm (default: 0 = never)
 *   DKR_INPUT       scripted input, see host_input.c
 *   DKR_AUTORUN_REQUEST  press a Test run button once 60 frames are drawn (port_autorun_request's number, 11: lean full
 *                   test), for port/tools/lean_resume_test.py
 *   DKR_PROF_TERM_CHECK  check that every profiler page fits the terminal font's 47 columns and 14 lines, then exit
 *   DKR_NATIVE_HEAP_TEST  two threads allocating native heap blocks at once (2: without the lock, must fail), then exit
 *   DKR_BENCH_OVERRIDE_CHECK  check that every switch bench race's switches reach the game (port_autorun.c), then exit
 *   DKR_CHECKS_CSV_TEST  check that the self-checks' totals reach the test run's results line (port_autorun.c), then exit
 *   DKR_PROF_VERDICT_TEST  check the profiler's page 1 (DKR_PROF_VERDICT) against hand-worked answers, and that the
 *                    check broken on purpose (rule K6) reports, then exit
 *   DKR_PROF_CORE1_TEST  check that the PROFILER page's core 1 (DKR_PROF_CORE_PAGE) is the core window's, and that the
 *                    check broken on purpose (rule K6) reports a mismatch, then exit
 *   DKR_TTBEST_TEST  check P58's time trial bests index against its files (port_race_hud.c; DKR_DATA_DIR an empty
 *                    folder), then exit
 */
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "plat/controls.h"
#include "plat/options.h"
#include "plat/plat.h"

void port_boot(void);
int port_autorun_override_check(char *report, int size);

/*
 * DKR_NATIVE_HEAP_TEST (review F, finding 5): two threads allocate and free native heap blocks at once, many times.
 * Every block must stay its own (no two threads given one registry slot) and every free must find its block; the
 * registry must end empty. The game thread and the background level loader do this on the 3DS.
 */
void *port_native_heap_alloc(int size);
int port_native_heap_free(const void *address);
void port_native_heap_test_setup(int noLock);
void port_native_heap_stats(unsigned *blocks, unsigned *bytes, unsigned *peakBytes, unsigned *peakBlocks);
#define HEAP_TEST_ROUNDS 20000
#define HEAP_TEST_SIZE (8 * 1024)
static int sHeapTestBad;
static void *heap_test_thread(void *arg) {
    int r, k, tag = (int) (intptr_t) arg;
    unsigned char *blocks[4];
    for (r = 0; r < HEAP_TEST_ROUNDS; r++) {
        for (k = 0; k < 4; k++) {
            blocks[k] = (unsigned char *) port_native_heap_alloc(HEAP_TEST_SIZE);
            if (blocks[k] != NULL) {
                blocks[k][0] = (unsigned char) tag; /* mine until freed */
                blocks[k][1] = (unsigned char) k;
            }
        }
        for (k = 0; k < 4; k++) {
            if (blocks[k] != NULL) {
                if (blocks[k][0] != (unsigned char) tag || blocks[k][1] != (unsigned char) k ||
                    !port_native_heap_free(blocks[k])) {
                    __atomic_add_fetch(&sHeapTestBad, 1, __ATOMIC_RELAXED);
                }
            }
        }
    }
    return NULL;
}
static int native_heap_test(int broken) {
    pthread_t threads[2];
    unsigned blocks, bytes, peakBytes, peakBlocks;
    int i, failed;
    port_native_heap_test_setup(broken);
    for (i = 0; i < 2; i++) {
        pthread_create(&threads[i], NULL, heap_test_thread, (void *) (intptr_t) (i + 1));
    }
    for (i = 0; i < 2; i++) {
        pthread_join(threads[i], NULL);
    }
    port_native_heap_stats(&blocks, &bytes, &peakBytes, &peakBlocks);
    failed = sHeapTestBad != 0 || blocks != 0 || bytes != 0;
    printf("native heap test%s: 2 threads x %d rounds x 4 blocks: %d wrong or lost blocks, %u left in the registry "
           "(%u bytes), peak %u blocks: %s\n",
           broken ? " (no lock, broken on purpose)" : "", HEAP_TEST_ROUNDS, sHeapTestBad, blocks, bytes, peakBlocks,
           failed ? "FAILED" : "ok");
    return failed;
}
void port_si_flush(void);
int host_frames_rendered(void);
int plat_60fps_setting(void);
void plat_set_60fps_setting(int on);
int camera_option_count(void);
const char *camera_option_label(int i);
void camera_option_value(int i, char *out, int size);
void camera_option_change(int i, int step);
int intro_option_count(void);
const char *intro_option_label(int i);
void intro_option_value(int i, char *out, int size);
void intro_option_change(int i, int step);
const char *intro_option_hint(int i);
int intro_option_in_race(int i);

/* The game menus' VIDEO OPTIONS on PC: the frame rate (the 3DS has its GPU's settings too, port/3ds/menu_3ds.c). */
static int video_count(void) {
    return 1;
}

static const char *video_label(int i) {
    (void) i;
    return "Frame rate";
}

static void video_value(int i, char *out, int size) {
    (void) i;
    snprintf(out, size, "%s", plat_60fps_setting() ? "60 fps" : "30 fps");
}

static void video_change(int i, int step) {
    (void) i;
    (void) step;
    plat_set_60fps_setting(!plat_60fps_setting());
}

/* The settings the game's Options and pause menus show (plat/options.h), so they can be tried on PC. */
static void add_game_menu_options(void) {
    static const OptionsSection sVideo = { video_count, video_label, video_value, video_change, NULL, NULL };
    static const OptionsSection sCamera = { camera_option_count, camera_option_label, camera_option_value,
                                            camera_option_change, NULL, NULL };
    static const OptionsSection sControls = { controls_option_count, controls_option_label, controls_option_value,
                                              controls_option_change, NULL, NULL };
    static const OptionsSection sIntro = { intro_option_count, intro_option_label, intro_option_value,
                                           intro_option_change, intro_option_hint, intro_option_in_race };
    options_add(OPTIONS_VIDEO, &sVideo);
    options_add(OPTIONS_GENERAL, &sIntro);
    options_add(OPTIONS_CAMERA, &sCamera);
    options_add(OPTIONS_CONTROLS, &sControls);
}

static volatile int sQuitRequested;

void plat_request_quit(void) {
    sQuitRequested = 1;
}

int plat_main_loop_iteration(void) {
    static int maxFrames = -1;
    if (maxFrames == -1) {
        const char *env = getenv("DKR_FRAMES");
        maxFrames = env != NULL ? atoi(env) : 0;
    }
    {
        void port_autorun_request(long start);
        static int sAsked;
        const char *button = getenv("DKR_AUTORUN_REQUEST");
        if (button != NULL && !sAsked && host_frames_rendered() >= 60) {
            sAsked = 1;
            port_autorun_request(atoi(button));
        }
    }
    usleep(10000);
    if (sQuitRequested || (maxFrames > 0 && host_frames_rendered() >= maxFrames)) {
        return 0;
    }
    return 1;
}

int prof_term_check(char *report, int size, int term_break);

int main(int argc, char **argv) {
    (void) argc;
    (void) argv;
    if (getenv("DKR_PROF_TERM_CHECK") != NULL) {
        /* CI: every profiler page in the terminal font fits the bottom screen (port_profile.c) */
        static char report[65536];
        int failed = prof_term_check(report, (int) sizeof(report), 0), caught;
        fputs(report, stdout);
        /* rule K6: page 1's verdict one column too long must fail (only its summary lines are printed) */
        caught = prof_term_check(report, (int) sizeof(report), 1);
        {
            const char *last = strstr(report, "prof_term_check: DKR_PROF_VERDICT");
            printf("broken on purpose: %s", last != NULL ? last : "(no summary)\n");
        }
        printf("prof_term_check: %s\n", !failed && caught ? "passed (the break was reported)"
                                       : failed           ? "FAILED"
                                                          : "FAILED (the break went unreported)");
        return !(!failed && caught);
    }
    if (getenv("DKR_PROF_VERDICT_TEST") != NULL) {
        /* CI (rule K6): page 1's rules against hand-worked answers, then broken once on purpose */
        int prof_verdict_test(int broken, char *report, int size);
        static char report[8192];
        int wrong = prof_verdict_test(0, report, (int) sizeof(report)), caught;
        fputs(report, stdout);
        caught = prof_verdict_test(1, report, (int) sizeof(report));
        fputs(report, stdout);
        printf("prof_verdict_test: %s\n", wrong == 0 && caught ? "passed (the break was reported)"
                                         : wrong              ? "FAILED (a rule gave the wrong answer)"
                                                              : "FAILED (the break went unreported)");
        return !(wrong == 0 && caught);
    }
    if (getenv("DKR_PROF_CORE1_TEST") != NULL) {
        /* CI (rule K6): the PROFILER page's core 1 against the core window's, then broken once on purpose */
        int prof_core1_test(int broken, char *report, int size);
        static char report[512];
        int same = !prof_core1_test(0, report, (int) sizeof(report)), caught;
        fputs(report, stdout);
        caught = prof_core1_test(1, report, (int) sizeof(report));
        fputs(report, stdout);
        printf("prof_core1_test: %s\n", same && caught ? "passed (the break was reported)"
                                         : !same ? "FAILED (the page's core 1 differs from the core window's)"
                                                 : "FAILED (the break went unreported)");
        return !(same && caught);
    }
    if (getenv("DKR_TTBEST_TEST") != NULL) {
        /* CI (P58, rule K6): the time trial bests index and its self-check, broken once on purpose */
        int port_race_hud_ttbest_test(char *report, int size);
        static char report[2048];
        int failed = port_race_hud_ttbest_test(report, (int) sizeof(report));
        fputs(report, stdout);
        printf("time trial bests test: %d failed\n", failed);
        return failed;
    }
    if (getenv("DKR_CHECKS_CSV_TEST") != NULL) {
        /* CI (P59 E, rule K6): the self-checks' totals reach the test run's results line */
        /* a fake check reported right and one reported wrong must reach the cells as chk,2,1,<its name> */
        void port_autorun_result_cells(char *out, int size);
        char cells[160], name[40] = "";
        const char *chk, *first;
        unsigned run = 99, wrong = 99;
        plat_checks_take(&run, &wrong, &first); /* start from nothing */
        plat_check_report("fake check", 0);
        plat_check_report("fake check", 1);
        port_autorun_result_cells(cells, (int) sizeof(cells));
        cells[strcspn(cells, "\n")] = '\0';
        chk = strstr(cells, ",chk,");
        run = wrong = 99;
        if (chk == NULL || sscanf(chk, ",chk,%u,%u,%39[^,]", &run, &wrong, name) != 3 || run != 2 || wrong != 1 ||
            strcmp(name, "fake check") != 0) {
            printf("results checks test: FAILED: cells \"%s\" (want chk,2,1,fake check)\n", cells);
            return 1;
        }
        printf("results checks test: ok (%s)\n", cells);
        return 0;
    }
    if (getenv("DKR_NATIVE_HEAP_TEST") != NULL) {
        /* CI (review F): the native heap registry under two threads at once; =2 runs it without its lock (rule K6) */
        return native_heap_test(atoi(getenv("DKR_NATIVE_HEAP_TEST")) == 2);
    }
    if (getenv("DKR_BENCH_OVERRIDE_CHECK") != NULL) {
        /* CI: no switch bench override is turned away by a full table, on either console's list */
        static char report[32768];
        int failed = port_autorun_override_check(report, (int) sizeof(report));
        fputs(report, stdout);
        return failed != 0;
    }
    add_game_menu_options();
    port_boot();
    while (plat_main_loop_iteration()) {
    }
    port_si_flush();
    fprintf(stderr, "Exiting after %d frames\n", host_frames_rendered());
    return 0;
}
