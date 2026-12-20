/*
 * DKR_DIM_SESSION: host test that dim mode (port/3ds/dim_3ds.c) never holds a gsp::Lcd session between calls. Builds
 * 11-17 kept one open from start-up, and the HOME menu froze both consoles (#740, #747, #753): the system uses
 * gsp::Lcd itself on the way to the HOME menu. dim_3ds.c is compiled against a stand-in libctru (dim_session_stub/)
 * that counts open sessions and calls made with none open. Every mode on a New 3DS (brightness readable) and an Old
 * 3DS (not), through races, taps, the wake timer and the HOME menu: after each call no session may be open, and the
 * changes must still be made (counted). With the default (2) the port is also busy at times (the system holding
 * gsp::Lcd): no open may wait for room in it, none may happen inside an APT hook, and every change held back must be
 * made later by the main loop's tick. Rule K6: --break (DKR_DIM_SESSION=0, the session held) and --break-blocking
 * (1: opened per change, but blocking and in the hooks) must each report. Exit status 0 when it comes out as it should.
 *   gcc -Wall -Werror -std=gnu99 -Iport/tools/dim_session_stub -Iport/src -Iport/3ds -o /tmp/t \
 *       port/tools/dim_session_test.c && /tmp/t
 */
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include "../3ds/dim_3ds.c"

volatile int gPlatSwitchEpoch; // (dim_3ds_tick reads DKR_DIM_SESSION again when it changes: Bench 39)
static int sSessions, sCallsClosed, sChanges, sKeep, sReadable;
static int sMode2 = 2, sNonBlocking, sBusy, sWouldBlock, sHookNow, sHookOpens;
static u64 sTick;

void LightLock_Lock(LightLock *lock) {
    (void) lock;
}
void LightLock_Unlock(LightLock *lock) {
    (void) lock;
}
u64 svcGetSystemTick(void) {
    return sTick;
}
void srvSetBlockingPolicy(bool nonBlocking) {
    sNonBlocking = nonBlocking;
}
Result gspLcdInit(void) {
    if (sHookNow) {
        sHookOpens++;
    }
    if (sBusy) {
        if (sNonBlocking) {
            return (Result) 0xD0401834; // The port is full
        }
        sWouldBlock++; // A blocking open here waits for the system: the HOME freeze
    }
    sSessions++;
    return 0;
}
void gspLcdExit(void) {
    sSessions--;
}
static Result call(void) {
    if (sSessions <= 0) {
        sCallsClosed++;
        return -1;
    }
    sChanges++;
    return 0;
}
Result GSPLCD_GetBrightness(u32 screen, u32 *brightness) {
    (void) screen;
    *brightness = sReadable ? 0x80 : 0;
    return sSessions > 0 ? 0 : -1;
}
Result GSPLCD_SetBrightness(u32 screen, u32 brightness) {
    (void) screen, (void) brightness;
    return call();
}
Result GSPLCD_SetBrightnessRaw(u32 screen, u32 brightness) {
    (void) screen, (void) brightness;
    return call();
}
Result GSPLCD_PowerOffBacklight(u32 screen) {
    (void) screen;
    return call();
}
Result GSPLCD_PowerOnBacklight(u32 screen) {
    (void) screen;
    return call();
}
int plat_switch(const char *name, int fallback) {
    return strcmp(name, "DKR_DIM_SESSION") == 0 ? (sKeep ? 0 : sMode2) : fallback;
}
void plat_log(const char *fmt, ...) {
    (void) fmt;
}
int settings_get(const char *key, int fallback) {
    (void) key;
    return fallback;
}
void settings_set(const char *key, int value) {
    (void) key, (void) value;
}
const char *port_text(const char *english) {
    return english;
}

static int sHeldAfter, sChecks, sLeftPending;
static void check(void) {
    sChecks++;
    if (sSessions != 0) {
        sHeldAfter++;
    }
}

/* One console: start-up, then every mode through a race with taps, the wake timer, the HOME menu and back. */
static void console(int readable) {
    int m, i;
    sReadable = readable;
    sCanRestore = sReady = sOpen = sPending = 0;
    sRetryAtMs = sRetryWaitMs = 0;
    sMode = DIM_OFF;
    sAway = sRacing = 0;
    dim_3ds_init();
    check();
    for (m = 0; m < DIM_MODES; m++) {
        dim_3ds_step(1);
        check();
        dim_3ds_race(1);
        check();
        for (i = 0; i < 3; i++) {
            dim_3ds_touch();
            check();
            sTick += SYSCLOCK_ARM11 * (DIM_WAKE_S + 1);
            dim_3ds_tick();
            check();
        }
        sBusy = 1; // The system holds gsp::Lcd on the way to the HOME menu and back
        sHookNow = 1;
        dim_3ds_away(1); // The HOME menu (an APT hook)
        check();
        dim_3ds_away(0);
        check();
        sHookNow = 0;
        dim_3ds_tick(); // The main loop, the port still busy
        check();
        dim_3ds_race(0);
        check();
        sBusy = 0;
        for (i = 0; i < 8; i++) { // The main loop's ticks deliver what waited
            sTick += SYSCLOCK_ARM11 / 4;
            dim_3ds_tick();
            check();
        }
        if (sPending) {
            sLeftPending++;
        }
    }
    dim_3ds_away(1); // Exit
    check();
    sSessions = 0; // (A held session ends with the process)
}

int main(int argc, char **argv) {
    sKeep = argc > 1 && strcmp(argv[1], "--break") == 0;
    if (argc > 1 && strcmp(argv[1], "--break-blocking") == 0) {
        sMode2 = 1;
    }
    console(1);
    console(0);
    printf("dim session%s: %d calls checked, %d left gsp::Lcd open, %d changes made, %d calls with it closed, %d opens "
           "would have waited for the system, %d opens in an APT hook, %d changes never made\n",
           sKeep        ? " (K6: DKR_DIM_SESSION=0, the session held)"
           : sMode2 < 2 ? " (K6: DKR_DIM_SESSION=1, blocking and in the hooks)"
                        : "",
           sChecks, sHeldAfter, sChanges, sCallsClosed, sWouldBlock, sHookOpens, sLeftPending);
    if (sKeep || sMode2 < 2) {
        if ((sKeep && sHeldAfter == 0) || (!sKeep && (sWouldBlock == 0 || sHookOpens == 0))) {
            printf("FAIL: the K6 break was not reported\n");
            return 1;
        }
        printf("ok: the break was reported\n");
        return 0;
    }
    if (sHeldAfter != 0 || sCallsClosed != 0 || sChanges == 0 || sWouldBlock != 0 || sHookOpens != 0 ||
        sLeftPending != 0) {
        printf("FAIL\n");
        return 1;
    }
    printf("ok\n");
    return 0;
}
