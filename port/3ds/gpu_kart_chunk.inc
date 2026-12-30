/*
 * P84 s7 #2, kart chunks (DKR_KART_CHUNK, default 0): a kit kart's command words kept and copied.
 *
 * Racers are about two thirds of a race frame's draws and three quarters of its command words on an Old 3DS (backend
 * replay, bench tracks: 85.6 draws and 22,277 words a frame, 260 words a draw), and each of those draws costs core 1
 * the drain decision, the raw block lookup, the uniform change scan, the index copy and the hang report entry. A kit
 * kart (gfx_kart_kit.inc) comes as one call (gfxb_draw_kart) whose draws are the same from frame to frame but for the
 * kart's matrices, light and pose (the kit's slot meshes). So the words the draws wrote are kept, and the next time the
 * same draws come they are copied and only the words that hold the matrix rows, the camera offset, the light, the
 * second matrix and each draw's index list address are written again (patched).
 *
 * Words only repeat when the state they were made from repeats, so each kart's draws are split into segments, a run
 * of draws with one vertex program (one a kart with DKR_KART_ONE_PROG), and every segment starts from a known state,
 * in both ways (kept or drawn):
 *  - live, never kept: the segment's program bound (model_program_for), the mesh arena's vertex buffer set, citro3d's
 *    pending settings written (raw_sync_now), then the GPU's settings and uniforms forgotten, the draw marked as after
 *    a program switch (sProgFirst: its settings and uniforms written whole, twice);
 *  - then the segment's draws, kept (a miss) or copied (a hit). The draws read the mesh's own index list in linear
 *    memory (sKcResident) instead of a copy in the frame's index buffer.
 * After a copied segment, what the drawn one would have left is put back: the uniforms (citro3d's copy too, which a
 * program switch writes out), the second matrix rows, citro3d's draw flag; after the last one the raw block the GPU
 * has, its groups, the fog table, the drain key. The second matrix memo is forgotten at the start of each kart.
 *
 * A chunk is found by a 64-bit hash of everything else the words come from: each draw's state (byte 37 masked, as the
 * raw key), its params but the matrix and light, its index range, its textures (the citro3d texture, its six words and
 * scales, as raw_tex_same), the fog table the GPU has, and the switches the words depend on. It holds while the raw
 * block cache does (sKcEpoch: raw_flush and raw_groups_flush end every chunk). A chunk is kept only when its draws made
 * no new raw block with groups on (a made block is written whole where a known one would be written by groups), left
 * no citro3d setting pending, and all its draws share one matrix and lit draws one non-zero light. Karts the backend
 * can't keep (3D, but for a stereo frame made once with DKR_KC_ONCE and DKR_RAW_ONCE, G5g; interpolated frames without
 * DKR_INTERP60_ROWS, the
 * GPU draw timing frame, flush or split modes, DKR_REWRITE=3, raw words off, no room) are drawn one by one, as before. Chunks live in a ring of words: a new one writes over the oldest.
 *
 * Backend replay (bench tracks, Old 3DS, with DKR_KART_ONE_PROG): 76% of karts copied, every copied kart's words and
 * registers the same as drawn (=1 against =2), groups on or off; vs one by one only buffer addresses differ.
 *
 * DKR_KART_CHUNK=1 keeps and copies. =2 draws every kart the chunk way (segments, resident indices) but never copies,
 * for the replay: =1 and =2 must give the same words (backend_replay.py kart). DKR_KART_CHUNK_CHECK=1 (not in release
 * builds; turns chunks on): every hit draws the kart live instead, and its words, notes, end uniforms and end state are
 * compared with the kept chunk patched with this frame's values ("kart chunks" in the checks). =2 breaks it on purpose
 * (rule K6): the camera offset is not patched, so a kart that moved must report wrong.
 */
#define KC_SLOTS 64
#define KC_POOL_WORDS (64 * 1024)      // 256 KB: ~12 KB a kart with one program a kart
#define KC_SCRATCH_WORDS (16 * 1024)   // DKR_KART_CHUNK_CHECK: a kart drawn live, kept here to compare
#define KC_MAX_SEGS 12
#define KC_MAX_NOTES 160
#define KC_UNIF_WORDS (UNIF_DLT * 4)
#define KC_ROOM_SPARE 2048 // Command words left free after a copied kart (the live parts and the frame's end)

enum { KCS_DRAW_USED = 1, KCS_MTX2 = 2 };

typedef struct KcSeg {
    u32 at;      // Its words in the pool
    u32 unifAt;  // Its end uniforms in the pool (UNIF_DLT rows of sUnifVal)
    u32 words;   // How many
    u16 draws;   // GPU draws (sFrameDraws)
    u16 firstNote, numNotes;
    u8 prog;     // The program it was drawn with
    u8 flags;    // KCS_*: citro3d's draw flag at its end; it wrote the second matrix
} KcSeg;

typedef struct KcChunk {
    u32 hash[2], epoch, frame;
    u32 start, end; // Its pool words (segments' words and end uniforms)
    u32 tris, words; // Triangles; command words copied
    u16 numSegs, numNotes;
    KcSeg seg[KC_MAX_SEGS];
    u16 noteAt[KC_MAX_NOTES]; // In its segment's words
    u8 noteSrc[KC_MAX_NOTES]; // KC_SRC_*
    u8 noteDraw[KC_MAX_NOTES]; // KC_SRC_IBO: which of the kart's draws
    // What the drawn kart leaves, put back after a copy
    const RawBlock *rawLast;
    u16 rawGLast[RAW_GROUP_KINDS];
    short lutMul, lutOffset;
    unsigned int lastKey;
    u8 unifKnown, unifModel, progFirst, rawSynced, gpuKnown, mtx2Valid;
    u8 prim; // DKR_KC_PRIM: the combiner stages left with a kart's colour
    unsigned unifChanged;
} KcChunk;

/* This frame's values of the patched words, as the uniform words hold them (C3D_FVec order). */
typedef struct KcCur {
    C3D_FVec row[KC_SRC_MTX2]; // KC_SRC_MTX..KC_SRC_LIGHT
    C3D_FVec m2[4];
} KcCur;

static int sKcMode;  // DKR_KART_CHUNK
static int sKcCheck; // DKR_KART_CHUNK_CHECK (1 check, 2 broken on purpose)
static u32 sKcPrim;  // DKR_KC_PRIM (gpu_raw.inc "the kart's colour"): RAW_PRIM_ON, or 0
static int sKcPrimBreak; // DKR_KC_PRIM=2 (not in release builds): the colour never patched, rule K6
static KcChunk *sKcTab;
static u32 *sKcPool, *sKcScratch;
static u32 sKcPoolUsed;  // Where the next one is written (the pool is a ring: the oldest words are written over)
static int sKcNoRoom;
/* Being kept: where the notes go (kc_note_words) */
static KcChunk *sKcRec;
static const u32 *sKcSegBase;
static int sKcDraw; // The kart's draw being drawn (KC_SRC_IBO notes)
static int sKcNoteOver;
enum { KCW_MODE, KCW_ROOM, KCW_SHARED, KCW_PROG, KCW_MADE, KCW_PENDING, KCW_FULL, KCW_SEGS, KCW_COUNT };
static const char *const sKcWhy[KCW_COUNT] = { "frame", "room", "matrix or light", "program", "new raw block",
                                                "citro3d pending", "notes or pool", "segments" };
static struct {
    unsigned int karts, hits, kept, live, declined, unkept, flushes, checked, wrong, words, segs, notes;
    unsigned int why[KCW_COUNT];
    // The check (build 11): karts kept and tested at once (kc_kept_check), those wrong, and karts seen with the check
    // on that neither test reached; karts in 3D frames; a kart drawn while the pool or table could not be had
    unsigned int keptChecked, keptWrong, unchecked, stereo, noMem;
} sKcStats;
#ifndef PORT_RELEASE
/* The check's own words: not from the heap, whose largest free block on an Old 3DS is a few tens of KB late in a
 * session (run 110), where a failed malloc left the check silently off. */
static u32 sKcScratchWords[KC_SCRATCH_WORDS];
#endif
static u32 sKcLogFrame;

/* The table and the pool; 0 (and chunks left off) when the heap has no room. */
static int PLAT_COLD kc_alloc(void) {
    int i;
    sKcTab = malloc(KC_SLOTS * sizeof(KcChunk));
    sKcPool = malloc(KC_POOL_WORDS * 4);
#ifndef PORT_RELEASE
    sKcScratch = sKcScratchWords;
#else
    sKcScratch = NULL;
#endif
    if (sKcTab == NULL || sKcPool == NULL) {
        free(sKcTab);
        free(sKcPool);
        sKcTab = NULL;
        sKcPool = NULL;
        sKcNoRoom = 1;
        plat_log("kart chunks: no memory, left off");
        return 0;
    }
    for (i = 0; i < KC_SLOTS; i++) {
        sKcTab[i].epoch = ~0u; // (no epoch is ever ~0: read_switches and raw flushes count it from 0 up)
    }
    return 1;
}

static void PLAT_COLD kc_read_switches(void) {
    int i;
    sKcMode = plat_switch("DKR_KART_CHUNK", plat_old_3ds() ? 1 : 0); // Old 3DS default (Bench 30 run 97)
    sKcCheck = PLAT_DEBUG_TOOLS ? plat_switch("DKR_KART_CHUNK_CHECK", 0) : 0;
    if (sKcCheck && sKcMode == 0) {
        sKcMode = 1;
    }
    // Old 3DS default since build 13 (Bench 35 run 116, #732, Windmill Plains; owner OK 2026-12-14): karts copied
    // 82-85% -> 95-97% in 3D and 88% -> 95-96% in 2D, check 7,104 compared 0 wrong, K6 reported. Never raced on a New
    // 3DS, whose karts are not chunks by default.
    i = plat_switch("DKR_KC_PRIM", plat_old_3ds());
    sKcPrim = i ? RAW_PRIM_ON : 0;
    sKcPrimBreak = PLAT_DEBUG_TOOLS && i == 2;
    sKcEpoch++;
    if (sKcMode != 0 && sKcTab == NULL && !sKcNoRoom) {
        // Build 11: taken when the switches are first read (the renderer's start) rather than at the first kart drawn,
        // by when an Old 3DS's heap may have no 256 KB block left (run 110's census: largest free block 20 KB), which
        // left the chunks off for the whole session with one log line to say so.
        kc_alloc();
    }
    if (sKcMode != 0) {
        plat_log("kart chunks: DKR_KART_CHUNK %d%s%s%s", sKcMode, sKcNoRoom ? ", NO MEMORY: off" : "",
                 sKcPrimBreak ? ", colour patch broken on purpose" : sKcPrim ? ", colour patched (DKR_KC_PRIM)" : "",
                 sKcCheck == 2 ? ", check broken on purpose" : sKcCheck ? ", check" : "");
    }
}

/* Where a patched uniform's words are (raw_emit_uniforms, mtx2_uniforms_write), while a kart is kept. */
static void kc_note_words(int src, const u32 *p) {
    KcChunk *c = sKcRec;
    if (c == NULL) {
        return;
    }
    if (src == KC_SRC_LIGHT) {
        const float *l = sUnifVal[UNIF_LIGHT];
        if (l[0] == 0.0f && l[1] == 0.0f && l[2] == 0.0f && l[3] == 0.0f) {
            return; // An unlit draw's: the same zeros every frame
        }
    }
    if (c->numNotes >= KC_MAX_NOTES || p - sKcSegBase > 0xFFFF) {
        sKcNoteOver = 1;
        return;
    }
    c->noteAt[c->numNotes] = (u16) (p - sKcSegBase);
    c->noteSrc[c->numNotes] = (u8) src;
    c->noteDraw[c->numNotes] = (u8) sKcDraw;
    c->numNotes++;
}

static inline void kc_mix(u32 *h, u32 w) {
    h[0] = (h[0] ^ w) * 0x9E3779B1u;
    h[1] = (h[1] + w) * 0x85EBCA77u;
    h[1] ^= h[1] >> 13;
}

static inline void kc_mix_n(u32 *h, const void *p, int n) {
    const u32 *w = p;
    int i;
    for (i = 0; i < n; i++) {
        kc_mix(h, w[i]);
    }
}

/* The program model_program_for gives a draw (without its side effects). */
static inline int kc_prog(const GfxModelParams *params) {
    if (params->pad[1] == GFX_MODEL_PROG_ANY || sInterpBound) {
        return PROG_T;
    }
    if (params->pad[1] == GFX_MODEL_PROG_WAVES) {
        return PROG_W;
    }
    if (params->pad[1] == GFX_MODEL_PROG_MTX2) {
        return PROG_2;
    }
    return sSlimOn && !params->pad[0] ? PROG_K : PROG_T;
}

static inline int kc_zero4(const float *v) {
    return v[0] == 0.0f && v[1] == 0.0f && v[2] == 0.0f && v[3] == 0.0f;
}

/* The kart's hash; 0 if its draws can't be kept (more than one matrix or light, a wave draw). */
static int kc_hash(const GfxKartHead *head, u32 h[2]) {
    const GfxKartDraw *d = (const GfxKartDraw *) (head + 1);
    const float *light = NULL;
    union {
        float f;
        u32 u;
    } s;
    u32 prim = 0;
    int i, u;
    h[0] = 0x811C9DC5u;
    h[1] = 0x01000193u;
    kc_mix(h, (u32) head->numDraws | (u32) head->hasMtx2 << 8 | (u32) sDepthOnly << 9 | (u32) sKindCur << 10 |
                  (u32) sRewrite << 18 | (u32) sUnifTwice << 21 | (u32) sRawGroups << 22 | (u32) sProgSwitchMode << 23 |
                  (u32) sSlimOn << 26 | (u32) sMtx2MemoOn << 27 | (u32) (sSkipInvisible > 0) << 28);
    kc_mix(h, (u32) sSkipKinds);
    kc_mix(h, (u32) (u16) sRawLutMul | (u32) (u16) sRawLutOffset << 16); // The fog table the GPU has
    kc_mix(h, (u32) sMeshArena);
    s.f = sScale3D;
    kc_mix(h, s.u);
    for (i = 0; i < head->numDraws; i++) {
        const GfxKartDraw *k = &d[i];
        u32 key[RAW_KEY_WORDS], bucket, rgb;
        if (i > 0 && !same_words(k->params.mtx, d[0].params.mtx, 16)) {
            return 0;
        }
        if (k->params.pad[1] == GFX_MODEL_PROG_WAVES) {
            return 0;
        }
        if (k->params.pad[0]) {
            if (kc_zero4(k->params.light) || (light != NULL && !same_words(light, k->params.light, 4))) {
                return 0; // A zero light would look unlit to the uniform scan; two lights, two patches
            }
            light = k->params.light;
        }
        raw_key(&k->state, key, &bucket);
        if (sKcPrim) {
            // DKR_KC_PRIM: the colour is patched, so the kart is the same kart in any shade. What stays in the hash
            // is whether a draw's colour is the one before's (a colour that changes within a block is written).
            if ((key[5] >> 8) == RAW_PRIM_RGB || (key[6] >> 8) == RAW_PRIM_RGB) {
                return 0; // Its environment or fog colour is the fixed value: no telling them from the primitive's
            }
            rgb = key[4] >> 8;
            kc_mix(h, i > 0 && rgb == prim);
            prim = rgb;
            key[4] = (key[4] & 0xFFu) | (RAW_PRIM_RGB << 8);
        }
        kc_mix_n(h, key, RAW_KEY_WORDS);
        kc_mix_n(h, k->params.texScale, (int) (offsetof(GfxModelParams, light) - offsetof(GfxModelParams, texScale)) / 4);
        kc_mix(h, (u32) k->part.firstIndex); // (the mesh itself only gives the index list's address: patched)
        kc_mix(h, (u32) k->part.numTriangles);
        for (u = 0; u < 2; u++) {
            float su, sv;
            const C3D_Tex *t = raw_bound(k->state.textures[u], &su, &sv);
            kc_mix(h, (u32) t);
            kc_mix_n(h, t, 6);
            s.f = su;
            kc_mix(h, s.u);
            s.f = sv;
            kc_mix(h, s.u);
        }
    }
    return 1;
}

/* The mesh's indices in linear memory, for draws that read them where they are (0 if there's no room). */
static int kc_resident(const GfxKartHead *head) {
    const GfxKartDraw *d = (const GfxKartDraw *) (head + 1);
    int i;
    for (i = 0; i < head->numDraws; i++) {
        C3DMesh *m = d[i].part.mesh;
        if (m->gpuIndices == NULL) {
            m->gpuIndices = linearAlloc(m->numIndices * sizeof(u16));
            if (m->gpuIndices == NULL) {
                return 0;
            }
            memcpy(m->gpuIndices, m->indices, m->numIndices * sizeof(u16));
            gpu_flush(m->gpuIndices, m->numIndices * sizeof(u16));
        }
    }
    return 1;
}

/* A segment's start, done live in both ways: its program, the arena's vertex buffer, citro3d's pending settings, and
 * then nothing known. */
static void kc_seg_start(const GfxModelParams *params) {
    model_program_for(params);
    if (sBufMesh != sMeshArena) {
        C3D_BufInfo *buf = C3D_GetBufInfo();
        if (sVfmtAttrSet != VFMT_MODEL) {
            C3D_SetAttrInfo(&sVfmtAttr[VFMT_MODEL]);
            sVfmtAttrSet = VFMT_MODEL;
        }
        BufInfo_Init(buf);
        BufInfo_Add(buf, sMeshArena, sizeof(GfxModelVertex), 3, 0x210);
        sBufMesh = sMeshArena;
        sVfmtBound = -1;
    }
    raw_sync_now();
    forget_gpu_state();
    sProgFirst = 1;
    sUnifKnown = 0;
}

/* The kart drawn the chunk way, segment by segment; into c (words in pool, room words) when c isn't NULL. Returns
 * whether c can be kept (KCW_COUNT) or why not. */
static int kc_live(const GfxKartHead *head, KcChunk *c, u32 *pool, u32 room) {
    const GfxKartDraw *d = (const GfxKartDraw *) (head + 1);
    // A raw block made while a kart is kept: written whole, where with groups on a known one may be written by groups
    unsigned int made = (sRawGroups ? sRawStats.made : 0) + sRawStats.uncached + sRawStats.stale + sRawStats.flushes;
    unsigned int epoch = sKcEpoch;
    int i = 0, why = KCW_COUNT, leftOut = sDrawsLeftOut, tris0 = sFrameTriangles;
    u32 used = 0;
    if (c != NULL) {
        memset(c, 0, offsetof(KcChunk, noteAt));
    }
    if (head->hasMtx2) {
        gfxb_model_mtx2(head->mtx2);
    }
    sMtx2MemoValid = 0;
    while (i < head->numDraws) {
        int prog = kc_prog(&d[i].params), j = i, draws0, wrote = sMtx2MemoWrites;
        u32 *from;
        const u32 *buf;
        KcSeg *g = NULL;
        kc_seg_start(&d[i].params);
        buf = gpuCmdBuf;
        from = gpuCmdBuf + gpuCmdBufOffset;
        draws0 = sFrameDraws;
        if (c != NULL && why == KCW_COUNT) {
            if (c->numSegs == KC_MAX_SEGS) {
                why = KCW_SEGS;
            } else {
                g = &c->seg[c->numSegs++];
                g->prog = (u8) sProgCur;
                g->firstNote = c->numNotes;
                sKcRec = c;
                sKcSegBase = from;
                if (sProgCur != prog) {
                    why = KCW_PROG;
                }
            }
        }
        sKcCap = sKcRec != NULL;
        sKcResident = 1;
        sRawPrimSt |= sKcPrim;
        for (; j < head->numDraws && kc_prog(&d[j].params) == prog; j++) {
            sKcDraw = j;
            gfxb_draw_meshes(&d[j].state, &d[j].params, &d[j].part, 1);
        }
        sRawPrimSt &= ~RAW_PRIM_ON;
        sKcCap = 0;
        sKcResident = 0;
        sKcRec = NULL;
        if (g != NULL && why == KCW_COUNT) {
            u32 n = (u32) (gpuCmdBuf + gpuCmdBufOffset - from);
            if (gpuCmdBuf != buf || used + n + KC_UNIF_WORDS > room || sKcNoteOver) {
                why = KCW_FULL;
            } else if ((__C3D_Context.flags & ~(u32) (C3D_FLAG_ACTIVE | C3D_FLAG_DRAW_USED)) != 0) {
                why = KCW_PENDING;
            } else {
                g->at = used;
                g->words = n;
                memcpy(pool + used, from, n * 4);
                used += n;
                g->unifAt = used;
                memcpy(pool + used, sUnifVal, KC_UNIF_WORDS * 4);
                used += KC_UNIF_WORDS;
                g->draws = (u16) (sFrameDraws - draws0);
                g->numNotes = (u16) (c->numNotes - g->firstNote);
                g->flags = (u8) (((__C3D_Context.flags & C3D_FLAG_DRAW_USED) ? KCS_DRAW_USED : 0) |
                                 (sMtx2MemoWrites != (unsigned int) wrote ? KCS_MTX2 : 0));
            }
        }
        i = j;
    }
    sKcNoteOver = 0;
    if (c == NULL || why != KCW_COUNT) {
        return why;
    }
    if ((sRawGroups ? sRawStats.made : 0) + sRawStats.uncached + sRawStats.stale + sRawStats.flushes != made ||
        sKcEpoch != epoch ||
        sDrawsLeftOut != leftOut) {
        return KCW_MADE;
    }
    c->tris = (u32) (sFrameTriangles - tris0);
    for (i = 0; i < c->numSegs; i++) {
        c->words += c->seg[i].words;
    }
    c->rawLast = sRawLast;
    memcpy(c->rawGLast, sRawGLast, sizeof(c->rawGLast));
    c->lutMul = sRawLutMul;
    c->lutOffset = sRawLutOffset;
    c->lastKey = sLastKey;
    c->unifKnown = (u8) sUnifKnown;
    c->unifModel = (u8) sUnifModel;
    c->unifChanged = sUnifChanged;
    c->progFirst = (u8) sProgFirst;
    c->rawSynced = (u8) sRawSynced;
    c->gpuKnown = (u8) sGpu.known;
    c->mtx2Valid = (u8) sMtx2MemoValid;
    c->prim = (u8) sRawPrimSt;
    c->epoch = epoch;
    return KCW_COUNT;
}

/* This frame's values for the patched words (the uniforms' state is left as it was, but sLastCam, which the end state
 * has anyway). */
static void kc_values(const GfxKartHead *head, KcCur *cur) {
    const GfxKartDraw *d = (const GfxKartDraw *) (head + 1);
    float val[KC_UNIF_WORDS];
    C3D_FVec fv[UNIF_DLT];
    int known = sUnifKnown, model = sUnifModel, u, i;
    unsigned changed = sUnifChanged;
    memcpy(val, sUnifVal, sizeof(val));
    for (u = 0; u < UNIF_DLT; u++) {
        fv[u] = C3D_FVUnif[GPU_VERTEX_SHADER][sUnifLoc[u]];
    }
    sUnifKnown = 0;
    set_model_uniforms(&d[0].params, 1.0f, 1.0f, 1.0f, 1.0f);
    for (u = 0; u <= UNIF_CAMOFF; u++) {
        cur->row[u].x = sUnifVal[u][0];
        cur->row[u].y = sUnifVal[u][1];
        cur->row[u].z = sUnifVal[u][2];
        cur->row[u].w = sUnifVal[u][3];
    }
    memset(&cur->row[KC_SRC_LIGHT], 0, sizeof(cur->row[KC_SRC_LIGHT]));
    for (i = 0; i < head->numDraws; i++) {
        if (d[i].params.pad[0]) {
            cur->row[KC_SRC_LIGHT].x = d[i].params.light[0];
            cur->row[KC_SRC_LIGHT].y = d[i].params.light[1];
            cur->row[KC_SRC_LIGHT].z = d[i].params.light[2];
            cur->row[KC_SRC_LIGHT].w = d[i].params.light[3];
            break;
        }
    }
    memcpy(sUnifVal, val, sizeof(val));
    for (u = 0; u < UNIF_DLT; u++) {
        C3D_FVUnif[GPU_VERTEX_SHADER][sUnifLoc[u]] = fv[u];
    }
    sUnifKnown = known;
    sUnifModel = model;
    sUnifChanged = changed;
    if (head->hasMtx2) {
        memcpy(sMtx2, head->mtx2, sizeof(sMtx2));
        mtx2_rows(cur->m2);
    }
}

/* A kept segment's words patched with this frame's values (K6, DKR_KART_CHUNK_CHECK=2: the camera offset left). */
static void kc_patch(const KcChunk *c, const KcSeg *g, u32 *w, const KcCur *cur, const GfxKartDraw *d) {
    int n;
    for (n = g->firstNote; n < g->firstNote + g->numNotes; n++) {
        u32 *p = w + c->noteAt[n];
        int src = c->noteSrc[n];
        if (src == KC_SRC_IBO) {
            // As raw_draw_elements: the index list's offset from citro3d's vertex buffer base, 16-bit indices
            const GfxKartDraw *k = &d[c->noteDraw[n]];
            const C3DMesh *m = k->part.mesh;
            p[4] = (osConvertVirtToPhys(m->gpuIndices + k->part.firstIndex) - 0x18000000u) | (1u << 31);
        } else if (src == KC_SRC_PRIM) {
            // DKR_KC_PRIM: a combiner stage's constant, the draw's primitive colour (its alpha is the kept one)
            const u8 *rgb = d[c->noteDraw[n]].state.prim;
#ifndef PORT_RELEASE
            if (sKcPrimBreak) {
                continue; // DKR_KC_PRIM=2, broken on purpose (K6): the kept kart's colour stays
            }
#endif
            p[0] = (p[0] & 0xFF000000u) | (u32) rgb[0] | (u32) rgb[1] << 8 | (u32) rgb[2] << 16;
        } else if (src == KC_SRC_MTX2) {
            const u32 *v = (const u32 *) cur->m2;
            p[2] = v[0];
            memcpy(p + 4, v + 1, 15 * 4);
        } else {
            const u32 *v = (const u32 *) cur->row[src].c;
#ifndef PORT_RELEASE
            if (sKcCheck == 2 && src == KC_SRC_CAMOFF) {
                continue; // Broken on purpose (K6)
            }
#endif
            p[2] = v[0];
            p[4] = v[1];
            p[5] = v[2];
            p[6] = v[3];
        }
    }
}

/* DKR_INTERP60_ROWS (gpu_interp.inc): a copied segment's matrix rows, noted as drawn ones are when written. */
static void PLAT_COLD __attribute__((noinline)) interp_note_kart(const KcChunk *c, const KcSeg *g, u32 *w,
                                                                 const KcCur *cur) {
    float mid[4][4], mid2[4][4];
    int n, k, have2 = 0;
    interp_draw_now(0); // (the kart's draws are 3D ones: the delta in force)
    interp_mid_rows(cur->row, mid);
    for (n = g->firstNote; n < g->firstNote + g->numNotes; n++) {
        int src = c->noteSrc[n];
        if (src < 4) {
            interp_note(w + c->noteAt[n], 0, mid[src]);
        } else if (src == KC_SRC_MTX2) {
            if (!have2) {
                interp_mid_rows(cur->m2, mid2);
                have2 = 1;
            }
            for (k = 0; k < 4; k++) {
                interp_note(w + c->noteAt[n], k, mid2[k]);
            }
        }
    }
    interp_rows_put(have2);
}

/* A kept segment's end uniforms with this frame's values. */
static void kc_seg_unif(const KcSeg *g, const u32 *pool, const KcCur *cur, float out[UNIF_DLT][4]) {
    int u;
    memcpy(out, pool + g->unifAt, KC_UNIF_WORDS * 4);
    for (u = 0; u <= UNIF_CAMOFF; u++) {
        out[u][0] = cur->row[u].x, out[u][1] = cur->row[u].y, out[u][2] = cur->row[u].z, out[u][3] = cur->row[u].w;
    }
    if (!kc_zero4(out[UNIF_LIGHT])) {
        const C3D_FVec *l = &cur->row[KC_SRC_LIGHT];
        out[UNIF_LIGHT][0] = l->x, out[UNIF_LIGHT][1] = l->y, out[UNIF_LIGHT][2] = l->z, out[UNIF_LIGHT][3] = l->w;
    }
}

/* The kept kart copied. Returns 0 if a segment's program came out otherwise (a shader test turned it off since): that
 * segment and the rest are drawn live then, and the chunk is made again. */
static int kc_play(const GfxKartHead *head, KcChunk *c, const KcCur *cur) {
    const GfxKartDraw *d = (const GfxKartDraw *) (head + 1);
    HangDraw *hangDraw = hang_draw_start(&d[0].state, (int) c->tris);
    int s, i = 0, u;
    sMtx2MemoValid = 0;
    for (s = 0; s < c->numSegs; s++) {
        const KcSeg *g = &c->seg[s];
        float unif[UNIF_DLT][4];
        u32 *w;
        kc_seg_start(&d[i].params); // (i: the segment's first draw)
        if (__builtin_expect(sProgCur != g->prog, 0)) {
            int j;
            sKcResident = 1;
            sRawPrimSt |= sKcPrim;
            for (j = i; j < head->numDraws; j++) {
                if (j > i && kc_prog(&d[j].params) != kc_prog(&d[j - 1].params)) {
                    kc_seg_start(&d[j].params);
                }
                gfxb_draw_meshes(&d[j].state, &d[j].params, &d[j].part, 1);
            }
            sRawPrimSt &= ~RAW_PRIM_ON;
            sKcResident = 0;
            c->epoch = ~0u;
            if (hangDraw != NULL) {
                hangDraw->cmdEnd = cmd_position();
            }
            return 0;
        }
        w = gpuCmdBuf + gpuCmdBufOffset;
        memcpy(w, sKcPool + g->at, g->words * 4);
        gpuCmdBufOffset += g->words;
        kc_patch(c, g, w, cur, d);
        if (__builtin_expect(sInterpRows, 0)) {
            interp_note_kart(c, g, w, cur); // DKR_INTERP60_ROWS: the copied matrix rows' in-between values
        }
        kc_seg_unif(g, sKcPool, cur, unif);
        memcpy(sUnifVal, unif, sizeof(unif));
        for (u = 0; u < UNIF_DLT; u++) {
            C3D_FVec *v = &C3D_FVUnif[GPU_VERTEX_SHADER][sUnifLoc[u]];
            v->x = unif[u][0], v->y = unif[u][1], v->z = unif[u][2], v->w = unif[u][3];
        }
        if (g->flags & KCS_MTX2) {
            for (u = 0; u < 4; u++) {
                C3D_FVUnif[GPU_VERTEX_SHADER][sMtx2Loc + u] = cur->m2[u];
            }
            memcpy(sMtx2Gpu, cur->m2, sizeof(sMtx2Gpu));
        }
        if (g->flags & KCS_DRAW_USED) {
            __C3D_Context.flags |= C3D_FLAG_DRAW_USED;
        } else {
            __C3D_Context.flags &= ~C3D_FLAG_DRAW_USED;
        }
        sFrameDraws += g->draws;
        sKcStats.words += g->words;
        for (; i < head->numDraws && kc_prog(&d[i].params) == g->prog; i++) {
        }
    }
    sFrameTriangles += (int) c->tris;
    sRawLast = c->rawLast;
    memcpy(sRawGLast, c->rawGLast, sizeof(sRawGLast));
    sRawLutMul = c->lutMul;
    sRawLutOffset = c->lutOffset;
    sLastKey = c->lastKey;
    sFrameFirstDraw = 0;
    sUnifKnown = c->unifKnown;
    sUnifModel = c->unifModel;
    sUnifChanged = c->unifChanged;
    sProgFirst = c->progFirst;
    sRawSynced = c->rawSynced;
    sGpu.known = c->gpuKnown;
    sMtx2MemoValid = c->mtx2Valid;
    sRawPrimSt |= c->prim; // DKR_KC_PRIM: the stages have this kart's colours
    sRawPrimGpu = RAW_PRIM_UNKNOWN;
    if (c->mtx2Valid) {
        memcpy(sMtx2MemoIn, sMtx2, sizeof(sMtx2));
        sMtx2MemoCam[0] = sLastCam[0], sMtx2MemoCam[1] = sLastCam[1], sMtx2MemoCam[2] = sLastCam[2];
        sMtx2MemoScale = sScale3D;
    }
    if (hangDraw != NULL) {
        hangDraw->cmdEnd = cmd_position();
    }
    return 1;
}

#ifndef PORT_RELEASE
/* DKR_KART_CHUNK_CHECK: the kart just drawn live (l, its words in sKcScratch) against the kept one patched. */
static int PLAT_COLD kc_compare(const KcChunk *k, const KcChunk *l, const KcCur *cur, const GfxKartDraw *d) {
    static u32 sTmp[KC_SCRATCH_WORDS];
    int s;
    if (k->numSegs != l->numSegs || k->numNotes != l->numNotes || k->tris != l->tris ||
        memcmp(k->noteAt, l->noteAt, k->numNotes * sizeof(u16)) != 0 ||
        memcmp(k->noteSrc, l->noteSrc, k->numNotes) != 0 || memcmp(k->noteDraw, l->noteDraw, k->numNotes) != 0 || k->rawLast != l->rawLast ||
        memcmp(k->rawGLast, l->rawGLast, sizeof(k->rawGLast)) != 0 || k->lutMul != l->lutMul ||
        k->lutOffset != l->lutOffset || k->lastKey != l->lastKey || k->unifKnown != l->unifKnown ||
        k->unifModel != l->unifModel || k->unifChanged != l->unifChanged || k->progFirst != l->progFirst ||
        k->rawSynced != l->rawSynced || k->gpuKnown != l->gpuKnown || k->mtx2Valid != l->mtx2Valid) {
        return 0;
    }
    for (s = 0; s < k->numSegs; s++) {
        const KcSeg *a = &k->seg[s], *b = &l->seg[s];
        float ua[UNIF_DLT][4];
        if (a->words != b->words || a->draws != b->draws || a->prog != b->prog || a->flags != b->flags ||
            a->firstNote != b->firstNote || a->numNotes != b->numNotes || a->words > KC_SCRATCH_WORDS) {
            return 0;
        }
        memcpy(sTmp, sKcPool + a->at, a->words * 4);
        kc_patch(k, a, sTmp, cur, d);
        if (memcmp(sTmp, sKcScratch + b->at, a->words * 4) != 0) {
            return 0;
        }
        kc_seg_unif(a, sKcPool, cur, ua);
        if (memcmp(ua, sKcScratch + b->unifAt, sizeof(ua)) != 0) {
            return 0;
        }
    }
    return 1;
}
#endif

#ifndef PORT_RELEASE
/*
 * DKR_KART_CHUNK_CHECK, build 11: the kart just kept, tested at once. Its kept words with every noted word spoiled
 * and then patched with this frame's values must be the words drawn. So the check has something to say in the frame
 * a kart is first kept, whether or not that kart is ever met again with the same hash (the compare above needs that,
 * and in Bench 35 run 110 never got it in 3D: "chk 1 compared", and its K6 row could not report). It proves the notes
 * and the patch; what changes between frames without a note is still the compare's to find.
 */
static int PLAT_COLD kc_kept_check(const GfxKartHead *head, const KcChunk *c) {
    const GfxKartDraw *d = (const GfxKartDraw *) (head + 1);
    KcCur cur;
    int s, n, k;
    kc_values(head, &cur);
    for (s = 0; s < c->numSegs; s++) {
        const KcSeg *g = &c->seg[s];
        if (g->words > KC_SCRATCH_WORDS) {
            return 0;
        }
        memcpy(sKcScratch, sKcPool + g->at, g->words * 4);
        for (n = g->firstNote; n < g->firstNote + g->numNotes; n++) {
            u32 *p = sKcScratch + c->noteAt[n];
            int src = c->noteSrc[n];
            if (src == KC_SRC_IBO) {
                p[4] ^= 0x5A5A5A5Au;
            } else if (src == KC_SRC_PRIM) {
                p[0] ^= 0x005A5A5Au;
            } else {
                p[2] ^= 0x5A5A5A5Au;
                for (k = 4; k < (src == KC_SRC_MTX2 ? 19 : 7); k++) {
                    p[k] ^= 0x5A5A5A5Au;
                }
            }
        }
        kc_patch(c, g, sKcScratch, &cur, d);
        if (memcmp(sKcScratch, sKcPool + g->at, g->words * 4) != 0) {
            return 0;
        }
    }
    return 1;
}
#endif

/*
 * Build 11: the kart chunks' counts since this reader last read (1: the race's core window, autorun_cores.txt), so a
 * bench says whether karts were copied in its races and why not. With the check on, a race whose karts were never
 * tested is reported wrong ("kart chunks compared nothing"): a check that could not run no longer reads as "0 wrong".
 */
static int PLAT_COLD kc_race_line(int reader, char *out, int size) {
    static unsigned int sRead[2][sizeof(sKcStats) / sizeof(unsigned int)];
    unsigned int d[sizeof(sKcStats) / sizeof(unsigned int)];
    const unsigned int *now = (const unsigned int *) &sKcStats;
    const unsigned int *w = d + offsetof(__typeof__(sKcStats), why) / sizeof(unsigned int);
    __typeof__(sKcStats) t;
    int at = 0;
    unsigned int k;
    for (k = 0; k < sizeof(d) / sizeof(d[0]); k++) {
        d[k] = now[k] - sRead[reader & 1][k];
        sRead[reader & 1][k] = now[k];
    }
    memcpy(&t, d, sizeof(t));
    if (size <= 0 || sKcMode == 0 || t.karts == 0) {
        return 0;
    }
    at = plat_snprintf(out, size,
                       " kart chunks: %u karts (%u in 3D frames), %u copied, %u kept, %u one by one (%s %u, %s %u, %s "
                       "%u), %u not kept (%s %u, %s %u, %s %u, %s %u, %s %u)%s",
                       t.karts, t.stereo, t.hits, t.kept, t.declined, sKcWhy[KCW_MODE], w[KCW_MODE], sKcWhy[KCW_ROOM],
                       w[KCW_ROOM], sKcWhy[KCW_SHARED], w[KCW_SHARED], t.unkept, sKcWhy[KCW_PROG], w[KCW_PROG],
                       sKcWhy[KCW_MADE], w[KCW_MADE], sKcWhy[KCW_PENDING], w[KCW_PENDING], sKcWhy[KCW_FULL],
                       w[KCW_FULL], sKcWhy[KCW_SEGS], w[KCW_SEGS], t.noMem ? ", NO MEMORY for the pool" : "");
    if (sKcCheck && at < size) {
        int none = t.checked + t.keptChecked == 0;
        at += plat_snprintf(out + at, size - at,
                            ", check%s: %u compared with a kept one (%u wrong), %u tested when kept (%u wrong), %u not "
                            "reached%s",
                            (sKcCheck == 2 || sKcPrimBreak) ? " (broken on purpose)" : "",
                            t.checked, t.wrong, t.keptChecked, t.keptWrong, t.unchecked,
                            none ? ", NOTHING COMPARED: WRONG" : "");
        if (reader == 1 && none) {
            plat_check_report("kart chunks compared nothing", 1);
        }
    }
    return at < size ? at : size - 1;
}

static void PLAT_COLD kc_log(void) {
    int i, held = 0;
    for (i = 0; sKcTab != NULL && i < KC_SLOTS; i++) {
        held += sKcTab[i].epoch == sKcEpoch;
    }
    if (sKcPrim) {
        plat_log("kart chunk colours (DKR_KC_PRIM): %u colour words written", sRawPrimWords);
    }
    plat_log("kart chunks: %u karts, %u copied (%u words), %u kept, %u drawn live, %u one by one (%s %u, %s %u, %s %u, "
             "%s %u), %u not kept (%s %u, %s %u, %s %u, %s %u), %u times round the pool, %d chunks, %lu of %d pool words; kept: %u segments, %u notes; raw blocks made %u, emptied %u%s",
             sKcStats.karts, sKcStats.hits, sKcStats.words, sKcStats.kept, sKcStats.live, sKcStats.declined,
             sKcWhy[KCW_MODE], sKcStats.why[KCW_MODE], sKcWhy[KCW_ROOM], sKcStats.why[KCW_ROOM], sKcWhy[KCW_SHARED],
             sKcStats.why[KCW_SHARED], sKcWhy[KCW_PROG], sKcStats.why[KCW_PROG], sKcStats.unkept, sKcWhy[KCW_MADE],
             sKcStats.why[KCW_MADE], sKcWhy[KCW_PENDING], sKcStats.why[KCW_PENDING], sKcWhy[KCW_FULL],
             sKcStats.why[KCW_FULL], sKcWhy[KCW_SEGS], sKcStats.why[KCW_SEGS], sKcStats.flushes, held, (unsigned long) sKcPoolUsed, KC_POOL_WORDS, sKcStats.segs, sKcStats.notes, sRawStats.made, sRawStats.flushes, "");
    if (sKcCheck) {
        plat_log("kart chunk check: %u karts compared, %u wrong; %u tested when kept, %u wrong; %u not reached%s",
                 sKcStats.checked, sKcStats.wrong, sKcStats.keptChecked, sKcStats.keptWrong, sKcStats.unchecked,
                 (sKcCheck == 2 || sKcPrimBreak) ? " (broken on purpose)" : "");
    }
}

/* For the backend replay (port/host/c3d_replay): hits, kept, live, declined, checked, wrong, words copied. */
void gfxb_kart_chunk_stats(unsigned int out[7]) {
    out[0] = sKcStats.hits;
    out[1] = sKcStats.kept;
    out[2] = sKcStats.live;
    out[3] = sKcStats.declined;
    out[4] = sKcStats.checked;
    out[5] = sKcStats.wrong;
    out[6] = sKcStats.words;
}

void gfxb_kart_chunk_log(void) {
    kc_log();
}


/* The draws one by one, as gfx_kart_kit.inc queues them without chunks. */
static void kc_one_by_one(const GfxKartHead *head, int why) {
    const GfxKartDraw *d = (const GfxKartDraw *) (head + 1);
    int i;
    sKcStats.declined++;
    sKcStats.why[why]++;
    if (head->hasMtx2) {
        gfxb_model_mtx2(head->mtx2);
    }
    for (i = 0; i < head->numDraws; i++) {
        gfxb_draw_meshes(&d[i].state, &d[i].params, &d[i].part, 1);
    }
}

void gfxb_draw_kart(const GfxKartHead *head) {
    KcChunk *c = NULL;
    u32 h[2];
    int i, why;
    if (head->numDraws <= 0) {
        return;
    }
    sKcStats.karts++;
    sKcStats.stereo += sStereo != 0;
    sKcStats.noMem += sKcNoRoom != 0;
    if (sFrameCount != sKcLogFrame && sFrameCount % 600 == 0) {
        sKcLogFrame = sFrameCount;
        kc_log();
    }
    if (sKcMode == 0 || (sStereo && !(sOnceFrame && sKcOnce)) || !sRawDraw || !sTransformOn ||
        (sInterpFrame && !sInterpRows) || sDpFrame[sRec] || sClearing ||
        sDepthOnly || sScissorClamp || sDiagAlpha != 0 || sFlushMode != 0 || sSplitMode != 0 || sRewrite == 3 ||
        sMtx2MemoCheck || sMeshArena == NULL || sKcNoRoom) {
        sKcStats.unchecked += sKcCheck != 0;
        kc_one_by_one(head, KCW_MODE);
        return;
    }
    if (sKcTab == NULL && !kc_alloc()) {
        sKcStats.unchecked += sKcCheck != 0;
        kc_one_by_one(head, KCW_ROOM);
        return;
    }
    if (gpuCmdBufSize - gpuCmdBufOffset < sCmdWords / 16 + KC_ROOM_SPARE + KC_SCRATCH_WORDS || !kc_resident(head)) {
        sKcStats.unchecked += sKcCheck != 0;
        kc_one_by_one(head, KCW_ROOM);
        return;
    }
    if (!kc_hash(head, h)) {
        sKcStats.unchecked += sKcCheck != 0;
        kc_one_by_one(head, KCW_SHARED);
        return;
    }
    for (i = 0; i < KC_SLOTS; i++) {
        if (sKcTab[i].hash[0] == h[0] && sKcTab[i].hash[1] == h[1] && sKcTab[i].epoch == sKcEpoch) {
            c = &sKcTab[i];
            break;
        }
    }
    if (c != NULL && sKcMode == 1) {
        KcCur cur;
        kc_values(head, &cur);
#ifndef PORT_RELEASE
        if (sKcCheck && sKcScratch != NULL) {
            static KcChunk sLive;
            int ok;
            why = kc_live(head, &sLive, sKcScratch, KC_SCRATCH_WORDS);
            sKcStats.live++;
            if (why == KCW_COUNT) {
                ok = kc_compare(c, &sLive, &cur, (const GfxKartDraw *) (head + 1));
                sKcStats.checked++;
                sKcStats.wrong += !ok;
                plat_check_report("kart chunks", !ok);
                if (!ok) {
                    c->epoch = ~0u; // Kept again next time
                }
            } else {
                // Not comparable this time (said in the race's line: before build 11 this went uncounted)
                sKcStats.unchecked++;
                sKcStats.unkept++;
                sKcStats.why[why]++;
            }
            c->frame = (u32) sFrameCount;
            return;
        }
#endif
        if (gpuCmdBufSize - gpuCmdBufOffset < sCmdWords / 16 + KC_ROOM_SPARE + c->words) {
            kc_one_by_one(head, KCW_ROOM);
            return;
        }
        if (kc_play(head, c, &cur)) {
            sKcStats.hits++;
            if (__builtin_expect(sStereo, 0) && sTuning[STEREO_AUTO]) {
                // DKR_KC_ONCE: auto convergence's nearest vertices, which the copied draws did not note
                // (gfxb_draw_meshes does for a kart drawn live).
                const GfxKartDraw *d = (const GfxKartDraw *) (head + 1);
                for (i = 0; i < head->numDraws; i++) {
                    const C3DMesh *m = d[i].part.mesh;
                    if (!d[i].state.flat && d[i].part.numTriangles > 0) {
                        near_depth_note_model(&d[i].params, &sMeshArena[m->base], m->numVerts);
                    }
                }
            }
        } else {
            sKcStats.live++;
            sKcStats.why[KCW_PROG]++;
        }
        c->frame = (u32) sFrameCount;
        return;
    }
    if (sKcMode != 1) {
        kc_live(head, NULL, NULL, 0); // =2: the chunk way, never kept
        sKcStats.live++;
        return;
    }
    // A miss: drawn live and kept, at the ring's next words (the chunks there before are dropped) in a free slot or
    // the one used longest ago
    if (sKcPoolUsed + KC_SCRATCH_WORDS > KC_POOL_WORDS) {
        sKcPoolUsed = 0;
        sKcStats.flushes++;
    }
    c = NULL;
    for (i = 0; i < KC_SLOTS; i++) {
        KcChunk *o = &sKcTab[i];
        if (o->epoch != sKcEpoch || (o->start < sKcPoolUsed + KC_SCRATCH_WORDS && o->end > sKcPoolUsed)) {
            o->epoch = ~0u; // Stale, or its words are about to be written over
        }
        if (c == NULL || (c->epoch != ~0u && (o->epoch == ~0u || o->frame < c->frame))) {
            c = o;
        }
    }
    c->epoch = ~0u;
    why = kc_live(head, c, sKcPool + sKcPoolUsed, KC_SCRATCH_WORDS);
    sKcStats.live++;
    if (why != KCW_COUNT) {
        c->epoch = ~0u;
        sKcStats.unkept++;
        sKcStats.why[why]++;
        sKcStats.unchecked += sKcCheck != 0;
        return;
    }
    for (i = 0; i < c->numSegs; i++) {
        c->seg[i].at += sKcPoolUsed;
        c->seg[i].unifAt += sKcPoolUsed;
    }
    c->start = sKcPoolUsed;
    c->end = c->seg[c->numSegs - 1].unifAt + KC_UNIF_WORDS;
    sKcPoolUsed = c->end;
    c->hash[0] = h[0];
    c->hash[1] = h[1];
    c->frame = (u32) sFrameCount;
    sKcStats.kept++;
    sKcStats.segs += c->numSegs;
    sKcStats.notes += c->numNotes;
#ifndef PORT_RELEASE
    if (sKcCheck && sKcScratch != NULL) {
        int ok = kc_kept_check(head, c);
        sKcStats.keptChecked++;
        sKcStats.keptWrong += !ok;
        plat_check_report("kart chunks kept", !ok);
    }
#endif
}

void gfxb_draw_kart_call(void *payload) {
    gfxb_draw_kart((const GfxKartHead *) payload);
}
