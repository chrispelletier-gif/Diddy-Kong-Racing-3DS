/* Graphics upgrades round two (gx_settings.h): the settings, their rows and the test runs' overrides. */
#include <stdio.h>
#include <string.h>

#include "gx_settings.h"
#include "plat.h"
#include "settings.h"

/* (A row with three values never calls one "Off": the menus draw "Off" and "On" as a switch, and a row must
 * not change between a switch and a value with arrows as it is stepped.) */
typedef struct GxRow {
    const char *key;   /* settings.txt */
    const char *bench; /* test run / env.txt override */
    const char *label;
    int count;         /* values 0..count-1 */
    const char *names[3];
    const char *hint;
} GxRow;

/* Every upgrade starts off: value 0 is the game as it was. */
static const GxRow sRows[GX_COUNT] = {
    { "gxupscale", "GX_UPSCALE", "World textures", 3, { "Original", "2x", "4x" }, "Smoother track and kart textures" },
    { "gxuphud", "GX_UPSCALE_HUD", "HUD textures", 2, { "Original", "2x" }, "Smoother text and icons" },
    { "gxsharp", "GX_SHARPNESS", "Sharpness", 3, { "Normal", "Sharp", "Sharper" }, "Less blur on distant textures" },
    { "gxhdsky", "GX_HD_SKY", "Smooth sky", 2, { "Off", "On" }, "No blocky clouds" },
    { "gxsoftshadow", "GX_SOFT_SHADOWS", "Soft shadows", 2, { "Off", "On" }, "Shadows with soft edges" },
    { "gxsunshadow", "GX_SUN_SHADOWS", "Sun shadows", 2, { "Off", "On" }, "The sun casts real shadows" },
    { "gxwater2", "GX_WATER2", "Shader water", 2, { "Off", "On" }, "Lit waves, sun glints and sky sheen" },
    { "gxreflect", "GX_REFLECT", "Reflections", 3, { "None", "Subtle", "Strong" }, "Scenery mirrored on water" },
    { "gxmirror", "GX_MIRROR", "Mirror water", 2, { "Off", "On" }, "The scene itself mirrored on water" },
    { "gxclouds", "GX_CLOUDS", "Drifting clouds", 2, { "Off", "On" }, "The sky turns slowly" },
    { "gxbloom", "GX_BLOOM", "Bloom", 3, { "None", "Soft", "Strong" }, "Bright things glow" },
    { "gxboostblur", "GX_BOOST_BLUR", "Boost blur", 2, { "Off", "On" }, "Speed blur on zippers and boosts" },
    { "gxcinema", "GX_CINEMATIC", "Cinematic look", 2, { "Off", "On" }, "Vignette and richer contrast" },
    { "gxkartlod", "GX_KART_DETAIL", "Kart detail", 2, { "Normal", "Highest" }, "Distant karts keep full detail" },
    { "gxdrawdist", "GX_DRAW_DIST", "Draw distance", 2, { "Normal", "Far" }, "Fog starts further away" },
};

/* 0.4 (owner 2026-12-17: the graphics upgrades move to 0.5): the page shows only the upgrades proven on a console
 * (bench #736 and the audit in 3ds/gx-audit/). The others keep their code, their keys and their test switches, but
 * have no row, and a value saved for one in settings.txt is left there and read as off, since a player could not
 * turn it off again. DKR_GX_MENU_TRIM 0 is every row, as before. */
static const signed char sShown[] = { GX_SHARPNESS, GX_SUN_SHADOWS, GX_WATER2 };

static int trimmed(void) {
    return plat_switch("DKR_GX_MENU_TRIM", 1) != 0;
}

/* The upgrade on the page's row i, or -1. */
static int row_upgrade(int i) {
    if (!trimmed()) {
        return (i >= 0 && i < GX_COUNT) ? i : -1;
    }
    return (i >= 0 && i < (int) sizeof(sShown)) ? sShown[i] : -1;
}

static int has_row(int which) {
    int i;
    if (!trimmed()) {
        return 1;
    }
    for (i = 0; i < (int) sizeof(sShown); i++) {
        if (sShown[i] == which) {
            return 1;
        }
    }
    return 0;
}

static int sSetting[GX_COUNT];
static volatile int sValue[GX_COUNT];
static volatile int sLoaded;
static int sEpoch = -1;
static volatile unsigned int sChanges;
volatile int gGxBoost;

static void load(void) {
    int i;
    if (sLoaded) {
        return;
    }
    for (i = 0; i < GX_COUNT; i++) {
        int v = plat_old_3ds() ? 0 : settings_get(sRows[i].key, 0);
        sSetting[i] = (v < 0 || v >= sRows[i].count) ? 0 : v;
    }
    if (sSetting[GX_MIRROR]) {
        sSetting[GX_REFLECT] = 0; // (gx_option_change: one or the other)
    }
    sLoaded = 1;
}

void gx_refresh(void) {
    int i, pinned, all;
    load();
    if (sEpoch == gPlatSwitchEpoch) {
        return; // Same switches as last time (gx_option_change moves sEpoch back when a setting changes)
    }
    sEpoch = gPlatSwitchEpoch;
    // The switch bench pins every upgrade off (BENCH_GX 0, port_autorun.c sBenchRender); a row then turns its own on.
    pinned = plat_switch("BENCH_GX", 1) == 0;
    // Test run > Graphics upgrades: GX_ALL=2 every one at its highest; GX_ALL=1 all but mirror water, which takes the
    // place of the reflections (CI's "Graphics upgrades self-checks" and the self-check rows measure those).
    all = plat_switch("GX_ALL", 0);
    for (i = 0; i < GX_COUNT; i++) {
        int top = all == 1 && i == GX_MIRROR ? 0 : sRows[i].count - 1;
        int v = plat_old_3ds() ? 0 : plat_switch(sRows[i].bench, all ? top : pinned || !has_row(i) ? 0 : sSetting[i]);
        v = v < 0 ? 0 : (v >= sRows[i].count ? sRows[i].count - 1 : v);
        if (v != sValue[i]) {
            sValue[i] = v;
            sChanges++;
        }
    }
}

int gx_get(int which) {
    if (!sLoaded) {
        gx_refresh();
    }
    return sValue[which];
}

unsigned int gx_epoch(void) {
    return sChanges;
}

int gx_option_count(void) {
    return plat_old_3ds() ? 0 : trimmed() ? (int) sizeof(sShown) : GX_COUNT;
}

const char *gx_option_label(int i) {
    // The rows 0.4 keeps are not finished (owner 2026-12-17: mark them in the menu), so each says so in its name.
    static char sWip[sizeof(sShown)][32];
    int which = row_upgrade(i);
    if (which < 0) {
        return "";
    }
    if (!trimmed()) {
        return sRows[which].label;
    }
    snprintf(sWip[i], sizeof(sWip[i]), "%s (WIP)", sRows[which].label);
    return sWip[i];
}

void gx_option_value(int i, char *out, int size) {
    load();
    i = row_upgrade(i);
    if (i >= 0) {
        snprintf(out, size, "%s", sRows[i].names[sSetting[i]]);
    } else if (size > 0) {
        out[0] = '\0';
    }
}

void gx_option_change(int i, int step) {
    load();
    i = row_upgrade(i);
    if (i < 0 || plat_old_3ds()) {
        return;
    }
    sSetting[i] = (sSetting[i] + step + sRows[i].count) % sRows[i].count;
    settings_set(sRows[i].key, sSetting[i]);
    // Reflections (G13) and Mirror water (G26) are two ways to do one thing, and the mirror takes the water over
    // while it is on (gx_fx.inc): turning one on turns the other off, so the page shows what is drawn.
    if (sSetting[i] != 0 && (i == GX_MIRROR || i == GX_REFLECT)) {
        int other = i == GX_MIRROR ? GX_REFLECT : GX_MIRROR;
        if (sSetting[other] != 0) {
            sSetting[other] = 0;
            settings_set(sRows[other].key, 0);
        }
    }
    sEpoch = -1; // Read again, with the switches, at the next frame
}

const char *gx_option_hint(int i) {
    load();
    // Reflections and Mirror water are one or the other (gx_option_change): while one is on, the other's tip says
    // what turning it on does.
    i = row_upgrade(i);
    if (i == GX_REFLECT && sSetting[GX_MIRROR] != 0) {
        return "Turns Mirror water off";
    }
    if (i == GX_MIRROR && sSetting[GX_REFLECT] != 0) {
        return "Turns Reflections off";
    }
    return i >= 0 ? sRows[i].hint : NULL;
}

/* With only three upgrades after the page's own rows, a page of five would leave the second page three rows and an
 * empty panel, so the trimmed list is dealt evenly: every page gets the same number of rows (the last what is left)
 * and its other slots stay empty, which the menu already does for a row with no name. */
static int page_split(int own, int rows, int *per) {
    int total = own + gx_option_count(), pages;
    if (!trimmed() || gx_option_count() == 0 || rows <= 0 || total <= rows) {
        *per = rows;
        return total;
    }
    pages = (total + rows - 1) / rows;
    *per = (total + pages - 1) / pages;
    return (pages - 1) * rows + total - (pages - 1) * *per;
}

int gx_page_count(int own, int rows) {
    int per;
    return page_split(own, rows, &per);
}

int gx_page_row(int i, int own, int rows) {
    int per, count = page_split(own, rows, &per), row;
    if (i < 0 || i >= count || rows <= 0) {
        return -1;
    }
    if (i % rows >= per) {
        return -1;
    }
    row = i / rows * per + i % rows;
    return row < own + gx_option_count() ? row : -1;
}

const char *gx_switch_name(int i) {
    return (i >= 0 && i < GX_COUNT) ? sRows[i].bench : NULL;
}

int gx_value_count(int i) {
    return (i >= 0 && i < GX_COUNT) ? sRows[i].count : 0;
}

int gx_sky_yaw(unsigned int frame) {
    // One turn in about two minutes of 60 Hz frames (seven was too slow to see in a race, owner 2026-11-07).
    return (int) (((unsigned long long) frame * 65536ULL / 7200ULL) & 0xFFFF);
}

int gx_fog_position(int pos) {
    if (!gx_get(GX_DRAW_DIST) || pos <= 0 || pos >= 1000) {
        return pos;
    }
    // Three quarters of the distance left to the far end: fog starts and thickens much further out.
    return pos + (1000 - pos) * 3 / 4;
}
