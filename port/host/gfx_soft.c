/*
 * Software rendering backend for the host build. It evaluates the RDP colour combiner exactly, which makes it a
 * reference to compare the 3DS GPU backend against, and it can dump frames to PNG files for testing.
 */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gfx/gfx_backend.h"
#include "gfx/gfx_waves.h"
#include "gfx/gx_water2.h"
#include "plat/plat.h"
#include "plat/profile.h"
#ifdef PORT_OBJ_VIEW_COUNT
extern unsigned long long gPortOvcPixels; // port_drawtag.h (DKR_OBJ_VIEW_COUNT)
#endif

#define STB_IMAGE_WRITE_IMPLEMENTATION
#define STBI_WRITE_NO_STDIO_FILES_UNUSED
#include "../../tools/stb/stb_image_write.h"

#define H GFX_SCREEN_HEIGHT
/* The frame's width: 320, or 400 for a preview of the 3DS's widescreen (DKR_WIDESCREEN=1, roadmap item G3; the game's
 * camera is widened by plat_aspect_scale, flat draws are kept 4:3 as gfx_flat_x says). */
#define MAX_W 400
#define NARROW (320.0f / 400.0f)
static int W = GFX_SCREEN_WIDTH;
static int sWide;

/*
 * The whole-screen buffers, 3.9 MB. On the PC they are a static block as before. Built into the 3DS as the reference
 * renderer (3ds/gfx_ref.c defines GFX_SOFT_HEAP_BUFFERS), only a snapshot or DKR_DIFF_EVERY draws with it, so there
 * they come from the heap when it starts (gfxb_init) instead of sitting in the executable: as static arrays they took
 * about 2.5 MB of the Old 3DS's heap all the time, which 41de820 ran out of (textures drawn white). gfxb_soft_ready
 * says whether they could be had.
 */
typedef struct SoftBuffers {
    uint8_t color[MAX_W * H * 4];
    float depth[MAX_W * H];
    float depthF[MAX_W * H];             // With DKR_DEPTH_BITS: the float depth buffer kept alongside, for comparing
    uint32_t winQ[MAX_W * H], winF[MAX_W * H]; // The opaque triangle each depth test left showing
    uint8_t tag[MAX_W * H];              // Clipping sweep: 0 not drawn by 3D this frame, 1 drawn, 2 close level geometry, 3 close object
    float backW[MAX_W * H], visW[MAX_W * H]; // Clipping sweep's inside detection (below)
    uint8_t fragLast[MAX_W * H];         // frag_stats.inc: the kind that last wrote each pixel this frame, +1 (0: the clear)
    uint8_t fragSky[MAX_W * H];          // frag_stats.inc: sky fragments rasterized at each pixel this frame
} SoftBuffers;
#ifdef GFX_SOFT_HEAP_BUFFERS
static SoftBuffers *sSoft;
#else
static SoftBuffers sSoftStatic;
static SoftBuffers *const sSoft = &sSoftStatic;
#endif
#define sColor (sSoft->color)
#define sDepth (sSoft->depth)
#define sDepthF (sSoft->depthF)
#define sWinQ (sSoft->winQ)
#define sWinF (sSoft->winF)
#define sTag (sSoft->tag)
#define sBackW (sSoft->backW)
#define sVisW (sSoft->visW)
#define sFragLast (sSoft->fragLast)
#define sFragSky (sSoft->fragSky)

int gfxb_soft_ready(void) {
    return sSoft != NULL;
}
static uint32_t sTriId;
static volatile int sFramesRendered;
static int sMipmaps = -1, sColour = -1; // DKR_MIPMAP, DKR_COLOUR: see read_upgrade_settings
static float sSignBias = -1.0f, sAaBias;  // DKR_MIP_SIGN_BIAS, DKR_MIP_AA: see read_upgrade_settings
static int sDumpEvery = -1;
static const char *sDumpDir;

/*
 * Clipping sweep (DKR_CLIP_SWEEP=file.csv, port/tools/clip_sweep.py): for hunting the camera clipping and sky dropouts
 * seen in hardware test runs. Each frame adds a line to the file, as shares of the screen: what no 3D draw reached this
 * frame (where the sky should be: "holes"), what the level's geometry covers closer than NEAR_DISTANCE to the camera
 * (the camera against a wall or scenery: "nearcut"), what objects cover that close ("nearobj"), where the camera is
 * behind one of the level's surfaces that close, so culling hides it and the view goes through ("inside"), the largest
 * triangle the near plane cut ("maxcut"), and where the 3DS depth test would leave another triangle showing than float
 * depth ("depthdiff", with DKR_DEPTH_BITS=24 or 16: depth then works as on the 3DS GPU, 1 - z pinned at the far plane
 * plus the decal offset in fixed point, and the picture follows it). Frames over the thresholds are written to the dump
 * directory (sweep_NNNNN.png), with DKR_CLIP_SWEEP_MASK=1 also a copy marking those pixels.
 */
static FILE *sSweep;
// sTag (SoftBuffers): 0 not drawn by 3D this frame, 1 drawn, 2 close level geometry, 3 close object
extern int gGfxSweepLevel;      // gfx_rdp.c: the triangles use the level model's vertices
static int sTagNear;            // The triangle being drawn was cut by the near plane
static float sTagMaxArea;
// Inside detection: the nearest distance at each pixel of a level triangle that culling dropped because it faces away
// (the camera is behind that surface: inside a wall, a rock or the ground), and of what was drawn there.
// (sBackW and sVisW: SoftBuffers)
// How close (in the game's units, along the view) a surface has to be to count: the camera trails the kart by 120 to
// 190, so only something between them (a wall, scenery, another kart) is this close.
#define NEAR_DISTANCE 30.0f
static int sDepthBits;
static float sDepthScale;
#include "frag_stats.inc"

int host_frames_rendered(void) {
    return sFramesRendered;
}

static void read_upgrade_settings(void);
static void build_mips(GfxTexture *tex);
static void ip_frame_start(void);
static void ip_frame_end(void);
static void ip_keep_draw(const GfxDrawState *state, const GfxVertex *verts, int numTriangles);
static void ip_keep_clear(int kind, const int16_t rect[4], uint8_t r, uint8_t g, uint8_t b, uint8_t a);
static int sIpMode, sIpReplaying;

void gfxb_init(void) {
    const char *env = getenv("DKR_DUMP_EVERY");
#ifdef GFX_SOFT_HEAP_BUFFERS
    if (sSoft == NULL && (sSoft = calloc(1, sizeof(SoftBuffers))) == NULL) {
        return; // No room: the reference renderer stays off (gfxb_soft_ready)
    }
#endif
    if (getenv("DKR_CLIP_SWEEP") != NULL) {
        extern int gGfxSweep;
        gGfxSweep = 1;
        sSweep = fopen(getenv("DKR_CLIP_SWEEP"), "w");
        if (sSweep != NULL) {
            int i;
            for (i = 0; i < MAX_W * H; i++) {
                sBackW[i] = sVisW[i] = 1e30f;
            }
            fprintf(sSweep, "frame,level,holes,nearcut,maxcut,camx,camy,camz,camseg,depthdiff,nearobj,inside\n");
        }
    }
    if (getenv("DKR_DEPTH_BITS") != NULL) {
        sDepthBits = atoi(getenv("DKR_DEPTH_BITS"));
        sDepthScale = (float) ((1 << sDepthBits) - 1);
    }
    read_upgrade_settings();
    sWide = getenv("DKR_WIDESCREEN") != NULL && atoi(getenv("DKR_WIDESCREEN")) != 0;
    W = sWide ? MAX_W : GFX_SCREEN_WIDTH;
    sDumpEvery = env ? atoi(env) : 0;
    sDumpDir = getenv("DKR_DUMP_DIR");
    if (sDumpDir == NULL) {
        sDumpDir = ".";
    }
}

void gfxb_start_frame(void) {
    ip_frame_start(); // DKR_INTERP60
}

unsigned int gfxb_texture_room_kb(void) { // Graphics upgrades: a PC has room (DKR_GX_ROOM_KB pretends otherwise)
    return (unsigned int) plat_switch("DKR_GX_ROOM_KB", 1 << 20);
}

/* The level and the active camera, for the sweep's lines (port_autorun.c). */
extern void port_sweep_camera(int *level, float pos[3], int *segment);

static void sweep_frame(void) {
    int i, holes = 0, cut = 0, cutObjects = 0, level, depthDiff = 0, inside = 0;
    float pos[3], holeShare, cutShare;
    int segment;
    // The bottom row is outside the game's 3D scissor.
    for (i = 0; i < W * (H - 1); i++) {
        holes += sTag[i] == 0;
        cut += sTag[i] == 2;
        cutObjects += sTag[i] == 3;
        if (sBackW[i] < NEAR_DISTANCE && sBackW[i] < sVisW[i]) {
            inside++;
            sTag[i] = 4;
        }
        depthDiff += sWinQ[i] != sWinF[i];
    }
    port_sweep_camera(&level, pos, &segment);
    holeShare = (float) holes / (W * H);
    cutShare = (float) cut / (W * H);
    fprintf(sSweep, "%d,%d,%.4f,%.4f,%.4f,%.1f,%.1f,%.1f,%d,%.4f,%.4f,%.4f\n", sFramesRendered, level, holeShare,
            cutShare, sTagMaxArea / (W * H), pos[0], pos[1], pos[2], segment, (float) depthDiff / (W * H),
            (float) cutObjects / (W * H), (float) inside / (W * H));
    if (holeShare < 0.5f &&
        (holeShare > 0.001f || cutShare > 0.02f || inside > W * H / 100 || cutObjects > W * H / 50 || depthDiff > W * H / 200)) {
        char path[512];
        snprintf(path, sizeof(path), "%s/sweep_%05d.png", sDumpDir, sFramesRendered);
        stbi_write_png(path, W, H, 4, sColor, W * 4);
        if (getenv("DKR_CLIP_SWEEP_MASK") != NULL) {
            // The frame with holes in magenta, close level geometry red, close objects yellow, the camera behind a surface
            // green, depth differences cyan.
            static uint8_t mask[MAX_W * H * 4];
            for (i = 0; i < W * H; i++) {
                static const uint8_t tint[5][3] = { { 255, 0, 255 }, { 0, 0, 0 }, { 255, 0, 0 }, { 255, 255, 0 },
                                                     { 0, 255, 0 } };
                int k;
                for (k = 0; k < 3; k++) {
                    mask[i * 4 + k] = sTag[i] == 1 ? sColor[i * 4 + k] / 2 : (sColor[i * 4 + k] + tint[sTag[i]][k]) / 2;
                    if (sWinQ[i] != sWinF[i]) {
                        mask[i * 4 + k] = k == 0 ? 0 : 255; // Cyan: the 3DS depth test left another triangle showing
                    }
                }
                mask[i * 4 + 3] = 255;
            }
            snprintf(path, sizeof(path), "%s/sweep_%05d_mask.png", sDumpDir, sFramesRendered);
            stbi_write_png(path, W, H, 4, mask, W * 4);
        }
    }
    memset(sTag, 0, sizeof(sTag));
    memset(sWinQ, 0, sizeof(sWinQ));
    memset(sWinF, 0, sizeof(sWinF));
    for (i = 0; i < W * H; i++) {
        sBackW[i] = sVisW[i] = 1e30f;
    }
    sTagMaxArea = 0.0f;
}

/* Graphics upgrades: this frame's picture, at GFX_SCREEN_W x GFX_SCREEN_H, for the next frame's effects. */
static void screen_sample(void) {
    unsigned int *out = gfx_screen_begin();
    int x, y, i, j, k;
    if (out == NULL) {
        return;
    }
    for (y = 0; y < GFX_SCREEN_H; y++) {
        for (x = 0; x < GFX_SCREEN_W; x++) {
            int sx = x * W / GFX_SCREEN_W, sy = y * H / GFX_SCREEN_H;
            unsigned int sum[3] = { 0, 0, 0 };
            for (j = 0; j < 2; j++) {
                for (i = 0; i < 2; i++) {
                    const uint8_t *p = &sColor[((sy + j < H ? sy + j : H - 1) * W + (sx + i < W ? sx + i : W - 1)) * 4];
                    for (k = 0; k < 3; k++) {
                        sum[k] += p[k];
                    }
                }
            }
            out[y * GFX_SCREEN_TEX_W + x] = (sum[0] / 4) | ((sum[1] / 4) << 8) | ((sum[2] / 4) << 16) | 0xFF000000u;
        }
    }
    gfx_screen_end();
}

void gfxb_end_frame(void) {
    sFramesRendered++;
    ip_frame_end(); // DKR_INTERP60: the in-between picture
    frag_frame_end();
    screen_sample();
    if (sSweep != NULL) {
        sweep_frame();
    }
    if (sDumpEvery > 0 && sFramesRendered % sDumpEvery == 0) {
        char path[512];
        snprintf(path, sizeof(path), "%s/frame_%05d.png", sDumpDir, sFramesRendered);
        stbi_write_png(path, W, H, 4, sColor, W * 4);
    }
}

/* Writes the current frame (320x240, or 400x240 in widescreen) to a PNG file. */
void gfxb_soft_save_png(const char *path) {
    stbi_write_png(path, W, H, 4, sColor, W * 4);
}

/* A rectangle's x in N64 screen pixels, on this frame: a flat draw's (fills and scissors of flat draws) or a 3D one's. */
static int frame_x(int x, int flat) {
    if (!sWide) {
        return x;
    }
    return (int) floorf((flat ? gfx_flat_px(x, NARROW, W) : x * ((float) W / GFX_SCREEN_WIDTH)) + 0.5f);
}

static void clip_rect(const int16_t in[4], int *x0, int *y0, int *x1, int *y1) {
    *x0 = frame_x(in[0], 1);
    *x1 = frame_x(in[2], 1);
    *x0 = *x0 < 0 ? 0 : *x0;
    *y0 = in[1] < 0 ? 0 : in[1];
    *x1 = *x1 > W ? W : *x1;
    *y1 = in[3] > H ? H : in[3];
}

void gfxb_clear_color(const int16_t rect[4], uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    int x, y, x0, y0, x1, y1;
    if (sIpMode > 0 && !sIpReplaying) {
        ip_keep_clear(1, rect, r, g, b, a);
    }
    clip_rect(rect, &x0, &y0, &x1, &y1);
    if (frag_on()) {
        sFragClear += (unsigned long long) (x1 - x0) * (y1 - y0);
    }
    for (y = y0; y < y1; y++) {
        for (x = x0; x < x1; x++) {
            uint8_t *p = &sColor[(y * W + x) * 4];
            p[0] = r;
            p[1] = g;
            p[2] = b;
            p[3] = a;
        }
    }
}

void gfxb_clear_depth(const int16_t rect[4]) {
    int x, y, x0, y0, x1, y1;
    if (sIpMode > 0 && !sIpReplaying) {
        ip_keep_clear(2, rect, 0, 0, 0, 0);
    }
    clip_rect(rect, &x0, &y0, &x1, &y1);
    for (y = y0; y < y1; y++) {
        for (x = x0; x < x1; x++) {
            sDepth[y * W + x] = 1.0f;
            sDepthF[y * W + x] = 1.0f;
        }
    }
}

#ifndef __arm__
/* DKR_KIT_PAGE_GIVE_CHECK: there is no GPU copy here, so a kart page's texels are compared with a sum of what its
 * upload was given. */
#define PAGE_SUMS 32
static struct {
    const GfxTexture *tex;
    unsigned int sum;
} sPageSums[PAGE_SUMS];

static unsigned int page_sum(const GfxTexture *tex) {
    unsigned int i, sum = 2166136261u;
    for (i = 0; i < tex->width * tex->height; i++) {
        sum = (sum ^ tex->pixels[i]) * 16777619u;
    }
    return sum;
}

static void page_uploaded(const GfxTexture *tex) {
    static unsigned int next;
    unsigned int i;
    for (i = 0; i < PAGE_SUMS && sPageSums[i].tex != tex; i++) {
    }
    i = i < PAGE_SUMS ? i : next++ % PAGE_SUMS;
    sPageSums[i].tex = tex;
    sPageSums[i].sum = page_sum(tex);
}

int gfxb_texture_right(const GfxTexture *tex) {
    unsigned int i;
    for (i = 0; i < PAGE_SUMS; i++) {
        if (sPageSums[i].tex == tex && tex->pixels != NULL) {
            return page_sum(tex) == sPageSums[i].sum;
        }
    }
    return -1;
}
#endif

void gfxb_texture_upload(GfxTexture *tex) {
    static int count, sMismatches;
    const char *dir = getenv("DKR_DUMP_TEXTURES");
    unsigned int i, n = tex->width * tex->height;
    // The 3DS renderer stores the texture in tex->format: check that it holds every pixel exactly. (Not a texture
    // pack's picture, G8: that is stored as near as the format gets.)
    for (i = 0; i < n && tex->hdPixels == NULL; i++) {
        unsigned int c = tex->pixels[i];
        if (gfx_texel_decode(gfx_texel_encode(c, tex->format), tex->format) != c) {
            if (sMismatches++ < 20) {
                fprintf(stderr, "texture %ux%u: pixel %u (%08X) doesn't fit texture format %d\n", tex->width,
                        tex->height, i, c, tex->format);
            }
            break;
        }
    }
#ifndef __arm__
    if (tex->kartPage) {
        page_uploaded(tex);
    }
#endif
    build_mips(tex);
    if (dir != NULL && count < 2000) {
        char path[512];
        snprintf(path, sizeof(path), "%s/tex_%04d_%ux%u_f%d.png", dir, count++, tex->width, tex->height,
                 sFramesRendered);
        stbi_write_png(path, tex->width, tex->height, 4, tex->pixels, tex->width * 4);
    }
}

/*
 * Mipmaps and the colour boost of the 3DS renderer (roadmap items G1 and G2), for previewing them: DKR_MIPMAP=1 and
 * DKR_COLOUR=1 to 3. Both are off by default, so frames stay comparable with the N64 and with earlier commits. The
 * level is picked as the 3DS GPU does without anti-aliasing (with it, the GPU uses one level sharper: DKR_MIP_AA=1
 * does the same here). DKR_MIP_SIGN_BIAS sets the bias of textures clamped both ways, as on the 3DS
 * (gfx_mip_lod_bias).
 */
#define MAX_MIP_LEVELS 8

typedef struct SoftMips {
    int levels; // After the first, which is the texture's own pixels
    unsigned int w[MAX_MIP_LEVELS + 1], h[MAX_MIP_LEVELS + 1];
    unsigned int *pixels[MAX_MIP_LEVELS + 1];
} SoftMips;

static void read_upgrade_settings(void) {
    if (sMipmaps < 0) {
        const char *env = getenv("DKR_MIPMAP");
        sMipmaps = env != NULL && atoi(env) != 0;
        env = getenv("DKR_COLOUR");
        sColour = env != NULL ? atoi(env) : 0;
        sColour = sColour < 0 ? 0 : sColour > 3 ? 3 : sColour;
        env = getenv("DKR_MIP_SIGN_BIAS");
        sSignBias = env != NULL ? (float) atof(env) : -1.0f;
        env = getenv("DKR_MIP_AA");
        sAaBias = (env != NULL && atoi(env) != 0) ? -1.0f : 0.0f;
    }
}

static void free_mips(GfxTexture *tex) {
    SoftMips *m;
    int i;
    read_upgrade_settings();
    if (!sMipmaps || (m = (SoftMips *) tex->backendData) == NULL) {
        return; // backendData isn't ours (the 3DS's reference renderer shares textures with the GPU one).
    }
    for (i = 1; i <= m->levels; i++) {
        free(m->pixels[i]);
    }
    free(m);
    tex->backendData = NULL;
}

/* Like the 3DS (gfx_wants_mipmaps), halved down to 8 on the short side while the size stays even. */
static void build_mips(GfxTexture *tex) {
    SoftMips *m;
    unsigned int w, h;
    const unsigned int *image = gfx_tex_image(tex, &w, &h); // (G8: a texture pack's picture, when it has one)
    read_upgrade_settings();
    free_mips(tex);
    if (!sMipmaps || !gfx_wants_mipmaps(tex)) {
        return;
    }
    m = calloc(1, sizeof(SoftMips));
    m->w[0] = w;
    m->h[0] = h;
    m->pixels[0] = (unsigned int *) image;
    while (m->levels < MAX_MIP_LEVELS && w % 2 == 0 && h % 2 == 0 && w >= 16 && h >= 16) {
        unsigned int *next = malloc((w / 2) * (h / 2) * sizeof(unsigned int));
        gfx_mip_downsample(m->pixels[m->levels], w, h, next);
        w /= 2;
        h /= 2;
        m->levels++;
        m->pixels[m->levels] = next;
        m->w[m->levels] = w;
        m->h[m->levels] = h;
    }
    tex->backendData = m;
}

void gfxb_texture_free(GfxTexture *tex) {
    free_mips(tex);
}

void gfxb_texture_share(GfxTexture *dst, const GfxTexture *src) {
    (void) src;
    build_mips(dst);
}

/* DKR_LOAD_VRAM: no VRAM here. */
void gfxb_textures_to_vram_now(void) {
}

void gfxb_textures_to_vram_early(void) {
}

GfxLoadVram gGfxLoadVram; // P85: stays zero here (no VRAM)

/******************************** Texturing ********************************/

static inline int wrap_coord(int c, int size, int mode) {
    switch (mode) {
        case GFX_WRAP_CLAMP:
            return c < 0 ? 0 : (c >= size ? size - 1 : c);
        case GFX_WRAP_MIRROR: {
            int period = size * 2;
            c %= period;
            if (c < 0) {
                c += period;
            }
            return c < size ? c : period - 1 - c;
        }
        default:
            c %= size;
            return c < 0 ? c + size : c;
    }
}

static void sample_level(const GfxTexture *tex, const unsigned int *px, int w, int h, float u, float v,
                         float out[4]) {
    if (tex->filter == GFX_FILTER_POINT) {
        int x = wrap_coord((int) floorf(u * w), w, tex->wrapS);
        int y = wrap_coord((int) floorf(v * h), h, tex->wrapT);
        uint32_t c = px[y * w + x];
        out[0] = (c & 0xFF) / 255.0f;
        out[1] = ((c >> 8) & 0xFF) / 255.0f;
        out[2] = ((c >> 16) & 0xFF) / 255.0f;
        out[3] = (c >> 24) / 255.0f;
    } else {
        float fx = u * w - 0.5f, fy = v * h - 0.5f;
        int x0 = (int) floorf(fx), y0 = (int) floorf(fy);
        float ax = fx - x0, ay = fy - y0;
        int xs[2] = { wrap_coord(x0, w, tex->wrapS), wrap_coord(x0 + 1, w, tex->wrapS) };
        int ys[2] = { wrap_coord(y0, h, tex->wrapT), wrap_coord(y0 + 1, h, tex->wrapT) };
        int i, j, k;
        for (k = 0; k < 4; k++) {
            out[k] = 0.0f;
        }
        for (j = 0; j < 2; j++) {
            for (i = 0; i < 2; i++) {
                uint32_t c = px[ys[j] * w + xs[i]];
                float weight = (i ? ax : 1.0f - ax) * (j ? ay : 1.0f - ay);
                out[0] += (c & 0xFF) / 255.0f * weight;
                out[1] += ((c >> 8) & 0xFF) / 255.0f * weight;
                out[2] += ((c >> 16) & 0xFF) / 255.0f * weight;
                out[3] += (c >> 24) / 255.0f * weight;
            }
        }
    }
}

/* Samples tex at (u, v), where a pixel step moves the coordinates by (dudx, dvdx) and (dudy, dvdy). */
static void sample(const GfxTexture *tex, float u, float v, float dudx, float dvdx, float dudy, float dvdy,
                   float out[4]) {
    const SoftMips *m = sMipmaps > 0 ? (const SoftMips *) tex->backendData : NULL;
    float lod, x, y, rho, frac, other[4];
    int level, k;

    if (tex->pixels == NULL && tex->hdPixels == NULL) {
        out[0] = out[1] = out[2] = out[3] = 1.0f; // A kart page's texels given back (DKR_KART_PAGE_KEEP=0): white
        return;
    }
    if (m == NULL) {
        unsigned int w, h;
        const unsigned int *image = gfx_tex_image(tex, &w, &h); // (G8)
        sample_level(tex, image, w, h, u, v, out);
        return;
    }
    x = sqrtf(dudx * dudx * m->w[0] * m->w[0] + dvdx * dvdx * m->h[0] * m->h[0]);
    y = sqrtf(dudy * dudy * m->w[0] * m->w[0] + dvdy * dvdy * m->h[0] * m->h[0]);
    rho = x > y ? x : y;
    lod = (rho > 0.0f ? log2f(rho) : 0.0f) + gfx_mip_lod_bias(tex, sSignBias) + sAaBias;
    if (lod < 0.0f) {
        lod = 0.0f;
    }
    if (lod >= m->levels) {
        lod = m->levels;
    }
    level = (int) lod;
    frac = lod - level;
    sample_level(tex, m->pixels[level], m->w[level], m->h[level], u, v, out);
    if (frac > 0.0f && level < m->levels) {
        sample_level(tex, m->pixels[level + 1], m->w[level + 1], m->h[level + 1], u, v, other);
        for (k = 0; k < 4; k++) {
            out[k] += (other[k] - out[k]) * frac;
        }
    }
}

/******************************** Combiner ********************************/

typedef struct CCInputs {
    float combined[4];
    float tex0[4];
    float tex1[4];
    float shade[4];
    float prim[4];
    float env[4];
    float primLod;
} CCInputs;

static float cc_input(const CCInputs *in, int input, int channel) {
    switch (input) {
        case GFX_CC_ZERO: return 0.0f;
        case GFX_CC_ONE: return 1.0f;
        case GFX_CC_COMBINED: return in->combined[channel];
        case GFX_CC_TEXEL0: return in->tex0[channel];
        case GFX_CC_TEXEL1: return in->tex1[channel];
        case GFX_CC_PRIM: return in->prim[channel];
        case GFX_CC_SHADE: return in->shade[channel];
        case GFX_CC_ENV: return in->env[channel];
        case GFX_CC_COMBINED_ALPHA: return in->combined[3];
        case GFX_CC_TEXEL0_ALPHA: return in->tex0[3];
        case GFX_CC_TEXEL1_ALPHA: return in->tex1[3];
        case GFX_CC_PRIM_ALPHA: return in->prim[3];
        case GFX_CC_SHADE_ALPHA: return in->shade[3];
        case GFX_CC_ENV_ALPHA: return in->env[3];
        case GFX_CC_PRIM_LOD_FRACTION: return in->primLod;
        case GFX_CC_LOD_FRACTION: return 0.0f;
        case GFX_CC_NOISE: return (rand() & 0xFF) / 255.0f;
        default: return 0.0f;
    }
}

static float cc_eval(const CCInputs *in, const GfxCCEquation *eq, int channel) {
    float v = (cc_input(in, eq->a, channel) - cc_input(in, eq->b, channel)) * cc_input(in, eq->c, channel) +
              cc_input(in, eq->d, channel);
    return v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v);
}

/******************************** Rasterizer ********************************/

typedef struct ClipVert {
    float x, y, z, w;
    float u0, v0, u1, v1;
    float r, g, b, a;
} ClipVert;

static void to_clip(ClipVert *o, const GfxVertex *v, int flat) {
    o->x = (sWide && flat) ? gfx_flat_x(v->x, v->w, NARROW, flat) : v->x;
    o->y = v->y;
    o->z = v->z;
    o->w = v->w;
    o->u0 = v->u0;
    o->v0 = v->v0;
    o->u1 = v->u1;
    o->v1 = v->v1;
    o->r = v->r / 255.0f;
    o->g = v->g / 255.0f;
    o->b = v->b / 255.0f;
    o->a = v->a / 255.0f;
}

static ClipVert lerp_vert(const ClipVert *a, const ClipVert *b, float t) {
    ClipVert o;
    const float *pa = (const float *) a, *pb = (const float *) b;
    float *po = (float *) &o;
    int i;
    for (i = 0; i < (int) (sizeof(ClipVert) / sizeof(float)); i++) {
        po[i] = pa[i] + (pb[i] - pa[i]) * t;
    }
    return o;
}

/* Clips a polygon against z > -w (the near plane). Returns the new vertex count. */
static int clip_near(ClipVert *in, int count, ClipVert *out) {
    int i, n = 0;
    for (i = 0; i < count; i++) {
        const ClipVert *a = &in[i], *b = &in[(i + 1) % count];
        float da = a->z + a->w, db = b->z + b->w;
        if (da >= 0.0f) {
            out[n++] = *a;
        }
        if ((da >= 0.0f) != (db >= 0.0f)) {
            out[n++] = lerp_vert(a, b, da / (da - db));
        }
    }
    return n;
}

typedef struct ScreenVert {
    float x, y, z, zd, invW;
    float u0w, v0w, u1w, v1w;
    float rw, gw, bw, aw;
} ScreenVert;

static void project(ScreenVert *s, const ClipVert *c) {
    float invW = 1.0f / c->w;
    s->x = (c->x * invW + 1.0f) * (W / 2.0f);
    s->y = (1.0f - c->y * invW) * (H / 2.0f);
    s->z = c->z * invW * 0.5f + 0.5f;
    s->zd = s->z > 1.0f ? 0.0f : 1.0f - s->z;
    s->invW = invW;
    s->u0w = c->u0 * invW;
    s->v0w = c->v0 * invW;
    s->u1w = c->u1 * invW;
    s->v1w = c->v1 * invW;
    s->rw = c->r * invW;
    s->gw = c->g * invW;
    s->bw = c->b * invW;
    s->aw = c->a * invW;
}

/* The perspective correct texture coordinates of the given unit for barycentric weights w. */
static void tex_coords(const ScreenVert *v0, const ScreenVert *v1, const ScreenVert *v2, const float w[3], int unit,
                       float *u, float *v) {
    float persp = 1.0f / (w[0] * v0->invW + w[1] * v1->invW + w[2] * v2->invW);
    if (unit == 0) {
        *u = (w[0] * v0->u0w + w[1] * v1->u0w + w[2] * v2->u0w) * persp;
        *v = (w[0] * v0->v0w + w[1] * v1->v0w + w[2] * v2->v0w) * persp;
    } else {
        *u = (w[0] * v0->u1w + w[1] * v1->u1w + w[2] * v2->u1w) * persp;
        *v = (w[0] * v0->v1w + w[1] * v1->v1w + w[2] * v2->v1w) * persp;
    }
}

static void sample_at(const GfxTexture *tex, const ScreenVert *v0, const ScreenVert *v1, const ScreenVert *v2,
                      float w0, float w1, float w2, const float dw[2][3], int unit, float out[4]) {
    float w[3] = { w0, w1, w2 }, u, v, du[2] = { 0.0f, 0.0f }, dv[2] = { 0.0f, 0.0f };
    int axis, i;
    tex_coords(v0, v1, v2, w, unit, &u, &v);
    if (sMipmaps > 0 && tex->backendData != NULL) {
        for (axis = 0; axis < 2; axis++) {
            float step[3], su, sv;
            for (i = 0; i < 3; i++) {
                step[i] = w[i] + dw[axis][i];
            }
            tex_coords(v0, v1, v2, step, unit, &su, &sv);
            du[axis] = su - u;
            dv[axis] = sv - v;
        }
    }
    sample(tex, u, v, du[0], dv[0], du[1], dv[1], out);
}

/* Records a culled, away-facing level triangle's distance at each pixel it covers, when it is close (sBackW). */
static void sweep_back_face(const GfxDrawState *st, const ScreenVert *v0, const ScreenVert *v1, const ScreenVert *v2,
                            float area) {
    int x, y;
    int minX = (int) floorf(fminf(v0->x, fminf(v1->x, v2->x))), maxX = (int) ceilf(fmaxf(v0->x, fmaxf(v1->x, v2->x)));
    int minY = (int) floorf(fminf(v0->y, fminf(v1->y, v2->y))), maxY = (int) ceilf(fmaxf(v0->y, fmaxf(v1->y, v2->y)));
    if (1.0f / v0->invW > NEAR_DISTANCE && 1.0f / v1->invW > NEAR_DISTANCE && 1.0f / v2->invW > NEAR_DISTANCE) {
        return;
    }
    minX = minX < st->scissor[0] ? st->scissor[0] : (minX < 0 ? 0 : minX);
    minY = minY < st->scissor[1] ? st->scissor[1] : (minY < 0 ? 0 : minY);
    maxX = maxX > st->scissor[2] ? st->scissor[2] : (maxX > W ? W : maxX);
    maxY = maxY > st->scissor[3] ? st->scissor[3] : (maxY > H ? H : maxY);
    for (y = minY; y < maxY; y++) {
        for (x = minX; x < maxX; x++) {
            float px = x + 0.5f, py = y + 0.5f;
            float w0 = ((v1->x - px) * (v2->y - py) - (v2->x - px) * (v1->y - py)) / area;
            float w1 = ((v2->x - px) * (v0->y - py) - (v0->x - px) * (v2->y - py)) / area;
            float w2 = 1.0f - w0 - w1, dist;
            if (w0 < 0.0f || w1 < 0.0f || w2 < 0.0f) {
                continue;
            }
            dist = 1.0f / (w0 * v0->invW + w1 * v1->invW + w2 * v2->invW);
            if (dist < sBackW[y * W + x]) {
                sBackW[y * W + x] = dist;
            }
        }
    }
}

static void raster_triangle(const GfxDrawState *st, const ScreenVert *v0, const ScreenVert *v1, const ScreenVert *v2) {
    float area = (v1->x - v0->x) * (v2->y - v0->y) - (v2->x - v0->x) * (v1->y - v0->y);
    int minX, maxX, minY, maxY, x, y, k;
    float dw[2][3];
    CCInputs in;

    if (area == 0.0f) {
        return;
    }
    sTriId++;
    if (sFragStats > 0) {
        sFragTris[sFragKind]++;
    }
    // Screen y points down, so counter clockwise triangles have a negative area here.
    if ((st->cullMode == 1 && area > 0.0f) || (st->cullMode == 2 && area < 0.0f)) {
        if (sSweep != NULL && gGfxSweepLevel && st->depthWrite && !gfx_flat_mode(st)) {
            sweep_back_face(st, v0, v1, v2, area);
        }
        return;
    }
    minX = (int) floorf(fminf(v0->x, fminf(v1->x, v2->x)));
    maxX = (int) ceilf(fmaxf(v0->x, fmaxf(v1->x, v2->x)));
    minY = (int) floorf(fminf(v0->y, fminf(v1->y, v2->y)));
    maxY = (int) ceilf(fmaxf(v0->y, fmaxf(v1->y, v2->y)));
    if (minX < st->scissor[0]) minX = st->scissor[0];
    if (minY < st->scissor[1]) minY = st->scissor[1];
    if (maxX > st->scissor[2]) maxX = st->scissor[2];
    if (maxY > st->scissor[3]) maxY = st->scissor[3];
    if (minX < 0) minX = 0;
    if (minY < 0) minY = 0;
    if (maxX > W) maxX = W;
    if (maxY > H) maxY = H;

    for (k = 0; k < 4; k++) {
        in.prim[k] = st->prim[k] / 255.0f;
        in.env[k] = st->env[k] / 255.0f;
    }
    in.primLod = st->primLodFrac / 255.0f;
    // How the barycentric weights change a pixel to the right and a pixel down, for picking mipmap levels.
    dw[0][0] = (v1->y - v2->y) / area;
    dw[0][1] = (v2->y - v0->y) / area;
    dw[0][2] = -dw[0][0] - dw[0][1];
    dw[1][0] = (v2->x - v1->x) / area;
    dw[1][1] = (v0->x - v2->x) / area;
    dw[1][2] = -dw[1][0] - dw[1][1];

    for (y = minY; y < maxY; y++) {
        for (x = minX; x < maxX; x++) {
            float px = x + 0.5f, py = y + 0.5f;
            float w0 = ((v1->x - px) * (v2->y - py) - (v2->x - px) * (v1->y - py)) / area;
            float w1 = ((v2->x - px) * (v0->y - py) - (v0->x - px) * (v2->y - py)) / area;
            float w2 = 1.0f - w0 - w1;
            float z, zf, invW, persp, out[4], fogAmount;
            int passQ = 1, passF;
            uint8_t *dst;
            int i, c;

            if (w0 < 0.0f || w1 < 0.0f || w2 < 0.0f) {
                continue;
            }
#ifdef PORT_OBJ_VIEW_COUNT
            gPortOvcPixels++; // obj_view_count.c: this object's pixels (before the depth test)
#endif
            if (sFragStats > 0) {
                sFragRaster[sFragKind]++;
#ifdef PORT_OCCL_COUNT
                sFragTrackMask[y * W + x] |= sFragKind == 1; // PORT_DRAW_TRACK (occl_count.c's check)
#endif
                sDrawRaster++;
                sFragBlend[sFragKind] += st->blend == GFX_BLEND_ALPHA || st->blend == GFX_BLEND_ADD || st->blend >= GFX_BLEND_GAIN;
                sFragNoDepth[sFragKind] += !st->depthTest;
                if (sFragKind == PORT_DRAW_SKY_KIND && sFragSky[y * W + x] < 255) {
                    sFragSky[y * W + x]++;
                }
            }
            z = w0 * v0->z + w1 * v1->z + w2 * v2->z;
            if (st->decal == GFX_DEPTH_FAR) {
                z = 1.0f; // The far plane (the depth buffer's clear value), behind everything drawn
            }
            zf = st->decal == 1 ? z - 0.0005f : z;
            passF = !(st->depthTest && zf > sDepthF[y * W + x]);
            if (sDepthBits) {
                // As the 3DS: depth 1 - z (vertex z pinned at the far plane), plus the decal offset, in fixed point,
                // nearer or equal passes. Kept negated so that the test below stays the same.
                float d = st->decal == GFX_DEPTH_FAR ? 0.0f : w0 * v0->zd + w1 * v1->zd + w2 * v2->zd;
                if (st->decal == 1) {
                    d += 0.0002f * plat_camera_near() / 10.0f;
                }
                d = d < 0.0f ? 0.0f : (d > 1.0f ? 1.0f : d);
                z = -floorf(d * sDepthScale);
            } else if (st->decal == 1) {
                z -= 0.0005f;
            }
            if (sDepthBits) {
                // Both tests are followed (the float one only for which triangle it leaves showing).
                passQ = !(st->depthTest && z > sDepth[y * W + x]);
                if (!passQ && !passF) {
                    continue;
                }
            } else if (st->depthTest && z > sDepth[y * W + x]) {
                continue;
            }
            invW = w0 * v0->invW + w1 * v1->invW + w2 * v2->invW;
            persp = 1.0f / invW;
            in.shade[0] = (w0 * v0->rw + w1 * v1->rw + w2 * v2->rw) * persp;
            in.shade[1] = (w0 * v0->gw + w1 * v1->gw + w2 * v2->gw) * persp;
            in.shade[2] = (w0 * v0->bw + w1 * v1->bw + w2 * v2->bw) * persp;
            in.shade[3] = (w0 * v0->aw + w1 * v1->aw + w2 * v2->aw) * persp;
            if (st->textures[0] != NULL) {
                sample_at(st->textures[0], v0, v1, v2, w0, w1, w2, dw, 0, in.tex0);
            } else {
                in.tex0[0] = in.tex0[1] = in.tex0[2] = in.tex0[3] = 1.0f;
            }
            if (st->textures[1] != NULL) {
                sample_at(st->textures[1], v0, v1, v2, w0, w1, w2, dw, 1, in.tex1);
            } else {
                for (k = 0; k < 4; k++) {
                    in.tex1[k] = in.tex0[k];
                }
            }
            for (k = 0; k < 4; k++) {
                in.combined[k] = 0.0f;
            }
            for (c = 0; c < st->combiner.numCycles; c++) {
                for (i = 0; i < 3; i++) {
                    out[i] = cc_eval(&in, &st->combiner.rgb[c], i);
                }
                out[3] = cc_eval(&in, &st->combiner.alpha[c], 3);
                for (k = 0; k < 4; k++) {
                    in.combined[k] = out[k];
                }
            }
            if (sColour > 0) {
                static const float sStrength[4] = { 0.0f, 0.15f, 0.3f, 0.5f };
                float luma = 0.299f * out[0] + 0.587f * out[1] + 0.114f * out[2], t = sStrength[sColour];
                for (k = 0; k < 3; k++) {
                    out[k] += t * (out[k] - luma);
                    out[k] = out[k] < 0.0f ? 0.0f : out[k] > 1.0f ? 1.0f : out[k];
                }
            }
            if (st->alphaTest && out[3] * 255.0f < st->alphaRef) {
                continue;
            }
            if (sDepthBits) {
                if (passF && st->depthWrite) {
                    sDepthF[y * W + x] = zf;
                    sWinF[y * W + x] = sTriId;
                }
                if (!passQ) {
                    continue;
                }
                if (st->depthWrite) {
                    sWinQ[y * W + x] = sTriId;
                }
            }
            dst = &sColor[(y * W + x) * 4];
            if (st->fogEnabled) {
                // Per pixel, from depth, like the 3DS renderer: interpolating the per vertex factor goes wrong for
                // triangles that cross the near plane (DKR_VERTEX_FOG=1 uses the vertex factor anyway).
                static int sVertexFog = -1;
                if (sVertexFog < 0) {
                    sVertexFog = getenv("DKR_VERTEX_FOG") != NULL;
                }
                if (sVertexFog) {
                    fogAmount = in.shade[3];
                } else {
                    float zw = (w0 * v0->z + w1 * v1->z + w2 * v2->z) * 2.0f - 1.0f;
                    float f = zw * st->fogMul + st->fogOffset;
                    fogAmount = ((f < 0.0f) ? 0.0f : (f > 255.0f) ? 255.0f : f) / 255.0f;
                }
                for (k = 0; k < 3; k++) {
                    out[k] = out[k] + (st->fog[k] / 255.0f - out[k]) * fogAmount;
                }
            }
            switch (st->blend) {
                case GFX_BLEND_ALPHA:
                    for (k = 0; k < 3; k++) {
                        float d = dst[k] / 255.0f;
                        out[k] = out[k] * out[3] + d * (1.0f - out[3]);
                    }
                    break;
                case GFX_BLEND_ADD:
                    for (k = 0; k < 3; k++) {
                        float d = dst[k] / 255.0f + out[k] * out[3];
                        out[k] = d > 1.0f ? 1.0f : d;
                    }
                    break;
                case GFX_BLEND_GAIN:
                    for (k = 0; k < 3; k++) {
                        float d = dst[k] / 255.0f * (1.0f + out[k]);
                        out[k] = d > 1.0f ? 1.0f : d;
                    }
                    break;
                case GFX_BLEND_SUB:
                    for (k = 0; k < 3; k++) {
                        float d = dst[k] / 255.0f - out[k] * out[3];
                        out[k] = d < 0.0f ? 0.0f : d;
                    }
                    break;
                case GFX_BLEND_DSTA_ZERO:
                case GFX_BLEND_DSTA_SET:
                case GFX_BLEND_KEEP:
                case GFX_BLEND_DSTA_MIX: {
                    // Mirror water: the 3DS's picture has an alpha channel; here it is kept beside the picture
                    // (the picture's own alpha byte is what the dumps and tests read as opaque).
                    static uint8_t *sDstA;
                    static int sDstAN;
                    uint8_t *da;
                    float a;
                    if (sDstAN != W * H) {
                        free(sDstA);
                        sDstA = calloc((size_t) W * H, 1);
                        sDstAN = W * H;
                    }
                    da = &sDstA[y * W + x];
                    if (st->blend == GFX_BLEND_DSTA_ZERO) {
                        *da = 0;
                    } else if (st->blend == GFX_BLEND_DSTA_SET) {
                        float v = out[3] < 0.0f ? 0.0f : (out[3] > 1.0f ? 1.0f : out[3]);
                        *da = (uint8_t) (v * 255.0f + 0.5f);
                    }
                    a = st->blend == GFX_BLEND_DSTA_MIX ? *da / 255.0f : 0.0f;
                    for (k = 0; k < 3; k++) {
                        out[k] = out[k] * a + dst[k] / 255.0f * (1.0f - a);
                    }
                    break;
                }
                default:
                    break;
            }
            for (k = 0; k < 3; k++) {
                dst[k] = (uint8_t) (out[k] * 255.0f + 0.5f);
            }
            dst[3] = 255;
            if (sFragStats > 0) {
                uint8_t *last = &sFragLast[y * W + x];
                sFragPass[sFragKind]++;
                if (st->blend != GFX_BLEND_ALPHA && st->blend != GFX_BLEND_ADD && st->blend < GFX_BLEND_GAIN && *last != 0) {
                    sFragHidden[*last - 1]++;
                }
                *last = (uint8_t) (sFragKind + 1);
            }
            if (st->depthWrite) {
                sDepth[y * W + x] = z;
            }
            if (!gfx_flat_mode(st)) {
                if (st->depthWrite) {
                    sVisW[y * W + x] = persp;
                }
                sTag[y * W + x] = (st->depthWrite && st->depthTest && persp < NEAR_DISTANCE) ? (gGfxSweepLevel ? 2 : 3) : 1;
            }
        }
    }
}

static void log_combiner(const GfxDrawState *st) {
    static unsigned int seen[512];
    static int numSeen;
    static FILE *f;
    const GfxCombiner *c = &st->combiner;
    unsigned int key = 0;
    int i;
    if (getenv("DKR_LOG_COMBINERS") == NULL) {
        return;
    }
    for (i = 0; i < (int) sizeof(GfxCombiner); i++) {
        key = key * 31 + ((const unsigned char *) c)[i];
    }
    key = key * 31 + st->fogEnabled * 7 + st->blend * 3 + (st->textures[0] != NULL) + (st->textures[1] != NULL) * 2;
    for (i = 0; i < numSeen; i++) {
        if (seen[i] == key) {
            return;
        }
    }
    if (numSeen < 512) {
        seen[numSeen++] = key;
    }
    if (f == NULL) {
        f = fopen(getenv("DKR_LOG_COMBINERS"), "w");
    }
    fprintf(f, "cyc%d rgb0(%d,%d,%d,%d) a0(%d,%d,%d,%d) rgb1(%d,%d,%d,%d) a1(%d,%d,%d,%d) fog%d blend%d tex%d%d at%d\n",
            c->numCycles, c->rgb[0].a, c->rgb[0].b, c->rgb[0].c, c->rgb[0].d, c->alpha[0].a, c->alpha[0].b,
            c->alpha[0].c, c->alpha[0].d, c->rgb[1].a, c->rgb[1].b, c->rgb[1].c, c->rgb[1].d, c->alpha[1].a,
            c->alpha[1].b, c->alpha[1].c, c->alpha[1].d, st->fogEnabled, st->blend, st->textures[0] != NULL,
            st->textures[1] != NULL, st->alphaTest);
    fflush(f);
}

/* The software renderer works on triangle lists: indexed draws are unpacked into one. */
void gfxb_draw_indexed(const GfxDrawState *state, const GfxVertex *verts, int numVerts, const unsigned short *indices,
                       int numTriangles) {
    static GfxVertex sList[GFX_MAX_BATCH_TRIANGLES * 3];
    int i, count = numTriangles * 3;
    (void) numVerts;
    if (numTriangles > GFX_MAX_BATCH_TRIANGLES) {
        numTriangles = GFX_MAX_BATCH_TRIANGLES;
        count = numTriangles * 3;
    }
    for (i = 0; i < count; i++) {
        sList[i] = verts[indices[i]];
    }
    gfxb_draw_triangles(state, sList, numTriangles);
}

/******************************** Shader water ********************************/

/*
 * Shader water (gx_water2.h, DKR_GX_WATER2): the PICA200's fragment lighting worked out pixel by pixel as the 3DS GPU
 * does it with the light environment gfx_c3d.c sets up (water2_light_env): bump mapping (the normal map's x and y,
 * its z made again from them, turned to world space by the quaternion), one directional light with only a specular
 * part (D0 table of |N.H|, and none where N.L <= 0: citro3d's clamp highlights), the material's emission the sky
 * colour with the fresnel table of |N.V| in the primary colour's alpha. Tables as citro3d's LightLut_FromFunc makes
 * them (256 entries, 12-bit values, 11-bit deltas, linear between). Then the two combiner stages:
 * (secondary * mask) + primary * primary alpha, times the vertex's strength, added to the picture.
 */
typedef struct W2Lut {
    float value[256], delta[256];
} W2Lut;
static W2Lut sW2D0, sW2Fr;
static int sW2LutsMade;

static void w2_lut_make(W2Lut *lut, float (*fn)(float)) {
    int i;
    for (i = 0; i < 256; i++) {
        float v = fn(i / 256.0f), d = fn((i + 1) / 256.0f) - v, q = v * 4096.0f, qd = fabsf(d) * 2048.0f;
        lut->value[i] = (v > 0.0f ? (q < 4095.0f ? (float) (unsigned) q : 4095.0f) : 0.0f) / 4096.0f;
        lut->delta[i] = (qd < 2047.0f ? (float) (unsigned) qd : 2047.0f) / 2048.0f * (d < 0.0f ? -1.0f : 1.0f);
    }
}

static float w2_lut(const W2Lut *lut, float x) {
    float f = fabsf(x) * 256.0f, frac;
    int i = (int) f;
    if (i > 255) {
        i = 255;
    }
    frac = f - i;
    if (frac > 1.0f) {
        frac = 1.0f;
    }
    f = lut->value[i] + lut->delta[i] * frac;
    return f < 0.0f ? 0.0f : (f > 1.0f ? 1.0f : f);
}

typedef struct W2Screen {
    float x, y, z, zd, invW;
    float attr[8]; /* u0 v0 u1 v1 vx vy vz a, each times 1/w */
} W2Screen;

static void w2_pixel(const GfxWater2Draw *d, const float rot[3][3], const float sun[3], const float sky[3],
                     const float sunc[3], const W2Screen *v0, const W2Screen *v1, const W2Screen *v2, float w0,
                     float w1, float w2, const float dw[2][3], uint8_t *dst) {
    float persp = 1.0f / (w0 * v0->invW + w1 * v1->invW + w2 * v2->invW), a[8], du[2], dv[2], bump[4], mask[4];
    float n[3], nt[3], v[3], h[3], len, nh, nv, nl, spec, fres, out[3];
    int k, axis;
    for (k = 0; k < 8; k++) {
        a[k] = (w0 * v0->attr[k] + w1 * v1->attr[k] + w2 * v2->attr[k]) * persp;
    }
    // Texture coordinate steps a pixel right and down, for the mipmap level (as sample_at).
    for (axis = 0; axis < 2; axis++) {
        float s0 = w0 + dw[axis][0], s1 = w1 + dw[axis][1], s2 = w2 + dw[axis][2];
        float p = 1.0f / (s0 * v0->invW + s1 * v1->invW + s2 * v2->invW);
        du[axis] = (s0 * v0->attr[0] + s1 * v1->attr[0] + s2 * v2->attr[0]) * p - a[0];
        dv[axis] = (s0 * v0->attr[1] + s1 * v1->attr[1] + s2 * v2->attr[1]) * p - a[1];
    }
    sample(d->state.textures[0], a[0], a[1], du[0], dv[0], du[1], dv[1], bump);
    for (axis = 0; axis < 2; axis++) {
        float s0 = w0 + dw[axis][0], s1 = w1 + dw[axis][1], s2 = w2 + dw[axis][2];
        float p = 1.0f / (s0 * v0->invW + s1 * v1->invW + s2 * v2->invW);
        du[axis] = (s0 * v0->attr[2] + s1 * v1->attr[2] + s2 * v2->attr[2]) * p - a[2];
        dv[axis] = (s0 * v0->attr[3] + s1 * v1->attr[3] + s2 * v2->attr[3]) * p - a[3];
    }
    sample(d->state.textures[1], a[2], a[3], du[0], dv[0], du[1], dv[1], mask);
    // The bump normal: x and y from the texture, z made again (the PICA's default, LIGHTING_CONFIG0 bit 30 clear).
    nt[0] = bump[0] * 2.0f - 1.0f;
    nt[1] = bump[1] * 2.0f - 1.0f;
    len = 1.0f - nt[0] * nt[0] - nt[1] * nt[1];
    nt[2] = len > 0.0f ? sqrtf(len) : 0.0f;
    for (k = 0; k < 3; k++) {
        n[k] = rot[k][0] * nt[0] + rot[k][1] * nt[1] + rot[k][2] * nt[2];
    }
    len = sqrtf(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
    len = len > 0.0f ? 1.0f / len : 0.0f;
    v[0] = a[4];
    v[1] = a[5];
    v[2] = a[6];
    {
        float vl = sqrtf(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
        vl = vl > 0.0f ? 1.0f / vl : 0.0f;
        for (k = 0; k < 3; k++) {
            n[k] *= len;
            v[k] *= vl;
            h[k] = sun[k] + v[k];
        }
    }
    len = sqrtf(h[0] * h[0] + h[1] * h[1] + h[2] * h[2]);
    len = len > 0.0f ? 1.0f / len : 0.0f;
    nh = (n[0] * h[0] + n[1] * h[1] + n[2] * h[2]) * len;
    nv = n[0] * v[0] + n[1] * v[1] + n[2] * v[2];
    nl = n[0] * sun[0] + n[1] * sun[1] + n[2] * sun[2];
    spec = nl > 0.0f ? w2_lut(&sW2D0, nh) : 0.0f;
    fres = w2_lut(&sW2Fr, nv);
    for (k = 0; k < 3; k++) {
        float s = sunc[k] * spec, c0, c1;
        s = s > 1.0f ? 1.0f : s;
        c0 = s * mask[k];                       // Stage 0: secondary (specular) times the mask
        c1 = sky[k] * fres + c0;                // Stage 1: primary (emission) times its alpha (fresnel), plus stage 0
        c1 = c1 > 1.0f ? 1.0f : c1;
        out[k] = dst[k] / 255.0f + c1 * a[7];   // Blend: added, times the vertex's strength
        dst[k] = (uint8_t) ((out[k] > 1.0f ? 1.0f : out[k]) * 255.0f + 0.5f);
    }
}

static void w2_triangle(const GfxWater2Draw *d, const GfxDrawState *st, const float rot[3][3], const float sun[3],
                        const float sky[3], const float sunc[3], const W2Screen *v0, const W2Screen *v1,
                        const W2Screen *v2) {
    float area = (v1->x - v0->x) * (v2->y - v0->y) - (v2->x - v0->x) * (v1->y - v0->y), dw[2][3];
    int minX, maxX, minY, maxY, x, y;
    if (area == 0.0f || (st->cullMode == 1 && area > 0.0f) || (st->cullMode == 2 && area < 0.0f)) {
        return;
    }
    minX = (int) floorf(fminf(v0->x, fminf(v1->x, v2->x)));
    maxX = (int) ceilf(fmaxf(v0->x, fmaxf(v1->x, v2->x)));
    minY = (int) floorf(fminf(v0->y, fminf(v1->y, v2->y)));
    maxY = (int) ceilf(fmaxf(v0->y, fmaxf(v1->y, v2->y)));
    minX = minX < st->scissor[0] ? st->scissor[0] : minX;
    minY = minY < st->scissor[1] ? st->scissor[1] : minY;
    maxX = maxX > st->scissor[2] ? st->scissor[2] : maxX;
    maxY = maxY > st->scissor[3] ? st->scissor[3] : maxY;
    minX = minX < 0 ? 0 : minX;
    minY = minY < 0 ? 0 : minY;
    maxX = maxX > W ? W : maxX;
    maxY = maxY > H ? H : maxY;
    dw[0][0] = (v1->y - v2->y) / area;
    dw[0][1] = (v2->y - v0->y) / area;
    dw[0][2] = -dw[0][0] - dw[0][1];
    dw[1][0] = (v2->x - v1->x) / area;
    dw[1][1] = (v0->x - v2->x) / area;
    dw[1][2] = -dw[1][0] - dw[1][1];
    for (y = minY; y < maxY; y++) {
        for (x = minX; x < maxX; x++) {
            float px = x + 0.5f, py = y + 0.5f;
            float w0 = ((v1->x - px) * (v2->y - py) - (v2->x - px) * (v1->y - py)) / area;
            float w1 = ((v2->x - px) * (v0->y - py) - (v0->x - px) * (v2->y - py)) / area;
            float w2 = 1.0f - w0 - w1;
            if (w0 < 0.0f || w1 < 0.0f || w2 < 0.0f) {
                continue;
            }
            // The depth test as raster_triangle's for a decal that writes no depth.
            if (st->depthTest) {
                if (sDepthBits) {
                    float dd = w0 * v0->zd + w1 * v1->zd + w2 * v2->zd;
                    if (st->decal == 1) {
                        dd += 0.0002f * plat_camera_near() / 10.0f;
                    }
                    dd = dd < 0.0f ? 0.0f : (dd > 1.0f ? 1.0f : dd);
                    if (-floorf(dd * sDepthScale) > sDepth[y * W + x]) {
                        continue;
                    }
                } else {
                    float z = w0 * v0->z + w1 * v1->z + w2 * v2->z;
                    if (st->decal == 1) {
                        z -= 0.0005f;
                    }
                    if (z > sDepth[y * W + x]) {
                        continue;
                    }
                }
            }
            w2_pixel(d, rot, sun, sky, sunc, v0, v1, v2, w0, w1, w2, dw, &sColor[(y * W + x) * 4]);
        }
    }
}

int gfxb_gx_big_ok(int which) {
    (void) which;
    return 1;
}

void gfxb_gx_big_call(void *payload) {
    (void) payload;
}

int gfxb_water2_ok(void) {
    return 1;
}

void gfxb_draw_water2_call(void *payload) {
    const GfxWater2Draw *d = (const GfxWater2Draw *) payload;
    const GfxWater2Vertex *verts = (const GfxWater2Vertex *) (d + 1);
    const unsigned short *idx = (const unsigned short *) (verts + d->numVerts);
    const float *q = d->quat;
    float rot[3][3], sun[3], sky[3], sunc[3];
    GfxDrawState st = d->state;
    int t, i, k, n;
    if (getenv("DKR_NULL_RENDER") != NULL || d->state.textures[0] == NULL || d->state.textures[1] == NULL) {
        return;
    }
    if (!sW2LutsMade) {
        w2_lut_make(&sW2D0, gx_water2_d0);
        w2_lut_make(&sW2Fr, gx_water2_fresnel);
        sW2LutsMade = 1;
    }
    // The quaternion as a rotation matrix (x, y, z the vector part, w the real part).
    rot[0][0] = 1 - 2 * (q[1] * q[1] + q[2] * q[2]);
    rot[0][1] = 2 * (q[0] * q[1] - q[2] * q[3]);
    rot[0][2] = 2 * (q[0] * q[2] + q[1] * q[3]);
    rot[1][0] = 2 * (q[0] * q[1] + q[2] * q[3]);
    rot[1][1] = 1 - 2 * (q[0] * q[0] + q[2] * q[2]);
    rot[1][2] = 2 * (q[1] * q[2] - q[0] * q[3]);
    rot[2][0] = 2 * (q[0] * q[2] - q[1] * q[3]);
    rot[2][1] = 2 * (q[1] * q[2] + q[0] * q[3]);
    rot[2][2] = 1 - 2 * (q[0] * q[0] + q[1] * q[1]);
    for (k = 0; k < 3; k++) {
        sun[k] = d->sun[k];
        sunc[k] = ((d->sunRgb >> (8 * k)) & 0xFF) / 255.0f;
        sky[k] = ((d->skyRgb >> (8 * k)) & 0xFF) / 255.0f;
    }
    if (sWide) {
        st.scissor[0] = frame_x(d->state.scissor[0], 0);
        st.scissor[2] = d->state.scissor[2] >= GFX_SCREEN_WIDTH - 1 ? W : frame_x(d->state.scissor[2], 0);
    }
    for (t = 0; t < d->numTriangles; t++) {
        GfxWater2Vertex in[3], clipped[8];
        W2Screen s[8];
        n = 0;
        for (i = 0; i < 3; i++) {
            in[i] = verts[idx[t * 3 + i]];
        }
        // Cut at the near plane (z >= -w), every field linear in clip space.
        for (i = 0; i < 3; i++) {
            const GfxWater2Vertex *pa = &in[i], *pb = &in[(i + 1) % 3];
            float da = pa->z + pa->w, db = pb->z + pb->w;
            if (da >= 0.0f) {
                clipped[n++] = *pa;
            }
            if ((da >= 0.0f) != (db >= 0.0f)) {
                const float *fa = (const float *) pa, *fb = (const float *) pb;
                float *fo = (float *) &clipped[n++], s0 = da / (da - db);
                for (k = 0; k < (int) (sizeof(GfxWater2Vertex) / sizeof(float)); k++) {
                    fo[k] = fa[k] + (fb[k] - fa[k]) * s0;
                }
            }
        }
        if (n < 3) {
            continue;
        }
        for (i = 0; i < n; i++) {
            const float *f = &clipped[i].u0;
            float w = clipped[i].w < 1e-6f ? 1e-6f : clipped[i].w, invW = 1.0f / w;
            s[i].x = (clipped[i].x * invW + 1.0f) * (W / 2.0f);
            s[i].y = (1.0f - clipped[i].y * invW) * (H / 2.0f);
            s[i].z = clipped[i].z * invW * 0.5f + 0.5f;
            s[i].zd = s[i].z > 1.0f ? 0.0f : 1.0f - s[i].z;
            s[i].invW = invW;
            for (k = 0; k < 8; k++) {
                s[i].attr[k] = f[k] * invW;
            }
        }
        for (i = 1; i + 1 < n; i++) {
            w2_triangle(d, &st, rot, sun, sky, sunc, &s[0], &s[i], &s[i + 1]);
        }
    }
}

/* DKR_WALK_VERTS is the 3DS backend's (gfx_c3d.c): here every draw is queued as before. */
void gfxb_walk_frame_start(void) {
}

void gfxb_walk_coverage(unsigned int counts[4]) {
    counts[0] = counts[1] = counts[2] = counts[3] = 0;
}

int gfxb_walk_draw_indexed(const GfxDrawState *state, const GfxVertex *verts, int numVerts,
                           const unsigned short *indices, int numTriangles) {
    (void) state;
    (void) verts;
    (void) numVerts;
    (void) indices;
    (void) numTriangles;
    return 0;
}

/* Sprite points (P60 D) are the 3DS backend's: here the frontend expands them into indexed draws. */
int gfxb_sprite_points(void) {
    return 0;
}

void gfxb_draw_sprites(const GfxDrawState *state, const GfxSpritePoint *pts, int numPoints) {
    static GfxVertex sVerts[GFX_MAX_SPRITE_POINTS * 4];
    static unsigned short sIdx[GFX_MAX_SPRITE_POINTS * 6];
    if (numPoints > GFX_MAX_SPRITE_POINTS) {
        numPoints = GFX_MAX_SPRITE_POINTS;
    }
    gfx_sprite_expand(pts, numPoints, sVerts, sIdx);
    gfxb_draw_indexed(state, sVerts, numPoints * 4, sIdx, numPoints * 2);
}

/* Sprite tables (P65 rank 1) are the 3DS backend's: here the frontend expands them into indexed draws. */
int gfxb_sprite_table(void) {
    return 0;
}

void gfxb_draw_sprite_table(const GfxDrawState *state, const GfxTabGroup *groups, int numGroups, float fogMul,
                            float fogOffset, const GfxTabVertex *verts, int numVerts) {
    static GfxVertex sVerts[GFX_TAB_MAX_VERTS];
    static unsigned short sIdx[GFX_TAB_MAX_VERTS];
    (void) numGroups;
    if (numVerts > GFX_TAB_MAX_VERTS) {
        numVerts = GFX_TAB_MAX_VERTS;
    }
    gfx_tab_expand(groups, fogMul, fogOffset, verts, numVerts, sVerts, sIdx);
    gfxb_draw_indexed(state, sVerts, numVerts, sIdx, numVerts / 3);
}

void gfxb_draw_triangles(const GfxDrawState *drawState, const GfxVertex *verts, int numTriangles) {
    static int sNullRender = -1;
    int t, i, n;
    GfxDrawState wideState;
    const GfxDrawState *state = drawState;
    if (sNullRender < 0) {
        sNullRender = getenv("DKR_NULL_RENDER") != NULL; // Skip rasterising, for profiling everything else.
    }
    if (sNullRender) {
        return;
    }
    if (sIpMode > 0 && !sIpReplaying) {
        ip_keep_draw(drawState, verts, numTriangles); // DKR_INTERP60: drawn again for the in-between picture
    }
    {
        // DKR_SKIP_INVISIBLE=1: as the 3DS backend (gpu_cuts.inc), draws that can't change a pixel left out, for
        // checking that frames stay identical. Off here by default.
        static int sSkip = -1;
        if (sSkip < 0) {
            sSkip = getenv("DKR_SKIP_INVISIBLE") != NULL && atoi(getenv("DKR_SKIP_INVISIBLE")) != 0;
        }
        if (sSkip && gfx_draw_invisible(state)) {
            return;
        }
    }
    log_combiner(state);
    if (sFragStats > 0) {
        sFragDraws[sFragKind]++;
        sDrawRaster = 0;
    }
    if (sWide) {
        wideState = *drawState;
        wideState.scissor[0] = frame_x(drawState->scissor[0], drawState->flat);
        // A scissor ending at x = 319 reaches the wide screen's edge, as on the 3DS (gfx_c3d.c set_scissor).
        wideState.scissor[2] = drawState->scissor[2] >= GFX_SCREEN_WIDTH - 1
                                   ? W
                                   : frame_x(drawState->scissor[2], drawState->flat);
        state = &wideState;
    }
    for (t = 0; t < numTriangles; t++) {
        ClipVert in[3], clipped[8];
        ScreenVert s[8];
        for (i = 0; i < 3; i++) {
            to_clip(&in[i], &verts[t * 3 + i], gfx_flat_mode(state));
        }
        n = clip_near(in, 3, clipped);
        if (n < 3) {
            continue;
        }
        sTagNear = in[0].z < -in[0].w || in[1].z < -in[1].w || in[2].z < -in[2].w;
        for (i = 0; i < n; i++) {
            if (clipped[i].w < 1e-6f) {
                clipped[i].w = 1e-6f;
            }
            project(&s[i], &clipped[i]);
        }
        for (i = 1; i + 1 < n; i++) {
            raster_triangle(state, &s[0], &s[i], &s[i + 1]);
        }
        if (sSweep != NULL && sTagNear && state->depthWrite && !gfx_flat_mode(state)) {
            float area = 0.0f;
            for (i = 1; i + 1 < n; i++) {
                area += fabsf((s[i].x - s[0].x) * (s[i + 1].y - s[0].y) - (s[i + 1].x - s[0].x) * (s[i].y - s[0].y));
            }
            area *= 0.5f;
            if (area > sTagMaxArea) {
                sTagMaxArea = area > W * H ? W * H : area;
            }
        }
    }
    if (sFragStats == 4) {
        frag_first_draw(state, verts, numTriangles * 3, numTriangles);
    }
    if (sFragStats == 2 && (sFragKind == 5 || sFragKind == 6 || sFragKind == 0) &&
        sFramesRendered % 60 == 0 && sDrawRaster > W * H / 50) {
        const GfxTexture *t = state->textures[0];
        plat_log("frag draw kind %d: %d tris, %.3f screens, blend %d depth %d/%d decal %d alpha test %d fog %d "
                 "tex %dx%d fmt %d, cycles %d, flat %d",
                 sFragKind, numTriangles, (double) sDrawRaster / (W * H), state->blend, state->depthTest,
                 state->depthWrite, state->decal, state->alphaTest, state->fogEnabled, t ? t->width : 0,
                 t ? t->height : 0, t ? (int) t->format : -1, state->combiner.numCycles, state->flat);
        if (sDrawRaster > W * H / 20) {
            plat_log("  big blended: prim %d,%d,%d,%d env %d,%d,%d,%d vertex 0 rgba %d,%d,%d,%d", state->prim[0],
                     state->prim[1], state->prim[2], state->prim[3], state->env[0], state->env[1], state->env[2],
                     state->env[3], verts[0].r, verts[0].g, verts[0].b, verts[0].a);
            {
                int vi, amin = 255, amax = 0;
                for (vi = 0; vi < numTriangles * 3; vi++) {
                    if (verts[vi].a < amin) amin = verts[vi].a;
                    if (verts[vi].a > amax) amax = verts[vi].a;
                }
                plat_log("  alpha eq c0 %d %d %d %d c1 %d %d %d %d, rgb c0 %d %d %d %d, vertex alpha %d-%d, kind %d blend %d",
                         state->combiner.alpha[0].a, state->combiner.alpha[0].b, state->combiner.alpha[0].c,
                         state->combiner.alpha[0].d, state->combiner.alpha[1].a, state->combiner.alpha[1].b,
                         state->combiner.alpha[1].c, state->combiner.alpha[1].d, state->combiner.rgb[0].a,
                         state->combiner.rgb[0].b, state->combiner.rgb[0].c, state->combiner.rgb[0].d, amin, amax,
                         sFragKind, state->blend);
            }
        }
    }
}

/*
 * GPU vertex maths (roadmap item P30) has no GPU here: model draws are transformed the way the CPU path does it
 * (gfx_model_to_vertex) and drawn as usual. DKR_GPU_TRANSFORM=1 still sends the frontend down its model path, so the
 * PC build checks that path's frames against the plain one (with the meshes, P31 and P34, too).
 */
int gfxb_cpu_cull_ok(void) {
    return 1;
}

float gfxb_cpu_cull_margin(void) {
    return 0.0f; // No 3D here
}

int gfxb_gpu_transform(void) {
    return plat_switch("DKR_GPU_TRANSFORM", plat_gpu_maths_setting() >= 1) != 0 || plat_switch("DKR_NATIVE_TRACK", plat_old_3ds()) != 0 ||
           plat_switch("DKR_NATIVE_GPU", plat_old_3ds()) != 0 || // as gfx_rdp.c's sNativeGpuSwitch
           plat_switch("DKR_WAVE_SHADER", 0) != 0;
}

/* No guard band to keep to here; DKR_HOST_BAND (a band in screen widths, e.g. 1.5) makes one up the way the 3DS's
 * check works, so the PC frames also cover model draws left to the CPU path or left out. */
int gfxb_model_check(const float mtx[4][4], const short boxMin[3], const short boxMax[3]) {
    static float band = -1.0f;
    int all = 31, any = 0, i;
    if (band < 0.0f) {
        const char *env = plat_getenv("DKR_HOST_BAND");
        band = env != NULL ? (float) atof(env) : 0.0f;
    }
    if (band <= 0.0f) {
        return GFX_MODEL_GPU;
    }
    for (i = 0; i < 8; i++) {
        float x = (i & 1) ? boxMax[0] : boxMin[0], y = (i & 2) ? boxMax[1] : boxMin[1], z = (i & 4) ? boxMax[2] : boxMin[2];
        float cx = x * mtx[0][0] + y * mtx[1][0] + z * mtx[2][0] + mtx[3][0];
        float cy = x * mtx[0][1] + y * mtx[1][1] + z * mtx[2][1] + mtx[3][1];
        float cw = x * mtx[0][3] + y * mtx[1][3] + z * mtx[2][3] + mtx[3][3];
        int out = (cx > band * cw ? 1 : 0) | (cx < -band * cw ? 2 : 0) | (cy > band * cw ? 4 : 0) |
                  (cy < -band * cw ? 8 : 0) | (cw <= 1.0f ? 16 : 0);
        all &= out;
        any |= out;
    }
    return (all & 15) ? GFX_MODEL_HIDDEN : any ? GFX_MODEL_CPU : GFX_MODEL_GPU;
}

volatile int gGfxbModelSplitOn; // P61 M3: the 3DS backend's split; this one has none
void gfxb_model_split_totals(unsigned long long ticks[GFXB_MSPLIT_COUNT], unsigned int *draws, unsigned int *reads) {
    int i;
    for (i = 0; i < GFXB_MSPLIT_COUNT; i++) {
        ticks[i] = 0;
    }
    *draws = *reads = 0;
}

volatile int gGfxbFramePartsOn; // P57 E: the 3DS backend's frame start/end parts; this one has none
void gfxb_frame_parts_totals(unsigned long long ticks[GFXB_FPART_COUNT], unsigned int *frames, unsigned int *reads,
                             unsigned int *listParts) {
    int i;
    for (i = 0; i < GFXB_FPART_COUNT; i++) {
        ticks[i] = 0;
    }
    *frames = *reads = *listParts = 0;
}

int gfxb_frame_cuts_line(int reader, char *out, int size) { // P57 E step 2: the 3DS backend's; none here
    (void) reader;
    if (size > 0) {
        out[0] = '\0';
    }
    return 0;
}

/* P68 step 5 (GFX_MODEL_PROG_MTX2): the second matrix, as transform2.v.pica picks it by the vertex's `one`. */
static float sMtx2[4][4];

void gfxb_model_mtx2(const float m[4][4]) {
    memcpy(sMtx2, m, sizeof(sMtx2));
}

void gfxb_model_mtx2_call(void *payload) {
    gfxb_model_mtx2((const float(*)[4]) payload);
}

/* DKR_HOST_MTX2_OFF=1 (host only): the two-matrix program as if a hang marker had left it off, so that the bench's
 * "kit drew no karts" problem can be seen on the PC. */
static int host_mtx2_off(void) {
    static int off = -1;
    if (off < 0) {
        off = plat_switch("DKR_HOST_MTX2_OFF", 0) != 0;
    }
    return off;
}

int gfxb_model_mtx2_ok(void) {
    return !host_mtx2_off();
}

const char *gfxb_mtx2_left_off(void) {
    return host_mtx2_off() ? "kart_mtx2.txt (DKR_HOST_MTX2_OFF)" : NULL;
}

/* GPU freeze ladder 2: the shaders are the 3DS backend's; here only the two-matrix stand-in can be left off. */
const char *gfxb_shader_left_off(int which) {
    return which == GFX_SHADER_MTX2 ? gfxb_mtx2_left_off() : NULL;
}

/* P84 s7 #2: a kit kart's draws in one call (the 3DS backend keeps their command words); here, drawn one by one. */
void gfxb_draw_kart(const GfxKartHead *head) {
    const GfxKartDraw *d = (const GfxKartDraw *) (head + 1);
    int i;
    if (head->hasMtx2) {
        gfxb_model_mtx2(head->mtx2);
    }
    for (i = 0; i < head->numDraws; i++) {
        gfxb_draw_meshes(&d[i].state, &d[i].params, &d[i].part, 1);
    }
}

void gfxb_draw_kart_call(void *payload) {
    gfxb_draw_kart((const GfxKartHead *) payload);
}

#ifndef GFX_SOFT_HEAP_BUFFERS
/*
 * GPU freeze ladder 2 on the PC (port_autorun.c ladder_race_problem): the 3DS backend counts its switches to each model
 * program; this renderer has no programs, so it counts the draws the walk tagged for one, and a full switch with each
 * while DKR_PROG_SWITCH is 3 or 4. That lets the ladder's proof be run on the host: the model programs' rows pass, and
 * the rows whose shaders only the 3DS has (the sprite table's and the sprite geometry shader's) are reported as not
 * tested.
 * Host only: the 3DS's copy of this file (gfx_ref.c) draws the profiler's audited frames, which must not count as the
 * shaders' own draws.
 */
static void host_ladder_count(int tag) {
    static int sEpoch = -1, sSlim, sFull;
    if (sEpoch != gPlatSwitchEpoch) {
        sEpoch = gPlatSwitchEpoch;
        sSlim = plat_switch("DKR_TRACK_SLIM", 0) != 0;
        sFull = plat_switch("DKR_PROG_SWITCH", 1) >= 3;
    }
    if (tag == GFX_MODEL_PROG_TRACK && !sSlim) {
        return;
    }
    gPlatCounters[tag == GFX_MODEL_PROG_TRACK   ? PLAT_COUNTER_PROG_SLIM
                  : tag == GFX_MODEL_PROG_WAVES ? PLAT_COUNTER_PROG_WAVES
                                                : PLAT_COUNTER_PROG_MTX2]++;
    gPlatCounters[PLAT_COUNTER_PROG_FULL] += sFull;
}
#endif

void gfxb_draw_model(const GfxDrawState *state, const GfxModelParams *params, const GfxModelVertex *verts, int numVerts,
                     const unsigned short *indices, int numTriangles) {
    static GfxVertex sConverted[GFX_MAX_BATCH_VERTICES];
    GfxModelParams second;
    int i;
    if (numVerts > GFX_MAX_BATCH_VERTICES) {
        numVerts = GFX_MAX_BATCH_VERTICES;
    }
#ifndef GFX_SOFT_HEAP_BUFFERS
    if (params->pad[1] != GFX_MODEL_PROG_ANY) {
        host_ladder_count(params->pad[1]);
    }
#endif
    if (params->pad[1] == GFX_MODEL_PROG_MTX2) {
        second = *params;
        memcpy(second.mtx, sMtx2, sizeof(sMtx2));
        for (i = 0; i < numVerts; i++) {
            gfx_model_to_vertex(&sConverted[i], &verts[i], verts[i].one == 2 ? &second : params);
        }
        gfxb_draw_indexed(state, sConverted, numVerts, indices, numTriangles);
        return;
    }
    for (i = 0; i < numVerts; i++) {
        gfx_model_to_vertex(&sConverted[i], &verts[i], params);
    }
    gfxb_draw_indexed(state, sConverted, numVerts, indices, numTriangles);
}

typedef struct SoftMesh {
    GfxModelVertex *verts;
    unsigned short *indices;
    int numVerts, numIndices;
} SoftMesh;

void *gfxb_mesh_create(const GfxModelVertex *verts, int numVerts, const unsigned short *indices, int numIndices) {
    SoftMesh *m = malloc(sizeof(SoftMesh));
    if (m == NULL) {
        return NULL;
    }
    m->verts = malloc(numVerts * sizeof(GfxModelVertex));
    m->indices = malloc(numIndices * sizeof(unsigned short));
    if (m->verts == NULL || m->indices == NULL) {
        free(m->verts);
        free(m->indices);
        free(m);
        return NULL;
    }
    memcpy(m->verts, verts, numVerts * sizeof(GfxModelVertex));
    memcpy(m->indices, indices, numIndices * sizeof(unsigned short));
    m->numVerts = numVerts;
    m->numIndices = numIndices;
    return m;
}

/* P77 kart kit (gfx_backend.h): the walk rewrites a mesh's vertices in place. Draws here are made when their record
 * runs, so a frame's fence is done as soon as it is run. */
static volatile unsigned int sKitDone;

GfxModelVertex *gfxb_mesh_vertices(void *mesh) {
    return ((SoftMesh *) mesh)->verts;
}

void gfxb_mesh_written(void *mesh, int first, int count) {
    (void) mesh;
    (void) first;
    (void) count;
}

void gfxb_kit_fence_call(void *payload) {
    unsigned int w;
    memcpy(&w, payload, sizeof(w));
    __sync_synchronize(); // (the draws before it, made on this thread)
    if (w > sKitDone) {
        sKitDone = w;
    }
}

void gfxb_kit_flush(void) {
}

/* P86: a kart page's texels. DKR_HOST_PAGE_NOMEM=1 (host only): none to be had, as on the Old 3DS in Bench 33 run
 * 108, so that the bench's "kart page drew no karts" problem can be seen on the PC. */
void *gfxb_scratch_alloc(unsigned int bytes) {
    static int none = -1;
    if (none < 0) {
        none = plat_switch("DKR_HOST_PAGE_NOMEM", 0) != 0;
    }
    return none ? NULL : malloc(bytes);
}

void gfxb_scratch_free(void *memory) {
    free(memory);
}

/* DKR_HOST_KIT_LAG=N (host only): a frame counts as drawn N walk frames late, as on the console, whose GPU is behind
 * the walk (the backend replay's kart page record: a page's texels are given back as late as there). */
unsigned int gfxb_kit_done(void) {
    static int lag = -1;
    unsigned int done = sKitDone;
    if (lag < 0) {
        lag = plat_switch("DKR_HOST_KIT_LAG", 0);
    }
    __sync_synchronize();
    return done > (unsigned int) lag ? done - (unsigned int) lag : 0;
}

/* The backend recorder's view of a mesh (backend_record.c, which re-records a mesh rewritten in place). */
void gfx_soft_mesh_data(void *mesh, const GfxModelVertex **verts, int *numVerts, const unsigned short **indices,
                        int *numIndices) {
    const SoftMesh *m = mesh;
    *verts = m->verts;
    *numVerts = m->numVerts;
    *indices = m->indices;
    *numIndices = m->numIndices;
}

void gfxb_mesh_free(void *mesh) {
    SoftMesh *m = mesh;
    if (m != NULL) {
        free(m->verts);
        free(m->indices);
        free(m);
    }
}

/* P65 rank 3 (DKR_WAVE_SHADER): the wave shader's values, its sums done here in C (gfx_waves.h gfx_wave_eval). */
static GfxWaveTable sWaveTable;
static float sWaveTile[16];

void gfxb_wave_table(const GfxWaveTable *table) {
    sWaveTable = *table;
}

void gfxb_wave_table_call(void *payload) {
    gfxb_wave_table((const GfxWaveTable *) payload);
}

void gfxb_wave_tile(const float unif[16]) {
    memcpy(sWaveTile, unif, sizeof(sWaveTile));
}

void gfxb_wave_tile_call(void *payload) {
    gfxb_wave_tile((const float *) payload);
}

int gfxb_wave_shader_ok(void) {
    return 1;
}

/* A wave tile's mesh vertices as waves.v.pica makes them: height and colour worked out, texture coordinates from the
 * column and row. */
static void wave_mesh_vertices(GfxModelVertex *out, const GfxModelVertex *in, int numVerts) {
    int i;
    for (i = 0; i < numVerts; i++) {
        short y;
        unsigned char rgba[4];
        int j = in[i].u, row = in[i].v;
        gfx_wave_eval(in[i].x, in[i].y, in[i].one, j, row, in[i].r, sWaveTile, sWaveTable.heights,
                      sWaveTable.scales, &y, rgba);
        out[i] = in[i];
        out[i].y = y;
        out[i].one = 1;
        out[i].u = (short) (sWaveTile[12] + (float) j * sWaveTile[14]);
        out[i].v = (short) (sWaveTile[13] + (float) row * sWaveTile[15]);
        out[i].r = rgba[0];
        out[i].g = rgba[1];
        out[i].b = rgba[2];
        out[i].a = rgba[3];
    }
}

void gfxb_draw_meshes(const GfxDrawState *state, const GfxModelParams *params, const GfxMeshPart *parts,
                      int numParts) {
    static GfxModelVertex sWaveVerts[GFX_MAX_BATCH_VERTICES];
    int i;
    for (i = 0; i < numParts; i++) {
        const SoftMesh *m = parts[i].mesh;
        const GfxModelVertex *v = m->verts;
        if (params->pad[1] == GFX_MODEL_PROG_WAVES && m->numVerts <= GFX_MAX_BATCH_VERTICES) {
            wave_mesh_vertices(sWaveVerts, m->verts, m->numVerts);
            v = sWaveVerts;
        }
        gfxb_draw_model(state, params, v, m->numVerts, m->indices + parts[i].firstIndex, parts[i].numTriangles);
    }
}

/* The GPU timeline's draw kinds (3DS only, gpu_cuts.inc): nothing to time here. */
int gfxb_gpu_kinds_frame(int frame) {
    (void) frame;
    return frag_on(); // DKR_FRAG_STATS: every frame's kinds
}

void gfxb_gpu_kind(int kind) {
    kind &= 0xFF;
    sFragKind = kind < PROF_KINDS ? kind : 0;
}

void gfxb_gpu_kind_call(void *payload) {
    gfxb_gpu_kind(*(int *) payload);
}

/*
 * The 60 Hz picture (DKR_INTERP60, S8 / P39; the 3DS draws it with the GPU, gpu_interp.inc). Here, so its keys, sky,
 * karts and effects can be looked at without a 3DS: the frame's draws and clears are kept as they come, with the walk's
 * delta in force for each (gfxb_interp_call), and at the frame's end drawn again from the picture the frame started
 * with, every 3D vertex moved by its delta: the in-between picture. DKR_INTERP60_DUMP=n saves the real and in-between
 * pictures of every nth frame (interp_N_real.png, interp_N_mid.png in DKR_DUMP_DIR). With DKR_INTERP60=1 each frame's
 * in-between picture is also compared with the real pictures before and after it (the host test: it must lie between
 * them, "60 Hz picture host check" line). DKR_INTERP60_CHECK: every delta also goes through the 3DS backend's
 * conversion and its check (gfx_interp_math.h), so rule K6's break of it (=2) can be seen here too.
 */
#include "gfx/gfx_interp_math.h"

typedef struct InterpOp {
    int kind; /* 0 draw, 1 colour clear, 2 depth clear */
    int delta; /* Index into sIpDeltas, -1 the identity */
    GfxDrawState state;
    int firstVert, numTriangles;
    int16_t rect[4];
    uint8_t rgba[4];
} InterpOp;

static int sIpDump, sIpCheck, sIpValid, sIpDelta = -1, sIpHavePrev, sIpRead;
static InterpOp *sIpOps;
static int sIpNumOps, sIpCapOps;
static GfxVertex *sIpVerts;
static int sIpNumVerts, sIpCapVerts;
static float (*sIpDeltas)[4][4];
static int sIpNumDeltas, sIpCapDeltas;
/*
 * The in-between picture's whole-screen copies (3 MB), taken from the heap only when the 60 Hz picture is on. As
 * static arrays they sat in the 3DS build too (3ds/gfx_ref.c builds this file in as the reference renderer, where
 * getenv is always NULL so the mode is never on): 41de820's executable took 3.5 MB more memory than b2096b8's, the
 * Old 3DS's heap ran out at the first cutscene, textures could not be made and were drawn white (karts white, smoke
 * as squares, missing text), and sending a bug report crashed.
 */
typedef struct IpBuffers {
    uint8_t startColor[MAX_W * H * 4], prev[MAX_W * H * 4], mid[MAX_W * H * 4], real[MAX_W * H * 4];
    float startDepth[MAX_W * H], startDepthF[MAX_W * H], realDepth[MAX_W * H], realDepthF[MAX_W * H];
} IpBuffers;
static IpBuffers *sIpBuf;
#define sIpStartColor (sIpBuf->startColor)
#define sIpPrev (sIpBuf->prev)
#define sIpMid (sIpBuf->mid)
#define sIpStartDepth (sIpBuf->startDepth)
#define sIpStartDepthF (sIpBuf->startDepthF)
static unsigned int sIpStats[6]; /* Frames two pictures, one; moving frames compared, in between; checks, wrong */

static void ip_read(void) {
    if (!sIpRead) {
        const char *e = getenv("DKR_INTERP60");
        sIpMode = e != NULL ? atoi(e) : 0;
        sIpMode = sIpMode == 1 || sIpMode == 2 ? sIpMode : 0;
        e = getenv("DKR_INTERP60_DUMP");
        sIpDump = e != NULL ? atoi(e) : 0;
        e = getenv("DKR_INTERP60_CHECK");
        sIpCheck = e != NULL ? atoi(e) : 0;
        if (sIpMode && (sIpBuf = calloc(1, sizeof(IpBuffers))) == NULL) {
            fprintf(stderr, "60 Hz picture: no memory for its pictures, left off\n");
            sIpMode = 0;
        }
        sIpRead = 1;
    }
}

int gfxb_interp_frame(void) {
    ip_read();
    return sIpMode;
}

static void *ip_grow(void *p, int *cap, int need, size_t size) {
    if (need > *cap) {
        *cap = need * 2 + 64;
        p = realloc(p, (size_t) *cap * size);
        if (p == NULL) {
            fprintf(stderr, "60 Hz picture: out of memory\n");
            exit(1);
        }
    }
    return p;
}

void gfxb_interp_call(void *payload) {
    const GfxInterpCall *c = (const GfxInterpCall *) payload;
    ip_read();
    if (c->kind == GFX_INTERP_END_VALID || c->kind == GFX_INTERP_END_NOT) {
        sIpValid = c->kind == GFX_INTERP_END_VALID;
        return;
    }
    if (c->kind == GFX_INTERP_IDENTITY) {
        sIpDelta = -1;
        return;
    }
    sIpDeltas = ip_grow(sIpDeltas, &sIpCapDeltas, sIpNumDeltas + 1, sizeof(*sIpDeltas));
    memcpy(sIpDeltas[sIpNumDeltas], c->d, sizeof(c->d));
    sIpDelta = sIpNumDeltas++;
    if (sIpCheck) {
        /* The 3DS backend's conversion (gfx_interp_math.h) at two screen widths, and its check. */
        static const float sScales[2] = { 1.0f, 0.8f };
        int k;
        for (k = 0; k < 2; k++) {
            float rows[4][4];
            gfx_interp_to_screen(c->d, sScales[k], rows, sIpCheck == 2);
            int miss = gfx_interp_screen_check(c->d, rows, sScales[k]);
            sIpStats[4]++;
            sIpStats[5] += miss;
            plat_check_report("60 Hz picture backend (host)", miss);
        }
    }
}

void gfxb_interp_check_counts(unsigned int *checked, unsigned int *wrong) {
    *checked = sIpStats[4];
    *wrong = sIpStats[5];
}

/* gfxb_start_frame: the picture the frame starts from, for the in-between picture. */
static void ip_frame_start(void) {
    ip_read();
    sIpNumOps = sIpNumVerts = sIpNumDeltas = 0;
    sIpDelta = -1;
    sIpValid = 0;
    if (sIpMode) {
        memcpy(sIpStartColor, sColor, sizeof(sColor));
        memcpy(sIpStartDepth, sDepth, sizeof(sDepth));
        memcpy(sIpStartDepthF, sDepthF, sizeof(sDepthF));
    }
}

static InterpOp *ip_op(int kind) {
    InterpOp *op;
    sIpOps = ip_grow(sIpOps, &sIpCapOps, sIpNumOps + 1, sizeof(*sIpOps));
    op = &sIpOps[sIpNumOps++];
    memset(op, 0, sizeof(*op));
    op->kind = kind;
    op->delta = sIpDelta;
    return op;
}

static void ip_keep_draw(const GfxDrawState *state, const GfxVertex *verts, int numTriangles) {
    InterpOp *op = ip_op(0);
    op->state = *state;
    op->firstVert = sIpNumVerts;
    op->numTriangles = numTriangles;
    sIpVerts = ip_grow(sIpVerts, &sIpCapVerts, sIpNumVerts + numTriangles * 3, sizeof(*sIpVerts));
    memcpy(&sIpVerts[sIpNumVerts], verts, sizeof(*verts) * numTriangles * 3);
    sIpNumVerts += numTriangles * 3;
}

static void ip_keep_clear(int kind, const int16_t rect[4], uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    InterpOp *op = ip_op(kind);
    memcpy(op->rect, rect, sizeof(op->rect));
    op->rgba[0] = r;
    op->rgba[1] = g;
    op->rgba[2] = b;
    op->rgba[3] = a;
}

/* Mean difference of two pictures (all channels, 0-255), over the rows above the bottom one. */
static double ip_diff(const uint8_t *a, const uint8_t *b) {
    unsigned long long sum = 0;
    int i, n = W * (H - 1) * 4;
    for (i = 0; i < n; i++) {
        if ((i & 3) != 3) {
            sum += (unsigned long long) abs((int) a[i] - (int) b[i]);
        }
    }
    return (double) sum / (W * (H - 1) * 3);
}

/* gfxb_end_frame, before the frame is dumped: the in-between picture, from the kept draws. */
static void ip_frame_end(void) {
#define sReal (sIpBuf->real)
#define sRealDepth (sIpBuf->realDepth)
#define sRealDepthF (sIpBuf->realDepthF)
    int i, t, savedFrag = sFragStats;
    if (!sIpMode) {
        return;
    }
    if (!sIpValid) {
        sIpStats[1]++;
        memcpy(sIpPrev, sColor, sizeof(sColor));
        sIpHavePrev = 1;
        return;
    }
    sIpStats[0]++;
    memcpy(sReal, sColor, sizeof(sColor));
    memcpy(sRealDepth, sDepth, sizeof(sDepth));
    memcpy(sRealDepthF, sDepthF, sizeof(sDepthF));
    memcpy(sColor, sIpStartColor, sizeof(sColor));
    memcpy(sDepth, sIpStartDepth, sizeof(sDepth));
    memcpy(sDepthF, sIpStartDepthF, sizeof(sDepthF));
    sIpReplaying = 1;
    sFragStats = 0;
    for (i = 0; i < sIpNumOps; i++) {
        const InterpOp *op = &sIpOps[i];
        if (op->kind == 1) {
            gfxb_clear_color(op->rect, op->rgba[0], op->rgba[1], op->rgba[2], op->rgba[3]);
        } else if (op->kind == 2) {
            gfxb_clear_depth(op->rect);
        } else {
            GfxVertex *v = &sIpVerts[op->firstVert];
            if (op->delta >= 0 && !gfx_flat_mode(&op->state)) {
                const float(*d)[4] = sIpDeltas[op->delta];
                for (t = 0; t < op->numTriangles * 3; t++) {
                    float x = v[t].x, y = v[t].y, z = v[t].z, w = v[t].w;
                    v[t].x = x * d[0][0] + y * d[1][0] + z * d[2][0] + w * d[3][0];
                    v[t].y = x * d[0][1] + y * d[1][1] + z * d[2][1] + w * d[3][1];
                    v[t].z = x * d[0][2] + y * d[1][2] + z * d[2][2] + w * d[3][2];
                    v[t].w = x * d[0][3] + y * d[1][3] + z * d[2][3] + w * d[3][3];
                }
            }
            gfxb_draw_triangles(&op->state, v, op->numTriangles);
        }
    }
    sFragStats = savedFrag;
    sIpReplaying = 0;
    memcpy(sIpMid, sColor, sizeof(sColor));
    memcpy(sColor, sReal, sizeof(sColor));
    memcpy(sDepth, sRealDepth, sizeof(sDepth));
    memcpy(sDepthF, sRealDepthF, sizeof(sDepthF));
    if (sIpMode == 1 && sIpHavePrev) {
        double pc = ip_diff(sIpPrev, sColor), mp = ip_diff(sIpMid, sIpPrev), mc = ip_diff(sIpMid, sColor);
        if (pc > 1.0) {
            sIpStats[2]++;
            sIpStats[3] += mp < pc && mc < pc;
        }
    }
    if (sIpDump > 0 && sFramesRendered % sIpDump == 0) {
        char path[512];
        snprintf(path, sizeof(path), "%s/interp_%05d_real.png", sDumpDir, sFramesRendered);
        stbi_write_png(path, W, H, 4, sColor, W * 4);
        snprintf(path, sizeof(path), "%s/interp_%05d_mid.png", sDumpDir, sFramesRendered);
        stbi_write_png(path, W, H, 4, sIpMid, W * 4);
    }
    memcpy(sIpPrev, sColor, sizeof(sColor));
    sIpHavePrev = 1;
    if (sFramesRendered % 300 == 0) {
        plat_log("60 Hz picture host check: %u frames as two pictures, %u as one; %u of %u moving frames have the "
                 "in-between picture between its neighbours",
                 sIpStats[0], sIpStats[1], sIpStats[3], sIpStats[2]);
        if (sIpCheck) {
            plat_log("60 Hz picture backend check (host): %u deltas checked, %u wrong", sIpStats[4], sIpStats[5]);
        }
    }
}
