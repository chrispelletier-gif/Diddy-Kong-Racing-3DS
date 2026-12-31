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
 * DKR_KIT_CHECK_LATE (test builds, default 1): a kart whose corners differ while the game is shading its buffer, or has
 * stamped it since the walk read the stamp, is left out and counted apart (kit_check). 0 counts it as wrong, as before.
 * DKR_KART_KIT_CHECK=4 (rule K6) acts such a write out once a race: left out with the rule on, wrong with it off.
 */
_Static_assert(NATIVE_KIT_PLANS == 24 && PORT_KART_MAX_BATCHES <= 64, "sKitDirty: a u64 a plan");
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
    u8 run;             // P86: its page run (KIT_NO_RUN: not drawn from the page)
    u8 phase;           // P91: the frame in 64 its tables are compared anyway (native_hit), kept with the plan's look
} KitBatch;

/* P86 kart page: a run of batches drawn from the page as one draw a cull group. */
#define KIT_NO_RUN 0xFF
typedef struct KitRun {
    u8 first, last;
    u16 n[2];  // Its triangles, cull group 0 and 1
    u32 at[2]; // ... and their first index in the plan's lists (after the batches' own)
} KitRun;
struct KitPage;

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
    // P86 kart page (DKR_KART_PAGE, below)
    struct KitPage *page; // NULL: not made
    u64 unpaged;          // Batches not drawn from the page (for good: a texture or coordinates it doesn't hold)
    u32 *puv;             // Each corner's texture coordinate as drawn: the page's for a paged batch, else uv's
    // What the last full look saw (kit_page_pass)
    u32 pageGen, pageLayout, pageMatEpoch, pageMatSum, pageTexEpoch, pageFrame;
    u32 numPageIdx;       // The runs' lists, after numIdx in idx
    u32 sumTris, sumVerts;
    u16 maxVerts;
    u16 pageIds[PORT_KART_MAX_BATCHES];
    u8 pageOn, pageTried, pageDead, numRuns;
    // P91 (DKR_KIT_FAST bit 1): a look at every batch stands (kit_plan_frame), from when sNativeKitGen and sTrisValid
    // were lookGen and lookValid; since then only the batches in sKitDirty need a look
    u8 lookOk;
    u32 lookGen, lookValid;
    u64 lookDue;          // The frames in 64 on which one of its batches is compared anyway (KitBatch.phase)
    KitRun run[PORT_KART_MAX_BATCHES];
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
    KIT_LATE,        // DKR_KIT_CHECK_LATE: karts left out of the check (the game wrote their buffer during the compare)
    KIT_PAGED,       // P86: karts drawn with a page
    KIT_PAGE_DRAWS,  // ... their draws from the page
    KIT_PAGE_OWN,    // ... and their other draws (batches the page doesn't hold)
    KIT_PAGE_LOOKS,  // ... full looks (kit_page_pass)
    KIT_PAGE_STAMPS, // ... and looks at the textures only (kit_page_stamp)
    KIT_PAGE_MADE, KIT_PAGE_RECTS_MADE, KIT_PAGE_LEFT, // Pages made, their rectangles, batches left out of one
    KIT_PAGE_CHECKS, KIT_PAGE_WRONG,
    KIT_PAGE_GIVEN,  // DKR_KIT_PAGE_GIVE: pages whose texels were given back before the next page took memory
    KIT_PAGE_HELD,   // ... and looks at a page whose texels are kept: its upload found no memory yet
    KIT_GIVE_CHECKS, KIT_GIVE_WRONG,
    KIT_LOOKS_KEPT,  // P91: karts whose batches weren't looked up (the kept look stood)
    KIT_LOOKS_PART,  // ... and those with only the batches due their 64th-frame compare
    KIT_FAST_CHECKS, KIT_FAST_WRONG,
    KIT_STATS
};
static u32 sKitStats[KIT_STATS];
static KitPlan *sKitPlans; // KIT_PLANS of them, from the heap when the kit first draws (none with it off)
static KitInst sKitInsts[KIT_INSTS];
static u8 *sKitPool;
static u32 sKitPoolUsed, sKitLevel = ~0u, sKitFrame, sKitFrameOf = ~0u;
#define KIT_BREAK_EVERY 16u // DKR_KART_KIT_CHECK 2: one rewrite in 16 drawn from the old slot (rule K6)
static u32 sKitBreakCount;
static u32 sKitBoxBreak; // DKR_KIT_FAST_CHECK 2: one fast box in KIT_BREAK_EVERY wrong on purpose
static u32 sKitShown;
static u32 sKitActEpoch = ~0u; // DKR_KART_KIT_CHECK 4 acts a game write out once a race (plat_checks_epoch)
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

static void kit_page_free(struct KitPage *pg);
static void kit_async_drop(s32 i);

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
        for (i = 0; i < KIT_PLANS; i++) {
            if (sKitPlans[i].page != NULL) {
                kit_page_free(sKitPlans[i].page);
            }
            kit_async_drop(i);
        }
        __builtin_memset(sKitPlans, 0, sizeof(KitPlan) * KIT_PLANS);
    }
    sKitPoolUsed = 0;
    sKitLevel = gPortLevelLoads;
}

static void kit_fast_report(s32 wrong, const char *what);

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
    p->lookOk = FALSE; // P91: the next frame's look is at every batch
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
        p->puv = sKartPage ? (u32 *) kit_alloc(corners * sizeof(u32)) : NULL;
        if (p->src == NULL || p->uv == NULL || p->load == NULL || (sKartPage && p->puv == NULL)) {
            p->capCorners = 0;
            *whyRoom = TRUE;
            return FALSE;
        }
        p->capCorners = corners;
    }
    if (at > p->capIdx) {
        // (P86: with room after them for the page runs' lists, at most every triangle twice)
        p->idx = (u16 *) kit_alloc(at * (sKartPage ? 3 : 1) * sizeof(u16));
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
    p->numPageIdx = 0; // (P86: the runs' lists are made again by the next full look: pageLayout)
    p->pageOn = FALSE;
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
    s32 i, again = p->forgets != sNativeForgets, uv = FALSE, uvPaged = FALSE;
    // P91 (DKR_KIT_FAST bit 1): the look kept: only the batches the game or a lookup changed since (sKitDirty) and
    // those due their 64th-frame compare (native_hit) are looked up. kept 2: none of them this frame.
    s32 kept = 0, keptWrong = FALSE;
    const u32 phase = (u32) sFrameCount & 63u, plan = (u32) (p - sKitPlans);
    const u32 gen = sNativeKitGen;
    u64 need = ~0ull, looked = 0;
    *whyRoom = FALSE;
    if ((sKitFast & 2) && !again && p->lookOk && p->lookGen == gen && p->lookValid == sTrisValid) {
        need = sKitDirty[plan];
        if ((p->lookDue >> phase) & 1) {
            for (i = 0; i < p->numBatches; i++) {
                need |= (u64) (p->batch[i].phase == phase) << i;
            }
        }
        kept = need != 0 ? 1 : 2;
        sKitStats[kept == 2 ? KIT_LOOKS_KEPT : KIT_LOOKS_PART]++;
        if (kept == 2 && !sKitFastCheck) {
            return TRUE;
        }
    }
    for (i = 0; i < p->numBatches && !again; i++) {
        KitBatch *b = &p->batch[i];
        NativeMesh *m;
        s32 left = !((need >> i) & 1); // (looked at all the same when the check is on)
        if (b->hidden || (left && !sKitFastCheck)) {
            continue;
        }
        looked |= 1ull << i;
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
                if (p->pageOn && ((p->unpaged >> i) & 1)) {
                    // P86: a batch the page doesn't hold (a scrolled texture): its coordinates as they are
                    __builtin_memcpy(&p->puv[b->firstCorner], m->cornerUv, b->numCorners * sizeof(u32));
                } else {
                    uvPaged = TRUE;
                }
                uv = TRUE;
            }
            keptWrong |= left;
        }
        keptWrong |= left && again;
    }
    if (UNLIKELY(sKitFastCheck) && kept) {
        // DKR_KIT_FAST_CHECK: the batches the kept look left out, looked up as ever, must be as the plan holds them
        kit_fast_report(keptWrong, "a kept look missed a batch's change");
    }
    if (!again && (sKitFast & 2)) {
        if (kept) {
            // Looked up batches are in the plan as they are now (what their own lookups changed too). A lookup
            // that moved the shared count changed tables other batches hold: every batch again next frame.
            sKitDirty[plan] &= ~looked;
            p->lookOk = (u8) (sNativeKitGen == gen);
        } else {
            u64 due = 0;
            for (i = 0; i < p->numBatches; i++) {
                KitBatch *b = &p->batch[i];
                NativeMesh *m = b->mesh;
                if (b->hidden) {
                    b->phase = 0xFF;
                    continue;
                }
                // native_hit compares an entry's triangles anyway when (frame + its number) & 63 is 0
                b->phase = (u8) ((64u - ((u32) (m - sNativeMeshes) & 63u)) & 63u);
                due |= 1ull << b->phase;
                if (m->kit != plan + 1 || m->kitBatch != i) {
                    m->kit = m->kit == 0 ? (u8) (plan + 1) : NATIVE_KIT_SHARED;
                    m->kitBatch = (u8) i;
                }
            }
            p->lookDue = due;
            p->lookGen = sNativeKitGen;
            p->lookValid = sTrisValid;
            sKitDirty[plan] = 0;
            p->lookOk = TRUE;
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
        if (!uvPaged && p->pageGen == p->gen) {
            p->pageGen++; // (the page's look still stands)
        }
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

/* DKR_KIT_FAST_CHECK's verdicts ("kit fast" check): a kart's kept look or a slot's box against the old way. */
static u32 sKitFastShown;
static NOINLINE COLD void kit_fast_report(s32 wrong, const char *what) {
    sKitStats[KIT_FAST_CHECKS]++;
    sKitStats[KIT_FAST_WRONG] += (u32) (wrong != 0);
    plat_check_report("kit fast", wrong != 0);
    if (wrong && sKitFastShown < 5) {
        sKitFastShown++;
        plat_log("kit fast check: %s%s", what, sKitFastCheck == 2 ? " (broken on purpose, DKR_KIT_FAST_CHECK=2)" : "");
    }
}

/* The box of each load from all the drawn batches' vertices (the same box the old records' loops made). */
static void kit_box(const KitPlan *p, const Vertex *vtx, KitSlot *s) {
    s32 r, i, k;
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

/* P91 (DKR_KIT_FAST bit 0): n vertices into a box held in registers (box: min x, y, z, then max). */
static inline void kit_box_span(const Vertex *v, s32 n, s32 box[6]) {
    s32 x0 = box[0], y0 = box[1], z0 = box[2], x1 = box[3], y1 = box[4], z1 = box[5];
    const Vertex *end = v + n;
    for (; v != end; v++) {
        s32 x = v->x, y = v->y, z = v->z;
        x0 = x < x0 ? x : x0;
        x1 = x > x1 ? x : x1;
        y0 = y < y0 ? y : y0;
        y1 = y > y1 ? y : y1;
        z0 = z < z0 ? z : z0;
        z1 = z > z1 ? z : z1;
    }
    box[0] = x0, box[1] = y0, box[2] = z0, box[3] = x1, box[4] = y1, box[5] = z1;
}

/* kit_box's boxes without a load and a store for every vertex and axis: a batch's first load's vertices, then its
 * second's, each a loop with the box in registers. A load without vertices keeps the box it had (as kit_box). */
static void kit_box_fast(const KitPlan *p, const Vertex *vtx, KitSlot *s) {
    s32 box[2][6] = { { 32767, 32767, 32767, -32768, -32768, -32768 },
                      { 32767, 32767, 32767, -32768, -32768, -32768 } };
    s32 r, l, k, seen0 = 0, seen1 = 0;
    for (r = 0; r < p->numBatches; r++) {
        const KitBatch *b = &p->batch[r];
        const Vertex *v = &vtx[b->vtxOffset];
        s32 n = b->numVerts, n0 = b->start < n ? b->start : n;
        if (b->hidden) {
            continue;
        }
        if (n0 > 0) {
            kit_box_span(v, n0, box[0]);
            seen0 = 1;
        }
        if (n > n0) {
            kit_box_span(v + n0, n - n0, box[1]);
            seen1 = 1;
        }
    }
    if (UNLIKELY(sKitFastCheck == 2) && (++sKitBoxBreak % KIT_BREAK_EVERY) == 0) {
        box[0][4] = box[0][1]; // Rule K6: the first load's box as flat as its lowest vertex
    }
    s->seen[0] = (u8) seen0;
    s->seen[1] = (u8) seen1;
    for (l = 0; l < 2; l++) {
        if (l == 0 ? seen0 : seen1) {
            for (k = 0; k < 3; k++) {
                s->boxMin[l][k] = (s16) box[l][k];
                s->boxMax[l][k] = (s16) box[l][k + 3];
            }
        }
    }
}

/* DKR_KIT_FAST_CHECK: the slot's boxes (kit_box_fast) against kit_box's. */
static NOINLINE COLD void kit_box_check(const KitPlan *p, const Vertex *vtx, const KitSlot *s) {
    KitSlot ref = *s; // (a load without vertices keeps what it held either way)
    s32 l, wrong;
    kit_box(p, vtx, &ref);
    wrong = ref.seen[0] != s->seen[0] || ref.seen[1] != s->seen[1];
    for (l = 0; l < 2; l++) {
        wrong |= __builtin_memcmp(ref.boxMin[l], s->boxMin[l], sizeof(ref.boxMin[l])) != 0 ||
                 __builtin_memcmp(ref.boxMax[l], s->boxMax[l], sizeof(ref.boxMax[l])) != 0;
    }
    kit_fast_report(wrong, "a slot's box differs from the old loop's");
}

/* The slot's corners from the game's vertices and the plan, and the box of each load from all the drawn batches'
 * vertices (kit_box). */
static void kit_write(const KitPlan *p, const Vertex *vtx, GfxModelVertex *out, KitSlot *s) {
    s32 c;
    const u32 *uvs = p->pageOn ? p->puv : p->uv; // (P86: the page's coordinates for its batches)
    for (c = 0; c < (s32) p->numCorners; c++) {
        native_gpu_corner(&out[c], &vtx[p->src[c]], uvs[c]);
        out[c].one = p->load[c];
    }
    if (sKitFast & 1) {
        kit_box_fast(p, vtx, s);
        if (UNLIKELY(sKitFastCheck)) {
            kit_box_check(p, vtx, s);
        }
        return;
    }
    kit_box(p, vtx, s);
}

/*
 * DKR_KART_KIT_CHECK (rule K6): the slot drawn (its memory as the GPU reads it) against the corners made the old way
 * from the game's vertices, and the plan's lists against the batches' tables.
 * The compare reads the game's buffer a second time, after the slot's copy (or, for a slot kept, after the walk read
 * its stamp). The game's next update can shade that buffer in place in between when the walk runs late (a race's first
 * frames, a loaded PC): the slot then holds what the walk read and the buffer something newer, which is not a slot
 * gone wrong (the next walk sees the new stamp and writes the slot again; the old way reads the buffer once too). So
 * a kart whose corners differ while the game is in that update (port_kit_writing) or whose stamp has moved since the
 * walk read it (stamp) is left out and counted apart (DKR_KIT_CHECK_LATE; found as "2 wrong" in a CI run, 2026-12-17).
 * The order matters: the update marks the instance, writes, stamps, unmarks; here the mark is read before the stamp.
 */
static NOINLINE COLD void kit_check(const KitPlan *p, KitSlot *s, const Vertex *vtx, s32 broken, const void *inst,
                                    u32 stamp) {
    const GfxModelVertex *got = gfxb_mesh_vertices(s->mesh);
    const u32 *uvs = p->pageOn ? p->puv : p->uv;
    s32 i, c, wrong = FALSE, act = FALSE;
    if (sKartKitCheck == 4 && !broken && stamp != 0 && sKitActEpoch != plat_checks_epoch()) {
        // Rule K6 for the rule below, once a race: the game's shade of this buffer acted out before the compare
        sKitActEpoch = plat_checks_epoch();
        act = TRUE;
        port_kit_write_act(inst, vtx, p->src[0], TRUE);
    }
    for (c = 0; c < (s32) p->numCorners; c++) {
        GfxModelVertex ref;
        native_gpu_corner(&ref, &vtx[p->src[c]], uvs[c]);
        ref.one = p->load[c];
        wrong |= __builtin_memcmp(&ref, &got[c], sizeof(ref)) != 0;
    }
    if (wrong && sKitCheckLate) {
        s32 writing = port_kit_writing() == inst; // (before the stamp: an update that ends in between has stamped)
        if (writing || port_kart_stamp_now(inst, vtx) != stamp) {
            if (act) {
                port_kit_write_act(inst, vtx, p->src[0], FALSE);
            }
            sKitStats[KIT_LATE]++;
            return;
        }
    }
    if (act) {
        port_kit_write_act(inst, vtx, p->src[0], FALSE);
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
                 (int) p->numCorners, (int) p->numParts,
                 broken ? " (broken on purpose, DKR_KART_KIT_CHECK=2)"
                        : act ? " (a game write acted out, DKR_KART_KIT_CHECK=4 with DKR_KIT_CHECK_LATE=0)" : "");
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
    if (PLAT_DEBUG_TOOLS && sKartKitCheck == 2 && s->valid && s->gen == p->gen && (sKitBreakCount++ % KIT_BREAK_EVERY) == 0) {
        // Rule K6's break, every KIT_BREAK_EVERY-th rewrite: a changed kart drawn from its old slot without the write.
        // Only one whose corners really differ (a new stamp can hold the same vertices), so the check has something to
        // find; if they don't, the next rewrite is tried. Once a race was not enough: the log's check line covers one
        // stats period, and a period with no break read "0 wrong" (the CI K6 step missed it on a loaded runner).
        s32 c, differ = FALSE;
        const GfxModelVertex *got = gfxb_mesh_vertices(s->mesh);
        for (c = 0; c < (s32) p->numCorners && !differ; c++) {
            GfxModelVertex ref;
            native_gpu_corner(&ref, &vtx[p->src[c]], (p->pageOn ? p->puv : p->uv)[c]);
            ref.one = p->load[c];
            differ = __builtin_memcmp(&ref, &got[c], sizeof(ref)) != 0;
        }
        if (differ) {
            *broken = TRUE;
            return s;
        }
        sKitBreakCount = 0; // Same corners: break the next rewrite instead
    }
    done = gfxb_kit_done();
    for (k = 1; k <= KIT_DEPTH; k++) {
        u32 at = (e->cur + (u32) k) % KIT_DEPTH;
        KitSlot *t = &e->slot[at];
        if (t->mesh == NULL) {
            // Made now (in the mesh arena), with this frame's corners
            kit_write(p, vtx, sKitVerts, t);
            t->mesh = gfxb_mesh_create(sKitVerts, (int) p->numCorners, p->idx, (int) (p->numIdx + p->numPageIdx));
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

/******************************** P86 kart page ********************************/

/*
 * P86 (DKR_KART_PAGE, default 0; proposals/3ds-full-detail-karts-p86-plan.md). A kit kart is still a draw for every
 * run of batches with one texture and cull group: ~23 draws of ~9 triangles each for a plane, because a racer's model
 * uses 11-22 textures of 16x16 to 64x32 texels. Their draw states are otherwise the same. So each plan gets a page: one
 * texture holding the rectangle of texels each of its batches reads (the texels its corners' coordinates span, read
 * through the texture's own wrap, so tiled and clamped coordinates past the edge are in it as the GPU would have read
 * them), and the batches' corners get coordinates in the page. A run of neighbouring paged batches is then one draw
 * (or one a cull group), whatever their textures: a kart becomes 2-5 draws.
 *  - A rectangle starts 2 texels before the first texel the bilinear filter reads and ends 2 after the last, on even
 *    texels (in the texture and in the page), so the page's first smaller level holds the same texels as the texture's
 *    own (2x2 blocks on the same grid) and reading it stays inside the rectangle. The page has that one level
 *    (DKR_KART_PAGE_MIPS; most racer textures have one or two).
 *  - A coordinate axis that repeats (or mirrors) is first moved by whole periods so its rectangle starts inside the
 *    texture.
 *  - What doesn't fit stays as it was (a draw of its own from its own texture, in its place in the order): a batch
 *    without a texture or with two, another format, filter or draw state than the page's, coordinates that aren't
 *    whole 1/32 texels, a rectangle over KIT_PAGE_MAX_RECT texels a side (clamped coordinates far past the edge),
 *    and, for good, a batch whose texture or coordinates later leave what the page holds (a blinking face's other
 *    frames, a scrolled texture): the page is made once and never written again, so nothing is uploaded in a race.
 *  - Each frame costs a compare of the kart's material numbers with the last full look's. The full look (every
 *    material and its textures, as the kit does each frame without the page, and every corner's place in the page)
 *    runs when a paged batch's material or coordinates changed, one of the kart's materials was captured or dropped, a
 *    texture was freed or the plan was made again. Other materials or coordinates on a batch the page doesn't hold
 *    (kit_page_ids, kit_plan_frame) and the textures' last-use marks every KIT_PAGE_LOOK_FRAMES frames
 *    (kit_page_stamp) cost a look at those only.
 * DKR_KART_PAGE=1 keeps the two cull groups as two draws; =2 draws a run as one: its two-sided triangles twice, once
 * each way round, all with the culled group's setting (the same pixels; a triangle seen from behind is drawn from
 * its corners in the other order).
 * DKR_KART_PAGE_CHECK (test builds, rule K6): each paged kart's corners in its slot are compared with their
 * coordinates worked out again from the material, the texture and the rectangle, the page's texels under each paged
 * batch with the texture read through its wrap, and the runs' lists with the batches' ("kart page" check). =2 is
 * broken on purpose: once a race a paged batch's coordinates are put one texel off.
 */
#define KIT_PAGE_RECTS 64
#define KIT_PAGE_MAX_RECT 160
#define KIT_PAGE_LOOK_FRAMES 16
#define KIT_PAGE_PAD 2

typedef struct KitRect {
    const GfxTexture *tex; // The texture it holds texels of (NULL: none)
    u32 hash;              // ... its cache entry's, and
    u8 gen;                // ... its generation when copied
    s16 x0, y0;            // The texture's texel (before its wrap) at the rectangle's first texel
    u16 w, h, px, py;      // Its size, and its place in the page
} KitRect;

typedef struct KitPage {
    GfxTexture tex;
    unsigned int *pixels; // (freed once uploaded where the backend keeps its own copy: sKartPageKeep)
    GfxDrawState sig;     // The paged batches' material state (without textures, cull mode and what the frame sets)
    u32 uploadFrame;
    u16 numRects;
    u8 fog, format, filter, shadeAlpha;
    KitRect rect[KIT_PAGE_RECTS];
} KitPage;

typedef struct KitWant {
    const GfxTexture *tex;
    s32 lo[2], hi[2];   // The texels its corners read, with the pad (after the move by whole periods)
    s32 mul[2], add[2]; // A corner's coordinate in 1/32 texels of the texture: uv * mul + add (after the move)
    u8 ok, placed;
} KitWant;

static u32 sKitPageMadeFrame; // One page made a walk frame (the copy and the upload are a few ms each)
static u32 sKitPageBytes;     // The pages' texels (16 bits each, with the smaller level)
static u32 sKitPageBreakEpoch = ~0u;
static u32 sKitPageShown;
static u32 sKitGiveBreakEpoch = ~0u;

static inline s32 kit_floor_div(s32 a, s32 b) {
    s32 q = a / b;
    return (a % b != 0 && (a < 0) != (b < 0)) ? q - 1 : q;
}

static inline u32 kit_page_wrap(s32 i, s32 size, u8 wrap) {
    if (wrap == GFX_WRAP_CLAMP) {
        return (u32) (i < 0 ? 0 : i >= size ? size - 1 : i);
    }
    if (wrap == GFX_WRAP_REPEAT) {
        i %= size;
        return (u32) (i < 0 ? i + size : i);
    }
    i %= size * 2;
    i = i < 0 ? i + size * 2 : i;
    return (u32) (i < size ? i : size * 2 - 1 - i);
}

static inline unsigned int kit_page_src(const GfxTexture *t, s32 x, s32 y) {
    return t->pixels[kit_page_wrap(y, (s32) t->height, t->wrapT) * t->width +
                     kit_page_wrap(x, (s32) t->width, t->wrapS)];
}

/* A material's state as every batch of a page must share it: without what differs by design (the textures, the cull
 * mode) and what nmat_state takes from the frame. */
static void kit_page_sig(const NMat *mat, GfxDrawState *sig) {
    *sig = mat->state;
    sig->textures[0] = sig->textures[1] = NULL;
    sig->cullMode = 0;
    __builtin_memset(sig->prim, 0, 4);
    __builtin_memset(sig->env, 0, 4);
    __builtin_memset(sig->fog, 0, 4);
    sig->fogMul = sig->fogOffset = 0;
    sig->primLodFrac = 0;
    __builtin_memset(sig->scissor, 0, sizeof(sig->scissor));
}

/*
 * DKR_KIT_PAGE_ASYNC: linear memory isn't thread-safe (libctru's linearAlloc has no lock), so a page's texels were
 * taken and given back here only after a drain, a wait for the backend's whole queue: 40-70 ms in each of a race's
 * first frames on an Old 3DS (lean run 10, "STALL in frame start"), one a kart. With the switch on the backend's
 * thread does both, in its queue's order: a plan's page asks at its first look and is made at a later one, when the
 * memory has come (KitAsync); a give-back is a call queued after the page's upload.
 */
typedef struct KitAsync {
    unsigned int *ptr;
    u32 bytes;
    s32 state; // 0 none, 1 asked, 2 come (ptr NULL: none free)
} KitAsync;
static KitAsync sKitAsync[KIT_PLANS];
static u32 sKitAsyncAsked, sKitAsyncWaits;

typedef struct KitAsyncCall {
    KitAsync *slot;
    void *free;
    u32 bytes;
} KitAsyncCall;

static void kit_async_call(void *payload) { // (the backend's thread)
    KitAsyncCall c;
    __builtin_memcpy(&c, payload, sizeof(c));
    if (c.free != NULL) {
        gfxb_scratch_free(c.free);
    }
    if (c.slot != NULL) {
        c.slot->ptr = (unsigned int *) gfxb_scratch_alloc(c.bytes);
        __atomic_store_n(&c.slot->state, 2, __ATOMIC_RELEASE);
    }
}

/* Page texels given back: on the backend's thread after what is queued (the page's upload), or here after a drain. */
static void kit_scratch_give_back(void *memory) {
    if (sKitPageAsync) {
        KitAsyncCall *c = (KitAsyncCall *) gfx_split_call_reserve(kit_async_call, sizeof(KitAsyncCall));
        if (c != NULL) {
            c->slot = NULL;
            c->free = memory;
            c->bytes = 0;
            gfx_split_call_commit(c);
            return;
        }
    }
    gfx_split_drain(); // (gfxb_scratch_free: the backend idle)
    gfxb_scratch_free(memory);
}

/* A plan's memory asked or come and not used: given back (a new level, a setting changed). */
static COLD NOINLINE void kit_async_drop(s32 i) {
    KitAsync *a = &sKitAsync[i];
    if (__atomic_load_n(&a->state, __ATOMIC_ACQUIRE) == 1) {
        gfx_split_drain(); // (its call has run after this)
        sKitAsyncWaits++;
    }
    if (a->ptr != NULL) {
        kit_scratch_give_back(a->ptr);
    }
    a->ptr = NULL;
    a->state = 0;
}

/* DKR_KIT_PAGE_ASYNC: pages whose GPU copy's free is queued, freed once the backend has done it. */
#define KIT_GRAVE (KIT_PLANS * 2)
static struct {
    KitPage *pg;
    unsigned int ticket;
} sKitGrave[KIT_GRAVE];
static s32 sKitGraveCount;

static void kit_grave_reap(s32 all) {
    s32 i, n = 0;
    if (all && sKitGraveCount > 0) {
        gfx_split_drain();
    }
    for (i = 0; i < sKitGraveCount; i++) {
        if (all || gfx_split_free_done(sKitGrave[i].ticket)) {
            plat_free(sKitGrave[i].pg);
        } else {
            sKitGrave[n++] = sKitGrave[i];
        }
    }
    sKitGraveCount = n;
}

static void kit_page_free(KitPage *pg) {
    unsigned int ticket = 0;
    if (pg->tex.backendData != NULL || pg->uploadFrame != 0) {
        if (sKitPageAsync) {
            ticket = gfx_split_texture_free_later(&pg->tex); // (in the queue's order: after the draws that use it)
        } else {
            gfx_split_texture_free(&pg->tex); // (the walk waits for the backend's whole queue first)
        }
    }
    if (pg->pixels != NULL) {
        kit_scratch_give_back(pg->pixels);
    }
    sKitPageBytes -= pg->tex.width * pg->tex.height * 2u * (sKartPageMips ? 5u : 4u) / 4u;
    if (ticket != 0) {
        if (sKitGraveCount == KIT_GRAVE) {
            kit_grave_reap(TRUE);
        }
        sKitGrave[sKitGraveCount].pg = pg;
        sKitGrave[sKitGraveCount++].ticket = ticket;
        return;
    }
    plat_free(pg);
}

/*
 * What batch i would read from a page: its texture, how its corners' coordinates become texels, and the rectangle of
 * texels they span. FALSE when it can't be drawn from one. first: the first batch asked sets the page's kind (sig).
 */
static s32 kit_page_want(KitPlan *p, s32 i, NMat *mat, KitWant *w, KitPage *pg, GfxDrawState *sig, u8 kind[4],
                         s32 *first) {
    const KitBatch *b = &p->batch[i];
    GfxDrawState st, mine;
    GfxModelParams prm;
    const GfxTexture *tex;
    const TexCacheEntry *e;
    s32 k, c, lo32[2], hi32[2];
    w->ok = w->placed = FALSE;
    if (!b->textured || b->numCorners == 0) {
        return FALSE;
    }
    native_gpu_params(mat, b->textured, &st, &prm);
    tex = st.textures[0];
    if (tex == NULL || st.textures[1] != NULL || (e = atlas_entry_of(tex)) == NULL || tex->pixels == NULL ||
        tex->hdPixels != NULL || // (G8: a texture pack's picture is drawn from its own texture, not the page)
        (tex->width & (tex->width - 1)) != 0 || (tex->height & (tex->height - 1)) != 0 || tex->width < 2 ||
        tex->height < 2) {
        return FALSE;
    }
    kit_page_sig(mat, &mine);
    if (pg == NULL && *first) {
        *sig = mine;
        kind[0] = mat->fog;
        kind[1] = tex->format;
        kind[2] = tex->filter;
        kind[3] = mat->shadeAlpha;
        *first = FALSE;
    }
    if (__builtin_memcmp(&mine, sig, sizeof(mine)) != 0 || kind[0] != mat->fog || kind[1] != tex->format ||
        kind[2] != tex->filter || kind[3] != mat->shadeAlpha) {
        return FALSE;
    }
    for (k = 0; k < 2; k++) {
        float size = (float) (k == 0 ? tex->width : tex->height);
        float mul = prm.texScale[k] * size * 32.0f, add = prm.texOffset[k] * size * 32.0f, d;
        w->mul[k] = (s32) (mul + 0.5f);
        w->add[k] = (s32) (add < 0.0f ? add - 0.5f : add + 0.5f);
        d = mul - (float) w->mul[k];
        if (w->mul[k] < 1 || w->mul[k] > 64 || d > 0.01f || d < -0.01f) {
            return FALSE;
        }
        d = add - (float) w->add[k];
        if (d > 0.01f || d < -0.01f) {
            return FALSE;
        }
        lo32[k] = 0x7FFFFFFF;
        hi32[k] = -0x7FFFFFFF;
    }
    for (c = 0; c < (s32) b->numCorners; c++) {
        TexCoords uv;
        s32 t[2];
        uv.texCoords = p->uv[b->firstCorner + c];
        t[0] = uv.u * w->mul[0] + w->add[0];
        t[1] = uv.v * w->mul[1] + w->add[1];
        for (k = 0; k < 2; k++) {
            lo32[k] = t[k] < lo32[k] ? t[k] : lo32[k];
            hi32[k] = t[k] > hi32[k] ? t[k] : hi32[k];
        }
    }
    for (k = 0; k < 2; k++) {
        // A coordinate c (texels) reads floor(c - 1/2) and the texel after it (bilinear; point reads floor(c), inside
        // the same span). Then the pad, out to even texels.
        s32 size = (s32) (k == 0 ? tex->width : tex->height);
        u8 wrap = k == 0 ? tex->wrapS : tex->wrapT;
        s32 lo = (kit_floor_div(lo32[k] - 16, 32) - KIT_PAGE_PAD) & ~1;
        s32 hi = (kit_floor_div(hi32[k] - 16, 32) + 1 + KIT_PAGE_PAD) | 1;
        if (wrap != GFX_WRAP_CLAMP) {
            s32 period = wrap == GFX_WRAP_REPEAT ? size : size * 2;
            s32 move = kit_floor_div(lo, period) * period;
            lo -= move;
            hi -= move;
            w->add[k] -= move * 32;
        }
        if (hi - lo + 1 > KIT_PAGE_MAX_RECT) {
            return FALSE;
        }
        w->lo[k] = lo;
        w->hi[k] = hi;
    }
    w->tex = tex;
    w->ok = TRUE;
    return TRUE;
}

/* The page's rectangle that holds what a batch reads, or -1. */
static s32 kit_page_find(const KitPage *pg, const KitWant *w) {
    const TexCacheEntry *e = atlas_entry_of(w->tex);
    s32 r;
    for (r = 0; r < (s32) pg->numRects; r++) {
        const KitRect *q = &pg->rect[r];
        if (q->tex == w->tex && q->gen == e->gen && q->hash == e->hash && q->x0 <= w->lo[0] &&
            w->hi[0] <= q->x0 + (s32) q->w - 1 && q->y0 <= w->lo[1] && w->hi[1] <= q->y0 + (s32) q->h - 1) {
            return r;
        }
    }
    return -1;
}

/* Shelves, tallest first: TRUE when every rectangle got a place in pw x ph. */
static s32 kit_page_pack(KitRect *rects, const u8 *order, s32 count, s32 pw, s32 ph) {
    s32 i, x = 0, y = 0, shelf = 0;
    for (i = 0; i < count; i++) {
        KitRect *q = &rects[order[i]];
        if (x + (s32) q->w > pw) {
            y += shelf;
            x = shelf = 0;
        }
        if ((s32) q->w > pw || y + (s32) q->h > ph) {
            return FALSE;
        }
        q->px = (u16) x;
        q->py = (u16) y;
        x += q->w;
        shelf = (s32) q->h > shelf ? (s32) q->h : shelf;
    }
    return TRUE;
}

/* DKR_KIT_PAGE_GIVE: whether the page has its GPU copy, so nothing reads its texels again. The PC's renderer keeps no
 * copy (it never runs out of memory either). The backend must have run the page's upload. */
static s32 kit_page_uploaded(const KitPage *pg) {
#ifdef __arm__
    return pg->tex.backendData != NULL;
#else
    (void) pg;
    return TRUE;
#endif
}

#if PLAT_DEBUG_TOOLS
/* DKR_KIT_PAGE_GIVE_CHECK: the GPU copy holds the texels about to be given back. */
static COLD NOINLINE void kit_page_give_check(KitPage *pg) {
    s32 right;
    if (sKitPageGiveCheck == 2 && sKitGiveBreakEpoch != plat_checks_epoch()) {
        sKitGiveBreakEpoch = plat_checks_epoch();
        pg->pixels[0] = ~pg->pixels[0]; // Rule K6's break, once a race: a texel that isn't the copy's
    }
    right = gfxb_texture_right(&pg->tex);
    if (right < 0) {
        return; // (in VRAM already, which the CPU doesn't read)
    }
    sKitStats[KIT_GIVE_CHECKS]++;
    sKitStats[KIT_GIVE_WRONG] += (u32) !right;
    plat_check_report("kart page give", !right);
}
#endif

/*
 * DKR_KIT_PAGE_GIVE (2026-12-31, benches #765 and #766: one texture a run found no memory). At a race's start each
 * kart's page is made a frame after the last, and each held its texels (128 or 256 KB of the ~1.3 MB of linear memory
 * free) until the GPU had finished the frame that drew it, three or four frames on: together they left no room for the
 * next page's texture (white for a frame) or texels (that kart without its page for the race). The upload has already
 * copied them, so they go back before the next page asks. The backend is idle (after gfx_split_drain).
 */
static COLD NOINLINE void kit_page_give_uploaded(void) {
    s32 i;
    for (i = 0; i < KIT_PLANS; i++) {
        KitPage *pg = sKitPlans[i].page;
        if (pg == NULL || pg->pixels == NULL) {
            continue;
        }
        if (!kit_page_uploaded(pg)) {
            sKitStats[KIT_PAGE_HELD]++;
            continue; // (the upload is tried again from them: DKR_TEX_RETRY)
        }
#if PLAT_DEBUG_TOOLS
        if (sKitPageGiveCheck) {
            kit_page_give_check(pg);
        }
#endif
        gfxb_scratch_free(pg->pixels);
        pg->pixels = NULL;
        pg->tex.pixels = NULL;
        sKitStats[KIT_PAGE_GIVEN]++;
    }
}

/* The plan's page, made from what its batches want now. NULL: no memory, or nothing to put in one. */
static COLD NOINLINE KitPage *kit_page_make(KitPlan *p, KitWant *want, s32 n, const GfxDrawState *sig,
                                            const u8 kind[4], s32 *pending) {
    static const u16 sizes[][2] = { { 128, 128 }, { 256, 128 }, { 128, 256 }, { 256, 256 } };
    KitPage *pg = (KitPage *) plat_malloc(sizeof(KitPage));
    u8 order[KIT_PAGE_RECTS];
    u16 col[KIT_PAGE_MAX_RECT + 2];
    s32 i, j, r, count = 0, merged, pw = 0, ph = 0, size;
    u32 x, y;
    if (pg == NULL) {
        gPlatCounters[PLAT_COUNTER_KIT_PAGE_NOMEM]++;
        return NULL;
    }
    __builtin_memset(pg, 0, sizeof(*pg));
    // A rectangle a batch, then two of one texture become one while that takes no more texels than the two
    for (i = 0; i < n && count < KIT_PAGE_RECTS; i++) {
        const TexCacheEntry *e;
        KitRect *q;
        if (!want[i].ok) {
            continue;
        }
        e = atlas_entry_of(want[i].tex);
        q = &pg->rect[count++];
        q->tex = want[i].tex;
        q->hash = e->hash;
        q->gen = e->gen;
        q->x0 = (s16) want[i].lo[0];
        q->y0 = (s16) want[i].lo[1];
        q->w = (u16) (want[i].hi[0] - want[i].lo[0] + 1);
        q->h = (u16) (want[i].hi[1] - want[i].lo[1] + 1);
    }
    do {
        merged = FALSE;
        for (i = 0; i < count && !merged; i++) {
            for (j = i + 1; j < count && !merged; j++) {
                KitRect *a = &pg->rect[i], *b = &pg->rect[j];
                s32 x0, y0, x1, y1;
                if (a->tex != b->tex) {
                    continue;
                }
                x0 = a->x0 < b->x0 ? a->x0 : b->x0;
                y0 = a->y0 < b->y0 ? a->y0 : b->y0;
                x1 = a->x0 + a->w > b->x0 + b->w ? a->x0 + a->w : b->x0 + b->w;
                y1 = a->y0 + a->h > b->y0 + b->h ? a->y0 + a->h : b->y0 + b->h;
                if ((x1 - x0) * (y1 - y0) <= (s32) a->w * a->h + (s32) b->w * b->h && x1 - x0 <= KIT_PAGE_MAX_RECT &&
                    y1 - y0 <= KIT_PAGE_MAX_RECT) {
                    a->x0 = (s16) x0;
                    a->y0 = (s16) y0;
                    a->w = (u16) (x1 - x0);
                    a->h = (u16) (y1 - y0);
                    *b = pg->rect[--count];
                    merged = TRUE;
                }
            }
        }
    } while (merged);
    // The smallest page that takes them all; else the biggest, without the biggest rectangles
    for (;;) {
        s32 fit = FALSE;
        if (count == 0) {
            plat_free(pg);
            gPlatCounters[PLAT_COUNTER_KIT_PAGE_EMPTY]++;
            return NULL;
        }
        for (i = 0; i < count; i++) {
            order[i] = (u8) i;
        }
        for (i = 1; i < count; i++) { // (by height, tallest first)
            u8 o = order[i];
            for (j = i; j > 0 && pg->rect[order[j - 1]].h < pg->rect[o].h; j--) {
                order[j] = order[j - 1];
            }
            order[j] = o;
        }
        for (size = 0; size < (s32) ARRAY_COUNT(sizes) && !fit; size++) {
            pw = sizes[size][0];
            ph = sizes[size][1];
            fit = kit_page_pack(pg->rect, order, count, pw, ph);
        }
        if (fit) {
            break;
        }
        r = 0;
        for (i = 1; i < count; i++) {
            if ((s32) pg->rect[i].w * pg->rect[i].h > (s32) pg->rect[r].w * pg->rect[r].h) {
                r = i;
            }
        }
        pg->rect[r] = pg->rect[--count];
    }
    pg->numRects = (u16) count;
    // Not from the heap: an Old 3DS's has no free block this size in a race (Bench 33 run 108: every page failed here)
    if (sKitPageAsync && gfx_split_active()) {
        KitAsync *a = &sKitAsync[p - sKitPlans];
        u32 bytes = (u32) pw * (u32) ph * 4u;
        s32 state = __atomic_load_n(&a->state, __ATOMIC_ACQUIRE);
        if (state == 2 && a->ptr != NULL && a->bytes < bytes) {
            kit_async_drop((s32) (p - sKitPlans)); // (the kart wants a bigger page now: asked again)
            state = 0;
        }
        if (state == 0) {
            KitAsyncCall *c = (KitAsyncCall *) gfx_split_call_reserve(kit_async_call, sizeof(KitAsyncCall));
            if (c != NULL) {
                a->ptr = NULL;
                a->bytes = bytes;
                a->state = 1;
                c->slot = a;
                c->free = NULL;
                c->bytes = bytes;
                gfx_split_call_commit(c);
                sKitAsyncAsked++;
                state = 1;
            }
        }
        if (state == 1) {
            plat_free(pg);
            *pending = TRUE; // (made at a later look, once the memory has come)
            return NULL;
        }
        if (state == 2) {
            pg->pixels = a->ptr; // (NULL: none free, as below)
            a->ptr = NULL;
            a->state = 0;
        } else {
            gfx_split_drain(); // (the call couldn't be queued)
            pg->pixels = (unsigned int *) gfxb_scratch_alloc((u32) pw * (u32) ph * 4u);
        }
    } else {
        gfx_split_drain();
        if (sKitPageGive && !sKartPageKeep) {
            kit_page_give_uploaded();
        }
        pg->pixels = (unsigned int *) gfxb_scratch_alloc((u32) pw * (u32) ph * 4u);
    }
    if (pg->pixels == NULL) {
        plat_free(pg);
        gPlatCounters[PLAT_COUNTER_KIT_PAGE_NOMEM]++;
        return NULL;
    }
    __builtin_memset(pg->pixels, 0, (u32) pw * (u32) ph * 4u);
    for (r = 0; r < count; r++) {
        const KitRect *q = &pg->rect[r];
        // (each column's place in the texture once a rectangle: no divide a texel, the ARM11 has none)
        for (x = 0; x < q->w; x++) {
            col[x] = (u16) kit_page_wrap(q->x0 + (s32) x, (s32) q->tex->width, q->tex->wrapS);
        }
        for (y = 0; y < q->h; y++) {
            unsigned int *out = &pg->pixels[(q->py + y) * (u32) pw + q->px];
            const unsigned int *row =
                &q->tex->pixels[kit_page_wrap(q->y0 + (s32) y, (s32) q->tex->height, q->tex->wrapT) * q->tex->width];
            for (x = 0; x < q->w; x++) {
                out[x] = row[col[x]];
            }
        }
    }
    pg->sig = *sig;
    pg->fog = kind[0];
    pg->format = kind[1];
    pg->filter = kind[2];
    pg->shadeAlpha = kind[3];
    pg->tex.width = (unsigned int) pw;
    pg->tex.height = (unsigned int) ph;
    pg->tex.pixels = pg->pixels;
    pg->tex.format = pg->format;
    pg->tex.filter = pg->filter;
    pg->tex.wrapS = pg->tex.wrapT = GFX_WRAP_CLAMP;
    pg->tex.atlas = 0; // (not gfx_rdp.c's atlas: its draws are held and sorted like any other)
    pg->tex.kartPage = sKartPageMips ? 2 : 1;
    pg->tex.backendData = NULL;
    gfx_split_texture_upload(&pg->tex);
    pg->uploadFrame = sKitFrame;
    sKitPageBytes += (u32) pw * (u32) ph * 2u * (sKartPageMips ? 5u : 4u) / 4u;
    sKitStats[KIT_PAGE_MADE]++;
    sKitStats[KIT_PAGE_RECTS_MADE] += (u32) count;
    return pg;
}

/* The runs of paged batches and their lists, written to out (the plan's lists come first in the mesh, so indices are
 * the same corner numbers). Returns the indices written; runs: filled when not NULL. */
static u32 kit_page_lists(const KitPlan *p, u64 unpaged, u16 *out, KitRun *runs, u8 *runOf, s32 *numRuns) {
    KitRun local[PORT_KART_MAX_BATCHES];
    u8 localOf[PORT_KART_MAX_BATCHES];
    s32 i, k, cur = -1, late = FALSE, count = 0, tris = 0, mine;
    u32 at = 0, t;
    runs = runs != NULL ? runs : local;
    runOf = runOf != NULL ? runOf : localOf;
    for (i = 0; i < p->numBatches; i++) {
        const KitBatch *b = &p->batch[i];
        runOf[i] = KIT_NO_RUN;
        if (b->hidden) {
            continue;
        }
        if ((unpaged >> i) & 1) {
            cur = -1; // (drawn on its own, in its place)
            continue;
        }
        if (cur >= 0 && sKartPage == 1 && late && b->n[0] != 0) {
            cur = -1; // As the plan's parts: no culled-group triangle may come before a two-sided one drawn after it
        }
        mine = (s32) b->n[0] * (sKartPage == 1 ? 1 : 2) + (s32) b->n[1];
        if (cur >= 0 && tris + mine > GFX_MAX_BATCH_TRIANGLES) {
            cur = -1; // A draw's most triangles (the host's draws and the 3DS backend's CPU paths take no more)
        }
        if (cur < 0) {
            cur = count++;
            runs[cur].first = (u8) i;
            late = FALSE;
            tris = 0;
        }
        tris += mine;
        runs[cur].last = (u8) i;
        runOf[i] = (u8) cur;
        late |= b->n[1] != 0;
    }
    for (k = 0; k < count; k++) {
        KitRun *r = &runs[k];
        s32 grp;
        r->n[0] = r->n[1] = 0;
        r->at[0] = r->at[1] = p->numIdx + at;
        if (sKartPage == 1) {
            for (grp = 0; grp < 2; grp++) {
                r->at[grp] = p->numIdx + at;
                for (i = r->first; i <= r->last; i++) {
                    const KitBatch *b = &p->batch[i];
                    if (b->hidden) {
                        continue;
                    }
                    __builtin_memcpy(&out[at], &p->idx[b->at[grp]], (u32) b->n[grp] * 3u * sizeof(u16));
                    at += (u32) b->n[grp] * 3u;
                    r->n[grp] = (u16) (r->n[grp] + b->n[grp]);
                }
            }
        } else {
            // One list, batch after batch: a two-sided triangle both ways round, then the culled group's
            for (i = r->first; i <= r->last; i++) {
                const KitBatch *b = &p->batch[i];
                if (b->hidden) {
                    continue;
                }
                for (t = 0; t < b->n[0]; t++) {
                    const u16 *src = &p->idx[b->at[0] + t * 3];
                    out[at] = src[0], out[at + 1] = src[1], out[at + 2] = src[2];
                    out[at + 3] = src[0], out[at + 4] = src[2], out[at + 5] = src[1];
                    at += 6;
                }
                __builtin_memcpy(&out[at], &p->idx[b->at[1]], (u32) b->n[1] * 3u * sizeof(u16));
                at += (u32) b->n[1] * 3u;
                r->n[1] = (u16) (r->n[1] + b->n[0] * 2 + b->n[1]);
            }
        }
    }
    *numRuns = count;
    return at;
}

/* A paged batch's corner in the page: its texture coordinate word. */
static inline u32 kit_page_word(u32 uvWord, const KitWant *w, const KitRect *q) {
    TexCoords uv;
    uv.texCoords = uvWord;
    uv.u = (s16) (uv.u * w->mul[0] + w->add[0] + ((s32) q->px - q->x0) * 32);
    uv.v = (s16) (uv.v * w->mul[1] + w->add[1] + ((s32) q->py - q->y0) * 32);
    return uv.texCoords;
}

/* The sum of the materials' capture counts (sNMatGen), and their marks as a paged kart's. */
static u32 kit_page_mat_sum(const KitPlan *p, const u16 *ids, u32 n) {
    u32 i, sum = 0;
    for (i = 0; i < n; i++) {
        if (!p->batch[i].hidden) {
            sNMatKart[ids[i] & (NMAT_MAX - 1)] = 1;
            sum += sNMatGen[ids[i] & (NMAT_MAX - 1)];
        }
    }
    return sum;
}

/*
 * The full look: every drawn batch's material and textures (as kit_draw's own loop), which batches the page takes
 * (making it at the first look), their corners' coordinates in it, and the runs. 1: the kart is drawn with the page;
 * 0: without (none yet, or nothing in it); -1: a material isn't captured or its texture is gone (KIT_MAT).
 */
static COLD NOINLINE s32 kit_page_pass(KitPlan *p, const u16 *ids, u32 n) {
    KitWant want[PORT_KART_MAX_BATCHES];
    KitPage *pg = p->page;
    GfxDrawState sig;
    u8 kind[4] = { 0, 0, 0, 0 };
    u64 unp = p->unpaged;
    s32 i, c, first = TRUE, maxVerts = 0, tris = 0, verts = 0, changed = FALSE, any = FALSE, broke = -1;
    sKitStats[KIT_PAGE_LOOKS]++;
    if (pg != NULL) {
        sig = pg->sig;
        kind[0] = pg->fog, kind[1] = pg->format, kind[2] = pg->filter, kind[3] = pg->shadeAlpha;
    }
    for (i = 0; i < (s32) n; i++) {
        const KitBatch *b = &p->batch[i];
        NMat *mat;
        want[i].ok = FALSE;
        if (b->hidden) {
            continue;
        }
        mat = &sNMats[ids[i] & (NMAT_MAX - 1)];
        if (!mat->valid || !nmat_textures_ok(mat)) {
            return -1;
        }
        maxVerts = b->numVerts > maxVerts ? b->numVerts : maxVerts;
        tris += b->numTris;
        verts += b->numVerts;
        if (((unp >> i) & 1) || p->pageDead) {
            continue;
        }
        if (!kit_page_want(p, i, mat, &want[i], pg, &sig, kind, &first) && pg != NULL) {
            unp |= 1ULL << i; // (before the page is made nothing is settled: the first batch asked sets its kind)
        }
    }
    p->maxVerts = (u16) maxVerts;
    p->sumTris = (u32) tris;
    p->sumVerts = (u32) verts;
    if (p->pageDead) {
        return 0;
    }
    if (pg == NULL) {
        if (sKitPageMadeFrame == sKitFrame) {
            return 0; // (another kart's page was made in this frame: this one's at its next draw)
        }
        s32 pending = FALSE;
        pg = kit_page_make(p, want, (s32) n, &sig, kind, &pending);
        if (pending) {
            return 0; // DKR_KIT_PAGE_ASYNC: its memory is asked for; drawn without a page until it comes
        }
        sKitPageMadeFrame = sKitFrame;
        p->pageTried = TRUE;
        if (pg == NULL) {
            p->pageDead = TRUE;
            return 0;
        }
        p->page = pg;
        for (i = 0; i < (s32) n; i++) {
            if (!p->batch[i].hidden && !want[i].ok) {
                unp |= 1ULL << i;
            }
        }
    }
    for (i = 0; i < (s32) n; i++) {
        KitBatch *b = &p->batch[i];
        s32 r = -1;
        if (b->hidden) {
            continue;
        }
        if (!((unp >> i) & 1) && (r = kit_page_find(pg, &want[i])) < 0) {
            unp |= 1ULL << i; // Not in the page (any more): on its own from now on
            sKitStats[KIT_PAGE_LEFT]++;
        }
        if (PLAT_DEBUG_TOOLS && sKartPageCheck == 2 && r >= 0 && broke < 0 &&
            sKitPageBreakEpoch != plat_checks_epoch()) {
            sKitPageBreakEpoch = plat_checks_epoch();
            broke = i; // Rule K6's break, once a race: this batch's corners one texel off along u
        }
        for (c = 0; c < (s32) b->numCorners; c++) {
            u32 word = p->uv[b->firstCorner + c];
            if (r >= 0) {
                word = kit_page_word(word, &want[i], &pg->rect[r]);
                if (broke == i) {
                    TexCoords uv;
                    uv.texCoords = word;
                    uv.u = (s16) (uv.u + 32);
                    word = uv.texCoords;
                }
            }
            if (p->puv[b->firstCorner + c] != word) {
                p->puv[b->firstCorner + c] = word;
                changed = TRUE;
            }
        }
        any |= r >= 0;
    }
    if (p->pageLayout != p->layout || unp != p->unpaged || p->numPageIdx == 0) {
        s32 runs = 0;
        p->numPageIdx = kit_page_lists(p, unp, &p->idx[p->numIdx], p->run, NULL, &runs);
        p->numRuns = (u8) runs;
        for (i = 0; i < (s32) n; i++) {
            p->batch[i].run = KIT_NO_RUN;
        }
        for (c = 0; c < runs; c++) {
            for (i = p->run[c].first; i <= p->run[c].last; i++) {
                p->batch[i].run = p->batch[i].hidden ? KIT_NO_RUN : (u8) c;
            }
        }
        p->layout++; // The slots' meshes hold the lists: made again (kit_inst_get)
        sKitStats[KIT_LAYOUT]++;
    }
    if (changed || p->pageOn != (u8) any) {
        p->gen++; // The slots' corners are written again
    }
    p->unpaged = unp;
    p->pageOn = (u8) any;
    p->pageDead = !any;
    gPlatCounters[PLAT_COUNTER_KIT_PAGE_EMPTY] += (u32) !any;
    p->pageGen = p->gen;
    p->pageLayout = p->layout;
    p->pageMatEpoch = sNMatEpoch;
    p->pageMatSum = kit_page_mat_sum(p, ids, n);
    p->pageTexEpoch = sTexFreeEpoch;
    p->pageFrame = sKitFrame;
    __builtin_memcpy(p->pageIds, ids, n * sizeof(u16));
    return any;
}

/* A paged kart's material was captured or dropped somewhere. TRUE when none of this kart's was: the look stands. */
static NOINLINE s32 kit_page_mats(KitPlan *p, const u16 *ids, u32 n) {
    if (kit_page_mat_sum(p, ids, n) != p->pageMatSum) {
        return FALSE;
    }
    p->pageMatEpoch = sNMatEpoch;
    return TRUE;
}

/*
 * Other materials than at the last full look. TRUE when only batches the page doesn't hold changed theirs (a face
 * that blinks, a wheel's turning texture) and the new ones are good: the look stands.
 */
static NOINLINE s32 kit_page_ids(KitPlan *p, const u16 *ids, u32 n) {
    u32 i;
    for (i = 0; i < n; i++) {
        NMat *mat;
        if (ids[i] == p->pageIds[i]) {
            continue;
        }
        if (p->batch[i].hidden || !((p->unpaged >> i) & 1)) {
            return FALSE;
        }
        mat = &sNMats[ids[i] & (NMAT_MAX - 1)];
        if (!mat->valid || !nmat_textures_ok(mat)) {
            return FALSE;
        }
    }
    __builtin_memcpy(p->pageIds, ids, n * sizeof(u16));
    p->pageMatSum = kit_page_mat_sum(p, ids, n);
    return TRUE;
}

/*
 * Every KIT_PAGE_LOOK_FRAMES frames: the materials' textures are marked used (nmat_textures_ok, as the kit's own loop
 * does each frame), so none is freed for want of a draw. Nothing else of the look can have changed unseen: a freed
 * texture, a capture or drop of one of these materials, other materials or coordinates each end the fast path.
 */
static NOINLINE s32 kit_page_stamp(KitPlan *p, const u16 *ids, u32 n) {
    u32 i;
    for (i = 0; i < n; i++) {
        NMat *mat = &sNMats[ids[i] & (NMAT_MAX - 1)];
        if (!p->batch[i].hidden && (!mat->valid || !nmat_textures_ok(mat))) {
            return FALSE;
        }
    }
    p->pageFrame = sKitFrame;
    sKitStats[KIT_PAGE_STAMPS]++;
    return TRUE;
}

/* The page's state and parameters for this frame's draws (as nmat_state and native_gpu_params make a material's). */
static inline void kit_page_state(KitPage *pg, GfxDrawState *state, GfxModelParams *prm) {
    s32 k;
    *state = pg->sig;
    state->textures[0] = &pg->tex;
    __builtin_memcpy(state->prim, g.prim, 4);
    __builtin_memcpy(state->env, g.env, 4);
    __builtin_memcpy(state->fog, g.fogColor, 4);
    state->fogMul = g.fogMul;
    state->fogOffset = g.fogOffset;
    state->primLodFrac = g.primLodFrac;
    __builtin_memcpy(state->scissor, g.scissor, sizeof(state->scissor));
    state->flat = 0;
    for (k = 0; k < 4; k++) {
        prm->texScale[k] = 0.0f;
        prm->texOffset[k] = 0.0f;
        prm->light[k] = 0.0f;
    }
    prm->texScale[0] = 1.0f / (32.0f * (float) pg->tex.width);
    prm->texScale[1] = 1.0f / (32.0f * (float) pg->tex.height);
    prm->fog = pg->fog != 0;
    prm->fogMul = prm->fog ? g.fogMul : 0;
    prm->fogOffset = prm->fog ? g.fogOffset : 0;
    prm->pad[0] = prm->pad[1] = prm->pad[2] = 0;
}

/* DKR_KART_PAGE_CHECK (rule K6): see the top of this part. */
static NOINLINE COLD void kit_page_check(KitPlan *p, KitSlot *s, const u16 *ids) {
    const GfxModelVertex *got = gfxb_mesh_vertices(s->mesh);
    KitPage *pg = p->page;
    GfxDrawState sig = pg->sig;
    u8 kind[4] = { pg->fog, pg->format, pg->filter, pg->shadeAlpha };
    s32 i, c, x, y, wrong = FALSE, first = FALSE, runs = 0;
    u32 count;
    for (i = 0; i < p->numBatches; i++) {
        const KitBatch *b = &p->batch[i];
        KitWant w;
        const KitRect *q;
        s32 r;
        if (b->hidden || b->run == KIT_NO_RUN) {
            // Not paged: its corners keep the texture's own coordinates
            for (c = 0; c < (s32) b->numCorners && !b->hidden; c++) {
                TexCoords uv;
                uv.texCoords = p->uv[b->firstCorner + c];
                wrong |= got[b->firstCorner + c].u != uv.u || got[b->firstCorner + c].v != uv.v;
            }
            continue;
        }
        if (!kit_page_want(p, i, &sNMats[ids[i] & (NMAT_MAX - 1)], &w, pg, &sig, kind, &first) ||
            (r = kit_page_find(pg, &w)) < 0) {
            wrong = TRUE; // Drawn from the page, and it doesn't hold what the batch reads
            continue;
        }
        q = &pg->rect[r];
        for (c = 0; c < (s32) b->numCorners; c++) {
            TexCoords uv;
            uv.texCoords = kit_page_word(p->uv[b->firstCorner + c], &w, q);
            wrong |= got[b->firstCorner + c].u != uv.u || got[b->firstCorner + c].v != uv.v;
        }
        if (pg->pixels != NULL) {
            for (y = w.lo[1]; y <= w.hi[1]; y++) {
                for (x = w.lo[0]; x <= w.hi[0]; x++) {
                    wrong |= pg->pixels[(u32) (q->py + (y - q->y0)) * pg->tex.width + (u32) (q->px + (x - q->x0))] !=
                             kit_page_src(w.tex, x, y);
                }
            }
        }
    }
    count = kit_page_lists(p, p->unpaged, sKitIdx, NULL, NULL, &runs);
    wrong |= count != p->numPageIdx || runs != p->numRuns ||
             __builtin_memcmp(sKitIdx, &p->idx[p->numIdx], count * sizeof(u16)) != 0;
    sKitStats[KIT_PAGE_CHECKS]++;
    sKitStats[KIT_PAGE_WRONG] += (u32) wrong;
    plat_check_report("kart page", wrong);
    if (wrong && sKitPageShown < 5) {
        sKitPageShown++;
        plat_log("kart page check: a kart's page corners, texels or lists differ from its textures'%s",
                 sKartPageCheck == 2 ? " (broken on purpose, DKR_KART_PAGE_CHECK=2)" : "");
    }
}

/* A new race: plans without a page may try for one again. */
static COLD void kit_page_retry(void) {
    s32 i;
    for (i = 0; sKitPlans != NULL && i < KIT_PLANS; i++) {
        if (sKitPlans[i].page == NULL) {
            sKitPlans[i].pageDead = FALSE;
        }
    }
}

/* Once a walk frame: uploaded pages' texels given back where the backend keeps its own copy. */
static void kit_page_frame(void) {
    s32 i;
    if (sKitGraveCount > 0) {
        kit_grave_reap(FALSE);
    }
    if (sKartPageKeep || sKitPlans == NULL) {
        return;
    }
    for (i = 0; i < KIT_PLANS; i++) {
        KitPage *pg = sKitPlans[i].page;
        if (pg != NULL && pg->pixels != NULL && (s32) (gfxb_kit_done() - pg->uploadFrame) > 0) {
            if (sKitPageGive && !kit_page_uploaded(pg)) {
                sKitStats[KIT_PAGE_HELD]++;
                continue; // No GPU copy yet: without its texels the kart would stay white
            }
            kit_scratch_give_back(pg->pixels);
            pg->pixels = NULL;
            pg->tex.pixels = NULL;
        }
    }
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
    s32 pageOn = FALSE; // P86: drawn with its page this frame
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
    if (sKartPage && !lit && !sIkeyOn && p->puv != NULL) {
        // P86: the kart's page. Nothing changed since its last full look: no material is read at all
        if (p->pageOn && p->pageGen == p->gen && p->pageLayout == p->layout && p->pageTexEpoch == sTexFreeEpoch &&
            (p->pageMatEpoch == sNMatEpoch || kit_page_mats(p, p->pageIds, n)) &&
            (__builtin_memcmp(ids, p->pageIds, n * sizeof(u16)) == 0 || kit_page_ids(p, ids, n)) &&
            ((u32) (sKitFrame - p->pageFrame) < KIT_PAGE_LOOK_FRAMES || kit_page_stamp(p, ids, n))) {
            pageOn = TRUE;
        } else {
            s32 r = kit_page_pass(p, ids, n);
            if (r < 0) {
                walk_step(ws);
                return KIT_MAT;
            }
            pageOn = r;
        }
    }
    if (p->pageOn && !pageOn) {
        p->pageOn = FALSE; // (a lit or 60 Hz picture frame: the slot's corners with the textures' own coordinates)
        p->gen++;
    }
    if (pageOn) {
        maxVerts = p->maxVerts;
        tris = (s32) p->sumTris;
        verts = (s32) p->sumVerts;
    }
    for (i = 0; i < (s32) n && !pageOn; i++) {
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
        kit_check(p, s, vtx, broken, inst, stamp);
    }
    if (UNLIKELY(sKartPageCheck) && pageOn && !broken) {
        kit_page_check(p, s, ids);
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
    sKitStats[KIT_PAGED] += (u32) pageOn;
    gPlatCounters[PLAT_COUNTER_KIT_PAGED] += (u32) pageOn;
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
    if (pageOn) {
        // P86: a run of paged batches is a draw (or one a cull group) from the page; the rest as below, each in its
        // place
        GfxDrawState pstate;
        GfxModelParams pprm = params;
        kit_page_state(p->page, &pstate, &pprm);
        if (p->twoLoad) {
            // (one-load corners' w is 1: transform.v.pica's result, as DKR_KART_ONE_PROG)
            pprm.pad[1] = GFX_MODEL_PROG_MTX2;
        }
        sLightOn = FALSE;
        for (i = 0; i < (s32) n;) {
            const KitBatch *b = &p->batch[i];
            GfxDrawState state;
            GfxModelParams prm;
            u32 at[2], cnt[2];
            s32 last = i, j;
            if (b->hidden) {
                i++;
                continue;
            }
            if (b->run != KIT_NO_RUN) {
                const KitRun *r = &p->run[b->run];
                state = pstate;
                prm = pprm;
                at[0] = r->at[0], at[1] = r->at[1];
                cnt[0] = r->n[0], cnt[1] = r->n[1];
                last = r->last;
                sKitStats[KIT_PAGE_DRAWS] += (u32) ((cnt[0] != 0) + (cnt[1] != 0));
            } else {
                // Not in the page: with its neighbours of the same material and part, as without the page
                at[0] = b->at[0], at[1] = b->at[1];
                cnt[0] = b->n[0], cnt[1] = b->n[1];
                for (j = i + 1; j < (s32) n; j++) {
                    const KitBatch *o = &p->batch[j];
                    if (o->hidden) {
                        continue;
                    }
                    if (o->run != KIT_NO_RUN || ids[j] != ids[i] || o->textured != b->textured || o->part != b->part) {
                        break;
                    }
                    cnt[0] += o->n[0];
                    cnt[1] += o->n[1];
                    last = j;
                }
                sKitStats[KIT_PAGE_OWN] += (u32) ((cnt[0] != 0) + (cnt[1] != 0));
                prm = params;
                native_gpu_params(&sNMats[ids[i] & (NMAT_MAX - 1)], b->textured, &state, &prm);
                if (p->part[b->part].twoLoad || (sKartOneProg && p->twoLoad && s->seen[1])) {
                    prm.pad[1] = GFX_MODEL_PROG_MTX2;
                }
            }
            if (UNLIKELY(chunk != NULL) && (sBatchCount > 0 || sModelCount > 0 || sMeshPartCount > 0 ||
                                            (sOpaquePending && !opaque_sortable(&state)))) {
                kit_chunk_end(chunk);
                chunk = NULL;
                chunkBytes = 0;
            }
            if (sBatchCount > 0 || sModelCount > 0 || sMeshPartCount > 0) {
                flush_batch();
            }
            if (!opaque_sortable(&state)) {
                OPAQUE_FLUSH();
            }
            if (chunkBytes != 0 && chunk == NULL) {
                chunk = (GfxKartHead *) remote_begin(gfxb_draw_kart_call, chunkBytes);
                if (chunk == NULL) {
                    chunkBytes = 0;
                    if (p->twoLoad && s->seen[1]) {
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
            for (grp = 0; grp < 2; grp++) {
                GfxMeshPart mp;
                if (cnt[grp] == 0) {
                    continue;
                }
                state.cullMode = grp == 0 ? 0 : frontCull;
                mp.mesh = s->mesh;
                mp.firstIndex = (int) at[grp];
                mp.numTriangles = (int) cnt[grp];
                if (chunk != NULL) {
                    GfxKartDraw *kd = (GfxKartDraw *) (chunk + 1) + chunk->numDraws++;
                    kd->state = state;
                    kd->params = prm;
                    kd->part = mp;
                } else {
                    gfx_split_draw_meshes(&state, &prm, &mp, 1);
                }
                prof_count(PROF_TRIANGLES, cnt[grp]);
                prof_count(PROF_DRAWS, 1);
                sMix.kinds[sDrawKind].draws++;
                sMix.kinds[sDrawKind].tris += (unsigned long) cnt[grp];
            }
            sNGpuStats[0]++;
            i = last + 1;
        }
    }
    for (k = 0; k < p->numParts && !pageOn; k++) {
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
        if (sKartPage) {
            kit_page_frame();
        }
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
    if (sKartPage) {
        plat_log("kart page (DKR_KART_PAGE %d): %u karts drawn with a page (%u page draws, %u others), %u full looks, "
                 "%u texture looks; %u pages made (%u rectangles), %u batches left one since; %u KB of page texels; "
                 "since start-up %u pages found no memory, %u karts had nothing to page",
                 (int) sKartPage, (unsigned) sKitStats[KIT_PAGED], (unsigned) sKitStats[KIT_PAGE_DRAWS],
                 (unsigned) sKitStats[KIT_PAGE_OWN],
                 (unsigned) sKitStats[KIT_PAGE_LOOKS], (unsigned) sKitStats[KIT_PAGE_STAMPS],
                 (unsigned) sKitStats[KIT_PAGE_MADE],
                 (unsigned) sKitStats[KIT_PAGE_RECTS_MADE], (unsigned) sKitStats[KIT_PAGE_LEFT],
                 (unsigned) (sKitPageBytes / 1024), (unsigned) gPlatCounters[PLAT_COUNTER_KIT_PAGE_NOMEM],
                 (unsigned) gPlatCounters[PLAT_COUNTER_KIT_PAGE_EMPTY]);
        if (sKitPageGive) {
            plat_log("kart page texels (DKR_KIT_PAGE_GIVE): %u given back before the next page, %u waits for an upload",
                     (unsigned) sKitStats[KIT_PAGE_GIVEN], (unsigned) sKitStats[KIT_PAGE_HELD]);
            if (sKitPageGiveCheck) {
                plat_log("kart page give check: %u compared, %u wrong%s", (unsigned) sKitStats[KIT_GIVE_CHECKS],
                         (unsigned) sKitStats[KIT_GIVE_WRONG], sKitPageGiveCheck == 2 ? " (broken on purpose)" : "");
            }
        }
        if (sKartPageCheck) {
            plat_log("kart page check: %u karts compared, %u wrong%s", (unsigned) sKitStats[KIT_PAGE_CHECKS],
                     (unsigned) sKitStats[KIT_PAGE_WRONG], sKartPageCheck == 2 ? " (broken on purpose)" : "");
        }
    }
    if (sKitFast) {
        plat_log("kit fast (DKR_KIT_FAST %d): of %u karts, %u without a look at their batches, %u with only those due",
                 (int) sKitFast, (unsigned) karts, (unsigned) sKitStats[KIT_LOOKS_KEPT],
                 (unsigned) sKitStats[KIT_LOOKS_PART]);
        if (sKitFastCheck) {
            plat_log("kit fast check: %u compared, %u wrong%s", (unsigned) sKitStats[KIT_FAST_CHECKS],
                     (unsigned) sKitStats[KIT_FAST_WRONG], sKitFastCheck == 2 ? " (broken on purpose)" : "");
        }
    }
    if (sKartKitCheck) {
        plat_log("kart kit check: %u karts compared, %u wrong%s; %u left out (the game wrote their vertices during the "
                 "compare)%s", (unsigned) sKitStats[KIT_CHECKS], (unsigned) sKitStats[KIT_WRONG],
                 sKartKitCheck == 2 ? " (broken on purpose)" : "", (unsigned) sKitStats[KIT_LATE],
                 sKartKitCheck == 4 ? " (a write acted out on purpose)" : "");
    }
    __builtin_memset(sKitStats, 0, sizeof(sKitStats));
}
