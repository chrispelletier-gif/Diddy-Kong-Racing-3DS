/*
 * P93 (included by gfx_rdp.c): work of the water kit and the track kit done on the backend's thread (core 1), where an
 * Old 3DS has time left at 60, instead of in the walk on the game core (DKR_KIT_CORE1, default 0, bits):
 *   1 the water sheet (gfx_water_kit.inc): its tiles' box tests, heights, colours and triangles;
 *   2 the opaque track batches that reach past the guard band (gfx_track_kit.inc): their triangles sorted into those
 *     the GPU draws, those off the screen and those drawn as finished corners.
 * The walk queues a call with the draw's state, its matrix and what to read (remote_begin); the call draws in its place
 * among the queued draws, so the picture is the same. The payload carries copies of all that changes from frame to
 * frame; what it points at (the height table, the scale rows, a track batch's vertices and triangles) stays as it is
 * while the level is loaded. The level's memory isn't freed under a call: port_rcp_wait_idle also waits for the calls
 * queued (port_core1_wait), and vertex numbers are masked, so nothing is read past the arrays here.
 *
 * DKR_KIT_CORE1_CHECK=1 (test builds; turns the switch on): the walk does the same work as well and puts a hash of
 * what it made in the call, which must be the hash of what the call makes ("water on core 1", "track on core 1"). 2
 * (rule K6): once a race each, the call is given a number changed after the walk's hash was taken.
 */
#define C1_VERTS 512
#define C1_HASH_NOTHING 2166136261u
#define C1_CROSS 192 // Corners of triangles crossing the band, three a triangle at most
typedef struct Core1Buf {
    GfxModelVertex verts[C1_VERTS];
    u16 index[MAX_BATCH_TRIANGLES * 3];
    GfxVertex crossVerts[C1_CROSS];
    u16 crossIndex[C1_CROSS];
    GfxMeshPart parts[GFX_MAX_MESH_PARTS];
    s32 numVerts, numTris, numCrossVerts, numCrossTris, numParts, partTris;
    s32 draw;  // FALSE: the check's, hashed only
    s32 hashed;
    u32 hash;
} Core1Buf;
static Core1Buf *sC1Buf, *sC1CheckBuf;
static u32 sC1Stats[4];                              // Water calls, track calls (the walk's)
static volatile u32 sC1Drawn[2], sC1DrawnTris[2];    // Draws and triangles by kind, written on the backend's thread,
static u32 sC1DrawnSeen[2], sC1DrawnTrisSeen[2];     // ... and as the walk last counted them
static volatile u32 sC1Compared[2], sC1Wrong[2];
static u32 sC1ComparedSeen[2], sC1WrongSeen[2], sC1CheckTotals[4];
static u32 sC1BreakEpoch[2] = { ~0u, ~0u };
static volatile u32 sC1Queued, sC1Done;

/* From port_rcp_wait_idle, on the thread about to free memory: the calls queued so far have been made. */
void port_core1_wait(void) {
    const u32 target = sC1Queued;
    while ((s32) (sC1Done - target) < 0) {
        plat_sleep_ns(200000);
    }
    __sync_synchronize();
}

static COLD NOINLINE s32 core1_alloc(void) {
    if (sC1Buf == NULL) {
        sC1Buf = (Core1Buf *) plat_malloc(sizeof(Core1Buf));
    }
    if (sKitCore1Check && sC1CheckBuf == NULL) {
        sC1CheckBuf = (Core1Buf *) plat_malloc(sizeof(Core1Buf));
    }
    if (sC1Buf == NULL || (sKitCore1Check && sC1CheckBuf == NULL)) {
        plat_log("kits on core 1 (DKR_KIT_CORE1): no memory; off");
        sKitCore1 = sKitCore1Check = 0;
        return FALSE;
    }
    return TRUE;
}

/* Whether this part (bit) goes to the backend's thread; also counts what the calls made since the last did. */
static s32 core1_on(s32 bit) {
    const s32 kind = bit >> 1;
    u32 now;
    if (!(sKitCore1 & bit) || (sC1Buf == NULL && !core1_alloc()) ||
        (sKitCore1Check && sC1CheckBuf == NULL && !core1_alloc())) {
        return FALSE;
    }
    now = sC1DrawnTris[kind];
    prof_count(PROF_TRIANGLES, now - sC1DrawnTrisSeen[kind]);
    sMix.kinds[sDrawKind].tris += now - sC1DrawnTrisSeen[kind];
    sC1DrawnTrisSeen[kind] = now;
    now = sC1Drawn[kind];
    prof_count(PROF_DRAWS, now - sC1DrawnSeen[kind]);
    sMix.kinds[sDrawKind].draws += now - sC1DrawnSeen[kind];
    sC1DrawnSeen[kind] = now;
#if PLAT_DEBUG_TOOLS
    if (UNLIKELY(sKitCore1Check)) {
        const u32 compared = sC1Compared[kind];
        u32 wrong = sC1Wrong[kind] - sC1WrongSeen[kind], n = compared - sC1ComparedSeen[kind];
        sC1CheckTotals[kind * 2] += n;
        sC1CheckTotals[kind * 2 + 1] += wrong;
        for (; n > 0; n--) {
            plat_check_report(kind ? "track on core 1" : "water on core 1", wrong > 0);
            wrong -= wrong > 0;
        }
        sC1ComparedSeen[kind] = compared;
        sC1WrongSeen[kind] = sC1Wrong[kind];
    }
#endif
    return TRUE;
}

static void core1_hash(Core1Buf *c, const void *data, u32 bytes) {
    const u8 *p = (const u8 *) data;
    u32 i, h = c->hash;
    for (i = 0; i < bytes; i++) {
        h = (h ^ p[i]) * 16777619u;
    }
    c->hash = h;
}

static void core1_start(Core1Buf *c, s32 draw, s32 hashed) {
    c->numVerts = c->numTris = c->numCrossVerts = c->numCrossTris = c->numParts = c->partTris = 0;
    c->draw = draw;
    c->hashed = hashed;
    c->hash = C1_HASH_NOTHING;
}

/* Draws what the buffers hold: the GPU's vertex maths first, then the finished corners. */
static void core1_flush(Core1Buf *c, const GfxDrawState *state, const GfxModelParams *params, s32 kind) {
    if (UNLIKELY(c->hashed)) {
        core1_hash(c, c->verts, (u32) c->numVerts * sizeof(c->verts[0]));
        core1_hash(c, c->index, (u32) c->numTris * 6);
        core1_hash(c, c->parts, (u32) c->numParts * sizeof(c->parts[0]));
        core1_hash(c, c->crossVerts, (u32) c->numCrossVerts * sizeof(c->crossVerts[0]));
        core1_hash(c, c->crossIndex, (u32) c->numCrossTris * 6);
    }
    if (c->draw) {
        if (c->numTris > 0) {
            gfxb_draw_model(state, params, c->verts, c->numVerts, c->index, c->numTris);
        }
        if (c->numParts > 0) {
            gfxb_draw_meshes(state, params, c->parts, c->numParts);
        }
        if (c->numCrossTris > 0) {
            gfxb_draw_indexed(state, c->crossVerts, c->numCrossVerts, c->crossIndex, c->numCrossTris);
        }
        sC1Drawn[kind] += (u32) ((c->numTris > 0) + (c->numParts > 0) + (c->numCrossTris > 0));
        sC1DrawnTris[kind] += (u32) (c->numTris + c->partTris + c->numCrossTris);
    }
    c->numVerts = c->numTris = c->numCrossVerts = c->numCrossTris = c->numParts = c->partTris = 0;
}

static void core1_finish(Core1Buf *c, u32 hash, s32 kind) {
    if (UNLIKELY(c->hashed)) {
        sC1Wrong[kind] += c->hash != hash;
        sC1Compared[kind]++;
    }
    __sync_synchronize();
    sC1Done++;
}

/******************************** The water sheet ********************************/

typedef struct WaterJob {
    GfxDrawState state;
    GfxModelParams params;
    float bandX, bandY;
    u32 hash, hashed;
    PortWaterKit w; // (as many of its tiles as it has)
} WaterJob;
#define WATER_JOB_BYTES(count) (__builtin_offsetof(WaterJob, w) + __builtin_offsetof(PortWaterKit, tiles) +          \
                                (u32) (count) * sizeof(PortWaterTile))

/* water_split_tile's triangles into the buffers: the tile's vertices are the last n made. */
static void water_job_split(Core1Buf *b, const WaterJob *job, s32 side) {
    const s32 base = b->numVerts;
    const GfxModelVertex *verts = &b->verts[base];
    u8 past[(PORT_WATER_MAX_SUB + 1) * (PORT_WATER_MAX_SUB + 1)], code[(PORT_WATER_MAX_SUB + 1) * (PORT_WATER_MAX_SUB + 1)];
    u16 placed[(PORT_WATER_MAX_SUB + 1) * (PORT_WATER_MAX_SUB + 1)];
    s32 r, c, k, q, vi, n = side * side;
    for (vi = 0; vi < n; vi++) {
        float cx, cy, cw;
        code[vi] = (u8) params_outcode(&job->params, verts[vi].x, verts[vi].y, verts[vi].z, &cx, &cy, &cw);
        past[vi] = (u8) (float_sign(job->bandX * cw - __builtin_fabsf(cx)) |
                         float_sign(job->bandY * cw - __builtin_fabsf(cy)) | float_sign(cw - 1e-3f));
    }
    __builtin_memset(placed, 0xFF, sizeof(placed));
    for (r = 0, vi = 0; r < side - 1; r++, vi++) {
        for (c = 0; c < side - 1; c++, vi++) {
            const s32 quad[2][3] = { { vi, vi + side, vi + 1 }, { vi + 1, vi + side, vi + side + 1 } };
            for (k = 0; k < 2; k++) {
                const s32 *t = quad[k];
                if ((code[t[0]] & code[t[1]] & code[t[2]]) != 0) {
                    continue; // Past one edge of the screen
                }
                if ((past[t[0]] | past[t[1]] | past[t[2]]) == 0) {
                    u16 *index = &b->index[b->numTris++ * 3];
                    index[0] = (u16) (base + t[0]);
                    index[1] = (u16) (base + t[1]);
                    index[2] = (u16) (base + t[2]);
                    continue;
                }
                if (b->numCrossVerts + 3 > C1_CROSS) {
                    if (UNLIKELY(b->hashed)) {
                        core1_hash(b, b->crossVerts, (u32) b->numCrossVerts * sizeof(b->crossVerts[0]));
                    }
                    if (b->draw) {
                        gfxb_draw_indexed(&job->state, b->crossVerts, b->numCrossVerts, b->crossIndex, b->numCrossTris);
                        sC1Drawn[0]++;
                        sC1DrawnTris[0] += (u32) b->numCrossTris;
                    }
                    b->numCrossVerts = b->numCrossTris = 0;
                    __builtin_memset(placed, 0xFF, sizeof(placed));
                }
                for (q = 0; q < 3; q++) {
                    if (placed[t[q]] == 0xFFFF) {
                        placed[t[q]] = (u16) b->numCrossVerts;
                        gfx_model_to_vertex(&b->crossVerts[b->numCrossVerts++], &verts[t[q]], &job->params);
                    }
                    b->crossIndex[b->numCrossTris * 3 + q] = placed[t[q]];
                }
                b->numCrossTris++;
            }
        }
    }
}

/* The sheet, as native_water_kit makes it. */
static void water_job_make(Core1Buf *b, const WaterJob *job) {
    const PortWaterKit *w = &job->w;
    s32 i, r, c, k;
    for (i = 0; i < w->count; i++) {
        const PortWaterTile *t = &w->tiles[i];
        const s32 sub = t->scales != NULL ? w->sub : 1, side = sub + 1, n = side * side;
        const s32 boxY = t->scales != NULL ? w->boxY : 0;
        const s16 bmin[3] = { t->x, (s16) (t->y - boxY), t->z };
        const s16 bmax[3] = { (s16) (t->x + (s16) ((w->sub * w->stepX) + 0.5)), (s16) (t->y + boxY),
                              (s16) (t->z + (s16) ((w->sub * w->stepZ) + 0.5)) };
        s32 any;
        if (params_box_outside(&job->params, bmin, bmax, job->bandX, job->bandY, &any) != 0) {
            continue;
        }
        if (b->numVerts + n > C1_VERTS || b->numTris + sub * sub * 2 > MAX_BATCH_TRIANGLES) {
            core1_flush(b, &job->state, &job->params, 0);
        }
        if (t->scales != NULL) {
            water_tile_verts(w, t, &b->verts[b->numVerts]);
        } else {
            water_flat_verts(w, t, &b->verts[b->numVerts]);
        }
        if (any) {
            const s32 before = b->numTris;
            water_job_split(b, job, side);
            b->numVerts += b->numTris != before ? n : 0;
        } else {
            u16 *index = &b->index[b->numTris * 3];
            for (r = 0, k = b->numVerts; r < sub; r++, k++) {
                for (c = 0; c < sub; c++, k++, index += 6) {
                    index[0] = (u16) k;
                    index[1] = index[4] = (u16) (k + side);
                    index[2] = index[3] = (u16) (k + 1);
                    index[5] = (u16) (k + side + 1);
                }
            }
            b->numTris += sub * sub * 2;
            b->numVerts += n;
        }
    }
    core1_flush(b, &job->state, &job->params, 0);
}

static void water_job_call(void *payload) {
    const WaterJob *job = (const WaterJob *) payload;
    core1_start(sC1Buf, TRUE, (s32) job->hashed);
    water_job_make(sC1Buf, job);
    core1_finish(sC1Buf, job->hash, 0);
}

/* native_water_kit's record queued. FALSE: no memory for the call (the walk does it). */
static NOINLINE s32 water_job_queue(const PortWaterKit *w, const GfxDrawState *state, const GfxModelParams *params,
                                    float bandX, float bandY) {
    WaterJob *job;
    if (sTrackPending) {
        track_flush();
    }
    flush_batch(); // What came before goes first
    OPAQUE_FLUSH();
    job = (WaterJob *) remote_begin(water_job_call, WATER_JOB_BYTES(w->count));
    if (job == NULL) {
        return FALSE;
    }
    job->state = *state;
    job->params = *params;
    job->bandX = bandX;
    job->bandY = bandY;
    job->hashed = 0;
    __builtin_memcpy(&job->w, w, __builtin_offsetof(PortWaterKit, tiles) + (u32) w->count * sizeof(PortWaterTile));
#if PLAT_DEBUG_TOOLS
    if (UNLIKELY(sKitCore1Check)) {
        core1_start(sC1CheckBuf, FALSE, TRUE);
        water_job_make(sC1CheckBuf, job);
        job->hash = sC1CheckBuf->hash;
        job->hashed = 1;
        if (sKitCore1Check == 2 && sC1BreakEpoch[0] != plat_checks_epoch()) {
            sC1BreakEpoch[0] = plat_checks_epoch();
            job->w.u++; // Rule K6
        }
    }
#endif
    sC1Queued++;
    remote_end(job);
    sC1Stats[0]++;
    return TRUE;
}

/******************************** Track batches past the guard band ********************************/

typedef struct TrackSplit {
    void *mesh;
    const Vertex *src;
    const Triangle *tris;
    u16 numTris;
    u8 numVerts, oneSided;
} TrackSplit;
/* What a split needs besides the batch */
typedef struct TrackSplitView {
    float bandX, bandY, keepSign;
    s32 cull; // One sided triangles facing away can be left out (2D)
} TrackSplitView;
typedef struct TrackRunOut {
    u16 first, count; // Triangles
} TrackRunOut;

/* Sorts a batch's triangles: runs of those inside the band go in runs, those that cross it in cross. */
static NOINLINE s32 track_split_sort(const TrackSplit *s, const TrackSplitView *view, const GfxModelParams *params,
                                     TrackRunOut *runs, u8 *cross, s32 *numCross) {
    const float *mx = params->mtx[0], *my = params->mtx[1], *mz = params->mtx[2], *mo = params->mtx[3];
    struct { float x, y, w; } at[MAX_VERTICES];
    u8 past[MAX_VERTICES], code[MAX_VERTICES];
    s32 i, open = -1, numRuns = 0, n = 0;
    const s32 cull = s->oneSided && view->cull;
    for (i = 0; i < s->numVerts; i++) {
        const float x = s->src[i].x, y = s->src[i].y, z = s->src[i].z;
        const float cx = x * mx[0] + y * my[0] + z * mz[0] + mo[0], cy = x * mx[1] + y * my[1] + z * mz[1] + mo[1];
        const float cw = x * mx[3] + y * my[3] + z * mz[3] + mo[3];
        at[i].x = cx;
        at[i].y = cy;
        at[i].w = cw;
        past[i] = (u8) (float_sign(view->bandX * cw - __builtin_fabsf(cx)) |
                        float_sign(view->bandY * cw - __builtin_fabsf(cy)) | float_sign(cw - 1e-3f));
        code[i] = (u8) clip_outcode(cx, cy, cw);
    }
    for (i = 0; i < s->numTris; i++) {
        const Triangle *t = &s->tris[i];
        const s32 v0 = t->vi0 & (MAX_VERTICES - 1), v1 = t->vi1 & (MAX_VERTICES - 1), v2 = t->vi2 & (MAX_VERTICES - 1);
        s32 in = FALSE;
        if (((t->flags & BACKFACE_DRAW) == 0) == s->oneSided) {
            if ((past[v0] | past[v1] | past[v2]) == 0) {
                in = TRUE;
            } else if ((code[v0] & code[v1] & code[v2]) == 0) {
                float det = 1.0f;
                if (cull) {
                    det = (at[v0].x * (at[v1].y * at[v2].w - at[v2].y * at[v1].w) -
                           at[v0].y * (at[v1].x * at[v2].w - at[v2].x * at[v1].w) +
                           at[v0].w * (at[v1].x * at[v2].y - at[v2].x * at[v1].y)) * view->keepSign;
                }
                if (det > 0.0f) {
                    cross[n++] = (u8) i;
                }
            }
        }
        if (in && open < 0) {
            open = i;
        } else if (!in && open >= 0) {
            runs[numRuns].first = (u16) open;
            runs[numRuns++].count = (u16) (i - open);
            open = -1;
        }
    }
    if (open >= 0) {
        runs[numRuns].first = (u16) open;
        runs[numRuns++].count = (u16) (s->numTris - open);
    }
    *numCross = n;
    return numRuns;
}

/* A track vertex with a triangle's texture coordinates, finished. */
static void track_split_corner(GfxVertex *out, const Vertex *v, TexCoords uv, const GfxModelParams *params) {
    GfxModelVertex mv;
    mv.x = v->x;
    mv.y = v->y;
    mv.z = v->z;
    mv.one = 1;
    mv.u = uv.u;
    mv.v = uv.v;
    mv.r = v->r;
    mv.g = v->g;
    mv.b = v->b;
    mv.a = v->a;
    gfx_model_to_vertex(out, &mv, params);
}

/* One material's whole parts, then its batches to split. */
typedef struct TrackJob {
    GfxDrawState state;
    GfxModelParams params;
    TrackSplitView view;
    u32 hash, hashed;
    s32 numParts, partTris, numSplits;
} TrackJob;

static void track_job_make(Core1Buf *b, const TrackJob *job) {
    const GfxMeshPart *parts = (const GfxMeshPart *) (job + 1);
    const TrackSplit *splits = (const TrackSplit *) (parts + job->numParts);
    TrackRunOut runs[MAX_BATCH_TRIANGLES / 2 + 1];
    u8 cross[MAX_BATCH_TRIANGLES];
    s32 i, k, q, numRuns, numCross;
    __builtin_memcpy(b->parts, parts, (u32) job->numParts * sizeof(*parts));
    b->numParts = job->numParts;
    b->partTris = job->partTris;
    for (i = 0; i < job->numSplits; i++) {
        const TrackSplit *s = &splits[i];
        numRuns = track_split_sort(s, &job->view, &job->params, runs, cross, &numCross);
        for (k = 0; k < numRuns; k++) {
            GfxMeshPart *p;
            if (b->numParts == GFX_MAX_MESH_PARTS || b->partTris + runs[k].count > MESH_BATCH_TRIANGLES) {
                core1_flush(b, &job->state, &job->params, 1);
            }
            p = &b->parts[b->numParts++];
            p->mesh = s->mesh;
            p->firstIndex = runs[k].first * 3;
            p->numTriangles = runs[k].count;
            b->partTris += runs[k].count;
        }
        for (k = 0; k < numCross; k++) {
            const Triangle *t = &s->tris[cross[k]];
            const u8 idx[3] = { t->vi0, t->vi1, t->vi2 };
            const TexCoords uv[3] = { t->uv0, t->uv1, t->uv2 };
            if (b->numCrossVerts + 3 > C1_CROSS) {
                core1_flush(b, &job->state, &job->params, 1);
            }
            for (q = 0; q < 3; q++) {
                b->crossIndex[b->numCrossTris * 3 + q] = (u16) b->numCrossVerts;
                track_split_corner(&b->crossVerts[b->numCrossVerts++], &s->src[idx[q] & (MAX_VERTICES - 1)], uv[q],
                                   &job->params);
            }
            b->numCrossTris++;
        }
    }
    core1_flush(b, &job->state, &job->params, 1);
}

static void track_job_call(void *payload) {
    const TrackJob *job = (const TrackJob *) payload;
    core1_start(sC1Buf, TRUE, (s32) job->hashed);
    track_job_make(sC1Buf, job);
    core1_finish(sC1Buf, job->hash, 1);
}

/* FALSE: no memory for the call (the walk does it). */
static NOINLINE s32 track_job_queue(const GfxDrawState *state, const GfxModelParams *params, const TrackSplitView *view,
                                    const GfxMeshPart *parts, s32 numParts, s32 partTris, const TrackSplit *splits,
                                    s32 numSplits) {
    TrackJob *job = (TrackJob *) remote_begin(track_job_call, sizeof(TrackJob) + (u32) numParts * sizeof(*parts) +
                                                                  (u32) numSplits * sizeof(*splits));
    if (job == NULL) {
        return FALSE;
    }
    job->state = *state;
    job->params = *params;
    job->view = *view;
    job->hashed = 0;
    job->numParts = numParts;
    job->partTris = partTris;
    job->numSplits = numSplits;
    __builtin_memcpy(job + 1, parts, (u32) numParts * sizeof(*parts));
    __builtin_memcpy((GfxMeshPart *) (job + 1) + numParts, splits, (u32) numSplits * sizeof(*splits));
#if PLAT_DEBUG_TOOLS
    if (UNLIKELY(sKitCore1Check)) {
        core1_start(sC1CheckBuf, FALSE, TRUE);
        track_job_make(sC1CheckBuf, job);
        job->hash = sC1CheckBuf->hash;
        job->hashed = 1;
        if (sKitCore1Check == 2 && sC1BreakEpoch[1] != plat_checks_epoch() && job->hash != C1_HASH_NOTHING) {
            sC1BreakEpoch[1] = plat_checks_epoch();
            job->view.bandX = job->view.bandY = 0.0f; // Rule K6: no triangle fits the band
        }
    }
#endif
    sC1Queued++;
    remote_end(job);
    sC1Stats[1]++;
    return TRUE;
}

static COLD void core1_log_600(void) {
    if ((sC1Stats[0] | sC1Stats[1]) == 0) {
        return;
    }
    plat_log("kits on core 1 (DKR_KIT_CORE1 %d): %u water sheets, %u track materials; check%s water %u, %u wrong; track "
             "%u, %u wrong", (int) sKitCore1, (unsigned) sC1Stats[0], (unsigned) sC1Stats[1],
             sKitCore1Check == 2 ? " (broken on purpose)" : "", (unsigned) sC1CheckTotals[0],
             (unsigned) sC1CheckTotals[1], (unsigned) sC1CheckTotals[2], (unsigned) sC1CheckTotals[3]);
    sC1Stats[0] = sC1Stats[1] = 0;
    __builtin_memset(sC1CheckTotals, 0, sizeof(sC1CheckTotals));
}
