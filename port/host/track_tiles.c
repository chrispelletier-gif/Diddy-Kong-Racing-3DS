/*
 * DKR_TRACK_TILES_COUNT=1 (host only, Whale Bay cost finder step C, proposals/3ds-whale-bay-cost-finder-plan.md;
 * P70 C in proposals/3ds-old3ds-untried-gains-p70.md): would cutting the native track's batches into smaller tiles,
 * each with its own box, keep more of the track off the CPU path?
 *
 * On the 3DS each native track batch (gfx_rdp.c native_track) gets one box test (gfx_c3d.c gfxb_model_check): a box
 * wholly inside the guard band is drawn by the GPU's vertex maths, one wholly beyond a side of it is left out, and
 * one crossing it (or reaching behind the camera) is left to the CPU path: the walk transforms every vertex and trims
 * the triangles to the band. Big ground batches near the camera nearly always cross. This counts, for each batch the
 * walk draws through the table, the triangles each verdict gives today (the batch's own box) and with the batch cut
 * into spatial tiles of at most 32 and at most 64 triangles (a median split along the longest axis of the triangles'
 * centres, each tile's box from its own vertices). Nothing is drawn differently.
 *
 * The test is the 3DS's (outside_band_of): |x| <= bandX * w and |y| <= bandY * w, w > 0. Step C2 (Gemini's question
 * on the band): each count is made with today's band (gfx_c3d.c band_for, 1000 px from the target's corner and at most
 * GUARD_BAND 2.0: on the bench's 800x240 target 1.5 across, 2.0 down) and with the 2.0 cap removed (1.5 across, 7.33
 * down), with and without tiles. The host renderer's own check (gfx_soft.c) only plays a band with DKR_HOST_BAND, so
 * this file does it itself.
 *
 * Logged per level ("track tiles" lines) every 600 counted frames and when the level changes: the CPU-path share of
 * the track kind's triangles today and with each tile size, the left-out share, and the verdict against the stop line
 * (tiles must cut the CPU-path share by a third or more, else P70 C is dropped). See-through batches are counted on
 * their own line. Batches the walk keeps (not in the table: scrolled in place, too big, a flat matrix) are counted
 * apart: tiles can't help them.
 *
 * Sum check (rule K6): every frame each batch's tiles' triangles must add up to the batch's; "tiles sum check" in the
 * line says how many batch draws differed (0 wrong). DKR_TRACK_TILES_COUNT=2 breaks it on purpose: the first batch
 * of 2 triangles or more that is tiled loses one triangle from its first 32-tile, so the check must say WRONG.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "plat/plat.h"

/* The plan's tiles (32, 64), then finer ones for the record: the game's batches hold at most 16 triangles (one
 * triangle command, gSPPolygon's limit), so 32 and 64 never cut one; 8 and 1 (a box a triangle) are the upper bound. */
#define TT_SIZES 4
static const int sTileTris[TT_SIZES] = { 32, 64, 8, 1 };
/* The two bands (step C2): today's (gfx_c3d.c band_for, capped at GUARD_BAND 2.0) and the cap removed (the 1000 px
 * rule only), for the Old 3DS bench's target: 800 across with anti-aliasing 2x (the bench's BENCH_AA), 400 without
 * (DKR_TRACK_TILES_TARGET=400); 240 the other way. Clip x runs across the screen. */
enum { TT_BAND_TODAY, TT_BAND_NOCAP, TT_BANDS };
static float sBandX[TT_BANDS], sBandY[TT_BANDS];
static float band_for(int pixels, int capped) {
    float band = 2.0f * 1000.0f / (float) pixels - 1.0f;
    return capped && band > 2.0f ? 2.0f : band;
}

typedef struct {
    short x, y, z;
    unsigned char r, g, b, a;
} TtVertex; /* structs.h Vertex */

typedef struct {
    unsigned char flags, vi0, vi1, vi2;
    unsigned int uv[3];
} TtTriangle; /* structs.h Triangle */

typedef struct {
    short boxMin[3], boxMax[3];
    int numTris;
} TtTile;

typedef struct {
    const void *key; /* The batch's triangles; NULL: free */
    int numTris;
    int numTiles[TT_SIZES];
    TtTile *tiles[TT_SIZES];
} TtBatch;

enum { TT_CPU, TT_GPU, TT_HIDDEN, TT_VERDICTS };
typedef struct {
    unsigned long long frames, batches, tris, walkBatches, walkTris;
    unsigned long long today[TT_VERDICTS], todayBatches[TT_VERDICTS];
    unsigned long long tiled[TT_BANDS][TT_SIZES + 1][TT_VERDICTS]; /* [band][0 whole batch, 1.. tiles][verdict] */
    unsigned long long sumWrong;
    unsigned long long over32, over64; /* Batch draws with more triangles than a tile (the only ones tiles can cut) */
    int maxTris;
} TtSums;

#define TT_TABLE 8192 /* A power of two, more than gfx_rdp.c's TRACK_TABLE_SIZE */
static TtBatch sTable[TT_TABLE];
static int sOn = -1, sBreak, sBroken;
static unsigned int sLoads = ~0u;
static int sLevel = -1, sLevelSeen = -1;
static TtSums sSums[2]; /* 0: the track kind (opaque), 1: see-through */
static unsigned long long sFramesLogged;
volatile int gPortTtcLevel = -1; /* tracks.c: the course drawn (settings courseId) */

int port_ttc_on(void) {
    if (sOn < 0) {
        const char *e = plat_getenv("DKR_TRACK_TILES_COUNT");
        sOn = e != NULL ? atoi(e) : 0;
        sBreak = sOn == 2;
        {
            const char *t = plat_getenv("DKR_TRACK_TILES_TARGET");
            int across = t != NULL && atoi(t) > 0 ? atoi(t) : 800, b;
            for (b = 0; b < TT_BANDS; b++) {
                sBandX[b] = band_for(across, b == TT_BAND_TODAY);
                sBandY[b] = band_for(240, b == TT_BAND_TODAY);
            }
        }
        if (sOn) {
            plat_log("track tiles count: on (tiles of %d, %d, %d and %d triangles; band today %.2f x %.2f, cap removed %.2f x "
                     "%.2f%s)", sTileTris[0], sTileTris[1], sTileTris[2], sTileTris[3], sBandX[0], sBandY[0], sBandX[1], sBandY[1],
                     sBreak ? "; sum check broken on purpose (DKR_TRACK_TILES_COUNT=2)" : "");
        }
    }
    return sOn > 0;
}

static int verdict_of(const float m[4][4], const short boxMin[3], const short boxMax[3], int band) {
    int all = ~0, any = 0, i;
    for (i = 0; i < 8; i++) {
        float x = (i & 1) ? boxMax[0] : boxMin[0], y = (i & 2) ? boxMax[1] : boxMin[1], z = (i & 4) ? boxMax[2] : boxMin[2];
        float cx = x * m[0][0] + y * m[1][0] + z * m[2][0] + m[3][0];
        float cy = x * m[0][1] + y * m[1][1] + z * m[2][1] + m[3][1];
        float cw = x * m[0][3] + y * m[1][3] + z * m[2][3] + m[3][3];
        float gx = sBandX[band] * cw, gy = sBandY[band] * cw;
        int out = (cx > gx) | ((-cx > gx) << 1) | ((cy > gy) << 2) | ((-cy > gy) << 3) | (cw <= 0.0f ? 16 : 0);
        all &= out;
        any |= out;
    }
    return (all & 15) ? TT_HIDDEN : any ? TT_CPU : TT_GPU;
}

/* The median split: triangle indices sorted by their centre on one axis. */
static const TtVertex *sSortVerts;
static const TtTriangle *sSortTris;
static int sSortAxis;
static float centre(int t, int axis) {
    const TtTriangle *tr = &sSortTris[t];
    const short *a = &sSortVerts[tr->vi0].x, *b = &sSortVerts[tr->vi1].x, *c = &sSortVerts[tr->vi2].x;
    return (float) a[axis] + (float) b[axis] + (float) c[axis];
}
static int by_centre(const void *pa, const void *pb) {
    float a = centre(*(const int *) pa, sSortAxis), b = centre(*(const int *) pb, sSortAxis);
    return a < b ? -1 : a > b;
}

static void tile_split(int *idx, int n, int maxTris, TtTile *out, int *numOut) {
    int i, k;
    if (n <= maxTris) {
        TtTile *t = &out[(*numOut)++];
        t->numTris = n;
        for (k = 0; k < 3; k++) {
            t->boxMin[k] = 32767;
            t->boxMax[k] = -32768;
        }
        for (i = 0; i < n; i++) {
            const TtTriangle *tr = &sSortTris[idx[i]];
            const TtVertex *v[3] = { &sSortVerts[tr->vi0], &sSortVerts[tr->vi1], &sSortVerts[tr->vi2] };
            int j;
            for (j = 0; j < 3; j++) {
                const short *p = &v[j]->x;
                for (k = 0; k < 3; k++) {
                    t->boxMin[k] = p[k] < t->boxMin[k] ? p[k] : t->boxMin[k];
                    t->boxMax[k] = p[k] > t->boxMax[k] ? p[k] : t->boxMax[k];
                }
            }
        }
        return;
    }
    {
        float lo[3] = { 1e30f, 1e30f, 1e30f }, hi[3] = { -1e30f, -1e30f, -1e30f };
        int axis = 0, half;
        for (i = 0; i < n; i++) {
            for (k = 0; k < 3; k++) {
                float c = centre(idx[i], k);
                lo[k] = c < lo[k] ? c : lo[k];
                hi[k] = c > hi[k] ? c : hi[k];
            }
        }
        for (k = 1; k < 3; k++) {
            axis = hi[k] - lo[k] > hi[axis] - lo[axis] ? k : axis;
        }
        sSortAxis = axis;
        qsort(idx, (size_t) n, sizeof(int), by_centre);
        half = n / 2;
        tile_split(idx, half, maxTris, out, numOut);
        tile_split(idx + half, n - half, maxTris, out, numOut);
    }
}

static TtBatch *batch_for(const void *tris, int numTris, const void *verts, int numVerts) {
    unsigned int h = (unsigned int) (((size_t) tris >> 4) * 2654435761u) & (TT_TABLE - 1);
    int probe, s, i;
    TtBatch *b = NULL;
    for (probe = 0; probe < 64; probe++) {
        TtBatch *e = &sTable[(h + probe) & (TT_TABLE - 1)];
        if (e->key == tris && e->numTris == numTris) {
            return e;
        }
        if (e->key == NULL) {
            b = e;
            break;
        }
    }
    if (b == NULL) {
        return NULL;
    }
    b->key = tris;
    b->numTris = numTris;
    sSortVerts = (const TtVertex *) verts;
    sSortTris = (const TtTriangle *) tris;
    (void) numVerts;
    for (s = 0; s < TT_SIZES; s++) {
        int *idx = malloc(sizeof(int) * (size_t) numTris);
        b->tiles[s] = malloc(sizeof(TtTile) * (size_t) numTris); /* (at most one tile a triangle) */
        b->numTiles[s] = 0;
        for (i = 0; i < numTris; i++) {
            idx[i] = i;
        }
        tile_split(idx, numTris, sTileTris[s], b->tiles[s], &b->numTiles[s]);
        free(idx);
    }
    if (sBreak && !sBroken && numTris >= 2) {
        sBroken = 1; /* K6: one triangle dropped from one tile, once */
        b->tiles[0][0].numTris--;
    }
    return b;
}

static void table_clear(void) {
    int i, s;
    for (i = 0; i < TT_TABLE; i++) {
        for (s = 0; s < TT_SIZES; s++) {
            free(sTable[i].tiles[s]);
        }
    }
    memset(sTable, 0, sizeof(sTable));
}

static double pct(unsigned long long part, unsigned long long all) {
    return all ? 100.0 * (double) part / (double) all : 0.0;
}

static void log_sums(const char *when) {
    static const char *const kinds[2] = { "track", "see-through" };
    int k, s;
    for (k = 0; k < 2; k++) {
        const TtSums *t = &sSums[k];
        double today = pct(t->tiled[TT_BAND_TODAY][0][TT_CPU], t->tris), tiles = today, nocap, both;
        char line[640];
        int at = 0;
        if (t->batches == 0 && t->walkBatches == 0) {
            continue;
        }
        for (s = 1; s <= TT_SIZES; s++) {
            double share = pct(t->tiled[TT_BAND_TODAY][s][TT_CPU], t->tris);
            tiles = s <= 2 && share < tiles ? share : tiles; // (the stop line takes the plan's 32 and 64 only)
            at += snprintf(line + at, sizeof(line) - (size_t) at, " tiles of %d %.1f%% (left out %.1f%%),",
                           sTileTris[s - 1], share, pct(t->tiled[TT_BAND_TODAY][s][TT_HIDDEN], t->tris));
        }
        nocap = pct(t->tiled[TT_BAND_NOCAP][0][TT_CPU], t->tris);
        both = nocap;
        at += snprintf(line + at, sizeof(line) - (size_t) at, " cap removed %.1f%%,", nocap);
        for (s = 1; s <= TT_SIZES; s++) {
            double share = pct(t->tiled[TT_BAND_NOCAP][s][TT_CPU], t->tris);
            both = s <= 2 && share < both ? share : both;
            at += snprintf(line + at, sizeof(line) - (size_t) at, " cap removed + tiles of %d %.1f%%,",
                           sTileTris[s - 1], share);
        }
        plat_log("track tiles (%s, level %d, %s, %llu frames): %.0f tris a frame; CPU-path share today %.1f%% (%.1f%% "
                 "of batches, left out %.1f%%);%s walk-kept %.0f tris a frame (%llu batch draws); tiles sum check %llu "
                 "wrong%s",
                 kinds[k], sLevelSeen, when, (unsigned long long) t->frames,
                 t->frames ? (double) t->tris / (double) t->frames : 0.0, today, pct(t->todayBatches[TT_CPU], t->batches),
                 pct(t->today[TT_HIDDEN], t->tris), line,
                 t->frames ? (double) t->walkTris / (double) t->frames : 0.0, t->walkBatches, t->sumWrong,
                 t->sumWrong ? " WRONG" : "");
        plat_log("track tiles (%s, level %d): %.1f batch draws a frame, %.1f tris a batch, largest %d; batch draws over "
                 "32 tris %.1f%%, over 64 %.1f%%",
                 kinds[k], sLevelSeen, t->frames ? (double) t->batches / (double) t->frames : 0.0,
                 t->batches ? (double) t->tris / (double) t->batches : 0.0, t->maxTris, pct(t->over32, t->batches),
                 pct(t->over64, t->batches));
        plat_log("track tiles (%s, level %d) stop lines (CPU share cut by a third; tiles of 32/64 only): tiles %s, cap removed %s, both %s",
                 kinds[k], sLevelSeen,
                 today <= 0.0 ? "-" : tiles <= today * 2.0 / 3.0 ? "PASSED" : "missed",
                 today <= 0.0 ? "-" : nocap <= today * 2.0 / 3.0 ? "PASSED" : "missed",
                 today <= 0.0 ? "-" : both <= today * 2.0 / 3.0 ? "PASSED" : "missed");
        if (t->sumWrong) {
            plat_log("track tiles: sum check WRONG%s", sBreak ? " (broken on purpose, DKR_TRACK_TILES_COUNT=2)" : "");
        }
    }
}

/* The walk's frame start (gfx_rdp.c track_frame_start): a new level clears the table and logs the last one. */
void port_ttc_frame(unsigned int levelLoads) {
    if (!port_ttc_on()) {
        return;
    }
    if (levelLoads != sLoads) {
        if (sLevelSeen >= 0 && sSums[0].frames > 0) {
            log_sums("level total");
        }
        sLoads = levelLoads;
        table_clear();
        memset(sSums, 0, sizeof(sSums));
        sFramesLogged = 0;
        sLevelSeen = gPortTtcLevel;
    }
    sLevel = gPortTtcLevel;
    sSums[0].frames++;
    sSums[1].frames++;
    if (sSums[0].frames - sFramesLogged >= 600) {
        sFramesLogged = sSums[0].frames;
        log_sums("so far");
    }
}

/* A native track batch's box test (gfx_rdp.c native_track; seeThrough: the see-through kind). */
void port_ttc_batch(int seeThrough, const void *tris, int numTris, const void *verts, int numVerts, const float m[4][4],
                    const short boxMin[3], const short boxMax[3]) {
    TtSums *t = &sSums[seeThrough ? 1 : 0];
    TtBatch *b;
    int v, s, i, band;
    if (!port_ttc_on()) {
        return;
    }
    v = verdict_of(m, boxMin, boxMax, TT_BAND_TODAY);
    t->batches++;
    t->tris += (unsigned long long) numTris;
    t->today[v] += (unsigned long long) numTris;
    t->todayBatches[v]++;
    t->over32 += numTris > 32;
    t->over64 += numTris > 64;
    t->maxTris = numTris > t->maxTris ? numTris : t->maxTris;
    b = batch_for(tris, numTris, verts, numVerts);
    for (band = 0; band < TT_BANDS; band++) {
        // (A box wholly beyond today's band is off the screen: it stays left out with the wider band too, else the
        // cap removed would move it to the CPU path)
        int bv = band == TT_BAND_TODAY || v == TT_HIDDEN ? v : verdict_of(m, boxMin, boxMax, band);
        t->tiled[band][0][bv] += (unsigned long long) numTris;
        for (s = 0; s < TT_SIZES; s++) {
            int sum = 0;
            if (b == NULL) {
                t->tiled[band][s + 1][bv] += (unsigned long long) numTris; /* (table full: counted whole) */
                continue;
            }
            for (i = 0; i < b->numTiles[s]; i++) {
                const TtTile *tile = &b->tiles[s][i];
                /* A box the band leaves out wholly or takes wholly leaves out or takes every tile in it */
                int tv = bv == TT_CPU ? verdict_of(m, tile->boxMin, tile->boxMax, band) : bv;
                if (tv == TT_CPU && band != TT_BAND_TODAY &&
                    verdict_of(m, tile->boxMin, tile->boxMax, TT_BAND_TODAY) == TT_HIDDEN) {
                    tv = TT_HIDDEN; // (as above, for the tile)
                }
                t->tiled[band][s + 1][tv] += (unsigned long long) tile->numTris;
                sum += tile->numTris;
            }
            if (band == TT_BAND_TODAY && sum != numTris) {
                t->sumWrong++;
            }
        }
    }
}

/* A track batch the walk draws itself (not in the native track's table). */
void port_ttc_walk_kept(int seeThrough, int numTris) {
    TtSums *t = &sSums[seeThrough ? 1 : 0];
    if (!port_ttc_on()) {
        return;
    }
    t->walkBatches++;
    t->walkTris += (unsigned long long) numTris;
}
