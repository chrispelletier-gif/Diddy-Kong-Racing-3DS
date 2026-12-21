/*
 * The Settings menu on the bottom screen. The panel's "Settings" button (update_3ds.c) opens it over the top of the
 * screen (plat_3ds_menu_draw; plat/bottom_screen.c draws it in the game's style). Its pages are tabs down the left:
 * Picture, Screen, the added pages, then (in a debug build) Test run and Tools. A page is a list of rows, each a
 * label with its value between arrows (or the game's ON and OFF labels; or just an arrow for a row that does
 * something). Tapping the left half of a value steps it back, anywhere else on the row steps it forward; the row
 * tapped is lit and its hint shown under the rows. Taps sound like the game's menus. The panel shows Close, and
 * Prev / Next when a page has more rows than fit.
 *
 * Other parts of the port add a page with menu_3ds_add_page; it gets a tab. Settings are saved in settings.txt
 * (plat/settings.h) or a file of their owner's. Everything here runs on the bottom screen's thread (update_3ds.c), so
 * a page's functions are called from that thread.
 */
#include <3ds.h>
#include <stdio.h>
#include <string.h>

#include "dim_3ds.h"
#include "exbanner_3ds.h"
#include "menu_3ds.h"
#include "plat/bottom_screen.h"
#include "plat/gx_settings.h"
#include "plat/options.h"
#include "plat/plat.h"
#include "plat/profile.h"
#include "plat/settings.h"
#include "plat/texpack.h"

void plat_3ds_menu_draw(const BsMenu *menu);
void plat_3ds_set_antialias_setting(int aa);
int plat_3ds_antialias_setting(void);
void plat_3ds_set_mipmap_setting(int mode);
int plat_3ds_mipmap_setting(void);
void plat_3ds_set_colour_setting(int level);
int plat_3ds_colour_setting(void);
void plat_3ds_set_screen_setting(int which, int on);
int plat_3ds_screen_setting(int which);
int plat_3ds_stereo_tuning(int which);
void plat_3ds_step_stereo_tuning(int which, int step);
int plat_3ds_wide800_supported(void);
void plat_3ds_set_guard_band_setting(int on);
int plat_3ds_guard_band_setting(void);
long port_autorun_enabled(void);
void port_autorun_request(long start);
long port_autorun_switch_count(void);
long port_autorun_shelved_count(void);
long port_autorun_batch_count(void);
const char *port_autorun_batch_label(long index);
long port_autorun_batch_info(long index, long *races, long *minutes, long *shader);
void gfxb_gs_ladder_arm(void);

typedef struct MenuPage {
    const char *title;
    int (*count)(void);
    const char *(*label)(int i);
    void (*value)(int i, char *out, int size); /* An empty value: the row does something, or opens a page. */
    void (*change)(int i, int step);           /* step is -1 or +1. */
    const char *(*hint)(int i);                /* Optional; NULL or "" for none. */
    const char *note;                          /* Optional line under the rows. */
} MenuPage;

/* The rows of a page shown at once (the screen's geometry is in bottom_screen.h). */
#define ROWS_PER_PAGE bs_menu_rows()

#define MAX_PAGES 8
static MenuPage sPages[MAX_PAGES];
static int sPageCount;

/* The tabs, in order: Picture, Screen, the added pages, then the debug build's Test run and Tools. */
static const MenuPage *sTabs[MAX_PAGES + 4];
static int sTabCount;

static const MenuPage *sPage;
static const MenuPage *sLastPage; // The menu opens where it was left.
static int sFirst;  // First row shown.
static int sPicked = -1; // The row tapped last, of all the page's rows; -1 for none.
static int sResult; // What a tap asked of the panel (MENU_*).
static int sDrawnTestRun = -1;
static unsigned int sDrawnChanges; // options_change_count() when drawn: the game's menus change the same values.

static const MenuPage sPicturePage, sScreenPage, sTestRunPage, sToolsPage;

static void draw(void);

static void open_page(const MenuPage *page) {
    sPage = page;
    sLastPage = page;
    sFirst = 0;
    sPicked = -1;
    draw();
}

/*
 * The settings of the first and last tabs, numbered as the old main page had them: anti-aliasing, frame rate, mipmaps, colour boost, the Screen page (a tab now), render ahead, the profiler, updates and the bug report.
 * The Picture page (also the game's VIDEO OPTIONS) and the Tools page each show some of them, less the ones a player's
 * build (plat.h PLAT_DEBUG_TOOLS) hides (main_hidden): the pages' own functions number the rows shown and the row_*
 * ones these.
 */
enum {
    MAIN_AA,
    MAIN_FPS,
    MAIN_MIPMAPS,
    MAIN_COLOUR,
    MAIN_SCREEN,
    MAIN_AHEAD,
    MAIN_GPU_MATHS,
    MAIN_STEREO_ONCE,
    MAIN_PROFILER,
    MAIN_UPDATES,
    MAIN_BUGREPORT,
    MAIN_PICTURE_DELAY,
    MAIN_PICTURE,
    MAIN_RESEND_RESULTS,
    MAIN_TEX_DUMP,
    MAIN_O3DS_RENDER,
    MAIN_TEX_PACK // (the Picture page's; after the Tools page's rows, which are numbered from MAIN_PROFILER)
};

/* The Old 3DS renderer row (plat_init): the game's core, or the system core with a share of its time. */
static const char *const sO3dsRender[4] = { "Game core", "System 30%", "System 50%", "System 80%" };

static int is_old_3ds(void) {
    bool isNew3DS = false;
    APT_CheckNew3DS(&isNew3DS);
    return !isNew3DS;
}

/* Anti-aliasing in the order the row steps through (PLAT_AA_* values). */
static const int sAaOrder[3] = { PLAT_AA_OFF, PLAT_AA_2X, PLAT_AA_4X };
static const char *const sAaNames[3] = { "Off", "4x", "2x" }; // By PLAT_AA_* value

static const char *const sColourLevels[4] = { "Off", "Low", "Medium", "High" };
static const char *const sMipmapModes[3] = { "Off", "On", "Show" };

/* The performance switches and the debug tools: the profiler, updates (which install test builds) and bug reports
 * (which need a GitHub token). */
static int main_hidden(int row) {
    if (row == MAIN_TEX_PACK) {
        // G8: New 3DS first (an Old 3DS has DKR_TEX_PACK_OLD3DS until its memory is known, P88), and only with a
        // pack on the card (looked for at start-up), so a player without one keeps the four-row page.
        return is_old_3ds() || texpack_count() == 0;
    }
    return !PLAT_DEBUG_TOOLS && (row == MAIN_AHEAD || row >= MAIN_GPU_MATHS);
}

static const int sPictureDelays[3] = { 5, 10, 20 };

int menu_3ds_picture_delay(void) {
    int i, seconds = settings_get("shotdelay", 10);
    for (i = 0; i < 3; i++) {
        if (sPictureDelays[i] == seconds) {
            return seconds;
        }
    }
    return 10;
}

static const char *row_label(int i) {
    if (i == MAIN_PICTURE_DELAY) {
        return "Picture delay";
    } else if (i == MAIN_PICTURE) {
        return "Send bottom screen picture";
    }
    if (i == MAIN_AA) {
        return "Anti-aliasing";
    } else if (i == MAIN_FPS) {
        return "Frame rate";
    } else if (i == MAIN_MIPMAPS) {
        return "Mipmaps";
    } else if (i == MAIN_COLOUR) {
        return "Colour boost";
    } else if (i == MAIN_SCREEN) {
        return "Screen";
    } else if (i == MAIN_AHEAD) {
        return "Render ahead";
    } else if (i == MAIN_GPU_MATHS) {
        return "GPU vertex maths";
    } else if (i == MAIN_STEREO_ONCE) {
        return "3D made once";
    } else if (i == MAIN_PROFILER) {
        return "Profiler";
    } else if (i == MAIN_UPDATES) {
        return "Check for updates";
    } else if (i == MAIN_O3DS_RENDER) {
        return "Renderer (restart)";
    } else if (i == MAIN_RESEND_RESULTS) {
        return "Send test results again";
    } else if (i == MAIN_TEX_PACK) {
        return "Texture pack";
    } else if (i == MAIN_TEX_DUMP) {
        return "Dump textures (HD pack)";
    }
    return "Send a bug report";
}

static void row_value(int i, char *out, int size) {
    if (i == MAIN_PICTURE_DELAY) {
        snprintf(out, size, "%d s", menu_3ds_picture_delay());
    } else if (i == MAIN_AA) {
        snprintf(out, size, "%s", sAaNames[plat_3ds_antialias_setting()]);
    } else if (i == MAIN_FPS) {
        snprintf(out, size, port_text("%d fps"), plat_frame_rate_setting());
    } else if (i == MAIN_MIPMAPS) {
        snprintf(out, size, "%s", sMipmapModes[plat_3ds_mipmap_setting()]);
    } else if (i == MAIN_COLOUR) {
        snprintf(out, size, "%s", sColourLevels[plat_3ds_colour_setting()]);
    } else if (i == MAIN_AHEAD) {
        snprintf(out, size, port_text("%d frame%s"), plat_render_ahead(), plat_render_ahead() == 1 ? "" : "s");
    } else if (i == MAIN_GPU_MATHS) {
        static const char *const sLevels[4] = { "Off", "On", "+ track", "+ track, models" };
        snprintf(out, size, "%s", sLevels[plat_gpu_maths_setting()]);
    } else if (i == MAIN_STEREO_ONCE) {
        snprintf(out, size, "%s", plat_stereo_once_setting() ? "On" : "Off");
    } else if (i == MAIN_PROFILER) {
        snprintf(out, size, "%s", prof_user_enabled() ? "On" : "Off");
    } else if (i == MAIN_O3DS_RENDER) {
        snprintf(out, size, "%s", sO3dsRender[settings_get("o3ds_render", 0) & 3]);
    } else if (i == MAIN_TEX_PACK) {
        // The pack's folder name, cut to what a chip as wide as the page's others holds (bottom_screen.c stepper: 8
        // letters; a longer value would widen its chip past its neighbours' left edge).
        int pack = texpack_setting();
        snprintf(out, size < 9 ? size : 9, "%s", pack >= 0 ? texpack_name(pack) : "Off");
    } else if (i == MAIN_TEX_DUMP) {
        snprintf(out, size, "%s", texpack_dumping() ? "On" : "Off");
    } else {
        out[0] = '\0';
    }
}

static const char *row_hint(int i) {
    if (i == MAIN_PICTURE_DELAY) {
        return "Wait before the picture is taken";
    } else if (i == MAIN_PICTURE) {
        return "Closes the menu; open a page and wait";
    } else if (i == MAIN_AA) {
        return plat_3ds_antialias_setting() == PLAT_AA_2X ? "Smoother edges: each pixel drawn 2 times"
                                                           : "Smoother edges: each pixel drawn 4 times";
    } else if (i == MAIN_FPS) {
        return plat_frame_rate_setting() == 20 ? "Steady 20 (Old 3DS)" : "60 when a frame fits (try AA off)";
    } else if (i == MAIN_MIPMAPS) {
        return plat_3ds_mipmap_setting() == 2 ? "Tints each level a colour" : "No shimmer on distant textures";
    } else if (i == MAIN_COLOUR) {
        return "Richer colours on the 3DS screen";
    } else if (i == MAIN_SCREEN) {
        return "Widescreen, 800 pixels, 3D";
    } else if (i == MAIN_AHEAD) {
        return plat_render_ahead() == 2 ? "Fewer dropped frames, a frame more lag" : "The N64's timing";
    } else if (i == MAIN_GPU_MATHS) {
        return "Test: P30, then P31 track, P34 models";
    } else if (i == MAIN_STEREO_ONCE) {
        return "Test (P33): needs the 3D slider up";
    } else if (i == MAIN_PROFILER) {
        return "Frame times on this screen";
    } else if (i == MAIN_UPDATES) {
        return "Install a newer build from GitHub";
    } else if (i == MAIN_O3DS_RENDER) {
        return "Old 3DS: lend it the system core";
    } else if (i == MAIN_RESEND_RESULTS) {
        return "The last run's results, from the SD card";
    } else if (i == MAIN_TEX_PACK) {
        return "HD textures, from the next load";
    } else if (i == MAIN_TEX_DUMP) {
        return "PNG files, named for packs, in textures-dump";
    }
    return "Log and snapshot (also SELECT+touch)";
}

static void row_change(int i, int step) {
    if (i == MAIN_PICTURE_DELAY) {
        int at;
        for (at = 0; at < 2 && sPictureDelays[at] != menu_3ds_picture_delay(); at++) {}
        settings_set("shotdelay", sPictureDelays[(at + step + 3) % 3]);
    } else if (i == MAIN_PICTURE) {
        sResult = MENU_PICTURE;
    } else if (i == MAIN_AA) {
        int at;
        for (at = 0; at < 3 && sAaOrder[at] != plat_3ds_antialias_setting(); at++) {}
        plat_3ds_set_antialias_setting(sAaOrder[(at + step + 3) % 3]);
    } else if (i == MAIN_FPS) {
        // 30, 60, then a steady 20 for an Old 3DS (which has no 60).
        static const int sRates[3] = { 30, 60, 20 };
        static const int sOldRates[2] = { 30, 20 };
        const int *rates = plat_can_60fps() ? sRates : sOldRates;
        int n = plat_can_60fps() ? 3 : 2, at;
        for (at = 0; at < n - 1 && rates[at] != plat_frame_rate_setting(); at++) {}
        plat_set_frame_rate_setting(rates[(at + step + n) % n]);
    } else if (i == MAIN_MIPMAPS) {
        int modes = PLAT_DEBUG_TOOLS ? 3 : 2; // Show is for debugging.
        plat_3ds_set_mipmap_setting((plat_3ds_mipmap_setting() + step + modes) % modes);
    } else if (i == MAIN_COLOUR) {
        plat_3ds_set_colour_setting((plat_3ds_colour_setting() + step + 4) % 4);
    } else if (i == MAIN_SCREEN) {
        open_page(&sScreenPage);
    } else if (i == MAIN_AHEAD) {
        plat_set_render_ahead(plat_render_ahead() == 1 ? 2 : 1);
    } else if (i == MAIN_GPU_MATHS) {
        plat_set_gpu_maths_setting((plat_gpu_maths_setting() + step + 4) % 4);
    } else if (i == MAIN_STEREO_ONCE) {
        plat_set_stereo_once_setting(!plat_stereo_once_setting());
    } else if (i == MAIN_PROFILER) {
        prof_set_user_enabled(!prof_user_enabled());
    } else if (i == MAIN_UPDATES) {
        sResult = MENU_UPDATES;
    } else if (i == MAIN_O3DS_RENDER) {
        settings_set("o3ds_render", ((settings_get("o3ds_render", 0) & 3) + step + 4) % 4);
    } else if (i == MAIN_RESEND_RESULTS) {
        sResult = MENU_RESEND_RESULTS;
    } else if (i == MAIN_TEX_PACK) {
        // Off, then each pack on the card.
        int at = texpack_setting(), n = texpack_count() + 1;
        texpack_set_setting((at + 1 + step + n) % n - 1);
    } else if (i == MAIN_TEX_DUMP) {
        texpack_set_dumping(!texpack_dumping());
    } else {
        sResult = MENU_BUGREPORT;
    }
}

/* The Picture page: the players' settings first, then the performance switches. */
static const int sPictureRows[8] = { MAIN_AA,       MAIN_FPS,   MAIN_MIPMAPS,   MAIN_COLOUR,
                                     MAIN_TEX_PACK, MAIN_AHEAD, MAIN_GPU_MATHS, MAIN_STEREO_ONCE };

static int picture_hidden(int row) {
    return main_hidden(sPictureRows[row]);
}

static int picture_row(int i) {
    return sPictureRows[options_visible_row(8, picture_hidden, i)];
}

static int picture_count(void) {
    return options_visible_count(8, picture_hidden);
}

static const char *picture_label(int i) {
    return row_label(picture_row(i));
}

static void picture_value(int i, char *out, int size) {
    row_value(picture_row(i), out, size);
}

static const char *picture_hint(int i) {
    return row_hint(picture_row(i));
}

static void picture_change(int i, int step) {
    row_change(picture_row(i), step);
}

/*
 * The bottom screen's Picture page also lists the graphics upgrades (plat/gx_settings.h; a New 3DS's only, none on an
 * Old 3DS) after its own rows. They are not in the game's own Video options (sVideo below keeps the plain functions).
 */
/* One list: the upgrades follow the page's own rows directly. */
static int picture_page_own(void) {
    return picture_count();
}

static int picture_page_count(void) {
    return gx_page_count(picture_page_own(), ROWS_PER_PAGE);
}

/* The list's row at the page's position i (gx_page_row: the 0.4 list is dealt evenly over its pages), or one past
 * the list for a slot that stays empty. */
static int picture_page_row(int i) {
    int row = gx_page_row(i, picture_page_own(), ROWS_PER_PAGE);
    return row >= 0 ? row : picture_page_own() + gx_option_count();
}

static const char *picture_page_label(int i) {
    i = picture_page_row(i);
    if (i >= picture_page_own() + gx_option_count()) {
        return NULL;
    }
    return i < picture_count() ? picture_label(i) : i < picture_page_own() ? NULL : gx_option_label(i - picture_page_own());
}

static void picture_page_value(int i, char *out, int size) {
    i = picture_page_row(i);
    if (i < picture_count()) {
        picture_value(i, out, size);
    } else if (i >= picture_page_own()) {
        gx_option_value(i - picture_page_own(), out, size);
    } else if (size > 0) {
        out[0] = '\0';
    }
}

static const char *picture_page_hint(int i) {
    i = picture_page_row(i);
    return i < picture_count() ? picture_hint(i) : i < picture_page_own() ? NULL : gx_option_hint(i - picture_page_own());
}

static void picture_page_change(int i, int step) {
    i = picture_page_row(i);
    if (i < picture_count()) {
        picture_change(i, step);
    } else if (i >= picture_page_own()) {
        gx_option_change(i - picture_page_own(), step);
    }
}

static const MenuPage sPicturePage = { "Picture", picture_page_count, picture_page_label, picture_page_value,
                                       picture_page_change, picture_page_hint, NULL };

/* The Tools page (a debug build's only): the profiler, updates, bug reports, sending test results again and the
 * texture dumper (G8: a pack author's file names), and on an Old 3DS where its renderer runs. */
static int tools_count(void) {
    return is_old_3ds() ? 8 : 7;
}

static const char *tools_label(int i) {
    return row_label(MAIN_PROFILER + i);
}

static void tools_value(int i, char *out, int size) {
    row_value(MAIN_PROFILER + i, out, size);
}

static const char *tools_hint(int i) {
    return row_hint(MAIN_PROFILER + i);
}

static void tools_change(int i, int step) {
    row_change(MAIN_PROFILER + i, step);
}

static const MenuPage sToolsPage = { "Tools", tools_count, tools_label, tools_value, tools_change, tools_hint, NULL };

/* The top screen (roadmap phase 6, gfx_c3d.c): widescreen, the 800 pixel mode and stereo 3D, each on or off, the 3D
 * tuning (G5a-G5e: depth, convergence, HUD depth, auto convergence and its comfort target, in gfx_c3d.c's order),
 * where widescreen puts the race HUD (plat_hud_edges), and edge trimming (the guard band clip, a test toggle for the
 * blue patches in widescreen, issue #147, which a player's build leaves out). As on the main page, the screen_row_*
 * functions number every row. */
enum { SCREEN_STEREO_FIRST = 3, SCREEN_HUD = 8, SCREEN_DIM = 9, SCREEN_GUARD_BAND = 10, SCREEN_ROWS = 11 };
#define SCREEN_STEREO_ROW(i) ((i) >= SCREEN_STEREO_FIRST && (i) < SCREEN_HUD)

static int screen_hidden(int row) {
    /* DKR_DIM (default on): 0 takes the Dim screens row away (dim_3ds then never touches the backlights) */
    return (!PLAT_DEBUG_TOOLS && row == SCREEN_GUARD_BAND) || (row == SCREEN_DIM && !plat_switch("DKR_DIM", 1));
}

static const char *screen_row_label(int i) {
    static const char *const sLabels[SCREEN_ROWS] = { "Widescreen",       "800 pixels",     "Stereo 3D",
                                                      "3D depth",         "3D convergence", "3D HUD depth",
                                                      "Auto convergence", "Comfort target", "HUD",
                                                      "Dim screens",      "Edge trimming" };
    return sLabels[i];
}

static const char *const sWideStyles[4] = { "Off", "Wide", "Balanced", "Zoomed" };

static void screen_row_value(int i, char *out, int size) {
    if (i == 0) {
        snprintf(out, size, "%s", sWideStyles[plat_3ds_screen_setting(0)]);
    } else if (SCREEN_STEREO_ROW(i)) {
        int which = i - SCREEN_STEREO_FIRST, v = plat_3ds_stereo_tuning(which);
        if (which == 2) {
            snprintf(out, size, port_text(v == 0 ? "On screen" : v > 0 ? "%d out" : "%d in"), v > 0 ? v : -v);
        } else if (which == 3) {
            snprintf(out, size, "%s", v ? "On" : "Off");
        } else {
            snprintf(out, size, "%d%%", v);
        }
    } else if (i == SCREEN_HUD) {
        snprintf(out, size, "%s", plat_hud_edges() ? "Screen edges" : "4:3");
    } else if (i == SCREEN_DIM) {
        snprintf(out, size, "%s", dim_3ds_value());
    } else if (i == SCREEN_GUARD_BAND) {
        snprintf(out, size, "%s", plat_3ds_guard_band_setting() ? "On" : "Off");
    } else {
        snprintf(out, size, "%s", plat_3ds_screen_setting(i) ? "On" : "Off");
    }
}

static const char *screen_row_hint(int i) {
    if (i == 0) {
        static const char *const sHints[4] = { "4:3 picture in the middle", "Most to the sides; edges stretch most",
                                               "Between Wide and Zoomed", "4:3's sides, less top; no extra stretch" };
        return sHints[plat_3ds_screen_setting(0)];
    } else if (i == 1) {
        return plat_3ds_wide800_supported() ? "Sharper picture while 3D is off" : "Not on this console (2DS)";
    } else if (SCREEN_STEREO_ROW(i)) {
        static const char *const sStereoHints[5] = {
            "How deep the 3D looks", "Higher: the kart comes out of the screen", "Where the HUD and text sit in 3D",
            "Keeps close things from popping out", "How far things may come out"
        };
        return sStereoHints[i - SCREEN_STEREO_FIRST];
    } else if (i == SCREEN_HUD) {
        return plat_hud_edges() ? "Widescreen HUD out at the sides" : "Widescreen HUD in the 4:3 middle";
    } else if (i == SCREEN_DIM) {
        return dim_3ds_hint();
    } else if (i == SCREEN_GUARD_BAND) {
        return "Cuts triangles far off screen";
    }
    return "With the 3D slider; no anti-aliasing in 3D";
}

static void screen_row_change(int i, int step) {
    if (i == 0) {
        plat_3ds_set_screen_setting(0, (plat_3ds_screen_setting(0) + step + 4) % 4);
    } else if (SCREEN_STEREO_ROW(i)) {
        plat_3ds_step_stereo_tuning(i - SCREEN_STEREO_FIRST, step);
    } else if (i == SCREEN_HUD) {
        plat_set_hud_edges(!plat_hud_edges());
    } else if (i == SCREEN_DIM) {
        dim_3ds_step(step);
    } else if (i == SCREEN_GUARD_BAND) {
        plat_3ds_set_guard_band_setting(!plat_3ds_guard_band_setting());
    } else {
        plat_3ds_set_screen_setting(i, !plat_3ds_screen_setting(i));
    }
}

static int screen_count(void) {
    return options_visible_count(SCREEN_ROWS, screen_hidden);
}

static const char *screen_label(int i) {
    return screen_row_label(options_visible_row(SCREEN_ROWS, screen_hidden, i));
}

static void screen_value(int i, char *out, int size) {
    screen_row_value(options_visible_row(SCREEN_ROWS, screen_hidden, i), out, size);
}

static const char *screen_hint(int i) {
    return screen_row_hint(options_visible_row(SCREEN_ROWS, screen_hidden, i));
}

static void screen_change(int i, int step) {
    screen_row_change(options_visible_row(SCREEN_ROWS, screen_hidden, i), step);
}

static const MenuPage sScreenPage = {
    "Screen", screen_count, screen_label, screen_value, screen_change, screen_hint, "Changes show from the next frame"
};

/* The test run (port_autorun.c): stop the one running, or start one of its kinds; the GS freeze test row (gfx_c3d.c
 * gs_ladder) restarts the game and runs before the title. On an Old 3DS the Shelved switches row (a New 3DS bench) is
 * the 60 fps bench, and the last two rows turn the Old 3DS 60 fps mode and its far-kart models on or off (P55,
 * plat.h plat_o3ds_60_mode; saved, used from the next frame). The last row is the 60 Hz picture (DKR_INTERP60,
 * S8 / P39, gpu_interp.inc), a setting tried in play (left / right), never an env.txt line. The slim track shader row
 * (DKR_TRACK_SLIM with DKR_PROG_SWITCH, the race 19 freeze fix) is one too: off, with the light program switch, or
 * with the command list split before each switch (the freeze diagnosis); each way has its own hang marker. */
#define TEST_ROWS 23
#define TEST_SHELVED 7
#define TEST_GS_LADDER 11
#define TEST_60_MODE 12
#define TEST_60_LOD 13
#define TEST_INTERP60 14
#define TEST_SLIM 15
#define TEST_SEND6 16 // Send test 6x (bugreport_3ds.c bugreport_send_test): the last results sent 6 times in a row
void bugreport_send_test(int count);
#define TEST_SEND_LONG 17 // Long send test (bugreport_3ds.c): a 200-race-sized results set sent 3 times in a row
void bugreport_send_long_test(void);
#define TEST_MEMORY 18 // Memory saver test (P88, main_3ds.c): restarts with the smaller pool and the trimmed ROM copy
void memtest_arm(void);
#define TEST_BANNER 19 // HOME banner test (exbanner_3ds.c): banner B's probe, a test picture in the extended banner
#define TEST_BLUEBOX 20 // Blue box finder (rcp_dkr.c bgdraw_render, DKR_BLUEBOX_PROBE): a setting, Off / On
#define TEST_SEND_BROKEN 21 // Broken heap send test (bugreport_3ds.c): the long send with the heap cut up as after a bench
void bugreport_send_broken_heap_test(void);
#define TEST_PANIC 22 // Crash report check (panic_check.h): libctru made to panic; the next start says PASS or FAIL
void bugreport_panic_check(void);
/* On an Old 3DS the bench batches come first (Bench 20, then Bench 1 to 12, 16 to 19 and 21, port_autorun.c enum
 * BenchBatch: the switch bench a few features at a time, owner 2026-11-26), then the rows above: test_row gives a
 * row's number among those, or -1 - the batch's index for a batch. */
#ifndef PORT_AUTORUN_BATCH_REQUEST
#define PORT_AUTORUN_BATCH_REQUEST 100 // (port.h: port_autorun_request's 100 + a batch's index)
#endif
static int test_batches(void) {
    return (int) port_autorun_batch_count();
}

static int test_row(int i) {
    return i < test_batches() ? -1 - i : i - test_batches();
}

static int test_count(void) {
    return port_autorun_enabled() ? 1 : test_batches() + TEST_ROWS;
}

static const char *test_label_row(int i);
static void test_value_row(int i, char *out, int size);
static const char *test_hint_row(int i);
static void test_change_row(int i, int step);

static const char *test_label(int i) {
    int row = test_row(i);
    if (port_autorun_enabled()) {
        return "Stop the test run";
    }
    return row < 0 ? port_autorun_batch_label(-1 - row) : test_label_row(row);
}

static void test_value(int i, char *out, int size) {
    int row = test_row(i);
    if (row < 0 || port_autorun_enabled()) {
        out[0] = '\0';
        return;
    }
    test_value_row(row, out, size);
}

static const char *test_hint(int i) {
    static char sBatchHint[64];
    int row = test_row(i);
    long races, minutes, shader;
    if (port_autorun_enabled() || row >= 0) {
        return test_hint_row(port_autorun_enabled() ? 0 : row);
    }
    port_autorun_batch_info(-1 - row, &races, &minutes, &shader);
    snprintf(sBatchHint, sizeof(sBatchHint), port_text(shader ? "%ld races, ~%ld min; shader, may freeze" :
                                                                "%ld races, ~%ld min"),
             races, minutes);
    return sBatchHint;
}

static void test_change(int i, int step) {
    int row = test_row(i);
    if (row >= 0 || port_autorun_enabled()) {
        test_change_row(port_autorun_enabled() ? 0 : row, step);
        return;
    }
    port_autorun_request(PORT_AUTORUN_BATCH_REQUEST + (-1 - row));
    // The run turns on at the game's next frame.
    svcSleepThread(200 * 1000 * 1000);
    sResult = MENU_CLOSE;
}

static const char *test_label_row(int i) {
    static const char *const sStart[TEST_ROWS] = { "Full test",    "Quick test", "Boss fights",        "GPU bench",
                                                   "Switch bench", "Whole game", "Whole game (short)",
                                                   "Shelved switches", "Lean switch bench", "Lean quick test",
                                                   "Lean full test", "GS freeze test",
                                                   "60 fps mode (Old 3DS)", "60 fps: far karts simpler",
                                                   "60 Hz picture", "Slim track shader", "Send test 6x",
                                                   "Long send test", "Memory saver test",
                                                   "HOME banner test", "Blue box finder",
                                                   "Broken heap send test", "Crash report check" };
    if (port_autorun_enabled()) {
        return "Stop the test run";
    }
    return i == TEST_SHELVED && plat_old_3ds() ? "60 fps bench" : sStart[i];
}

/* The 60 Hz picture row's value: DKR_INTERP60 (0 off, 1 interpolated, 2 extrapolated), with DKR_INTERP60_CHECK. */
static int test_interp60_value(void) {
    int mode = plat_switch("DKR_INTERP60", 0);
    if (mode == 1 && plat_switch("DKR_INTERP60_CHECK", 0) == 1) {
        return 3;
    }
    return mode == 1 || mode == 2 ? mode : 0;
}

/* The slim track shader row's value: 0 off, 1 DKR_TRACK_SLIM with the light program switch, 2 with the list split. */
static int test_slim_value(void) {
    int mode = plat_switch("DKR_PROG_SWITCH", 1); // (gfx_c3d.c PROG_SWITCH_DEFAULT)
    if (!plat_switch("DKR_TRACK_SLIM", 0)) {
        return 0;
    }
    return mode == 2 ? 2 : 1;
}

/* The HOME banner test row: whether the test picture is written (-1: not looked yet; the menu asks every frame). */
static int sBannerTest = -1;

static void test_value_row(int i, char *out, int size) {
    static const char *const sInterp[4] = { "Off", "Smooth", "Ahead", "Smooth + check" };
    static const char *const sSlim[3] = { "Off", "Light switch", "Split list" };
    if (i == TEST_BANNER && !port_autorun_enabled()) {
        if (sBannerTest < 0) {
            sBannerTest = exbanner_3ds_present();
        }
        snprintf(out, size, "%s", sBannerTest ? "Test picture" : "Logo");
        return;
    }
    if (i == TEST_SLIM && !port_autorun_enabled()) {
        snprintf(out, size, "%s", port_text(sSlim[test_slim_value()]));
        return;
    }
    if (i == TEST_INTERP60 && !port_autorun_enabled()) {
        snprintf(out, size, "%s", port_text(sInterp[test_interp60_value()]));
        return;
    }
    if (i == TEST_BLUEBOX && !port_autorun_enabled()) {
        snprintf(out, size, "%s", port_text(plat_switch("DKR_BLUEBOX_PROBE", 0) ? "On" : "Off"));
        return;
    }
    if (!port_autorun_enabled() && (i == TEST_60_MODE || i == TEST_60_LOD)) {
        int on = i == TEST_60_MODE ? plat_o3ds_60_setting() : plat_o3ds_60_lod_setting();
        snprintf(out, size, "%s", port_text(on ? "On" : "Off"));
        return;
    }
    out[0] = '\0';
}

static const char *test_hint_row(int i) {
    static const char *const sStart[TEST_ROWS] = {
        "Every track and character, ~8 hours", "5 slowest tracks twice, ~20 minutes",
        "All 10 boss races once, ~30 minutes", "3 heavy tracks x 5 GPU settings, ~30 min",
        NULL, "Every part of the game, ~5 hours",
        "Every part, 1 lap each, ~1 hour", NULL,
        "Switch bench, profiler off as in a player's build",
        "Quick test, profiler off as in a player's build",
        "Full test, profiler off as in a player's build",
        "Restarts the game; ~1 min, may need power-offs",
        "Old 3DS: 60 fps in 2D, AA off; 3D stays 30",
        "Test: other karts' models swap sooner at 60",
        "Old 3DS at 30 fps, 3D off: a picture every retrace",
        "Native track's shader; split = freeze diagnosis",
        "Sends the last results 6 times, ~10-20 min",
        "200-race-size results sent 3x, ~10 min",
        "Restarts with less memory held; quick test, ~20 min",
        "Test picture in the HOME banner; again: off",
        "Tracks menu: box magenta or green = its source",
        "Heap cut up as after a bench: 3 sends + control",
        "Closes the game; start it again for the result" };
    static char sSwitchHint[64];
    if (port_autorun_enabled()) {
        return "The results so far go out as a report";
    }
    if (i == TEST_BANNER && exbanner_3ds_status()[0] != '\0') {
        return exbanner_3ds_status();
    }
    if (i == 4) {
        long sets = port_autorun_switch_count() + 1; // The usual settings, then each switch flipped
        if (sets < 2) {
            return "No switches to test right now";
        }
        snprintf(sSwitchHint, sizeof(sSwitchHint), port_text("3 heavy tracks x %ld switch sets, ~%ld min"), sets,
                 (sets * 13 + 1) / 2);
        return sSwitchHint;
    }
    if (i == TEST_SHELVED && plat_old_3ds()) {
        long sets = port_autorun_shelved_count() + 1;
        snprintf(sSwitchHint, sizeof(sSwitchHint), port_text("60 fps mode, 3 heavy tracks x %ld sets, ~%ld min"), sets,
                 (sets * 13 + 1) / 2);
        return sSwitchHint;
    }
    if (i == TEST_SHELVED) {
        long sets = port_autorun_shelved_count() + 1;
        if (sets < 2) {
            return "Shelved switches: a New 3DS bench";
        }
        snprintf(sSwitchHint, sizeof(sSwitchHint), port_text("3 heavy tracks x %ld shelved switch sets, ~%ld min"),
                 sets, (sets * 13 + 1) / 2);
        return sSwitchHint;
    }
    return sStart[i];
}

static void test_change_row(int i, int step) {
    if (i == TEST_SLIM && !port_autorun_enabled()) {
        // Off, Light switch, Split list. The native track draws on the GPU on an Old 3DS by default.
        int v = (test_slim_value() + (step < 0 ? 2 : 1)) % 3;
        plat_override_switch("DKR_TRACK_SLIM", v != 0 ? 1 : -1);
        plat_override_switch("DKR_PROG_SWITCH", v != 0 ? v : -1);
        return; // A setting: the menu stays open
    }
    if (i == TEST_INTERP60 && !port_autorun_enabled()) {
        // Off, Smooth, Ahead, Smooth + check (the self-check's counts go to log.txt every 10 s).
        int v = (test_interp60_value() + (step < 0 ? 3 : 1)) % 4;
        plat_override_switch("DKR_INTERP60", v == 3 ? 1 : v);
        plat_override_switch("DKR_INTERP60_CHECK", v == 3 ? 1 : -1);
        return; // A setting: the menu stays open
    }
    if (i == TEST_BANNER && !port_autorun_enabled()) {
        // A setting: writes the test picture or takes it away, then HOME shows the result. The page stays open.
        sBannerTest = sBannerTest == 1 ? !exbanner_3ds_remove() : exbanner_3ds_write_test();
        return;
    }
    if (i == TEST_BLUEBOX && !port_autorun_enabled()) {
        plat_override_switch("DKR_BLUEBOX_PROBE", plat_switch("DKR_BLUEBOX_PROBE", 0) ? -1 : 1);
        return; // A setting: the menu stays open
    }
    (void) step;
    if (!port_autorun_enabled() && (i == TEST_60_MODE || i == TEST_60_LOD)) {
        // A setting, not a run: the page stays open.
        if (i == TEST_60_MODE) {
            plat_set_o3ds_60_setting(!plat_o3ds_60_setting());
        } else {
            plat_set_o3ds_60_lod_setting(!plat_o3ds_60_lod_setting());
        }
        return;
    }
    if (port_autorun_enabled()) {
        port_autorun_request(0);
    } else if (i == TEST_PANIC) {
        // Not a test run: written down on the SD card, then the renderer overfills the GPU queue at its next frame.
        bugreport_panic_check();
    } else if (i == TEST_SEND_BROKEN) {
        // Not a test run: the long send test's files, sent 3 times (and a control) with the heap cut into 40 KB pieces.
        bugreport_send_broken_heap_test();
    } else if (i == TEST_SEND_LONG) {
        // Not a test run: made-up files the size of a 200-race run's, sent by the button thread (Old 3DS: game held).
        bugreport_send_long_test();
    } else if (i == TEST_SEND6) {
        // Not a test run: the button thread sends while the game waits at the title (Old 3DS, DKR_NET_HOLD_RUN).
        bugreport_send_test(6);
    } else if (i == TEST_MEMORY) {
        // Armed on the SD card for the next start only (main_3ds.c memtest_boot), which then runs the quick test.
        memtest_arm();
        if (!envIsHomebrew()) {
            aptSetChainloaderToSelf();
        }
        plat_request_quit();
    } else if (i == TEST_GS_LADDER) {
        // Armed on the SD card, so it also carries on after a power-off; a .cia starts again by itself, a .3dsx goes
        // back to the Homebrew Launcher to be started again.
        gfxb_gs_ladder_arm();
        if (!envIsHomebrew()) {
            aptSetChainloaderToSelf();
        }
        plat_request_quit();
    } else {
        // port_autorun_request: 1 the full run, 3 the quick test, 4 the boss fights, 2 the GPU benchmark, 5 the switch
        // bench, 6 the whole game run, 7 its short variant, 8 the shelved switches bench, 9-11 the lean switch bench,
        // quick test and full test.
        static const long sRequests[11] = { 1, 3, 4, 2, 5, 6, 7, 8, 9, 10, 11 };
        port_autorun_request(sRequests[i]);
    }
    // The run turns on or off at the game's next frame.
    svcSleepThread(200 * 1000 * 1000);
    sResult = MENU_CLOSE;
}

static const MenuPage sTestRunPage = {
    "Test run", test_count, test_label, test_value, test_change, test_hint, "Starts at the title; saves not written"
};

/*
 * The game's VIDEO OPTIONS and SCREEN OPTIONS (plat/options.h): the Picture and Screen pages' rows, less the ones a
 * player's build hides, as here. Every one can change mid-race.
 */
void menu_3ds_add_options(void) {
    static const OptionsSection sVideo = { picture_count,  picture_label, picture_value,
                                           picture_change, picture_hint,  NULL };
    static const OptionsSection sScreen = {
        screen_count, screen_label, screen_value, screen_change, screen_hint, NULL
    };
    options_add(OPTIONS_VIDEO, &sVideo);
    options_add(OPTIONS_SCREEN, &sScreen);
}

void menu_3ds_add_page(const char *title, int (*count)(void), const char *(*label)(int i),
                       void (*value)(int i, char *out, int size), void (*change)(int i, int step)) {
    menu_3ds_add_page_hint(title, count, label, value, change, NULL, NULL);
}

void menu_3ds_add_page_hint(const char *title, int (*count)(void), const char *(*label)(int i),
                            void (*value)(int i, char *out, int size), void (*change)(int i, int step),
                            const char *(*hint)(int i), const char *note) {
    MenuPage *page;
    if (sPageCount >= MAX_PAGES) {
        plat_log("menu: no room for the %s page", title);
        return;
    }
    page = &sPages[sPageCount];
    memset(page, 0, sizeof(*page));
    page->title = title;
    page->count = count;
    page->label = label;
    page->value = value;
    page->change = change;
    page->hint = hint;
    page->note = note;
    sPageCount++;
}

/* Drawing. */

static void draw(void) {
    int count = sPage->count(), slot;
    BsMenu menu;

    if (sFirst >= count) {
        sFirst = 0;
    }
    memset(&menu, 0, sizeof(menu));
    snprintf(menu.title, sizeof(menu.title), "%s", sPage->title);
    for (slot = 0; slot < sTabCount && slot < BS_MENU_TABS; slot++) {
        snprintf(menu.tabs[slot], sizeof(menu.tabs[slot]), "%s", sTabs[slot]->title);
        if (sTabs[slot] == sPage) {
            menu.tab = slot;
        }
    }
    menu.tabCount = slot;
    menu.picked = sPicked >= sFirst && sPicked < sFirst + ROWS_PER_PAGE ? sPicked - sFirst : -1;
    if (count > ROWS_PER_PAGE) {
        snprintf(menu.pages, sizeof(menu.pages), "%d/%d", sFirst / ROWS_PER_PAGE + 1,
                 (count + ROWS_PER_PAGE - 1) / ROWS_PER_PAGE);
    }
    for (slot = 0; slot < ROWS_PER_PAGE && sFirst + slot < count; slot++) {
        BsMenuRow *row = &menu.rows[slot];
        int i = sFirst + slot;
        const char *hint, *label = sPage->label(i);
        if (label == NULL) {
            break; // An empty slot: the rest of this page stays empty (the Picture page's upgrades start a new one)
        }
        hint = sPage->hint != NULL ? sPage->hint(i) : NULL;
        snprintf(row->label, sizeof(row->label), "%s", label);
        sPage->value(i, row->value, sizeof(row->value));
        snprintf(row->hint, sizeof(row->hint), "%s", hint != NULL ? hint : "");
        menu.rowCount++;
    }
    if (sPage->note != NULL) {
        snprintf(menu.note, sizeof(menu.note), "%s", sPage->note);
    } else if (sPage == &sToolsPage) {
        snprintf(menu.note, sizeof(menu.note), port_text("Build %.32s"), plat_build_version());
    } else {
        snprintf(menu.note, sizeof(menu.note), "Tap a value's arrows to change it");
    }
    plat_3ds_menu_draw(&menu);
    sDrawnTestRun = port_autorun_enabled() != 0;
    sDrawnChanges = options_change_count();
}

/* The panel's calls. */

static void make_tabs(void) {
    int i;
    sTabCount = 0;
    sTabs[sTabCount++] = &sPicturePage;
    sTabs[sTabCount++] = &sScreenPage;
    for (i = 0; i < sPageCount; i++) {
        sTabs[sTabCount++] = &sPages[i];
    }
    if (PLAT_DEBUG_TOOLS) {
        sTabs[sTabCount++] = &sTestRunPage;
        sTabs[sTabCount++] = &sToolsPage;
    }
}

/* Opens the page left last (the first, the first time). */
void menu_3ds_open(void) {
    make_tabs();
    open_page(sLastPage != NULL ? sLastPage : sTabs[0]);
}

/* Opens the page with this title (the panel's Controls button). Returns 0 if there is none. */
int menu_3ds_open_page(const char *title) {
    int i;
    make_tabs();
    for (i = 0; i < sTabCount; i++) {
        if (strcmp(sTabs[i]->title, title) == 0) {
            open_page(sTabs[i]);
            return 1;
        }
    }
    return 0;
}

void menu_3ds_close(void) {
    plat_3ds_menu_draw(NULL);
    sPage = NULL;
}

/* Whether the page has rows before (direction -1) or after (+1) the ones shown. */
int menu_3ds_can_scroll(int direction) {
    return direction < 0 ? sFirst > 0 : sFirst + ROWS_PER_PAGE < sPage->count();
}

void menu_3ds_scroll(int direction) {
    if (menu_3ds_can_scroll(direction)) {
        sFirst += direction * ROWS_PER_PAGE;
        sPicked = -1;
        draw();
    }
}

/* A tap at (x, y) above the panel. Returns what the panel should do (MENU_*). */
int menu_3ds_tap(int x, int y) {
    int slot, i, hit, stepBack;
    char value[48];

    if (sPage == NULL) {
        return MENU_STAY;
    }
    hit = bs_menu_hit(x, y, sTabCount, &slot, &stepBack);
    if (hit == BS_MENU_HIT_TAB) {
        if (sTabs[slot] != sPage) {
            plat_request_ui_sound(PLAT_UI_SOUND_MOVE);
            open_page(sTabs[slot]);
        }
        return MENU_STAY;
    }
    if (hit != BS_MENU_HIT_ROW) {
        return MENU_STAY;
    }
    i = sFirst + slot;
    if (slot >= ROWS_PER_PAGE || i >= sPage->count() || sPage->label(i) == NULL) {
        return MENU_STAY;
    }
    sPage->value(i, value, sizeof(value));
    sPicked = i;
    sResult = MENU_STAY;
    // A value changing, or a row that does something or opens a page.
    plat_request_ui_sound(value[0] != '\0' ? PLAT_UI_SOUND_MOVE : PLAT_UI_SOUND_SELECT);
    sPage->change(i, value[0] != '\0' && stepBack ? -1 : 1);
    if (sResult == MENU_STAY && sPage != NULL) {
        // Redraws the changed row (all of them, as a change can add or remove rows, and the lit row moves).
        draw();
    }
    return sResult;
}

/* Every few seconds: the test run can end by itself, and the game's menus can change a setting shown. */
void menu_3ds_refresh(void) {
    if (sPage != NULL &&
        (sDrawnTestRun != (port_autorun_enabled() != 0) || sDrawnChanges != options_change_count())) {
        draw();
    }
}
