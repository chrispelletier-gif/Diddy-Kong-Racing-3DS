/*
 * P93 item 8, the track kit's game side (DKR_TRACK_KIT, port_drawtag.h PORT_TRACK_KIT_TAG; the renderer's side is
 * port/src/gfx/gfx_track_kit.inc). render_level_segment looked at every batch of every segment in view each frame,
 * keyed its material and wrote three to six commands for it, though nothing about a track batch changes while a level is
 * loaded except the frame an animated texture is at. Here the level's batches are listed once (track_kit_make: the box,
 * the material's number and which pass draws each), and a pass over the track is one record: the segments in view and
 * the ids of the materials they use. A material the renderer has to be told of (new, or its texture gone) has its
 * commands put in before the record, as before.
 *
 * Left to render_level_segment: a level with more materials than a record holds, a view with more animated batches than
 * it holds, a frame whose records are all on their way to the renderer still, and pulsing lights (Spaceport Alpha),
 * which are drawn after the record; a see-through pass with any is wholly the old way, as its order matters.
 *
 * DKR_TRACK_KIT_CHECK=1 (test builds; turns the kit on): the batches render_level_segment would draw are worked out its
 * way each frame and must be the kit's, in order, with the same materials ("track kit list"). 2 (rule K6): one
 * batch in each race is compared with the material after its own. The renderer's half of the check is in its file.
 */
#include <ultra64.h>
#include "types.h"
#include "structs.h"
#include "port.h"
#include "plat/plat.h"
#include "port_drawtag.h"
#include "textures_sprites.h"
#include "tracks.h"
#include "waves.h"

#define KIT_RECS 8 // Used in turn: two a frame, at most three frames on their way
#define KIT_MASK ((PORT_TRACK_KIT_MATS + 31) / 32)

typedef struct KitMat {
    TextureHeader *tex;
    u32 flags; // As the material's key has them, without the anti-aliasing setting
    s32 texOffset;
    s16 id; // -1: not known
} KitMat;

typedef struct KitAnim {
    const TriangleBatchInfo *batch;
    TextureHeader *tex;
} KitAnim;

extern LevelModel *gCurrentLevelModel;
extern LevelHeader *gCurrentLevelHeader2;
extern s32 gAntiAliasing;
extern s16 gForceFlags;
extern TextureHeader *gCurrentTextureHeader;
extern s32 gBlockedRenderFlags;
extern s16 gUseDirectionalLighting;
extern s32 gWaveBlockCount;
extern volatile unsigned char gPortNMatBad[]; // obj_asm.c
s32 waves_block_hq(LevelModelSegment *block);
void material_set(Gfx **dList, TextureHeader *texhead, s32 flags, s32 texOffset);

static unsigned int sLevel = ~0u; // The level the kit was made (or refused) for
static s32 sOn;                   // DKR_TRACK_KIT as the level loaded; 0 too when the level can't have one
static s32 sCheck;
static s32 sPulse;                // render_level_segment draws only the pulsing lights
static s32 sPulses[2];            // The level has some, by pass
static PortTrackKit sKit;
static void *sMemory;
static KitMat sMats[PORT_TRACK_KIT_MATS];
static s32 sNumMats;
static u32 *sMasks; // Three a segment, KIT_MASK words each: the opaque run's materials, the see-through run's, those but water's
static KitAnim *sAnims;
static u32 sIdGen, sIdBlocked, sIdAa;
static s32 sIdLight;
static PortTrackRec *sRecs;
static u32 sRecFrame[KIT_RECS]; // The display list each was last written for, as the renderer counts them
static u32 sRecNext;
static u32 sBreakEpoch = ~0u, sShown;

int port_track_kit_pulse(void) {
    return sPulse;
}

static inline s32 rec_free(u32 i) {
    return (s32) (gPlatCounters[PLAT_COUNTER_GFX_DONE] - sRecFrame[i]) >= 0;
}

/* render_level_segment's rules: the batch's key flags (without the anti-aliasing setting), and the pass that draws it
 * (0 opaque, 1 see-through), or -1: neither. */
static s32 batch_pass(const LevelModelSegment *seg, s32 i, u32 *flags, TextureHeader **tex) {
    const TriangleBatchInfo *b = &seg->batches[i];
    s32 textureFlags = 0, solid, through = i >= seg->numberofOpaqueBatches;
    *tex = NULL;
    if (b->flags & RENDER_HIDDEN) {
        return -1;
    }
    if (b->textureIndex != 0xFF) {
        *tex = gCurrentLevelModel->textures[b->textureIndex].texture;
        textureFlags = (*tex)->flags;
    }
    *flags = b->flags | RENDER_FOG_ACTIVE | RENDER_Z_COMPARE;
    solid = (!(textureFlags & RENDER_SEMI_TRANSPARENT) && !(*flags & RENDER_WATER)) || (*flags & RENDER_DECAL);
    return solid == !through ? through : -1;
}

static inline u32 aa_flags(u32 flags) {
    return (flags & (RENDER_CUTOUT | RENDER_DECAL)) ? flags : flags | (u32) gAntiAliasing;
}

static inline s32 batch_animated(const TriangleBatchInfo *b) {
    return (b->flags & RENDER_TEX_ANIM) && b->textureIndex != 0xFF; // (track_tex_anim's)
}

static void box_begin(s16 lo[3], s16 hi[3]) {
    lo[0] = lo[1] = lo[2] = 32767;
    hi[0] = hi[1] = hi[2] = -32768;
}

static void box_end(const s16 lo[3], const s16 hi[3], float c[3], float e[3]) {
    s32 k;
    for (k = 0; k < 3; k++) {
        c[k] = ((s32) lo[k] + hi[k]) * 0.5f;
        e[k] = ((s32) hi[k] - lo[k]) * 0.5f;
    }
}

/* Lists the level's batches. FALSE: not a level the kit draws. */
static __attribute__((cold, noinline)) s32 track_kit_make(void) {
    const LevelModel *model = gCurrentLevelModel;
    s32 segs = model->numberOfSegments, total = 0, anims = 0, s, i, k, m, n, pass;
    size_t size;
    u8 *at;
    if (sMemory != NULL) {
        plat_free(sMemory);
        sMemory = NULL;
    }
    sPulses[0] = sPulses[1] = 0;
    sNumMats = 0;
    sIdGen = port_nmat_keys_gen() - 1;
    if (segs > PORT_TRACK_KIT_SEGS) {
        return FALSE;
    }
    for (s = 0; s < segs; s++) {
        const LevelModelSegment *seg = &model->segments[s];
        total += seg->numberOfBatches;
        for (i = 0; i < seg->numberOfBatches; i++) {
            anims += batch_animated(&seg->batches[i]);
        }
    }
    size = KIT_RECS * sizeof(PortTrackRec) + segs * (2 * sizeof(PortTrackRun) + 3 * KIT_MASK * sizeof(u32)) +
           total * (sizeof(PortTrackBatch) + sizeof(u16)) + anims * sizeof(KitAnim) + 32;
    sMemory = plat_malloc(size);
    if (sMemory == NULL) {
        plat_log("track kit (DKR_TRACK_KIT): no memory for %d batches; the old way", (int) total);
        return FALSE;
    }
    bzero(sMemory, size);
    at = (u8 *) (((size_t) sMemory + 31) & ~(size_t) 31);
    sKit.batches = (PortTrackBatch *) at; // A cache line each
    at += total * sizeof(PortTrackBatch);
    sRecs = (PortTrackRec *) at;
    at += KIT_RECS * sizeof(PortTrackRec);
    sKit.runs = (PortTrackRun *) at;
    at += segs * 2 * sizeof(PortTrackRun);
    sMasks = (u32 *) at;
    at += segs * 3 * KIT_MASK * sizeof(u32);
    sAnims = (KitAnim *) at;
    at += anims * sizeof(KitAnim);
    sKit.place = (u16 *) at;
    sKit.segments = model->segments;
    sKit.level = gPortLevelLoads;
    sKit.walkGen = 0;
    sKit.maxAbs = 1.0f;
    n = anims = 0;
    for (s = 0; s < segs; s++) {
        const LevelModelSegment *seg = &model->segments[s];
        for (pass = 0; pass < 2; pass++) {
            PortTrackRun *run = &sKit.runs[s * 2 + pass];
            u32 *mask = &sMasks[(s * 3 + pass) * KIT_MASK];
            s16 lo[3], hi[3];
            box_begin(lo, hi);
            run->first = (u16) n;
            run->animFirst = (u16) anims;
            for (i = pass ? seg->numberofOpaqueBatches : 0; i < (pass ? seg->numberOfBatches : seg->numberofOpaqueBatches);
                 i++) {
                const TriangleBatchInfo *b = &seg->batches[i];
                s32 numVerts = (b + 1)->verticesOffset - b->verticesOffset;
                s32 numTris = (b + 1)->facesOffset - b->facesOffset;
                const Vertex *v = &seg->vertices[b->verticesOffset];
                PortTrackBatch *kb = &sKit.batches[n];
                TextureHeader *tex;
                s16 blo[3], bhi[3];
                u32 flags;
                if (batch_pass(seg, i, &flags, &tex) != pass || numVerts <= 0 || numTris <= 0) {
                    continue;
                }
                if (flags & RENDER_PULSING_LIGHTS) {
                    sPulses[pass]++;
                    continue;
                }
                if (numVerts > 64 || numTris > 256) {
                    return FALSE; // (Not seen in any level)
                }
                kb->info = (u32) numTris | ((u32) (numVerts - 1) << 10);
                kb->info |= (tex != NULL ? PORT_TKB_TEXTURED : 0) | ((flags & RENDER_WATER) ? PORT_TKB_WATER : 0);
                if (batch_animated(b)) {
                    kb->info |= PORT_TKB_ANIM;
                    sAnims[anims].batch = b;
                    sAnims[anims++].tex = tex;
                } else {
                    s32 texOffset = b->texOffset << 14;
                    for (m = 0; m < sNumMats; m++) {
                        if (sMats[m].tex == tex && sMats[m].flags == flags && sMats[m].texOffset == texOffset) {
                            break;
                        }
                    }
                    if (m == sNumMats) {
                        if (sNumMats == PORT_TRACK_KIT_MATS) {
                            plat_log("track kit (DKR_TRACK_KIT): over %d materials; the old way", (int) sNumMats);
                            return FALSE;
                        }
                        sMats[m].tex = tex;
                        sMats[m].flags = flags;
                        sMats[m].texOffset = texOffset;
                        sNumMats++;
                    }
                    kb->info |= (u32) m << 16;
                    mask[m >> 5] |= 1u << (m & 31);
                    if (pass && !(flags & RENDER_WATER)) {
                        mask[KIT_MASK + (m >> 5)] |= 1u << (m & 31);
                    }
                }
                box_begin(blo, bhi);
                for (m = 0; m < numVerts; m++) {
                    const s16 c[3] = { v[m].x, v[m].y, v[m].z };
                    for (k = 0; k < 3; k++) {
                        blo[k] = c[k] < blo[k] ? c[k] : blo[k];
                        bhi[k] = c[k] > bhi[k] ? c[k] : bhi[k];
                    }
                }
                for (k = 0; k < 3; k++) {
                    lo[k] = blo[k] < lo[k] ? blo[k] : lo[k];
                    hi[k] = bhi[k] > hi[k] ? bhi[k] : hi[k];
                    sKit.maxAbs = -(f32) blo[k] > sKit.maxAbs ? -(f32) blo[k] : sKit.maxAbs;
                    sKit.maxAbs = (f32) bhi[k] > sKit.maxAbs ? (f32) bhi[k] : sKit.maxAbs;
                }
                box_end(blo, bhi, kb->c, kb->e);
                sKit.place[n++] = (u16) i;
            }
            run->count = (u16) (n - run->first);
            run->anims = (u16) (anims - run->animFirst);
            box_end(lo, hi, run->c, run->e);
        }
    }
    plat_log("track kit (DKR_TRACK_KIT %d): %d segments, %d of %d batches, %d animated, %d materials, %d + %d pulsing, "
             "%u KB", (int) sOn, (int) segs, (int) n, (int) total, (int) anims, (int) sNumMats, (int) sPulses[0],
             (int) sPulses[1], (unsigned) (size / 1024));
    return TRUE;
}

/* The material's id, its commands put in first if the renderer has to be told of it. */
static s32 kit_mat_id(Gfx **dl, TextureHeader *tex, u32 flags, s32 texOffset) {
    int capture;
    s32 id = port_nmat_key(tex, (int) flags, texOffset, &capture);
    if (capture) {
        gForceFlags = TRUE;
        gCurrentTextureHeader = NULL;
        material_set(dl, tex, (s32) flags, texOffset);
        gDPNoOpTag((*dl)++, PORT_NMAT_TAG | id);
    }
    return id;
}

static inline u16 rec_mat(s32 id, const TextureHeader *tex, u32 flags) {
    return (u16) ((u32) id | (((flags >> 28) & 7) << 10) | (tex != NULL ? PORT_TKM_TEXTURED : 0));
}

static __attribute__((cold, noinline)) void track_kit_check(const PortTrackRec *rec) {
    s32 s, i, wrong = 0, broken = FALSE;
    const char *what = "";
    if (sCheck == 2 && sBreakEpoch != plat_checks_epoch()) {
        sBreakEpoch = plat_checks_epoch();
        broken = TRUE;
    }
    for (s = 0; s < rec->numSegs; s++) {
        s32 at = rec->segs[s] & 0x7F, n, end, anim;
        const LevelModelSegment *seg = &gCurrentLevelModel->segments[at];
        const PortTrackRun *run = &sKit.runs[at * 2 + rec->through];
        n = run->first;
        end = n + run->count;
        anim = run->animFirst;
        for (i = 0; i < seg->numberOfBatches; i++) {
            const TriangleBatchInfo *b = &seg->batches[i];
            TextureHeader *tex;
            u32 flags;
            if (batch_pass(seg, i, &flags, &tex) != rec->through || (flags & RENDER_PULSING_LIGHTS) ||
                (b + 1)->facesOffset <= b->facesOffset || (b + 1)->verticesOffset <= b->verticesOffset) {
                continue;
            }
            if (n == end || sKit.place[n] != i) {
                wrong = 1, what = "batch";
                break;
            }
            if (PORT_TKB_TRIS(sKit.batches[n].info) != (u32) ((b + 1)->facesOffset - b->facesOffset) ||
                PORT_TKB_VERTS(sKit.batches[n].info) != (u32) ((b + 1)->verticesOffset - b->verticesOffset)) {
                wrong = 1, what = "size";
            }
            if (sKit.batches[n].info & PORT_TKB_ANIM) {
                if (sAnims[anim].batch != b || sAnims[anim].tex != tex) {
                    wrong = 1, what = "animated texture";
                }
                anim++;
            } else {
                s32 m = PORT_TKB_MAT(sKit.batches[n].info);
                if (broken) {
                    m = (m + 1) % sNumMats; // Rule K6
                    broken = FALSE;
                }
                if (sMats[m].tex != tex || sMats[m].flags != flags || sMats[m].texOffset != b->texOffset << 14 ||
                    batch_animated(b)) {
                    wrong = 1, what = "material";
                }
            }
            n++;
        }
        if (n != end) {
            wrong = 1, what = "count";
        }
    }
    plat_check_report("track kit list", wrong); /* the race's checks_run / checks_wrong (CSV "chk" cells) */
    if (wrong && sShown < 5) {
        sShown++;
        plat_log("track kit check: a %s differs from render_level_segment's%s", what,
                 sCheck == 2 ? " (broken on purpose, DKR_TRACK_KIT_CHECK=2)" : "");
    }
}

/* What the kit is for this level: read, and made, at the level's first frame. */
static __attribute__((cold, noinline)) void track_kit_level(void) {
    s32 i;
    for (i = 0; i < KIT_RECS; i++) {
        if (!rec_free(i)) {
            return; // The last level's records are still read: made next frame
        }
    }
    sLevel = gPortLevelLoads;
    sCheck = PLAT_DEBUG_TOOLS ? plat_switch("DKR_TRACK_KIT_CHECK", 0) : 0;
    sOn = plat_switch("DKR_TRACK_KIT", 0) & 3;
    if (sCheck != 0 && sOn == 0) {
        sOn = 3;
    }
    if (sOn != 0 && !(port_native_draw() && port_track_nmat() == 1)) {
        sOn = 0;
    }
    if (sOn != 0 && !track_kit_make()) {
        sOn = 0;
    }
}

int port_track_kit_draw(Gfx **dl, const unsigned char *segs, int numSegs, int through) {
    PortTrackRec *rec;
    u32 want[KIT_MASK];
    s32 i, k, anims = 0;
    sPulse = FALSE;
    if (sLevel != gPortLevelLoads) {
        track_kit_level();
        if (sLevel != gPortLevelLoads) {
            return 0;
        }
    }
    if (!(sOn & (through ? 2 : 1)) || sKit.segments != gCurrentLevelModel->segments || !port_native_track() ||
        (through && sPulses[1] != 0) || port_portrait_active() ||
        port_skip_game_kind(through ? PORT_DRAW_SEE_THROUGH : PORT_DRAW_TRACK) || !rec_free(sRecNext)) {
        return 0;
    }
    for (i = 0; i < numSegs; i++) {
        anims += sKit.runs[segs[i] * 2 + through].anims;
    }
    if (anims > PORT_TRACK_KIT_ANIMS) {
        return 0;
    }
    // From here on the pass is the kit's
    port_draw_tag((*dl)++, through ? PORT_DRAW_SEE_THROUGH : PORT_DRAW_TRACK);
    rec = &sRecs[sRecNext];
    rec->kit = &sKit;
    rec->through = (u8) through;
    rec->numSegs = 0;
    for (k = 0; k < KIT_MASK; k++) {
        want[k] = 0;
    }
    for (i = 0; i < numSegs; i++) {
        s32 seg = segs[through ? numSegs - 1 - i : i];
        // (Asked of every segment: it also lists the blocks waves_render draws)
        s32 waves = through && gWaveBlockCount && waves_block_hq(&gCurrentLevelModel->segments[seg]);
        const u32 *mask = &sMasks[(seg * 3 + through + (waves != 0)) * KIT_MASK];
        if (sKit.runs[seg * 2 + through].count != 0) {
            rec->segs[rec->numSegs++] = (u8) (seg | (waves ? 0x80 : 0));
            for (k = 0; k < KIT_MASK; k++) {
                want[k] |= mask[k];
            }
        }
    }
    if (sIdGen != port_nmat_keys_gen() || sIdBlocked != (u32) gBlockedRenderFlags ||
        sIdLight != gUseDirectionalLighting || sIdAa != (u32) gAntiAliasing) {
        sIdBlocked = (u32) gBlockedRenderFlags;
        sIdLight = gUseDirectionalLighting;
        sIdAa = (u32) gAntiAliasing;
        for (k = 0; k < sNumMats; k++) {
            sMats[k].id = -1;
        }
    }
    {
        // A key that finds the table full empties it: the ids taken before it are then other materials' (tried again)
        s32 tries;
        for (tries = 0; tries < 2; tries++) {
            sIdGen = port_nmat_keys_gen();
            for (k = 0; k < KIT_MASK; k++) {
                u32 bits = want[k];
                while (bits != 0) {
                    s32 m = k * 32 + __builtin_ctz(bits);
                    KitMat *mat = &sMats[m];
                    bits &= bits - 1;
                    if (mat->id < 0 || gPortNMatBad[mat->id]) {
                        mat->id = (s16) kit_mat_id(dl, mat->tex, aa_flags(mat->flags), mat->texOffset);
                    }
                    rec->ids[m] = rec_mat(mat->id, mat->tex, mat->flags);
                }
            }
            anims = 0;
            for (i = 0; i < rec->numSegs; i++) {
                const PortTrackRun *run = &sKit.runs[(rec->segs[i] & 0x7F) * 2 + through];
                for (k = 0; k < run->anims; k++) {
                    const KitAnim *a = &sAnims[run->animFirst + k];
                    u32 flags = a->batch->flags | RENDER_FOG_ACTIVE | RENDER_Z_COMPARE;
                    s32 id;
                    if ((rec->segs[i] & 0x80) && (flags & RENDER_WATER)) {
                        rec->anims[anims++] = 0; // Left out
                        continue;
                    }
                    id = kit_mat_id(dl, a->tex, aa_flags(flags), a->batch->texOffset << 14);
                    rec->anims[anims++] = rec_mat(id, a->tex, flags);
                }
            }
            if (sIdGen == port_nmat_keys_gen()) {
                break;
            }
            for (k = 0; k < sNumMats; k++) {
                sMats[k].id = -1;
            }
        }
    }
    rec->env[0][0] = rec->env[0][1] = rec->env[0][2] = 255;
    rec->env[0][3] = 0;
    for (k = 1; k < 8; k++) {
        const LevelHeader_70 *h = gCurrentLevelHeader2->unk74[k - 1];
        if ((s32) (size_t) h != -1 && h != NULL) {
            rec->env[k][0] = h->rgba.r;
            rec->env[k][1] = h->rgba.g;
            rec->env[k][2] = h->rgba.b;
            rec->env[k][3] = h->rgba.a;
        }
    }
    if (rec->numSegs != 0) {
        gForceFlags = TRUE; // The renderer's settings are the last captured material's
        gCurrentTextureHeader = NULL;
        if (sCheck) {
            track_kit_check(rec);
        }
        // (This frame's list is the next one handed over: done when the renderer has counted that many)
        sRecFrame[sRecNext] = gPlatCounters[PLAT_COUNTER_GFX_QUEUED] + 1;
        sRecNext = (sRecNext + 1) % KIT_RECS;
        gDPNoOpTag((*dl)++, PORT_TRACK_KIT_TAG);
        gDPNoOpTag((*dl)++, (u32) (uintptr_t) rec);
    }
    if (!through && sPulses[0] != 0) {
        sPulse = TRUE;
        return 2;
    }
    return 1;
}
