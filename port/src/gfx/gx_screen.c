/*
 * Graphics upgrades, round two: the last finished picture as textures (gfx_backend.h, "the last finished picture").
 * Shared by the renderers: each one only reads its own screen buffer into gfx_screen_begin's pixels.
 */
#include <stddef.h>

#include "gfx_backend.h"
#include "plat/plat.h"

volatile int gGfxScreenWant, gGfxScreenReady;
GfxTexture gGfxScreenTex, gGfxGlowTex;
static unsigned int *sPicture, *sGlow;
static unsigned short *sSum; // The glow's working rows: three channels a pixel

void gfxb_texture_upload(GfxTexture *tex);

static void texture_init(GfxTexture *tex, const unsigned int *pixels, int w, int h, int format) {
    __builtin_memset(tex, 0, sizeof(*tex));
    tex->width = (unsigned int) w;
    tex->height = (unsigned int) h;
    tex->pixels = pixels;
    tex->format = (unsigned char) format;
    tex->filter = GFX_FILTER_BILINEAR;
    tex->wrapS = tex->wrapT = GFX_WRAP_CLAMP;
    tex->atlas = 1; // Written every frame: never given mipmaps
}

unsigned int *gfx_screen_begin(void) {
    if ((gGfxScreenWant & 3) == 0) {
        gGfxScreenReady = 0; // The next time they are wanted, the first picture is waited for
        return NULL;
    }
    if (sPicture == NULL) {
        sPicture = plat_malloc(GFX_SCREEN_TEX_W * GFX_SCREEN_TEX_H * 4);
        sGlow = plat_malloc(GFX_GLOW_TEX_W * GFX_GLOW_TEX_H * 4);
        sSum = plat_malloc(GFX_GLOW_W * GFX_GLOW_H * 3 * 2 * sizeof(unsigned short));
        if (sPicture == NULL || sGlow == NULL || sSum == NULL) {
            plat_free(sPicture);
            plat_free(sGlow);
            plat_free(sSum);
            sPicture = NULL;
            return NULL;
        }
        __builtin_memset(sPicture, 0, GFX_SCREEN_TEX_W * GFX_SCREEN_TEX_H * 4);
        __builtin_memset(sGlow, 0, GFX_GLOW_TEX_W * GFX_GLOW_TEX_H * 4);
        // Five bits a channel is plenty for a picture blended in at under half strength; the glow is added over
        // wide smooth areas, where steps would show.
        texture_init(&gGfxScreenTex, sPicture, GFX_SCREEN_TEX_W, GFX_SCREEN_TEX_H, GFX_TEXFMT_RGBA5551);
        texture_init(&gGfxGlowTex, sGlow, GFX_GLOW_TEX_W, GFX_GLOW_TEX_H, GFX_TEXFMT_RGBA8);
    }
    return sPicture;
}

/* A box blur of radius 2 along one axis of the glow's sums (count pixels, step apart). */
static void blur_line(const unsigned short *src, unsigned short *dst, int count, int step) {
    int i, k, c;
    for (i = 0; i < count; i++) {
        for (c = 0; c < 3; c++) {
            unsigned int sum = 0;
            for (k = -2; k <= 2; k++) {
                int j = i + k;
                j = j < 0 ? 0 : (j >= count ? count - 1 : j);
                sum += src[j * step + c];
            }
            dst[i * step + c] = (unsigned short) (sum / 5);
        }
    }
}

static void make_glow(void) {
    int threshold = (gGfxScreenWant >> 8) & 0xFF, strength = (gGfxScreenWant >> 16) & 0xFF, x, y, i, j, c, pass;
    unsigned short *a = sSum, *b = sSum + GFX_GLOW_W * GFX_GLOW_H * 3;
    // Each glow pixel: the mean of a 4x4 block of the picture, less the threshold, scaled back up to the full range.
    for (y = 0; y < GFX_GLOW_H; y++) {
        for (x = 0; x < GFX_GLOW_W; x++) {
            unsigned int sum[3] = { 0, 0, 0 }, peak;
            for (j = 0; j < 4; j++) {
                const unsigned int *row = &sPicture[(y * 4 + j) * GFX_SCREEN_TEX_W + x * 4];
                for (i = 0; i < 4; i++) {
                    sum[0] += row[i] & 0xFF;
                    sum[1] += (row[i] >> 8) & 0xFF;
                    sum[2] += (row[i] >> 16) & 0xFF;
                }
            }
            // The picture read has the last glow added to it already. Taken off again (as near as can be told: it was
            // added a frame or two ago), or the glow would feed itself until the screen was white.
            for (c = 0; c < 3; c++) {
                unsigned int old = ((sGlow[y * GFX_GLOW_TEX_W + x] >> (c * 8)) & 0xFF) * (unsigned int) strength / 255u * 16u;
                sum[c] = sum[c] > old ? sum[c] - old : 0;
            }
            // By the brightest channel, so a glow keeps its colour (a red light glows red, not white).
            peak = sum[0] > sum[1] ? sum[0] : sum[1];
            peak = (peak > sum[2] ? peak : sum[2]) / 16;
            for (c = 0; c < 3; c++) {
                unsigned int v = 0;
                if ((int) peak > threshold) {
                    v = (sum[c] / 16) * (peak - (unsigned int) threshold) / (unsigned int) (255 - threshold);
                    v = v * 255 / peak;
                }
                a[(y * GFX_GLOW_W + x) * 3 + c] = (unsigned short) (v > 255 ? 255 : v);
            }
        }
    }
    // Two box blurs each way: close to a Gaussian about 20 screen pixels wide.
    for (pass = 0; pass < 2; pass++) {
        for (y = 0; y < GFX_GLOW_H; y++) {
            blur_line(&a[y * GFX_GLOW_W * 3], &b[y * GFX_GLOW_W * 3], GFX_GLOW_W, 3);
        }
        for (x = 0; x < GFX_GLOW_W; x++) {
            blur_line(&b[x * 3], &a[x * 3], GFX_GLOW_H, GFX_GLOW_W * 3);
        }
    }
    for (y = 0; y <= GFX_GLOW_H; y++) {
        for (x = 0; x <= GFX_GLOW_W; x++) {
            // (One more column and row, the edge's again: what a bilinear sample at the edge blends with)
            const unsigned short *p = &a[((y < GFX_GLOW_H ? y : GFX_GLOW_H - 1) * GFX_GLOW_W +
                                          (x < GFX_GLOW_W ? x : GFX_GLOW_W - 1)) * 3];
            // Half the last glow, half the new: it follows the picture smoothly, and what taking the old glow off
            // gets wrong (where the picture was at full white) can't make it flicker.
            unsigned int old = sGlow[y * GFX_GLOW_TEX_W + x];
            sGlow[y * GFX_GLOW_TEX_W + x] = ((p[0] + (old & 0xFF) + 1) / 2) | (((p[1] + ((old >> 8) & 0xFF) + 1) / 2) << 8) |
                                            (((p[2] + ((old >> 16) & 0xFF) + 1) / 2) << 16) | 0xFF000000u;
        }
    }
}

void gfx_screen_end(void) {
    int x, y, want = gGfxScreenWant;
    if (sPicture == NULL) {
        return;
    }
    for (y = 0; y < GFX_SCREEN_H; y++) {
        sPicture[y * GFX_SCREEN_TEX_W + GFX_SCREEN_W] = sPicture[y * GFX_SCREEN_TEX_W + GFX_SCREEN_W - 1];
    }
    for (x = 0; x <= GFX_SCREEN_W; x++) {
        sPicture[GFX_SCREEN_H * GFX_SCREEN_TEX_W + x] = sPicture[(GFX_SCREEN_H - 1) * GFX_SCREEN_TEX_W + x];
    }
    if (want & 1) {
        gfxb_texture_upload(&gGfxScreenTex);
    }
    if (want & 2) {
        make_glow();
        gfxb_texture_upload(&gGfxGlowTex);
    }
    if (gGfxScreenReady < 1000) {
        gGfxScreenReady++;
    }
}
