/*
 * DKR_OBJ_VIEW_CULL (P71 candidate 1, proposals/3ds-shader-occlusion-lighting-p71.md; host count in
 * proposals/3ds-p71-obj-view-host-count.md): scenery objects wholly off the screen are not drawn. On by default on
 * an Old 3DS since Bench 16 (run 75, issue #649: Whale Bay game core -0.3..-0.4 ms, renderer -0.2 ms, Jungle Falls ~0,
 * self-check 0 wrong); off on a New 3DS (not benched there). DKR_OBJ_VIEW_CULL=0 rolls it back.
 *
 * DKR never tests an object against the view: render_level_geometry_and_objects (tracks.c) draws every object in a
 * visible segment and inside its draw distance, and the walk then throws away the ones that land off the screen. The
 * host count found that on Whale Bay 43-46% of the scenery objects' triangles (Jungle Falls 25-33%) come from objects
 * wholly outside the view, and racers and shadows too few to be worth it. So this is objects only: no racers, no
 * shadows, no particles, billboards or the sky.
 *
 * A late cull: render_3d_model (objects.c) runs its state block unchanged (animation timer, obj_animate, the shading,
 * door numbers, texture animation), then asks port_ovcull_skip whether to stop there, before the matrix push and the
 * display list. So an object looks the same the frame it comes back on the screen as without the cull, and only the
 * matrix, its display list and the walk's work for it are saved.
 *
 * The test: a sphere around the object's origin, radius = its widest vertex in the very vertex buffer it would draw
 * this frame (animated models: measured every frame from that buffer; still ones: once a model, from the model's
 * vertices), times its scale (and the Y stretch), plus a small margin for the fixed-point matrix, against the left,
 * right, top, bottom and near (w >= 0) planes of the camera this list is being built with (gViewProjMatrixF, the one
 * mtx_cam_push uses). Culled = wholly outside one plane: then every vertex is outside that plane, so no triangle of it
 * can reach the screen. Not culled: racers (their head matrix, wheels and held items), objects with attach points
 * (their sprites keep state: properties.common.unk0), objects under a parent matrix, two or more viewports, 3D.
 *
 * With the 60 Hz picture (DKR_INTERP60) each frame is also shown half a step away (gfx_interp.inc: C' = (C + P) / 2
 * interpolated, C + (C - P) / 2 extrapolated, from this frame's and the last frame's matrices), so an object is culled
 * only when it is outside both this camera's view and the in-between one's, with the radius grown by how far the
 * object moved since the last frame; the first frame after a level change or the switch is never culled.
 *
 * DKR_OBJ_VIEW_CULL_CHECK=1 (debug builds): nothing is culled; each object the cull would leave out is drawn as
 * usual and, after its matrix push, every vertex is put through the matrix the walk will use (gCurrentMVPMatrixF,
 * and the in-between camera's with DKR_INTERP60): it must be wholly outside one plane, or the object counts as wrong
 * (log "object view cull check: ... wrong", plat_check_report "object view cull", the results' chk column).
 * Rule K6: DKR_OBJ_VIEW_CULL_CHECK=2 does the same with every sphere at half its radius, and must report wrong objects;
 * DKR_OBJ_VIEW_CULL=2 culls with half spheres (the host frame test's break: frames must then differ).
 * Every 300 scenes the log has "object view cull:" (objects tested and culled a frame).
 */
#include <ultra64.h>
#include "types.h"
#include "structs.h"
#include "objects.h"
#include "object_models.h"
#include "port.h"
#include "port_drawtag.h"
#include "plat/plat.h"


extern MtxF gCurrentMVPMatrixF;
extern Object *gSkydomeSegment;
extern f32 gObjectModelScaleY;
extern MtxF *gModelMatrixF[];
extern s32 gModelMatrixStackPos;

int gPortOvcullOn;          // The object loops of a scene the cull may act in (render_3d_model reads it)
const void *gPortOvcullVerify; // DKR_OBJ_VIEW_CULL_CHECK: the object just found off the screen, checked after its push

#define OVCULL_MODELS 512 // Still models' radii (a power of two)
#define OVCULL_HIST 1024  // Objects' last positions, for the 60 Hz picture (a power of two)
#define OVCULL_PROBE 32
#define OVCULL_PAD 2.0f       // Model units: vertex and fixed-point matrix rounding
#define OVCULL_SLACK 1.01f    // 1%: the same

typedef struct {
    const ObjectModel *model;
    float radius;
} OvcullModel;

typedef struct {
    const Object *obj;
    unsigned int scene;
    float x, y, z;
} OvcullHist;

static OvcullModel sModels[OVCULL_MODELS];
static OvcullHist sHist[OVCULL_HIST];
static s32 sEpoch = -1, sMode, sCheck, sHalf, sInterp;
static float sPlanes[5][4], sMid[5][4]; // This camera's planes; the in-between picture's (DKR_INTERP60)
static float sMidVp[4][4], sPrevVp[4][4];
static s32 sHavePrev, sMidOn, sLevelLoads = -1;
static unsigned int sScene = 1, sHistLost;
/* Counts: since the last log line, and this scene's check */
static unsigned int sScenes, sTested, sCulled, sChecked, sWrong, sSceneChecked, sSceneWrong;
static unsigned int sAllChecked, sAllWrong;

static void read_switches(void) {
    sEpoch = gPlatSwitchEpoch;
    sMode = plat_switch("DKR_OBJ_VIEW_CULL", plat_old_3ds() ? 1 : 0); // Old 3DS default: Bench 16 (run 75)
    sCheck = PLAT_DEBUG_TOOLS ? plat_switch("DKR_OBJ_VIEW_CULL_CHECK", 0) : 0;
    sHalf = sMode == 2 || sCheck == 2;
    sInterp = plat_switch("DKR_INTERP60", 0);
}

/* The view's planes, a x + b y + c z + d >= 0 inside, normalised; from a row-vector matrix (clip = [x y z 1] M):
 * x + w, w - x, y + w, w - y and w (the near side: the renderer cuts at w = 0.001). */
static void planes_from(const float *vp, float out[5][4]) {
    static const float sx[5] = { 1, -1, 0, 0, 0 }, sy[5] = { 0, 0, 1, -1, 0 };
    s32 p, i;
    for (p = 0; p < 5; p++) {
        float len;
        for (i = 0; i < 4; i++) {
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

static s32 sphere_out(float planes[5][4], float x, float y, float z, float r) {
    s32 p;
    for (p = 0; p < 5; p++) {
        if (planes[p][0] * x + planes[p][1] * y + planes[p][2] * z + planes[p][3] < -r) {
            return TRUE;
        }
    }
    return FALSE;
}

static void log_counts(void) {
    if (sScenes == 0) {
        return;
    }
    plat_log("object view cull%s: %u scenes, %.1f objects tested and %.1f %s a scene (%.1f%%)",
             sHalf ? " (spheres at half size: broken on purpose)" : "", sScenes, (double) sTested / sScenes,
             (double) sCulled / sScenes, sCheck ? "found off the screen (check: drawn)" : "culled",
             sTested ? 100.0 * sCulled / sTested : 0.0);
    if (sCheck) {
        plat_log("object view cull check%s: %u culled objects checked, %u wrong (all: %u checked, %u wrong)",
                 sCheck == 2 ? " (broken on purpose)" : "", sChecked, sWrong, sAllChecked, sAllWrong);
    }
    sScenes = sTested = sCulled = sChecked = sWrong = 0;
}

void port_ovcull_forget_models(void) {
    __builtin_memset(sModels, 0, sizeof(sModels));
}

/* Before a scene's object loops (tracks.c): the camera this list is built with; allowed = one viewport. */
void port_ovcull_scene(const float *viewProj, int allowed) {
    s32 i;
    if (sEpoch != gPlatSwitchEpoch) {
        read_switches();
    }
    gPortOvcullOn = FALSE;
    if (sSceneChecked > 0) {
        plat_check_report("object view cull", sSceneWrong > 0); // the race's checks_run / checks_wrong (CSV chk)
    }
    sSceneChecked = sSceneWrong = 0;
    if (sMode == 0 && sCheck == 0) {
        sHavePrev = FALSE;
        return;
    }
    if ((s32) gPortLevelLoads != sLevelLoads) {
        sLevelLoads = (s32) gPortLevelLoads; // Another level: the last scene's camera is not this one's
        sHavePrev = FALSE;
        __builtin_memset(sHist, 0, sizeof(sHist));
    }
    sScene++;
    planes_from(viewProj, sPlanes);
    sMidOn = sInterp == 1 || sInterp == 2;
    if (sMidOn && sHavePrev) {
        // gfx_interp.inc: the in-between picture's matrix (1 + s) C - s P, s = -1/2 interpolated, +1/2 extrapolated
        float a = sInterp == 1 ? 0.5f : 1.5f, b = sInterp == 1 ? 0.5f : -0.5f;
        for (i = 0; i < 16; i++) {
            (&sMidVp[0][0])[i] = a * viewProj[i] + b * (&sPrevVp[0][0])[i];
        }
        planes_from(&sMidVp[0][0], sMid);
    }
    allowed = allowed && !gPlatStereoFrames && (!sMidOn || sHavePrev);
    __builtin_memcpy(sPrevVp, viewProj, sizeof(sPrevVp));
    sHavePrev = TRUE;
    gPortOvcullOn = allowed;
    if (allowed) {
        sScenes++;
        if (sScenes >= 300) {
            log_counts();
        }
    }
}

void port_ovcull_scene_end(void) {
    gPortOvcullOn = FALSE;
    gPortOvcullVerify = NULL;
}

/* The widest vertex's distance from the origin (model units). */
static float verts_radius(const Vertex *v, s32 n) {
    u32 best = 0;
    s32 i;
    for (i = 0; i < n; i++) {
        s32 x = v[i].x, y = v[i].y, z = v[i].z;
        u32 d = (u32) (x * x) + (u32) (y * y) + (u32) (z * z); // At most 3 x 32768^2: fits
        best = d > best ? d : best;
    }
    return __builtin_sqrtf((float) best);
}

static float model_radius(const Object *obj, const ObjectModel *model, const ModelInstance *mi) {
    u32 h, n;
    if (mi->modelType == MODELTYPE_ANIMATED || obj->behaviorId == BHV_DOOR || obj->curVertData == NULL) {
        // The buffer drawn this frame (obj_animate has just written it)
        return obj->curVertData != NULL ? verts_radius(obj->curVertData, model->numberOfVertices) : -1.0f;
    }
    h = ((u32) (unsigned long) model >> 4) * 2654435761u;
    for (n = 0; n < OVCULL_PROBE; n++) {
        OvcullModel *m = &sModels[(h + n) & (OVCULL_MODELS - 1)];
        if (m->model == model) {
            return m->radius;
        }
        if (m->model == NULL) {
            m->model = model;
            m->radius = verts_radius(model->vertices, model->numberOfVertices);
            return m->radius;
        }
    }
    return verts_radius(model->vertices, model->numberOfVertices); // Table full: measured every time
}

/* DKR_INTERP60: how far the object moved since the last scene; -1 if that can't be known. */
static float moved_since_last(const Object *obj) {
    u32 h = ((u32) (unsigned long) obj >> 3) * 2654435761u, n;
    OvcullHist *slot = NULL;
    float dist = 0.0f;
    for (n = 0; n < OVCULL_PROBE; n++) {
        OvcullHist *e = &sHist[(h + n) & (OVCULL_HIST - 1)];
        if (e->obj == obj) {
            slot = e;
            break;
        }
        if (slot == NULL && (e->obj == NULL || e->scene + 1 < sScene)) {
            slot = e; // Free, or last written before the last scene
        }
    }
    if (slot != NULL && slot->obj == obj) {
        if (slot->scene + 1 == sScene) {
            float dx = obj->trans.x_position - slot->x, dy = obj->trans.y_position - slot->y,
                  dz = obj->trans.z_position - slot->z;
            dist = __builtin_sqrtf(dx * dx + dy * dy + dz * dz);
        } // Older: not drawn in the last scene, so it has no last matrix (the camera's delta moves it)
    } else if (sHistLost + 1 == sScene) {
        dist = -1.0f; // Its entry may have been lost in the last scene
    }
    if (slot == NULL) {
        sHistLost = sScene;
        return -1.0f;
    }
    slot->obj = obj;
    slot->scene = sScene;
    slot->x = obj->trans.x_position;
    slot->y = obj->trans.y_position;
    slot->z = obj->trans.z_position;
    return dist;
}

/*
 * render_3d_model, after its state block and before the matrix push (only while gPortOvcullOn, never for racers):
 * TRUE to leave the object out. With the check on, FALSE, and the object to check after its push is noted.
 */
int port_ovcull_skip(Object *obj, ObjectModel *model, ModelInstance *mi) {
    float r, scale, scaleY, x, y, z;
    s32 out;
    if (obj == gSkydomeSegment || (obj->attachPoints != NULL && obj->attachPoints->count > 0) ||
        gModelMatrixStackPos != 0 || model == NULL || model->numberOfVertices <= 0) {
        return FALSE;
    }
    r = model_radius(obj, model, mi);
    if (r < 0.0f) {
        return FALSE;
    }
    scale = obj->trans.scale < 0.0f ? -obj->trans.scale : obj->trans.scale;
    scaleY = gObjectModelScaleY < 0.0f ? -gObjectModelScaleY : gObjectModelScaleY;
    r = (r * scale * (scaleY > 1.0f ? scaleY : 1.0f) + OVCULL_PAD) * OVCULL_SLACK;
    if (sHalf) {
        r *= 0.5f;
    }
    x = obj->trans.x_position;
    y = obj->trans.y_position;
    z = obj->trans.z_position;
    sTested++;
    out = sphere_out(sPlanes, x, y, z, r);
    if (sMidOn) {
        float moved = moved_since_last(obj); // (kept up to date for every object tested)
        out = out && moved >= 0.0f && sphere_out(sMid, x, y, z, r + moved);
    }
    if (!out) {
        return FALSE;
    }
    sCulled++;
    if (sCheck) {
        gPortOvcullVerify = obj;
        return FALSE;
    }
    return TRUE;
}

/* Whether every vertex, put through m (row vectors), is outside one and the same plane. */
static s32 verts_out(const Vertex *v, s32 n, const float m[4][4]) {
    u32 outside = 0x1F; // The planes every vertex so far is outside of
    s32 i;
    for (i = 0; i < n && outside != 0; i++) {
        float vx = v[i].x, vy = v[i].y, vz = v[i].z;
        float cx = vx * m[0][0] + vy * m[1][0] + vz * m[2][0] + m[3][0];
        float cy = vx * m[0][1] + vy * m[1][1] + vz * m[2][1] + m[3][1];
        float cw = vx * m[0][3] + vy * m[1][3] + vz * m[2][3] + m[3][3];
        u32 o = 0;
        o |= cx + cw < 0.0f ? 1 : 0;
        o |= cw - cx < 0.0f ? 2 : 0;
        o |= cy + cw < 0.0f ? 4 : 0;
        o |= cw - cy < 0.0f ? 8 : 0;
        o |= cw < 0.0f ? 16 : 0;
        outside &= o;
    }
    return outside != 0;
}

/* DKR_OBJ_VIEW_CULL_CHECK, render_3d_model right after the object's matrix push: was it really off the screen? */
void port_ovcull_verify(Object *obj, ObjectModel *model) {
    s32 wrong;
    gPortOvcullVerify = NULL;
    if (obj->curVertData == NULL) {
        return;
    }
    wrong = !verts_out(obj->curVertData, model->numberOfVertices, gCurrentMVPMatrixF);
    if (!wrong && sMidOn) {
        // The in-between picture, as the camera's delta draws it (the object where it is now)
        float mid[4][4];
        const float(*w)[4] = *gModelMatrixF[gModelMatrixStackPos];
        s32 i, j;
        for (i = 0; i < 4; i++) {
            for (j = 0; j < 4; j++) {
                mid[i][j] = w[i][0] * sMidVp[0][j] + w[i][1] * sMidVp[1][j] + w[i][2] * sMidVp[2][j] +
                            w[i][3] * sMidVp[3][j];
            }
        }
        wrong = !verts_out(obj->curVertData, model->numberOfVertices, mid);
    }
    sChecked++;
    sAllChecked++;
    sSceneChecked++;
    if (wrong) {
        if (sAllWrong == 0) {
            plat_log("object view cull check: object %d (behaviour %d) found off the screen has a vertex on it",
                     obj->objectID, obj->behaviorId);
        }
        sWrong++;
        sAllWrong++;
        sSceneWrong++;
    }
}
