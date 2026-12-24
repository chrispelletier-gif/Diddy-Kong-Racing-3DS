/*
 * Graphics upgrades, the two big ones (P92, proposals/3ds-n3ds-big-graphics-p92.md; New 3DS only, each off by
 * default). Included by gfx_rdp.c after gx_fx.inc, whose helpers it uses.
 *
 * G27 sun shadows (DKR_GX_SUN_SHADOWS, Picture row "Sun shadows"):
 *  - The level's own shadows are worked out once, when a level is first drawn (gx_sun_bake): its triangles are drawn
 *    from above into a height map, the sun's light is swept across it, and what is left is a 1024 x 1024 shadow
 *    picture of the level seen from above. Each frame, the track's ground triangles that lie in shadow are drawn once
 *    more with that picture, dark and see-through, on top of the ground (gx_sun_receivers). Only the highest surface
 *    at a place gets them: under a roof or a bridge the ground is as the game drew it.
 *  - Racers and objects: what the game draws for one of them is gathered, and its outline as the sun sees it (the
 *    convex outline of its corners) is laid on the ground the game's own round shadow lies on, in place of that round
 *    shadow. A standing sprite (a tree) is turned to the sun and laid down with its own texture. In the level's shade
 *    and under roofs the game's round shadow stays.
 *  Nothing is asked of the GPU but ordinary see-through draws and one texture.
 *
 * G26 mirror water (DKR_GX_MIRROR, Picture row "Mirror water"): further down.
 *
 * Both need every corner's place in the world, so while one is on the walk draws through the CPU batch only (the
 * fast paths step aside as on an audited frame) and a batch ends at every tag, so a batch is one kind and
 * one object.
 */
#define GXB_MAP 1024          /* The shadow picture's side, texels */
#define GXB_HMAP 512          /* The kept height map's */
#define GXB_ANY 128           /* The "any shadow near here" map's */
#define GXB_TRIS 3072         /* Ground shadow triangles a frame */
#define GXB_ROOFED 256        /* and of those, the ones partly under a roof (a tunnel's mouth) */
#define GXB_GROUPS 64         /* Racers and objects with an outline a frame */
#define GXB_HULL 20           /* Corners of an outline */
#define GXB_BLOBS 48          /* The game's round shadows a frame */
#define GXB_TREES 48          /* Standing sprites a frame */
#define GXB_POINTS 640        /* Corners gathered for one object before its outline is reduced */
#define GXB_MARGIN 14.0f      /* World units a corner may lie under the highest surface and still be on it */
#define GXB_STRENGTH 105      /* A shadow's alpha (0.41: what is left of the light is about 0.6) */
#define GXB_SHADOW_RGB 0x000C1C38u /* 0xBBGGRR: a dark warm brown. (Blue or black turned yellow sand olive.) */

s32 level_id(void);

typedef struct GxSunBlob {
    float c[3], n[3], r;
    s32 real; // The game's round shadow was left out: the outline takes its place
} GxSunBlob;
typedef struct GxSunGroup {
    float hull[GXB_HULL][2]; // On the plane y = 0, along the sun's rays
    s32 n;
    float c[3];              // The object's middle
} GxSunGroup;
typedef struct GxSunTree {
    GfxVertex v[4];
    u16 idx[6];
    GfxTexture *tex;
} GxSunTree;

/* (On the heap, with the rest of the working memory below, from the first frame one of the two is on: gx_big_alloc.
 * Nothing of it is in an Old 3DS's memory.) */
static struct GxSun {
    u32 *img;       // The shadow picture as it is uploaded (LA4: alpha the shadow, in steps of 17)
    s16 *h;         // The surface a place must reach to be open to the sky (gx_sun_bake), GXB_HMAP square
    u8 *any;        // The most shadow in each block of 8 x 8 texels
    float x0, z0, scale; // Texel = (world - origin) * scale
    float sun[3];   // Unit vector towards the sun
    const void *key;
    u32 sig;
    GfxTexture tex;
    s32 made;       // 1 baked, -1 no memory
    GfxVertex *verts; // This frame's ground shadow triangles (GXB_TRIS * 3), then the roofed ones (GXB_ROOFED * 3)
    s32 roofed;
    s32 tris;
    GxSunBlob blobs[GXB_BLOBS];
    s32 numBlobs;
    GxSunGroup groups[GXB_GROUPS];
    s32 numGroups;
    GxSunTree trees[GXB_TREES];
    s32 numTrees;
    float pts[GXB_POINTS][2];
    s32 numPts, batches;
    s32 through;      // The last batch was water or another see-through piece of the track
    float sum[3], minY, maxY;
    s32 sumN;
    GxSunTree first;  // The object's first batch, when it may be a standing sprite
    float firstW[4][3];
    s32 firstOk;
    short scissor[4];
    GfxDrawState fog; // A fogged track batch's state this frame (fogEnabled 0: none)
    u32 stats[8];   // Frames; ground triangles; dropped for room; outlines; trees; round shadows left out; kept; bakes
} *sSunP;
#define sSun (*sSunP)
static s32 sGxSunOn, sGxSunCheck;
static u32 sGxSunChecked, sGxSunWrong;

/* Shared by both: the camera's matrix this frame, as the batch's corners have it (the viewport folded in). */
static float sGxbVP[4][4], sGxbGame[4][4];
static double sGxbInvD[4][4];
static float sGxbInv[4][4];
static Viewport sGxbViewport;
static s32 sGxbVpOk;
static float (*sGxbWorld)[3];  // The batch's corners in the world, MAX_BATCH_VERTICES (gx_big_world)
static GfxVertex *sGxbV;       // A pass's corners before they are drawn, GFX_MAX_BATCH_VERTICES
static float (*sGxbHull)[2];   // gx_sun_hull's working room, GXB_POINTS * 2 + 2
static s32 sGxbMade;           // 1 the working memory is there, -1 there was none

static COLD NOINLINE s32 gx_big_alloc(void) {
    if (sGxbMade == 0) {
        sSunP = plat_malloc(sizeof(*sSunP));
        sGxbWorld = plat_malloc(MAX_BATCH_VERTICES * sizeof(*sGxbWorld));
        sGxbV = plat_malloc(GFX_MAX_BATCH_VERTICES * sizeof(*sGxbV));
        sGxbHull = plat_malloc((GXB_POINTS * 2 + 2) * sizeof(*sGxbHull));
        sGxbMade = sSunP != NULL && sGxbWorld != NULL && sGxbV != NULL && sGxbHull != NULL ? 1 : -1;
        if (sGxbMade > 0) {
            __builtin_memset(sSunP, 0, sizeof(*sSunP));
        } else {
            plat_log("gx sun shadows, mirror water: no memory; off");
        }
    }
    return sGxbMade > 0;
}
static s32 sGxbWorldGen = -1;
static const u16 sGxbIdentity[GFX_MAX_BATCH_TRIANGLES * 3] = {
#define I4(n) (n), (n) + 1, (n) + 2, (n) + 3
#define I16(n) I4(n), I4((n) + 4), I4((n) + 8), I4((n) + 12)
#define I64(n) I16(n), I16((n) + 16), I16((n) + 32), I16((n) + 48)
#define I256(n) I64(n), I64((n) + 64), I64((n) + 128), I64((n) + 192)
    I256(0), I256(256), I256(512)
#undef I4
#undef I16
#undef I64
#undef I256
};


/* At the frame's first track batch: matrix 0 is the camera's alone (F3DDKR keeps the models' own, already multiplied
 * by it, in the others), and the track is drawn in world space. */
static NOINLINE void gx_big_vp(void) {
    float(*m)[4] = g.matrices[0];
    Viewport vp;
    s32 i;
    if (m[0][3] == 0.0f && m[1][3] == 0.0f && m[2][3] == 0.0f) {
        return;
    }
    viewport_init(&vp);
    __builtin_memcpy(sGxbGame, m, sizeof(sGxbGame));
    sGxbViewport = vp;
    for (i = 0; i < 4; i++) {
        sGxbVP[i][0] = m[i][0] * vp.scaleX + m[i][3] * vp.transX;
        sGxbVP[i][1] = m[i][1] * vp.scaleY + m[i][3] * vp.transY;
        sGxbVP[i][2] = m[i][2];
        sGxbVP[i][3] = m[i][3];
    }
    if (UNLIKELY(sGxSunCheck == 2)) {
        sGxbVP[3][0] = sGxbVP[3][1] = sGxbVP[3][2] = 0.0f; // Broken on purpose (K6): the matrix's offset left out
    }
    sGxbVpOk = gx_invert4(sGxbVP, sGxbInvD);
    if (sGxbVpOk) {
        s32 j;
        for (i = 0; i < 4; i++) {
            for (j = 0; j < 4; j++) {
                sGxbInv[i][j] = (float) sGxbInvD[i][j];
            }
        }
    }
}

/* The batch's corners in the world (once a batch). */
static void gx_big_world(void) {
    s32 i, j;
    if (sGxbWorldGen == (s32) sBatchGeneration) {
        return;
    }
    sGxbWorldGen = (s32) sBatchGeneration;
    for (i = 0; i < sBatchVertices; i++) {
        const GfxVertex *v = &sBatchVerts[i];
        double p[4], q;
        for (j = 0; j < 4; j++) {
            p[j] = v->x * sGxbInvD[0][j] + v->y * sGxbInvD[1][j] + v->z * sGxbInvD[2][j] + v->w * sGxbInvD[3][j];
        }
        q = __builtin_fabs(p[3]) > 1e-30 ? 1.0 / p[3] : 0.0;
        sGxbWorld[i][0] = (float) (p[0] * q);
        sGxbWorld[i][1] = (float) (p[1] * q);
        sGxbWorld[i][2] = (float) (p[2] * q);
    }
}

static inline void gx_big_clip(const float p[3], GfxVertex *v) {
    v->x = p[0] * sGxbVP[0][0] + p[1] * sGxbVP[1][0] + p[2] * sGxbVP[2][0] + sGxbVP[3][0];
    v->y = p[0] * sGxbVP[0][1] + p[1] * sGxbVP[1][1] + p[2] * sGxbVP[2][1] + sGxbVP[3][1];
    v->z = p[0] * sGxbVP[0][2] + p[1] * sGxbVP[1][2] + p[2] * sGxbVP[2][2] + sGxbVP[3][2];
    v->w = p[0] * sGxbVP[0][3] + p[1] * sGxbVP[1][3] + p[2] * sGxbVP[2][3] + sGxbVP[3][3];
}

/******************************** Sun shadows: the bake ********************************/

extern LevelModel *get_current_level_model(void);
extern Vec3f gLensFlarePos;
extern Object *gLensFlare;

/* A triangle seen from above into a height map (the highest wins): the texels whose middles it covers, with a small
 * skirt, and its three edges as lines, so a wall seen edge-on is still a row of texels as high as its top. */
static void gx_sun_raster(s16 *map, const float (*p)[3]) {
    const s32 N = GXB_MAP;
    float x[3], z[3], area;
    s32 k, minX, maxX, minZ, maxZ, ix, iz;
    for (k = 0; k < 3; k++) {
        x[k] = (p[k][0] - sSun.x0) * sSun.scale;
        z[k] = (p[k][2] - sSun.z0) * sSun.scale;
    }
    for (k = 0; k < 3; k++) {
        s32 j = k == 2 ? 0 : k + 1, steps, s;
        float dx = x[j] - x[k], dz = z[j] - z[k], len = __builtin_fabsf(dx) > __builtin_fabsf(dz) ? dx : dz;
        steps = (s32) __builtin_fabsf(len) + 1;
        for (s = 0; s <= steps; s++) {
            float t = (float) s / (float) steps, y = p[k][1] + (p[j][1] - p[k][1]) * t;
            ix = (s32) (x[k] + dx * t);
            iz = (s32) (z[k] + dz * t);
            if (ix >= 0 && iz >= 0 && ix < N && iz < N && y > map[iz * N + ix]) {
                map[iz * N + ix] = (s16) y;
            }
        }
    }
    area = (x[1] - x[0]) * (z[2] - z[0]) - (x[2] - x[0]) * (z[1] - z[0]);
    if (__builtin_fabsf(area) < 0.25f) {
        return;
    }
    minX = (s32) MIN(x[0], MIN(x[1], x[2]));
    maxX = (s32) MAX(x[0], MAX(x[1], x[2])) + 1;
    minZ = (s32) MIN(z[0], MIN(z[1], z[2]));
    maxZ = (s32) MAX(z[0], MAX(z[1], z[2])) + 1;
    minX = MAX(minX, 0);
    minZ = MAX(minZ, 0);
    maxX = MIN(maxX, N);
    maxZ = MIN(maxZ, N);
    area = 1.0f / area;
    for (iz = minZ; iz < maxZ; iz++) {
        for (ix = minX; ix < maxX; ix++) {
            float px = ix + 0.5f, pz = iz + 0.5f;
            float w0 = ((x[1] - px) * (z[2] - pz) - (x[2] - px) * (z[1] - pz)) * area;
            float w1 = ((x[2] - px) * (z[0] - pz) - (x[0] - px) * (z[2] - pz)) * area;
            float w2 = 1.0f - w0 - w1, y;
            if (w0 < -0.02f || w1 < -0.02f || w2 < -0.02f) {
                continue;
            }
            y = w0 * p[0][1] + w1 * p[1][1] + w2 * p[2][1];
            if (y > map[iz * N + ix]) {
                map[iz * N + ix] = (s16) y;
            }
        }
    }
}

/* The level's triangles: pass 0 measures them, pass 1 draws them into the two height maps. Hidden batches (collision
 * only) are nothing; water and see-through batches cast nothing but are surfaces. */
static s32 gx_sun_level(LevelModel *lm, s32 pass, s16 *cast, s16 *all, float *bounds) {
    s32 s, b, t, k, n = 0;
    for (s = 0; s < lm->numberOfSegments; s++) {
        LevelModelSegment *seg = &lm->segments[s];
        for (b = 0; b < seg->numberOfBatches; b++) {
            TriangleBatchInfo *bi = &seg->batches[b];
            Vertex *v = &seg->vertices[bi->verticesOffset];
            s32 t1 = seg->batches[b + 1].facesOffset;
            s32 casts = b < seg->numberofOpaqueBatches && !(bi->flags & ((1 << 13) | (1 << 2)));
            if (bi->flags & 0x100) {
                continue;
            }
            for (t = bi->facesOffset; t < t1; t++) {
                Triangle *tri = &seg->triangles[t];
                const u8 vi[3] = { tri->vi0, tri->vi1, tri->vi2 };
                float p[3][3];
                for (k = 0; k < 3; k++) {
                    p[k][0] = v[vi[k]].x;
                    p[k][1] = v[vi[k]].y;
                    p[k][2] = v[vi[k]].z;
                }
                n++;
                if (pass == 0) {
                    // (The picture covers what casts shadows: a sea reaching far out would thin its texels)
                    for (k = 0; k < 3 && casts; k++) {
                        bounds[0] = MIN(bounds[0], p[k][0]);
                        bounds[1] = MIN(bounds[1], p[k][2]);
                        bounds[2] = MAX(bounds[2], p[k][0]);
                        bounds[3] = MAX(bounds[3], p[k][2]);
                    }
                } else {
                    gx_sun_raster(all, p);
                    if (casts) {
                        gx_sun_raster(cast, p);
                    }
                }
            }
        }
    }
    return n;
}

/* What tells one loaded level from another at the same address. */
static u32 gx_sun_sig(LevelModel *lm) {
    u32 sig = (u32) lm->numberOfSegments * 2654435761u;
    s32 s, k;
    for (s = 0; s < lm->numberOfSegments; s++) {
        LevelModelSegment *seg = &lm->segments[s];
        sig = sig * 31u + (u32) seg->numberOfTriangles + ((u32) seg->numberOfVertices << 12);
        for (k = 0; k < seg->numberOfVertices && k < 4; k++) {
            sig = sig * 31u + (u32) (u16) seg->vertices[k].x + ((u32) (u16) seg->vertices[k].z << 16);
        }
    }
    sig ^= gLensFlare != NULL ? (u32) (s32) gLensFlarePos.x * 7u + (u32) (s32) gLensFlarePos.z : 0x5u;
    return sig;
}

static COLD NOINLINE void gx_sun_bake(LevelModel *lm) {
    const s32 N = GXB_MAP;
    float bounds[4] = { 1e30f, 1e30f, -1e30f, -1e30f }, ext, hl, dx, dz, slope, drop, bias;
    s16 *cast, *all;
    u8 *a, *row;
    s32 tris, i, x, z, major, dir, m0, pass;
    sSun.key = lm;
    sSun.sig = gx_sun_sig(lm);
    if (sSun.made < 0) {
        return;
    }
    if (sSun.img == NULL) {
        sSun.img = plat_malloc((u32) N * N * 4);
        sSun.h = plat_malloc(GXB_HMAP * GXB_HMAP * sizeof(s16));
        sSun.any = plat_malloc(GXB_ANY * GXB_ANY);
        sSun.verts = plat_malloc((GXB_TRIS + GXB_ROOFED) * 3 * sizeof(GfxVertex));
    }
    cast = plat_malloc((u32) N * N * sizeof(s16));
    all = plat_malloc((u32) N * N * sizeof(s16));
    a = plat_malloc((u32) N * N + (u32) N);
    if (sSun.img == NULL || sSun.h == NULL || sSun.any == NULL || sSun.verts == NULL || cast == NULL || all == NULL ||
        a == NULL) {
        plat_free(cast);
        plat_free(all);
        plat_free(a);
        sSun.made = -1;
        plat_log("gx sun shadows: no memory for the level's shadow picture; off");
        return;
    }
    // The sun: the level's lens flare when it has one (never lower than 50 degrees: longer shadows smear), else a
    // high afternoon sun.
    sSun.sun[0] = 0.48f;
    sSun.sun[1] = 0.767f;
    sSun.sun[2] = 0.426f;
    if (gLensFlare != NULL) {
        float fx = gLensFlarePos.x, fy = gLensFlarePos.y, fz = gLensFlarePos.z;
        float len = __builtin_sqrtf(fx * fx + fy * fy + fz * fz), h;
        if (len > 1e-3f) {
            fx /= len;
            fy /= len;
            fz /= len;
            h = __builtin_sqrtf(fx * fx + fz * fz);
            if (fy < 0.76f && h > 1e-3f) {
                fy = 0.76f;
                fx *= 0.65f / h;
                fz *= 0.65f / h;
            }
            if (h > 1e-3f) {
                sSun.sun[0] = fx;
                sSun.sun[1] = fy;
                sSun.sun[2] = fz;
            }
        }
    }
    tris = gx_sun_level(lm, 0, NULL, NULL, bounds);
    ext = MAX(bounds[2] - bounds[0], bounds[3] - bounds[1]) + 400.0f;
    sSun.x0 = bounds[0] - 200.0f;
    sSun.z0 = bounds[1] - 200.0f;
    sSun.scale = (float) N / ext;
    for (i = 0; i < N * N; i++) {
        cast[i] = all[i] = -32768;
    }
    gx_sun_level(lm, 1, cast, all, bounds);
    // The casters' map, each texel the highest of itself and the three after it: a thin wall is a line of texels
    // joined at their corners, and so is a line of the sweep below, and two such lines can cross with no texel in
    // common. The light then leaked through the wall in stripes (Ancient Lake's first bend). (In place: only texels
    // not yet widened are read.)
    for (z = 0; z < N - 1; z++) {
        s16 *r = &cast[z * N];
        for (x = 0; x < N - 1; x++) {
            s32 v = MAX(MAX(r[x], r[x + 1]), MAX(r[N + x], r[N + x + 1]));
            r[x] = (s16) v;
        }
    }
    // The sweep: along lines the way the light travels over the ground, the height the shadow's edge has come down
    // to is carried from texel to texel. Each texel is visited once (the lines step along the light's larger axis,
    // and at each step the starts one apart land on texels one apart).
    hl = __builtin_sqrtf(sSun.sun[0] * sSun.sun[0] + sSun.sun[2] * sSun.sun[2]);
    dx = -sSun.sun[0] / hl;
    dz = -sSun.sun[2] / hl;
    major = __builtin_fabsf(dx) >= __builtin_fabsf(dz);
    dir = (major ? dx : dz) > 0.0f;
    slope = major ? dz / __builtin_fabsf(dx) : dx / __builtin_fabsf(dz);
    drop = __builtin_sqrtf(1.0f + slope * slope) / sSun.scale * sSun.sun[1] / hl;
    bias = 3.0f + 0.5f * drop;
    __builtin_memset(a, 0, (u32) N * N);
    for (m0 = -N; m0 < 2 * N; m0++) {
        float horizon = -1e9f;
        for (i = 0; i < N; i++) {
            s32 mj = dir ? i : N - 1 - i, mn = (s32) __builtin_floorf((float) m0 + slope * (float) i + 0.5f), at;
            if (mn < 0 || mn >= N) {
                continue;
            }
            at = major ? mn * N + mj : mj * N + mn;
            horizon -= drop;
            if (all[at] > -32768 && (float) all[at] < horizon - bias) {
                // (A slope's own texels are a step apart in height, and the widened casters' map is its neighbour's:
                // the steeper the ground here, the further under the edge it must be, or a slope the light only
                // grazes comes out striped.)
                s32 here = all[at], steep = 0, k2;
                static const s8 sNear[4][2] = { { 1, 0 }, { -1, 0 }, { 0, 1 }, { 0, -1 } };
                s32 tx = at % N, tz = at / N;
                for (k2 = 0; k2 < 4; k2++) {
                    s32 xx = tx + sNear[k2][0], zz = tz + sNear[k2][1], d;
                    if (xx < 0 || zz < 0 || xx >= N || zz >= N || all[zz * N + xx] == -32768) {
                        continue;
                    }
                    d = all[zz * N + xx] - here;
                    d = d < 0 ? -d : d;
                    steep = MAX(steep, d);
                }
                if ((float) here < horizon - bias - 1.5f * (float) steep) {
                    a[at] = 255;
                }
            }
            if ((float) cast[at] > horizon) {
                horizon = (float) cast[at];
            }
        }
    }
    // Soft edges: a 3 x 3 average, four times (twice left a cliff's shadow edge notched texel by texel).
    row = a + N * N;
    for (pass = 0; pass < 4; pass++) {
        for (z = 0; z < N; z++) {
            u8 *r = &a[z * N];
            __builtin_memcpy(row, r, (u32) N);
            for (x = 1; x < N - 1; x++) {
                r[x] = (u8) ((row[x - 1] + row[x] + row[x + 1] + 1) / 3);
            }
        }
        for (x = 0; x < N; x++) {
            u32 up = a[x], here = a[N + x];
            for (z = 1; z < N - 1; z++) {
                u32 down = a[(z + 1) * N + x];
                a[z * N + x] = (u8) ((up + here + down + 1) / 3);
                up = here;
                here = down;
            }
        }
    }
    __builtin_memset(sSun.any, 0, GXB_ANY * GXB_ANY);
    for (z = 0; z < N; z++) {
        for (x = 0; x < N; x++) {
            // (The soft edge made steeper about its middle: 2 to 3 texels from lit to dark, not 8)
            s32 steep = ((s32) a[z * N + x] - 128) * 3 + 128;
            u32 v = (u32) ((steep < 0 ? 0 : steep > 255 ? 255 : steep) >> 4) * 17u;
            u8 *any = &sSun.any[(z / (N / GXB_ANY)) * GXB_ANY + x / (N / GXB_ANY)];
            sSun.img[z * N + x] = 0x00FFFFFFu | (v << 24);
            if (v > *any) {
                *any = (u8) v;
            }
        }
    }
    // The kept height map: the lowest of the highest surfaces in each 2 x 2 texels and in the cells around (a place
    // is open when it isn't under everything near it: the foot of a cliff is, the inside of a tunnel isn't).
    for (z = 0; z < GXB_HMAP; z++) {
        for (x = 0; x < GXB_HMAP; x++) {
            const s16 *q = &all[z * 2 * N + x * 2];
            s32 k, low = 32767;
            for (k = 0; k < 4; k++) {
                s32 v = q[(k & 1) + (k >> 1) * N];
                if (v > -32768 && v < low) {
                    low = v;
                }
            }
            cast[z * GXB_HMAP + x] = (s16) low; // (The casters' map is done with: room for the first pass)
        }
    }
    for (z = 0; z < GXB_HMAP; z++) {
        for (x = 0; x < GXB_HMAP; x++) {
            s32 low = 32767, dx2, dz2;
            for (dz2 = -1; dz2 <= 1; dz2++) {
                for (dx2 = -1; dx2 <= 1; dx2++) {
                    s32 xx = x + dx2, zz = z + dz2;
                    if (xx >= 0 && zz >= 0 && xx < GXB_HMAP && zz < GXB_HMAP && cast[zz * GXB_HMAP + xx] < low) {
                        low = cast[zz * GXB_HMAP + xx];
                    }
                }
            }
            sSun.h[z * GXB_HMAP + x] = (s16) (low == 32767 ? -32768 : low);
        }
    }
    plat_free(cast);
    plat_free(all);
    plat_free(a);
    __builtin_memset(&sSun.tex, 0, sizeof(sSun.tex));
    sSun.tex.width = sSun.tex.height = (u32) N;
    sSun.tex.pixels = (const unsigned int *) sSun.img;
    sSun.tex.format = GFX_TEXFMT_LA4;
    sSun.tex.filter = GFX_FILTER_BILINEAR;
    sSun.tex.wrapS = sSun.tex.wrapT = GFX_WRAP_CLAMP;
    sSun.tex.atlas = 1; // No mipmaps: the picture is already soft
    gfx_split_texture_upload(&sSun.tex);
    sSun.made = 1;
    sSun.stats[7]++;
    plat_log("gx sun shadows: level baked, %d triangles, %.1f units a texel, sun %.2f %.2f %.2f%s", (int) tris,
             1.0f / sSun.scale, sSun.sun[0], sSun.sun[1], sSun.sun[2], gLensFlare != NULL ? " (the lens flare's)" : "");
}

/* The highest surface at a place (-32768 off the map), and the shadow there (0..255). */
static inline s32 gx_sun_height(float x, float z) {
    s32 ix = (s32) ((x - sSun.x0) * sSun.scale * ((float) GXB_HMAP / GXB_MAP));
    s32 iz = (s32) ((z - sSun.z0) * sSun.scale * ((float) GXB_HMAP / GXB_MAP));
    if (ix < 0 || iz < 0 || ix >= GXB_HMAP || iz >= GXB_HMAP) {
        return -32768;
    }
    return sSun.h[iz * GXB_HMAP + ix];
}
static inline s32 gx_sun_shade(float x, float z) {
    s32 ix = (s32) ((x - sSun.x0) * sSun.scale), iz = (s32) ((z - sSun.z0) * sSun.scale);
    if (ix < 0 || iz < 0 || ix >= GXB_MAP || iz >= GXB_MAP) {
        return 0;
    }
    return (s32) (sSun.img[iz * GXB_MAP + ix] >> 24);
}
/* On the highest surface: where a shadow may be drawn. */
static inline s32 gx_sun_open(const float p[3]) {
    s32 h = gx_sun_height(p[0], p[2]);
    return h > -32768 && p[1] >= (float) h - GXB_MARGIN;
}

/******************************** Sun shadows: each frame ********************************/

/*
 * DKR_GX_SUN_SHADOWS_CHECK=1 (rule K6; 2 leaves the camera matrix's offset row out, gx_big_vp): a corner's world
 * point, put back through the matrix and viewport the game's vertices were made with, must land on the game's corner
 * (within 1/2000 of its size), and its place in the shadow picture must be inside the picture: else every shadow is
 * drawn somewhere else. One ground corner in eight is measured. Reported as the "gx sun" check.
 */
static COLD NOINLINE void gx_sun_check(const GfxVertex *v, const float p[3], float tu, float tv) {
    float(*m)[4] = sGxbGame;
    float c[4], tol = 0.0005f * (__builtin_fabsf(v->x) + __builtin_fabsf(v->y) + __builtin_fabsf(v->z) +
                                 __builtin_fabsf(v->w) + 1.0f);
    const Viewport vp = sGxbViewport;
    s32 j, wrong;
    for (j = 0; j < 4; j++) {
        c[j] = p[0] * m[0][j] + p[1] * m[1][j] + p[2] * m[2][j] + m[3][j];
    }
    c[0] = c[0] * vp.scaleX + c[3] * vp.transX;
    c[1] = c[1] * vp.scaleY + c[3] * vp.transY;
    wrong = __builtin_fabsf(c[0] - v->x) > tol || __builtin_fabsf(c[1] - v->y) > tol ||
            __builtin_fabsf(c[2] - v->z) > tol || __builtin_fabsf(c[3] - v->w) > tol || tu < 0.0f || tu > 1.0f ||
            tv < 0.0f || tv > 1.0f;
    sGxSunChecked++;
    sGxSunWrong += (u32) wrong;
    plat_check_report("gx sun", wrong);
}

/* A track batch: its ground triangles that lie in the level's shadow, kept for the scene's end. */
static void gx_sun_receivers(void) {
    const float toTex = sSun.scale * (1.0f / GXB_MAP), toAny = sSun.scale * ((float) GXB_ANY / GXB_MAP);
    s32 t, k, fog = sBatchState.fogEnabled;
    if (!sBatchState.depthTest ||
        (!sGxWater && sBatchState.blend != GFX_BLEND_OPAQUE && sBatchState.blend != GFX_BLEND_ALPHA_CVG)) {
        return;
    }
    gx_big_world();
    __builtin_memcpy(sSun.scissor, sBatchState.scissor, sizeof(sSun.scissor));
    if (fog && !sSun.fog.fogEnabled) {
        sSun.fog = sBatchState; // The shadows fade into the fog as the ground they lie on does
    }
    for (t = 0; t < sBatchCount; t++) {
        const u16 *idx = &sBatchIndices[t * 3];
        const float *a = sGxbWorld[idx[0]], *b = sGxbWorld[idx[1]], *c = sGxbWorld[idx[2]];
        float e1[3] = { b[0] - a[0], b[1] - a[1], b[2] - a[2] }, e2[3] = { c[0] - a[0], c[1] - a[1], c[2] - a[2] };
        float nx = e1[1] * e2[2] - e1[2] * e2[1], ny = e1[2] * e2[0] - e1[0] * e2[2];
        float nz = e1[0] * e2[1] - e1[1] * e2[0];
        float x0, x1, z0, z1;
        s32 ax0, ax1, az0, az1, ix, iz, any = 0, open[3];
        if (ny * ny < 0.5f * (nx * nx + ny * ny + nz * nz)) {
            continue; // A wall or a cliff (steeper than 45 degrees: a picture from above smears down it)
        }
        if (sBatchVerts[idx[0]].w < 1.0f && sBatchVerts[idx[1]].w < 1.0f && sBatchVerts[idx[2]].w < 1.0f) {
            continue; // Behind the camera
        }
        open[0] = gx_sun_open(a);
        open[1] = gx_sun_open(b);
        open[2] = gx_sun_open(c);
        {
            // Open to the sky: one of its corners, or its middle. (Two corners were asked for at first: a long
            // triangle of sand running in under a tunnel's wall has one, and was left out whole.)
            const float mid[3] = { (a[0] + b[0] + c[0]) * (1.0f / 3.0f), (a[1] + b[1] + c[1]) * (1.0f / 3.0f),
                                   (a[2] + b[2] + c[2]) * (1.0f / 3.0f) };
            if (open[0] + open[1] + open[2] < 1 && !gx_sun_open(mid)) {
                continue;
            }
        }

        x0 = MIN(a[0], MIN(b[0], c[0]));
        x1 = MAX(a[0], MAX(b[0], c[0]));
        z0 = MIN(a[2], MIN(b[2], c[2]));
        z1 = MAX(a[2], MAX(b[2], c[2]));
        ax0 = (s32) ((x0 - sSun.x0) * toAny) - 1;
        ax1 = (s32) ((x1 - sSun.x0) * toAny) + 1;
        az0 = (s32) ((z0 - sSun.z0) * toAny) - 1;
        az1 = (s32) ((z1 - sSun.z0) * toAny) + 1;
        ax0 = MAX(ax0, 0);
        az0 = MAX(az0, 0);
        ax1 = MIN(ax1, GXB_ANY - 1);
        az1 = MIN(az1, GXB_ANY - 1);
        for (iz = az0; iz <= az1 && !any; iz++) {
            for (ix = ax0; ix <= ax1; ix++) {
                if (sSun.any[iz * GXB_ANY + ix]) {
                    any = 1;
                    break;
                }
            }
        }
        if (!any) {
            continue;
        }
        if (open[0] + open[1] + open[2] < 3 && sSun.roofed < GXB_ROOFED) {
            // Partly under a roof (a tunnel's mouth): there the picture shows the roof's top, in the light, and the
            // ground under it came out as a bright wedge beside the shadow outside. These few are drawn by their
            // corners: an open corner takes the picture's shadow at its place, a roofed one the darkest shadow near
            // it, so the shadow outside carries on under the roof's edge and fades over the triangle.
            for (k = 0; k < 3; k++) {
                const GfxVertex *v = &sBatchVerts[idx[k]];
                const float *p = sGxbWorld[idx[k]];
                GfxVertex *o = &sSun.verts[(GXB_TRIS + sSun.roofed) * 3 + k];
                s32 shade = gx_sun_shade(p[0], p[2]);
                if (!open[k]) {
                    s32 cx = (s32) ((p[0] - sSun.x0) * toAny), cz = (s32) ((p[2] - sSun.z0) * toAny), jx, jz;
                    shade = 0;
                    for (jz = MAX(cz - 1, 0); jz <= MIN(cz + 1, GXB_ANY - 1); jz++) {
                        for (jx = MAX(cx - 1, 0); jx <= MIN(cx + 1, GXB_ANY - 1); jx++) {
                            shade = MAX(shade, (s32) sSun.any[jz * GXB_ANY + jx]);
                        }
                    }
                }
                if (fog) {
                    shade = shade * (255 - v->a) / 255; // (No fog on these: they fade with it instead)
                }
                *o = *v;
                o->u0 = o->v0 = o->u1 = o->v1 = 0.0f;
                o->r = (u8) GXB_SHADOW_RGB;
                o->g = (u8) (GXB_SHADOW_RGB >> 8);
                o->b = (u8) (GXB_SHADOW_RGB >> 16);
                o->a = (u8) (shade * GXB_STRENGTH / 255);
            }
            sSun.roofed++;
            continue;
        }
        if (sSun.tris >= GXB_TRIS) {
            sSun.stats[2]++;
            return;
        }
        for (k = 0; k < 3; k++) {
            const GfxVertex *v = &sBatchVerts[idx[k]];
            const float *p = sGxbWorld[idx[k]];
            GfxVertex *o = &sSun.verts[sSun.tris * 3 + k];
            *o = *v;
            o->u0 = (p[0] - sSun.x0) * toTex;
            o->v0 = (p[2] - sSun.z0) * toTex;
            o->u1 = o->v1 = 0.0f;
            o->r = o->g = o->b = 255;
            o->a = (u8) (fog ? v->a : 0); // The fog factor
            if (UNLIKELY(sGxSunCheck) && ((sSun.tris * 3 + k) & 7) == 0) {
                gx_sun_check(v, p, o->u0, o->v0);
            }
        }
        sSun.tris++;
    }
}

/* Whether a shadow batch's texture is a dark one, and which: 1 round (a kart's, a hovercraft's), 2 a shape of its
 * own (a plane's shadow is the plane's shape: under half of its picture is shadow). The boost pads drawn with the
 * same tag aren't dark. A convex outline would only make a shaped shadow worse, so that one stays the game's. */
static s32 gx_sun_dark(const GfxDrawState *st) {
    static const GfxTexture *sLast;
    static const unsigned int *sLastPixels;
    static s32 sLastDark;
    const GfxTexture *tex = st->textures[0];
    u32 x, y, sum = 0, count = 0;
    if (tex == NULL || tex->pixels == NULL) {
        return st->prim[0] + st->prim[1] + st->prim[2] < 120;
    }
    if (tex == sLast && tex->pixels == sLastPixels) {
        return sLastDark;
    }
    for (y = 0; y < 16; y++) {
        for (x = 0; x < 16; x++) {
            u32 px = tex->pixels[(y * tex->height / 16u) * tex->width + x * tex->width / 16u];
            if ((px >> 24) > 32u) {
                sum += (px & 0xFF) + ((px >> 8) & 0xFF) + ((px >> 16) & 0xFF);
                count++;
            }
        }
    }
    sLast = tex;
    sLastPixels = tex->pixels;
    sLastDark = count == 0 || sum / (count * 3u) < 77u;
    if (sLastDark && st->combiner.numCycles >= 1 && st->prim[0] + st->prim[1] + st->prim[2] > 600 && count == 0) {
        sLastDark = FALSE;
    }
    if (sLastDark && count != 0 && count < 128) {
        sLastDark = 2; // Its own shape (measured: a plane's 83 of 256, a kart's 188, a hovercraft's 179)
    }
    return sLastDark;
}

/* A batch of the game's shadows: a round shadow in the sun and on open ground is left out (TRUE), and where it lay
 * is kept for the outline that takes its place. */
static s32 gx_sun_blob(void) {
    GxSunBlob *b;
    float c[3] = { 0.0f, 0.0f, 0.0f }, r = 0.0f;
    s32 i, k, t;
    if (sBatchState.blend != GFX_BLEND_ALPHA || !gx_sun_dark(&sBatchState) || sSun.numBlobs >= GXB_BLOBS) {
        return FALSE;
    }
    gx_big_world();
    for (i = 0; i < sBatchVertices; i++) {
        if (sBatchVerts[i].w < 1.0f) {
            return FALSE;
        }
        for (k = 0; k < 3; k++) {
            c[k] += sGxbWorld[i][k];
        }
    }
    b = &sSun.blobs[sSun.numBlobs];
    for (k = 0; k < 3; k++) {
        b->c[k] = c[k] / (float) sBatchVertices;
    }
    for (i = 0; i < sBatchVertices; i++) {
        float dx = sGxbWorld[i][0] - b->c[0], dz = sGxbWorld[i][2] - b->c[2];
        r = MAX(r, dx * dx + dz * dz);
    }
    b->r = __builtin_sqrtf(r);
    if (b->r > 120.0f) {
        return FALSE; // Not one racer's shadow
    }
    b->n[0] = b->n[2] = 0.0f;
    b->n[1] = 1.0f;
    for (t = 0; t < sBatchCount; t++) {
        const float *p = sGxbWorld[sBatchIndices[t * 3]], *q = sGxbWorld[sBatchIndices[t * 3 + 1]],
                    *s = sGxbWorld[sBatchIndices[t * 3 + 2]];
        float e1[3] = { q[0] - p[0], q[1] - p[1], q[2] - p[2] }, e2[3] = { s[0] - p[0], s[1] - p[1], s[2] - p[2] };
        float n[3] = { e1[1] * e2[2] - e1[2] * e2[1], e1[2] * e2[0] - e1[0] * e2[2], e1[0] * e2[1] - e1[1] * e2[0] };
        float len = __builtin_sqrtf(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
        if (len > 1.0f && __builtin_fabsf(n[1]) > 0.5f * len) {
            float s1 = n[1] < 0.0f ? -1.0f / len : 1.0f / len;
            b->n[0] = n[0] * s1;
            b->n[1] = n[1] * s1;
            b->n[2] = n[2] * s1;
            break;
        }
    }
    b->real = gx_sun_dark(&sBatchState) == 1 && gx_sun_open(b->c) && gx_sun_shade(b->c[0], b->c[2]) < 128;
    sSun.numBlobs++;
    sSun.stats[b->real ? 5 : 6]++;
    return b->real;
}

static int gx_sun_cmp(const void *a, const void *b) {
    const float *p = a, *q = b;
    return p[0] < q[0] ? -1 : (p[0] > q[0] ? 1 : (p[1] < q[1] ? -1 : (p[1] > q[1] ? 1 : 0)));
}
extern void qsort(void *, __SIZE_TYPE__, __SIZE_TYPE__, int (*)(const void *, const void *));

/* The gathered corners' convex outline, in place (Andrew's chain), counter-clockwise. */
static s32 gx_sun_hull(float (*p)[2], s32 n) {
    float(*sOut)[2] = sGxbHull;
    s32 i, k = 0, lower;
    if (n < 3) {
        return n;
    }
    qsort(p, (__SIZE_TYPE__) n, sizeof(p[0]), gx_sun_cmp);
#define GXB_CROSS(o, a, b) (((a)[0] - (o)[0]) * ((b)[1] - (o)[1]) - ((a)[1] - (o)[1]) * ((b)[0] - (o)[0]))
    for (i = 0; i < n; i++) {
        while (k >= 2 && GXB_CROSS(sOut[k - 2], sOut[k - 1], p[i]) <= 0.0f) {
            k--;
        }
        sOut[k][0] = p[i][0];
        sOut[k++][1] = p[i][1];
    }
    lower = k + 1;
    for (i = n - 2; i >= 0; i--) {
        while (k >= lower && GXB_CROSS(sOut[k - 2], sOut[k - 1], p[i]) <= 0.0f) {
            k--;
        }
        sOut[k][0] = p[i][0];
        sOut[k++][1] = p[i][1];
    }
#undef GXB_CROSS
    k--; // The last is the first again
    __builtin_memcpy(p, sOut, (u32) k * sizeof(p[0]));
    return k;
}

/* The object gathered so far is whole (a tag came, or the scene ended): its outline, or a standing sprite, is kept. */
static void gx_sun_group_end(void) {
    if (sSun.sumN > 0) {
        float c[3] = { sSun.sum[0] / sSun.sumN, sSun.sum[1] / sSun.sumN, sSun.sum[2] / sSun.sumN };
        if (sSun.firstOk && sSun.batches == 1 && sSun.maxY - sSun.minY > 25.0f) {
            // A standing sprite: one textured pair of triangles, upright. Kept when it stands on open, sunlit ground.
            float base[3] = { c[0], sSun.minY, c[2] };
            s32 h = gx_sun_height(c[0], c[2]);
            if (sSun.numTrees < GXB_TREES && h > -32768 && __builtin_fabsf(sSun.minY - (float) h) < 20.0f &&
                gx_sun_shade(c[0], c[2]) < 128) {
                GxSunTree *tr = &sSun.trees[sSun.numTrees++];
                float ex = 0.0f, ez = 0.0f, best = 0.0f, hl, rx, rz;
                s32 i, j;
                *tr = sSun.first;
                for (i = 0; i < 4; i++) {
                    for (j = i + 1; j < 4; j++) {
                        float dx = sSun.firstW[j][0] - sSun.firstW[i][0], dz = sSun.firstW[j][2] - sSun.firstW[i][2];
                        if (dx * dx + dz * dz > best) {
                            best = dx * dx + dz * dz;
                            ex = dx;
                            ez = dz;
                        }
                    }
                }
                best = __builtin_sqrtf(best);
                hl = __builtin_sqrtf(sSun.sun[0] * sSun.sun[0] + sSun.sun[2] * sSun.sun[2]);
                rx = -sSun.sun[2] / hl; // Across the sun's rays
                rz = sSun.sun[0] / hl;
                for (i = 0; i < 4 && best > 1e-3f; i++) {
                    const float *p = sSun.firstW[i];
                    float along = ((p[0] - c[0]) * ex + (p[2] - c[2]) * ez) / best;
                    float up = (p[1] - base[1]) / sSun.sun[1], q[3];
                    q[0] = c[0] + along * rx - sSun.sun[0] * up;
                    q[1] = base[1] + 0.5f;
                    q[2] = c[2] + along * rz - sSun.sun[2] * up;
                    gx_big_clip(q, &tr->v[i]);
                    tr->v[i].r = (u8) GXB_SHADOW_RGB;
                    tr->v[i].g = (u8) (GXB_SHADOW_RGB >> 8);
                    tr->v[i].b = (u8) (GXB_SHADOW_RGB >> 16);
                    tr->v[i].a = GXB_STRENGTH;
                }
                sSun.stats[4]++;
            }
        } else if (sSun.numGroups < GXB_GROUPS && sSun.numPts >= 3) {
            GxSunGroup *gr = &sSun.groups[sSun.numGroups];
            s32 n = gx_sun_hull(sSun.pts, sSun.numPts), i;
            if (n >= 3) {
                // No more than GXB_HULL corners: evenly thinned (an outline of a kart has 10 to 30)
                gr->n = MIN(n, GXB_HULL);
                for (i = 0; i < gr->n; i++) {
                    s32 from = i * n / gr->n;
                    gr->hull[i][0] = sSun.pts[from][0];
                    gr->hull[i][1] = sSun.pts[from][1];
                }
                gr->c[0] = c[0];
                gr->c[1] = c[1];
                gr->c[2] = c[2];
                sSun.numGroups++;
            }
        }
    }
    sSun.numPts = sSun.sumN = sSun.batches = 0;
    sSun.sum[0] = sSun.sum[1] = sSun.sum[2] = 0.0f;
    sSun.minY = 1e30f;
    sSun.maxY = -1e30f;
    sSun.firstOk = FALSE;
}

/* A racer's or an object's solid batch: its corners join the object's, slid along the sun's rays to the plane y = 0
 * (an outline there is the outline on any ground: sliding along one direction keeps what is convex convex). */
static void gx_sun_caster(void) {
    const float sx = sSun.sun[0] / sSun.sun[1], sz = sSun.sun[2] / sSun.sun[1];
    s32 i;
    if (!sBatchState.depthTest || !sBatchState.depthWrite ||
        (sBatchState.blend != GFX_BLEND_OPAQUE && sBatchState.blend != GFX_BLEND_ALPHA_CVG)) {
        return;
    }
    gx_big_world();
    for (i = 0; i < sBatchVertices; i++) {
        if (sBatchVerts[i].w < 1.0f) {
            return; // Partly behind the camera: its world points aren't to be trusted
        }
    }
    if (sSun.batches == 0 && sBatchCount == 2 && sBatchVertices == 4 && sBatchState.textures[0] != NULL &&
        (sBatchState.alphaTest || sBatchState.blend == GFX_BLEND_ALPHA_CVG)) {
        const float *a = sGxbWorld[0], *b = sGxbWorld[1], *c = sGxbWorld[2];
        float e1[3] = { b[0] - a[0], b[1] - a[1], b[2] - a[2] }, e2[3] = { c[0] - a[0], c[1] - a[1], c[2] - a[2] };
        float nx = e1[1] * e2[2] - e1[2] * e2[1], ny = e1[2] * e2[0] - e1[0] * e2[2];
        float nz = e1[0] * e2[1] - e1[1] * e2[0];
        if (ny * ny < 0.3f * (nx * nx + ny * ny + nz * nz)) {
            __builtin_memcpy(sSun.first.v, sBatchVerts, sizeof(sSun.first.v));
            __builtin_memcpy(sSun.first.idx, sBatchIndices, sizeof(sSun.first.idx));
            __builtin_memcpy(sSun.firstW, sGxbWorld, sizeof(sSun.firstW));
            sSun.first.tex = sBatchState.textures[0];
            sSun.firstOk = TRUE;
        }
    }
    sSun.batches++;
    // In the level's shadow the thing itself is darker too, corner by corner (a kart in the shade of a cliff was as
    // bright as in the sun, and looked pasted on): each corner takes the shadow of the ground the sun's ray through
    // it lands on. Under a roof, as on the ground there, nothing.
    for (i = 0; i < sBatchVertices; i++) {
        const float *p = sGxbWorld[i];
        GfxVertex *v = &sBatchVerts[i];
        s32 h = gx_sun_height(p[0], p[2]), shade, keep;
        float t;
        if (h == -32768 || p[1] < (float) h - GXB_MARGIN) {
            continue;
        }
        t = MAX(p[1] - (float) h, 0.0f) / sSun.sun[1];
        shade = gx_sun_shade(p[0] - sSun.sun[0] * t, p[2] - sSun.sun[2] * t);
        if (shade == 0) {
            continue;
        }
        keep = 255 - shade * GXB_STRENGTH / 255;
        v->r = (u8) (v->r * keep / 255);
        v->g = (u8) (v->g * keep / 255);
        v->b = (u8) (v->b * keep / 255);
    }
    for (i = 0; i < sBatchVertices; i++) {
        const float *p = sGxbWorld[i];
        if (sSun.numPts >= GXB_POINTS) {
            sSun.numPts = gx_sun_hull(sSun.pts, sSun.numPts);
            if (sSun.numPts >= GXB_POINTS - 8) {
                break;
            }
        }
        sSun.pts[sSun.numPts][0] = p[0] - sx * p[1];
        sSun.pts[sSun.numPts++][1] = p[2] - sz * p[1];
        sSun.sum[0] += p[0];
        sSun.sum[1] += p[1];
        sSun.sum[2] += p[2];
        sSun.sumN++;
        sSun.minY = MIN(sSun.minY, p[1]);
        sSun.maxY = MAX(sSun.maxY, p[1]);
    }
}

static void gx_sun_emit(const GfxDrawState *st, const GfxVertex *verts, s32 tris) {
    s32 at;
    for (at = 0; at < tris; at += GFX_MAX_BATCH_TRIANGLES) {
        s32 n = MIN(tris - at, GFX_MAX_BATCH_TRIANGLES);
        gx_draw(st, verts + at * 3, n * 3, sGxbIdentity, n);
    }
}

/* The scene's end (the HUD's first tag, or the frame's end): every shadow kept this frame is drawn, on the ground
 * (tested against depth, pulled towards the camera, depth not written). */
/* flush: FALSE from gx_big_batch, where the batch that is being flushed stays as it is. */
static NOINLINE void gx_sun_scene_end(s32 flush) {
    GfxVertex *sV = sGxbV;
    static const GfxCCEquation sShadeOnly = { GFX_CC_ZERO, GFX_CC_ZERO, GFX_CC_ZERO, GFX_CC_SHADE };
    static const GfxCCEquation sEnvOnly = { GFX_CC_ZERO, GFX_CC_ZERO, GFX_CC_ZERO, GFX_CC_ENV };
    static const GfxCCEquation sTexEnv = { GFX_CC_TEXEL0, GFX_CC_ZERO, GFX_CC_ENV, GFX_CC_ZERO };
    GfxDrawState st;
    s32 g2, i, n = 0;
    gx_sun_group_end();
    if (sSun.tris == 0 && sSun.roofed == 0 && sSun.numGroups == 0 && sSun.numTrees == 0) {
        return;
    }
    if (flush) {
        flush_batch();
    }
    {
        s32 *which = (s32 *) remote_begin(gfxb_gx_big_call, sizeof(s32));
        if (which != NULL) {
            *which = GFX_BIG_SUN;
            remote_end(which);
        }
    }
    // The ground shadows: the picture's alpha is the shadow, with a soft edge 2 to 3 texels wide, blended as it is.
    // (Cut at its half by the alpha test the edge was crisp, and near the camera, where a texel is 20 pixels, it
    // showed the texels' corners as square steps.) Colour and strength are the env colour's.
    gx_state_init(&st, &sSun.tex, GFX_BLEND_ALPHA);
    st.combiner.rgb[0] = sEnvOnly;
    st.combiner.alpha[0] = sTexEnv;
    st.env[0] = (u8) GXB_SHADOW_RGB;
    st.env[1] = (u8) (GXB_SHADOW_RGB >> 8);
    st.env[2] = (u8) (GXB_SHADOW_RGB >> 16);
    st.env[3] = GXB_STRENGTH;
    st.alphaTest = 1;
    st.alphaRef = 2; // (Only what has no shadow at all is left out)
    st.depthTest = 1;
    st.decal = 1;
    if (sSun.fog.fogEnabled) {
        st.fogEnabled = 1;
        __builtin_memcpy(st.fog, sSun.fog.fog, sizeof(st.fog));
        st.fogMul = sSun.fog.fogMul;
        st.fogOffset = sSun.fog.fogOffset;
    }
    __builtin_memcpy(st.scissor, sSun.scissor, sizeof(st.scissor));
    if (sSun.tris > 0) {
        gx_sun_emit(&st, sSun.verts, sSun.tris);
        sSun.stats[1] += (u32) sSun.tris;
    }
    gx_state_init(&st, &sSun.tex, GFX_BLEND_ALPHA);
    st.combiner.rgb[0] = sShadeOnly;
    st.depthTest = 1;
    st.decal = 1;
    __builtin_memcpy(st.scissor, sSun.scissor, sizeof(st.scissor));
    for (i = 0; i < sSun.numTrees; i++) {
        st.textures[0] = sSun.trees[i].tex;
        gx_draw(&st, sSun.trees[i].v, 4, sSun.trees[i].idx, 2);
    }
    // The outlines: each on the ground of the round shadow nearest under it, as a fan with a soft rim.
    gx_state_init(&st, NULL, GFX_BLEND_ALPHA);
    st.depthTest = 1;
    st.decal = 1;
    __builtin_memcpy(st.scissor, sSun.scissor, sizeof(st.scissor));
    if (sSun.roofed > 0) {
        gx_sun_emit(&st, &sSun.verts[GXB_TRIS * 3], sSun.roofed); // (The ground at a roof's edge, by its corners)
    }
    for (g2 = 0; g2 < sSun.numGroups; g2++) {
        const GxSunGroup *gr = &sSun.groups[g2];
        const GxSunBlob *blob = NULL;
        float best = 1e30f, mid[3] = { 0.0f, 0.0f, 0.0f }, q[GXB_HULL][3], nd;
        s32 k, j;
        for (i = 0; i < sSun.numBlobs; i++) {
            const GxSunBlob *b = &sSun.blobs[i];
            // Where the object's middle falls on the round shadow's ground, along the sun
            float t = (gr->c[1] - b->c[1]) / sSun.sun[1];
            float dx = gr->c[0] - sSun.sun[0] * t - b->c[0], dz = gr->c[2] - sSun.sun[2] * t - b->c[2];
            float d = dx * dx + dz * dz, reach = b->r + 30.0f;
            if (t > -10.0f && d < reach * reach && d < best) {
                best = d;
                blob = b;
            }
        }
        if (blob == NULL || !blob->real) {
            continue;
        }
        nd = blob->n[0] * sSun.sun[0] + blob->n[1] * sSun.sun[1] + blob->n[2] * sSun.sun[2];
        if (nd < 0.2f) {
            continue;
        }
        for (k = 0; k < gr->n; k++) {
            float o[3] = { gr->hull[k][0], 0.0f, gr->hull[k][1] };
            float t =
                (blob->n[0] * (blob->c[0] - o[0]) + blob->n[1] * blob->c[1] + blob->n[2] * (blob->c[2] - o[2])) / nd;
            for (j = 0; j < 3; j++) {
                q[k][j] = o[j] + sSun.sun[j] * t;
                mid[j] += q[k][j] / (float) gr->n;
            }
        }
        if (n + gr->n * 9 > GFX_MAX_BATCH_VERTICES) {
            gx_sun_emit(&st, sV, n / 3);
            n = 0;
        }
        for (k = 0; k < gr->n; k++) {
            const float *a = q[k], *b = q[(k + 1) % gr->n];
            float oa[3], ob[3], la = 0.0f, lb = 0.0f;
            const float *tri[9];
            static const u8 sAlpha[9] = { 1, 1, 1, 1, 0, 1, 1, 0, 0 };
            for (j = 0; j < 3; j++) {
                la += (a[j] - mid[j]) * (a[j] - mid[j]);
                lb += (b[j] - mid[j]) * (b[j] - mid[j]);
            }
            la = 4.0f / (__builtin_sqrtf(la) + 1e-3f); // The rim: four units further out, see-through
            lb = 4.0f / (__builtin_sqrtf(lb) + 1e-3f);
            for (j = 0; j < 3; j++) {
                oa[j] = a[j] + (a[j] - mid[j]) * la;
                ob[j] = b[j] + (b[j] - mid[j]) * lb;
            }
            tri[0] = mid, tri[1] = a, tri[2] = b;
            tri[3] = a, tri[4] = oa, tri[5] = b;
            tri[6] = b, tri[7] = oa, tri[8] = ob;
            for (j = 0; j < 9; j++) {
                GfxVertex *v = &sV[n++];
                gx_big_clip(tri[j], v);
                v->u0 = v->v0 = v->u1 = v->v1 = 0.0f;
                v->r = (u8) GXB_SHADOW_RGB;
                v->g = (u8) (GXB_SHADOW_RGB >> 8);
                v->b = (u8) (GXB_SHADOW_RGB >> 16);
                v->a = sAlpha[j] ? GXB_STRENGTH : 0;
            }
        }
        sSun.stats[3]++;
    }
    if (n > 0) {
        gx_sun_emit(&st, sV, n / 3);
    }
    sSun.tris = sSun.roofed = sSun.numGroups = sSun.numTrees = sSun.numBlobs = 0;
}

/******************************** Mirror water (G26) ********************************/

/*
 * G26 mirror water (DKR_GX_MIRROR, Picture row "Mirror water"). The scene itself, mirrored in the water's plane, is
 * drawn onto the water: every solid batch of the track, the racers, the objects and the sky is kept as the frame is
 * walked, and when the track's water has been drawn (the first batch after it that is neither water nor another
 * see-through piece of the track: the spray and the other see-through things come after it, and belong on top of
 * the mirror image; else the HUD's first tag, or the frame's end):
 *  1. the picture's alpha channel is set to 0 inside the water's rectangle on the screen (GFX_BLEND_DSTA_ZERO);
 *  2. the water's triangles are drawn into that channel alone, tested against depth, so only water that can be seen
 *     is marked; the value is how strongly that place mirrors (weak looking down, strong at a grazing angle, gone in
 *     fog) (GFX_BLEND_DSTA_SET);
 *  3. depth is cleared in the rectangle, by a draw at the farthest depth (GFX_BLEND_KEEP), as each frame's is;
 *  4. the kept batches are drawn again, each corner mirrored in clip space (one matrix: back to the world, mirrored
 *     about the water's height, forward again), what lies under the water cut away, culling turned round: first for
 *     their depth alone, then mixed into the picture by its alpha channel (GFX_BLEND_DSTA_MIX), so each place takes
 *     the nearest mirrored thing once; they show on the marked water and nowhere else;
 *  5. depth is cleared once more and the kept batches drawn a third time, as they were, for their depth alone
 *     (GFX_BLEND_KEEP), so what is drawn afterwards (spray, smoke, the sun shadows) is hidden by the scene as before.
 * Ordinary draws, into the frame's own picture: no second picture, no copy, nothing a frame late; in 3D each eye
 * gets its own, as for any draw. The game's own water (and the shader water's lights) are under the mirror image.
 * A batch there was no room to keep is in neither the mirror image nor step 5's depth. Water drawn after the mirror
 * image (none on any track looked at) has none.
 * What the game itself leaves out (track segments it judged unseen) is missing from the mirror image too.
 */
#define GXM_VERTS 12288
#define GXM_TRIS 8192
#define GXM_BATCHES 512
#define GXM_WATER_VERTS 2304
#define GXM_MIN 0.08f /* How much of the mirror image shows looking straight down */
#define GXM_MAX 0.42f /* and at a grazing angle (more, and a bright sky greys the water: its own colour must lead) */

typedef struct GxMirBatch {
    GfxDrawState st;
    s32 firstVert, numVerts, firstIdx, numTris;
    u8 kind;
} GxMirBatch;

static struct {
    GfxVertex *verts;
    u16 *idx;
    GxMirBatch *batches;
    GfxVertex *water; // The water's triangles, three corners each
    s32 made;         // 1 memory, -1 none
    s32 numVerts, numTris, numBatches, numWater, full;
    GfxDrawState waterState;
    s32 done;         // This frame's mirror image is drawn
    u32 stats[7];     // Frames with a mirror image; batches; triangles in; triangles drawn; frames out of room; marks;
                      // water batches that came after the mirror image
} sMir;
static s32 sGxMirrorCheck;
static u32 sGxMirChecked, sGxMirWrong;

/* From gx_big_batch: a batch of the scene is kept (as it is, in clip space), or the water's triangles are. */
static void gx_mirror_capture(void) {
    s32 kind = sDrawKind, i;
    if (sMir.made <= 0) {
        return;
    }
    if (sGxWater) {
        if (sBatchState.depthTest && sMir.numWater + sBatchCount * 3 <= GXM_WATER_VERTS) {
            if (sMir.numWater == 0) {
                sMir.waterState = sBatchState;
            }
            for (i = 0; i < sBatchCount * 3; i++) {
                GfxVertex *v = &sMir.water[sMir.numWater++];
                *v = sBatchVerts[sBatchIndices[i]];
                // A corner's alpha is the fog's share only in a fogged batch (Pirate Lagoon's sea is some of each: read
                // as fog, its plain batches' 255 took the whole mirror image away)
                if (!sBatchState.fogEnabled) {
                    v->a = 0;
                }
            }
        }
        return;
    }
    if ((kind != PORT_DRAW_TRACK && kind != PORT_DRAW_RACERS && kind != PORT_DRAW_OBJECTS && kind != PORT_DRAW_SKY) ||
        (sBatchState.blend != GFX_BLEND_OPAQUE && sBatchState.blend != GFX_BLEND_ALPHA_CVG)) {
        return;
    }
    if (sMir.numBatches >= GXM_BATCHES || sMir.numVerts + sBatchVertices > GXM_VERTS ||
        sMir.numTris + sBatchCount > GXM_TRIS) {
        sMir.full = TRUE;
        return;
    }
    {
        GxMirBatch *b = &sMir.batches[sMir.numBatches++];
        b->st = sBatchState;
        b->kind = (u8) kind;
        b->firstVert = sMir.numVerts;
        b->numVerts = sBatchVertices;
        b->firstIdx = sMir.numTris * 3;
        b->numTris = sBatchCount;
        __builtin_memcpy(&sMir.verts[sMir.numVerts], sBatchVerts, (u32) sBatchVertices * sizeof(GfxVertex));
        __builtin_memcpy(&sMir.idx[b->firstIdx], sBatchIndices, (u32) sBatchCount * 3 * sizeof(u16));
        sMir.numVerts += sBatchVertices;
        sMir.numTris += sBatchCount;
    }
}

/* A corner in clip space times a 4 x 4 matrix (rows). */
static inline void gx_mirror_mul(const GfxVertex *v, float (*m)[4], float out[4]) {
    s32 j;
    for (j = 0; j < 4; j++) {
        out[j] = v->x * m[0][j] + v->y * m[1][j] + v->z * m[2][j] + v->w * m[3][j];
    }
}

/* clip to world, mirrored about the plane y = h, to clip again: one matrix. */
static void gx_mirror_matrix(float h, float (*out)[4]) {
    double mid[4][4];
    s32 i, j, k;
    for (i = 0; i < 4; i++) {
        for (j = 0; j < 4; j++) {
            // The inverse's column 1 negated, and 2h of its column 3 added to it: the mirror
            mid[i][j] = j == 1 ? -sGxbInvD[i][1] + 2.0 * (double) h * sGxbInvD[i][3] : sGxbInvD[i][j];
        }
    }
    for (i = 0; i < 4; i++) {
        for (j = 0; j < 4; j++) {
            double v = 0.0;
            for (k = 0; k < 4; k++) {
                v += mid[i][k] * (double) sGxbVP[k][j];
            }
            out[i][j] = (float) v;
        }
    }
}

/*
 * DKR_GX_MIRROR_CHECK=1 (rule K6; 2 leaves the water's height out of the mirror matrix): a mirrored corner against
 * the slow way: its world point (through the inverse), its height mirrored about the water's, then through the
 * matrix and viewport the game's vertices were made with. One corner in eight. Reported as the "gx mirror" check.
 */
static COLD NOINLINE void gx_mirror_check(const GfxVertex *v, const float got[4], float h) {
    float(*m)[4] = sGxbGame;
    const Viewport vp = sGxbViewport;
    double p[4], q;
    float w[3], c[4], tol;
    s32 j, wrong;
    for (j = 0; j < 4; j++) {
        p[j] = v->x * sGxbInvD[0][j] + v->y * sGxbInvD[1][j] + v->z * sGxbInvD[2][j] + v->w * sGxbInvD[3][j];
    }
    if (__builtin_fabs(p[3]) < 1e-30 || v->w < 1.0f) {
        return; // (At the camera's own plane a corner has no place in the world to mirror)
    }
    q = 1.0 / p[3];
    w[0] = (float) (p[0] * q);
    w[1] = 2.0f * h - (float) (p[1] * q);
    w[2] = (float) (p[2] * q);
    for (j = 0; j < 4; j++) {
        c[j] = w[0] * m[0][j] + w[1] * m[1][j] + w[2] * m[2][j] + m[3][j];
    }
    c[0] = c[0] * vp.scaleX + c[3] * vp.transX;
    c[1] = c[1] * vp.scaleY + c[3] * vp.transY;
    // The mirrored corner is homogeneous: the two agree when they are the same point (compared scaled to one w).
    q = __builtin_fabsf(got[3]) > 1e-6f ? (double) c[3] / got[3] : 1.0;
    tol = 0.002f *
          (__builtin_fabsf(c[0]) + __builtin_fabsf(c[1]) + __builtin_fabsf(c[2]) + __builtin_fabsf(c[3]) + 1.0f);
    wrong = __builtin_fabsf(c[0] - (float) (got[0] * q)) > tol || __builtin_fabsf(c[1] - (float) (got[1] * q)) > tol ||
            __builtin_fabsf(c[2] - (float) (got[2] * q)) > tol;
    sGxMirChecked++;
    sGxMirWrong += (u32) wrong;
    plat_check_report("gx mirror", wrong);
}

static void gx_mirror_quad(const GfxDrawState *st) {
    static const u16 sIdx[6] = { 0, 1, 2, 2, 1, 3 };
    GfxVertex v[4];
    s32 i;
    __builtin_memset(v, 0, sizeof(v));
    for (i = 0; i < 4; i++) {
        v[i].x = (i & 1) ? 1.0f : -1.0f;
        v[i].y = (i & 2) ? -1.0f : 1.0f;
        v[i].z = 0.5f;
        v[i].w = 1.0f;
        v[i].r = v[i].g = v[i].b = v[i].a = 255;
    }
    gx_draw(st, v, 4, sIdx, 2);
}

/* How strongly the water mirrors at a corner (weak looking down, strong at a grazing angle, gone in fog), into the
 * corner's alpha, which held the fog's share there (gx_mirror_capture); the rest made ready for step 2's draw. */
static void gx_mirror_weight(GfxVertex *v, const float cam[3]) {
    float p[4], d[3], len, graze, weight = GXM_MIN;
    gx_mirror_mul(v, sGxbInv, p);
    if (__builtin_fabsf(p[3]) > 1e-20f) {
        d[0] = cam[0] - p[0] / p[3];
        d[1] = cam[1] - p[1] / p[3];
        d[2] = cam[2] - p[2] / p[3];
        len = __builtin_sqrtf(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
        graze = len > 1e-3f ? 1.0f - __builtin_fabsf(d[1]) / len : 0.0f;
        weight = GXM_MIN + (GXM_MAX - GXM_MIN) * graze * graze;
    }
    weight *= (float) (255 - v->a) * (1.0f / 255.0f);
    v->r = v->a; // (Kept for gx_mirror_split's middles: step 2 writes no colour)
    v->a = (u8) (weight * 255.0f);
    v->g = v->b = 255;
    v->u0 = v->v0 = v->u1 = v->v1 = 0.0f;
}

/* A water triangle (its corners weighted) into the pass's corners, cut in four while its weights are far apart.
 * Returns the corners held; a full buffer is drawn. */
static s32 gx_mirror_split(const GfxDrawState *st, const GfxVertex *t, const float cam[3], s32 depth, s32 n) {
    GfxVertex *sV = sGxbV;
    s32 lo = MIN(t[0].a, MIN(t[1].a, t[2].a)), hi = MAX(t[0].a, MAX(t[1].a, t[2].a)), k;
    if (depth < 4 && hi - lo > 24) {
        GfxVertex m[3], q[3];
        for (k = 0; k < 3; k++) {
            const GfxVertex *a = &t[k], *b = &t[(k + 1) % 3];
            m[k] = *a;
            m[k].x = (a->x + b->x) * 0.5f;
            m[k].y = (a->y + b->y) * 0.5f;
            m[k].z = (a->z + b->z) * 0.5f;
            m[k].w = (a->w + b->w) * 0.5f;
            m[k].a = (u8) ((a->r + b->r + 1) >> 1); // The fog's share
            gx_mirror_weight(&m[k], cam);
        }
        q[0] = t[0], q[1] = m[0], q[2] = m[2];
        n = gx_mirror_split(st, q, cam, depth + 1, n);
        q[0] = m[0], q[1] = t[1], q[2] = m[1];
        n = gx_mirror_split(st, q, cam, depth + 1, n);
        q[0] = m[2], q[1] = m[1], q[2] = t[2];
        n = gx_mirror_split(st, q, cam, depth + 1, n);
        q[0] = m[0], q[1] = m[1], q[2] = m[2];
        return gx_mirror_split(st, q, cam, depth + 1, n);
    }
    if (n + 3 > GFX_MAX_BATCH_VERTICES) {
        gx_sun_emit(st, sV, n / 3);
        sMir.stats[5] += (u32) n / 3;
        n = 0;
    }
    sV[n++] = t[0];
    sV[n++] = t[1];
    sV[n++] = t[2];
    return n;
}

static void gx_mirror_reset(void) {
    sMir.numVerts = sMir.numTris = sMir.numBatches = sMir.numWater = 0;
    sMir.full = FALSE;
}

/* The five steps above. flush: FALSE from gx_big_batch, where the batch that is being flushed stays as it is. */
static NOINLINE void gx_mirror_scene_end(s32 flush) {
    GfxVertex *sV = sGxbV;
    static float sYs[256];
    static const GfxCCEquation sShadeOnly = { GFX_CC_ZERO, GFX_CC_ZERO, GFX_CC_ZERO, GFX_CC_SHADE };
    float R[4][4], Rsky[4][4], cam[3], h, x0 = 1.0f, x1 = -1.0f, y0 = 1.0f, y1 = -1.0f, sign;
    GfxDrawState st;
    short scissor[4];
    s32 i, k, n = 0, b2, pass, *which;
    if (sMir.numWater == 0 || sMir.numBatches == 0 || !sGxbVpOk || __builtin_fabs(sGxbInvD[2][3]) < 1e-30) {
        gx_mirror_reset();
        return;
    }
    if (flush) {
        flush_batch();
    }
    // The camera, and which way round the inverse's w runs (from a corner in front of the camera)
    cam[0] = (float) (sGxbInvD[2][0] / sGxbInvD[2][3]);
    cam[1] = (float) (sGxbInvD[2][1] / sGxbInvD[2][3]);
    cam[2] = (float) (sGxbInvD[2][2] / sGxbInvD[2][3]);
    // The water's height: the middle one of its corners' (a few waves or a second pool don't move it)
    for (i = 0; i < sMir.numWater && n < 256; i += 1 + sMir.numWater / 256) {
        float p[4];
        gx_mirror_mul(&sMir.water[i], sGxbInv, p);
        if (__builtin_fabsf(p[3]) > 1e-20f) {
            float y = p[1] / p[3];
            s32 j = n++;
            while (j > 0 && sYs[j - 1] > y) {
                sYs[j] = sYs[j - 1];
                j--;
            }
            sYs[j] = y;
        }
    }
    if (n == 0) {
        gx_mirror_reset();
        return;
    }
    h = sYs[n / 2];
    if (cam[1] <= h + 2.0f) {
        gx_mirror_reset(); // Under the water
        return;
    }
    // The water's rows on the screen (every row when a corner is behind the camera)
    for (i = 0; i < sMir.numWater; i++) {
        const GfxVertex *v = &sMir.water[i];
        if (v->w < 1.0f) {
            x0 = y0 = -1.0f;
            x1 = y1 = 1.0f;
            break;
        }
        x0 = MIN(x0, v->x / v->w);
        x1 = MAX(x1, v->x / v->w);
        y0 = MIN(y0, v->y / v->w);
        y1 = MAX(y1, v->y / v->w);
    }
    __builtin_memcpy(scissor, sMir.waterState.scissor, sizeof(scissor));
    // (Rows only: in 3D each eye's picture is moved sideways by the backend, and the walk doesn't know how far)
    scissor[1] = MAX(scissor[1], (short) ((0.5f - y1 * 0.5f) * GFX_SCREEN_HEIGHT) - 1);
    scissor[3] = MIN(scissor[3], (short) ((0.5f - y0 * 0.5f) * GFX_SCREEN_HEIGHT) + 2);
    if (scissor[2] <= scissor[0] || scissor[3] <= scissor[1]) {
        gx_mirror_reset();
        return;
    }
    which = (s32 *) remote_begin(gfxb_gx_big_call, sizeof(s32));
    if (which != NULL) {
        *which = GFX_BIG_MIRROR;
        remote_end(which);
    }
    // 1. The alpha channel to 0
    gx_state_init(&st, NULL, GFX_BLEND_DSTA_ZERO);
    __builtin_memcpy(st.scissor, scissor, sizeof(scissor));
    gx_mirror_quad(&st);
    // 2. The water into it: how strongly each place mirrors
    gx_state_init(&st, NULL, GFX_BLEND_DSTA_SET);
    st.combiner.rgb[0] = sShadeOnly;
    st.depthTest = 1;
    st.decal = 1;
    st.cullMode = sMir.waterState.cullMode;
    __builtin_memcpy(st.scissor, scissor, sizeof(scissor));
    for (i = 0; i < sMir.numWater; i++) {
        gx_mirror_weight(&sMir.water[i], cam);
    }
    // (A weight is right at a corner and a straight line between corners, and the curve it follows is steep near the
    // camera: a sea made of a few big squares came out with almost no mirror image, Pirate Lagoon's. So a triangle
    // whose corners' weights are far apart is cut in four, and again, until they are near or it has been cut 4 times.)
    n = 0;
    for (i = 0; i + 2 < sMir.numWater; i += 3) {
        n = gx_mirror_split(&st, &sMir.water[i], cam, 0, n);
    }
    if (n > 0) {
        gx_sun_emit(&st, sV, n / 3);
        sMir.stats[5] += (u32) n / 3;
    }
    // 3. Depth cleared: a draw at the farthest depth, as the frame's own clear
    gx_state_init(&st, NULL, GFX_BLEND_KEEP);
    st.depthWrite = 1;
    st.decal = GFX_DEPTH_FAR;
    __builtin_memcpy(st.scissor, scissor, sizeof(scissor));
    gx_mirror_quad(&st);
    // 4. The scene, mirrored
    gx_mirror_matrix(UNLIKELY(sGxMirrorCheck == 2) ? 0.0f : h, R); // (2: broken on purpose, K6)
    gx_mirror_matrix(cam[1], Rsky); // The sky is all around the camera: mirrored about the camera's own height
    {
        float p[4];
        gx_mirror_mul(&sMir.water[0], sGxbInv, p);
        sign = p[3] < 0.0f ? -1.0f : 1.0f;
    }
    // (Twice. First for depth alone, then for the picture: a place on the water then takes the mirror image of the one
    // thing nearest there, once. Drawn once, each mirrored thing behind another was mixed in as well, and the water's
    // own share shrank with every layer until a sea was all mirror.)
    for (pass = 0; pass < 2; pass++) {
        for (b2 = 0; b2 < sMir.numBatches; b2++) {
            const GxMirBatch *b = &sMir.batches[b2];
            const GfxVertex *bv = &sMir.verts[b->firstVert];
            const u16 *idx = &sMir.idx[b->firstIdx];
            s32 sky = b->kind == PORT_DRAW_SKY, t;
            float(*m)[4] = sky ? Rsky : R;
            if (pass == 0 && (sky || !b->st.depthTest || !b->st.depthWrite)) {
                continue;
            }
            st = b->st;
            st.blend = pass == 0 ? GFX_BLEND_KEEP : GFX_BLEND_DSTA_MIX;
            if (sky) {
                st.depthTest = 1; // Where nothing else is mirrored: at the farthest depth, which step 3 left there
                st.depthWrite = 0;
                st.decal = GFX_DEPTH_FAR;
            }
            if (b->st.blend == GFX_BLEND_ALPHA_CVG && !st.alphaTest) {
                st.alphaTest = 1;
                st.alphaRef = 128;
            }
            st.cullMode = st.cullMode == 1 ? 2 : (st.cullMode == 2 ? 1 : 0);
            __builtin_memcpy(st.scissor, scissor, sizeof(scissor));
            n = 0;
            for (t = 0; t < b->numTris; t++) {
                GfxVertex in[3], poly[4];
                float dist[3];
                s32 np = 0, below = 0;
                for (k = 0; k < 3; k++) {
                    float p[4];
                    in[k] = bv[idx[t * 3 + k]];
                    gx_mirror_mul(&in[k], sGxbInv, p);
                    dist[k] = sky ? 1.0f : sign * (p[1] - h * p[3]); // Above the water: more than 0
                    below += dist[k] < 0.0f;
                }
                if (below == 3) {
                    continue;
                }
                for (k = 0; k < 3 && below; k++) {
                    const GfxVertex *a = &in[k], *c = &in[(k + 1) % 3];
                    float da = dist[k], dc = dist[(k + 1) % 3];
                    if (da >= 0.0f) {
                        poly[np++] = *a;
                    }
                    if ((da >= 0.0f) != (dc >= 0.0f)) {
                        float s2 = da / (da - dc);
                        GfxVertex *o = &poly[np++];
                        o->x = a->x + (c->x - a->x) * s2;
                        o->y = a->y + (c->y - a->y) * s2;
                        o->z = a->z + (c->z - a->z) * s2;
                        o->w = a->w + (c->w - a->w) * s2;
                        o->u0 = a->u0 + (c->u0 - a->u0) * s2;
                        o->v0 = a->v0 + (c->v0 - a->v0) * s2;
                        o->u1 = a->u1 + (c->u1 - a->u1) * s2;
                        o->v1 = a->v1 + (c->v1 - a->v1) * s2;
                        o->r = (u8) (a->r + (c->r - a->r) * s2);
                        o->g = (u8) (a->g + (c->g - a->g) * s2);
                        o->b = (u8) (a->b + (c->b - a->b) * s2);
                        o->a = (u8) (a->a + (c->a - a->a) * s2);
                    }
                }
                if (!below) {
                    poly[0] = in[0], poly[1] = in[1], poly[2] = in[2];
                    np = 3;
                }
                if (n + 6 > GFX_MAX_BATCH_VERTICES) {
                    gx_sun_emit(&st, sV, n / 3);
                    sMir.stats[3] += (u32) (pass * n) / 3;
                    n = 0;
                }
                for (k = 0; k < (np == 4 ? 6 : 3); k++) {
                    static const u8 sFan[6] = { 0, 1, 2, 0, 2, 3 };
                    const GfxVertex *src = &poly[sFan[k]];
                    GfxVertex *o = &sV[n];
                    float c[4];
                    gx_mirror_mul(src, m, c);
                    if (UNLIKELY(sGxMirrorCheck) && pass == 1 && !sky && (n & 7) == 0) {
                        gx_mirror_check(src, c, h);
                    }
                    *o = *src;
                    o->x = c[0];
                    o->y = c[1];
                    o->z = c[2];
                    o->w = c[3];
                    n++;
                }
            }
            if (n > 0) {
                gx_sun_emit(&st, sV, n / 3);
                sMir.stats[3] += (u32) (pass * n) / 3;
            }
        }
    }
    // 5. The scene's own depth back
    gx_state_init(&st, NULL, GFX_BLEND_KEEP);
    st.depthWrite = 1;
    st.decal = GFX_DEPTH_FAR;
    __builtin_memcpy(st.scissor, scissor, sizeof(scissor));
    gx_mirror_quad(&st);
    for (b2 = 0; b2 < sMir.numBatches; b2++) {
        const GxMirBatch *b = &sMir.batches[b2];
        if (b->kind == PORT_DRAW_SKY || !b->st.depthWrite) {
            continue;
        }
        st = b->st;
        st.blend = GFX_BLEND_KEEP;
        if (b->st.blend == GFX_BLEND_ALPHA_CVG && !st.alphaTest) {
            st.alphaTest = 1;
            st.alphaRef = 128;
        }
        __builtin_memcpy(st.scissor, scissor, sizeof(scissor));
        gx_draw(&st, &sMir.verts[b->firstVert], b->numVerts, &sMir.idx[b->firstIdx], b->numTris);
    }
    sMir.done = TRUE;
    sMir.stats[0]++;
    sMir.stats[1] += (u32) sMir.numBatches;
    sMir.stats[2] += (u32) sMir.numTris;
    sMir.stats[4] += (u32) sMir.full;
    gx_mirror_reset();
}

static void gx_mirror_frame_end(void) {
    if (sFrameCount % 600 == 0) {
        plat_log("gx mirror water: %u frames with a mirror image, %u batches kept (%u triangles), %u triangles drawn, "
                 "%u water triangles marked, %u frames out of room, %u water batches after the mirror image",
                 (unsigned) sMir.stats[0], (unsigned) sMir.stats[1], (unsigned) sMir.stats[2],
                 (unsigned) sMir.stats[3], (unsigned) sMir.stats[5], (unsigned) sMir.stats[4],
                 (unsigned) sMir.stats[6]);
        if (sGxMirrorCheck) {
            plat_log("gx mirror check: %u corners measured, %u wrong%s", (unsigned) sGxMirChecked,
                     (unsigned) sGxMirWrong, sGxMirrorCheck == 2 ? " (broken on purpose, DKR_GX_MIRROR_CHECK=2)" : "");
        }
    }
}

/******************************** Both: the walk's hooks ********************************/

/* Once a walk frame, from gx_fx_frame. Returns whether either is on. */
static NOINLINE s32 gx_big_frame(void) {
    s32 sun = gx_get(GX_SUN_SHADOWS) != 0, mirror = gx_get(GX_MIRROR) != 0;
    if (REF_ACTIVE() || UNLIKELY(sTracing) || (!sun && !mirror) || !gx_big_alloc()) {
        sGxSunOn = sGxMirrorOn = sGxBigOn = FALSE;
        return FALSE;
    }
    sGxbVpOk = FALSE;
    sGxSunOn = FALSE;
    gx_mirror_reset();
    sMir.done = FALSE;
    if (mirror && !sMir.made) {
        sMir.verts = plat_malloc(GXM_VERTS * sizeof(GfxVertex));
        sMir.idx = plat_malloc(GXM_TRIS * 3 * sizeof(u16));
        sMir.batches = plat_malloc(GXM_BATCHES * sizeof(GxMirBatch));
        sMir.water = plat_malloc(GXM_WATER_VERTS * sizeof(GfxVertex));
        sMir.made = sMir.verts != NULL && sMir.idx != NULL && sMir.batches != NULL && sMir.water != NULL ? 1 : -1;
        if (sMir.made < 0) {
            plat_log("gx mirror water: no memory; off");
        }
    }
    if (mirror) {
        sGxMirrorCheck = plat_switch("DKR_GX_MIRROR_CHECK", 0);
    }
    sGxMirrorOn = mirror && sMir.made > 0 && gfxb_gx_big_ok(GFX_BIG_MIRROR);
    sSun.tris = sSun.roofed = sSun.numGroups = sSun.numTrees = sSun.numBlobs = 0;
    sSun.fog.fogEnabled = 0;
    sSun.through = FALSE;
    gx_sun_group_end();
    if (sun) {
        /* Daytime, open-air levels only: the hub, Fossil Canyon, Pirate Lagoon, Ancient Lake, Whale Bay, Snowball
         * Valley, Crescent Island, Greenwood Village, Boulder Canyon, Windmill Plains and Jungle Falls. A night
         * (Walrus Cove's and Everfrost Peak's skies are), cave, castle or space level has no sun to cast from. */
        static const u32 sDay = 1u << 0 | 1u << 3 | 1u << 4 | 1u << 5 | 1u << 8 | 1u << 9 | 1u << 10 | 1u << 18 |
                                1u << 19 | 1u << 20 | 1u << 29;
        s32 id = level_id();
        sun = id >= 0 && id < 32 && (sDay >> id & 1);
    }
    if (sun) {
        LevelModel *lm = get_current_level_model();
        sGxSunCheck = plat_switch("DKR_GX_SUN_SHADOWS_CHECK", 0);
        if (lm != NULL && lm->numberOfSegments > 0 && (lm != sSun.key || gx_sun_sig(lm) != sSun.sig)) {
            gx_sun_bake(lm);
        }
        sGxSunOn = lm != NULL && lm == sSun.key && sSun.made > 0 && gfxb_gx_big_ok(GFX_BIG_SUN);
        sSun.stats[0] += (u32) sGxSunOn;
    }
    sGxBigOn = sGxSunOn || sGxMirrorOn;
    return sGxBigOn;
}

/* From flush_cpu_batch, before the batch is drawn or held. TRUE: the batch is left out. */
static NOINLINE s32 gx_big_batch(void) {
    if (sBatchState.flat || sBatchPoints || sBatchTable) {
        return FALSE;
    }
    if (sGxMirrorOn) {
        if (sMir.numWater > 0 && !sGxWater && sDrawKind != PORT_DRAW_SEE_THROUGH) {
            gx_mirror_scene_end(FALSE); // The track's water is drawn: the mirror image, before what lies on top
        }
        sMir.stats[6] += (u32) (sMir.done && sGxWater);
        gx_mirror_capture(); // (Before the camera's matrix is known: the sky comes first)
    }
    if (!sGxbVpOk) {
        if (sDrawKind == PORT_DRAW_TRACK) {
            gx_big_vp();
        }
        if (!sGxbVpOk) {
            return FALSE;
        }
    }
    if (sGxSunOn) {
        // The shadows gathered so far are drawn whenever the frame goes from solid things to see-through ones (water,
        // a waterfall, glass) or back: before the see-through thing, or it would be darkened by the shadow on the
        // rock behind it (a grey sliver on Crescent Island's waterfall); and the water's own before the spray on it.
        s32 through = sGxWater || sDrawKind == PORT_DRAW_SEE_THROUGH;
        if (through != sSun.through) {
            sSun.through = through;
            gx_sun_scene_end(FALSE);
        }
        if (sDrawKind == PORT_DRAW_TRACK) {
            gx_sun_receivers();
        } else if (sDrawKind == PORT_DRAW_SHADOWS) {
            return gx_sun_blob();
        } else if (sDrawKind == PORT_DRAW_RACERS || sDrawKind == PORT_DRAW_OBJECTS) {
            gx_sun_caster();
        }
    }
    return FALSE;
}

/* From gx_fx_kind, at every tag: a batch is one kind and one object; the scene ends at the HUD's first tag. */
static NOINLINE void gx_big_tag(u32 tag) {
    u32 kind = tag & (PROF_KINDS - 1);
    flush_batch();
    if (sGxSunOn) {
        gx_sun_group_end();
        if (kind == PORT_DRAW_HUD && sGxbVpOk) {
            gx_sun_scene_end(TRUE);
        }
    }
    if (sGxMirrorOn && kind == PORT_DRAW_HUD) {
        gx_mirror_scene_end(TRUE);
    }
}

static NOINLINE void gx_big_frame_end(void) {
    if (sGxSunOn) {
        flush_batch();
        if (sGxbVpOk) {
            gx_sun_scene_end(TRUE);
        }
        if (sFrameCount % 600 == 0) {
            plat_log("gx sun shadows: %u frames, %u ground triangles (%u times no room), %u outlines, %u trees, round "
                     "shadows %u replaced and %u kept, %u bakes",
                     (unsigned) sSun.stats[0], (unsigned) sSun.stats[1], (unsigned) sSun.stats[2],
                     (unsigned) sSun.stats[3], (unsigned) sSun.stats[4], (unsigned) sSun.stats[5],
                     (unsigned) sSun.stats[6], (unsigned) sSun.stats[7]);
            if (sGxSunCheck) {
                plat_log("gx sun check: %u corners measured, %u wrong%s", (unsigned) sGxSunChecked,
                         (unsigned) sGxSunWrong,
                         sGxSunCheck == 2 ? " (broken on purpose, DKR_GX_SUN_SHADOWS_CHECK=2)" : "");
            }
        }
    }
    if (sGxMirrorOn) {
        flush_batch();
        gx_mirror_scene_end(TRUE);
        gx_mirror_frame_end();
    }
}
