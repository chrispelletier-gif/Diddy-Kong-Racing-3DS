#ifndef PORT_GFX_GX_PIXELS_H
#define PORT_GFX_GX_PIXELS_H
/*
 * Graphics upgrades, round two (plat/gx_settings.h): the picture maths of the texture upgrades. Pixels are RGBA8888
 * with R in the lowest byte, as in GfxTexture. Everything is integer arithmetic, so a PC and a 3DS make the same
 * pixels, and nothing here knows about the renderers. Header only, so port/tools/gx_pixels_test.c can test it alone.
 *
 *  - gx_px_cubic: 2x or 4x larger with a Catmull-Rom filter, colours weighted by alpha, honouring the wrap modes (a
 *    repeating texture still tiles without a seam).
 *  - gx_px_edge2x: gx_px_cubic 2x, then the corners of each source texel that sit on a clean diagonal edge pulled
 *    towards the edge's colour (the Scale2x rule with "the same" meaning close in colour), so diagonals come out as
 *    lines instead of steps while gradients stay smooth.
 *  - gx_px_blur: a box blur run twice (close to a gaussian).
 *  - gx_px_fit: makes every pixel one that a GPU texture format holds exactly.
 */
#include <string.h>

#include "gfx_backend.h"

static inline int gx_px_wrap(int i, int n, int mode) {
    if (mode == GFX_WRAP_CLAMP) {
        return i < 0 ? 0 : i >= n ? n - 1 : i;
    }
    if (mode == GFX_WRAP_MIRROR) {
        int p = n * 2;
        i %= p;
        if (i < 0) {
            i += p;
        }
        return i < n ? i : p - 1 - i;
    }
    i %= n;
    return i < 0 ? i + n : i;
}

/* Catmull-Rom weights times 256 for the output phases of a 2x (2 rows) and a 4x (4 rows) upscale; each row sums to
 * 256. Output pixel x of source pixel s (x = s k + p) sits at s + (p + 0.5) / k - 0.5, between taps s-2..s+1 (first
 * half of the phases) or s-1..s+2 (second half). */
#ifndef GX_PIXELS_BREAK_WEIGHT
#define GX_PIXELS_BREAK_WEIGHT 0 /* port/tools/gx_pixels_test.c's K6 break: a weight table that doesn't add up */
#endif
static const short sGxCubic2[2][4] = { { -6, 58 + GX_PIXELS_BREAK_WEIGHT, 222, -18 }, { -18, 222, 58, -6 } };
static const short sGxCubic4[4][4] = {
    { -11, 100, 186, -19 }, { -2, 23, 247, -12 }, { -12, 247, 23, -2 }, { -19, 186, 100, -11 }
};

/*
 * src (w x h) made k times larger (k 2 or 4) into dst ((w k) x (h k)). tmp must hold w k x h x 4 shorts. Two passes:
 * across into tmp (alpha-weighted colour and alpha, 4 fraction bits), then down.
 */
static inline void gx_px_cubic(const unsigned int *src, unsigned int w, unsigned int h, int k, int wrapS, int wrapT,
                               unsigned int *dst, short *tmp) {
    unsigned int W = w * (unsigned) k, H = h * (unsigned) k, x, y;
    const short (*wt)[4] = k == 2 ? sGxCubic2 : sGxCubic4;
    int i, c;
    for (y = 0; y < h; y++) {
        const unsigned int *row = &src[y * w];
        short *out = &tmp[y * W * 4];
        for (x = 0; x < W; x++) {
            int p = (int) (x % (unsigned) k), s = (int) (x / (unsigned) k) - (p < k / 2 ? 2 : 1);
            int sum[4] = { 0, 0, 0, 0 };
            for (i = 0; i < 4; i++) {
                unsigned int px = row[gx_px_wrap(s + i, (int) w, wrapS)];
                int a = (int) (px >> 24), wgt = wt[p][i];
                sum[0] += wgt * (int) (((px & 0xFF) * (unsigned) a + 127) / 255);
                sum[1] += wgt * (int) ((((px >> 8) & 0xFF) * (unsigned) a + 127) / 255);
                sum[2] += wgt * (int) ((((px >> 16) & 0xFF) * (unsigned) a + 127) / 255);
                sum[3] += wgt * a;
            }
            for (c = 0; c < 4; c++) {
                out[x * 4 + c] = (short) (sum[c] >> 4); // 255 * 256 * 1.15 / 16 fits a short
            }
        }
    }
    for (y = 0; y < H; y++) {
        int p = (int) (y % (unsigned) k), s = (int) (y / (unsigned) k) - (p < k / 2 ? 2 : 1);
        const short *rows[4];
        for (i = 0; i < 4; i++) {
            rows[i] = &tmp[(unsigned) gx_px_wrap(s + i, (int) h, wrapT) * W * 4];
        }
        for (x = 0; x < W; x++) {
            int v[4];
            for (c = 0; c < 4; c++) {
                int sum = wt[p][0] * rows[0][x * 4 + c] + wt[p][1] * rows[1][x * 4 + c] +
                          wt[p][2] * rows[2][x * 4 + c] + wt[p][3] * rows[3][x * 4 + c];
                sum = (sum + (1 << 11)) >> 12;
                v[c] = sum < 0 ? 0 : sum > 255 ? 255 : sum;
            }
            if (v[3] == 0) {
                // Nothing to weigh the colour by: the nearest source texel's, so a filter that reads this pixel next
                // to a solid one blends towards the texture's own hidden colour, as it did at the original size.
                dst[y * W + x] = src[(y / (unsigned) k) * w + x / (unsigned) k] & 0x00FFFFFFu;
            } else if (v[3] == 255) {
                dst[y * W + x] = (unsigned) v[0] | ((unsigned) v[1] << 8) | ((unsigned) v[2] << 16) | 0xFF000000u;
            } else {
                unsigned int out = (unsigned) v[3] << 24;
                for (c = 0; c < 3; c++) {
                    int u = (v[c] * 255 + v[3] / 2) / v[3];
                    out |= (unsigned) (u > 255 ? 255 : u) << (8 * c);
                }
                dst[y * W + x] = out;
            }
        }
    }
}

/* Colour difference for the edge test: luma and chroma, plus alpha. */
static inline int gx_px_diff(unsigned int p, unsigned int q) {
    int r = (int) (p & 0xFF) - (int) (q & 0xFF), g = (int) ((p >> 8) & 0xFF) - (int) ((q >> 8) & 0xFF);
    int b = (int) ((p >> 16) & 0xFF) - (int) ((q >> 16) & 0xFF), a = (int) (p >> 24) - (int) (q >> 24);
    int y = (r * 77 + g * 150 + b * 29) / 256;
    int u = b - y, v = r - y;
    return (y < 0 ? -y : y) * 2 + (u < 0 ? -u : u) / 2 + (v < 0 ? -v : v) / 2 + (a < 0 ? -a : a);
}

static inline unsigned int gx_px_avg(unsigned int p, unsigned int q) {
    return ((p >> 1) & 0x7F7F7F7Fu) + ((q >> 1) & 0x7F7F7F7Fu) + (p & q & 0x01010101u);
}

static inline unsigned int gx_px_mix(unsigned int p, unsigned int q, int t /* of 256, towards q */) {
    unsigned int out = 0, s;
    for (s = 0; s < 32; s += 8) {
        int a = (int) ((p >> s) & 0xFF), b = (int) ((q >> s) & 0xFF);
        out |= (unsigned) (a + ((b - a) * t) / 256) << s;
    }
    return out;
}

/* One edge-directed 2x step (see the top of the file). tmp as for gx_px_cubic with k 2. */
static inline void gx_px_edge2x(const unsigned int *src, unsigned int w, unsigned int h, int wrapS, int wrapT,
                                unsigned int *dst, short *tmp) {
    enum { SAME = 40, EDGE_MIX = 160 };
    unsigned int W = w * 2, x, y;
    gx_px_cubic(src, w, h, 2, wrapS, wrapT, dst, tmp);
    for (y = 0; y < h; y++) {
        int yu = gx_px_wrap((int) y - 1, (int) h, wrapT), yd = gx_px_wrap((int) y + 1, (int) h, wrapT);
        for (x = 0; x < w; x++) {
            int xl = gx_px_wrap((int) x - 1, (int) w, wrapS), xr = gx_px_wrap((int) x + 1, (int) w, wrapS);
            unsigned int B = src[(unsigned) yu * w + x], D = src[y * w + (unsigned) xl], F = src[y * w + (unsigned) xr],
                         Hh = src[(unsigned) yd * w + x];
            unsigned int *o = &dst[(y * 2) * W + x * 2];
            int db = gx_px_diff(D, B) < SAME, bf = gx_px_diff(B, F) < SAME, dh = gx_px_diff(D, Hh) < SAME,
                hf = gx_px_diff(Hh, F) < SAME;
            if (db && !bf && !dh) {
                o[0] = gx_px_mix(o[0], gx_px_avg(D, B), EDGE_MIX);
            }
            if (bf && !db && !hf) {
                o[1] = gx_px_mix(o[1], gx_px_avg(B, F), EDGE_MIX);
            }
            if (dh && !db && !hf) {
                o[W] = gx_px_mix(o[W], gx_px_avg(D, Hh), EDGE_MIX);
            }
            if (hf && !dh && !bf) {
                o[W + 1] = gx_px_mix(o[W + 1], gx_px_avg(Hh, F), EDGE_MIX);
            }
        }
    }
}

/* A blur of radius r, in place: a box filter across and down, twice. tmp holds w x h pixels. */
static inline void gx_px_blur(unsigned int *img, unsigned int w, unsigned int h, int r, int wrapS, int wrapT,
                              unsigned int *tmp) {
    int pass, axis;
    for (pass = 0; pass < 2; pass++) {
        for (axis = 0; axis < 2; axis++) {
            unsigned int n = axis == 0 ? w : h, lines = axis == 0 ? h : w, l, i, s;
            int mode = axis == 0 ? wrapS : wrapT, d;
            for (l = 0; l < lines; l++) {
                for (i = 0; i < n; i++) {
                    unsigned int sum[4] = { 0, 0, 0, 0 }, out = 0;
                    for (d = -r; d <= r; d++) {
                        unsigned int j = (unsigned) gx_px_wrap((int) i + d, (int) n, mode);
                        unsigned int c = axis == 0 ? img[l * w + j] : img[j * w + l];
                        for (s = 0; s < 4; s++) {
                            sum[s] += (c >> (8 * s)) & 0xFF;
                        }
                    }
                    for (s = 0; s < 4; s++) {
                        out |= ((sum[s] + (unsigned) r) / (unsigned) (2 * r + 1)) << (8 * s);
                    }
                    if (axis == 0) {
                        tmp[l * w + i] = out;
                    } else {
                        tmp[i * w + l] = out;
                    }
                }
            }
            memcpy(img, tmp, w * h * 4);
        }
    }
}

/* A blur spreads a shadow's alpha out, so its middle comes out lighter than the game's (owner, 2026-11-07): the alpha
 * is scaled back up until the darkest part is 15% darker than the original's darkest. */
static inline void gx_px_soft_darken(const unsigned int *src, unsigned int srcCount, unsigned int *img,
                                     unsigned int n) {
    unsigned int i, before = 0, after = 0, scale;
    for (i = 0; i < srcCount; i++) {
        unsigned int a = src[i] >> 24;
        before = a > before ? a : before;
    }
    for (i = 0; i < n; i++) {
        unsigned int a = img[i] >> 24;
        after = a > after ? a : after;
    }
    if (after == 0 || before == 0) {
        return;
    }
    scale = before * 256 * 115 / 100 / after; // 8.8 fixed point
    for (i = 0; i < n; i++) {
        unsigned int a = ((img[i] >> 24) * scale) >> 8;
        img[i] = (img[i] & 0x00FFFFFFu) | ((a > 255 ? 255 : a) << 24);
    }
}

/* Every pixel made one the format holds exactly (5551: five bits a colour and alpha cut at half; LA: grey). */
static inline void gx_px_fit(unsigned int *img, unsigned int n, int format) {
    unsigned int i;
    if (format == GFX_TEXFMT_RGBA8) {
        return;
    }
    for (i = 0; i < n; i++) {
        img[i] = gfx_texel_decode(gfx_texel_encode(img[i], format), format);
    }
}

#endif
