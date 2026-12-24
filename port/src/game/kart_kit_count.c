/*
 * DKR_KART_KIT_COUNT=1 (host only, P77 step 0, proposals/3ds-kart-kit-p77-plan.md): what one record per kart with
 * GPU-resident vertex slots written only on change (the "kart kit") would have to do. No behaviour change.
 *
 * Per racer draw (render_mesh's opaque pass, src/objects.c):
 *  (a) batches drawn, parts after merging neighbouring batches of the same material and light state, the distinct
 *      (material, light) pairs, two-load batches (the head), and the vertices the batches load;
 *  (b) whether the kit's slot write would be needed: the buffer's stamp changed since this instance's last draw
 *      (today's stamps, P72 A), and whether its contents really changed (positions + colours, positions only);
 *  (c) per animation update (render_3d_model's animUpdateTimer <= 0): whether obj_animate rewrote the positions,
 *      player and AI apart;
 *  (d) racers the kit can't take: a batch still being captured (port_nmat_key), see-through batches (render_mesh's
 *      opaque pass stops at the first), an animated texture (gObjectTexAnim / hasAnimatedTexture);
 *  (e) karts that cross the guard band (gfx_rdp.c native_gpu_draw's gfxb_model_check verdict for a racer record,
 *      a kart = the racer records of one object's matrix).
 * Logged with the renderer's 600-frame counts ("kart kit count" lines). Stop line (plan step 0): parts a kart over
 * ~15, or more than 70% of kart-frames still written with K5 (positions changed) and GPU light -> report first.
 */
#ifdef PORT_KART_KIT_COUNT
#include <ultra64.h>
#include "types.h"
#include "structs.h"
#include "objects.h"
#include "textures_sprites.h"
#include "plat/plat.h"
#include "port_drawtag.h"

#define KKC_INST 64
typedef struct {
    const ModelInstance *inst;
    const Vertex *buf;
    u32 stamp, hashAll, hashPos;
    u32 level;
} KkcSeen;

static int sOn = -1;
static KkcSeen sSeen[KKC_INST];
static struct {
    unsigned long draws, batches, parts, distinct, twoLoad, verts, capture, seeThrough, animTex;
    unsigned long seen, stampChanged, allChanged, posChanged, bufFlipped;
    unsigned long updPlayer, updAi, animPlayer, animAi;
    unsigned long walkKarts, walkGuard, walkHidden, walkRecs, walkCpuRecs, walkParts, walkDraws, walkTris;
    unsigned long maxParts, maxDistinct;
} s;

/* this render_mesh call's running state */
static struct {
    int active, lastId, lastWant, parts, nDistinct;
    u32 distinct[64];
} m;

int port_kkc_on(void) {
    if (sOn < 0) {
        sOn = plat_switch("DKR_KART_KIT_COUNT", 0) != 0;
    }
    return sOn;
}

static u32 fnv(u32 h, const void *p, int n) {
    const u8 *b = (const u8 *) p;
    int i;
    for (i = 0; i < n; i++) {
        h = (h ^ b[i]) * 16777619u;
    }
    return h;
}

void port_kkc_update(const Object *obj, int racerPlayer, int animated) {
    if (!port_kkc_on()) {
        return;
    }
    (void) obj;
    if (racerPlayer) {
        s.updPlayer++;
        s.animPlayer += animated != 0;
    } else {
        s.updAi++;
        s.animAi += animated != 0;
    }
}

void port_kkc_mesh_begin(const Object *obj, s32 flags) {
    m.active = port_kkc_on() && obj != NULL && obj->behaviorId == BHV_RACER && !(flags & RENDER_SEMI_TRANSPARENT);
    m.lastId = -1;
    m.lastWant = -1;
    m.parts = 0;
    m.nDistinct = 0;
}

void port_kkc_batch(s32 id, s32 want, s32 twoLoad, s32 capture, s32 numVerts) {
    u32 key = ((u32) id << 1) | (u32) (want != 0);
    int i;
    if (!m.active) {
        return;
    }
    s.batches++;
    s.twoLoad += twoLoad != 0;
    s.verts += (unsigned long) numVerts;
    if (capture) {
        m.active |= 2; // A batch still captured this frame: the kit's record can't be made (old path)
    }
    if (id != m.lastId || want != m.lastWant) {
        m.parts++;
        m.lastId = id;
        m.lastWant = want;
    }
    for (i = 0; i < m.nDistinct && m.distinct[i] != key; i++) {
    }
    if (i == m.nDistinct && i < 64) {
        m.distinct[m.nDistinct++] = key;
    }
}

void port_kkc_mesh_end(const Object *obj, const ObjectModel *model, s32 endIndex, s32 texAnim) {
    const ModelInstance *inst;
    KkcSeen *e = NULL;
    int i, n;
    u32 t, stamp, hAll, hPos;
    if (!m.active) {
        return;
    }
    s.draws++;
    s.parts += (unsigned long) m.parts;
    s.distinct += (unsigned long) m.nDistinct;
    if ((unsigned long) m.parts > s.maxParts) {
        s.maxParts = (unsigned long) m.parts;
    }
    if ((unsigned long) m.nDistinct > s.maxDistinct) {
        s.maxDistinct = (unsigned long) m.nDistinct;
    }
    s.capture += (m.active & 2) != 0;
    s.seeThrough += endIndex >= 0;
    s.animTex += texAnim || model->hasAnimatedTexture > 0;
    inst = obj->modelInstances[obj->modelIndex];
    if (inst == NULL || obj->curVertData == NULL) {
        return;
    }
    t = (u32) inst->animationTaskNum & 1;
    stamp = inst->portVertStamp[t];
    n = model->numberOfVertices;
    hAll = 2166136261u;
    hPos = 2166136261u;
    for (i = 0; i < n; i++) {
        const Vertex *v = &obj->curVertData[i];
        hPos = fnv(hPos, &v->x, 6);
        hAll = fnv(hAll, v, sizeof(Vertex));
    }
    for (i = 0; i < KKC_INST; i++) {
        if (sSeen[i].inst == inst && sSeen[i].level == gPortLevelLoads) {
            e = &sSeen[i];
            break;
        }
    }
    if (e == NULL) {
        for (i = 0; i < KKC_INST; i++) {
            if (sSeen[i].inst == NULL || sSeen[i].level != gPortLevelLoads) {
                e = &sSeen[i];
                break;
            }
        }
        if (e == NULL) {
            return;
        }
        e->inst = inst;
        e->level = gPortLevelLoads;
    } else {
        // Compared with this instance's last draw (the slot holds what it wrote then)
        s.seen++;
        s.stampChanged += e->buf != obj->curVertData || e->stamp != stamp;
        s.bufFlipped += e->buf != obj->curVertData;
        s.allChanged += e->hashAll != hAll;
        s.posChanged += e->hashPos != hPos;
    }
    e->buf = obj->curVertData;
    e->stamp = stamp;
    e->hashAll = hAll;
    e->hashPos = hPos;
}

/* The walk's side (gfx_rdp.c): a racer record's guard-band verdict; mtx tells one kart from the next. */
static float sLastMtx[16];
static int sKartBad, sKartHidden, sKartOpen, sPartGroups;
static const void *sPartMat;
static void walk_part_close(void) {
    if (sPartMat != NULL) {
        s.walkParts++;
        s.walkDraws += (unsigned long) ((sPartGroups & 1) + ((sPartGroups >> 1) & 1));
    }
    sPartMat = NULL;
    sPartGroups = 0;
}
static void walk_kart_close(void) {
    walk_part_close();
    if (sKartOpen) {
        s.walkKarts++;
        s.walkGuard += sKartBad != 0;
        s.walkHidden += sKartHidden != 0 && !sKartBad;
    }
    sKartOpen = sKartBad = sKartHidden = 0;
}

void port_kkc_walk_record(const float *mtx, int verdict /* 0 GPU, 1 hidden, 2 CPU (guard band) */, const void *mat,
                          int groups, int tris) {
    if (!port_kkc_on()) {
        return;
    }
    if (!sKartOpen || __builtin_memcmp(sLastMtx, mtx, sizeof(sLastMtx)) != 0) {
        walk_kart_close();
        __builtin_memcpy(sLastMtx, mtx, sizeof(sLastMtx));
        sKartOpen = 1;
    }
    if (mat != sPartMat) {
        walk_part_close();
        sPartMat = mat;
    }
    sPartGroups |= groups;
    s.walkTris += (unsigned long) tris;
    s.walkRecs++;
    s.walkCpuRecs += verdict == 2;
    sKartBad |= verdict == 2;
    sKartHidden |= verdict == 1;
}

void port_kkc_walk_other(void) {
    if (sKartOpen) {
        walk_kart_close();
    }
}

void port_kkc_log(unsigned long frames) {
    double f = frames ? (double) frames : 1.0, d = s.draws ? (double) s.draws : 1.0;
    double sn = s.seen ? (double) s.seen : 1.0;
    if (!port_kkc_on() || s.draws == 0) {
        return;
    }
    walk_kart_close();
    {
        double wk = s.walkKarts ? (double) s.walkKarts : 1.0;
        plat_log("kart kit count: walk karts (one-matrix runs of racer records on the GPU path) %.2f a frame: "
                 "records %.1f, parts (same-material runs) %.1f, GPU draws by part and cull group %.1f, tris %.0f a kart",
                 s.walkKarts / f, s.walkRecs / wk, s.walkParts / wk, s.walkDraws / wk, s.walkTris / wk);
    }
    plat_log("kart kit count (%lu frames): racer draws %.2f a frame; a kart: batches %.1f, parts %.1f (max %lu), "
             "distinct %.1f (max %lu), two-load %.1f, vertices %.0f; old path: capture %.1f%%, see-through %.1f%%, "
             "animated texture %.1f%%",
             frames, s.draws / f, s.batches / d, s.parts / d, s.maxParts, s.distinct / d, s.maxDistinct, s.twoLoad / d,
             s.verts / d, 100.0 * s.capture / d, 100.0 * s.seeThrough / d, 100.0 * s.animTex / d);
    plat_log("kart kit count: kart-frames needing a slot write: stamp changed %.1f%% (buffer flipped %.1f%%), "
             "contents changed %.1f%%, positions changed %.1f%% (K5 + GPU light); obj_animate rewrote positions on "
             "%.1f%% of player updates (%lu), %.1f%% of AI updates (%lu); walk: %.2f karts a frame, guard band %.1f%%, "
             "hidden %.1f%%, CPU records %.1f%%",
             100.0 * s.stampChanged / sn, 100.0 * s.bufFlipped / sn, 100.0 * s.allChanged / sn,
             100.0 * s.posChanged / sn, s.updPlayer ? 100.0 * s.animPlayer / s.updPlayer : 0.0, s.updPlayer,
             s.updAi ? 100.0 * s.animAi / s.updAi : 0.0, s.updAi, s.walkKarts / f,
             s.walkKarts ? 100.0 * s.walkGuard / s.walkKarts : 0.0,
             s.walkKarts ? 100.0 * s.walkHidden / s.walkKarts : 0.0,
             s.walkRecs ? 100.0 * s.walkCpuRecs / s.walkRecs : 0.0);
    {
        unsigned long keepMaxP = 0, keepMaxD = 0;
        (void) keepMaxP; (void) keepMaxD;
        __builtin_memset(&s, 0, sizeof(s)); // A window each log
    }
}
#endif
