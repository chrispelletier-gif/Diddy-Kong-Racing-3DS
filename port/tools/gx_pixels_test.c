/*
 * Graphics upgrades (port/src/gfx/gx_pixels.h): the picture maths that makes the larger copies of textures, tested by
 * itself on the PC:
 *   gcc -Wall -Werror -std=gnu99 -Iport/src -Iport/src/gfx -o /tmp/gx_pixels_test port/tools/gx_pixels_test.c && /tmp/gx_pixels_test
 * A flat picture must stay flat through every filter at every scale and wrap mode (a weight table that doesn't add up
 * to 1, or a blur that reads past an edge, changes it); a see-through texel's colour must not bleed into its solid
 * neighbours (cut-out edges would get dark rims); each copy fits the format it says it does.
 * Rule K6: built with -DGX_PIXELS_TEST_BREAK the test changes one cubic weight before running and must fail.
 */
#include <stdio.h>
#include <stdlib.h>

#ifdef GX_PIXELS_TEST_BREAK
#define GX_PIXELS_BREAK_WEIGHT 8
#endif
#include "gx_pixels.h"

static int sFailures;

static void expect(int ok, const char *what, int a, int b) {
    if (!ok) {
        sFailures++;
        printf("FAILED: %s (%d, %d)\n", what, a, b);
    }
}

int main(void) {
    enum { W = 12, H = 10 };
    static unsigned int src[W * H], out[W * 4 * H * 4], mid[W * 2 * H * 2], scratch[W * 4 * H * 4];
    static short tmp[W * 4 * H * 4 * 2];
    static const unsigned int sFlat[3] = { 0xFF336699u, 0x80FFFFFFu, 0xFF000000u };
    int c, k, wrap, i;
    for (c = 0; c < 3; c++) {
        for (i = 0; i < W * H; i++) {
            src[i] = sFlat[c];
        }
        for (wrap = 0; wrap < 3; wrap++) {
            for (k = 2; k <= 4; k += 2) {
                int bad = 0;
                gx_px_cubic(src, W, H, k, wrap, wrap, out, tmp);
                for (i = 0; i < W * k * H * k; i++) {
                    bad += out[i] != sFlat[c];
                }
                expect(bad == 0, "a flat picture through the cubic filter", bad, k);
                gx_px_blur(out, W * k, H * k, k, wrap, wrap, scratch);
                bad = 0;
                for (i = 0; i < W * k * H * k; i++) {
                    bad += out[i] != sFlat[c];
                }
                expect(bad == 0, "a flat picture through the blur", bad, k);
            }
            {
                int bad = 0;
                gx_px_edge2x(src, W, H, wrap, wrap, mid, tmp);
                for (i = 0; i < W * 2 * H * 2; i++) {
                    bad += mid[i] != sFlat[c];
                }
                expect(bad == 0, "a flat picture through the edge filter", bad, wrap);
            }
        }
    }
    // A solid white square on see-through black: no solid texel of the copy may be darker than white.
    for (i = 0; i < W * H; i++) {
        int x = i % W, y = i / W;
        src[i] = (x >= 3 && x < 9 && y >= 3 && y < 7) ? 0xFFFFFFFFu : 0x00000000u;
    }
    for (k = 2; k <= 4; k += 2) {
        int dark = 0;
        gx_px_cubic(src, W, H, k, GFX_WRAP_CLAMP, GFX_WRAP_CLAMP, out, tmp);
        for (i = 0; i < W * k * H * k; i++) {
            if ((out[i] >> 24) >= 0x40 && ((out[i] & 0xFF) < 0xF0 || ((out[i] >> 8) & 0xFF) < 0xF0)) {
                dark++;
            }
        }
        expect(dark == 0, "see-through black bled into a cut-out's edge (cubic)", dark, k);
    }
    {
        int dark = 0;
        gx_px_edge2x(src, W, H, GFX_WRAP_CLAMP, GFX_WRAP_CLAMP, mid, tmp);
        for (i = 0; i < W * 2 * H * 2; i++) {
            if ((mid[i] >> 24) >= 0x40 && (mid[i] & 0xFF) < 0xF0) {
                dark++;
            }
        }
        expect(dark == 0, "see-through black bled into a cut-out's edge (edge filter)", dark, 2);
    }
    // gx_px_fit: every texel survives its format's encode and decode unchanged afterwards.
    {
        static const int sFormats[4] = { GFX_TEXFMT_RGBA8, GFX_TEXFMT_RGBA5551, GFX_TEXFMT_LA8, GFX_TEXFMT_LA4 };
        int f;
        for (f = 0; f < 4; f++) {
            int bad = 0;
            for (i = 0; i < W * H; i++) {
                src[i] = (unsigned int) (i * 2654435761u);
            }
            gx_px_fit(src, W * H, sFormats[f]);
            for (i = 0; i < W * H; i++) {
                unsigned int once = src[i];
                gx_px_fit(&once, 1, sFormats[f]);
                bad += once != src[i];
            }
            expect(bad == 0, "a fitted texel changes when fitted again", bad, f);
        }
    }
    printf("gx_pixels_test: %d failure%s\n", sFailures, sFailures == 1 ? "" : "s");
    return sFailures != 0;
}
