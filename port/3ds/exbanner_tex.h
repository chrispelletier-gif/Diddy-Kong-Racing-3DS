#ifndef PORT_3DS_EXBANNER_TEX_H
#define PORT_3DS_EXBANNER_TEX_H
/*
 * The extended banner's texture (exbanner_3ds.c), kept free of libctru so the PC can check it
 * (port/tools/banner3d/check_exbanner_tex.py builds it with gcc and compares it with pycgfx's own encoder).
 *
 * The HOME menu's extended banner (/ExBanner/COMMON.bin in the title's extdata, 3dbrew "Extended Banner") is a 0x224
 * byte header and one texture, swapped into the title's own banner by the texture's name. The texture is stored as
 * the GPU reads it: rows bottom-up, in 8 x 8 tiles left to right, the pixels inside a tile in Z order.
 */
#include <stdint.h>
#include <string.h>

#define EXBANNER_W 256
#define EXBANNER_H 128
#define EXBANNER_FORMAT_RGBA4 4
#define EXBANNER_HEADER 0x224
#define EXBANNER_TEX_BYTES (EXBANNER_W * EXBANNER_H * 2)
#define EXBANNER_FILE_BYTES (EXBANNER_HEADER + EXBANNER_TEX_BYTES)
/* The texture's name in port/3ds/cia/banner.cgfx (port/tools/banner3d/make_banner_gltf.py --slot) */
#define EXBANNER_TEX_NAME "DKRRacers"

/* RGBA 8 bit -> RGBA4 as the GPU reads it (R in the top nibble). */
static inline uint16_t exbanner_rgba4(const uint8_t *p) {
    return (uint16_t) (((p[0] >> 4) << 12) | ((p[1] >> 4) << 8) | ((p[2] >> 4) << 4) | (p[3] >> 4));
}

/* A picture (RGBA 8 bit, top row first, EXBANNER_W x EXBANNER_H) as the GPU's tiled RGBA4, little-endian. */
static inline void exbanner_tile(const uint8_t *rgba, uint8_t *out) {
    int x, y;
    for (y = 0; y < EXBANNER_H; y++) {
        for (x = 0; x < EXBANNER_W; x++) {
            int fy = EXBANNER_H - 1 - y; /* bottom row first */
            int tile = (fy >> 3) * (EXBANNER_W >> 3) + (x >> 3);
            int ix = x & 7, iy = fy & 7;
            int z = (ix & 1) | ((iy & 1) << 1) | ((ix & 2) << 1) | ((iy & 2) << 2) | ((ix & 4) << 2) | ((iy & 4) << 3);
            uint16_t v = exbanner_rgba4(rgba + ((size_t) y * EXBANNER_W + x) * 4);
            out[(tile * 64 + z) * 2] = (uint8_t) v;
            out[(tile * 64 + z) * 2 + 1] = (uint8_t) (v >> 8);
        }
    }
}

/* The 0x224 byte header: size, format, the never-expiring date (only SpotPass banners expire), the name, no comment. */
static inline void exbanner_header(uint8_t *h) {
    memset(h, 0, EXBANNER_HEADER);
    h[0x000] = EXBANNER_W & 0xFF, h[0x001] = EXBANNER_W >> 8;
    h[0x002] = EXBANNER_H & 0xFF, h[0x003] = EXBANNER_H >> 8;
    h[0x004] = EXBANNER_FORMAT_RGBA4;
    h[0x006] = 0x33, h[0x007] = 0x08; /* 2099 */
    h[0x00A] = 12;
    h[0x00C] = 31;
    memcpy(h + 0x00E, EXBANNER_TEX_NAME, sizeof(EXBANNER_TEX_NAME) - 1);
}

/*
 * The probe's test picture, readable round the logo that covers its middle: the top half magenta, the bottom half
 * cyan, a white band down the left edge. A photo of the HOME menu shows the swap and which way up and round it landed.
 */
static inline void exbanner_test_picture(uint8_t *rgba) {
    int x, y;
    for (y = 0; y < EXBANNER_H; y++) {
        for (x = 0; x < EXBANNER_W; x++) {
            uint8_t *p = rgba + ((size_t) y * EXBANNER_W + x) * 4;
            int white = x < 24, top = y < EXBANNER_H / 2;
            p[0] = white || top ? 255 : 0;
            p[1] = white || !top ? 255 : 0;
            p[2] = 255;
            p[3] = 255;
        }
    }
}

#endif
