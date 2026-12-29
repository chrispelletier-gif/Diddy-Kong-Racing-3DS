/*
 * P93 item 8, the track kit's renderer side (included by gfx_rdp.c; DKR_TRACK_KIT, port_drawtag.h PORT_TRACK_KIT_TAG;
 * the game's side is port/src/game/track_kit.c). One record is a whole pass over the track: the segments in view and
 * their materials' ids. The walk goes over the segments' batches, a cache line each, where it used to read a tag, a
 * vertex load and a triangle command a batch, look the batch up by its triangles and build or find its state:
 *
 * - A segment's box against the edges of the screen first. All of it past one: its batches aren't looked at. An edge
 *   it lies wholly inside of needs no test for its batches. A batch wholly past an edge is left out; one inside the
 *   guard band goes to the GPU whole, from its copy in GPU memory (track_find, as native_track's).
 * - A batch that reaches past the guard band (the GPU garbles triangles that big) used to be transformed, coloured and
 *   drawn here whole. Now its corners are only placed: the triangles inside the band go to the GPU from the same copy,
 *   those off the screen or facing away nowhere, and only those that cross the band take the CPU path.
 * - The opaque pass is drawn material by material, each one's state built once, when all segments have been looked at.
 *   Decals and anything blended follow in their own order; the see-through pass keeps its order throughout.
 *
 * Batches the game changes in place (texture scrolls), or without a GPU copy, are drawn as records from here, as is
 * everything on the frames native_track steps aside for.
 *
 * DKR_TRACK_KIT_CHECK=1 (test builds): each batch left out must have all its corners past one edge of the screen, one
 * sent to the GPU whole all of them inside the band, and its GPU copy must be the one track_find gives ("track kit
 * box"). 2 (rule K6): one batch in each race that is on the screen is taken for left out.
 */
#define TKIT_ITEMS 512
#define TKIT_GROUPS 254
#define TKIT_NONE 0xFFFF
#define TKIT_CROSS 1  // Reaches past the guard band: split
#define TKIT_DOUBLE 2 // The double sided triangles (else the others)
#define TKIT_RECORD 4 // Drawn as a record
typedef struct TkitItem {
    void *mesh;
    u16 batch, first, tris, next; // In the kit's list; the first index and triangles of its GPU copy; in its group
    u8 seg, flags;
    u16 mat; // As the record has it (id, environment colour, textured)
} TkitItem;
typedef struct TkitGroup {
    u16 head, tail;
    u16 mat;
    u8 cull, ok; // ok: 0 the material is gone, 1 sorted, 2 kept in order
} TkitGroup;
static TkitItem sTkitItems[TKIT_ITEMS];
static TkitGroup sTkitGroups[TKIT_GROUPS];
static u8 sTkitGroupOf[NMAT_MAX * 2]; // By id and sidedness: the group + 1
static s32 sTkitNumItems, sTkitNumGroups;
static u16 sTkitLateHead, sTkitLateTail;
static GfxMeshPart sTkitParts[GFX_MAX_MESH_PARTS];
static s32 sTkitNumParts, sTkitPartTris;
static u32 sTkitStats[8]; // Passes; segments left out; batches left out, whole, split, records; triangles split: GPU, CPU
static u32 sTkitCheckStats[2], sTkitBreakEpoch = ~0u, sTkitShown;
/* The pass being drawn */
static struct TkitPass {
    const PortTrackRec *rec;
    PortTrackKit *kit;
    GfxModelParams params;
    GfxDrawState state;
    float bandX, bandY;
    float keepSign;
    s32 gpu, through;
    u8 frontCull;
    u32 stateMat; // Whose state it is (material | sidedness << 16), ~0: none
    float a[4][3], d[4], absA[4][3], eps[4];     // The edges of the screen (or, in 3D, of the band)
    float ba[4][3], bd[4], bAbs[4][3], bEps[4]; // The guard band's
} sTkitPass;

static void tkit_planes(float bandX, float bandY, float a[4][3], float d[4], float absA[4][3], float eps[4], float big) {
    const float(*m)[4] = (const float(*)[4]) sTkitPass.params.mtx;
    s32 k, i;
    for (k = 0; k < 4; k++) {
        const float band = k < 2 ? bandX : bandY, sign = (k & 1) ? -1.0f : 1.0f;
        const s32 col = k >> 1;
        float sum = 0.0f;
        for (i = 0; i < 3; i++) {
            a[k][i] = sign * m[i][col] - band * m[i][3];
            absA[k][i] = __builtin_fabsf(a[k][i]);
            sum += __builtin_fabsf(m[i][col]) + band * __builtin_fabsf(m[i][3]);
        }
        d[k] = sign * m[3][col] - band * m[3][3];
        // Rounding: a distance this near 0 decides nothing (then the batch is only tested further, or split)
        eps[k] = 1.0e-5f * (sum * big + __builtin_fabsf(m[3][col]) + band * __builtin_fabsf(m[3][3]));
    }
}

/* The box against the edges in mask: -1 all of it is past one, else those it isn't wholly inside of. */
static inline s32 tkit_box(const float c[3], const float e[3], u32 mask) {
    const struct TkitPass *p = &sTkitPass;
    s32 k, left = 0;
    for (k = 0; k < 4; k++) {
        float at, r;
        if (!(mask & (1u << k))) {
            continue;
        }
        at = p->a[k][0] * c[0] + p->a[k][1] * c[1] + p->a[k][2] * c[2] + p->d[k];
        r = p->absA[k][0] * e[0] + p->absA[k][1] * e[1] + p->absA[k][2] * e[2] ;
        if (at - r > p->eps[k]) {
            return -1;
        }
        if (at + r >= -p->eps[k]) {
            left |= 1 << k;
        }
    }
    return left;
}

/* Whether the box may reach past the guard band, at the edges in mask (inside the screen's edge is inside the band's) */
static inline s32 tkit_crosses(const float c[3], const float e[3], u32 mask) {
    const struct TkitPass *p = &sTkitPass;
    s32 k;
    for (k = 0; k < 4; k++) {
        if ((mask & (1u << k)) && p->ba[k][0] * c[0] + p->ba[k][1] * c[1] + p->ba[k][2] * c[2] + p->bd[k] +
                                          p->bAbs[k][0] * e[0] + p->bAbs[k][1] * e[1] + p->bAbs[k][2] * e[2] >=
                                      -p->bEps[k]) {
            return TRUE;
        }
    }
    return FALSE;
}

static inline void tkit_source(s32 seg, s32 batch, const Vertex **src, const Triangle **tris) {
    const LevelModelSegment *s = &sTkitPass.kit->segments[seg];
    const TriangleBatchInfo *b = &s->batches[sTkitPass.kit->place[batch]];
    *src = &s->vertices[b->verticesOffset];
    *tris = &s->triangles[b->facesOffset];
}

/* The state and parameters for a material and sidedness (kept until another is asked for). */
static NOINLINE void tkit_state(u16 matEnv, u8 cull) {
    struct TkitPass *p = &sTkitPass;
    const u32 key = matEnv | ((u32) cull << 16);
    NMat *mat = &sNMats[matEnv & (NMAT_MAX - 1)];
    if (p->stateMat == key) {
        return;
    }
    p->stateMat = key;
    __builtin_memcpy(g.env, p->rec->env[(matEnv >> 10) & 7], 4);
    native_track_state(mat, (matEnv & PORT_TKM_TEXTURED) != 0, &p->state, &p->params);
    p->params.pad[1] = GFX_MODEL_PROG_TRACK;
    p->state.cullMode = cull;
}

static NOINLINE void tkit_parts_flush(void) {
    u32 part;
    if (sTkitNumParts == 0) {
        return;
    }
    part = walk_switch(WALK_DRAWS);
    gfx_split_draw_meshes(&sTkitPass.state, &sTkitPass.params, sTkitParts, sTkitNumParts);
    prof_count(PROF_TRIANGLES, sTkitPartTris);
    prof_count(PROF_DRAWS, 1);
    sMix.kinds[sDrawKind].draws++;
    sMix.kinds[sDrawKind].tris += (unsigned long) sTkitPartTris;
    sTrackStats[4]++;
    walk_switch(part);
    sTkitNumParts = 0;
    sTkitPartTris = 0;
}

/* Triangles of a GPU copy into the material's draw (sorted), or after what came before. */
static inline void tkit_part(void *mesh, s32 first, s32 tris, s32 sorted) {
    GfxMeshPart *part;
    if (!sorted) {
        mesh_part(&sTkitPass.state, &sTkitPass.params, mesh, first, tris);
        return;
    }
    if (sTkitNumParts == GFX_MAX_MESH_PARTS || sTkitPartTris + tris > MESH_BATCH_TRIANGLES) {
        tkit_parts_flush();
    }
    part = &sTkitParts[sTkitNumParts++];
    part->mesh = mesh;
    part->firstIndex = first;
    part->numTriangles = tris;
    sTkitPartTris += tris;
}

/* A batch that reaches past the guard band (see the top). */
static NOINLINE void tkit_split(const TkitItem *it, s32 sorted) {
    const struct TkitPass *p = &sTkitPass;
    const PortTrackBatch *b = &p->kit->batches[it->batch];
    const s32 numVerts = PORT_TKB_VERTS(b->info), numTris = PORT_TKB_TRIS(b->info);
    const float *mx = p->params.mtx[0], *my = p->params.mtx[1], *mz = p->params.mtx[2], *mo = p->params.mtx[3];
    const s32 oneSided = !(it->flags & TKIT_DOUBLE);
    struct { float x, y, w; } at[MAX_VERTICES];
    u8 past[MAX_VERTICES], code[MAX_VERTICES];
    u8 cross[MAX_BATCH_TRIANGLES];
    u16 placed[MAX_VERTICES];
    TexCoords placedUv[MAX_VERTICES];
    const Vertex *src;
    const Triangle *tris;
    u32 generation;
    s32 i, k, numCross = 0, open = -1, gpuTris = 0;
    tkit_source(it->seg, it->batch, &src, &tris);
    for (i = 0; i < numVerts; i++) {
        const float x = src[i].x, y = src[i].y, z = src[i].z;
        const float cx = x * mx[0] + y * my[0] + z * mz[0] + mo[0], cy = x * mx[1] + y * my[1] + z * mz[1] + mo[1];
        const float cw = x * mx[3] + y * my[3] + z * mz[3] + mo[3];
        at[i].x = cx;
        at[i].y = cy;
        at[i].w = cw;
        past[i] = (u8) (float_sign(p->bandX * cw - __builtin_fabsf(cx)) | float_sign(p->bandY * cw - __builtin_fabsf(cy)) |
                        float_sign(cw - 1e-3f));
        code[i] = (u8) clip_outcode(cx, cy, cw);
    }
    for (i = 0; i < numTris; i++) {
        const Triangle *t = &tris[i];
        const s32 v0 = t->vi0, v1 = t->vi1, v2 = t->vi2;
        s32 in = FALSE;
        if (((t->flags & BACKFACE_DRAW) == 0) == oneSided) {
            if ((past[v0] | past[v1] | past[v2]) == 0) {
                in = TRUE;
            } else if ((code[v0] & code[v1] & code[v2]) == 0) {
                if (oneSided && sCpuCull && sCullMargin == 0.0f) {
                    const float det = at[v0].x * (at[v1].y * at[v2].w - at[v2].y * at[v1].w) -
                                      at[v0].y * (at[v1].x * at[v2].w - at[v2].x * at[v1].w) +
                                      at[v0].w * (at[v1].x * at[v2].y - at[v2].x * at[v1].y);
                    if (!(det * p->keepSign > 0.0f)) {
                        goto next;
                    }
                }
                cross[numCross++] = (u8) i;
            }
        }
    next:
        if (in && open < 0) {
            open = i;
        } else if (!in && open >= 0) {
            tkit_part(it->mesh, open * 3, i - open, sorted);
            gpuTris += i - open;
            open = -1;
        }
    }
    if (open >= 0) {
        tkit_part(it->mesh, open * 3, numTris - open, sorted);
        gpuTris += numTris - open;
    }
    sTkitStats[6] += (u32) gpuTris;
    sTkitStats[7] += (u32) numCross;
    if (numCross == 0) {
        return;
    }
    __builtin_memset(placed, 0xFF, sizeof(placed));
    batch_reserve(&p->state, 1, 3);
    generation = sBatchGeneration;
    for (i = 0; i < numCross; i++) {
        const Triangle *t = &tris[cross[i]];
        const u8 idx[3] = { t->vi0, t->vi1, t->vi2 };
        const TexCoords uv[3] = { t->uv0, t->uv1, t->uv2 };
        u16 *out = batch_triangle(&p->state);
        if (generation != sBatchGeneration) {
            generation = sBatchGeneration; // A full batch went, its vertices with it
            __builtin_memset(placed, 0xFF, sizeof(placed));
        }
        for (k = 0; k < 3; k++) {
            const s32 v = idx[k];
            if (placed[v] == 0xFFFF || placedUv[v].u != uv[k].u || placedUv[v].v != uv[k].v) {
                GfxModelVertex mv;
                GfxVertex *gv;
                mv.x = src[v].x;
                mv.y = src[v].y;
                mv.z = src[v].z;
                mv.one = 1;
                mv.u = uv[k].u;
                mv.v = uv[k].v;
                mv.r = src[v].r;
                mv.g = src[v].g;
                mv.b = src[v].b;
                mv.a = src[v].a;
                placed[v] = batch_vertex(&gv);
                placedUv[v] = uv[k];
                gfx_model_to_vertex(gv, &mv, &p->params);
            }
            out[k] = placed[v];
        }
    }
}

static NOINLINE void tkit_record(const TkitItem *it) {
    const PortTrackBatch *b = &sTkitPass.kit->batches[it->batch];
    const s32 numVerts = PORT_TKB_VERTS(b->info);
    const Vertex *src;
    const Triangle *tris;
    tkit_source(it->seg, it->batch, &src, &tris);
    __builtin_memcpy(g.env, sTkitPass.rec->env[(it->mat >> 10) & 7], 4);
    sTkitPass.stateMat = ~0u;
    native_record_slots(&sNMats[it->mat & (NMAT_MAX - 1)], src, numVerts, numVerts, tris, PORT_TKB_TRIS(b->info),
                        (b->info & PORT_TKB_TEXTURED) != 0);
    sTkitStats[5]++;
    sTrackStats[2]++;
    sTrackNmatStats[1]++;
    sNDrawStats[0]++;
}

/* Draws an item (sorted: with its material's others, whose state is up; else after what came before). */
static inline void tkit_item_draw(const TkitItem *it, s32 sorted) {
    if (it->flags & TKIT_RECORD) {
        tkit_record(it);
        return;
    }
    if (!sorted) {
        tkit_state(it->mat, (it->flags & TKIT_DOUBLE) ? 0 : sTkitPass.frontCull);
    }
    if (it->flags & TKIT_CROSS) {
        tkit_split(it, sorted);
    } else {
        tkit_part(it->mesh, it->first, it->tris, sorted);
    }
}

/* Draws what the opaque pass has gathered: the materials, then the rest in order. */
static NOINLINE void tkit_flush(void) {
    s32 i;
    u16 at;
    for (i = 0; i < sTkitNumGroups; i++) {
        const TkitGroup *gr = &sTkitGroups[i];
        sTkitGroupOf[(gr->mat & (NMAT_MAX - 1)) * 2 + (gr->cull == 0)] = 0;
        if (gr->ok != 1) {
            continue;
        }
        for (at = gr->head; at != TKIT_NONE; at = sTkitItems[at].next) {
            if (!(sTkitItems[at].flags & TKIT_RECORD)) {
                tkit_state(gr->mat, gr->cull);
            }
            tkit_item_draw(&sTkitItems[at], TRUE);
            if (sTkitItems[at].next != TKIT_NONE && (sTkitItems[sTkitItems[at].next].flags & TKIT_RECORD)) {
                tkit_parts_flush(); // (its state is about to go)
            }
        }
        tkit_parts_flush();
    }
    if (sTkitLateHead != TKIT_NONE) {
        flush_batch();
        for (at = sTkitLateHead; at != TKIT_NONE; at = sTkitItems[at].next) {
            tkit_item_draw(&sTkitItems[at], FALSE);
        }
        flush_batch();
    }
    sTkitNumGroups = sTkitNumItems = 0;
    sTkitLateHead = sTkitLateTail = TKIT_NONE;
}

static inline void tkit_chain(u16 *head, u16 *tail, u16 at) {
    sTkitItems[at].next = TKIT_NONE;
    if (*head == TKIT_NONE) {
        *head = at;
    } else {
        sTkitItems[*tail].next = at;
    }
    *tail = at;
}

/* A visible run of a batch: drawn now in the see-through pass, else kept with its material. */
static void tkit_item(s32 seg, s32 batch, u16 matEnv, void *mesh, s32 first, s32 tris, u8 flags) {
    const u32 id = matEnv & (NMAT_MAX - 1), slot = id * 2 + ((flags & TKIT_DOUBLE) != 0);
    TkitItem *it;
    TkitGroup *gr;
    if (!sTkitPass.through && (sTkitNumItems == TKIT_ITEMS || (sTkitGroupOf[slot] == 0 && sTkitNumGroups == TKIT_GROUPS))) {
        tkit_flush();
    }
    it = &sTkitItems[sTkitPass.through ? 0 : sTkitNumItems];
    it->mesh = mesh;
    it->batch = (u16) batch;
    it->first = (u16) first;
    it->tris = (u16) tris;
    it->seg = (u8) seg;
    it->flags = flags;
    it->mat = matEnv;
    if (sTkitPass.through) {
        if (native_track_mat_ok(&sNMats[id], id)) {
            tkit_item_draw(it, FALSE);
        }
        return;
    }
    if (sTkitGroupOf[slot] == 0) {
        gr = &sTkitGroups[sTkitNumGroups++];
        sTkitGroupOf[slot] = (u8) sTkitNumGroups;
        gr->head = gr->tail = TKIT_NONE;
        gr->mat = matEnv;
        gr->cull = (flags & TKIT_DOUBLE) ? 0 : sTkitPass.frontCull;
        gr->ok = !native_track_mat_ok(&sNMats[id], id) ? 0 : track_sortable(&sNMats[id].state) ? 1 : 2;
    } else {
        gr = &sTkitGroups[sTkitGroupOf[slot] - 1];
    }
    if (gr->ok == 1) {
        tkit_chain(&gr->head, &gr->tail, (u16) sTkitNumItems++);
    } else if (gr->ok == 2) {
        tkit_chain(&sTkitLateHead, &sTkitLateTail, (u16) sTkitNumItems++);
    }
}

/* DKR_TRACK_KIT_CHECK (see the top). verdict: 0 whole, 1 split, 2 left out */
static NOINLINE COLD void tkit_check(s32 seg, s32 batch, s32 verdict) {
    const struct TkitPass *p = &sTkitPass;
    const PortTrackBatch *b = &p->kit->batches[batch];
    const s32 numVerts = PORT_TKB_VERTS(b->info);
    const Vertex *src;
    const Triangle *tris;
    u32 all = 0x1F, broken = FALSE;
    s32 i, wrong = 0, past = 0;
    const char *what = "";
    tkit_source(seg, batch, &src, &tris);
    for (i = 0; i < numVerts; i++) {
        float cx, cy, cw;
        all &= params_outcode(&p->params, src[i].x, src[i].y, src[i].z, &cx, &cy, &cw);
        past |= __builtin_fabsf(cx) > p->bandX * cw || __builtin_fabsf(cy) > p->bandY * cw;
    }
    if (sTrackKitCheck == 2 && verdict != 2 && all == 0 && sTkitBreakEpoch != plat_checks_epoch()) {
        sTkitBreakEpoch = plat_checks_epoch();
        verdict = 2; // Rule K6 (in the compare alone)
        broken = TRUE;
    }
    if (verdict == 2 && all == 0) {
        wrong = 1, what = "left out on the screen";
    }
    if (verdict == 0 && past) {
        wrong = 1, what = "whole past the band";
    }
    if (verdict != 2 && (b->info & PORT_TKB_READY)) {
        const TrackMesh *e = track_find(tris, PORT_TKB_TRIS(b->info), src, numVerts);
        if (e == NULL || e->mesh != b->mesh || e->numRuns != 1 ||
            e->runs[0].numTriangles != (s32) PORT_TKB_TRIS(b->info) ||
            e->runs[0].doubleSided != ((b->info & PORT_TKB_DOUBLE) != 0)) {
            wrong = 1, what = "drawn from another copy";
        }
    }
    sTkitCheckStats[0]++;
    sTkitCheckStats[1] += (u32) wrong;
    plat_check_report("track kit box", wrong); /* the race's checks_run / checks_wrong (CSV "chk" cells) */
    if (wrong && sTkitShown < 5) {
        sTkitShown++;
        plat_log("track kit check: a batch %s%s, frame %d", what,
                 broken ? " (broken on purpose, DKR_TRACK_KIT_CHECK=2)" : "", (int) sFrameCount);
    }
}

/* A batch without a GPU copy at hand: made (first sight), or of both sidednesses, or drawn as a record. */
static NOINLINE void tkit_batch_slow(s32 seg, s32 batch, u16 matEnv, s32 cross) {
    PortTrackBatch *b = &sTkitPass.kit->batches[batch];
    const s32 numTris = PORT_TKB_TRIS(b->info);
    const Vertex *src;
    const Triangle *tris;
    TrackMesh *e = NULL;
    s32 i, sides = 0;
    if (sTkitPass.gpu) {
        tkit_source(seg, batch, &src, &tris);
        e = track_find(tris, numTris, src, PORT_TKB_VERTS(b->info));
    }
    if (e == NULL) {
        tkit_item(seg, batch, matEnv, NULL, 0, numTris, TKIT_RECORD);
        return;
    }
    if (e->numRuns == 1) {
        b->mesh = e->mesh;
        b->info |= PORT_TKB_READY | (e->runs[0].doubleSided ? PORT_TKB_DOUBLE : 0);
    }
    for (i = 0; i < e->numRuns; i++) {
        const u8 side = e->runs[i].doubleSided ? TKIT_DOUBLE : 0;
        if (!cross) {
            tkit_item(seg, batch, matEnv, e->mesh, e->runs[i].firstIndex, e->runs[i].numTriangles, side);
        } else if (!(sides & (1 << side))) {
            sides |= 1 << side; // (tkit_split takes all the triangles of its sidedness)
            tkit_item(seg, batch, matEnv, e->mesh, 0, numTris, (u8) (side | TKIT_CROSS));
        }
    }
}

/* Whether native_track would leave this frame's batches to the walk (their GPU copies not to be used). */
static s32 tkit_gpu_ok(float (*m)[4]) {
    return sNativeTrack && !g.billboard && !UNLIKELY(sTracing) && !UNLIKELY(sAuditFrame | sGxBigOn) &&
           !UNLIKELY(gGfxSweep) && !REF_ACTIVE() && !(m[0][3] == 0.0f && m[1][3] == 0.0f && m[2][3] == 0.0f) &&
           gfxb_model_band(&sTkitPass.bandX, &sTkitPass.bandY);
}

/* The PORT_TRACK_KIT_TAG at dl[-1], its record's no-op at dl[0]; returns the words used. */
static NOINLINE s32 native_track_kit(const Gfx *dl, s32 remaining) {
    struct TkitPass *p = &sTkitPass;
    const PortTrackRec *rec;
    PortTrackKit *kit;
    float(*m)[4] = g.matrices[g.curMatrix];
    s32 s, i, anim = 0, verts = 0, tris = 0, gpu, bands, water = FALSE;
    if (remaining < 1) {
        return 0;
    }
    rec = (const PortTrackRec *) (uintptr_t) dl[0].words.w1;
    kit = rec->kit;
    p->rec = rec;
    p->kit = kit;
    p->through = rec->through;
    p->frontCull = g.vpScale[0] < 0.0f ? 2 : 1;
    p->stateMat = ~0u;
    p->gpu = gpu = tkit_gpu_ok(m);
    if (kit->walkGen != sTrackGen) {
        PortTrackRun *last = &kit->runs[gCurrentLevelModel->numberOfSegments * 2 - 1];
        kit->walkGen = sTrackGen; // GPU copies went: all are looked up again
        for (i = 0; i < last->first + last->count; i++) {
            kit->batches[i].info &= ~(PORT_TKB_READY | PORT_TKB_DOUBLE);
        }
    }
    bands = gpu && p->bandX < 1.0e5f;
    if (gpu) {
        // In 3D the eyes see past the screen's edges: only what is past the band is left out
        const s32 flat = sCpuCull && sCullMargin == 0.0f;
        Viewport vp;
        viewport_init(&vp);
        p->keepSign = (vp.scaleX * vp.scaleY < 0.0f) != (p->frontCull == 2) ? -1.0f : 1.0f;
        model_params_matrix(m, &p->params);
        tkit_planes(flat ? 1.0f : p->bandX, flat ? 1.0f : p->bandY, p->a, p->d, p->absA, p->eps, kit->maxAbs);
        if (bands) {
            tkit_planes(p->bandX, p->bandY, p->ba, p->bd, p->bAbs, p->bEps, kit->maxAbs);
        }
    }
    if (sTrackPending) {
        track_flush();
    }
    flush_batch(); // What came before goes first
    if (sAnyPending) {
        forget_slots(0, MAX_VERTICES); // (The slots the batches' loads would have filled)
    }
    g.vertexIndex = 0;
    g.flatVerts = 0;
    sTkitNumItems = sTkitNumGroups = 0;
    sTkitLateHead = sTkitLateTail = TKIT_NONE;
    sTkitStats[0]++;
    for (s = 0; s < rec->numSegs; s++) {
        const s32 seg = rec->segs[s] & 0x7F, dry = rec->segs[s] & 0x80;
        const PortTrackRun *run = &kit->runs[seg * 2 + rec->through];
        s32 mask = gpu ? tkit_box(run->c, run->e, 15) : 0;
        PortTrackBatch *b = &kit->batches[run->first];
        s32 at = anim;
        anim += run->anims;
        if (mask < 0) {
            sTkitStats[1]++;
            sTkitStats[2] += run->count;
            sTrackStats[1] += run->count;
            if (UNLIKELY(sTrackKitCheck)) {
                for (i = 0; i < run->count; i++) {
                    tkit_check(seg, run->first + i, 2);
                }
            }
            continue;
        }
        for (i = 0; i < run->count; i++, b++) {
            const u32 info = b->info;
            const u16 matEnv = (info & PORT_TKB_ANIM) ? rec->anims[at++] : rec->ids[PORT_TKB_MAT(info)];
            s32 edges = 0, cross = FALSE;
            __builtin_prefetch(b + 1);
            if (info & PORT_TKB_WATER) {
                if (dry) {
                    continue; // The waves are drawn in its place
                }
            }
            if (mask != 0) {
                edges = tkit_box(b->c, b->e, (u32) mask);
                cross = edges > 0 && bands && tkit_crosses(b->c, b->e, (u32) edges);
            }
            if (UNLIKELY(sTrackKitCheck) && gpu) {
                tkit_check(seg, run->first + i, edges < 0 ? 2 : cross);
            }
            if (edges < 0) {
                sTkitStats[2]++;
                sTrackStats[1]++;
                continue;
            }
            if (UNLIKELY(sGxFxOn) && water != ((info & PORT_TKB_WATER) != 0)) {
                water = !water; // Graphics upgrades (port_drawtag.h PORT_DRAW_WATER)
                gx_fx_kind(PORT_DRAW_TAG | (water ? PORT_DRAW_WATER : 0) | sDrawKind);
            }
            verts += PORT_TKB_VERTS(info);
            tris += PORT_TKB_TRIS(info);
            sTkitStats[cross ? 4 : 3]++;
            if ((info & PORT_TKB_READY) && gpu) {
                sTrackStats[0]++;
                tkit_item(seg, run->first + i, matEnv, b->mesh, 0, PORT_TKB_TRIS(info),
                         (u8) (((info & PORT_TKB_DOUBLE) ? TKIT_DOUBLE : 0) | (cross ? TKIT_CROSS : 0)));
            } else {
                tkit_batch_slow(seg, run->first + i, matEnv, cross);
            }
        }
    }
    if (!rec->through) {
        tkit_flush();
    }
    if (water) {
        gx_fx_kind(PORT_DRAW_TAG | sDrawKind);
    }
    sMix.kinds[sDrawKind].verts += (unsigned long) verts;
    sObjTris[sDrawObj] += tris;
    sTriStateValid = FALSE;
    return 1;
}

static COLD void track_kit_log_600(void) {
    if (sTkitStats[0] == 0) {
        return;
    }
    plat_log("track kit (DKR_TRACK_KIT): %u passes; %u segments left out; batches %u left out, %u whole on the GPU, %u "
             "split, %u as records; split triangles %u GPU, %u CPU; check%s %u batches, %u wrong",
             (unsigned) sTkitStats[0], (unsigned) sTkitStats[1], (unsigned) sTkitStats[2], (unsigned) sTkitStats[3],
             (unsigned) sTkitStats[4], (unsigned) sTkitStats[5], (unsigned) sTkitStats[6], (unsigned) sTkitStats[7],
             sTrackKitCheck == 2 ? " (broken on purpose)" : "", (unsigned) sTkitCheckStats[0],
             (unsigned) sTkitCheckStats[1]);
    __builtin_memset(sTkitStats, 0, sizeof(sTkitStats));
    sTkitCheckStats[0] = sTkitCheckStats[1] = 0;
}
