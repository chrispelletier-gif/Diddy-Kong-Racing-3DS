/*
 * Graphics upgrades, round two: textures (roadmap Phase 8b; plat/gx_settings.h). Included by gfx_rdp.c before
 * decode_into_cache, so it shares the walk's statics.
 *
 * A texture can be given a larger, smoother copy when the walk decodes it (GfxTexture.hdPixels, the same plumbing a
 * texture pack's picture uses: the renderers upload that picture and nothing else changes, since texture coordinates
 * are normalised and width, height and pixels stay the game's own):
 *  - G7 the 3D world's textures 2x, or 4x when small, with an edge-directed filter (gx_pixels.h);
 *  - G7a the same 2x for what the HUD, text and menus draw;
 *  - G20 the sky's 4x, smooth, in full colour;
 *  - G21 shadows upscaled and blurred.
 * Which applies depends on what the texture is first drawn as (its class, from the draw kind tag current when it is
 * looked up). A texture decoded during a level load isn't being drawn yet: it is made as a world texture, and the few
 * that turn out to be something else are made again the first time they are looked up in a frame (find_texture frees
 * the entry and decodes it again), a few texels a frame so no frame is held up for long. The same path makes textures
 * again after a setting changes (gx_tex_sweep frees them at the next frame's start).
 * A texture pack's picture always wins (tex.packed). G19 sharpness is a mipmap level bias the renderers add
 * (gGfxSharpBias in gfx_mip_lod_bias); it is part of a texture's "wanted" code so a change uploads textures again.
 *
 * Memory: the copies are kept while the texture is (the renderer may read them again), so they stop being made when
 * less than GX_TEX_MIN_HEAP_KB of heap or GX_TEX_MIN_GPU_KB of the renderer's texture memory would be left.
 */
#include "plat/gx_settings.h"
#include "gx_pixels.h"

float gGfxSharpBias; // gfx_backend.h

enum { GXC_UNKNOWN, GXC_WORLD, GXC_HUD, GXC_SKY, GXC_SHADOW };
/* A "wanted" code: the filter in bits 4-5, the scale (1, 2 or 4) in bits 0-2, the sharpness in bits 6-7. */
enum { GXT_NONE = 0, GXT_EDGE = 0x10, GXT_SMOOTH = 0x20, GXT_SOFT = 0x30 };
#define GXT_MODE(code) ((code) & 0x30)
#define GXT_SCALE(code) ((code) & 7)

#define GX_TEX_MIN_HEAP_KB 6144
#define GX_TEX_MIN_GPU_KB 12288
#define GX_TEX_FRAME_TEXELS 4096 /* Source texels made again in one frame (the first texture always goes) */

static s32 sGxTexOn;         // A texture upgrade is on, or was (entries may hold copies to undo)
static s32 sGxTexBudget;     // Source texels left this frame (gx_tex_frame)
static u32 sGxTexSeenEpoch;  // gx_epoch() at the last frame
static s32 sGxNextClass;     // The class for the decode that follows a stale entry's free (0: the current one's)
static u32 sGxTexBytes;      // Bytes of copies held now
static u32 sGxTexStats[4];   // Made, made again in a frame, put off (budget), refused (memory)
static s32 sGxTexBreak;      // DKR_GX_TEX_CHECK 2: broken on purpose (rule K6): a stale texture is kept
static s32 sGxTexCheck;      // DKR_GX_TEX_CHECK: every entry's copy checked against its wanted code each 60 frames

static inline u32 gx_tex_class_now(void) {
    if (sPrewarming) {
        return GXC_UNKNOWN;
    }
    switch (sDrawKind) {
        case PORT_DRAW_SKY:
            return GXC_SKY;
        case PORT_DRAW_SHADOWS:
            return GXC_SHADOW;
        case PORT_DRAW_HUD:
        case PORT_DRAW_OTHER:
            return GXC_HUD;
        default:
            return GXC_WORLD;
    }
}

/* What a texture of this class and size should be now. */
static u32 gx_tex_wanted(u32 cls, u32 w, u32 h) {
    u32 scale = 1, mode = GXT_NONE, maxDim = 512, maxArea = 512 * 512;
    if (cls == GXC_SHADOW && gx_get(GX_SOFT_SHADOWS)) {
        mode = GXT_SOFT;
        scale = (w <= 64 && h <= 64) ? 4 : 2;
    } else if (cls == GXC_SKY && gx_get(GX_HD_SKY)) {
        mode = GXT_SMOOTH;
        scale = 4;
        maxDim = 1024;
        maxArea = 1024 * 512;
    } else if (cls == GXC_HUD) {
        if (gx_get(GX_UPSCALE_HUD)) {
            mode = GXT_EDGE;
            scale = 2;
        }
    } else if (gx_get(GX_UPSCALE)) {
        mode = GXT_EDGE;
        scale = (gx_get(GX_UPSCALE) == 2 && w * h <= 64 * 64) ? 4 : 2;
    }
    while (scale > 1 && (w * scale > maxDim || h * scale > maxDim || w * h * scale * scale > maxArea)) {
        scale /= 2;
    }
    if (scale <= 1 || w < 2 || h < 2) {
        mode = GXT_NONE;
        scale = 1;
    }
    return mode | scale | ((u32) gx_get(GX_SHARPNESS) << 6);
}

/*
 * A setting changed: every texture whose class is known and that is no longer as wanted is freed here, at the frame's
 * start (as dropped textures are), so whatever captured it (a material, a kart's page) sees it gone and looks it up
 * again, which decodes it as wanted. One frame of decodes when a setting is changed in the menu, none otherwise.
 */
static COLD NOINLINE void gx_tex_sweep(void) {
    u32 i;
    if (sGxTexBreak) {
        return;
    }
    for (i = 0; i < TEX_CACHE_SIZE; i++) {
        TexCacheEntry *e = &sTexCache[i];
        if (e->used && !e->tex.packed && e->gxClass != GXC_UNKNOWN &&
            gx_tex_wanted(e->gxClass, e->width, e->height) != e->gxWanted && !texture_in_use(e, NULL)) {
            free_entry_later(e);
        }
    }
}

/* Once a walk frame. */
static NOINLINE void gx_tex_frame(void) { // (Out of line: once a frame, kept out of the walk's hot code)
    static const float sBias[3] = { 0.0f, -0.75f, -1.5f }; // Turned up 2026-11-07 (owner: too subtle)
    s32 any;
    gx_refresh();
    any = gx_get(GX_UPSCALE) | gx_get(GX_UPSCALE_HUD) | gx_get(GX_HD_SKY) | gx_get(GX_SOFT_SHADOWS) |
          gx_get(GX_SHARPNESS);
    if (any && !sGxTexOn) {
        sGxTexOn = TRUE; // Stays on: turning the settings off again must find the copies to undo
        sGxTexCheck = plat_switch("DKR_GX_TEX_CHECK", 0);
        sGxTexBreak = sGxTexCheck == 2;
    }
    gGfxSharpBias = sBias[gx_get(GX_SHARPNESS)];
    sGxTexBudget = GX_TEX_FRAME_TEXELS;
    if (sGxTexOn && gx_epoch() != sGxTexSeenEpoch) {
        sGxTexSeenEpoch = gx_epoch();
        tex_memo_forget(); // Every lookup goes through find_texture again, which makes stale textures again
        gx_tex_sweep();
    }
}

/*
 * A cache hit with a texture upgrade on: 0 the entry is as wanted; 1 it must be made again (the caller frees it and
 * decodes it again); 2 it should be, but not in this frame (its lookup isn't memoed, so it is asked again).
 */
static NOINLINE s32 gx_tex_stale(TexCacheEntry *e, const GfxTexture *pinned) {
    u32 cls = gx_tex_class_now(), wanted;
    if (e->tex.packed) {
        return 0; // A texture pack's picture
    }
    if (cls == GXC_UNKNOWN || (e->gxClass != GXC_UNKNOWN && e->gxClass != cls)) {
        cls = e->gxClass; // Not drawn yet, or drawn two ways: the first use decides, so it is never made twice
    }
    wanted = gx_tex_wanted(cls, e->width, e->height);
    if (wanted == e->gxWanted) {
        e->gxClass = (u8) cls;
        return 0;
    }
    if (UNLIKELY(sGxTexBreak)) {
        e->gxClass = (u8) cls;
        return 0; // K6: kept as it is (the check below must report it)
    }
    if (texture_in_use(e, pinned)) {
        return 2; // Triangles waiting to be drawn hold it
    }
    if (!sPrewarming && !sBetweenFrames) {
        if (sGxTexBudget < GX_TEX_FRAME_TEXELS && sGxTexBudget < (s32) (e->width * e->height)) {
            sGxTexStats[2]++;
            return 2;
        }
        sGxTexBudget -= (s32) (e->width * e->height);
        sGxTexStats[1]++;
    }
    sGxNextClass = (s32) cls;
    return 1;
}

/* A decoded entry (decode_into_cache, before its upload): its class, its wanted code and, when that asks for one and
 * there is memory, its larger copy. */
static NOINLINE void gx_tex_make(TexCacheEntry *e) {
    u32 cls = sGxNextClass ? (u32) sGxNextClass : gx_tex_class_now();
    u32 w = e->width, h = e->height, code, k, W, H, n;
    const unsigned int *src = e->tex.pixels;
    unsigned int *out, *mid = NULL;
    short *tmp;
    int format;
    sGxNextClass = 0;
    e->gxClass = (u8) cls;
    if (e->tex.packed) {
        e->gxWanted = 0;
        return;
    }
    code = gx_tex_wanted(cls, w, h);
    e->gxWanted = (u8) code; // What was wanted, made or not: a refusal isn't tried again every frame
    if (GXT_MODE(code) == GXT_NONE) {
        return;
    }
    k = GXT_SCALE(code);
    W = w * k;
    H = h * k;
    n = W * H;
    if (plat_heap_free_kb() < GX_TEX_MIN_HEAP_KB + n * 8 / 1024 ||
        gfxb_texture_room_kb() < GX_TEX_MIN_GPU_KB + n * 6 / 1024) {
        if (sGxTexStats[3]++ == 0) {
            plat_log("texture upgrades: memory is short (heap %u KB, renderer %u KB free), the rest stay as they are",
                     plat_heap_free_kb(), gfxb_texture_room_kb());
        }
        return;
    }
    out = plat_malloc(n * 4);
    tmp = plat_malloc((size_t) W * h * 4 * sizeof(short) * (k == 4 && GXT_MODE(code) == GXT_EDGE ? 2 : 1));
    if (k == 4 && GXT_MODE(code) == GXT_EDGE) {
        mid = plat_malloc(w * h * 4 * 4);
    }
    if (out == NULL || tmp == NULL || (k == 4 && GXT_MODE(code) == GXT_EDGE && mid == NULL)) {
        plat_free(out);
        plat_free(tmp);
        plat_free(mid);
        sGxTexStats[3]++;
        return;
    }
    switch (GXT_MODE(code)) {
        case GXT_EDGE:
            if (k == 2) {
                gx_px_edge2x(src, w, h, e->wrapS, e->wrapT, out, tmp);
            } else {
                gx_px_edge2x(src, w, h, e->wrapS, e->wrapT, mid, tmp);
                gx_px_edge2x(mid, w * 2, h * 2, e->wrapS, e->wrapT, out, tmp);
            }
            // The game's own colour depth where it was 16 or 8 bits: a quarter (or half) of the memory of full colour.
            format = e->tex.format == GFX_TEXFMT_LA4 ? GFX_TEXFMT_LA8 : e->tex.format;
            break;
        case GXT_SOFT: {
            unsigned int *blurTmp = plat_malloc(n * 4);
            gx_px_cubic(src, w, h, (int) k, e->wrapS, e->wrapT, out, tmp);
            if (blurTmp != NULL) {
                gx_px_blur(out, W, H, (int) k, e->wrapS, e->wrapT, blurTmp);
                plat_free(blurTmp);
                gx_px_soft_darken(src, w * h, out, n);
            }
            format = GFX_TEXFMT_RGBA8; // The soft edge needs every alpha level
            break;
        }
        default:
            gx_px_cubic(src, w, h, (int) k, e->wrapS, e->wrapT, out, tmp);
            format = GFX_TEXFMT_RGBA8; // The sky's gradients in full colour
            break;
    }
    plat_free(tmp);
    plat_free(mid);
    gx_px_fit(out, n, format);
    e->tex.hdPixels = out;
    e->tex.hdWidth = (unsigned short) W;
    e->tex.hdHeight = (unsigned short) H;
    e->tex.format = (unsigned char) format;
    sGxTexBytes += n * 4;
    sGxTexStats[0]++;
}

/* An entry's copy is about to be freed (entry_pixels_free). */
static void gx_tex_freed(const TexCacheEntry *e) {
    if (e->tex.hdPixels != NULL && !e->tex.packed) {
        sGxTexBytes -= (u32) e->tex.hdWidth * e->tex.hdHeight * 4;
    }
}

/*
 * DKR_GX_TEX_CHECK=1 (rule K6; 2 breaks gx_tex_stale on purpose): every 60 frames, each entry drawn in the last 60
 * frames is compared with what its class wants now; one that differs for more than 600 frames in a row was missed by
 * the path that makes textures again (the budget only puts a texture off for a few frames). Reported as the
 * "gx textures" check and logged.
 */
static COLD void gx_tex_check(s32 frame) {
    static u32 sFirstWrongFrame;
    u32 i, wrong = 0, seen = 0;
    if (frame % 60 != 0) {
        return;
    }
    for (i = 0; i < TEX_CACHE_SIZE; i++) {
        const TexCacheEntry *e = &sTexCache[i];
        if (!e->used || e->tex.packed || (u32) frame - e->lastFrame > 60 || e->gxClass == GXC_UNKNOWN) {
            continue;
        }
        seen++;
        if (gx_tex_wanted(e->gxClass, e->width, e->height) != e->gxWanted) {
            wrong++;
        }
    }
    if (wrong == 0) {
        sFirstWrongFrame = 0;
    } else if (sFirstWrongFrame == 0) {
        sFirstWrongFrame = (u32) frame;
    }
    plat_check_report("gx textures", wrong != 0 && (u32) frame - sFirstWrongFrame >= 600);
    if (frame % 600 == 0) {
        plat_log("gx textures: %u made, %u made again in a frame, %u put off, %u refused, %u KB held; check: %u of %u "
                 "drawn lately not as wanted%s",
                 (unsigned) sGxTexStats[0], (unsigned) sGxTexStats[1], (unsigned) sGxTexStats[2],
                 (unsigned) sGxTexStats[3], (unsigned) (sGxTexBytes / 1024), (unsigned) wrong, (unsigned) seen,
                 wrong != 0 && (u32) frame - sFirstWrongFrame >= 600 ? " (WRONG for 600 frames)" : "");
    }
}
