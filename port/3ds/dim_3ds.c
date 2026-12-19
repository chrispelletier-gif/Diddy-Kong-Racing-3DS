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
static int sKeepOpen;      /* DKR_DIM_SESSION 0: the session held from start-up to exit, as builds 11-17 */
static int sOpen;          /* gsp::Lcd open now */

/*
 * DKR_DIM_SESSION (default 1, both consoles; 0 = builds 11-17): gsp::Lcd is opened for each change and closed straight
 * after, never held. Builds 11-17 kept the session open from start-up, and the HOME menu froze both consoles from then
 * on (#740, #747, #753: every step of ours on the way had returned). The system uses gsp::Lcd itself on the way to
 * the HOME menu (and to dim the screens after a while without input); with an application holding a session it
 * blocks, and the whole console hangs with no input, HOME included (the same hang, and the same fix, in 3DSync 0.9.1:
 * github.com/vllni/3DSync/pull/81). 0.3 never opened gsp::Lcd. Lock held for both.
 */
static int lcd_open(void) {
    if (!sOpen) {
        sOpen = R_SUCCEEDED(gspLcdInit());
    }
    return sOpen;
}
static void lcd_close(void) {
    if (sOpen && !sKeepOpen) {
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
        return; // Nothing to change: gsp::Lcd isn't opened
    }
    if (!lcd_open()) {
        plat_log("dim: gsp::Lcd could not be opened");
        return;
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
    sKeepOpen = plat_switch("DKR_DIM_SESSION", 1) == 0;
    sReady = lcd_open();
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
             sKeepOpen ? "held (DKR_DIM_SESSION 0)" : "opened per change");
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

/* The main loop, every 16 ms: the light goes off again once the tap's time is up. */
void dim_3ds_tick(void) {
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
    sAway = away;
    if (!away) {
        // Waking up turns the backlights on at the system's levels whatever we had set.
        sTopDim = sBottomDim = sBottomOff = 0;
    }
    apply();
    LightLock_Unlock(&sLock);
}
