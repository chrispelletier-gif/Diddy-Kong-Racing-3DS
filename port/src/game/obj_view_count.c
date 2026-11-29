/*
 * DKR_OBJ_VIEW_COUNT=1 (host only, P71 candidate 1's first experiment, proposals/3ds-shader-occlusion-lighting-p71.md):
 * how much of the racers', objects' and shadows' work a conservative view test would leave out, and how often it
 * would be wrong. No behaviour change: everything is still built and drawn.
 *
 * DKR never tests an object against the view: render_level_geometry_and_objects (tracks.c) draws every object in a
 * visible segment and inside its draw distance, and only the walk throws away what lands off the screen. Here, per
 * object drawn each frame (tracks.c's object loops):
 *  - the test: a bounding sphere (centre: the object's position; radius: its model's widest vertex, times its scale,
 *    times a margin) against the view's left, right, top, bottom and near planes (the camera's view-projection, the
 *    one mtx_cam_push uses). "Culled" = wholly outside one plane. Also against the last scene's planes ("stale":
 *    the camera moved a frame since the test).
 *  - the truth: the pixels the object's draws rasterized in the host's software renderer (gfx_soft.c, before the
 *    depth test, so an object hidden behind the track still counts as on the screen), and the triangles the walk took
 *    for it (gfx_rdp.c). The tag before the object's draws (port_drawtag.h PORT_OVC_TAG) carries the test's verdict to
 *    the renderer, which flushes its batch at each tag so that no draw mixes two objects.
 *  - a miss: culled, but it put a pixel on the screen (the cull would have made it pop).
 * Racers: the model radius x DKR_OBJ_VIEW_COUNT_RACER_MARGIN (default 1.5: wheels, heads, held weapons); other 3D
 * models x DKR_OBJ_VIEW_COUNT_MARGIN (default 1.0); shields and magnets: the racer's sphere x
 * DKR_OBJ_VIEW_COUNT_PARTS_MARGIN (default 3.0). Shadows: the box shadow_generate searches (x/z +-10 x scale x 1.4,
 * the shadow's y range) in a sphere. Billboards, particles, misc models and the sky have no bound: never culled,
 * only their truth is counted (the "effects" line says what culling them could have saved).
 * Radii: a model's base mesh, plus (for animated ones) every vertex buffer it has been drawn with so far (what a
 * load-time pass over all its animation frames would find, from the frames seen). Held out: DKR_OBJ_VIEW_COUNT_SAVE=
 * path writes the radii at exit; DKR_OBJ_VIEW_COUNT_LOAD=path reads them and stops learning, so a second run's
 * misses are those of a table made from other races (models it lacks use their base mesh).
 * Logged per level and at exit ("ovc" lines): per class the objects a frame, the walk's triangles, the share culled
 * (objects and triangles), the misses (share of culled objects, and pixels), the stale misses; per camera segment the
 * racer + object triangle share culled; the behaviours that missed. Stop lines (P71): under 8% of racer + object
 * walk triangles culled = not worth a cull; any miss rate over 8% = unsafe; "verdict" says which.
 * Rule K6: DKR_OBJ_VIEW_COUNT_BREAK=1 shrinks every sphere to half (the plan's break of the cull's own check): the
 * miss detection must report misses ("check FAILED"). Run with the native renderer's defaults; the count turns
 * DKR_OPAQUE_SORT and DKR_FLAT_FRAME off itself (their buckets mix objects' draws).
 */
#ifdef PORT_OBJ_VIEW_COUNT
#include <ultra64.h>
#include "types.h"
#include "structs.h"
#include "objects.h"
#include "object_models.h"
#include "port.h"
#include "port_drawtag.h"
#include "plat/plat.h"
#include <stdlib.h>
#include <stdio.h>

#define OVC_MODELS 4096 /* A power of two */
#define OVC_SEGS 128
#define OVC_BHV 128

unsigned long long gPortOvcPixels;

typedef struct {
    unsigned int key; /* objectID << 8 | model index, + 1; 0: free */
    float radius;
    unsigned char frozen; /* From DKR_OBJ_VIEW_COUNT_LOAD: no learning */
} OvcModel;

typedef struct {
    unsigned long long inst, tris, pixels, visible, culled, culledTris, miss, missPixels, stale, staleMiss, noBound,
        oracleOff, oracleOffTris, both, bothTris, tight, tightTris, tightMiss;
} OvcClass;

typedef struct {
    unsigned long long frames, tris, culledTris;
} OvcSeg;

typedef struct {
    unsigned long long culled, miss, maxMissPixels;
} OvcBhv;

typedef struct {
    unsigned long long frames;
    OvcClass cls[OVC_CLASSES];
    OvcSeg seg[OVC_SEGS];
    OvcBhv bhv[OVC_CLASSES][OVC_BHV];
} OvcSums;

int atexit(void (*fn)(void)); /* (stdlib.h here is libultra's) */
static int sOn = -1, sBreak, sFrozen;
static float sMargin = 1.0f, sRacerMargin = 1.5f, sPartsMargin = 3.0f;
static const char *sSavePath;
static OvcModel sModels[OVC_MODELS];
static float sPlanes[5][4], sStale[5][4];
static int sHaveStale, sLevelId = -1, sCamSeg = 127;
/* Renderer side */
static OvcSums sLevel, sAll;
static int sLevelOfSums = -1, sCurSeg = 127, sAnyLevel;
static unsigned int sCur = PORT_OVC_END; /* The tag whose draws are coming in */
static unsigned long long sPixelsAtTag;

static float envf(const char *name, float def) {
    const char *e = plat_getenv(name);
    return e != NULL ? (float) atof(e) : def;
}

static OvcModel *model_slot(unsigned int key) {
    unsigned int h = (key * 2654435761u) & (OVC_MODELS - 1), n;
    for (n = 0; n < OVC_MODELS; n++) {
        OvcModel *m = &sModels[(h + n) & (OVC_MODELS - 1)];
        if (m->key == key || m->key == 0) {
            return m;
        }
    }
    return NULL;
}

int port_ovc_io_load(const char *path, unsigned int *keys, float *radii, int max); /* port/host/ovc_io.c */
int port_ovc_io_save(const char *path, const unsigned int *keys, const float *radii, int n);
static unsigned int sIoKeys[OVC_MODELS];
static float sIoRadii[OVC_MODELS];

static void save_table(void) {
    int i, n = 0;
    if (sSavePath == NULL) {
        return;
    }
    for (i = 0; i < OVC_MODELS; i++) {
        if (sModels[i].key != 0) {
            sIoKeys[n] = sModels[i].key;
            sIoRadii[n++] = sModels[i].radius;
        }
    }
    plat_log("ovc: %d model radii saved to %s (%d)", n, sSavePath, port_ovc_io_save(sSavePath, sIoKeys, sIoRadii, n));
}

static void log_sums(const char *what, const OvcSums *s);

static void at_exit(void) {
    if (sLevelOfSums >= 0 && sLevel.frames > 0) {
        log_sums("level", &sLevel);
    }
    if (sAnyLevel) {
        log_sums("all levels", &sAll);
    }
    save_table();
}

int port_ovc_on(void) {
    if (sOn < 0) {
        const char *e = plat_getenv("DKR_OBJ_VIEW_COUNT");
        sOn = e != NULL && atoi(e) != 0;
        if (sOn) {
            e = plat_getenv("DKR_OBJ_VIEW_COUNT_BREAK");
            sBreak = e != NULL && atoi(e) != 0;
            sMargin = envf("DKR_OBJ_VIEW_COUNT_MARGIN", 1.0f);
            sRacerMargin = envf("DKR_OBJ_VIEW_COUNT_RACER_MARGIN", 1.5f);
            sPartsMargin = envf("DKR_OBJ_VIEW_COUNT_PARTS_MARGIN", 3.0f);
            sSavePath = plat_getenv("DKR_OBJ_VIEW_COUNT_SAVE");
            e = plat_getenv("DKR_OBJ_VIEW_COUNT_LOAD");
            if (e != NULL) {
                int n = port_ovc_io_load(e, sIoKeys, sIoRadii, OVC_MODELS), i;
                for (i = 0; i < n; i++) {
                    OvcModel *m = model_slot(sIoKeys[i]);
                    if (m != NULL) {
                        m->key = sIoKeys[i];
                        m->radius = sIoRadii[i];
                        m->frozen = 1;
                    }
                }
                sFrozen = 1;
                plat_log("ovc: %d model radii loaded from %s (held out: no learning)", n, e);
            }
            plat_log("ovc: on; margins racer %.2f, objects %.2f, racer parts %.2f%s", sRacerMargin, sMargin,
                     sPartsMargin, sBreak ? "; BREAK (K6): spheres at half size" : "");
            atexit(at_exit);
        }
    }
    return sOn;
}

/* The view's planes, a x + b y + c z + d >= 0 inside, normalised; from a row-vector matrix (clip = [x y z 1] M). */
static void planes_from(const float *vp, float out[5][4]) {
    static const float sx[5] = { 1, -1, 0, 0, 0 }, sy[5] = { 0, 0, 1, -1, 0 };
    int p, i;
    for (p = 0; p < 5; p++) {
        float len;
        for (i = 0; i < 4; i++) {
            // x + w >= 0, w - x >= 0, y + w >= 0, w - y >= 0, w >= 0 (the near side: the renderer cuts at w = 0.001)
            out[p][i] = vp[i * 4 + 3] + sx[p] * vp[i * 4 + 0] + sy[p] * vp[i * 4 + 1];
        }
        len = __builtin_sqrtf(out[p][0] * out[p][0] + out[p][1] * out[p][1] + out[p][2] * out[p][2]);
        if (len > 0.0f) {
            for (i = 0; i < 4; i++) {
                out[p][i] /= len;
            }
        }
    }
}

void port_ovc_frame(const float *viewProj, int levelId, int cameraSegment) {
    if (!port_ovc_on()) {
        return;
    }
    if (levelId != sLevelId) {
        sHaveStale = 0;
    } else {
        __builtin_memcpy(sStale, sPlanes, sizeof(sStale));
        sHaveStale = 1;
    }
    planes_from(viewProj, sPlanes);
    sLevelId = levelId;
    sCamSeg = cameraSegment < 0 || cameraSegment > 126 ? 127 : cameraSegment;
}

unsigned int port_ovc_frame_tag(void) {
    return PORT_OVC_TAG | 0x8000 | ((unsigned int) sCamSeg << 8) | ((unsigned int) sLevelId & 0xFF);
}

static float verts_radius(const Vertex *v, int n) {
    float best = 0.0f;
    int i;
    for (i = 0; i < n; i++) {
        float d = (float) v[i].x * v[i].x + (float) v[i].y * v[i].y + (float) v[i].z * v[i].z;
        if (d > best) {
            best = d;
        }
    }
    return __builtin_sqrtf(best);
}

/* The model's radius in its own units (0: no bound). */
static float model_radius(Object *obj) {
    ModelInstance *mi;
    ObjectModel *m;
    OvcModel *slot;
    unsigned int key;
    float off;
    if (obj->header == NULL || obj->header->modelType != OBJECT_MODEL_TYPE_3D_MODEL || obj->modelInstances == NULL ||
        obj->modelIndex < 0) {
        return 0.0f;
    }
    mi = obj->modelInstances[obj->modelIndex];
    if (mi == NULL || (m = mi->objModel) == NULL || m->vertices == NULL || m->numberOfVertices <= 0) {
        return 0.0f;
    }
    key = (((unsigned int) obj->objectID & 0xFFFF) << 8 | ((unsigned int) obj->modelIndex & 0xFF)) + 1;
    slot = model_slot(key);
    if (slot == NULL) {
        return 0.0f;
    }
    if (slot->key == 0) {
        slot->key = key;
        slot->radius = verts_radius(m->vertices, m->numberOfVertices);
        slot->frozen = (unsigned char) sFrozen;
    }
    if (!slot->frozen && mi->modelType == MODELTYPE_ANIMATED && mi->animationTaskNum >= 0 &&
        mi->animationTaskNum < 3 && mi->vertices[mi->animationTaskNum] != NULL) {
        float r = verts_radius(mi->vertices[mi->animationTaskNum], m->numberOfVertices);
        if (r > slot->radius) {
            slot->radius = r;
        }
    }
    off = __builtin_sqrtf((float) mi->offsetX * mi->offsetX + (float) mi->offsetY * mi->offsetY +
                          (float) mi->offsetZ * mi->offsetZ);
    return slot->radius + off;
}

/* Bit 0: wholly outside one of these planes. */
static int sphere_out(float planes[5][4], float x, float y, float z, float r) {
    int p;
    for (p = 0; p < 5; p++) {
        if (planes[p][0] * x + planes[p][1] * y + planes[p][2] * z + planes[p][3] < -r) {
            return 1;
        }
    }
    return 0;
}

/*
 * Tag layout (low 16 bits): bit 15 the scene's first tag (bits 0-7 level, 8-14 camera segment); else bits 0-6 the
 * behaviour, 7-9 the class, 10 culled, 11 culled by the last scene's planes, 12 has a bound, 13 culled with the
 * sphere at 3/4 size (how much room the margin leaves), 14 no object.
 */
unsigned int port_ovc_object(const void *objPtr, int cls) {
    Object *obj = (Object *) objPtr;
    float x, y, z, r = 0.0f;
    unsigned int tag;
    if (obj == NULL) {
        return PORT_OVC_END;
    }
    tag = PORT_OVC_TAG | ((unsigned int) cls << 7) | ((unsigned int) obj->behaviorId & 0x7F);
    x = obj->trans.x_position;
    y = obj->trans.y_position;
    z = obj->trans.z_position;
    if (cls == OVC_SHADOW) {
        float w, h;
        if (obj->shadow == NULL || obj->header == NULL) {
            return tag;
        }
        w = obj->shadow->scale * 10.0f * 1.4f; // shadow_generate's half width (1.4: the big characters cheat)
        h = (float) (obj->header->unk44 - obj->header->unk42) * 0.5f;
        if (h < 0.0f) {
            h = -h;
        }
        y += (obj->header->unk44 + obj->header->unk42) * 0.5f;
        r = __builtin_sqrtf(2.0f * w * w + h * h);
    } else if (cls == OVC_RACER || cls == OVC_OBJECT || cls == OVC_RACER_PARTS) {
        float scale = obj->trans.scale;
        r = model_radius(obj) * (scale > 0.0f ? scale : 1.0f);
        r *= cls == OVC_RACER ? sRacerMargin : cls == OVC_RACER_PARTS ? sRacerMargin * sPartsMargin : sMargin;
    }
    if (r <= 0.0f) {
        return tag; // No bound: never culled
    }
    if (sBreak) {
        r *= 0.5f;
    }
    tag |= 0x1000;
    if (sphere_out(sPlanes, x, y, z, r)) {
        tag |= 0x400;
    }
    if (sHaveStale && sphere_out(sStale, x, y, z, r)) {
        tag |= 0x800;
    }
    if (sphere_out(sPlanes, x, y, z, r * 0.75f)) {
        tag |= 0x2000;
    }
    return tag;
}

/* ---- Renderer side ---- */

static void pct_line(char *out, const OvcClass *c, double f) {
    double inst = (double) c->inst, tris = (double) c->tris;
    sprintf(out,
             "%.1f objects / %.0f tris a frame; culled %.1f%% of objects, %.1f%% of tris; misses %llu (%.2f%% of "
             "culled, %llu px); stale misses %llu (%.2f%% of stale culled); culled by both scenes' planes %.1f%% of "
             "tris; at 3/4 radius %.1f%% of tris, %llu misses; no bound %.1f%%; wholly off screen by pixels %.1f%% of "
             "objects, %.1f%% of tris",
             inst * f, tris * f, inst > 0 ? 100.0 * c->culled / inst : 0.0, tris > 0 ? 100.0 * c->culledTris / tris : 0.0,
             c->miss, c->culled ? 100.0 * c->miss / c->culled : 0.0, c->missPixels, c->staleMiss,
             c->stale ? 100.0 * c->staleMiss / c->stale : 0.0, tris > 0 ? 100.0 * c->bothTris / tris : 0.0,
             tris > 0 ? 100.0 * c->tightTris / tris : 0.0, c->tightMiss, inst > 0 ? 100.0 * c->noBound / inst : 0.0,
             inst > 0 ? 100.0 * c->oracleOff / inst : 0.0, tris > 0 ? 100.0 * c->oracleOffTris / tris : 0.0);
}

static void log_sums(const char *what, const OvcSums *s) {
    static const char *const sNames[OVC_CLASSES] = { "racers", "objects", "effects", "shadows", "racer parts" };
    char line[768];
    double f = s->frames > 0 ? 1.0 / s->frames : 0.0;
    unsigned long long tris = 0, culledTris = 0, culled = 0, miss = 0, staleCulled = 0, staleMiss = 0;
    double segMin = 101.0, segMax = -1.0;
    int k, b, segs = 0;
    const char *level = what;
    plat_log("ovc %s %d (%llu frames%s):", level, s == &sAll ? -1 : sLevelOfSums, s->frames,
             sFrozen ? ", held-out radii" : "");
    for (k = 0; k < OVC_CLASSES; k++) {
        pct_line(line, &s->cls[k], f);
        plat_log("ovc   %-11s %s", sNames[k], line);
    }
    for (k = 0; k < OVC_CLASSES; k++) {
        if (k == OVC_EFFECT) {
            continue;
        }
        culled += s->cls[k].culled;
        miss += s->cls[k].miss;
        staleCulled += s->cls[k].stale;
        staleMiss += s->cls[k].staleMiss;
        if (k == OVC_RACER || k == OVC_OBJECT) {
            tris += s->cls[k].tris;
            culledTris += s->cls[k].culledTris;
        }
    }
    for (k = 0; k < OVC_SEGS; k++) {
        const OvcSeg *g = &s->seg[k];
        double share;
        if (g->frames < 30 || g->tris == 0) {
            continue;
        }
        share = 100.0 * g->culledTris / g->tris;
        segMin = share < segMin ? share : segMin;
        segMax = share > segMax ? share : segMax;
        segs++;
    }
    plat_log("ovc   per camera segment (%d with 30+ frames): racer + object tris culled %.1f..%.1f%%", segs,
             segs ? segMin : 0.0, segs ? segMax : 0.0);
    for (k = 0; k < OVC_CLASSES; k++) {
        for (b = 0; b < OVC_BHV; b++) {
            const OvcBhv *h = &s->bhv[k][b];
            if (h->miss > 0) {
                plat_log("ovc   missed: %s behaviour %d: %llu of %llu culled (most pixels %llu)", sNames[k], b, h->miss,
                         h->culled, h->maxMissPixels);
            }
        }
    }
    {
        double gain = tris ? 100.0 * culledTris / tris : 0.0, missRate = culled ? 100.0 * miss / culled : 0.0,
               staleRate = staleCulled ? 100.0 * staleMiss / staleCulled : 0.0;
        plat_log("ovc   verdict: racer + object tris culled %.1f%% (stop line 8%%: %s); misses %.2f%% of culled, stale "
                 "%.2f%% (stop line 8%%: %s); check %s",
                 gain, gain >= 8.0 ? "worth it" : "NOT worth it", missRate, staleRate,
                 missRate < 8.0 && staleRate < 8.0 ? "safe" : "UNSAFE",
                 miss == 0 ? "ok (no culled object drew a pixel)" : "FAILED (culled objects drew pixels)");
    }
}

static void finish(unsigned int walkTris) {
    unsigned int tag = sCur;
    unsigned long long px = gPortOvcPixels - sPixelsAtTag;
    int cls, bhv, culled, stale;
    OvcSums *sums[2] = { &sLevel, &sAll };
    int i;
    if ((tag & 0xC000) || sLevelOfSums < 0 || (walkTris == 0 && px == 0)) {
        return; // No object, or it drew nothing (nothing to save)
    }
    cls = (tag >> 7) & 7;
    bhv = tag & 0x7F;
    culled = (tag & 0x400) != 0;
    stale = (tag & 0x800) != 0;
    if (cls >= OVC_CLASSES) {
        return;
    }
    for (i = 0; i < 2; i++) {
        OvcClass *c = &sums[i]->cls[cls];
        c->inst++;
        c->tris += walkTris;
        c->pixels += px;
        c->visible += px > 0;
        c->noBound += !(tag & 0x1000);
        if (px == 0) {
            c->oracleOff++;
            c->oracleOffTris += walkTris;
        }
        if (culled) {
            c->culled++;
            c->culledTris += walkTris;
            sums[i]->bhv[cls][bhv].culled++;
            if (px > 0) {
                c->miss++;
                c->missPixels += px;
                sums[i]->bhv[cls][bhv].miss++;
                if (px > sums[i]->bhv[cls][bhv].maxMissPixels) {
                    sums[i]->bhv[cls][bhv].maxMissPixels = px;
                }
            }
        }
        if (stale) {
            c->stale++;
            c->staleMiss += px > 0;
        }
        if (stale && culled) {
            c->both++;
            c->bothTris += walkTris;
        }
        if (tag & 0x2000) {
            c->tight++;
            c->tightTris += walkTris;
            c->tightMiss += px > 0;
        }
        if (cls == OVC_RACER || cls == OVC_OBJECT) {
            sums[i]->seg[sCurSeg].tris += walkTris;
            sums[i]->seg[sCurSeg].culledTris += culled ? walkTris : 0;
        }
    }
}

void port_ovc_mark(unsigned int tag, unsigned int walkTris) {
    finish(walkTris);
    if (tag & 0x8000) {
        int level = (int) (tag & 0xFF), seg = (int) ((tag >> 8) & 0x7F);
        if (level != sLevelOfSums) {
            if (sLevelOfSums >= 0 && sLevel.frames > 0) {
                log_sums("level", &sLevel);
            }
            __builtin_memset(&sLevel, 0, sizeof(sLevel));
            sLevelOfSums = level;
        }
        sAnyLevel = 1;
        sLevel.frames++;
        sAll.frames++;
        sLevel.seg[seg].frames++;
        sAll.seg[seg].frames++;
        sCurSeg = seg;
    }
    sCur = tag;
    sPixelsAtTag = gPortOvcPixels;
}

void port_ovc_mark_call(void *payload) {
    const unsigned int *p = (const unsigned int *) payload;
    port_ovc_mark(p[0], p[1]);
}
#endif
