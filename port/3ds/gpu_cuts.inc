/*
 * New 3DS GPU time. At 800 pixels with 2x anti-aliasing the GPU is what holds a New 3DS back. Included once by
 * gfx_c3d.c, after split_command_list. History and bench numbers: port/docs/bench-history.md.
 *
 *  1. The GPU timeline (DKR_GPU_TIMELINE, on): when each GPU job of a frame finished (the memory fills, each part of
 *     the command list, the copy to the screen), from the GSP's events, so a test run shows where the GPU's time
 *     goes instead of one number. One frame in GPU_KIND_EVERY also has its command list cut where the kind of draw
 *     changes (gfx_rdp.c sends the kinds), which times each kind on the GPU (DKR_GPU_KINDS, on).
 *  2. The colour clear as a memory fill (DKR_COLOUR_FILL, on by default on a New 3DS). Every frame the game clears the
 *     screen to a colour before it draws anything (rcp_dkr.c bgdraw_render), which was drawn as two triangles over
 *     the whole target. The GPU's memory fill unit does it instead, beside the depth clear's fill, before the
 *     command list starts.
 *  3. The top screen's buffers in VRAM (DKR_FB_VRAM, on by default on a New 3DS): the copy to the screen writes VRAM
 *     instead of the main memory the CPU is using.
 *  4. The texture cache kept between draws (DKR_TEX_CACHE_KEEP, off: no gain): citro3d's cache clear on every
 *     texture set taken out unless texture memory changed.
 *  5. Draws that can't change a pixel left out (DKR_SKIP_INVISIBLE, on): the screen fader's alpha 0 quad over the
 *     whole screen in every race frame. Also DKR_SKIP_DRAW_KINDS, for the bench's cost rows.
 */

/******************************** 1. The GPU timeline ********************************/

#define TL_EVENTS 64
#define GPU_KIND_EVERY 60 // One frame in this many is cut into parts by kind (while the profiler records)
#define GPU_KIND_PARTS 20 // At most this many parts by kind (MAX_LIST_PARTS also holds the colour probe's)
#define GPU_KIND_MIXED PROF_KINDS // Past GPU_KIND_PARTS: the rest of the frame, whatever its kinds

static volatile int sTlArmed;         // 1: the next queue run is a frame's; 2: it is running and being recorded
static volatile u64 sTlStart;         // When the frame's queue was started
static volatile u32 sTlCount;         // Jobs finished so far
static volatile u64 sTlTick[TL_EVENTS];
static volatile u8 sTlIrq[TL_EVENTS];
static u32 sTlExpected;               // Jobs in the frame's queue (timeline_expect)
static int sTimeline = -1;            // DKR_GPU_TIMELINE
static unsigned int sTexClearsKept, sTexClearsDropped; // Section 4's (DKR_TEX_CACHE_KEEP)
static unsigned int sColourFills, sColourDrawn, sColourProbes; // Section 2's (DKR_COLOUR_FILL)
// Clears drawn rather than filled (round 4, to see which they are): colour clears not the frame's first draw / not the
// full height / too narrow a band / a new colour while a probe is out; depth clears over the whole screen after a draw
// / over part of it.
static unsigned int sFillNo[4], sDepthDrawnWhole, sDepthDrawnPart, sRectFills;
static int sGpuKinds = -1;            // DKR_GPU_KINDS
static unsigned int sInvisibleSkipped; // Section 5's (DKR_SKIP_INVISIBLE)
/* Section 6's (DKR_GPU_DRAWS): a frame whose command list is cut after each of a window of draws. */
#define DP_WINDOW (MAX_LIST_PARTS - 5)
typedef struct DrawDesc {
    const void *tex0, *tex1; // The draw's textures (their GfxTexture), its key with the rest
    u16 w, h;                // tex0's size
    u8 fmt, levels;          // tex0's GPU format (GPU_TEXCOLOR) and mipmap levels
    u8 kind, blend, depth, alphaTest, fog, cycles, flat, path; // depth: test | write << 1; path: 0 indexed, 1 model, 2 meshes
    u16 tris;
    u16 idx; // The draw's place in the frame (not part of the key: the lowest seen is kept)
} DrawDesc;
static int sDpFrame[2], sDpParts[2], sDpIndex, sDpStart, sDpCount;
static unsigned int sDpFrames; // Frames timed by draw since the last log line
static DrawDesc sDpPart[2][MAX_LIST_PARTS + 1], sDpPrev;
static void dp_take(int slot, int part, u64 ticks);
/* What a drawn part's draw looked like, for the costliest one (round 5: #469's 1.9 ms full-screen flat draw). */
typedef struct DrawDetail {
    float x0, y0, x1, y1;     // Its vertices' box (clip x, y over w), when drawn from vertices
    u8 shade[4], prim[4], env[4];
    GfxCCEquation rgb, alpha; // The first cycle
    short scissor[4];
    u8 fogOn, hasBox;
} DrawDetail;
static DrawDetail sDpDet[2][MAX_LIST_PARTS + 1], sDpPrevDet;
static int dp_wanted(int frame);
static int sRectFill = -1; // DKR_RECT_FILL (section 7; read_switches resets it)
static int rect_as_fill(const GfxDrawState *st, const GfxVertex *v, int numVerts, const u16 *indices);
static void dp_arm(void);
static void dp_log(void);
/* Section 8's (DKR_GPU_CENSUS): the race's GPU numbers for the test run's autorun_gpudraws.txt. */
// (Its data and section 6's tables are in a section of their own, GPU_CUTS_COLD, so that they don't move the hot
// code's data: the walk's globals are reached from shared base addresses, and the hot code size check, P56, counts
// a moved one.)
#define GPU_CUTS_COLD __attribute__((section(".bss.gpu_cuts_cold")))
static volatile int sCensusReq GPU_CUTS_COLD, sCensusState GPU_CUTS_COLD; // Asked (1 start, 2 stop); 1 counting, 2 stopped
static unsigned long long sCensusFill GPU_CUTS_COLD, sCensusList GPU_CUTS_COLD, sCensusCopy GPU_CUTS_COLD,
    sCensusWhole GPU_CUTS_COLD, sCensusKindTicks[PROF_KINDS + 1] GPU_CUTS_COLD;
static unsigned int sCensusFrames GPU_CUTS_COLD, sCensusKindFrames GPU_CUTS_COLD, sCensusDpFrames GPU_CUTS_COLD;
static unsigned long sCensusDrawSum GPU_CUTS_COLD; // Draws a frame, summed over the frames timed by draw
static void census_service(void);

/* This frame's command list is cut by kind (gfxb_gpu_kind), and each part's kind, for the slot it is built in. */
static int sKindFrame[2], sKindParts[2], sKindNow;
static u8 sPartKind[2][MAX_LIST_PARTS + 1];

/* Totals since the last log line (renderer thread only). */
static unsigned long long sTlFillTicks, sTlListTicks, sTlCopyTicks, sTlOtherTicks, sTlWholeTicks;
static unsigned int sTlFrames, sTlJobs;
static unsigned long long sTlKindTicks[PROF_KINDS + 1];
static unsigned int sTlKindFrames;

/*
 * DKR_FILL_RACE (2026-12-01, thread "Code intro line fix for New 3DS", proposals/3ds-intro-line-fill-race-plan.md):
 * counts the frames whose command list was started before the frame's memory fills had finished (the race above
 * gfx_c3d.c's fill_wait: the line flashing in the title intro's Banjo flyby, the Jungle Falls tunnel flashes). Default
 * on, both consoles: a store on each fill's event and a compare a frame. The GSP thread keeps the last fill's end
 * (sFillDoneTick, every PSC0 event, the timeline armed or not); the renderer marks a frame whose fills were queued
 * (fill_race_queued) and arms the count just before C3D_FrameEnd (fill_race_arm), __wrap_gxCmdQueueRun keeps when that
 * run started (fill_wait's own fills-only run comes before the arm, so it is not taken), and with the GPU idle again
 * (timeline_take) the frame raced if its fills ended after its list's run began. With DKR_FILL_WAIT on that is only a
 * wait that timed out (the fills then run with the list); with it off, every frame with fills (rule K6: the Test run
 * button's "old way" row must count them). Log line every 600 such frames, and one self-check a frame
 * (plat_check_report "fill race": the results' chk cells). The PC has no GSP: nothing is counted there.
 */
static volatile u64 sFillDoneTick GPU_CUTS_COLD;   // GSP thread: the last memory fill's end
static volatile u32 sFillEvents GPU_CUTS_COLD;     // GSP thread: memory fills ended (PSC0 events), ever
static volatile u64 sFillRaceListTick GPU_CUTS_COLD; // When the armed frame's queue run started
static volatile int sFillRaceArm GPU_CUTS_COLD;     // 1: the next queue run is a frame's with fills; 2: it started
static int sFillRace GPU_CUTS_COLD;                 // DKR_FILL_RACE (read_switches)
static int sFillWait;                               // DKR_FILL_WAIT (gfx_c3d.c read_switches)
static int sFillRaceQueued GPU_CUTS_COLD;           // This frame's fills are queued (fill_race_queued)
static u32 sFillRaceFrames GPU_CUTS_COLD, sFillRaceRaced GPU_CUTS_COLD, sFillRaceTotal GPU_CUTS_COLD;
static u64 sFillRaceLongest GPU_CUTS_COLD;

/* Renderer, frame end: the frame's fills are in the GPU queue, ahead of its command list. */
static inline void fill_race_queued(void) {
    sFillRaceQueued = 1;
}

/* Renderer, just before C3D_FrameEnd starts the queue: count this frame if its fills were queued. */
static inline void fill_race_arm(void) {
    sFillRaceArm = sFillRace && sFillRaceQueued;
    sFillRaceQueued = 0;
}

/* Renderer, with the GPU idle (timeline_take): the frame that just finished. */
static void PLAT_COLD fill_race_take(void) {
    s64 over;
    int raced;
    if (sFillRaceArm != 2) {
        sFillRaceArm = 0; // Not started by C3D_FrameEnd (the 60 Hz picture's own hand-over): not counted
        return;
    }
    sFillRaceArm = 0;
    __sync_synchronize();
    over = (s64) (sFillDoneTick - sFillRaceListTick);
    raced = over > 0;
    sFillRaceFrames++;
    if (raced) {
        sFillRaceRaced++;
        if ((u64) over > sFillRaceLongest) {
            sFillRaceLongest = (u64) over;
        }
        if (sFillRaceTotal++ == 0) {
            plat_log("fill race: a command list started %.0f us before the frame's fills ended (DKR_FILL_WAIT %s)",
                     over * 1e6 / SYSCLOCK_ARM11, sFillWait ? "on: it timed out" : "off");
        }
    }
    plat_check_report("fill race", raced); // The race's checks_run / checks_wrong (CSV chk cells)
    if (sFillRaceFrames == 600) {
        plat_log("fill race: %u of 600 frames drew while a fill ran (longest %.0f us, %u since start)",
                 (unsigned) sFillRaceRaced, sFillRaceLongest * 1e6 / SYSCLOCK_ARM11, (unsigned) sFillRaceTotal);
        sFillRaceFrames = sFillRaceRaced = 0;
        sFillRaceLongest = 0;
    }
}

/*
 * GSP thread: a GPU job finished (a memory fill, a command list, or a copy). libctru's queue has already been told
 * (gspgpu.c calls its gxCmdQueueInterrupt before the event callbacks), so this is a few microseconds late at most.
 */
static void timeline_event(void *irq) {
    if ((u32) irq == GSPGPU_EVENT_PSC0) {
        sFillDoneTick = svcGetSystemTick(); // DKR_FILL_RACE (fill_race_take), whether the timeline records or not
        __sync_synchronize();
        sFillEvents++;
    }
    if (sTlArmed == 2) {
        u32 n = sTlCount;
        if (n < TL_EVENTS) {
            sTlTick[n] = svcGetSystemTick();
            sTlIrq[n] = (u8) (u32) irq;
            __sync_synchronize();
            sTlCount = n + 1;
        }
    }
}

/* At start-up: the GSP's events for the jobs libctru's queue counts (PSC1 ends with PSC0 in a two-buffer fill). */
static void PLAT_COLD timeline_init(void) {
    gspSetEventCallback(GSPGPU_EVENT_PSC0, timeline_event, (void *) (u32) GSPGPU_EVENT_PSC0, false);
    gspSetEventCallback(GSPGPU_EVENT_PPF, timeline_event, (void *) (u32) GSPGPU_EVENT_PPF, false);
    gspSetEventCallback(GSPGPU_EVENT_P3D, timeline_event, (void *) (u32) GSPGPU_EVENT_P3D, false);
}

/* citro3d's C3D_FrameEnd starts the frame's queue here. */
static volatile int sHomePictureBusy; // DKR_HOME_PICTURE (gfxb_3ds_home_picture): its copy has the GPU queue
__attribute__((used)) void __wrap_gxCmdQueueRun(gxCmdQueue_s *queue) {
    while (__builtin_expect(sHomePictureBusy, 0)) {
        svcSleepThread(1000000);
    }
    if (sFillRaceArm == 1) {
        sFillRaceListTick = svcGetSystemTick(); // DKR_FILL_RACE: the frame's list (and fills, unless waited for) start
        __sync_synchronize();
        sFillRaceArm = 2;
    }
    if (sTlArmed == 1) {
        sTlCount = 0;
        sTlStart = svcGetSystemTick();
        __sync_synchronize();
        sTlArmed = 2;
    }
    if (fe_take_run(queue)) {
        return; // DKR_FE_QUEUE_HELPER: started by the game core's helper (gfx_c3d.c)
    }
    __real_gxCmdQueueRun(queue);
}

static void PLAT_COLD read_timeline_switches(void) {
    sTimeline = plat_switch("DKR_GPU_TIMELINE", 1) != 0;
    // v32: off by default on the Old 3DS. Its cut frame (one in GPU_KIND_EVERY) was itself a hitch there: 24 of the 53
    // renderer hitches of bench #456 landed on it (the GPU drawing 30-60 ms instead of ~13).
    sGpuKinds = plat_switch("DKR_GPU_KINDS", !plat_old_3ds()) != 0;
}

/* Renderer: just before C3D_FrameEnd hands a frame over. */
static inline void timeline_arm(void) {
    static int sInit;
    if (__builtin_expect(sTimeline < 0, 0)) {
        read_timeline_switches();
    }
    if (__builtin_expect(!sInit, 0)) {
        sInit = 1;
        timeline_init();
    }
    if (sTimeline && prof_recording()) {
        sTlArmed = 1;
    }
}

/* Renderer: just after C3D_FrameEnd, the jobs the frame's queue holds. */
static inline void timeline_expect(void) {
    if (sTlArmed) {
        sTlExpected = __C3D_Context.gxQueue.numEntries;
    }
}

static inline double ticks_ms(unsigned long long ticks) {
    return ticks * 1000.0 / SYSCLOCK_ARM11;
}

static void PLAT_COLD timeline_log(void) {
    char line[512];
    int k, at = 0;
    double f = 1.0 / sTlFrames;
    plat_log("GPU timeline: %.2f ms a frame from start to finish: memory fills %.2f, command lists %.2f, copies to the "
             "screen %.2f, other %.2f ms (%.1f jobs a frame)",
             ticks_ms(sTlWholeTicks) * f, ticks_ms(sTlFillTicks) * f, ticks_ms(sTlListTicks) * f,
             ticks_ms(sTlCopyTicks) * f, ticks_ms(sTlOtherTicks) * f, (double) sTlJobs * f);
    if (sTlKindFrames > 0) {
        line[0] = 0;
        for (k = 0; k <= PROF_KINDS && at < (int) sizeof(line) - 40; k++) {
            if (sTlKindTicks[k] != 0) {
                at += snprintf(line + at, sizeof(line) - at, "%s%s %.2f", at ? ", " : "",
                               k == GPU_KIND_MIXED ? "past the cuts" : prof_kind_name(k),
                               ticks_ms(sTlKindTicks[k]) / sTlKindFrames);
            }
        }
        plat_log("GPU command lists by kind (%u frames cut at each kind, ms): %s", sTlKindFrames, line);
    }
    dp_log();
    plat_log("GPU cuts: colour clear filled %u times (edges drawn %u, colours read back %u), texture cache clears %u "
             "kept, %u taken out, %u draws left out (they couldn't change a pixel); clears drawn: colour %u after a draw, "
             "%u not the full height, %u too narrow, %u a new colour waiting; depth %u whole screen after a draw, %u part "
             "of it; whole-screen solid rectangles filled %u", sColourFills, sColourDrawn, sColourProbes, sTexClearsKept, sTexClearsDropped, sInvisibleSkipped,
             sFillNo[0], sFillNo[1], sFillNo[2], sFillNo[3], sDepthDrawnWhole, sDepthDrawnPart, sRectFills);
    memset(sFillNo, 0, sizeof(sFillNo));
    sDepthDrawnWhole = sDepthDrawnPart = sRectFills = 0;
    sColourFills = sColourDrawn = sColourProbes = sTexClearsKept = sTexClearsDropped = sInvisibleSkipped = 0;
    sTlFillTicks = sTlListTicks = sTlCopyTicks = sTlOtherTicks = sTlWholeTicks = 0;
    sTlFrames = sTlJobs = 0;
    memset(sTlKindTicks, 0, sizeof(sTlKindTicks));
    sTlKindFrames = 0;
}

/* Renderer, with the GPU idle again (wait_for_gpu): the frame that just finished, slot that built it. */
static void timeline_take(int slot) {
    unsigned long long fill = 0, list = 0, copy = 0, other = 0;
    u64 prev;
    u32 n, i;
    int part = 0, kinds = slot >= 0 && sKindFrame[slot];
    if (__builtin_expect(sFillRaceArm != 0, 0)) {
        fill_race_take(); // DKR_FILL_RACE
    }
    if (__builtin_expect(sCensusReq != 0, 0)) {
        census_service();
    }
    if (slot >= 0) {
        sKindFrame[slot] = 0;
    }
    if (sTlArmed != 2) {
        sTlArmed = 0;
        if (slot >= 0) {
            sDpFrame[slot] = 0;
        }
        return;
    }
    // libctru's queue says it is done before the GSP thread gets to the last job's event callback: wait for it.
    for (i = 0; i < 40 && sTlCount < sTlExpected; i++) {
        svcSleepThread(50 * 1000);
    }
    sTlArmed = 0;
    __sync_synchronize();
    n = sTlCount;
    prev = sTlStart;
    for (i = 0; i < n; i++) {
        u64 d = sTlTick[i] - prev;
        prev = sTlTick[i];
        switch (sTlIrq[i]) {
            case GSPGPU_EVENT_PSC0:
                fill += d;
                break;
            case GSPGPU_EVENT_P3D:
                list += d;
                if (slot >= 0 && sDpFrame[slot]) {
                    dp_take(slot, part, d);
                }
                if (kinds) {
                    int k = part < sKindParts[slot] ? sPartKind[slot][part] : GPU_KIND_MIXED;
                    sTlKindTicks[k] += d;
                    if (sCensusState == 1) {
                        sCensusKindTicks[k] += d;
                    }
                }
                part++;
                break;
            case GSPGPU_EVENT_PPF:
                copy += d;
                break;
            default:
                other += d;
                break;
        }
    }
    if (kinds) {
        sTlKindFrames++;
        sCensusKindFrames += sCensusState == 1;
    }
    if (slot >= 0 && sDpFrame[slot]) {
        sDpFrame[slot] = 0;
        sDpFrames++;
        if (sCensusState == 1) {
            sCensusDpFrames++;
            sCensusDrawSum += (unsigned long) sDpCount;
        }
    }
    if (n == 0) {
        return;
    }
    if (sCensusState == 1) {
        sCensusFill += fill;
        sCensusList += list;
        sCensusCopy += copy;
        sCensusWhole += prev - sTlStart;
        sCensusFrames++;
    }
    sTlFillTicks += fill;
    sTlListTicks += list;
    sTlCopyTicks += copy;
    sTlOtherTicks += other;
    sTlWholeTicks += prev - sTlStart;
    sTlJobs += n;
    prof_add(PROF_GPU_FILL, (unsigned long long) (ticks_ms(fill) * 1e6));
    prof_add(PROF_GPU_LISTS, (unsigned long long) (ticks_ms(list) * 1e6));
    prof_add(PROF_GPU_COPY, (unsigned long long) (ticks_ms(copy) * 1e6));
    if (++sTlFrames == 600) {
        timeline_log();
    }
}

static int sSkipKinds = -1; // DKR_SKIP_DRAW_KINDS (section 5; read_switches resets it)
static int sKindCur;        // The kind of the draws now coming (section 5)

/* Walk (any thread): whether this frame's draws are to be told by kind (1) and cut by kind (2). */
int gfxb_gpu_kinds_frame(int frame) {
    if (__builtin_expect(sGpuKinds < 0, 0)) {
        read_timeline_switches();
    }
    if (__builtin_expect(sSkipKinds < 0, 0)) {
        sSkipKinds = plat_switch("DKR_SKIP_DRAW_KINDS", 0);
    }
    if (sGpuKinds && sTimeline && !sStereo && prof_recording() && frame % GPU_KIND_EVERY == GPU_KIND_EVERY / 2) {
        return 2;
    }
    if (dp_wanted(frame)) {
        return 3; // Timed draw by draw (section 6), told each kind so its list names them
    }
    return sSkipKinds != 0;
}

/*
 * Backend: the draws from here on are of this kind (port_drawtag.h). The first call of a frame starts the cutting;
 * each change of kind after it ends the part of the command list so far. Only in frames gfxb_gpu_kinds_frame chose.
 */
void gfxb_gpu_kind(int value) {
    FrameSlot *slot = &sSlots[sRec];
    int kind = value & 0xFF;
    sKindCur = kind;
    if (value & GFX_KIND_DRAWS) {
        dp_arm(); // The frame's first kind (sent before any draw) starts it
    }
    if (!(value & GFX_KIND_CUT)) {
        return;
    }
    if (!sKindFrame[sRec]) {
        sKindFrame[sRec] = 1;
        sKindParts[sRec] = 0;
        sKindNow = kind;
        return;
    }
    if (kind == sKindNow) {
        return;
    }
    if (sKindParts[sRec] < GPU_KIND_PARTS && slot->numParts < MAX_LIST_PARTS - 2 && sVboUsed > 0) {
        int before = slot->numParts;
        flush_new_vertices(); // The GPU reads the vertices so far when it runs this part
        split_command_list();
        if (slot->numParts > before) {
            sPartKind[sRec][sKindParts[sRec]++] = (u8) sKindNow;
        }
    } else if (sKindParts[sRec] >= GPU_KIND_PARTS) {
        sKindNow = GPU_KIND_MIXED;
        return;
    }
    sKindNow = kind;
}

/* The walk's OP_CALL record (gfx_split_call_reserve): gfxb_gpu_kind on the backend thread. */
void gfxb_gpu_kind_call(void *payload) {
    gfxb_gpu_kind(*(int *) payload);
}

/* Backend, at the frame's end: the last part's kind (the rest of the command list, which C3D_FrameEnd ends). */
static inline void gpu_kind_end_frame(void) {
    if (sKindFrame[sRec] && sKindParts[sRec] <= MAX_LIST_PARTS) {
        sPartKind[sRec][sKindParts[sRec]++] = (u8) sKindNow;
    }
}

/******************************** 2. The colour clear as a memory fill ********************************/

/*
 * The fill writes whole lines of the target (lines of the target run along the screen's height), so it can only do a
 * clear that covers the target's full height, and across it only a band of whole tile rows (8 lines): the band of the
 * clear's lines whose pixel centres lie inside its triangles (with a hundredth of a pixel to spare) and its scissor,
 * made symmetric about the middle (the framebuffer's lines may be stored top to bottom or bottom to top: a symmetric
 * band is the same lines either way). The lines of the clear outside the band (only at the 4:3 edges of a narrow picture, where the band's
 * tile rows don't meet them) are still drawn, with the scissor narrowed to them.
 * The game's clear stops a line short of the screen's bottom row (rcp_dkr.c), so the fill also clears that row, which
 * every 3D frame draws over anyway.
 *
 * The colour the fill writes must be what the draw would have left, colour boost (G2) and all, which is the
 * combiner's sum in the GPU's own rounding. So it is read back from the GPU: the first clear of each colour (and boost
 * level) is drawn as before, with the command list cut after it and one 8x8 tile of the target copied to main memory
 * between the parts (the probe); once that frame is done, the tile's colour is kept and used from then on.
 */
#define FILL_COLOURS 8
static struct {
    u32 key;     // The clear's colour (RGBA, as gfxb_clear_color is given it)
    int boost;   // and the colour boost level
    u32 value;   // The colour as the target stores it (the memory fill's value)
    int used;
} sFillColours[FILL_COLOURS];
static int sFillNext;
static int sColourFill = -1;            // DKR_COLOUR_FILL
static int sColourFillPending;          // This frame's colour clear is a memory fill (gfxb_end_frame)
static u32 sColourFillValue;
static int sColourFillFrom, sColourFillTo; // The band, in lines of the target
static C3D_RenderTarget *sColourFillTarget;
static int sScissorClamp, sScissorClampFrom, sScissorClampTo; // set_scissor keeps draws within these lines

/* The probe of the slot being built: after which part of its command list the tile is copied, from where, its key. */
static struct {
    int after;      // -1: none
    const u32 *src;
    u32 key;
    int boost;
} sProbe[2] = { { -1, NULL, 0, 0 }, { -1, NULL, 0, 0 } };
static u32 *sProbeTile[2]; // 8x8 RGBA8 pixels in linear memory, one per slot

static int PLAT_COLD colour_fill_setting(void) {
    // Read again for each switch bench race (read_switches resets it).
    return plat_switch("DKR_COLOUR_FILL", !plat_old_3ds()) != 0;
}

static int fill_find(u32 key, int boost) {
    int i;
    for (i = 0; i < FILL_COLOURS; i++) {
        if (sFillColours[i].used && sFillColours[i].key == key && sFillColours[i].boost == boost) {
            return i;
        }
    }
    return -1;
}

/* The screen x of a flat draw's clip x, as to_screen_flat places it, in lines of the target. */
static float flat_line(float x) {
    float clipX = sWide ? gfx_flat_x(x, 1.0f, NARROW, GFX_FLAT_STRETCH) : x * NARROW;
    // GPU y = -clip x (to_screen_flat), and the viewport takes [-1, 1] to [0, lines].
    return (1.0f - clipX) * 0.5f * (float) sTarget->frameBuf.height;
}

/*
 * One of the fill's edges: the clear's lines [from, to) of the target, drawn in the clear's colour. Drawn as
 * draw_clear_rect's whole rectangle with the scissor narrowed to the lines (as before 2026-11-12), each edge cost a New
 * 3DS as much GPU time as the whole clear (#505's per-draw log: two "COLOUR CLEAR drawn" a frame at 1.5 ms each, the
 * PICA's scissor doesn't save it the rectangle's pixels), so the 800 pixel mode's whole-screen rectangle fill
 * (DKR_RECT_FILL), which needs an edge each side, cost 1.1 ms more a frame than drawing the rectangle once. Here the
 * triangles only reach a little past the lines, so the GPU only works on those. The scissor still cuts them to exactly
 * the lines, and the clear's outer side keeps the place it had, so the same pixels get the same colour.
 * DKR_FILL_EDGE_STRIP=0 draws the whole rectangle as before.
 */
static int sFillEdgeStrip = -1; // DKR_FILL_EDGE_STRIP (read_switches resets it)

static void draw_fill_edge(const short rect[4], u32 rgba, int from, int to) {
    GfxDrawState state;
    GfxVertex v[6];
    int lines = sTarget->frameBuf.height, i;
    float x0, x1, y0, y1, lo, hi;
    if (sFillEdgeStrip < 0) {
        sFillEdgeStrip = plat_switch("DKR_FILL_EDGE_STRIP", 1) != 0;
    }
    if (!sFillEdgeStrip) {
        draw_clear_rect(rect, rgba, 0);
        return;
    }
    // The clear's own sides in clip x as the GPU gets them (to_screen_flat), and the lines' (a margin of two lines
    // inwards; flat_line's inverse, the viewport's lines running the opposite way to x).
    x0 = rect[0] / (GFX_SCREEN_WIDTH / 2.0f) - 1.0f;
    x1 = rect[2] / (GFX_SCREEN_WIDTH / 2.0f) - 1.0f;
    x0 = sWide ? gfx_flat_x(x0, 1.0f, NARROW, GFX_FLAT_STRETCH) : x0 * NARROW;
    x1 = sWide ? gfx_flat_x(x1, 1.0f, NARROW, GFX_FLAT_STRETCH) : x1 * NARROW;
    lo = 1.0f - 2.0f * (float) (to + 2) / (float) lines;
    hi = 1.0f - 2.0f * (float) (from - 2) / (float) lines;
    if (lo < x0) lo = x0;
    if (hi > x1) hi = x1;
    if (hi <= lo) {
        return;
    }
    // Drawn as a 3D draw, whose clip x the GPU gets times sScale3D (to_screen): no 4:3 or wide reshaping.
    lo /= sScale3D;
    hi /= sScale3D;
    y0 = 1.0f - rect[1] / (GFX_SCREEN_HEIGHT / 2.0f);
    y1 = 1.0f - rect[3] / (GFX_SCREEN_HEIGHT / 2.0f);
    {
        const float xs[6] = { lo, lo, hi, hi, lo, hi };
        const float ys[6] = { y0, y1, y0, y0, y1, y1 };
        memset(&state, 0, sizeof(state));
        state.combiner.numCycles = 1;
        state.combiner.rgb[0].a = state.combiner.rgb[0].b = state.combiner.rgb[0].c = GFX_CC_ZERO;
        state.combiner.rgb[0].d = GFX_CC_SHADE;
        state.combiner.alpha[0] = state.combiner.rgb[0];
        memcpy(state.scissor, rect, sizeof(state.scissor));
        for (i = 0; i < 6; i++) {
            memset(&v[i], 0, sizeof(v[i]));
            v[i].x = xs[i];
            v[i].y = ys[i];
            v[i].z = 1.0f;
            v[i].w = 1.0f;
            v[i].r = rgba >> 24;
            v[i].g = rgba >> 16;
            v[i].b = rgba >> 8;
            v[i].a = rgba;
        }
    }
    sClearing = 1;
    gfxb_draw_triangles(&state, v, 2);
    sClearing = 0;
}

/*
 * Backend: the colour clear of rect, before anything else is drawn this frame. Returns whether it was taken (filled,
 * with any edges drawn); 0 leaves it to be drawn as before.
 */
static int colour_fill(const short rect[4], u32 rgba) {
    float x0, x1, triFrom, triTo;
    int lines = sTarget->frameBuf.height, width = sTarget->frameBuf.width;
    int scFrom, scTo, from, to, i;
    u32 key;
    float scale;

    if (sColourFill < 0) {
        sColourFill = colour_fill_setting();
    }
    if (!sColourFill || sStereo || sOnceFrame || sClearing || sNumSlots < 1 || sTarget->frameBuf.colorFmt != GPU_RB_RGBA8) {
        return 0;
    }
    if (!sFrameFirstDraw) {
        sFillNo[0]++;
        return 0;
    }
    // Across the target (the screen's height): the whole of it, but for the bottom row the game leaves out.
    if (rect[1] > 0 || rect[3] < GFX_SCREEN_HEIGHT - 1) {
        sFillNo[1]++;
        return 0;
    }
    // Along it (the screen's width): the clear's lines, from its triangles and its scissor (set_scissor's sums).
    x0 = rect[0] / (GFX_SCREEN_WIDTH / 2.0f) - 1.0f;
    x1 = rect[2] / (GFX_SCREEN_WIDTH / 2.0f) - 1.0f;
    triFrom = flat_line(x1);
    triTo = flat_line(x0);
    if (sWide) {
        scFrom = TOP_WIDTH - (int) gfx_flat_px(rect[2], NARROW, TOP_WIDTH);
        scTo = TOP_WIDTH - (int) gfx_flat_px(rect[0], NARROW, TOP_WIDTH);
    } else {
        scale = NARROW * ((float) TOP_WIDTH / GFX_SCREEN_WIDTH);
        scFrom = TOP_WIDTH - (int) (TOP_WIDTH / 2 + (rect[2] - GFX_SCREEN_WIDTH / 2) * scale);
        scTo = TOP_WIDTH - (int) (TOP_WIDTH / 2 + (rect[0] - GFX_SCREEN_WIDTH / 2) * scale);
    }
    if (scFrom < 0) scFrom = 0;
    if (scTo > TOP_WIDTH) scTo = TOP_WIDTH;
    scFrom *= sScaleX;
    scTo *= sScaleX;
    {
        // The lines whose pixel centres lie inside the triangles with room to spare, and inside the scissor.
        int lo = (int) ceilf(triFrom - 0.49f), hi = (int) floorf(triTo - 0.51f) + 1;
        if (lo < scFrom) lo = scFrom;
        if (hi > scTo) hi = scTo;
        if (lo < 0) lo = 0;
        if (hi > lines) hi = lines;
        from = (lo + 7) & ~7; // Whole tile rows inside [lo, hi)
        to = hi & ~7;
        if (from < lines - to) from = lines - to; // Symmetric about the middle
        to = lines - from;
    }
    if (to - from < 16) {
        sFillNo[2]++;
        return 0;
    }
    key = rgba;
    i = fill_find(key, sColourBoost);
    if (i < 0) {
        // The probe: drawn as before, and one tile of it read back once the frame is done.
        FrameSlot *slot = &sSlots[sRec];
        if (sProbe[sRec].after >= 0 || slot->numParts >= MAX_LIST_PARTS - 2) {
            sFillNo[3]++;
            return 0;
        }
        if (sProbeTile[sRec] == NULL) {
            sProbeTile[sRec] = linearMemAlign(64 * 4, 64);
            if (sProbeTile[sRec] == NULL) {
                return 0;
            }
        }
        draw_clear_rect(rect, rgba, 0);
        flush_new_vertices();
        split_command_list();
        if (slot->numParts == 0) {
            return 1; // No split made: drawn, nothing read
        }
        sProbe[sRec].after = slot->numParts - 1;
        // The first tile row of the band, a middle tile of it (inside the clear whichever way the lines run).
        sProbe[sRec].src = (const u32 *) sTarget->frameBuf.colorBuf + ((from / 8) * (width / 8) + width / 16) * 64;
        sProbe[sRec].key = key;
        sProbe[sRec].boost = sColourBoost;
        sColourProbes++;
        return 1;
    }
    sColourFillPending = 1;
    sColourFillValue = sFillColours[i].value;
    sColourFillFrom = from;
    sColourFillTo = to;
    sColourFillTarget = sTarget;
    sColourFills++;
    // The clear's lines outside the band, drawn as before but only there.
    if (scFrom < from || to < scTo) {
        sScissorClamp = 1;
        if (scFrom < from) {
            sScissorClampFrom = scFrom;
            sScissorClampTo = from;
            forget_gpu_state();
            draw_fill_edge(rect, rgba, scFrom, from);
        }
        if (to < scTo) {
            sScissorClampFrom = to;
            sScissorClampTo = scTo;
            forget_gpu_state();
            draw_fill_edge(rect, rgba, to, scTo);
        }
        sScissorClamp = 0;
        forget_gpu_state();
        sColourDrawn++;
        // The fill still runs before them: they are the frame's first draws, as the clear was.
    }
    return 1;
}

/* Backend, frame end, with the GPU idle: the frame's fills ahead of its command list (the depth clear's too). */
static int colour_fill_queue(void) {
    C3D_FrameBuf *fb;
    u32 *colour, *colourEnd, *depth = NULL, *depthEnd = NULL;
    u32 lineBytes;
    static const u8 sDepthBytes[] = { 2, 2, 3, 4 };
    if (!sColourFillPending) {
        return 0;
    }
    sColourFillPending = 0;
    fb = &sColourFillTarget->frameBuf;
    lineBytes = (u32) fb->width * 4;
    colour = (u32 *) ((u8 *) fb->colorBuf + (u32) sColourFillFrom * lineBytes);
    colourEnd = (u32 *) ((u8 *) fb->colorBuf + (u32) sColourFillTo * lineBytes);
    if (sDepthFillPending) {
        depth = (u32 *) fb->depthBuf;
        depthEnd = (u32 *) ((u8 *) fb->depthBuf + (u32) fb->width * fb->height * sDepthBytes[fb->depthFmt & 3]);
        sDepthFillPending = 0;
    }
    // Both in one job, on the two fill units at once (as C3D_RenderTargetClear does a colour and depth clear).
    GX_MemoryFill(colour, sColourFillValue, colourEnd, BIT(0) | (2 << 8), depth, 0, depthEnd,
                  depth != NULL ? (BIT(0) | ((fb->depthFmt == GPU_RB_DEPTH16 ? 0 : fb->depthFmt == GPU_RB_DEPTH24 ? 1 : 2)
                                             << 8))
                                : 0);
    return 1;
}

/* Backend, frame end: after the probe's part of the command list, its tile copied out. */
static inline void probe_after_part(int part) {
    if (sProbe[sRec].after == part) {
        GX_TextureCopy((u32 *) sProbe[sRec].src, 0, sProbeTile[sRec], 0, 64 * 4, GX_TRANSFER_RAW_COPY(1));
    }
}

/* Renderer, with the GPU idle: the probe of the frame that just finished, slot that built it. */
static void probe_take(int slot) {
    const u32 *tile;
    int i;
    if (slot < 0 || sProbe[slot].after < 0) {
        return;
    }
    sProbe[slot].after = -1;
    tile = sProbeTile[slot];
    svcInvalidateProcessDataCache(CUR_PROCESS_HANDLE, (u32) tile, 64 * 4);
    for (i = 1; i < 64; i++) {
        if (tile[i] != tile[0]) {
            plat_log("colour fill: the probe's tile isn't one colour (%08lx, %08lx at %d): drawn as before",
                     (unsigned long) tile[0], (unsigned long) tile[i], i);
            return;
        }
    }
    if (fill_find(sProbe[slot].key, sProbe[slot].boost) < 0) {
        i = sFillNext++ % FILL_COLOURS;
        sFillColours[i].key = sProbe[slot].key;
        sFillColours[i].boost = sProbe[slot].boost;
        sFillColours[i].value = tile[0];
        sFillColours[i].used = 1;
        plat_log("colour fill: clear colour %08lx (boost %d) is %08lx in the target", (unsigned long) sProbe[slot].key,
                 sProbe[slot].boost, (unsigned long) tile[0]);
    }
}

/******************************** 3. The top screen's buffers in VRAM ********************************/

/*
 * Two sets of the three buffers (triple_choose): in main memory as before, and in VRAM (DKR_FB_VRAM), made when first
 * wanted and kept, so the switch bench can change it between races. A change of set happens while a buffer of the
 * other set is on screen (or waiting to be), so all three of the new set are free to be written.
 */
static int sFbVram = -1; // DKR_FB_VRAM (switch bench row)
static int sTripleSetFailed[2]; // sTripleSets and sTripleSetNow: before triple_choose

static int fb_vram_wanted(void) {
    if (sFbVram < 0) {
        // On by default on a New 3DS after bench #451: the copy to the screen 1.2 -> 0.55 ms on all three tracks.
        // The debug build's frame history (bug reports' flash finder) can't read VRAM, so it stops while they are
        // there: DKR_FB_VRAM=0 brings it back.
        sFbVram = plat_switch("DKR_FB_VRAM", 1) != 0 && !plat_old_3ds();
    }
    return sFbVram;
}

/* Makes set vram (0 main memory, 1 VRAM) the one frames go to; returns 0 if it can't be made. */
static int triple_use_set(int vram) {
    int i;
    if (sTripleSets[vram][0] == NULL && !sTripleSetFailed[vram]) {
        for (i = 0; i < 3; i++) {
            sTripleSets[vram][i] = vram ? vramAlloc(TRIPLE_ALLOC_BYTES) : linearAlloc(TRIPLE_ALLOC_BYTES);
            if (sTripleSets[vram][i] == NULL) {
                plat_log("top screen: no %s for a third buffer", vram ? "VRAM" : "memory");
                sTripleSetFailed[vram] = 1;
                for (i = 0; i < 3; i++) {
                    if (sTripleSets[vram][i] != NULL) {
                        if (vram) {
                            vramFree(sTripleSets[vram][i]);
                        } else {
                            linearFree(sTripleSets[vram][i]);
                        }
                        sTripleSets[vram][i] = NULL;
                    }
                }
                return 0;
            }
        }
        if (vram) {
            plat_log("top screen: its three buffers in VRAM, %lu KB of VRAM left", (unsigned long) (vramSpaceFree() / 1024));
        }
    }
    if (sTripleSets[vram][0] == NULL) {
        return 0;
    }
    if (sTripleSetNow != vram) {
        if (sTripleSetNow >= 0) {
            sTripleShown = sTripleMaybe = sTriplePresented = -1; // Those were the other set's
        }
        for (i = 0; i < 3; i++) {
            sTriple[i] = sTripleSets[vram][i];
        }
        sTripleSetNow = vram;
    }
    return 1;
}

/******************************** 4. The texture cache kept between draws ********************************/

/*
 * citro3d clears the GPU's texture cache whenever a texture unit is set (C3Di_UpdateContext, base.c), and since every
 * draw's settings are written twice on a New 3DS (DKR_REWRITE=2), that is twice a draw, about 300 times a frame: each
 * draw starts reading its textures from main memory again, and the GPU may have to finish the draw before for each
 * clear. The cache only needs clearing when texture memory changed since the GPU last read it: a texture made,
 * changed, shared or freed, or a new frame (anything the CPU wrote while the last frame was drawn).
 * DKR_TEX_CACHE_KEEP=1 keeps the first clear after such a change and takes the clear bit out of the others, in the
 * commands C3Di_UpdateContext has just written (-Wl,--wrap=C3Di_UpdateContext; citro3d's draws call it from their
 * own files, so they reach the wrapper too). Shelved, off: bench #451 raced it with no gain (GPU within 0.1 ms on
 * Crescent Island and Jungle Falls, worse on Haunted Woods) and no wrong texels, so the clears cost the GPU nothing.
 */
static int sTexCacheKeep = -1;      // DKR_TEX_CACHE_KEEP (read_switches resets it)
static int sTexClearAllowed = 1;    // Texture memory changed since the last clear (or a frame began)

void __real_C3Di_UpdateContext(void);
__attribute__((used)) void __wrap_C3Di_UpdateContext(void) {
    u32 *buf = gpuCmdBuf, from = gpuCmdBufOffset, i, end;
    __real_C3Di_UpdateContext();
    if (__builtin_expect(sTexCacheKeep < 0, 0)) {
        sTexCacheKeep = plat_switch("DKR_TEX_CACHE_KEEP", 0) != 0;
    }
    if (!sTexCacheKeep || buf != gpuCmdBuf) {
        return;
    }
    end = gpuCmdBufOffset;
    // Each command: its first parameter, its header (extra parameters in bits 20-27), the rest, padded to 8 bytes.
    for (i = from; i + 1 < end;) {
        u32 header = buf[i + 1], extra = (header >> 20) & 0xFF;
        if ((header & ~(0xFFu << 20)) == GPUCMD_HEADER(0, 0x4, GPUREG_TEXUNIT_CONFIG) && extra == 0 &&
            (buf[i] & BIT(16))) {
            if (sTexClearAllowed) {
                sTexClearAllowed = 0;
                sTexClearsKept++;
            } else {
                buf[i] &= ~BIT(16); // The same write, without the clear
                sTexClearsDropped++;
            }
        }
        i += 2 + extra + (extra & 1);
    }
}

/* Texture memory changed (an upload, share or free, or a new frame): the next clear is kept. */
static inline void tex_cache_dirty(void) {
    sTexClearAllowed = 1;
}

/******************************** 5. Draws that can't change a pixel ********************************/

/*
 * gfx_draw_invisible (gfx_backend.h): blended, no depth written, alpha 0 from constants. The screen fader's prim
 * alpha 0 quad over the whole screen in every race frame was one screen of the GPU's pixels (PC count, DKR_FRAG_STATS;
 * #451's "menus/other" 0.8-1.2 ms). Left out with DKR_SKIP_INVISIBLE (on); frames identical.
 * Also here: DKR_SKIP_DRAW_KINDS, a bitmask of kinds (port_drawtag.h) whose draws are left out, for the switch
 * bench's cost rows (what a kind costs the GPU and the backend; the walk still does its part).
 */
static int sSkipInvisible = -1; // DKR_SKIP_INVISIBLE (read_switches resets it)

static inline int skip_invisible(const GfxDrawState *state) {
    if (__builtin_expect(sSkipInvisible < 0, 0)) {
        sSkipInvisible = plat_switch("DKR_SKIP_INVISIBLE", 1) != 0;
    }
    if (__builtin_expect(sSkipKinds > 0, 0) && ((sSkipKinds >> sKindCur) & 1)) {
        return 1;
    }
    if (sSkipInvisible && __builtin_expect(gfx_draw_invisible(state), 0)) {
        sInvisibleSkipped++;
        return 1;
    }
    return 0;
}

/******************************** 6. Each draw's GPU time ********************************/

/*
 * DKR_GPU_DRAWS (on, while the profiler records, not in 3D; New 3DS): one frame in GPU_DRAW_EVERY has its command list
 * cut before each draw of a window of DP_WINDOW draws (the window moves on each time, so every draw of a race frame
 * gets its turn), and the GPU timeline times each part: what each draw costs the GPU, with what it was drawn with.
 * The timeline's split by kind (section 1) says which kinds cost; this says which draws, and why (their texture's
 * size and format, blending, depth, how many triangles). Draws are added up by their textures and settings; the
 * costliest are logged with the timeline ("GPU draws ..."). Each cut adds the GPU's finishing and restarting of a
 * list part (some microseconds), so the cheapest draws read a little high.
 */
#define GPU_DRAW_EVERY 60
#define DP_KEYS 96
static int sGpuDraws = -1; // DKR_GPU_DRAWS
static int sDpArmed;
/* Draws added up by their textures and settings: the log's since its last line (sDpTab), the race's for the census
 * (sCensusTab, section 8). Each key keeps its costliest single draw's detail (M1: the top 3 are logged with it). */
typedef struct DpKey {
    DrawDesc d;
    u64 ticks, maxTicks;
    unsigned int count;
    unsigned long tris;
    DrawDetail det; // The costliest single one's
} DpKey;
typedef struct DpTable {
    DpKey keys[DP_KEYS];
    int used;
    unsigned long long ticksAll;
    unsigned int timed;
} DpTable;
static DpTable sDpTab GPU_CUTS_COLD, sCensusTab GPU_CUTS_COLD;
/* The census's frame-start draws (P62 M1/M4): what was drawn at each of the race frames' first CENSUS_START places
 * (a key's first place in sCensusTab is the lowest over all frames, menus too, so it can't say this), up to
 * CENSUS_START_KEYS different draws a place. */
#define CENSUS_START 3
#define CENSUS_START_KEYS 4
static struct {
    DrawDesc d;
    DrawDetail det;
    u64 ticks, maxTicks;
    unsigned int count;
} sCensusStart[CENSUS_START][CENSUS_START_KEYS] GPU_CUTS_COLD;
static unsigned int sCensusStartOther[CENSUS_START] GPU_CUTS_COLD; // Seen at the place, but past CENSUS_START_KEYS kinds

/* Walk: whether this frame is timed by draw (the walk then tells the backend, gfxb_gpu_kind with GFX_KIND_DRAWS). */
static int dp_wanted(int frame) {
    if (__builtin_expect(sGpuDraws < 0, 0)) {
        sGpuDraws = plat_switch("DKR_GPU_DRAWS", !plat_old_3ds()) != 0;
    }
    return sGpuDraws && sTimeline && !sStereo && frame % GPU_DRAW_EVERY == 0 && prof_recording();
}

/* Backend, frame start: not timed by draw unless the walk says so. */
static void dp_frame_start(void) {
    sDpFrame[sRec] = 0;
    sDpArmed = 0;
}

/* Backend, the frame's first kind told with GFX_KIND_DRAWS (before its first draw): this frame is timed by draw. */
static void dp_arm(void) {
    int i;
    if (sDpArmed || sKindFrame[sRec] || sStereo) {
        return;
    }
    sDpArmed = 1;
    sDpFrame[sRec] = 1;
    sDpParts[sRec] = MAX_LIST_PARTS + 1;
    for (i = 0; i <= MAX_LIST_PARTS; i++) {
        sDpPart[sRec][i].kind = 0xFF; // Parts outside the window are not timed
    }
    sDpIndex = 0;
    if (sDpStart >= sDpCount) {
        sDpStart = 0; // Round again from the frame's first draw
    }
}

static void dp_describe(DrawDesc *d, const GfxDrawState *st, int tris, int path) {
    const GfxTexture *t = st->textures[0];
    memset(d, 0, sizeof(*d));
    d->tex0 = t;
    d->tex1 = st->textures[1];
    if (t != NULL && t->backendData != NULL) {
        const C3DTexture *ct = (const C3DTexture *) t->backendData;
        d->w = ct->tex.width;
        d->h = ct->tex.height;
        d->fmt = (u8) ct->tex.fmt;
        d->levels = (u8) ct->levels;
    }
    d->kind = (u8) sKindCur;
    d->blend = st->blend;
    d->depth = (u8) ((st->depthTest ? 1 : 0) | (st->depthWrite ? 2 : 0));
    d->alphaTest = st->alphaTest;
    d->fog = st->fogEnabled;
    d->cycles = st->combiner.numCycles;
    d->flat = st->flat;
    d->path = (u8) (sClearing ? (sDepthOnly ? 4 : 3) : path); // 3, 4: a colour or depth clear drawn
    d->tris = (u16) (tris > 65535 ? 65535 : tris);
    d->idx = (u16) (sDpIndex - 1); // dp_draw counted it already
}

/* dp_draw's work in a frame timed by draw (one frame in GPU_DRAW_EVERY while the profiler records, New 3DS): out of
 * the per-draw code (P57 G), which only tests the flag. */
static void __attribute__((noinline, cold)) dp_draw_timed(const GfxDrawState *st, int tris, int path,
                                                          const GfxVertex *verts, int numVerts) {
    int idx;
    FrameSlot *slot;
    if (sKindFrame[sRec]) {
        sDpFrame[sRec] = 0; // Being cut by kind this frame
        return;
    }
    slot = &sSlots[sRec];
    idx = sDpIndex++;
    if (idx >= sDpStart && idx <= sDpStart + DP_WINDOW && slot->numParts < MAX_LIST_PARTS - 3 && sVboUsed > 0) {
        int before = slot->numParts;
        flush_new_vertices();
        split_command_list();
        // The part that ended here (numbered as the timeline numbers the frame's list parts) holds the draw before;
        // the one before the window's first draw is the frame's start, not timed (kind 0xFF).
        if (slot->numParts > before && idx > sDpStart) {
            sDpPart[sRec][before] = sDpPrev;
            sDpDet[sRec][before] = sDpPrevDet;
        }
    }
    dp_describe(&sDpPrev, st, tris, path);
    if (idx >= sDpStart && idx <= sDpStart + DP_WINDOW) {
        DrawDetail *e = &sDpPrevDet;
        int i;
        memset(e, 0, sizeof(*e));
        memcpy(e->prim, st->prim, 4);
        memcpy(e->env, st->env, 4);
        e->rgb = st->combiner.rgb[0];
        e->alpha = st->combiner.alpha[0];
        memcpy(e->scissor, st->scissor, sizeof(e->scissor));
        e->fogOn = st->fogEnabled;
        if (verts != NULL && numVerts > 0) {
            e->shade[0] = verts[0].r;
            e->shade[1] = verts[0].g;
            e->shade[2] = verts[0].b;
            e->shade[3] = verts[0].a;
            e->x0 = e->y0 = 1e9f;
            e->x1 = e->y1 = -1e9f;
            for (i = 0; i < numVerts && i < 64; i++) {
                float w = verts[i].w != 0.0f ? verts[i].w : 1.0f, x = verts[i].x / w, y = verts[i].y / w;
                e->x0 = x < e->x0 ? x : e->x0;
                e->x1 = x > e->x1 ? x : e->x1;
                e->y0 = y < e->y0 ? y : e->y0;
                e->y1 = y > e->y1 ? y : e->y1;
            }
            e->hasBox = 1;
        }
    }
}

/* Backend, at a draw's start (after it is known to be drawn): in the window, the list is cut before it, so the part
 * that ends there holds the draw before (sDpPrev). */
static inline void dp_draw(const GfxDrawState *st, int tris, int path, const GfxVertex *verts, int numVerts) {
    if (__builtin_expect(sDpFrame[sRec] != 0, 0)) {
        dp_draw_timed(st, tris, path, verts, numVerts);
    }
}

/* Backend, frame end: the draw count (for the window's next turn) and the window moved on. */
static inline void dp_frame_end(void) {
    if (!sDpFrame[sRec]) {
        return;
    }
    if (sDpIndex > sDpStart && sDpIndex <= sDpStart + DP_WINDOW && sSlots[sRec].numParts <= MAX_LIST_PARTS) {
        sDpPart[sRec][sSlots[sRec].numParts] = sDpPrev; // The window's last draw is the frame's last: the list's rest
        sDpDet[sRec][sSlots[sRec].numParts] = sDpPrevDet;
    }
    sDpCount = sDpIndex;
    sDpStart += DP_WINDOW;
}

static int dp_same(const DrawDesc *a, const DrawDesc *b) {
    return a->tex0 == b->tex0 && a->tex1 == b->tex1 && a->kind == b->kind && a->blend == b->blend &&
           a->depth == b->depth && a->alphaTest == b->alphaTest && a->path == b->path && a->cycles == b->cycles;
}

/* A draw's time added to a table (dp_take). */
static void dp_add(DpTable *t, const DrawDesc *d, const DrawDetail *det, u64 ticks) {
    int i;
    t->ticksAll += ticks;
    t->timed++;
    for (i = 0; i < t->used; i++) {
        if (dp_same(&t->keys[i].d, d)) {
            break;
        }
    }
    if (i == t->used) {
        if (t->used == DP_KEYS) {
            // Full: the cheapest so far makes room
            int j, low = 0;
            for (j = 1; j < DP_KEYS; j++) {
                if (t->keys[j].ticks < t->keys[low].ticks) {
                    low = j;
                }
            }
            i = low;
        } else {
            t->used++;
        }
        // A new key (or an evicted one's slot): every total starts again, as dp_log only empties the table.
        t->keys[i].d = *d;
        t->keys[i].ticks = 0;
        t->keys[i].maxTicks = 0;
        t->keys[i].count = 0;
        t->keys[i].tris = 0;
    } else if (d->idx < t->keys[i].d.idx) {
        t->keys[i].d.idx = d->idx; // Only the first place moves; the totals keep counting together.
    }
    t->keys[i].ticks += ticks;
    t->keys[i].count++;
    t->keys[i].tris += d->tris;
    if (ticks > t->keys[i].maxTicks) {
        t->keys[i].maxTicks = ticks;
        t->keys[i].det = *det;
    }
}

/* Renderer (timeline_take): part `part` of the frame slot built took `ticks` on the GPU. */
static void dp_take(int slot, int part, u64 ticks) {
    const DrawDesc *d;
    if (part >= sDpParts[slot]) {
        return;
    }
    d = &sDpPart[slot][part];
    if (d->kind == 0xFF) {
        return; // Before the window
    }
    dp_add(&sDpTab, d, &sDpDet[slot][part], ticks);
    if (sCensusState == 1) {
        dp_add(&sCensusTab, d, &sDpDet[slot][part], ticks);
        if (d->idx < CENSUS_START) {
            int k;
            for (k = 0; k < CENSUS_START_KEYS; k++) {
                if (sCensusStart[d->idx][k].count == 0 || dp_same(&sCensusStart[d->idx][k].d, d)) {
                    break;
                }
            }
            if (k == CENSUS_START_KEYS) {
                sCensusStartOther[d->idx]++;
            } else {
                if (sCensusStart[d->idx][k].count == 0) {
                    sCensusStart[d->idx][k].d = *d;
                }
                sCensusStart[d->idx][k].count++;
                sCensusStart[d->idx][k].ticks += ticks;
                if (ticks > sCensusStart[d->idx][k].maxTicks) {
                    sCensusStart[d->idx][k].maxTicks = ticks;
                    sCensusStart[d->idx][k].det = sDpDet[slot][part];
                }
            }
        }
    }
}

typedef void (*DpEmit)(void *ctx, const char *line);

/* A draw's detail line (box, colours, combiner, scissor), `what` first. */
static void dp_detail_line(char *line, int size, const char *what, u64 ticks, const DrawDesc *d, const DrawDetail *e) {
    snprintf(line, size,
             "GPU draws: %s %.3f ms, %s #%d, %d tris, tex %dx%d, blend %d depth %d flat %d: box x %.2f..%.2f y "
             "%.2f..%.2f%s, shade %d,%d,%d,%d prim %d,%d,%d,%d env %d,%d,%d,%d, colour (%d-%d)*%d+%d alpha "
             "(%d-%d)*%d+%d, scissor %d,%d-%d,%d, fog %d",
             what, ticks_ms(ticks), d->kind < PROF_KINDS ? prof_kind_name(d->kind) : "?", d->idx, d->tris, d->w,
             d->h, d->blend, d->depth, d->flat, e->x0, e->x1, e->y0, e->y1, e->hasBox ? "" : " (none)", e->shade[0],
             e->shade[1], e->shade[2], e->shade[3], e->prim[0], e->prim[1], e->prim[2], e->prim[3], e->env[0],
             e->env[1], e->env[2], e->env[3], e->rgb.a, e->rgb.b, e->rgb.c, e->rgb.d, e->alpha.a, e->alpha.b,
             e->alpha.c, e->alpha.d, e->scissor[0], e->scissor[1], e->scissor[2], e->scissor[3], e->fogOn);
}

/* A table's lines: its costliest draws (ms a frame over `frames` frames timed by draw, about `drawsAFrame` draws a
 * frame), then the detail of the 3 costliest single draws (P62 M1; one before). Empties the table. */
static void PLAT_COLD dp_lines(DpTable *t, unsigned int frames, int drawsAFrame, int shownMax, DpEmit emit, void *ctx) {
    static const char *const sFmt[] = { "RGBA8", "RGB8", "RGBA5551", "RGB565", "RGBA4", "LA8", "HILO8", "L8",
                                        "A8", "LA4", "L4", "A4", "ETC1", "ETC1A4" };
    char line[512];
    u8 detailed[DP_KEYS];
    int shown, j, n;
    double perFrame;
    if (frames == 0 || t->timed == 0) {
        t->used = 0;
        t->ticksAll = 0;
        t->timed = 0;
        return;
    }
    // The window covers DP_WINDOW of the frame's draws, so a draw's time a frame is its sampled time spread over the
    // frames in which its index was in the window.
    perFrame = (double) drawsAFrame / DP_WINDOW;
    snprintf(line, sizeof(line),
             "GPU draws (%u frames timed by draw, %u draws timed, %.2f ms of GPU in them; about %d draws a frame): the "
             "costliest, ms a frame (est.) / ms each, how many, triangles each, kind and first place in the frame, "
             "texture, settings:",
             frames, t->timed, ticks_ms(t->ticksAll), drawsAFrame);
    emit(ctx, line);
    memset(detailed, 0, sizeof(detailed));
    for (shown = 0; shown < shownMax && shown < t->used; shown++) {
        int best = -1;
        for (j = 0; j < t->used; j++) {
            if (!(detailed[j] & 1) && (best < 0 || t->keys[j].ticks > t->keys[best].ticks)) {
                best = j;
            }
        }
        {
            const DrawDesc *d = &t->keys[best].d;
            double each = ticks_ms(t->keys[best].ticks) / t->keys[best].count;
            detailed[best] |= 1; // Shown
            snprintf(line, sizeof(line),
                     "  %.3f / %.3f ms x%u, %lu tris, %s #%d: tex %dx%d %s%s mips %d, blend %d depth %s alpha test %d "
                     "fog %d cycles %d flat %d %s",
                     ticks_ms(t->keys[best].ticks) / frames * perFrame, each, t->keys[best].count,
                     t->keys[best].tris / t->keys[best].count, d->kind < PROF_KINDS ? prof_kind_name(d->kind) : "?",
                     d->idx, d->w, d->h, d->tex0 != NULL && d->fmt < 14 ? sFmt[d->fmt] : "none",
                     d->tex1 != NULL ? " +2nd" : "", d->levels, d->blend,
                     d->depth == 3 ? "test+write" : d->depth == 1 ? "test" : d->depth == 2 ? "write" : "off",
                     d->alphaTest, d->fog, d->cycles, d->flat,
                     d->path == 0   ? "triangles"
                     : d->path == 1 ? "model"
                     : d->path == 2 ? "meshes"
                     : d->path == 3 ? "COLOUR CLEAR drawn"
                                    : "DEPTH CLEAR drawn");
            emit(ctx, line);
        }
    }
    // The detail of the 3 costliest single draws (by their own costliest time).
    for (n = 0; n < 3; n++) {
        int best = -1;
        for (j = 0; j < t->used; j++) {
            if (!(detailed[j] & 2) && (best < 0 || t->keys[j].maxTicks > t->keys[best].maxTicks)) {
                best = j;
            }
        }
        if (best < 0 || t->keys[best].maxTicks == 0) {
            break;
        }
        detailed[best] |= 2;
        dp_detail_line(line, sizeof(line),
                       n == 0 ? "the costliest single one," : n == 1 ? "the 2nd costliest," : "the 3rd costliest,",
                       t->keys[best].maxTicks, &t->keys[best].d, &t->keys[best].det);
        emit(ctx, line);
    }
    t->used = 0;
    t->ticksAll = 0;
    t->timed = 0;
}

static void dp_emit_log(void *ctx, const char *line) {
    (void) ctx;
    plat_log("%s", line);
}

static void PLAT_COLD dp_log(void) {
    dp_lines(&sDpTab, sDpFrames, sDpCount, 14, dp_emit_log, NULL);
    sDpFrames = 0;
}

/******************************** 7. A solid rectangle as the frame's clear ********************************/

/*
 * DKR_RECT_FILL (on, New 3DS; round 5): bench #469's per-draw list had, as the first draw of race frames, a
 * rectangle over the whole screen in one flat colour (untextured, opaque, no depth test or write, one cycle) costing
 * the GPU ~1.9 ms: as much as a clear drawn, after the game's own clear had already been made a memory fill. Drawn
 * before anything else in the frame, such a rectangle is a clear in another colour, so it goes the same way
 * (colour_fill: the fill writes the colour the GPU would have drawn, read back once per colour, and any lines at the
 * edges the fill can't reach are drawn), replacing the earlier fill. 0 draws it, as before.
 */
static int rect_colour_input(const GfxDrawState *st, const GfxVertex *v, int numVerts, int input, int ch, u8 *out) {
    int i;
    switch (input) {
        case GFX_CC_ZERO: *out = 0; return 1;
        case GFX_CC_ONE: *out = 255; return 1;
        case GFX_CC_PRIM: *out = st->prim[ch]; return 1;
        case GFX_CC_ENV: *out = st->env[ch]; return 1;
        case GFX_CC_PRIM_ALPHA: *out = st->prim[3]; return 1;
        case GFX_CC_ENV_ALPHA: *out = st->env[3]; return 1;
        case GFX_CC_SHADE:
        case GFX_CC_SHADE_ALPHA: {
            int c = input == GFX_CC_SHADE_ALPHA ? 3 : ch;
            const u8 *p0 = &v[0].r;
            for (i = 1; i < numVerts; i++) {
                if ((&v[i].r)[c] != p0[c]) {
                    return 0; // Shaded across the rectangle
                }
            }
            *out = p0[c];
            return 1;
        }
        default: return 0;
    }
}

/* The constant a one-cycle equation gives (only those whose result is one of its inputs: (a - b) * 0 + d, or
 * (x - x) * c + d), or 0 if none. */
static int rect_equation(const GfxDrawState *st, const GfxVertex *v, int numVerts, const GfxCCEquation *eq, int ch,
                         u8 *out) {
    if (eq->c != GFX_CC_ZERO && eq->a != eq->b) {
        return 0;
    }
    return rect_colour_input(st, v, numVerts, eq->d, ch, out);
}

/* Only for the frame's first draw (gfxb_draw_indexed): out of the per-draw code (P57 G). */
static int __attribute__((noinline, cold)) rect_as_fill(const GfxDrawState *st, const GfxVertex *v, int numVerts,
                                                         const u16 *indices) {
    u8 c[4];
    short rect[4];
    float x0 = 1e9f, x1 = -1e9f, y0 = 1e9f, y1 = -1e9f;
    int i;
    if (__builtin_expect(sRectFill < 0, 0)) {
        sRectFill = plat_switch("DKR_RECT_FILL", !plat_old_3ds()) != 0;
    }
    if (!sRectFill || sClearing || sStereo || !st->flat || st->textures[0] != NULL || st->blend != GFX_BLEND_OPAQUE ||
        st->depthTest || st->depthWrite || st->alphaTest || st->fogEnabled || st->combiner.numCycles != 1 ||
        numVerts < 3 || numVerts > 6) {
        return 0;
    }
    for (i = 0; i < 3; i++) {
        if (!rect_equation(st, v, numVerts, &st->combiner.rgb[0], i, &c[i])) {
            return 0;
        }
    }
    if (!rect_equation(st, v, numVerts, &st->combiner.alpha[0], 3, &c[3])) {
        return 0;
    }
    for (i = 0; i < numVerts; i++) {
        float w = v[i].w, x, y;
        if (w <= 0.0f) {
            return 0;
        }
        x = v[i].x / w;
        y = v[i].y / w;
        x0 = x < x0 ? x : x0;
        x1 = x > x1 ? x : x1;
        y0 = y < y0 ? y : y0;
        y1 = y > y1 ? y : y1;
    }
    // Back to the game's screen (draw_clear_rect's inverse), within the draw's scissor. Two triangles over a box
    // only cover it if they are its two halves: the area they cover must be the box's.
    {
        float area = 0.0f;
        for (i = 0; i < 6; i += 3) {
            const GfxVertex *a = &v[indices[i]], *b = &v[indices[i + 1]], *d = &v[indices[i + 2]];
            if (indices[i] >= numVerts || indices[i + 1] >= numVerts || indices[i + 2] >= numVerts) {
                return 0;
            }
            area += fabsf((b->x / b->w - a->x / a->w) * (d->y / d->w - a->y / a->w) -
                          (d->x / d->w - a->x / a->w) * (b->y / b->w - a->y / a->w)) *
                    0.5f;
        }
        if (area < (x1 - x0) * (y1 - y0) * 0.999f) {
            return 0;
        }
    }
    rect[0] = (short) ceilf((x0 + 1.0f) * (GFX_SCREEN_WIDTH / 2.0f) - 0.01f);
    rect[2] = (short) floorf((x1 + 1.0f) * (GFX_SCREEN_WIDTH / 2.0f) + 0.01f);
    rect[1] = (short) ceilf((1.0f - y1) * (GFX_SCREEN_HEIGHT / 2.0f) - 0.01f);
    rect[3] = (short) floorf((1.0f - y0) * (GFX_SCREEN_HEIGHT / 2.0f) + 0.01f);
    if (rect[0] < st->scissor[0]) rect[0] = st->scissor[0];
    if (rect[1] < st->scissor[1]) rect[1] = st->scissor[1];
    if (rect[2] > st->scissor[2]) rect[2] = st->scissor[2];
    if (rect[3] > st->scissor[3]) rect[3] = st->scissor[3];
    if (rect[0] > 0 || rect[2] < GFX_SCREEN_WIDTH - 1) {
        return 0; // Only a whole-screen one (narrower ones would leave the earlier fill's colour beside them)
    }
    if (!colour_fill(rect, ((u32) c[0] << 24) | ((u32) c[1] << 16) | ((u32) c[2] << 8) | c[3])) {
        return 0;
    }
    sRectFills++;
    return 1;
}

/******************************** 8. The race's GPU census ********************************/

/*
 * DKR_GPU_CENSUS (P62 M1, 2026-11-22; port_autorun.c, on in the New 3DS's switch bench and boss fights): sections 1
 * and 6 log their numbers every 600 frames, so a bench issue only shows the last race's. While a test run's race is
 * counted, they are also added up for the race (sCensus*, sCensusTab), and at its end port_autorun.c writes them to
 * autorun_gpudraws.txt. The game thread asks (sCensusReq); the renderer starts and stops counting at its next frame
 * (census_service, in timeline_take), and once it has stopped the game thread reads the totals: the renderer doesn't
 * touch them again until the next start.
 */
static void census_service(void) {
    int r = sCensusReq;
    sCensusReq = 0;
    if (r == 1) {
        sCensusFill = sCensusList = sCensusCopy = sCensusWhole = 0;
        memset(sCensusKindTicks, 0, sizeof(sCensusKindTicks));
        sCensusFrames = sCensusKindFrames = sCensusDpFrames = 0;
        sCensusDrawSum = 0;
        sCensusTab.used = 0;
        sCensusTab.ticksAll = 0;
        sCensusTab.timed = 0;
        memset(sCensusStart, 0, sizeof(sCensusStart));
        memset(sCensusStartOther, 0, sizeof(sCensusStartOther));
        sCensusState = 1;
    } else if (r == 2) {
        __sync_synchronize();
        sCensusState = 2;
    }
}

typedef struct CensusOut {
    char *out;
    int size, at;
} CensusOut;

static void census_emit(void *ctx, const char *line) {
    CensusOut *o = (CensusOut *) ctx;
    if (o->at < o->size - 1) {
        int n = snprintf(o->out + o->at, o->size - o->at, "%s\n", line);
        o->at += n > 0 ? n : 0;
        if (o->at > o->size - 1) {
            o->at = o->size - 1;
        }
    }
}

/* Game thread (port_autorun.c): 1 start counting, 2 stop; 3 the stopped race's lines into out (their length, or -1
 * while the renderer hasn't stopped yet). */
int port_gpu_census(int request, char *out, int size) {
    CensusOut o;
    char line[512];
    int k, at;
    if (request == 1 || request == 2) {
        sCensusReq = request;
        return 1;
    }
    if (sCensusState != 2 || sCensusReq != 0) {
        return -1;
    }
    __sync_synchronize();
    o.out = out;
    o.size = size;
    o.at = 0;
    if (size > 0) {
        out[0] = 0;
    }
    if (sCensusFrames == 0) {
        census_emit(&o, "GPU timeline: no frames timed (the profiler wasn't recording, or the timeline is off)");
    } else {
        double f = 1.0 / sCensusFrames;
        snprintf(line, sizeof(line),
                 "GPU timeline (%u frames): %.2f ms a frame from start to finish: memory fills %.2f, command lists %.2f, "
                 "copies to the screen %.2f",
                 sCensusFrames, ticks_ms(sCensusWhole) * f, ticks_ms(sCensusFill) * f, ticks_ms(sCensusList) * f,
                 ticks_ms(sCensusCopy) * f);
        census_emit(&o, line);
    }
    if (sCensusKindFrames > 0) {
        at = snprintf(line, sizeof(line), "GPU command lists by kind (%u frames cut at each kind, ms):",
                      sCensusKindFrames);
        for (k = 0; k <= PROF_KINDS && at < (int) sizeof(line) - 40; k++) {
            if (sCensusKindTicks[k] != 0) {
                at += snprintf(line + at, sizeof(line) - at, " %s %.2f,",
                               k == GPU_KIND_MIXED ? "past the cuts" : prof_kind_name(k),
                               ticks_ms(sCensusKindTicks[k]) / sCensusKindFrames);
            }
        }
        if (line[at - 1] == ',') {
            line[at - 1] = 0;
        }
        census_emit(&o, line);
    } else {
        census_emit(&o, "GPU command lists by kind: no frames cut (3D, or DKR_GPU_KINDS off)");
    }
    if (sCensusDpFrames > 0) {
        dp_lines(&sCensusTab, sCensusDpFrames, (int) (sCensusDrawSum / sCensusDpFrames), 12, census_emit, &o);
        // The frame-start draws: each place's draws, how often (the frames that timed that place), ms each on average.
        for (k = 0; k < CENSUS_START; k++) {
            int j;
            for (j = 0; j < CENSUS_START_KEYS && sCensusStart[k][j].count != 0; j++) {
                char what[96];
                snprintf(what, sizeof(what), "frame-start place %d, %u times, %.3f ms each on average, costliest", k,
                         sCensusStart[k][j].count, ticks_ms(sCensusStart[k][j].ticks) / sCensusStart[k][j].count);
                dp_detail_line(line, sizeof(line), what, sCensusStart[k][j].maxTicks, &sCensusStart[k][j].d,
                               &sCensusStart[k][j].det);
                census_emit(&o, line);
            }
            if (sCensusStartOther[k] != 0) {
                snprintf(line, sizeof(line), "GPU draws: frame-start place %d: %u more draws of other kinds", k,
                         sCensusStartOther[k]);
                census_emit(&o, line);
            }
        }
    } else {
        census_emit(&o, "GPU draws: no frames timed by draw (3D, or DKR_GPU_DRAWS off)");
    }
    sCensusState = 0;
    return o.at;
}
