#ifndef PORT_PLAT_GX_SETTINGS_H
#define PORT_PLAT_GX_SETTINGS_H
/*
 * Graphics upgrades, round two (roadmap Phase 8b, G7-G25; New 3DS only). Each upgrade is one setting, saved in
 * settings.txt under its key and shown on the bottom screen's Upgrades page (New 3DS). Value 0 is always the
 * original look and the default. A test run can set each one with GX_<NAME> (the switch bench pins them all off with
 * BENCH_GX 0, so a player's settings never change what a bench measures).
 *
 * gx_get() is a load; the values are read again from the settings and switches by gx_refresh(), which the walk calls
 * at the start of each frame. On an Old 3DS every value is 0 and there are no rows.
 *
 * Where each one is made:
 *  - textures (upscaling, HUD upscaling, HD sky, soft shadows, sharpness): src/gfx/gx_tex.inc, where the walk decodes
 *    a texture, so both renderers just see a larger texture;
 *  - water (shader water, reflections) and the screen (bloom, boost blur, cinematic look): src/gfx/gx_fx.inc,
 *    as ordinary extra draws the walk adds; the only thing a renderer does for them is keep a copy of the last
 *    frame's picture (gfxb_screen_texture);
 *  - clouds, kart detail and draw distance: the game's own code (tracks.c, objects.c).
 */
enum {
    GX_UPSCALE,      /* G7: 3D world textures upscaled when decoded. 0 off, 1 2x, 2 4x (small ones) */
    GX_UPSCALE_HUD,  /* G7a: HUD, text and menu textures upscaled */
    GX_SHARPNESS,    /* G19: mipmap level bias. 0 normal, 1 sharp, 2 sharper */
    GX_HD_SKY,       /* G20: sky textures upscaled 4x, smooth */
    GX_SOFT_SHADOWS, /* G21: shadow textures upscaled and blurred */
    GX_SUN_SHADOWS,  /* G27: the level's, the racers' and the trees' shadows from the sun (gfx/gx_big.inc) */
    GX_WATER2,       /* G22b: shader water, lit per pixel by the GPU (gx_water2.h). (G22 sparkles, G23 ripples: removed) */
    GX_REFLECT,      /* G13: water reflections. 0 off, 1 subtle, 2 strong */
    GX_MIRROR,       /* G26: the scene itself mirrored on the water (gfx/gx_big.inc); takes the place of GX_REFLECT */
    GX_CLOUDS,       /* G24: the sky dome turns slowly, so its clouds drift */
    GX_BLOOM,        /* G10a: bloom. 0 off, 1 soft, 2 strong */
    GX_BOOST_BLUR,   /* G10b: radial blur while boosting */
    GX_CINEMATIC,    /* G25: vignette and a gentle contrast curve */
    GX_KART_DETAIL,  /* G11a: other racers keep their most detailed model at any distance */
    GX_DRAW_DIST,    /* G11b: fog pushed further out */
    GX_COUNT
};

int gx_get(int which);
void gx_refresh(void);
/* Counts up whenever a value changed (gx_refresh), for code that keeps something made from them. */
unsigned int gx_epoch(void);

/* The settings rows (bottom screen Upgrades page): none on an Old 3DS. i is the row on the page, which since 0.4
 * holds only the upgrades proven on a console (DKR_GX_MENU_TRIM, gx_settings.c), not the GX_ number. */
int gx_option_count(void);
const char *gx_option_label(int i);
void gx_option_value(int i, char *out, int size);
void gx_option_change(int i, int step);
const char *gx_option_hint(int i);
/* The Picture page: its `own` rows, then the upgrades, `rows` to a page. gx_page_count is how many positions the
 * page has and gx_page_row the list's row (own rows first) at position i, or -1 for a slot left empty: the 0.4 list
 * is dealt evenly over its pages (gx_settings.c). */
int gx_page_count(int own, int rows);
int gx_page_row(int i, int own, int rows);
/* The switch that sets upgrade i in a test run ("GX_BLOOM"...), and how many values it has. */
const char *gx_switch_name(int i);
int gx_value_count(int i);

/* G24: the sky dome's turn now (0..65535), from the game's frame count (so lockstep runs repeat). */
int gx_sky_yaw(unsigned int frame);
/* G10b: the game says how hard the player is boosting (0..255), read by the walk. */
extern volatile int gGxBoost;
/* G11b: a fog position (N64 0..1000) pushed out with the draw distance setting. */
int gx_fog_position(int pos);

#endif
