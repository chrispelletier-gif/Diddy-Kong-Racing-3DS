/******************************** 60 Hz picture (S8 / engine P39) ********************************/

/*
 * DKR_INTERP60 (roadmap S8, engine P39; plan: proposals/3ds-interp60-plan.md). The game runs and builds its frames at
 * 30 Hz as always; each frame's GPU commands are run twice, a retrace apart:
 *  1. the in-between picture: every draw moved by its delta (interp.v.pica, dlt rows, ipk.x = 1), which takes where the
 *     draw is in this frame to where it was half a step earlier (1, interpolate) or will be half a step later
 *     (2, extrapolate). The walk (gfx_rdp.c, gfx_interp.c) works the deltas out from the game's matrices of this frame
 *     and the last, one per thing drawn, and sends them in order with the draws (gfxb_interp_call);
 *  2. the real picture: the same commands with ipk.x = 0, exactly what transform.v.pica draws.
 * The frame is made like a stereo frame made once (P33): its commands bind no target and set every setting they use,
 * so the two runs see the same state. Each run gets a short list first (the target and ipk). The second run is only
 * queued once the first, with its copy to the screen buffer, has finished (interp_queue_done, on the GSP's thread):
 * the GSP can run a copy and the next command list at the same time, and both use the one render target.
 * Showing them: two of the three top screen buffers (the triple buffer code). The in-between picture is presented when
 * its copy is done; the real one when its copy is done and the first has reached the screen, else at the next retrace
 * (interp_vblank). So the screen gets one new picture every retrace, and the frames still come every two.
 * The CPU builds each frame once: the cost is the GPU's second picture and a few hundred command words.
 *
 * DKR_INTERP60_ROWS (default 1; 0 is the way above; it needs raw words, DKR_RAW_REGS): no shader of its own. A draw's
 * position is clip = M v and the in-between picture's D M v, so all it takes is D M in the matrix rows' place. The
 * frame's words hold M. Where each matrix row is written (raw_emit_uniforms, the second matrix's mtx2_uniforms_write, a
 * copied kart's words) its place is noted with the row of D M (interp_note). The hand-over swaps all of them into the
 * words before the first run, and interp_queue_done swaps M back, with the GPU idle, before the second. So all programs
 * draw in the frame, and what the mode used to turn off works in it: the kart kit's two-matrix karts, the kart page
 * and copied kart chunks, the slim track, the waves. A draw's delta that differs from the one its matrix was written
 * for (flat draws have none) makes the matrix be written again (interp_draw_now). A frame shown as one picture is run
 * as it was made. DKR_INTERP60_CHECK=1 also reads the finished frame's words back (interp_rows_check): every draw's
 * matrix rows must have been noted. 4 loses one note a frame on purpose (rule K6).
 */

#include "gfx/gfx_interp_math.h"

static int raw_ready_2d(void); // gpu_raw.inc

// Per slot: the two short lists (target, formats, ipk: ~32 words each with FINALIZE). 64 left no spare word, and
// GPUCMD_Add drops overflow silently (a lost FINALIZE runs the GPU off the list), so 128 as EYE_CMD_WORDS (review D).
#define INTERP_LIST_WORDS 128

static shaderProgram_s sProgramI;
static int sProgramIUsable;
static int sUnifLocT[UNIF_COUNT], sUnifLocI[UNIF_COUNT]; // Each program's uniform registers (sUnifLoc is the bound one's)
static int sEyeUniformI = -1;
static int sIpkLoc = -1;
static u32 *sInterpLists[2]; // Per frame slot: INTERP_LIST_WORDS of linear memory
static int sInterpNoLists;
static int sInterpValid;    // The walk's word for this frame: its deltas are good (gfxb_interp_call, GFX_INTERP_END)
static int sInterpIdentity = 1; // The delta in force is the identity
static float sInterpDs[4][4];   // The delta in force for 3D draws, in the 3DS screen's clip space: sInterpDs[c] is dlt[c]
static const float sIdentityRows[4][4] = { { 1, 0, 0, 0 }, { 0, 1, 0, 0 }, { 0, 0, 1, 0 }, { 0, 0, 0, 1 } };
static int sInterpVblankHooked;
static unsigned int sInterpStats[6]; // Pictures in pairs, single (not valid), no buffers, Y waited a retrace, deltas, check misses
static unsigned int sInterpCheckRuns;

/* DKR_INTERP60_ROWS: a matrix row in the frame's words. */
typedef struct InterpNote {
    u32 at;       // The place of a matrix row's words: its command's address, + 0 the first row of it, + 1..3 the next
                  // ones (a second matrix's four rows are one command)
    float v[4];   // The row's words for the other picture: the in-between one's, or the real one's while swapped
} InterpNote;

/* The frame on the GPU (the GSP thread's side, interp_queue_done and interp_vblank). */
typedef struct InterpRun {
    u32 *list[2];          // The two short lists: [0] the in-between picture's (ipk 1), [1] the real one's (ipk 0)
    u32 listWords[2];
    u32 *part[MAX_LIST_PARTS + 1];
    u32 partWords[MAX_LIST_PARTS + 1];
    int numParts;
    u32 *colour;           // The render target's colour buffer, its size and copy flags
    u32 dim, flags;
    int buf[2];            // The top screen buffers (sTriple) of the two pictures
    InterpNote *notes;     // DKR_INTERP60_ROWS: the matrix rows that differ between the two (none: numNotes 0)
    int numNotes;
    void (*citroCb)(gxCmdQueue_s *); // citro3d's own queue callback (onQueueFinish), put back and called at the end
    void *citroUser;
} InterpRun;
static InterpRun sRun;

void C3Di_RenderQueueEnableVBlank(void);

/* Binds the delta-capable program's uniform registers (or transform.v.pica's) for set_unif. */
static void interp_use_locations(int interp) {
    memcpy(sUnifLoc, interp ? sUnifLocI : sUnifLocT, sizeof(sUnifLoc));
}

/* At start-up, after init_transform: interp.v.pica (found in the shader blob by its "ipk" uniform). */
static PLAT_COLD void init_interp(void) {
    static const char *const sNames[] = { "mtx", "camoff", "texa", "texc", "texb", "fogp", "lightv", "dlt" };
    int i;
    memcpy(sUnifLocT, sUnifLoc, sizeof(sUnifLocT));
    shaderProgramInit(&sProgramI);
    // Found by its uniform "ipk", not by its place in the blob (other threads add programs to SHADER_SRC).
    sProgramIUsable = 0;
    for (i = (int) sShaderDvlb->numDVLE - 1; i >= 2 && sProgramTUsable && !sProgramIUsable; i--) {
        if (shaderProgramSetVsh(&sProgramI, &sShaderDvlb->DVLE[i]) == 0 &&
            shaderInstanceGetUniformLocation(sProgramI.vertexShader, "ipk") >= 0) {
            sProgramIUsable = 1;
        } else {
            shaderProgramFree(&sProgramI);
            shaderProgramInit(&sProgramI);
        }
    }
    if (sProgramIUsable) {
        sEyeUniformI = shaderInstanceGetUniformLocation(sProgramI.vertexShader, "eye");
        sIpkLoc = shaderInstanceGetUniformLocation(sProgramI.vertexShader, "ipk");
        for (i = 0; i < UNIF_COUNT; i++) {
            int name = i < UNIF_CAMOFF ? 0 : i < UNIF_DLT ? i - UNIF_CAMOFF + 1 : 7;
            int first = i < UNIF_CAMOFF ? UNIF_MTX : i < UNIF_DLT ? i : UNIF_DLT;
            int loc = shaderInstanceGetUniformLocation(sProgramI.vertexShader, sNames[name]);
            sUnifLocI[i] = loc >= 0 ? loc + (i - first) : -1;
            if (sUnifLocI[i] < 0) {
                sProgramIUsable = 0;
            }
        }
        if (sEyeUniformI < 0 || sIpkLoc < 0) {
            sProgramIUsable = 0;
        }
    }
    for (i = 0; i < 2 && sProgramIUsable; i++) {
        sInterpLists[i] = linearAlloc(INTERP_LIST_WORDS * 4);
        sInterpNoLists |= sInterpLists[i] == NULL;
    }
    plat_log("60 Hz picture: shader %s, uniforms eye %d mtx %d dlt %d ipk %d", sProgramIUsable ? "found" : "NOT usable",
             sEyeUniformI, sUnifLocI[UNIF_MTX], sUnifLocI[UNIF_DLT], sIpkLoc);
}

/******** DKR_INTERP60_ROWS ********/

#define INTERP_NOTES 1536 // 30 KB a frame slot; the busiest replayed race frame has 520 (in_rows_max)
static InterpNote *sIpNotes[2];
static int sIpNotesFailed;
static int sIpCount[2], sIpOver; // Notes this frame, and the frame has more than there is room for
static unsigned int sIpMost;
static int sIpWanted = 1;        // DKR_INTERP60_ROWS
static unsigned int sIpGen;      // The delta in force for 3D draws has this number (0: the identity)
static unsigned int sIpGenLast;  // The last one given out
static unsigned int sIpGenDraw;  // The draw being made's: sIpGen, or 0 for a flat one
static unsigned int sIpGenPut, sIpGenPut2; // What the matrix rows, and the second matrix's, were last noted with
static unsigned int sIpCheckRuns, sIpCheckWrong;

/* Whether frames can be made by their matrix rows. */
static int PLAT_COLD interp_rows_can(void) {
    return sIpWanted && sIpNotes[0] != NULL && sIpNotes[1] != NULL && raw_ready_2d();
}

/* The 60 Hz picture is on and its frames take a program of their own, so no other vertex program draws in them. */
static int PLAT_COLD interp_no_programs(void) {
    return sInterpWanted && !interp_rows_can();
}

/* A matrix's rows (C3D_FVec order in memory: w z y x) in the in-between picture: D M. */
static void PLAT_COLD interp_mid_rows(const C3D_FVec m[4], float out[4][4]) {
    int r, c;
    if (sIpGenDraw == 0) {
        memcpy(out, m, sizeof(float) * 16);
        return;
    }
    for (r = 0; r < 4; r++) {
        const float *d = sInterpDs[r];
        for (c = 0; c < 4; c++) {
            out[r][c] = d[0] * m[0].c[c] + d[1] * m[1].c[c] + d[2] * m[2].c[c] + d[3] * m[3].c[c];
        }
    }
}

/* Row k of the uniform command at p (index word, header, first word, header, the rest) has these words in the
 * in-between picture. */
static void PLAT_COLD interp_note(u32 *p, int k, const float v[4]) {
    InterpNote *n;
    if (sIpCount[sRec] >= INTERP_NOTES) {
        sIpOver = 1;
        return;
    }
    n = &sIpNotes[sRec][sIpCount[sRec]++];
    n->at = (u32) (uintptr_t) p | (u32) k;
    memcpy(n->v, v, sizeof(n->v));
}

/* The matrix in the words is noted with the draw's delta (second: the second one too). */
static void PLAT_COLD interp_rows_put(int second) {
    sIpGenPut = sIpGenDraw;
    if (second) {
        sIpGenPut2 = sIpGenDraw;
    }
}

/* unif_write_twice_now: a row of D M needs all four of M, so they are written together. */
static unsigned PLAT_COLD interp_rows_changed(unsigned changed) {
    return (changed & 0xF) != 0 || sIpGenPut != sIpGenDraw ? changed | 0xF : changed;
}

/* The uniforms raw_emit_uniforms has just written (8 words each, UNIF_MTX's four first, the set once or twice). */
static void PLAT_COLD interp_note_uniforms(unsigned changed) {
    float mid[4][4];
    C3D_FVec m[4];
    int k, t, times = sUnifTwice ? 2 : 1, set = __builtin_popcount(changed) * 8;
    u32 *p = gpuCmdBuf + gpuCmdBufOffset - times * set;
    if ((changed & 0xF) == 0) {
        return;
    }
    for (k = 0; k < 4; k++) {
        m[k] = C3D_FVUnif[GPU_VERTEX_SHADER][sUnifLoc[UNIF_MTX + k]];
    }
    interp_mid_rows(m, mid);
    for (t = 0; t < times; t++) {
        for (k = 0; k < 4; k++) {
            interp_note(p + t * set + k * 8, 0, mid[k]);
        }
    }
    interp_rows_put(0);
}

/* The second matrix's rows, about to be written at p (mtx2_uniforms_write). */
static int PLAT_COLD interp_mtx2_same(void) {
    return sIpGenPut2 == sIpGenDraw;
}

static void PLAT_COLD interp_note_mtx2(u32 *p) {
    float mid[4][4];
    C3D_FVec m[4];
    int k;
    mtx2_rows(m);
    interp_mid_rows(m, mid);
    for (k = 0; k < 4; k++) {
        interp_note(p, k, mid[k]);
    }
    sIpGenPut2 = sIpGenDraw;
}

/* Every noted row changes places with its other picture's (before the first run, and before the second: GSP thread). */
static void interp_swap(InterpNote *n, int count) {
    for (; count > 0; count--, n++) {
        u32 *p = (u32 *) (uintptr_t) (n->at & ~3u), *v = (u32 *) n->v, t;
        int k = (int) (n->at & 3);
        if (k == 0) {
            t = p[2], p[2] = v[0], v[0] = t;
            p += 3; // (the command's header is between its first word and the rest)
        } else {
            p += 3 + k * 4;
            t = p[0], p[0] = v[0], v[0] = t;
        }
        t = p[1], p[1] = v[1], v[1] = t;
        t = p[2], p[2] = v[2], v[2] = t;
        t = p[3], p[3] = v[3], v[3] = t;
    }
}

#ifndef PORT_RELEASE
/*
 * DKR_INTERP60_CHECK: the finished frame's words read as the GPU does. Each write of the matrix's or second matrix's
 * rows that a draw then uses must be a noted one: a matrix written some other way (citro3d's own uniform writes, a new
 * draw path) would stand still in the in-between picture. The second matrix's rows are other programs' too (the waves'
 * tables), so only a write of exactly those four counts as one. The notes are in the words' order, but for the parts
 * of a split list (a frame made for two runs has none).
 */
static void PLAT_COLD interp_rows_check(const FrameSlot *slot, const InterpNote *notes, int count) {
    int part, k, wrong = 0, bad = 0xF; // bad: matrix rows written without a note since they last were with one
    const InterpNote *n = notes, *end = notes + count;
    for (part = 0; part < slot->numParts; part++) {
        const u32 *w = slot->partAddr[part];
        u32 i = 0, size = slot->partWords[part];
        while (i + 2 <= size) {
            u32 header = w[i + 1], reg = header & 0x3FF, extra = (header >> 20) & 0xFF;
            if (reg == GPUREG_VSH_FLOATUNIFORM_CONFIG && extra == 0 && i + 4 <= size) {
                u32 first = w[i] & 0xFF, rows = (((w[i + 3] >> 20) & 0xFF) + 1) / 4;
                int noted = n < end && (n->at & ~3u) == (u32) (uintptr_t) (w + i);
                for (k = 0; k < 4; k++) {
                    u32 loc = (u32) sUnifLocT[UNIF_MTX + k];
                    if (loc >= first && loc < first + rows) {
                        bad = noted ? bad & ~(1 << k) : bad | 1 << k;
                    }
                }
                wrong += (int) first == sMtx2Loc && rows == 4 && !noted;
                while (n < end && (n->at & ~3u) == (u32) (uintptr_t) (w + i)) {
                    n++;
                }
            } else if (reg == GPUREG_DRAWELEMENTS || reg == GPUREG_DRAWARRAYS) {
                wrong += bad != 0;
            }
            i += 2 + extra + (extra & 1);
        }
    }
    wrong += n != end; // A note whose words aren't in the frame
    sIpCheckRuns++;
    sIpCheckWrong += wrong != 0;
    plat_check_report("60 Hz picture rows", wrong != 0);
    if (wrong && sIpCheckWrong <= 3) {
        plat_log("60 Hz picture rows: frame %d WRONG, %d draws or matrices without a note, %d notes left of %d",
                 sFrameCount, wrong, (int) (end - n), count);
    }
}
#endif

/* The GPU is free for the next frame: no picture of the last one still to be queued or drawn (wait_for_gpu). */
static inline int interp_gpu_free(void) {
    return sInterpChain != 1 && sInterpChain != 2;
}

/* DKR_INTERP60_CHECK: a test vertex moved by the walk's delta and put on the screen, against put on the screen and
 * moved by the converted one (gfx_interp_math.h). */
PLAT_COLD static void interp_check(const float d[4][4], const float rows[4][4], float s) {
    int miss = gfx_interp_screen_check(d, rows, s);
    sInterpCheckRuns++;
    sInterpStats[5] += miss;
    plat_check_report("60 Hz picture backend", miss); // The race's checks_run / checks_wrong (CSV "chk" cells)
}

/* The walk's calls (gfx_backend.h): a delta for the draws after it, or the frame's verdict just before its end. */
void gfxb_interp_call(void *payload) {
    const GfxInterpCall *c = (const GfxInterpCall *) payload;
    if (c->kind == GFX_INTERP_END_VALID || c->kind == GFX_INTERP_END_NOT) {
        sInterpValid = c->kind == GFX_INTERP_END_VALID;
        return;
    }
    if (!sInterpFrame) {
        return;
    }
    if (c->kind == GFX_INTERP_IDENTITY) {
        sInterpIdentity = 1;
        sIpGen = 0;
        return;
    }
    gfx_interp_to_screen(c->d, sScale3D, sInterpDs, sInterpCheck == 2);
    sInterpIdentity = 0;
    sIpGen = ++sIpGenLast;
    sInterpStats[4]++;
    if (sInterpCheck) {
        interp_check(c->d, sInterpDs, sScale3D);
    }
}

/* Per draw (set_all_state), in a frame made for two runs: the delta rows, the identity for flat draws. */
static void PLAT_COLD __attribute__((noinline)) interp_draw_now(int flat) {
    const float (*d)[4] = (flat || sInterpIdentity) ? sIdentityRows : (const float (*)[4]) sInterpDs;
    int c;
    if (sInterpRows) {
        sIpGenDraw = flat ? 0 : sIpGen;
        if (sIpGenDraw != sIpGenPut) {
            sUnifChanged |= 0xF; // The matrix's rows again (unif_write_twice): the same ones, noted with this delta
        }
        return;
    }
    for (c = 0; c < 4; c++) {
        set_unif(UNIF_DLT + c, d[c][0], d[c][1], d[c][2], d[c][3]);
    }
}

/* The switches, with the frame's others (read_switches). */
static void interp_read_switches(void) {
    int wanted = plat_switch("DKR_INTERP60", 0);
    sInterpCheck = plat_switch("DKR_INTERP60_CHECK", 0);
    sIpWanted = plat_switch("DKR_INTERP60_ROWS", 1) != 0;
    if ((wanted == 1 || wanted == 2) && sIpWanted && sIpNotes[0] == NULL && !sIpNotesFailed) {
        sIpNotes[0] = malloc(sizeof(InterpNote) * INTERP_NOTES * 2);
        sIpNotes[1] = sIpNotes[0] != NULL ? sIpNotes[0] + INTERP_NOTES : NULL;
        sIpNotesFailed = sIpNotes[0] == NULL;
        plat_log("60 Hz picture: room for %d matrix rows a frame %s", INTERP_NOTES,
                 sIpNotesFailed ? "NOT had, the delta shader draws it" : "taken");
    }
    if (wanted != sInterpWanted) {
        plat_log("60 Hz picture: %s", wanted == 1 ? "on (interpolated)" : wanted == 2 ? "on (extrapolated)" : "off");
    }
    sInterpWanted = wanted == 1 || wanted == 2 ? wanted : 0;
    if (!sInterpWanted && sInterpVblankHooked && sInterpChain == 0) {
        C3Di_RenderQueueEnableVBlank(); // citro3d's own retrace counter back
        sInterpVblankHooked = 0;
    }
}

/* Whether the frame about to be built is made for two runs (gfxb_start_frame, after apply_screen_mode). */
static int interp_frame_wanted(void) {
    static int sWhy = -1;
    int why = !sInterpWanted                                           ? 0
              : !sProgramIUsable || sInterpNoLists                     ? 1
              : !(sTransformWanted && sProgramTUsable && !sTransformHung) ? 2
              : sStereo || s800                                        ? 3
              : plat_frame_retraces() != 2                             ? 4
              : sSplitMode != 0 || sRecentOn || sSnapshotPending ? 5
              : sTripleFail                                            ? 6
                                                                       : -2;
    if (why != sWhy && sInterpWanted) {
        static const char *const sWhyText[] = { "", "no shader", "GPU vertex maths off", "3D or 800 pixels",
                                                "not at the 30 fps cap", "a diagnostic is on", "no third screen buffer" };
        plat_log("60 Hz picture: %s", why == -2 ? "two pictures a frame" : sWhyText[why]);
    }
    sWhy = why;
    sInterpRows = why == -2 && interp_rows_can();
    sIpCount[sRec] = 0;
    sIpOver = 0;
    sIpGen = sIpGenDraw = 0;
    sIpGenPut = sIpGenPut2 = ~0u; // Nothing noted yet: the first draw writes its matrix
    return why == -2;
}

/* The short list before a run: the target, its formats, and ipk. */
static u32 interp_list(u32 *at, float k, u32 **start) {
    C3D_FVec v;
    u32 *words;
    u32 n;
    bind_target(sTarget);
    bind_target_formats(sTarget);
    v.x = k;
    v.y = 0.0f;
    v.z = 0.0f;
    v.w = 0.0f;
    if (!sInterpRows) {
        GPUCMD_AddWrite(GPUREG_VSH_FLOATUNIFORM_CONFIG, 0x80000000u | (u32) sIpkLoc);
        GPUCMD_AddWrites(GPUREG_VSH_FLOATUNIFORM_DATA, (u32 *) v.c, 4);
    }
    GPUCMD_Split(&words, &n);
    *start = words;
    (void) at;
    return n;
}

/* gfxb_end_frame, where a stereo frame made once makes its eyes' lists: the rest of the frame becomes a part, and the
 * two short lists are made. Returns 0 if they couldn't be (the frame is then drawn once, with the real picture's list
 * if there is one). */
static int interp_lists(FrameSlot *slot) {
    u32 *body, bodyWords, *saved, savedSize;
    u32 *lists = sInterpLists[slot - sSlots];
    if (lists == NULL || slot->numParts + 1 > MAX_LIST_PARTS || !C3Di_SplitFrame(&body, &bodyWords)) {
        return 0;
    }
    slot->partAddr[slot->numParts] = body;
    slot->partWords[slot->numParts++] = bodyWords;
    saved = gpuCmdBuf;
    savedSize = gpuCmdBufSize;
    GPUCMD_SetBuffer(lists, INTERP_LIST_WORDS, 0);
    sRun.listWords[0] = interp_list(lists, 1.0f, &sRun.list[0]);
    sRun.listWords[1] = interp_list(lists, 0.0f, &sRun.list[1]);
    GPUCMD_SetBuffer(saved, savedSize, 0);
    return 1;
}

/* GSP thread: what libctru's swap does for the top screen (the pictures shown count), then buffer i presented. */
static void interp_present(int i) {
    u64 now = svcGetSystemTick();
    int pending = gspIsPresentPending(GSP_SCREEN_TOP);
    if (pending) {
        sSwapReplaced++;
    }
    plat_shown_swap(&sShown, pending, now, SYSCLOCK_ARM11 / 1000000);
    sSwapGapUs = sLastSwapTick != 0 ? (unsigned int) ((now - sLastSwapTick) / (SYSCLOCK_ARM11 / 1000000)) : 0;
    sLastSwapTick = now;
    sSwapCount++;
    triple_present_buf(i, false);
}

/* GSP thread: the queue has finished a run. */
static void interp_queue_done(gxCmdQueue_s *queue) {
    int i;
    if (sInterpChain == 1) {
        // The in-between picture is in its screen buffer: shown at the next retrace. The real picture's run now.
        interp_present(sRun.buf[0]);
        sInterpChain = 2;
        interp_swap(sRun.notes, sRun.numNotes); // DKR_INTERP60_ROWS: the real picture's matrices back in the words
        GX_ProcessCommandList(sRun.list[1], sRun.listWords[1] * 4, 0); // Flushed with the first run
        for (i = 0; i < sRun.numParts; i++) {
            GX_ProcessCommandList(sRun.part[i], sRun.partWords[i] * 4, sRun.numNotes != 0 ? GX_CMDLIST_FLUSH : 0);
        }
        GX_DisplayTransfer(sRun.colour, sRun.dim, (u32 *) sTriple[sRun.buf[1]], sRun.dim, sRun.flags);
        return;
    }
    if (sInterpChain == 2) {
        queue->callback = sRun.citroCb;
        queue->user = sRun.citroUser;
        if (!gspIsPresentPending(GSP_SCREEN_TOP)) {
            interp_present(sRun.buf[1]);
            sInterpChain = 0;
        } else {
            sInterpChain = 3; // interp_vblank, once the in-between picture is on the screen
        }
        if (sRun.citroCb != NULL) {
            sRun.citroCb(queue); // citro3d's: the GPU time of both runs
        }
    }
}

/* GSP thread, every retrace while the 60 Hz picture is on: the real picture, if it waits for the in-between one. */
static void interp_vblank(void *unused) {
    (void) unused;
    if (sInterpChain == 3 && !gspIsPresentPending(GSP_SCREEN_TOP)) {
        sInterpStats[3]++;
        interp_present(sRun.buf[1]);
        sInterpChain = 0;
    }
}

/* Two free top screen buffers for the pictures, waiting up to a retrace for the last real picture to be shown. */
static int interp_pick_buffers(int *a, int *b) {
    int k;
    for (k = 0; k < 40 && sInterpChain != 0; k++) {
        svcSleepThread(500 * 1000); // The last real picture still waits for its retrace
    }
    if (sInterpChain != 0 || (sTripleFrame && !triple_poll(triple_swapped)) || !triple_alloc() ||
        !triple_pick_pair_ok(sTripleBorrowed, sTripleOurs, sTripleEntering)) {
        return 0; // (triple_choose takes the frame, and its way into the borrowed buffers)
    }
    for (k = 0; k < 40; k++) {
        if (sTriplePresented >= 0 && !gspIsPresentPending(GSP_SCREEN_TOP)) {
            sTripleShown = sTriplePresented;
            sTripleMaybe = -1;
        }
        // DKR_INTERP60_CHECK=6: broken on purpose (rule K6), the buffer on screen may be picked
        if (triple_pick_pair(sTripleShown, sTripleMaybe, sTriplePresented, sInterpCheck == 6, a, b)) {
            return 1;
        }
        svcSleepThread(500 * 1000);
    }
    return 0;
}

/*
 * gfxb_end_frame's hand-over of a frame made for two runs (after pace_frame). Returns 1 if it queued both pictures
 * (and ended citro3d's frame); 0: the frame is to be handed over as one picture, which the caller does after this
 * queued the real picture's short list.
 */
static int interp_hand_over(FrameSlot *slot, int listsMade) {
    int i, a, b;
    gxCmdQueue_s *queue = &__C3D_Context.gxQueue;
    if (!listsMade) {
        return 0;
    }
    if (sInterpRows && sIpOver) {
        static int sSaid;
        if (!sSaid) {
            sSaid = 1;
            plat_log("60 Hz picture: more than %d matrix rows in a frame, shown as one picture", INTERP_NOTES);
        }
        sInterpValid = 0;
    }
    if (!sInterpValid || !interp_pick_buffers(&a, &b)) {
        sInterpStats[sInterpValid ? 2 : 1]++;
        GX_ProcessCommandList(sRun.list[1], sRun.listWords[1] * 4, GX_CMDLIST_FLUSH);
        return 0;
    }
    if (!sInterpVblankHooked) {
        gspSetEventCallback(GSPGPU_EVENT_VBlank0, interp_vblank, NULL, false); // citro3d's retrace counter is unused
        sInterpVblankHooked = 1;
    }
    sRun.numParts = slot->numParts;
    for (i = 0; i < slot->numParts; i++) {
        sRun.part[i] = slot->partAddr[i];
        sRun.partWords[i] = slot->partWords[i];
    }
    i = (int) (slot - sSlots);
    sRun.notes = sIpNotes[i];
    sRun.numNotes = sInterpRows ? sIpCount[i] : 0;
    if (sRun.numNotes > (int) sIpMost) {
        sIpMost = (unsigned int) sRun.numNotes;
    }
#ifndef PORT_RELEASE
    if (sInterpRows && sInterpCheck == 4 && sRun.numNotes > 0) { // Broken on purpose (K6): the last note lost
        sRun.numNotes--;
    }
    if (sInterpRows && sInterpCheck) {
        interp_rows_check(slot, sRun.notes, sRun.numNotes);
    }
#endif
    interp_swap(sRun.notes, sRun.numNotes); // The in-between picture's matrices into the frame's words
    sRun.colour = (u32 *) sTarget->frameBuf.colorBuf;
    sRun.dim = GX_BUFFER_DIM((u32) sTarget->frameBuf.width, (u32) sTarget->frameBuf.height);
    sRun.flags = sTarget->transferFlags;
    sRun.buf[0] = a;
    sRun.buf[1] = b;
    sRun.citroCb = queue->callback;
    sRun.citroUser = queue->user;
    // The first run: its list, the frame, and the copy to its screen buffer. interp_queue_done queues the second.
    GX_ProcessCommandList(sRun.list[0], sRun.listWords[0] * 4, GX_CMDLIST_FLUSH);
    for (i = 0; i < sRun.numParts; i++) {
        GX_ProcessCommandList(sRun.part[i], sRun.partWords[i] * 4, GX_CMDLIST_FLUSH);
    }
    GX_DisplayTransfer(sRun.colour, sRun.dim, (u32 *) sTriple[a], sRun.dim, sRun.flags);
    sInterpChain = 1;
    queue->callback = interp_queue_done;
    queue->user = NULL;
    sTarget->used = false; // citro3d copies and swaps nothing itself
    sTripleFrame = 0;
    sTripleQueued = sTripleSwaps;
    sInterpStats[0]++;
    C3D_FrameEnd(GX_CMDLIST_FLUSH); // Runs the queue
    if ((sInterpStats[0] + sInterpStats[1] + sInterpStats[2]) % 600 == 0) {
        plat_log("60 Hz picture: %u frames as two pictures, %u as one (camera cut or not valid), %u without free "
                 "buffers, %u real pictures waited a retrace, %u deltas; %s (most rows in a frame %u)",
                 sInterpStats[0], sInterpStats[1], sInterpStats[2], sInterpStats[3], sInterpStats[4],
                 sInterpRows ? "by matrix rows" : "by the delta shader", sIpMost);
        if (sInterpCheck && sInterpRows) {
            plat_log("60 Hz picture rows check: %u frames read back, %u wrong", sIpCheckRuns, sIpCheckWrong);
        }
        if (sInterpCheck) {
            plat_log("60 Hz picture check: %u deltas checked, %u wrong", sInterpCheckRuns, sInterpStats[5]);
        }
    }
    return 1;
}

/* For the bench results and the self-check line: deltas checked and wrong. */
void gfxb_interp_check_counts(unsigned int *checked, unsigned int *wrong) {
    *checked = sInterpCheckRuns;
    *wrong = sInterpStats[5];
}

/* Whether the frame's draws may take any program and the kart kit's calls (gfx_backend.h, DKR_INTERP60_ROWS). */
int gfxb_interp_rows(void) {
    return sInterpWanted && interp_rows_can();
}

/* For the backend replay: frames as two pictures, as one, and DKR_INTERP60_ROWS's most rows, frames checked, wrong. */
void gfxb_interp_stats(unsigned int out[5]) {
    out[0] = sInterpStats[0];
    out[1] = sInterpStats[1] + sInterpStats[2];
    out[2] = sIpMost;
    out[3] = sIpCheckRuns;
    out[4] = sIpCheckWrong;
}

/* ... and the uniform rows of the matrix, the second one, the delta and ipk, which of its runs is made now, and the
 * entry point of the program that reads the second matrix. */
void gfxb_interp_layout(int out[6]) {
    out[0] = sUnifLocT[UNIF_MTX];
    out[1] = sMtx2Loc;
    out[2] = sUnifLocI[UNIF_DLT];
    out[3] = sIpkLoc;
    out[4] = sInterpChain;
    out[5] = sProgram2Usable ? sProgram2.vertexShader->dvle->mainOffset : -1;
}

/* The walk, at its frame start: whether to work deltas out this frame (gfx_backend.h). Read on the walk's thread; a
 * change of a switch lands a frame late on one side at most, and a frame the backend doesn't make for two runs just
 * ignores the deltas. */
int gfxb_interp_frame(void) {
    return sInterpWanted && sProgramIUsable && !sInterpNoLists && !sStereo && !s800 ? sInterpWanted : 0;
}
