/*
 * P93 item 6 (included by gfx_rdp.c): the water kit's renderer side and the walk's test for boxes off the screen.
 *
 * DKR_WATER_KIT (default 0): the see-through water near the camera comes as one matrix and one record that lists its
 * tiles (port_drawtag.h PORT_WATER_TAG, src/waves.c water_kit_draw). A tile whose box is off the screen costs its box
 * test alone. The others get their heights and colours here (wave_k_heights' sums in the same order) and go to the GPU's
 * vertex maths in one draw; in a tile that reaches past the guard band, the triangles off the screen are dropped and
 * only those that cross the band take the CPU path.
 * DKR_WATER_KIT_CHECK=1 (test builds): each tile's vertices against those the game's own loop made, and its texture
 * coordinates against the game's triangles. =2 (rule K6): one tile in each race reads its heights a step late.
 *
 * DKR_BOX_SCREEN (default 0; 1 opaque track, 2 see-through track, 3 both): a track batch near the camera that the GPU
 * can't take (its box crosses the guard band) is left out when its box is off the screen, before its vertices are
 * transformed. DKR_BOX_SCREEN_CHECK=1 (test builds): each batch left out has every vertex tested against the edge its
 * box is past. =2 (rule K6): one batch in each race is taken for off the screen when it isn't.
 */
static u32 sWaterStats[6];     // Tiles left out, whole on the GPU, split; triangles to the GPU, to the CPU; records
static u32 sWaterCheckStats[2]; // Tiles compared, wrong
static u32 sWaterBreakEpoch = ~0u, sWaterShown;
static u32 sBoxScreenStats[4]; // Batches left out, opaque and see-through; compared, wrong
static u32 sBoxScreenBreakEpoch = ~0u;

/* The edges of the screen (vertex_outcode's bits) a point in clip space lies past. */
static inline u32 clip_outcode(float x, float y, float w) {
    return float_sign(w - x) | (float_sign(x + w) << 1) | (float_sign(w - y) << 2) | (float_sign(y + w) << 3) |
           ((float_sign(1e-3f - w) ^ 1u) << 4);
}

static inline u32 params_outcode(const GfxModelParams *p, float x, float y, float z, float *cx, float *cy, float *cw) {
    *cx = x * p->mtx[0][0] + y * p->mtx[1][0] + z * p->mtx[2][0] + p->mtx[3][0];
    *cy = x * p->mtx[0][1] + y * p->mtx[1][1] + z * p->mtx[2][1] + p->mtx[3][1];
    *cw = x * p->mtx[0][3] + y * p->mtx[1][3] + z * p->mtx[2][3] + p->mtx[3][3];
    return clip_outcode(*cx, *cy, *cw);
}

/* The edges of the screen that all of the box is past (0: it may be on it); *any: some of it is past the band. */
static NOINLINE u32 params_box_outside(const GfxModelParams *p, const s16 *bmin, const s16 *bmax, float bandX,
                                       float bandY, s32 *any) {
    float ends[3][2][3]; // Each axis's part of x, y and w at both ends of the box (the third with the matrix's own)
    u32 all = 0x1F, out = 0;
    s32 i, k;
    for (i = 0; i < 3; i++) {
        for (k = 0; k < 3; k++) {
            const float m = p->mtx[i][k == 2 ? 3 : k], o = i == 2 ? p->mtx[3][k == 2 ? 3 : k] : 0.0f;
            ends[i][0][k] = bmin[i] * m + o;
            ends[i][1][k] = bmax[i] * m + o;
        }
    }
    for (i = 0; i < 8 && (all != 0 || out == 0); i++) {
        const float *x = ends[0][i & 1], *y = ends[1][(i >> 1) & 1], *z = ends[2][i >> 2];
        const float cx = x[0] + y[0] + z[0], cy = x[1] + y[1] + z[1], cw = x[2] + y[2] + z[2];
        if (all != 0) {
            all &= clip_outcode(cx, cy, cw);
        }
        out |= float_sign(bandX * cw - __builtin_fabsf(cx)) | float_sign(bandY * cw - __builtin_fabsf(cy)) |
               float_sign(cw - 1e-3f);
    }
    *any = (s32) out;
    return all;
}

static NOINLINE COLD void box_screen_check(const GfxModelParams *params, const Vertex *vtx, s32 numVerts, u32 all) {
    s32 i;
    for (i = 0; i < numVerts; i++) {
        float cx, cy, cw;
        all &= params_outcode(params, vtx[i].x, vtx[i].y, vtx[i].z, &cx, &cy, &cw);
    }
    sBoxScreenStats[2]++;
    sBoxScreenStats[3] += all == 0;
    plat_check_report("box off the screen", all == 0); /* the race's checks_run / checks_wrong (CSV "chk" cells) */
}

/* native_track: a batch the GPU can't take, wholly off the screen. */
static NOINLINE s32 track_box_off_screen(const GfxModelParams *params, const s16 *bmin, const s16 *bmax,
                                         const Vertex *vtx, s32 numVerts) {
    s32 any;
    u32 all;
    if (UNLIKELY(sGxMirrorOn)) {
        return FALSE;
    }
    all = params_box_outside(params, bmin, bmax, 1.0f, 1.0f, &any);
    if (UNLIKELY(sBoxScreenCheck)) {
        if (all != 0) {
            box_screen_check(params, vtx, numVerts, all);
        } else if (sBoxScreenCheck == 2 && sBoxScreenBreakEpoch != plat_checks_epoch()) {
            sBoxScreenBreakEpoch = plat_checks_epoch(); // Rule K6: one on the screen taken for off it (drawn all the same)
            box_screen_check(params, vtx, numVerts, 1);
        }
    }
    if (all == 0) {
        return FALSE;
    }
    sBoxScreenStats[sDrawKind == PORT_DRAW_TRACK ? 0 : 1]++;
    return TRUE;
}

/* A tile's vertices in the sheet's matrix. */
static NOINLINE void water_tile_verts(const PortWaterKit *w, const PortWaterTile *t, GfxModelVertex *out) {
    const s32 sub = w->sub, tc = w->tileCount;
    const float magnitude = w->magnitude, unk44 = w->unk44, unk48 = w->unk48, temp = (1.0f - unk44) / 255.0f;
    const float *heights = w->heights, *scales = t->scales;
    const u8 *colours = w->colours + t->colour;
    s16 xs[PORT_WATER_MAX_SUB + 1], us[PORT_WATER_MAX_SUB + 1];
    s32 i, j, row = t->gridZ;
    for (j = 0; j <= sub; j++) {
        xs[j] = (s16) (t->x + (s16) ((j * w->stepX) + 0.5)); // waves_init's grid
        us[j] = (s16) (w->u + j * w->stepU);
    }
    for (i = 0; i <= sub; i++, colours += w->colourStride) {
        const s16 *index = w->indices + (row * tc + t->gridX) * 2, *rowEnd = w->indices + (row + 1) * tc * 2;
        s16 z = (s16) (t->z + (s16) ((i * w->stepZ) + 0.5)), v = (s16) (w->v + i * w->stepV);
        for (j = 0; j <= sub; j++, out++) {
            float y = (heights[index[0]] + heights[index[1]]) * magnitude;
            s32 c = colours[j] << 1;
            u32 grey, alpha;
            y *= *scales++;
            if (c < 255) {
                y *= unk44 + ((float) c * temp);
            }
            c += (s32) (y * unk48);
            c = c > 255 ? 255 : c < 0 ? 0 : c;
            c += ((255 - c) * t->shade) >> 7;
            grey = c < 192 ? 255 : ((255 - c) * 4) & 255;
            alpha = c < 64 ? (c * 4) & 255 : 255;
            out->x = xs[j];
            out->y = (s16) (t->y + (s16) y);
            out->z = z;
            out->one = 1;
            out->u = us[j];
            out->v = v;
            out->r = out->g = out->b = (u8) grey;
            out->a = (u8) alpha;
            index += 2;
            if (index >= rowEnd) {
                index -= tc * 2;
            }
        }
        if (++row >= tc) {
            row -= tc;
        }
    }
}

/* A flat quarter: D_8012A028's four corners (transparent black at height 0), in the order of a one square tile. */
static void water_flat_verts(const PortWaterKit *w, const PortWaterTile *t, GfxModelVertex *out) {
    s32 i;
    for (i = 0; i < 4; i++, out++) {
        s32 col = (i & 1) * w->sub, row = (i >> 1) * w->sub;
        out->x = (s16) (t->x + (s16) ((col * w->stepX) + 0.5));
        out->y = t->y;
        out->z = (s16) (t->z + (s16) ((row * w->stepZ) + 0.5));
        out->one = 1;
        out->u = (s16) (w->u + col * w->stepU);
        out->v = (s16) (w->v + row * w->stepV);
        out->r = out->g = out->b = 0;
        out->a = 255;
    }
}

static NOINLINE COLD void water_check(const PortWaterKit *w, const PortWaterTile *t, const GfxModelVertex *verts) {
    const Vertex *ref = (const Vertex *) t->check;
    const Triangle *tris = (const Triangle *) w->checkTris;
    PortWaterKit late;
    static GfxModelVertex sLate[(PORT_WATER_MAX_SUB + 1) * (PORT_WATER_MAX_SUB + 1)];
    s32 i, k, side = w->sub + 1, wrong = 0, broken = FALSE;
    const char *what = "";
    if (sWaterCheck == 2 && sWaterBreakEpoch != plat_checks_epoch()) {
        late = *w;
        late.heights++;
        water_tile_verts(&late, t, sLate); // Rule K6: every height a step late, in the compare alone
        verts = sLate;
        broken = TRUE;
    }
    for (i = 0; i < side * side; i++) {
        const GfxModelVertex *v = &verts[i];
        if ((s16) (v->x - t->x) != ref[i].x || (s16) (v->z - t->z) != ref[i].z) {
            wrong = 1, what = "place";
        }
        if ((s16) (v->y - t->y) != ref[i].y) {
            wrong = 1, what = "height";
        }
        if (v->r != ref[i].r || v->g != ref[i].g || v->b != ref[i].b || v->a != ref[i].a) {
            wrong = 1, what = "colour";
        }
    }
    for (i = 0; i < w->sub * w->sub * 2; i++) {
        const Triangle *tri = &tris[i];
        s32 first = (i / (w->sub * 2)) * side; // The strip's first vertex
        const u8 at[3] = { tri->vi0, tri->vi1, tri->vi2 };
        const TexCoords uv[3] = { tri->uv0, tri->uv1, tri->uv2 };
        for (k = 0; k < 3; k++) {
            if (verts[first + at[k]].u != uv[k].u || verts[first + at[k]].v != uv[k].v) {
                wrong = 1, what = "texture coordinate";
            }
        }
    }
    if (broken && wrong) {
        sWaterBreakEpoch = plat_checks_epoch(); // (Kept armed over still water)
    }
    sWaterCheckStats[0]++;
    sWaterCheckStats[1] += (u32) wrong;
    plat_check_report("water kit", wrong); /* the race's checks_run / checks_wrong (CSV "chk" cells) */
    if (wrong && sWaterShown < 5) {
        sWaterShown++;
        plat_log("water kit check: a tile's %s differs from the game's own%s, frame %d", what,
                 broken ? " (broken on purpose, DKR_WATER_KIT_CHECK=2)" : "", (int) sFrameCount);
    }
}

static void water_gpu_flush(const GfxDrawState *state, const GfxModelParams *params, s32 numVerts, s32 numTris) {
    if (numTris > 0) {
        gfx_split_draw_model(state, params, sNGpuVerts, numVerts, sNGpuIndices[0], numTris);
        prof_count(PROF_TRIANGLES, numTris);
        prof_count(PROF_DRAWS, 1);
        sMix.kinds[sDrawKind].draws++;
        sMix.kinds[sDrawKind].tris += (unsigned long) numTris;
        sWaterStats[3] += (u32) numTris;
    }
}

/*
 * A tile that reaches past the guard band (bandX 0: a frame without the GPU's vertex maths): its triangles inside the
 * band go in index for the GPU, those that cross it to the CPU path's batch, and those with their corners all past one
 * edge of the screen nowhere. The corners are laid out in rows of side, base being the first one's index in the draw.
 * Returns how many went in index.
 */
static NOINLINE s32 water_split_tile(const GfxDrawState *state, const GfxModelParams *params, float bandX, float bandY,
                                     const GfxModelVertex *verts, s32 side, s32 base, u16 *index, s32 *cpuTris) {
    float at[(PORT_WATER_MAX_SUB + 1) * (PORT_WATER_MAX_SUB + 1)][3], col[PORT_WATER_MAX_SUB + 1][3];
    u8 past[(PORT_WATER_MAX_SUB + 1) * (PORT_WATER_MAX_SUB + 1)];
    u16 placed[(PORT_WATER_MAX_SUB + 1) * (PORT_WATER_MAX_SUB + 1)];
    const float *mx = params->mtx[0], *my = params->mtx[1], *mz = params->mtx[2], *mo = params->mtx[3];
    u32 generation = sBatchGeneration;
    s32 r, c, k, n = 0, vi;
    for (c = 0; c < side; c++) {
        float x = verts[c].x; // (A column's x is the same in every row, a row's z in every column)
        col[c][0] = x * mx[0];
        col[c][1] = x * mx[1];
        col[c][2] = x * mx[3];
    }
    for (r = 0, vi = 0; r < side; r++) {
        float z = verts[vi].z, zx = z * mz[0] + mo[0], zy = z * mz[1] + mo[1], zw = z * mz[3] + mo[3];
        for (c = 0; c < side; c++, vi++) {
            float y = verts[vi].y, cx = col[c][0] + y * my[0] + zx, cy = col[c][1] + y * my[1] + zy;
            float cw = col[c][2] + y * my[3] + zw;
            at[vi][0] = cx;
            at[vi][1] = cy;
            at[vi][2] = cw;
            past[vi] = (u8) (float_sign(bandX * cw - __builtin_fabsf(cx)) | float_sign(bandY * cw - __builtin_fabsf(cy)) |
                             float_sign(cw - 1e-3f));
        }
    }
    __builtin_memset(placed, 0xFF, sizeof(placed));
    for (r = 0, vi = 0; r < side - 1; r++, vi++) {
        for (c = 0; c < side - 1; c++, vi++) {
            const s32 quad[2][3] = { { vi, vi + side, vi + 1 }, { vi + 1, vi + side, vi + side + 1 } };
            for (k = 0; k < 2; k++) {
                const s32 a = quad[k][0], b = quad[k][1], d = quad[k][2];
                u16 *out;
                s32 q;
                if ((past[a] | past[b] | past[d]) == 0) {
                    index[0] = (u16) (base + a);
                    index[1] = (u16) (base + b);
                    index[2] = (u16) (base + d);
                    index += 3;
                    n++;
                    continue;
                }
                if (clip_outcode(at[a][0], at[a][1], at[a][2]) & clip_outcode(at[b][0], at[b][1], at[b][2]) &
                    clip_outcode(at[d][0], at[d][1], at[d][2])) {
                    continue;
                }
                out = batch_triangle(state);
                if (generation != sBatchGeneration) {
                    generation = sBatchGeneration; // A full batch went, its vertices with it
                    __builtin_memset(placed, 0xFF, sizeof(placed));
                }
                for (q = 0; q < 3; q++) {
                    const s32 corner = quad[k][q];
                    if (placed[corner] == 0xFFFF) {
                        GfxVertex *v;
                        placed[corner] = batch_vertex(&v);
                        gfx_model_to_vertex(v, &verts[corner], params);
                    }
                    out[q] = placed[corner];
                }
                (*cpuTris)++;
            }
        }
    }
    return n;
}

static s32 core1_on(s32 bit); // gfx_core1_kit.inc
static s32 water_job_queue(const PortWaterKit *w, const GfxDrawState *state, const GfxModelParams *params, float bandX,
                           float bandY);

/* The PORT_WATER_TAG at dl[-1], its record's no-op at dl[0]; returns the words used. */
static NOINLINE s32 native_water_kit(const Gfx *dl, s32 remaining) {
    const PortWaterKit *w;
    NMat *mat;
    GfxDrawState state;
    GfxModelParams params;
    float bandX, bandY;
    s32 i, k, gpu, numVerts = 0, numTris = 0, started = FALSE;
    if (remaining < 1) {
        return 0;
    }
    w = (const PortWaterKit *) (uintptr_t) dl[0].words.w1;
    mat = &sNMats[w->mat & (NMAT_MAX - 1)];
    if (!mat->valid || !nmat_textures_ok(mat)) {
        mat->valid = FALSE; // As native_record_body: dropped, and captured again
        gPortNMatBad[w->mat & (NMAT_MAX - 1)] = 1;
        sNDrawStats[2]++;
        return 1;
    }
    gpu = gfxb_model_band(&bandX, &bandY);
    if (REF_ACTIVE() || UNLIKELY(sTracing) || UNLIKELY(sAuditFrame | sGxBigOn | sGxWater) || UNLIKELY(gGfxSweep) ||
        !sGpuTransform) {
        gpu = FALSE; // Every triangle on the screen the CPU's way
    }
    model_params_matrix(g.matrices[g.curMatrix], &params);
    native_gpu_params(mat, TRUE, &state, &params);
    params.pad[0] = 0; // The water isn't lit
    state.cullMode = 0;
    // The vertex slots the strips' loads would have filled: no longer what they held.
    if (sAnyPending) {
        forget_slots(0, (w->sub + 1) * 2);
    }
    g.vertexIndex = 0;
    g.flatVerts &= ~((1ULL << ((w->sub + 1) * 2)) - 1);
    sWaterStats[5]++;
    if (UNLIKELY(sKitCore1 & 1) && gpu && w->checkTris == NULL && core1_on(1) &&
        water_job_queue(w, &state, &params, bandX, bandY)) {
        sNDrawStats[0]++; // P93 (DKR_KIT_CORE1): the backend's thread makes and draws the sheet
        sTriStateValid = FALSE;
        return 1;
    }
    for (i = 0; i < w->count; i++) {
        const PortWaterTile *t = &w->tiles[i];
        const s32 sub = t->scales != NULL ? w->sub : 1, side = sub + 1, n = side * side;
        const s32 boxY = t->scales != NULL ? w->boxY : 0;
        const s16 bmin[3] = { t->x, (s16) (t->y - boxY), t->z };
        const s16 bmax[3] = { (s16) (t->x + (s16) ((w->sub * w->stepX) + 0.5)), (s16) (t->y + boxY),
                              (s16) (t->z + (s16) ((w->sub * w->stepZ) + 0.5)) };
        GfxModelVertex *verts;
        s32 any, r, c, tileTris, cpuTris = 0;
        if (params_box_outside(&params, bmin, bmax, bandX, bandY, &any) != 0) {
            sWaterStats[0]++;
            if (!PLAT_DEBUG_TOOLS || t->check == NULL) {
                continue;
            }
        }
        if (!started) {
            started = TRUE;
            if (sTrackPending) {
                track_flush();
            }
            flush_batch(); // What came before goes first
            OPAQUE_FLUSH();
        }
        if (numVerts + n > NATIVE_MAX_CORNERS || numTris + sub * sub * 2 > MAX_BATCH_TRIANGLES) {
            water_gpu_flush(&state, &params, numVerts, numTris);
            numVerts = numTris = 0;
        }
        verts = &sNGpuVerts[numVerts];
        if (t->scales != NULL) {
            water_tile_verts(w, t, verts);
            if (PLAT_DEBUG_TOOLS && UNLIKELY(t->check != NULL)) {
                water_check(w, t, verts);
            }
        } else {
            water_flat_verts(w, t, verts);
        }
        if (gpu && !any) {
            // Whole: every square's two triangles
            u16 *index = &sNGpuIndices[0][numTris * 3];
            for (r = 0, k = numVerts; r < sub; r++, k++) {
                for (c = 0; c < sub; c++, k++, index += 6) {
                    index[0] = (u16) k;
                    index[1] = index[4] = (u16) (k + side);
                    index[2] = index[3] = (u16) (k + 1);
                    index[5] = (u16) (k + side + 1);
                }
            }
            tileTris = sub * sub * 2;
        } else {
            tileTris = water_split_tile(&state, &params, gpu ? bandX : 0.0f, bandY, verts, side, numVerts,
                                        &sNGpuIndices[0][numTris * 3], &cpuTris);
        }
        if (tileTris > 0) {
            numVerts += n;
            numTris += tileTris;
        }
        sWaterStats[any ? 2 : 1]++;
        sWaterStats[4] += (u32) cpuTris;
        sMix.kinds[sDrawKind].verts += (unsigned long) n;
        sObjTris[sDrawObj] += tileTris + cpuTris;
    }
    water_gpu_flush(&state, &params, numVerts, numTris);
    sNDrawStats[0]++;
    sTriStateValid = FALSE;
    return 1;
}

static COLD void water_log_600(void) {
    if (sWaterStats[5] != 0) {
        plat_log("water kit (DKR_WATER_KIT): %u sheets; tiles %u off the screen, %u whole on the GPU, %u split; triangles "
                 "%u GPU, %u CPU; check%s %u tiles, %u wrong",
                 (unsigned) sWaterStats[5], (unsigned) sWaterStats[0], (unsigned) sWaterStats[1],
                 (unsigned) sWaterStats[2], (unsigned) sWaterStats[3], (unsigned) sWaterStats[4],
                 sWaterCheck == 2 ? " (broken on purpose)" : "", (unsigned) sWaterCheckStats[0],
                 (unsigned) sWaterCheckStats[1]);
        __builtin_memset(sWaterStats, 0, sizeof(sWaterStats));
        sWaterCheckStats[0] = sWaterCheckStats[1] = 0;
    }
    if ((sBoxScreenStats[0] | sBoxScreenStats[1] | sBoxScreenStats[2]) != 0) {
        plat_log("box off the screen (DKR_BOX_SCREEN): %u opaque and %u see-through track batches left out; check%s %u, "
                 "%u wrong",
                 (unsigned) sBoxScreenStats[0], (unsigned) sBoxScreenStats[1],
                 sBoxScreenCheck == 2 ? " (broken on purpose)" : "", (unsigned) sBoxScreenStats[2],
                 (unsigned) sBoxScreenStats[3]);
        __builtin_memset(sBoxScreenStats, 0, sizeof(sBoxScreenStats));
    }
}
