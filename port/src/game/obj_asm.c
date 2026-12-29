/*
 * C translations of the hand written MIPS routines in src/hasm/obj_animate.s and src/hasm/obj_shade_fast.s.
 * They follow the assembly instruction by instruction, including its integer wrap-around behaviour.
 *
 * Object animation data is kept in the ROM's big endian byte order (see port/src/game/asset_swap.c), so it is
 * read with explicit big endian loads here.
 */
#include <ultra64.h>
#include "types.h"
#include "structs.h"
#include "objects.h"
#include "object_models.h"
#include "camera.h"
#include "math_util.h"
#include "port.h"
#include "plat/plat.h"
#include "port_drawtag.h"
#include "textures_sprites.h"
#undef port_native_batch /* The walk census's wrappers (port_drawtag.h) */
#undef port_native_batch_xlu
#undef port_native_sprite
#undef port_native_rect
#undef port_native_record

extern s32 D_8011D644; // Scratch buffer of interpolated animation offsets, 3 s16 per animated vertex.

#define ANIM_S16(p) ((s16) port_read_be16(p))

/* DKR_NATIVE_ANIM (N1, roadmap NC10): animations whose keyframe headers and first positions were converted to native
 * little endian halfwords when they were loaded (port_native_object_animation, asset_swap.c) are read with plain
 * halfword loads and written straight into the vertex buffer (no scratch pass); object shading stores each colour
 * as two halfwords. Same results bit for bit; switch 0 keeps the line by line translation of the assembly. */
static inline s32 anim_s16(const u8 *p, s32 native) {
    if (native) {
        s16 v;
        __builtin_memcpy(&v, p, 2);
        return v;
    }
    return ANIM_S16(p);
}

static unsigned int sNativeAnimLevel = 0xFFFFFFFFu;
static int sNativeAnim;

static inline int native_anim_on(void) {
    if (sNativeAnimLevel != gPortLevelLoads) {
        sNativeAnimLevel = gPortLevelLoads;
        sNativeAnim = plat_switch("DKR_NATIVE_ANIM", 0) != 0;
    }
    return sNativeAnim;
}

/* Writes a vertex colour the way the assembly does: two big endian halfword stores. */
static inline void store_shade(Vertex *v, s32 value) {
    u16 first = (u16) (value | (value << 8));
    u16 second = (u16) (first | 0xFF);
    v->r = first >> 8;
    v->g = first & 0xFF;
    v->b = second >> 8;
    v->a = second & 0xFF;
}

/*
 * GPU vertex lighting (off-GitHub "everything on the PICA200" test build, DKR_GPU_LIGHT): the two simple shading
 * routines below store each vertex's normal (signed bytes, 127 = 1) in its colour instead of the lit grey, and note
 * the light (direction scaled so that n . L + ambient is the grey over 255) for that vertex buffer. render_mesh then
 * tags the buffer's lit batches with it (PORT_LIGHT_TAG) and the renderer lights the vertices: the GPU's vertex shader
 * for GPU-transformed draws, the CPU (gfx_light_shade) otherwise. A buffer is only marked while there is room in the
 * table; otherwise it is shaded on the CPU as before.
 */
#define GPU_LIGHTS 512
#define GPU_LIGHT_PROBES 8
typedef struct GpuLight {
    const Vertex *verts;
    const ObjectModel *model;
    unsigned int level;
    float l[4];
    float scale; // Normal units a stored byte step is worth (8192 / 127 for unit normals)
    u8 fresh;    // The colours don't hold this model's normals yet
    s32 check[2];   // Two stored vertices (first and last lit) and what their colours held, to catch a buffer
    u32 checkRgba[2]; // reused by another object of the same model
} GpuLight;

static u32 vertex_rgba(const Vertex *v) {
    return ((u32) v->r << 24) | ((u32) v->g << 16) | ((u32) v->b << 8) | v->a;
}
static GpuLight sGpuLights[GPU_LIGHTS];
static unsigned int sGpuLightLevel = 0xFFFFFFFFu;
static int sGpuLightOn;

static GpuLight *gpu_light_find(const Vertex *verts, int add) {
    unsigned int h = (unsigned int) (((size_t) verts >> 3) * 2654435761u) % GPU_LIGHTS, i;
    GpuLight *freeSlot = NULL;
    if (sGpuLightLevel != gPortLevelLoads) {
        __builtin_memset(sGpuLights, 0, sizeof(sGpuLights));
        sGpuLightLevel = gPortLevelLoads;
        sGpuLightOn = plat_switch("DKR_GPU_LIGHT", 0) != 0;
    }
    for (i = 0; i < GPU_LIGHT_PROBES; i++) {
        GpuLight *e = &sGpuLights[(h + i) % GPU_LIGHTS];
        if (e->verts == verts) {
            return e;
        }
        if (e->verts == NULL && freeSlot == NULL) {
            freeSlot = e;
        }
    }
    if (add && freeSlot != NULL) {
        freeSlot->verts = verts;
        return freeSlot;
    }
    return NULL;
}

/* The light slot for this object's vertices if they are to be lit on the GPU, else NULL (shade on the CPU). */
static GpuLight *gpu_light_take(Object *obj, ObjectModel *model) {
    GpuLight *e;
    (void) gpu_light_find(NULL, 0); // Level / switch check
    if (!sGpuLightOn) {
        return NULL;
    }
    e = gpu_light_find(obj->curVertData, 1);
    if (e != NULL) {
        // The colours keep the normals from frame to frame (animation only moves the positions), so they are only
        // stored when the buffer is new to the table or its model changed.
        e->fresh = e->model != model || e->level != gPortLevelLoads ||
                   vertex_rgba(&obj->curVertData[e->check[0]]) != e->checkRgba[0] ||
                   vertex_rgba(&obj->curVertData[e->check[1]]) != e->checkRgba[1];
        e->model = model;
        e->level = gPortLevelLoads;
    }
    return e;
}

void port_gpu_light_clear(const Vertex *verts) {
    GpuLight *e = gpu_light_find(verts, 0);
    if (e != NULL && verts != NULL) {
        e->verts = NULL;
        e->model = NULL;
    }
}

int port_gpu_light_get(const Vertex *verts, const void *model, float out[4]) {
    GpuLight *e;
    if (verts == NULL) {
        return 0;
    }
    e = gpu_light_find(verts, 0);
    if (e == NULL || e->model != model || !sGpuLightOn) {
        return 0;
    }
    out[0] = e->l[0];
    out[1] = e->l[1];
    out[2] = e->l[2];
    out[3] = e->l[3];
    return 1;
}

/*
 * Native draws (port_drawtag.h PORT_NDRAW_TAG): the game side's table of materials, keyed by what material_set takes
 * and the two settings it reads. Emptied with each level (the renderer's captures go with it: a key's first use in a
 * level is always a capture) or when full.
 */
#define NMAT_KEYS 1024
static int sTexHandle; // R3 DKR_NATIVE_TEXHANDLE: captures name their texture by handle (nmat_texture)
typedef struct NMatKey {
    const void *tex;
    s32 flags, texOffset, blocked;
    s16 dirLight;
    u8 used;
} NMatKey;
extern s32 gBlockedRenderFlags;
extern s16 gUseDirectionalLighting;
static NMatKey sNMatKeys[NMAT_KEYS];
static u32 sNMatCount;
static unsigned int sNMatLevel = 0xFFFFFFFFu;
static int sNativeDraw, sNativeLeftovers;
static int sNMatHashHi; // P79 DKR_NMAT_HASH: port_nmat_key takes the hash's high bits
static int sSnowPack, sWavePack; // P79 L2 (DKR_SNOW_PACK), L3 (DKR_WAVE_PACK)
static int sTrackNmat; // P79 L1 (DKR_TRACK_NMAT): 1 on, 2 with its self-check's lists (port_track_nmat)
static int sKartStamp; // P72 A (DKR_KART_STAMP)
static int sKartStampCheckGame; // DKR_KART_STAMP_CHECK's game side (port_kart_stamp_bump)
static int sKartKit;      // P77 (DKR_KART_KIT): 1 a racer's opaque pass as one record, 3 also K5 (port_kit_shade_*)
static int sKartKitCheck; // DKR_KART_KIT_CHECK's game side: K5's skips checked (3: one broken on purpose, rule K6)
static int sNativeCamera; // DKR_NATIVE_CAMERA (G3)
static int sNativeParticles; // DKR_NATIVE_PARTICLES (P54 2b-D)
static s32 sParticleThin;
static int sSpriteRun; // P80 S (DKR_SPRITE_RUN, or its renderer check): a sprite's tiles as one PORT_SPRITE_TAG record
volatile unsigned char gPortNMatBad[NMAT_KEYS];
/* DKR_NMAT_DROPPED (port_drawtag.h port_nmat_frame_end): the ids captured in the list being built (a bit each) */
static int sNMatDropped; // 1 on; 2: DKR_NMAT_DROPPED_CHECK=2, the old way (every list taken as drawn; rule K6)
static u32 sNMatFrameCaps[NMAT_KEYS / 32];
static u32 sNMatFrameAny, sNMatSealed, sNMatDroppedLists, sNMatDroppedIds;
/* The renderer's count of captures it has run, per id (gfx_rdp.c nmat_capture): DKR_NMAT_DROPPED_CHECK's truth */
volatile unsigned short gPortNMatSeen[NMAT_KEYS];
static int sNMatCheck; // DKR_NMAT_DROPPED_CHECK (test builds): 1 checks, 2 also breaks the fix on purpose (rule K6)

static int sWheelKit;      // P93 (DKR_KART_WHEELS): a racer's wheel as one PORT_WHEEL_TAG record
static int sWheelKitCheck; // DKR_KART_WHEELS_CHECK's game side: a kept frame against its list (3: broken on purpose)
static int sPartDirect;      // P93 (DKR_PART_DIRECT): a one-tile billboard or particle as one PORT_PARTD_TAG record
static int sPartDirectCheck; // DKR_PART_DIRECT_CHECK's game side: its kept frames checked as the wheels' are
static int sKitIds;        // P93 (DKR_KIT_IDS): a racer's batches' material ids kept
static int sKitIdsCheck;   // DKR_KIT_IDS_CHECK (test builds): 1 on, 2 broken on purpose (rule K6)
static int sWheelsNow;     // ... for the object being drawn (port_wheel_parts)
static u32 sNMatKeysGen;   // Moves when the material keys are emptied: the ids given out before mean nothing
static void sprite_plan_clear(void);

static void nmat_level_reset(void) {
    {
        sNMatLevel = gPortLevelLoads;
        sNMatKeysGen++;
        __builtin_memset(sNMatKeys, 0, sizeof(sNMatKeys));
        sNMatCount = 0;
        sNativeDraw = plat_switch("DKR_NATIVE_DRAW", 0) != 0 && !plat_switch("DKR_OLD_RENDERER", 0);
        // P72 A: racers' draw records carry their vertex buffer's stamp (the renderer's switch, gfx_rdp.c)
        sKartStampCheckGame = PLAT_DEBUG_TOOLS && plat_switch("DKR_KART_STAMP_CHECK", 0) != 0;
        // P77: the kart kit's record (render_mesh) and K5 (port_kit_shade_*). Its check (DKR_KART_KIT_CHECK) turns the
        // kit on; 3 also K5.
        sKartKitCheck = PLAT_DEBUG_TOOLS ? plat_switch("DKR_KART_KIT_CHECK", 0) : 0;
        // Old 3DS default 3 (kit + K5) since Bench 24 run 93 (91055e8, 3ds/3ds-switch-bench-c92e9ab-bench26-22-o3ds-results.md):
        // game core -1.3..-1.4 ms Whale Bay, -0.6 Jungle Falls, racer rdp 5.1-5.7 -> 2.6-3.9 us a triangle; checks 0 wrong.
        sKartKit = sNativeDraw ? plat_switch("DKR_KART_KIT", PLAT_KART_KIT_DEFAULT()) : 0;
        if (sKartKitCheck != 0 && sKartKit == 0) {
            sKartKit = sKartKitCheck == 3 ? 3 : 1;
        }
        sKartKit = sKartKit == 0 ? 0 : (sKartKit & 2) ? 3 : 1;
        sKartStamp = sNativeDraw && (plat_switch("DKR_KART_STAMP", 0) != 0 || sKartStampCheckGame);
        // P53: the native frame stream's game side, on by default on an Old 3DS (gfx_rdp.c read_switches).
        sNativeLeftovers = sNativeDraw && plat_switch("DKR_NATIVE_LEFTOVERS", plat_old_3ds()) != 0;
        // P79 L1: track batches by material id (the renderer reads DKR_TRACK_NMAT_CHECK itself). Old 3DS default with L2
        // and L3 since Bench 26 (run 89, 3ds/3ds-switch-bench-c92e9ab-bench26-22-o3ds-results.md: L1+L2+L3 game core
        // -1.8 ms Whale Bay, -2.0 EverFrost, -0.3 Jungle Falls; check 0 wrong, K6 WRONG).
        sTrackNmat = sNativeDraw && plat_switch("DKR_TRACK_NMAT", plat_old_3ds()) != 0 ? 1 : 0;
        if (PLAT_DEBUG_TOOLS && sNativeDraw && plat_switch("DKR_TRACK_NMAT_CHECK", 0) != 0) {
            sTrackNmat = 2;
        }
        sNMatHashHi = plat_switch("DKR_NMAT_HASH", sTrackNmat != 0) != 0;
        // L2 and L3: 2 is the host frame test's break (rule K6: a snowflake / a wave row left out of each record)
        sSnowPack = sNativeDraw ? plat_switch("DKR_SNOW_PACK", plat_old_3ds()) : 0;
        sWavePack = sNativeDraw ? plat_switch("DKR_WAVE_PACK", plat_old_3ds()) : 0;
#ifdef PORT_NATIVE_OPS
        // The game's draw-state calls write native ops with native draws (include/port_nops.h; DKR_NATIVE_OPS=0: N64
        // commands with native draws still on).
        gPortNativeOps = sNativeDraw && plat_switch("DKR_NATIVE_OPS", 1) != 0;
#endif
        sTexHandle = sNativeDraw && plat_switch("DKR_NATIVE_TEXHANDLE", plat_old_3ds()) != 0;
        sNativeCamera = sNativeDraw && plat_switch("DKR_NATIVE_CAMERA", plat_old_3ds()) != 0;
        sNativeParticles = sNativeCamera && plat_switch("DKR_NATIVE_PARTICLES", 0) != 0;
        sParticleThin = plat_switch("DKR_PARTICLE_THIN", 0) & 3; // P93: a test row (the owner judges the look)
        sSpriteRun = sNativeDraw && (plat_switch("DKR_SPRITE_RUN", 0) != 0 ||
                                     (PLAT_DEBUG_TOOLS && plat_switch("DKR_SPRITE_RUN_CHECK", 0) != 0));
        sWheelKitCheck = PLAT_DEBUG_TOOLS ? plat_switch("DKR_KART_WHEELS_CHECK", 0) : 0;
        sWheelKit = sNativeCamera && (plat_switch("DKR_KART_WHEELS", 0) != 0 || sWheelKitCheck != 0);
        sPartDirectCheck = PLAT_DEBUG_TOOLS ? plat_switch("DKR_PART_DIRECT_CHECK", 0) : 0;
        sPartDirect = sNativeCamera && (plat_switch("DKR_PART_DIRECT", 0) != 0 || sPartDirectCheck != 0);
        sKitIdsCheck = PLAT_DEBUG_TOOLS ? plat_switch("DKR_KIT_IDS_CHECK", 0) : 0;
        sKitIds = sKartKit != 0 && (plat_switch("DKR_KIT_IDS", 0) != 0 || sKitIdsCheck != 0);
        sprite_plan_clear();
        // Fix for missing pause menu letters (2026-12-01): captures in a list the renderer never runs are made again
        sNMatDropped = sNativeDraw && plat_switch("DKR_NMAT_DROPPED", 1) != 0;
        sNMatCheck = PLAT_DEBUG_TOOLS && sNativeDraw ? plat_switch("DKR_NMAT_DROPPED_CHECK", 0) : 0;
        if (sNMatCheck != 0) {
            sNMatDropped = sNMatCheck == 2 ? 2 : 1; // 2 (K6): every list taken as drawn, as before the fix
        }
    }
}

/* v27: the check inline (called for every batch), the reset out of line. */
static inline __attribute__((always_inline)) void nmat_level_check(void) {
    if (sNMatLevel != gPortLevelLoads) {
        nmat_level_reset();
    }
}

int port_native_draw(void) {
    nmat_level_check();
    return sNativeDraw;
}

/* P72 A (port_drawtag.h): kart vertices stamped by the writer */
static u16 sKartStampSeed;

void port_kart_stamp_init(ModelInstance *inst) {
    // A new instance's stamps start away from the last instance's (16 seeds; the renderer also needs the same buffer
    // address and a slot seen within 2 frames, so a reused address can't pass for the freed instance)
    sKartStampSeed += 4096;
    inst->portVertStamp[0] = inst->portVertStamp[1] = sKartStampSeed;
}

/*
 * DKR_KART_STAMP_CHECK's game side (test builds): each stamped buffer's latest stamp, so the renderer's check can tell
 * a record whose buffer the game has written again since the record was made (the renderer is a frame or more behind
 * the game: a shaded model has one buffer, rewritten while the frame before is still being drawn) from a write that
 * nobody stamped. Racers' buffers only (the records stamped). Written by the game, read by the check; a lookup is a
 * short scan.
 */
#define KART_STAMP_BUFS 128
static struct {
    const Vertex *start, *end;
    u16 stamp;
} sKartStampBufs[KART_STAMP_BUFS];
static s32 sKartStampBufCount, sKartStampBufLevel, sKartStampBufFull;

static unsigned int kart_stamp_bits_of(u32 count) {
    // 1 .. 2^PORT_KART_STAMP_BITS - 1: 0 is "no stamp"
    return (count % ((1u << PORT_KART_STAMP_BITS) - 1) + 1) << PORT_KART_STAMP_SHIFT;
}

/*
 * DKR_KART_KIT_CHECK's game side (test builds; DKR_KIT_CHECK_LATE in gfx_kart_kit.inc). A racer's shade writes the
 * buffer in place when the update isn't animated, and the renderer may still be walking the frame before, which draws
 * from that buffer (a slow walk: a race's first frames). The kit's check reads the buffer a second time after the
 * slot's copy, so a shade between the two reads as a slot that differs (CI: "2 wrong" once in some runs, 2026-12-17).
 * The instance being shaded is kept here from port_kit_shade_begin until its stamp is bumped (or the update wrote
 * nothing), so the check can tell such a kart from a slot that is wrong. Stored only with the check on.
 */
static const void *sKitWriting;

const void *port_kit_writing(void) {
    return __atomic_load_n(&sKitWriting, __ATOMIC_SEQ_CST);
}

static inline void kit_writing_set(const void *inst) {
    if (PLAT_DEBUG_TOOLS && __builtin_expect(sKartKitCheck != 0, 0)) {
        __atomic_store_n(&sKitWriting, inst, __ATOMIC_SEQ_CST);
    }
}

void port_kit_write_act(const void *instance, const void *vtx, int vertex, int on) {
    ModelInstance *inst = (ModelInstance *) instance;
    Vertex *v = &((Vertex *) vtx)[vertex];
    static u8 sActRed;
    if (!PLAT_DEBUG_TOOLS || inst == NULL) {
        return;
    }
    if (!on) {
        if (v->r == (u8) (sActRed ^ 0x80)) {
            v->r = sActRed; // (unless the game has shaded it since)
        }
        return;
    }
    __atomic_store_n(&sKitWriting, inst, __ATOMIC_SEQ_CST);
    sActRed = v->r;
    v->r = (u8) (sActRed ^ 0x80);
    if (vtx == inst->vertices[0] || vtx == inst->vertices[1]) {
        inst->portVertStamp[vtx == inst->vertices[1]]++;
    }
    __atomic_store_n(&sKitWriting, NULL, __ATOMIC_SEQ_CST);
}

void port_kart_stamp_bump(ModelInstance *inst, int racer) {
    u32 t = (u32) inst->animationTaskNum & 1;
    inst->portVertStamp[t]++;
    kit_writing_set(NULL); // (the write the check may have read across is stamped now)
    if (PLAT_DEBUG_TOOLS && __builtin_expect(sKartStampCheckGame != 0, 0) && racer &&
        inst->modelType != MODELTYPE_BASIC) {
        const Vertex *start = inst->vertices[t];
        s32 i;
        if (sKartStampBufLevel != gPortLevelLoads) {
            sKartStampBufLevel = gPortLevelLoads;
            sKartStampBufCount = 0;
        }
        for (i = 0; i < sKartStampBufCount && sKartStampBufs[i].start != start; i++) {
        }
        if (i == sKartStampBufCount && i < KART_STAMP_BUFS) {
            sKartStampBufs[i].start = start;
            sKartStampBufs[i].end = start + inst->objModel->numberOfVertices;
            sKartStampBufCount++;
        }
        if (i == KART_STAMP_BUFS && !sKartStampBufFull) {
            sKartStampBufFull = TRUE; // (the check then reports the buffers left out as wrong, never as late)
            plat_log("kart stamp check: the game's buffer table is full (%d racer buffers)", KART_STAMP_BUFS);
        }
        if (i < KART_STAMP_BUFS) {
            sKartStampBufs[i].stamp = (u16) (kart_stamp_bits_of(inst->portVertStamp[t]) >> PORT_KART_STAMP_SHIFT);
        }
    }
}

unsigned int port_kart_stamp_latest(const void *vtx) {
    const Vertex *v = (const Vertex *) vtx;
    s32 i, n = sKartStampBufCount;
    for (i = 0; i < n && i < KART_STAMP_BUFS; i++) {
        if (v >= sKartStampBufs[i].start && v < sKartStampBufs[i].end) {
            return sKartStampBufs[i].stamp;
        }
    }
    return 0;
}

unsigned int port_kart_stamp_bits(const Object *obj) {
    const ModelInstance *inst;
    u32 t;
    nmat_level_check();
    if (!sKartStamp) {
        return 0;
    }
    inst = obj->modelInstances[obj->modelIndex];
    if (inst == NULL) {
        return 0;
    }
    t = (u32) inst->animationTaskNum & 1;
    if (obj->curVertData != inst->vertices[t] || inst->modelType == MODELTYPE_BASIC) {
        return 0; // (A basic model draws the model's own vertices: no stamp)
    }
    return kart_stamp_bits_of(inst->portVertStamp[t]);
}

/* P77 kart kit (port_drawtag.h PORT_KART_TAG): the game's copy of the switch, read with each level. */
int port_kart_kit(void) {
    nmat_level_check();
    return sKartKit;
}

unsigned int port_kart_stamp_now(const void *instance, const void *vtx) {
    const ModelInstance *inst = (const ModelInstance *) instance;
    if (inst == NULL || inst->modelType == MODELTYPE_BASIC) {
        return 0;
    }
    if (vtx == inst->vertices[0]) {
        return (unsigned int) inst->portVertStamp[0] + 1u;
    }
    if (vtx == inst->vertices[1]) {
        return (unsigned int) inst->portVertStamp[1] + 1u;
    }
    return 0;
}

int port_kart_kit_describe(const void *mdl, int startIndex, int count, int override, PortKitBatch *out) {
    const ObjectModel *model = (const ObjectModel *) mdl;
    s32 i;
    if (startIndex < 0 || count < 0 || startIndex + count > model->numberOfBatches) {
        return FALSE;
    }
    for (i = 0; i < count; i++) {
        const TriangleBatchInfo *b = &model->batches[startIndex + i];
        s32 nv = b[1].verticesOffset - b->verticesOffset;
        // render_mesh's own sums (numVertices, offsetStartVertex: the record's byte, clamped as the walk clamps it)
        s32 start = override ? (s32) (u8) b->vertOverride : nv;
        out[i].tris = &model->triangles[b->facesOffset];
        out[i].vtxOffset = (u16) b->verticesOffset;
        out[i].numVerts = (u16) nv;
        out[i].start = (u16) (start > nv ? nv : start);
        out[i].numTris = (u16) (b[1].facesOffset - b->facesOffset);
        out[i].hidden = (b->flags & RENDER_HIDDEN) != 0;
        out[i].textured = b->textureIndex != 0xFF;
        out[i].vtxCol = b->miscData == BATCH_VTX_COL;
        out[i].pad = 0;
    }
    return TRUE;
}

/*
 * P77 K5 (DKR_KART_KIT=3, racers): a shade whose result the buffer already holds is skipped, and the buffer's stamp
 * isn't bumped, so the kit's slot for it isn't written again. The shade's colours are a function of the model (its
 * normals and batches), the routine and the numbers it starts from (direction, base or ambient and diffuse); a memo per
 * (instance, buffer) keeps the last ones the buffer was shaded with. obj_animate writes positions only, into the other
 * buffer: an animated update always shades. A routine without a memo (calc_dynamic_lighting_for_object_1, GPU vertex
 * lighting's normals) forgets the buffer's memo. DKR_KART_KIT_CHECK: every skip is made anyway and the colours compared
 * with what the buffer held ("kart kit shade" check); 3 is broken on purpose (rule K6): once a race, a shade whose
 * numbers changed is taken as a skip, which the compare must report.
 */
#define KIT_MEMOS 48
#define KIT_MEMO_KEY 7
typedef struct ShadeMemo {
    const ModelInstance *inst;
    const Vertex *buf;
    u32 level;
    s32 key[KIT_MEMO_KEY];
} ShadeMemo;
static ShadeMemo sShadeMemo[KIT_MEMOS];
static u32 sShadeMemoNext;
static struct {
    const Object *obj;
    const ModelInstance *inst;
    s32 on, animated, shadeRuns, hooked, skipped, verify, broken;
} sK5;
static u8 sK5Saved[4 * 1024];
static u32 sK5BreakEpoch = ~0u;
static u32 sK5Stats[5]; // Updates, skipped, verified, wrong, bumps
static u32 sK5Shown, sK5LogFrame;

void port_kit_shade_begin(const Object *obj, const ModelInstance *inst, int racer, int animated, int shadeRuns) {
    nmat_level_check();
    sK5.on = (sKartKit & 2) && racer && inst != NULL;
    sK5.obj = obj;
    sK5.inst = inst;
    sK5.animated = animated != 0;
    sK5.shadeRuns = shadeRuns != 0;
    sK5.hooked = sK5.skipped = sK5.verify = sK5.broken = FALSE;
    if (racer) {
        kit_writing_set(inst); // (until port_kart_stamp_bump, or port_kit_shade_end when nothing is stamped)
    }
}

static ShadeMemo *shade_memo(const Object *obj, s32 make) {
    s32 i;
    for (i = 0; i < KIT_MEMOS; i++) {
        ShadeMemo *m = &sShadeMemo[i];
        if (m->inst == sK5.inst && m->buf == obj->curVertData && m->level == gPortLevelLoads) {
            return m;
        }
    }
    if (!make) {
        return NULL;
    }
    for (i = 0; i < KIT_MEMOS; i++) {
        if (sShadeMemo[i].level != gPortLevelLoads || sShadeMemo[i].inst == NULL) {
            break;
        }
    }
    if (i == KIT_MEMOS) {
        i = (s32) (sShadeMemoNext++ % KIT_MEMOS);
    }
    sShadeMemo[i].inst = sK5.inst;
    sShadeMemo[i].buf = obj->curVertData;
    sShadeMemo[i].level = gPortLevelLoads;
    sShadeMemo[i].key[0] = 0; // (no shade known)
    return &sShadeMemo[i];
}

/* The shade routines' hook, once their numbers are known: TRUE to skip the shade (the buffer holds it already). kind 0
 * is a routine without a memo (forgets the buffer's). */
static int k5_shade_skip(const Object *obj, s32 kind, s32 a, s32 b, s32 c, s32 d, s32 e) {
    ShadeMemo *m;
    s32 key[KIT_MEMO_KEY], same, hit, n;
    if (!sK5.on || obj != sK5.obj) {
        return FALSE;
    }
    sK5.hooked = TRUE;
    m = shade_memo(obj, kind != 0);
    if (kind == 0) {
        if (m != NULL) {
            m->key[0] = 0;
        }
        return FALSE;
    }
    key[0] = kind;
    key[1] = a, key[2] = b, key[3] = c, key[4] = d, key[5] = e;
    key[6] = native_anim_on();
    same = m->key[0] != 0 && __builtin_memcmp(m->key, key, sizeof(key)) == 0;
    hit = same && !sK5.animated;
    if (PLAT_DEBUG_TOOLS && sKartKitCheck == 3 && !hit && !sK5.animated && m->key[0] != 0 &&
        sK5BreakEpoch != plat_checks_epoch()) {
        sK5BreakEpoch = plat_checks_epoch(); // Rule K6's break: a shade with new numbers taken as a skip, once a race
        hit = TRUE;
        sK5.broken = TRUE;
    }
    __builtin_memcpy(m->key, key, sizeof(key)); // What the buffer holds after this update
    if (!hit) {
        return FALSE;
    }
    sK5.skipped = TRUE;
    n = sK5.inst->objModel->numberOfVertices;
    if (PLAT_DEBUG_TOOLS && sKartKitCheck != 0 && n > 0 && n * 4 <= (s32) sizeof(sK5Saved)) {
        // The check: the shade is made anyway, and the colours it writes compared with the ones the buffer held.
        s32 i;
        for (i = 0; i < n; i++) {
            __builtin_memcpy(&sK5Saved[i * 4], &obj->curVertData[i].r, 4);
        }
        sK5.verify = TRUE;
        return FALSE;
    }
    return TRUE;
}

int port_kit_shade_end(void) {
    if (!sK5.on) {
        return TRUE;
    }
    if (sK5.shadeRuns && !sK5.hooked) {
        k5_shade_skip(sK5.obj, 0, 0, 0, 0, 0, 0); // A routine without a memo wrote the colours
    }
    sK5Stats[0]++;
    sK5Stats[1] += (u32) sK5.skipped;
    if (PLAT_DEBUG_TOOLS && sK5.verify) {
        const Vertex *v = sK5.obj->curVertData;
        s32 i, n = sK5.inst->objModel->numberOfVertices, wrong = FALSE;
        for (i = 0; i < n; i++) {
            wrong |= __builtin_memcmp(&sK5Saved[i * 4], &v[i].r, 4) != 0;
        }
        sK5Stats[2]++;
        sK5Stats[3] += (u32) wrong;
        plat_check_report("kart kit shade", wrong); /* the race's checks_run / checks_wrong (CSV "chk" cells) */
        if (wrong && sK5Shown < 5) {
            sK5Shown++;
            plat_log("kart kit shade check: a skipped shade (K5) would have changed the colours%s",
                     sK5.broken ? " (broken on purpose, DKR_KART_KIT_CHECK=3)" : "");
        }
    }
    {
        s32 bump = sK5.animated || (sK5.shadeRuns && !sK5.skipped);
        sK5Stats[4] += (u32) bump;
        if (sK5Stats[0] - sK5LogFrame >= 600) {
            sK5LogFrame = sK5Stats[0];
            plat_log("kart kit K5 (since start-up): %u racer updates, %u shades skipped, %u stamps bumped; check %u skips compared, %u "
                     "wrong", (unsigned) sK5Stats[0], (unsigned) sK5Stats[1], (unsigned) sK5Stats[4],
                     (unsigned) sK5Stats[2], (unsigned) sK5Stats[3]);
        }
        sK5.on = FALSE; // (the routines are called elsewhere too: only this update's are hooked)
        if (!bump) {
            kit_writing_set(NULL); // (a skip the check made anyway wrote the bytes the buffer held)
        }
        return bump;
    }
}

/* G3 (DKR_NATIVE_CAMERA, default on on an Old 3DS (P53), else 0, read at each level load): billboard anchors and the weather's projection matrix
 * as records (camera.c, weather.c). */
int port_native_camera(void) {
    nmat_level_check();
    return sNativeCamera;
}

/* P54 2b-D (DKR_NATIVE_PARTICLES, default 0, needs DKR_NATIVE_CAMERA): a sprite particle's colours, anchor, matrix
 * and billboard mode as one PORT_PART_TAG record, and its matrix, billboard and colour restores as another
 * (particles.c, camera.c), instead of about ten small records. */
int port_native_particles(void) {
    nmat_level_check();
    return sNativeParticles;
}

/* P93 (DKR_PARTICLE_THIN, default 0; a test row for the owner to judge on the console, no console's default): fewer
 * particles made. Bit 0: every other sprite or mesh particle of an emitter's burst is not made. Bit 1: line and point
 * particles (trails) live half as long. Run 127: 38 particles a frame cost Whale Bay about 2.4 ms on the Old 3DS. */
int port_particle_thin(void) {
    nmat_level_check();
    return sParticleThin;
}

int port_snow_pack(void) {
    nmat_level_check();
    return sSnowPack;
}

int port_wave_pack(void) {
    nmat_level_check();
    return sWavePack;
}

int port_track_nmat(void) {
    nmat_level_check();
    return sTrackNmat;
}

unsigned int port_nmat_keys_gen(void) {
    nmat_level_check();
    return sNMatKeysGen;
}

int port_native_leftovers(void) {
    nmat_level_check();
    return sNativeLeftovers;
}

/* The game freed texture memory [start, end): the materials made with it are caught again on their next use, as the
 * memory may hold another texture by then (or the same one loaded again at the same place, which the renderer has
 * forgotten). */
void port_nmat_texture_freed(const void *start, const void *end) {
    u32 i;
    if (!sNativeDraw) {
        return;
    }
    for (i = 0; i < NMAT_KEYS; i++) {
        NMatKey *k = &sNMatKeys[i];
        if (k->used && (const u8 *) k->tex >= (const u8 *) start && (const u8 *) k->tex < (const u8 *) end) {
            gPortNMatBad[i] = 1;
        }
    }
}

static inline void nmat_note_capture(u32 id) {
    if (sNMatDropped) {
        sNMatFrameCaps[id >> 5] |= 1u << (id & 31);
        sNMatFrameAny = 1;
    }
}

/*
 * DKR_NMAT_DROPPED_CHECK (test builds): each capture the game takes as drawn must be run by the renderer
 * (gPortNMatSeen) within a few frames. Each id's count of captures sent; a send older than NMAT_CHECK_AGE frames is
 * compared with the renderer's count: fewer seen is wrong (a material the renderer still holds from an older key).
 * Lists are run in order and the renderer is at most a few frames behind, so the age covers the lag on a console.
 */
#define NMAT_CHECK_AGE 8
static struct {
    u16 sent[NMAT_KEYS];
    u32 when[NMAT_KEYS]; // The frame of the newest send not yet compared; 0: none
} *sNMatChk;
static u32 sNMatChkFrame, sNMatChkRun, sNMatChkWrong, sNMatChkLog;

static __attribute__((cold, noinline)) void nmat_check_frame(const u32 *sent) {
    u32 i;
    if (sNMatChk == NULL) {
        sNMatChk = plat_malloc(sizeof(*sNMatChk));
        if (sNMatChk == NULL) {
            return;
        }
        __builtin_memset(sNMatChk, 0, sizeof(*sNMatChk));
    }
    sNMatChkFrame++;
    for (i = 0; sent != NULL && i < NMAT_KEYS; i++) {
        if (sent[i >> 5] & (1u << (i & 31))) {
            sNMatChk->sent[i]++;
            sNMatChk->when[i] = sNMatChkFrame;
        }
    }
    for (i = 0; i < NMAT_KEYS; i++) {
        u32 when = sNMatChk->when[i];
        if (when != 0 && sNMatChkFrame - when >= NMAT_CHECK_AGE) {
            s32 behind = (s16) (u16) (sNMatChk->sent[i] - gPortNMatSeen[i]);
            s32 wrong = behind > 0;
            sNMatChk->when[i] = 0;
            sNMatChk->sent[i] = gPortNMatSeen[i]; // Even again (a capture the game sealed off but that ran counts no more)
            sNMatChkRun++;
            sNMatChkWrong += (u32) wrong;
            plat_check_report("material sent", wrong); /* the race's checks_run / checks_wrong */
            if (wrong && sNMatChkWrong <= 5) {
                plat_log("material check: material %u was sent %d time(s) more than the renderer ran it%s", (unsigned) i,
                         (int) behind, sNMatCheck == 2 ? " (fix broken on purpose, DKR_NMAT_DROPPED_CHECK=2)" : "");
            }
        }
    }
    if (sNMatChkFrame - sNMatChkLog >= 600) {
        sNMatChkLog = sNMatChkFrame;
        plat_log("material check%s: %u captures compared, %u never run by the renderer",
                 sNMatCheck == 2 ? " (fix broken on purpose)" : "", (unsigned) sNMatChkRun, (unsigned) sNMatChkWrong);
    }
}

/* The captures noted so far: marked to be made again (dropped), or forgotten. */
static void nmat_flush_captures(s32 dropped) {
    u32 i, ids = 0;
    sNMatFrameAny = 0;
    for (i = 0; i < NMAT_KEYS / 32; i++) {
        u32 bits = sNMatFrameCaps[i];
        if (bits == 0) {
            continue;
        }
        sNMatFrameCaps[i] = 0;
        if (!dropped) {
            continue;
        }
        ids += (u32) __builtin_popcount(bits);
        while (bits != 0) {
            gPortNMatBad[i * 32 + (u32) __builtin_ctz(bits)] = 1;
            bits &= bits - 1;
        }
    }
    if (dropped && ids != 0) {
        sNMatDroppedLists++;
        sNMatDroppedIds += ids;
        if (sNMatDroppedLists <= 4 || (sNMatDroppedLists & 63) == 0) {
            plat_log("materials: %u captures in a list the renderer won't run, made again at their next use (%u such "
                     "lists, %u captures so far)",
                     (unsigned) ids, (unsigned) sNMatDroppedLists, (unsigned) sNMatDroppedIds);
        }
    }
}

/* The game sends its list to the renderer (sent) or drops it: thread3_main.c, where the list goes out. */
void port_nmat_frame_end(int sent) {
    // A list started again from the top in this frame (port_nmat_list_restart) ends at the top: whatever was written
    // after it (through copies of the old list pointer) is never run, so its captures are dropped too.
    s32 dropped = sNMatDropped == 1 && (!sent || sNMatSealed);
    sNMatSealed = 0;
    if (PLAT_DEBUG_TOOLS && sNMatCheck != 0) {
        nmat_check_frame(dropped ? NULL : sNMatFrameCaps); // (before the flush clears them)
    }
    if (sNMatFrameAny) {
        nmat_flush_captures(dropped);
    }
}

/* The game starts its list again from the top and ends it there (a level unloads, a menu loads a level). */
void port_nmat_list_restart(void) {
    if (sNMatDropped == 1) {
        sNMatSealed = 1;
        if (sNMatFrameAny) {
            nmat_flush_captures(TRUE);
        }
    }
}

int port_nmat_key(const void *texture, int flags, int texOffset, int *capture) {
    u32 h = (u32) ((((size_t) texture >> 3) ^ (u32) flags * 31u ^ (u32) texOffset * 131u ^
                    (u32) gBlockedRenderFlags * 7u ^ (u32) gUseDirectionalLighting) * 2654435761u), i;
    nmat_level_check();
    // P79: the track's keys (animated textures: a key per frame of the texture, texOffset in bits 14 and up) all
    // fell on a few slots with the product's low bits (texOffset * 131 has none below bit 14), so the 16 probes ran out
    // and the table was emptied and every material captured again: on Whale Bay about every 20 frames with L1 on, and
    // 18 times in 1100 frames even without it (host, 2026-12-01).
    // DKR_NMAT_HASH (on with DKR_TRACK_NMAT unless set): the product's high bits (Knuth) for every key.
    h = sNMatHashHi ? (h >> 22) % NMAT_KEYS : h % NMAT_KEYS;
    for (i = 0; i < 16; i++) {
        u32 id = (h + i) % NMAT_KEYS;
        NMatKey *k = &sNMatKeys[id];
        if (!k->used) {
            if (sNMatCount >= NMAT_KEYS * 3 / 4) {
                break;
            }
            k->used = 1;
            k->tex = texture;
            k->flags = flags;
            k->texOffset = texOffset;
            k->blocked = gBlockedRenderFlags;
            k->dirLight = gUseDirectionalLighting;
            sNMatCount++;
            gPortNMatBad[id] = 0;
            *capture = 1;
            nmat_note_capture(id);
            return (int) id;
        }
        if (k->tex == texture && k->flags == flags && k->texOffset == texOffset && k->blocked == gBlockedRenderFlags &&
            k->dirLight == gUseDirectionalLighting) {
            *capture = gPortNMatBad[id] != 0;
            gPortNMatBad[id] = 0;
            if (*capture) {
                nmat_note_capture(id);
            }
            return (int) id;
        }
    }
    // Full: start again (every key is captured afresh).
    sNMatKeysGen++;
    __builtin_memset(sNMatKeys, 0, sizeof(sNMatKeys));
    sNMatCount = 0;
    return port_nmat_key(texture, flags, texOffset, capture);
}

extern s16 gForceFlags;
extern TextureHeader *gCurrentTextureHeader;
void material_set(Gfx **dList, TextureHeader *texhead, s32 flags, s32 texOffset);

/* A texture's load list (TextureHeader.cmd, count commands) in a capture: with DKR_NATIVE_TEXHANDLE the texture by
 * handle (port_drawtag.h PORT_NTEX_TAG: the renderer sets what the list would have, from the textures it decoded at
 * load), else the list call as ever. The renderer reads the list only if it has to learn the texture then, as it
 * would have run it anyway. */
static void nmat_texture(Gfx **dl, const Gfx *cmd, int count) {
    Gfx *g;
    if (!sTexHandle || count <= 0 || count > 0xFF) {
        gDkrDmaDisplayList((*dl)++, OS_K0_TO_PHYSICAL(cmd), count);
        return;
    }
    gDPNoOpTag((*dl)++, PORT_NTEX_TAG | (u32) count);
    g = (*dl)++;
    g->words.w0 = 0; // An RSP no-op to a renderer that skips the tag
    g->words.w1 = OS_K0_TO_PHYSICAL(cmd);
}

void port_nmat_capture(Gfx **dl, int id, void *texture, int flags, int texOffset) {
    TextureHeader *tex = (TextureHeader *) texture;
    gForceFlags = TRUE;
    gCurrentTextureHeader = NULL;
    if (sTexHandle && tex != NULL) {
        // The frame material_set will pick (its rule), by handle. As the current texture, material_set then leaves
        // out its own load and sets only the settings, which are the same either way (gForceFlags).
        if (texOffset && (texOffset < tex->numOfTextures << 8)) {
            tex = (TextureHeader *) ((s8 *) tex + ((texOffset >> 16) * tex->textureSize));
        }
        nmat_texture(dl, tex->cmd, tex->numberOfCommands);
        gCurrentTextureHeader = tex;
    }
    material_set(dl, (TextureHeader *) texture, flags, texOffset);
    gDPNoOpTag((*dl)++, PORT_NMAT_TAG | id);
}

/* One batch as a native draw record (the material's commands first when the renderer hasn't kept them). dynamic:
 * vertices or triangles made anew each frame (drawn through the renderer's vertex slots). Returns 0 with native draws
 * off, for the caller's own commands. */
int port_native_batch(Gfx **dl, void *texture, int flags, int texOffset, const void *verts, int numVerts,
                      const void *tris, int numTris, int textured, int dynamic) {
    int capture;
    s32 id;
    if (!port_native_draw() || numVerts <= 0 || numVerts > 64 || numTris <= 0) {
        return 0;
    }
    id = port_nmat_key(texture, flags, texOffset, &capture);
    if (capture) {
        port_nmat_capture(dl, id, texture, flags, texOffset);
    }
    port_native_record(dl, id, verts, numVerts, tris, numTris, textured, dynamic);
    return 1;
}

/* The draw record itself, for a material id from port_native_batch's key or port_native_material_here. */
void port_native_record(Gfx **dl, int id, const void *verts, int numVerts, const void *tris, int numTris, int textured,
                        int dynamic) {
    Gfx *g;
    gDPNoOpTag((*dl)++, PORT_NDRAW_TAG | id);
    g = (*dl)++;
    g->words.w0 = OS_K0_TO_PHYSICAL(verts);
    g->words.w1 = OS_K0_TO_PHYSICAL(tris);
    g = (*dl)++;
    g->words.w0 = (u32) numVerts | ((u32) numVerts << 8) | ((u32) (textured != 0) << 16) | ((u32) (dynamic != 0) << 17);
    g->words.w1 = (u32) numTris;
}

/* The settings the caller has just sent, kept as a material (caught again every time: for code that sets its own
 * settings once and then draws many batches, like the water). Returns the id, or -1 with native draws off. */
int port_native_material_here(Gfx **dl, const void *key, int keyFlags) {
    int capture;
    s32 id;
    if (!port_native_draw()) {
        return -1;
    }
    id = port_nmat_key(key, (int) (0x20000000u | (u32) keyFlags), 0, &capture);
    gDPNoOpTag((*dl)++, PORT_NMAT_TAG | id);
    return id;
}

void gfx_init_basic_xlu(Gfx **dList, u32 index, u32 primitiveColor, u32 environmentColor);

/* A batch drawn with gfx_init_basic_xlu settings and a texture's own load commands (sky flash, rain): the settings are
 * kept with the material; only the two colours go in each frame. */
int port_native_batch_xlu(Gfx **dl, int index, u32 prim, u32 env, void *texture, const void *verts, int numVerts,
                          const void *tris, int numTris) {
    int capture;
    s32 id;
    TextureHeader *tex = (TextureHeader *) texture;
    if (!port_native_draw() || tex == NULL || numVerts <= 0 || numVerts > 64 || numTris <= 0) {
        return 0;
    }
    id = port_nmat_key(texture, (int) (0x40000000u | (u32) index), 0, &capture);
    if (capture) {
        gfx_init_basic_xlu(dl, (u32) index, prim, env);
        nmat_texture(dl, tex->cmd, tex->numberOfCommands);
        gDPNoOpTag((*dl)++, PORT_NMAT_TAG | id);
    } else {
        gDPSetPrimColorRGBA((*dl)++, prim);
        gDPSetEnvColorRGBA((*dl)++, env);
    }
    port_native_record(dl, id, verts, numVerts, tris, numTris, 1, 1);
    return 1;
}

extern s32 gSpriteOpaque;
void material_load_simple(Gfx **dList, s32 flags);

/*
 * P80 S (DKR_SPRITE_RUN, proposals/3ds-sprite-hud-waves-cuts-p80-plan.md section 5): a sprite frame's parsed tile list
 * (the frame plan), kept per frame pointer so the frame's display list is read once instead of decoded every frame
 * (port_cmd on each command). A hit is taken only when a hash of the frame's command words still matches, so memory
 * reused by another sprite is parsed afresh; the table is emptied when another level loads.
 */
#define SPRITE_PLAN_SLOTS 256
#define SPRITE_PLAN_TILES 8
typedef struct SpritePlanTile {
    const Gfx *dma; // The texture's load list call (NULL: none)
    u32 dmaCount, vtxAddr, vtxCount, triW1, triCount, flag;
} SpritePlanTile;
typedef struct SpritePlan {
    const Gfx *frame;
    u32 hash;
    u16 commands;
    u8 tiles, pad;
    SpritePlanTile t[SPRITE_PLAN_TILES];
} SpritePlan;
static SpritePlan *sSpritePlans; // SPRITE_PLAN_SLOTS of them, allocated on first use
static u32 sSpritePlanStats[3];  // Hits, parsed, sprites sent as one run record

static void sprite_plan_clear(void) {
    if (sSpritePlans != NULL) {
        __builtin_memset(sSpritePlans, 0, SPRITE_PLAN_SLOTS * sizeof(SpritePlan));
    }
}

static inline u32 sprite_plan_hash(const Gfx *frame, s32 commands) {
    u32 h = 2166136261u;
    s32 i;
    for (i = 0; i < commands; i++) {
        h = (h ^ frame[i].words.w0) * 16777619u;
        h = (h ^ frame[i].words.w1) * 16777619u;
    }
    return h;
}

/* The frame's tiles, parsed (and kept) or from the table. NULL when it has more than SPRITE_PLAN_TILES tiles. */
static const SpritePlan *sprite_plan(const Gfx *frame) {
    u32 slot = (u32) (((size_t) frame >> 3) * 2654435761u) >> 24; // SPRITE_PLAN_SLOTS = 256
    SpritePlan *p;
    const Gfx *c, *dma = NULL;
    u32 vtxAddr = 0, vtxCount = 0, dmaCount = 0;
    s32 n;
    if (sSpritePlans == NULL) {
        sSpritePlans = (SpritePlan *) plat_malloc(SPRITE_PLAN_SLOTS * sizeof(SpritePlan));
        if (sSpritePlans == NULL) {
            return NULL;
        }
        sprite_plan_clear();
    }
    p = &sSpritePlans[slot];
    if (p->frame == frame && p->commands != 0 && sprite_plan_hash(frame, p->commands) == p->hash) {
        sSpritePlanStats[0]++;
        return p->tiles != 0 ? p : NULL;
    }
    p->frame = frame;
    p->tiles = 0;
    p->commands = 0;
    for (c = frame, n = 0; n < 256; c++, n++) {
        PortCmd pc;
        s32 kind = port_cmd(c->words.w0, c->words.w1, &pc);
        if (kind == PCMD_CALL && pc.count != 0) {
            dma = c;
            dmaCount = pc.count;
        } else if (kind == PCMD_VTX) {
            vtxAddr = pc.addr;
            vtxCount = pc.count;
        } else if (kind == PCMD_TRI) {
            SpritePlanTile *t;
            if (p->tiles == SPRITE_PLAN_TILES) {
                p->tiles = 0; // Too many: parsed every time, the old way
                p->frame = NULL;
                return NULL;
            }
            t = &p->t[p->tiles++];
            t->dma = dma;
            t->dmaCount = dmaCount;
            t->vtxAddr = vtxAddr;
            t->vtxCount = vtxCount;
            t->triW1 = c->words.w1;
            t->triCount = pc.count;
            t->flag = pc.flag;
            vtxAddr = 0;
            vtxCount = 0;
        } else if (kind == PCMD_END) {
            n++;
            break;
        }
    }
    p->commands = (u16) n;
    p->hash = sprite_plan_hash(frame, n);
    sSpritePlanStats[1]++;
    return p->tiles != 0 ? p : NULL;
}

/* The frame plan's counts since the last call (the renderer's "sprite run" log line). */
void port_sprite_plan_take(unsigned long out[3]) {
    out[0] = sSpritePlanStats[0];
    out[1] = sSpritePlanStats[1];
    out[2] = sSpritePlanStats[2];
    sSpritePlanStats[0] = sSpritePlanStats[1] = sSpritePlanStats[2] = 0;
}

/* A sprite frame's tiles from its plan: each tile's material (port_nmat_key, in the tiles' order as before), then
 * either one PORT_SPRITE_TAG record for all of them (no tile captures its material this frame), or each tile's
 * capture and record exactly as port_native_sprite writes them without the plan. */
static void port_native_sprite_plan(Gfx **dl, const SpritePlan *p, int flags, int whitePrim) {
    s32 ids[SPRITE_PLAN_TILES], caps[SPRITE_PLAN_TILES], i, any = 0, n = p->tiles;
    for (i = 0; i < n; i++) {
        const SpritePlanTile *t = &p->t[i];
        int capture;
        ids[i] = port_nmat_key(t->dma != NULL ? (const void *) (uintptr_t) t->dma->words.w1 : NULL,
                               (int) (0x10000000u | ((u32) (gSpriteOpaque != 0) << 27) | (u32) flags), 0, &capture);
        caps[i] = capture;
        any |= capture;
    }
    if (!any) {
        Gfx *g;
        if (whitePrim == 1) {
            gDPSetPrimColor((*dl)++, 0, 0, 255, 255, 255, 255);
        }
        gDPNoOpTag((*dl)++, PORT_SPRITE_TAG | (u32) n);
        for (i = 0; i < n; i++) {
            const SpritePlanTile *t = &p->t[i];
            g = (*dl)++;
            g->words.w0 = t->vtxAddr;
            g->words.w1 = t->triW1;
            g = (*dl)++;
            g->words.w0 = (u32) (ids[i] & 0xFFFF) | (t->vtxCount & 0xFF) << 16 | (t->flag & 1) << 24;
            g->words.w1 = t->triCount;
        }
        sSpritePlanStats[2]++;
        return;
    }
    for (i = 0; i < n; i++) {
        const SpritePlanTile *t = &p->t[i];
        Gfx *g;
        if (caps[i]) {
            gForceFlags = TRUE;
            material_load_simple(dl, flags);
            if (t->dma != NULL) {
                if (sTexHandle) {
                    nmat_texture(dl, (const Gfx *) (uintptr_t) t->dma->words.w1, (int) t->dmaCount);
                } else {
                    *(*dl)++ = *t->dma;
                }
            }
            gDPNoOpTag((*dl)++, PORT_NMAT_TAG | ids[i]);
        }
        if (whitePrim == 1 || (whitePrim == 2 && caps[i])) {
            gDPSetPrimColor((*dl)++, 0, 0, 255, 255, 255, 255);
            whitePrim = FALSE;
        }
        gDPNoOpTag((*dl)++, PORT_NDRAW_TAG | ids[i]);
        g = (*dl)++;
        g->words.w0 = t->vtxAddr;
        g->words.w1 = t->triW1;
        g = (*dl)++;
        g->words.w0 = t->vtxCount | (t->flag & 1) << 16 | (1u << 17) | (1u << 18);
        g->words.w1 = t->triCount;
    }
}

/* A sprite frame (sprite_init_frame's list: per tile its texture's load commands, every fifth tile a vertex load, two
 * triangles) as one draw record per tile, each tile's settings kept as a material. The anchor, matrix and billboard
 * mode are the caller's, as for the frame's list. whitePrim: the primitive colour set to white after the settings, as
 * the game does; 2 (a particle's record has just set it white): only after a capture's settings. With DKR_SPRITE_RUN
 * (P80 S) the frame's tiles come from its plan and, when no tile captures, go as one record (port_native_sprite_plan). */
int port_native_sprite(Gfx **dl, const Gfx *frame, int flags, int whitePrim) {
    const Gfx *c, *dma = NULL;
    u32 vtxAddr = 0, vtxCount = 0, dmaCount = 0;
    s32 n;
    if (!port_native_draw() || frame == NULL) {
        return 0;
    }
    if (sSpriteRun) {
        const SpritePlan *p = sprite_plan(frame);
        if (p != NULL) {
            port_native_sprite_plan(dl, p, flags, whitePrim);
            port_native_end();
            return 1;
        }
    }
    for (c = frame, n = 0; n < 256; c++, n++) {
        PortCmd pc;
        s32 kind = port_cmd(c->words.w0, c->words.w1, &pc);
        if (kind == PCMD_CALL && pc.count != 0) {
            dma = c;
            dmaCount = pc.count;
        } else if (kind == PCMD_VTX) {
            vtxAddr = pc.addr;
            vtxCount = pc.count;
        } else if (kind == PCMD_TRI) {
            int capture;
            s32 id = port_nmat_key(dma != NULL ? (const void *) (uintptr_t) dma->words.w1 : NULL,
                                   (int) (0x10000000u | ((u32) (gSpriteOpaque != 0) << 27) | (u32) flags), 0, &capture);
            Gfx *g;
            if (capture) {
                gForceFlags = TRUE;
                material_load_simple(dl, flags);
                if (dma != NULL) {
                    if (sTexHandle) {
                        nmat_texture(dl, (const Gfx *) (uintptr_t) dma->words.w1, (int) dmaCount);
                    } else {
                        *(*dl)++ = *dma;
                    }
                }
                gDPNoOpTag((*dl)++, PORT_NMAT_TAG | id);
            }
            if (whitePrim == 1 || (whitePrim == 2 && capture)) {
                gDPSetPrimColor((*dl)++, 0, 0, 255, 255, 255, 255);
                whitePrim = FALSE;
            }
            gDPNoOpTag((*dl)++, PORT_NDRAW_TAG | id);
            g = (*dl)++;
            g->words.w0 = vtxAddr;
            g->words.w1 = c->words.w1;
            g = (*dl)++;
            g->words.w0 = vtxCount | (pc.flag & 1) << 16 | (1u << 17) | (1u << 18);
            g->words.w1 = pc.count;
            vtxAddr = 0;
            vtxCount = 0;
        } else if (kind == PCMD_END) {
            break;
        }
    }
    port_native_end();
    return 1;
}

/*
 * P93 (DKR_KIT_IDS, default 0): the kart kit's record names every batch's material, about 25 a kart, each found by its
 * key (port_nmat_key) every frame though they only change when a face blinks. Kept here per model: a batch whose
 * texture, flags and texture offset are as they were, with the material keys and the two global settings in them the
 * same and no new capture wanted, has the id it had. DKR_KIT_IDS_CHECK (test builds): each kept id is looked up anyway
 * and compared ("kart ids" check); 2 is broken on purpose (rule K6): once a race a kept id is taken one off.
 */
#define KIT_ID_MEMOS 16
typedef struct KitIdBatch {
    const void *tex;
    u32 flags;
    u16 id;
    u8 texOffset, textureIndex;
} KitIdBatch;
typedef struct KitIdMemo {
    const ObjectModel *model;
    s32 start;
    u32 gen, blocked, dirLight;
    KitIdBatch batch[PORT_KART_MAX_BATCHES];
} KitIdMemo;
static KitIdMemo *sKitIdMemos; // KIT_ID_MEMOS of them, allocated on first use
static KitIdMemo *sKitIdNow;   // The record's being written (NULL: none kept)
static u32 sKitIdNext, sKitIdBreakEpoch = ~0u, sKitIdShown, sKitIdChecks[2];

static __attribute__((cold, noinline)) void kit_ids_check(const TriangleBatchInfo *b, const void *tex, s32 id) {
    int capture;
    s32 now, wrong, broken = sKitIdsCheck == 2 && sKitIdBreakEpoch != plat_checks_epoch();
    if (broken) {
        sKitIdBreakEpoch = plat_checks_epoch();
        id ^= 1;
    }
    now = port_nmat_key(tex, (int) (b->flags | RENDER_FOG_ACTIVE), b->textureIndex != 0xFF ? b->texOffset << 14 : 0,
                        &capture);
    if (capture) {
        gPortNMatBad[now] = 1; // (asked for since the kept id was taken: the next record sees it)
    }
    wrong = now != id;
    plat_check_report("kart ids", wrong); /* the race's checks_run / checks_wrong */
    sKitIdChecks[1] += (u32) wrong;
    if ((++sKitIdChecks[0] & 16383) == 0) {
        plat_log("kart ids check: %u kept ids compared, %u wrong", (unsigned) sKitIdChecks[0],
                 (unsigned) sKitIdChecks[1]);
    }
    if (wrong && sKitIdShown < 5) {
        sKitIdShown++;
        plat_log("kart ids check: a kept material id is not its key's%s",
                 broken ? " (broken on purpose, DKR_KIT_IDS_CHECK=2)" : "");
    }
}

void port_kit_ids_begin(const void *model, int start, int n, unsigned short *ids) {
    const ObjectModel *mdl = (const ObjectModel *) model;
    KitIdMemo *m = NULL;
    s32 i;
    sKitIdNow = NULL;
    if (sKitIds) {
        if (sKitIdMemos == NULL) {
            sKitIdMemos = (KitIdMemo *) plat_malloc(KIT_ID_MEMOS * sizeof(KitIdMemo));
            if (sKitIdMemos != NULL) {
                __builtin_memset(sKitIdMemos, 0, KIT_ID_MEMOS * sizeof(KitIdMemo));
            }
        }
        for (i = 0; sKitIdMemos != NULL && i < KIT_ID_MEMOS; i++) {
            if (sKitIdMemos[i].model == mdl && sKitIdMemos[i].start == start) {
                m = &sKitIdMemos[i];
                break;
            }
        }
        if (m == NULL && sKitIdMemos != NULL) {
            m = &sKitIdMemos[sKitIdNext++ % KIT_ID_MEMOS];
            m->model = mdl;
            m->start = start;
            m->gen = sNMatKeysGen - 1;
        }
    }
    if (m == NULL) {
        for (i = 0; i < n; i++) {
            ids[i] = PORT_KIT_ID_NONE;
        }
        return;
    }
    if (m->gen != sNMatKeysGen || m->blocked != (u32) gBlockedRenderFlags ||
        m->dirLight != (u32) gUseDirectionalLighting) {
        m->gen = sNMatKeysGen;
        m->blocked = (u32) gBlockedRenderFlags;
        m->dirLight = (u32) gUseDirectionalLighting;
        for (i = 0; i < PORT_KART_MAX_BATCHES; i++) {
            m->batch[i].id = PORT_KIT_ID_NONE;
        }
    }
    sKitIdNow = m;
    for (i = 0; i < n; i++) {
        const TriangleBatchInfo *b = &mdl->batches[start + i];
        const KitIdBatch *k = &m->batch[i];
        const void *tex = b->textureIndex != 0xFF ? mdl->textures[b->textureIndex].texture : NULL;
        s32 id = PORT_KIT_ID_NONE;
        if (k->id != PORT_KIT_ID_NONE && k->flags == b->flags && k->texOffset == b->texOffset &&
            k->textureIndex == b->textureIndex && k->tex == tex && !gPortNMatBad[k->id]) {
            id = k->id;
            if (PLAT_DEBUG_TOOLS && sKitIdsCheck) {
                kit_ids_check(b, tex, id);
            }
        }
        ids[i] = (u16) id;
    }
}

void port_kit_ids_keep(int batch, int id) {
    const TriangleBatchInfo *b;
    KitIdBatch *k;
    if (sKitIdNow == NULL) {
        return;
    }
    b = &sKitIdNow->model->batches[sKitIdNow->start + batch];
    k = &sKitIdNow->batch[batch];
    k->tex = b->textureIndex != 0xFF ? sKitIdNow->model->textures[b->textureIndex].texture : NULL;
    k->flags = b->flags;
    k->texOffset = b->texOffset;
    k->textureIndex = b->textureIndex;
    k->id = (u16) id;
}

/*
 * P93 (DKR_KART_WHEELS, default 0): a car's wheels. Each was a matrix load, an anchor, a sprite
 * record, a matrix select and a billboard off, its frame's list decoded and its material looked up every frame; on a
 * car track the wheels in view cost the walk more than the karts' bodies. Here a wheel is one record (port_drawtag.h
 * PORT_WHEEL_TAG). What a frame's list says and its material's id are kept per frame (WheelMemo) and used again while
 * the list's words, the settings and the material keys are the same and the renderer wants no new capture.
 * DKR_KART_WHEELS_CHECK (test builds): each kept frame is also decoded and looked up as ever and compared ("wheel
 * record"); 3 is broken on purpose (rule K6): once a race a kept material id is taken one off.
 */
#define WHEEL_MEMOS 128
#define WHEEL_WORDS 12
typedef struct WheelMemo {
    const Gfx *frame;
    u32 words[WHEEL_WORDS]; // The frame's list, count words of it
    u32 gen, keyFlags, blocked, dirLight;
    u32 vtxAddr, triW1, triCount;
    u32 info; // The record's last word, less the matrix index
    s32 count;
} WheelMemo;
static WheelMemo *sWheelMemos; // WHEEL_MEMOS of them, allocated on first use
static u32 sWheelBreakEpoch = ~0u, sWheelShown, sWheelChecks[2];

/* How many wheels the car about to be drawn has (0 after it, and for anything else). One part alone (a hovercraft's
 * fan, a plane's propeller) costs more as a run of one than the usual way does, so only a car's wheels are records. */
void port_wheel_parts(int count) {
    nmat_level_check();
    sWheelsNow = sWheelKit && count >= 2;
}

int port_wheel_kit(void) {
    return sWheelsNow;
}

/* The frame's one tile and its material, as port_native_sprite reads them. FALSE: more than a tile, a longer list than
 * is kept, or a material that needs its capture (left marked for it). */
static __attribute__((cold, noinline)) s32 wheel_read(WheelMemo *m, const Gfx *frame, u32 keyFlags) {
    const Gfx *dma = NULL;
    u32 vtxCount = 0, flag = 0;
    s32 n, tiles = 0, id;
    int capture;
    m->frame = NULL;
    for (n = 0; n < WHEEL_WORDS / 2; n++) {
        PortCmd pc;
        s32 kind = port_cmd(frame[n].words.w0, frame[n].words.w1, &pc);
        m->words[n * 2] = frame[n].words.w0;
        m->words[n * 2 + 1] = frame[n].words.w1;
        if (kind == PCMD_CALL && pc.count != 0) {
            dma = &frame[n];
        } else if (kind == PCMD_VTX) {
            m->vtxAddr = pc.addr;
            vtxCount = pc.count;
        } else if (kind == PCMD_TRI) {
            m->triW1 = frame[n].words.w1;
            m->triCount = pc.count;
            flag = pc.flag & 1;
            tiles++;
        } else if (kind == PCMD_END) {
            break;
        }
    }
    if (n == WHEEL_WORDS / 2 || tiles != 1 || vtxCount == 0 || vtxCount > 0xFF) {
        return FALSE;
    }
    id = port_nmat_key(dma != NULL ? (const void *) (uintptr_t) dma->words.w1 : NULL, (int) keyFlags, 0, &capture);
    if (capture) {
        gPortNMatBad[id] = 1; // (nothing is captured here: port_native_sprite does it, on its own lookup)
        return FALSE;
    }
    m->count = (n + 1) * 2;
    m->gen = sNMatKeysGen;
    m->keyFlags = keyFlags;
    m->blocked = (u32) gBlockedRenderFlags;
    m->dirLight = (u32) gUseDirectionalLighting;
    m->info = (u32) id | vtxCount << 16 | flag << 24;
    m->frame = frame;
    return TRUE;
}

static __attribute__((cold, noinline)) void wheel_check(WheelMemo *m, const Gfx *frame, u32 keyFlags) {
    WheelMemo now;
    s32 wrong, broken = sWheelKitCheck == 3 && sWheelBreakEpoch != plat_checks_epoch();
    u32 info = m->info;
    if (broken) {
        sWheelBreakEpoch = plat_checks_epoch();
        info ^= 1;
    }
    if (!wheel_read(&now, frame, keyFlags)) {
        return; // (the renderer asked for a capture since: the next wheel of it sees that)
    }
    wrong = info != now.info || m->vtxAddr != now.vtxAddr || m->triW1 != now.triW1 || m->triCount != now.triCount;
    plat_check_report("wheel record", wrong); /* the race's checks_run / checks_wrong */
    sWheelChecks[1] += (u32) wrong;
    if ((++sWheelChecks[0] & 4095) == 0) {
        plat_log("wheel record check: %u kept frames compared, %u wrong", (unsigned) sWheelChecks[0],
                 (unsigned) sWheelChecks[1]);
    }
    if (wrong && sWheelShown < 5) {
        sWheelShown++;
        plat_log("wheel record check: a kept frame differs from its list%s",
                 broken ? " (broken on purpose, DKR_KART_WHEELS_CHECK=3)" : "");
    }
}

/* A vehicle part's frame as one record (the caller hasn't sent its matrix and anchor yet). Returns 0, with nothing
 * written, for one that must go the usual way. */
/* The kept record of a one-tile sprite frame (a wheel's, a particle's): read anew when its list, the material keys or
 * the settings that make its material have changed. NULL: more than a tile, or its material needs its capture. */
static WheelMemo *wheel_memo(const Gfx *frame, u32 keyFlags, int check) {
    WheelMemo *m;
    s32 i;
    if (frame == NULL) {
        return NULL;
    }
    if (sWheelMemos == NULL) {
        sWheelMemos = (WheelMemo *) plat_malloc(WHEEL_MEMOS * sizeof(WheelMemo));
        if (sWheelMemos == NULL) {
            return NULL;
        }
        __builtin_memset(sWheelMemos, 0, WHEEL_MEMOS * sizeof(WheelMemo));
    }
    m = &sWheelMemos[(u32) (((size_t) frame >> 3) * 2654435761u) >> 25]; // WHEEL_MEMOS = 128
    if (m->frame == frame && m->gen == sNMatKeysGen && m->keyFlags == keyFlags &&
        m->blocked == (u32) gBlockedRenderFlags && m->dirLight == (u32) gUseDirectionalLighting &&
        !gPortNMatBad[m->info & 0xFFFF]) {
        const u32 *now = (const u32 *) frame;
        for (i = 0; i < m->count; i++) {
            if (now[i] != m->words[i]) {
                break; // (another sprite's list there by now)
            }
        }
        if (i == m->count) {
            if (PLAT_DEBUG_TOOLS && check) {
                wheel_check(m, frame, keyFlags);
            }
            return m;
        }
    }
    return wheel_read(m, frame, keyFlags) ? m : NULL;
}

int port_wheel_record(Gfx **dl, const Gfx *frame, int flags, const void *mtx, const void *anchor, int index) {
    u32 keyFlags = 0x10000000u | ((u32) (gSpriteOpaque != 0) << 27) | (u32) flags;
    WheelMemo *m = wheel_memo(frame, keyFlags, sWheelKitCheck);
    Gfx *g;
    if (m == NULL) {
        return 0;
    }
    g = *dl;
    gDPNoOpTag(g++, PORT_WHEEL_TAG);
    g->words.w0 = OS_K0_TO_PHYSICAL(mtx);
    g->words.w1 = OS_K0_TO_PHYSICAL(anchor);
    g++;
    g->words.w0 = m->vtxAddr;
    g->words.w1 = m->triW1;
    g++;
    g->words.w0 = m->info | (u32) (index != 0) << 25;
    g->words.w1 = m->triCount;
    g++;
    *dl = g;
    port_native_end();
    return 1;
}

/* P93 (DKR_PART_DIRECT, default 0; port_drawtag.h PORT_PARTD_TAG): whether camera.c keeps a billboard's anchor and
 * matrix (and a sprite particle's colours) back for port_particle_record. */
int port_particle_direct(void) {
    return sPartDirect;
}

/* A billboard or sprite particle whose frame is one tile with a captured material, as one record: what its anchor,
 * matrix and billboard commands (a particle's PORT_PART_TAG record), its sprite record and the commands after it say.
 * bits: 1 the matrix index afterwards, 2 and 4 the primitive and environment colours set back, 8 env and prim are a
 * particle's colours, 16 the primitive colour is set white first. Returns 0, with nothing written, for any other
 * frame: the caller writes the usual commands. */
int port_particle_record(Gfx **dl, const Gfx *frame, int flags, const void *mtx, const void *anchor, unsigned env,
                         unsigned prim, int bits) {
    u32 keyFlags = 0x10000000u | ((u32) (gSpriteOpaque != 0) << 27) | (u32) flags;
    WheelMemo *m = wheel_memo(frame, keyFlags, sWheelKitCheck | sPartDirectCheck);
    Gfx *g;
    if (m == NULL) {
        return 0;
    }
    g = *dl;
    gDPNoOpTag(g++, PORT_PARTD_TAG);
    g->words.w0 = OS_K0_TO_PHYSICAL(mtx);
    g->words.w1 = OS_K0_TO_PHYSICAL(anchor);
    g++;
    g->words.w0 = m->vtxAddr;
    g->words.w1 = m->triW1;
    g++;
    g->words.w0 = m->info | ((u32) bits & 31) << 25;
    g->words.w1 = m->triCount;
    g++;
    g->words.w0 = env;
    g->words.w1 = prim;
    g++;
    *dl = g;
    port_native_end();
    return 1;
}

/* A texture rectangle's texture as a native material: on first use its load commands, then PORT_NRECT_TAG; the
 * caller's G_TEXRECT follows. Returns the id, or -1 with native draws off (the caller sends the load itself). */
int port_native_rect(Gfx **dl, const void *texture) {
    const TextureHeader *tex = (const TextureHeader *) texture;
    int capture;
    s32 id;
    if (!port_native_draw() || tex == NULL) {
        return -1;
    }
    id = port_nmat_key(texture, 0x08000000, 0, &capture);
    if (capture) {
        nmat_texture(dl, tex->cmd, tex->numberOfCommands);
        gDPNoOpTag((*dl)++, PORT_NMAT_TAG | id);
    }
    gDPNoOpTag((*dl)++, PORT_NRECT_TAG | id);
    return id;
}

/* After native batches: the renderer's settings are the last captured material's, so the next material_set sets
 * everything again. */
void port_native_end(void) {
    gForceFlags = TRUE;
    gCurrentTextureHeader = NULL;
}

static inline s32 normal_byte(s32 n, float k) {
    float f = n * k;
    return (s32) (f >= 0.0f ? f + 0.5f : f - 0.5f);
}

/* Normals into the colours of the batches the routines light (as their loops walk them), scaled so the largest
 * component is 127 (not all models' normals are unit length); gl->scale gets the scale's inverse. */
static void store_normals(ObjectModel *model, Object *obj, GpuLight *gl) {
    TriangleBatchInfo *batch, *batchEnd = model->batches + model->numberOfBatches;
    Vec3s *normals;
    Vertex *verts;
    s32 count, pass, biggest = 1, first = -1, last = 0;
    float k = 0.0f;
    for (pass = 0; pass < 2; pass++) {
    batch = model->batches;
    normals = model->normals;
    verts = obj->curVertData;
    do {
        count = batch[1].verticesOffset - batch->verticesOffset;
        if (batch->miscData == BATCH_VTX_COL) {
            verts += count;
            if (batch->flags & 0x8000) {
                normals += count;
            }
        } else {
            while (count-- > 0) {
                if (pass == 0) {
                    s32 c[3] = { normals->x, normals->y, normals->z }, q;
                    for (q = 0; q < 3; q++) {
                        s32 m = c[q] < 0 ? -c[q] : c[q];
                        biggest = m > biggest ? m : biggest;
                    }
                } else {
                    verts->r = (u8) (s8) normal_byte(normals->x, k);
                    verts->g = (u8) (s8) normal_byte(normals->y, k);
                    verts->b = (u8) (s8) normal_byte(normals->z, k);
                    verts->a = 0xFF;
                    last = verts - obj->curVertData;
                    first = first < 0 ? last : first;
                }
                verts++;
                normals++;
            }
        }
        batch++;
    } while (batch < batchEnd);
    k = 127.0f / (float) biggest;
    }
    gl->scale = (float) biggest / 127.0f;
    gl->check[0] = first < 0 ? 0 : first;
    gl->check[1] = last;
    gl->checkRgba[0] = vertex_rgba(&obj->curVertData[gl->check[0]]);
    gl->checkRgba[1] = vertex_rgba(&obj->curVertData[gl->check[1]]);
}

/* The light, from the routine's direction and factor c (grey = ambient + (n . dir) * c over 255). */
static void gpu_light_set(ObjectModel *model, Object *obj, GpuLight *gl, s32 dirX, s32 dirY, s32 dirZ, float c,
                          float ambient) {
    if (gl->fresh) {
        store_normals(model, obj, gl);
    }
    c *= gl->scale / 255.0f;
    gl->l[0] = dirX * c;
    gl->l[1] = dirY * c;
    gl->l[2] = dirZ * c;
    gl->l[3] = ambient / 255.0f;
}

/**
 * Updates the vertices of an animated object model for the object's current animation and frame.
 * Returns 1 if the vertices were updated, 0 if nothing changed.
 */
s32 obj_animate(Object *obj) {
    s32 modelIndex;
    ModelInstance *inst;
    ObjectModel *model;
    s32 frame;   // t9
    s32 animID;  // a3
    s32 keyframe; // a0
    s32 lastLength; // t2
    s32 prevKeyframe; // s0
    s32 frac; // t8
    s32 stride; // t4
    s32 numAnimVerts;
    s16 *work; // s1
    s16 *deltas; // D_8011D644
    s16 *vertIndices;
    s16 *vertIndicesEnd;
    Vertex *baseVerts;
    Vertex *outVerts;
    u8 *anim;
    u8 *src;
    s16 *dst;
    s16 *dstEnd;
    s32 x, y, z, tilt;
    s32 idx;
    s32 native;
    u8 *deltaSrc;

    modelIndex = obj->modelIndex;
    if (modelIndex < 0) {
        modelIndex = 0;
    }
    if (!(modelIndex < obj->header->numberOfModelIds)) {
        modelIndex = obj->header->numberOfModelIds;
    }
    inst = obj->modelInstances[modelIndex];
    model = inst->objModel;
    if (model->animations == NULL) {
        return 0;
    }
    frame = obj->animFrame;
    animID = obj->animationID;
    if (frame == inst->animationFrameCount && animID == inst->animationID) {
        return 0;
    }
    if (animID < 0) {
        animID = 0;
    }
    if (!(animID < model->numberOfAnimations)) {
        animID = model->numberOfAnimations - 1;
    }
    lastLength = 0;
    if (model->numberOfAnimations > 0) {
        lastLength = model->animations[animID].animLength - 2;
    }
    keyframe = (u32) frame >> 4;
    if (lastLength < keyframe) {
        frame = 0;
        keyframe = 0;
        inst->animationID = -1;
    }
    work = (s16 *) inst->vertices[2];
    if (animID == inst->animationID) {
        prevKeyframe = inst->animationFrame;
    } else {
        prevKeyframe = -1;
    }
    inst->animationID = animID;
    inst->animationFrameCount = frame;
    inst->animationFrame = keyframe;
    frac = frame & 0xF;
    anim = model->animations[animID].animData;
    native = model->animations[animID].native;
    numAnimVerts = model->numberOfAnimatedVertices;
    vertIndices = (s16 *) model->animatedVertexIndices;
    vertIndicesEnd = vertIndices + model->numberOfVertices;

    if (keyframe == 0 || prevKeyframe == -1) {
        // Rebuild the work buffer from the first keyframe's absolute positions.
        u8 *positions = anim + 0xC;
        s16 *indexPtr = vertIndices;
        baseVerts = model->vertices;
        while (indexPtr < vertIndicesEnd) {
            idx = *indexPtr;
            if (idx != -1) {
                dst = work + idx * 3;
                src = positions + idx * 6;
                dst[0] = baseVerts->x + anim_s16(src + 0, native);
                dst[1] = baseVerts->y + anim_s16(src + 2, native);
                dst[2] = baseVerts->z + anim_s16(src + 4, native);
            }
            indexPtr++;
            baseVerts++;
        }
        prevKeyframe = 0;
    }
    stride = numAnimVerts * 3 + 12;

    // Step forwards through the keyframe deltas.
    if (prevKeyframe < keyframe) {
        u8 *frameData = anim + stride * (prevKeyframe + 2);
        do {
            src = frameData;
            frameData += stride;
            dst = work;
            dstEnd = work + numAnimVerts * 3;
            do {
                dst[0] += (s8) src[0];
                dst[1] += (s8) src[1];
                dst[2] += (s8) src[2];
                dst += 3;
                src += 3;
            } while (dst < dstEnd);
            prevKeyframe++;
        } while (prevKeyframe < keyframe);
    }
    // Or backwards.
    if (keyframe < prevKeyframe) {
        u8 *frameData = anim + stride * (prevKeyframe + 2);
        do {
            frameData -= stride;
            prevKeyframe--;
            src = frameData;
            dst = work;
            dstEnd = work + numAnimVerts * 3;
            do {
                dst[0] -= (s8) src[0];
                dst[1] -= (s8) src[1];
                dst[2] -= (s8) src[2];
                dst += 3;
                src += 3;
            } while (dst < dstEnd);
        } while (keyframe < prevKeyframe);
    }

    // Interpolate towards the next keyframe.
    src = anim + stride * (prevKeyframe + 2);
    deltaSrc = src;
    deltas = (s16 *) D_8011D644;
    if (!native) {
        dst = deltas;
        dstEnd = deltas + numAnimVerts * 3;
        do {
            dst[0] = (s16) ((u32) ((s8) src[0] * frac) >> 4);
            dst[1] = (s16) ((u32) ((s8) src[1] * frac) >> 4);
            dst[2] = (s16) ((u32) ((s8) src[2] * frac) >> 4);
            dst += 3;
            src += 3;
        } while (dst < dstEnd);
    }

    // Interpolate the model offset and head tilt stored in each keyframe's header.
    src = anim;
    if (keyframe != 0) {
        src = anim + stride * (keyframe + 1) - 12;
    }
    x = anim_s16(src + 0, native);
    y = anim_s16(src + 2, native);
    z = anim_s16(src + 4, native);
    tilt = anim_s16(src + 0xA, native);
    src += stride;
    if (keyframe == 0) {
        src += stride - 12;
    }
    inst->offsetX = x + (s32) ((u32) ((anim_s16(src + 0, native) - x) * frac) >> 4);
    inst->offsetY = y + (s32) ((u32) ((anim_s16(src + 2, native) - y) * frac) >> 4);
    inst->offsetZ = z + (s32) ((u32) ((anim_s16(src + 4, native) - z) * frac) >> 4);
    inst->headTilt = tilt + (s32) ((u32) ((anim_s16(src + 0xA, native) - tilt) * frac) >> 4);

    // Write the final vertex positions into the other vertex buffer.
    inst->animationTaskNum ^= 1;
    outVerts = inst->vertices[(u8) inst->animationTaskNum];
    if (native) {
        // The interpolated offsets are worked out here, per vertex, instead of in a scratch buffer first.
        const s8 *d = (const s8 *) deltaSrc;
        while (vertIndices < vertIndicesEnd) {
            idx = *vertIndices++;
            if (idx != -1) {
                const s16 *a = work + idx * 3;
                const s8 *b = d + idx * 3;
                outVerts->x = a[0] + (s16) ((u32) (b[0] * frac) >> 4);
                outVerts->y = a[1] + (s16) ((u32) (b[1] * frac) >> 4);
                outVerts->z = a[2] + (s16) ((u32) (b[2] * frac) >> 4);
            }
            outVerts++;
        }
        return 1;
    }
    while (vertIndices < vertIndicesEnd) {
        idx = *vertIndices++;
        if (idx != -1) {
            s16 *a = work + idx * 3;
            s16 *b = deltas + idx * 3;
            outVerts->x = a[0] + b[0];
            outVerts->y = a[1] + b[1];
            outVerts->z = a[2] + b[2];
        }
        outVerts++;
    }
    return 1;
}

/* A vertex colour (r, g, b, a bytes after the position) stored as two halfwords; grey values 0..255 only, anything
 * else goes through store_shade as before. */
static inline void store_shade_native(Vertex *v, s32 value) {
    if ((u32) value <= 0xFF) {
        u16 lo = (u16) (value * 0x0101);
        u16 hi = (u16) (value | 0xFF00);
        __builtin_memcpy(&v->r, &lo, 2);
        __builtin_memcpy(&v->b, &hi, 2);
    } else {
        store_shade(v, value);
    }
}

static void shade_fast_native(ObjectModel *model, Object *obj, s32 base, s32 dirX, s32 dirY, s32 dirZ) {
    TriangleBatchInfo *batch = model->batches, *batchEnd = batch + model->numberOfBatches;
    Vec3s *normals = model->normals;
    Vertex *verts = obj->curVertData;
    s32 count, dot, value;
    do {
        count = batch[1].verticesOffset - batch->verticesOffset;
        if (batch->miscData == BATCH_VTX_COL) {
            verts += count;
            if (batch->flags & 0x8000) {
                normals += count;
            }
        } else {
            while (count-- > 0) {
                dot = (normals->x * dirX + normals->y * dirY + normals->z * dirZ) >> 11;
                normals++;
                if (dot <= 0) {
                    value = base;
                } else {
                    value = ((u32) (dot * base) >> 16) + base;
                    if (value >= 0x100) {
                        value = 0xFF;
                    }
                }
                store_shade_native(verts, value);
                verts++;
            }
        }
        batch++;
    } while (batch < batchEnd);
}

/**
 * Applies simple directional shading to an object's vertex colours.
 */
void obj_shade_fast(ObjectModel *model, Object *obj, f32 intensity) {
    ShadeProperties *shading = obj->shading;
    TriangleBatchInfo *batch, *batchEnd;
    Vec3s *normals;
    Vertex *verts;
    s32 base, dirX, dirY, dirZ, count, dot, value;

    if (shading == NULL) {
        return;
    }
    base = (s32) (shading->unk0 * intensity * 160.0f);
    dirX = shading->shadowDirX;
    dirY = shading->shadowDirY;
    dirZ = shading->shadowDirZ;
    {
        GpuLight *gl = gpu_light_take(obj, model);
        if (gl != NULL) {
            // value = base + (n . dir) * base / 2^27
            k5_shade_skip(obj, 0, 0, 0, 0, 0, 0); // (normals, not this memo's colours)
            gpu_light_set(model, obj, gl, dirX, dirY, dirZ, (float) base / 134217728.0f, (float) base);
            return;
        }
    }
    if (k5_shade_skip(obj, 1, base, dirX, dirY, dirZ, 0)) {
        return; // P77 K5: the buffer holds this shade already
    }
    normals = model->normals;
    verts = obj->curVertData;
    batch = model->batches;
    batchEnd = batch + model->numberOfBatches;
    if (native_anim_on()) {
        shade_fast_native(model, obj, base, dirX, dirY, dirZ);
        return;
    }
    do {
        count = batch[1].verticesOffset - batch->verticesOffset;
        if (batch->miscData == BATCH_VTX_COL) {
            verts += count;
            if (batch->flags & 0x8000) {
                normals += count;
            }
        } else {
            while (count-- > 0) {
                dot = (normals->x * dirX + normals->y * dirY + normals->z * dirZ) >> 11;
                normals++;
                if (dot <= 0) {
                    value = base;
                } else {
                    value = ((u32) (dot * base) >> 16) + base;
                    if (value >= 0x100) {
                        value = 0xFF;
                    }
                }
                store_shade(verts, value);
                verts++;
            }
        }
        batch++;
    } while (batch < batchEnd);
}

/**
 * Lights an object's vertices using the shadow direction relative to the object's rotation.
 */
void calc_dynamic_lighting_for_object_2(Object *obj, ObjectModel *model, s16 useProjection, f32 intensity) {
    ShadeProperties *shading = obj->shading;
    TriangleBatchInfo *batch, *batchEnd;
    ObjectTransform trans;
    MtxF mtx;
    Vec3f dir;
    Vec3s *normals;
    Vertex *verts;
    f32 scale;
    s32 ambient, diffuse, dirX, dirY, dirZ, count, dot, value;

    if (shading == NULL) {
        return;
    }
    dir.f[0] = (f32) (shading->shadowDirX << 2);
    dir.f[1] = (f32) (shading->shadowDirY << 2);
    dir.f[2] = (f32) (shading->shadowDirZ << 2);
    if (useProjection) {
        mtxf_transform_dir(get_projection_matrix_f32(), &dir, &dir);
    }
    trans.rotation.x_rotation = -obj->trans.rotation.x_rotation;
    trans.rotation.y_rotation = -obj->trans.rotation.y_rotation;
    trans.rotation.z_rotation = -obj->trans.rotation.z_rotation;
    trans.scale = 1.0f;
    trans.x_position = 0.0f;
    trans.y_position = 0.0f;
    trans.z_position = 0.0f;
    mtxf_from_inverse_transform(&mtx, &trans);
    mtxf_transform_dir(&mtx, &dir, &dir);

    scale = shading->unk0 * intensity * 255.0f;
    ambient = (s32) (shading->ambient * scale);
    diffuse = (s32) (shading->diffuse * scale);
    dirX = (s32) dir.f[0];
    dirY = (s32) dir.f[1];
    dirZ = (s32) dir.f[2];
    {
        GpuLight *gl = gpu_light_take(obj, model);
        if (gl != NULL) {
            // value = ambient + (n . dir) * diffuse / 2^28
            k5_shade_skip(obj, 0, 0, 0, 0, 0, 0); // (normals, not this memo's colours)
            gpu_light_set(model, obj, gl, dirX, dirY, dirZ, (float) diffuse / 268435456.0f, (float) ambient);
            return;
        }
    }
    if (k5_shade_skip(obj, 2, ambient, diffuse, dirX, dirY, dirZ)) {
        return; // P77 K5: the buffer holds this shade already
    }
    normals = model->normals;
    verts = obj->curVertData;
    batch = model->batches;
    batchEnd = batch + model->numberOfBatches;
    do {
        count = batch[1].verticesOffset - batch->verticesOffset;
        if (batch->miscData == BATCH_VTX_COL) {
            verts += count;
            if (batch->flags & 0x8000) {
                normals += count;
            }
        } else {
            while (count-- > 0) {
                dot = (normals->x * dirX + normals->y * dirY + normals->z * dirZ) >> 7;
                normals++;
                if (dot <= 0) {
                    value = ambient;
                } else {
                    value = ((u32) (dot * diffuse) >> 21) + ambient;
                    if (value >= 0x100) {
                        value = 0xFF;
                    }
                }
                store_shade(verts, value);
                verts++;
            }
        }
        batch++;
    } while (batch < batchEnd);
}

/* DKR_INTERP60 (S8 / P39): whether the game tags whose matrices come next (port_drawtag.h PORT_IKEY_TAG). Read again
 * when a switch changes (the Test run page's "60 Hz picture" row). */
int port_interp_tags(void) {
    static int sEpoch = -1, sOn;
    if (sEpoch != gPlatSwitchEpoch) {
        sEpoch = gPlatSwitchEpoch;
        sOn = plat_switch("DKR_INTERP60", 0) != 0;
    }
    return sOn;
}

/* PORT_IMOVE_TAG (port_drawtag.h): thing is at (x, y, z), and what is drawn next moves with it. Only while
 * port_interp_tags() says so. */
PLAT_COLD void port_imove_at(Gfx **dl, const void *thing, float x, float y, float z) {
    float at[3] = { x, y, z };
    u32 bits[3], hash = ((u32) (uintptr_t) thing >> 3) * 0x9E3779B1u;
    __builtin_memcpy(bits, at, sizeof(bits));
    gDPNoOpTag((*dl)++, PORT_IMOVE_TAG | ((hash >> 17) << 1) | 1);
    (*dl)->words.w0 = bits[0];
    (*dl)->words.w1 = bits[1];
    (*dl)++;
    (*dl)->words.w0 = bits[2];
    (*dl)->words.w1 = 0;
    (*dl)++;
}

/* The same for something lying on the ground under thing, a shadow: its height is its own polygons' (halfway between
 * the lowest and the highest corner), as a kart in the air has its shadow follow the ground. */
PLAT_COLD void port_imove_ground(Gfx **dl, const void *thing, float x, float z, const void *corners, int count) {
    const Vertex *verts = corners;
    int i, low, high;
    if (count <= 0) {
        return;
    }
    low = high = verts[0].y;
    for (i = 1; i < count; i++) {
        low = verts[i].y < low ? verts[i].y : low;
        high = verts[i].y > high ? verts[i].y : high;
    }
    port_imove_at(dl, thing, x, (float) (low + high) * 0.5f, z);
}
