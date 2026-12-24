/*
 * Dim mode (Seal of Quality extra): the Screen page's "Dim screens" row, for night play and battery.
 *   Off       the screens at the player's own brightness;
 *   Bottom    the bottom screen's backlight at the lowest HOME menu level (1);
 *   Both      both backlights at level 1;
 *   No bottom the bottom screen's backlight off during a race; a tap lights it for DIM_WAKE_S seconds.
 * Saved as dim= in settings.txt (a new key). The player's brightness is read before the first change
 * (GSPLCD_GetBrightness) and put back when the row goes Off, the game goes to the HOME menu or to sleep, and at exit;
 * it is applied again on the way back. GetBrightness is a stub on an Old 3DS, so there the levels can't be put back
 * and the row offers Off and No bottom only (powering a backlight off and on needs no level).
 * Called from the menu thread (the row), the input thread (taps), the game thread (races) and the main thread (APT
 * hooks, the wake timer): one lock. gsp::Lcd is open only during a change (DKR_DIM_SESSION, below).
 */
#include <3ds.h>
#include <stdio.h>

#include "dim_3ds.h"
#include "plat/plat.h"
#include "plat/settings.h"

enum { DIM_OFF, DIM_BOTTOM, DIM_BOTH, DIM_NO_BOTTOM, DIM_MODES };
#define DIM_WAKE_S 10
#define DIM_LEVEL 1 /* the HOME menu's lowest brightness level */

static LightLock sLock = 1;
static int sReady;         /* gsp::Lcd can be opened */
static int sOpen;          /* gsp::Lcd open now */

/*
 * DKR_DIM_SESSION (default 2, both consoles; 0 = builds 11-17, 1 = 750100a1): gsp::Lcd is opened for each change and
 * closed straight after, never held. Builds 11-17 kept the session open from start-up, and the HOME menu froze both
 * consoles from then on (#740, #747, #753: every step of ours on the way had returned). The system uses gsp::Lcd itself
 * on the way to the HOME menu; while its port is busy, srvGetServiceHandle waits for room in it by default (libctru
 * srv.c, the blocking policy; Rosalina's own threads take the same care, MyThread.c). 0.3 never opened gsp::Lcd.
 * 2 also: after start-up the open is non-blocking (srvSetBlockingPolicy around gspLcdInit), a failed open is tried
 * again later with a growing wait (logged once a streak), and it is never opened inside an APT hook (the change waits
 * for the main loop's next tick). proposals/3ds-code-review-0.4.md H1. Lock held for all of these.
 */
static int sSessionMode = 2;
static int sInHook;            /* dim_3ds_away from an APT hook: no open there */
static int sPending;           /* a change waits for an open */
static u64 sRetryAtMs, sRetryWaitMs;
static int sFailLogged;
static u64 dim_now_ms(void) {
    return svcGetSystemTick() / (SYSCLOCK_ARM11 / 1000);
}
static int lcd_open(int startUp) {
    Result r;
    if (sOpen) {
        return 1;
    }
    if (sSessionMode >= 2 && !startUp) {
        if (sInHook || dim_now_ms() < sRetryAtMs) {
            sPending = 1;
            return 0;
        }
        srvSetBlockingPolicy(true);
        r = gspLcdInit();
        srvSetBlockingPolicy(false);
    } else {
        r = gspLcdInit();
    }
    sOpen = R_SUCCEEDED(r);
    if (sOpen) {
        sPending = 0;
        sRetryWaitMs = 0;
        sFailLogged = 0;
    } else if (!startUp) {
        sPending = 1;
        sRetryWaitMs = sRetryWaitMs == 0 ? 100 : (sRetryWaitMs * 2 > 5000 ? 5000 : sRetryWaitMs * 2);
        sRetryAtMs = dim_now_ms() + sRetryWaitMs;
        if (!sFailLogged) {
            sFailLogged = 1;
            plat_log("dim: gsp::Lcd busy (0x%08lX): tried again later", (unsigned long) r);
        }
    }
    return sOpen;
}
static void lcd_close(void) {
    if (sOpen && sSessionMode != 0) {
        gspLcdExit();
        sOpen = 0;
    }
}
static int sCanRestore;    /* the player's levels are known */
static u32 sSaved[2];      /* their raw brightness: top, bottom */
static int sMode;
static int sRacing, sAway;
static u64 sWakeUntilMs;   /* No bottom: lit until then after a tap */
/* What the backlights are now set to (-1 unknown): dimmed (0/1) each, bottom powered off (0/1). */
static int sTopDim, sBottomDim, sBottomOff;

static u64 now_ms(void) {
    return svcGetSystemTick() / (SYSCLOCK_ARM11 / 1000);
}

static int available(int mode) {
    return mode == DIM_OFF || mode == DIM_NO_BOTTOM || sCanRestore;
}

/* Puts the backlights where the mode, the race and the HOME menu say. Lock held. */
static void apply(void) {
    int topDim, bottomDim, bottomOff;
    if (!sReady) {
        return;
    }
    topDim = !sAway && sMode == DIM_BOTH;
    bottomDim = !sAway && (sMode == DIM_BOTTOM || sMode == DIM_BOTH);
    bottomOff = !sAway && sMode == DIM_NO_BOTTOM && sRacing && now_ms() >= sWakeUntilMs;
    if ((topDim == sTopDim || !sCanRestore) && (bottomDim == sBottomDim || !sCanRestore) && bottomOff == sBottomOff) {
        sPending = 0;
        return; // Nothing to change: gsp::Lcd isn't opened
    }
    if (!lcd_open(0)) {
        return; // (Tried again by the main loop's tick: sPending)
    }
    if (topDim != sTopDim && sCanRestore) {
        Result r = topDim ? GSPLCD_SetBrightness(GSPLCD_SCREEN_TOP, DIM_LEVEL)
                          : GSPLCD_SetBrightnessRaw(GSPLCD_SCREEN_TOP, sSaved[0]);
        sTopDim = topDim;
        plat_log("dim: top %s (0x%08lX)", topDim ? "dimmed" : "restored", (unsigned long) r);
    }
    if (bottomDim != sBottomDim && sCanRestore) {
        Result r = bottomDim ? GSPLCD_SetBrightness(GSPLCD_SCREEN_BOTTOM, DIM_LEVEL)
                             : GSPLCD_SetBrightnessRaw(GSPLCD_SCREEN_BOTTOM, sSaved[1]);
        sBottomDim = bottomDim;
        plat_log("dim: bottom %s (0x%08lX)", bottomDim ? "dimmed" : "restored", (unsigned long) r);
    }
    if (bottomOff != sBottomOff) {
        Result r = bottomOff ? GSPLCD_PowerOffBacklight(GSPLCD_SCREEN_BOTTOM)
                             : GSPLCD_PowerOnBacklight(GSPLCD_SCREEN_BOTTOM);
        sBottomOff = bottomOff;
        plat_log("dim: bottom backlight %s (0x%08lX)", bottomOff ? "off" : "on", (unsigned long) r);
    }
    lcd_close();
}

void dim_3ds_init(void) {
    u32 top = 0, bottom = 0;
    if (!plat_switch("DKR_DIM", 1)) {
        return; /* DKR_DIM 0: no row, and the backlights are never touched (sReady stays 0) */
    }
    LightLock_Lock(&sLock);
    sSessionMode = plat_switch("DKR_DIM_SESSION", 2);
    sReady = lcd_open(1);
    if (sReady && R_SUCCEEDED(GSPLCD_GetBrightness(GSPLCD_SCREEN_TOP, &top)) &&
        R_SUCCEEDED(GSPLCD_GetBrightness(GSPLCD_SCREEN_BOTTOM, &bottom)) && top >= 0x10 && bottom >= 0x10) {
        sSaved[0] = top;
        sSaved[1] = bottom;
        sCanRestore = 1;
    }
    lcd_close();
    sTopDim = sBottomDim = sBottomOff = 0;
    sMode = settings_get("dim", DIM_OFF);
    if (sMode < 0 || sMode >= DIM_MODES || !available(sMode)) {
        sMode = DIM_OFF;
    }
    plat_log("dim: lcd %s, brightness %s (top 0x%02lX bottom 0x%02lX), mode %d, session %s", sReady ? "ok" : "failed",
             sCanRestore ? "read" : "not readable", (unsigned long) top, (unsigned long) bottom, sMode,
             sSessionMode == 0 ? "held (DKR_DIM_SESSION 0)" : sSessionMode == 1 ? "opened per change"
                                                                   : "opened per change, without blocking");
    apply();
    LightLock_Unlock(&sLock);
}

int dim_3ds_session_open(void) {
    return sOpen;
}

int dim_3ds_mode(void) {
    return sMode;
}

/* step -1 or +1 through the modes this console can put back. */
void dim_3ds_step(int step) {
    LightLock_Lock(&sLock);
    do {
        sMode = (sMode + step + DIM_MODES) % DIM_MODES;
    } while (!available(sMode));
    sWakeUntilMs = 0;
    apply();
    LightLock_Unlock(&sLock);
    settings_set("dim", sMode);
}

const char *dim_3ds_value(void) {
    static const char *const sNames[DIM_MODES] = { "Off", "Bottom", "Both", "No bottom" };
    return port_text(sNames[sMode]);
}

const char *dim_3ds_hint(void) {
    static const char *const sHints[DIM_MODES] = {
        "Screens at your system brightness", "Bottom screen at its lowest brightness",
        "Both screens at their lowest brightness", "Bottom light off in races; tap it to see it"
    };
    if (sMode == DIM_OFF && !sCanRestore) {
        return port_text("This console: Off or No bottom");
    }
    return port_text(sHints[sMode]);
}

/* From the game thread when a race with the bottom screen's HUD starts or ends. */
void dim_3ds_race(int racing) {
    LightLock_Lock(&sLock);
    sRacing = racing;
    sWakeUntilMs = 0;
    apply();
    LightLock_Unlock(&sLock);
}

/* A tap on the bottom screen: with No bottom, light it for a while. */
void dim_3ds_touch(void) {
    if (sMode != DIM_NO_BOTTOM) {
        return;
    }
    LightLock_Lock(&sLock);
    sWakeUntilMs = now_ms() + DIM_WAKE_S * 1000;
    apply();
    LightLock_Unlock(&sLock);
}

/* Bench 39 (core 1 check): a bench row's DKR_DIM_SESSION, read again when the overrides change (never while away).
 * 0 holds gsp::Lcd as builds 11-17 did; leaving 0 closes it. A HOME press in such a row closes it on the way (the
 * builds 11-17 freeze) and opens per change for the rest of the row. */
static int sBenchHeld;
static void session_reread(void) {
    static int sEpoch = -1;
    int mode;
    if (sEpoch == gPlatSwitchEpoch || !sReady) {
        return;
    }
    LightLock_Lock(&sLock);
    if (!sAway && !sInHook) {
        sEpoch = gPlatSwitchEpoch;
        mode = plat_switch("DKR_DIM_SESSION", 2);
        if (mode != sSessionMode) {
            sSessionMode = mode;
            sBenchHeld = mode == 0;
            if (mode == 0) {
                lcd_open(1);
            } else {
                lcd_close();
            }
            plat_log("dim: session %s (bench row)", mode == 0 ? "held (DKR_DIM_SESSION 0)" : "opened per change");
        }
    }
    LightLock_Unlock(&sLock);
}

/* The main loop, every 16 ms: the light goes off again once the tap's time is up. */
void dim_3ds_tick(void) {
    session_reread();
    if (sPending && dim_now_ms() >= sRetryAtMs) { // DKR_DIM_SESSION 2: a change that couldn't open gsp::Lcd
        LightLock_Lock(&sLock);
        apply();
        LightLock_Unlock(&sLock);
        return;
    }
    if (sMode != DIM_NO_BOTTOM || !sRacing || sBottomOff || sWakeUntilMs == 0 || now_ms() < sWakeUntilMs) {
        return;
    }
    LightLock_Lock(&sLock);
    apply();
    LightLock_Unlock(&sLock);
}

/* away 1: the HOME menu, sleep or exit (the player's brightness back, the light on); 0: back in the game. */
void dim_3ds_away(int away) {
    LightLock_Lock(&sLock);
    sInHook = 1; // (Called from the APT hooks only)
    sAway = away;
    if (away && sBenchHeld) { // (session_reread: never held across the HOME menu)
        sBenchHeld = 0;
        sSessionMode = 2;
        lcd_close();
    }
    if (!away) {
        // Waking up turns the backlights on at the system's levels whatever we had set.
        sTopDim = sBottomDim = sBottomOff = 0;
    }
    apply();
    sInHook = 0;
    LightLock_Unlock(&sLock);
}
