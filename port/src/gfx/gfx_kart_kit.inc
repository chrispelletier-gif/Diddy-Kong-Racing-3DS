/******************************** P77 kart kit ********************************/

/*
 * P77 (DKR_KART_KIT, default 0; proposals/3ds-kart-kit-p77-plan.md). A racer's opaque pass comes as one record
 * (port_drawtag.h PORT_KART_TAG, render_mesh_kit in src/objects.c) instead of a record a batch, and is drawn from
 * vertices kept in the GPU's memory that are written again only when the game changed them:
 *  - K2, the plan (KitPlan): per (model, first batch, batches, two loads, hidden batches), made once: every drawn batch's
 *    corners from today's tables (native_find: the game vertex each comes from, its texture coordinate, its load), laid
 *    out batch after batch; and the triangle lists, in parts. A part is a run of batches that may be drawn as one draw
 *    per cull group without changing the order of the triangles (as native_gpu_run's runs: no batch with culled-group
 *    triangles before one with uncull-group triangles, one load count, one light setting). Each frame the batches'
 *    tables are looked up as the old records did (native_find); a change of their texture coordinates alone (a racer's
 *    blinking face, an environment map) is copied into the plan (gen), any other change makes it again (layout).
 *  - K3, the slots (KitSlot): per (instance, plan), KIT_DEPTH meshes in the backend's mesh arena (gfxb_mesh_create),
 *    16 bytes a corner (position, load, texture coordinate, colour: the vertex format every model draw uses). A kart
 *    whose buffer, its write count now (port_kart_stamp_now: the P72 stamp the game bumps after each write) and plan
 *    are what the current slot holds draws from it with no vertex read;
 *    otherwise the next slot of the ring is written in place (gfxb_mesh_vertices / gfxb_mesh_written), but only once
 *    the GPU has finished every frame that drew from it: the walk fences each frame's kit draws (gfxb_kit_fence_call)
 *    and the backend says which fenced frame the GPU has drawn last (gfxb_kit_done). A slot not free yet: the kart goes
 *    the old way that frame.
 *  - K4, the draws: one box check a load (matrix 1, and matrix 2 for the head's second load) for the whole kart; past
 *    the guard band the kart goes the old way; then a draw a run of one material and cull group straight from the
 *    slot (gfx_split_draw_meshes: no vertices through the split ring), two-load parts by transform2.v.pica
 *    (GFX_MODEL_PROG_MTX2, its second matrix queued once a kart).
 * The old way (kit_fallback) makes the batch records render_mesh would have written and runs them through
 * native_record_body, so whatever the kit declines is drawn exactly as without it. Kit karts draw the same triangles
 * with the same vertices and state in the same order (host frames compared with DKR_KART_MTX2=1, which the kit turns
 * on for the heads it leaves to the old way).
 * DKR_KART_KIT_CHECK (test builds, rule K6): every kit kart's slot is compared with its corners made the old way from
 * the game's vertices, and the plan's lists with the tables ("kart kit" check). =2 is broken on purpose: once a race, a
 * changed kart is drawn from its old slot without the write, which the compare must report.
 */
#define KIT_PLANS 24 // (8 a race on the host: one a racer model and start; taken from the heap with the kit on)
#define KIT_INSTS 32
#define KIT_DEPTH 3
#define KIT_MAX_CORNERS GFX_MAX_BATCH_VERTICES // (the host's model draw converts at most this many)
#define KIT_MAX_TRIS 1024
#define KIT_POOL_BYTES (160 * 1024)

typedef struct KitBatch {
    NativeMesh *mesh;   // Its tables when last looked up
    const Triangle *tris;
    u32 sum;            // Its tables' corner list and triangles (cornerVertex, triCorners, backface) when copied
    u32 at[2];          // Its triangles' first index in the plan's lists, cull group 0 and 1
    u16 n[2];           // Its triangles in each group
    u16 vtxOffset, numVerts, start, numTris;
    u16 firstCorner, numCorners;
    u8 hidden, textured, vtxCol, twoLoad, resGen, part;
} KitBatch;

typedef struct KitPart {
    u8 first, last; // Its batches (the hidden ones between them are in no part)
    u8 twoLoad, vtxCol;
} KitPart;

typedef struct KitPlan {
    const void *model; // NULL: unused
    u64 hidden;
    u32 level, forgets, gen, layout, retry;
    u16 startIndex, numBatches, numParts, numCorners;
    u8 override, ok, twoLoad;
    u32 numIdx, capCorners, capIdx;
    KitBatch batch[PORT_KART_MAX_BATCHES];
    KitPart part[PORT_KART_MAX_BATCHES];
    u16 *src;  // Each corner's game vertex
    u32 *uv;   // Its texture coordinate (TexCoords.texCoords)
    u8 *load;  // 1, or 2 for the second load (matrix 2)
    u16 *idx;  // The parts' lists: corner numbers, group 0's triangles of a part's batches, then group 1's
} KitPlan;

typedef struct KitSlot {
    void *mesh;        // NULL: not made yet
    const Vertex *vtx; // What it holds: the game's buffer, its stamp and the plan's gen
    u32 stamp, gen;
    u32 lastUse;       // The walk frame it was last drawn in (sKitFrame), 0 never
    s16 boxMin[2][3], boxMax[2][3];
    u8 seen[2];        // Its loads with vertices
    u8 valid;
} KitSlot;

typedef struct KitInst {
    const void *inst;  // NULL: unused
    KitPlan *plan;
    u32 level, layout, lastSeen;
    u8 cur;            // The slot written last
    KitSlot slot[KIT_DEPTH];
} KitInst;

enum {
    KIT_DRAWN,   // Karts drawn by the kit
    KIT_WRITES,  // ... of which a slot was written
    KIT_HIDDEN,  // ... of which off the screen
    KIT_OFF,     // The old way: the kit off on the renderer's side
    KIT_STATE,   // ... GPU maths off, not a racer kind, billboard, reference renderer, traced, matrix not 1
    KIT_PLAN,    // ... no plan (tables, too many corners, no room)
    KIT_MTX2,    // ... a head that two-matrix draws decline (lit, 60 Hz picture)
    KIT_MAT,     // ... a material not captured or its texture gone
    KIT_SLOT,    // ... no room in the mesh arena (or no instance entry)
    KIT_BUSY,    // ... no slot free: the GPU hasn't finished the frames that drew all three (raise KIT_DEPTH if many)
    KIT_BAND,    // ... past the guard band
    KIT_BAD,     // Records that don't add up (left out)
    KIT_PLANS_MADE, KIT_UV, KIT_LAYOUT, KIT_CHECKS, KIT_WRONG,
    KIT_STATS
};
static u32 sKitStats[KIT_STATS];
static KitPlan *sKitPlans; // KIT_PLANS of them, from the heap when the kit first draws (none with it off)
static KitInst sKitInsts[KIT_INSTS];
static u8 *sKitPool;
static u32 sKitPoolUsed, sKitLevel = ~0u, sKitFrame, sKitFrameOf = ~0u;
static u32 sKitBreakEpoch = ~0u;
static u32 sKitShown;
static u16 sKitSrc[KIT_MAX_CORNERS];
static u32 sKitUv[KIT_MAX_CORNERS];
static u8 sKitLoad[KIT_MAX_CORNERS];
static u16 sKitIdx[KIT_MAX_TRIS * 3];
static GfxModelVertex sKitVerts[KIT_MAX_CORNERS];

static void *kit_alloc(u32 bytes) {
    void *p;
    bytes = (bytes + 7) & ~7u;
    if (sKitPool == NULL) {
        sKitPool = (u8 *) plat_malloc(KIT_POOL_BYTES);
        if (sKitPool == NULL) {
            return NULL;
        }
    }
    if (sKitPoolUsed + bytes > KIT_POOL_BYTES) {
        return NULL;
    }
    p = sKitPool + sKitPoolUsed;
    sKitPoolUsed += bytes;
    return p;
}

static void kit_inst_free(KitInst *e) {
    s32 k;
    for (k = 0; k < KIT_DEPTH; k++) {
        if (e->slot[k].mesh != NULL) {
            gfx_split_mesh_free(e->slot[k].mesh); // (in order: after the draws that use it; deleted once drawn)
        }
    }
    __builtin_memset(e, 0, sizeof(*e));
}

/* Every plan and slot dropped (another level, the kit turned off). */
static COLD void kit_drop_all(void) {
    s32 i;
    for (i = 0; i < KIT_INSTS; i++) {
        if (sKitInsts[i].inst != NULL) {
            kit_inst_free(&sKitInsts[i]);
        }
    }
    if (sKitPlans != NULL) {
        __builtin_memset(sKitPlans, 0, sizeof(KitPlan) * KIT_PLANS);
    }
    sKitPoolUsed = 0;
    sKitLevel = gPortLevelLoads;
}

static u32 kit_sum(const NativeMesh *m) {
    u32 h = 2166136261u, i;
    for (i = 0; i < m->numCorners; i++) {
        h = (h ^ m->cornerVertex[i]) * 16777619u;
    }
    for (i = 0; i < (u32) m->numTris * 3u; i++) {
        h = (h ^ m->triCorners[i]) * 16777619u;
    }
    for (i = 0; i < m->numTris; i++) {
        h = (h ^ m->backface[i]) * 16777619u;
    }
    return h;
}

/* A batch's tables as the old record would look them up (native_record_body), NULL when it can't use them. */
static inline NativeMesh *kit_find(const KitBatch *b) {
    NativeMesh *m = native_find(b->tris, b->numTris, 0, 1);
    if (m == NULL) {
        m = native_find(b->tris, b->numTris, 0, 1); // The tables were full and have just been emptied
    }
    if (m == NULL || m->maxVertex >= b->numVerts || !m->usable) {
        return NULL;
    }
    return m;
}

/*
 * The plan made (again) from the batches (desc) and their tables: corners and lists into the scratch arrays first,
 * then kept, with the layout counter moved on only if they differ from what the plan held (else the gen counter: the
 * corners' texture coordinates). FALSE if the kart can't be planned.
 */
static COLD NOINLINE s32 kit_plan_make(KitPlan *p, const PortKitBatch *desc, s32 *whyRoom) {
    s32 i, k, grp, tries;
    u32 corners = 0, tris = 0, at, forgets;
    s32 parts = 0, open = FALSE, late = FALSE;
    *whyRoom = FALSE;
    for (tries = 0;; tries++) {
        forgets = sNativeForgets;
        for (i = 0; i < p->numBatches; i++) {
            KitBatch *b = &p->batch[i];
            b->tris = (const Triangle *) desc[i].tris;
            b->vtxOffset = desc[i].vtxOffset;
            b->numVerts = desc[i].numVerts;
            b->start = desc[i].start;
            b->numTris = desc[i].numTris;
            b->hidden = desc[i].hidden;
            b->textured = desc[i].textured;
            b->vtxCol = desc[i].vtxCol;
            b->twoLoad = b->start != b->numVerts;
            b->mesh = NULL;
            if (b->hidden) {
                continue;
            }
            if (b->numVerts == 0 || b->numVerts > MAX_VERTICES || b->numTris == 0 ||
                (b->mesh = kit_find(b)) == NULL) {
                return FALSE;
            }
        }
        if (sNativeForgets == forgets) {
            break; // (else a later lookup emptied the tables: the earlier ones' entries are gone)
        }
        if (tries == 2) {
            return FALSE;
        }
    }
    p->forgets = sNativeForgets;
    p->twoLoad = FALSE;
    for (i = 0; i < p->numBatches; i++) {
        KitBatch *b = &p->batch[i];
        const NativeMesh *m = b->mesh;
        s32 g0 = FALSE, g1 = FALSE;
        if (b->hidden) {
            continue;
        }
        if (corners + m->numCorners > KIT_MAX_CORNERS || tris + m->numTris > KIT_MAX_TRIS) {
            return FALSE;
        }
        b->sum = kit_sum(m);
        b->resGen = m->resGen;
        b->firstCorner = (u16) corners;
        b->numCorners = m->numCorners;
        for (k = 0; k < (s32) m->numCorners; k++) {
            u32 v = m->cornerVertex[k];
            sKitSrc[corners + k] = (u16) (b->vtxOffset + v);
            sKitUv[corners + k] = m->cornerUv[k];
            sKitLoad[corners + k] = b->twoLoad && v >= b->start ? 2 : 1;
        }
        corners += m->numCorners;
        tris += m->numTris;
        p->twoLoad |= b->twoLoad;
        for (k = 0; k < (s32) m->numTris; k++) {
            g0 |= m->backface[k] != 0;
            g1 |= m->backface[k] == 0;
        }
        // Parts: as native_gpu_run's runs (no group 1 triangles before a group 0 one), one load count, one light
        if (open && (p->part[parts - 1].twoLoad != b->twoLoad || p->part[parts - 1].vtxCol != b->vtxCol ||
                     (late && g0))) {
            open = FALSE;
        }
        if (!open) {
            p->part[parts].first = (u8) i;
            p->part[parts].twoLoad = b->twoLoad;
            p->part[parts].vtxCol = b->vtxCol;
            parts++;
            open = TRUE;
            late = FALSE;
        }
        late |= g1;
        p->part[parts - 1].last = (u8) i;
        b->part = (u8) (parts - 1);
    }
    if (corners == 0) {
        return FALSE;
    }
    // The lists, part by part: group 0 of its batches, then group 1
    at = 0;
    for (k = 0; k < parts; k++) {
        for (grp = 0; grp < 2; grp++) {
            for (i = p->part[k].first; i <= p->part[k].last; i++) {
                KitBatch *b = &p->batch[i];
                const NativeMesh *m = b->mesh;
                u32 t;
                if (b->hidden) {
                    continue;
                }
                b->at[grp] = at;
                b->n[grp] = 0;
                for (t = 0; t < m->numTris; t++) {
                    if ((m->backface[t] ? 0 : 1) == grp) {
                        sKitIdx[at] = (u16) (b->firstCorner + m->triCorners[t * 3]);
                        sKitIdx[at + 1] = (u16) (b->firstCorner + m->triCorners[t * 3 + 1]);
                        sKitIdx[at + 2] = (u16) (b->firstCorner + m->triCorners[t * 3 + 2]);
                        at += 3;
                        b->n[grp]++;
                    }
                }
            }
        }
    }
    // Kept: the same layout only moves gen on (the slots are written again), another one also layout (made again)
    if (p->ok && p->numCorners == corners && p->numIdx == at &&
        __builtin_memcmp(p->src, sKitSrc, corners * sizeof(u16)) == 0 &&
        __builtin_memcmp(p->load, sKitLoad, corners) == 0 && __builtin_memcmp(p->idx, sKitIdx, at * sizeof(u16)) == 0) {
        __builtin_memcpy(p->uv, sKitUv, corners * sizeof(u32));
        p->numParts = (u16) parts;
        p->gen++;
        return TRUE;
    }
    if (corners > p->capCorners) {
        p->src = (u16 *) kit_alloc(corners * sizeof(u16));
        p->uv = (u32 *) kit_alloc(corners * sizeof(u32));
        p->load = (u8 *) kit_alloc(corners);
        if (p->src == NULL || p->uv == NULL || p->load == NULL) {
            p->capCorners = 0;
            *whyRoom = TRUE;
            return FALSE;
        }
        p->capCorners = corners;
    }
    if (at > p->capIdx) {
        p->idx = (u16 *) kit_alloc(at * sizeof(u16));
        if (p->idx == NULL) {
            p->capIdx = 0;
            *whyRoom = TRUE;
            return FALSE;
        }
        p->capIdx = at;
    }
    __builtin_memcpy(p->src, sKitSrc, corners * sizeof(u16));
    __builtin_memcpy(p->uv, sKitUv, corners * sizeof(u32));
    __builtin_memcpy(p->load, sKitLoad, corners);
    __builtin_memcpy(p->idx, sKitIdx, at * sizeof(u16));
    p->numCorners = (u16) corners;
    p->numIdx = at;
    p->numParts = (u16) parts;
    p->gen++;
    p->layout++;
    sKitStats[KIT_LAYOUT]++;
    return TRUE;
}

/*
 * This frame's look at the plan's batches (native_find, as each old record did): their tables unchanged, or only
 * their texture coordinates (copied in: gen), or else made again. FALSE when it can't be used this frame.
 */
static inline s32 kit_plan_frame(KitPlan *p, const PortKitBatch *descIn, s32 *whyRoom) {
    s32 i, again = p->forgets != sNativeForgets, uv = FALSE;
    *whyRoom = FALSE;
    for (i = 0; i < p->numBatches && !again; i++) {
        KitBatch *b = &p->batch[i];
        NativeMesh *m;
        if (b->hidden) {
            continue;
        }
        m = kit_find(b);
        if (sNativeForgets != p->forgets) {
            again = TRUE; // (this lookup emptied the tables)
        } else if (m != b->mesh || m->numCorners != b->numCorners || m->numTris != b->numTris) {
            again = TRUE;
        } else if (m->resGen != b->resGen) {
            if (kit_sum(m) != b->sum) {
                again = TRUE;
            } else {
                __builtin_memcpy(&p->uv[b->firstCorner], m->cornerUv, b->numCorners * sizeof(u32));
                b->resGen = m->resGen;
                uv = TRUE;
            }
        }
    }
    if (again) {
        PortKitBatch desc[PORT_KART_MAX_BATCHES];
        if (descIn == NULL) {
            if (!port_kart_kit_describe(p->model, p->startIndex, p->numBatches, p->override, desc)) {
                p->ok = FALSE;
                return FALSE;
            }
            descIn = desc;
        }
        sKitStats[KIT_PLANS_MADE]++;
        if (!kit_plan_make(p, descIn, whyRoom)) {
            p->ok = FALSE;
            p->retry = sKitFrame + 30; // (a cold look at every batch: not every frame)
            return FALSE;
        }
        p->ok = TRUE;
        return TRUE;
    }
    if (uv) {
        p->gen++;
        sKitStats[KIT_UV]++;
    }
    return TRUE;
}

static KitPlan *kit_plan_get(const void *model, u32 start, u32 n, u32 override, u64 hidden, s32 *whyRoom) {
    KitPlan *p = NULL, *free = NULL;
    s32 i;
    *whyRoom = FALSE;
    if (sKitPlans == NULL) {
        sKitPlans = (KitPlan *) plat_malloc(sizeof(KitPlan) * KIT_PLANS);
        if (sKitPlans == NULL) {
            *whyRoom = TRUE;
            return NULL;
        }
        __builtin_memset(sKitPlans, 0, sizeof(KitPlan) * KIT_PLANS);
    }
    for (i = 0; i < KIT_PLANS; i++) {
        KitPlan *q = &sKitPlans[i];
        if (q->model == model && q->startIndex == start && q->numBatches == n && q->override == override &&
            q->hidden == hidden) {
            p = q;
            break;
        }
        if (q->model == NULL && free == NULL) {
            free = q;
        }
    }
    if (p == NULL) {
        PortKitBatch desc[PORT_KART_MAX_BATCHES];
        if (free == NULL) {
            *whyRoom = TRUE;
            return NULL;
        }
        if (!port_kart_kit_describe(model, (s32) start, (s32) n, (s32) override, desc)) {
            return NULL;
        }
        p = free;
        __builtin_memset(p, 0, sizeof(*p));
        p->model = model;
        p->startIndex = (u16) start;
        p->numBatches = (u16) n;
        p->override = (u8) override;
        p->hidden = hidden;
        p->level = gPortLevelLoads;
        for (i = 0; i < (s32) n; i++) {
            // The record's hidden batches are the plan's key: the model's flags as render_mesh saw them
            desc[i].hidden = (hidden >> i) & 1;
        }
        sKitStats[KIT_PLANS_MADE]++;
        if (!kit_plan_make(p, desc, whyRoom)) {
            p->ok = FALSE;
            p->retry = sKitFrame + 30;
            return NULL;
        }
        p->ok = TRUE;
        return p;
    }
    if (!p->ok) {
        PortKitBatch desc[PORT_KART_MAX_BATCHES];
        if ((s32) (sKitFrame - p->retry) < 0 ||
            !port_kart_kit_describe(model, (s32) start, (s32) n, (s32) override, desc)) {
            return NULL;
        }
        for (i = 0; i < (s32) n; i++) {
            desc[i].hidden = (hidden >> i) & 1;
        }
        sKitStats[KIT_PLANS_MADE]++;
        if (!kit_plan_make(p, desc, whyRoom)) {
            p->retry = sKitFrame + 30;
            return NULL;
        }
        p->ok = TRUE;
        return p;
    }
    if (!kit_plan_frame(p, NULL, whyRoom)) {
        return NULL;
    }
    return p;
}

static KitInst *kit_inst_get(const void *inst, KitPlan *plan) {
    KitInst *e = NULL;
    s32 i;
    for (i = 0; i < KIT_INSTS && e == NULL; i++) {
        if (sKitInsts[i].inst == inst && sKitInsts[i].plan == plan) {
            e = &sKitInsts[i];
        }
    }
    if (e == NULL) {
        for (i = 0; i < KIT_INSTS && e == NULL; i++) {
            if (sKitInsts[i].inst == NULL) {
                e = &sKitInsts[i];
            }
        }
        if (e == NULL) {
            // Full: the one drawn longest ago (its meshes go once the GPU has drawn the frames that use them)
            for (i = 0; i < KIT_INSTS; i++) {
                KitInst *q = &sKitInsts[i];
                if (q->lastSeen != sKitFrame && (e == NULL || (s32) (q->lastSeen - e->lastSeen) < 0)) {
                    e = q;
                }
            }
        }
        if (e == NULL) {
            return NULL;
        }
        if (e->inst != NULL) {
            kit_inst_free(e);
        }
        e->inst = inst;
        e->plan = plan;
        e->layout = plan->layout;
    }
    if (e->layout != plan->layout) {
        // The plan was made again with another layout: the slots' corners and lists are made again too
        kit_inst_free(e);
        e->inst = inst;
        e->plan = plan;
        e->layout = plan->layout;
    }
    e->lastSeen = sKitFrame;
    return e;
}

/* The slot's corners from the game's vertices and the plan, and the box of each load from all the drawn batches'
 * vertices (the same box the old records' loops made). */
static void kit_write(const KitPlan *p, const Vertex *vtx, GfxModelVertex *out, KitSlot *s) {
    s32 c, r, i, k;
    for (c = 0; c < (s32) p->numCorners; c++) {
        native_gpu_corner(&out[c], &vtx[p->src[c]], p->uv[c]);
        out[c].one = p->load[c];
    }
    s->seen[0] = s->seen[1] = 0;
    for (r = 0; r < p->numBatches; r++) {
        const KitBatch *b = &p->batch[r];
        const Vertex *v = &vtx[b->vtxOffset];
        if (b->hidden) {
            continue;
        }
        // All the batch's vertices, as the old record's box loop read them (the first load's, then the second's)
        for (i = 0; i < b->numVerts; i++) {
            s32 l = i >= b->start;
            s16 xyz[3] = { v[i].x, v[i].y, v[i].z };
            if (!s->seen[l]) {
                s->seen[l] = 1;
                for (k = 0; k < 3; k++) {
                    s->boxMin[l][k] = s->boxMax[l][k] = xyz[k];
                }
            }
            for (k = 0; k < 3; k++) {
                s->boxMin[l][k] = xyz[k] < s->boxMin[l][k] ? xyz[k] : s->boxMin[l][k];
                s->boxMax[l][k] = xyz[k] > s->boxMax[l][k] ? xyz[k] : s->boxMax[l][k];
            }
        }
    }
}

/*
 * DKR_KART_KIT_CHECK (rule K6): the slot drawn (its memory as the GPU reads it) against the corners made the old way
 * from the game's vertices, and the plan's lists against the batches' tables. A kart whose buffer the game has written
 * (and stamped) again since its record is left out: the walk reads the newer vertices, the slot was made from the
 * record's. TRUE when compared.
 */
static NOINLINE COLD void kit_check(const KitPlan *p, KitSlot *s, const Vertex *vtx, s32 broken) {
    const GfxModelVertex *got = gfxb_mesh_vertices(s->mesh);
    s32 i, c, wrong = FALSE;
    for (c = 0; c < (s32) p->numCorners; c++) {
        GfxModelVertex ref;
        native_gpu_corner(&ref, &vtx[p->src[c]], p->uv[c]);
        ref.one = p->load[c];
        wrong |= __builtin_memcmp(&ref, &got[c], sizeof(ref)) != 0;
    }
    for (i = 0; i < p->numBatches; i++) {
        const KitBatch *b = &p->batch[i];
        const NativeMesh *m = b->mesh;
        u32 t, at[2] = { b->at[0], b->at[1] }, n[2] = { 0, 0 };
        if (b->hidden) {
            continue;
        }
        for (t = 0; t < m->numTris; t++) {
            s32 grp = m->backface[t] ? 0 : 1;
            for (c = 0; c < 3; c++) {
                u32 corner = m->triCorners[t * 3 + c];
                wrong |= p->idx[at[grp] + c] != b->firstCorner + corner;
                // The corner the old way: the batch's vertex (cornerVertex) and texture coordinate
                wrong |= p->src[b->firstCorner + corner] != b->vtxOffset + m->cornerVertex[corner] ||
                         p->uv[b->firstCorner + corner] != m->cornerUv[corner];
            }
            at[grp] += 3;
            n[grp]++;
        }
        wrong |= n[0] != b->n[0] || n[1] != b->n[1];
    }
    sKitStats[KIT_CHECKS]++;
    sKitStats[KIT_WRONG] += (u32) wrong;
    plat_check_report("kart kit", wrong); /* the race's checks_run / checks_wrong (CSV "chk" cells) */
    if (wrong && sKitShown < 5) {
        sKitShown++;
        plat_log("kart kit check: a kart's slot (%d corners, %d parts) differs from its corners made the old way%s",
                 (int) p->numCorners, (int) p->numParts, broken ? " (broken on purpose, DKR_KART_KIT_CHECK=2)" : "");
    }
}

/* The slot to draw from: the current one when it holds these vertices, else the next free one written now. NULL: none
 * free (or no room for a new one): the old way this frame. */
static KitSlot *kit_slot(KitInst *e, const KitPlan *p, const Vertex *vtx, u32 stamp, s32 *written, s32 *broken,
                         s32 *whyRoom) {
    KitSlot *s = &e->slot[e->cur];
    u32 done;
    s32 k;
    *written = *broken = *whyRoom = FALSE;
    if (s->valid && stamp != 0 && s->vtx == vtx && s->stamp == stamp && s->gen == p->gen) {
        return s;
    }
    if (PLAT_DEBUG_TOOLS && sKartKitCheck == 2 && s->valid && s->gen == p->gen && sKitBreakEpoch != plat_checks_epoch()) {
        // Rule K6's break, once a race: a changed kart drawn from its old slot without the write. Only one whose
        // corners really differ (a new stamp can hold the same vertices), so the check has something to find.
        s32 c, differ = FALSE;
        const GfxModelVertex *got = gfxb_mesh_vertices(s->mesh);
        for (c = 0; c < (s32) p->numCorners && !differ; c++) {
            GfxModelVertex ref;
            native_gpu_corner(&ref, &vtx[p->src[c]], p->uv[c]);
            ref.one = p->load[c];
            differ = __builtin_memcmp(&ref, &got[c], sizeof(ref)) != 0;
        }
        if (differ) {
            sKitBreakEpoch = plat_checks_epoch();
            *broken = TRUE;
            return s;
        }
    }
    done = gfxb_kit_done();
    for (k = 1; k <= KIT_DEPTH; k++) {
        u32 at = (e->cur + (u32) k) % KIT_DEPTH;
        KitSlot *t = &e->slot[at];
        if (t->mesh == NULL) {
            // Made now (in the mesh arena), with this frame's corners
            kit_write(p, vtx, sKitVerts, t);
            t->mesh = gfxb_mesh_create(sKitVerts, (int) p->numCorners, p->idx, (int) p->numIdx);
            if (t->mesh == NULL) {
                *whyRoom = TRUE;
                return NULL;
            }
        } else if (t->lastUse != 0 && (s32) (done - t->lastUse) < 0) {
            continue; // The GPU may still draw a frame that uses it
        } else {
            kit_write(p, vtx, gfxb_mesh_vertices(t->mesh), t);
            gfxb_mesh_written(t->mesh, 0, (int) p->numCorners);
        }
        t->vtx = vtx;
        t->stamp = stamp;
        t->gen = p->gen;
        t->valid = TRUE;
        e->cur = (u8) at;
        *written = TRUE;
        return t;
    }
    return NULL;
}

/* P84 s7 #2: the kart's call queued, with only the room its draws took (remote_end makes it here when it isn't). */
static NOINLINE COLD void kit_chunk_end(GfxKartHead *chunk) {
    if (sRemoteNowFn == NULL) {
        gfx_split_call_commit_shrink(chunk, sizeof(GfxKartHead) + (u32) chunk->numDraws * sizeof(GfxKartDraw));
        return;
    }
    remote_end(chunk);
}

/* The kart through the kit: 0 when drawn (or wholly off the screen), else why not (KIT_*: the old way). */
static s32 kit_draw(const void *model, const Vertex *vtx, const void *inst, u32 info, const float light[4],
                    const u16 *ids) {
    u32 start = info & 0xFF, n = (info >> 8) & 0xFF, override = (info >> 16) & 1, lit = (info >> 17) & 1;
    u32 stamp = port_kart_stamp_now(inst, vtx); // (the buffer as the walk reads it now, as the old records did)
    // The count is read before the vertices (the game writes them, then bumps it): a torn read is rewritten next walk.
    // Kept in that order when LTO inlines the read (the ARM11 runs in order: no hardware barrier needed).
    __asm__ volatile("" ::: "memory");
    u64 hidden = 0;
    KitPlan *p;
    KitInst *e;
    KitSlot *s;
    GfxModelParams params, second;
    s32 i, k, grp, verdict[2], whyRoom, written, broken, anyWant = FALSE, maxVerts = 0, tris = 0, verts = 0;
    u8 frontCull = g.vpScale[0] < 0.0f ? 2 : 1, lightWas = sLightOn;
    u32 ws;
    GfxKartHead *chunk = NULL; // P84 s7 #2 (DKR_KART_CHUNK): the kart's draws as one call
    u32 chunkBytes = 0;        // ... the room it reserves (0: the draws one by one)

    if (!sKartKit) {
        return KIT_OFF;
    }
    if (!sNativeGpuSwitch || !sGpuTransform || sDrawKind != PORT_DRAW_RACERS || g.billboard || REF_ACTIVE() ||
        UNLIKELY(sTracing) || g.curMatrix != 1 || inst == NULL) {
        return KIT_STATE;
    }
    for (i = 0; i < (s32) n; i++) {
        hidden |= (u64) (ids[i] == 0xFFFF) << i;
    }
    ws = walk_step(WS_KART_SETUP);
    p = kit_plan_get(model, start, n, override, hidden, &whyRoom);
    if (p == NULL) {
        walk_step(ws);
        return KIT_PLAN;
    }
    if (p->twoLoad && (lit || sIkeyOn || !gfxb_model_mtx2_ok())) {
        walk_step(ws);
        return KIT_MTX2;
    }
    for (i = 0; i < (s32) n; i++) {
        NMat *mat;
        if (p->batch[i].hidden) {
            continue;
        }
        mat = &sNMats[ids[i] & (NMAT_MAX - 1)];
        if (!mat->valid || !nmat_textures_ok(mat)) {
            walk_step(ws);
            return KIT_MAT; // (the old way drops it and asks the game for the capture again)
        }
        maxVerts = p->batch[i].numVerts > maxVerts ? p->batch[i].numVerts : maxVerts;
        tris += p->batch[i].numTris;
        verts += p->batch[i].numVerts;
        anyWant |= lit && !p->batch[i].vtxCol;
    }
    e = kit_inst_get(inst, p);
    if (e == NULL) {
        walk_step(ws);
        return KIT_SLOT;
    }
    walk_step(WS_KART_LOOPS);
    s = kit_slot(e, p, vtx, stamp, &written, &broken, &whyRoom);
    if (s == NULL) {
        walk_step(ws);
        return whyRoom ? KIT_SLOT : KIT_BUSY;
    }
    if (UNLIKELY(sKartKitCheck)) {
        kit_check(p, s, vtx, broken);
    }
    walk_step(WS_KART_SETUP);
    model_params_matrix(g.matrices[1], &params);
    verdict[0] = s->seen[0] ? gfxb_model_check(params.mtx, s->boxMin[0], s->boxMax[0]) : GFX_MODEL_HIDDEN;
    verdict[1] = GFX_MODEL_HIDDEN;
    if (s->seen[1]) {
        model_params_matrix(g.matrices[2], &second);
        verdict[1] = gfxb_model_check(second.mtx, s->boxMin[1], s->boxMax[1]);
    }
    if (verdict[0] == GFX_MODEL_CPU || verdict[1] == GFX_MODEL_CPU) {
        walk_step(ws);
        return KIT_BAND; // (a slot written stays good: the GPU was done with it)
    }
    // What the old records leave behind them, drawn or not (native_record_body)
    if (sAnyPending) {
        forget_slots(0, maxVerts);
    }
    g.vertexIndex = 0;
    g.flatVerts &= ~(((maxVerts >= 64) ? ~0ULL : ((1ULL << maxVerts) - 1)));
    sObjTris[sDrawObj] += (unsigned long) tris;
    sNDrawStats[0] += (unsigned long) (p->numBatches - __builtin_popcountll(hidden));
    if (anyWant) {
        __builtin_memcpy(sLight, light, sizeof(sLight));
    }
    sKitStats[KIT_DRAWN]++;
    gPlatCounters[PLAT_COUNTER_KIT_KARTS]++; // (Never cleared: port_autorun.c takes a race's difference)
    sKitStats[KIT_WRITES] += (u32) written;
    if (verdict[0] == GFX_MODEL_HIDDEN && verdict[1] == GFX_MODEL_HIDDEN) {
        sKitStats[KIT_HIDDEN]++;
        sNGpuStats[1]++;
        sLightOn = anyWant ? FALSE : lightWas;
        walk_step(ws);
        return 0;
    }
    walk_step(WS_KART_QUEUE);
    if (sKartChunk) {
        // P84 s7 #2: the kart's draws as one call (at most two a visible batch: a run per cull group), reserved at its
        // first draw, after what the CPU path left waiting is flushed (no other queued record may come in between)
        u32 most = 0;
        for (i = 0; i < (s32) n; i++) {
            most += p->batch[i].hidden ? 0 : 2;
        }
        chunkBytes = most <= GFX_KART_MAX_DRAWS ? sizeof(GfxKartHead) + most * sizeof(GfxKartDraw) : 0;
    }
    if (chunkBytes == 0 && p->twoLoad && s->seen[1]) {
        // The head's matrix, once for the kart's two-load draws (as native_gpu_draw2 queues it a batch)
        float *m2 = (float *) remote_begin(gfxb_model_mtx2_call, sizeof(float) * 16);
        if (m2 == NULL) {
            sLightOn = lightWas;
            walk_step(ws);
            return KIT_MTX2; // (nothing drawn yet)
        }
        __builtin_memcpy(m2, second.mtx, sizeof(float) * 16);
        remote_end(m2);
    }
    for (k = 0; k < p->numParts; k++) {
        const KitPart *pt = &p->part[k];
        s32 first = pt->first;
        while (first <= pt->last) {
            // A run: the part's next batches of one material (ids change from frame to frame: animated textures)
            s32 last = first, b0;
            u32 id;
            NMat *mat;
            GfxDrawState state;
            GfxModelParams prm;
            if (p->batch[first].hidden) {
                first++;
                continue;
            }
            id = ids[first];
            for (i = first + 1; i <= pt->last; i++) {
                if (p->batch[i].hidden) {
                    continue;
                }
                if (ids[i] != id || p->batch[i].textured != p->batch[first].textured) {
                    break;
                }
                last = i;
            }
            mat = &sNMats[id & (NMAT_MAX - 1)];
            prm = params;
            sLightOn = lit && !pt->vtxCol;
            native_gpu_params(mat, p->batch[first].textured, &state, &prm);
            if (pt->twoLoad || (sKartOneProg && p->twoLoad && s->seen[1])) {
                // DKR_KART_ONE_PROG (P84 s7 #2): the kart's one-load batches too, so the backend binds the two-matrix
                // program once a kart, not at every change between batch kinds (~10 a kart). Their vertices' w is 1, so
                // transform2.v.pica gives transform.v.pica's result bit for bit (pica_sim.py check_mtx2, picks 1 and 2)
                prm.pad[1] = GFX_MODEL_PROG_MTX2;
            }
            if (UNLIKELY(chunk != NULL) && (sBatchCount > 0 || sModelCount > 0 || sMeshPartCount > 0 ||
                                            (sOpaquePending && !opaque_sortable(&state)))) {
                kit_chunk_end(chunk); // (not seen: a flush is only ever needed before the first draw) the rest one by one
                chunk = NULL;
                chunkBytes = 0;
            }
            if (sBatchCount > 0 || sModelCount > 0 || sMeshPartCount > 0) {
                flush_batch(); // What the CPU path left waiting came first
            }
            if (!opaque_sortable(&state)) {
                OPAQUE_FLUSH(); // Its order matters: after the held opaque draws, as the CPU path would be
            }
            if (chunkBytes != 0 && chunk == NULL) {
                chunk = (GfxKartHead *) remote_begin(gfxb_draw_kart_call, chunkBytes);
                if (chunk == NULL) {
                    chunkBytes = 0;
                    if (p->twoLoad && s->seen[1]) {
                        // The second matrix the old way (nothing drawn yet)
                        float *m2 = (float *) remote_begin(gfxb_model_mtx2_call, sizeof(float) * 16);
                        if (m2 == NULL) {
                            sLightOn = lightWas;
                            walk_step(ws);
                            return KIT_MTX2;
                        }
                        __builtin_memcpy(m2, second.mtx, sizeof(float) * 16);
                        remote_end(m2);
                    }
                } else {
                    chunk->numDraws = 0;
                    chunk->hasMtx2 = p->twoLoad && s->seen[1];
                    if (chunk->hasMtx2) {
                        __builtin_memcpy(chunk->mtx2, second.mtx, sizeof(float) * 16);
                    }
                }
            }
            b0 = first;
            for (grp = 0; grp < 2; grp++) {
                u32 cnt = 0;
                GfxMeshPart mp;
                for (i = b0; i <= last; i++) {
                    cnt += p->batch[i].hidden ? 0 : p->batch[i].n[grp];
                }
                if (cnt == 0) {
                    continue;
                }
                state.cullMode = grp == 0 ? 0 : frontCull;
                mp.mesh = s->mesh;
                mp.firstIndex = (int) p->batch[b0].at[grp];
                mp.numTriangles = (int) cnt;
                if (chunk != NULL) {
                    GfxKartDraw *kd = (GfxKartDraw *) (chunk + 1) + chunk->numDraws++;
                    kd->state = state;
                    kd->params = prm;
                    kd->part = mp;
                } else {
                    gfx_split_draw_meshes(&state, &prm, &mp, 1);
                }
                prof_count(PROF_TRIANGLES, cnt);
                prof_count(PROF_DRAWS, 1);
                sMix.kinds[sDrawKind].draws++;
                sMix.kinds[sDrawKind].tris += (unsigned long) cnt;
            }
            sNGpuStats[0]++;
            first = last + 1;
        }
    }
    if (chunk != NULL) {
        kit_chunk_end(chunk);
    }
    sMix.kinds[sDrawKind].verts += (unsigned long) verts;
    sLightOn = anyWant ? FALSE : lightWas;
    sTriStateValid = FALSE;
    // This frame draws from the slot: not written again before the GPU has drawn it
    s->lastUse = sKitFrame;
    {
        u32 *f = (u32 *) remote_begin(gfxb_kit_fence_call, sizeof(u32));
        if (f != NULL) {
            *f = sKitFrame;
            remote_end(f);
        }
    }
    walk_step(ws);
    return 0;
}

/* The old way: the batch records render_mesh would have written (with their light tags), run as the walk runs them. */
static NOINLINE COLD void kit_fallback(const void *model, const Vertex *vtx, u32 info, const float light[4],
                                  const u16 *ids, const s32 flat) {
    u32 start = info & 0xFF, n = (info >> 8) & 0xFF, override = (info >> 16) & 1, lit = (info >> 17) & 1;
    u32 stampBits = info & ~((1u << PORT_KART_STAMP_SHIFT) - 1);
    PortKitBatch desc[PORT_KART_MAX_BATCHES];
    s32 i, lightOn = FALSE;
    Gfx rec[3];
    if (!port_kart_kit_describe(model, (s32) start, (s32) n, (s32) override, desc)) {
        sKitStats[KIT_BAD]++;
        return;
    }
    for (i = 0; i < (s32) n; i++) {
        s32 want;
        if (ids[i] == 0xFFFF) {
            continue; // Hidden: render_mesh records nothing for it
        }
        want = lit && !desc[i].vtxCol;
        if (want && !lightOn) {
            __builtin_memcpy(sLight, light, sizeof(sLight));
            sLightOn = TRUE;
            lightOn = TRUE;
        } else if (!want && lightOn) {
            sLightOn = FALSE;
            lightOn = FALSE;
        }
        rec[0].words.w0 = (u32) G_NOOP << 24;
        rec[0].words.w1 = PORT_NDRAW_TAG | ids[i];
        rec[1].words.w0 = (u32) (uintptr_t) (vtx + desc[i].vtxOffset);
        rec[1].words.w1 = (u32) (uintptr_t) desc[i].tris;
        rec[2].words.w0 = (u32) desc[i].numVerts | ((u32) (u8) desc[i].start << 8) | ((u32) desc[i].textured << 16) |
                          stampBits;
        rec[2].words.w1 = desc[i].numTris;
        if (flat) {
            native_record_flat(&rec[1], 2, ids[i]);
        } else {
            native_record(&rec[1], 2, ids[i]);
        }
    }
    if (lightOn) {
        sLightOn = FALSE;
    }
}

/* PORT_KART_TAG | words: dl is the record's first data word. Returns the words it used. */
static NOINLINE s32 kart_kit_record(const Gfx *dl, s32 remaining, u32 words, const s32 flat) {
    const void *model, *inst;
    const Vertex *vtx;
    u32 info, n, lit, i;
    float light[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
    u16 ids[PORT_KART_MAX_BATCHES + 4];
    const Gfx *at;
    s32 why;
    if ((s32) words > remaining || words < 2) {
        sKitStats[KIT_BAD]++;
        return remaining < (s32) words ? remaining : (s32) words;
    }
    if (sKitLevel != gPortLevelLoads) {
        kit_drop_all(); // Another level: its models and instances are new
    }
    if (sKitFrameOf != (u32) sFrameCount) {
        sKitFrameOf = (u32) sFrameCount;
        sKitFrame++; // (never 0: the fences' numbers)
    }
    model = seg_addr(dl[0].words.w0);
    vtx = (const Vertex *) seg_addr(dl[0].words.w1);
    info = dl[1].words.w0;
    inst = seg_addr(dl[1].words.w1);
    n = (info >> 8) & 0xFF;
    lit = (info >> 17) & 1;
    if (n > PORT_KART_MAX_BATCHES || words != 2 + lit * 2 + (n + 3) / 4) {
        sKitStats[KIT_BAD]++;
        return (s32) words;
    }
    at = dl + 2;
    if (lit) {
        __builtin_memcpy(&light[0], &at[0].words.w0, 4);
        __builtin_memcpy(&light[1], &at[0].words.w1, 4);
        __builtin_memcpy(&light[2], &at[1].words.w0, 4);
        __builtin_memcpy(&light[3], &at[1].words.w1, 4);
        at += 2;
    }
    for (i = 0; i < n; i += 4) {
        const Gfx *w = &at[i / 4];
        ids[i] = (u16) w->words.w0;
        ids[i + 1] = (u16) (w->words.w0 >> 16);
        ids[i + 2] = (u16) w->words.w1;
        ids[i + 3] = (u16) (w->words.w1 >> 16);
    }
    why = kit_draw(model, vtx, inst, info, light, ids);
    if (why != 0) {
        sKitStats[why]++;
        kit_fallback(model, vtx, info, light, ids, flat);
    }
    return (s32) words;
}

static COLD void kit_log(void) {
    u32 karts = sKitStats[KIT_DRAWN], old = 0, k;
    for (k = KIT_OFF; k <= KIT_BAND; k++) {
        old += sKitStats[k];
    }
    if (karts + old == 0 && !sKartKit) {
        return;
    }
    plat_log("kart kit (DKR_KART_KIT %d): %u karts drawn by the kit (%u slot writes, %u off the screen), %u the old way "
             "(%u kit off, %u state, %u no plan, %u two-matrix declined, %u material, %u no room, %u no slot free, "
             "%u guard band); "
             "%u plans made, %u texture coordinate updates, %u layouts; %u KB of plans; %u bad records",
             (int) sKartKit, (unsigned) karts, (unsigned) sKitStats[KIT_WRITES], (unsigned) sKitStats[KIT_HIDDEN],
             (unsigned) old, (unsigned) sKitStats[KIT_OFF], (unsigned) sKitStats[KIT_STATE],
             (unsigned) sKitStats[KIT_PLAN], (unsigned) sKitStats[KIT_MTX2], (unsigned) sKitStats[KIT_MAT],
             (unsigned) sKitStats[KIT_SLOT], (unsigned) sKitStats[KIT_BUSY], (unsigned) sKitStats[KIT_BAND], (unsigned) sKitStats[KIT_PLANS_MADE],
             (unsigned) sKitStats[KIT_UV], (unsigned) sKitStats[KIT_LAYOUT], (unsigned) (sKitPoolUsed / 1024),
             (unsigned) sKitStats[KIT_BAD]);
    if (sKartKitCheck) {
        plat_log("kart kit check: %u karts compared, %u wrong%s", (unsigned) sKitStats[KIT_CHECKS],
                 (unsigned) sKitStats[KIT_WRONG], sKartKitCheck == 2 ? " (broken on purpose)" : "");
    }
    __builtin_memset(sKitStats, 0, sizeof(sKitStats));
}
