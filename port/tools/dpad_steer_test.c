/*
 * GP2: checks D-Pad steering (controls_apply_dpad in src/plat/controls.c) on the PC.
 *
 *   cc -O1 -Isrc -o dpad_steer_test tools/dpad_steer_test.c src/plat/controls.c -lm && ./dpad_steer_test
 *
 * Cases: off does nothing; Sharp is full lock at once and back at once; Smooth reaches full lock in 150 ms and centre in
 * 60 ms by the clock (same at 30 and 60 polls a second), a turn the other way takes the quick ramp through centre;
 * both keys of a pair cancel; the circle pad wins per axis when it is further out; menus rest it and send the D-Pad
 * to the N64; in a race with it on no N64 D-Pad is sent. DPAD_BREAK=1 (rule K6) leaves out the clock (every poll
 * counts as 0 ms), so the Smooth timing checks must fail. Prints "dpad steer: N checks, M failed", exits 1 on any.
 */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "plat/controls.h"
#include "plat/plat.h"

/* Stubs for what controls.c needs from the platform. */
int plat_snprintf(char *buf, size_t size, const char *fmt, ...) {
    va_list ap;
    int n;
    va_start(ap, fmt);
    n = vsnprintf(buf, size, fmt, ap);
    va_end(ap);
    return n;
}
const char *plat_data_dir(void) { return "/tmp"; }
int plat_save_file(const char *path, const void *data, unsigned int size) { (void) path; (void) data; (void) size; return 1; }
int plat_load_file_start(const char *path, void *data, unsigned int size) { (void) path; (void) data; (void) size; return 0; }
void plat_log(const char *fmt, ...) { (void) fmt; }
void plat_sleep_ns(unsigned long long ns) { (void) ns; }
const char *port_text(const char *english) { return english; }

static int sChecks, sFailed;
static int sBreak;

#define CHECK(cond, what) do { sChecks++; if (!(cond)) { sFailed++; printf("FAIL: %s (line %d)\n", what, __LINE__); } } while (0)

#define KEY(k) (1u << (k))

/* One poll at time ms (so the test's clock, not the machine's). */
static void poll(unsigned keys, int menu, unsigned long long ms, signed char *x, signed char *y) {
    *x = 0;
    *y = 0;
    controls_apply_dpad(keys, menu, sBreak ? 1000 : ms * 1000ULL + 1000, x, y);
}

/* Holds keys from startMs for ms at fps polls a second; returns the stick x after it. */
static int hold(unsigned keys, unsigned long long *now, int ms, int fps) {
    signed char x = 0, y = 0;
    int step = 1000 / fps, t;
    for (t = 0; t < ms; t += step) {
        *now += step;
        poll(keys, 0, *now, &x, &y);
    }
    return x;
}

static void set(int row, int want) {
    char v[32];
    int guard;
    for (guard = 0; guard < 4; guard++) {
        controls_option_value(row, v, sizeof(v));
        if (strcmp(v, want == 0 ? "Off" : want == 1 ? "Smooth" : "Sharp") == 0) {
            return;
        }
        controls_option_change(row, 1);
    }
}

int main(void) {
    signed char x, y;
    unsigned long long now = 0;
    int row = -1, i, fps;
    char label[32];

    sBreak = getenv("DPAD_BREAK") != NULL;
    controls_init();
    for (i = 0; i < controls_option_count(); i++) {
        if (strcmp(controls_option_label(i), "D-Pad steering") == 0) {
            row = i;
        }
    }
    CHECK(row >= 0, "a D-Pad steering row is in the Controls list");
    if (row < 0) {
        printf("dpad steer: %d checks, %d failed\n", sChecks, sFailed);
        return 1;
    }

    /* Off (the default): nothing; the D-Pad is still the N64 D-Pad in a race. */
    controls_option_value(row, label, sizeof(label));
    CHECK(strcmp(label, "Off") == 0, "default is Off");
    poll(KEY(CTRL_KEY_DLEFT), 0, 10, &x, &y);
    CHECK(x == 0 && y == 0, "off: stick unchanged");
    CHECK(controls_map_buttons(KEY(CTRL_KEY_DLEFT), 0) == CTRL_N64_DL, "off: D-Pad left is the N64 D-Pad");

    /* Sharp. */
    set(row, 2);
    poll(KEY(CTRL_KEY_DLEFT), 0, 20, &x, &y);
    CHECK(x == -80 && y == 0, "sharp: left is full lock at once");
    poll(KEY(CTRL_KEY_DRIGHT) | KEY(CTRL_KEY_DUP), 0, 30, &x, &y);
    CHECK(x == 80 && y == 80, "sharp: right and up");
    poll(KEY(CTRL_KEY_DLEFT) | KEY(CTRL_KEY_DRIGHT) | KEY(CTRL_KEY_DUP) | KEY(CTRL_KEY_DDOWN), 0, 40, &x, &y);
    CHECK(x == 0 && y == 0, "sharp: both keys of a pair cancel");
    poll(0, 0, 50, &x, &y);
    CHECK(x == 0 && y == 0, "sharp: released is centre at once");
    CHECK(controls_map_buttons(KEY(CTRL_KEY_DLEFT) | KEY(CTRL_KEY_A), 0) == CTRL_N64_A, "on: no N64 D-Pad in a race");
    CHECK(controls_map_buttons(KEY(CTRL_KEY_DLEFT), 1) == CTRL_N64_DL, "on: menus still get the D-Pad");
    controls_option_value(CTRL_KEY_DLEFT + 1, label, sizeof(label)); /* OPT_KEY_FIRST is row 1. */
    CHECK(strcmp(label, "Steer left") == 0, "on: the D-Pad left row says what it does");
    x = 33;
    y = 0;
    controls_apply_dpad(KEY(CTRL_KEY_DLEFT), 1, 99000, &x, &y);
    CHECK(x == 33, "menu: the stick is left alone");

    /* Smooth, at 60 and 30 polls a second. */
    set(row, 1);
    for (fps = 30; fps <= 60; fps += 30) {
        now = 100000;
        poll(0, 0, now, &x, &y); /* At rest. */
        now += 1000;
        controls_apply_dpad(0, 1, now * 1000, &x, &y); /* A menu poll resets it. */
        now += 1000;
        hold(KEY(CTRL_KEY_DRIGHT), &now, 1000 / fps, fps);
        x = hold(KEY(CTRL_KEY_DRIGHT), &now, 60, fps);
        CHECK(x > 0 && x < 80, "smooth: part way after 60 ms");
        x = hold(KEY(CTRL_KEY_DRIGHT), &now, 120, fps);
        CHECK(x == 80, "smooth: full lock by about 150 ms");
        x = hold(0, &now, 30, fps);
        CHECK(x > 0 && x < 80, "smooth: part way back after 30 ms");
        x = hold(0, &now, 60, fps);
        CHECK(x == 0, "smooth: centre within about 60 ms of letting go");
        /* A turn the other way goes through centre on the quick ramp. */
        hold(KEY(CTRL_KEY_DRIGHT), &now, 300, fps);
        x = hold(KEY(CTRL_KEY_DLEFT), &now, 70, fps);
        CHECK(x <= 0, "smooth: crossing centre takes the quick ramp");
    }

    /* The circle pad wins per axis when further out. */
    set(row, 2);
    x = 50;
    y = -10;
    controls_apply_dpad(KEY(CTRL_KEY_DUP), 0, 500000, &x, &y);
    CHECK(x == 50 && y == 80, "circle pad x stays, the D-Pad wins y");
    x = -80;
    y = 0;
    controls_apply_dpad(KEY(CTRL_KEY_DRIGHT), 0, 505000, &x, &y);
    CHECK(x == -80, "circle pad further out than the D-Pad keeps the axis");
    x = -80;
    y = 0;
    controls_apply_dpad(KEY(CTRL_KEY_DLEFT), 0, 510000, &x, &y);
    CHECK(x == -80, "circle pad and D-Pad agree");

    /* A long gap (a pause) does not jump a ramp. */
    set(row, 1);
    poll(0, 1, 1000, &x, &y); /* A menu: at rest. */
    poll(KEY(CTRL_KEY_DRIGHT), 0, 100000, &x, &y);
    CHECK(x == 0, "smooth: the first poll after a menu is a standing start");
    poll(KEY(CTRL_KEY_DRIGHT), 0, 100000 + 5, &x, &y);
    poll(KEY(CTRL_KEY_DRIGHT), 0, 100000 + 5 + 900000, &x, &y);
    CHECK(x > 0 && x <= 30, "smooth: a long gap counts as 50 ms, not a jump to full lock");

    printf("dpad steer: %d checks, %d failed\n", sChecks, sFailed);
    return sFailed ? 1 : 0;
}
