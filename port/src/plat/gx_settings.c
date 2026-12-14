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
    // Test run > Graphics upgrades: every one at its highest; GX_ALL=2 all but mirror water, which takes the place of
    // the reflections (the self-check row measures those; a fixed GX_MIRROR=0 there was a switch bench conflict).
    all = plat_switch("GX_ALL", 0);
    for (i = 0; i < GX_COUNT; i++) {
        int top = all == 2 && i == GX_MIRROR ? 0 : sRows[i].count - 1;
        int v = plat_old_3ds() ? 0 : plat_switch(sRows[i].bench, all ? top : pinned ? 0 : sSetting[i]);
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
    return plat_old_3ds() ? 0 : GX_COUNT;
}

const char *gx_option_label(int i) {
    return (i >= 0 && i < GX_COUNT) ? sRows[i].label : "";
}

void gx_option_value(int i, char *out, int size) {
    load();
    if (i >= 0 && i < GX_COUNT) {
        snprintf(out, size, "%s", sRows[i].names[sSetting[i]]);
    } else if (size > 0) {
        out[0] = '\0';
    }
}

void gx_option_change(int i, int step) {
    load();
    if (i < 0 || i >= GX_COUNT || plat_old_3ds()) {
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
    if (i == GX_REFLECT && sSetting[GX_MIRROR] != 0) {
        return "Turns Mirror water off";
    }
    if (i == GX_MIRROR && sSetting[GX_REFLECT] != 0) {
        return "Turns Reflections off";
    }
    return (i >= 0 && i < GX_COUNT) ? sRows[i].hint : NULL;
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
