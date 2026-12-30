/*
 * Display list interpreter for the F3DDKR microcode and the RDP.
 *
 * Vertices are transformed on the CPU (the game already supplies combined model-view-projection matrices),
 * textures are decoded from RDRAM into RGBA8888 and cached, and the RDP colour combiner and blender settings are
 * translated into a GfxDrawState for the backend (gfx_backend.h).
 */
#include <ultra64.h>
#include "types.h"
#include "f3ddkr.h"
#include "structs.h"
#include "port.h"
#include "plat/plat.h"
#include "plat/profile.h"
#include "gfx_backend.h"
#include "gfx_split.h"
#include "gfx_census.h"
#include "port_drawtag.h"
#include "gfx_internal.h"
#include "gfx_waves.h"
#include "plat/texpack.h"

#define MAX_VERTICES 64
#define MAX_BATCH_TRIANGLES GFX_MAX_BATCH_TRIANGLES
#define MAX_BATCH_VERTICES GFX_MAX_BATCH_VERTICES
#define DL_STACK_SIZE GFX_LIST_DEPTH

/******************************** State ********************************/

typedef struct RspVertex {
    float x, y, z, w; // Clip space, already including the viewport transform (see gfx_backend.h)
    union {
        struct {
            u8 r, g, b, a;
        };
        u32 rgba; // The four together, as GfxVertex holds them: copied as one word (draw_dkr_triangles)
    };
    union {
        struct {
            u8 fog;
            u8 fogValid; // The fog factor is only worked out while G_FOG is set (see load_vertices)
            u8 flat;     // Loaded with an orthographic matrix: drawn flat on the screen (1, or GFX_FLAT_PLACED for a sprite)
            u8 unused;
        };
        u32 fogFlat; // The same as one word, written at once by load_vertices (fog in the low byte)
    };
} RspVertex;

typedef struct Tile {
    u8 fmt, siz;
    u16 line; // In 64 bit words
    u16 tmem; // In 64 bit words
    u8 palette;
    u8 cms, cmt;
    u8 masks, maskt;
    u8 shifts, shiftt;
    u16 uls, ult, lrs, lrt; // 10.2 fixed point
} Tile;

/* What a texture load put into TMEM. Textures are decoded straight from RDRAM using this information. */
typedef struct TmemLoad {
    const u8 *addr;
    u32 size;       // Bytes loaded
    u32 rowStride;  // Bytes between rows in RDRAM (LoadTile), or 0 for LoadBlock
    u32 tmemLine;   // LoadTile: bytes between rows in TMEM (the load tile's line)
    u8 lineSwapped; // LoadBlock without dxt: odd rows are stored pre-swapped
    u8 valid;
    u16 dxt;        // LoadBlock's dxt (G8: the row stride emulators derive from it, texpack_replace)
} TmemLoad;

static struct {
    // RSP
    float matrices[4][4][4];
    s32 curMatrix;
    s32 billboard;
    RspVertex verts[MAX_VERTICES];
    s32 vertexIndex;
    s32 vertsWithoutFog; // Some vertices were loaded with G_FOG off, so they have no fog factor yet
    u64 flatVerts;       // Bit i: verts[i] may be flat (DKR_WALK_LEAN; a load with no flat vertices clears its bits)
    u32 geometryMode;
    float vpScale[3], vpTrans[3];
    s16 fogMul, fogOffset;

    // RDP
    u32 omH, omL;
    u32 combineW0, combineW1;
    GfxCombiner combiner;
    u8 combinerTextures[3]; // Indexed by the number of cycles: bit 0 if the combiner reads texel 0, bit 1 texel 1
    u8 combinerShadeAlpha;  // P60 C: the combiner reads the shade alpha (combiner_shade_alpha)
    u8 prim[4], env[4], fogColor[4], blendColor[4];
    u8 primLodFrac;
    u32 fillColor;
    Tile tiles[8];
    struct {
        u8 fmt, siz;
        u16 width;
        const u8 *addr;
    } timg;
    TmemLoad tmem[512 / 8 + 1]; // Indexed by TMEM address in units of 8 words (64 bytes)
    u64 tmemValid;              // Bit i: tmem[i].valid, so that a load can forget the ones it covers at once
    const u8 *tlutAddr;
    u32 tlutCount;
    s32 tlutFirst; // The TLUT entry tlutAddr is (TMEM word - 256).
    const u8 *colorImage;
    const u8 *depthImage;
    s16 scissor[4];
    u32 rdpHalf1, rdpHalf2;
} g;

static s32 sTraceFrame = -1;
static s32 sTracing; // This frame is the traced one (DKR_TRACE_FRAME, or a snapshot): one flag for the walk to test

/* Code the walk rarely or never runs (logging, tracing, diagnostics) is kept out of its hot functions, so that
 * what runs every frame stays within the Old 3DS's 16 KB instruction cache (roadmap O9), and the per-draw functions
 * are HOT: laid out together on the 3DS. They run on the game's core (the two-core renderer's walk), so they are
 * PLAT_HOT_GAME, apart from the backend's PLAT_HOT code on the other core (plat.h, P57 D); native_piece_run, which
 * the backend thread runs, is PLAT_HOT. */
#define COLD PLAT_COLD
#define NOINLINE PLAT_NOINLINE
#define HOT PLAT_HOT_GAME
#define HOT_WALK PLAT_HOT_WALK
#define UNLIKELY(x) __builtin_expect((x) != 0, 0)

/*
 * Differential testing (DKR_DIFF_EVERY=n, 3DS build): every nth frame is also drawn by the software reference renderer
 * (3ds/gfx_ref.c) and both results are saved to the data directory, as diff_NNNNN_ref.png and diff_NNNNN_gpu.bin,
 * for port/tools/diff_frames.py to compare.
 */
#ifdef PORT_GFX_REFERENCE
void refb_init(void);
int refb_ready(void); // Its whole-screen buffers could be had from the heap (3ds/gfx_ref.c)
void refb_start_frame(void);
void refb_end_frame(void);
void refb_clear_color(const short rect[4], unsigned char r, unsigned char g, unsigned char b, unsigned char a);
void refb_clear_depth(const short rect[4]);
void refb_draw_indexed(const GfxDrawState *state, const GfxVertex *verts, int numVerts, const unsigned short *indices,
                       int numTriangles);
void refb_save_png(const char *path);
void gfxb_capture_frame(const char *path);
void gfxb_log_draws(int snapshotFrame);
static s32 sDiffEvery;
static s32 sRefActive;
static s32 sRefInitialised;
static s32 sSnapGpuOnly; // A snapshot without the reference renderer (no memory): the GPU's picture only
#define REF_CALL(call)                                                                                                 \
    do {                                                                                                               \
        if (UNLIKELY(sRefActive)) {                                                                                    \
            call;                                                                                                      \
        }                                                                                                              \
    } while (0)
#else
#define REF_CALL(call)
#endif
#ifdef PORT_GFX_REFERENCE
#define REF_ACTIVE() sRefActive
#else
#define REF_ACTIVE() 0
#endif
#define TRACE(...)                        \
    if (UNLIKELY(sTracing)) {             \
        plat_log(__VA_ARGS__);            \
    }

/*
 * The batch of triangles waiting to be drawn, as vertices and indices into them (gfxb_draw_indexed). Corners that are
 * the same vertex drawn with the same texture coordinates share one entry (see draw_dkr_triangles), so the backend
 * converts each about once instead of three times a triangle, and the GPU transforms it once.
 */
static GfxVertex sBatchVerts[MAX_BATCH_VERTICES];
static u16 sBatchIndices[MAX_BATCH_TRIANGLES * 3];
static s32 sBatchCount;    // Triangles
static s32 sBatchVertices; // Vertices used
static GfxDrawState sBatchState;
/* P60 D (DKR_SPRITE_GS, sprite_point_try): while set, the batch holds sprite points in sPtBatch instead of triangles,
 * two triangles and four vertices counted for each, so that the batch's room and emptiness tests stay the same. */
static GfxSpritePoint sPtBatch[GFX_MAX_SPRITE_POINTS];
static s32 sBatchPoints;
static s32 sSpriteGs;      // DKR_SPRITE_GS: 0 off, 1 or 2 on (the backend reads which, see gfx_c3d.c)
static s32 sSpriteGsCheck; // DKR_SPRITE_GS_CHECK (sprite_point_check)
/* Points made, sprite tiles left as triangles, draws, corners checked, corners differing, then the tiles left as
 * triangles by reason: opaque (the sorter's), flat, any other */
static unsigned long sSprStats[8];
/* P65 rank 1 (DKR_SPRITE_TABLE, sprite_table_try): while set, the batch holds sprite table vertices (sTabVerts, in
 * sTabGroups' groups) instead of triangles, the triangles and their corners counted as for triangles. */
static GfxTabVertex sTabVerts[GFX_TAB_MAX_VERTS];
static GfxTabGroup sTabGroups[GFX_TAB_GROUPS];
static s32 sBatchTable, sTabVertCount, sTabGroupCount;
static float sTabFogMul, sTabFogOffset;
static s32 sSpriteTable;      // DKR_SPRITE_TABLE
static s32 sSpriteTableCheck; // DKR_SPRITE_TABLE_CHECK (sprite_table_check; 2: the check broken on purpose, rule K6)
/* Tiles drawn from the table, table draws, tiles left to the old way (by reason: load not noted, anchor, the tile,
 * the state), loads noted, loads transformed late, corners checked, corners differing */
static unsigned long sTabStats[10];
/* The batch of model triangles (GPU vertex maths, P30), see sModelVerts, and the batch of mesh parts (P31, P34),
 * see mesh_part, which share the state and parameters: only one of the three batches holds triangles at a time. */
static s32 sModelCount;
static s32 sFxJoinOpen; // P93 (DKR_FX_JOIN): the waiting model batch holds joined effect records (native_fx_join)
static GfxDrawState sModelState;
static s32 sMeshPartCount;
/* Changes whenever the batch's vertices become invalid (a flush, or a new triangle command): entries of the
 * triangle command's shared vertex table are only valid for the generation they were made in. */
static u32 sBatchGeneration;


/*
 * The draw state of the last triangle command. Between two triangle commands DKR usually only loads vertices or
 * matrices, so the next one can reuse it instead of building it (and looking up its textures) again. Any command that
 * can change the draw state clears sTriStateValid (see sOpInfo).
 */
static GfxDrawState sTriState;
static s32 sTriStateValid;
static s32 sFrameCount;
static unsigned long sNDrawStats[3]; // Native draws: drawn, materials captured, dropped
static s32 sOpaquePending; // Sorted opaque CPU batches wait to be drawn (opaque_flush)
static void opaque_flush(void);
#define OPAQUE_FLUSH()                                                                                                 \
    do {                                                                                                               \
        if (sOpaquePending) {                                                                                          \
            opaque_flush();                                                                                            \
        }                                                                                                              \
    } while (0)

/*
 * Where the display list walk's time goes while the profiler is on (P26; the profile.h PROF_PART_WALK parts). The
 * clock is read only when the walk moves from one part to another, which leaves runs of state commands untimed one by
 * one. Each span between two reads also holds about one read's own cost, which is taken back out of its part (and,
 * through PROF_PART_WALK_TIMER, out of the renderer's time). Draws and texture decodes are timed elsewhere, so their
 * parts here only keep them out of the others.
 *
 * On the 3DS a clock read is a system call (svcGetSystemTick), and the walk makes over a thousand of them in a race
 * frame (one per command that changes the part, two per texture lookup, draw state and draw): on an Old 3DS they cost
 * milliseconds, and each one also evicts the renderer's code and data from the 16 KB caches. DKR_WALK_PARTS=0 (the
 * Old 3DS's default) leaves the breakdown off: the walk then
 * reads nothing, and the renderer's time (PROF_RDP, one read at each end of the display list) still counts. The
 * reads sit out of line and cold, so the hot loop carries one load and branch per command.
 */
enum WalkPart {
    WALK_COMMANDS,
    WALK_MATRICES,
    WALK_VERTICES,
    WALK_TRIANGLES,
    WALK_RECTS,
    WALK_DRAWSTATE,
    WALK_TEXTURES,
    WALK_FRAMEEND,
    WALK_DRAWS,
    WALK_DECODE,
    WALK_PART_COUNT
};
#define WALK_REPORTED WALK_DRAWS // Parts before this one are reported, in the order of the PROF_PART_WALK ones

static s32 sWalkParts; // DKR_WALK_PARTS: time the walk's parts while the profiler is on (read_switches)
static s32 sWalkTimed; // This display list's parts are being timed (walk_begin)
static u32 sWalkPart;
static unsigned long long sWalkLast;
static unsigned long long sWalkTicks[WALK_PART_COUNT];
static u32 sWalkSpans[WALK_PART_COUNT];
static unsigned long long sWalkReadCost; // Ticks one clock read takes, in 1/256ths

/* The timed walk's switch to this part (walk_switch): the clock read and bookkeeping, out of line and cold, as only
 * the profiler takes them. Callers test for a change of part first, so that runs of commands in one part cost no call. */
static COLD u32 walk_switch_timed(u32 part) {
    u32 old = sWalkPart;
    if (part != old) {
        unsigned long long now = plat_ticks();
        sWalkTicks[old] += now - sWalkLast;
        sWalkSpans[old]++;
        sWalkLast = now;
        sWalkPart = part;
    }
    return old;
}

/* Switches the walk's timing to this part. Returns the part it was in, to switch back to (nothing while untimed). */
static inline u32 walk_switch(u32 part) {
    if (!sWalkTimed) {
        return 0;
    }
    return part != sWalkPart ? walk_switch_timed(part) : part;
}

static void walk_begin(void) {
    s32 i;
    sWalkTimed = sWalkParts && prof_enabled();
    if (!sWalkTimed) {
        return;
    }
    sWalkReadCost = prof_clock_read_cost();
    for (i = 0; i < WALK_PART_COUNT; i++) {
        sWalkTicks[i] = 0;
        sWalkSpans[i] = 0;
    }
    sWalkPart = WALK_COMMANDS;
    sWalkLast = plat_ticks();
}

static void walk_end(void) {
    unsigned long long perSecond, readTicks = 0;
    s32 i;
    if (!sWalkTimed) {
        return;
    }
    sWalkTicks[sWalkPart] += plat_ticks() - sWalkLast;
    sWalkSpans[sWalkPart]++;
    sWalkTimed = FALSE;
    perSecond = plat_ticks_per_second();
    for (i = 0; i < WALK_PART_COUNT; i++) {
        unsigned long long reads = sWalkSpans[i] * sWalkReadCost / 256;
        unsigned long long ticks = sWalkTicks[i] > reads ? sWalkTicks[i] - reads : 0;
        readTicks += sWalkTicks[i] - ticks;
        if (i < WALK_REPORTED) {
            prof_part(PROF_PART_WALK_COMMANDS + i, ticks * 1000000000ULL / perSecond);
        }
    }
    prof_part(PROF_PART_WALK_TIMER, readTicks * 1000000000ULL / perSecond);
}

/*
 * P61 M2 (DKR_WALK_STEPS, default 0; proposals/3ds-old3ds-game-core-hot-plan.md): the walk's time by step, per draw
 * kind, on one frame in 16 while the profiler is on: inside native_record (entry and material checks, the mesh lookup,
 * the box test, the transform, the colour/fog loop, the screen edges, state and axes, the triangle loop and its bucket
 * finds/draws, the other draw paths), and outside it (sprite records, state commands, the split ring's copy, the opaque
 * flush, and the rest of the walk). A clock read at each step change on timed frames; untimed, each mark is one load
 * and a branch. Read one clock read's cost back out of each span. The totals are never reset: each reader
 * (gfx_walk_steps) keeps where it last read.
 */
enum {
    WS_REST,      // The rest of the walk: the dispatcher, tags, matrices, rectangles, everything not below
    WS_ENTRY,     // (1) A record's entry and its material/texture checks, to just before native_find
    WS_FIND,      // (2) native_find
    WS_BOX,       // (3) The track's box test
    WS_TRANSFORM, // (4) The vertex transform (transform_vertices_vfp)
    WS_COLOUR,    // (5) The colour/fog loop
    WS_EDGES,     // (6) The screen-edge loop
    WS_STATE,     // (7) State, axes, opaque_direct_ok
    WS_TRIS,      // (8) The triangle loop
    WS_BUCKET,    // (9) Inside it: bucket finds and draws, batch starts
    WS_SPRITES,   // (10) Sprite records (native_record_append, native_sprite_free): set-up, state and axes
    WS_SPR_CORNERS, // (10a, P65) Inside them: the tile's corners (transform and billboard placement)
    WS_SPR_TRIS,  // (10b, P65) Inside them: its triangles into the batch (and the batch flushes they start)
    WS_OPS,       // (11) native_op and the other state commands
    WS_COPY,      // (12) gfx_split_draw_indexed's copy into the split ring
    WS_FLUSH,     // (13) opaque_flush_now
    WS_PATHS,     // Records that leave by another road: through the slots, the GPU's maths, the backend's maths
    WS_BB_CORNERS, // (P65) Billboard records' corners (native_record_slots / _free with g.billboard), out of "paths"
    WS_BB_TRIS,   // (P65) Their triangles into the batch
    WS_KART_SETUP,  // (P68) GPU-maths kart draws, out of "other paths": box, matrix, check, state, axes, params
    WS_KART_LOOPS,  // (P68) Their corners repacked and their index lists
    WS_KART_QUEUE,  // (P68) Their split ring records: reserve, copy and commit
    WS_COUNT
};
static const char *const sWalkStepNames[WS_COUNT] = {
    "rest", "entry", "find", "box", "transform", "colour/fog", "edges", "state", "triangles", "buckets",
    "sprites", "sprite corners", "sprite tris", "state commands", "split copy", "opaque flush", "other paths",
    "billboard corners", "billboard tris", "kart set-up", "kart corners", "kart queue",
};
static u8 sDrawKind; // The kind being drawn (the draw mix, below)
static s32 sWalkStepsSwitch; // DKR_WALK_STEPS (read_switches)
static s32 sWalkStepsOn;     // This frame's steps are being timed (walk_steps_begin)
static u32 sWalkStepNow, sWalkStepFrameCount;
static unsigned long long sWalkStepLast, sWalkStepReadCost;
static unsigned long long sWalkStepTicks[PORT_DRAW_KINDS][WS_COUNT];
static u32 sWalkStepSpans[PORT_DRAW_KINDS][WS_COUNT];
static volatile u32 sWalkStepFrames;
// The kinds the steps are summed for (P72 B added see-through and effects: Whale Bay's dearest per triangle)
enum { WSG_RACERS, WSG_TRACK, WSG_OBJECTS, WSG_SEE_THROUGH, WSG_EFFECTS, WSG_ALL, WSG_COUNT };
static unsigned long long sWalkStepRead[2][WSG_COUNT][WS_COUNT];
static u32 sWalkStepReadFrames[2];

static COLD u32 walk_step_timed(u32 step) {
    u32 old = sWalkStepNow, kind = sDrawKind < PORT_DRAW_KINDS ? sDrawKind : PORT_DRAW_OTHER;
    unsigned long long now = plat_ticks();
    sWalkStepTicks[kind][old] += now - sWalkStepLast;
    sWalkStepSpans[kind][old]++;
    sWalkStepLast = now;
    sWalkStepNow = step;
    return old;
}

/* Switches the steps' timing to this step; returns the step it was in, to switch back to (0 while untimed). A
 * player's build has no profiler, so no marks either (they cost native_record ~1 KB of code). */
static inline u32 walk_step(u32 step) {
    if (!PLAT_DEBUG_TOOLS || !UNLIKELY(sWalkStepsOn)) {
        return 0;
    }
    return walk_step_timed(step);
}

/* P65: a billboard record's corners or triangles (native_record_slots / native_record_free), timed apart from "other
 * paths" only for billboards (the records a vertex shader could expand, plan rank 1). Returns the step to go back to
 * plus one, 0 when nothing was switched (untimed, or not a billboard). */
static inline u32 walk_bb_step(u32 step) {
    if (!PLAT_DEBUG_TOOLS || !UNLIKELY(sWalkStepsOn) || !g.billboard) {
        return 0;
    }
    return walk_step_timed(step) + 1;
}

static inline void walk_bb_back(u32 back) {
    if (back != 0) {
        walk_step_timed(back - 1);
    }
}

static COLD void walk_steps_begin(void) {
    sWalkStepsOn = sWalkStepsSwitch && prof_enabled() && ++sWalkStepFrameCount % 16 == 0;
    if (!sWalkStepsOn) {
        return;
    }
    if (sWalkStepReadCost == 0) {
        sWalkStepReadCost = prof_clock_read_cost();
    }
    sWalkStepNow = WS_REST;
    sWalkStepLast = plat_ticks();
}

static COLD void walk_steps_end(void) {
    if (!sWalkStepsOn) {
        return;
    }
    walk_step_timed(WS_REST);
    sWalkStepsOn = FALSE;
    __sync_synchronize(); // (the totals are written before the frame count a reader goes by)
    sWalkStepFrames++;
}

unsigned int gfx_walk_kind(void) {
    return sDrawKind;
}

COLD int gfx_walk_steps(int reader, char *out, int size) {
    unsigned long long now[WSG_COUNT][WS_COUNT];
    double perTick = 1e3 / (double) plat_ticks_per_second(), ms[WSG_COUNT][WS_COUNT], all = 0.0;
    u32 frames, k, i;
    int at;
    frames = sWalkStepFrames - sWalkStepReadFrames[reader];
    __sync_synchronize();
    __builtin_memset(now, 0, sizeof(now));
    for (i = 0; i < PORT_DRAW_KINDS; i++) {
        for (k = 0; k < WS_COUNT; k++) {
            unsigned long long reads = sWalkStepSpans[i][k] * sWalkStepReadCost / 256, t = sWalkStepTicks[i][k];
            t = t > reads ? t - reads : 0;
            now[WSG_ALL][k] += t;
            if (i == PORT_DRAW_RACERS) {
                now[WSG_RACERS][k] += t;
            } else if (i == PORT_DRAW_TRACK) {
                now[WSG_TRACK][k] += t;
            } else if (i == PORT_DRAW_OBJECTS) {
                now[WSG_OBJECTS][k] += t;
            } else if (i == PORT_DRAW_SEE_THROUGH) {
                now[WSG_SEE_THROUGH][k] += t;
            } else if (i == PORT_DRAW_EFFECTS) {
                now[WSG_EFFECTS][k] += t;
            }
        }
    }
    for (i = 0; i < WSG_COUNT; i++) {
        for (k = 0; k < WS_COUNT; k++) {
            ms[i][k] = frames ? (now[i][k] - sWalkStepRead[reader][i][k]) * perTick / frames : 0.0;
            sWalkStepRead[reader][i][k] = now[i][k];
        }
    }
    sWalkStepReadFrames[reader] += frames;
    if (frames == 0 || size <= 0) {
        if (size > 0) {
            out[0] = '\0';
        }
        gfx_split_wait_kinds(reader, NULL, 0); // (the waits' window starts with the steps')
        return 0;
    }
    for (k = 0; k < WS_COUNT; k++) {
        all += ms[WSG_ALL][k];
    }
    // Both readers (the log's and autorun_cores.txt's, P72 B) split each step by kind
    at = plat_snprintf(out, size, "walk steps (ms a frame, racers / track / objects / see-through / effects / all; "
                                  "%.2f in all):", all);
    for (k = 0; k < WS_COUNT && at < size; k++) {
        if (ms[WSG_ALL][k] < 0.005) {
            continue;
        }
        at += plat_snprintf(out + at, size - at, " %s %.2f/%.2f/%.2f/%.2f/%.2f/%.2f,", sWalkStepNames[k],
                            ms[WSG_RACERS][k], ms[WSG_TRACK][k], ms[WSG_OBJECTS][k], ms[WSG_SEE_THROUGH][k],
                            ms[WSG_EFFECTS][k], ms[WSG_ALL][k]);
    }
    if (at < size) {
        at += plat_snprintf(out + at, size - at, " %lu frames timed;", (unsigned long) frames);
    }
    if (at < size - 1) {
        at += gfx_split_wait_kinds(reader, out + at, size - at); // (Whale Bay cost finder step B)
    }
    return at < size ? at : size - 1;
}

/******************************** Helpers ********************************/

static inline const u8 *seg_addr(u32 addr) {
    // DKR only ever passes plain pointers (segment 0 has a zero base).
    return (const u8 *) (uintptr_t) addr;
}

static inline void unpack_rgba(u32 c, u8 *out) {
    out[0] = c >> 24;
    out[1] = c >> 16;
    out[2] = c >> 8;
    out[3] = c;
}

/******************************** Textures ********************************/

/*
 * Big enough to hold every texture a level has loaded (DKR allows 700) plus the variants drawn with other wrap modes,
 * so that entries are only replaced once the game has freed their textures.
 */
#define TEX_CACHE_SIZE 2048
#define TEX_CACHE_PROBES 8

typedef struct TexCacheEntry {
    const u8 *addr;
    const u8 *tlut;
    u32 hash;
    u16 width, height;
    u8 fmt, siz, lineSwapped, used;
    u8 wrapS, wrapT, tlutType;
    u8 gen; // Moves on when the entry is freed, so that the lookup memo notices (tex_memo_check)
    u32 lastFrame;
    u32 hashSize;  // The bytes hashed at addr (and at tlut, tlutBytes), for sweep_stale_textures
    u16 tlutBytes;
    GfxTexture tex;
    GfxTexture otherFilter; // The same texture with the other filter, sharing its GPU copy (when hasOtherFilter)
    u8 hasOtherFilter;
    u8 atlasState[2];       // For each filter: ATLAS_UNKNOWN, ATLAS_NEVER, ATLAS_UNPLACED or ATLAS_PAGE0 + a page
    u8 atlasX[2], atlasY[2]; // For each filter: where the texture's first texel sits in its page
    u32 dying; // Freed through the backend's queue, kept (with its pixels) until this ticket is done; 0 = not
    u32 hdBytes; // G8: what the texture pack charged for tex.hdPixels (texpack_release)
    u32 seq;   // R3: the texture queue's position when it was decoded or last loaded again (see sTexFreeLater)
    u8 gxClass, gxWanted; // Graphics upgrades (gx_tex.inc): what it is drawn as, and the copy that was wanted for it
    u32 fullB; // DKR_TEX_REUSE: the second half of its texels' full hash (the first is sTexFull)
} TexCacheEntry;

static TexCacheEntry sTexCache[TEX_CACHE_SIZE];
/* DKR_TEX_REUSE (tex_reuse_take): each entry's full hash of its texels and palette, first half (0: none), packed. */
static u32 sTexFull[TEX_CACHE_SIZE];
/* P61 W2 (DKR_NMAT_ONCE): moves whenever a cache entry stops being usable (free_entry, free_entry_later: used cleared,
 * gen moved), so a material whose textures were found usable earlier in this frame, at this epoch, still has them. */
static u32 sTexFreeEpoch;
static u32 sLaneEpoch = 1; // P93 (DKR_SPRITE_LANE): moves when a texture's place in a pinned page may have (lane_tile)
/* The texture queue's position (see prewarm_textures) that decodes are stamped with: the notice being run, or during a
 * frame the next one. */
static u32 sTexSeqNow;
/* Each entry's texture address (NULL when unused), packed so that dropping freed textures doesn't read every entry. */
static const u8 *sTexCacheAddr[TEX_CACHE_SIZE];
static s32 sPrewarming;       // Decoding textures the game has just loaded, outside of any display list
static s32 sBetweenFrames;    // P53: prewarm_textures runs during a level load, outside any frame (no profiler time)
static u32 sRecentEvictions;  // Entries replaced although drawn in the last 60 frames (should stay 0)

/* A cheap hash of the texture data, used to notice when memory has been reused for something else. */
/* Out of line: a texture is hashed once in DKR_TEX_REHASH frames, so the lookups' code doesn't carry the loop. */
static NOINLINE u32 sample_hash(const u8 *data, u32 size) {
    u32 h = 2166136261u ^ size;
    u32 step = (size > 256) ? size / 64 : 1;
    u32 i;
    for (i = 0; i < size; i += step) {
        h = (h ^ data[i]) * 16777619u;
    }
    return h;
}

static inline u32 rgba(u32 r, u32 g, u32 b, u32 a) {
    return r | (g << 8) | (b << 16) | (a << 24);
}

static inline u32 rgba5551_to_8888(u16 c) {
    u32 r = (c >> 11) & 0x1F, gg = (c >> 6) & 0x1F, b = (c >> 1) & 0x1F;
    return rgba((r << 3) | (r >> 2), (gg << 3) | (gg >> 2), (b << 3) | (b >> 2), (c & 1) ? 255 : 0);
}

static inline u32 ia16_to_8888(u16 c) {
    u32 i = c >> 8, a = c & 0xFF;
    return rgba(i, i, i, a);
}

/* Reads byte "offset" of a texture row, undoing the odd line swap when needed. */
static inline u8 tex_byte(const TmemLoad *load, u32 row, u32 rowBytes, u32 x, u8 swapMask) {
    u32 offset;
    if (load->rowStride != 0) {
        offset = row * load->rowStride + x;
    } else {
        offset = row * rowBytes + x;
        if ((row & 1) && load->lineSwapped) {
            offset ^= swapMask;
        }
    }
    return load->addr[offset];
}

/* Bytes per texture row in RDRAM. For 32 bit textures TMEM splits each texel across two banks, so the tile's line
 * only counts half of the row. */
static inline u32 tile_row_bytes(const Tile *tile) {
    return tile->line * ((tile->siz == G_IM_SIZ_32b) ? 16 : 8);
}

static s32 sTexDecodeCheck = -1; // DKR_TEX_DECODE_CHECK=1: decode_texture also checked against the old way

/* The texel by texel decode that decode_texture replaced, kept for its DKR_TEX_DECODE_CHECK=1 check. */
__attribute__((noinline, cold)) static void decode_texture_ref(u32 *out, const TmemLoad *load, const Tile *tile, u32 width,
                                                     u32 height, const u8 *tlut) {
    u32 x, y;
    u32 rowBytes = tile_row_bytes(tile);
    u8 swapMask = (tile->siz == G_IM_SIZ_32b) ? 8 : 4;
    u8 b0, b1, b2, b3;

    for (y = 0; y < height; y++) {
        for (x = 0; x < width; x++) {
            u32 c = 0;
            switch (tile->siz) {
                case G_IM_SIZ_4b:
                    b0 = tex_byte(load, y, rowBytes, x >> 1, swapMask);
                    b0 = (x & 1) ? (b0 & 0xF) : (b0 >> 4);
                    if (tile->fmt == G_IM_FMT_CI) {
                        const u8 *p = tlut + b0 * 2; // tlut is the tile's palette (find_texture)
                        c = (g.omH & (3 << G_MDSFT_TEXTLUT)) == G_TT_IA16 ? ia16_to_8888((p[0] << 8) | p[1])
                                                                          : rgba5551_to_8888((p[0] << 8) | p[1]);
                    } else if (tile->fmt == G_IM_FMT_IA) {
                        // Widened by repeating the bits, as the RDP does.
                        u32 i3 = b0 >> 1, i = (i3 << 5) | (i3 << 2) | (i3 >> 1);
                        c = rgba(i, i, i, (b0 & 1) ? 255 : 0);
                    } else {
                        u32 i = b0 * 17;
                        c = rgba(i, i, i, i);
                    }
                    break;
                case G_IM_SIZ_8b:
                    b0 = tex_byte(load, y, rowBytes, x, swapMask);
                    if (tile->fmt == G_IM_FMT_CI) {
                        const u8 *p = tlut + b0 * 2;
                        c = (g.omH & (3 << G_MDSFT_TEXTLUT)) == G_TT_IA16 ? ia16_to_8888((p[0] << 8) | p[1])
                                                                          : rgba5551_to_8888((p[0] << 8) | p[1]);
                    } else if (tile->fmt == G_IM_FMT_IA) {
                        u32 i = (b0 >> 4) * 17, a = (b0 & 0xF) * 17;
                        c = rgba(i, i, i, a);
                    } else {
                        c = rgba(b0, b0, b0, b0);
                    }
                    break;
                case G_IM_SIZ_16b:
                    b0 = tex_byte(load, y, rowBytes, x * 2, swapMask);
                    b1 = tex_byte(load, y, rowBytes, x * 2 + 1, swapMask);
                    if (tile->fmt == G_IM_FMT_IA) {
                        c = ia16_to_8888((b0 << 8) | b1);
                    } else {
                        c = rgba5551_to_8888((b0 << 8) | b1);
                    }
                    break;
                case G_IM_SIZ_32b:
                    b0 = tex_byte(load, y, rowBytes, x * 4, swapMask);
                    b1 = tex_byte(load, y, rowBytes, x * 4 + 1, swapMask);
                    b2 = tex_byte(load, y, rowBytes, x * 4 + 2, swapMask);
                    b3 = tex_byte(load, y, rowBytes, x * 4 + 3, swapMask);
                    c = rgba(b0, b1, b2, b3);
                    break;
            }
            out[y * width + x] = c;
        }
    }
}

/*
 * rgba5551_to_8888 split by byte: green straddles the two, but widening it to 8 bits ((g << 3) | (g >> 2)) only
 * puts its top 3 bits and its bottom 2 in separate places, so the two halves can simply be OR'd together.
 */
static u32 sRgba5551High[256], sRgba5551Low[256];

__attribute__((constructor)) static void build_rgba5551_tables(void) {
    u32 b;
    for (b = 0; b < 256; b++) {
        u32 r = b >> 3, gh = b & 7, gl = b >> 6, bl = (b >> 1) & 0x1F;
        sRgba5551High[b] = rgba((r << 3) | (r >> 2), (gh << 5) | gh, 0, 0);
        sRgba5551Low[b] = rgba(0, gl << 3, (bl << 3) | (bl >> 2), (b & 1) ? 255 : 0);
    }
}

/* The 32 bit colour of each palette entry (CI textures): 16 or 256 entries, as RGBA5551 or IA16. */
static void decode_palette(u32 *out, const u8 *tlut, u32 count) {
    u32 i;
    if ((g.omH & (3 << G_MDSFT_TEXTLUT)) == G_TT_IA16) {
        for (i = 0; i < count; i++) {
            out[i] = ia16_to_8888((tlut[i * 2] << 8) | tlut[i * 2 + 1]);
        }
    } else {
        for (i = 0; i < count; i++) {
            out[i] = rgba5551_to_8888((tlut[i * 2] << 8) | tlut[i * 2 + 1]);
        }
    }
}

/*
 * Out of line (see decode_into_cache). A row at a time: the format is picked once per texture and the line swap
 * once per row, instead of per texel, and palettes are converted once (level loads decode hundreds of textures).
 */
__attribute__((noinline)) static void decode_texture(u32 *out, const TmemLoad *load, const Tile *tile, u32 width,
                                                     u32 height, const u8 *tlut) {
    u32 rowBytes = tile_row_bytes(tile);
    u32 swapMask = (tile->siz == G_IM_SIZ_32b) ? 8 : 4;
    u32 palette[256];
    u32 x, y;
    s32 kind;

    // 0 CI4, 1 IA4, 2 I4, 3 CI8, 4 IA8, 5 I8, 6 IA16, 7 RGBA16, 8 32 bit
    switch (tile->siz) {
        case G_IM_SIZ_4b:
            kind = tile->fmt == G_IM_FMT_CI ? 0 : tile->fmt == G_IM_FMT_IA ? 1 : 2;
            break;
        case G_IM_SIZ_8b:
            kind = tile->fmt == G_IM_FMT_CI ? 3 : tile->fmt == G_IM_FMT_IA ? 4 : 5;
            break;
        case G_IM_SIZ_16b:
            kind = tile->fmt == G_IM_FMT_IA ? 6 : 7;
            break;
        case G_IM_SIZ_32b:
            kind = 8;
            break;
        default:
            bzero(out, width * height * sizeof(u32));
            return;
    }
    if (kind == 0 || kind == 3) {
        decode_palette(palette, tlut, kind == 0 ? 16 : 256);
    }
    for (y = 0; y < height; y++) {
        const u8 *row;
        u32 swap = 0;
        u32 *dst = out + y * width;
        if (load->rowStride != 0) {
            row = load->addr + y * load->rowStride;
        } else {
            row = load->addr + y * rowBytes;
            if ((y & 1) && load->lineSwapped) {
                swap = swapMask;
            }
        }
#define TEX_BYTE(offset) row[(offset) ^ swap]
        switch (kind) {
            case 0:
                for (x = 0; x < width; x++) {
                    u32 b = TEX_BYTE(x >> 1);
                    dst[x] = palette[(x & 1) ? (b & 0xF) : (b >> 4)];
                }
                break;
            case 1:
                for (x = 0; x < width; x++) {
                    u32 b = TEX_BYTE(x >> 1);
                    u32 i3, i;
                    b = (x & 1) ? (b & 0xF) : (b >> 4);
                    // Widened by repeating the bits, as the RDP does.
                    i3 = b >> 1;
                    i = (i3 << 5) | (i3 << 2) | (i3 >> 1);
                    dst[x] = rgba(i, i, i, (b & 1) ? 255 : 0);
                }
                break;
            case 2:
                for (x = 0; x < width; x++) {
                    u32 b = TEX_BYTE(x >> 1);
                    u32 i = ((x & 1) ? (b & 0xF) : (b >> 4)) * 17;
                    dst[x] = rgba(i, i, i, i);
                }
                break;
            case 3:
                for (x = 0; x < width; x++) {
                    dst[x] = palette[TEX_BYTE(x)];
                }
                break;
            case 4:
                for (x = 0; x < width; x++) {
                    u32 b = TEX_BYTE(x);
                    u32 i = (b >> 4) * 17, a = (b & 0xF) * 17;
                    dst[x] = rgba(i, i, i, a);
                }
                break;
            case 5:
                for (x = 0; x < width; x++) {
                    u32 b = TEX_BYTE(x);
                    dst[x] = rgba(b, b, b, b);
                }
                break;
            case 6:
                for (x = 0; x < width; x++) {
                    dst[x] = ia16_to_8888((TEX_BYTE(x * 2) << 8) | TEX_BYTE(x * 2 + 1));
                }
                break;
            case 7:
                for (x = 0; x < width; x++) {
                    dst[x] = sRgba5551High[TEX_BYTE(x * 2)] | sRgba5551Low[TEX_BYTE(x * 2 + 1)];
                }
                break;
            default:
                for (x = 0; x < width; x++) {
                    dst[x] = rgba(TEX_BYTE(x * 4), TEX_BYTE(x * 4 + 1), TEX_BYTE(x * 4 + 2), TEX_BYTE(x * 4 + 3));
                }
                break;
        }
#undef TEX_BYTE
    }
    if (sTexDecodeCheck < 0) {
        sTexDecodeCheck = plat_switch("DKR_TEX_DECODE_CHECK", 0);
    }
    if (sTexDecodeCheck) {
        u32 *ref = plat_malloc(width * height * sizeof(u32));
        if (ref != NULL) {
            decode_texture_ref(ref, load, tile, width, height, tlut);
            if (__builtin_memcmp(ref, out, width * height * sizeof(u32)) != 0) {
                plat_log("texture decode differs: %ux%u fmt %u siz %u", (unsigned) width, (unsigned) height,
                         (unsigned) tile->fmt, (unsigned) tile->siz);
            }
            plat_free(ref);
        }
    }
}

/* The texture format decode_texture's pixels fit exactly (see enum GfxTextureFormat). */
static u8 texture_format(const Tile *tile, u8 tlutType) {
    switch (tile->siz) {
        case G_IM_SIZ_4b:
            if (tile->fmt == G_IM_FMT_CI) {
                return (tlutType == (G_TT_IA16 >> G_MDSFT_TEXTLUT)) ? GFX_TEXFMT_LA8 : GFX_TEXFMT_RGBA5551;
            }
            // IA4 has 3 bit intensity, which 4 bits don't widen to exactly.
            return (tile->fmt == G_IM_FMT_IA) ? GFX_TEXFMT_LA8 : GFX_TEXFMT_LA4;
        case G_IM_SIZ_8b:
            if (tile->fmt == G_IM_FMT_CI) {
                return (tlutType == (G_TT_IA16 >> G_MDSFT_TEXTLUT)) ? GFX_TEXFMT_LA8 : GFX_TEXFMT_RGBA5551;
            }
            return (tile->fmt == G_IM_FMT_IA) ? GFX_TEXFMT_LA4 : GFX_TEXFMT_LA8;
        case G_IM_SIZ_16b:
            return (tile->fmt == G_IM_FMT_IA) ? GFX_TEXFMT_LA8 : GFX_TEXFMT_RGBA5551;
        default:
            return GFX_TEXFMT_RGBA8;
    }
}

static u8 wrap_mode(u8 cm, u8 mask) {
    if ((cm & G_TX_CLAMP) || mask == 0) {
        return GFX_WRAP_CLAMP;
    }
    return (cm & G_TX_MIRROR) ? GFX_WRAP_MIRROR : GFX_WRAP_REPEAT;
}

/*
 * Whether a cache entry has to keep its texture: the batch waiting to be drawn uses it, or the draw being set up
 * ("pinned") already looked it up for its other tile. Replacing it would draw those triangles with another texture.
 */
static s32 track_buckets_use(const GfxTexture *a, const GfxTexture *b);

static s32 texture_in_use(const TexCacheEntry *e, const GfxTexture *pinned) {
    const GfxTexture *other = e->hasOtherFilter ? &e->otherFilter : &e->tex;
    if (&e->tex == pinned || other == pinned) {
        return TRUE;
    }
    if ((sModelCount > 0 || sMeshPartCount > 0) && (&e->tex == sModelState.textures[0] || &e->tex == sModelState.textures[1] ||
                            other == sModelState.textures[0] || other == sModelState.textures[1])) {
        return TRUE;
    }
    if (track_buckets_use(&e->tex, other)) {
        return TRUE;
    }
    return sBatchCount > 0 && (&e->tex == sBatchState.textures[0] || &e->tex == sBatchState.textures[1] ||
                               other == sBatchState.textures[0] || other == sBatchState.textures[1]);
}

static void tex_memo_forget(void);

/*
 * Entries freed through the backend's queue (free_entry_later), unusable until the
 * backend has passed their free, as its queued draws may still point at the entry's textures. Only for frees at a
 * frame's start (dropped and stale textures), where no batch of the walk's own uses them.
 */
#define TEX_DYING_MAX 512
static u16 sTexDying[TEX_DYING_MAX];
static s32 sTexDyingCount;
/*
 * How many dying entries before the walk waits for the backend (dying_reclaim(TRUE)): 64 (one drain for every 64
 * frees, six for a level's) unless P57 A3 (DKR_LOAD_FREES) is on, which makes it 512, so a level's frees take one.
 */
static s32 sTexDyingMax = 64;

/* An entry's decoded texels, and its texture pack picture (G8) with what that was charged. */
static void gx_tex_freed(const TexCacheEntry *e);
static void entry_pixels_free(TexCacheEntry *e) {
    plat_free((void *) e->tex.pixels);
    e->tex.pixels = NULL;
    if (e->tex.hdPixels != NULL) {
        gx_tex_freed(e);
        plat_free((void *) e->tex.hdPixels);
        e->tex.hdPixels = NULL;
        texpack_release(e->hdBytes);
        e->hdBytes = 0;
    }
}

/* A dying entry whose free the backend has done: its pixels go and it can be used again. */
static s32 dying_try(TexCacheEntry *e) {
    if (e->dying != 0 && gfx_split_free_done(e->dying)) {
        entry_pixels_free(e);
        e->dying = 0;
    }
    return e->dying == 0;
}

/* Frame start, and when the list is full (wait=TRUE: the backend catches up first, as the old free did). */
static void dying_reclaim(s32 wait) {
    s32 i, n = 0;
    if (sTexDyingCount == 0) {
        return;
    }
    if (wait) {
        gfx_split_drain();
    }
    for (i = 0; i < sTexDyingCount; i++) {
        TexCacheEntry *e = &sTexCache[sTexDying[i]];
        if (!dying_try(e)) {
            sTexDying[n++] = sTexDying[i];
        }
    }
    sTexDyingCount = n;
}

/* Frees a cache entry's textures. */
static void free_entry(TexCacheEntry *e) {
    if (e->hasOtherFilter) {
        OPAQUE_FLUSH();
        gfx_split_texture_free(&e->otherFilter);
        e->hasOtherFilter = FALSE;
    }
    OPAQUE_FLUSH();
    gfx_split_texture_free(&e->tex);
    entry_pixels_free(e);
    e->atlasState[0] = e->atlasState[1] = 0; // Its place in a page is not given out again (see atlas_place)
    sLaneEpoch++;
    e->used = FALSE;
    e->gen++;
    sTexFreeEpoch++; // P61 W2
    if (e->gen == 0) {
        tex_memo_forget(); // The 8-bit generation wrapped: a memo entry from 256 frees ago must not match it again
    }
    sTexCacheAddr[e - sTexCache] = NULL;
    sTexFull[e - sTexCache] = 0;
}

/* free_entry through the backend's queue: the walk doesn't wait for the backend to catch up. */
static void free_entry_later(TexCacheEntry *e) {
    u32 ticket = 0;
    if (!gfx_split_active()) {
        free_entry(e);
        return;
    }
    if (sTexDyingCount >= sTexDyingMax) {
        dying_reclaim(TRUE); // A level's worth of frees: one wait for all of them
        if (sTexDyingCount >= sTexDyingMax) {
            free_entry(e);
            return;
        }
    }
    if (e->hasOtherFilter) {
        OPAQUE_FLUSH();
        gfx_split_texture_free_later(&e->otherFilter);
        e->hasOtherFilter = FALSE;
    }
    OPAQUE_FLUSH();
    ticket = gfx_split_texture_free_later(&e->tex);
    if (ticket != 0) {
        e->dying = ticket;
        sTexDying[sTexDyingCount++] = (u16) (e - sTexCache);
    } else {
        entry_pixels_free(e);
    }
    e->atlasState[0] = e->atlasState[1] = 0;
    sLaneEpoch++;
    e->used = FALSE;
    e->gen++;
    sTexFreeEpoch++; // P61 W2
    if (e->gen == 0) {
        tex_memo_forget();
    }
    sTexCacheAddr[e - sTexCache] = NULL;
    sTexFull[e - sTexCache] = 0;
}

/*
 * The entry's texture for drawing with the given filter. Mostly DKR draws a texture with one filter, but HUD and
 * menu textures are drawn both ways, and a texture decoded at load time doesn't know yet which it will be. The other
 * filter is a second texture object sharing the decoded pixels and GPU copy, so it costs no decode or upload; it
 * can't be the same object, since changing the filter in place would also change it for triangles already batched.
 */
__attribute__((noinline)) static GfxTexture *share_other_filter(TexCacheEntry *e, u8 filter) {
    e->otherFilter = e->tex;
    e->otherFilter.filter = filter;
    e->otherFilter.backendData = NULL;
    gfx_split_texture_share(&e->otherFilter, &e->tex);
    e->hasOtherFilter = TRUE;
    return &e->otherFilter;
}

static inline GfxTexture *texture_with_filter(TexCacheEntry *e, u8 filter) {
    if (e->tex.filter == filter) {
        return &e->tex;
    }
    if (!e->hasOtherFilter) {
        return share_other_filter(e, filter); // Once a texture: kept out of the lookups' code
    }
    return &e->otherFilter;
}

/*
 * sample_hash() for this frame. The same texture is often loaded many times in a frame, and RDRAM doesn't change
 * while a display list runs, so its hash is only worked out the first time. With DKR_TEX_REHASH=n (Old 3DS work,
 * roadmap O8) a texture's hash is kept for n frames: its samples are cache misses all over memory, which an Old 3DS,
 * without a second level cache, pays dearly for. Textures the game
 * frees are dropped from the cache anyway (prewarm_textures); a texture rewritten in place would show up to n - 1
 * frames late. Palettes are always hashed every frame.
 */
typedef struct HashCacheEntry {
    const u8 *data;
    u32 size, frame, hash;
} HashCacheEntry;

#define HASH_CACHE_SIZE 256

static HashCacheEntry sHashCache[HASH_CACHE_SIZE];

static s32 sTexRehash = 1; // DKR_TEX_REHASH: frames a texture's hash is kept

/* Out of line: one copy, not one for the texture and one for the palette in each caller. */
static NOINLINE HOT u32 frame_hash(const u8 *data, u32 size, u32 keepFrames) {
    HashCacheEntry *h = &sHashCache[(((uintptr_t) data >> 3) ^ size) % HASH_CACHE_SIZE];
    if ((u32) sFrameCount - h->frame >= keepFrames || h->data != data || h->size != size) {
        h->data = data;
        h->size = size;
        h->frame = (u32) sFrameCount;
        h->hash = sample_hash(data, size);
    }
    return h->hash;
}

static inline u32 cycle_type(void) {
    return g.omH & (3 << G_MDSFT_CYCLETYPE);
}

/* The filter the other mode draws textures with. Copy mode never filters. */
static inline u8 tex_filter(void) {
    return ((g.omH & (3 << G_MDSFT_TEXTFILT)) == G_TF_POINT || cycle_type() == G_CYC_COPY) ? GFX_FILTER_POINT
                                                                                            : GFX_FILTER_BILINEAR;
}

/*
 * The palette a tile's texture is decoded with: NULL unless it is colour indexed, and its bytes that can change the
 * texture (for the hash). Returns FALSE when a colour indexed tile has no palette loaded.
 */
static inline s32 tile_palette(const Tile *tile, const u8 **tlut, u32 *hashBytes) {
    *tlut = NULL;
    *hashBytes = 0;
    if (tile->fmt == G_IM_FMT_CI) {
        // The palette's first entry: CI4 tiles pick one of 16 palettes of 16, CI8 uses all 256 entries. The TLUT
        // load put entries from g.tlutFirst on, g.tlutCount of them.
        s32 first = (tile->siz == G_IM_SIZ_4b ? tile->palette * 16 : 0) - g.tlutFirst;
        s32 entries = tile->siz == G_IM_SIZ_4b ? 16 : 256;
        if (g.tlutAddr == NULL || first < 0 || first >= (s32) g.tlutCount) {
            return FALSE;
        }
        if (entries > (s32) g.tlutCount - first) {
            // CI8 with a short palette (DKR loads 64 entries): only those can change the texture.
            entries = (s32) g.tlutCount - first;
        }
        *tlut = g.tlutAddr + first * 2;
        *hashBytes = entries * 2;
    }
    return TRUE;
}

/*
 * A memo of texture lookups (DKR_TEX_MEMO, Old 3DS work, roadmap O8): a draw's texture is nearly always the one the
 * same tile and TMEM state resolved to a moment ago, so the answer is remembered under everything find_texture goes
 * by apart from the texture bytes and the cache itself. An answer confirmed earlier in this frame is returned as it
 * is (a texture's hash doesn't change within a frame, and a freed entry shows in its generation); one from an earlier
 * frame is confirmed the way find_texture would, by the entry's hash against frame_hash (cheap: the hash cache mostly
 * still holds it). Anything else goes through find_texture, which refreshes the memo. The lookups were milliseconds of
 * an Old 3DS frame, mostly find_texture's 7 KB of code and the cache entries it probes missing the caches; a memo hit
 * runs a few dozen instructions over a set of two 32 byte memo entries and the cache entry's first line. Two way:
 * a direct mapped memo lost too many lookups to collisions in a Jungle Falls frame.
 */
#define TEX_MEMO_SETS 256
#define TEX_MEMO_WAYS 2

typedef struct TexMemoEntry {
    // The key: the TMEM load, the palette as tile_palette derives it, the tile (of its coordinates only the size
    // matters to the lookup, so a texture that scrolls keeps its key) and the other mode's texture bits.
    const u8 *addr;
    const u8 *tlut;
    u32 load;  // size | rowStride << 16 (tex_memo_key skips loads that don't fit)
    u32 dims;  // lrs - uls | (lrt - ult) << 16
    u32 tileA; // line | tmem << 9 | the palette bytes hashed << 18
    u32 tileB; // fmt, siz, palette, cms, cmt, masks, maskt, lineSwapped and the other mode's bits (tex_memo_key)
    // The answer.
    u32 frame; // The frame it was last confirmed in
    u32 entry; // The cache entry's index | its gen << 11 | the texture's height as bounded by the load << 19
} __attribute__((aligned(32))) TexMemoEntry;

static TexMemoEntry sTexMemo[TEX_MEMO_SETS * TEX_MEMO_WAYS];
static s32 sTexMemoOn; // DKR_TEX_MEMO

/* Empties the memo (a zeroed entry has no load address, which no key has). */
static COLD void tex_memo_forget(void) {
    u32 *w = (u32 *) sTexMemo, n = sizeof(sTexMemo) / (sizeof(u32));
    while (n--) {
        *w++ = 0;
    }
}

/* The other mode bits the lookup goes by, as tex_memo_key packs them: filter, TLUT type and cycle type (copy mode). */
static inline u32 tex_memo_mode_bits(void) {
    return ((g.omH >> G_MDSFT_TEXTFILT) & 0xF) | ((g.omH >> (G_MDSFT_CYCLETYPE - 4)) & 0x30);
}

/* Builds the key for a tile, or returns FALSE when it isn't memoed: the tile's TMEM slot isn't a load's own (then
 * find_texture searches the others), the load is too big for the key, or it is colour indexed without a palette. */
static inline s32 tex_memo_key(TexMemoEntry *k, const Tile *tile) {
    const TmemLoad *load = &g.tmem[(tile->tmem / 8) & 63];
    u32 tlutHashBytes;
    if (!load->valid || (tile->tmem & 7) || (load->size | load->rowStride) > 0xFFFF ||
        !tile_palette(tile, &k->tlut, &tlutHashBytes)) {
        return FALSE;
    }
    k->addr = load->addr;
    k->load = load->size | (load->rowStride << 16);
    k->dims = ((tile->lrs - tile->uls) & 0xFFFF) | ((u32) (tile->lrt - tile->ult) << 16);
    k->tileA = tile->line | (tile->tmem << 9) | (tlutHashBytes << 18);
    k->tileB = tile->fmt | (tile->siz << 3) | (tile->palette << 5) | (tile->cms << 9) | (tile->cmt << 11) |
               (tile->masks << 13) | (tile->maskt << 17) | ((u32) load->lineSwapped << 21) |
               (tex_memo_mode_bits() << 22);
    return TRUE;
}

/* The set a key lives in: TEX_MEMO_WAYS entries. */
static inline TexMemoEntry *tex_memo_set(const TexMemoEntry *k) {
    u32 h = (u32) (uintptr_t) k->addr ^ (u32) (uintptr_t) k->tlut ^ k->load ^ k->dims ^ k->tileA ^ k->tileB;
    return &sTexMemo[((h * 2654435761u) >> 24) * TEX_MEMO_WAYS];
}

static inline s32 tex_memo_same_key(const TexMemoEntry *m, const TexMemoEntry *k) {
    return m->addr == k->addr && m->tlut == k->tlut && m->load == k->load && m->dims == k->dims &&
           m->tileA == k->tileA && m->tileB == k->tileB;
}

/* Confirms a memo entry from an earlier frame: the cache entry still holds the texture, with the hash the bytes have
 * now. The frame_hash calls keep this out of the hit path's code. */
static NOINLINE HOT GfxTexture *tex_memo_confirm(TexMemoEntry *m, const TexMemoEntry *k, TexCacheEntry *e) {
    u32 rowStride = k->load >> 16, height = m->entry >> 19;
    u32 size = rowStride ? rowStride * height : (k->load & 0xFFFF);
    u32 hash = frame_hash(k->addr, size, (u32) sTexRehash);
    if (k->tlut != NULL) {
        hash ^= frame_hash(k->tlut, k->tileA >> 18, 1) * 31;
    }
    if (!e->used || e->addr != k->addr || e->hash != hash) {
        return NULL;
    }
    e->lastFrame = sFrameCount;
    m->frame = (u32) sFrameCount;
    return texture_with_filter(e, tex_filter());
}

/* The texture a memo entry (whose key matched) remembers, or NULL when it needs the full lookup again. */
static inline GfxTexture *tex_memo_check(TexMemoEntry *m, const TexMemoEntry *k) {
    TexCacheEntry *e = &sTexCache[m->entry & (TEX_CACHE_SIZE - 1)];
    if (e->gen != ((m->entry >> 11) & 0xFF) || e->addr != k->addr) {
        return NULL; // Freed since (and perhaps reused)
    }
    if (m->frame != (u32) sFrameCount) {
        return tex_memo_confirm(m, k, e);
    }
    return texture_with_filter(e, tex_filter());
}

/* The entry of a set that holds the key, or else the one for find_texture's answer: the one confirmed longest ago. */
static inline TexMemoEntry *tex_memo_find(TexMemoEntry *set, const TexMemoEntry *k, s32 *found) {
    TexMemoEntry *m, *oldest = set;
    for (m = set; m < set + TEX_MEMO_WAYS; m++) {
        if (tex_memo_same_key(m, k)) {
            *found = TRUE;
            return m;
        }
        if (m->frame < oldest->frame) {
            oldest = m;
        }
    }
    *found = FALSE;
    return oldest;
}

/* find_texture's answer, for the memo (when the lookup is memoed). */
static inline void tex_memo_note(TexMemoEntry *k, const TexCacheEntry *e, u32 height) {
    if (k != NULL) {
        k->frame = (u32) sFrameCount;
        k->entry = (u32) (e - sTexCache) | ((u32) e->gen << 11) | (height << 19);
    }
}

#include "gx_tex.inc" // Graphics upgrades, round two: larger, smoother copies of textures

/*
 * G8 (texture packs from the SD card, plat/texpack.h; Settings > Picture > Texture pack, DKR_TEX_PACK): a texture just
 * decoded gets the pack's picture when the pack has a file under its Rice name, the name N64 emulators give it. The
 * checksum is taken over the rows and row stride GLideN64 derives for a block load (the draw tile's mask and clamp
 * sizes; the stride from the tile's line, or from dxt), so a pack made for the emulators names the same textures here.
 * With the dumper on (DKR_TEX_DUMP, Tools > Dump textures) the decoded texels are written under that name.
 */
static s32 sTexPackOn; // A pack is open or the dumper is on (read at a frame's and a load pass's start)

static u32 rice_reverse_dxt(u32 dxt, u32 width, u32 siz) {
    u32 low, high, words, i;
    if (dxt == 0x800) {
        return 1;
    }
    low = 2047 / dxt;
    if (((1u << 11) + low - 1) / (low ? low : 1) > dxt) {
        low++;
    }
    high = 2047 / (dxt - 1);
    if (low == high) {
        return low;
    }
    words = siz == G_IM_SIZ_4b ? width / 16 : (width << (siz - 1)) / 8;
    if (words == 0) {
        words = 1;
    }
    for (i = low; i <= high; i++) {
        if (words == i) {
            return i;
        }
    }
    return (low + high) / 2;
}

static NOINLINE COLD void texpack_replace(TexCacheEntry *e, const TmemLoad *load, const Tile *tile, u32 width,
                                          u32 height, const u8 *tlut) {
    TexPackKey key;
    u32 rw = width, rh = height, bpl, rowBytes;
    unsigned int *hd, hw = 0, hh = 0, bytes = 0;
    int binary = 0;
    if (load->rowStride != 0) {
        bpl = load->rowStride; // A tile load: the image's own rows
    } else {
        u32 tw = ((tile->lrs >> 2) - (tile->uls >> 2) + 1) & 0x3FF, th = ((tile->lrt >> 2) - (tile->ult >> 2) + 1) & 0x3FF;
        u32 mw = tile->masks ? 1u << tile->masks : tw, mh = tile->maskt ? 1u << tile->maskt : th;
        rw = ((tile->cms & G_TX_CLAMP) && tw <= 256) ? (mw < tw ? mw : tw) : mw;
        rh = (((tile->cmt & G_TX_CLAMP) && th <= 256) || mh > 256) ? (mh < th ? mh : th) : mh;
        if (tile->siz == G_IM_SIZ_32b) {
            bpl = (u32) tile->line << 4;
        } else if (load->dxt == 0) {
            bpl = (u32) tile->line << 3;
        } else {
            bpl = (load->dxt > 1 ? rice_reverse_dxt(load->dxt, rw, tile->siz) : load->dxt) << 3;
        }
    }
    rowBytes = ((rw << tile->siz) + 1) >> 1;
    if (rw == 0 || rh == 0 || bpl == 0 || (rh - 1) * bpl + rowBytes > load->size) {
        return; // The emulators would read past what was loaded: no dependable name
    }
    key.crc = texpack_rice_crc(load->addr, (int) rw, (int) rh, tile->siz, (int) bpl);
    key.fmt = tile->fmt;
    key.siz = tile->siz;
    key.hasPal = 0;
    key.palCrc = 0;
    if (tile->fmt == G_IM_FMT_CI) {
        const u8 *palette;
        u32 paletteBytes;
        s32 ciMax;
        if (tlut == NULL || tile->siz > G_IM_SIZ_8b || !tile_palette(tile, &palette, &paletteBytes)) {
            return;
        }
        ciMax = texpack_ci_max(load->addr, (int) rw, (int) rh, tile->siz, (int) bpl);
        if ((u32) (ciMax + 1) * 2 > paletteBytes) {
            return;
        }
        key.palCrc = texpack_rice_crc(palette, ciMax + 1, 1, 2, tile->siz == G_IM_SIZ_4b ? 32 : 512);
        key.hasPal = 1;
    }
    if (texpack_dumping() && rw == width && rh == height) {
        texpack_dump(&key, e->tex.pixels, width, height);
    }
    if (!texpack_active()) {
        return;
    }
    hd = texpack_load(&key, width, height, &hw, &hh, &binary, &bytes);
    if (hd == NULL) {
        return;
    }
    e->tex.hdPixels = hd;
    e->tex.packed = 1;
    e->tex.hdWidth = (u16) hw;
    e->tex.hdHeight = (u16) hh;
    e->tex.format = binary ? GFX_TEXFMT_RGBA5551 : GFX_TEXFMT_RGBA8;
    e->hdBytes = bytes;
}

#if PLAT_DEBUG_TOOLS
static void decode_late_note(const TexCacheEntry *e, const TmemLoad *load, const Tile *tile, const u8 *tlut);
static void decode_late_frame(void); // DKR_TEX_LATE_CHECK, the walk's half (below find_texture)
#else
#define decode_late_note(e, load, tile, tlut) ((void) 0)
#define decode_late_frame() ((void) 0)
#endif

/*
 * 0.4 loading (DKR_TEX_REUSE, default 0; 2026-12-18, lean run 10 #745: a race's load decodes ~430 textures in ~405 ms
 * on an Old 3DS, frees the old level's in ~83 ms, and copies the new ones to VRAM one GPU job each): a level load
 * frees the old level's textures and loads the new level's, and many are the same pictures (the karts, characters,
 * HUD, common objects) at other addresses. During a load the old level's entries are still alive (DKR_LOAD_FREES keeps
 * the frees to the load's end), so a texture the load is about to decode whose texels and palette hash the same (64
 * bits over every byte, with the same size, format, wraps and palette type) as an entry whose memory the game freed
 * is not decoded: that entry moves into the slot the lookup chose, with its pixels and its GPU copy (often in VRAM
 * already), and takes the new address. No decode, no upload, no VRAM copy, no free. Only between frames (the load's
 * texture passes), never for a texture pack's or the graphics upgrades' pictures or an atlas page's. The load's line
 * "textures reused at the load" counts them. DKR_TEX_REUSE_CHECK=1 decodes each reused texture anyway and compares
 * it with the pixels the entry holds (the next race's chk cells, gfx_tex_reuse_check_take); =2 (K6) changes a texel
 * of each load's first compare, which the check must report.
 */
static s32 sTexReuse;                         // DKR_TEX_REUSE, read at each load's first pass
static s32 sTexReuseCheck;                    // DKR_TEX_REUSE_CHECK
static s32 sTexReuseDrained;                  // The backend caught up in this pass (its uploads have their handles)
static u32 sTexReuseDrainSeq;                 // The texture queue's place then
static u32 sTexReused, sTexReusedKb;          // This load's
static u32 sTexReuseChecked, sTexReuseWrong;  // Since the last race took them
static s32 sTexReuseCheckRan, sTexReuseBroke;
// This load's hashing and searching (not its drain or check), and the hashing in frames since the last load
static unsigned long long sTexReuseNs, sTexReuseFrameNs;
static s32 tex_pending_free(s32 index);       // Below sTexFreeLater

typedef u32 __attribute__((may_alias, aligned(1))) TexWord;

/* The full hash of n bytes at p, into (*a, *b). */
static NOINLINE void tex_full_hash(const u8 *p, u32 n, u32 *a, u32 *b) {
    u32 h1 = *a, h2 = *b;
    const TexWord *w = (const TexWord *) p;
    u32 k;
    for (k = n >> 2; k > 0; k--) {
        u32 x = *w++;
        h1 = (h1 ^ x) * 0x01000193u;
        h2 = (h2 + x) * 0x9E3779B1u;
        h2 ^= h2 >> 15;
    }
    p = (const u8 *) w;
    for (k = n & 3; k > 0; k--) {
        u32 x = *p++;
        h1 = (h1 ^ x) * 0x01000193u;
        h2 = (h2 + x) * 0x9E3779B1u;
        h2 ^= h2 >> 15;
    }
    *a = h1;
    *b = h2;
}

static void tex_full_key(const TmemLoad *load, const Tile *tile, u32 width, u32 height, u32 size, const u8 *tlut,
                         u32 tlutBytes, u32 *a, u32 *b) {
    *a = 2166136261u ^ size;
    *b = width | height << 16 | (u32) tile->fmt << 12 | (u32) tile->siz << 28 | (u32) load->lineSwapped << 31;
    tex_full_hash(load->addr, size, a, b);
    if (tlut != NULL) {
        tex_full_hash(tlut, tlutBytes, a, b);
    }
    *a |= 1; // (0 marks an entry with none)
}

/* DKR_TEX_REUSE_CHECK: the reused entry against a decode of the new texels. */
static COLD NOINLINE void tex_reuse_check(const TexCacheEntry *e, const TmemLoad *load, const Tile *tile,
                                          const u8 *tlut) {
    u32 bytes = (u32) e->width * e->height * 4;
    u32 *pixels = plat_malloc(bytes);
    s32 differ;
    if (pixels == NULL || e->tex.pixels == NULL) {
        plat_free(pixels);
        return;
    }
    decode_texture(pixels, load, tile, e->width, e->height, tlut);
    if (sTexReuseCheck == 2 && !sTexReuseBroke) {
        pixels[0] ^= 0x00FF00FFu; // K6
        sTexReuseBroke = 1;
    }
    differ = __builtin_memcmp(pixels, e->tex.pixels, bytes) != 0;
    plat_free(pixels);
    sTexReuseChecked++;
    sTexReuseCheckRan = 1;
    if (differ) {
        sTexReuseWrong++;
        if (sTexReuseWrong <= 8) {
            plat_log("texture reuse check: a %ux%u texture at %p reused at the load differs from its decode",
                     (unsigned) e->width, (unsigned) e->height, (const void *) load->addr);
        }
    }
}

/* A texture about to be decoded during a load: an entry the game freed with the same texels taken over instead, into
 * the lookup's chosen slot v. NULL: none (decode it). */
static NOINLINE TexCacheEntry *tex_reuse_take(TexCacheEntry *v, const TmemLoad *load, const Tile *tile, u32 width,
                                              u32 height, const u8 *tlut, u32 tlutBytes, u32 size, u32 hash,
                                              u8 wrapS, u8 wrapT, u8 tlutType, u32 *fullA, u32 *fullB) {
    s32 i, vi = (s32) (v - sTexCache);
    TexCacheEntry *c = NULL;
    u8 gen;
    unsigned long long start = plat_time_ns();
    tex_full_key(load, tile, width, height, size, tlut, tlutBytes, fullA, fullB);
    for (i = 0; i < TEX_CACHE_SIZE; i++) {
        TexCacheEntry *t;
        if (sTexFull[i] != *fullA) {
            continue;
        }
        t = &sTexCache[i];
        if (t->used && t->fullB == *fullB && t->width == width && t->height == height && t->fmt == tile->fmt &&
            t->siz == tile->siz && t->lineSwapped == load->lineSwapped && t->wrapS == wrapS && t->wrapT == wrapT &&
            t->tlutType == tlutType && t->dying == 0 && t->atlasState[0] == 0 && t->atlasState[1] == 0 &&
            t->tex.hdPixels == NULL && !t->tex.packed && t->gxClass == 0 && t->tex.pixels != NULL &&
#ifdef __arm__
            t->tex.backendData != NULL && // (one that found no memory: the backend may try it again where it is)
#endif
            tex_pending_free(i) && !texture_in_use(t, NULL)) {
            c = t;
            break;
        }
    }
    sTexReuseNs += plat_time_ns() - start;
    if (c == NULL) {
        return NULL;
    }
    if (!sTexReuseDrained) {
        gfx_split_drain(); // The backend has run every upload queued, so each entry has its GPU copy's handle
        sTexReuseDrained = 1;
        sTexReuseDrainSeq = sTexSeqNow;
    }
    if ((s32) (c->seq - sTexReuseDrainSeq) >= 0) {
        return NULL; // (loaded since the drain: its upload may still be queued)
    }
    if (c != v) {
        if (v->used) {
            if (sFrameCount - (s32) v->lastFrame < 60) {
                sRecentEvictions++;
            }
            free_entry(v);
        }
        gen = (u8) (v->gen + 1);
        *v = *c; // Its pixels and GPU copy, now this slot's
        v->gen = gen;
        // The old slot: empty, nothing freed (its pixels and GPU copy are v's now)
        c->tex.backendData = NULL;
        c->otherFilter.backendData = NULL;
        c->hasOtherFilter = FALSE;
        c->tex.pixels = NULL;
        c->tex.hdPixels = NULL;
        c->used = FALSE;
        c->dying = 0;
        c->gen++;
        if (c->gen == 0) {
            tex_memo_forget();
        }
        sTexCacheAddr[c - sTexCache] = NULL;
        sTexFull[c - sTexCache] = 0;
    } else {
        v->gen++; // Its lookups by the old address (memo, handles) end
    }
    if (v->gen == 0) {
        tex_memo_forget();
    }
    v->addr = load->addr;
    sTexCacheAddr[vi] = load->addr;
    sTexFull[vi] = *fullA;
    v->fullB = *fullB;
    v->tlut = tlut;
    v->hash = hash;
    v->hashSize = size;
    v->tlutBytes = (u16) tlutBytes;
    v->lastFrame = sFrameCount;
    v->seq = sTexSeqNow; // Loaded now: the old memory's free, before this, spares it
    sTexFreeEpoch++;
    sTexReused++;
    sTexReusedKb += (u32) width * height * 4 / 1024;
    if (UNLIKELY(sTexReuseCheck)) {
        tex_reuse_check(v, load, tile, tlut);
    }
    return v;
}

static u32 sDecodesFailed; // Decodes that found no memory, on the walk's thread (DKR_NMAT_RETRY reads it: nmat_capture)
static s32 sDecodeFailFrom; // DKR_NMAT_RETRY_CHECK (debug): every decode fails for DECODE_FAIL_FRAMES from this frame
#define DECODE_FAIL_FRAMES 30

/*
 * Decodes a tile's texture into a cache entry (freeing what it held) and uploads it, or returns NULL when there is no
 * memory for it. Out of line, and with the backend's upload inlined into it rather than into find_texture: a lookup
 * that misses the memo but hits the cache then only fetches find_texture's own code (roadmap O8).
 */
__attribute__((noinline)) static TexCacheEntry *decode_into_cache(TexCacheEntry *e, const TmemLoad *load,
                                                                  const Tile *tile, u32 width, u32 height,
                                                                  const u8 *tlut, u32 hash) {
    u8 tlutType = (tlut != NULL) ? (g.omH >> G_MDSFT_TEXTLUT) & 3 : 0;
    u8 wrapS = wrap_mode(tile->cms, tile->masks);
    u8 wrapT = wrap_mode(tile->cmt, tile->maskt);
    u32 *pixels;
    unsigned long long texStart;

    walk_switch(WALK_DECODE); // Timed as PROF_TEXTURE instead
    texStart = plat_time_ns();
    if (e->used) {
        if (sFrameCount - (s32) e->lastFrame < 60) {
            sRecentEvictions++;
        }
        free_entry(e);
    }
    if (PLAT_DEBUG_TOOLS && UNLIKELY(sDecodeFailFrom > 0) && sFrameCount >= sDecodeFailFrom &&
        sFrameCount < sDecodeFailFrom + DECODE_FAIL_FRAMES) {
        pixels = NULL;
    } else {
        pixels = plat_malloc(width * height * 4);
    }
    if (pixels == NULL) {
        if ((gPlatCounters[PLAT_COUNTER_TEXTURE_NO_HEAP]++ % 50) == 0) {
            plat_log("texture %ux%u: no heap memory to decode it (%u failures so far)", (unsigned) width,
                     (unsigned) height, gPlatCounters[PLAT_COUNTER_TEXTURE_NO_HEAP]);
        }
        gPlatCounters[PLAT_COUNTER_TEXTURE_FAILED]++;
        sDecodesFailed++;
        e->used = FALSE;
        if (!sBetweenFrames) {
            prof_add(PROF_TEXTURE, plat_time_ns() - texStart);
        }
        walk_switch(WALK_TEXTURES);
        return NULL;
    }
    decode_texture(pixels, load, tile, width, height, tlut);
    e->used = TRUE;
    e->addr = load->addr;
    sTexCacheAddr[e - sTexCache] = load->addr;
    e->tlut = tlut;
    e->hash = hash;
    e->hashSize = load->rowStride ? load->rowStride * height : load->size;
    {
        const u8 *paletteAddr;
        u32 paletteBytes;
        e->tlutBytes = (tlut != NULL && tile_palette(tile, &paletteAddr, &paletteBytes)) ? (u16) paletteBytes : 0;
    }
    e->width = width;
    e->height = height;
    e->fmt = tile->fmt;
    e->siz = tile->siz;
    e->lineSwapped = load->lineSwapped;
    e->wrapS = wrapS;
    e->wrapT = wrapT;
    e->tlutType = tlutType;
    e->lastFrame = sFrameCount;
    e->seq = sTexSeqNow;
    e->tex.width = width;
    e->tex.height = height;
    e->tex.pixels = (const unsigned int *) pixels;
    e->tex.format = texture_format(tile, tlutType);
    e->tex.filter = tex_filter();
    e->tex.wrapS = wrapS;
    e->tex.wrapT = wrapT;
    e->tex.backendData = NULL;
    e->tex.atlas = 0;
    e->tex.hdPixels = NULL;
    e->tex.hdFailed = 0;
    e->tex.packed = 0;
    e->hdBytes = 0;
    e->atlasState[0] = e->atlasState[1] = 0;
    sLaneEpoch++;
    if (UNLIKELY(sTexPackOn)) {
        texpack_replace(e, load, tile, width, height, tlut);
    }
    if (UNLIKELY(sGxTexOn)) {
        gx_tex_make(e); // (After a texture pack's picture, which wins: tex.packed)
    } else {
        e->gxClass = e->gxWanted = 0;
    }
    OPAQUE_FLUSH();
    gfx_split_texture_upload(&e->tex);
    if (!sBetweenFrames) {
        prof_add(PROF_TEXTURE, plat_time_ns() - texStart);
    }
    walk_switch(WALK_TEXTURES);
    if (!sPrewarming) {
        // Only the decodes that interrupt a frame: these are the hitches.
        prof_count(PROF_TEXTURE_UPLOADS, 1);
    }
    decode_late_note(e, load, tile, tlut);
    return e;
}

#if PLAT_DEBUG_TOOLS
/*
 * DKR_TEX_LATE_CHECK, the walk's half (the backend's is 3ds/gpu_late_check.inc; 2026-12-17, the FINAL LAP and "1st"
 * text): a cache entry decoded is decoded again from the game's texels 2 and 30 frames later, after the frame's frees
 * (prewarm_textures), and compared with the pixels the entry holds. A difference read twice in a row while the entry is
 * still the same texture (used, its generation and hash unchanged: a free the game made would have retired it) is
 * stale; it is "texture late decode" wrong only if the entry is then drawn (within 60 frames) and still differs: the
 * cache draws pixels the game's memory no longer holds. On the PC the only stale entries were textures drawn for a
 * frame or two (one at the race start, one in a menu) whose memory then went back to the game while the walk was a
 * frame behind: the entry was never drawn again, so nothing on the screen was wrong ("stale, not drawn" in the log
 * line). DKR_TEX_LATE_CHECK=2 (K6) changes a texel of the first entry noted, which the check must report. One decode in
 * DKR_TEX_LATE_EVERY is noted.
 */
#define DLATE_MAX 32
typedef struct DecodeLate {
    TmemLoad load;
    Tile tile;
    const u8 *tlut;
    u32 hash;
    int due, upFrame;
    int staleAt; // The frame a difference was confirmed (0: none): wrong only if the entry is drawn after it
    u16 entry, width, height;
    u8 gen, reads, suspect, broken;
} DecodeLate;
static DecodeLate sDLate[DLATE_MAX];
static s32 sDLateCount, sDLateMode, sDLateBroke;
static u32 sDLateNoted, sDLateChecked, sDLateWrong, sDLateLogged, sDLateLogFrame, sDLateUndrawn;
extern volatile int gPortTexLateRun;

static void decode_late_note(const TexCacheEntry *e, const TmemLoad *load, const Tile *tile, const u8 *tlut) {
    DecodeLate *d;
    s32 every;
    if (sDLateMode == 0 || sDLateCount == DLATE_MAX || sTexPackOn || sGxTexOn) {
        return;
    }
    every = plat_switch("DKR_TEX_LATE_EVERY", gPortTexLateRun ? 8 : 1);
    if (every > 1 && (sDLateNoted++ % (u32) every) != 0) {
        return;
    }
    d = &sDLate[sDLateCount++];
    d->load = *load;
    d->tile = *tile;
    d->tlut = tlut;
    d->hash = e->hash;
    d->entry = (u16) (e - sTexCache);
    d->gen = e->gen;
    d->width = e->width;
    d->height = e->height;
    d->upFrame = sFrameCount;
    d->due = sFrameCount + 2;
    d->reads = d->suspect = 0;
    d->staleAt = 0;
    d->broken = sDLateMode == 2 && !sDLateBroke;
    sDLateBroke |= d->broken;
}

/* Frame set-up, after the frees (prewarm_textures). */
static COLD NOINLINE void decode_late_frame(void) {
    s32 i, compared = 0, wrong = 0;
    sDLateMode = plat_switch("DKR_TEX_LATE_CHECK", gPortTexLateRun ? 1 : 0);
    if (sDLateMode == 0) {
        sDLateCount = 0;
        sDLateBroke = 0;
        return;
    }
    for (i = sDLateCount - 1; i >= 0; i--) {
        DecodeLate *d = &sDLate[i];
        const TexCacheEntry *e = &sTexCache[d->entry];
        u32 *pixels;
        s32 differ;
        if (sFrameCount < d->due) {
            continue;
        }
        if (!e->used || e->gen != d->gen || e->hash != d->hash || e->tex.pixels == NULL) {
            if (d->broken) {
                sDLateBroke = 0; // K6: the break was never compared: the next noted entry breaks
            }
            sDLate[i] = sDLate[--sDLateCount]; // Freed, retired or replaced: nothing to compare
            continue;
        }
        pixels = plat_malloc((u32) d->width * d->height * 4);
        if (pixels == NULL) {
            continue;
        }
        decode_texture(pixels, &d->load, &d->tile, d->width, d->height, d->tlut);
        if (d->broken) {
            pixels[0] ^= 0x00FF00FFu; // K6
        }
        differ = __builtin_memcmp(pixels, e->tex.pixels, (u32) d->width * d->height * 4) != 0;
        plat_free(pixels);
        if (differ && !d->suspect) {
            d->suspect = 1; // Read again next frame: a free on its way would retire the entry by then
            d->due = sFrameCount + 1;
            continue;
        }
        if (differ && d->staleAt == 0 && !d->broken) {
            d->staleAt = sFrameCount; // Stale: wrong only if it is drawn from now on
            d->due = sFrameCount + 1;
            continue;
        }
        if (d->staleAt != 0) {
            if (!differ) {
                d->staleAt = 0; // The game's texels came back to what the entry holds
            } else if ((s32) e->lastFrame < d->staleAt) {
                if (sFrameCount - d->staleAt < 60) {
                    d->due = sFrameCount + 1;
                    continue;
                }
                sDLateUndrawn++; // Never drawn again: nothing on the screen was wrong
                sDLate[i] = sDLate[--sDLateCount];
                continue;
            }
        }
        compared++;
        sDLateChecked++;
        if (differ) {
            wrong++;
            sDLateWrong++;
            if (sDLateLogged++ < 16) {
                plat_log("texture late decode%s: entry %d (%ux%u at %p) %d frames after its decode no longer matches "
                         "the game's texels",
                         d->broken ? " (broken on purpose)" : "", (int) d->entry, (unsigned) d->width,
                         (unsigned) d->height, (const void *) d->load.addr, (int) (sFrameCount - d->upFrame));
            }
        }
        d->suspect = 0;
        d->staleAt = 0;
        if (++d->reads >= 2 || differ) {
            sDLate[i] = sDLate[--sDLateCount];
        } else {
            d->due = d->upFrame + 30;
        }
    }
    if (compared > 0) {
        plat_check_report("texture late decode", wrong);
    }
    if (sDLateChecked != 0 && sFrameCount - (s32) sDLateLogFrame >= 600) {
        sDLateLogFrame = (u32) sFrameCount;
        plat_log("texture late decode check%s: %u entries compared, %u wrong (%u stale, not drawn)",
                 sDLateMode == 2 ? " (broken on purpose)" : "", (unsigned) sDLateChecked, (unsigned) sDLateWrong,
                 (unsigned) sDLateUndrawn);
    }
}
#endif

/* Returns the texture for the given tile, decoding it if it isn't in the cache. memo, when not NULL, takes what it
 * resolved to. Out of line, so that lookup_texture's memo path doesn't carry its code. */
__attribute__((noinline)) static GfxTexture *find_texture(s32 tileIndex, const GfxTexture *pinned, TexMemoEntry *memo) {
    Tile *tile = &g.tiles[tileIndex & 7];
    TmemLoad *load = &g.tmem[(tile->tmem / 8) & 63], shifted;
    u32 width, height, size, hash, i, slot, oldest;
    const u8 *tlut;
    u32 tlutHashBytes;
    u8 filter, wrapS, wrapT, tlutType;
    TexCacheEntry *e;

    if (!load->valid || (tile->tmem & 7)) {
        // Loaded at an unaligned TMEM address, or inside a bigger load. Search for the load covering it, and start
        // where the tile does. The nearest one before the tile is the newest: a later load over an earlier one's
        // start would have ended it (forget_covered_loads).
        load = &g.tmem[64]; // (Never valid: the extra slot.)
        for (i = (tile->tmem / 8) & 63; (s32) i >= 0; i--) {
            if (g.tmem[i].valid && tile->tmem < i * 8 + (g.tmem[i].size + 7) / 8) {
                u32 skip = (tile->tmem - i * 8) * 8, rows;
                shifted = g.tmem[i];
                if (shifted.rowStride == 0) {
                    shifted.addr += skip;
                    shifted.size -= skip;
                } else if (shifted.tmemLine != 0 && skip % shifted.tmemLine == 0) {
                    // TMEM rows are the load tile's line apart, RDRAM rows rowStride apart.
                    rows = skip / shifted.tmemLine;
                    if (rows * shifted.rowStride >= shifted.size) {
                        break;
                    }
                    shifted.addr += rows * shifted.rowStride;
                    shifted.size -= rows * shifted.rowStride;
                } else {
                    break;
                }
                load = &shifted;
                break;
            }
        }
        if (!load->valid) {
            return NULL;
        }
    }
    width = ((tile->lrs - tile->uls) >> 2) + 1;
    height = ((tile->lrt - tile->ult) >> 2) + 1;
    if (width > 1024 || height > 1024 || width == 0 || height == 0) {
        return NULL;
    }
    if (tile->line == 0 && load->rowStride == 0) {
        return NULL;
    }
    // Bound the texture by what was actually loaded.
    if (load->rowStride != 0 && height > load->size / load->rowStride) {
        height = load->size / load->rowStride;
        if (height == 0) {
            return NULL;
        }
    } else if (load->rowStride == 0 && tile->line != 0) {
        u32 rows = load->size / tile_row_bytes(tile);
        if (rows == 0) {
            rows = 1;
        }
        if (height > rows) {
            height = rows;
        }
    }
    if (!tile_palette(tile, &tlut, &tlutHashBytes)) {
        return NULL;
    }
    size = load->rowStride ? load->rowStride * height : load->size;
    hash = frame_hash(load->addr, size, (u32) sTexRehash);
    if (tlut != NULL) {
        hash ^= frame_hash(tlut, tlutHashBytes, 1) * 31;
    }
    filter = tex_filter();
    tlutType = (tlut != NULL) ? (g.omH >> G_MDSFT_TEXTLUT) & 3 : 0;
    wrapS = wrap_mode(tile->cms, tile->masks);
    wrapT = wrap_mode(tile->cmt, tile->maskt);

    slot = ((uintptr_t) load->addr >> 3) % TEX_CACHE_SIZE;
    oldest = TEX_CACHE_SIZE;
    for (i = 0; i < TEX_CACHE_PROBES; i++) {
        e = &sTexCache[(slot + i) % TEX_CACHE_SIZE];
        // The wrap modes are part of the key, since changing them in place would also change them for triangles
        // already batched with this texture. The filter isn't: see texture_with_filter.
        if (e->used && e->addr == load->addr && e->width == width && e->height == height && e->fmt == tile->fmt &&
            e->siz == tile->siz && e->tlut == tlut && e->hash == hash && e->lineSwapped == load->lineSwapped &&
            e->wrapS == wrapS && e->wrapT == wrapT && e->tlutType == tlutType) {
            s32 stale = UNLIKELY(sGxTexOn) ? gx_tex_stale(e, pinned) : 0;
            if (stale != 1) {
                e->lastFrame = sFrameCount;
                tex_memo_note(stale == 2 ? NULL : memo, e, height);
                return texture_with_filter(e, filter);
            }
            free_entry_later(e); // Graphics upgrades: decoded again below, as its class wants it now
        }
        if (!e->used) {
            if (e->dying != 0 && !dying_try(e)) {
                continue; // The backend may still draw with it
            }
            oldest = (slot + i) % TEX_CACHE_SIZE;
            break;
        }
        if (!texture_in_use(e, pinned) && (oldest == TEX_CACHE_SIZE || e->lastFrame < sTexCache[oldest].lastFrame)) {
            oldest = (slot + i) % TEX_CACHE_SIZE;
        }
    }
    if (oldest == TEX_CACHE_SIZE && sTexDyingCount > 0) {
        // Every free probe slot still dying: the backend catches up, then the first free slot is taken.
        dying_reclaim(TRUE);
        for (i = 0; i < TEX_CACHE_PROBES && oldest == TEX_CACHE_SIZE; i++) {
            if (!sTexCache[(slot + i) % TEX_CACHE_SIZE].used) {
                oldest = (slot + i) % TEX_CACHE_SIZE;
            }
        }
    }
    if (oldest == TEX_CACHE_SIZE) {
        return NULL; // Can't happen: at most three of the eight entries are in use.
    }

    if (UNLIKELY(sTexReuse) && !sTexPackOn && !sGxTexOn) {
        // DKR_TEX_REUSE: every texture decoded (during a frame too) gets its full hash, so a later load can take it
        // over; only a load's texture passes take one over
        u32 fullA, fullB, tlutBytes = 0;
        const u8 *paletteAddr;
        if (tlut != NULL && !tile_palette(tile, &paletteAddr, &tlutBytes)) {
            tlutBytes = 0;
        }
        if (sBetweenFrames) {
            e = tex_reuse_take(&sTexCache[oldest], load, tile, width, height, tlut, tlutBytes, size, hash, wrapS,
                               wrapT, tlutType, &fullA, &fullB);
            if (e != NULL) {
                tex_memo_note(memo, e, height);
                return texture_with_filter(e, filter);
            }
        } else {
            unsigned long long start = plat_time_ns();
            tex_full_key(load, tile, width, height, size, tlut, tlutBytes, &fullA, &fullB);
            sTexReuseFrameNs += plat_time_ns() - start;
        }
        e = decode_into_cache(&sTexCache[oldest], load, tile, width, height, tlut, hash);
        if (e == NULL) {
            return NULL;
        }
        sTexFull[e - sTexCache] = fullA; // Its texels' full hash: a later load can take it over
        e->fullB = fullB;
        tex_memo_note(memo, e, height);
        return &e->tex;
    }
    e = decode_into_cache(&sTexCache[oldest], load, tile, width, height, tlut, hash);
    if (e == NULL) {
        return NULL;
    }
    tex_memo_note(memo, e, height);
    return &e->tex;
}

#if PLAT_DEBUG_TOOLS
/*
 * P56 K4 (DKR_TEX_MEMO_CHECK=1, debug builds, default 0): every memo answer checked against the full lookup's. A
 * different answer is a memo bug. The memo's answer is still the one drawn, so the check doesn't change the picture,
 * except in the buggy case itself, when the full lookup may decode its answer over a cache entry (perhaps the memo's,
 * which is then drawn with the new contents). The full lookup also marks the entry it finds as used this frame, so
 * the cache's choice of entries to free can differ from a run without the check. Cold and out of line, so the memo's
 * hit path only gains one branch not taken.
 */
static s32 sTexMemoCheck;
static u32 sMemoChecked, sMemoDiffer, sMemoDuplicate, sMemoLoggedFrame;

static s32 tex_cache_index(const GfxTexture *t) {
    s32 i;
    for (i = 0; i < TEX_CACHE_SIZE; i++) {
        if (&sTexCache[i].tex == t || &sTexCache[i].otherFilter == t) {
            return i;
        }
    }
    return -1;
}

static COLD void tex_memo_check_answer(s32 tileIndex, const GfxTexture *pinned, const GfxTexture *memoTex) {
    const GfxTexture *full = find_texture(tileIndex, pinned, NULL);
    unsigned long differBefore = (unsigned long) sMemoDiffer;
    sMemoChecked++;
    if (full != memoTex) {
        const Tile *tile = &g.tiles[tileIndex & 7];
        const TmemLoad *load = &g.tmem[(tile->tmem / 8) & 63];
        s32 a = tex_cache_index(memoTex), b = tex_cache_index(full);
        const TexCacheEntry *ea = a >= 0 ? &sTexCache[a] : NULL, *eb = b >= 0 ? &sTexCache[b] : NULL;
        /* Two cache entries holding the same texture (the same bytes, hash, size, format, palette and wrap modes),
         * with the same filter: the picture is the same, only the entry is another (a duplicate in the cache, which
         * splits batches). Counted apart; anything else is a memo bug. */
        if (ea != NULL && eb != NULL && ea->used && eb->used && ea->addr == eb->addr && ea->tlut == eb->tlut &&
            ea->hash == eb->hash && ea->width == eb->width && ea->height == eb->height && ea->fmt == eb->fmt &&
            ea->siz == eb->siz && ea->lineSwapped == eb->lineSwapped && ea->wrapS == eb->wrapS &&
            ea->wrapT == eb->wrapT && ea->tlutType == eb->tlutType && memoTex->filter == full->filter) {
            if (sMemoDuplicate++ == 0) {
                plat_log("texture memo check: first duplicate (the same texture in two cache entries), frame %d: memo "
                         "entry %d, full lookup entry %d, load %p, dims %ux%u", (int) sFrameCount, (int) a, (int) b,
                         (const void *) load->addr, (unsigned) ea->width, (unsigned) ea->height);
            }
        } else if (sMemoDiffer++ == 0) {
            plat_log("texture memo check: first difference, frame %d tile %d: fmt %d siz %d tmem %d, load %p %lu bytes "
                     "(row stride %lu), dims %ux%u; memo: cache entry %d hash %08lx, full lookup: entry %d hash %08lx",
                     (int) sFrameCount, (int) (tileIndex & 7), tile->fmt, tile->siz, tile->tmem, (const void *) load->addr,
                     (unsigned long) load->size, (unsigned long) load->rowStride,
                     (unsigned) (((tile->lrs - tile->uls) >> 2) + 1), (unsigned) (((tile->lrt - tile->ult) >> 2) + 1),
                     (int) a, a >= 0 ? (unsigned long) sTexCache[a].hash : 0UL, (int) b,
                     b >= 0 ? (unsigned long) sTexCache[b].hash : 0UL);
        }
    }
    plat_check_report("texture memo", (unsigned long) sMemoDiffer != differBefore); /* P59 E: checks_run / _wrong */
    if ((u32) sFrameCount - sMemoLoggedFrame >= 600) {
        sMemoLoggedFrame = (u32) sFrameCount;
        plat_log("texture memo check: %lu hits checked, %lu differ, %lu the same texture in another cache entry",
                 (unsigned long) sMemoChecked, (unsigned long) sMemoDiffer, (unsigned long) sMemoDuplicate);
    }
}
#endif

/* The texture the tile shows: from the memo, the cache, or decoded into it. Out of line: one copy of the memo's code
 * instead of one per call in make_draw_state. The memo sits out prewarm_textures, whose lookups are one-offs against
 * a scratch tile and TMEM state. */
static NOINLINE HOT GfxTexture *lookup_texture(s32 tileIndex, const GfxTexture *pinned) {
    u32 part = walk_switch(WALK_TEXTURES);
    TexMemoEntry key, *m = NULL;
    GfxTexture *tex = NULL;
    if (sTexMemoOn && !sPrewarming && tex_memo_key(&key, &g.tiles[tileIndex & 7])) {
        s32 found;
        m = tex_memo_find(tex_memo_set(&key), &key, &found);
        if (found) {
            tex = tex_memo_check(m, &key);
        }
    }
    if (tex == NULL) {
        tex = find_texture(tileIndex, pinned, m != NULL ? &key : NULL);
        if (m != NULL && tex != NULL) {
            *m = key;
        }
    }
#if PLAT_DEBUG_TOOLS
    else if (__builtin_expect(sTexMemoCheck, 0)) {
        tex_memo_check_answer(tileIndex, pinned, tex); // (the memo answered: P56 K4)
    }
#endif
    walk_switch(part);
    return tex;
}

/*
 * Converts texture coordinates in 10.5 texels to normalised coordinates of the tile's texture. The per-draw part is
 * worked out once, so there are no divisions per vertex (slow on the 3DS's VFP), and the results are the same as
 * dividing each time: the shift and the 1/32 are powers of two, so one combined factor is exact, and so is the
 * reciprocal of a power of two texture size (other sizes still divide). For a power of two size the reciprocal is
 * folded into the factor and the offset too, so a coordinate costs one multiply and one subtract: both products are
 * exact (powers of two scale a float's bits without rounding, and no value gets near the subnormals), and the one
 * rounding, the subtraction's, lands on the same bits whether the operands were scaled before it or the result after.
 */
typedef struct TexAxis {
    float scale, offset, size;
    s32 divide;
} TexAxis;

/* The RDP's bilinear filter puts texel centres on whole texture coordinates, while GPUs (and the software renderer)
 * put them half a texel further on, so filtered textures are moved by that half texel to land where the N64 draws them.
 * Point sampled ones line up already. */
static inline float texel_centre_shift(const GfxTexture *tex) {
    return (tex->filter == GFX_FILTER_BILINEAR) ? 0.5f : 0.0f;
}

static NOINLINE HOT void tex_axis_init(TexAxis *a, u8 shift, u16 tileStart, u32 size, float centreShift) {
    float scale = 1.0f / 32.0f;
    float offset = tileStart * 0.25f - centreShift;
    if (shift > 10) {
        scale *= (float) (1 << (16 - shift));
    } else if (shift > 0) {
        scale /= (float) (1 << shift);
    }
    a->size = (float) size;
    a->divide = (size & (size - 1)) != 0;
    if (!a->divide) {
        float invSize = 1.0f / (float) size;
        scale *= invSize;
        offset *= invSize;
    }
    a->scale = scale;
    a->offset = offset;
}

static inline float tex_axis_coord(const TexAxis *a, s32 coord) {
    float c = coord * a->scale - a->offset;
    if (UNLIKELY(a->divide)) {
        c /= a->size;
    }
    return c;
}

/*
 * The texture atlas (Old 3DS work, DKR_TEX_ATLAS). A draw costs both renderer halves far more than its triangles, and
 * a third to a half of the walk's draws end only because the next command has another texture. Small textures (up to
 * ATLAS_MAX_TEX texels a side, a power of two, without mipmaps, so the picture is the same) are also copied into
 * pages of ATLAS_SIZE texels a side, one set for each texture format and filter, and a command whose texture
 * coordinates stay inside its texture is drawn from the page instead, with its coordinates moved there: commands with
 * different small textures then batch together. Each texture gets a border of one texel, filled the way its wrap
 * mode reads past the edge, so bilinear filtering at the edges reads what it would have from the texture itself.
 * Pages are packed in shelves and never reuse a place (draws still queued may read it), so when a set fills up it is
 * freed and started again (at most every ATLAS_RESET_FRAMES frames). A page is uploaded again before a draw from it
 * when textures were added to it since.
 * Most small textures drawn in a race have mipmaps, which pages can't keep (a level would mix neighbours): only 2-3
 * commands a frame qualify on a PC run of Jungle Falls and Whale Bay, against 19-40 with them. DKR_TEX_ATLAS=2 puts
 * them in too, losing their mipmaps, to measure what the atlas could gain before making pages that keep them.
 * Switching it between frames is safe once the batch is drawn: textures already placed stay placed.
 */
#define ATLAS_SIZE 256
#define ATLAS_MAX_TEX 64
#define ATLAS_PAGES_PER_KIND 2
#define ATLAS_KINDS 8 // Texture format (4) x filter (2)
// P80 H/E (DKR_HUD_BATCH, DKR_SPRITE_BATCH): a second set of pages for each kind, pinned: never reset in a race (a
// texture that doesn't fit is drawn the old way), emptied only when another level loads (atlas_pinned_frame).
#define ATLAS_SETS (ATLAS_KINDS * 2)
#define ATLAS_RESET_FRAMES 120
enum { ATLAS_UNKNOWN, ATLAS_NEVER, ATLAS_UNPLACED, ATLAS_PAGE0 };

typedef struct AtlasPage {
    GfxTexture tex;
    unsigned int *pixels;
    u16 shelfX, shelfY, shelfH; // The shelf being filled: its next free x, its top and its height
    u8 dirty, used;
} AtlasPage;

static AtlasPage sAtlas[ATLAS_SETS * ATLAS_PAGES_PER_KIND];
static s32 sAtlasLastReset[ATLAS_SETS];
static u32 sAtlasPinnedLoads = ~0u; // The gPortLevelLoads the pinned pages hold textures of
static s32 sAtlasOn;
static u32 sAtlasKinds = 0xFFFFFFFFu; // DKR_TEX_ATLAS_KINDS (read_switches): the kinds (port_drawtag.h, a bit each) the atlas takes
static unsigned long sAtlasStats[3]; // Commands drawn from a page, textures placed, sets reset (the profiler's log)
static unsigned long sAtlasPinnedStats[2]; // P80: draws from a pinned page, textures that found no room there
static s32 sHudBatch;       // P80 H: DKR_HUD_BATCH (draw_rect, hud_batch_rect)
static s32 sHudBatchCheck;  // DKR_HUD_BATCH_CHECK: 1 checks, 2 broken on purpose (rule K6)
static s32 sSpriteBatch;      // P80 E: DKR_SPRITE_BATCH (native_sprite_free, spr_batch_begin)
static s32 sSpriteBatchCheck; // DKR_SPRITE_BATCH_CHECK: 1 checks, 2 broken on purpose (rule K6)
static s32 sSpriteKit;         // P90: DKR_SPRITE_KIT (sprite_kit_tile)
static s32 sSpriteLane;        // P93: DKR_SPRITE_LANE (lane_tile)
static s32 sWheelKit;          // P93: DKR_KART_WHEELS (native_wheels)
static s32 sWheelKitCheck;     // DKR_KART_WHEELS_CHECK (test builds): 1 on, 2 broken on purpose (K6); 3: obj_asm.c's
static s32 sSpriteLaneCheck;   // DKR_SPRITE_LANE_CHECK: 1 checks, 2 broken on purpose (rule K6)
static s32 sPartDirect;        // P93: DKR_PART_DIRECT (native_particle_direct)
static s32 sLaneFlat;          // P93: DKR_LANE_FLAT (lane_tile draws the HUD's and menus' flat sprites too)
static s32 sPartDirectCheck;   // DKR_PART_DIRECT_CHECK: 1 checks, 2 broken on purpose (rule K6)
static u32 sPartChkArmed;      // The check is waiting for the usual way's tile to reach the lane (part_chk_note)
static s32 sTrackKeep;         // DKR_TRACK_KEEP (P93): a track batch goes straight to its material's bucket (track_keep)
static s32 sTrackKeepCheck;    // DKR_TRACK_KEEP_CHECK: 1 checks, 2 broken on purpose (rule K6)
static s32 sBoxQuick;          // DKR_BOX_QUICK (P93): a track batch's box test from its centre and extents (box_quick)
static s32 sBoxQuickCheck;     // DKR_BOX_QUICK_CHECK: 1 checks, 2 broken on purpose (rule K6)
static s32 sSpriteKitCheck;    // DKR_SPRITE_KIT_CHECK: 1 checks, 2 broken on purpose (rule K6)
static s32 sSpriteRunOn;       // P80 S: DKR_SPRITE_RUN (or its check): the walk draws a sprite's run as one
static s32 sSpriteRunCheck;    // DKR_SPRITE_RUN_CHECK: 1 checks, 2 broken on purpose (rule K6)

int gfx_atlas_take(unsigned long out[3]) {
    __builtin_memcpy(out, sAtlasStats, sizeof(sAtlasStats));
    __builtin_memset(sAtlasStats, 0, sizeof(sAtlasStats));
    return sAtlasOn;
}

static inline TexCacheEntry *atlas_entry_of(const GfxTexture *tex) {
    uintptr_t at = (uintptr_t) tex - (uintptr_t) sTexCache;
    if (at >= sizeof(sTexCache)) {
        return NULL;
    }
    return &sTexCache[at / sizeof(TexCacheEntry)];
}

/* Whether a texture can go in a page at all (worked out once for each texture and filter). */
static s32 atlas_eligible(const GfxTexture *tex) {
    // (G8: a texture with a pack picture keeps its own GPU texture; a page holds the game's texels.)
    return tex->hdPixels == NULL && tex->width <= ATLAS_MAX_TEX && tex->height <= ATLAS_MAX_TEX && (tex->width & (tex->width - 1)) == 0 &&
           (tex->height & (tex->height - 1)) == 0 && (sAtlasOn >= 2 || !gfx_wants_mipmaps(tex));
}

static inline u32 atlas_wrap(s32 i, u32 size, u8 wrap) {
    if (i >= 0 && i < (s32) size) {
        return (u32) i;
    }
    if (wrap == GFX_WRAP_REPEAT) {
        return (u32) (i + (s32) size) % size;
    }
    return i < 0 ? 0 : size - 1; // Clamp, and mirror (which repeats the edge texel)
}

static void flush_batch_for_atlas(void);

/* Frees a set of pages: every texture in them is placed afresh when next drawn. */
static void atlas_reset_kind(s32 kind) {
    s32 i, p;
    flush_batch_for_atlas(); // The batch may draw from them
    for (p = kind * ATLAS_PAGES_PER_KIND; p < (kind + 1) * ATLAS_PAGES_PER_KIND; p++) {
        AtlasPage *page = &sAtlas[p];
        if (page->used) {
            OPAQUE_FLUSH();
            gfx_split_texture_free(&page->tex);
            page->tex.backendData = NULL;
            __builtin_memset(page->pixels, 0, ATLAS_SIZE * ATLAS_SIZE * 4);
            page->used = FALSE;
        }
        page->shelfX = page->shelfY = page->shelfH = 0;
        page->dirty = FALSE;
    }
    for (i = 0; i < TEX_CACHE_SIZE; i++) {
        TexCacheEntry *e = &sTexCache[i];
        for (p = 0; p < 2; p++) {
            if (e->atlasState[p] >= ATLAS_PAGE0 && (e->atlasState[p] - ATLAS_PAGE0) / ATLAS_PAGES_PER_KIND == kind) {
                e->atlasState[p] = ATLAS_UNPLACED;
            }
        }
    }
    sAtlasLastReset[kind] = sFrameCount;
    sAtlasStats[2]++;
    sLaneEpoch++;
}

/* Starts every page set again and forgets which textures may go in (after DKR_TEX_ATLAS changes). */
static void atlas_forget_all(void) {
    s32 kind, i;
    for (kind = 0; kind < ATLAS_SETS; kind++) {
        atlas_reset_kind(kind);
        sAtlasLastReset[kind] = -ATLAS_RESET_FRAMES;
    }
    for (i = 0; i < TEX_CACHE_SIZE; i++) {
        sTexCache[i].atlasState[0] = sTexCache[i].atlasState[1] = ATLAS_UNKNOWN;
    }
}

/* Once a frame while pinned pages are in use: another level's textures start them again. */
static void atlas_pinned_frame(void) {
    if (sAtlasPinnedLoads != gPortLevelLoads) {
        s32 kind;
        sAtlasPinnedLoads = gPortLevelLoads;
        for (kind = ATLAS_KINDS; kind < ATLAS_SETS; kind++) {
            atlas_reset_kind(kind);
        }
    }
}

/* Copies the texture (with its border) into a page of its kind (pinned: of its kind's pinned set, which is never
 * reset to make room); FALSE if there's no room or memory. */
static NOINLINE s32 atlas_place(TexCacheEntry *e, const GfxTexture *tex, s32 f, s32 pinned) {
    s32 kind = tex->format * 2 + tex->filter + (pinned ? ATLAS_KINDS : 0), p, attempt;
    u32 w = tex->width + 2, h = tex->height + 2, x, y;
    for (attempt = 0; attempt < 2; attempt++) {
        for (p = kind * ATLAS_PAGES_PER_KIND; p < (kind + 1) * ATLAS_PAGES_PER_KIND; p++) {
            AtlasPage *page = &sAtlas[p];
            if (page->pixels == NULL) {
                page->pixels = plat_malloc(ATLAS_SIZE * ATLAS_SIZE * 4);
                if (page->pixels == NULL) {
                    return FALSE;
                }
                __builtin_memset(page->pixels, 0, ATLAS_SIZE * ATLAS_SIZE * 4);
            }
            if (page->shelfX + w > ATLAS_SIZE) {
                page->shelfY += page->shelfH; // A new shelf
                page->shelfX = page->shelfH = 0;
            }
            if (page->shelfY + h > ATLAS_SIZE) {
                continue;
            }
            for (y = 0; y < h; y++) {
                u32 sy = atlas_wrap((s32) y - 1, tex->height, tex->wrapT);
                unsigned int *out = &page->pixels[(page->shelfY + y) * ATLAS_SIZE + page->shelfX];
                for (x = 0; x < w; x++) {
                    out[x] = tex->pixels[sy * tex->width + atlas_wrap((s32) x - 1, tex->width, tex->wrapS)];
                }
            }
            e->atlasX[f] = (u8) (page->shelfX + 1);
            e->atlasY[f] = (u8) (page->shelfY + 1);
            e->atlasState[f] = (u8) (ATLAS_PAGE0 + p);
            page->shelfX += w;
            if (h > page->shelfH) {
                page->shelfH = h;
            }
            if (!page->used) {
                page->tex.width = ATLAS_SIZE;
                page->tex.height = ATLAS_SIZE;
                page->tex.pixels = page->pixels;
                page->tex.format = tex->format;
                page->tex.filter = tex->filter;
                page->tex.wrapS = page->tex.wrapT = GFX_WRAP_CLAMP;
                page->tex.atlas = 1;
                page->tex.backendData = NULL;
                page->used = TRUE;
            }
            page->dirty = TRUE;
            sAtlasStats[1]++;
            return TRUE;
        }
        if (attempt > 0 || pinned || sFrameCount - sAtlasLastReset[kind] < ATLAS_RESET_FRAMES) {
            return FALSE;
        }
        atlas_reset_kind(kind);
    }
    return FALSE;
}

#ifdef PORT_BREAK_COUNT
static unsigned long sBcAtlasNever, sBcAtlasOutside, sBcAtlasNoRoom, sBcAtlasUploads, sBcAtlasDrawn; // P80 X0
#define BC_ATLAS(x) (x)
#else
#define BC_ATLAS(x) ((void) 0)
#endif

/* A texture's place in a pinned page (P80 H/E), placing it there on first use: the entry and filter, or NULL. Never
 * a texture with mipmaps, whatever DKR_TEX_ATLAS says; sizes that are not powers of two are taken. */
static NOINLINE TexCacheEntry *atlas_pinned_place(const GfxTexture *tex, s32 *fOut) {
    TexCacheEntry *e = atlas_entry_of(tex);
    s32 f;
    if (e == NULL || tex->atlas) {
        return NULL;
    }
    f = tex == &e->tex ? 0 : 1;
    *fOut = f;
    if (e->atlasState[f] == ATLAS_UNKNOWN || e->atlasState[f] == ATLAS_NEVER) {
        // (ATLAS_NEVER from DKR_TEX_ATLAS's own test, which may have run with another setting: asked again)
        // Any size up to ATLAS_MAX_TEX (the sprites' textures are mostly not powers of two: 16x29, 16x30...): a page
        // is, and the coordinates move there exactly (atlas_page_for, hud_batch_rect).
        e->atlasState[f] = tex->width <= ATLAS_MAX_TEX && tex->height <= ATLAS_MAX_TEX && !gfx_wants_mipmaps(tex)
                               ? ATLAS_UNPLACED
                               : ATLAS_NEVER;
    }
    if (e->atlasState[f] == ATLAS_NEVER) {
        BC_ATLAS(sBcAtlasNever++);
        return NULL;
    }
    if (e->atlasState[f] == ATLAS_UNPLACED && !atlas_place(e, tex, f, TRUE)) {
        BC_ATLAS(sBcAtlasNoRoom++);
        sAtlasPinnedStats[1]++;
        return NULL;
    }
    return e;
}

/* The page a command's texture can be drawn from, moving its coordinate axes there; NULL to draw it as it is. The
 * command's texture coordinates, minU..maxU and minV..maxV, must stay inside the texture. pinned: in a pinned page
 * (P80 E, the sprite kinds with DKR_SPRITE_BATCH). */
static NOINLINE GfxTexture *atlas_page_for(const GfxTexture *tex, TexAxis *u, TexAxis *v, s32 minU, s32 maxU,
                                          s32 minV, s32 maxV, s32 pinned) {
    TexCacheEntry *e = atlas_entry_of(tex);
    s32 f;
    float k, du, dv;
    if (e == NULL) {
        return NULL;
    }
    f = tex == &e->tex ? 0 : 1;
    if (!pinned) {
        if (e->atlasState[f] == ATLAS_UNKNOWN) {
            e->atlasState[f] = atlas_eligible(tex) ? ATLAS_UNPLACED : ATLAS_NEVER;
        }
        if (e->atlasState[f] == ATLAS_NEVER) {
            BC_ATLAS(sBcAtlasNever++);
            return NULL;
        }
    }
    // Filtering reads at most half a texel past c * size - 1/2 (bilinear) or floor(c * size) (point), so with the
    // border coordinates up to half a texel outside the texture read only it and the border.
    du = 0.5f / tex->width;
    dv = 0.5f / tex->height;
    // DKR_TEX_ATLAS=3, a measurement only: coordinates past the texture are taken too (clamped to it in the page,
    // so what they tile is drawn wrong), to learn what batching every racer piece would save on the Old 3DS.
    if ((sAtlasOn != 3 || pinned) && (tex_axis_coord(u, minU) < -du || tex_axis_coord(u, maxU) > 1.0f + du ||
                                      tex_axis_coord(v, minV) < -dv || tex_axis_coord(v, maxV) > 1.0f + dv)) {
        BC_ATLAS(sBcAtlasOutside++);
        return NULL;
    }
    if (pinned) {
        if (atlas_pinned_place(tex, &f) == NULL) {
            return NULL;
        }
        sAtlasPinnedStats[0]++;
    } else if (e->atlasState[f] == ATLAS_UNPLACED && !atlas_place(e, tex, f, FALSE)) {
        BC_ATLAS(sBcAtlasNoRoom++);
        return NULL;
    }
    BC_ATLAS(sBcAtlasDrawn++);
    // c' = (c * size + at) / ATLAS_SIZE, all powers of two: exact. An axis that divides by its size (a pinned page's
    // texture that isn't a power of two) gives texels before the divide: c' = (c + at) / ATLAS_SIZE, exact too.
    k = u->divide ? 1.0f / ATLAS_SIZE : (float) tex->width / ATLAS_SIZE;
    u->scale *= k;
    u->offset = u->offset * k - (float) e->atlasX[f] / ATLAS_SIZE;
    k = v->divide ? 1.0f / ATLAS_SIZE : (float) tex->height / ATLAS_SIZE;
    v->scale *= k;
    v->offset = v->offset * k - (float) e->atlasY[f] / ATLAS_SIZE;
    u->size = v->size = ATLAS_SIZE;
    u->divide = v->divide = FALSE;
    sAtlasStats[0]++;
    return &sAtlas[e->atlasState[f] - ATLAS_PAGE0].tex;
}

/* Before a draw from a page: its GPU copy has every texture placed in it so far. */
static inline void atlas_upload(GfxTexture *tex) {
    AtlasPage *page = (AtlasPage *) tex; // tex is a page's first member
    if (page->dirty) {
        page->dirty = FALSE;
        BC_ATLAS(sBcAtlasUploads++);
        OPAQUE_FLUSH();
        gfx_split_texture_upload(tex);
    }
}

static ProfDrawMix sMix; // (defined with the draw mix, below)
#include "gfx_break_count.inc" // P80 X0 (DKR_BREAK_COUNT, host only)

/******************************** Combiner and blender ********************************/

static const u8 sCCRgbA[16] = { GFX_CC_COMBINED, GFX_CC_TEXEL0, GFX_CC_TEXEL1, GFX_CC_PRIM, GFX_CC_SHADE, GFX_CC_ENV,
                                GFX_CC_ONE,      GFX_CC_NOISE,  GFX_CC_ZERO,   GFX_CC_ZERO, GFX_CC_ZERO,  GFX_CC_ZERO,
                                GFX_CC_ZERO,     GFX_CC_ZERO,   GFX_CC_ZERO,   GFX_CC_ZERO };
static const u8 sCCRgbB[16] = { GFX_CC_COMBINED, GFX_CC_TEXEL0, GFX_CC_TEXEL1, GFX_CC_PRIM, GFX_CC_SHADE, GFX_CC_ENV,
                                GFX_CC_KEY_CENTER, GFX_CC_K4,   GFX_CC_ZERO,   GFX_CC_ZERO, GFX_CC_ZERO,  GFX_CC_ZERO,
                                GFX_CC_ZERO,     GFX_CC_ZERO,   GFX_CC_ZERO,   GFX_CC_ZERO };
static const u8 sCCRgbC[32] = { GFX_CC_COMBINED,       GFX_CC_TEXEL0,       GFX_CC_TEXEL1,       GFX_CC_PRIM,
                                GFX_CC_SHADE,          GFX_CC_ENV,          GFX_CC_KEY_SCALE,    GFX_CC_COMBINED_ALPHA,
                                GFX_CC_TEXEL0_ALPHA,   GFX_CC_TEXEL1_ALPHA, GFX_CC_PRIM_ALPHA,   GFX_CC_SHADE_ALPHA,
                                GFX_CC_ENV_ALPHA,      GFX_CC_LOD_FRACTION, GFX_CC_PRIM_LOD_FRACTION, GFX_CC_K5,
                                GFX_CC_ZERO, GFX_CC_ZERO, GFX_CC_ZERO, GFX_CC_ZERO, GFX_CC_ZERO, GFX_CC_ZERO, GFX_CC_ZERO,
                                GFX_CC_ZERO, GFX_CC_ZERO, GFX_CC_ZERO, GFX_CC_ZERO, GFX_CC_ZERO, GFX_CC_ZERO, GFX_CC_ZERO,
                                GFX_CC_ZERO, GFX_CC_ZERO };
static const u8 sCCRgbD[8] = { GFX_CC_COMBINED, GFX_CC_TEXEL0, GFX_CC_TEXEL1, GFX_CC_PRIM,
                               GFX_CC_SHADE,    GFX_CC_ENV,    GFX_CC_ONE,    GFX_CC_ZERO };
static const u8 sCCAlphaABD[8] = { GFX_CC_COMBINED, GFX_CC_TEXEL0, GFX_CC_TEXEL1, GFX_CC_PRIM,
                                   GFX_CC_SHADE,    GFX_CC_ENV,    GFX_CC_ONE,    GFX_CC_ZERO };
static const u8 sCCAlphaC[8] = { GFX_CC_LOD_FRACTION, GFX_CC_TEXEL0, GFX_CC_TEXEL1,            GFX_CC_PRIM,
                                 GFX_CC_SHADE,        GFX_CC_ENV,    GFX_CC_PRIM_LOD_FRACTION, GFX_CC_ZERO };

/* Which texel a combiner input reads: bit 0 texel 0, bit 1 texel 1. */
static const u8 sCCTexelUse[GFX_CC_INPUT_COUNT] = {
    [GFX_CC_TEXEL0] = 1, [GFX_CC_TEXEL0_ALPHA] = 1, [GFX_CC_TEXEL1] = 2, [GFX_CC_TEXEL1_ALPHA] = 2,
};

static inline u8 equation_texel_use(const GfxCCEquation *eq) {
    return sCCTexelUse[eq->a] | sCCTexelUse[eq->b] | sCCTexelUse[eq->c] | sCCTexelUse[eq->d];
}

/*
 * P60 C: whether a combiner reads the shade alpha, in either cycle (both looked at, whatever the cycle count: the safe
 * answer). With G_FOG set the RSP puts the fog factor there, but the backends fog per pixel from depth by default
 * (gfx_c3d.c FOG_PIXEL, gfx_soft.c), so a fogged vertex's fog factor is only read where the combiner reads it as shade
 * alpha (or with DKR_VERTEX_FOG). The alpha equation's result (COMBINED_ALPHA, the alpha test, blending) is covered by
 * looking at the alpha equations themselves.
 */
static u8 combiner_shade_alpha(const GfxCombiner *cc) {
    s32 k;
    for (k = 0; k < 2; k++) {
        const GfxCCEquation *c = &cc->rgb[k], *a = &cc->alpha[k];
        if (c->a == GFX_CC_SHADE_ALPHA || c->b == GFX_CC_SHADE_ALPHA || c->c == GFX_CC_SHADE_ALPHA ||
            c->d == GFX_CC_SHADE_ALPHA || a->a == GFX_CC_SHADE || a->b == GFX_CC_SHADE || a->c == GFX_CC_SHADE ||
            a->d == GFX_CC_SHADE) {
            return TRUE;
        }
    }
    return FALSE;
}

/* Not HOT: it runs for a G_SETCOMBINE, a third as often as a draw. */
static NOINLINE HOT void decode_combiner(void) {
    u32 w0 = g.combineW0, w1 = g.combineW1;
    GfxCombiner *cc = &g.combiner;
    u8 uses;

    cc->rgb[0].a = sCCRgbA[(w0 >> 20) & 0xF];
    cc->rgb[0].b = sCCRgbB[(w1 >> 28) & 0xF];
    cc->rgb[0].c = sCCRgbC[(w0 >> 15) & 0x1F];
    cc->rgb[0].d = sCCRgbD[(w1 >> 15) & 0x7];
    cc->alpha[0].a = sCCAlphaABD[(w0 >> 12) & 0x7];
    cc->alpha[0].b = sCCAlphaABD[(w1 >> 12) & 0x7];
    cc->alpha[0].c = sCCAlphaC[(w0 >> 9) & 0x7];
    cc->alpha[0].d = sCCAlphaABD[(w1 >> 9) & 0x7];
    cc->rgb[1].a = sCCRgbA[(w0 >> 5) & 0xF];
    cc->rgb[1].b = sCCRgbB[(w1 >> 24) & 0xF];
    cc->rgb[1].c = sCCRgbC[(w0 >> 0) & 0x1F];
    cc->rgb[1].d = sCCRgbD[(w1 >> 6) & 0x7];
    cc->alpha[1].a = sCCAlphaABD[(w1 >> 21) & 0x7];
    cc->alpha[1].b = sCCAlphaABD[(w1 >> 3) & 0x7];
    cc->alpha[1].c = sCCAlphaC[(w1 >> 18) & 0x7];
    cc->alpha[1].d = sCCAlphaABD[(w1 >> 0) & 0x7];

    // Which textures the combiner reads, so draws don't have to work it out each time.
    g.combinerTextures[0] = 0;
    uses = equation_texel_use(&cc->rgb[0]) | equation_texel_use(&cc->alpha[0]);
    g.combinerTextures[1] = uses;
    uses |= equation_texel_use(&cc->rgb[1]) | equation_texel_use(&cc->alpha[1]);
    g.combinerTextures[2] = uses;
    g.combinerShadeAlpha = combiner_shade_alpha(cc);
}

/* The scissor's right edge for rectangles: exclusive, except in fill and copy modes, where the RDP also draws the
 * column at the edge. */
static inline s32 scissor_right(u32 cyc) {
    s32 right = g.scissor[2];
    if ((cyc == G_CYC_FILL || cyc == G_CYC_COPY) && right < GFX_SCREEN_WIDTH) {
        right++;
    }
    return right;
}


/* A native rectangle being drawn (PORT_NRECT_TAG): its material's textures and tiles stand in for TMEM's. */
static s32 sRectOverride;
static GfxTexture *sRectTex[2];
/* R3 (DKR_NATIVE_TEXHANDLE): while a material is captured right after its texture was set by handle, that texture
 * (nmat_capture), so the capture doesn't hash and look up what the handle already names. */
static GfxTexture *sCapTex;
static s32 sNativeFrame; // DKR_NATIVE_FRAME (read_switches): the record dispatcher, nframe.c (roadmap R4)
/* P55 S4 (DKR_FLAT_FRAME, read_switches): the flat dispatcher (nframe.c run_flat_frame) on frames flat_frame_ok allows.
 * DKR_FLAT_FRAME_CHECK (test builds): its self-check (flat_check_record); 2 breaks the frame's conditions on purpose. */
static s32 sFlatFrame, sFlatCheck;
/* P55 S4 stage 2 (DKR_FLAT_RES, read_switches; flat frames only, sFlatNow): records as an index range + uniforms.
 * A DRAW record finds its tables through a handle kept by its material id (res_find), not the table's hash probe, and
 * a track record reuses the record before's clip matrix while no matrix or viewport was written (res_params_matrix). DKR_FLAT_RES_CHECK (test builds): res_check_*; 2 breaks it on purpose. */
static s32 sFlatRes, sFlatResCheck, sFlatNow;
static u32 sMtxGen; // Bumped by each matrix or viewport write (stage 2's key)
static s32 sTexHandleOn; // DKR_NATIVE_TEXHANDLE (read_switches): 1 on, 2 also checks each capture against a lookup
/* Textures set by handle; learned during frames; texture lists run all the same (not a plain texture load);
 * captures that took the handle's texture; with DKR_NATIVE_TEXHANDLE=2, captures where it differed from a lookup. */
static u32 sHandleStats[6]; // ... and live handles pushed out of a full bucket
#define TEX_HANDLE_WAYS 8 /* A bucket's keys fill one 32 byte cache line */
#define TEX_HANDLE_BUCKETS 256
#define TEX_HANDLES (TEX_HANDLE_WAYS * TEX_HANDLE_BUCKETS)
static const Gfx *sTexHandleKey[TEX_HANDLES] __attribute__((aligned(32))); // Each handle's list; NULL when unused
static Tile sRectTiles[2];

/* Builds the draw state for the current RSP/RDP state. Out of line: one copy, for triangles and rectangles. */
static NOINLINE HOT void make_draw_state(GfxDrawState *s, s32 isRect) {
    u32 cyc = cycle_type();
    u32 omL = g.omL;
    u32 blendBits;
    u32 p, a, m, b;
    s32 usesTex0 = FALSE, usesTex1 = FALSE;

    // States are compared a word at a time (draw_states_equal), padding included: a stack copy must not carry garbage.
    __builtin_memset(s, 0, sizeof(*s));

    s->combiner = g.combiner;
    s->combiner.numCycles = (cyc == G_CYC_2CYCLE) ? 2 : 1;
    if (cyc == G_CYC_COPY) {
        // Copy mode writes texels straight to the framebuffer.
        s->combiner.rgb[0].a = GFX_CC_ZERO;
        s->combiner.rgb[0].b = GFX_CC_ZERO;
        s->combiner.rgb[0].c = GFX_CC_ZERO;
        s->combiner.rgb[0].d = GFX_CC_TEXEL0;
        s->combiner.alpha[0] = s->combiner.rgb[0];
        s->combiner.numCycles = 1;
    }
    __builtin_memcpy(s->prim, g.prim, 4);
    __builtin_memcpy(s->env, g.env, 4);
    __builtin_memcpy(s->fog, g.fogColor, 4);
    s->fogMul = g.fogMul;
    s->fogOffset = g.fogOffset;
    s->primLodFrac = g.primLodFrac;

    // Which textures does the combiner read? Copy mode reads texel 0, as set up above.
    if (cyc == G_CYC_COPY) {
        usesTex0 = TRUE;
    } else {
        usesTex0 = (g.combinerTextures[s->combiner.numCycles] & 1) != 0;
        usesTex1 = (g.combinerTextures[s->combiner.numCycles] & 2) != 0;
    }
    s->textures[0] = NULL;
    s->textures[1] = NULL;

    // Blender.
    blendBits = (cyc == G_CYC_2CYCLE) ? (omL >> 16) & 0x3333 : (omL >> 18) & 0x3333;
    p = (blendBits >> 12) & 3;
    a = (blendBits >> 8) & 3;
    m = (blendBits >> 4) & 3;
    b = blendBits & 3;
    s->fogEnabled = FALSE;
    if (cyc == G_CYC_2CYCLE) {
        u32 p0 = (omL >> 30) & 3, a0 = (omL >> 26) & 3;
        if (p0 == G_BL_CLR_FOG && a0 == G_BL_A_SHADE) {
            s->fogEnabled = TRUE;
        }
    } else if (cyc == G_CYC_1CYCLE) {
        if (p == G_BL_CLR_FOG && a == G_BL_A_SHADE) {
            // Fog only, no blending.
            s->fogEnabled = TRUE;
            p = G_BL_CLR_IN;
            m = G_BL_CLR_IN;
        }
    }
    s->blend = GFX_BLEND_OPAQUE;
    if (cyc == G_CYC_1CYCLE || cyc == G_CYC_2CYCLE) {
        if ((omL & FORCE_BL) && m == G_BL_CLR_MEM && p == G_BL_CLR_IN) {
            s->blend = (b == G_BL_1) ? GFX_BLEND_ADD : GFX_BLEND_ALPHA;
        }
    }
    s->alphaTest = FALSE;
    s->alphaRef = 0;
    if ((omL & 3) == G_AC_THRESHOLD) {
        s->alphaTest = TRUE;
        s->alphaRef = g.blendColor[3] ? g.blendColor[3] : 1;
    } else if ((omL & CVG_X_ALPHA) && s->blend == GFX_BLEND_OPAQUE) {
        s->alphaTest = TRUE;
        s->alphaRef = 128;
    }
    if (cyc == G_CYC_COPY) {
        s->blend = GFX_BLEND_OPAQUE;
        s->alphaTest = ((omL & 3) == G_AC_THRESHOLD);
        s->alphaRef = 1;
    }

    if (isRect) {
        s->depthTest = FALSE;
        s->depthWrite = FALSE;
        s->decal = FALSE;
        s->cullMode = 0;
        s->fogEnabled = FALSE;
        if (cyc != G_CYC_COPY && cyc != G_CYC_FILL && (omL & Z_CMP) && (omL & G_ZS_PRIM)) {
            s->depthTest = TRUE;
        }
    } else {
        s->depthTest = (g.geometryMode & G_ZBUFFER) && (omL & Z_CMP);
        s->depthWrite = (g.geometryMode & G_ZBUFFER) && (omL & Z_UPD);
        s->decal = (omL & ZMODE_DEC) == ZMODE_DEC;
        s->cullMode = 0;
    }
    __builtin_memcpy(s->scissor, g.scissor, sizeof(s->scissor));
    s->flat = isRect; // Triangles set it per triangle (draw_dkr_triangles).
    if (isRect) {
        s->scissor[2] = scissor_right(cyc);
    }

    if (isRect && sRectOverride) {
        // A native rectangle (PORT_NRECT_TAG): its material's textures, not what TMEM holds now.
        s->textures[0] = (usesTex0 || cyc == G_CYC_COPY) ? sRectTex[0] : NULL;
        s->textures[1] = usesTex1 ? sRectTex[1] : NULL;
        return;
    }
    if (UNLIKELY(sCapTex != NULL) && !isRect) {
        s->textures[0] = (usesTex0 || cyc == G_CYC_COPY) ? sCapTex : NULL;
        if (usesTex1) {
            s->textures[1] = lookup_texture(1, s->textures[0]);
        }
        return;
    }
    if (usesTex0 || cyc == G_CYC_COPY) {
        s->textures[0] = lookup_texture(isRect ? (g.rdpHalf1 >> 0) & 7 : 0, NULL);
    }
    if (usesTex1) {
        s->textures[1] = lookup_texture(isRect ? ((g.rdpHalf1 + 1) & 7) : 1, s->textures[0]);
    }
}

/******************************** Batching ********************************/

static HOT void build_draw_state(GfxDrawState *s, s32 isRect) {
    u32 part = walk_switch(WALK_DRAWSTATE);
    make_draw_state(s, isRect);
    walk_switch(part);
}

/* Compared a word at a time in place: a library memcmp is a call into code that is otherwise never in the
 * instruction cache, which is what a triangle command pays for here. The state's size is whole words. */
static inline s32 draw_states_equal(const GfxDrawState *a, const GfxDrawState *b) {
    const u32 *wa = (const u32 *) a, *wb = (const u32 *) b;
    u32 i;
    _Static_assert(sizeof(GfxDrawState) % 4 == 0 && _Alignof(GfxDrawState) >= 4, "draw states are compared as words");
#pragma GCC unroll 1
    for (i = 0; i < sizeof(GfxDrawState) / 4; i++) {
        if (wa[i] != wb[i]) {
            return FALSE;
        }
    }
    return TRUE;
}

static void trace_state(const GfxDrawState *st, s32 count) {
    TRACE("  DRAW %d tris: cc rgb0(%d,%d,%d,%d) a0(%d,%d,%d,%d) rgb1(%d,%d,%d,%d) a1(%d,%d,%d,%d) cyc%d tex %p %p "
          "prim %02X%02X%02X%02X env %02X%02X%02X%02X blend %d at %d/%d z %d/%d fog %d cull %d sc %d %d %d %d flat %d "
          "vp %.1f %.1f %.1f %.1f",
          (int) count, st->combiner.rgb[0].a, st->combiner.rgb[0].b, st->combiner.rgb[0].c, st->combiner.rgb[0].d,
          st->combiner.alpha[0].a, st->combiner.alpha[0].b, st->combiner.alpha[0].c, st->combiner.alpha[0].d,
          st->combiner.rgb[1].a, st->combiner.rgb[1].b, st->combiner.rgb[1].c, st->combiner.rgb[1].d,
          st->combiner.alpha[1].a, st->combiner.alpha[1].b, st->combiner.alpha[1].c, st->combiner.alpha[1].d,
          st->combiner.numCycles, (void *) st->textures[0], (void *) st->textures[1], st->prim[0], st->prim[1],
          st->prim[2], st->prim[3], st->env[0], st->env[1], st->env[2], st->env[3], st->blend, st->alphaTest,
          st->alphaRef, st->depthTest, st->depthWrite, st->fogEnabled, st->cullMode, st->scissor[0], st->scissor[1],
          st->scissor[2], st->scissor[3], st->flat, g.vpScale[0], g.vpTrans[0], g.vpScale[1], g.vpTrans[1]);
}

/* The traced frame's log of a batch about to be drawn. */
static COLD void trace_batch(void) {
    const GfxVertex *v = &sBatchVerts[0];
    float minU = v->u0, maxU = v->u0, minV = v->v0, maxV = v->v0, minW = v->w, maxW = v->w;
    s32 i;
    for (i = 1; i < sBatchVertices; i++) {
        const GfxVertex *o = &sBatchVerts[i];
        minU = (o->u0 < minU) ? o->u0 : minU;
        maxU = (o->u0 > maxU) ? o->u0 : maxU;
        minV = (o->v0 < minV) ? o->v0 : minV;
        maxV = (o->v0 > maxV) ? o->v0 : maxV;
        minW = (o->w < minW) ? o->w : minW;
        maxW = (o->w > maxW) ? o->w : maxW;
    }
    trace_state(&sBatchState, sBatchCount);
    plat_log("    %d vertices, v0 %.3f %.3f %.3f %.3f uv %.3f %.3f rgba %d %d %d %d", (int) sBatchVertices, v->x, v->y,
             v->z, v->w, v->u0, v->v0, v->r, v->g, v->b, v->a);
    plat_log("    u %.3f..%.3f v %.3f..%.3f w %.1f..%.1f", minU, maxU, minV, maxV, minW, maxW);
}

static COLD void flush_model_batch(void);
static COLD void flush_mesh_batch(void);

/* The draw mix (profile.h ProfDrawMix): what the draws are for, from the game's tags (port_drawtag.h), and per kind
 * what they cost and how much was wasted, since the profiler last took them. Plain counters: the walk's thread writes
 * them, and a take that lands mid-frame is off by part of a frame. */
// (sDrawKind is declared with the walk steps, above, which read it)
static u8 sDrawObj = PROF_OBJ_NONE; // The object kind whose tag came last (profile.h ProfObjMix)
static ProfDrawMix sMix;
static unsigned long sObjTris[PROF_OBJ_BUCKETS + 1]; // The last one: no object's
static unsigned long long sObjTicks[PROF_OBJ_BUCKETS + 1];
static unsigned long long sKindTicks[PROF_KINDS];
static unsigned long long sKindStart, sKindWaited;
static s32 sKindTimed;  // This frame times each kind (kind_frame_start)
/*
 * P72 B (DKR_RDP_NO_SOUND, default 1; proposals/3ds-racer-rdp-cost-p72.md): honest rdp numbers. On an Old 3DS the walk
 * shares the game core with libctru's ndsp thread, which is higher priority, so each sound (DSP) callback that lands
 * while a kind is walked was charged to that kind (~15% of every Old 3DS rdp number). The callback adds its time to
 * gProfSoundInWalkNs while the timed walk is on its core and not waiting (prof_sound_in_walk, profile.h); each tag
 * takes the part since the last tag out of the kind's time, the way the two-core renderer's waits are, and keeps it
 * apart (sKindSoundTicks: the CSV's rdp_sound_ms, "sound inside the walk"). 0 gives the old numbers.
 * DKR_RDP_SOUND_CHECK (test builds, rule K6): every timed frame's kinds + sound taken out + waits taken out must add up
 * to the frame's walk wall time, tick for tick; 2 is broken on purpose: one callback's time is counted as taken out
 * but left in its kind, once, and the check must report that frame.
 */
static s32 sRdpNoSound;      // DKR_RDP_NO_SOUND
static s32 sRdpSoundCheck;   // DKR_RDP_SOUND_CHECK
static u32 sRdpBreakEpoch = ~0u; // plat_checks_epoch when the K6 break last fired: once in each race
static unsigned long long sKindSoundTicks[PROF_KINDS];
static unsigned long long sKindSound;  // gProfSoundInWalkNs at the last tag
static unsigned long long sKindFrameStart, sKindFrameKinds, sKindFrameSound, sKindFrameWait; // (the check's sums)
static u32 sRdpChecks, sRdpCheckWrong, sRdpCheckShown;
static s32 sGpuKindMarks; // This frame tells the backend each change of kind (gfxb_gpu_kinds_frame): 2 to time them, 3 to time each draw

/* The backend's GPU timeline (3DS gpu_cuts.inc): the draws from here on are of this kind, in order with them. */
static COLD NOINLINE void gpu_kind_send(u32 kind) {
    int value = (int) kind | (sGpuKindMarks == 2 ? GFX_KIND_CUT : sGpuKindMarks == 3 ? GFX_KIND_DRAWS : 0);
    int *p = gfx_split_call_reserve(gfxb_gpu_kind_call, sizeof(int) * 2);
    if (p == NULL) {
        gfxb_gpu_kind(value); // Not queued this frame: the backend's calls are made at once
        return;
    }
    *p = value;
    gfx_split_call_commit(p);
}
static s32 sAuditFrame; // This frame's triangles are classified (audit_triangle)

void gfx_draw_mix_take(ProfDrawMix *out) {
    unsigned long long perSecond = plat_ticks_per_second();
    s32 k;
    for (k = 0; k < PROF_KINDS; k++) {
        ProfKindStats *in = &sMix.kinds[k], *to = &out->kinds[k];
        to->draws += in->draws;
        to->tris += in->tris;
        to->verts += in->verts;
        to->renderNs += sKindTicks[k] * 1000000000ULL / perSecond;
        to->soundNs += sKindSoundTicks[k] * 1000000000ULL / perSecond;
        sKindSoundTicks[k] = 0;
        to->audited += in->audited;
        to->offscreen += in->offscreen;
        to->backface += in->backface;
        to->tiny += in->tiny;
        to->areaPx += in->areaPx;
        sKindTicks[k] = 0;
    }
    out->frames += sMix.frames;
    out->timedFrames += sMix.timedFrames;
    out->auditedFrames += sMix.auditedFrames;
    __builtin_memset(&sMix, 0, sizeof(sMix));
}

#ifdef PORT_OBJ_VIEW_COUNT
static unsigned long long sOvcTrisBase, sOvcTrisLast; // The walk's triangles over every object kind, ever
static unsigned long long ovc_walk_tris(void) {
    unsigned long long sum = sOvcTrisBase;
    s32 k;
    for (k = 0; k <= PROF_OBJ_BUCKETS; k++) {
        sum += sObjTris[k];
    }
    return sum;
}
#endif

void gfx_object_mix_take(ProfObjMix *out) {
    unsigned long long perSecond = plat_ticks_per_second();
    s32 k;
#ifdef PORT_OBJ_VIEW_COUNT
    sOvcTrisBase = ovc_walk_tris();
#endif
    for (k = 0; k < PROF_OBJ_BUCKETS; k++) {
        out->objs[k].tris += sObjTris[k];
        out->objs[k].renderNs += sObjTicks[k] * 1000000000ULL / perSecond;
    }
    __builtin_memset(sObjTris, 0, sizeof(sObjTris));
    __builtin_memset(sObjTicks, 0, sizeof(sObjTicks));
}

/* The renderer's time goes to the kind whose tag came last. Out of line and cold: only a profiled frame reads the
 * clock at each tag. */
static COLD void kind_switch_timed(void) {
    unsigned long long now = plat_ticks(), waited = gfx_split_walk_waited_ns(), spent = now - sKindStart;
    // The two-core renderer's waits for the other core are no kind's (the "two-core renderer" log line has them).
    unsigned long long waitTicks =
        waited > sKindWaited ? (waited - sKindWaited) * plat_ticks_per_second() / 1000000000ULL : 0;
    unsigned long long soundTicks = 0, taken;
    waitTicks = waitTicks < spent ? waitTicks : spent;
    spent -= waitTicks;
    if (sRdpNoSound) {
        // P72 B: the sound callbacks that ran on this core while this kind was walked are no kind's either
        unsigned long long sound = gProfSoundInWalkNs;
        soundTicks = sound > sKindSound ? (sound - sKindSound) * plat_ticks_per_second() / 1000000000ULL : 0;
        sKindSound = sound;
    }
    taken = soundTicks < spent ? soundTicks : spent;
    // (Armed once per check epoch, not once from start-up: run 80's break fired in the countdown, before the race's
    // check totals began, so the race's chk said 0 wrong.)
    s32 breakArmed = PLAT_DEBUG_TOOLS && sRdpSoundCheck == 2 && sRdpBreakEpoch != plat_checks_epoch();
    if (breakArmed && taken == 0 && spent > 0) {
        taken = 1; // (No callback may land in a walk at all, as on a fast PC: the break must not depend on one)
    }
    sKindFrameSound += taken;
    sKindFrameWait += waitTicks;
    if (breakArmed && taken > 0) {
        sRdpBreakEpoch = plat_checks_epoch(); // Rule K6's break: counted as taken out, but left in the kind, once
    } else {
        spent -= taken;
    }
    sKindTicks[sDrawKind] += spent;
    sKindSoundTicks[sDrawKind] += taken;
    sKindFrameKinds += spent;
    sObjTicks[sDrawObj] += spent;
    sKindStart = now;
    sKindWaited = waited;
}

/* DKR_RDP_SOUND_CHECK: the timed frame's kinds, sound and waits against its walk wall time (from kind_frame_end). */
static COLD NOINLINE void rdp_sound_check(void) {
    unsigned long long wall = sKindStart - sKindFrameStart;
    s32 wrong = sKindFrameKinds + sKindFrameSound + sKindFrameWait != wall;
    sRdpChecks++;
    sRdpCheckWrong += (u32) wrong;
    plat_check_report("rdp sound", wrong);
    if (wrong && sRdpCheckShown < 5) {
        sRdpCheckShown++;
        plat_log("rdp sound check: a frame's kinds %llu + sound %llu + waits %llu ticks != its walk %llu ticks%s",
                 sKindFrameKinds, sKindFrameSound, sKindFrameWait, wall,
                 sRdpSoundCheck == 2 ? " (broken on purpose, DKR_RDP_SOUND_CHECK=2)" : "");
    }
    if (sRdpChecks % 64 == 0) {
        plat_log("rdp sound check: %lu frames compared, %lu wrong%s", (unsigned long) sRdpChecks,
                 (unsigned long) sRdpCheckWrong, sRdpSoundCheck == 2 ? " (broken on purpose)" : "");
    }
}

/* A tag's low 4 bits are the kind, bits 4-11 the object kind plus one (port_drawtag.h). */
static inline void flush_batch(void);
static s32 sTrackPending;
static void track_flush(void);
static s32 sOpaqueSortSwitch; // (Defined with the opaque sort, below)
#include "gfx_interp.inc" // DKR_INTERP60 (S8 / P39): the 60 Hz picture's deltas
/* Graphics upgrades, round two (gx_fx.inc, included further down): an effect is on; the water tag is in force; which
 * water effects are on (bit 2 reflections, 3 shader water). */
static s32 sGxFxOn, sGxWater, sGxWaterFx;
static void gx_fx_kind(u32 tag);
static void gx_water_passes(void);
/* The two big upgrades (gx_big.inc: sun shadows, mirror water): one is on this frame; the frame's camera matrix is
 * still wanted (load_vertices_core). While one is on the walk's fast paths step aside, as on an audited frame. */
static s32 sGxBigOn, sGxMirrorOn; // (sGxMirrorOn: nothing off the screen is left out, the mirror image may show it)
static s32 gx_big_batch(void);
static inline void kind_switch(u32 tag) {
    u32 obj = ((tag >> 4) & 0xFF) - 1; // No object (0) wraps round to a big number
    if (UNLIKELY(sGxFxOn)) {
        gx_fx_kind(tag);
    }
    if (UNLIKELY(sTrackPending) && (tag & (PROF_KINDS - 1)) != PORT_DRAW_TRACK) {
        track_flush(); // The sorted opaque track ends with its kind
    }
    if (UNLIKELY(sKindTimed)) {
        kind_switch_timed();
    }
    if (UNLIKELY(sGpuKindMarks) && (tag & (PROF_KINDS - 1)) != sDrawKind) {
        flush_batch(); // The batch so far is the last kind's (it would carry on across the tag)
        gpu_kind_send(tag & (PROF_KINDS - 1));
    }
    if (UNLIKELY(sFxJoinOpen) && (tag & (PROF_KINDS - 1)) != sDrawKind) {
        flush_model_batch(); // P93 (DKR_FX_JOIN): the joined effects are counted as effects
    }
    sDrawKind = (u8) (tag & (PROF_KINDS - 1));
    sDrawObj = (u8) (obj < PROF_OBJ_BUCKETS ? obj : PROF_OBJ_NONE);
}

/*
 * P87 (proposals/3ds-wb-game-core-p87-plan.md). While the profiler or a test run is on, one frame in 8 is "audited":
 * its triangles are classified (off the screen, back faces, tiny) for the draw mix's waste columns. The audit reads
 * CPU-made corners, so on that frame the native track, native models, the kart kit's GPU maths, the sprite table and
 * the wave rows all step aside and everything is drawn the old way. On an Old 3DS that frame's walk is about twice
 * the others' (run 97-100 slow frames: 20-25 ms against ~12), and the test runs' in-race hitches fall on it. A
 * player's build has no audit.
 * DKR_WALK_AUDIT: 0 = no frame is audited (the draw mix's waste columns read 0). Default 1 (the old way), but 0 in an
 * Old 3DS console's test runs since Bench 34 (run on 04fc361: Windmill Plains 21-28 hitches a race with the audited
 * frame, 0-3 without; owner's OK 2026-12-13). The Profiler row by hand and the PC build keep 1, so CI's runs still
 * walk the old paths one frame in 8; DKR_HOST_WALK_AUDIT_3DS=1 gives the PC the console's default.
 * DKR_WALK_BY8 (default 0): 1 = the walk's time is summed by frame number modulo 8 (two clock reads a frame) and
 * printed as "walk by frame of 8" in the log and autorun_cores.txt: frame 4 is the audited one, frame 0 the one timed
 * per kind. It is also the audit switch's self-check, chk cell "walk audit": a frame audited although the switch is
 * off is 1 wrong. 2 (rule K6): with the audit off, one frame of each race is audited all the same; it must report
 * 1 wrong.
 */
static s32 sWalkAudit = 1;

static COLD s32 walk_audit_default(void) {
    // (__arm__, the compiler's own: this file is built with the game's flags, which never define __3DS__. Until build
    // 13 this read "#ifdef __3DS__", so the console took the PC's branch and its test runs kept the audited frame:
    // Bench 35 run 116 (#732, build 12) still has the draw mix's waste columns filled, and all 71 of the 50 ms slow
    // frames its hitch file lists in races are one frame in 8, the audited one.)
#ifdef __arm__
    s32 console = TRUE;
#else
    const char *value = plat_getenv("DKR_HOST_WALK_AUDIT_3DS");
    s32 console = value != NULL && value[0] == '1';
#endif
    return !(console && plat_old_3ds() && port_autorun_enabled());
}
static s32 sWalkBy8;
static unsigned long long sBy8Ticks[8], sBy8WaitNs[8], sBy8Start, sBy8Wait0;
static u32 sBy8Frames[8], sBy8Audited[8], sBy8Bucket;
static unsigned long long sBy8ReadTicks[2][8], sBy8ReadWait[2][8];
static u32 sBy8ReadFrames[2][8], sBy8ReadAudited[2][8];
static unsigned int sBy8BreakLoads = ~0u;
static u32 sBy8BreakAt;

/* The walk's ms a frame by frame number modulo 8 since this reader's last call (0: the log, 1: autorun_cores.txt).
 * Returns the text's length, 0 with the switch off or no frames. */
COLD int gfx_walk_by8(int reader, char *out, int size) {
    double ms[8], others = 0.0, perTick = 1000.0 / (double) plat_ticks_per_second();
    u32 frames[8], audited = 0, total = 0, n = 0;
    s32 i, at;
    if (!sWalkBy8 || reader < 0 || reader > 1) {
        if (size > 0) {
            out[0] = '\0';
        }
        return 0;
    }
    for (i = 0; i < 8; i++) {
        unsigned long long ticks = sBy8Ticks[i] - sBy8ReadTicks[reader][i];
        unsigned long long wait = sBy8WaitNs[i] - sBy8ReadWait[reader][i];
        frames[i] = sBy8Frames[i] - sBy8ReadFrames[reader][i];
        audited += sBy8Audited[i] - sBy8ReadAudited[reader][i];
        ms[i] = frames[i] ? ((double) ticks * perTick - (double) wait / 1e6) / frames[i] : 0.0;
        sBy8ReadTicks[reader][i] = sBy8Ticks[i];
        sBy8ReadWait[reader][i] = sBy8WaitNs[i];
        sBy8ReadFrames[reader][i] = sBy8Frames[i];
        sBy8ReadAudited[reader][i] = sBy8Audited[i];
        total += frames[i];
        if (i != 0 && i != 4 && frames[i]) {
            others += ms[i];
            n++;
        }
    }
    if (total == 0 || size <= 0) {
        if (size > 0) {
            out[0] = '\0';
        }
        return 0;
    }
    others = n ? others / n : 0.0;
    at = plat_snprintf(out, size,
                       "walk by frame of 8 (ms a frame, waits for core 1 taken out; DKR_WALK_AUDIT %d): audited frame "
                       "(4) %.3f, timed frame (0) %.3f, the other six %.3f; each:",
                       (int) sWalkAudit, ms[4], ms[0], others);
    for (i = 0; i < 8 && at < size; i++) {
        at += plat_snprintf(out + at, size - at, " %.3f", ms[i]);
    }
    if (at < size) {
        at += plat_snprintf(out + at, size - at, "; %u of %u frames audited", (unsigned) audited, (unsigned) total);
    }
    return at < size ? at : size - 1;
}

/* A frame's start and end with DKR_WALK_BY8 on (out of line: the walk's hot code stays as it was). */
static COLD NOINLINE void by8_start(u32 frame) {
    if (sWalkBy8 == 2 && !sWalkAudit) {
        // Rule K6: one frame a race is audited with the switch off
        if (sBy8BreakLoads != gPortLevelLoads) {
            sBy8BreakLoads = gPortLevelLoads;
            sBy8BreakAt = frame + 240;
        }
        if (frame == sBy8BreakAt) {
            sAuditFrame = TRUE;
        }
    }
    plat_check_report("walk audit", sAuditFrame && !sWalkAudit);
    sBy8Bucket = frame % 8;
    sBy8Audited[sBy8Bucket] += (u32) (sAuditFrame != 0);
    sBy8Wait0 = gfx_split_walk_waited_ns();
    sBy8Start = plat_ticks();
}

static COLD NOINLINE void by8_end(void) {
    sBy8Ticks[sBy8Bucket] += plat_ticks() - sBy8Start;
    sBy8WaitNs[sBy8Bucket] += gfx_split_walk_waited_ns() - sBy8Wait0;
    sBy8Frames[sBy8Bucket]++;
    sBy8Start = 0;
}

/* At the start of a frame: whether it is timed per kind (while the profiler is on; on an Old 3DS, whose clock reads
 * are system calls, one frame in 8) and audited (one in 8 while the profiler or a test run is on). */
static void kind_frame_start(u32 frame) {
    s32 profiling = prof_enabled();
    sDrawKind = PORT_DRAW_OTHER;
    sDrawObj = PROF_OBJ_NONE;
    sMix.frames++;
    // (P93: no kind timing while the cache misses are counted by section: its clock reads use the caches too)
    sKindTimed = profiling && !gPortPmuTurns && (!plat_old_3ds() || frame % 8 == 0);
    sGpuKindMarks = gfxb_gpu_kinds_frame((int) frame);
    sAuditFrame = profiling && sWalkAudit && frame % 8 == 4;
    if (PLAT_DEBUG_TOOLS && UNLIKELY(sWalkBy8) && profiling) {
        by8_start(frame);
    } else {
        sBy8Start = 0;
    }
    if (sKindTimed) {
        sMix.timedFrames++;
        sKindStart = plat_ticks();
        sKindWaited = gfx_split_walk_waited_ns();
        sKindFrameStart = sKindStart;
        sKindFrameKinds = sKindFrameSound = sKindFrameWait = 0;
        if (sRdpNoSound) {
            // P72 B: from here to the frame's end the sound callbacks on this core are the walk's to take out. A
            // PC's cores aren't known (-1): there only the self-check counts them, to have something to add up.
            s32 core = plat_core_id();
            sKindSound = gProfSoundInWalkNs;
            gProfWalkCore = core >= 0 || sRdpSoundCheck ? core : PROF_WALK_IDLE;
        }
    }
    if (sAuditFrame) {
        sMix.auditedFrames++;
    }
}

static void kind_frame_end(void) {
    if (sKindTimed) {
        kind_switch(PORT_DRAW_OTHER);
        sKindTimed = FALSE;
        gProfWalkCore = PROF_WALK_IDLE;
        if (PLAT_DEBUG_TOOLS && UNLIKELY(sRdpSoundCheck)) {
            rdp_sound_check();
        }
    }
    if (UNLIKELY(sBy8Start != 0)) {
        by8_end();
    }
}

/* Draws the batch of transformed triangles. */
/* Whether a draw's order among the frame's other opaque draws doesn't matter (opaque, depth tested and written, not a
 * decal, not flat on the screen). */
static inline s32 opaque_sortable(const GfxDrawState *st) {
    return st->blend == GFX_BLEND_OPAQUE && st->depthTest && st->depthWrite && !st->decal && !st->flat;
}

/*
 * Opaque batch sorting (the brief's billboard and particle batching): batches drawn by the CPU
 * path whose order doesn't matter (opaque_sortable: alpha-tested tree billboards, solid particles, props) are held in
 * buckets by draw state and drawn as one draw per state when anything whose order does matter comes (a blended or
 * decal draw, a clear, a texture change, the frame's end). Blended particles keep their order.
 */
#define OPAQUE_BUCKETS 8
/* A bucket's arrays. P63 (DKR_SPLIT_REF): a full block is handed to the backend whole, by pointer, and the bucket takes
 * another from a pool (split_ref_handoff); with the switch off each bucket keeps its home block for good. */
typedef struct OpaqueBlock {
    GfxVertex verts[MAX_BATCH_VERTICES];
    u16 indices[MAX_BATCH_TRIANGLES * 3];
} OpaqueBlock;
typedef struct OpaqueBucket {
    GfxDrawState state;
    s32 numVerts, numTris;
    GfxVertex *verts; // == block->verts
    u16 *indices;     // == block->indices
    OpaqueBlock *block;
} OpaqueBucket;
static OpaqueBlock sOpaqueHome[OPAQUE_BUCKETS] __attribute__((aligned(32)));
#define OPAQUE_HOME(i) { .verts = sOpaqueHome[i].verts, .indices = sOpaqueHome[i].indices, .block = &sOpaqueHome[i] }
static OpaqueBucket sOpaque[OPAQUE_BUCKETS] = { OPAQUE_HOME(0), OPAQUE_HOME(1), OPAQUE_HOME(2), OPAQUE_HOME(3),
                                                OPAQUE_HOME(4), OPAQUE_HOME(5), OPAQUE_HOME(6), OPAQUE_HOME(7) };
static s32 sOpaqueCount;
static u32 sOpaqueStats[2]; // Batches held, draws made

/*
 * DKR_NATIVE_REMOTE (1 or 3; off by default since Old 3DS bench run 45): the buckets live on the two-core renderer's
 * backend thread. The walk queues what it would have put in them (a CPU batch held, a native draw's inputs: its
 * vertices, matrix and tables) and each flush, in order with its draws, and the backend runs the same bucket code on
 * them, so the frame's draws are the same ones; a native draw's vertex maths (the transform, the screen edges, the back
 * faces and the corners, about half of the walk's time) then runs on the system core instead of the busy game core.
 * sRemote is set at a frame's start only, with the queue drained, so one thread at a time runs the bucket code; the
 * walk's sOpaquePending then only says something was queued since the last flush, the buckets' own being sEngPending.
 */
static s32 sRemote;
static s32 sNativeRemote; // DKR_NATIVE_REMOTE (read_switches): 1 opaque draws, 3 also those whose order matters
static u32 sNativeCopies; // Shared tables remade beside the old (profiler log)
static u32 sNativeUnshares; // Drains for shared tables (profiler log)
static u32 sTrisSkipped, sTrisMissed; // Track batches not compared, and changes found that skipping would have missed
static s32 sWalkBackface; // P61 W1 DKR_WALK_BACKFACE (read_switches): the triangle loop reads mesh->backface
static s32 sNMatRetry = 1; // DKR_NMAT_RETRY (read_switches; nmat_capture)
static s32 sNMatDropCheck; // DKR_NMAT_DROPPED_CHECK (read_switches): 2 leaves a capture unrun once a race (nmat_capture)
static u32 sNMatDropBreakEpoch = ~0u;
static s32 sNmatOnce;     // P61 W2 DKR_NMAT_ONCE: a material's textures checked once a frame (nmat_textures_ok)
static s32 sNmatOnceCheck; // P61 W2 DKR_NMAT_ONCE_CHECK: 1 checks each skip the old way, 2 also frees textures mid-frame
static s32 sWalkPld;      // P61 W3 DKR_WALK_PLD: prefetches, bits: 1 vertex loop, 2 triangle loop, 4 next texture entry
static s32 sWalkPrefetch; // DKR_WALK_PREFETCH (read_switches): native_record starts loading the next record's data
static s32 sEngPending;
static u32 sEngStats[2];  // sOpaqueStats of the backend's
#define ENG_PENDING (*(sRemote ? &sEngPending : &sOpaquePending))

/* P60 D: opaque sprite points (sprite_point_try) held by state the same way, while the buckets are the walk's
 * (DKR_NATIVE_REMOTE 0); drawn with the triangle buckets. */
#define OPAQUE_PT_BUCKETS 4
#define OPAQUE_PT_POINTS 64
typedef struct OpaquePtBucket {
    GfxDrawState state;
    s32 numPoints;
    GfxSpritePoint pts[OPAQUE_PT_POINTS];
} OpaquePtBucket;
static OpaquePtBucket sOpaquePt[OPAQUE_PT_BUCKETS];
static s32 sOpaquePtCount;
/*
 * P63 DKR_SPLIT_REF (default off; proposals/3ds-old3ds-bucket-handoff-plan.md, scope A): with the buckets on the walk
 * (sRemote off) every bucket draw was copied into the split ring on the game core, the Old 3DS's limiting one ("split
 * copy" 1.44 ms a frame in run 50's walk steps rows). The backend only reads the arrays inside gfxb_draw_indexed, so
 * the bucket's block is handed over by pointer (OP_INDEXED_REF) and the bucket takes a free block from a pool: the 8
 * home blocks plus DKR_SPLIT_REF_BLOCKS more (default 16, ~29 KB each, allocated when the switch is first on). Handed
 * blocks wait in a FIFO (the queue is drawn in order) with their ticket, and come back to the free list (LIFO: the
 * warmest first) once the backend has drawn them. No free block: the bucket is copied as before (exact, slower).
 * Same draws, same order, same bytes. The CPU batch (flush_cpu_batch) keeps the copy: its array is reused at once.
 * DKR_SPLIT_REF_CHECK (test builds, implies the switch): 1 queues a copy of each handed block that the backend compares
 * with the block before drawing it (chk cell "split ref"); 2 also fills each block with 0xA5 when it comes back;
 * 3 is mode 2 broken on purpose (rule K6): blocks come back one ticket early, before the backend has drawn them.
 */
#define SPLIT_REF_MAX_EXTRA 48
#define SPLIT_REF_FLIGHT 64 // A power of two, more than SPLIT_REF_MAX_EXTRA
static s32 sSplitRef;      // DKR_SPLIT_REF, with the pool made
static s32 sSplitRefCheck; // DKR_SPLIT_REF_CHECK
static s32 sSplitRefExtra; // Pool blocks besides the home ones: 0 not made yet, -1 no memory
static OpaqueBlock *sRefFree[SPLIT_REF_MAX_EXTRA];
static s32 sRefFreeCount;
static struct {
    OpaqueBlock *block;
    u32 ticket;
} sRefFlight[SPLIT_REF_FLIGHT];
static u32 sRefFlightHead, sRefFlightTail; // Handed over so far, and back so far (they wrap together)
static u32 sRefStats[3];                   // Buckets handed over, copied for want of a free block, their vertices
static u32 sRefLoggedFrame, sRefDifferSeen;

/* Makes the pool the first time the switch is on: FALSE (and the switch stays off) without the memory. */
static COLD s32 split_ref_pool(void) {
    u8 *mem;
    s32 n, i;
    if (sSplitRefExtra != 0) {
        return sSplitRefExtra > 0;
    }
    n = plat_switch("DKR_SPLIT_REF_BLOCKS", 16);
    n = n < 1 ? 1 : n > SPLIT_REF_MAX_EXTRA ? SPLIT_REF_MAX_EXTRA : n;
    mem = (u8 *) plat_malloc((u32) n * sizeof(OpaqueBlock) + 32);
    if (mem == NULL) {
        plat_log("split ref: no memory for %d blocks, off", (int) n);
        sSplitRefExtra = -1;
        return FALSE;
    }
    mem = (u8 *) (((unsigned long) mem + 31) & ~31UL); // Never freed
    for (i = 0; i < n; i++) {
        sRefFree[i] = (OpaqueBlock *) mem + i;
    }
    sRefFreeCount = n;
    sSplitRefExtra = n;
    plat_log("split ref: %d blocks, %lu KB", (int) n, (unsigned long) (n * sizeof(OpaqueBlock) / 1024));
    return TRUE;
}

/* Blocks the backend has drawn go back on the free list. */
static inline void split_ref_reclaim(void) {
    // Mode 3 (rule K6's break): a block counts as drawn one ticket early.
    u32 early = sSplitRefCheck == 3;
    while (sRefFlightTail != sRefFlightHead) {
        u32 slot = sRefFlightTail % SPLIT_REF_FLIGHT;
        if (!gfx_split_ref_done(sRefFlight[slot].ticket - early)) {
            break;
        }
        if (sSplitRefCheck >= 2) {
            __builtin_memset(sRefFlight[slot].block, 0xA5, sizeof(OpaqueBlock)); // A late read now differs
        }
        sRefFree[sRefFreeCount++] = sRefFlight[slot].block;
        sRefFlightTail++;
    }
}

/* Draws the bucket by handing its block over: FALSE when it must be copied instead (nothing done). */
static NOINLINE s32 split_ref_handoff(OpaqueBucket *b) {
    unsigned int ticket;
    s32 made;
    split_ref_reclaim();
    sRefStats[2] += (u32) b->numVerts;
    if (sRefFreeCount == 0) {
        sRefStats[1]++;
        return FALSE;
    }
    made = gfx_split_draw_indexed_ref(&b->state, b->verts, b->numVerts, b->indices, b->numTris, sSplitRefCheck != 0,
                                      &ticket);
    if (made == SPLIT_REF_QUEUED) {
        OpaqueBlock *fresh = sRefFree[--sRefFreeCount];
        sRefFlight[sRefFlightHead % SPLIT_REF_FLIGHT].block = b->block;
        sRefFlight[sRefFlightHead % SPLIT_REF_FLIGHT].ticket = ticket;
        sRefFlightHead++;
        b->block = fresh;
        b->verts = fresh->verts;
        b->indices = fresh->indices;
        sRefStats[0]++;
    }
    return made != SPLIT_REF_NOT_QUEUED;
}

/* Each frame with the switch on: the self-check's result for the race's checks, and the log every 600 frames. */
static COLD void split_ref_frame(s32 frame) {
    unsigned int compared, differ;
    gfx_split_ref_counts(&compared, &differ);
    if (sSplitRefCheck) {
        plat_check_report("split ref", differ != sRefDifferSeen);
        if (differ != 0 && sRefDifferSeen == 0) {
            plat_log("split ref: first difference by frame %d (a block changed before the backend drew it)", (int) frame);
        }
        sRefDifferSeen = differ;
    }
    if ((u32) frame - sRefLoggedFrame >= 600) {
        sRefLoggedFrame = (u32) frame;
        plat_log("split ref: %lu handed over, %lu fallbacks (%lu vertices a draw), %u compared, %u differ",
                 (unsigned long) sRefStats[0], (unsigned long) sRefStats[1],
                 (unsigned long) (sRefStats[2] / (sRefStats[0] + sRefStats[1] + 1)), compared, differ);
    }
}

static void opaque_draw(OpaqueBucket *b) {
    if (b->numTris == 0) {
        return;
    }

    if (sRemote) {
        gfxb_draw_indexed(&b->state, b->verts, b->numVerts, b->indices, b->numTris); // On the backend thread
        sEngStats[1]++;
    } else {
        u32 ws = walk_step(WS_COPY);
        if (!sSplitRef || !split_ref_handoff(b)) {
            gfx_split_draw_indexed(&b->state, b->verts, b->numVerts, b->indices, b->numTris);
        }
        walk_step(ws);
        prof_count(PROF_DRAWS, 1);
        sOpaqueStats[1]++;
    }
    b->numVerts = 0;
    b->numTris = 0;
}

/* Draws the buckets (by whichever thread has them). */
static HOT void opaque_flush_now(void) {
    s32 i;
    u32 part = sRemote ? 0 : walk_switch(WALK_DRAWS), ws = sRemote ? 0 : walk_step(WS_FLUSH);
    ENG_PENDING = FALSE;
    for (i = 0; i < sOpaqueCount; i++) {
        opaque_draw(&sOpaque[i]);
    }
    sOpaqueCount = 0;
    if (!sRemote) {
        for (i = 0; i < sOpaquePtCount; i++) {
            OpaquePtBucket *b = &sOpaquePt[i];
            gfx_split_draw_sprites(&b->state, b->pts, b->numPoints);
            prof_count(PROF_DRAWS, 1);
            sOpaqueStats[1]++;
        }
        sOpaquePtCount = 0;
    }
    if (!sRemote) {
        walk_switch(part);
        walk_step(ws);
    }
}

/* A queued call (gfx_split_call_reserve), or one made here when it can't be queued: payload bytes for fn. */
static void (*sRemoteNowFn)(void *);
static u8 *sRemoteScratch;
static u32 sRemoteScratchBytes;
static void *remote_begin(void (*fn)(void *), u32 bytes) {
    void *p = gfx_split_call_reserve(fn, bytes);
    if (p != NULL) {
        return p;
    }
    // Too big for the queue: made here once the backend has caught up (it then waits, so the buckets are free).
    gfx_split_drain();
    if (bytes > sRemoteScratchBytes) {
        plat_free(sRemoteScratch);
        sRemoteScratch = (u8 *) plat_malloc(bytes);
        sRemoteScratchBytes = sRemoteScratch != NULL ? bytes : 0;
        if (sRemoteScratch == NULL) {
            plat_log("native remote: no memory for a %lu byte call", (unsigned long) bytes);
            return NULL;
        }
    }
    sRemoteNowFn = fn;
    return sRemoteScratch;
}

static void remote_end(void *p) {
    if (sRemoteNowFn != NULL) {
        void (*fn)(void *) = sRemoteNowFn;
        sRemoteNowFn = NULL;
        fn(p);
    } else {
        gfx_split_call_commit(p);
    }
}

static void opaque_flush_call(void *p) {
    (void) p;
    if (sEngPending) {
        opaque_flush_now();
    }
}

/* The walk's flush (OPAQUE_FLUSH): queued when the buckets are the backend's. */
static HOT void opaque_flush(void) {
    if (sRemote) {
        void *p = remote_begin(opaque_flush_call, 0);
        sOpaquePending = FALSE;
        if (p != NULL) {
            remote_end(p);
        }
        return;
    }
    opaque_flush_now();
}

static s32 sOpaqueSortSwitch = 1; // DKR_OPAQUE_SORT (0 for the bench's old renderer row)

/* Adds a batch to the bucket of its state (by whichever thread has the buckets). */
static HOT void opaque_append(const GfxDrawState *st, const GfxVertex *verts, s32 numVerts, const u16 *indices,
                          s32 numTris) {
    OpaqueBucket *b = NULL;
    s32 i, k;
    for (i = 0; i < sOpaqueCount; i++) {
        if (sOpaque[i].state.textures[0] == st->textures[0] && draw_states_equal(&sOpaque[i].state, st)) {
            b = &sOpaque[i];
            break;
        }
    }
    if (b != NULL && (b->numVerts + numVerts > MAX_BATCH_VERTICES || b->numTris + numTris > MAX_BATCH_TRIANGLES)) {
        opaque_draw(b);
    }
    if (b == NULL) {
        if (sOpaqueCount == OPAQUE_BUCKETS) {
            opaque_flush_now();
        }
        b = &sOpaque[sOpaqueCount++];
        b->state = *st;
        b->numVerts = 0;
        b->numTris = 0;
    }
    __builtin_memcpy(&b->verts[b->numVerts], verts, numVerts * sizeof(GfxVertex));
    for (k = 0; k < numTris * 3; k++) {
        b->indices[b->numTris * 3 + k] = (u16) (indices[k] + b->numVerts);
    }
    b->numVerts += numVerts;
    b->numTris += numTris;
    ENG_PENDING = TRUE;
}

/* A held batch on the backend thread: its state, counts, vertices and indices. */
typedef struct OpaqueAppendCall {
    GfxDrawState state;
    s32 numVerts, numTris;
} OpaqueAppendCall;

static void opaque_append_call(void *p) {
    OpaqueAppendCall *c = (OpaqueAppendCall *) p;
    const GfxVertex *verts = (const GfxVertex *) ((u8 *) p + ((sizeof(OpaqueAppendCall) + 7) & ~7u));
    opaque_append(&c->state, verts, c->numVerts, (const u16 *) (verts + c->numVerts), c->numTris);
}

/* Holds the CPU batch in a bucket; FALSE if it is to be drawn now. */
static s32 opaque_hold(void) {
    if (!sOpaqueSortSwitch || !opaque_sortable(&sBatchState) || sDrawKind == PORT_DRAW_SKY || REF_ACTIVE() || UNLIKELY(sTracing) ||
        UNLIKELY(sGxWater & (sGxWaterFx != 0)) || // (Graphics upgrades: water's extra passes follow its own draw)
        (sBatchState.textures[0] != NULL && sBatchState.textures[0]->atlas)) {
        return FALSE;
    }
    if (sRemote) {
        u32 head = (sizeof(OpaqueAppendCall) + 7) & ~7u, vertBytes = sBatchVertices * sizeof(GfxVertex);
        u8 *p = (u8 *) remote_begin(opaque_append_call, head + vertBytes + sBatchCount * 3 * sizeof(u16));
        if (p != NULL) {
            OpaqueAppendCall *c = (OpaqueAppendCall *) p;
            c->state = sBatchState;
            c->numVerts = sBatchVertices;
            c->numTris = sBatchCount;
            __builtin_memcpy(p + head, sBatchVerts, vertBytes);
            __builtin_memcpy(p + head + vertBytes, sBatchIndices, sBatchCount * 3 * sizeof(u16));
            remote_end(p);
        }
        sOpaquePending = TRUE;
    } else {
        opaque_append(&sBatchState, sBatchVerts, sBatchVertices, sBatchIndices, sBatchCount);
    }
    sOpaqueStats[0]++;
    return TRUE;
}

/* Whether a native draw of this state can write its triangles straight into a bucket: the
 * conditions under which opaque_hold would have taken its batch. */
static inline s32 opaque_direct_ok(const GfxDrawState *st) {
    return sOpaqueSortSwitch && opaque_sortable(st) && sDrawKind != PORT_DRAW_SKY && !REF_ACTIVE() &&
           !UNLIKELY(sTracing) && (st->textures[0] == NULL || !st->textures[0]->atlas) &&
           !UNLIKELY(sGxBigOn); // (gx_big.inc reads every batch as the walk's batch holds it)
}

/* The bucket of this state (made if need be), for a native draw writing into it directly. */
static OpaqueBucket *opaque_bucket_find(const GfxDrawState *st) {
    OpaqueBucket *b;
    s32 i;
    for (i = 0; i < sOpaqueCount; i++) {
        if (sOpaque[i].state.textures[0] == st->textures[0] && draw_states_equal(&sOpaque[i].state, st)) {
            return &sOpaque[i];
        }
    }
    if (sOpaqueCount == OPAQUE_BUCKETS) {
        opaque_flush_now();
    }
    b = &sOpaque[sOpaqueCount++];
    b->state = *st;
    b->numVerts = 0;
    b->numTris = 0;
    return b;
}

/* The sprite table batch (sprite_table_try): one backend call, in the same place in the order of draws. */
static NOINLINE void flush_table_batch(void) {
    u32 part = walk_switch(WALK_DRAWS);
    OPAQUE_FLUSH();
    gfx_split_draw_sprite_table(&sBatchState, sTabGroups, sTabGroupCount, sTabFogMul, sTabFogOffset, sTabVerts,
                                sTabVertCount);
    prof_count(PROF_TRIANGLES, sBatchCount);
    prof_count(PROF_DRAWS, 1);
    sMix.kinds[sDrawKind].draws++;
    sMix.kinds[sDrawKind].tris += sBatchCount;
    sTabStats[1]++;
    walk_switch(part);
    sBatchCount = 0;
    sBatchVertices = 0;
    sBatchTable = FALSE;
    sTabVertCount = 0;
    sTabGroupCount = 0;
    sBatchGeneration++;
}

/* The batch of sprite points (sprite_point_try): one backend call, in the same place in the order of draws. */
static NOINLINE void flush_point_batch(void) {
    u32 part = walk_switch(WALK_DRAWS);
    OPAQUE_FLUSH();
    gfx_split_draw_sprites(&sBatchState, sPtBatch, sBatchCount / 2);
    prof_count(PROF_TRIANGLES, sBatchCount);
    prof_count(PROF_DRAWS, 1);
    sMix.kinds[sDrawKind].draws++;
    sMix.kinds[sDrawKind].tris += sBatchCount;
    sSprStats[2]++;
    walk_switch(part);
    sBatchCount = 0;
    sBatchVertices = 0;
    sBatchPoints = FALSE;
    sBatchGeneration++;
}

static u32 sCpuFlushes; // CPU batches drawn (or held): DKR_SPRITE_RUN_CHECK's test that none was in its compare

static NOINLINE HOT void flush_cpu_batch(void) {
    if (sBatchCount > 0) {
        u32 part;
        sCpuFlushes++;
        if (sBatchPoints) {
            flush_point_batch();
            return;
        }
        if (sBatchTable) {
            flush_table_batch();
            return;
        }
        if (sBatchState.textures[0] != NULL && sBatchState.textures[0]->atlas) {
            atlas_upload(sBatchState.textures[0]);
        }
        if (UNLIKELY(sTracing)) {
            trace_batch();
        }
        part = walk_switch(WALK_DRAWS);
        if (UNLIKELY(sGxBigOn) && gx_big_batch()) {
            walk_switch(part); // (gx_big.inc: one of the game's round shadows, left out for a sun shadow)
            sBatchCount = 0;
            sBatchVertices = 0;
            sBatchGeneration++;
            return;
        }
        if (opaque_hold()) {
            prof_count(PROF_TRIANGLES, sBatchCount);
            sMix.kinds[sDrawKind].tris += sBatchCount;
            walk_switch(part);
            sBatchCount = 0;
            sBatchVertices = 0;
            sBatchGeneration++;
            return;
        }
        OPAQUE_FLUSH();
        u32 ws = walk_step(WS_COPY);
        gfx_split_draw_indexed(&sBatchState, sBatchVerts, sBatchVertices, sBatchIndices, sBatchCount);
        walk_step(ws);
        prof_count(PROF_TRIANGLES, sBatchCount);
        prof_count(PROF_DRAWS, 1);
        sMix.kinds[sDrawKind].draws++;
        sMix.kinds[sDrawKind].tris += sBatchCount;
        REF_CALL(refb_draw_indexed(&sBatchState, sBatchVerts, sBatchVertices, sBatchIndices, sBatchCount));
        if (UNLIKELY(sGxWater) && sGxWaterFx) {
            gx_water_passes(); // Graphics upgrades (gx_fx.inc): reflections, shader water
        }
        walk_switch(part);
        sBatchCount = 0;
        sBatchVertices = 0;
        sBatchGeneration++;
    }
}

/* Draws whichever batch holds triangles. */
static inline void flush_batch(void) {
    if (sMeshPartCount > 0) {
        flush_mesh_batch();
    }
    if (sModelCount > 0) {
        flush_model_batch();
    }
    flush_cpu_batch();
}

static NOINLINE void flush_batch_for_atlas(void) {
    flush_batch();
}

/* Whether the batch has room for one more triangle with up to three new vertices. */
static inline s32 batch_has_room(void) {
    return sBatchCount < MAX_BATCH_TRIANGLES && sBatchVertices + 3 <= MAX_BATCH_VERTICES;
}

/* Makes the batch one of this state with room for the triangles and vertices, flushing it first if it is full or of
 * another state. */
static HOT void batch_reserve(const GfxDrawState *state, s32 triangles, s32 vertices) {
    if (UNLIKELY(sBatchPoints | sBatchTable)) {
        flush_batch(); // Triangles never join a batch of sprite points or a sprite table
    }
    if (sModelCount > 0 || sMeshPartCount > 0) {
        flush_mesh_batch();
        flush_model_batch();
    }
    if (sBatchCount > 0 && (sBatchCount + triangles > MAX_BATCH_TRIANGLES ||
                            sBatchVertices + vertices > MAX_BATCH_VERTICES || !draw_states_equal(state, &sBatchState))) {
        BC(bc_break(&sBatchState, state, sBatchCount + triangles > MAX_BATCH_TRIANGLES ||
                                             sBatchVertices + vertices > MAX_BATCH_VERTICES));
        flush_batch();
    }
    if (sBatchCount == 0) {
        sBatchState = *state;
    }
}

/* Starts a triangle in the batch of this state (see batch_reserve). Returns where its three indices go; the vertices
 * come from batch_vertex. */
static u16 *batch_triangle(const GfxDrawState *state) {
    batch_reserve(state, 1, 3);
    return &sBatchIndices[sBatchCount++ * 3];
}

/* Adds a vertex to the batch (which must have room) and returns its index. */
static inline u16 batch_vertex(GfxVertex **out) {
    *out = &sBatchVerts[sBatchVertices];
    return (u16) sBatchVertices++;
}

/******************************** RSP ********************************/

/* Kept a loop (not unrolled into 8 copies) so that it takes a few cache lines: it runs between draws. */
static NOINLINE HOT void load_matrix(const Mtx *mtx, s32 index) {
    const s32 *m = (const s32 *) mtx;
    float *out = &g.matrices[index][0][0];
    s32 k;
    sMtxGen++; // (P55 S4 stage 2's key)
#pragma GCC unroll 1
    for (k = 0; k < 8; k++) {
        s32 intPart = m[k];
        s32 fracPart = m[8 + k];
        s32 a = (intPart & 0xFFFF0000) | ((fracPart >> 16) & 0xFFFF);
        s32 b = ((intPart << 16) & 0xFFFF0000) | (fracPart & 0xFFFF);
        out[2 * k] = a * (1.0f / 65536.0f);
        out[2 * k + 1] = b * (1.0f / 65536.0f);
    }
}

/* Fog, as the RSP computes it from the normalised depth. fogMul and fogOffset are g's (exact as floats). */
static inline u8 fog_factor(const RspVertex *v, float fogMul, float fogOffset) {
    float w = (v->w != 0.0f) ? v->w : 0.0001f;
    // Clamp before converting: out of range float to int conversions differ between CPUs.
    float fog = (v->z / w) * fogMul + fogOffset;
    return (fog < 0.0f) ? 0 : (fog > 255.0f) ? 255 : (u8) fog;
}

static void vertex_fog(RspVertex *v) {
    v->fog = fog_factor(v, g.fogMul, g.fogOffset);
}

#if defined(__arm__) && defined(__VFP_FP__) && !defined(__SOFTFP__)
/*
 * The vertex transform with the VFP's short vectors (roadmap P27, DKR_VFP_VECTORS=1): the ARM11's VFP runs one
 * instruction over 4 registers when the FPSCR's vector length is 4, so each vertex takes 4 arithmetic instructions
 * instead of 16. A vector instruction treats a source register in s0-s7 as a scalar, so the matrix's rows sit in
 * s8-s23 as vectors, the vertex's x, y and z in s0-s2 and the result in s24-s27. The sums are made in the same order
 * as the C loop's, and the VFP's multiply-accumulate rounds the product before adding, as a separate multiply and add
 * do, so the results are bit-identical. The compiler doesn't know about the vector length, so it is set and put back
 * within the one asm statement, which uses no other floating point instructions while it is set (an instruction
 * writing s0-s7 stays scalar). Only x, y, z and w are written; load_vertices does the rest.
 */
#define HAVE_VFP_VECTORS 1
static void transform_vertices_vfp(const Vertex *src, s32 count, RspVertex *dst, float (*m)[4]) {
    u32 savedFpscr, x, y, z;
    __asm__ volatile("vldmia %[m], {s8-s23}\n\t"
                     "vmrs %[saved], fpscr\n\t"
                     "bic %[x], %[saved], #0x00370000\n\t" // LEN (bits 16-18) and STRIDE (20-21)
                     "orr %[x], %[x], #0x00030000\n\t"     // LEN = 4, STRIDE = 1
                     "vmsr fpscr, %[x]\n"
                     "1:\n\t"
                     "ldrsh %[x], [%[src]]\n\t"
                     "ldrsh %[y], [%[src], #2]\n\t"
                     "ldrsh %[z], [%[src], #4]\n\t"
                     "add %[src], %[src], %[srcSize]\n\t"
                     "vmov s0, %[x]\n\t"
                     "vmov s1, %[y]\n\t"
                     "vmov s2, %[z]\n\t"
                     "vcvt.f32.s32 s0, s0\n\t"
                     "vcvt.f32.s32 s1, s1\n\t"
                     "vcvt.f32.s32 s2, s2\n\t"
                     "vmul.f32 s24, s8, s0\n\t"  // s24-s27 = row 0 * x
                     "vmla.f32 s24, s12, s1\n\t" // += row 1 * y
                     "vmla.f32 s24, s16, s2\n\t" // += row 2 * z
                     "vadd.f32 s24, s24, s20\n\t" // += row 3
                     "vstmia %[dst], {s24-s27}\n\t"
                     "add %[dst], %[dst], %[dstSize]\n\t"
                     "subs %[count], %[count], #1\n\t"
                     "bne 1b\n\t"
                     "vmsr fpscr, %[saved]"
                     : [src] "+r"(src), [dst] "+r"(dst), [count] "+r"(count), [saved] "=&r"(savedFpscr), [x] "=&r"(x),
                       [y] "=&r"(y), [z] "=&r"(z)
                     : [m] "r"(m), [srcSize] "I"(sizeof(Vertex)), [dstSize] "I"(sizeof(RspVertex))
                     : "d0", "d1", "d4", "d5", "d6", "d7", "d8", "d9", "d10", "d11", "d12", "d13", "cc", "memory");
}

/* P61 W3 (a) (DKR_WALK_PLD bit 1): the same loop with a PLD at its top for the vertices two lines ahead (10 bytes
 * each: one PLD a vertex keeps the loads ahead of the loop). A copy of the asm, not a branch inside it. */
static void transform_vertices_vfp_pld(const Vertex *src, s32 count, RspVertex *dst, float (*m)[4]) {
    u32 savedFpscr, x, y, z;
    __asm__ volatile("vldmia %[m], {s8-s23}\n\t"
                     "vmrs %[saved], fpscr\n\t"
                     "bic %[x], %[saved], #0x00370000\n\t" // LEN (bits 16-18) and STRIDE (20-21)
                     "orr %[x], %[x], #0x00030000\n\t"     // LEN = 4, STRIDE = 1
                     "vmsr fpscr, %[x]\n"
                     "1:\n\t"
                     "pld [%[src], #64]\n\t"
                     "ldrsh %[x], [%[src]]\n\t"
                     "ldrsh %[y], [%[src], #2]\n\t"
                     "ldrsh %[z], [%[src], #4]\n\t"
                     "add %[src], %[src], %[srcSize]\n\t"
                     "vmov s0, %[x]\n\t"
                     "vmov s1, %[y]\n\t"
                     "vmov s2, %[z]\n\t"
                     "vcvt.f32.s32 s0, s0\n\t"
                     "vcvt.f32.s32 s1, s1\n\t"
                     "vcvt.f32.s32 s2, s2\n\t"
                     "vmul.f32 s24, s8, s0\n\t"  // s24-s27 = row 0 * x
                     "vmla.f32 s24, s12, s1\n\t" // += row 1 * y
                     "vmla.f32 s24, s16, s2\n\t" // += row 2 * z
                     "vadd.f32 s24, s24, s20\n\t" // += row 3
                     "vstmia %[dst], {s24-s27}\n\t"
                     "add %[dst], %[dst], %[dstSize]\n\t"
                     "subs %[count], %[count], #1\n\t"
                     "bne 1b\n\t"
                     "vmsr fpscr, %[saved]"
                     : [src] "+r"(src), [dst] "+r"(dst), [count] "+r"(count), [saved] "=&r"(savedFpscr), [x] "=&r"(x),
                       [y] "=&r"(y), [z] "=&r"(z)
                     : [m] "r"(m), [srcSize] "I"(sizeof(Vertex)), [dstSize] "I"(sizeof(RspVertex))
                     : "d0", "d1", "d4", "d5", "d6", "d7", "d8", "d9", "d10", "d11", "d12", "d13", "cc", "memory");
}
#endif

static s32 sVfpVectors; // DKR_VFP_VECTORS: transform vertices with the VFP's short vectors (P27)
static s32 sVertexAsm;  // DKR_VERTEX_ASM (P60 B): native_record's vertex passes as one assembly loop (gfx_vertex_asm.h)
static s32 sVertexAsmCheck; // DKR_VERTEX_ASM_CHECK: the C passes run too and are compared (vertex_asm_check)
/*
 * P60 C (proposals/3ds-native-arm-pica-candidates.md): DKR_FOG_SKIP=1 (default 0) works out a fogged vertex's fog
 * factor (fog_factor, a divide each) only where it is read: the draw's combiner reads the shade alpha
 * (combiner_shade_alpha), or the backend fogs per vertex (DKR_VERTEX_FOG). Elsewhere the vertex keeps its own alpha,
 * which nothing reads, so frames are identical (CI's fog skip check races the host both ways). Vertices loaded into
 * the RSP's slots under a combiner that doesn't read it get their factor late if a draw that does reads them
 * (fog_late_vertices). sFogSkipped counts the factors left out, logged every 600 frames while the switch is on.
 */
static s32 sFogSkip;
/* Review E (finding 4): the record replays (native_record_slots / _append and their R2 twins) draw with the material's
 * state, not the walk's, as the material's own commands didn't run: the fog skip's test then reads the material's
 * combiner (mat->shadeAlpha) for the time of the draw, not the last combiner the walk set. DKR_FOG_MAT=0: the old way. */
static s32 sFogMat;
static u32 sFogMatReplays, sFogMatDiffer, sFogMatReads; // Fogged record replays; the walk's combiner flag not the
                                                        // material's; the material's combiner reads the shade alpha
static inline void fog_mat_count(const u8 matShadeAlpha, s32 fog) {
    if (fog) {
        sFogMatReplays++;
        sFogMatDiffer += g.combinerShadeAlpha != matShadeAlpha;
        sFogMatReads += matShadeAlpha != 0;
    }
}
static u32 sFogSkipped, sFogWorked;

/* P60 C: whether fogged vertices drawn with a combiner (shadeAlpha: combiner_shade_alpha's answer) need their fog
 * factor; counts n vertices one way or the other. */
static inline s32 fog_needed(s32 shadeAlpha, s32 n) {
    if (!sFogSkip || shadeAlpha) {
        sFogWorked += (u32) n;
        return TRUE;
    }
    sFogSkipped += (u32) n;
    return FALSE;
}
static s32 sWalkLean;   // DKR_WALK_LEAN: the walk's shortcuts (see read_switches)
static s32 sBoxCheck;   // DKR_BOX_CHECK (PC), see box_check
static s32 sNativeRecords; // DKR_NATIVE_RECORDS (R2): sprite, billboard and flat records drawn without the vertex slots
static s32 sWalkReject; // DKR_WALK_REJECT: a triangle command wholly off the screen is dropped before its set-up
static u32 sWalkRejected, sWalkRejectedTris; // Commands and triangles dropped so (profiler)
static s32 sNativeTrackSwitch; // DKR_NATIVE_TRACK (NR4), see native_track
static s32 sTrackNmatCheck;    // DKR_TRACK_NMAT_CHECK (P79 L1, test builds): 1 the self-check, 2 broken on purpose (K6)
static u32 sTrackNmatStats[5]; // L1: drawn by material, drawn as records (not from the GPU copy), dropped, checked, wrong
static s32 sWaveSwitch;        // DKR_WAVE_SHADER (P65 rank 3), see native_wave
static s32 sWaterCheck;        // DKR_WATER_KIT_CHECK (gfx_water_kit.inc)
static s32 sBoxScreen;         // DKR_BOX_SCREEN: 1 opaque track, 2 see-through (track_box_off_screen)
static s32 sBoxScreenCheck;    // DKR_BOX_SCREEN_CHECK
static s32 sTrackKitCheck;     // DKR_TRACK_KIT_CHECK (gfx_track_kit.inc)
static s32 sKitCore1, sKitCore1Check; // DKR_KIT_CORE1 (bits: 1 water, 2 track) and its _CHECK (gfx_core1_kit.inc)
static s32 sWaveCheck;         // DKR_WAVE_SHADER_CHECK: 1 compares the wave meshes with the game's sums, 2 breaks it (K6)
static s32 sTrackBakeSwitch;  // DKR_TRACK_BAKE (P55 S1), see track_bake
static s32 sTrackBakeCheck;   // DKR_TRACK_BAKE_CHECK: 1 the self-check, 2 the check broken on purpose (rule K6)
static s32 sNativeGpuSwitch;   // DKR_NATIVE_GPU (core balance 2b-B): native kart (1) and object (2) draws, GPU maths
static u32 sNGpuStats[3];      // native_gpu_draw's draws by the GPU, left out, left to the CPU
static s32 sGpuLeftovers;      // DKR_GPU_LEFTOVERS (P79 L4, bits): 1 sky, 2 dynamic see-through, 4 dynamic effects, 8 shadows
static s32 sGpuLeftoversCheck; // DKR_GPU_LEFTOVERS_CHECK (test builds): 1 the corner check, 2 broken on purpose (K6)
static u32 sGpuLeftStats[4][3]; // L4 by bit: drawn by the GPU, left out, left to the CPU
static u32 sGpuLeftChecks[2];  // L4 check: draws compared, wrong
static s32 sFxJoin;            // DKR_FX_JOIN (P93): effect records the GPU draws join their neighbours' draw
static s32 sFxJoinCheck;       // DKR_FX_JOIN_CHECK (test builds): 1 the record check, 2 broken on purpose (K6)
static u32 sFxJoinStats[6];    // records joined, draws started, records with their alpha folded, checked, wrong
static s32 sKartCounts;        // DKR_KART_COUNTS (P65 rank 2): the native kart batches counted (kart_count)
static s32 sKartBatch;         // DKR_KART_BATCH (P68): 1 same-material runs as one draw, 2 slim records (native_gpu_run)
static s32 sKartBatchCheck;    // DKR_KART_BATCH_CHECK (test builds): 1 the check, 2-4 broken on purpose (rule K6)
static u32 sKartRunStats[4];   // Runs of 2+ records made, records merged into them, runs left (box past the band), slim
static s32 sKartResident;      // DKR_KART_RESIDENT (P68 step 4): unchanged kart pieces drawn from meshes kept on the GPU
static s32 sKartResidentCheck; // DKR_KART_RESIDENT_CHECK (test builds): 1 the check, 2 and 3 broken on purpose (K6)
static u32 sKartResStats[6];   // Records drawn from kept meshes, meshes made, dropped (changed), no slot, check runs, wrong
static s32 sKartStamp;         // DKR_KART_STAMP (P72 A): records stamped by the game (port_drawtag.h) skip the compare
static s32 sKartStampCheck;    // DKR_KART_STAMP_CHECK (test builds): 1 the check, 2 broken on purpose (K6)
/* P72 A's counts, racer records (and their triangles) through kart_res_look since the last log line: stamped unchanged
 * with a kept mesh (no vertex read), stamped unchanged without one (kept now), a new stamp but the same vertices (the
 * compare), changed, no stamp; then the check's runs and wrongs. */
enum { KST_HIT, KST_KEEP, KST_SAME, KST_CHANGED, KST_NONE, KST_KINDS };
static u32 sKartStampRecs[KST_KINDS], sKartStampTris[KST_KINDS], sKartStampChecks, sKartStampWrong;
static u32 sKartStampCheckShown, sKartStampLate, sKartStampUnknown;
static u32 sKartStampBreakEpoch = ~0u; // DKR_KART_STAMP_CHECK 2 breaks once a race (plat_checks_epoch; its own)
static void kart_stamp_log(void);
static void kart_res_drop_all(void);
static s32 sKartKit;           // DKR_KART_KIT (P77): racers' opaque passes as one record, drawn from kept slots
static s32 sKartKitCheck;      // DKR_KART_KIT_CHECK (test builds): 1 the check, 2 broken on purpose (K6), 3 K5's break,
                               // 4 a game write acted out during a compare (K6 for DKR_KIT_CHECK_LATE)
static s32 sKitCheckLate = 1;  // DKR_KIT_CHECK_LATE (test builds): a kart shaded during its compare is left out
static s32 sKitFast;           // DKR_KIT_FAST (P91): bit 0 the slot's box in registers, bit 1 the batches' look kept
static s32 sKitFastCheck;      // DKR_KIT_FAST_CHECK (test builds): 1 both against the old way, 2 broken on purpose (K6)
// P91: what a kit plan's kept look must hear of. A batch's tables changed or its triangles reported changed by the game
// (native_kit_changed): that batch's bit in its plan's sKitDirty; tables that more than one batch holds: sNativeKitGen,
// which has every plan look at all its batches again.
#define NATIVE_KIT_PLANS 24
#define NATIVE_KIT_SHARED 0xFF
static u32 sNativeKitGen;
static u64 sKitDirty[NATIVE_KIT_PLANS];
static s32 sKartChunk;         // DKR_KART_CHUNK (P84 s7 #2): a kit kart's draws as one call (gfxb_draw_kart)
static s32 sKartOneProg;       // DKR_KART_ONE_PROG (P84 s7 #2): a two-matrix kart's batches all by the two-matrix program
static s32 sKartPage;          // DKR_KART_PAGE (P86): a kit kart's textures in one page: 1 a draw a run and cull
                               // group, 2 a draw a run
static s32 sKartPageCheck;     // DKR_KART_PAGE_CHECK (test builds): 1 the check, 2 broken on purpose (K6)
static s32 sKartPageMips = 1;  // DKR_KART_PAGE_MIPS: the page has its first smaller level
u32 gPortKitPageLoad[2];       // The page failure counters at the last switch read (port_autorun.c's problem text)
static s32 sKitPageAsync;      // DKR_KIT_PAGE_ASYNC: a page's memory taken and given back on the backend's thread
static s32 sKartPageKeep;      // DKR_KART_PAGE_KEEP: a page's texels are kept after its upload (the PC's renderer
                               // reads them)
static void kit_drop_all(void);
static void kit_page_retry(void);
static void kit_log(void);
static s32 sKartMtx2;          // DKR_KART_MTX2 (P68 step 5): two-load kart batches by the two-matrix shader
static s32 sKartMtx2Check;     // DKR_KART_MTX2_CHECK (test builds): 1 the check, 2 broken on purpose (K6)
static u32 sKartMtx2Stats[6];  // Drawn, left out, left to the CPU (box past the band), declined (lit, 60 Hz), checked, wrong
static u32 sKartResUsed;      // DKR_KART_RESIDENT slots handed out (in order; all are dropped together)
static u8 *sKartResPool;      // Their shadows (and the check's copies)
static u32 sKartResPoolUsed;
static void kart_counts_log(void);
static s32 sTrackMeshSwitch, sModelMeshSwitch; // DKR_TRACK_MESH (P31) and DKR_MODEL_MESH (P34), see mesh_triangles
// DKR_GPU_TRANSFORM_KINDS: the draw kinds (port_drawtag.h, a bitmask) whose vertex loads GPU vertex maths takes; the
// rest are transformed here as without it (a bench row put the racers' or the track's maths alone on the GPU, as a
// native renderer would do them).
static u32 sGpuKinds = 0xFFFF;
static s32 sCpuCullSwitch; // DKR_CPU_CULL (see sCpuCull)
/* Back faces culled here rather than by the GPU (DKR_CPU_CULL, on by default on an Old 3DS only), this frame: a
 * command's double sided triangles no longer split its draw from the one sided ones (about one draw in eight), and
 * back faces cost no vertices, indices or GPU time. Off for 3D (stereo) frames, whose eye offset the test leaves out,
 * and for the host's clipping sweep, which looks at back faces. */
static s32 sCpuCull;
/* In 3D (DKR_STEREO_CULL), the most an eye's offset moves a vertex's clip x this frame (gfxb_cpu_cull_margin); 0 in
 * 2D. */
static f32 sCullMargin;

enum { FACE_AWAY, FACE_FRONT, FACE_GPU }; // face_test: drop it; draw it unculled; keep the GPU's culling for it
/*
 * The walk's back face test (P40) on clip space corners: twice the screen area's sign, times keepSign, is positive
 * for a front face. In 3D each eye adds +-k (|k| <= sCullMargin) to every corner's x; the area's determinant then
 * changes by k * d1, d1 the same determinant with the x column all ones. So a triangle facing away by more than
 * sCullMargin * |d1| faces away in both eyes, one facing front by more faces front in both, and one in between
 * keeps the GPU's culling (rare: nearly edge-on).
 */
HOT static inline s32 face_test(const RspVertex *a, const RspVertex *b, const RspVertex *c, f32 keepSign) {
    f32 det = a->x * (b->y * c->w - c->y * b->w) - a->y * (b->x * c->w - c->x * b->w) +
              a->w * (b->x * c->y - c->x * b->y);
    f32 s = det * keepSign, m, d1;
    if (sCullMargin == 0.0f) {
        return s > 0.0f ? FACE_FRONT : FACE_AWAY; // Edge on (no area) is dropped too: nothing would be drawn
    }
    d1 = (b->y * c->w - c->y * b->w) - a->y * (c->w - b->w) + a->w * (c->y - b->y);
    m = sCullMargin * (d1 < 0.0f ? -d1 : d1);
    if (s > m) {
        return FACE_FRONT;
    }
    if (s < -m) {
        return FACE_AWAY;
    }
    return FACE_GPU;
}
static s32 sSwitchEpoch = -1;

/* Reads the renderer's experimental switches when they change (see plat_switch). Cold (P57 D): the frame start only
 * tests the epoch (read_switches); the reads run once, then when a switch changes. */
static COLD void read_switches_now(void) {
    sSwitchEpoch = gPlatSwitchEpoch;
    // On by default on an Old 3DS only: it cut the renderer's time per triangle there and showed nothing on a New
    // 3DS. Bit-identical to the C loop.
    sVfpVectors = plat_switch("DKR_VFP_VECTORS", plat_old_3ds()) != 0;
    // P60 B: on by default on an Old 3DS (bench run 50 on 62ac36e: game core -0.5 ms on all four tracks). Only with
    // the VFP's short vectors: its loop is their transform's (the C transform, built with -ffast-math, rounds
    // differently).
    sVertexAsm = plat_switch("DKR_VERTEX_ASM", plat_old_3ds()) != 0 && sVfpVectors;
#if PLAT_DEBUG_TOOLS
    sVertexAsmCheck = plat_switch("DKR_VERTEX_ASM_CHECK", 0); // 2: broken on purpose (rule K6), see vertex_asm_check
#endif
    // P60 C: on by default on an Old 3DS (bench run 50: game core -0.7 ms). Off where the backend reads the vertex fog
    // (its DKR_VERTEX_FOG, read the same way)
    sFogSkip = plat_switch("DKR_FOG_SKIP", plat_old_3ds()) != 0 && plat_switch("DKR_VERTEX_FOG", 0) == 0;
    sFogMat = plat_switch("DKR_FOG_MAT", 1) != 0;
    // 8 frames on an Old 3DS (the best of its switches together with the system-call flush).
    sTexRehash = plat_switch("DKR_TEX_REHASH", plat_old_3ds() ? 8 : 1);
    if (sTexRehash < 1) {
        sTexRehash = 1;
    }
    // Remembers what each tile's texture lookup resolved to (tex_memo_check). Stale entries are checked, so it can
    // be switched either way between frames.
    sTexMemoOn = plat_switch("DKR_TEX_MEMO", plat_old_3ds()) != 0;
#if PLAT_DEBUG_TOOLS
    sTexMemoCheck = plat_switch("DKR_TEX_MEMO_CHECK", 0) != 0; // P56 K4 (tex_memo_check_answer)
#endif
    {
        s32 atlas = plat_switch("DKR_TEX_ATLAS", 0);
        // The kinds it takes: all of them, but only the racers in the measurement (3).
        sAtlasKinds = (u32) plat_switch("DKR_TEX_ATLAS_KINDS", atlas == 3 ? 1 << PORT_DRAW_RACERS : -1);
        if (atlas != sAtlasOn) {
            atlas_forget_all();
            sAtlasOn = atlas;
        }
    }
    // P80 H: the HUD's rectangles batched (pinned atlas pages, colours in the corners). Off until an Old 3DS bench
    // (Bench 27) has raced it; the picture is the same.
    sHudBatch = plat_switch("DKR_HUD_BATCH", 0) != 0;
#if PLAT_DEBUG_TOOLS
    sHudBatchCheck = plat_switch("DKR_HUD_BATCH_CHECK", 0); // 2: broken on purpose (hud_batch_check)
    if (sHudBatchCheck != 0) {
        sHudBatch = 1;
    }
#endif
    // P80 E: the sprite tiles of objects and effects batched (pinned atlas pages, colours in the corners). Off until
    // Bench 27 has raced it. The picture is the same bar a level of rounding on a few pixels: most sprite textures are
    // not powers of two, whose old coordinates were divided by their size, the page's are exact.
    sSpriteBatch = plat_switch("DKR_SPRITE_BATCH", 0) != 0;
#if PLAT_DEBUG_TOOLS
    sSpriteBatchCheck = plat_switch("DKR_SPRITE_BATCH_CHECK", 0); // 2: broken on purpose (spr_batch_check_vertex)
    if (sSpriteBatchCheck != 0) {
        sSpriteBatch = 1;
    }
#endif
    // P80 S: a sprite's tiles drawn as one (the game writes them as one record with the same switch, obj_asm.c). Off
    // until Bench 27 has raced it.
    // P90: a sprite tile's corners written straight into the batch (sprite_kit_tile). Off until Bench 36 has raced
    // it.
    // P93 cut 1: a sprite tile from what its material keeps (lane_tile). Off until a console has raced it.
    sSpriteLane = plat_switch("DKR_SPRITE_LANE", 0) != 0;
    sTrackKeep = plat_switch("DKR_TRACK_KEEP", 0) != 0;
    sBoxQuick = plat_switch("DKR_BOX_QUICK", 0) != 0;
#if PLAT_DEBUG_TOOLS
    sSpriteLaneCheck = plat_switch("DKR_SPRITE_LANE_CHECK", 0); // 2: broken on purpose (lane_checked)
    sTrackKeepCheck = plat_switch("DKR_TRACK_KEEP_CHECK", 0);   // 2: broken on purpose (track_keep_hit)
    if (sSpriteLaneCheck != 0) {
        sSpriteLane = 1;
    }
    if (sTrackKeepCheck != 0) {
        sTrackKeep = 1;
    }
    sBoxQuickCheck = plat_switch("DKR_BOX_QUICK_CHECK", 0); // 2: broken on purpose (track_box_check)
    if (sBoxQuickCheck != 0) {
        sBoxQuick = 1;
    }
#endif
    // P93: a racer's wheels, a record each (obj_asm.c writes them with the same switch), drawn in one go. Off until a
    // console has raced it. (Only the fast way: a record is always understood.)
    sWheelKit = plat_switch("DKR_KART_WHEELS", 0) != 0;
#if PLAT_DEBUG_TOOLS
    sWheelKitCheck = plat_switch("DKR_KART_WHEELS_CHECK", 0);
    if (sWheelKitCheck != 0) {
        sWheelKit = 1;
    }
#endif
    // P93: a one-tile sprite particle as one record, drawn without the three records' own paths (obj_asm.c writes it
    // with the same switch; needs the sprite lane, DKR_SPRITE_LANE). Off until a console has raced it.
    sPartDirect = plat_switch("DKR_PART_DIRECT", 0) != 0;
    // P93: the sprite lane also takes the tiles drawn flat on the screen (the race HUD's sprites: 13 a frame on Whale
    // Bay, each of which built its whole state anew). Off until a console has raced it; DKR_SPRITE_LANE_CHECK checks
    // it.
    sLaneFlat = plat_switch("DKR_LANE_FLAT", 0) != 0;
#if PLAT_DEBUG_TOOLS
    sPartDirectCheck = plat_switch("DKR_PART_DIRECT_CHECK", 0);
    if (sPartDirectCheck != 0) {
        sPartDirect = 1;
    }
#endif
    sSpriteKit = plat_switch("DKR_SPRITE_KIT", 0) != 0;
#if PLAT_DEBUG_TOOLS
    sSpriteKitCheck = plat_switch("DKR_SPRITE_KIT_CHECK", 0); // 2: broken on purpose (sprite_kit_checked)
    if (sSpriteKitCheck != 0) {
        sSpriteKit = 1;
    }
#endif
    sSpriteRunOn = plat_switch("DKR_SPRITE_RUN", 0) != 0;
#if PLAT_DEBUG_TOOLS
    sSpriteRunCheck = plat_switch("DKR_SPRITE_RUN_CHECK", 0); // 2: broken on purpose (sprite_run_checked)
    if (sSpriteRunCheck != 0) {
        sSpriteRunOn = 1;
    }
#endif
    // Old 3DS work (roadmap O9): the walk skips what it can show it doesn't need (draw_dkr_triangles): the per
    // triangle flatness checks while no loaded vertex is flat, and zeroing the second texture's coordinates in draws
    // that have none. The frames are the same either way.
    sWalkLean = plat_switch("DKR_WALK_LEAN", plat_old_3ds()) != 0;
    sOpaqueSortSwitch = plat_switch("DKR_OPAQUE_SORT", 1) != 0 && !plat_switch("DKR_OLD_RENDERER", 0);
#ifdef PORT_OBJ_VIEW_COUNT
    if (port_ovc_on()) {
        sOpaqueSortSwitch = 0; // Its buckets mix objects' draws (obj_view_count.c counts each object's pixels)
    }
#endif
    // The profiler's breakdown of the walk (see sWalkTimed): off on an Old 3DS, where its clock reads are system calls
    // that cost the walk a few milliseconds a frame.
    sWalkParts = plat_switch("DKR_WALK_PARTS", !plat_old_3ds()) != 0;
    sWalkStepsSwitch = plat_switch("DKR_WALK_STEPS", 0) != 0;
    sRdpNoSound = plat_switch("DKR_RDP_NO_SOUND", 1) != 0; // P72 B: the sound callbacks taken out of the kinds' rdp
#if PLAT_DEBUG_TOOLS
    sRdpSoundCheck = plat_switch("DKR_RDP_SOUND_CHECK", 0); // 2: broken on purpose (kind_switch_timed)
    if (sRdpSoundCheck != 0) {
        sRdpNoSound = 1;
    }
#endif
    sKartCounts = plat_switch("DKR_KART_COUNTS", 0) != 0; // P65 rank 2's measurement (kart_count)
    // P68 (proposals/3ds-kart-draw-batching-plan.md): GPU-maths kart draws batched on the CPU side (native_gpu_run).
    // Off until an Old 3DS bench has raced it; the picture is the same either way.
    // 1: runs merged; 2 (or 3): runs merged and slim records (bit 2 goes on top of bit 1, so one bench value sets
    // both with DKR_PMU 2). The self-check on its own checks both.
    sKartBatch = plat_switch("DKR_KART_BATCH", 0);
#if PLAT_DEBUG_TOOLS
    sKartBatchCheck = plat_switch("DKR_KART_BATCH_CHECK", 0); // 2, 3 and 4: broken on purpose (kart_batch_check)
    if (sKartBatchCheck != 0 && sKartBatch == 0) {
        sKartBatch = 3;
    }
#endif
    sKartBatch = sKartBatch >= 2 ? 3 : sKartBatch & 1;
    // P68 step 4: kart pieces whose vertices haven't changed for KART_RES_AFTER frames are drawn from a mesh kept on
    // the GPU (kart_res_look). Off until an Old 3DS bench has raced it; the picture is the same either way.
    sKartResident = plat_switch("DKR_KART_RESIDENT", 0) != 0;
#if PLAT_DEBUG_TOOLS
    sKartResidentCheck = plat_switch("DKR_KART_RESIDENT_CHECK", 0); // 2 and 3: broken on purpose (kart_res_check)
    if (sKartResidentCheck != 0) {
        sKartResident = 1;
    }
#endif
    // P72 A: the game says when it wrote a kart's vertices (port_drawtag.h), so an unchanged kept piece is drawn
    // without its vertices being read (kart_res_look). Needs the kept pieces (implied). Off until an Old 3DS bench.
    sKartStamp = plat_switch("DKR_KART_STAMP", 0); // 2: also keeps an AI kart's moving pieces for their second frame
#if PLAT_DEBUG_TOOLS
    // 2: broken on purpose (kart_res_look); 3: the check with DKR_KART_STAMP 2 (one bench switch for the row)
    sKartStampCheck = plat_switch("DKR_KART_STAMP_CHECK", 0);
    if (sKartStampCheck == 3) {
        sKartStampCheck = 1;
        sKartStamp = 2;
    }
    if (sKartStampCheck != 0 && sKartStamp == 0) {
        sKartStamp = 1;
    }
#endif
    if (sKartStamp) {
        sKartResident = 1;
    }
    if (!sKartResident) {
        kart_res_drop_all(); // (a bench race before had them: their arena room goes back)
    }
    // P79 L4: the sky and the packed leftovers (waves, snow, line particles, shadows) with the GPU's vertex maths,
    // through the karts' native_gpu_draw (transform.v.pica, no new program). Bits, default 0: the bench decides each.
    sGpuLeftovers = plat_switch("DKR_GPU_LEFTOVERS", 0) & 15;
#if PLAT_DEBUG_TOOLS
    sGpuLeftoversCheck = plat_switch("DKR_GPU_LEFTOVERS_CHECK", 0); // 2: broken on purpose (gpu_leftover_check)
    if (sGpuLeftoversCheck != 0 && sGpuLeftovers == 0) {
        sGpuLeftovers = 15;
    }
#endif
    // P93: the effect records among those leftovers (line and point particles: one small draw each) share a draw
    // with the records next to them (native_fx_join). Needs DKR_GPU_LEFTOVERS bit 2.
    sFxJoin = plat_switch("DKR_FX_JOIN", 0) != 0;
#if PLAT_DEBUG_TOOLS
    sFxJoinCheck = plat_switch("DKR_FX_JOIN_CHECK", 0); // 2: broken on purpose (fx_join_check)
    if (sFxJoinCheck != 0) {
        sFxJoin = TRUE;
        sGpuLeftovers |= 4;
    }
#endif
    // P68 step 5: kart batches of two vertex loads (two matrices) drawn by transform2.v.pica instead of the CPU path.
    sKartMtx2 = plat_switch("DKR_KART_MTX2", 0) != 0;
#if PLAT_DEBUG_TOOLS
    sKartMtx2Check = plat_switch("DKR_KART_MTX2_CHECK", 0); // 2: broken on purpose (native_gpu_draw2)
    if (sKartMtx2Check != 0) {
        sKartMtx2 = 1;
    }
#endif
    // P77 kart kit (gfx_kart_kit.inc): a racer's opaque pass as one record, drawn from vertex slots kept in the GPU's
    // memory and written only when the game changed them. 3: also K5 (the game's side). The picture is the
    // same either way. Its heads go by the two-matrix program, and so do the ones it
    // leaves to the old way (DKR_KART_MTX2 on with it); it replaces the kept pieces and their stamps (P68 step 4, P72 A).
    // Old 3DS default since Bench 24 run 93, the same default as the game's side (PLAT_KART_KIT_DEFAULT): until
    // 2026-12-03 this read defaulted to 0, so the game sent kit records and the renderer drew them all the old way.
    sKartKit = plat_switch("DKR_KART_KIT", PLAT_KART_KIT_DEFAULT());
    // P91 (proposals/3ds-o3ds-next-squeeze-p91.md, gfx_kart_kit.inc kit_write and kit_plan_frame): default 0.
    sKitFast = plat_switch("DKR_KIT_FAST", 0);
#if PLAT_DEBUG_TOOLS
    sKitFastCheck = plat_switch("DKR_KIT_FAST_CHECK", 0);
    if (sKitFastCheck != 0 && sKitFast == 0) {
        sKitFast = 3;
    }
    sKartKitCheck = plat_switch("DKR_KART_KIT_CHECK", 0); // 2: broken on purpose (kit_slot); 3: K5's (obj_asm.c)
    if (sKartKitCheck != 0 && sKartKit == 0) {
        sKartKit = sKartKitCheck == 3 ? 3 : 1;
    }
    sKitCheckLate = plat_switch("DKR_KIT_CHECK_LATE", 1); // 0: counted as wrong, as before (kit_check)
#endif
    // P84 s7 #2: a kit kart's draws handed to the backend as one call, whose command words the 3DS backend keeps and
    // copies the next time (gpu_kart_chunk.inc). Old 3DS default since Bench 30 run 97 (C + P, fit on racer triangles:
    // core 1 -1.5 ms Whale Bay, -0.7 Jungle Falls; game core and GPU flat); its check (backend) turns it on.
    sKartChunk = plat_switch("DKR_KART_CHUNK", plat_old_3ds()) != 0 ||
                 (PLAT_DEBUG_TOOLS && plat_switch("DKR_KART_CHUNK_CHECK", 0) != 0);
    // ... and a two-matrix kart's one-load batches by the two-matrix program too: one program switch a kart (P84 s7 #2,
    // host replay: ~10 switches a kart, a third of its backend cost). Old 3DS default with
    // the chunks (Bench 30 run 97).
    sKartOneProg = plat_switch("DKR_KART_ONE_PROG", plat_old_3ds()) != 0;
    // P86 (gfx_kart_kit.inc, "P86 kart page"): the textures a kit kart's batches read copied into one page, so a run
    // of batches is one draw whatever their textures (a plane: ~23 draws become ~6). Old 3DS default 2 since Bench
    // 33 run 113 (build 11, #724; owner OK 2026-12-13): Spaceport Alpha core 1 -4.6 ms, game core -1.5 ms, hitches
    // 22 -> 0; Windmill Plains core 1 -1.4 ms, hitches 7 -> 5; check 3,724 karts, 0 wrong. Never raced on a New 3DS.
    // P87: the profiler's audited frame (one in 8, drawn the old way), and the walk's time by frame of 8
    sWalkAudit = plat_switch("DKR_WALK_AUDIT", walk_audit_default()) != 0;
    sWalkBy8 = PLAT_DEBUG_TOOLS ? plat_switch("DKR_WALK_BY8", 0) : 0;
    sKartPage = plat_switch("DKR_KART_PAGE", PLAT_KART_PAGE_DEFAULT());
    sKartPage = sKartPage < 0 ? 0 : sKartPage > 2 ? 2 : sKartPage;
    sKartPageMips = plat_switch("DKR_KART_PAGE_MIPS", 1) != 0;
    // 2026-12-18 (lean run 10, #745): a page's linear memory asked of the backend's thread, not taken here after a
    // drain (a wait for the backend's whole queue, 40-70 ms in each of the race's first frames, "STALL in frame
    // start"); its texels given back the same way. 0 = as before.
    sKitPageAsync = plat_switch("DKR_KIT_PAGE_ASYNC", 0) != 0;
    // (__arm__, the compiler's own: this file is built with the game's flags, which never define __3DS__, so build
    // 10's "#ifdef __3DS__" here kept every page's texels on the console too. The PC build is x86.)
#ifdef __arm__
    sKartPageKeep = plat_switch("DKR_KART_PAGE_KEEP", 0) != 0;
#else
    sKartPageKeep = plat_switch("DKR_KART_PAGE_KEEP", 1) != 0;
#endif
#if PLAT_DEBUG_TOOLS
    sKartPageCheck = plat_switch("DKR_KART_PAGE_CHECK", 0);
    if (sKartPageCheck != 0) {
        sKartPage = sKartPage == 0 ? 1 : sKartPage;
        sKartPageKeep = 1; // (the check reads the page's texels)
    }
#endif
    if (!sKartKit) {
        sKartPage = 0;
    }
    gPortKitPageLoad[0] = gPlatCounters[PLAT_COUNTER_KIT_PAGE_NOMEM];
    gPortKitPageLoad[1] = gPlatCounters[PLAT_COUNTER_KIT_PAGE_EMPTY];
    kit_page_retry(); // (a kart whose page found no memory or nothing to hold is asked again this race)
    {
        static s32 sKartPageWas;
        if (sKartPageWas != sKartPage + sKartPageMips * 4) {
            sKartPageWas = sKartPage + sKartPageMips * 4;
            kit_drop_all(); // (plans made for another setting: their lists and pages)
        }
    }
    if (sKartKit) {
        sKartMtx2 = 1;
        sKartResident = 0;
        sKartStamp = 0;
        sKartBatch = 0;
        kart_res_drop_all();
    } else {
        kit_drop_all(); // (a bench race before had them: their arena room goes back)
    }
    // The GPU vertex maths' meshes (P31 track, P34 models): Settings > Picture > GPU vertex maths (off by default).
    sTrackMeshSwitch = plat_switch("DKR_TRACK_MESH", plat_gpu_maths_setting() >= 2) != 0;
    sGpuKinds = (u32) plat_switch("DKR_GPU_TRANSFORM_KINDS", 0xFFFF);
    sModelMeshSwitch = plat_switch("DKR_MODEL_MESH", plat_gpu_maths_setting() >= 3) != 0;
    // The native track (NR4) turns the backend's GPU vertex maths on for itself: the other kinds stay on the CPU
    // path unless DKR_GPU_TRANSFORM is on too.
    // On by default on an Old 3DS (switch bench run 54, b2096b8, 2026-11-23): with raw register words the native track
    // took ~0.6 ms off the game core and ~0.9 ms off the renderer core (three rows agreed, triangle-adjusted;
    // proposals/3ds-switch-bench-b2096b8-o3ds-results.md). The frame's fills are waited for with it (DKR_FILL_WAIT,
    // gfx_c3d.c), the Jungle Falls tunnel fix (T1). Off on a New 3DS, which is GPU-bound.
    sNativeTrackSwitch = plat_switch("DKR_NATIVE_TRACK", plat_old_3ds()) != 0;
#if PLAT_DEBUG_TOOLS
    sTrackNmatCheck = plat_switch("DKR_TRACK_NMAT_CHECK", 0); // P79 L1 (native_track_check); 2: broken on purpose
#endif
    // P55 S1 (track_bake): the native track's meshes made during the level load, not the first time each is seen.
    sTrackBakeSwitch = plat_switch("DKR_TRACK_BAKE", 0) != 0;
    sTrackBakeCheck = plat_switch("DKR_TRACK_BAKE_CHECK", 0);
    // Karts' vertex maths on the GPU (1) is the Old 3DS default together with raw register words (DKR_RAW_REGS): bench
    // run 50 on 62ac36e, game core -4.3 ms and renderer core -3.6 ms. Alone it only moves the work to the renderer's
    // core; 2 (objects too) was no better. Read the same way in gfx_c3d.c (sTransformWanted) and host/gfx_soft.c.
    sNativeGpuSwitch = plat_switch("DKR_NATIVE_GPU", plat_old_3ds());
    // P65 rank 3: wave tiles drawn by waves.v.pica (native_wave); like the native track, GPU vertex maths for itself.
    sWaveSwitch = plat_switch("DKR_WAVE_SHADER", 0) != 0;
    sWaveCheck = plat_switch("DKR_WAVE_SHADER_CHECK", 0);
    sBoxScreen = plat_switch("DKR_BOX_SCREEN", 0); // P93 item 6 (gfx_water_kit.inc)
    sKitCore1 = plat_switch("DKR_KIT_CORE1", 0) & 3; // P93 (gfx_core1_kit.inc)
#if PLAT_DEBUG_TOOLS
    sWaterCheck = plat_switch("DKR_WATER_KIT_CHECK", 0);
    sBoxScreenCheck = plat_switch("DKR_BOX_SCREEN_CHECK", 0);
    sTrackKitCheck = plat_switch("DKR_TRACK_KIT_CHECK", 0);
    sKitCore1Check = plat_switch("DKR_KIT_CORE1_CHECK", 0);
    if (sKitCore1Check != 0 && sKitCore1 == 0) {
        sKitCore1 = 3;
    }
    if (sBoxScreenCheck != 0 && sBoxScreen == 0) {
        sBoxScreen = 3;
    }
#endif
    if (!plat_switch("DKR_GPU_TRANSFORM", plat_gpu_maths_setting() >= 1)) {
        sGpuKinds = 0;
    }
    sCpuCullSwitch = plat_switch("DKR_CPU_CULL", plat_old_3ds()) != 0;
    sWalkReject = plat_switch("DKR_WALK_REJECT", plat_old_3ds()) != 0; // Old 3DS default: bench run 17
    // P53 (2026-11-17): the native frame stream (R4: these three, and obj_asm.c's leftovers, texture handles and camera)
    // is on by default on an Old 3DS, where it took Whale Bay's bunched early race from 1% of frames at 20 fps to none
    // (switch benches #551, #553). The New 3DS, host and PC keep the walk (0).
    sNativeRecords = plat_switch("DKR_NATIVE_RECORDS", plat_old_3ds()) != 0;
    // P54 (2026-11-20, Old 3DS bench run 45 on 02b948b): the native draws' vertex maths back on the walk (0) on an Old
    // 3DS too. With the game core no longer the limit, it moved ~7 ms a frame off the renderer's core for ~3 ms on the
    // game's (Whale Bay 21.4 / 17.5 ms), raised the ceiling ~6 fps and doubled its 1% low, at 30 fps. 3 (the old Old
    // 3DS default, v28) and 1 stay for the bench and rollback.
    // 2026-11-30 (Confirm bench run 77 on 5972fdd): with the queue helper taking ~3 ms off the renderer's core, 3 is
    // the Old 3DS default again (Whale Bay game core -2.8 ms, Jungle Falls tie, renderer +0.7). Its Confirm bench row
    // with the queue helper confirms the pair; DKR_NATIVE_REMOTE=0 rolls it back. The New 3DS keeps 0.
    // 2026-12-01 (Bench 20, run 84 on 7ce7ebd, 3ds/3ds-switch-bench-7ce7ebd-bench20-21-o3ds-results.md): with the sound
    // callback on core 1 (DKR_NDSP_CORE 1, now the Old 3DS default) core 1 is the busier core, and NR 3 adds 1.2-4.5 ms
    // there for -0.1..-0.8 ms of game core; NR 0 gives the shorter longest core on all four tracks, so 0 is the Old 3DS
    // default again. The core balancer (U3) picks NR 3 per frame where it pays; DKR_NATIVE_REMOTE=3 forces it.
    sNativeRemote = plat_switch("DKR_NATIVE_REMOTE", 0);
    // P63: opaque buckets handed to the backend by pointer (see split_ref_handoff). Off until the Old 3DS bench.
#if PLAT_DEBUG_TOOLS
    sSplitRefCheck = plat_switch("DKR_SPLIT_REF_CHECK", 0);
#endif
    sSplitRef = (plat_switch("DKR_SPLIT_REF", 0) != 0 || sSplitRefCheck != 0) && split_ref_pool();
    sWalkPrefetch = plat_switch("DKR_WALK_PREFETCH", plat_old_3ds()) != 0;
    // P61 W (2026-11-22, proposals/3ds-old3ds-game-core-hot-plan.md): the walk's exact data cuts. W1 and W2 change no
    // picture (on by default on both consoles; 0 = the old way); W3's prefetches are hints (Old 3DS, bits 1 and 2;
    // bit 4, the next record's texture entry, reads the next material's line just asked for, so it stays off until
    // a bench says otherwise).
    sWalkBackface = plat_switch("DKR_WALK_BACKFACE", 1) != 0;
    sNmatOnce = plat_switch("DKR_NMAT_ONCE", 1) != 0;
    sNmatOnceCheck = plat_switch("DKR_NMAT_ONCE_CHECK", 0);
    sNMatDropCheck = PLAT_DEBUG_TOOLS ? plat_switch("DKR_NMAT_DROPPED_CHECK", 0) : 0;
    sNMatRetry = plat_switch("DKR_NMAT_RETRY", 1) != 0;
    sDecodeFailFrom = PLAT_DEBUG_TOOLS ? plat_switch("DKR_NMAT_RETRY_CHECK", 0) : 0;
    sWalkPld = plat_switch("DKR_WALK_PLD", plat_old_3ds() ? 3 : 0);
    // R3: texture loads by handle (see TexHandle). Its game side (obj_asm.c) reads the same switch at level load.
    sTexHandleOn = plat_switch("DKR_NATIVE_TEXHANDLE", plat_old_3ds()); // P53: on by default on an Old 3DS
    // R4: the frame run as records (nframe.c) once every native switch is on; off, the walk as ever.
    sNativeFrame = plat_switch("DKR_NATIVE_FRAME", plat_old_3ds()) != 0;
    // P55 S4: the flat dispatcher (off until an Old 3DS bench has raced it) and its self-check.
    sFlatFrame = plat_switch("DKR_FLAT_FRAME", 0) != 0;
#ifdef PORT_OBJ_VIEW_COUNT
    sFlatFrame = sFlatFrame && !port_ovc_on(); // (it doesn't keep obj_view_count.c's tags)
#endif
    sFlatCheck = PLAT_DEBUG_TOOLS ? plat_switch("DKR_FLAT_FRAME_CHECK", 0) : 0;
    sFlatRes = plat_switch("DKR_FLAT_RES", 0) != 0;
    sFlatResCheck = PLAT_DEBUG_TOOLS ? plat_switch("DKR_FLAT_RES_CHECK", 0) : 0;
    sBoxCheck = plat_getenv("DKR_BOX_CHECK") != NULL;
    // P60 D: sprite tiles as points, the GPU's geometry shader making their corners (1: the backend's CPU makes them,
    // 2: the geometry shader where it can). Off by default until an Old 3DS bench has raced it.
    sSpriteGs = plat_switch("DKR_SPRITE_GS", 0);
#if PLAT_DEBUG_TOOLS
    sSpriteGsCheck = plat_switch("DKR_SPRITE_GS_CHECK", 0) != 0;
#endif
    // P65 rank 1: billboard sprite tiles handed over as the game's own vertices and one matrix per load, the GPU
    // working out the corners (gfx_c3d.c: 1 the frame's transform program for one-load draws and sprite_table.v.pica
    // for the rest, 2 sprite_table.v.pica for all, 3 the transform program for all). Off by default until an Old 3DS
    // bench has raced it; P60 D's points take precedence when both are on.
    sSpriteTable = plat_switch("DKR_SPRITE_TABLE", 0) != 0;
#if PLAT_DEBUG_TOOLS
    sSpriteTableCheck = plat_switch("DKR_SPRITE_TABLE_CHECK", 0); // 2: broken on purpose (rule K6)
#endif
    // DKR_INTERP60 (gfx_interp.inc): no opaque sort, sprite geometry shader or sprite table while it is set; after
    // the sprite table's switch, which it turns off (review D).
    ikey_switches();
}

static inline void read_switches(void) {
    if (UNLIKELY(sSwitchEpoch != gPlatSwitchEpoch)) {
        read_switches_now();
    }
}

/* The host's clipping sweep (DKR_CLIP_SWEEP) tells the level's own geometry from objects': nonzero while the
 * triangles being drawn use the level model's vertices. */
int gGfxSweep, gGfxSweepLevel;
extern s32 port_sweep_level_vertex(const void *vertices);

/* The vertex transform in C: the VFP's short vectors (transform_vertices_vfp) do the same on the 3DS. */
static NOINLINE HOT void transform_vertices(const Vertex *src, s32 count, RspVertex *dst, float (*m)[4]) {
    s32 i;
    for (i = 0; i < count; i++) {
        float x = src[i].x, y = src[i].y, z = src[i].z;
        dst[i].x = x * m[0][0] + y * m[1][0] + z * m[2][0] + m[3][0];
        dst[i].y = x * m[0][1] + y * m[1][1] + z * m[2][1] + m[3][1];
        dst[i].z = x * m[0][2] + y * m[1][2] + z * m[2][2] + m[3][2];
        dst[i].w = x * m[0][3] + y * m[1][3] + z * m[2][3] + m[3][3];
    }
}

/* The host's sweep (gGfxSweep): a draw of the other kind of geometry starts a new batch. */
static COLD void sweep_vertices(const Vertex *src) {
    int level = port_sweep_level_vertex(src) != 0;
    if (level != gGfxSweepLevel) {
        flush_batch();
        gGfxSweepLevel = level;
    }
}

/*
 * Places the billboard (sprite) vertices just loaded (count of them, from RSP vertex dest) next to their anchor,
 * g.verts[0], and returns their flatness. Their coordinates are offsets from the anchor in clip space, sized for
 * the N64's camera; on the port's wider (G3) or narrower (the widescreen style's field of view) camera they are scaled
 * to keep their size next to the 3D world. Their matrix has no perspective, but they belong with their anchor: the 3D
 * world's, or, anchored by the HUD's or a menu's orthographic matrix (the Save Options balloons, the banana counter),
 * the flat 4:3 picture, where they never stretch to a wide screen's edge as they pass the N64 one (GFX_FLAT_PLACED).
 * Their depth offsets too are sized for the N64's camera, whose near plane is at 10: widescreen's nearer one (2.5,
 * plat_camera_near) maps the same clip-space offset to 4 times the depth, which stood Player Select's bushes in front
 * of the log they grow behind. So the offset past the anchor's depth (the depth offset less the matrix's z scale,
 * about 1, that comes with the vertex's extra w of 1) is scaled by the near plane / 10.
 * A load from vertex 0 brings a new anchor (its first vertex, flat as its matrix is: anchorFlat), which places the
 * ones after it.
 */
static NOINLINE HOT u8 place_billboard(RspVertex *verts, s32 count, s32 dest, u8 anchorFlat, const RspVertex *anchor) {
    float scaleX = 1.0f, scaleY = 1.0f, scaleZ = 1.0f;
    u8 flat = (dest == 0 ? anchorFlat : anchor->flat) ? GFX_FLAT_PLACED : 0;
    s32 i;
    if (!flat) {
        scaleY = 1.0f / plat_fov_tan_scale();
        scaleX = scaleY / plat_aspect_scale();
        scaleZ = plat_camera_near() / 10.0f;
    }
    for (i = (dest == 0) ? 1 : 0; i < count; i++) {
        RspVertex *v = &verts[i];
        v->x = v->x * scaleX + anchor->x;
        v->y = v->y * scaleY + anchor->y;
        v->z = (v->z - 1.0f) * scaleZ + 1.0f + anchor->z;
        v->w += anchor->w;
    }
    return flat;
}

/* GPU vertex lighting (port_drawtag.h PORT_LIGHT_TAG): while on, the vertices' colours hold
 * normals, lit with sLight (gfx_light_shade, or the GPU's vertex shader for model draws). */
static u8 sLightOn;
static float sLight[4];

/* The transform and the per vertex set-up of a load into verts (the base of an array of RspVertex, dest the first
 * slot written): load_vertices_now's work, with the vertices' home and the billboard's anchor (for a load not from
 * slot 0; a load from slot 0 is its own anchor) as arguments, so that records (load_records_now) can make theirs away
 * from the RSP's slots. Returns the count made; *flatOut: whether any of them may be flat. */
static inline __attribute__((always_inline)) s32 load_vertices_core(RspVertex *all, const RspVertex *anchorOther, const Vertex *src, s32 count,
                                            s32 dest, float (*m)[4], s32 fog, s32 billboard, u32 *flatOut) {
    RspVertex *verts = &all[dest];
    s32 i, n = MIN(count, MAX_VERTICES - dest);
    // An orthographic matrix (the HUD's, menus', fades') gives every vertex the same w.
    u8 flat = m[0][3] == 0.0f && m[1][3] == 0.0f && m[2][3] == 0.0f;
    u8 restFlat = flat; // Of the vertices after the first, which may be a billboard's anchor (place_billboard)
    float fogMul = g.fogMul, fogOffset = g.fogOffset;
    u32 fogFlat;

    *flatOut = 0;
    if (n <= 0) {
        return 0;
    }
#ifdef HAVE_VFP_VECTORS
    if (sVfpVectors) {
        transform_vertices_vfp(src, n, verts, m);
    } else
#endif
    {
        transform_vertices(src, n, verts, m);
    }
    if (UNLIKELY(billboard)) {
        restFlat = place_billboard(verts, n, dest, flat, dest == 0 ? &all[0] : anchorOther);
    }
    // The fog factor costs a divide, so it is only worked out for vertices loaded with fog on (all fogged geometry,
    // in practice); draw_dkr_triangles catches any others if fog is turned on before they are drawn.
    fogFlat = (fog ? 0x100u : 0u) | ((u32) restFlat << 16);
    for (i = 0; i < n; i++) {
        RspVertex *v = &verts[i];
        u32 word = fogFlat;
        __builtin_memcpy(&v->rgba, &src[i].r, 4);
        if (UNLIKELY(sLightOn)) {
            u8 grey = gfx_light_shade(src[i].r, src[i].g, src[i].b, sLight);
            u8 *c = (u8 *) &v->rgba;
            c[0] = c[1] = c[2] = grey;
        }
        if (fog) {
            word |= fog_factor(v, fogMul, fogOffset);
        }
        v->fogFlat = word;
    }
    if (dest == 0) {
        verts[0].flat = flat;
    }
    *flatOut = (flat | restFlat) ? 1u : 0u;
    return n;
}

/* Transforms the vertices into g.verts, with the matrix m and the fog and billboard settings they were loaded with. */
static NOINLINE HOT void load_vertices_now(const Vertex *src, s32 count, s32 dest, float (*m)[4], s32 fog,
                                           s32 billboard) {
    u32 anyFlat;
    s32 n;
    u64 loaded;
    // P60 C (DKR_FOG_SKIP): left without a factor, as if loaded with fog off, unless this combiner reads it; a draw
    // that reads it works it out late (fog_late_vertices)
    if (fog && !fog_needed(g.combinerShadeAlpha, count)) {
        fog = FALSE;
    }
    n = load_vertices_core(g.verts, &g.verts[0], src, count, dest, m, fog, billboard, &anyFlat);
    if (n <= 0) {
        return;
    }
    if (!fog) {
        g.vertsWithoutFog = TRUE;
    }
    // Which of the RSP's vertices may be flat, for DKR_WALK_LEAN (kept up either way, so that it is right when the
    // switch is turned on).
    loaded = ((n >= 64) ? ~0ULL : ((1ULL << n) - 1)) << dest;
    if (anyFlat) {
        g.flatVerts |= loaded;
    } else {
        g.flatVerts &= ~loaded;
    }
}

/*
 * GPU vertex maths (roadmap item P30, DKR_GPU_TRANSFORM, when the backend says it can: gfxb_gpu_transform). A vertex
 * load is only noted (a PendingLoad) instead of transformed. If the triangles that follow use only the vertices of one
 * such load, they go to the backend as the game's own vertices with the load's matrix (model_triangles), and the GPU
 * transforms them. Anything else first transforms the vertices it needs here, from the load they came from
 * (resolve_slots), so that path draws exactly what it did. Each of the RSP's vertex slots remembers which load it
 * still waits for (sSlotLoad); a load whose slots have all been overwritten is never transformed at all. Billboards
 * and flat (orthographic) loads are never deferred.
 */
static s32 sGpuTransform; // This frame's gfxb_gpu_transform

#define PENDING_LOADS 8
#define NO_LOAD 0xFF

typedef struct PendingLoad {
    const Vertex *src;
    s32 dest, count;
    float m[4][4];
    s16 fogMul, fogOffset;
    u8 fog;    // G_FOG was set
    u8 slots;  // Slots still waiting for it
    u8 boxed;  // box holds the vertices' box
    u8 lit;    // sLightOn when loaded, with light
    s16 boxMin[3], boxMax[3];
    float light[4];
} PendingLoad;
static PendingLoad sLoads[PENDING_LOADS];
static u32 sNextLoad;
static u8 sSlotLoad[MAX_VERTICES]; // The load each slot waits for, or NO_LOAD
static s32 sAnyPending;

/* Transforms the slots still waiting for load l (as load_vertices did when it came), in runs of neighbours. */
static COLD void resolve_load(u32 l) {
    PendingLoad *pl = &sLoads[l];
    s16 fogMul = g.fogMul, fogOffset = g.fogOffset;
    s32 i = pl->dest, end = pl->dest + pl->count;
    u8 lightOn = sLightOn;
    float light[4];
    __builtin_memcpy(light, sLight, sizeof(light));
    sLightOn = pl->lit;
    __builtin_memcpy(sLight, pl->light, sizeof(sLight));
    g.fogMul = pl->fogMul;
    g.fogOffset = pl->fogOffset;
    while (i < end) {
        s32 run;
        if (sSlotLoad[i] != l) {
            i++;
            continue;
        }
        for (run = i; run < end && sSlotLoad[run] == l; run++) {
            sSlotLoad[run] = NO_LOAD;
        }
        load_vertices_now(pl->src + (i - pl->dest), run - i, i, pl->m, pl->fog, FALSE);
        i = run;
    }
    pl->slots = 0;
    sLightOn = lightOn;
    __builtin_memcpy(sLight, light, sizeof(sLight));
    g.fogMul = fogMul;
    g.fogOffset = fogOffset;
}

/* Makes sure slots first to end - 1 hold transformed vertices. */
static void resolve_slots(s32 first, s32 end) {
    s32 i;
    for (i = first; i < end; i++) {
        if (sSlotLoad[i] != NO_LOAD) {
            resolve_load(sSlotLoad[i]);
        }
    }
}

/* The slots first to end - 1 are being loaded again: they no longer wait for their old loads. */
static void forget_slots(s32 first, s32 end) {
    s32 i;
    for (i = first; i < end; i++) {
        if (sSlotLoad[i] != NO_LOAD) {
            sLoads[sSlotLoad[i]].slots--;
            sSlotLoad[i] = NO_LOAD;
        }
    }
}

static void forget_all_loads(void) {
    s32 i;
    for (i = 0; i < MAX_VERTICES; i++) {
        sSlotLoad[i] = NO_LOAD;
    }
    for (i = 0; i < PENDING_LOADS; i++) {
        sLoads[i].slots = 0;
    }
    sAnyPending = FALSE;
}

static NOINLINE HOT_WALK void load_vertices(const Vertex *src, s32 count, s32 dest) {
    float(*m)[4] = g.matrices[g.curMatrix];
    s32 fog = (g.geometryMode & G_FOG) != 0, end = MIN(dest + count, MAX_VERTICES);

    if (UNLIKELY(gGfxSweep)) {
        sweep_vertices(src);
    }
    if (sAnyPending) {
        if (g.billboard && dest > 0) {
            resolve_slots(0, 1); // The billboard's anchor
        }
        forget_slots(dest, end);
    }
    if (sGpuTransform && ((sGpuKinds >> sDrawKind) & 1) && !g.billboard && !gGfxSweep && count > 0 &&
        dest + count <= MAX_VERTICES &&
        !(m[0][3] == 0.0f && m[1][3] == 0.0f && m[2][3] == 0.0f)) {
        u32 l = sNextLoad++ % PENDING_LOADS, i;
        PendingLoad *pl = &sLoads[l];
        if (pl->slots > 0) {
            resolve_load(l); // An old load still waited for: transformed now, as the record is needed
        }
        pl->src = src;
        pl->dest = dest;
        pl->count = count;
        __builtin_memcpy(pl->m, m, sizeof(pl->m));
        pl->fogMul = g.fogMul;
        pl->fogOffset = g.fogOffset;
        pl->fog = fog;
        pl->boxed = FALSE;
        pl->lit = sLightOn;
        __builtin_memcpy(pl->light, sLight, sizeof(pl->light));
        pl->slots = count;
        for (i = dest; i < (u32) end; i++) {
            sSlotLoad[i] = l;
        }
        // Deferred loads have perspective, so none of their vertices is flat (see load_vertices_now, DKR_WALK_LEAN).
        g.flatVerts &= ~(((end - dest >= 64) ? ~0ULL : ((1ULL << (end - dest)) - 1)) << dest);
        sAnyPending = TRUE;
        return;
    }
    load_vertices_now(src, count, dest, m, fog, g.billboard);
}

/* Folds the N64 viewport into clip space coordinates (see gfx_backend.h), with the factors worked out once per draw. */
typedef struct Viewport {
    float scaleX, transX, scaleY, transY;
} Viewport;

/* Which edges of the screen (and the plane just in front of the camera) a finished vertex lies past, a bit each, as
 * command_off_screen tests them: a triangle whose three corners share a bit draws no pixel. */
static inline u32 float_sign(float f) {
    u32 bits;
    __builtin_memcpy(&bits, &f, 4);
    return bits >> 31;
}

static inline u32 vertex_outcode(const RspVertex *v, const Viewport *vp) {
    float w = v->w, x = v->x * vp->scaleX + w * vp->transX, y = v->y * vp->scaleY + w * vp->transY;
    // The edges from the signs of differences: five float compares each move the VFP's flags to the ARM core, which
    // waits for them, while the sign bits come over as plain words. x > w is w - x < 0, and so on; w <= 1e-3 is
    // 1e-3 - w >= 0, a clear sign bit (an exact zero difference is +0).
    return float_sign(w - x) | (float_sign(x + w) << 1) | (float_sign(w - y) << 2) | (float_sign(y + w) << 3) |
           ((float_sign(1e-3f - w) ^ 1u) << 4);
}

static void viewport_init(Viewport *vp) {
    const float halfW = GFX_SCREEN_WIDTH / 2.0f, halfH = GFX_SCREEN_HEIGHT / 2.0f;
    vp->scaleX = g.vpScale[0] / halfW;
    vp->transX = g.vpTrans[0] / halfW - 1.0f;
    vp->scaleY = g.vpScale[1] / halfH;
    vp->transY = 1.0f - g.vpTrans[1] / halfH;
}

/* An audited triangle's area on the screen in pixels: cut by the plane just in front of the camera (when a corner is
 * behind it), projected, and cut by the screen's edges; -1 if nothing is left. x and y are in clip space (-w..w). */
static COLD float audit_area(const float *x, const float *y, const float *w, s32 behind) {
    float px[8], py[8], qx[8], qy[8], area = 0.0f;
    s32 n = 0, k, edge;
    for (k = 0; k < 3; k++) {
        s32 j = k == 2 ? 0 : k + 1;
        if (w[k] > 1e-3f) {
            px[n] = x[k] / w[k];
            py[n++] = y[k] / w[k];
        }
        if (behind && (w[k] > 1e-3f) != (w[j] > 1e-3f)) {
            float t = (1e-3f - w[k]) / (w[j] - w[k]), cw = 1e-3f;
            px[n] = (x[k] + (x[j] - x[k]) * t) / cw;
            py[n++] = (y[k] + (y[j] - y[k]) * t) / cw;
        }
    }
    // Sutherland-Hodgman against x <= 1, x >= -1, y <= 1, y >= -1.
    for (edge = 0; edge < 4 && n >= 3; edge++) {
        float sign = edge & 1 ? -1.0f : 1.0f;
        float *a = edge < 2 ? px : py, *b = edge < 2 ? py : px;
        s32 m = 0;
        for (k = 0; k < n; k++) {
            s32 j = k + 1 == n ? 0 : k + 1;
            s32 inK = a[k] * sign <= 1.0f, inJ = a[j] * sign <= 1.0f;
            if (inK && m < 8) {
                qx[m] = a[k];
                qy[m++] = b[k];
            }
            if (inK != inJ && m < 8) {
                float t = (sign - a[k]) / (a[j] - a[k]);
                qx[m] = sign;
                qy[m++] = b[k] + (b[j] - b[k]) * t;
            }
        }
        for (k = 0; k < m; k++) {
            a[k] = qx[k];
            b[k] = qy[k];
        }
        n = m;
    }
    if (n < 3) {
        return -1.0f;
    }
    for (k = 0; k + 2 < n; k++) {
        area += (px[k + 1] - px[0]) * (py[k + 2] - py[0]) - (px[k + 2] - px[0]) * (py[k + 1] - py[0]);
    }
    // Twice the area in clip units (2 x 2 for the screen), then in pixels.
    return (area < 0.0f ? -area : area) * (400.0f * 240.0f / 8.0f);
}

/*
 * Sorts one triangle of an audited frame (profile.h ProfKindStats): off the screen, facing away (one sided only, by
 * the same determinant as DKR_CPU_CULL), smaller than a pixel, or drawn, with its area on the screen. The corners'
 * x and y with the viewport folded in are in the GPU's clip space, where the screen spans -w..w.
 */
static COLD NOINLINE void audit_triangle(const RspVertex *V, const u8 *idx, s32 oneSided, float keepSign,
                                         const Viewport *vp) {
    ProfKindStats *s = &sMix.kinds[sDrawKind];
    const RspVertex *v[3] = { &V[idx[0]], &V[idx[1]], &V[idx[2]] };
    float x[3], y[3], w[3], area;
    s32 k, right = 0, left = 0, top = 0, bottom = 0, behind = 0;
    s->audited++;
    for (k = 0; k < 3; k++) {
        w[k] = v[k]->w;
        x[k] = v[k]->x * vp->scaleX + w[k] * vp->transX;
        y[k] = v[k]->y * vp->scaleY + w[k] * vp->transY;
        right += x[k] > w[k];
        left += x[k] < -w[k];
        top += y[k] > w[k];
        bottom += y[k] < -w[k];
        behind += w[k] <= 1e-3f;
    }
    if (right == 3 || left == 3 || top == 3 || bottom == 3 || behind == 3) {
        s->offscreen++;
        return;
    }
    if (oneSided) {
        const RspVertex *a = v[0], *b = v[1], *c = v[2];
        float det = a->x * (b->y * c->w - c->y * b->w) - a->y * (b->x * c->w - c->x * b->w) +
                    a->w * (b->x * c->y - c->x * b->y);
        if (!(det * keepSign > 0.0f)) {
            s->backface++;
            return;
        }
    }
    area = audit_area(x, y, w, behind);
    if (area < 0.0f) {
        s->offscreen++; // Off the screen past a corner, or not in front of the camera
        return;
    }
    if (area < 1.0f) {
        s->tiny++;
        return;
    }
    s->areaPx += area;
}

/* Vertices loaded with fog off get their fog factor now that fog is on (rare: load_vertices does the rest). */
static NOINLINE void fog_late_vertices(void) {
    s32 i;
    for (i = 0; i < MAX_VERTICES; i++) {
        if (!g.verts[i].fogValid) {
            vertex_fog(&g.verts[i]);
            g.verts[i].fogValid = TRUE;
        }
    }
    g.vertsWithoutFog = FALSE;
}

/*
 * The batch vertices made so far for each of the RSP's vertices in the triangle command being drawn: a DKR triangle
 * carries its own texture coordinates for each corner, so a vertex is shared only between corners with the same
 * ones. In the game's models about half the corners are such repeats, nearly always among the last few uses.
 * The entries are only valid for the batch generation they were made in (sBatchGeneration): the counts are cleared
 * when a triangle command starts and again when its batch is flushed (shared_vertices_clear), which costs less than
 * a generation check at every corner.
 */
#define SHARED_PER_VERTEX 4
typedef struct SharedVertex {
    u32 key[SHARED_PER_VERTEX]; // Texture coordinates, as the triangle holds them
    u16 index[SHARED_PER_VERTEX];
} SharedVertex;
/* One object, so that the corner loop reaches the entries and the counts from one base register. */
static struct {
    SharedVertex entries[MAX_VERTICES];
    u32 countWords[MAX_VERTICES / 4]; // The counts (a byte each), as words for clearing
} sShared;
#define sSharedCount ((u8 *) sShared.countWords)

/* Word stores rather than a library memset (see draw_states_equal); out of line, so that there is one copy. */
static NOINLINE HOT void shared_vertices_clear(void) {
    u32 i;
#pragma GCC unroll 16
    for (i = 0; i < ARRAY_COUNT(sShared.countWords); i++) {
        sShared.countWords[i] = 0;
    }
}

/* Whether a flat triangle reaches both sides of the N64 screen (a full screen picture), as gfx_flat_x sees them. */
static NOINLINE s32 flat_triangle_spans_screen(const RspVertex *V, const u8 idx[3], const Viewport *vp) {
    s32 k, left = FALSE, right = FALSE;
    for (k = 0; k < 3; k++) {
        const RspVertex *v = &V[idx[k]];
        float x = v->x * vp->scaleX + v->w * vp->transX, edge = 0.99f * (v->w < 0.0f ? -v->w : v->w);
        left |= x <= -edge;
        right |= x >= edge;
    }
    return left && right;
}

/******************************** GPU vertex maths (P30) and meshes (P31, P34) ********************************/

/*
 * The batch of model triangles waiting to be drawn (gfxb_draw_model): like sBatchVerts, but the game's own vertices,
 * one per vertex and texture coordinates used, with the matrix and texture factors they share (sModelParams). Only
 * one of the two batches holds triangles at a time, so the draws keep their order.
 */
static GfxModelVertex sModelVerts[MAX_BATCH_VERTICES];
static u16 sModelIndices[MAX_BATCH_TRIANGLES * 3];
static s32 sModelVertices;
static GfxModelParams sModelParams;

#ifdef PORT_GFX_REFERENCE
void refb_draw_model(const GfxDrawState *state, const GfxModelParams *params, const GfxModelVertex *verts, int numVerts,
                     const unsigned short *indices, int numTriangles);
#endif

static COLD void flush_model_batch(void) {
    u32 part;
    if (sModelCount == 0) {
        return;
    }
    if (sFrameCount == sTraceFrame) {
        trace_state(&sModelState, sModelCount);
        plat_log("    model batch, %d vertices", (int) sModelVertices);
    }
    part = walk_switch(WALK_DRAWS);
    if (!opaque_sortable(&sModelState)) {
        OPAQUE_FLUSH();
    }
    gfx_split_draw_model(&sModelState, &sModelParams, sModelVerts, sModelVertices, sModelIndices, sModelCount);
    prof_count(PROF_TRIANGLES, sModelCount);
    prof_count(PROF_DRAWS, 1);
    sMix.kinds[sDrawKind].draws++;
    sMix.kinds[sDrawKind].tris += sModelCount;
    REF_CALL(refb_draw_model(&sModelState, &sModelParams, sModelVerts, sModelVertices, sModelIndices, sModelCount));
    walk_switch(part);
    sModelCount = 0;
    sModelVertices = 0;
    sFxJoinOpen = FALSE;
    sBatchGeneration++;
}

/* Starts a triangle in the model batch of this state and these parameters (flushing whatever batch is in the way) and
 * returns where its indices go. */
static u16 *model_triangle(const GfxDrawState *state, const GfxModelParams *params) {
    if (sBatchCount > 0 || sMeshPartCount > 0) {
        flush_batch();
    }
    if (sModelCount > 0 && (sModelCount >= MAX_BATCH_TRIANGLES || sModelVertices + 3 > MAX_BATCH_VERTICES ||
                            !draw_states_equal(state, &sModelState) ||
                            __builtin_memcmp(params, &sModelParams, sizeof(*params)) != 0)) {
        flush_model_batch();
    }
    if (sModelCount == 0) {
        sModelState = *state;
        sModelParams = *params;
    }
    return &sModelIndices[sModelCount++ * 3];
}

/* A pending load's box in model space. */
static void pending_box(PendingLoad *pl) {
    const Vertex *v = pl->src;
    s32 i, k;
    if (pl->boxed) {
        return;
    }
    pl->boxMin[0] = pl->boxMax[0] = v[0].x;
    pl->boxMin[1] = pl->boxMax[1] = v[0].y;
    pl->boxMin[2] = pl->boxMax[2] = v[0].z;
    for (i = 1; i < pl->count; i++) {
        s16 c[3] = { v[i].x, v[i].y, v[i].z };
        for (k = 0; k < 3; k++) {
            if (c[k] < pl->boxMin[k]) {
                pl->boxMin[k] = c[k];
            }
            if (c[k] > pl->boxMax[k]) {
                pl->boxMax[k] = c[k];
            }
        }
    }
    pl->boxed = TRUE;
}

/* The texture factors of the model parameters for one texture axis (see tex_axis_coord). */
static void tex_axis_factors(const TexAxis *a, float *scale, float *offset) {
    float inv = a->divide ? 1.0f / a->size : 1.0f; // A power-of-two size is already folded in (tex_axis_init)
    *scale = a->scale * inv;
    *offset = -a->offset * inv;
}

/*
 * Meshes (roadmap items P31, DKR_TRACK_MESH, and P34, DKR_MODEL_MESH). A triangle command drawn by the GPU path builds
 * the same model vertices and indices from the same game data every frame: the track's segments never change, and
 * neither do most objects' models. So the first time a command is seen its vertices and indices are copied once to
 * memory the GPU reads (gfxb_mesh_create), and from then on it is drawn from there with the frame's matrix and
 * textures, with no work per vertex. An entry is keyed by the command's triangle and vertex data, and checked each
 * frame against a hash of that data, so a level loaded at the same address, or an animated model that rewrites its
 * vertices, is noticed; a command whose data keeps changing (MESH_DYNAMIC_AFTER times) is no longer recorded.
 * Track geometry is told from the rest by its vertices lying in the level model's segments.
 */
#define MESH_TABLE_SIZE 4096
#define MESH_PROBES 8
#define MESH_MAX_RUNS 8
#define MESH_DYNAMIC_AFTER 3
#define MESH_UNUSED_FRAMES 600
#define MESH_MAX_BYTES (6 * 1024 * 1024)

typedef struct MeshRun {
    u16 firstIndex, numTriangles;
    u8 doubleSided;
} MeshRun;

typedef struct MeshEntry {
    const Triangle *tris;
    const Vertex *src;
    u16 numTris;
    u8 dest, numVerts;
    u32 hash;
    u32 lastFrame;
    void *mesh; // NULL while not recorded
    u32 bytes;
    u8 used, level, changes, dynamic;
    u8 numRuns;
    MeshRun runs[MESH_MAX_RUNS];
} MeshEntry;

static MeshEntry sMeshes[MESH_TABLE_SIZE];
static u32 sMeshBytes;
static s32 sTrackMesh, sModelMesh; // This frame's DKR_TRACK_MESH and DKR_MODEL_MESH
static u32 sMeshStats[4];          // Draws from meshes, meshes made, commands not recorded, data changes

extern LevelModel *gCurrentLevelModel;

static s32 is_level_vertex(const Vertex *v) {
    s32 i;
    if (gCurrentLevelModel == NULL) {
        return FALSE;
    }
    for (i = 0; i < gCurrentLevelModel->numberOfSegments; i++) {
        const LevelModelSegment *segment = &gCurrentLevelModel->segments[i];
        if (v >= segment->vertices && v < segment->vertices + segment->numberOfVertices) {
            return TRUE;
        }
    }
    return FALSE;
}

static u32 mesh_hash(const Triangle *tris, s32 numTris, const Vertex *src, s32 numVerts) {
    const u32 *t = (const u32 *) tris;
    const u16 *v = (const u16 *) src;
    u32 h = 2166136261u ^ (u32) numTris, i, n;
    for (i = 0, n = numTris * (sizeof(Triangle) / 4); i < n; i++) {
        h = (h ^ t[i]) * 16777619u;
    }
    for (i = 0, n = numVerts * (sizeof(Vertex) / 2); i < n; i++) {
        h = (h ^ v[i]) * 16777619u;
    }
    return h;
}

static void mesh_drop(MeshEntry *e) {
    if (e->mesh != NULL) {
        flush_mesh_batch(); // Its parts may be waiting to be drawn
        gfx_split_mesh_free(e->mesh);
        sMeshBytes -= e->bytes;
    }
    __builtin_memset(e, 0, sizeof(*e));
}

/* Drops every mesh at once: with meshes off their memory is better left to textures (the switch bench turns them off
 * between races, and an Old 3DS has little linear memory to spare). */
static COLD void mesh_drop_all(void) {
    u32 i;
    for (i = 0; i < MESH_TABLE_SIZE; i++) {
        if (sMeshes[i].used) {
            mesh_drop(&sMeshes[i]);
        }
    }
}

/* Frees the meshes of commands not drawn for a while (a level left, an object gone), a part of the table a frame. */
static void mesh_age(void) {
    static u32 sNext;
    u32 i;
    for (i = 0; i < MESH_TABLE_SIZE / 64; i++, sNext++) {
        MeshEntry *e = &sMeshes[sNext % MESH_TABLE_SIZE];
        if (e->used && (u32) sFrameCount - e->lastFrame > MESH_UNUSED_FRAMES) {
            mesh_drop(e);
        }
    }
}

/* Builds a command's model vertices and indices into sModelVerts/sModelIndices (as the model batch would, sharing
 * corners with the same texture coordinates), with runs of triangles of the same culling. Returns FALSE if it has
 * more runs than an entry holds. */
static s32 mesh_build(const Triangle *tris, s32 count, const PendingLoad *pl, MeshEntry *e, s32 *numVerts) {
    s32 i, k, verts = 0, indices = 0;
    sBatchGeneration++;
    shared_vertices_clear();
    e->numRuns = 0;
    for (i = 0; i < count; i++) {
        const Triangle *t = &tris[i];
        const TexCoords *uv[3] = { &t->uv0, &t->uv1, &t->uv2 };
        u8 idx[3] = { t->vi0, t->vi1, t->vi2 };
        u8 doubleSided = (t->flags & BACKFACE_DRAW) != 0;
        if (e->numRuns == 0 || e->runs[e->numRuns - 1].doubleSided != doubleSided) {
            if (e->numRuns == MESH_MAX_RUNS) {
                return FALSE;
            }
            e->runs[e->numRuns].firstIndex = indices;
            e->runs[e->numRuns].numTriangles = 0;
            e->runs[e->numRuns].doubleSided = doubleSided;
            e->numRuns++;
        }
        e->runs[e->numRuns - 1].numTriangles++;
        for (k = 0; k < 3; k++) {
            SharedVertex *shared = &sShared.entries[idx[k]];
            u32 key = ((u32) (u16) uv[k]->u << 16) | (u16) uv[k]->v;
            const Vertex *s = &pl->src[idx[k] - pl->dest];
            GfxModelVertex *v;
            s32 q, n;
            n = sSharedCount[idx[k]];
            for (q = 0; q < n; q++) {
                if (shared->key[q] == key) {
                    break;
                }
            }
            if (q < n) {
                sModelIndices[indices++] = shared->index[q];
                continue;
            }
            if (n < SHARED_PER_VERTEX) {
                shared->key[n] = key;
                shared->index[n] = (u16) verts;
                sSharedCount[idx[k]] = n + 1;
            }
            v = &sModelVerts[verts];
            v->x = s->x;
            v->y = s->y;
            v->z = s->z;
            v->one = 1;
            v->u = uv[k]->u;
            v->v = uv[k]->v;
            v->r = s->r;
            v->g = s->g;
            v->b = s->b;
            v->a = s->a;
            sModelIndices[indices++] = (u16) verts++;
        }
    }
    *numVerts = verts;
    return TRUE;
}

/*
 * The batch of mesh parts waiting to be drawn: runs of recorded meshes with the same state and parameters (most of a
 * track's commands with one texture), drawn by the backend as one draw.
 */
#define MESH_BATCH_TRIANGLES 4096
static GfxMeshPart sMeshParts[GFX_MAX_MESH_PARTS];
static s32 sMeshTriangles;

static COLD void flush_mesh_batch(void) {
    u32 part;
    if (sMeshPartCount == 0) {
        return;
    }
    if (sFrameCount == sTraceFrame) {
        trace_state(&sModelState, sMeshTriangles);
        plat_log("    mesh batch, %d parts", (int) sMeshPartCount);
    }
    part = walk_switch(WALK_DRAWS);
    if (!opaque_sortable(&sModelState)) {
        OPAQUE_FLUSH();
    }
    gfx_split_draw_meshes(&sModelState, &sModelParams, sMeshParts, sMeshPartCount);
    prof_count(PROF_TRIANGLES, sMeshTriangles);
    prof_count(PROF_DRAWS, 1);
    sMix.kinds[sDrawKind].draws++;
    sMix.kinds[sDrawKind].tris += sMeshTriangles;
    walk_switch(part);
    sMeshPartCount = 0;
    sMeshTriangles = 0;
}

/* Adds triangles of a mesh to the mesh batch (flushing whatever batch is in the way). */
static void mesh_part(const GfxDrawState *state, const GfxModelParams *params, void *mesh, s32 firstIndex,
                      s32 numTriangles) {
    GfxMeshPart *last;
    if (sBatchCount > 0 || sModelCount > 0) {
        flush_batch();
    }
    if (sMeshPartCount > 0 &&
        (sMeshPartCount == GFX_MAX_MESH_PARTS || sMeshTriangles + numTriangles > MESH_BATCH_TRIANGLES ||
         !draw_states_equal(state, &sModelState) || __builtin_memcmp(params, &sModelParams, sizeof(*params)) != 0)) {
        flush_mesh_batch();
    }
    if (sMeshPartCount == 0) {
        sModelState = *state;
        sModelParams = *params;
    }
    last = sMeshPartCount > 0 ? &sMeshParts[sMeshPartCount - 1] : NULL;
    if (last != NULL && last->mesh == mesh && last->firstIndex + last->numTriangles * 3 == firstIndex) {
        last->numTriangles += numTriangles;
    } else {
        last = &sMeshParts[sMeshPartCount++];
        last->mesh = mesh;
        last->firstIndex = firstIndex;
        last->numTriangles = numTriangles;
    }
    sMeshTriangles += numTriangles;
}

/*
 * Draws the command from its mesh, recording the mesh first if this is the first time (or its data changed). Returns
 * FALSE when it isn't to be drawn that way (meshes off for its kind, too big, data that keeps changing, out of room),
 * for the model batch to draw it.
 */
static s32 mesh_triangles(const Triangle *tris, s32 count, const PendingLoad *pl, const GfxDrawState *baseState,
                          const GfxModelParams *params, u8 frontCull) {
    MeshEntry *e = NULL, *freeSlot = NULL;
    u32 slot = ((uintptr_t) tris >> 4) % MESH_TABLE_SIZE, hash, i;
    GfxDrawState state;
    s32 level;

    if (count > MAX_BATCH_TRIANGLES || pl->count > MAX_VERTICES) {
        return FALSE;
    }
    for (i = 0; i < MESH_PROBES; i++) {
        MeshEntry *c = &sMeshes[(slot + i) % MESH_TABLE_SIZE];
        if (c->used && c->tris == tris && c->src == pl->src && c->numTris == count &&
            c->dest == pl->dest && c->numVerts == pl->count) {
            e = c;
            break;
        }
        if (!c->used && freeSlot == NULL) {
            freeSlot = c;
        }
    }
    if (e == NULL) {
        if (freeSlot == NULL) {
            return FALSE;
        }
        level = is_level_vertex(pl->src);
        if (!(level ? sTrackMesh : sModelMesh)) {
            return FALSE; // Not recorded, and not remembered either: the check is cheap.
        }
        e = freeSlot;
        e->used = TRUE;
        e->tris = tris;
        e->src = pl->src;
        e->numTris = count;
        e->dest = pl->dest;
        e->numVerts = pl->count;
        e->level = level;
        e->hash = 0;
    } else if (!(e->level ? sTrackMesh : sModelMesh)) {
        return FALSE;
    }
    e->lastFrame = sFrameCount;
    if (e->dynamic) {
        return FALSE;
    }
    hash = mesh_hash(tris, count, pl->src, pl->count);
    if (e->mesh == NULL || hash != e->hash) {
        s32 numVerts;
        if (e->mesh != NULL) {
            sMeshStats[3]++;
            flush_mesh_batch();
            gfx_split_mesh_free(e->mesh);
            sMeshBytes -= e->bytes;
            e->mesh = NULL;
            if (++e->changes >= MESH_DYNAMIC_AFTER) {
                e->dynamic = TRUE;
                sMeshStats[2]++;
                return FALSE;
            }
        }
        if (sModelCount > 0) {
            flush_model_batch(); // mesh_build works in the batch's arrays
        }
        if (!mesh_build(tris, count, pl, e, &numVerts)) {
            e->dynamic = TRUE;
            sMeshStats[2]++;
            return FALSE;
        }
        e->bytes = numVerts * sizeof(GfxModelVertex) + count * 3 * sizeof(u16);
        if (sMeshBytes + e->bytes > MESH_MAX_BYTES ||
            (e->mesh = gfxb_mesh_create(sModelVerts, numVerts, sModelIndices, count * 3)) == NULL) {
            return FALSE; // Out of room: tried again next frame, once old ones may have gone.
        }
        sMeshBytes += e->bytes;
        e->hash = hash;
        sMeshStats[1]++;
    }
    state = *baseState;
    for (i = 0; i < e->numRuns; i++) {
        state.cullMode = e->runs[i].doubleSided ? 0 : frontCull;
        mesh_part(&state, params, e->mesh, e->runs[i].firstIndex, e->runs[i].numTriangles);
        sMeshStats[0]++;
    }
    return TRUE;
}

/* A model draw's matrix: the vertices' matrix m with the N64 viewport folded in (clip space, gfx_backend.h). */
static void model_params_matrix(float (*m)[4], GfxModelParams *params) {
    Viewport vp;
    s32 i;
    viewport_init(&vp);
    for (i = 0; i < 4; i++) {
        params->mtx[i][0] = m[i][0] * vp.scaleX + m[i][3] * vp.transX;
        params->mtx[i][1] = m[i][1] * vp.scaleY + m[i][3] * vp.transY;
        params->mtx[i][2] = m[i][2];
        params->mtx[i][3] = m[i][3];
    }
}

/* The rest of a model draw's parameters: texture coordinate factors from the tiles of the state's textures, and the
 * fog (when G_FOG is set) with these factors. */
/* model_params_rest with the tiles and fog given (a native material's, native_wave). */
static void model_params_tiles(const GfxDrawState *state, const Tile *tiles, s32 fog, s16 fogMul, s16 fogOffset,
                               GfxModelParams *params) {
    s32 i;
    for (i = 0; i < 4; i++) {
        params->texScale[i] = 0.0f;
        params->texOffset[i] = 0.0f;
    }
    for (i = 0; i < 2; i++) {
        if (state->textures[i] != NULL) {
            const Tile *tile = &tiles[i];
            float shift = texel_centre_shift(state->textures[i]);
            TexAxis u, v;
            tex_axis_init(&u, tile->shifts, tile->uls, state->textures[i]->width, shift);
            tex_axis_init(&v, tile->shiftt, tile->ult, state->textures[i]->height, shift);
            tex_axis_factors(&u, &params->texScale[i * 2], &params->texOffset[i * 2]);
            tex_axis_factors(&v, &params->texScale[i * 2 + 1], &params->texOffset[i * 2 + 1]);
        }
    }
    params->fog = fog != 0;
    params->fogMul = params->fog ? fogMul : 0;
    params->fogOffset = params->fog ? fogOffset : 0;
    params->pad[0] = params->pad[1] = params->pad[2] = 0;
    params->light[0] = params->light[1] = params->light[2] = params->light[3] = 0.0f;
}

static void model_params_rest(const GfxDrawState *state, s16 fogMul, s16 fogOffset, GfxModelParams *params) {
    model_params_tiles(state, g.tiles, (g.geometryMode & G_FOG) != 0, fogMul, fogOffset, params);
}

/*
 * Draws a triangle command with GPU vertex maths, if every corner is one of the pending load's vertices and the
 * backend takes the load's box (else returns FALSE, for the CPU path). Returns TRUE when it is done: drawn, or wholly
 * outside the guard band, which the CPU path would have dropped too.
 */
static COLD s32 model_triangles(const Triangle *tris, s32 count, s32 textured) {
    GfxDrawState state;
    GfxModelParams params;
    PendingLoad *pl;
    s32 i, k, first, verdict;
    u32 generation;
    u8 frontCull = g.vpScale[0] < 0.0f ? 2 : 1, batchedCull = 0xFF, l;

    if (count <= 0 || tris[0].vi0 >= MAX_VERTICES || (l = sSlotLoad[tris[0].vi0]) == NO_LOAD) {
        return FALSE;
    }
    for (i = 0; i < count; i++) {
        if (tris[i].vi0 >= MAX_VERTICES || tris[i].vi1 >= MAX_VERTICES || tris[i].vi2 >= MAX_VERTICES ||
            sSlotLoad[tris[i].vi0] != l || sSlotLoad[tris[i].vi1] != l || sSlotLoad[tris[i].vi2] != l) {
            return FALSE;
        }
    }
    pl = &sLoads[l];
    first = pl->dest;
    model_params_matrix(pl->m, &params);
    pending_box(pl);
    verdict = gfxb_model_check(params.mtx, pl->boxMin, pl->boxMax);
    if (sFrameCount == sTraceFrame) {
        plat_log("  MODEL %d tris, load %d of %d at %d, box %d %d %d .. %d %d %d: %s", (int) count, (int) l,
                 (int) pl->count, (int) pl->dest, pl->boxMin[0], pl->boxMin[1], pl->boxMin[2], pl->boxMax[0],
                 pl->boxMax[1], pl->boxMax[2],
                 verdict == GFX_MODEL_HIDDEN ? "hidden" : verdict == GFX_MODEL_GPU ? "GPU" : "CPU");
    }
    if (verdict == GFX_MODEL_HIDDEN) {
        return TRUE;
    }
    if (verdict != GFX_MODEL_GPU) {
        return FALSE;
    }

    if (!sTriStateValid) {
        build_draw_state(&sTriState, FALSE);
        sTriStateValid = TRUE;
    }
    state = sTriState;
    if (!textured) {
        state.textures[0] = NULL;
        state.textures[1] = NULL;
    }
    state.flat = 0;
    // Fog worked out when the vertices came uses that time's settings, as load_vertices_now does
    model_params_rest(&state, pl->fog ? pl->fogMul : g.fogMul, pl->fog ? pl->fogOffset : g.fogOffset, &params);
    if (pl->lit) {
        params.pad[0] = 1;
        __builtin_memcpy(params.light, pl->light, sizeof(params.light));
    }

    if ((sTrackMesh || sModelMesh) && !REF_ACTIVE() && mesh_triangles(tris, count, pl, &state, &params, frontCull)) {
        return TRUE;
    }

    sBatchGeneration++;
    generation = sBatchGeneration;
    shared_vertices_clear();
    for (i = 0; i < count; i++) {
        const Triangle *t = &tris[i];
        const TexCoords *uv[3] = { &t->uv0, &t->uv1, &t->uv2 };
        u8 idx[3] = { t->vi0, t->vi1, t->vi2 };
        u16 *out;

        state.cullMode = (t->flags & BACKFACE_DRAW) ? 0 : frontCull;
        if (state.cullMode == batchedCull && sModelCount > 0 && sModelCount < MAX_BATCH_TRIANGLES &&
            sModelVertices + 3 <= MAX_BATCH_VERTICES) {
            out = &sModelIndices[sModelCount++ * 3];
        } else {
            out = model_triangle(&state, &params);
            batchedCull = state.cullMode;
            if (sBatchGeneration != generation) { // A batch was flushed: its vertices are gone
                generation = sBatchGeneration;
                shared_vertices_clear();
            }
        }
        for (k = 0; k < 3; k++) {
            SharedVertex *shared = &sShared.entries[idx[k]];
            u32 key = ((u32) (u16) uv[k]->u << 16) | (u16) uv[k]->v;
            const Vertex *s = &pl->src[idx[k] - first];
            GfxModelVertex *v;
            s32 q, n;

            n = sSharedCount[idx[k]];
            for (q = 0; q < n; q++) {
                if (shared->key[q] == key) {
                    break;
                }
            }
            if (q < n) {
                out[k] = shared->index[q];
                continue;
            }
            out[k] = (u16) sModelVertices;
            if (n < SHARED_PER_VERTEX) {
                shared->key[n] = key;
                shared->index[n] = out[k];
                sSharedCount[idx[k]] = n + 1;
            }
            v = &sModelVerts[sModelVertices++];
            v->x = s->x;
            v->y = s->y;
            v->z = s->z;
            v->one = 1;
            v->u = uv[k]->u;
            v->v = uv[k]->v;
            v->r = s->r;
            v->g = s->g;
            v->b = s->b;
            v->a = s->a;
        }
    }
    return TRUE;
}

/******************************** Native track (NR4) ********************************/

/*
 * Roadmap NR4 (DKR_NATIVE_TRACK, port_drawtag.h): the level's geometry drawn the way a 3DS game draws its world. A
 * track batch (one vertex load and its triangles, tagged PORT_TRACK_TAG by render_level_segment) is copied once,
 * the first time it is drawn, into the GPU's mesh arena as model vertices and indices (mesh_build, as P31 makes
 * them), with its box. Most of the track never changes while a level is loaded, so unlike P31's meshes nothing is hashed
 * or compared per frame; the table is emptied when another level loads (gPortLevelLoads). The batches the game does
 * change in place (texture scrolls, reported by port_tris_changed) are left to the walk for the rest of the level
 * (track_tris_mark), so they keep moving and aren't made again every frame. Each frame a batch costs a
 * box test (gfxb_model_check: drawn by the GPU, left out, or near the camera and left to the CPU path, which keeps
 * its triangles inside the GPU's guard band) and the GPU's vertex shader does the maths.
 *
 * The opaque track is then drawn sorted by material: batches of the TRACK kind with the same draw state and model
 * parameters go into one bucket, whatever segment they come from, and each bucket is one draw when the kind ends.
 * Opaque, depth-writing triangles can be drawn in any order. Decals (painted on what is under them) and anything
 * blended are drawn in their own order after the buckets; a decal left to the CPU path draws the buckets first.
 * The see-through track keeps its order (runs of the same material still share a draw, as mesh_part does).
 */
#define TRACK_TABLE_SIZE 4096 // A power of two
#define TRACK_PROBES 16
#define TRACK_BUCKETS 24
#define TRACK_LATE 48

typedef struct TrackMesh {
    const Triangle *tris; // The key; NULL: unused
    const Vertex *src;
    u32 firstWords[2];    // The first triangle's first words when made (a cheap check against stale pointers)
    u16 numTris;
    u8 numVerts, failed;
    u8 numRuns;
    u8 changed; // The game changes these triangles in place (port_tris_changed): left to the walk for the level
    u8 baked;   // Made by track_bake during the level load
    s16 boxMin[3], boxMax[3];
    u32 hash; // DKR_TRACK_BAKE_CHECK: mesh_hash of the triangles and vertices it was made from
    void *mesh;
    MeshRun runs[MESH_MAX_RUNS];
} TrackMesh;

typedef struct TrackBucket {
    GfxDrawState state;
    GfxModelParams params;
    s32 numParts, numTriangles;
    u32 tkOwner, tkSerial, tkMtx, tkHash; // DKR_TRACK_KEEP: the kept state that made it (0: none), and its hash
    GfxMeshPart parts[GFX_MAX_MESH_PARTS];
} TrackBucket;

static TrackMesh sTrackMeshes[TRACK_TABLE_SIZE];
static u32 sTrackMeshCount, sTrackBytes, sTrackLoads;
static u32 sTrackGen = 1; // Moves when a GPU copy goes (the track kit keeps their addresses)
static s32 sNativeTrack; // This frame's DKR_NATIVE_TRACK (with GPU vertex maths)
static TrackBucket sTrackBuckets[TRACK_BUCKETS];
static s32 sTrackBucketCount;
static TrackBucket sTrackLate[TRACK_LATE]; // In order, one part each unless merged with the one before
static s32 sTrackLateCount;
static u32 sTrackStats[5]; // Batches drawn by the GPU, left out, left to the CPU, meshes made, draws
static u32 sTrackBakedLoads = ~0u; // The gPortLevelLoads track_bake made this table for (~0: none)
static u32 sTrisLevelNop = ~0u;    // PORT_NATIVE_OPS: the level port_nop_static_forget last ran for
static s32 sTrackBaking;           // track_bake is filling the table
static u32 sTrackBakeTrisHead;     // gPortTrisHead when track_bake began (native_tris_take reads the ring from it)
static u32 sTrackNoRoom;           // Meshes left to the walk for the level: the arena was full (baked table)
static u32 sTrackAfterLoad;        // Meshes made after the bake, in this level (DKR_TRACK_BAKE_CHECK's log)
static u32 sTrackRemade;           // Of those, made again because the batch's first words changed (stale)
static u32 sTrackCheckCursor, sTrackCheckCompared, sTrackCheckDiffer, sTrackCheckLogged;

/* Whether a native track bucket still waiting to be drawn (track_flush) uses either texture (texture_in_use). */
static s32 track_buckets_use(const GfxTexture *a, const GfxTexture *b) {
    s32 i;
    if (!sTrackPending) {
        return FALSE;
    }
    for (i = 0; i < sTrackBucketCount + sTrackLateCount; i++) {
        const GfxDrawState *st = i < sTrackBucketCount ? &sTrackBuckets[i].state : &sTrackLate[i - sTrackBucketCount].state;
        if (st->textures[0] == a || st->textures[1] == a || st->textures[0] == b || st->textures[1] == b) {
            return TRUE;
        }
    }
    return FALSE;
}

static COLD void track_drop_all(void) {
    u32 i;
    for (i = 0; i < TRACK_TABLE_SIZE; i++) {
        if (sTrackMeshes[i].mesh != NULL) {
            gfx_split_mesh_free(sTrackMeshes[i].mesh);
        }
    }
    __builtin_memset(sTrackMeshes, 0, sizeof(sTrackMeshes));
    sTrackMeshCount = 0;
    sTrackBytes = 0;
    sTrackGen++;
}

/* At a frame's start (native_tris_take): the game changed these triangles in place (a texture scroll). Their mesh is
 * dropped and the batch left to the walk for the rest of the level. */
static void track_tris_mark(const void *tris) {
    u32 h = (u32) (((size_t) tris >> 4) * 2654435761u) & (TRACK_TABLE_SIZE - 1), i;
    for (i = 0; i < TRACK_PROBES; i++) {
        TrackMesh *c = &sTrackMeshes[(h + i) & (TRACK_TABLE_SIZE - 1)];
        if (c->tris == tris) {
            if (UNLIKELY(sTrackBakeCheck == 2) && c->baked) {
                return; // Rule K6: the check broken on purpose (this invalidation dropped), which it must report
            }
            if (c->mesh != NULL) {
                gfx_split_mesh_free(c->mesh);
                c->mesh = NULL;
                sTrackGen++;
            }
            c->changed = TRUE;
            c->failed = TRUE;
            return;
        }
        if (c->tris == NULL) {
            return;
        }
    }
}

/* Draws one bucket's parts as one draw. */
static void track_draw_bucket(TrackBucket *b) {
    u32 part;
    if (b->numParts == 0) {
        return;
    }
    part = walk_switch(WALK_DRAWS);
    if (!opaque_sortable(&b->state)) {
        OPAQUE_FLUSH();
    }
    gfx_split_draw_meshes(&b->state, &b->params, b->parts, b->numParts);
    prof_count(PROF_TRIANGLES, b->numTriangles);
    prof_count(PROF_DRAWS, 1);
    sMix.kinds[PORT_DRAW_TRACK].draws++;
    sMix.kinds[PORT_DRAW_TRACK].tris += b->numTriangles;
    sTrackStats[4]++;
    walk_switch(part);
    b->numParts = 0;
    b->numTriangles = 0;
}

/*
 * P93 (DKR_TRACK_KEEP, default 0; the owner's ask of 2026-12-23 to make the walk smaller). A track batch cost the
 * walk about 1,000 instructions on the PC's model, 102 times a frame on Whale Bay: its material's state copied with
 * this moment's colours, its texture factors worked out from the tiles, and that state compared with each bucket's
 * until one matched. A material's state only changes with what it takes from the moment (colours, fog, scissor), so
 * each track material keeps it built (TkKeep: the state, the factors, a hash of both), made again when that moment
 * (sTkStateMoment), the texture cache's epoch (sLaneEpoch), the textured bit or the material itself changes. A bucket
 * remembers which kept state made it (tkOwner, tkSerial) and under which matrix (tkMtx), so a batch finds its bucket
 * by comparing those numbers. If none is its own, it looks for one with the same hash and compares that one in full
 * (another material with an equal state: the usual way would share its bucket, and so must this), and else makes a
 * bucket from the kept state. The buckets come out the same, in the same order, with the same parts.
 * DKR_TRACK_KEEP_CHECK=1 (not in release builds; turns the switch on): for each run the state is built the usual way
 * too, and the bucket chosen must be the first whose state equals it, or a new one exactly when none does, made with
 * an equal state ("track keep"). 2 breaks it on purpose (rule K6), once a race: the run is sent to the bucket after
 * its own, which the check must report (the run is then drawn the usual way).
 */
#define TK_SLOTS 128
typedef struct TkKeep {
    GfxDrawState state; // cullMode 0
    GfxModelParams params; // mtx not used
    u32 hash, serial, stateMoment, epoch;
    u16 id; // The material's index + 1; 0: unused
    u8 textured, sortable;
} TkKeep;
static TkKeep sTkKeeps[TK_SLOTS];
static u32 sTkNext, sTkSerial;
static u32 sTkStateMoment = 1, sTkMtxMoment = 1;
static struct TkAmbient {
    u32 prim, env, fog, mtxIndex, mtxGen;
    s16 fogMul, fogOffset, scissor[4];
    u8 lod;
} sTkAmbient;
static u32 sTkStats[5]; // Runs sent by the kept state, the usual way, states made, compared, wrong
static u32 sTkBreakEpoch = ~0u;

/* Moves the moments if what a track batch's state takes from this moment differs from the batch before. */
static inline void track_keep_moment(void) {
    struct TkAmbient *a = &sTkAmbient;
    u32 prim, env, fog;
    __builtin_memcpy(&prim, g.prim, 4);
    __builtin_memcpy(&env, g.env, 4);
    __builtin_memcpy(&fog, g.fogColor, 4);
    if (UNLIKELY(a->mtxIndex != (u32) g.curMatrix || a->mtxGen != sMtxGen)) {
        a->mtxIndex = (u32) g.curMatrix;
        a->mtxGen = sMtxGen;
        sTkMtxMoment++;
    }
    if (UNLIKELY(prim != a->prim || env != a->env || fog != a->fog || a->fogMul != g.fogMul ||
                 a->fogOffset != g.fogOffset || a->lod != g.primLodFrac ||
                 __builtin_memcmp(a->scissor, g.scissor, sizeof(a->scissor)) != 0)) {
        a->prim = prim;
        a->env = env;
        a->fog = fog;
        a->fogMul = g.fogMul;
        a->fogOffset = g.fogOffset;
        a->lod = g.primLodFrac;
        __builtin_memcpy(a->scissor, g.scissor, sizeof(a->scissor));
        sTkStateMoment++;
    }
}

/* A hash of a state (its cull mode left out) and a draw's parameters after the matrix. */
static NOINLINE u32 track_keep_hash(const GfxDrawState *state, const GfxModelParams *params) {
    GfxDrawState st = *state;
    const u32 *w = (const u32 *) &st;
    const u8 *p = (const u8 *) params->texScale;
    u32 h = 2166136261u, i;
    st.cullMode = 0;
    for (i = 0; i < sizeof(st) / 4; i++) {
        h = (h ^ w[i]) * 16777619u;
    }
    for (i = 0; i < sizeof(*params) - __builtin_offsetof(GfxModelParams, texScale); i++) {
        h = (h ^ p[i]) * 16777619u;
    }
    return h;
}
#define TK_CULL_HASH(cull) ((u32) (cull) * 0x9E3779B1u)

/*
 * P93 (DKR_BOX_QUICK, default 0). The box test of a track batch (gfxb_model_check) carries its box's eight corners
 * through the matrix and tests each against the band's four sides and the camera's plane: 88 multiplications, 102
 * times a frame on Whale Bay, with one matrix for all of them. The same answer from the box's centre and extents: on
 * each plane the corners' distances lie between A - R and A + R (A the centre's distance, R the extents against the
 * plane's absolute normal), and the planes of a matrix are kept (sBoxPlanes, made again when the matrix or the band
 * differs). 35 multiplications. Rounding differs from the corners' own sums, so a distance within a margin of 0
 * (BOX_QUICK_EPS of the largest sum it could be made of) decides nothing: that box gets the corners' test.
 * DKR_BOX_QUICK_CHECK=1 (not in release builds; turns the switch on): every box gets the corners' test as well and the
 * two verdicts must be equal ("box quick"). 2 breaks it on purpose (rule K6), once a race: a box inside the band is
 * called left to the CPU, which the check must report. The corners' verdict is the one used in both.
 */
#define BOX_QUICK_EPS 1.0e-4f
static struct BoxPlanes {
    float mtx[4][4];
    float bandX, bandY, nearW;
    float a[5][3], d[5], absA[5][3], sumA[5];
    s32 mode; // gfxb_box_test_band's; -1: none kept
} sBoxPlanes = { .mode = -1 };
static u32 sBoxStats[4]; // Decided quickly, left to the corners, compared, wrong
static u32 sBoxBreakEpoch = ~0u;

static NOINLINE void box_planes_make(const float mtx[4][4]) {
    struct BoxPlanes *p = &sBoxPlanes;
    s32 k, i;
    __builtin_memcpy(p->mtx, mtx, sizeof(p->mtx));
    p->mode = gfxb_box_test_band(&p->bandX, &p->bandY, &p->nearW);
    for (i = 0; i < 3; i++) {
        p->a[0][i] = mtx[i][0] - p->bandX * mtx[i][3];
        p->a[1][i] = -mtx[i][0] - p->bandX * mtx[i][3];
        p->a[2][i] = mtx[i][1] - p->bandY * mtx[i][3];
        p->a[3][i] = -mtx[i][1] - p->bandY * mtx[i][3];
        p->a[4][i] = mtx[i][3];
    }
    p->d[0] = mtx[3][0] - p->bandX * mtx[3][3];
    p->d[1] = -mtx[3][0] - p->bandX * mtx[3][3];
    p->d[2] = mtx[3][1] - p->bandY * mtx[3][3];
    p->d[3] = -mtx[3][1] - p->bandY * mtx[3][3];
    p->d[4] = mtx[3][3] - p->nearW;
    for (k = 0; k < 5; k++) {
        // The margin's scale: every product a corner's sum could hold, band times w and x apart
        float wide = k < 2 ? p->bandX + 1.0f : k < 4 ? p->bandY + 1.0f : 1.0f;
        p->sumA[k] = 0.0f;
        for (i = 0; i < 3; i++) {
            p->absA[k][i] = __builtin_fabsf(p->a[k][i]);
            p->sumA[k] += (k < 4 ? __builtin_fabsf(mtx[i][k >> 1]) : 0.0f) + wide * __builtin_fabsf(mtx[i][3]);
        }
        p->sumA[k] *= BOX_QUICK_EPS;
    }
}

/* gfxb_model_check's verdict for the box, or -1 if a plane is too close to say. */
static inline s32 box_quick(const float mtx[4][4], const short boxMin[3], const short boxMax[3]) {
    struct BoxPlanes *p = &sBoxPlanes;
    float bx, by, nw, c[3], e[3], big, far;
    s32 mode = gfxb_box_test_band(&bx, &by, &nw), k, any = 0, mx;
    if (mode != 2) {
        return mode == 0 ? GFX_MODEL_CPU : GFX_MODEL_GPU;
    }
    if (UNLIKELY(p->mode != 2 || bx != p->bandX || by != p->bandY || nw != p->nearW ||
                 __builtin_memcmp(p->mtx, mtx, sizeof(p->mtx)) != 0)) {
        box_planes_make(mtx);
    }
    mx = 1;
    for (k = 0; k < 3; k++) {
        s32 lo = boxMin[k], hi = boxMax[k], al = lo < 0 ? -lo : lo, ah = hi < 0 ? -hi : hi;
        c[k] = (float) (lo + hi) * 0.5f;
        e[k] = (float) (hi - lo) * 0.5f;
        mx = al > mx ? al : mx;
        mx = ah > mx ? ah : mx;
    }
    big = (float) mx;
    far = __builtin_fabsf(p->mtx[3][0]) + __builtin_fabsf(p->mtx[3][1]) + (bx + by + 2.0f) * __builtin_fabsf(p->mtx[3][3]);
    for (k = 0; k < 4; k++) {
        float A = p->a[k][0] * c[0] + p->a[k][1] * c[1] + p->a[k][2] * c[2] + p->d[k];
        float R = p->absA[k][0] * e[0] + p->absA[k][1] * e[1] + p->absA[k][2] * e[2];
        float T = p->sumA[k] * big + BOX_QUICK_EPS * far;
        float lo = A - R, hi = A + R;
        if (lo > T) {
            return GFX_MODEL_HIDDEN; // Every corner beyond this side
        }
        if (lo > -T) {
            return -1;
        }
        if (hi > T) {
            any = 1;
        } else if (hi > -T) {
            return -1;
        }
    }
    {
        float A = p->a[4][0] * c[0] + p->a[4][1] * c[1] + p->a[4][2] * c[2] + p->d[4];
        float R = p->absA[4][0] * e[0] + p->absA[4][1] * e[1] + p->absA[4][2] * e[2];
        float T = p->sumA[4] * big + BOX_QUICK_EPS * (far + nw);
        if (A - R < -T) {
            any = 1; // A corner behind
        } else if (A - R <= T) {
            return -1;
        }
    }
    return any ? GFX_MODEL_CPU : GFX_MODEL_GPU;
}

/* A track batch's box test (DKR_BOX_QUICK). */
static inline s32 track_box_check(const float mtx[4][4], const short boxMin[3], const short boxMax[3]) {
    s32 quick = box_quick(mtx, boxMin, boxMax);
#if PLAT_DEBUG_TOOLS
    if (UNLIKELY(sBoxQuickCheck)) {
        s32 exact = gfxb_model_check(mtx, boxMin, boxMax);
        if (quick >= 0) {
            if (sBoxQuickCheck == 2 && quick == GFX_MODEL_GPU && sBoxBreakEpoch != plat_checks_epoch()) {
                sBoxBreakEpoch = plat_checks_epoch();
                quick = GFX_MODEL_CPU; // Rule K6
            }
            sBoxStats[2]++;
            sBoxStats[3] += quick != exact;
            plat_check_report("box quick", quick != exact);
            sBoxStats[0]++;
        } else {
            sBoxStats[1]++;
        }
        return exact;
    }
#endif
    if (quick >= 0) {
        sBoxStats[0]++;
        return quick;
    }
    sBoxStats[1]++;
    return gfxb_model_check(mtx, boxMin, boxMax);
}

static COLD void track_keep_log(void) {
    if (sBoxQuick) {
        plat_log("box quick (DKR_BOX_QUICK): %lu boxes decided from the centre, %lu left to the corners; check %lu "
                 "compared, %lu wrong (600 frames)",
                 (unsigned long) sBoxStats[0], (unsigned long) sBoxStats[1], (unsigned long) sBoxStats[2],
                 (unsigned long) sBoxStats[3]);
        __builtin_memset(sBoxStats, 0, sizeof(sBoxStats));
    }
    if (!sTrackKeep) {
        return;
    }
    plat_log("track keep (DKR_TRACK_KEEP): %lu runs by the kept state, %lu the usual way, %lu states made; check %lu "
             "compared, %lu wrong (600 frames)",
             (unsigned long) sTkStats[0], (unsigned long) sTkStats[1], (unsigned long) sTkStats[2],
             (unsigned long) sTkStats[3], (unsigned long) sTkStats[4]);
    __builtin_memset(sTkStats, 0, sizeof(sTkStats));
}

/* Draws what the sorted track holds back: the buckets, then the late parts in their order. */
static NOINLINE void track_flush(void) {
    s32 i;
    if (!sTrackPending) {
        return;
    }
    flush_batch();
    for (i = 0; i < sTrackBucketCount; i++) {
        track_draw_bucket(&sTrackBuckets[i]);
    }
    sTrackBucketCount = 0;
    for (i = 0; i < sTrackLateCount; i++) {
        track_draw_bucket(&sTrackLate[i]);
    }
    sTrackLateCount = 0;
    sTrackPending = FALSE;
}

static void bucket_add(TrackBucket *b, void *mesh, s32 firstIndex, s32 numTriangles) {
    GfxMeshPart *last = b->numParts > 0 ? &b->parts[b->numParts - 1] : NULL;
    if (last != NULL && last->mesh == mesh && last->firstIndex + last->numTriangles * 3 == firstIndex) {
        last->numTriangles += numTriangles;
    } else {
        last = &b->parts[b->numParts++];
        last->mesh = mesh;
        last->firstIndex = firstIndex;
        last->numTriangles = numTriangles;
    }
    b->numTriangles += numTriangles;
}

static inline s32 bucket_is(const TrackBucket *b, const GfxDrawState *state, const GfxModelParams *params) {
    return b->state.textures[0] == state->textures[0] && b->state.cullMode == state->cullMode &&
           draw_states_equal(state, &b->state) && __builtin_memcmp(params, &b->params, sizeof(*params)) == 0;
}

/* Whether the order of these triangles among the opaque track's doesn't matter. */
static inline s32 track_sortable(const GfxDrawState *state) {
    return state->blend == GFX_BLEND_OPAQUE && state->depthTest && state->depthWrite && !state->decal;
}

/* Queues a run of a track mesh's triangles: in a bucket when sortable, else in order after them. */
static void track_part(const GfxDrawState *state, const GfxModelParams *params, void *mesh, s32 firstIndex,
                       s32 numTriangles) {
    TrackBucket *b = NULL;
    s32 i;
    if (sBatchCount > 0 || sModelCount > 0 || sMeshPartCount > 0) {
        flush_batch(); // The CPU path's waiting triangles go first (they came first)
    }
    if (track_sortable(state)) {
        for (i = 0; i < sTrackBucketCount; i++) {
            if (bucket_is(&sTrackBuckets[i], state, params)) {
                b = &sTrackBuckets[i];
                break;
            }
        }
        if (b == NULL) {
            if (sTrackBucketCount == TRACK_BUCKETS) {
                // Full: the fullest is drawn now (opaque, so early is fine) and takes the new material.
                s32 best = 0;
                for (i = 1; i < TRACK_BUCKETS; i++) {
                    if (sTrackBuckets[i].numTriangles > sTrackBuckets[best].numTriangles) {
                        best = i;
                    }
                }
                b = &sTrackBuckets[best];
                track_draw_bucket(b);
            } else {
                b = &sTrackBuckets[sTrackBucketCount++];
                b->numParts = 0;
                b->numTriangles = 0;
            }
            b->state = *state;
            b->params = *params;
            if (UNLIKELY(sTrackKeep)) {
                b->tkOwner = 0;
                b->tkHash = track_keep_hash(state, params) ^ TK_CULL_HASH(state->cullMode);
            }
        }
    } else {
        if (sTrackLateCount > 0 && bucket_is(&sTrackLate[sTrackLateCount - 1], state, params)) {
            b = &sTrackLate[sTrackLateCount - 1];
        } else {
            if (sTrackLateCount == TRACK_LATE) {
                track_flush();
            }
            b = &sTrackLate[sTrackLateCount++];
            b->numParts = 0;
            b->numTriangles = 0;
            b->state = *state;
            b->params = *params;
        }
    }
    if (b->numParts == GFX_MAX_MESH_PARTS || b->numTriangles + numTriangles > MESH_BATCH_TRIANGLES) {
        if (b >= sTrackLate) {
            track_flush(); // Keeps the late parts' order
            b = &sTrackLate[sTrackLateCount++];
            b->numParts = 0;
            b->numTriangles = 0;
            b->state = *state;
            b->params = *params;
        } else {
            track_draw_bucket(b);
        }
    }
    bucket_add(b, mesh, firstIndex, numTriangles);
    sTrackPending = TRUE;
}

/* The table entry for these triangles, made if need be; NULL if they are to be left to the walk. */
static NOINLINE TrackMesh *track_find(const Triangle *tris, s32 count, const Vertex *src, s32 numVerts) {
    u32 h = (u32) (((size_t) tris >> 4) * 2654435761u) & (TRACK_TABLE_SIZE - 1), i;
    TrackMesh *e = NULL;
    PendingLoad pl;
    MeshEntry built;
    s32 corners, k;
    u32 words[2];
    __builtin_memcpy(words, tris, sizeof(words));
    for (i = 0; i < TRACK_PROBES; i++) {
        TrackMesh *c = &sTrackMeshes[(h + i) & (TRACK_TABLE_SIZE - 1)];
        if (c->tris == tris) {
            if (c->changed) {
                return NULL; // Changed by the game in place: the walk draws it (track_tris_mark)
            }
            if (c->src == src && c->numTris == count && c->numVerts == numVerts && c->firstWords[0] == words[0] &&
                c->firstWords[1] == words[1]) {
                return c->failed ? NULL : c;
            }
            e = c; // Stale (memory reused): made again
            if (!sTrackBaking && sTrackBakedLoads == gPortLevelLoads) {
                sTrackRemade++; // (counted again below as made after the load)
            }
            if (e->mesh != NULL) {
                gfx_split_mesh_free(e->mesh);
                e->mesh = NULL;
                sTrackGen++;
            }
            break;
        }
        if (c->tris == NULL) {
            e = c;
            sTrackMeshCount++;
            break;
        }
    }
    if (e == NULL) {
        return NULL; // Table crowded here: the walk draws it
    }
    __builtin_memset(e, 0, sizeof(*e));
    e->tris = tris;
    e->src = src;
    e->numTris = (u16) count;
    e->numVerts = (u8) numVerts;
    e->firstWords[0] = words[0];
    e->firstWords[1] = words[1];
    e->failed = TRUE;
    if (count > MAX_BATCH_TRIANGLES || numVerts > MAX_VERTICES || !is_level_vertex(src)) {
        return NULL;
    }
    for (k = 0; k < count; k++) {
        if (tris[k].vi0 >= numVerts || tris[k].vi1 >= numVerts || tris[k].vi2 >= numVerts) {
            return NULL; // Uses a vertex of an earlier load
        }
    }
    if (sModelCount > 0) {
        flush_model_batch(); // mesh_build works in the model batch's arrays
    }
    pl.src = src;
    pl.dest = 0;
    pl.count = numVerts;
    if (!mesh_build(tris, count, &pl, &built, &corners)) {
        return NULL;
    }
    e->mesh = gfxb_mesh_create(sModelVerts, corners, sModelIndices, count * 3);
    if (e->mesh == NULL) {
        if (sTrackBaking || sTrackBakedLoads == gPortLevelLoads) {
            // A baked table: out of room is left to the walk for the level (failed), not tried again at every
            // sight, each try a mesh_build for nothing (a lead for #367's long Windmill frames).
            sTrackNoRoom++;
            return NULL;
        }
        e->tris = NULL; // Out of room: tried again later
        sTrackMeshCount--;
        return NULL;
    }
    e->baked = (u8) sTrackBaking;
    if (sTrackBakeCheck) {
        e->hash = mesh_hash(tris, count, src, numVerts);
    }
    if (!sTrackBaking && sTrackBakedLoads == gPortLevelLoads) {
        sTrackAfterLoad++;
    }
    sTrackBytes += corners * sizeof(GfxModelVertex) + count * 3 * sizeof(u16);
    e->numRuns = built.numRuns;
    __builtin_memcpy(e->runs, built.runs, sizeof(e->runs));
    e->boxMin[0] = e->boxMax[0] = src[0].x;
    e->boxMin[1] = e->boxMax[1] = src[0].y;
    e->boxMin[2] = e->boxMax[2] = src[0].z;
    for (i = 1; i < (u32) numVerts; i++) {
        s16 c[3] = { src[i].x, src[i].y, src[i].z };
        for (k = 0; k < 3; k++) {
            e->boxMin[k] = c[k] < e->boxMin[k] ? c[k] : e->boxMin[k];
            e->boxMax[k] = c[k] > e->boxMax[k] ? c[k] : e->boxMax[k];
        }
    }
    e->failed = FALSE;
    sTrackStats[3]++;
    return e;
}

/*
 * Roadmap P55 S1 (DKR_TRACK_BAKE, proposals/3ds-track-bake-s1-plan.md): the native track's meshes made once, during the
 * level load, instead of the first time each batch is seen (P64 candidate 1: until now every batch's mesh_build and
 * arena copy landed in the race's first frames, the race start's hitch, and again each time a new part of the track
 * came into view). Run on the renderer thread between frames (port_gfx_textures_between_frames at the load's end,
 * where every frame handed over is done and the game thread waits), or at the first frame of a level whose load
 * didn't (a background load from the tracks menu, DKR_LOAD_PREWARM 0). Every batch render_level_segment can draw is
 * made, keyed exactly as native_track looks them up (the batch's triangles), so the walk then only finds them: each
 * frame a batch costs its box test and an index range in a bucket (track_part), never a build. The vertices stay
 * s16 world positions in the one mesh arena; the camera's whole-number offset (transform.v.pica camoff) keeps the
 * GPU's float24 maths exact. With a baked table a mesh the arena has no room for is left to the walk for the level
 * (failed), instead of being built and thrown away again at every sight.
 *
 * DKR_TRACK_BAKE_CHECK=1 (self-check): each mesh keeps the hash of the triangles and vertices it was made from; every
 * frame 16 of them (in turn) are hashed again, and any that differ (the game changed a batch in place without
 * port_tris_changed, so the GPU draws an old copy) are counted and logged ("track bake check: ..."). It also counts
 * the meshes made after the bake (batches it missed). DKR_TRACK_BAKE_CHECK=2 breaks it on purpose (rule K6): the
 * invalidation of a baked batch the game scrolls (track_tris_mark) is dropped, which the check must report.
 */
#define TRACK_CHECK_PER_FRAME 16
#define BAKE_RENDER_HIDDEN (1 << 8) // textures_sprites.h RENDER_HIDDEN (not included here)

static COLD void track_bake(const char *when) {
    unsigned long long start;
    u32 made0, batches = 0, left = 0, seg, i;
    if (!plat_switch("DKR_TRACK_BAKE", 0) || !plat_switch("DKR_NATIVE_TRACK", plat_old_3ds()) ||
        gCurrentLevelModel == NULL || sTrackBakedLoads == gPortLevelLoads || !gfxb_gpu_transform()) {
        return;
    }
    start = plat_time_ns();
    sTrackBakeCheck = plat_switch("DKR_TRACK_BAKE_CHECK", 0);
    if (sTrackMeshCount > 0) {
        gfx_split_drain(); // Frees go through the backend's frame slot (as track_frame_start)
        track_drop_all();
    }
    if (sModelCount > 0) {
        flush_model_batch(); // Never expected between frames; mesh_build works in the model batch's arrays
    }
    // The changes the game reports from here on reach the baked meshes (native_tris_take); those before are in them.
    sTrackBakeTrisHead = gPortTrisHead;
    __sync_synchronize();
    made0 = sTrackStats[3];
    sTrackNoRoom = 0;
    sTrackAfterLoad = 0;
    sTrackRemade = 0;
    sTrackCheckCursor = sTrackCheckCompared = sTrackCheckDiffer = sTrackCheckLogged = 0;
    sTrackBaking = TRUE;
    for (seg = 0; seg < (u32) gCurrentLevelModel->numberOfSegments; seg++) {
        const LevelModelSegment *segment = &gCurrentLevelModel->segments[seg];
        if (segment->batches == NULL) {
            continue;
        }
        for (i = 0; i < (u32) segment->numberOfBatches; i++) {
            const TriangleBatchInfo *b = &segment->batches[i];
            s32 numVerts = (b + 1)->verticesOffset - b->verticesOffset;
            s32 count = (b + 1)->facesOffset - b->facesOffset;
            const Vertex *src;
            const Triangle *tris;
            // As render_level_segment: hidden batches are never drawn. Water is made too, even where the block makes
            // waves: render_level_segment still draws it when waves_block_hq says the block is drawn without them.
            if (b->flags & BAKE_RENDER_HIDDEN) {
                continue;
            }
            if (count <= 0 || numVerts <= 0) {
                continue;
            }
            // The pointers as the batch's commands carry them (render_level_segment's OS_K0_TO_PHYSICAL, seg_addr).
            src = (const Vertex *) seg_addr(OS_K0_TO_PHYSICAL(&segment->vertices[b->verticesOffset]));
            tris = (const Triangle *) seg_addr(OS_K0_TO_PHYSICAL(&segment->triangles[b->facesOffset]));
            batches++;
            if (track_find(tris, count, src, numVerts) == NULL) {
                left++;
            }
        }
    }
    sTrackBaking = FALSE;
    sTrackBakedLoads = gPortLevelLoads;
    sTrackLoads = gPortLevelLoads; // track_frame_start: this level's table, not to be emptied
    plat_log("track bake (%s, level load %u): %u batches, %u meshes made, %u left to the walk (%u out of room), "
             "%u KB in %u meshes, %.1f ms", when, (unsigned) gPortLevelLoads, (unsigned) batches,
             (unsigned) (sTrackStats[3] - made0), (unsigned) left, (unsigned) sTrackNoRoom,
             (unsigned) (sTrackBytes / 1024), (unsigned) sTrackMeshCount, (plat_time_ns() - start) / 1e6);
}

/* Called at the end of a level load, on the renderer thread between frames (port_gfx_textures_between_frames). */
static void track_bake_at_load(void) {
    track_bake("during the load");
}

/* DKR_TRACK_BAKE_CHECK, at a frame's start: TRACK_CHECK_PER_FRAME baked meshes hashed again (see track_bake). */
static NOINLINE COLD void track_bake_check_frame(void) {
    u32 looked, compared = 0, differ = 0;
    for (looked = 0; looked < TRACK_TABLE_SIZE && compared < TRACK_CHECK_PER_FRAME; looked++) {
        TrackMesh *e = &sTrackMeshes[sTrackCheckCursor];
        sTrackCheckCursor = (sTrackCheckCursor + 1) & (TRACK_TABLE_SIZE - 1);
        if (e->tris == NULL || e->mesh == NULL || e->changed || e->failed || e->hash == 0) {
            continue;
        }
        compared++;
        if (mesh_hash(e->tris, e->numTris, e->src, e->numVerts) != e->hash) {
            differ++;
            if (sTrackCheckLogged < 4) {
                sTrackCheckLogged++;
                plat_log("track bake check: a %s mesh differs from its batch (%u triangles, %u vertices, frame %d)",
                         e->baked ? "baked" : "later", (unsigned) e->numTris, (unsigned) e->numVerts,
                         (int) sFrameCount);
            }
            e->hash = 0; // Reported once
        }
    }
    if (compared > 0) {
        sTrackCheckCompared += compared;
        sTrackCheckDiffer += differ;
        plat_check_report("track bake", differ != 0);
    }
    if (sFrameCount % 600 == 0) {
        plat_log("track bake check: %u compared, %u differ, %u meshes made after the load (%u of them made again: "
                 "their first words changed)", (unsigned) sTrackCheckCompared, (unsigned) sTrackCheckDiffer,
                 (unsigned) sTrackAfterLoad, (unsigned) sTrackRemade);
    }
}

/*
 * P55 S4 stage 2 (DKR_FLAT_RES): a track record's matrix. A race frame's track records share the camera matrix, so
 * the clip matrix the record before worked out (model_params_matrix: the viewport and its divisions folded in) is kept
 * with the matrix slot and write count (sMtxGen) it came from and reused while neither changed. (Keeping the texture
 * and fog factors too was tried: a state op comes between most track records, and comparing their inputs cost more
 * than working them out.) Emptied at each frame start.
 */
static u32 sResMtxIndex, sResMtxGenKept; // The matrix the kept one was worked out from (g.curMatrix, sMtxGen)
static GfxModelParams sResParams; // The kept matrix (mtx)
static s32 sResMtxValid;
static u32 sResStats[5];  // Track matrix reuses, DRAW handle hits, misses; the check's compared, wrong
static s32 sResBroken;    // DKR_FLAT_RES_CHECK=2 has broken this frame's first comparison

/* DKR_FLAT_RES_CHECK (test builds, rule K6): a reused value against the one worked out anew; =2 changes the frame's first
 * reused value before comparing, so each frame must report one wrong. The record draws the new value either way. */
static COLD NOINLINE void res_check(const void *kept, const void *fresh, u32 bytes) {
    u8 copy[sizeof(GfxModelParams)];
    s32 wrong;
    __builtin_memcpy(copy, kept, bytes);
    if (sFlatResCheck == 2 && !sResBroken) {
        sResBroken = TRUE;
        copy[0] ^= 0x40;
    }
    wrong = __builtin_memcmp(copy, fresh, bytes) != 0;
    sResStats[3]++;
    sResStats[4] += (u32) wrong;
    plat_check_report("flat res", wrong);
}

static inline void res_params_matrix(float (*m)[4], GfxModelParams *params) {
    if (sResMtxValid && sResMtxIndex == (u32) g.curMatrix && sResMtxGenKept == sMtxGen) {
        sResStats[0]++;
        if (UNLIKELY(sFlatResCheck)) {
            model_params_matrix(m, params);
            res_check(sResParams.mtx, params->mtx, sizeof(params->mtx));
            return;
        }
        __builtin_memcpy(params->mtx, sResParams.mtx, sizeof(params->mtx));
        return;
    }
    model_params_matrix(m, params);
    sResMtxIndex = (u32) g.curMatrix;
    sResMtxGenKept = sMtxGen;
    __builtin_memcpy(sResParams.mtx, params->mtx, sizeof(params->mtx));
    sResMtxValid = TRUE;
}

/*
 * The PORT_TRACK_TAG at dl[-1]: draws the track batch whose vertex load and triangles follow and returns how many
 * commands it used, or 0 to leave them to the walk.
 */
#ifdef PORT_TRACK_TILES_COUNT
/* DKR_TRACK_TILES_COUNT (host only, port/host/track_tiles.c): the native track's batches cut into tiles, counted. */
void port_ttc_frame(unsigned int levelLoads);
void port_ttc_batch(int seeThrough, const void *tris, int numTris, const void *verts, int numVerts, const float m[4][4],
                    const short boxMin[3], const short boxMax[3]);
void port_ttc_walk_kept(int seeThrough, int numTris);
#define TTC_BATCH(...) port_ttc_batch(__VA_ARGS__)
#define TTC_WALK_KEPT(...) port_ttc_walk_kept(__VA_ARGS__)
#else
#define TTC_BATCH(...) ((void) 0)
#define TTC_WALK_KEPT(...) ((void) 0)
#endif
struct NMat;
static s32 track_keep_hit(struct NMat *mat, s32 textured, u8 cull, const GfxModelParams *params, void *mesh,
                          s32 firstIndex, s32 numTriangles);
static s32 native_track_mat_ok(struct NMat *mat, u32 id);
static s32 native_track_records(const Gfx *dl, s32 remaining, struct NMat *mat);
static void native_track_state(struct NMat *mat, s32 textured, GfxDrawState *state, GfxModelParams *params);
static NOINLINE s32 track_box_off_screen(const GfxModelParams *params, const s16 *bmin, const s16 *bmax,
                                         const Vertex *vtx, s32 numVerts);
static NOINLINE s32 native_track(const Gfx *dl, s32 remaining, struct NMat *mat) {
    u32 w0, w1;
    s32 numVerts, count, textured, verdict, i;
    const Vertex *src;
    const Triangle *tris;
    TrackMesh *e;
    GfxDrawState state;
    GfxModelParams params;
    float(*m)[4];
    u8 frontCull = g.vpScale[0] < 0.0f ? 2 : 1;
    s32 keep, built = FALSE;

    if (!sNativeTrack || remaining < 2 || g.billboard || UNLIKELY(sTracing) || UNLIKELY(sAuditFrame | sGxBigOn) ||
        UNLIKELY(gGfxSweep) || REF_ACTIVE()) {
        return mat != NULL ? native_track_records(dl, remaining, mat) : 0;
    }
    {
        PortCmd c;
        if (port_cmd(dl[0].words.w0, dl[0].words.w1, &c) != PCMD_VTX || c.flag) {
            return mat != NULL ? native_track_records(dl, remaining, mat) : 0;
        }
        numVerts = c.count;
        src = (const Vertex *) seg_addr(c.addr);
        if (port_cmd(dl[1].words.w0, dl[1].words.w1, &c) != PCMD_TRI) {
            return mat != NULL ? native_track_records(dl, remaining, mat) : 0;
        }
        tris = (const Triangle *) seg_addr(c.addr);
        count = c.count;
        textured = c.flag;
    }
    (void) w0;
    (void) w1;
    m = g.matrices[g.curMatrix];
    e = NULL;
    if (count > 0 && !(m[0][3] == 0.0f && m[1][3] == 0.0f && m[2][3] == 0.0f)) {
        e = track_find(tris, count, src, numVerts);
    }
    if (e == NULL) {
        if (sDrawKind == PORT_DRAW_TRACK || sDrawKind == PORT_DRAW_SEE_THROUGH) {
            TTC_WALK_KEPT(sDrawKind == PORT_DRAW_SEE_THROUGH, count);
        }
        // A track batch the walk draws itself (scrolled in place, too big, a flat matrix...): like the CPU verdict
        // below, it must not come before the sorted triangles it may lie on.
        if (sTrackPending) {
            track_flush();
        }
        return mat != NULL ? native_track_records(dl, remaining, mat) : 0;
    }
    if ((sFlatNow && sFlatRes) || (sTrackKeep && !sFlatResCheck)) {
        res_params_matrix(m, &params); // P55 S4 stage 2; P93: the track's matrix is one for the whole frame
    } else {
        model_params_matrix(m, &params);
    }
    verdict = sBoxQuick ? track_box_check(params.mtx, e->boxMin, e->boxMax)
                        : gfxb_model_check(params.mtx, e->boxMin, e->boxMax);
    if (sDrawKind == PORT_DRAW_TRACK || sDrawKind == PORT_DRAW_SEE_THROUGH) {
        TTC_BATCH(sDrawKind == PORT_DRAW_SEE_THROUGH, tris, count, src, numVerts, params.mtx, e->boxMin, e->boxMax);
    }
    if (verdict == GFX_MODEL_CPU && UNLIKELY(sBoxScreen & (sDrawKind == PORT_DRAW_TRACK ? 1 : 2)) &&
        track_box_off_screen(&params, e->boxMin, e->boxMax, src, numVerts)) {
        verdict = GFX_MODEL_HIDDEN;
    }
    if (verdict == GFX_MODEL_CPU) {
        sTrackStats[2]++;
        if (sTrackPending) {
            // Whatever the walk draws next for the track must not come before what sorted triangles it may lie on.
            track_flush();
        }
        return mat != NULL ? native_track_records(dl, remaining, mat) : 0;
    }
    // The vertex slots this load would have filled: no longer what they held.
    if (sAnyPending) {
        forget_slots(0, numVerts);
    }
    g.vertexIndex = 0;
    g.flatVerts &= ~((1ULL << numVerts) - 1);
    sMix.kinds[sDrawKind].verts += (unsigned long) numVerts;
    sObjTris[sDrawObj] += count;
    if (verdict == GFX_MODEL_HIDDEN) {
        sTrackStats[1]++;
        return 2;
    }
    keep = sTrackKeep && mat != NULL && sDrawKind == PORT_DRAW_TRACK;
    if (keep) {
        track_keep_moment();
    }
    if (mat != NULL) {
        sTrackNmatStats[0]++;
    }
    for (i = 0; i < e->numRuns; i++) {
        u8 cull = e->runs[i].doubleSided ? 0 : frontCull;
        if (keep && track_keep_hit(mat, textured, cull, &params, e->mesh, e->runs[i].firstIndex,
                                   e->runs[i].numTriangles)) {
            continue;
        }
        if (!built) {
            built = TRUE;
            if (mat != NULL) {
                // P79 L1: the material's state, tiles and fog bit (the lists that would have set them didn't run)
                native_track_state(mat, textured, &state, &params);
            } else {
                if (!sTriStateValid) {
                    build_draw_state(&sTriState, FALSE);
                    sTriStateValid = TRUE;
                }
                state = sTriState;
                if (!textured) {
                    state.textures[0] = NULL;
                    state.textures[1] = NULL;
                }
                state.flat = 0;
                model_params_rest(&state, g.fogMul, g.fogOffset, &params);
            }
            // P65 5b: the backend may draw it with the slim track shader (DKR_TRACK_SLIM)
            params.pad[1] = GFX_MODEL_PROG_TRACK;
        }
        state.cullMode = cull;
        if (sDrawKind == PORT_DRAW_TRACK) {
            track_part(&state, &params, e->mesh, e->runs[i].firstIndex, e->runs[i].numTriangles);
            sTkStats[1] += keep;
        } else {
            mesh_part(&state, &params, e->mesh, e->runs[i].firstIndex, e->runs[i].numTriangles);
        }
    }
    sTrackStats[0]++;
    return 2;
}

/* At the start of a frame: this frame's switch, and the table emptied for a new level or with the switch off. */
static s32 sOpCountOn = -1;
static s32 sCensusOn = -1; // DKR_WALK_CENSUS=1: the walk census (census_command)
static u32 sCensusFrames;
static s32 sCensusSkip = TRUE; // This frame is not counted (native ops off)
static void census_note(const Gfx *tag, s32 cls, s32 op);
static void census_log(void);
#define CENSUS_NOTE(tag, cls, op)                                                                                      \
    do {                                                                                                               \
        if (UNLIKELY(sCensusOn > 0) && !sCensusSkip) {                                                                 \
            census_note(tag, cls, op);                                                                                 \
        }                                                                                                              \
    } while (0)
static u32 sOpCount[256];
static u32 sOpKind[PORT_DRAW_KINDS][256]; // DKR_OPCOUNT=1: also by draw kind (N64 commands only, not port tags)
#ifdef PORT_NATIVE_OPS
void port_nop_static_forget(void);
static u32 sNopStats[2];
static u32 sNopStaticCount, sNopStaticWords;
#endif
/* The renderer's logs every 600 frames (track_frame_start). Cold (P57 D): one frame in 600 runs it. */
static void wave_log_600(void);
static void water_log_600(void);
static void track_kit_log_600(void);
static void core1_log_600(void);
static COLD void frame_logs_600(void) {
#ifdef PORT_NATIVE_OPS
    if (sNopStats[0] > 0) {
        plat_log("native ops: %u a frame, %u fixed lists converted (%u commands), %u table misses", (unsigned) (sNopStats[0] / 600),
                 (unsigned) sNopStaticCount, (unsigned) sNopStaticWords, (unsigned) sNopStats[1]);
        sNopStats[0] = 0;
    }
#endif
    if ((sNDrawStats[0] | sNDrawStats[1] | sNDrawStats[2]) != 0) {
        plat_log("native draws: %lu drawn, %lu materials captured, %lu dropped (material gone)", sNDrawStats[0],
                 sNDrawStats[1], sNDrawStats[2]);
        sNDrawStats[0] = sNDrawStats[1] = sNDrawStats[2] = 0;
    }
    if ((sHandleStats[0] | sHandleStats[2]) != 0) {
        s32 i, kept = 0;
        for (i = 0; i < TEX_HANDLES; i++) {
            kept += sTexHandleKey[i] != NULL;
        }
        plat_log("texture handles: %u set, %u learned in frames, %u lists run, %u captures took them (%u differed), %d "
                 "kept, %u pushed out",
                 (unsigned) sHandleStats[0], (unsigned) sHandleStats[1], (unsigned) sHandleStats[2],
                 (unsigned) sHandleStats[3], (unsigned) sHandleStats[4], (int) kept, (unsigned) sHandleStats[5]);
        __builtin_memset(sHandleStats, 0, sizeof(sHandleStats));
    }
    if (sCensusOn > 0 && sCensusFrames > 0) {
        census_log();
    }
    wave_log_600();
    water_log_600();
    track_kit_log_600();
    core1_log_600();
    if (sOpCountOn && sFrameCount > 0) {
        char line[1024];
        s32 n = 0, i;
        for (i = 0; i < 256; i++) {
            if (sOpCount[i] >= 600 && n < 1000) {
                u32 v = sOpCount[i] / 600, d = 1;
                line[n++] = ' ';
                line[n++] = "0123456789ABCDEF"[i >> 4];
                line[n++] = "0123456789ABCDEF"[i & 15];
                line[n++] = ':';
                while (v / d >= 10) {
                    d *= 10;
                }
                for (; d > 0; d /= 10) {
                    line[n++] = (char) ('0' + (v / d) % 10);
                }
            }
            sOpCount[i] = 0;
        }
        line[n] = 0;
        plat_log("commands per frame by opcode:%s", line);
        {
            s32 k;
            for (k = 0; k < PORT_DRAW_KINDS; k++) {
                n = 0;
                for (i = 0; i < 256; i++) {
                    if (sOpKind[k][i] >= 300 && n < 1000) {
                        n += plat_snprintf(line + n, sizeof(line) - n, " %02X:%u", (unsigned) i,
                                           (unsigned) ((sOpKind[k][i] + 300) / 600));
                    }
                    sOpKind[k][i] = 0;
                }
                if (n > 0) {
                    plat_log("  kind %d:%s", (int) k, line);
                }
            }
        }
    }
    if (sOpaqueStats[0] + sEngStats[0] > 0) {
        plat_log("opaque sorting: %u batches held, %u draws%s, %u table drains, %u copies, %u track batches not compared, %u changes caught late", (unsigned) (sOpaqueStats[0] + sEngStats[0]),
                 (unsigned) (sOpaqueStats[1] + sEngStats[1]), sRemote ? " (on the backend thread)" : "",
                 (unsigned) sNativeUnshares, (unsigned) sNativeCopies, (unsigned) sTrisSkipped, (unsigned) sTrisMissed);
        sNativeUnshares = sNativeCopies = sTrisSkipped = 0;
        sOpaqueStats[0] = sOpaqueStats[1] = 0;
        sEngStats[0] = sEngStats[1] = 0; // Read without a lock, as the other profiler counts
    }
    if (sNativeTrack) {
        plat_log("native track: %u KB in %u meshes; batches %u GPU, %u left out, %u CPU; %u made, %u draws",
                 (unsigned) (sTrackBytes / 1024), (unsigned) sTrackMeshCount, (unsigned) sTrackStats[0],
                 (unsigned) sTrackStats[1], (unsigned) sTrackStats[2], (unsigned) sTrackStats[3],
                 (unsigned) sTrackStats[4]);
        __builtin_memset(sTrackStats, 0, sizeof(sTrackStats));
    }
    if ((sTrackNmatStats[0] | sTrackNmatStats[1] | sTrackNmatStats[2] | sTrackNmatStats[3]) != 0) {
        // P79 L1 (DKR_TRACK_NMAT): CI and the bench read this line
        plat_log("track nmat: %u drawn by material, %u as records, %u dropped (material gone)",
                 (unsigned) sTrackNmatStats[0], (unsigned) sTrackNmatStats[1], (unsigned) sTrackNmatStats[2]);
        if (sTrackNmatCheck) {
            plat_log("track nmat check: %u checked, %u wrong%s", (unsigned) sTrackNmatStats[3],
                     (unsigned) sTrackNmatStats[4], sTrackNmatStats[4] ? " (WRONG)" : "");
        }
        __builtin_memset(sTrackNmatStats, 0, sizeof(sTrackNmatStats));
    }
    if (sSpriteGs) {
        plat_log("sprite points (DKR_SPRITE_GS %d): %lu points in %lu draws, %lu sprite tiles left as triangles (%lu "
                 "opaque, %lu flat, %lu other)", (int) sSpriteGs, sSprStats[0], sSprStats[2], sSprStats[1],
                 sSprStats[5], sSprStats[6], sSprStats[7]);
        if (sSpriteGsCheck) {
            plat_log("sprite points check: %lu corners compared, %lu differ%s", sSprStats[3], sSprStats[4],
                     sSprStats[4] ? " (DIFFER)" : "");
        }
        __builtin_memset(sSprStats, 0, sizeof(sSprStats));
    }
    if (sSpriteTable) {
        plat_log("sprite table (DKR_SPRITE_TABLE): %lu tiles in %lu draws, %lu loads noted (%lu transformed late); "
                 "tiles left the old way: %lu no load, %lu after the table declined, %lu vertices, %lu state",
                 sTabStats[0], sTabStats[1], sTabStats[7], sTabStats[6], sTabStats[2], sTabStats[3], sTabStats[4],
                 sTabStats[5]);
#if PLAT_DEBUG_TOOLS
        if (sSpriteTableCheck) {
            plat_log("sprite table check: %lu corners compared, %lu differ%s", sTabStats[8], sTabStats[9],
                     sTabStats[9] ? " (DIFFER)" : "");
            plat_check_report("sprite table", sTabStats[9] != 0); /* the race's checks_run / checks_wrong */
        }
#endif
        __builtin_memset(sTabStats, 0, sizeof(sTabStats));
    }
    if (sGpuLeftovers) {
        // P79 L4: per bit, draws by the GPU / left out / left to the CPU
        plat_log("gpu leftovers (DKR_GPU_LEFTOVERS %d): sky %u/%u/%u, see-through %u/%u/%u, effects %u/%u/%u, shadows "
                 "%u/%u/%u (GPU / left out / CPU)", (int) sGpuLeftovers,
                 (unsigned) sGpuLeftStats[0][0], (unsigned) sGpuLeftStats[0][1], (unsigned) sGpuLeftStats[0][2],
                 (unsigned) sGpuLeftStats[1][0], (unsigned) sGpuLeftStats[1][1], (unsigned) sGpuLeftStats[1][2],
                 (unsigned) sGpuLeftStats[2][0], (unsigned) sGpuLeftStats[2][1], (unsigned) sGpuLeftStats[2][2],
                 (unsigned) sGpuLeftStats[3][0], (unsigned) sGpuLeftStats[3][1], (unsigned) sGpuLeftStats[3][2]);
        if (sGpuLeftoversCheck) {
            plat_log("gpu leftovers check: %u draws compared, %u wrong%s", (unsigned) sGpuLeftChecks[0],
                     (unsigned) sGpuLeftChecks[1], sGpuLeftChecks[1] ? " (WRONG)" : "");
        }
        __builtin_memset(sGpuLeftStats, 0, sizeof(sGpuLeftStats));
        __builtin_memset(sGpuLeftChecks, 0, sizeof(sGpuLeftChecks));
    }
    if (sFxJoin) {
        plat_log("fx join (DKR_FX_JOIN): %u effect records in %u draws, %u with their alpha folded",
                 (unsigned) sFxJoinStats[0], (unsigned) sFxJoinStats[1], (unsigned) sFxJoinStats[2]);
        if (sFxJoinCheck) {
            plat_log("fx join check: %u records compared, %u wrong%s", (unsigned) sFxJoinStats[3],
                     (unsigned) sFxJoinStats[4], sFxJoinStats[4] ? " (WRONG)" : "");
        }
        __builtin_memset(sFxJoinStats, 0, sizeof(sFxJoinStats));
    }
    if (sNativeGpuSwitch) {
        plat_log("native GPU maths: %u draws by the GPU, %u left out, %u left to the CPU (GPU maths %s)",
                 (unsigned) sNGpuStats[0], (unsigned) sNGpuStats[1], (unsigned) sNGpuStats[2],
                 sGpuTransform ? "on" : "off");
        __builtin_memset(sNGpuStats, 0, sizeof(sNGpuStats));
        if (sKartBatch) {
            unsigned int rec, slim, cmp, wrong;
            gfx_split_model2_counts(&rec, &slim, &cmp, &wrong);
            plat_log("kart batching (DKR_KART_BATCH %d): %u runs of %u records merged, %u runs left (box past the "
                     "guard band), %u slim draws; queue: %u two-group records (%u with the texture factors alone)",
                     (int) sKartBatch, (unsigned) sKartRunStats[0], (unsigned) (sKartRunStats[0] + sKartRunStats[1]),
                     (unsigned) sKartRunStats[2], (unsigned) sKartRunStats[3], rec, slim);
            __builtin_memset(sKartRunStats, 0, sizeof(sKartRunStats));
        }
        if (sKartMtx2) {
            plat_log("two-matrix kart draws (DKR_KART_MTX2): %u drawn, %u left out, %u left to the CPU (box past the "
                     "guard band), %u declined (lit or 60 Hz picture)",
                     (unsigned) sKartMtx2Stats[0], (unsigned) sKartMtx2Stats[1], (unsigned) sKartMtx2Stats[2],
                     (unsigned) sKartMtx2Stats[3]);
            if (sKartMtx2Check) {
                plat_log("kart two-matrix check: %u draws compared, %u wrong", (unsigned) sKartMtx2Stats[4],
                         (unsigned) sKartMtx2Stats[5]);
            }
            __builtin_memset(sKartMtx2Stats, 0, sizeof(sKartMtx2Stats[0]) * 4);
        }
        if (sKartResident) {
            plat_log("kart pieces kept on the GPU (DKR_KART_RESIDENT): %u records drawn from kept meshes, %u meshes made, "
                     "%u dropped (changed), %u records with no slot; %u slots, %u KB of shadows",
                     (unsigned) sKartResStats[0], (unsigned) sKartResStats[1], (unsigned) sKartResStats[2],
                     (unsigned) sKartResStats[3], (unsigned) sKartResUsed, (unsigned) (sKartResPoolUsed / 1024));
            if (sKartResidentCheck) {
                plat_log("kart resident check: %u kept draws compared, %u wrong", (unsigned) sKartResStats[4],
                         (unsigned) sKartResStats[5]);
            }
            __builtin_memset(sKartResStats, 0, sizeof(sKartResStats[0]) * 4); // (the check's counts add up)
        }
        if (sKartStamp) {
            kart_stamp_log();
        }
    }
    if (UNLIKELY(sKartCounts)) {
        kart_counts_log();
    }
    kit_log();
#ifdef PORT_KART_KIT_COUNT
    port_kkc_log(600);
#endif
}

/* The debug switches read from the environment, once (DKR_OPCOUNT, DKR_WALK_CENSUS). */
static COLD void frame_env_switches(void) {
    if (sOpCountOn < 0) {
        const char *e = plat_getenv("DKR_OPCOUNT");
        sOpCountOn = (e != NULL && e[0] == '1');
    }
    if (sCensusOn < 0) {
        const char *e = plat_getenv("DKR_WALK_CENSUS");
        sCensusOn = (e != NULL && e[0] == '1');
    }
}

static void track_frame_start(void) {
    u32 baked = sTrackBakedLoads == gPortLevelLoads; // track_bake made this level's table during its load
#ifdef PORT_TRACK_TILES_COUNT
    port_ttc_frame(gPortLevelLoads);
#endif
    sNativeTrack = sNativeTrackSwitch && sGpuTransform;
    if (sTrackMeshCount > 0 && (!sNativeTrack || (sTrackLoads != gPortLevelLoads && !baked))) {
        gfx_split_drain(); // Frees go through the backend's frame slot, which the second renderer thread may be using
        track_drop_all();
        if (!sNativeTrack) {
            sTrackBakedLoads = ~0u;
            baked = FALSE;
        }
    }
#ifdef PORT_NATIVE_OPS
    if (sTrisLevelNop != gPortLevelLoads) {
        sTrisLevelNop = gPortLevelLoads;
        port_nop_static_forget();
    }
#endif
    if (sTrackBakeSwitch && sNativeTrack && !baked && sTrackLoads != gPortLevelLoads) {
        track_bake("at the level's first frame"); // Its load didn't (a background load): the first frame does it
        baked = sTrackBakedLoads == gPortLevelLoads;
    }
    sTrackLoads = gPortLevelLoads;
    if (UNLIKELY(sTrackBakeCheck) && baked) {
        track_bake_check_frame();
    }
    if (UNLIKELY(sOpCountOn < 0 || sCensusOn < 0)) {
        frame_env_switches();
    }
    if (UNLIKELY(sFrameCount % 600 == 0)) {
        frame_logs_600(); // In the order they were logged in before P57
    }
}

/*
 * DKR_WALK_REJECT (Old 3DS work): the profiler's monitor found much of the sky's, the track's and the effects'
 * triangles off the screen, and the walk's cost to be mostly per command, not per triangle. A command whose corners
 * all lie past the same edge of the screen (or behind the camera) draws nothing,
 * so it is dropped here, before the draw state, texture coordinates and shared vertices are set up for it. The test
 * is audit_triangle's. Only for the 3D world's vertices: flat ones (the HUD, sprites) are placed on the screen.
 */
static NOINLINE HOT s32 command_off_screen(const RspVertex *V, const Triangle *tris, s32 count) {
    Viewport vp;
    u32 all = 0x1F;
    s32 i, k;
    viewport_init(&vp);
    for (i = 0; i < count && all != 0; i++) {
        const u8 *idx = &tris[i].verticesArray[1];
        for (k = 0; k < 3; k++) {
            const RspVertex *v;
            float x, y, w;
            u32 out = 0;
            if (idx[k] >= MAX_VERTICES) {
                return FALSE;
            }
            v = &V[idx[k]];
            w = v->w;
            x = v->x * vp.scaleX + w * vp.transX;
            y = v->y * vp.scaleY + w * vp.transY;
            out |= (x > w) ? 1 : 0;
            out |= (x < -w) ? 2 : 0;
            out |= (y > w) ? 4 : 0;
            out |= (y < -w) ? 8 : 0;
            out |= (w <= 1e-3f) ? 16 : 0;
            all &= out;
        }
    }
    if (all == 0 || count <= 0) {
        return FALSE;
    }
    sWalkRejected++;
    sWalkRejectedTris += (u32) count;
    if (UNLIKELY(sAuditFrame)) {
        sMix.kinds[sDrawKind].audited += (unsigned long) count;
        sMix.kinds[sDrawKind].offscreen += (unsigned long) count;
    }
    return TRUE;
}

/* The commands and triangles DKR_WALK_REJECT dropped since the last call (profiler). */
void gfx_walk_reject_take(unsigned long *commands, unsigned long *tris) {
    *commands = sWalkRejected;
    *tris = sWalkRejectedTris;
    sWalkRejected = 0;
    sWalkRejectedTris = 0;
}

/*
 * P80 H and E: a draw whose combiner reads no shade (no SHADE or SHADE_ALPHA in either cycle) leaves its corners'
 * colours unread, so the primitive colour (or, when it reads no primitive colour, the environment colour) can be put
 * in them instead: every PRIM input becomes SHADE and PRIM_ALPHA becomes SHADE_ALPHA, and the state's colour is
 * zeroed, so draws that differ only in that colour batch together. With fog on the corners' alpha holds the fog
 * factor, so then only the colour's RGB goes in them (PRIM in the colour equations), its alpha staying in the state
 * when something reads it. Never both colours. Returns FALSE (nothing folded), or TRUE with the colour as the corners'
 * RGBA (in memory order) in *rgbaOut and *keepAlpha set when only its RGB is to be written.
 */
static s32 cc_reads(const GfxCombiner *cc, u32 inputs) {
    const u8 *in = (const u8 *) cc; // rgb[2] then alpha[2], each a, b, c, d
    s32 i;
    for (i = 0; i < 16; i++) {
        if ((inputs >> in[i]) & 1) {
            return TRUE;
        }
    }
    return FALSE;
}

static NOINLINE s32 fold_colour(GfxDrawState *st, s32 fog, u32 *rgbaOut, s32 *keepAlpha) {
    GfxCombiner *cc = &st->combiner;
    u8 *in = (u8 *) cc, *colour;
    u32 col, from, fromAlpha;
    s32 i, alphaRead, rgbRead;
    _Static_assert(offsetof(GfxCombiner, alpha) == 8 && sizeof(GfxCCEquation) == 4, "combiner layout");
    if (cc_reads(cc, 1u << GFX_CC_SHADE | 1u << GFX_CC_SHADE_ALPHA)) {
        return FALSE;
    }
    if (cc_reads(cc, 1u << GFX_CC_PRIM | 1u << GFX_CC_PRIM_ALPHA)) {
        from = GFX_CC_PRIM, fromAlpha = GFX_CC_PRIM_ALPHA, colour = st->prim;
    } else if (cc_reads(cc, 1u << GFX_CC_ENV | 1u << GFX_CC_ENV_ALPHA)) {
        from = GFX_CC_ENV, fromAlpha = GFX_CC_ENV_ALPHA, colour = st->env;
    } else {
        return FALSE;
    }
    // In the colour equations (bytes 0-7) PRIM is its RGB and PRIM_ALPHA its alpha; in the alpha ones PRIM its alpha
    alphaRead = FALSE;
    rgbRead = FALSE;
    for (i = 0; i < 16; i++) {
        alphaRead |= in[i] == fromAlpha || (i >= 8 && in[i] == from);
        rgbRead |= i < 8 && in[i] == from;
    }
    __builtin_memcpy(&col, colour, 4);
    if (fog && alphaRead) {
        // The corners' alpha holds the fog factor: only the RGB goes in them, the alpha stays in the state (sprites:
        // their combiner multiplies the texel's alpha by the primitive colour's, which varies far less than its RGB).
        if (!rgbRead) {
            return FALSE;
        }
        for (i = 0; i < 8; i++) {
            if (in[i] == from) {
                in[i] = GFX_CC_SHADE;
            }
        }
        __builtin_memset(colour, 0, 3);
        *keepAlpha = TRUE;
        *rgbaOut = col & 0x00FFFFFFu;
        return TRUE;
    }
    for (i = 0; i < 16; i++) {
        if (in[i] == from) {
            in[i] = GFX_CC_SHADE;
        } else if (in[i] == fromAlpha) {
            in[i] = GFX_CC_SHADE_ALPHA;
        }
    }
    __builtin_memset(colour, 0, 4);
    *keepAlpha = fog; // With fog on nothing reads the colour's alpha here: the corners keep the fog factor
    *rgbaOut = fog ? col & 0x00FFFFFFu : col;
    return TRUE;
}

/* A texel of the texture at normalised coordinates (read as the wrap reads past its edge). */
static unsigned int tex_texel_at(const GfxTexture *tex, float u, float v) {
    s32 x = (s32) __builtin_floorf(u * tex->width), y = (s32) __builtin_floorf(v * tex->height);
    return tex->pixels[atlas_wrap(y, tex->height, tex->wrapT) * tex->width + atlas_wrap(x, tex->width, tex->wrapS)];
}

/*
 * P80 E (DKR_SPRITE_BATCH, proposals/3ds-sprite-hud-waves-cuts-p80-plan.md section 4): the sprite tiles of objects and
 * effects batched. Every tile has its own texture, and particles their own primitive colour, so each tile was its own
 * draw. native_sprite_free sets sSprPinned around a tile's draw: draw_triangles_impl takes its texture from a pinned
 * atlas page (atlas_page_for, never reset in a race), and its colour goes in the corners (fold_colour, sFoldAnd/sFoldOr
 * applied to every corner the draw writes). Opaque sprites (opaque_sortable: the opaque sorter's buckets) and the sprite
 * table and geometry shader paths are left as they are.
 * DKR_SPRITE_BATCH_CHECK=1 (test builds): every corner drawn from a page has its texture coordinates checked against
 * the old way's mapped into the page (within a thousandth of a texel) and the texel there against the texture's own at
 * the old coordinates; a folded corner's colour against the colour it replaced. "sprite batch" chk cell, a log line
 * every 600 frames. =2 (rule K6): one folded corner's red is read one off, once in each race.
 */
static s32 sSprPinned;        // This draw is a sprite tile that takes a pinned page (native_sprite_free)
static u32 sFoldAnd = ~0u, sFoldOr; // The corners' colour: (rgba & sFoldAnd) | sFoldOr
static s32 sSprCheckOn;       // Checking this tile's corners (sSpriteBatchCheck)
static TexAxis sSprChkAxes[2];
static const GfxTexture *sSprChkTex, *sSprChkPage;
static s32 sSprChkFolded, sSprChkWrong;
static u32 sSprBreakEpoch = ~0u;
static unsigned long sSprBatchStats[5]; // Tiles from a pinned page, declined, colours folded, checks, wrong
static u32 sSprBatchShown;

/* A corner the sprite batch moved (draw_triangles_impl, check on): its coordinates and texel, and its colour. */
static NOINLINE COLD void spr_batch_check_vertex(const GfxVertex *v, const TexCoords *uv) {
    if (sSprChkPage != NULL) {
        const GfxTexture *tex = sSprChkTex;
        float ou = tex_axis_coord(&sSprChkAxes[0], uv->u), ov = tex_axis_coord(&sSprChkAxes[1], uv->v);
        TexCacheEntry *e = atlas_entry_of(tex);
        s32 f = tex == &e->tex ? 0 : 1;
        double pu = (double) ou * tex->width + e->atlasX[f], pv = (double) ov * tex->height + e->atlasY[f];
        double du = (double) v->u0 * ATLAS_SIZE - pu, dv = (double) v->v0 * ATLAS_SIZE - pv;
        if (du > 1e-3 || du < -1e-3 || dv > 1e-3 || dv < -1e-3 ||
            tex_texel_at(tex, ou, ov) != tex_texel_at(sSprChkPage, (float) (pu / ATLAS_SIZE),
                                                      (float) (pv / ATLAS_SIZE))) {
            sSprChkWrong |= 1;
        }
    }
    if (sSprChkFolded) {
        u32 c, want = sFoldOr;
        __builtin_memcpy(&c, &v->r, 4);
        if (sSpriteBatchCheck == 2 && sSprBreakEpoch != plat_checks_epoch()) {
            sSprBreakEpoch = plat_checks_epoch();
            c ^= 1; // Rule K6: the red read one off
        }
        if ((c & ~sFoldAnd) != want) {
            sSprChkWrong |= 2;
        }
    }
}

/* Around a sprite tile's draw (native_sprite_free), DKR_SPRITE_BATCH on: its texture from a pinned page, its colour
 * folded into its corners. */
static NOINLINE void spr_batch_begin(s32 textured) {
    u32 rgba = 0;
    s32 keepAlpha = FALSE, folded;
    sSprPinned = textured;
    folded = fold_colour(&sTriState, (g.geometryMode & G_FOG) != 0 || sTriState.fogEnabled, &rgba, &keepAlpha);
    if (folded) {
        sFoldAnd = keepAlpha ? 0xFF000000u : 0;
        sFoldOr = rgba;
        sSprBatchStats[2]++;
    }
    if (UNLIKELY(sSpriteBatchCheck)) {
        sSprCheckOn = TRUE;
        sSprChkPage = NULL;
        sSprChkFolded = folded;
        sSprChkWrong = 0;
    }
}

static NOINLINE void spr_batch_end(void) {
    sSprPinned = FALSE;
    sFoldAnd = ~0u;
    sFoldOr = 0;
    if (sSprCheckOn) {
        sSprCheckOn = FALSE;
        if (sSprChkPage != NULL || sSprChkFolded) {
            s32 wrong = sSprChkWrong != 0;
            sSprBatchStats[3]++;
            sSprBatchStats[4] += (unsigned long) wrong;
            plat_check_report("sprite batch", wrong); /* the race's checks_run / checks_wrong (CSV "chk" cells) */
            if (wrong && sSprBatchShown < 5 && !(sSpriteBatchCheck == 2 && sSprChkWrong == 2)) {
                sSprBatchShown++;
                plat_log("sprite batch check: a %s tile's %s differs from the old way's, frame %d",
                         sDrawKind == PORT_DRAW_EFFECTS ? "effects" : "objects",
                         (sSprChkWrong & 1) ? "texture coordinates or texel" : "colour", (int) sFrameCount);
            }
        }
    }
}

/* The sprite batch's log line, every 600 frames while it is on. */
static COLD void spr_batch_log(void) {
    plat_log("sprite batch: %lu tiles, %lu colours folded; pinned pages: %lu draws from them, %lu textures found no "
             "room; checks %lu, wrong %lu",
             sSprBatchStats[0], sSprBatchStats[2], sAtlasPinnedStats[0], sAtlasPinnedStats[1], sSprBatchStats[3],
             sSprBatchStats[4]);
    __builtin_memset(sSprBatchStats, 0, sizeof(sSprBatchStats));
}

/* Set by native_record_append around its draw_dkr_triangles call (the material's axes ready). */
static const TexAxis *sPresetAxes;

/* P80 S (DKR_SPRITE_RUN, native_sprite_run): a sprite's tiles drawn as one run. Each tile's texture axes moved into
 * the pinned page they share (u, v a tile), and each of the run's triangles' tile. */
#define RUN_TILES 8   // A run's tiles at most (obj_asm.c SPRITE_PLAN_TILES)
#define RUN_TRIS 32   // Its triangles at most
static TexAxis sRunAxes[RUN_TILES * 2];
static u8 sRunTriTile[RUN_TRIS];

/* The triangles of one command (draw_dkr_triangles), from the RSP's vertex slots (V is g.verts: pending loads
 * resolved first, late fog) or, with slots false, from an array of the caller's own (V, record_vertices: the draws of
 * native records, which make their vertices themselves and leave the slots as the game's commands left them).
 * flatBits: for the caller's own, whether any of V may be flat. */
static inline __attribute__((always_inline)) void draw_triangles_impl(const RspVertex *V, s32 slots, s32 flatBits,
                                                                      const Triangle *tris, s32 count, s32 textured,
                                                                      const s32 run) {
    GfxDrawState state;
    s32 i, k, fog = (g.geometryMode & G_FOG) != 0;
    Tile *tile0 = &g.tiles[0], *tile1 = &g.tiles[1];
    TexAxis u0, v0, u1, v1;
    Viewport vp;
    u8 batchedKey = 0xFF; // The batch's culling and flatness
    u8 frontCull = g.vpScale[0] < 0.0f ? 2 : 1;
    s32 tex0, tex1, anyFlat, zeroTex1;
    u32 generation, foldAnd = sFoldAnd, foldOr = sFoldOr;
    float keepSign; // The sign of a kept triangle's determinant, for the culling below
    s32 runTile = -1; // P80 S (run): the tile whose axes the triangle uses (sRunAxes, sRunTriTile)

    sObjTris[sDrawObj] += count;
    if (slots && sAnyPending) {
        if (model_triangles(tris, count, textured)) {
            return;
        }
        for (i = 0; i < count; i++) {
            const Triangle *t = &tris[i];
            if (t->vi0 < MAX_VERTICES && sSlotLoad[t->vi0] != NO_LOAD) {
                resolve_load(sSlotLoad[t->vi0]);
            }
            if (t->vi1 < MAX_VERTICES && sSlotLoad[t->vi1] != NO_LOAD) {
                resolve_load(sSlotLoad[t->vi1]);
            }
            if (t->vi2 < MAX_VERTICES && sSlotLoad[t->vi2] != NO_LOAD) {
                resolve_load(sSlotLoad[t->vi2]);
            }
        }
    }
    if (sWalkReject && (slots ? g.flatVerts == 0 : !flatBits) && command_off_screen(V, tris, count)) {
        return;
    }
    if (!sTriStateValid) {
        build_draw_state(&sTriState, FALSE);
        sTriStateValid = TRUE;
    }
    state = sTriState;
    if (fog && UNLIKELY(sFogSkip) && !g.combinerShadeAlpha) {
        // P60 C (DKR_FOG_SKIP): nothing reads the shade alpha: the vertices keep their own, no late factors
        fog = FALSE;
    }
    if (UNLIKELY(slots && fog && g.vertsWithoutFog)) {
        fog_late_vertices();
    }
    if (!textured) {
        state.textures[0] = NULL;
        state.textures[1] = NULL;
    }
    viewport_init(&vp);
    // The GPU (and the host's renderer) culls by the sign of a triangle's area on the screen. For the finished
    // vertices' x, y and w (with the viewport folded in, see below) that is the sign of the 3x3 determinant of their
    // (x, y, w) rows wherever all three w are positive, and of the part in front of the camera of one that crosses it
    // (clipping keeps the winding). Folding the viewport scales the determinant by scaleX * scaleY. Culling mode 1
    // drops triangles clockwise on the screen, whose determinant is negative, and mode 2 counter clockwise ones.
    keepSign = (vp.scaleX * vp.scaleY < 0.0f) != (frontCull == 2) ? -1.0f : 1.0f;
    // Texture coordinates are only worked out for the textures the draw uses; the others are left at zero.
    tex0 = state.textures[0] != NULL;
    tex1 = state.textures[1] != NULL;
    if (sPresetAxes != NULL) {
        // A native material's own axes, worked out from these tiles and textures already (native_record_append).
        u0 = sPresetAxes[0], v0 = sPresetAxes[1], u1 = sPresetAxes[2], v1 = sPresetAxes[3];
    } else {
        if (tex0) {
            const GfxTexture *tex = state.textures[0];
            float shift = texel_centre_shift(tex);
            tex_axis_init(&u0, tile0->shifts, tile0->uls, tex->width, shift);
            tex_axis_init(&v0, tile0->shiftt, tile0->ult, tex->height, shift);
        }
        if (tex1) {
            const GfxTexture *tex = state.textures[1];
            float shift = texel_centre_shift(tex);
            tex_axis_init(&u1, tile1->shifts, tile1->uls, tex->width, shift);
            tex_axis_init(&v1, tile1->shiftt, tile1->ult, tex->height, shift);
        }
    }
    if (tex1 || run) {
        // (A sprite run (P80 S) has its page in the state already, and each tile's axes moved into it: sRunAxes.)
    } else if (tex0 && ((sAtlasOn && ((sAtlasKinds >> sDrawKind) & 1) && !u0.divide && !v0.divide) || sSprPinned)) {
        s32 minU = 0x7FFF, maxU = -0x8000, minV = 0x7FFF, maxV = -0x8000;
        GfxTexture *page;
        if (UNLIKELY(sSprCheckOn)) {
            sSprChkAxes[0] = u0;
            sSprChkAxes[1] = v0;
            sSprChkTex = state.textures[0];
        }
        for (i = 0; i < count; i++) {
            const TexCoords *c = &tris[i].uv0;
            for (k = 0; k < 3; k++) {
                minU = c[k].u < minU ? c[k].u : minU;
                maxU = c[k].u > maxU ? c[k].u : maxU;
                minV = c[k].v < minV ? c[k].v : minV;
                maxV = c[k].v > maxV ? c[k].v : maxV;
            }
        }
        page = atlas_page_for(state.textures[0], &u0, &v0, minU, maxU, minV, maxV, sSprPinned);
        if (page != NULL) {
            state.textures[0] = page;
        }
        if (UNLIKELY(sSprCheckOn)) {
            sSprChkPage = page;
        }
    }
    // While no loaded vertex is flat (the 3D world) no triangle is, so DKR_WALK_LEAN skips the checks per triangle.
    anyFlat = !sWalkLean || (slots ? g.flatVerts != 0 : flatBits != 0);
    // The second texture's coordinates are only read by draws that bind one (gfx_c3d.c's write_vertices, the
    // software renderers), so with DKR_WALK_LEAN the others leave the batch's old, finite values in them.
    zeroTex1 = !tex1 && !sWalkLean;
    // Vertices of earlier commands (or loads) can't be shared: the vertex data, viewport and fog may have changed.
    sBatchGeneration++;
    generation = sBatchGeneration;
    shared_vertices_clear();
    for (i = 0; i < count; i++) {
        const Triangle *t = &tris[i];
        TexCoords uv[3]; // uv0, uv1 and uv2, copied out as the three loads they are (not indexed past uv0)
        uv[0] = t->uv0;
        uv[1] = t->uv1;
        uv[2] = t->uv2;
        const u8 *idx = &t->verticesArray[1]; // vi0, vi1 and vi2
        u8 flat = 0, batchKey;
        u16 *out;

        if (idx[0] >= MAX_VERTICES || idx[1] >= MAX_VERTICES || idx[2] >= MAX_VERTICES) {
            continue;
        }
        if (run && sRunTriTile[i] != runTile) {
            // P80 S: the next tile of the run. Its axes; and corners already written for the slots it uses were
            // another tile's texture, so they aren't shared (each tile's own draw started a new table too).
            runTile = sRunTriTile[i];
            u0 = sRunAxes[runTile * 2];
            v0 = sRunAxes[runTile * 2 + 1];
            shared_vertices_clear();
        }
        // Backface culling: flag 0x40 means double sided. The game mirrors the viewport for mirror mode.
        state.cullMode = (t->flags & BACKFACE_DRAW) ? 0 : frontCull;
        if (anyFlat) {
            u8 flat0 = V[idx[0]].flat, flat1 = V[idx[1]].flat, flat2 = V[idx[2]].flat;
            flat = (flat0 && flat1 && flat2) ? (flat0 | flat1 | flat2) : 0; // 1, or GFX_FLAT_PLACED (3) if a sprite
            if (flat == 1 && tex0 && !flat_triangle_spans_screen(V, idx, &vp)) {
                // Textured and narrower than the screen (a menu's wooden box): on a wide screen it keeps its shape
                // as it slides past the N64 edge, rather than a corner near the edge snapping out to the wide one's.
                flat = GFX_FLAT_PLACED;
            }
        }
        state.flat = flat;
        if (UNLIKELY(sAuditFrame) && !flat) {
            audit_triangle(V, idx, state.cullMode != 0, keepSign, &vp);
        }
        if (!flat && !UNLIKELY(sGxMirrorOn) &&
            (vertex_outcode(&V[idx[0]], &vp) & vertex_outcode(&V[idx[1]], &vp) &
             vertex_outcode(&V[idx[2]], &vp)) != 0) {
            sWalkRejectedTris++;
            continue;
        }
        if (sCpuCull && state.cullMode != 0 && !flat) {
            // Flat draws keep the GPU's culling: on a wide screen gfx_flat_x moves their corners unevenly.
            s32 face = face_test(&V[idx[0]], &V[idx[1]], &V[idx[2]], keepSign);
            if (face == FACE_AWAY) {
                continue; // A back face, or edge on (no area: nothing would be drawn)
            }
            if (face == FACE_FRONT) {
                state.cullMode = 0;
            }
        }
        batchKey = state.cullMode | (flat << 2);
        if (batchKey == batchedKey && sBatchCount > 0 && batch_has_room()) {
            // Only the culling and flatness change from one triangle to the next, so the batch's state is still this
            // one.
            out = &sBatchIndices[sBatchCount++ * 3];
        } else {
            out = batch_triangle(&state);
            batchedKey = batchKey;
            if (sBatchGeneration != generation) {
                // The batch was flushed: its vertices are gone.
                generation = sBatchGeneration;
                shared_vertices_clear();
            }
        }
        for (k = 0; k < 3; k++) {
            SharedVertex *shared = &sShared.entries[idx[k]];
            u32 key = uv[k].texCoords; // Both coordinates, as the table's key
            const RspVertex *in;
            GfxVertex *v;
            s32 q, n;
            u32 rgba;
            u16 index;

            n = sSharedCount[idx[k]];
            for (q = 0; q < n; q++) {
                if (shared->key[q] == key) {
                    break;
                }
            }
            if (q < n) {
                out[k] = shared->index[q];
                continue;
            }
            index = (u16) sBatchVertices++;
            v = &sBatchVerts[index];
            out[k] = index;
            if (n < SHARED_PER_VERTEX) {
                shared->key[n] = key;
                shared->index[n] = index;
                sSharedCount[idx[k]] = n + 1;
            }
            // The finished vertex: the N64 viewport folded in, and with G_FOG set the RSP replaces the shade alpha
            // with the fog factor.
            in = &V[idx[k]];
            v->x = in->x * vp.scaleX + in->w * vp.transX;
            v->y = in->y * vp.scaleY + in->w * vp.transY;
            v->z = in->z;
            v->w = in->w;
            rgba = (in->rgba & foldAnd) | foldOr; // P80 E: a folded colour (fold_colour), else as it is
            if (fog) {
                rgba = (rgba & 0x00FFFFFFu) | (in->fogFlat << 24);
            }
            __builtin_memcpy(&v->r, &rgba, 4);
            if (tex0) {
                v->u0 = tex_axis_coord(&u0, uv[k].u);
                v->v0 = tex_axis_coord(&v0, uv[k].v);
            } else {
                v->u0 = v->v0 = 0.0f;
            }
            if (tex1) {
                v->u1 = tex_axis_coord(&u1, uv[k].u);
                v->v1 = tex_axis_coord(&v1, uv[k].v);
            } else if (zeroTex1) {
                v->u1 = v->v1 = 0.0f;
            }
            if (!run && UNLIKELY(sSprCheckOn)) {
                spr_batch_check_vertex(v, &uv[k]);
            }
        }
    }
}

static NOINLINE HOT_WALK void draw_dkr_triangles(const Triangle *tris, s32 count, s32 textured) {
    draw_triangles_impl(g.verts, TRUE, 0, tris, count, textured, 0);
}

/* The same from vertices the caller made (record_vertices), not the RSP's slots. */
static NOINLINE HOT void draw_record_triangles(const RspVertex *verts, s32 flatBits, const Triangle *tris, s32 count,
                                           s32 textured) {
    draw_triangles_impl(verts, FALSE, flatBits, tris, count, textured, 0);
}

#define OP(x) ((u8) (x))

/******************************** Native model meshes (NR1) ********************************/

/*
 * Roadmap NR1 (DKR_NATIVE_MESH, port_drawtag.h): a model batch tagged PORT_NATIVE_TAG is drawn from the renderer's own
 * tables rather than through the N64's vertex slots. The first time a batch's triangles are seen, their corners (a
 * vertex with one set of texture coordinates) are listed once, with each triangle's three corners as numbers into
 * that list. After that a frame transforms each of the batch's vertices once into a local array and writes each
 * corner a triangle uses straight into the draw batch: no slot bookkeeping, no search for a vertex already written,
 * no per triangle flatness checks. The triangles are kept with the tables and compared each frame, so a model whose
 * triangles change (or memory reused by another) gets new tables. The result is the same draw the walk would make
 * (the same vertices, culling and batches), so frames are identical; anything unusual leaves the tag unused.
 */
#define NATIVE_TABLE_SIZE 2048         // Meshes remembered (a power of two); full at three quarters, then all forgotten
#define NATIVE_POOL_BYTES (640 * 1024) // Their tables; full, all are forgotten
/* Four times the meshes and room of the first version: a Whale Bay race draws ~590 different triangle lists, more than
 * the old 384, so all were forgotten and remade every ~100 frames. */
#define NATIVE_TABLE_LIMIT (NATIVE_TABLE_SIZE * 3 / 4)
#define NATIVE_POOL_LIMIT NATIVE_POOL_BYTES

#define NATIVE_MAX_CORNERS 1024
#define NATIVE_MAX_LOADS 4

typedef struct NativeMesh {
    // What a lookup reads first, in one cache line (the table is lined up on lines, NativeMesh is 96 bytes)
    const Triangle *tris; // The game's triangles (the key); NULL: unused
    u16 numTris, numCorners;
    u16 capTris;      // The triangles its tables have room for
    u8 maxVertex;     // The highest vertex number used
    u8 usable;        // Fits the tables (corners)
    u32 checkedFrame; // The frame its triangles were last compared in
    u32 trisStamp;    // sTrisValid when its triangles were last compared as unchanged by the game
    u32 shared;       // sShareEpoch when the backend was last handed these tables themselves
    u8 changes;       // Tables changed in place after being made (copied to the backend from then on)
    u8 kit, kitBatch; // P91 (DKR_KIT_FAST): the kart kit plan (its number plus 1; NATIVE_KIT_SHARED: several) and batch
                      // that hold these tables (native_kit_changed)
    u32 *cornerUv;    // As TexCoords.texCoords
    u16 *triCorners;  // Three a triangle
    u8 *cornerVertex;
    u8 *backface;     // Each triangle's BACKFACE_DRAW flag (DKR_NATIVE_REMOTE copies these)
    Triangle *copy;   // What they held when the tables were made
    s16 minU, maxU, minV, maxV; // The texture coordinates' box, for the atlas
    const Vertex *boxSrc; // The vertices boxMin/boxMax were taken from (the track's don't move)
    u32 boxLoads;         // gPortLevelLoads then
    s16 boxMin[3], boxMax[3];
    u16 *gpuIdx;  // P68 (DKR_KART_BATCH bit 2): the corner triples, cull group 0's then 1's (kart_gpu_idx), or NULL
    u16 gpuN[2];  // Their triangles in each group
    u8 gpuOk;     // gpuIdx holds these tables' lists (cleared when native_build remakes them)
    u8 resGen;    // DKR_KART_RESIDENT: goes up whenever the tables change (a kept GPU mesh made before is stale)
    u16 resSlot;  // DKR_KART_RESIDENT: its slot in sKartRes plus 1, or 0 (checked against the slot's owner)
} __attribute__((aligned(32))) NativeMesh;
_Static_assert(sizeof(NativeMesh) == 96 || sizeof(void *) != 4, "a NativeMesh is three 32-byte lines");

static NativeMesh sNativeMeshes[NATIVE_TABLE_SIZE];
_Static_assert(NATIVE_TABLE_SIZE == 2048 && NATIVE_POOL_BYTES == 640 * 1024, "read_switches sets the limits from these");
static u32 sNativeMeshCount;
static u8 *sNativePool;
static u32 sNativePoolUsed;
static RspVertex sNativeVerts[MAX_VERTICES];
static u8 sNativeOut[MAX_VERTICES]; // Their screen edges (vertex_outcode)
static float sNativeSx[MAX_VERTICES], sNativeSy[MAX_VERTICES]; // Their screen x and y
static u16 sNativeCornerIndex[NATIVE_MAX_CORNERS];
static u32 sNativeCornerStamp[NATIVE_MAX_CORNERS];
static u32 sNativeStamp;
static unsigned long sNativeDrawn, sNativeDeclined; // Batches drawn natively, tags left unused (profiler)

/* The native meshes drawn and declined since the last call (profiler). */
void gfx_native_mesh_take(unsigned long *drawn, unsigned long *declined) {
    *drawn = sNativeDrawn;
    *declined = sNativeDeclined;
    sNativeDrawn = 0;
    sNativeDeclined = 0;
}

static u8 sNativeShared; // Some mesh's tables have been handed to the backend
static u32 sShareEpoch = 1; // Counts the drains after which no tables are the backend's

/* Tables about to be changed or thrown away while the backend may still read them: it finishes what it has. */
static COLD NOINLINE void native_unshare(void) {
    gfx_split_drain();
    sNativeShared = 0;
    sShareEpoch++;
    sNativeUnshares++;
}

static u32 sNativeForgets; // native_forget_all's calls (native_gpu_run's guard)

static void kart_res_drop_all(void);

static inline void native_kit_changed(const NativeMesh *e) {
    if (e->kit == NATIVE_KIT_SHARED) {
        sNativeKitGen++;
    } else if (e->kit != 0) {
        sKitDirty[e->kit - 1] |= 1ull << e->kitBatch;
    }
}

static COLD void native_forget_all(void) {
    sNativeForgets++;
    kart_res_drop_all(); // Every slot's owner is about to be emptied
    if (sNativeShared) {
        native_unshare();
    }
    __builtin_memset(sNativeMeshes, 0, sizeof(sNativeMeshes));
    sNativeMeshCount = 0;
    sNativePoolUsed = 0;
}

static void *native_alloc(u32 bytes) {
    void *p;
    bytes = (bytes + 7) & ~7u;
    if (sNativePool == NULL) {
        sNativePool = (u8 *) plat_malloc(NATIVE_POOL_BYTES);
        if (sNativePool == NULL) {
            return NULL;
        }
    }
    if (sNativePoolUsed + bytes > NATIVE_POOL_LIMIT) {
        return NULL;
    }
    p = sNativePool + sNativePoolUsed;
    sNativePoolUsed += bytes;
    return p;
}

/* Lists the corners of the triangles into e (whose slot is reserved). Returns FALSE when out of room. */
static COLD s32 native_build(NativeMesh *e, const Triangle *tris, s32 count, s32 reuse) {
    u32 i, k, n = 0;
    u8 *cornerVertex;
    u32 *cornerUv;
    u16 *triCorners;
    u8 *backface;
    if (reuse && e->shared == sShareEpoch && sNativeShared) {
        // The backend may still read these tables: new ones are made beside them (the pool's room comes back
        // when it is emptied, after a drain).
        e->cornerVertex = (u8 *) native_alloc(e->capTris * 3);
        e->cornerUv = (u32 *) native_alloc(e->capTris * 3 * sizeof(u32));
        e->triCorners = (u16 *) native_alloc(e->capTris * 3 * sizeof(u16));
        e->backface = (u8 *) native_alloc(e->capTris);
        e->shared = 0;
        sNativeCopies++;
    }
    if (reuse) {
        e->changes = 1;
        // The same number of triangles changed in place (a racer's face, a scrolled texture: only their texture
        // coordinates move): the tables are remade where they are, instead of taking new room every time, which
        // filled the pool every few seconds and had every mesh's tables remade.
        cornerVertex = e->cornerVertex;
        cornerUv = e->cornerUv;
        triCorners = e->triCorners;
        backface = e->backface;
    } else {
        e->copy = (Triangle *) native_alloc(count * sizeof(Triangle));
        cornerVertex = (u8 *) native_alloc(count * 3);
        cornerUv = (u32 *) native_alloc(count * 3 * sizeof(u32));
        triCorners = (u16 *) native_alloc(count * 3 * sizeof(u16));
        backface = (u8 *) native_alloc(count);
        e->capTris = (u16) count;
    }
    if (e->copy == NULL || cornerVertex == NULL || cornerUv == NULL || triCorners == NULL || backface == NULL) {
        return FALSE;
    }
    if (!reuse) {
        e->changes = 0;
        e->shared = 0;
    }
    __builtin_memcpy(e->copy, tris, count * sizeof(Triangle));
    e->minU = e->minV = 0x7FFF;
    e->maxU = e->maxV = -0x8000;
    e->maxVertex = 0;
    for (i = 0; i < (u32) count; i++) {
        const Triangle *t = &tris[i];
        const TexCoords *c = &t->uv0;
        backface[i] = t->flags & BACKFACE_DRAW;
        for (k = 0; k < 3; k++) {
            u8 vi = t->verticesArray[1 + k];
            u32 uv = c[k].texCoords, q;
            for (q = 0; q < n; q++) {
                if (cornerVertex[q] == vi && cornerUv[q] == uv) {
                    break;
                }
            }
            if (q == n) {
                cornerVertex[n] = vi;
                cornerUv[n] = uv;
                n++;
            }
            triCorners[i * 3 + k] = (u16) q;
            e->maxVertex = vi > e->maxVertex ? vi : e->maxVertex;
            e->minU = c[k].u < e->minU ? c[k].u : e->minU;
            e->maxU = c[k].u > e->maxU ? c[k].u : e->maxU;
            e->minV = c[k].v < e->minV ? c[k].v : e->minV;
            e->maxV = c[k].v > e->maxV ? c[k].v : e->maxV;
        }
    }
    e->cornerVertex = cornerVertex;
    e->cornerUv = cornerUv;
    e->triCorners = triCorners;
    e->backface = backface;
    e->numTris = (u16) count;
    e->numCorners = (u16) n;
    e->usable = n <= NATIVE_MAX_CORNERS;
    e->tris = tris;
    e->checkedFrame = (u32) sFrameCount;
    e->boxSrc = NULL;
    e->gpuOk = 0;
    e->resGen++;
    native_kit_changed(e);
    if (!reuse) {
        e->gpuIdx = NULL; // (made again for capTris when needed)
    }
    return TRUE;
}

/* Whether the triangles are still those the tables were made from, compared a word at a time in place
 * (the library memcmp is a call into code otherwise not in the instruction cache, made for every batch). */
static inline s32 native_tris_same(const Triangle *a, const Triangle *b, s32 count) {
    const u32 *wa = (const u32 *) a, *wb = (const u32 *) b;
    u32 i, n = (u32) count * (sizeof(Triangle) / 4), diff = 0;
    _Static_assert(sizeof(Triangle) % 4 == 0 && _Alignof(Triangle) >= 4, "triangles are compared as words");
#pragma GCC unroll 1
    for (i = 0; i < n; i++) {
        diff |= wa[i] ^ wb[i];
    }
    return diff == 0;
}

/* Triangles whose texture coordinates alone changed (a racer's blinking face, a scrolled texture), each corner
 * still having one texture coordinate: the corners' coordinates are updated in place, without listing the corners
 * again. FALSE, changing nothing that matters, if the tables must be made again. Two corners that now
 * have the same coordinate stay two, which only costs a vertex. */
static s32 native_uv_update(NativeMesh *e, const Triangle *tris, s32 count) {
    u32 i, k, n = e->numCorners;
    s32 wasShared = FALSE;
    if (!e->usable || n > NATIVE_MAX_CORNERS) {
        return FALSE;
    }
    for (i = 0; i < (u32) count; i++) {
        if (tris[i].vertices != e->copy[i].vertices) {
            return FALSE;
        }
    }
    if (e->shared == sShareEpoch && sNativeShared) {
        // As native_build, the backend's copy of the coordinates is left as it is.
        u32 *uv = (u32 *) native_alloc(e->capTris * 3 * sizeof(u32));
        if (uv == NULL) {
            return FALSE;
        }
        __builtin_memcpy(uv, e->cornerUv, n * sizeof(u32));
        e->cornerUv = uv;
        e->shared = 0;
        wasShared = TRUE;
        sNativeCopies++;
    }
    e->changes = 1;
    e->resGen++; // (corners' texture coordinates rewritten below)
    native_kit_changed(e);
    ++sNativeStamp;
    for (i = 0; i < (u32) count; i++) {
        const TexCoords *c = &tris[i].uv0;
        for (k = 0; k < 3; k++) {
            u32 q = e->triCorners[i * 3 + k];
            if (sNativeCornerStamp[q] != sNativeStamp) {
                sNativeCornerStamp[q] = sNativeStamp;
                sNativeCornerIndex[q] = 0;
                e->cornerUv[q] = c[k].texCoords;
            } else if (e->cornerUv[q] != c[k].texCoords) {
                // One corner now has two coordinates (cornerUv is remade by native_build). The backend may still
                // read the other tables (triCorners, cornerVertex, backface), so the mesh stays marked shared and
                // native_build makes every table new instead of rewriting them in place.
                if (wasShared) {
                    e->shared = sShareEpoch;
                }
                return FALSE;
            }
        }
    }
    e->minU = e->minV = 0x7FFF;
    e->maxU = e->maxV = -0x8000;
    for (i = 0; i < (u32) count; i++) {
        const TexCoords *c = &tris[i].uv0;
        for (k = 0; k < 3; k++) {
            e->minU = c[k].u < e->minU ? c[k].u : e->minU;
            e->maxU = c[k].u > e->maxU ? c[k].u : e->maxU;
            e->minV = c[k].v < e->minV ? c[k].v : e->minV;
            e->maxV = c[k].v > e->maxV ? c[k].v : e->maxV;
        }
    }
    __builtin_memcpy(e->copy, tris, count * sizeof(Triangle));
    return TRUE;
}

/* The tables of these triangles, made if need be; NULL if they can't be. */
const void *volatile gPortTrisRing[PORT_TRIS_RING];
volatile unsigned int gPortTrisHead, gPortTrisEpoch;
static u32 sTrisTail, sTrisValid = 1, sTrisLevel, sTrisEpochSeen;

static void native_tris_mark(const Triangle *tris);

/* At the start of each frame: the batches the game has changed since (port_tris_changed) are
 * compared at their next draw; another level, a freed model or more changes than the ring holds has all compared. */
static NOINLINE void native_tris_take(void) {
    u32 head = gPortTrisHead, start = sTrisTail;
    __sync_synchronize(); // The head before its entries
    if (sTrisLevel != gPortLevelLoads || sTrisEpochSeen != gPortTrisEpoch || head - start > PORT_TRIS_RING) {
        if (sTrisLevel == gPortLevelLoads && head - start > PORT_TRIS_RING) {
            track_drop_all(); // Which track batches changed is lost: all are made again from what they hold now
        } else if (sTrackBakedLoads == gPortLevelLoads) {
            // P55 S1: a table baked during the load (track_bake) was made from the triangles as they were then, so the
            // changes reported since (texture scrolls in the level's first game frames, before its first walked
            // frame) must still reach it, or it keeps drawing the old ones (found by DKR_TRACK_BAKE_CHECK). On a new
            // level the ring is read from where it stood at the bake; with only the epoch changed, from the tail.
            u32 from = sTrisLevel != gPortLevelLoads ? sTrackBakeTrisHead : start;
            if (head - from > PORT_TRIS_RING) {
                track_drop_all(); // Lost: made again from what they hold now, at first sight
                sTrackBakedLoads = ~0u;
            } else {
                for (; from != head; from++) {
                    track_tris_mark((const Triangle *) gPortTrisRing[from % PORT_TRIS_RING]);
                }
            }
        }
        sTrisLevel = gPortLevelLoads;
        sTrisEpochSeen = gPortTrisEpoch;
        sTrisValid++;
        sTrisTail = head;
        return;
    }
    while (sTrisTail != head) {
        const Triangle *changed = (const Triangle *) gPortTrisRing[sTrisTail % PORT_TRIS_RING];
        native_tris_mark(changed);
        track_tris_mark(changed);
        sTrisTail++;
    }
    __sync_synchronize();
    if (gPortTrisHead - start > PORT_TRIS_RING) {
        sTrisValid++; // Entries were written over while being read
        track_drop_all();
    }
}

/* track: a level or model batch (not made anew each frame), whose triangles only the game code that calls
 * port_tris_changed changes in place. */
/* Has every mesh kept for these triangles (any count) compared at its next draw. */
static void native_tris_mark(const Triangle *tris) {
    u32 h = (u32) ((u32) ((size_t) tris >> 4) * 2654435761u) >> (32 - 11), probes;
    for (probes = 0; probes < NATIVE_TABLE_SIZE; probes++) {
        NativeMesh *e = &sNativeMeshes[(h + probes) & (NATIVE_TABLE_SIZE - 1)];
        if (e->tris == NULL) {
            break;
        }
        if (e->tris == tris) {
            e->trisStamp = 0;
            if (sKitFastCheck != 2) { // (DKR_KIT_FAST_CHECK 2, rule K6: the kit's kept look doesn't hear of it)
                native_kit_changed(e);
            }
        }
    }
}

/* native_find for an entry e that holds these triangles (e->tris == tris, e->numTris == count): compared or skipped
 * as they need, remade if changed. Also P55 S4 stage 2's resident handle (res_find), which knows e already. */
/* native_hit's comparison (and remaking when changed): its rare part, out of line. */
static NOINLINE NativeMesh *native_hit_compare(NativeMesh *e, const Triangle *tris, s32 count, s32 track, s32 skip) {
    if (native_tris_same(e->copy, tris, count)) {
        e->checkedFrame = (u32) sFrameCount;
        e->trisStamp = track ? sTrisValid : 0;
        return e->usable ? e : NULL;
    }
    if (skip) {
        sTrisMissed++;
        if (UNLIKELY(sTrisMissed < 20)) {
            plat_log("NDRAW triangles %p changed without port_tris_changed (frame %u)", (const void *) tris,
                     (unsigned) sFrameCount);
        }
    }
    e->checkedFrame = (u32) sFrameCount;
    e->trisStamp = track ? sTrisValid : 0;
    if (e->copy != NULL && native_uv_update(e, tris, count)) {
        return e->usable ? e : NULL;
    }
    // Changed: new tables (the old ones' room is only won back when all are forgotten, unless they are
    // remade in place)
    if (!native_build(e, tris, count, e->copy != NULL)) {
        native_forget_all();
        return NULL;
    }
    return e->usable ? e : NULL;
}

static inline __attribute__((always_inline)) NativeMesh *native_hit(NativeMesh *e, const Triangle *tris, s32 count,
                                                                    s32 dynamic, s32 track) {
    if (!dynamic && e->checkedFrame == (u32) sFrameCount) {
        // Already checked this frame: a model drawn for several objects (trees, props,
        // the same kart part twice) compares its triangles once.
        return e->usable ? e : NULL;
    }
    s32 skip = 0;
    if (track) {
        // Unchanged since its last comparison unless the game said it changed them
        // (native_tris_take). Every 64th frame in turn they are compared anyway, which counts any change made
        // without port_tris_changed (sTrisMissed).
        skip = e->trisStamp == sTrisValid;
        if (skip && ((sFrameCount + (u32) (e - sNativeMeshes)) & 63) != 0) {
            e->checkedFrame = (u32) sFrameCount;
            sTrisSkipped++;
            return e->usable ? e : NULL;
        }
    }
    return native_hit_compare(e, tris, count, track, skip);
}

static NOINLINE HOT NativeMesh *native_find(const Triangle *tris, s32 count, s32 dynamic, s32 track) {
    // Triangle lists are 16-byte aligned, so the product's low bits would only start a search in a quarter of the
    // table; its top bits are spread over all of it.
    u32 h = (u32) ((u32) ((size_t) tris >> 4) * 2654435761u) >> (32 - 11), probes;
    NativeMesh *e;
    if (count <= 0 || count > 0xFFFF) {
        return NULL;
    }
    for (probes = 0; probes < NATIVE_TABLE_SIZE; probes++) {
        e = &sNativeMeshes[(h + probes) & (NATIVE_TABLE_SIZE - 1)];
        if (e->tris == NULL) {
            break;
        }
        if (e->tris == tris && e->numTris != count && dynamic && count <= e->capTris) {
            // Made anew with another number of triangles (a shadow): remade in its own room.
            if (!native_build(e, tris, count, TRUE)) {
                native_forget_all();
                return NULL;
            }
            return e->usable ? e : NULL;
        }
        if (e->tris == tris && e->numTris == count) {
            return native_hit(e, tris, count, dynamic, track);
        }
    }
    if (probes == NATIVE_TABLE_SIZE || sNativeMeshCount >= NATIVE_TABLE_LIMIT) {
        native_forget_all();
        return NULL;
    }
    if (!native_build(e, tris, count, FALSE)) {
        native_forget_all();
        return NULL;
    }
    sNativeMeshCount++;
    return e->usable ? e : NULL;
}

/*
 * The PORT_NATIVE_TAG at dl[-1]: draws the batch whose commands follow (vertex loads, matrix selects, then the
 * triangles) and returns how many of them it used, or 0 to leave them to the walk.
 */
static NOINLINE HOT_WALK s32 native_mesh(const Gfx *dl, s32 remaining) {
    struct {
        const Vertex *src;
        s32 count, dest, matrix;
    } loads[NATIVE_MAX_LOADS];
    s32 numLoads = 0, n, cur = g.curMatrix, next = 0, total = 0, used = 0, i, k, count = 0, textured = 0;
    s32 fog = (g.geometryMode & G_FOG) != 0;
    const Triangle *tris = NULL;
    NativeMesh *mesh;
    GfxDrawState state;
    Tile *tile0 = &g.tiles[0], *tile1 = &g.tiles[1];
    TexAxis u0, v0, u1, v1;
    Viewport vp;
    u8 batchedKey = 0xFF;
    u8 frontCull = g.vpScale[0] < 0.0f ? 2 : 1;
    s32 tex0, tex1, zeroTex1;
    u32 generation, stamp;
    float keepSign, fogMul = g.fogMul, fogOffset = g.fogOffset;

    for (n = 0; n < 8 && n < remaining; n++) {
        PortCmd pc;
        s32 kind = port_cmd(dl[n].words.w0, dl[n].words.w1, &pc);
        if (kind == PCMD_VTX) {
            s32 c = pc.count;
            s32 dest = pc.flag ? next : 0;
            if (numLoads == NATIVE_MAX_LOADS) {
                break;
            }
            loads[numLoads].src = (const Vertex *) seg_addr(pc.addr);
            loads[numLoads].count = c;
            loads[numLoads].dest = dest;
            loads[numLoads].matrix = cur;
            numLoads++;
            next = dest + c;
            total = next > total ? next : total;
        } else if (kind == PCMD_MVP) {
            cur = pc.count;
        } else if (kind == PCMD_TRI) {
            tris = (const Triangle *) seg_addr(pc.addr);
            count = pc.count;
            textured = pc.flag;
            used = n + 1;
            break;
        } else {
            break;
        }
    }
    if (used == 0 || numLoads == 0 || total > MAX_VERTICES || g.billboard || UNLIKELY(sTracing) ||
        UNLIKELY(sAuditFrame | sGxBigOn) || UNLIKELY(gGfxSweep) || sAnyPending ||
        (sGpuTransform && ((sGpuKinds >> sDrawKind) & 1))) {
        sNativeDeclined++;
        return 0;
    }
    for (i = 0; i < numLoads; i++) {
        float(*m)[4] = g.matrices[loads[i].matrix];
        if (m[0][3] == 0.0f && m[1][3] == 0.0f && m[2][3] == 0.0f) {
            sNativeDeclined++;
            return 0; // Flat (orthographic): the walk's flatness rules apply
        }
    }
    mesh = native_find(tris, count, FALSE, FALSE);
    if (mesh == NULL || mesh->maxVertex >= total) {
        sNativeDeclined++;
        return 0;
    }

    // The loads, as load_vertices_now makes them (only what draw_dkr_triangles then reads).
    if (fog && !fog_needed(g.combinerShadeAlpha, total)) {
        fog = FALSE; // P60 C (DKR_FOG_SKIP): the combiner doesn't read the factor; the vertices keep their own alpha
    }
    for (i = 0; i < numLoads; i++) {
        RspVertex *verts = &sNativeVerts[loads[i].dest];
        const Vertex *src = loads[i].src;
        s32 c = loads[i].count;
        float(*m)[4] = g.matrices[loads[i].matrix];
#ifdef HAVE_VFP_VECTORS
        if (sVfpVectors) {
            transform_vertices_vfp(src, c, verts, m);
        } else
#endif
        {
            transform_vertices(src, c, verts, m);
        }
        for (k = 0; k < c; k++) {
            u32 rgba;
            __builtin_memcpy(&rgba, &src[k].r, 4);
            if (UNLIKELY(sLightOn)) {
                u8 *c = (u8 *) &rgba;
                c[0] = c[1] = c[2] = gfx_light_shade(src[k].r, src[k].g, src[k].b, sLight);
            }
            if (fog) {
                rgba = (rgba & 0x00FFFFFFu) | ((u32) fog_factor(&verts[k], fogMul, fogOffset) << 24);
            }
            verts[k].rgba = rgba;
        }
    }
    // The state the walk would be left in.
    g.curMatrix = cur;
    g.vertexIndex = 0;
    g.flatVerts &= ~(((total >= 64) ? ~0ULL : ((1ULL << total) - 1)));
    for (i = 0; i < numLoads; i++) {
        sMix.kinds[sDrawKind].verts += (unsigned long) loads[i].count;
    }
    sNativeDrawn++;
    sObjTris[sDrawObj] += count;

    if (sWalkReject && g.flatVerts == 0) {
        // command_off_screen's test on these vertices
        u32 all = 0x1F;
        viewport_init(&vp);
        for (i = 0; i < count && all != 0; i++) {
            const u16 *tc = &mesh->triCorners[i * 3];
            for (k = 0; k < 3; k++) {
                const RspVertex *v = &sNativeVerts[mesh->cornerVertex[tc[k]]];
                float w = v->w, x = v->x * vp.scaleX + w * vp.transX, y = v->y * vp.scaleY + w * vp.transY;
                u32 out = 0;
                out |= (x > w) ? 1 : 0;
                out |= (x < -w) ? 2 : 0;
                out |= (y > w) ? 4 : 0;
                out |= (y < -w) ? 8 : 0;
                out |= (w <= 1e-3f) ? 16 : 0;
                all &= out;
            }
        }
        if (all != 0 && count > 0) {
            sWalkRejected++;
            sWalkRejectedTris += (u32) count;
            return used;
        }
    }
    if (!sTriStateValid) {
        build_draw_state(&sTriState, FALSE);
        sTriStateValid = TRUE;
    }
    state = sTriState;
    if (!textured) {
        state.textures[0] = NULL;
        state.textures[1] = NULL;
    }
    viewport_init(&vp);
    keepSign = (vp.scaleX * vp.scaleY < 0.0f) != (frontCull == 2) ? -1.0f : 1.0f;
    tex0 = state.textures[0] != NULL;
    tex1 = state.textures[1] != NULL;
    if (tex0) {
        const GfxTexture *tex = state.textures[0];
        float shift = texel_centre_shift(tex);
        tex_axis_init(&u0, tile0->shifts, tile0->uls, tex->width, shift);
        tex_axis_init(&v0, tile0->shiftt, tile0->ult, tex->height, shift);
    }
    if (tex1) {
        const GfxTexture *tex = state.textures[1];
        float shift = texel_centre_shift(tex);
        tex_axis_init(&u1, tile1->shifts, tile1->uls, tex->width, shift);
        tex_axis_init(&v1, tile1->shiftt, tile1->ult, tex->height, shift);
    } else if (tex0 && sAtlasOn && ((sAtlasKinds >> sDrawKind) & 1) && !u0.divide && !v0.divide) {
        GfxTexture *page = atlas_page_for(state.textures[0], &u0, &v0, mesh->minU, mesh->maxU, mesh->minV, mesh->maxV,
                                          FALSE);
        if (page != NULL) {
            state.textures[0] = page;
        }
    }
    zeroTex1 = !tex1 && !sWalkLean;
    state.flat = 0;
    sBatchGeneration++;
    generation = sBatchGeneration;
    stamp = ++sNativeStamp;
    for (i = 0; i < count; i++) {
        const u16 *tc = &mesh->triCorners[i * 3];
        u8 batchKey;
        u16 *out;
        state.cullMode = (sWalkBackface ? mesh->backface[i] : (mesh->copy[i].flags & BACKFACE_DRAW)) ? 0 : frontCull;
        if (sCpuCull && state.cullMode != 0) {
            s32 face = face_test(&sNativeVerts[mesh->cornerVertex[tc[0]]], &sNativeVerts[mesh->cornerVertex[tc[1]]],
                                   &sNativeVerts[mesh->cornerVertex[tc[2]]], keepSign);
            if (face == FACE_AWAY) {
                continue;
            }
            if (face == FACE_FRONT) {
                state.cullMode = 0;
            }
        }
        batchKey = state.cullMode;
        if (batchKey == batchedKey && sBatchCount > 0 && batch_has_room()) {
            out = &sBatchIndices[sBatchCount++ * 3];
        } else {
            out = batch_triangle(&state);
            batchedKey = batchKey;
            if (sBatchGeneration != generation) {
                generation = sBatchGeneration;
                stamp = ++sNativeStamp;
            }
        }
        for (k = 0; k < 3; k++) {
            u32 cn = tc[k];
            const RspVertex *in;
            GfxVertex *v;
            TexCoords uv;
            u16 index;
            if (sNativeCornerStamp[cn] == stamp) {
                out[k] = sNativeCornerIndex[cn];
                continue;
            }
            index = (u16) sBatchVertices++;
            sNativeCornerStamp[cn] = stamp;
            sNativeCornerIndex[cn] = index;
            out[k] = index;
            v = &sBatchVerts[index];
            in = &sNativeVerts[mesh->cornerVertex[cn]];
            v->x = in->x * vp.scaleX + in->w * vp.transX;
            v->y = in->y * vp.scaleY + in->w * vp.transY;
            v->z = in->z;
            v->w = in->w;
            __builtin_memcpy(&v->r, &in->rgba, 4);
            uv.texCoords = mesh->cornerUv[cn];
            if (tex0) {
                v->u0 = tex_axis_coord(&u0, uv.u);
                v->v0 = tex_axis_coord(&v0, uv.v);
            } else {
                v->u0 = v->v0 = 0.0f;
            }
            if (tex1) {
                v->u1 = tex_axis_coord(&u1, uv.u);
                v->v1 = tex_axis_coord(&v1, uv.v);
            } else if (zeroTex1) {
                v->u1 = v->v1 = 0.0f;
            }
        }
    }
    return used;
}

/******************************** Native draws (NR0/NR1/NR2) ********************************/
/*
 * The game records a model batch as one PORT_NDRAW_TAG | material and two words of data (port_drawtag.h) instead of
 * its N64 commands. A material is captured once: the first time the game uses it, it emits the material's own
 * commands (forced in full) followed by PORT_NMAT_TAG | material, and the walk keeps the draw state, the two tiles and
 * the fog bit those commands left. A native draw then uses that state with the current colours, fog and scissor, and
 * the batch's vertices go through the native mesh path (each vertex transformed once, corners from cached tables).
 * A material whose textures the cache has since dropped is marked bad and drawn again by the game's commands next
 * time (gPortNMatBad).
 */
#define NMAT_MAX 1024
static u8 sTkOf[NMAT_MAX]; // DKR_TRACK_KEEP: a material's kept state + 1 (sTkKeeps)
typedef struct NMat {
    GfxDrawState state;
    Tile tiles[2];
    u16 texEntry[2];
    u8 texGen[2];
    u8 valid, fog;
    u8 shadeAlpha; // P60 C: its combiner reads the shade alpha (combiner_shade_alpha)
    u8 axReady; // axes[] hold the texture axes for its tiles and textures
    TexAxis axes[4]; // u0, v0, u1, v1
    u32 texOkFrame, texOkEpoch; // P61 W2: the frame and sTexFreeEpoch its textures were last found usable at
} NMat;
static NMat sNMats[NMAT_MAX];
static u32 sNMatEpoch; // P86: moves when a material a paged kart draws with is captured or dropped (kit_page_pass)
static u8 sNMatKart[NMAT_MAX];  // ... those materials (set by the kart page's looks)
static u16 sNMatGen[NMAT_MAX];  // ... and how often each was (a kart whose own didn't move keeps its look:
                                // kit_page_mats)
#define NMAT_KART_MOVED(id)                                                                                            \
    do {                                                                                                               \
        if (sNMatKart[(id) & (NMAT_MAX - 1)]) {                                                                        \
            sNMatGen[(id) & (NMAT_MAX - 1)]++;                                                                         \
            sNMatEpoch++;                                                                                              \
        }                                                                                                              \
    } while (0)
extern volatile unsigned char gPortNMatBad[];
extern volatile unsigned short gPortNMatSeen[]; // Captures run, per material (obj_asm.c)

static s32 tex_entry_of(const GfxTexture *t) {
    const u8 *base = (const u8 *) sTexCache, *p = (const u8 *) t;
    if (t == NULL || p < base || p >= base + sizeof(sTexCache)) {
        return -1;
    }
    return (s32) ((p - base) / sizeof(TexCacheEntry));
}

static GfxTexture *handle_texture(void);

/* Two cache textures decoded from the same texels the same way. The cache can hold a texture twice: find_texture
 * stops probing at the first free entry, so once an entry before a texture's is freed, its next lookup decodes it
 * again there. The pixels are the same, so DKR_NATIVE_TEXHANDLE=2 doesn't count these. */
static s32 same_cache_texture(const GfxTexture *a, const GfxTexture *b) {
    s32 i = tex_entry_of(a), j = tex_entry_of(b);
    const TexCacheEntry *x, *y;
    if (i < 0 || j < 0 || a->filter != b->filter) {
        return FALSE;
    }
    x = &sTexCache[i];
    y = &sTexCache[j];
    return x->addr == y->addr && x->tlut == y->tlut && x->hash == y->hash && x->width == y->width &&
           x->height == y->height && x->fmt == y->fmt && x->siz == y->siz && x->lineSwapped == y->lineSwapped &&
           x->wrapS == y->wrapS && x->wrapT == y->wrapT && x->tlutType == y->tlutType;
}

static void lane_forget(u32 id);
static COLD void nmat_capture(u32 id) {
    NMat *m = &sNMats[id & (NMAT_MAX - 1)];
    u32 decodesFailed = sDecodesFailed;
    s32 k;
    NMAT_KART_MOVED(id);
    lane_forget(id); // (P93: what the sprite lane keeps of this material)
    if (PLAT_DEBUG_TOOLS && UNLIKELY(sNMatDropCheck == 2) && sNMatDropBreakEpoch != plat_checks_epoch()) {
        // DKR_NMAT_DROPPED_CHECK=2 (rule K6), once a race: this capture is left unrun, as one in a list the renderer
        // never got; the check must count it (the game sent it). Dropped as a gone material is, so it's made again.
        sNMatDropBreakEpoch = plat_checks_epoch();
        m->valid = FALSE;
        gPortNMatBad[id & (NMAT_MAX - 1)] = 1;
        plat_log("material check: a capture left unrun on purpose (DKR_NMAT_DROPPED_CHECK=2), frame %d", (int) sFrameCount);
        return;
    }
    gPortNMatSeen[id & (NMAT_MAX - 1)]++; // DKR_NMAT_DROPPED_CHECK's truth (obj_asm.c nmat_check_frame)
    // R3: the texture just set by handle, if it is still what TMEM holds, instead of a lookup.
    sCapTex = sTexHandleOn ? handle_texture() : NULL;
    build_draw_state(&m->state, FALSE);
    if (sCapTex != NULL) {
        sHandleStats[3]++;
        if (sTexHandleOn == 2 && m->state.textures[0] != NULL) {
            // The check: what the lookup would have found.
            GfxTexture *took = m->state.textures[0], *ref;
            sCapTex = NULL;
            ref = lookup_texture(0, NULL);
            if (ref != took && !same_cache_texture(took, ref)) {
                s32 a = tex_entry_of(took), b = tex_entry_of(ref);
                sHandleStats[4]++;
                plat_log("texture handle differs from the lookup: entry %d (%ux%u %p hash %08X wrap %u/%u tt %u) vs %d "
                         "(%ux%u %p hash %08X wrap %u/%u tt %u), frame %d",
                         (int) a, (unsigned) took->width, (unsigned) took->height,
                         a >= 0 ? (const void *) sTexCache[a].addr : NULL, a >= 0 ? (unsigned) sTexCache[a].hash : 0,
                         a >= 0 ? sTexCache[a].wrapS : 0, a >= 0 ? sTexCache[a].wrapT : 0, a >= 0 ? sTexCache[a].tlutType : 0,
                         (int) b, ref ? (unsigned) ref->width : 0, ref ? (unsigned) ref->height : 0,
                         b >= 0 ? (const void *) sTexCache[b].addr : NULL, b >= 0 ? (unsigned) sTexCache[b].hash : 0,
                         b >= 0 ? sTexCache[b].wrapS : 0, b >= 0 ? sTexCache[b].wrapT : 0, b >= 0 ? sTexCache[b].tlutType : 0,
                         (int) sFrameCount);
            }
        }
        sCapTex = NULL;
    }
    m->tiles[0] = g.tiles[0];
    m->tiles[1] = g.tiles[1];
    m->fog = (g.geometryMode & G_FOG) != 0;
    m->shadeAlpha = combiner_shade_alpha(&m->state.combiner);
    m->valid = TRUE;
    m->axReady = FALSE;
    m->texOkFrame = ~0u; // P61 W2: its textures are checked at its next record
    for (k = 0; k < 2; k++) {
        s32 e = tex_entry_of(m->state.textures[k]);
        if (m->state.textures[k] != NULL && e < 0) {
            m->valid = FALSE; // Not a cache texture (an atlas page, a render target): left to the game's commands
        }
        m->texEntry[k] = (u16) (e < 0 ? 0 : e);
        m->texGen[k] = e < 0 ? 0 : sTexCache[e].gen;
    }
    sNDrawStats[1]++;
    // DKR_NMAT_RETRY: a texture that found no memory is drawn blank this frame, as ever, but the material is asked for
    // again the next time it is used. Without it (0) the material was kept, and stayed blank for as long as it lived.
    if (!m->valid || (sNMatRetry && UNLIKELY(sDecodesFailed != decodesFailed))) {
        gPortNMatBad[id & (NMAT_MAX - 1)] = 1;
    }
}

/*
 * P61 W2 (DKR_NMAT_ONCE): a record's material textures, still the ones captured (used, the same generation)? Each
 * record used to read its material's one or two cache entries (a line each) and write their lastFrame. Now that is
 * done once a frame per material: a material found good in this frame (sFrameCount), with no entry made unusable
 * since (sTexFreeEpoch), is good. The lastFrame writes are the same (one a frame was all they recorded). FALSE: a
 * texture is gone (the caller drops the material).
 */
static inline s32 nmat_textures_full(NMat *mat) {
    s32 k;
    for (k = 0; k < 2; k++) {
        if (mat->state.textures[k] != NULL) {
            TexCacheEntry *e = &sTexCache[mat->texEntry[k]];
            if (!e->used || e->gen != mat->texGen[k]) {
                return FALSE;
            }
            e->lastFrame = sFrameCount;
        }
    }
    mat->texOkFrame = (u32) sFrameCount;
    mat->texOkEpoch = sTexFreeEpoch;
    return TRUE;
}

static inline s32 nmat_textures_stamped(const NMat *mat) {
    return mat->texOkFrame == (u32) sFrameCount && mat->texOkEpoch == sTexFreeEpoch;
}

/*
 * DKR_NMAT_ONCE_CHECK=1 (test builds): each record the stamp lets through is checked the old way too, and one the old
 * way would have dropped is counted ("would have dropped", the run's checks_wrong) and dropped as before. 2 also
 * frees, every 30th frame, the texture of a material already found good in that frame (as an eviction mid-frame
 * does), so the check has something to catch (K6: with free_entry_later's epoch bump taken out, it counted them).
 */
static u32 sNmatSkipped, sNmatWrong, sNmatStressFrees, sNmatLoggedFrame, sNmatStressFrame;

static COLD NOINLINE s32 nmat_textures_checked(NMat *mat) {
    s32 k, ok = TRUE;
    if (sNmatOnceCheck >= 2 && sNmatOnce && nmat_textures_stamped(mat) && sFrameCount % 30 == 0 &&
        sNmatStressFrame != (u32) sFrameCount && mat->state.textures[0] != NULL) {
        TexCacheEntry *e = &sTexCache[mat->texEntry[0]];
        if (e->used && !texture_in_use(e, NULL)) {
            sNmatStressFrame = (u32) sFrameCount;
            sNmatStressFrees++;
            free_entry_later(e);
        }
    }
    if (!sNmatOnce || !nmat_textures_stamped(mat)) {
        return nmat_textures_full(mat);
    }
    for (k = 0; k < 2; k++) {
        if (mat->state.textures[k] != NULL) {
            const TexCacheEntry *e = &sTexCache[mat->texEntry[k]];
            if (!e->used || e->gen != mat->texGen[k]) {
                ok = FALSE;
            }
        }
    }
    sNmatSkipped++;
    sNmatWrong += !ok;
    plat_check_report("material once", !ok); /* P59 E: the race's checks_run / checks_wrong */
    if ((u32) sFrameCount - sNmatLoggedFrame >= 600) {
        sNmatLoggedFrame = (u32) sFrameCount;
        plat_log("material once check: %lu skipped, %lu would have dropped (%lu textures freed mid-frame on purpose)",
                 (unsigned long) sNmatSkipped, (unsigned long) sNmatWrong, (unsigned long) sNmatStressFrees);
    }
    return ok ? TRUE : nmat_textures_full(mat);
}

static inline s32 nmat_textures_ok(NMat *mat) {
    if (UNLIKELY(sNmatOnceCheck)) {
        return nmat_textures_checked(mat);
    }
    if (sNmatOnce && nmat_textures_stamped(mat)) {
        return TRUE;
    }
    return nmat_textures_full(mat);
}

/* A material's state with this moment's colours, fog and scissor. */
static inline void nmat_state(const NMat *mat, GfxDrawState *state, s32 textured) {
    *state = mat->state;
    __builtin_memcpy(state->prim, g.prim, 4);
    __builtin_memcpy(state->env, g.env, 4);
    __builtin_memcpy(state->fog, g.fogColor, 4);
    state->fogMul = g.fogMul;
    state->fogOffset = g.fogOffset;
    state->primLodFrac = g.primLodFrac;
    __builtin_memcpy(state->scissor, g.scissor, sizeof(state->scissor));
    if (!textured) {
        state->textures[0] = NULL;
        state->textures[1] = NULL;
    }
}

static inline void nmat_axes(NMat *mat, const GfxDrawState *state, s32 textured, TexAxis ax[4]);

/* draw_dkr_triangles takes the material's texture axes, worked out once (nmat_axes keeps them)
 * from the same tiles and textures the triangles would have used (sTriState, set just before). */
static inline void native_preset_axes(NMat *mat, s32 textured) {
    sPresetAxes = NULL;
    if (textured) {
        TexAxis ax[4];
        nmat_axes(mat, &sTriState, textured, ax);
        sPresetAxes = mat->axReady ? mat->axes : NULL;
    }
}

/* A recorded batch drawn the way its commands would have been (vertex slots, draw_dkr_triangles), with the
 * material's tiles, fog bit and state in place meanwhile: for geometry made anew each frame (shadows, water, particles,
 * billboards), whose triangles the native mesh tables would have to be remade for every frame. */
static void native_record_free(NMat *mat, const Vertex *vtx, s32 numVerts, s32 start, const Triangle *tris, s32 count,
                               s32 textured);
static s32 native_sprite_free(NMat *mat, const Vertex *vtx, s32 numVerts, const Triangle *tris, s32 count,
                              s32 textured);

static NOINLINE void native_record_slots_now(NMat *mat, const Vertex *vtx, s32 numVerts, s32 start,
                                             const Triangle *tris, s32 count, s32 textured);
static NOINLINE void native_record_slots(NMat *mat, const Vertex *vtx, s32 numVerts, s32 start,
                                         const Triangle *tris, s32 count, s32 textured) {
    u8 shadeAlpha = g.combinerShadeAlpha;
    if (UNLIKELY(sFogSkip)) {
        fog_mat_count(mat->shadeAlpha, mat->fog);
    }
    if (sFogMat) {
        g.combinerShadeAlpha = mat->shadeAlpha; // Review E: the material's combiner, for the draw's fog skip tests
    }
    if (sNativeRecords) {
        native_record_free(mat, vtx, numVerts, start, tris, count, textured);
    } else {
        native_record_slots_now(mat, vtx, numVerts, start, tris, count, textured);
    }
    g.combinerShadeAlpha = shadeAlpha;
}

static NOINLINE void native_record_slots_now(NMat *mat, const Vertex *vtx, s32 numVerts, s32 start,
                                             const Triangle *tris, s32 count, s32 textured) {
    Tile t0 = g.tiles[0], t1 = g.tiles[1];
    u32 geometry = g.geometryMode, bb;
    g.tiles[0] = mat->tiles[0];
    g.tiles[1] = mat->tiles[1];
    g.geometryMode = mat->fog ? (geometry | G_FOG) : (geometry & ~G_FOG);
    bb = walk_bb_step(WS_BB_CORNERS);
    if (start == numVerts) {
        load_vertices_now(vtx, numVerts, 0, g.matrices[g.curMatrix], mat->fog, g.billboard);
    } else {
        if (start > 0) {
            load_vertices_now(vtx, start, 0, g.matrices[g.curMatrix], mat->fog, g.billboard);
        }
        load_vertices_now(vtx + start, numVerts - start, start, g.matrices[2], mat->fog, FALSE);
        g.curMatrix = 1;
    }
    walk_bb_back(bb);
    nmat_state(mat, &sTriState, textured);
    sTriStateValid = TRUE;
    native_preset_axes(mat, textured);
    bb = walk_bb_step(WS_BB_TRIS);
    draw_dkr_triangles(tris, count, textured);
    walk_bb_back(bb);
    sPresetAxes = NULL;
    g.vertexIndex = 0;
    g.tiles[0] = t0;
    g.tiles[1] = t1;
    g.geometryMode = geometry;
    sTriStateValid = FALSE;
}

/*
 * P79 L1 (DKR_TRACK_NMAT, port_drawtag.h PORT_NTRACK_TAG): a track batch whose material is named by id. The material
 * must still be good (the same rule as every record: else it is dropped this frame and captured again next frame);
 * the batch is then drawn by native_track from its GPU copy with the material's state, or, where native_track would
 * have left it to the walk, as a record (native_track_records): the walk's state is not the material's, as its lists
 * didn't run.
 */
static NOINLINE s32 native_track_mat_ok(NMat *mat, u32 id) {
    if (mat->valid && nmat_textures_ok(mat)) {
        return TRUE;
    }
    mat->valid = FALSE;
    NMAT_KART_MOVED(id);
    gPortNMatBad[id & (NMAT_MAX - 1)] = 1;
    sNDrawStats[2]++;
    sTrackNmatStats[2]++;
    return FALSE;
}

static void native_track_state(NMat *mat, s32 textured, GfxDrawState *state, GfxModelParams *params) {
    nmat_state(mat, state, textured);
    state->flat = 0;
    model_params_tiles(state, mat->tiles, mat->fog, g.fogMul, g.fogOffset, params);
}

/* Makes (again) what a track material keeps. */
static NOINLINE void track_keep_build(TkKeep *e, NMat *mat, s32 textured) {
    native_track_state(mat, textured, &e->state, &e->params);
    e->params.pad[1] = GFX_MODEL_PROG_TRACK;
    e->state.cullMode = 0;
    e->sortable = (u8) track_sortable(&e->state);
    e->hash = track_keep_hash(&e->state, &e->params);
    e->id = (u16) ((mat - sNMats) + 1);
    e->textured = (u8) textured;
    e->stateMoment = sTkStateMoment;
    e->epoch = sLaneEpoch;
    e->serial = ++sTkSerial;
    sTkStats[2]++;
}

/* Whether bucket b's state and parameters equal the kept ones with this cull mode and matrix. */
static NOINLINE s32 track_keep_same(const TrackBucket *b, const TkKeep *e, u8 cull, const GfxModelParams *params) {
    GfxDrawState st = e->state;
    st.cullMode = cull;
    return draw_states_equal(&st, &b->state) &&
           __builtin_memcmp(b->params.mtx, params->mtx, sizeof(params->mtx)) == 0 &&
           __builtin_memcmp(b->params.texScale, e->params.texScale,
                            sizeof(*params) - __builtin_offsetof(GfxModelParams, texScale)) == 0;
}

/* DKR_TRACK_KEEP_CHECK: whether bucket at (-1: a new one) is what the usual way would pick for this run, and a new
 * one would get the state the usual way builds. */
static NOINLINE COLD s32 track_keep_right(NMat *mat, s32 textured, u8 cull, const GfxModelParams *params,
                                          const TkKeep *e, s32 at) {
    GfxDrawState state, kept = e->state;
    GfxModelParams p = *params, kp = e->params;
    s32 i;
    native_track_state(mat, textured, &state, &p);
    p.pad[1] = GFX_MODEL_PROG_TRACK;
    state.cullMode = cull;
    kept.cullMode = cull;
    __builtin_memcpy(kp.mtx, params->mtx, sizeof(kp.mtx));
    if (!track_sortable(&state) || !draw_states_equal(&state, &kept) || __builtin_memcmp(&p, &kp, sizeof(p)) != 0) {
        return FALSE;
    }
    for (i = 0; i < sTrackBucketCount; i++) {
        if (bucket_is(&sTrackBuckets[i], &state, &p)) {
            return i == at;
        }
    }
    return at < 0;
}

/* DKR_TRACK_KEEP: the run added to its material's bucket by what the material keeps (see TkKeep). FALSE: not this
 * way (not sortable, or the buckets are full: track_part knows what to do). */
static inline s32 track_keep_hit(NMat *mat, s32 textured, u8 cull, const GfxModelParams *params, void *mesh,
                                 s32 firstIndex, s32 numTriangles) {
    u32 id = (u32) (mat - sNMats), slot = sTkOf[id], key, hash;
    TkKeep *e;
    TrackBucket *b;
    s32 i, at = -1;
    if (sBatchCount > 0 || sModelCount > 0 || sMeshPartCount > 0) {
        flush_batch(); // (as track_part: the CPU path's waiting triangles came first)
    }
    if (slot == 0 || sTkKeeps[slot - 1].id != (u16) (id + 1)) {
        slot = (sTkNext++ & (TK_SLOTS - 1)) + 1;
        sTkKeeps[slot - 1].id = 0;
        sTkOf[id] = (u8) slot;
    }
    e = &sTkKeeps[slot - 1];
    if (UNLIKELY(e->id == 0 || e->stateMoment != sTkStateMoment || e->epoch != sLaneEpoch ||
                 e->textured != (u8) textured)) {
        track_keep_build(e, mat, textured);
    }
    if (!e->sortable) {
        return FALSE;
    }
    key = (slot << 2) | cull;
    for (i = 0; i < sTrackBucketCount; i++) {
        b = &sTrackBuckets[i];
        if (b->tkOwner == key && b->tkSerial == e->serial && b->tkMtx == sTkMtxMoment) {
            at = i;
            break;
        }
    }
    hash = e->hash ^ TK_CULL_HASH(cull);
    if (at < 0) {
        for (i = 0; i < sTrackBucketCount; i++) {
            if (sTrackBuckets[i].tkHash == hash && track_keep_same(&sTrackBuckets[i], e, cull, params)) {
                at = i;
                break;
            }
        }
        if (at < 0 && sTrackBucketCount == TRACK_BUCKETS) {
            return FALSE;
        }
    }
#if PLAT_DEBUG_TOOLS
    if (UNLIKELY(sTrackKeepCheck)) {
        s32 wrong;
        if (sTrackKeepCheck == 2 && sTkBreakEpoch != plat_checks_epoch() && at >= 0 && at + 1 < sTrackBucketCount) {
            sTkBreakEpoch = plat_checks_epoch();
            at++; // Rule K6: the bucket after its own
        }
        wrong = !track_keep_right(mat, textured, cull, params, e, at);
        sTkStats[3]++;
        sTkStats[4] += wrong;
        plat_check_report("track keep", wrong);
        if (wrong) {
            return FALSE;
        }
    }
#endif
    if (at < 0) {
        b = &sTrackBuckets[sTrackBucketCount++];
        b->numParts = 0;
        b->numTriangles = 0;
        b->state = e->state;
        b->state.cullMode = cull;
        b->params = e->params;
        __builtin_memcpy(b->params.mtx, params->mtx, sizeof(params->mtx));
        b->tkOwner = key;
        b->tkSerial = e->serial;
        b->tkMtx = sTkMtxMoment;
        b->tkHash = hash;
    } else {
        b = &sTrackBuckets[at];
        if (b->numParts == GFX_MAX_MESH_PARTS || b->numTriangles + numTriangles > MESH_BATCH_TRIANGLES) {
            track_draw_bucket(b);
        }
    }
    bucket_add(b, mesh, firstIndex, numTriangles);
    sTrackPending = TRUE;
    sTkStats[0]++;
    return TRUE;
}

static NOINLINE s32 native_track_records(const Gfx *dl, s32 remaining, NMat *mat) {
    PortCmd c;
    const Vertex *src;
    s32 numVerts;
    if (remaining < 2 || port_cmd(dl[0].words.w0, dl[0].words.w1, &c) != PCMD_VTX || c.flag) {
        return 0; // (Not what render_level_segment writes)
    }
    numVerts = c.count;
    src = (const Vertex *) seg_addr(c.addr);
    if (port_cmd(dl[1].words.w0, dl[1].words.w1, &c) != PCMD_TRI || numVerts <= 0 || numVerts > MAX_VERTICES) {
        return 0;
    }
    if (sAnyPending) {
        forget_slots(0, numVerts);
    }
    native_record_slots(mat, src, numVerts, numVerts, (const Triangle *) seg_addr(c.addr), c.count, c.flag);
    sTrackNmatStats[1]++;
    sNDrawStats[0]++;
    return 2;
}

/* Two tiles the same in what a draw reads from them */
static s32 track_tile_same(const Tile *a, const Tile *b) {
    return a->fmt == b->fmt && a->siz == b->siz && a->line == b->line && a->tmem == b->tmem &&
           a->palette == b->palette && a->cms == b->cms && a->cmt == b->cmt && a->masks == b->masks &&
           a->maskt == b->maskt && a->shifts == b->shifts && a->shiftt == b->shiftt && a->uls == b->uls &&
           a->ult == b->ult && a->lrs == b->lrs && a->lrt == b->lrt;
}

/*
 * DKR_TRACK_NMAT_CHECK (test builds): the game put the material's lists in as well, so g holds what they set. The
 * state they leave (build_draw_state, the tiles, the fog bit) is compared with the material's. Rule K6: =2 drops the
 * first texture of the first compared textured batch in each race (plat_checks_epoch), which must be reported.
 */
static u32 sTrackNmatBreakEpoch = ~0u;
static u32 sTrackNmatShown;

static NOINLINE COLD void native_track_check(NMat *mat, s32 textured) {
    GfxDrawState ref, got;
    s32 k, wrong = 0;
    const char *what = NULL;
    build_draw_state(&ref, FALSE);
    if (!textured) {
        ref.textures[0] = NULL;
        ref.textures[1] = NULL;
    }
    nmat_state(mat, &got, textured);
    if (sTrackNmatCheck == 2 && got.textures[0] != NULL && sTrackNmatBreakEpoch != plat_checks_epoch()) {
        sTrackNmatBreakEpoch = plat_checks_epoch();
        got.textures[0] = NULL; // Rule K6: broken on purpose
    }
    for (k = 0; k < 2; k++) {
        if (ref.textures[k] != got.textures[k] &&
            (ref.textures[k] == NULL || got.textures[k] == NULL || !same_cache_texture(ref.textures[k], got.textures[k]))) {
            wrong = 1, what = k == 0 ? "texture 0" : "texture 1";
        }
        if ((ref.textures[k] != NULL || got.textures[k] != NULL) && !track_tile_same(&g.tiles[k], &mat->tiles[k])) {
            wrong = 1, what = k == 0 ? "tile 0" : "tile 1";
        }
    }
    if (__builtin_memcmp(&ref.combiner, &got.combiner, sizeof(ref.combiner)) != 0) {
        wrong = 1, what = "combiner";
    }
    if (ref.blend != got.blend || ref.alphaTest != got.alphaTest || ref.alphaRef != got.alphaRef) {
        wrong = 1, what = "blend or alpha test";
    }
    if (ref.depthTest != got.depthTest || ref.depthWrite != got.depthWrite || ref.decal != got.decal) {
        wrong = 1, what = "depth";
    }
    if (ref.cullMode != got.cullMode) {
        wrong = 1, what = "cull";
    }
    if (ref.fogEnabled != got.fogEnabled || ((g.geometryMode & G_FOG) != 0) != (mat->fog != 0)) {
        wrong = 1, what = "fog";
    }
    sTrackNmatStats[3]++;
    sTrackNmatStats[4] += (u32) wrong;
    plat_check_report("track material", wrong); /* the race's checks_run / checks_wrong (CSV "chk" cells) */
    if (wrong && sTrackNmatShown < 5) {
        sTrackNmatShown++;
        plat_log("track nmat check: a batch's material differs from what its lists set (%s), frame %d", what,
                 (int) sFrameCount);
    }
}

/* The PORT_NTRACK_TAG | id at dl[-1] */
static NOINLINE s32 native_track_tag(const Gfx *dl, s32 remaining, u32 id) {
    NMat *mat = &sNMats[id & (NMAT_MAX - 1)];
    s32 used;
    if (!native_track_mat_ok(mat, id)) {
        return remaining >= 2 ? 2 : 0; // Dropped this frame (its vertex load and triangles with it)
    }
    if (UNLIKELY(sTrackNmatCheck) && remaining >= 2) {
        PortCmd c;
        if (port_cmd(dl[1].words.w0, dl[1].words.w1, &c) == PCMD_TRI) {
            native_track_check(mat, c.flag);
        }
    }
    used = native_track(dl, remaining, mat);
    return used;
}

/* A sprite tile (port_native_sprite): its vertices, if any, go where the frame's appending load would have put them
 * (after a billboard's anchor, or after the slots loaded so far), and its two triangles use them. */
static NOINLINE HOT void native_record_append_now(NMat *mat, const Vertex *vtx, s32 numVerts, const Triangle *tris,
                                              s32 count, s32 textured);
static NOINLINE HOT void native_record_append(NMat *mat, const Vertex *vtx, s32 numVerts, const Triangle *tris,
                                          s32 count, s32 textured) {
    u8 shadeAlpha = g.combinerShadeAlpha;
    if (UNLIKELY(sFogSkip)) {
        fog_mat_count(mat->shadeAlpha, mat->fog);
    }
    if (sFogMat) {
        g.combinerShadeAlpha = mat->shadeAlpha; // Review E: as native_record_slots
    }
    native_record_append_now(mat, vtx, numVerts, tris, count, textured);
    g.combinerShadeAlpha = shadeAlpha;
}

static NOINLINE HOT void native_record_append_now(NMat *mat, const Vertex *vtx, s32 numVerts, const Triangle *tris,
                                              s32 count, s32 textured) {
    Tile t0 = g.tiles[0], t1 = g.tiles[1];
    u32 geometry = g.geometryMode, ws;
    if (sNativeRecords && native_sprite_free(mat, vtx, numVerts, tris, count, textured)) {
        return;
    }
    g.tiles[0] = mat->tiles[0];
    g.tiles[1] = mat->tiles[1];
    g.geometryMode = mat->fog ? (geometry | G_FOG) : (geometry & ~G_FOG);
    if (numVerts > 0) {
        s32 dest = g.billboard ? 1 : g.vertexIndex;
        if (dest + numVerts > MAX_VERTICES) {
            numVerts = MAX_VERTICES - dest;
        }
        if (sAnyPending) {
            if (g.billboard && dest > 0) {
                resolve_slots(0, 1); // The billboard's anchor
            }
            forget_slots(dest, dest + numVerts);
        }
        ws = walk_step(WS_SPR_CORNERS);
        load_vertices_now(vtx, numVerts, dest, g.matrices[g.curMatrix], mat->fog, g.billboard);
        walk_step(ws);
    }
    nmat_state(mat, &sTriState, textured);
    sTriStateValid = TRUE;
    native_preset_axes(mat, textured);
    ws = walk_step(WS_SPR_TRIS);
    draw_dkr_triangles(tris, count, textured);
    walk_step(ws);
    sPresetAxes = NULL;
    g.vertexIndex = 0;
    g.tiles[0] = t0;
    g.tiles[1] = t1;
    g.geometryMode = geometry;
    sTriStateValid = FALSE;
}

/*
 * R2 (DKR_NATIVE_RECORDS, default off): the records that are still drawn through the RSP's vertex slots (billboards,
 * geometry made anew each frame under a flat matrix: menus, fades, the sky flash; and sprite frames) make their
 * vertices in arrays of their own instead (load_vertices_core, the slots' own transform and billboard placement) and
 * are drawn from them (draw_record_triangles): the slots, the pending loads and the flat bits are not touched, so the
 * frame no longer depends on what the game's commands left in them (bar a billboard's anchor, the game's own load,
 * still read from slot 0 until its caller (G3) makes it part of the record). The pictures are the same.
 */
static RspVertex sRecVerts[MAX_VERTICES]; // A billboard or dynamic record's vertices
static RspVertex sSprVerts[MAX_VERTICES]; // A sprite frame's: kept for the tiles after the one that loaded them
static u32 sSprFlat, sSprFrame;
static s32 sSprValid;

static NOINLINE void native_record_free(NMat *mat, const Vertex *vtx, s32 numVerts, s32 start, const Triangle *tris,
                                        s32 count, s32 textured) {
    Tile t0 = g.tiles[0], t1 = g.tiles[1];
    u32 geometry = g.geometryMode, flatBits = 0, f, bb;
    g.tiles[0] = mat->tiles[0];
    g.tiles[1] = mat->tiles[1];
    g.geometryMode = mat->fog ? (geometry | G_FOG) : (geometry & ~G_FOG);
    bb = walk_bb_step(WS_BB_CORNERS);
    if (start == numVerts) {
        load_vertices_core(sRecVerts, &g.verts[0], vtx, numVerts, 0, g.matrices[g.curMatrix], mat->fog, g.billboard,
                           &f);
        flatBits |= f;
    } else {
        if (start > 0) {
            load_vertices_core(sRecVerts, &g.verts[0], vtx, start, 0, g.matrices[g.curMatrix], mat->fog, g.billboard,
                               &f);
            flatBits |= f;
        }
        load_vertices_core(sRecVerts, &g.verts[0], vtx + start, numVerts - start, start, g.matrices[2], mat->fog,
                           FALSE, &f);
        flatBits |= f;
        g.curMatrix = 1;
    }
    walk_bb_back(bb);
    nmat_state(mat, &sTriState, textured);
    sTriStateValid = TRUE;
    native_preset_axes(mat, textured);
    bb = walk_bb_step(WS_BB_TRIS);
    draw_record_triangles(sRecVerts, (s32) flatBits, tris, count, textured);
    walk_bb_back(bb);
    sPresetAxes = NULL;
    g.vertexIndex = 0;
    g.tiles[0] = t0;
    g.tiles[1] = t1;
    g.geometryMode = geometry;
    sTriStateValid = FALSE;
}

/*
 * P60 D (DKR_SPRITE_GS, roadmap P60, default off): a sprite tile of the 3D world as one point (gfx_backend.h
 * GfxSpritePoint) instead of two triangles. Its four corners are a billboard's offsets from its anchor, under a matrix
 * without perspective and the viewport, all of them affine, so they form a parallelogram: the point holds one corner,
 * the two edges from it, the same for the texture coordinates, and the colour (one, but for the alpha, which with fog
 * on is each corner's fog factor). The walk then skips the corners' shared-vertex table, the per-triangle checks, the
 * six indices and three quarters of the bytes queued for the other core; the backend makes the corners itself, with
 * the GPU's geometry shader where it can (gfx_c3d.c). The GPU culls and clips them as the walk's own tests would
 * have: the same picture, up to rounding. Anything else (flat sprites, two textures, a tile whose corners don't close
 * the parallelogram, opaque batches the sorter takes, the reference renderer's and traced frames) is drawn as before.
 */
static inline TexCoords tri_uv(const Triangle *t, s32 k) {
    return k == 0 ? t->uv0 : k == 1 ? t->uv1 : t->uv2;
}

/* The texture axes draw_triangles_impl would use for this draw's first texture. */
static inline void sprite_axes(const GfxDrawState *state, TexAxis *u0, TexAxis *v0) {
    if (sPresetAxes != NULL) {
        *u0 = sPresetAxes[0];
        *v0 = sPresetAxes[1];
    } else {
        const GfxTexture *tex = state->textures[0];
        float shift = texel_centre_shift(tex);
        tex_axis_init(u0, g.tiles[0].shifts, g.tiles[0].uls, tex->width, shift);
        tex_axis_init(v0, g.tiles[0].shiftt, g.tiles[0].ult, tex->height, shift);
    }
}

/* A corner as draw_triangles_impl would have made it (the viewport folded in, fog in the alpha). */
static inline void sprite_corner(GfxVertex *v, const RspVertex *in, const Viewport *vp, s32 fog, const TexAxis *u0,
                                 const TexAxis *v0, TexCoords uv) {
    u32 rgba = in->rgba;
    v->x = in->x * vp->scaleX + in->w * vp->transX;
    v->y = in->y * vp->scaleY + in->w * vp->transY;
    v->z = in->z;
    v->w = in->w;
    if (fog) {
        rgba = (rgba & 0x00FFFFFFu) | (in->fogFlat << 24);
    }
    __builtin_memcpy(&v->r, &rgba, 4);
    v->u0 = tex_axis_coord(u0, uv.u);
    v->v0 = tex_axis_coord(v0, uv.v);
    v->u1 = v->v1 = 0.0f;
}

static inline s32 sprite_close(float a, float b, float scale) {
    float d = a - b;
    return (d < 0.0f ? -d : d) <= scale;
}

#if PLAT_DEBUG_TOOLS
/* DKR_SPRITE_GS_CHECK: the point's corners as the backend makes them (gfx_sprite_expand) against the four
 * draw_triangles_impl would have made from the vertices, and the triangles against the game's. Counted in the log. */
static NOINLINE COLD void sprite_point_check(const GfxSpritePoint *pt, const GfxVertex ref[4], const u8 corner[4],
                                             const Triangle *tris) {
    GfxVertex got[4];
    u16 idx[6];
    s32 k, bad = 0;
    gfx_sprite_expand(pt, 1, got, idx);
    for (k = 0; k < 4; k++) {
        const GfxVertex *a = &got[k], *b = &ref[k];
        float ps = 1e-4f * ((b->w < 0.0f ? -b->w : b->w) + (b->x < 0.0f ? -b->x : b->x) +
                            (b->y < 0.0f ? -b->y : b->y) + 1.0f);
        float ts = 1e-4f * ((b->u0 < 0.0f ? -b->u0 : b->u0) + (b->v0 < 0.0f ? -b->v0 : b->v0) + 1.0f);
        if (!sprite_close(a->x, b->x, ps) || !sprite_close(a->y, b->y, ps) || !sprite_close(a->z, b->z, ps) ||
            !sprite_close(a->w, b->w, ps) || !sprite_close(a->u0, b->u0, ts) || !sprite_close(a->v0, b->v0, ts) ||
            a->r != b->r || a->g != b->g || a->b != b->b || a->a != b->a) {
            bad++;
        }
    }
    // The triangles: (p, q, r) and (d, r, q) as indices 0-3 must be the game's two, in its winding.
    for (k = 0; k < 6; k++) {
        const Triangle *t = &tris[k / 3];
        s32 j, found = 0;
        for (j = 0; j < 3; j++) {
            // The game's triangle, rotated to start where ours does, must match corner for corner.
            if (t->verticesArray[1 + j] == corner[idx[(k / 3) * 3]] &&
                t->verticesArray[1 + (j + 1) % 3] == corner[idx[(k / 3) * 3 + 1]] &&
                t->verticesArray[1 + (j + 2) % 3] == corner[idx[(k / 3) * 3 + 2]]) {
                found = 1;
            }
        }
        if (!found) {
            bad++;
            break;
        }
    }
    sSprStats[3] += 4;
    sSprStats[4] += (unsigned long) bad;
}
#endif

/* Draws (or drops, off the screen) the tile as a point; FALSE leaves it to draw_record_triangles. V: its vertices.
 * The corners' own flat bytes are tested, not the load's flat bits (a billboard's matrix has no perspective, so its
 * loads always count as maybe flat, while place_billboard leaves its 3D world corners not flat). */
static NOINLINE s32 sprite_point_try(const RspVertex *V, const Triangle *tris, s32 count, s32 textured) {
    const Triangle *t0 = &tris[0], *t1 = &tris[1];
    const u8 *a = &t0->verticesArray[1], *b = &t1->verticesArray[1];
    const RspVertex *P, *Q, *R, *D;
    GfxDrawState state;
    GfxSpritePoint *pt;
    GfxVertex c[4];
    TexAxis u0, v0;
    Viewport vp;
    TexCoords uvP, uvQ, uvR, uvD;
    u8 corner[4];
    s32 i, j, fog, opaque;
    float ps, ts;
    if (count != 2 || !textured || REF_ACTIVE() || UNLIKELY(sTracing) || UNLIKELY(sAuditFrame | sGxBigOn) ||
        ((t0->flags ^ t1->flags) & BACKFACE_DRAW) != 0) {
        sSprStats[7]++;
        return FALSE;
    }
    state = sTriState;
    opaque = sOpaqueSortSwitch && opaque_sortable(&state);
    if (opaque && sRemote) {
        sSprStats[5]++; // Opaque, with the sorter's buckets on the other core (DKR_NATIVE_REMOTE)
        return FALSE;
    }
    if (state.textures[0] == NULL || state.textures[1] != NULL || (sAtlasOn && ((sAtlasKinds >> sDrawKind) & 1))) {
        sSprStats[7]++;
        return FALSE;
    }
    // p: the corner of the first triangle the second doesn't use; q and r follow it in the first's winding, and the
    // second must be (d, r, q), turned any way.
    for (i = 0; i < 3; i++) {
        if (a[i] != b[0] && a[i] != b[1] && a[i] != b[2]) {
            break;
        }
    }
    if (i == 3) {
        sSprStats[7]++;
        return FALSE;
    }
    corner[0] = a[i];
    corner[1] = a[(i + 1) % 3];
    corner[2] = a[(i + 2) % 3];
    for (j = 0; j < 3; j++) {
        if (b[j] != corner[1] && b[j] != corner[2]) {
            break;
        }
    }
    if (j == 3 || b[(j + 1) % 3] != corner[2] || b[(j + 2) % 3] != corner[1]) {
        sSprStats[7]++;
        return FALSE;
    }
    corner[3] = b[j];
    if (corner[0] >= MAX_VERTICES || corner[1] >= MAX_VERTICES || corner[2] >= MAX_VERTICES ||
        corner[3] >= MAX_VERTICES) {
        sSprStats[7]++;
        return FALSE;
    }
    // Each corner's texture coordinates must be the same in both triangles that use it.
    uvP = tri_uv(t0, i);
    uvQ = tri_uv(t0, (i + 1) % 3);
    uvR = tri_uv(t0, (i + 2) % 3);
    uvD = tri_uv(t1, j);
    if (tri_uv(t1, (j + 1) % 3).texCoords != uvR.texCoords || tri_uv(t1, (j + 2) % 3).texCoords != uvQ.texCoords) {
        sSprStats[7]++;
        return FALSE;
    }
    P = &V[corner[0]], Q = &V[corner[1]], R = &V[corner[2]], D = &V[corner[3]];
    if (P->flat | Q->flat | R->flat | D->flat) {
        sSprStats[6]++; // Flat on the screen (the HUD's, a menu's): drawn as before
        return FALSE;
    }
    if (((P->rgba ^ Q->rgba) | (P->rgba ^ R->rgba) | (P->rgba ^ D->rgba)) & 0x00FFFFFFu) {
        sSprStats[7]++;
        return FALSE; // Colours that differ (but for the alpha)
    }
    viewport_init(&vp);
    if ((vertex_outcode(P, &vp) & vertex_outcode(Q, &vp) & vertex_outcode(R, &vp) & vertex_outcode(D, &vp)) != 0) {
        sSprStats[0]++;
        sWalkRejectedTris += 2;
        return TRUE; // All four past the same edge: nothing to draw
    }
    fog = (g.geometryMode & G_FOG) != 0;
    sprite_axes(&state, &u0, &v0);
    sprite_corner(&c[0], P, &vp, fog, &u0, &v0, uvP);
    sprite_corner(&c[1], Q, &vp, fog, &u0, &v0, uvQ);
    sprite_corner(&c[2], R, &vp, fog, &u0, &v0, uvR);
    sprite_corner(&c[3], D, &vp, fog, &u0, &v0, uvD);
    // d must close the parallelogram (to a ten-thousandth of the corner's size, a hundredth of a pixel).
    ps = 1e-4f * ((c[3].w < 0.0f ? -c[3].w : c[3].w) + (c[3].x < 0.0f ? -c[3].x : c[3].x) +
                  (c[3].y < 0.0f ? -c[3].y : c[3].y) + 1.0f);
    ts = 1e-4f * ((c[3].u0 < 0.0f ? -c[3].u0 : c[3].u0) + (c[3].v0 < 0.0f ? -c[3].v0 : c[3].v0) + 1.0f);
    if (!sprite_close(c[1].x + c[2].x - c[0].x, c[3].x, ps) || !sprite_close(c[1].y + c[2].y - c[0].y, c[3].y, ps) ||
        !sprite_close(c[1].z + c[2].z - c[0].z, c[3].z, ps) || !sprite_close(c[1].w + c[2].w - c[0].w, c[3].w, ps) ||
        !sprite_close(c[1].u0 + c[2].u0 - c[0].u0, c[3].u0, ts) ||
        !sprite_close(c[1].v0 + c[2].v0 - c[0].v0, c[3].v0, ts)) {
        sSprStats[7]++;
        return FALSE;
    }
    state.cullMode = (t0->flags & BACKFACE_DRAW) ? 0 : (g.vpScale[0] < 0.0f ? 2 : 1);
    state.flat = 0;
    if (opaque) {
        // Held by state with the opaque buckets (as opaque_hold would have held the triangles), in any order.
        OpaquePtBucket *bk = NULL;
        for (i = 0; i < sOpaquePtCount; i++) {
            if (sOpaquePt[i].state.textures[0] == state.textures[0] && draw_states_equal(&sOpaquePt[i].state, &state)) {
                bk = &sOpaquePt[i];
                break;
            }
        }
        if (bk == NULL || bk->numPoints == OPAQUE_PT_POINTS) {
            if (bk == NULL && sOpaquePtCount == OPAQUE_PT_BUCKETS) {
                opaque_flush_now();
            }
            if (bk == NULL) {
                bk = &sOpaquePt[sOpaquePtCount++];
                bk->state = state;
            } else {
                gfx_split_draw_sprites(&bk->state, bk->pts, bk->numPoints); // A full bucket: drawn now
                prof_count(PROF_DRAWS, 1);
                sOpaqueStats[1]++;
            }
            bk->numPoints = 0;
        }
        pt = &bk->pts[bk->numPoints++];
        sOpaquePending = TRUE;
        sOpaqueStats[0]++;
    } else {
        if (!sBatchPoints || sBatchCount + 2 > MAX_BATCH_TRIANGLES || !draw_states_equal(&state, &sBatchState)) {
            if (sBatchCount > 0 || sModelCount > 0 || sMeshPartCount > 0) {
                flush_batch();
            }
            sBatchState = state;
            sBatchPoints = TRUE;
        }
        pt = &sPtBatch[sBatchCount / 2];
        sBatchCount += 2;
        sBatchVertices += 4;
    }
    pt->p[0] = c[0].x, pt->p[1] = c[0].y, pt->p[2] = c[0].z, pt->p[3] = c[0].w;
    pt->e1[0] = c[1].x - c[0].x, pt->e1[1] = c[1].y - c[0].y, pt->e1[2] = c[1].z - c[0].z, pt->e1[3] = c[1].w - c[0].w;
    pt->e2[0] = c[2].x - c[0].x, pt->e2[1] = c[2].y - c[0].y, pt->e2[2] = c[2].z - c[0].z, pt->e2[3] = c[2].w - c[0].w;
    pt->uv[0] = c[0].u0, pt->uv[1] = c[0].v0;
    pt->uv[2] = c[1].u0 - c[0].u0, pt->uv[3] = c[1].v0 - c[0].v0;
    pt->uv[4] = c[2].u0 - c[0].u0, pt->uv[5] = c[2].v0 - c[0].v0;
    __builtin_memcpy(pt->rgba, &c[0].r, 4);
    pt->alpha[0] = c[1].a, pt->alpha[1] = c[2].a, pt->alpha[2] = c[3].a, pt->alpha[3] = 0;
    sObjTris[sDrawObj] += 2;
    sSprStats[0]++;
#if PLAT_DEBUG_TOOLS
    if (UNLIKELY(sSpriteGsCheck)) {
        sprite_point_check(pt, c, corner, tris);
    }
#endif
    return TRUE;
}

/*
 * P65 rank 1 (DKR_SPRITE_TABLE, default off; proposals/3ds-sprite-table-plan.md). A billboard load (the vertices after
 * the anchor in slot 0) is not transformed: it is noted (tab_load_note), with its billboard matrix, anchor and fog
 * values, and each tile that uses it hands the game's own vertices to the backend with one 4x4 matrix per load (a
 * group, gfx_backend.h GfxTabGroup): the transform, place_billboard's scale and anchor, and the viewport fold, all
 * affine in the vertex. The 3DS's vertex shader (sprite_table.v.pica) does the rest. A tile the table can't take
 * (a vertex not of this load, two textures, the atlas, fog the load didn't work out, the reference renderer, tracing,
 * audited frames) has the load transformed late (tab_load_resolve, the old code) and is drawn the old way. The walk
 * doesn't reject tiles off the screen here: the GPU clips them.
 */
typedef struct TabLoad {
    const Vertex *src; // The game's vertices, loaded from slot 1
    s32 count;
    float m[4][4];     // The billboard matrix it was loaded with
    float placed[4][4]; // Its rows after place_billboard (clip x, y, z, w from x, y, z, 1), before the viewport
    RspVertex anchor;  // Slot 0 then
    s16 fogMul, fogOffset;
    u8 fog;            // Loaded with fog (its factors are worked out)
    u8 pending;        // Not yet transformed into sSprVerts (tab_load_resolve)
    u32 serial, frame;
    s16 boxMin[3], boxMax[3];
} TabLoad;
static TabLoad sTabLoad;
static u32 sTabLoadSerial = 1, sTabGroupSerial; // The load the batch's last group is of
static s32 sTabLoadNoted; // sTabLoad is the sprite frame's current load (sSprValid's)

/* The noted load transformed into sSprVerts as load_vertices_core would have done it when it came. */
static NOINLINE COLD void tab_load_resolve(void) {
    s16 fogMul = g.fogMul, fogOffset = g.fogOffset;
    u8 lightOn = sLightOn;
    u32 f;
    g.fogMul = sTabLoad.fogMul;
    g.fogOffset = sTabLoad.fogOffset;
    sLightOn = 0;
    load_vertices_core(sSprVerts, &sTabLoad.anchor, sTabLoad.src, sTabLoad.count, 1, sTabLoad.m, sTabLoad.fog, TRUE,
                       &f);
    g.fogMul = fogMul;
    g.fogOffset = fogOffset;
    sLightOn = lightOn;
    sSprFlat = f;
    sTabLoad.pending = FALSE;
    sTabStats[6]++;
}

/* Notes a billboard load of numVerts vertices from slot 1 instead of transforming it (sSprVerts[0] is its anchor). */
static NOINLINE void tab_load_note(const Vertex *vtx, s32 numVerts, float (*m)[4], s32 fog) {
    const RspVertex *A = &sSprVerts[0];
    float scaleY = 1.0f / plat_fov_tan_scale(), scaleX = scaleY / plat_aspect_scale();
    float scaleZ = plat_camera_near() / 10.0f;
    s32 i, j;
    if (sTabLoadNoted && sTabLoad.pending && sTabLoad.count > numVerts) {
        tab_load_resolve(); // Its slots past the new load stay the old load's, as they would have
    }
    sTabLoad.src = vtx;
    sTabLoad.count = numVerts;
    __builtin_memcpy(sTabLoad.m, m, sizeof(sTabLoad.m));
    sTabLoad.anchor = *A;
    sTabLoad.fogMul = g.fogMul;
    sTabLoad.fogOffset = g.fogOffset;
    sTabLoad.fog = fog != 0;
    sTabLoad.pending = TRUE;
    sTabLoad.serial = ++sTabLoadSerial;
    sTabLoad.frame = (u32) sFrameCount;
    // place_billboard: x * scaleX + anchor x, y * scaleY + anchor y, (z - 1) * scaleZ + 1 + anchor z, w + anchor w
    for (j = 0; j < 4; j++) {
        sTabLoad.placed[0][j] = m[j][0] * scaleX;
        sTabLoad.placed[1][j] = m[j][1] * scaleY;
        sTabLoad.placed[2][j] = m[j][2] * scaleZ;
        sTabLoad.placed[3][j] = m[j][3];
    }
    sTabLoad.placed[0][3] += A->x;
    sTabLoad.placed[1][3] += A->y;
    sTabLoad.placed[2][3] += 1.0f - scaleZ + A->z;
    sTabLoad.placed[3][3] += A->w;
    for (j = 0; j < 3; j++) {
        sTabLoad.boxMin[j] = 0x7FFF;
        sTabLoad.boxMax[j] = -0x8000;
    }
    for (i = 0; i < numVerts; i++) {
        const s16 *c = &vtx[i].x;
        for (j = 0; j < 3; j++) {
            sTabLoad.boxMin[j] = c[j] < sTabLoad.boxMin[j] ? c[j] : sTabLoad.boxMin[j];
            sTabLoad.boxMax[j] = c[j] > sTabLoad.boxMax[j] ? c[j] : sTabLoad.boxMax[j];
        }
    }
    sTabLoadNoted = TRUE;
    sSprFlat = 0;
    sTabStats[7]++;
}

#if PLAT_DEBUG_TOOLS
/* DKR_SPRITE_TABLE_CHECK: each corner as gfx_tab_corner makes it (the backend's CPU and the shader's maths) against
 * the corner the old way would have made (load_vertices_core, then sprite_corner). Counted in the log. */
static NOINLINE COLD void sprite_table_check(const Triangle *tris, s32 count, const GfxTabVertex *o,
                                             const GfxTabGroup *gr, s32 fog, s32 textured, const TexAxis *u0,
                                             const TexAxis *v0) {
    static RspVertex ref[MAX_VERTICES];
    s16 fogMul = g.fogMul, fogOffset = g.fogOffset;
    u8 lightOn = sLightOn;
    Viewport vp;
    u32 f;
    s32 i, k, bad = 0;
    g.fogMul = sTabLoad.fogMul;
    g.fogOffset = sTabLoad.fogOffset;
    sLightOn = 0;
    ref[0] = sTabLoad.anchor;
    load_vertices_core(ref, &sTabLoad.anchor, sTabLoad.src, sTabLoad.count, 1, sTabLoad.m, sTabLoad.fog, TRUE, &f);
    g.fogMul = fogMul;
    g.fogOffset = fogOffset;
    sLightOn = lightOn;
    viewport_init(&vp);
    for (i = 0; i < count; i++) {
        for (k = 0; k < 3; k++, o++) {
            GfxVertex a, b;
            float ps, ts;
            s32 da;
            gfx_tab_corner(&a, o, gr, sTabFogMul, sTabFogOffset);
            sprite_corner(&b, &ref[tris[i].verticesArray[1 + k]], &vp, fog, u0, v0, tri_uv(&tris[i], k));
            ps = 1e-4f * ((b.w < 0.0f ? -b.w : b.w) + (b.x < 0.0f ? -b.x : b.x) + (b.y < 0.0f ? -b.y : b.y) + 1.0f);
            ts = 1e-4f * ((b.u0 < 0.0f ? -b.u0 : b.u0) + (b.v0 < 0.0f ? -b.v0 : b.v0) + 1.0f);
            da = (s32) a.a - (s32) b.a;
            if (!sprite_close(a.x, b.x, ps) || !sprite_close(a.y, b.y, ps) || !sprite_close(a.z, b.z, ps) ||
                !sprite_close(a.w, b.w, ps) || (textured && (!sprite_close(a.u0, b.u0, ts) ||
                                                             !sprite_close(a.v0, b.v0, ts))) ||
                a.r != b.r || a.g != b.g || a.b != b.b || da > 1 || da < -1) {
                if (bad++ == 0 && sTabStats[9] == 0) {
                    plat_log("sprite table check: first difference: table (%.3f %.3f %.3f %.3f uv %.3f %.3f a %d), "
                             "walk (%.3f %.3f %.3f %.3f uv %.3f %.3f a %d)", a.x, a.y, a.z, a.w, a.u0, a.v0, a.a, b.x,
                             b.y, b.z, b.w, b.u0, b.v0, b.a);
                }
            }
        }
    }
    sTabStats[8] += (unsigned long) count * 3;
    sTabStats[9] += (unsigned long) bad;
}
#endif

/* Draws the tile from the table (the batch); FALSE leaves it to the old way (the load not yet transformed). */
static NOINLINE s32 sprite_table_try(const Triangle *tris, s32 count, s32 textured) {
    GfxDrawState state;
    TexAxis u0, v0;
    Viewport vp;
    GfxTabVertex *o;
    GfxTabGroup *gr;
    float tex[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
    s32 i, k, fog, group, newGroup;
    u8 backface;
    if (!sTabLoadNoted || sTabLoad.frame != (u32) sFrameCount) {
        sTabStats[2]++;
        return FALSE;
    }
    if (count <= 0 || count * 3 > GFX_TAB_MAX_VERTS || REF_ACTIVE() || UNLIKELY(sTracing) ||
        UNLIKELY(sAuditFrame | sGxBigOn)) {
        sTabStats[4]++;
        return FALSE;
    }
    backface = tris[0].flags & BACKFACE_DRAW;
    for (i = 0; i < count; i++) {
        const u8 *idx = &tris[i].verticesArray[1];
        if ((tris[i].flags & BACKFACE_DRAW) != backface || idx[0] < 1 || idx[1] < 1 || idx[2] < 1 ||
            idx[0] > sTabLoad.count || idx[1] > sTabLoad.count || idx[2] > sTabLoad.count) {
            sTabStats[4]++;
            return FALSE; // A vertex not of this load (the anchor, or an older load's), or mixed culling
        }
    }
    fog = (g.geometryMode & G_FOG) != 0;
    if (fog && UNLIKELY(sFogSkip) && !g.combinerShadeAlpha) {
        fog = FALSE; // As draw_triangles_impl (P60 C): nothing reads the shade alpha
    }
    state = sTriState;
    if (!textured) {
        state.textures[0] = NULL;
        state.textures[1] = NULL;
    }
    if ((fog && !sTabLoad.fog) || state.textures[1] != NULL ||
        (state.textures[0] != NULL && sAtlasOn && ((sAtlasKinds >> sDrawKind) & 1))) {
        sTabStats[5]++;
        return FALSE;
    }
    state.cullMode = backface ? 0 : (g.vpScale[0] < 0.0f ? 2 : 1);
    state.flat = 0;
    if (state.textures[0] != NULL) {
        sprite_axes(&state, &u0, &v0);
        tex[0] = u0.scale, tex[1] = u0.offset, tex[2] = v0.scale, tex[3] = v0.offset;
        if (u0.divide) {
            tex[0] /= u0.size, tex[1] /= u0.size;
        }
        if (v0.divide) {
            tex[2] /= v0.size, tex[3] /= v0.size;
        }
    }
    newGroup = sTabGroupCount == 0 || sTabGroupSerial != sTabLoad.serial ||
               __builtin_memcmp(sTabGroups[sTabGroupCount - 1].tex, tex, sizeof(tex)) != 0;
    if (!sBatchTable || sTabVertCount + count * 3 > GFX_TAB_MAX_VERTS || (newGroup && sTabGroupCount == GFX_TAB_GROUPS) ||
        sTabFogMul != (float) sTabLoad.fogMul || sTabFogOffset != (float) sTabLoad.fogOffset ||
        !draw_states_equal(&state, &sBatchState)) {
        if (sBatchCount > 0 || sModelCount > 0 || sMeshPartCount > 0) {
            flush_batch();
        }
        sBatchState = state;
        sBatchTable = TRUE;
        sTabVertCount = 0;
        sTabGroupCount = 0;
        sTabFogMul = (float) sTabLoad.fogMul;
        sTabFogOffset = (float) sTabLoad.fogOffset;
        newGroup = TRUE;
    }
    if (newGroup) {
        const float(*P)[4] = sTabLoad.placed;
        gr = &sTabGroups[sTabGroupCount++];
        viewport_init(&vp);
        for (k = 0; k < 4; k++) {
            gr->m[0][k] = P[0][k] * vp.scaleX + P[3][k] * vp.transX;
            gr->m[1][k] = P[1][k] * vp.scaleY + P[3][k] * vp.transY;
            gr->m[2][k] = P[2][k];
            gr->m[3][k] = P[3][k];
        }
#if PLAT_DEBUG_TOOLS
        if (sSpriteTableCheck == 2) {
            gr->m[0][3] -= sTabLoad.anchor.x * vp.scaleX; // Rule K6: the check broken on purpose (the anchor's x left out)
        }
#endif
        __builtin_memcpy(gr->tex, tex, sizeof(tex));
        __builtin_memcpy(gr->boxMin, sTabLoad.boxMin, sizeof(gr->boxMin));
        __builtin_memcpy(gr->boxMax, sTabLoad.boxMax, sizeof(gr->boxMax));
        sTabGroupSerial = sTabLoad.serial;
    }
    group = (sTabGroupCount - 1) * GFX_TAB_ROWS;
    gr = &sTabGroups[sTabGroupCount - 1];
    o = &sTabVerts[sTabVertCount];
    for (i = 0; i < count; i++) {
        const Triangle *t = &tris[i];
        for (k = 0; k < 3; k++, o++) {
            const Vertex *v = &sTabLoad.src[t->verticesArray[1 + k] - 1];
            TexCoords uv = tri_uv(t, k);
            o->x = v->x, o->y = v->y, o->z = v->z, o->row = (s16) group;
            o->u = uv.u, o->v = uv.v, o->fog = (s16) fog, o->pad = 0;
            o->r = v->r, o->g = v->g, o->b = v->b, o->a = v->a;
        }
    }
#if PLAT_DEBUG_TOOLS
    if (UNLIKELY(sSpriteTableCheck)) {
        sprite_table_check(tris, count, &sTabVerts[sTabVertCount], gr, fog, state.textures[0] != NULL, &u0, &v0);
    }
#endif
    sTabVertCount += count * 3;
    sBatchCount += count;
    sBatchVertices += count * 3;
    sObjTris[sDrawObj] += count;
    sTabStats[0]++;
    return TRUE;
}

/*
 * P90 (DKR_SPRITE_KIT, proposals/3ds-o3ds-shaders-p90-plan.md): a sprite tile's two triangles written straight into
 * the batch. On an Old 3DS every triangle the walk still works out itself is a sprite tile (bananas, balloons, trees,
 * particles, wheels: about 50 a frame), and each went through draw_triangles_impl, the routine for any triangle list:
 * a second copy of the state, the texture and atlas choices, the shared corner table cleared and searched, the off
 * screen test and then the same test again per triangle. This is that routine for the one case a tile is (textured
 * by one texture, the material's axes ready, none of the tracing, audit, atlas or reference paths):
 * the same tests in the same order and the same sums for every corner, so the batch gets the same corners, indices
 * and state. Anything else returns FALSE with nothing done and the tile goes the usual way.
 * Kept out of the hot stretch (no HOT): the hot span has no room (hot_size.py), and what matters here is that the
 * tile's whole path is these few lines.
 * DKR_SPRITE_KIT_CHECK=1 (test builds): each tile is drawn the usual way first, its corners and state kept and taken
 * back out of the batch, then this way, and the two compared ("sprite kit" chk cell). =2 (rule K6): one tile's
 * second corner gets its texture coordinate moved a texel, once in each race.
 */
#define SKIT_TRIS 4
static unsigned long sSkitStats[6]; // Tiles drawn by the kit, left to the usual way, checked, wrong, not comparable
static u32 sSkitBreakEpoch = ~0u;
static u32 sSkitShown;

static NOINLINE s32 sprite_kit_tile(const NMat *mat, const RspVertex *V, const Triangle *tris, s32 count, s32 breakIt) {
    GfxDrawState state;
    Viewport vp;
    const TexAxis *au = &mat->axes[0], *av = &mat->axes[1];
    u32 keys[SKIT_TRIS * 3], foldAnd = sFoldAnd, foldOr = sFoldOr, all = 0x1F;
    u16 made[SKIT_TRIS * 3];
    u8 slot[SKIT_TRIS * 3];
    s32 i, k, n = 0, fog = mat->fog, drawn = 0;
    u8 batchedKey = 0xFF, frontCull = g.vpScale[0] < 0.0f ? 2 : 1;
    float keepSign;

    if (count > SKIT_TRIS || !mat->axReady || sTriState.textures[0] == NULL || sTriState.textures[1] != NULL ||
        !sWalkLean || sSprPinned || (sAtlasOn && ((sAtlasKinds >> sDrawKind) & 1)) ||
        UNLIKELY(sAuditFrame | sGxBigOn) || UNLIKELY(sTracing) || UNLIKELY(sSprCheckOn) || REF_ACTIVE()) {
        return FALSE;
    }
    for (i = 0; i < count; i++) {
        const u8 *idx = &tris[i].verticesArray[1];
        if (idx[0] >= MAX_VERTICES || idx[1] >= MAX_VERTICES || idx[2] >= MAX_VERTICES) {
            return FALSE;
        }
    }
    sObjTris[sDrawObj] += count;
    if (fog && UNLIKELY(sFogSkip) && !g.combinerShadeAlpha) {
        fog = FALSE; // P60 C, as draw_triangles_impl
    }
    viewport_init(&vp);
    keepSign = (vp.scaleX * vp.scaleY < 0.0f) != (frontCull == 2) ? -1.0f : 1.0f;
    state = sTriState;
    state.flat = 0;
    sBatchGeneration++;
    for (i = 0; i < count; i++) {
        const Triangle *t = &tris[i];
        const u8 *idx = &t->verticesArray[1];
        TexCoords uv[3];
        u32 c0 = vertex_outcode(&V[idx[0]], &vp), c1 = vertex_outcode(&V[idx[1]], &vp),
            c2 = vertex_outcode(&V[idx[2]], &vp);
        u8 batchKey, flat = 0;
        u16 *out;
        if (sSprFlat) {
            // Drawn flat on the screen (a menu's or the HUD's sprite), as draw_triangles_impl decides it
            u8 flat0 = V[idx[0]].flat, flat1 = V[idx[1]].flat, flat2 = V[idx[2]].flat;
            flat = (flat0 && flat1 && flat2) ? (flat0 | flat1 | flat2) : 0;
            if (flat == 1 && !flat_triangle_spans_screen(V, idx, &vp)) {
                flat = GFX_FLAT_PLACED;
            }
        }
        all &= c0 & c1 & c2;
        if (!flat && (c0 & c1 & c2) != 0) {
            sWalkRejectedTris++;
            continue;
        }
        state.flat = flat;
        state.cullMode = (t->flags & BACKFACE_DRAW) ? 0 : frontCull;
        if (sCpuCull && state.cullMode != 0 && !flat) {
            s32 face = face_test(&V[idx[0]], &V[idx[1]], &V[idx[2]], keepSign);
            if (face == FACE_AWAY) {
                continue;
            }
            if (face == FACE_FRONT) {
                state.cullMode = 0;
            }
        }
        batchKey = state.cullMode | (flat << 2);
        if (batchKey == batchedKey && sBatchCount > 0 && batch_has_room()) {
            out = &sBatchIndices[sBatchCount++ * 3];
        } else {
            u32 generation = sBatchGeneration;
            out = batch_triangle(&state);
            batchedKey = batchKey;
            if (sBatchGeneration != generation) {
                n = 0; // The batch was flushed: its corners are gone
            }
        }
        drawn++;
        uv[0] = t->uv0;
        uv[1] = t->uv1;
        uv[2] = t->uv2;
        for (k = 0; k < 3; k++) {
            u32 key = uv[k].texCoords;
            const RspVertex *in = &V[idx[k]];
            GfxVertex *v;
            u32 rgba;
            s32 q;
            for (q = 0; q < n; q++) {
                if (slot[q] == idx[k] && keys[q] == key) {
                    break;
                }
            }
            if (q < n) {
                out[k] = made[q];
                continue;
            }
            slot[n] = idx[k];
            keys[n] = key;
            made[n] = out[k] = (u16) sBatchVertices++;
            v = &sBatchVerts[made[n]];
            n++;
            v->x = in->x * vp.scaleX + in->w * vp.transX;
            v->y = in->y * vp.scaleY + in->w * vp.transY;
            v->z = in->z;
            v->w = in->w;
            rgba = (in->rgba & foldAnd) | foldOr;
            if (fog) {
                rgba = (rgba & 0x00FFFFFFu) | (in->fogFlat << 24);
            }
            __builtin_memcpy(&v->r, &rgba, 4);
            v->u0 = tex_axis_coord(au, uv[k].u);
            v->v0 = tex_axis_coord(av, uv[k].v);
#if PLAT_DEBUG_TOOLS
            if (UNLIKELY(breakIt) && n == 2) { // (The second corner made)
                v->u0 += 1.0f / 32.0f; // Rule K6: the check broken on purpose
            }
#endif
        }
    }
    (void) breakIt;
    if (drawn == 0 && all != 0 && sWalkReject && !sSprFlat) {
        sWalkRejected++; // As command_off_screen counts a tile wholly past one edge
    }
    gPlatCounters[PLAT_COUNTER_SPRITE_KIT]++; // (Never cleared: port_autorun.c takes a race's difference)
    return TRUE;
}

#if PLAT_DEBUG_TOOLS
static NOINLINE HOT void draw_record_triangles(const RspVertex *verts, s32 flatBits, const Triangle *tris, s32 count,
                                           s32 textured);
/* DKR_SPRITE_KIT_CHECK: the tile the usual way, taken back out of the batch, then by the kit; corners, indices and
 * state compared. Returns whether the kit drew it (else the usual way has, as without the check). */
static NOINLINE COLD s32 sprite_kit_checked(NMat *mat, const Triangle *tris, s32 count, s32 textured) {
    static GfxVertex oldV[SKIT_TRIS * 3];
    GfxDrawState oldState;
    s32 oldCount, i, wrong = 0, breakIt = FALSE;
    u32 flushes, rejTris = sWalkRejectedTris, rej = sWalkRejected, rejTrisOld, rejOld;
    unsigned long objTris = sObjTris[sDrawObj];
    flush_batch();
    flushes = sCpuFlushes;
    sPresetAxes = mat->axReady ? mat->axes : NULL;
    draw_record_triangles(sSprVerts, (s32) sSprFlat, tris, count, textured);
    sPresetAxes = NULL;
    oldCount = sBatchCount;
    if (sCpuFlushes != flushes || oldCount > SKIT_TRIS) {
        sSkitStats[4]++; // (Flushed or held meanwhile: nothing to compare; the tile is drawn)
        return TRUE;
    }
    for (i = 0; i < oldCount * 3; i++) {
        oldV[i] = sBatchVerts[sBatchIndices[i]];
    }
    oldState = sBatchState;
    rejTrisOld = sWalkRejectedTris - rejTris;
    rejOld = sWalkRejected - rej;
    sBatchCount = 0; // The usual way's corners taken back out, and its counts
    sBatchVertices = 0;
    sWalkRejectedTris = rejTris;
    sWalkRejected = rej;
    sObjTris[sDrawObj] = objTris;
    if (sSpriteKitCheck == 2 && sSkitBreakEpoch != plat_checks_epoch() && oldCount > 0) {
        breakIt = TRUE;
    }
    if (!sprite_kit_tile(mat, sSprVerts, tris, count, breakIt)) {
        sSkitStats[1]++;
        draw_record_triangles(sSprVerts, (s32) sSprFlat, tris, count, textured); // (Not the kit's: as without it)
        return TRUE;
    }
    sSkitStats[0]++;
    if (breakIt) {
        sSkitBreakEpoch = plat_checks_epoch();
    }
    if (sCpuFlushes != flushes || sBatchCount != oldCount || sWalkRejectedTris - rejTris != rejTrisOld ||
        sWalkRejected - rej != rejOld || (oldCount > 0 && !draw_states_equal(&oldState, &sBatchState))) {
        wrong = TRUE;
    } else {
        for (i = 0; i < oldCount * 3 && !wrong; i++) {
            const GfxVertex *a = &oldV[i], *b = &sBatchVerts[sBatchIndices[i]];
            u32 ca, cb;
            __builtin_memcpy(&ca, &a->r, 4);
            __builtin_memcpy(&cb, &b->r, 4);
            wrong = a->x != b->x || a->y != b->y || a->z != b->z || a->w != b->w || ca != cb || a->u0 != b->u0 ||
                    a->v0 != b->v0;
        }
    }
    sSkitStats[2]++;
    sSkitStats[3] += (unsigned long) wrong;
    plat_check_report("sprite kit", wrong); /* the race's checks_run / checks_wrong (CSV "chk" cells) */
    if (wrong && sSkitShown < 5 && !breakIt) {
        sSkitShown++;
        plat_log("sprite kit check: a tile of %d triangles differs from the usual way's, frame %d, kind %d",
                 (int) count, (int) sFrameCount, (int) sDrawKind);
    }
    return TRUE;
}
#endif

static COLD void sprite_kit_log(void) {
    if ((sSkitStats[0] | sSkitStats[1]) != 0) {
        plat_log("sprite kit (DKR_SPRITE_KIT): %lu tiles written by the kit, %lu the usual way; check%s %lu compared, "
                 "%lu wrong, %lu not comparable (600 frames)",
                 sSkitStats[0], sSkitStats[1], sSpriteKitCheck == 2 ? " (broken on purpose, K6)" : "", sSkitStats[2],
                 sSkitStats[3], sSkitStats[4]);
        __builtin_memset(sSkitStats, 0, sizeof(sSkitStats));
    }
}

/*
 * P93 cut 1 (DKR_SPRITE_LANE, proposals/3ds-60fps-05-plan.md item 3): a sprite tile (a particle, a banana, a balloon:
 * about 54 a frame on Whale Bay) drawn from what its material already knows. DKR_SPRITE_BATCH (P80 E) put the tiles'
 * textures in pinned pages and their colours in the corners so that tiles of different textures share a draw, but
 * worked all of it out again for every tile (the state copied twice, the colour fold's combiner scan, the page's
 * lookup, the axes moved, the general triangle routine), which cost the game core more than the shared draws saved.
 * Here that work is done once for a material and kept (SprLane): the folded combiner, the page and the axes moved
 * into it. A tile then costs its corners and one compare of the colours that are not in the corners; tiles after one
 * another with the same kept state go into the batch without the batch's state compare.
 * What a kept entry depends on, and what drops it: the material (nmat_capture: lane_forget), the page set and every
 * texture's place in it (atlas_reset_kind, the texture cache's frees: sLaneEpoch), and the tile's triangle list.
 * Opaque sprites (the opaque sorter's buckets join them) keep their own texture and colours: the same draw as the
 * usual way's, from the kept state and axes.
 * Left to the usual way (nothing done, FALSE): flat sprites (menus, the HUD), two textures, a texture with no room in
 * a page, and everything the sprite kit leaves (audit frames, traces, mirrors).
 * DKR_SPRITE_LANE_CHECK=1 (test builds): each tile is first drawn as DKR_SPRITE_BATCH draws it (an opaque one the
 * usual way), its corners and state
 * kept and taken back out of the batch, then by the lane, and the two compared ("sprite lane" chk cell). =2 (rule
 * K6): one tile's second corner has its texture coordinate moved a texel, once in each race.
 */
#define LANE_SLOTS 128 // (A power of two under 255: sLaneOf)
typedef struct SprLane {
    GfxDrawState state;   // As the batch gets it: the page, the folded combiner, this moment's other colours
    TexAxis au, av;       // The tile's axes, moved into the page
    const Triangle *tris; // The tile whose coordinates were found inside the texture
    u32 epoch;            // sLaneEpoch when made
    u32 seq;              // Moves whenever state changes
    u32 foldAnd, orMask;  // A corner's colour: (its own & foldAnd) | (the folded colour & orMask)
    u32 keepMask;         // What of the folded colour stays in the state (its alpha, with fog)
    u16 id;               // The material + 1 (0: empty)
    u8 count;
    u8 ok;                // 1 drawn by the lane, 2 left to the usual way
    u8 src;               // The folded colour: 0 none, 1 primitive, 2 environment
    u8 paged;             // Made for a kind that takes pages (lane_paged_kind)
    // The tile's corners in the order its triangles first use them (one for each slot and texture coordinate pair,
    // as the usual way shares them), their finished texture coordinates, and each triangle's three
    u8 nc;                // (0: more than the tables hold: the triangle loop)
    u8 maxSlot;           // The highest vertex slot of them
    u8 cslot[SKIT_TRIS * 3];
    u8 tcorner[SKIT_TRIS][3];
    float cu[SKIT_TRIS * 3], cv[SKIT_TRIS * 3];
} SprLane;
static SprLane sLanes[LANE_SLOTS];
static u8 sLaneOf[NMAT_MAX]; // A material's entry + 1 (0: none); an entry's id says whose it is still
static u32 sLaneNext;        // The entry given out next (in turn: the oldest goes)
static const SprLane *sLaneBatch; // The entry whose state the batch was last given, at sLaneBatchSeq and
static u32 sLaneBatchSeq, sLaneBatchFlushes; // sCpuFlushes then
static Viewport sLaneVp;
static float sLaneVpKey[4];
static unsigned long sLaneStats[6]; // Tiles by the lane, the usual way, entries made, checked, wrong, not comparable
static u32 sLaneBreakEpoch = ~0u;
static u32 sLaneShown;

/* The kinds whose see-through tiles go in pinned pages, as DKR_SPRITE_BATCH's: objects and effects. A racer's wheels
 * and the rest keep their own texture and colours (the same draw as the usual way's). */
static inline s32 lane_paged_kind(void) {
    return sDrawKind == PORT_DRAW_OBJECTS || sDrawKind == PORT_DRAW_EFFECTS;
}

static void lane_forget(u32 id) {
    sLaneOf[id & (NMAT_MAX - 1)] = 0;
    sTkOf[id & (NMAT_MAX - 1)] = 0; // (DKR_TRACK_KEEP: the material's state is another now)
}

static inline SprLane *lane_of(u32 id) {
    u32 at = sLaneOf[id & (NMAT_MAX - 1)];
    SprLane *e;
    if (at != 0 && sLanes[at - 1].id == (u16) ((id & (NMAT_MAX - 1)) + 1)) {
        return &sLanes[at - 1];
    }
    at = sLaneNext++ & (LANE_SLOTS - 1);
    e = &sLanes[at];
    e->id = 0;
    sLaneOf[id & (NMAT_MAX - 1)] = (u8) (at + 1);
    return e;
}

/* A material's entry made (see above). The fold is asked with both colours white: what it leaves of the one it takes
 * (nothing, or its alpha) and what it gives the corners do not depend on the colour. */
static COLD void lane_corners(SprLane *e, const Triangle *tris, s32 count) {
    u32 keys[SKIT_TRIS * 3];
    s32 i, k, q, n = 0;
    e->nc = 0;
    e->maxSlot = 0;
    if (count > SKIT_TRIS) {
        return;
    }
    for (i = 0; i < count; i++) {
        const Triangle *t = &tris[i];
        const u8 *idx = &t->verticesArray[1];
        TexCoords uv[3];
        uv[0] = t->uv0;
        uv[1] = t->uv1;
        uv[2] = t->uv2;
        for (k = 0; k < 3; k++) {
            for (q = 0; q < n; q++) {
                if (e->cslot[q] == idx[k] && keys[q] == uv[k].texCoords) {
                    break;
                }
            }
            if (q == n) {
                e->cslot[n] = idx[k];
                e->maxSlot = idx[k] > e->maxSlot ? idx[k] : e->maxSlot;
                keys[n] = uv[k].texCoords;
                e->cu[n] = tex_axis_coord(&e->au, uv[k].u);
                e->cv[n] = tex_axis_coord(&e->av, uv[k].v);
                n++;
            }
            e->tcorner[i][k] = (u8) q;
        }
    }
    e->nc = (u8) n;
}

static NOINLINE COLD void lane_build(SprLane *e, NMat *mat, u32 id, const Triangle *tris, s32 count) {
    GfxDrawState st;
    TexAxis ax[4], u, v;
    GfxTexture *page;
    u32 rgba = 0, white = 0xFFFFFFFFu, left;
    s32 keepAlpha = FALSE, i, k, minU = 0x7FFF, maxU = -0x8000, minV = 0x7FFF, maxV = -0x8000;
    e->id = (u16) ((id & (NMAT_MAX - 1)) + 1);
    e->epoch = sLaneEpoch;
    e->tris = tris;
    e->count = (u8) count;
    e->ok = 2;
    e->seq++;
    sLaneStats[2]++;
    nmat_state(mat, &st, TRUE);
    if (st.textures[0] == NULL || st.textures[1] != NULL) {
        return;
    }
    nmat_axes(mat, &st, TRUE, ax);
    if (!mat->axReady) {
        return;
    }
    u = mat->axes[0];
    v = mat->axes[1];
    e->src = 0;
    e->foldAnd = ~0u;
    e->orMask = 0;
    e->keepMask = ~0u;
    e->paged = (u8) lane_paged_kind();
    if (!e->paged || opaque_sortable(&st)) {
        // The opaque sorter's (its buckets join them), or another kind's: its own texture and colours, as the usual
        // way draws it
        st.flat = 0;
        st.cullMode = 0;
        e->state = st;
        e->au = u;
        e->av = v;
        e->ok = 1;
        lane_corners(e, tris, count);
        return;
    }
    for (i = 0; i < count; i++) {
        const TexCoords *c = &tris[i].uv0;
        for (k = 0; k < 3; k++) {
            minU = c[k].u < minU ? c[k].u : minU;
            maxU = c[k].u > maxU ? c[k].u : maxU;
            minV = c[k].v < minV ? c[k].v : minV;
            maxV = c[k].v > maxV ? c[k].v : maxV;
        }
    }
    page = atlas_page_for(st.textures[0], &u, &v, minU, maxU, minV, maxV, TRUE);
    if (page == NULL) {
        return;
    }
    __builtin_memcpy(st.prim, &white, 4);
    __builtin_memcpy(st.env, &white, 4);
    if (fold_colour(&st, mat->fog || st.fogEnabled, &rgba, &keepAlpha)) {
        __builtin_memcpy(&left, st.prim, 4);
        e->src = left != white ? 1 : 2;
        if (e->src == 2) {
            __builtin_memcpy(&left, st.env, 4);
        }
        e->keepMask = left;
        e->orMask = rgba;
        e->foldAnd = keepAlpha ? 0xFF000000u : 0;
    }
    st.textures[0] = page;
    st.flat = 0;
    st.cullMode = 0;
    // (The colours, fog and scissor are this moment's at every tile: lane_tile)
    __builtin_memset(st.prim, 0, 4);
    __builtin_memset(st.env, 0, 4);
    e->state = st;
    e->au = u;
    e->av = v;
    e->ok = 1;
    lane_corners(e, tris, count);
}

/* The material's entry, made if it has none that holds. */
static inline SprLane *lane_entry(NMat *mat, u32 id, const Triangle *tris, s32 count) {
    SprLane *e = lane_of(id);
    if (e->id != (u16) ((id & (NMAT_MAX - 1)) + 1) || e->epoch != sLaneEpoch || e->tris != tris || e->count != count ||
        e->paged != (u8) lane_paged_kind()) {
        lane_build(e, mat, id, tris, count);
    }
    return e;
}

/* The entry's colours, fog and scissor made this moment's, as nmat_state gives them (prim, env: less what the fold put
 * in the corners). */
static inline __attribute__((always_inline)) void lane_state_now(SprLane *e, u32 prim, u32 env) {
    GfxDrawState *st = &e->state;
    u32 sp, se, sf, fogc, changed;
    __builtin_memcpy(&fogc, g.fogColor, 4);
    __builtin_memcpy(&sp, st->prim, 4);
    __builtin_memcpy(&se, st->env, 4);
    __builtin_memcpy(&sf, st->fog, 4);
    changed = (sp ^ prim) | (se ^ env) | (sf ^ fogc) | (u32) (st->fogMul ^ g.fogMul) |
              (u32) (st->fogOffset ^ g.fogOffset) | (u32) (st->primLodFrac ^ g.primLodFrac) |
              (u32) (st->scissor[0] ^ g.scissor[0]) | (u32) (st->scissor[1] ^ g.scissor[1]) |
              (u32) (st->scissor[2] ^ g.scissor[2]) | (u32) (st->scissor[3] ^ g.scissor[3]);
    if (changed) {
        __builtin_memcpy(st->prim, &prim, 4);
        __builtin_memcpy(st->env, &env, 4);
        __builtin_memcpy(st->fog, &fogc, 4);
        st->fogMul = g.fogMul;
        st->fogOffset = g.fogOffset;
        st->primLodFrac = g.primLodFrac;
        __builtin_memcpy(st->scissor, g.scissor, sizeof(st->scissor));
        e->seq++;
    }
}

static inline void lane_viewport(void) {
    if (sLaneVpKey[0] != g.vpScale[0] || sLaneVpKey[1] != g.vpScale[1] || sLaneVpKey[2] != g.vpTrans[0] ||
        sLaneVpKey[3] != g.vpTrans[1]) {
        sLaneVpKey[0] = g.vpScale[0], sLaneVpKey[1] = g.vpScale[1];
        sLaneVpKey[2] = g.vpTrans[0], sLaneVpKey[3] = g.vpTrans[1];
        viewport_init(&sLaneVp);
    }
}

static NOINLINE s32 lane_tile(NMat *mat, u32 id, const Triangle *tris, s32 count, s32 breakIt) {
    const RspVertex *V = sSprVerts;
    SprLane *e;
    GfxDrawState *st;
    u32 keys[SKIT_TRIS * 3], all = 0x1F, prim, env, foldOr, foldAnd;
    u16 made[SKIT_TRIS * 3];
    u8 slot[SKIT_TRIS * 3];
    s32 i, k, n = 0, fog = mat->fog, drawn = 0;
    u8 frontCull = g.vpScale[0] < 0.0f ? 2 : 1;
    float keepSign;

    if (count > SKIT_TRIS || !sWalkLean || (sAtlasOn && ((sAtlasKinds >> sDrawKind) & 1)) ||
        UNLIKELY(sAuditFrame | sGxBigOn | sGxMirrorOn) || UNLIKELY(sTracing) || REF_ACTIVE()) {
        return FALSE;
    }
    e = lane_entry(mat, id, tris, count);
    if (e->ok != 1) {
        return FALSE;
    }
    for (i = 0; i < count; i++) {
        const u8 *idx = &tris[i].verticesArray[1];
        if (idx[0] >= MAX_VERTICES || idx[1] >= MAX_VERTICES || idx[2] >= MAX_VERTICES) {
            return FALSE;
        }
        if (sSprFlat && !sLaneFlat && V[idx[0]].flat && V[idx[1]].flat && V[idx[2]].flat) {
            return FALSE; // Drawn flat on the screen (a menu's or the HUD's sprite, as draw_triangles_impl decides it)
        }
    }
    // The state's colours, fog and scissor as nmat_state gives them, less what the fold put in the corners.
    st = &e->state;
    __builtin_memcpy(&prim, g.prim, 4);
    __builtin_memcpy(&env, g.env, 4);
    foldOr = 0;
    if (e->src == 1) {
        foldOr = prim & e->orMask;
        prim &= e->keepMask;
    } else if (e->src == 2) {
        foldOr = env & e->orMask;
        env &= e->keepMask;
    }
    foldAnd = e->foldAnd;
    lane_state_now(e, prim, env);
    lane_viewport();
    sObjTris[sDrawObj] += count;
    if (fog && UNLIKELY(sFogSkip) && !g.combinerShadeAlpha) {
        fog = FALSE; // P60 C, as draw_triangles_impl
    }
    keepSign = (sLaneVp.scaleX * sLaneVp.scaleY < 0.0f) != (frontCull == 2) ? -1.0f : 1.0f;
    sBatchGeneration++;
    if (e->nc != 0 && !sSprFlat && sBatchCount + count <= MAX_BATCH_TRIANGLES &&
        sBatchVertices + count * 3 <= MAX_BATCH_VERTICES) {
        // The whole tile at once: each corner's place and edges worked out once, and when no triangle is past an
        // edge or facing away (nearly every tile) the corners and indices go in as the loop below would have put
        // them. Anything else is left to the loop, with nothing written.
        float px[SKIT_TRIS * 3], py[SKIT_TRIS * 3];
        u8 oc[SKIT_TRIS * 3];
        s32 nc = e->nc, good = TRUE;
        for (k = 0; k < nc; k++) {
            const RspVertex *in = &V[e->cslot[k]];
            float w = in->w, x = in->x * sLaneVp.scaleX + w * sLaneVp.transX,
                  y = in->y * sLaneVp.scaleY + w * sLaneVp.transY;
            px[k] = x;
            py[k] = y;
            oc[k] = (u8) (float_sign(w - x) | (float_sign(x + w) << 1) | (float_sign(w - y) << 2) |
                          (float_sign(y + w) << 3) | ((float_sign(1e-3f - w) ^ 1u) << 4));
        }
        for (i = 0; i < count && good; i++) {
            const u8 *tc = e->tcorner[i];
            if ((oc[tc[0]] & oc[tc[1]] & oc[tc[2]]) != 0) {
                good = FALSE;
            } else if (!(tris[i].flags & BACKFACE_DRAW)) {
                good = sCpuCull && face_test(&V[e->cslot[tc[0]]], &V[e->cslot[tc[1]]], &V[e->cslot[tc[2]]],
                                             keepSign) == FACE_FRONT;
            }
        }
        if (good) {
            GfxVertex *v;
            u16 base;
            if (!(sLaneBatch == e && sLaneBatchSeq == e->seq && sLaneBatchFlushes == sCpuFlushes && sBatchCount > 0 &&
                  (sModelCount | sMeshPartCount | sBatchPoints | sBatchTable) == 0)) {
                batch_reserve(st, count, count * 3);
                sLaneBatch = e;
                sLaneBatchSeq = e->seq;
                sLaneBatchFlushes = sCpuFlushes;
            }
            base = (u16) sBatchVertices;
            v = &sBatchVerts[base];
            for (k = 0; k < nc; k++, v++) {
                const RspVertex *in = &V[e->cslot[k]];
                u32 rgba = (in->rgba & foldAnd) | foldOr;
                v->x = px[k];
                v->y = py[k];
                v->z = in->z;
                v->w = in->w;
                if (fog) {
                    rgba = (rgba & 0x00FFFFFFu) | (in->fogFlat << 24);
                }
                __builtin_memcpy(&v->r, &rgba, 4);
                v->u0 = e->cu[k];
                v->v0 = e->cv[k];
            }
#if PLAT_DEBUG_TOOLS
            if (UNLIKELY(breakIt) && nc >= 2) {
                sBatchVerts[base + 1].u0 += 1.0f / 32.0f; // Rule K6: the check broken on purpose
            }
#endif
            sBatchVertices += nc;
            for (i = 0; i < count; i++) {
                u16 *out = &sBatchIndices[sBatchCount++ * 3];
                out[0] = (u16) (base + e->tcorner[i][0]);
                out[1] = (u16) (base + e->tcorner[i][1]);
                out[2] = (u16) (base + e->tcorner[i][2]);
            }
            return TRUE;
        }
    }
    for (i = 0; i < count; i++) {
        const Triangle *t = &tris[i];
        const u8 *idx = &t->verticesArray[1];
        TexCoords uv[3];
        u32 c0 = vertex_outcode(&V[idx[0]], &sLaneVp), c1 = vertex_outcode(&V[idx[1]], &sLaneVp),
            c2 = vertex_outcode(&V[idx[2]], &sLaneVp);
        u8 cull = (t->flags & BACKFACE_DRAW) ? 0 : frontCull, flat = 0;
        u16 *out;
        if (sSprFlat) {
            // DKR_LANE_FLAT: drawn flat on the screen, as draw_record_triangles decides it
            u8 flat0 = V[idx[0]].flat, flat1 = V[idx[1]].flat, flat2 = V[idx[2]].flat;
            flat = (flat0 && flat1 && flat2) ? (flat0 | flat1 | flat2) : 0;
            if (flat == 1 && !flat_triangle_spans_screen(V, idx, &sLaneVp)) {
                flat = GFX_FLAT_PLACED;
            }
        }
        all &= c0 & c1 & c2;
        if (!flat && (c0 & c1 & c2) != 0) {
            sWalkRejectedTris++;
            continue;
        }
        if (sCpuCull && cull != 0 && !flat) {
            s32 face = face_test(&V[idx[0]], &V[idx[1]], &V[idx[2]], keepSign);
            if (face == FACE_AWAY) {
                continue;
            }
            if (face == FACE_FRONT) {
                cull = 0;
            }
        }
        if (cull == 0 && !flat) {
            if (sLaneBatch == e && sLaneBatchSeq == e->seq && sLaneBatchFlushes == sCpuFlushes && sBatchCount > 0 &&
                batch_has_room() && (sModelCount | sMeshPartCount | sBatchPoints | sBatchTable) == 0) {
                out = &sBatchIndices[sBatchCount++ * 3]; // The batch's state is this entry's still
            } else {
                u32 generation = sBatchGeneration;
                out = batch_triangle(st);
                sLaneBatch = e;
                sLaneBatchSeq = e->seq;
                sLaneBatchFlushes = sCpuFlushes;
                if (sBatchGeneration != generation) {
                    n = 0; // The batch was flushed: its corners are gone
                }
            }
        } else {
            // Nearly edge on in 3D (face_test's FACE_GPU), culling left to the GPU, or flat on the screen: its own
            // state
            GfxDrawState own = *st;
            u32 generation = sBatchGeneration;
            own.cullMode = cull;
            own.flat = flat;
            out = batch_triangle(&own);
            sLaneBatch = NULL;
            if (sBatchGeneration != generation) {
                n = 0;
            }
        }
        drawn++;
        uv[0] = t->uv0;
        uv[1] = t->uv1;
        uv[2] = t->uv2;
        for (k = 0; k < 3; k++) {
            u32 key = uv[k].texCoords;
            const RspVertex *in = &V[idx[k]];
            GfxVertex *v;
            u32 rgba;
            s32 q;
            for (q = 0; q < n; q++) {
                if (slot[q] == idx[k] && keys[q] == key) {
                    break;
                }
            }
            if (q < n) {
                out[k] = made[q];
                continue;
            }
            slot[n] = idx[k];
            keys[n] = key;
            made[n] = out[k] = (u16) sBatchVertices++;
            v = &sBatchVerts[made[n]];
            n++;
            v->x = in->x * sLaneVp.scaleX + in->w * sLaneVp.transX;
            v->y = in->y * sLaneVp.scaleY + in->w * sLaneVp.transY;
            v->z = in->z;
            v->w = in->w;
            rgba = (in->rgba & foldAnd) | foldOr;
            if (fog) {
                rgba = (rgba & 0x00FFFFFFu) | (in->fogFlat << 24);
            }
            __builtin_memcpy(&v->r, &rgba, 4);
            v->u0 = tex_axis_coord(&e->au, uv[k].u);
            v->v0 = tex_axis_coord(&e->av, uv[k].v);
#if PLAT_DEBUG_TOOLS
            if (UNLIKELY(breakIt) && n == 2) { // (The second corner made)
                v->u0 += 1.0f / 32.0f; // Rule K6: the check broken on purpose
            }
#endif
        }
    }
    (void) breakIt;
    if (drawn == 0 && all != 0 && sWalkReject && !sSprFlat) {
        sWalkRejected++; // As command_off_screen counts a tile wholly past one edge
    }
    return TRUE;
}

#if PLAT_DEBUG_TOOLS
static NOINLINE HOT void draw_record_triangles(const RspVertex *verts, s32 flatBits, const Triangle *tris, s32 count,
                                           s32 textured);
/* The tile as DKR_SPRITE_BATCH draws it (the lane's reference, and the usual way of a tile the lane left while its
 * check is on). */
static NOINLINE COLD void lane_reference(NMat *mat, const Triangle *tris, s32 count) {
    s32 pinned;
    nmat_state(mat, &sTriState, TRUE);
    sTriStateValid = TRUE;
    native_preset_axes(mat, TRUE);
    pinned = lane_paged_kind() && !opaque_sortable(&sTriState); // (Else the usual way, which is what the lane draws)
    if (pinned) {
        spr_batch_begin(TRUE);
    }
    draw_record_triangles(sSprVerts, (s32) sSprFlat, tris, count, TRUE);
    if (pinned) {
        spr_batch_end();
    }
    sPresetAxes = NULL;
}

/* Whether the entry keeps the state the reference drew with. A tile flat on the screen (DKR_LANE_FLAT) is drawn with
 * the kept state bar its flat mark and culling, which lane_tile sets for each triangle: those two are the reference's
 * here, and the batch's own state is compared whole by the caller. */
static s32 lane_kept_equal(const GfxDrawState *old, const SprLane *e) {
    GfxDrawState kept = e->state;
    if (old->flat != 0) {
        kept.flat = old->flat;
        kept.cullMode = old->cullMode;
    }
    return draw_states_equal(old, &kept);
}

/* DKR_SPRITE_LANE_CHECK: the tile the reference way, taken back out of the batch, then by the lane; triangles,
 * corners and state compared. Returns whether the lane drew it. */
static NOINLINE COLD s32 lane_checked(NMat *mat, u32 id, const Triangle *tris, s32 count) {
    static GfxVertex oldV[SKIT_TRIS * 3];
    GfxDrawState oldState;
    s32 base = sBatchCount, baseV = sBatchVertices, oldTris, i, wrong = 0, breakIt = FALSE, opaque;
    u32 flushes = sCpuFlushes, rejTris = sWalkRejectedTris, rej = sWalkRejected, rejTrisOld, rejOld;
    unsigned long objTris = sObjTris[sDrawObj], pinned = sAtlasPinnedStats[0];
    nmat_state(mat, &oldState, TRUE);
    opaque = !lane_paged_kind() || opaque_sortable(&oldState);
    lane_reference(mat, tris, count);
    if ((!opaque && sAtlasPinnedStats[0] == pinned) || sCpuFlushes > flushes + 1) {
        // Not from a page, or the batch filled inside the tile: nothing to compare; it is drawn
        sLaneStats[5]++;
        return -1;
    }
    if (sCpuFlushes != flushes) {
        base = 0; // The batch before it was drawn: the tile began a new one
        baseV = 0;
    }
    oldTris = sBatchCount - base;
    if (oldTris < 0 || oldTris > SKIT_TRIS) {
        sLaneStats[5]++;
        return -1;
    }
    for (i = 0; i < oldTris * 3; i++) {
        oldV[i] = sBatchVerts[sBatchIndices[base * 3 + i]];
    }
    oldState = sBatchState;
    rejTrisOld = sWalkRejectedTris - rejTris;
    rejOld = sWalkRejected - rej;
    sBatchCount = base; // The reference's corners taken back out, and its counts
    sBatchVertices = baseV;
    sWalkRejectedTris = rejTris;
    sWalkRejected = rej;
    sObjTris[sDrawObj] = objTris;
    flushes = sCpuFlushes;
    if (sSpriteLaneCheck == 2 && sLaneBreakEpoch != plat_checks_epoch() && oldTris > 0) {
        breakIt = TRUE;
    }
    if (!lane_tile(mat, id, tris, count, breakIt)) {
        return FALSE; // (Left to the usual way though the reference took a page: drawn by the caller, not compared)
    }
    if (breakIt) {
        sLaneBreakEpoch = plat_checks_epoch();
    }
    if (sCpuFlushes != flushes || sBatchCount - base != oldTris || sWalkRejectedTris - rejTris != rejTrisOld ||
        sWalkRejected - rej != rejOld ||
        (oldTris > 0 && (!draw_states_equal(&oldState, &sBatchState) || !lane_kept_equal(&oldState, lane_of(id))))) {
        wrong = TRUE;
    } else {
        for (i = 0; i < oldTris * 3 && !wrong; i++) {
            const GfxVertex *a = &oldV[i], *b = &sBatchVerts[sBatchIndices[base * 3 + i]];
            u32 ca, cb;
            __builtin_memcpy(&ca, &a->r, 4);
            __builtin_memcpy(&cb, &b->r, 4);
            wrong = a->x != b->x || a->y != b->y || a->z != b->z || a->w != b->w || ca != cb || a->u0 != b->u0 ||
                    a->v0 != b->v0;
        }
    }
    sLaneStats[3]++;
    sLaneStats[4] += (unsigned long) wrong;
    plat_check_report("sprite lane", wrong); /* the race's checks_run / checks_wrong (CSV "chk" cells) */
    if (wrong && sLaneShown < 5 && !breakIt) {
        sLaneShown++;
        plat_log("sprite lane check: a tile of %d triangles differs from the sprite batch's, frame %d, kind %d",
                 (int) count, (int) sFrameCount, (int) sDrawKind);
    }
    return TRUE;
}
#endif

static void part_direct_log(void);
static COLD void sprite_lane_log(void) {
    if ((sLaneStats[0] | sLaneStats[1]) != 0) {
        plat_log("sprite lane (DKR_SPRITE_LANE): %lu tiles by the lane, %lu the usual way, %lu entries made; check%s "
                 "%lu compared, %lu wrong, %lu not comparable; pinned pages: %lu textures found no room (600 frames)",
                 sLaneStats[0], sLaneStats[1], sLaneStats[2], sSpriteLaneCheck == 2 ? " (broken on purpose, K6)" : "",
                 sLaneStats[3], sLaneStats[4], sLaneStats[5], sAtlasPinnedStats[1]);
        __builtin_memset(sLaneStats, 0, sizeof(sLaneStats));
    }
}

/* DKR_SPRITE_LANE: the tile by the lane (or, with its check on, by the check); FALSE: the usual way draws it. Out of
 * native_sprite_free's hot code: only the switch's test stays there. */
static void part_chk_note(const NMat *mat, const Triangle *tris, s32 count);
static NOINLINE s32 lane_try(NMat *mat, const Triangle *tris, s32 count) {
    s32 did;
#if PLAT_DEBUG_TOOLS
    if (UNLIKELY(sPartChkArmed)) {
        part_chk_note(mat, tris, count); // DKR_PART_DIRECT_CHECK: what the usual way brings to the lane
    }
#endif
    if (sTabLoadNoted) {
        return FALSE; // DKR_SPRITE_TABLE: the load was only noted, sSprVerts holds an earlier sprite's corners
    }
#if PLAT_DEBUG_TOOLS
    if (UNLIKELY(sSpriteLaneCheck)) {
        did = lane_checked(mat, (u32) (mat - sNMats), tris, count);
        if (did < 0) {
            sLaneStats[1]++;
            return TRUE; // (Drawn by the check's reference)
        }
        if (!did) {
            sLaneStats[1]++;
            lane_reference(mat, tris, count);
            return TRUE;
        }
        sLaneStats[0]++;
        return TRUE;
    }
#endif
    did = lane_tile(mat, (u32) (mat - sNMats), tris, count, FALSE);
    sLaneStats[did ? 0 : 1]++;
    return did;
}

/* A sprite tile: the vertices it loads go where the frame's appending load would have put them, and the tiles after
 * it that load none (four of five) use them again. Returns FALSE (nothing done) for a tile that loads none with no
 * load of this frame's kept. */
static NOINLINE HOT s32 native_sprite_free(NMat *mat, const Vertex *vtx, s32 numVerts, const Triangle *tris, s32 count,
                                       s32 textured) {
    Tile t0 = g.tiles[0], t1 = g.tiles[1];
    u32 geometry = g.geometryMode, ws;
    if (numVerts > 0) {
        s32 dest = g.billboard ? 1 : g.vertexIndex, i;
        u32 f, flatBits = 0;
        if (dest + numVerts > MAX_VERTICES) {
            numVerts = MAX_VERTICES - dest;
        }
        if (sAnyPending) {
            resolve_slots(0, dest); // The billboard's anchor, and what the triangles may use before the load
            forget_slots(dest, dest + numVerts);
        }
        for (i = 0; i < dest; i++) {
            sSprVerts[i] = g.verts[i];
            flatBits |= sSprVerts[i].flat;
        }
        g.tiles[0] = mat->tiles[0];
        g.tiles[1] = mat->tiles[1];
        g.geometryMode = mat->fog ? (geometry | G_FOG) : (geometry & ~G_FOG);
        ws = walk_step(WS_SPR_CORNERS); // P65 rank 1's measurement: the corners a vertex shader could make
        if (sSpriteTable && !sSpriteGs && g.billboard && dest == 1 && !flatBits && !sLightOn && !REF_ACTIVE()) {
            tab_load_note(vtx, numVerts, g.matrices[g.curMatrix], mat->fog); // P65 rank 1: transformed only if needed
        } else {
            sTabLoadNoted = FALSE;
            load_vertices_core(sSprVerts, &g.verts[0], vtx, numVerts, dest, g.matrices[g.curMatrix], mat->fog,
                               g.billboard, &f);
            sSprFlat = flatBits | f;
        }
        walk_step(ws);
        sSprFrame = (u32) sFrameCount;
        sSprValid = TRUE;
    } else if (sSprValid && sSprFrame == (u32) sFrameCount) {
        g.tiles[0] = mat->tiles[0];
        g.tiles[1] = mat->tiles[1];
        g.geometryMode = mat->fog ? (geometry | G_FOG) : (geometry & ~G_FOG);
    } else {
        return FALSE;
    }
    if (UNLIKELY(sSpriteLane) && textured && lane_try(mat, tris, count)) {
        goto kit_done; // P93: the tile from what its material keeps (lane_tile)
    }
    nmat_state(mat, &sTriState, textured);
    sTriStateValid = TRUE;
    BC(bc_sprite_tile(&sTriState, tris, count, textured));
    if (sSpriteKit && textured && !sSpriteBatch && !sSpriteTable && !sSpriteGs) {
        // P90: the tile's corners straight into the batch
#if PLAT_DEBUG_TOOLS
        if (UNLIKELY(sSpriteKitCheck)) {
            if (!mat->axReady) {
                native_preset_axes(mat, textured);
            }
            (void) sprite_kit_checked(mat, tris, count, textured);
            goto kit_done;
        }
#endif
        if (sprite_kit_tile(mat, sSprVerts, tris, count, FALSE)) {
            sSkitStats[0]++;
            goto kit_done;
        }
        sSkitStats[1]++;
    }
    native_preset_axes(mat, textured);
    ws = walk_step(WS_SPR_TRIS);
    if (UNLIKELY(sSpriteBatch) && !sSpriteTable && !sSpriteGs &&
        (sDrawKind == PORT_DRAW_OBJECTS || sDrawKind == PORT_DRAW_EFFECTS) && !opaque_sortable(&sTriState) &&
        !UNLIKELY(sTracing)) {
        // P80 E: pinned page and colour in the corners (the sprite table and geometry shader paths are off)
        sSprBatchStats[0]++;
        spr_batch_begin(textured);
        draw_record_triangles(sSprVerts, (s32) sSprFlat, tris, count, textured);
        spr_batch_end();
    } else if (sTabLoadNoted && sprite_table_try(tris, count, textured)) {
        // P65 rank 1: drawn from the table
    } else {
        if (sTabLoadNoted && sTabLoad.pending) {
            tab_load_resolve(); // The old way needs the load's corners
            sTabStats[3]++;
        }
        if (!sSpriteGs) {
            draw_record_triangles(sSprVerts, (s32) sSprFlat, tris, count, textured);
        } else if (!sprite_point_try(sSprVerts, tris, count, textured)) {
            sSprStats[1]++;
            draw_record_triangles(sSprVerts, (s32) sSprFlat, tris, count, textured);
        }
    }
    walk_step(ws);
kit_done:
    sPresetAxes = NULL;
    g.vertexIndex = 0;
    g.tiles[0] = t0;
    g.tiles[1] = t1;
    g.geometryMode = geometry;
    sTriStateValid = FALSE;
    return TRUE;
}

/*
 * P80 S (DKR_SPRITE_RUN, proposals/3ds-sprite-hud-waves-cuts-p80-plan.md section 5): a sprite frame's tiles as one
 * record (port_drawtag.h PORT_SPRITE_TAG | n, written by obj_asm.c port_native_sprite_plan when no tile captures its
 * material). With the sprite batch on (E), all tiles' materials good, textured, with the same settings bar the texture,
 * and every texture in the same pinned page, the run is drawn as one: the tiles' corners made in one array (one load
 * after another, as the slots would have held them), the state and colour fold set once, and one triangle call with
 * each tile's coordinates moved into the page (sRunAxes). Anything else draws the tiles one by one exactly as their
 * own records would have (sprite_run_tiles).
 * DKR_SPRITE_RUN_CHECK=1 (test builds): each run is also drawn tile by tile first, its corners kept and taken back out
 * of the batch, and compared with the run's (position, colour, texture coordinates); "sprite run" chk cell. =2 (rule
 * K6): one run's second tile has its v moved a texel, once in each race.
 */
static RspVertex sRunVerts[MAX_VERTICES];
static Triangle sRunTris[RUN_TRIS];
static u32 sRunBreakEpoch = ~0u;
static u32 sRunShown;
static unsigned long sRunStats[6]; // Runs drawn as one, their tiles, runs drawn tile by tile, checked, wrong, skipped

static NOINLINE HOT s32 native_record(const Gfx *dl, s32 remaining, u32 id);
void port_sprite_plan_take(unsigned long out[3]); // (obj_asm.c: the frame plans' counts)

/* A run's tiles one by one, each as the PORT_NDRAW_TAG record port_native_sprite would have written for it. */
static NOINLINE void sprite_run_tiles(const Gfx *dl, u32 n) {
    u32 i;
    for (i = 0; i < n; i++) {
        Gfx rec[3];
        u32 w0 = dl[i * 2 + 1].words.w0;
        rec[0].words.w0 = (u32) (u8) G_NOOP << 24;
        rec[0].words.w1 = PORT_NDRAW_TAG | (w0 & 0xFFFF);
        rec[1] = dl[i * 2];
        rec[2].words.w0 = ((w0 >> 16) & 0xFF) | ((w0 >> 24) & 1) << 16 | (1u << 17) | (1u << 18);
        rec[2].words.w1 = dl[i * 2 + 1].words.w1;
        native_record(&rec[1], 2, w0 & 0xFFFF);
    }
}

static NOINLINE void draw_run_triangles(const RspVertex *verts, s32 flatBits, const Triangle *tris, s32 count) {
    draw_triangles_impl(verts, FALSE, flatBits, tris, count, TRUE, 1);
}

/* The run drawn as one, if it can be (see above). FALSE: nothing was drawn or changed but pinned page places. */
static NOINLINE s32 sprite_run_draw_now(const Gfx *dl, u32 n, s32 breakIt);
/* Review E: a run is a row of sprite records, so its fog skip tests read its materials' combiner flag (all the same,
 * see the run's checks), as each tile's own draw does (native_record_append), not the walk's. */
static NOINLINE s32 sprite_run_draw(const Gfx *dl, u32 n, s32 breakIt) {
    u8 shadeAlpha = g.combinerShadeAlpha;
    s32 drawn;
    if (sFogMat && n >= 1) {
        g.combinerShadeAlpha = sNMats[dl[1].words.w0 & (NMAT_MAX - 1)].shadeAlpha;
    }
    drawn = sprite_run_draw_now(dl, n, breakIt);
    g.combinerShadeAlpha = shadeAlpha;
    return drawn;
}

static NOINLINE s32 sprite_run_draw_now(const Gfx *dl, u32 n, s32 breakIt) {
    NMat *mats[RUN_TILES], *mat0;
    GfxDrawState st0, st;
    GfxTexture *page = NULL;
    u8 slotOf[MAX_VERTICES];
    s32 i, k, tris = 0, next = 1, fog, slotsEnd = 1;
    u32 geometry = g.geometryMode, flatBits, f, ws;
    Tile t0 = g.tiles[0], t1 = g.tiles[1];

    if (n < 2 || n > RUN_TILES || !g.billboard || (sDrawKind != PORT_DRAW_OBJECTS && sDrawKind != PORT_DRAW_EFFECTS) ||
        !sSpriteBatch || !sNativeRecords || sSpriteTable || sSpriteGs || UNLIKELY(sTracing) || REF_ACTIVE() ||
        ((dl[1].words.w0 >> 16) & 0xFF) == 0) {
        return FALSE;
    }
    flatBits = g.verts[0].flat;
    for (i = 0; i < (s32) n; i++) {
        u32 w0 = dl[i * 2 + 1].words.w0, count = dl[i * 2 + 1].words.w1;
        NMat *mat = &sNMats[w0 & (NMAT_MAX - 1)];
        if (!((w0 >> 24) & 1) || count == 0 || tris + (s32) count > RUN_TRIS || !mat->valid ||
            mat->state.textures[1] != NULL || mat->fog != sNMats[dl[1].words.w0 & (NMAT_MAX - 1)].fog ||
            (sFogMat && mat->shadeAlpha != sNMats[dl[1].words.w0 & (NMAT_MAX - 1)].shadeAlpha) ||
            !nmat_textures_ok(mat)) {
            return FALSE;
        }
        mats[i] = mat;
        tris += (s32) count;
    }
    mat0 = mats[0];
    nmat_state(mat0, &st0, TRUE);
    if (st0.textures[0] == NULL || opaque_sortable(&st0)) {
        return FALSE;
    }
    // Every tile's settings the first's but for the texture; each tile's axes moved into one shared pinned page
    for (i = 0; i < (s32) n; i++) {
        const Triangle *tt = (const Triangle *) seg_addr(dl[i * 2].words.w1);
        s32 count = (s32) dl[i * 2 + 1].words.w1;
        s32 minU = 0x7FFF, maxU = -0x8000, minV = 0x7FFF, maxV = -0x8000, q;
        TexAxis ax[4];
        GfxTexture *p;
        const GfxTexture *tex;
        nmat_state(mats[i], &st, TRUE);
        tex = st.textures[0];
        // The tile's axes from its own texture, before the state takes the first tile's for the compare: a material
        // whose axes aren't kept yet (axReady) works them out from st's texture, and keeps them for later draws.
        nmat_axes(mats[i], &st, TRUE, ax);
        if (i > 0) {
            st.textures[0] = st0.textures[0];
            if (!draw_states_equal(&st, &st0)) {
                return FALSE;
            }
        }
        for (q = 0; q < count; q++) {
            const TexCoords *c = &tt[q].uv0;
            for (k = 0; k < 3; k++) {
                minU = c[k].u < minU ? c[k].u : minU;
                maxU = c[k].u > maxU ? c[k].u : maxU;
                minV = c[k].v < minV ? c[k].v : minV;
                maxV = c[k].v > maxV ? c[k].v : maxV;
            }
        }
        p = atlas_page_for(tex, &ax[0], &ax[1], minU, maxU, minV, maxV, TRUE);
        if (p == NULL || (page != NULL && p != page)) {
            return FALSE;
        }
        page = p;
        sRunAxes[i * 2] = ax[0];
        sRunAxes[i * 2 + 1] = ax[1];
    }
    // The corners: each load after the last in sRunVerts, the slots it filled pointed at its corners (slot 0 the
    // anchor); each tile's triangles numbered into them.
    __builtin_memset(slotOf, 0xFF, sizeof(slotOf));
    slotOf[0] = 0;
    if (sAnyPending) {
        resolve_slots(0, 1); // The billboard's anchor
    }
    sRunVerts[0] = g.verts[0];
    fog = mat0->fog;
    g.geometryMode = fog ? (geometry | G_FOG) : (geometry & ~G_FOG);
    ws = walk_step(WS_SPR_CORNERS);
    tris = 0;
    for (i = 0; i < (s32) n; i++) {
        u32 w0 = dl[i * 2 + 1].words.w0;
        s32 numVerts = (s32) ((w0 >> 16) & 0xFF), count = (s32) dl[i * 2 + 1].words.w1, q;
        const Triangle *tt = (const Triangle *) seg_addr(dl[i * 2].words.w1);
        if (numVerts > 0) {
            s32 made;
            if (numVerts > MAX_VERTICES - 1 || next + numVerts > MAX_VERTICES) {
                walk_step(ws);
                g.geometryMode = geometry;
                return FALSE; // (Nothing drawn yet: the slots' anchor resolved and corners made only)
            }
            made = load_vertices_core(sRunVerts, &g.verts[0], (const Vertex *) seg_addr(dl[i * 2].words.w0),
                                      numVerts, next, g.matrices[g.curMatrix], fog, TRUE, &f);
            flatBits |= f;
            for (k = 0; k < made; k++) {
                slotOf[1 + k] = (u8) (next + k);
            }
            next += made;
            slotsEnd = 1 + numVerts > slotsEnd ? 1 + numVerts : slotsEnd;
        }
        for (q = 0; q < count; q++) {
            Triangle *r = &sRunTris[tris];
            *r = tt[q];
            for (k = 1; k <= 3; k++) {
                u8 vi = r->verticesArray[k];
                if (vi < MAX_VERTICES) {
                    if (slotOf[vi] == 0xFF) {
                        walk_step(ws);
                        g.geometryMode = geometry;
                        return FALSE; // A slot no load of this run filled: the tile by tile draw reads the old one
                    }
                    r->verticesArray[k] = slotOf[vi];
                }
            }
            sRunTriTile[tris++] = (u8) i;
        }
    }
    walk_step(ws);
    if (sAnyPending) {
        forget_slots(1, slotsEnd); // As each tile's own draw does (native_sprite_free): its loads replace the slots'
    }
    if (breakIt) {
        sRunAxes[3].offset -= 1.0f / ATLAS_SIZE; // Rule K6: the second tile's v a texel off
    }
    // One draw: the first tile's state with the page, the colour folded once (spr_batch_begin)
    ws = walk_step(WS_SPR_TRIS);
    g.tiles[0] = mat0->tiles[0];
    g.tiles[1] = mat0->tiles[1];
    st0.textures[0] = page;
    sTriState = st0;
    sTriStateValid = TRUE;
    sPresetAxes = sRunAxes; // (Read as four axes, the first two tiles'; draw_triangles_impl takes each tile's own)
    spr_batch_begin(TRUE);
    sSprPinned = FALSE; // (The page is in the state already)
    sSprCheckOn = FALSE; // (DKR_SPRITE_BATCH_CHECK checks tile by tile draws; the run has its own check)
    draw_run_triangles(sRunVerts, (s32) flatBits, sRunTris, tris);
    spr_batch_end();
    walk_step(ws);
    sPresetAxes = NULL;
    sTabLoadNoted = FALSE;
    sSprValid = FALSE; // (sSprVerts doesn't hold the run's corners)
    g.vertexIndex = 0;
    g.tiles[0] = t0;
    g.tiles[1] = t1;
    g.geometryMode = geometry;
    sTriStateValid = FALSE;
    sRunStats[0]++;
    sRunStats[1] += n;
    sNDrawStats[0] += n;
    return TRUE;
}

/* DKR_SPRITE_RUN_CHECK: the run drawn tile by tile, its corners kept and taken back out of the batch, then as one;
 * the two compared triangle by triangle. Returns whether the run was drawn as one (else it was drawn tile by tile). */
static NOINLINE COLD s32 sprite_run_checked(const Gfx *dl, u32 n) {
    static GfxVertex oldV[RUN_TRIS * 3];
    s32 oldCount, i, k, wrong = 0, breakIt = FALSE;
    u32 flushes;
    flush_batch();
    flushes = sCpuFlushes;
    sprite_run_tiles(dl, n);
    oldCount = sBatchCount;
    if (sCpuFlushes != flushes || oldCount > RUN_TRIS) {
        sRunStats[5]++; // (A tile flushed the batch: nothing to compare; the tiles are drawn)
        return FALSE;
    }
    for (i = 0; i < oldCount * 3; i++) {
        oldV[i] = sBatchVerts[sBatchIndices[i]];
    }
    sBatchCount = 0; // The tile by tile corners taken back out
    sBatchVertices = 0;
    if (sSpriteRunCheck == 2 && n >= 2 && sRunBreakEpoch != plat_checks_epoch()) {
        breakIt = TRUE;
    }
    if (!sprite_run_draw(dl, n, breakIt)) {
        sprite_run_tiles(dl, n); // (Not a run: drawn tile by tile again, as without the check)
        return FALSE;
    }
    if (breakIt) {
        sRunBreakEpoch = plat_checks_epoch();
    }
    if (sCpuFlushes != flushes || sBatchCount != oldCount) {
        wrong = sCpuFlushes == flushes;
    } else {
        for (i = 0; i < oldCount * 3 && !wrong; i++) {
            const GfxVertex *a = &oldV[i], *b = &sBatchVerts[sBatchIndices[i]];
            float du = a->u0 - b->u0, dv = a->v0 - b->v0;
            u32 ca, cb;
            __builtin_memcpy(&ca, &a->r, 4);
            __builtin_memcpy(&cb, &b->r, 4);
            k = a->x != b->x || a->y != b->y || a->z != b->z || a->w != b->w || ca != cb || du > 1e-6f ||
                du < -1e-6f || dv > 1e-6f || dv < -1e-6f;
            wrong |= k;
        }
    }
    sRunStats[3]++;
    sRunStats[4] += (unsigned long) wrong;
    plat_check_report("sprite run", wrong); /* the race's checks_run / checks_wrong (CSV "chk" cells) */
    if (wrong && sRunShown < 5 && !breakIt) {
        sRunShown++;
        plat_log("sprite run check: a %s run of %u tiles differs from its tiles drawn one by one, frame %d",
                 sDrawKind == PORT_DRAW_EFFECTS ? "effects" : "objects", (unsigned) n, (int) sFrameCount);
    }
    return TRUE;
}

/* PORT_SPRITE_TAG | n and its 2n words. Returns the words used. */
static NOINLINE HOT s32 native_sprite_run(const Gfx *dl, s32 remaining, u32 n) {
    s32 words = (s32) n * 2;
    if (words > remaining) {
        return remaining; // (Bad data)
    }
    if (n == 0) {
        return 0;
    }
    if (UNLIKELY(sSpriteRunCheck) && sSpriteRunOn && n >= 2) { // (One tile is never a run: nothing to check)
        if (!sprite_run_checked(dl, n)) {
            sRunStats[2]++;
        }
    } else if (!sSpriteRunOn || !sprite_run_draw(dl, n, FALSE)) {
        sprite_run_tiles(dl, n);
        sRunStats[2]++;
    }
    return words;
}

/* The sprite run's log line, every 600 frames while it is on. */
static COLD void sprite_run_log(void) {
    unsigned long plan[3];
    port_sprite_plan_take(plan);
    plat_log("sprite run: %lu runs as one (%lu tiles), %lu tile by tile; frame plans: %lu hits, %lu parsed, %lu sent "
             "as runs; checks %lu, wrong %lu, skipped %lu",
             sRunStats[0], sRunStats[1], sRunStats[2], plan[0], plan[1], plan[2], sRunStats[3], sRunStats[4],
             sRunStats[5]);
    __builtin_memset(sRunStats, 0, sizeof(sRunStats));
}

static NOINLINE void texture_rectangle(u32 w0, u32 w1, s32 flip);

/* A texture rectangle at dl in either form (G_TEXRECT and two G_RDPHALF words, or the three native words), as the
 * rectangle's two words and its s/t and step words for texture_rectangle. FALSE if dl holds no rectangle. */
static inline s32 read_rect(const Gfx *dl, u32 *w0, u32 *w1, u32 *half1, u32 *half2, s32 *flip) {
    u32 a0 = dl[0].words.w0, op = a0 >> 24;
    if (op == (u8) G_TEXRECT || op == (u8) G_TEXRECTFLIP) {
        *w0 = a0;
        *w1 = dl[0].words.w1;
        *half1 = dl[1].words.w1;
        *half2 = dl[2].words.w1;
        *flip = op == (u8) G_TEXRECTFLIP;
        return TRUE;
    }
#ifdef PORT_NATIVE_OPS
    if (op == (u8) G_NOOP && (a0 & NOP_MARK) && ((a0 >> 19) & 15) == NOP_EXT && ((a0 >> 15) & 15) == NOPX_TEXRECT) {
        u32 b1 = dl[0].words.w1, b2 = dl[1].words.w1, d1 = dl[1].words.w0 & 0x7FFF, d2 = dl[2].words.w0 & 0x7FFF;
        u32 dsdx = ((b1 & 255) << 8) | (b2 & 255), dtdy = ((d2 & 1) << 15) | d1;
        *w0 = ((b2 >> 20) & 0xFFF) << 12 | ((b2 >> 8) & 0xFFF);
        *w1 = ((a0 >> 11) & 7) << 24 | ((b1 >> 20) & 0xFFF) << 12 | ((b1 >> 8) & 0xFFF);
        *half1 = dl[2].words.w1;
        *half2 = dsdx << 16 | dtdy;
        *flip = (a0 >> 14) & 1;
        return TRUE;
    }
#endif
    return FALSE;
}

/* A rectangle recorded after PORT_NRECT_TAG | material: the game's G_TEXRECT and its two G_RDPHALF words, drawn with
 * the material's texture and tiles in place of a texture load. Returns the words used. */
static NOINLINE HOT s32 native_rect(const Gfx *dl, u32 id) {
    NMat *mat = &sNMats[id & (NMAT_MAX - 1)];
    u32 w0, w1, half1, half2;
    s32 k, flip;
    if (!read_rect(dl, &w0, &w1, &half1, &half2, &flip)) {
        return 0;
    }
    g.rdpHalf1 = half1;
    g.rdpHalf2 = half2;
    if (!mat->valid) {
        gPortNMatBad[id & (NMAT_MAX - 1)] = 1;
        sNDrawStats[2]++;
        return 3;
    }
    if (!nmat_textures_ok(mat)) { // P61 W2
        mat->valid = FALSE;
        NMAT_KART_MOVED(id);
        gPortNMatBad[id & (NMAT_MAX - 1)] = 1;
        sNDrawStats[2]++;
        return 3;
    }
    sRectOverride = TRUE;
    // The texture with the filter the other mode sets now, which need not be the one it had when the material was
    // captured (a scaled rectangle may be drawn bilinear where the same texture was first drawn point sampled; the
    // two share one decoded GPU copy, see texture_with_filter).
    for (k = 0; k < 2; k++) {
        sRectTex[k] = mat->state.textures[k] != NULL ? texture_with_filter(&sTexCache[mat->texEntry[k]], tex_filter())
                                                     : NULL;
    }
    sRectTiles[0] = mat->tiles[0];
    sRectTiles[1] = mat->tiles[1];
    sTriStateValid = FALSE;
    texture_rectangle(w0, w1, flip);
    sRectOverride = FALSE;
    sNDrawStats[0]++;
    return 3;
}

/* The box of a mesh's vertices, for box_off_screen. */
static COLD void native_mesh_box(NativeMesh *mesh, const Vertex *vtx, s32 numVerts) {
    s32 i, k;
    for (k = 0; k < 3; k++) {
        mesh->boxMin[k] = 0x7FFF;
        mesh->boxMax[k] = -0x8000;
    }
    for (i = 0; i < numVerts; i++) {
        const s16 *c = &vtx[i].x;
        for (k = 0; k < 3; k++) {
            mesh->boxMin[k] = c[k] < mesh->boxMin[k] ? c[k] : mesh->boxMin[k];
            mesh->boxMax[k] = c[k] > mesh->boxMax[k] ? c[k] : mesh->boxMax[k];
        }
    }
    mesh->boxSrc = vtx;
    mesh->boxLoads = gPortLevelLoads;
}

/* DKR_BOX_CHECK=1 (PC): a remembered track box is checked against its vertices each frame. */
static COLD void box_check(NativeMesh *mesh, const Vertex *vtx, s32 numVerts) {
    s16 mn[3], mx[3];
    __builtin_memcpy(mn, mesh->boxMin, sizeof(mn));
    __builtin_memcpy(mx, mesh->boxMax, sizeof(mx));
    native_mesh_box(mesh, vtx, numVerts);
    if (__builtin_memcmp(mn, mesh->boxMin, sizeof(mn)) != 0 || __builtin_memcmp(mx, mesh->boxMax, sizeof(mx)) != 0) {
        plat_log("box check: track batch %p moved (%d %d %d / %d %d %d -> %d %d %d / %d %d %d)", (const void *) vtx,
                 mn[0], mn[1], mn[2], mx[0], mx[1], mx[2], mesh->boxMin[0], mesh->boxMin[1], mesh->boxMin[2],
                 mesh->boxMax[0], mesh->boxMax[1], mesh->boxMax[2]);
    }
}

/* TRUE if the box's eight corners, through matrix m, all lie past the same edge of the screen (vertex_outcode). */
static s32 box_off_screen(const s16 *bmin, const s16 *bmax, float (*m)[4]) {
    Viewport vp;
    RspVertex c;
    u32 all = 0x1F;
    s32 i;
    viewport_init(&vp);
    for (i = 0; i < 8 && all != 0; i++) {
        float x = (i & 1) ? bmax[0] : bmin[0], y = (i & 2) ? bmax[1] : bmin[1], z = (i & 4) ? bmax[2] : bmin[2];
        c.x = x * m[0][0] + y * m[1][0] + z * m[2][0] + m[3][0];
        c.y = x * m[0][1] + y * m[1][1] + z * m[2][1] + m[3][1];
        c.w = x * m[0][3] + y * m[1][3] + z * m[2][3] + m[3][3];
        all &= vertex_outcode(&c, &vp);
    }
    return all != 0;
}

/* The batch recorded after the tag at dl[-1]; returns the words of data used. */
/* Whether a batch made anew each frame can take the native path: not when a matrix it loads
 * with is orthographic (the HUD's, menus', fades': drawn flat on the screen, which only the slots know). */
static inline s32 native_dynamic_ok(s32 start, s32 numVerts, s32 cur) {
    float(*m)[4] = g.matrices[start == numVerts ? cur : (start > 0 ? cur : 2)];
    float(*m2)[4] = g.matrices[2];
    if (m[0][3] == 0.0f && m[1][3] == 0.0f && m[2][3] == 0.0f) {
        return FALSE;
    }
    if (start != numVerts && m2[0][3] == 0.0f && m2[1][3] == 0.0f && m2[2][3] == 0.0f) {
        return FALSE;
    }
    return TRUE;
}

/*
 * A native draw's inputs, queued for the backend thread (DKR_NATIVE_REMOTE, see sRemote): what native_record's
 * vertex maths and corner loop read, copied, since the walk goes on (its tables, the game's vertices) while the
 * backend works. Followed by cornerUv[numCorners], the vertices[total] (the game's, or with NP_DONE the walk's
 * finished ones), triCorners[count * 3], cornerVertex[numCorners] and each triangle's BACKFACE_DRAW flag[count].
 * A draw whose order matters (NP_ORDERED: blended, decals) goes into the backend's own batch (sEngBatch), as the
 * walk's would have, held open across such draws and closed (drawn) by any other record (gfx_split_set_hooks).
 */
enum {
    NP_FOG = 1, NP_LIGHT = 2, NP_CULL = 4, NP_REJECT = 8, NP_SCREEN = 16, NP_FAST_OUTCODE = 32, NP_VFP = 64,
    NP_ZERO_TEX1 = 128, NP_AXIS_FAST = 256, NP_ORDERED = 512, NP_DONE = 1024, NP_SHARED = 2048
};
typedef struct NativePiece {
    GfxDrawState state;
    float m[2][4][4];
    Viewport vp;
    TexAxis axes[4]; // u0, v0, u1, v1
    float fogMul, fogOffset, keepSign, light[4];
    u16 total, count, numCorners, split; // split: the vertices of the first load, when there are two
    u16 flags;
    u8 numLoads, frontCull, kind, pad[3];
    // NP_SHARED: the mesh's own tables, which stay as they are until the backend is done
    // (native_unshare); otherwise copies follow the vertices.
    const u32 *cornerUv;
    const u16 *triCorners;
    const u8 *cornerVertex, *backface;
} NativePiece;

#define NP_ALIGN(n) (((n) + 7u) & ~7u)
static RspVertex sEngVerts[MAX_VERTICES];
static u8 sEngOut[MAX_VERTICES];
static float sEngSx[MAX_VERTICES], sEngSy[MAX_VERTICES];
static u16 sEngCornerIndex[NATIVE_MAX_CORNERS];
static u32 sEngCornerStamp[NATIVE_MAX_CORNERS];
static u32 sEngStamp;
static volatile u32 sEngTris[PROF_KINDS], sEngRejected, sEngRejectedTris; // Totals; the walk takes what is new
static u32 sEngTrisTaken[PROF_KINDS], sEngRejectedTaken, sEngRejectedTrisTaken;
/* The backend's batch for ordered native draws, as the walk's sBatch* for them. */
static GfxDrawState sEngBatchState;
static s32 sEngBatchCount, sEngBatchVertices;
static u32 sEngBatchGeneration;
static GfxVertex sEngBatchVerts[MAX_BATCH_VERTICES];
static u16 sEngBatchIndices[MAX_BATCH_TRIANGLES * 3];

/* Draws the backend's batch, as flush_cpu_batch would have drawn the walk's (the buckets first). */
static void eng_close(void) {
    if (sEngBatchCount > 0) {
        if (sEngPending) {
            opaque_flush_now();
        }
        gfxb_draw_indexed(&sEngBatchState, sEngBatchVerts, sEngBatchVertices, sEngBatchIndices, sEngBatchCount);
        sEngBatchCount = 0;
        sEngBatchVertices = 0;
        sEngBatchGeneration++;
    }
}

/* batch_triangle's for the backend's batch. */
static u16 *eng_batch_triangle(const GfxDrawState *state) {
    if (sEngBatchCount > 0 && (sEngBatchCount + 1 > MAX_BATCH_TRIANGLES || sEngBatchVertices + 3 > MAX_BATCH_VERTICES ||
                               !draw_states_equal(state, &sEngBatchState))) {
        eng_close();
    }
    if (sEngBatchCount == 0) {
        sEngBatchState = *state;
    }
    return &sEngBatchIndices[sEngBatchCount++ * 3];
}

/* native_record's work from its vertex maths on, on the backend thread: the same sums in the same order. */
static NOINLINE PLAT_HOT void native_piece_run(void *payload) {
    const NativePiece *np = (const NativePiece *) payload;
    const u8 *at = (const u8 *) payload + NP_ALIGN(sizeof(NativePiece));
    u32 flags = np->flags, stamp, generation = 0;
    s32 total = np->total, count = np->count, i, k, l, directTris = 0, ordered = (flags & NP_ORDERED) != 0;
    const u32 *cornerUv = (const u32 *) at;
    const u8 *vertBytes = at + np->numCorners * 4u;
    const u16 *triCorners =
        (const u16 *) (vertBytes + (u32) total * ((flags & NP_DONE) ? sizeof(RspVertex) : sizeof(Vertex)));
    const u8 *cornerVertex = (const u8 *) (triCorners + count * 3);
    const u8 *triFlags = cornerVertex + np->numCorners;
    if (flags & NP_SHARED) {
        vertBytes = at;
        cornerUv = np->cornerUv;
        triCorners = np->triCorners;
        cornerVertex = np->cornerVertex;
        triFlags = np->backface;
    }
    const RspVertex *V = (flags & NP_DONE) ? (const RspVertex *) vertBytes : sEngVerts;
    GfxDrawState state = np->state;
    const Viewport vp = np->vp;
    const TexAxis u0 = np->axes[0], v0 = np->axes[1], u1 = np->axes[2], v1 = np->axes[3];
    s32 tex0 = state.textures[0] != NULL, tex1 = state.textures[1] != NULL, axisFast = (flags & NP_AXIS_FAST) != 0;
    s32 zeroTex1 = (flags & NP_ZERO_TEX1) != 0, screenOnce = (flags & NP_SCREEN) != 0, reject = (flags & NP_REJECT) != 0;
    s32 cpuCull = (flags & NP_CULL) != 0;
    float su0 = u0.scale, ou0 = u0.offset, sv0 = v0.scale, ov0 = v0.offset, keepSign = np->keepSign;
    u8 batchedKey = 0xFF, frontCull = np->frontCull;
    GfxVertex *vbase = NULL;
    s32 *vcount = NULL;
    OpaqueBucket *bucket = NULL;

    if (!(flags & NP_DONE)) {
        const Vertex *src = (const Vertex *) vertBytes;
        for (l = 0; l < np->numLoads; l++) {
            s32 first = l == 0 ? 0 : np->split, c = np->numLoads == 1 ? total : (l == 0 ? np->split : total - np->split);
            RspVertex *verts = &sEngVerts[first];
            const Vertex *in = src + first;
#ifdef HAVE_VFP_VECTORS
            if (flags & NP_VFP) {
                transform_vertices_vfp(in, c, verts, (float(*)[4]) np->m[l]);
            } else
#endif
            {
                transform_vertices(in, c, verts, (float(*)[4]) np->m[l]);
            }
            for (k = 0; k < c; k++) {
                u32 rgba;
                __builtin_memcpy(&rgba, &in[k].r, 4);
                if (UNLIKELY(flags & NP_LIGHT)) {
                    u8 *cc = (u8 *) &rgba;
                    cc[0] = cc[1] = cc[2] = gfx_light_shade(in[k].r, in[k].g, in[k].b, np->light);
                }
                if (flags & NP_FOG) {
                    rgba = (rgba & 0x00FFFFFFu) | ((u32) fog_factor(&verts[k], np->fogMul, np->fogOffset) << 24);
                }
                verts[k].rgba = rgba;
            }
        }
    }
    if (reject) {
        // vertex_outcode's (keeping the screen x and y for the corners)
        u32 all = 0x1F;
        s32 fast = (flags & NP_FAST_OUTCODE) != 0;
        for (i = 0; i < total; i++) {
            const RspVertex *v = &V[i];
            float w = v->w, x = v->x * vp.scaleX + w * vp.transX, y = v->y * vp.scaleY + w * vp.transY;
            u32 oc = fast ? float_sign(w - x) | (float_sign(x + w) << 1) | (float_sign(w - y) << 2) |
                                (float_sign(y + w) << 3) | ((float_sign(1e-3f - w) ^ 1u) << 4)
                          : (x > w ? 1u : 0u) | (x < -w ? 2u : 0u) | (y > w ? 4u : 0u) | (y < -w ? 8u : 0u) |
                                (w <= 1e-3f ? 16u : 0u);
            if (screenOnce) {
                sEngSx[i] = x;
                sEngSy[i] = y;
            }
            sEngOut[i] = (u8) oc;
            all &= oc;
        }
        if (all != 0) {
            sEngRejected++;
            sEngRejectedTris += (u32) count;
            return;
        }
    }
    if (ordered) {
        // native_record's OPAQUE_FLUSH for a draw whose order matters; its triangles join the batch
        if (sEngPending) {
            opaque_flush_now();
        }
        vbase = sEngBatchVerts;
        vcount = &sEngBatchVertices;
        generation = sEngBatchGeneration;
    } else {
        eng_close(); // native_record's flush_batch
    }
    stamp = ++sEngStamp;
    for (i = 0; i < count; i++) {
        const u16 *tc = &triCorners[i * 3];
        u8 batchKey;
        u16 *out;
        if (reject && (sEngOut[cornerVertex[tc[0]]] & sEngOut[cornerVertex[tc[1]]] & sEngOut[cornerVertex[tc[2]]]) != 0) {
            sEngRejectedTris++;
            continue;
        }
        state.cullMode = triFlags[i] ? 0 : frontCull;
        if (cpuCull && state.cullMode != 0) {
            s32 face = face_test(&V[cornerVertex[tc[0]]], &V[cornerVertex[tc[1]]],
                                   &V[cornerVertex[tc[2]]], keepSign);
            if (face == FACE_AWAY) {
                continue;
            }
            if (face == FACE_FRONT) {
                state.cullMode = 0;
            }
        }
        batchKey = state.cullMode;
        if (ordered) {
            if (batchKey == batchedKey && sEngBatchCount > 0 && sEngBatchCount < MAX_BATCH_TRIANGLES &&
                sEngBatchVertices + 3 <= MAX_BATCH_VERTICES) {
                out = &sEngBatchIndices[sEngBatchCount++ * 3];
            } else {
                out = eng_batch_triangle(&state);
                batchedKey = batchKey;
                if (sEngBatchGeneration != generation) {
                    generation = sEngBatchGeneration;
                    stamp = ++sEngStamp;
                }
            }
        } else {
            if (batchKey != batchedKey || bucket->numTris >= MAX_BATCH_TRIANGLES ||
                bucket->numVerts + 3 > MAX_BATCH_VERTICES) {
                if (batchKey != batchedKey) {
                    bucket = opaque_bucket_find(&state);
                    batchedKey = batchKey;
                }
                if (bucket->numTris >= MAX_BATCH_TRIANGLES || bucket->numVerts + 3 > MAX_BATCH_VERTICES) {
                    opaque_draw(bucket);
                }
                if (bucket->numTris == 0) {
                    sEngStats[0]++;
                }
                vbase = bucket->verts;
                vcount = &bucket->numVerts;
                stamp = ++sEngStamp;
                ENG_PENDING = TRUE;
            }
            out = &bucket->indices[bucket->numTris++ * 3];
        }
        directTris++;
        for (k = 0; k < 3; k++) {
            u32 cn = tc[k];
            const RspVertex *in;
            GfxVertex *v;
            TexCoords uv;
            u16 index;
            if (sEngCornerStamp[cn] == stamp) {
                out[k] = sEngCornerIndex[cn];
                continue;
            }
            index = (u16) (*vcount)++;
            sEngCornerStamp[cn] = stamp;
            sEngCornerIndex[cn] = index;
            out[k] = index;
            v = &vbase[index];
            in = &V[cornerVertex[cn]];
            if (screenOnce) {
                v->x = sEngSx[cornerVertex[cn]];
                v->y = sEngSy[cornerVertex[cn]];
            } else {
                v->x = in->x * vp.scaleX + in->w * vp.transX;
                v->y = in->y * vp.scaleY + in->w * vp.transY;
            }
            v->z = in->z;
            v->w = in->w;
            __builtin_memcpy(&v->r, &in->rgba, 4);
            uv.texCoords = cornerUv[cn];
            if (axisFast) {
                v->u0 = (float) uv.u * su0 - ou0;
                v->v0 = (float) uv.v * sv0 - ov0;
            } else if (tex0) {
                v->u0 = tex_axis_coord(&u0, uv.u);
                v->v0 = tex_axis_coord(&v0, uv.v);
            } else {
                v->u0 = v->v0 = 0.0f;
            }
            if (tex1) {
                v->u1 = tex_axis_coord(&u1, uv.u);
                v->v1 = tex_axis_coord(&v1, uv.v);
            } else if (zeroTex1) {
                v->u1 = v->v1 = 0.0f;
            }
        }
    }
    if (directTris > 0) {
        sEngTris[np->kind] += (u32) directTris;
    }
}

/* Whether a native draw whose order matters can go to the backend's batch: the walk's batch would have drawn it
 * without anything of its own (flush_cpu_batch: no trace or atlas page). */
static inline s32 ordered_remote_ok(const GfxDrawState *st) {
    return !opaque_sortable(st) && sDrawKind != PORT_DRAW_SKY && !REF_ACTIVE() && !UNLIKELY(sTracing) &&
           (st->textures[0] == NULL || !st->textures[0]->atlas);
}

#include "gx_fx.inc" // Graphics upgrades, round two: water and screen effects
#include "gx_big.inc" // The two big ones (P92): sun shadows, mirror water
#include "gfx_governor_rule.h"
#include "gfx_governor.inc" // P75 U3: the remote share and the frame governor (DKR_REMOTE_AUTO, DKR_NDSP_CORE 2)

/* Counts the backend's native draws' triangles and rejects with the walk's (the profiler's), a frame late. */
static void native_remote_take(void) {
    s32 k;
    u32 n;
    for (k = 0; k < PROF_KINDS; k++) {
        n = sEngTris[k];
        if (n != sEngTrisTaken[k]) {
            prof_count(PROF_TRIANGLES, n - sEngTrisTaken[k]);
            sMix.kinds[k].tris += n - sEngTrisTaken[k];
            sEngTrisTaken[k] = n;
        }
    }
    n = sEngRejected;
    sWalkRejected += n - sEngRejectedTaken;
    sEngRejectedTaken = n;
    n = sEngRejectedTris;
    sWalkRejectedTris += n - sEngRejectedTrisTaken;
    sEngRejectedTrisTaken = n;
}

/* The material's texture axes, as native_record works them out (and keeps them). */
static inline void nmat_axes(NMat *mat, const GfxDrawState *state, s32 textured, TexAxis ax[4]) {
    if (mat->axReady) {
        ax[0] = mat->axes[0], ax[1] = mat->axes[1], ax[2] = mat->axes[2], ax[3] = mat->axes[3];
        return;
    }
    if (state->textures[0] != NULL) {
        const GfxTexture *tex = state->textures[0];
        float shift = texel_centre_shift(tex);
        tex_axis_init(&ax[0], mat->tiles[0].shifts, mat->tiles[0].uls, tex->width, shift);
        tex_axis_init(&ax[1], mat->tiles[0].shiftt, mat->tiles[0].ult, tex->height, shift);
    }
    if (state->textures[1] != NULL) {
        const GfxTexture *tex = state->textures[1];
        float shift = texel_centre_shift(tex);
        tex_axis_init(&ax[2], mat->tiles[1].shifts, mat->tiles[1].uls, tex->width, shift);
        tex_axis_init(&ax[3], mat->tiles[1].shiftt, mat->tiles[1].ult, tex->height, shift);
    }
    if (textured) {
        mat->axes[0] = ax[0], mat->axes[1] = ax[1], mat->axes[2] = ax[2], mat->axes[3] = ax[3];
        mat->axReady = TRUE;
    }
}

/* Queues a native draw for the backend thread (see NativePiece). matrices: the loads' matrix numbers. done: the
 * walk's finished vertices (sNativeVerts) instead of the game's. */
static NOINLINE HOT void native_remote_send(const NMat *mat, const GfxDrawState *state, const TexAxis ax[4],
                                        const Vertex *vtx, s32 total, s32 count, const NativeMesh *mesh,
                                        s32 numLoads, s32 split, const s32 matrices[2], u8 frontCull, s32 ordered,
                                        s32 done) {
    u32 numCorners = mesh->numCorners, vertBytes = (u32) total * (done ? sizeof(RspVertex) : sizeof(Vertex));
    s32 share = !mesh->changes;
    u32 bytes = NP_ALIGN(sizeof(NativePiece)) + vertBytes +
                (share ? 0u : numCorners * 4u + (u32) count * 6u + numCorners + (u32) count);
    u8 *p = (u8 *) remote_begin(native_piece_run, bytes), *at;
    NativePiece *np = (NativePiece *) p;
    s32 i, tex0 = state->textures[0] != NULL;
    if (p == NULL) {
        return;
    }
    np->state = *state;
    if (!done) {
        for (i = 0; i < numLoads; i++) {
            __builtin_memcpy(np->m[i], g.matrices[matrices[i]], sizeof(np->m[i]));
        }
    }
    viewport_init(&np->vp);
    np->axes[0] = ax[0], np->axes[1] = ax[1], np->axes[2] = ax[2], np->axes[3] = ax[3];
    np->fogMul = g.fogMul;
    np->fogOffset = g.fogOffset;
    np->keepSign = (np->vp.scaleX * np->vp.scaleY < 0.0f) != (frontCull == 2) ? -1.0f : 1.0f;
    __builtin_memcpy(np->light, sLight, sizeof(np->light));
    np->total = (u16) total;
    np->count = (u16) count;
    np->numCorners = (u16) numCorners;
    np->split = (u16) split;
    np->numLoads = (u8) numLoads;
    np->frontCull = frontCull;
    np->kind = (u8) sDrawKind;
    // P60 C (DKR_FOG_SKIP): no fog factors where the combiner doesn't read them (done: the walk's vertices, finished)
    np->flags = (mat->fog && (done || fog_needed(mat->shadeAlpha, total)) ? NP_FOG : 0) | (sLightOn ? NP_LIGHT : 0) | (sCpuCull ? NP_CULL : 0) |
                NP_REJECT | NP_SCREEN | NP_FAST_OUTCODE | (!state->textures[1] && !sWalkLean ? NP_ZERO_TEX1 : 0) |
                (tex0 && !ax[0].divide && !ax[1].divide ? NP_AXIS_FAST : 0) | (ordered ? NP_ORDERED : 0) |
                (done ? NP_DONE : 0) | (share ? NP_SHARED : 0);
#ifdef HAVE_VFP_VECTORS
    np->flags |= sVfpVectors ? NP_VFP : 0;
#endif
    at = p + NP_ALIGN(sizeof(NativePiece));
    if (share) {
        ((NativeMesh *) mesh)->shared = sShareEpoch;
        sNativeShared = 1;
        np->cornerUv = mesh->cornerUv;
        np->triCorners = mesh->triCorners;
        np->cornerVertex = mesh->cornerVertex;
        np->backface = mesh->backface;
        __builtin_memcpy(at, done ? (const void *) sNativeVerts : (const void *) vtx, vertBytes);
        remote_end(p);
        sOpaquePending = TRUE;
        return;
    }
    __builtin_memcpy(at, mesh->cornerUv, numCorners * 4u);
    at += numCorners * 4u;
    __builtin_memcpy(at, done ? (const void *) sNativeVerts : (const void *) vtx, vertBytes);
    at += vertBytes;
    __builtin_memcpy(at, mesh->triCorners, (u32) count * 6u);
    at += (u32) count * 6u;
    __builtin_memcpy(at, mesh->cornerVertex, numCorners);
    at += numCorners;
    __builtin_memcpy(at, mesh->backface, (u32) count);
    remote_end(p);
    sOpaquePending = TRUE;
}

/*
 * Core balance plan 2b-B (DKR_NATIVE_GPU, 2026-11-17): a native draw of a kart (1) or of any object (2) handed to the
 * GPU's vertex maths (transform.v.pica, as P30 does for vertex-slot draws) instead of being transformed, tested and
 * clipped by a CPU core. The old P30/P31/P34 switches no longer reach these draws: since the native records, a model
 * is drawn here, never through the vertex slots. Each corner of the mesh tables becomes one model vertex (the game's
 * position and colour, the corner's texture coordinates), with the fog and the light as uniforms, and the triangles go
 * as one draw per culling mode. Only a draw with one vertex load (one matrix) whose box the backend takes
 * (gfxb_model_check: inside the guard band) goes this way; a box wholly outside is left out, as the CPU path would
 * drop it; anything else is left to the CPU path. Returns TRUE when the draw is done (drawn or left out).
 */
static GfxModelVertex sNGpuVerts[NATIVE_MAX_CORNERS];
static u16 sNGpuIndices[2][MAX_BATCH_TRIANGLES * 3];

/* A native GPU draw's state and params after its matrix (model_params_matrix): the material's state and texture
 * factors, the fog and the light (native_gpu_draw, native_gpu_run and its check). */
static inline __attribute__((always_inline)) void native_gpu_params(NMat *mat, s32 textured, GfxDrawState *state,
                                                                    GfxModelParams *params) {
    TexAxis ax[4];
    s32 k;
    nmat_state(mat, state, textured);
    state->flat = 0;
    for (k = 0; k < 4; k++) {
        params->texScale[k] = 0.0f;
        params->texOffset[k] = 0.0f;
    }
    if (state->textures[0] != NULL || state->textures[1] != NULL) {
        nmat_axes(mat, state, textured, ax);
        for (k = 0; k < 2; k++) {
            if (state->textures[k] != NULL) {
                tex_axis_factors(&ax[k * 2], &params->texScale[k * 2], &params->texOffset[k * 2]);
                tex_axis_factors(&ax[k * 2 + 1], &params->texScale[k * 2 + 1], &params->texOffset[k * 2 + 1]);
            }
        }
    }
    params->fog = mat->fog != 0;
    params->fogMul = params->fog ? g.fogMul : 0;
    params->fogOffset = params->fog ? g.fogOffset : 0;
    params->pad[0] = sLightOn ? 1 : 0;
    params->pad[1] = params->pad[2] = 0;
    if (sLightOn) {
        __builtin_memcpy(params->light, sLight, sizeof(params->light));
    } else {
        params->light[0] = params->light[1] = params->light[2] = params->light[3] = 0.0f;
    }
}

/* One corner of a native mesh as a model vertex: the game's position and colour, the corner's texture coordinates. */
static inline __attribute__((always_inline)) void native_gpu_corner(GfxModelVertex *v, const Vertex *src, u32 uvWord) {
    TexCoords uv;
    uv.texCoords = uvWord;
    v->x = src->x;
    v->y = src->y;
    v->z = src->z;
    v->one = 1;
    v->u = uv.u;
    v->v = uv.v;
    v->r = src->r;
    v->g = src->g;
    v->b = src->b;
    v->a = src->a;
}

/*
 * DKR_GPU_LEFTOVERS_CHECK (P79 L4, test builds): each leftover drawn by the GPU has its corners made the CPU path's
 * way too (transform_vertices with the walk's matrix, then the screen mapping and fog_factor the record path uses) and
 * compared with what the GPU's maths give for them (gfx_model_to_vertex, what the backend's shader works out): the
 * position within a part in a thousand of w (the two round differently), the colour exactly and the fog factor within
 * 1. Rule K6: =2 puts one corner's red one off once in each race (plat_checks_epoch), which must be reported.
 */
static u32 sGpuLeftBreakEpoch = ~0u;
static u32 sGpuLeftShown;

static NOINLINE COLD void gpu_leftover_check(const GfxModelParams *params, const Vertex *vtx, const NativeMesh *mesh,
                                              s32 matrix) {
    Viewport vp;
    s32 i, wrong = 0;
    const char *what = NULL;
    viewport_init(&vp);
    for (i = 0; i < (s32) mesh->numCorners; i++) {
        const Vertex *src = &vtx[mesh->cornerVertex[i]];
        RspVertex cpu;
        GfxVertex gpu;
        float sx, sy, tol;
        GfxModelVertex mv = sNGpuVerts[i];
        if (sGpuLeftoversCheck == 2 && sGpuLeftBreakEpoch != plat_checks_epoch()) {
            sGpuLeftBreakEpoch = plat_checks_epoch();
            mv.r ^= 1; // Rule K6: broken on purpose
        }
        transform_vertices(src, 1, &cpu, g.matrices[matrix]);
        sx = cpu.x * vp.scaleX + cpu.w * vp.transX;
        sy = cpu.y * vp.scaleY + cpu.w * vp.transY;
        gfx_model_to_vertex(&gpu, &mv, params);
        tol = 1e-3f * (cpu.w < 0.0f ? -cpu.w : cpu.w) + 1e-3f;
        if (__builtin_fabsf(gpu.x - sx) > tol || __builtin_fabsf(gpu.y - sy) > tol ||
            __builtin_fabsf(gpu.z - cpu.z) > tol || __builtin_fabsf(gpu.w - cpu.w) > tol) {
            wrong = 1, what = "position";
        }
        if (!params->pad[0] && (gpu.r != src->r || gpu.g != src->g || gpu.b != src->b)) {
            wrong = 1, what = "colour";
        }
        if (params->fog) {
            s32 f = fog_factor(&cpu, params->fogMul, params->fogOffset);
            if (f - (s32) gpu.a > 1 || (s32) gpu.a - f > 1) {
                wrong = 1, what = "fog";
            }
        } else if (gpu.a != src->a) {
            wrong = 1, what = "alpha";
        }
    }
    sGpuLeftChecks[0]++;
    sGpuLeftChecks[1] += (u32) wrong;
    plat_check_report("gpu leftovers", wrong); /* the race's checks_run / checks_wrong (CSV "chk" cells) */
    if (wrong && sGpuLeftShown < 5) {
        sGpuLeftShown++;
        plat_log("gpu leftovers check: a %s draw's corners differ from the CPU path's (%s), frame %d",
                 sDrawKind == PORT_DRAW_SKY ? "sky" : sDrawKind == PORT_DRAW_SEE_THROUGH ? "see-through"
                 : sDrawKind == PORT_DRAW_EFFECTS ? "effects" : "shadow", what, (int) sFrameCount);
    }
}

/* P79 L4: the DKR_GPU_LEFTOVERS bit (0-3) a record of this kind falls under, or -1 */
static inline s32 gpu_leftover_bit(s32 dynamic) {
    s32 b = sDrawKind == PORT_DRAW_SKY && !dynamic ? 0
          : !dynamic ? -1
          : sDrawKind == PORT_DRAW_SEE_THROUGH ? 1 : sDrawKind == PORT_DRAW_EFFECTS ? 2 : sDrawKind == PORT_DRAW_SHADOWS ? 3 : -1;
    return (b >= 0 && ((sGpuLeftovers >> b) & 1)) ? b : -1;
}

static NOINLINE s32 native_fx_join(NMat *mat, s32 textured, const Vertex *vtx, s32 total, s32 count,
                                   const NativeMesh *mesh, s32 matrix, u8 frontCull);

static NOINLINE s32 native_gpu_draw(NMat *mat, s32 textured, const Vertex *vtx, s32 total, s32 count,
                                    const NativeMesh *mesh, s32 matrix, u8 frontCull) {
    GfxDrawState state;
    GfxModelParams params;
    s16 boxMin[3], boxMax[3];
    s32 i, k, verdict, n[2] = { 0, 0 };
    u32 numCorners = mesh->numCorners, ws;

    if (UNLIKELY(sFxJoin) && sDrawKind == PORT_DRAW_EFFECTS) {
        // P93 (DKR_FX_JOIN): an effects record reaches here only as a leftover (DKR_GPU_LEFTOVERS bit 2). Asked here,
        // not by the caller: that is one of the hot stretch's functions (hot_size).
        return native_fx_join(mat, textured, vtx, total, count, mesh, matrix, frontCull);
    }
    if (numCorners > NATIVE_MAX_CORNERS || count > MAX_BATCH_TRIANGLES || total <= 0) {
        return FALSE;
    }
    ws = walk_step(WS_KART_SETUP);
    boxMin[0] = boxMax[0] = vtx[0].x;
    boxMin[1] = boxMax[1] = vtx[0].y;
    boxMin[2] = boxMax[2] = vtx[0].z;
    for (i = 1; i < total; i++) {
        s16 c[3] = { vtx[i].x, vtx[i].y, vtx[i].z };
        for (k = 0; k < 3; k++) {
            boxMin[k] = c[k] < boxMin[k] ? c[k] : boxMin[k];
            boxMax[k] = c[k] > boxMax[k] ? c[k] : boxMax[k];
        }
    }
    model_params_matrix(g.matrices[matrix], &params);
    verdict = gfxb_model_check(params.mtx, boxMin, boxMax);
#ifdef PORT_KART_KIT_COUNT
    if (sDrawKind == PORT_DRAW_RACERS && verdict != GFX_MODEL_GPU) {
        port_kkc_walk_record(&g.matrices[matrix][0][0], verdict == GFX_MODEL_HIDDEN ? 1 : 2, NULL, 0, 0);
    }
#endif
    if (verdict == GFX_MODEL_HIDDEN) {
        sNGpuStats[1]++;
        walk_step(ws);
        return TRUE;
    }
    if (verdict != GFX_MODEL_GPU) {
        sNGpuStats[2]++;
        walk_step(ws);
        return FALSE;
    }
    native_gpu_params(mat, textured, &state, &params);
    walk_step(WS_KART_LOOPS);
    for (i = 0; i < (s32) numCorners; i++) {
        native_gpu_corner(&sNGpuVerts[i], &vtx[mesh->cornerVertex[i]], mesh->cornerUv[i]);
    }
    for (i = 0; i < count; i++) {
        s32 group = mesh->backface[i] ? 0 : 1;
        u16 *out = &sNGpuIndices[group][n[group] * 3];
        out[0] = mesh->triCorners[i * 3];
        out[1] = mesh->triCorners[i * 3 + 1];
        out[2] = mesh->triCorners[i * 3 + 2];
        n[group]++;
    }
    walk_step(WS_KART_QUEUE);
#ifdef PORT_KART_KIT_COUNT
    if (sDrawKind == PORT_DRAW_RACERS) {
        port_kkc_walk_record(&g.matrices[matrix][0][0], 0, mat, (n[0] > 0) | ((n[1] > 0) << 1), count);
    }
#endif
    if (sBatchCount > 0 || sModelCount > 0 || sMeshPartCount > 0) {
        flush_batch(); // What the CPU path left waiting came first
    }
    if (!opaque_sortable(&state) || sDrawKind == PORT_DRAW_SKY) {
        // Its order matters: after the held opaque draws, as the CPU path would be (the sky never joins them, P79 L4)
        OPAQUE_FLUSH();
    }
    if (UNLIKELY(sGpuLeftoversCheck) && sDrawKind != PORT_DRAW_RACERS && sDrawKind != PORT_DRAW_OBJECTS) {
        gpu_leftover_check(&params, vtx, mesh, matrix);
    }
    for (k = 0; k < 2; k++) {
        if (n[k] > 0) {
            state.cullMode = k == 0 ? 0 : frontCull;
            gfx_split_draw_model(&state, &params, sNGpuVerts, (int) numCorners, sNGpuIndices[k], n[k]);
            prof_count(PROF_TRIANGLES, n[k]);
            prof_count(PROF_DRAWS, 1);
            sMix.kinds[sDrawKind].draws++;
            sMix.kinds[sDrawKind].tris += (unsigned long) n[k];
        }
    }
    sNGpuStats[0]++;
    sTriStateValid = FALSE;
    walk_step(ws);
    return TRUE;
}

/*
 * P93 (DKR_FX_JOIN, default 0; needs DKR_GPU_LEFTOVERS bit 2): the effect records the GPU draws (line and point
 * particles, about 13 a frame on Whale Bay, each a draw of its own of 6 triangles) go into the walk's waiting model
 * batch instead, which the next record of the same state and matrix joins: neighbours share one draw. Anything else
 * drawn flushes the batch first, as it does for the model path's, so the order is the game's.
 * Two records of one texture mostly differ in the prim colour alone (a line's fading alpha, a point's brightness).
 * Where the material's alpha is texel0 * shade * prim and nothing else reads prim or the shade's alpha (fx_fold_ok),
 * prim's alpha is multiplied into each corner's and prim goes in as white, so such records join too. The product is
 * rounded once here and once by the combiner instead of twice by the combiner: a pixel's alpha can be 1 off (only where
 * prim's alpha is not 255).
 * DKR_FX_JOIN_CHECK (test builds): each record's triangles as they stand in the batch are compared with the corners
 * native_gpu_draw would have sent, the batch's state and matrix with native_gpu_params', and a folded corner's alpha
 * with the unfolded one times prim's (within 1). Rule K6: =2 leaves one corner's alpha unfolded once in each race,
 * which must be reported.
 */
static u32 sFxJoinBreakEpoch = ~0u;
static u32 sFxJoinShown;

static inline s32 fx_fold_ok(const GfxDrawState *st, const NMat *mat) {
    const GfxCombiner *c = &st->combiner;
    s32 i;
    if (c->numCycles != 2 || mat->fog || st->fogEnabled || st->alphaTest) {
        return FALSE; // (fog: the shade's alpha is the fog factor, not the corner's)
    }
    if (c->alpha[0].a != GFX_CC_TEXEL0 || c->alpha[0].b != GFX_CC_ZERO || c->alpha[0].c != GFX_CC_SHADE ||
        c->alpha[0].d != GFX_CC_ZERO || c->alpha[1].a != GFX_CC_COMBINED || c->alpha[1].b != GFX_CC_ZERO ||
        c->alpha[1].c != GFX_CC_PRIM || c->alpha[1].d != GFX_CC_ZERO) {
        return FALSE;
    }
    for (i = 0; i < 2; i++) {
        const unsigned char in[4] = { c->rgb[i].a, c->rgb[i].b, c->rgb[i].c, c->rgb[i].d };
        s32 k;
        for (k = 0; k < 4; k++) {
            if (in[k] == GFX_CC_PRIM || in[k] == GFX_CC_PRIM_ALPHA || in[k] == GFX_CC_SHADE_ALPHA ||
                in[k] == GFX_CC_COMBINED_ALPHA) {
                return FALSE;
            }
        }
    }
    return TRUE;
}

static inline u8 fx_fold_alpha(u32 a, u32 primA) {
    return (u8) ((a * primA * 2 + 255) / 510);
}

static NOINLINE COLD void fx_join_check(NMat *mat, s32 textured, const Vertex *vtx, const NativeMesh *mesh, s32 count,
                                        s32 matrix, s32 group, s32 base, s32 first, u8 frontCull) {
    GfxDrawState refState;
    GfxModelParams refParams;
    s32 t, c, at = 0, wrong = 0, fold;
    u32 primA;
    const char *what = NULL;
    model_params_matrix(g.matrices[matrix], &refParams);
    native_gpu_params(mat, textured, &refState, &refParams);
    fold = fx_fold_ok(&refState, mat);
    primA = refState.prim[3];
    if (fold) {
        refState.prim[0] = refState.prim[1] = refState.prim[2] = refState.prim[3] = 255;
    }
    refState.cullMode = group == 0 ? 0 : frontCull;
    if (__builtin_memcmp(&refState, &sModelState, sizeof(refState)) != 0 ||
        __builtin_memcmp(&refParams, &sModelParams, sizeof(refParams)) != 0) {
        wrong = 1, what = "state";
    }
    for (t = 0; t < count; t++) {
        const u16 *idx;
        if ((mesh->backface[t] ? 0 : 1) != group) {
            continue;
        }
        idx = &sModelIndices[(first + at) * 3];
        at++;
        for (c = 0; c < 3; c++) {
            u32 corner = mesh->triCorners[t * 3 + c];
            GfxModelVertex ref;
            const GfxModelVertex *got = &sModelVerts[idx[c]];
            native_gpu_corner(&ref, &vtx[mesh->cornerVertex[corner]], mesh->cornerUv[corner]);
            if ((s32) idx[c] != base + (s32) corner || (s32) idx[c] >= sModelVertices) {
                wrong = 1, what = "index";
                break;
            }
            if (fold) {
                // The corner's alpha times prim's, against the folded corner's (times white): within 1
                s32 was = ((s32) ref.a * (s32) primA + 127) / 255, is = got->a;
                if (is - was > 1 || was - is > 1) {
                    wrong = 1, what = "folded alpha";
                }
                ref.a = got->a;
            }
            if (__builtin_memcmp(&ref, got, sizeof(ref)) != 0) {
                wrong = 1, what = what != NULL ? what : "corner";
            }
        }
    }
    if (first + at != sModelCount) {
        wrong = 1, what = "count";
    }
    sFxJoinStats[3]++;
    sFxJoinStats[4] += (u32) wrong;
    plat_check_report("fx join", wrong); /* the race's checks_run / checks_wrong (CSV "chk" cells) */
    if (wrong && sFxJoinShown < 5) {
        sFxJoinShown++;
        plat_log("fx join check: a joined record's triangles (group %d of %d) differ from the ones drawn by themselves "
                 "(%s), frame %d", (int) group, (int) count, what, (int) sFrameCount);
    }
}

static NOINLINE s32 native_fx_join(NMat *mat, s32 textured, const Vertex *vtx, s32 total, s32 count,
                                   const NativeMesh *mesh, s32 matrix, u8 frontCull) {
    GfxDrawState state;
    GfxModelParams params;
    s16 boxMin[3], boxMax[3];
    s32 i, k, verdict, n[2] = { 0, 0 }, first, base = -1, fold;
    u32 numCorners = mesh->numCorners, ws, primA;

    if (numCorners > NATIVE_MAX_CORNERS || count > MAX_BATCH_TRIANGLES || (s32) numCorners > MAX_BATCH_VERTICES ||
        total <= 0) {
        return FALSE;
    }
    ws = walk_step(WS_KART_SETUP);
    boxMin[0] = boxMax[0] = vtx[0].x;
    boxMin[1] = boxMax[1] = vtx[0].y;
    boxMin[2] = boxMax[2] = vtx[0].z;
    for (i = 1; i < total; i++) {
        s16 c[3] = { vtx[i].x, vtx[i].y, vtx[i].z };
        for (k = 0; k < 3; k++) {
            boxMin[k] = c[k] < boxMin[k] ? c[k] : boxMin[k];
            boxMax[k] = c[k] > boxMax[k] ? c[k] : boxMax[k];
        }
    }
    model_params_matrix(g.matrices[matrix], &params);
    verdict = gfxb_model_check(params.mtx, boxMin, boxMax);
    if (verdict == GFX_MODEL_HIDDEN) {
        sNGpuStats[1]++;
        walk_step(ws);
        return TRUE;
    }
    if (verdict != GFX_MODEL_GPU) {
        sNGpuStats[2]++;
        walk_step(ws);
        return FALSE;
    }
    native_gpu_params(mat, textured, &state, &params);
    fold = fx_fold_ok(&state, mat);
    primA = state.prim[3];
    if (fold) {
        state.prim[0] = state.prim[1] = state.prim[2] = state.prim[3] = 255;
        sFxJoinStats[2]++;
    }
    walk_step(WS_KART_LOOPS);
    for (i = 0; i < (s32) numCorners; i++) {
        native_gpu_corner(&sNGpuVerts[i], &vtx[mesh->cornerVertex[i]], mesh->cornerUv[i]);
    }
    for (i = 0; i < count; i++) {
        n[mesh->backface[i] ? 0 : 1]++;
    }
    walk_step(WS_KART_QUEUE);
    if (sBatchCount > 0 || sMeshPartCount > 0) {
        flush_batch(); // What the CPU path left waiting came first
    }
    if (UNLIKELY(sGpuLeftoversCheck)) {
        gpu_leftover_check(&params, vtx, mesh, matrix);
    }
    for (k = 0; k < 2; k++) {
        // The uncull group, then the culled one, as native_gpu_draw sends them: each joins the waiting batch when
        // that is of its state and matrix and has the room, and starts one otherwise.
        u16 *out;
        if (n[k] == 0) {
            continue;
        }
        state.cullMode = k == 0 ? 0 : frontCull;
        if (sModelCount > 0 &&
            (sModelCount + n[k] > MAX_BATCH_TRIANGLES || sModelVertices + (s32) numCorners > MAX_BATCH_VERTICES ||
             !draw_states_equal(&state, &sModelState) ||
             __builtin_memcmp(&params, &sModelParams, sizeof(params)) != 0)) {
            flush_model_batch();
            base = -1;
        }
        if (sModelCount == 0) {
            sModelState = state;
            sModelParams = params;
            sFxJoinStats[1]++;
            base = -1;
        }
        if (base < 0) {
            // The record's corners, once for each batch it has triangles in
            GfxModelVertex *v = &sModelVerts[sModelVertices];
            base = sModelVertices;
            __builtin_memcpy(v, sNGpuVerts, numCorners * sizeof(GfxModelVertex));
            if (fold && primA != 255) {
                for (i = 0; i < (s32) numCorners; i++) {
                    v[i].a = fx_fold_alpha(v[i].a, primA);
                }
                if (PLAT_DEBUG_TOOLS && sFxJoinCheck == 2 && sFxJoinBreakEpoch != plat_checks_epoch() &&
                    sNGpuVerts[0].a >= 8 && primA < 224) {
                    sFxJoinBreakEpoch = plat_checks_epoch();
                    v[0].a = sNGpuVerts[0].a; // Rule K6's break: one corner's alpha left unfolded, once a race
                }
            }
            sModelVertices += (s32) numCorners;
        }
        first = sModelCount;
        out = &sModelIndices[sModelCount * 3];
        for (i = 0; i < count; i++) {
            if ((mesh->backface[i] ? 0 : 1) == k) {
                out[0] = (u16) (base + mesh->triCorners[i * 3]);
                out[1] = (u16) (base + mesh->triCorners[i * 3 + 1]);
                out[2] = (u16) (base + mesh->triCorners[i * 3 + 2]);
                out += 3;
            }
        }
        sModelCount += n[k];
        sFxJoinOpen = TRUE;
        if (UNLIKELY(sFxJoinCheck)) {
            fx_join_check(mat, textured, vtx, mesh, count, matrix, k, base, first, frontCull);
        }
    }
    sFxJoinStats[0]++;
    sNGpuStats[0]++;
    sBatchGeneration++;
    sTriStateValid = FALSE;
    walk_step(ws);
    return TRUE;
}

/*
 * P68 step 5 (DKR_KART_MTX2, default 0): a kart batch of two vertex loads (render_mesh's vertOverride: vertices
 * 0..start-1 with the object's matrix, start..total-1 with matrix index 2, the racer's head turned apart from the body)
 * drawn by the GPU with transform2.v.pica (GFX_MODEL_PROG_MTX2) instead of the CPU path: each corner's `one` says which
 * load (1 or 2) its vertex came from, and the second matrix goes ahead of the draw as a queued call
 * (gfxb_model_mtx2_call). About 6 a frame. Each load's box is checked with its own matrix: both inside the guard band
 * or wholly off the screen, else left to the CPU path. Declined while the vertices are lit on the GPU (the light is in
 * the first load's space) and on 60 Hz picture frames (interp.v.pica has no second matrix).
 * DKR_KART_MTX2_CHECK (test builds, rule K6): every corner made again from its own load's matrix (the way a one-load
 * draw would make it, gfx_model_to_vertex) and compared with what the picked matrix gives; =2 puts one corner on the
 * other matrix once, which must be reported.
 */
static s32 sKartMtx2BreakArmed = TRUE;
static u32 sKartMtx2Shown;

static NOINLINE COLD void kart_mtx2_check(const GfxModelParams *params, float (*mtx2)[4], const Vertex *vtx,
                                          s32 start, const NativeMesh *mesh, const GfxModelVertex *verts) {
    GfxModelParams first = *params, second = *params;
    GfxVertex a, b;
    s32 i, wrong = 0;
    __builtin_memcpy(second.mtx, mtx2, sizeof(second.mtx));
    for (i = 0; i < (s32) mesh->numCorners; i++) {
        s32 slot = mesh->cornerVertex[i];
        GfxModelVertex ref;
        native_gpu_corner(&ref, &vtx[slot], mesh->cornerUv[i]);
        gfx_model_to_vertex(&a, &ref, slot < start ? &first : &second);
        gfx_model_to_vertex(&b, &verts[i], verts[i].one == 2 ? &second : &first);
        wrong |= __builtin_memcmp(&a, &b, sizeof(a)) != 0 || (verts[i].one != 1 && verts[i].one != 2);
    }
    sKartMtx2Stats[4]++;
    sKartMtx2Stats[5] += (u32) wrong;
    plat_check_report("kart two matrices", wrong); /* the race's checks_run / checks_wrong (CSV "chk" cells) */
    if (wrong && sKartMtx2Shown < 5) {
        sKartMtx2Shown++;
        plat_log("kart two-matrix check: a draw (%d corners, loads split at vertex %d) differs from its corners made "
                 "with their own load's matrix", (int) mesh->numCorners, (int) start);
    }
}

static NOINLINE s32 native_gpu_draw2(NMat *mat, s32 textured, const Vertex *vtx, s32 total, s32 start, s32 count,
                                     const NativeMesh *mesh, s32 matrix0, s32 matrix1, u8 frontCull) {
    GfxDrawState state;
    GfxModelParams params, second;
    s16 boxMin[2][3], boxMax[2][3];
    s32 i, k, n[2] = { 0, 0 }, verdict[2], seen[2] = { 0, 0 };
    u32 numCorners = mesh->numCorners;
    float *m2;

    if (numCorners > NATIVE_MAX_CORNERS || count > MAX_BATCH_TRIANGLES || start <= 0 || start >= total) {
        return FALSE;
    }
    if (sLightOn || sIkeyOne || !gfxb_model_mtx2_ok()) {
        sKartMtx2Stats[3]++;
        return FALSE;
    }
    for (i = 0; i < total; i++) {
        s32 l = i >= start;
        s16 c[3] = { vtx[i].x, vtx[i].y, vtx[i].z };
        if (!seen[l]) {
            seen[l] = 1;
            for (k = 0; k < 3; k++) {
                boxMin[l][k] = boxMax[l][k] = c[k];
            }
        }
        for (k = 0; k < 3; k++) {
            boxMin[l][k] = c[k] < boxMin[l][k] ? c[k] : boxMin[l][k];
            boxMax[l][k] = c[k] > boxMax[l][k] ? c[k] : boxMax[l][k];
        }
    }
    model_params_matrix(g.matrices[matrix0], &params);
    model_params_matrix(g.matrices[matrix1], &second);
    verdict[0] = gfxb_model_check(params.mtx, boxMin[0], boxMax[0]);
    verdict[1] = gfxb_model_check(second.mtx, boxMin[1], boxMax[1]);
#ifdef PORT_KART_KIT_COUNT
    if ((verdict[0] == GFX_MODEL_HIDDEN && verdict[1] == GFX_MODEL_HIDDEN) || verdict[0] == GFX_MODEL_CPU ||
        verdict[1] == GFX_MODEL_CPU) {
        port_kkc_walk_record(&g.matrices[matrix0][0][0], verdict[0] == GFX_MODEL_HIDDEN && verdict[1] == GFX_MODEL_HIDDEN ? 1 : 2,
                             NULL, 0, 0);
    }
#endif
    if (verdict[0] == GFX_MODEL_CPU || verdict[1] == GFX_MODEL_CPU) {
        sKartMtx2Stats[2]++;
        return FALSE;
    }
    if (verdict[0] == GFX_MODEL_HIDDEN && verdict[1] == GFX_MODEL_HIDDEN) {
        sKartMtx2Stats[1]++;
        sNGpuStats[1]++;
        return TRUE;
    }
    native_gpu_params(mat, textured, &state, &params);
    params.pad[1] = GFX_MODEL_PROG_MTX2;
    for (i = 0; i < (s32) numCorners; i++) {
        native_gpu_corner(&sNGpuVerts[i], &vtx[mesh->cornerVertex[i]], mesh->cornerUv[i]);
        sNGpuVerts[i].one = mesh->cornerVertex[i] < start ? 1 : 2;
    }
    if (PLAT_DEBUG_TOOLS && sKartMtx2Check == 2 && sKartMtx2BreakArmed) {
        sKartMtx2BreakArmed = FALSE; // Rule K6's break: one corner on the other load's matrix, once
        sNGpuVerts[0].one = (s16) (3 - sNGpuVerts[0].one);
    }
    if (UNLIKELY(sKartMtx2Check)) {
        kart_mtx2_check(&params, second.mtx, vtx, start, mesh, sNGpuVerts);
    }
    for (i = 0; i < count; i++) {
        s32 group = mesh->backface[i] ? 0 : 1;
        u16 *out = &sNGpuIndices[group][n[group] * 3];
        out[0] = mesh->triCorners[i * 3];
        out[1] = mesh->triCorners[i * 3 + 1];
        out[2] = mesh->triCorners[i * 3 + 2];
        n[group]++;
    }
#ifdef PORT_KART_KIT_COUNT
    port_kkc_walk_record(&g.matrices[matrix0][0][0], 0, mat, (n[0] > 0) | ((n[1] > 0) << 1), count);
#endif
    if (sBatchCount > 0 || sModelCount > 0 || sMeshPartCount > 0) {
        flush_batch(); // What the CPU path left waiting came first
    }
    if (!opaque_sortable(&state)) {
        OPAQUE_FLUSH(); // Its order matters: after the held opaque draws, as the CPU path would be
    }
    m2 = (float *) remote_begin(gfxb_model_mtx2_call, sizeof(float) * 16);
    if (m2 == NULL) {
        sKartMtx2Stats[3]++;
        return FALSE;
    }
    __builtin_memcpy(m2, second.mtx, sizeof(float) * 16);
    remote_end(m2);
    for (k = 0; k < 2; k++) {
        if (n[k] > 0) {
            state.cullMode = k == 0 ? 0 : frontCull;
            gfx_split_draw_model(&state, &params, sNGpuVerts, (int) numCorners, sNGpuIndices[k], n[k]);
            prof_count(PROF_TRIANGLES, n[k]);
            prof_count(PROF_DRAWS, 1);
            sMix.kinds[sDrawKind].draws++;
            sMix.kinds[sDrawKind].tris += (unsigned long) n[k];
        }
    }
    sKartMtx2Stats[0]++;
    sNGpuStats[0]++;
    sTriStateValid = FALSE;
    return TRUE;
}

/*
 * P68 (DKR_KART_BATCH, default 0; proposals/3ds-kart-draw-batching-plan.md): the GPU-maths draws above, batched on
 * the CPU side. A kart's batches of one texture follow one another as records with the same material and matrix
 * (the game splits a texture's triangles into batches of up to 32 vertices), and each cost a draw: the box, the
 * matrix check, the state and params, a split ring record with its header, and a backend draw with its uniforms.
 *  - Bit 1: the records that follow this one with the same material (no command between them, so the same matrix,
 *    draw kind, light and fog) and one vertex load are drawn with it as one model draw: one box over all of them, one
 *    check, state and params, the corners of each in turn and each cull group's triangles in record order. Only for
 *    opaque, depth-tested states, whose order inside the group doesn't change the picture.
 *  - Bit 2: slim records. Each mesh's index lists for the two cull groups are made once (kart_gpu_idx) and copied
 *    with the corner base added; the corners and indices are written straight into the split ring's record
 *    (gfx_split_model2_begin, OP_MODEL2: both cull groups in one record, the vertices once); and the matrix, fog and
 *    light are queued once a kart (the record carries only the texture factors when they are the last record's).
 * Returns the commands used (2, plus 3 for each record merged), or 0 to leave the record to native_gpu_draw.
 */
#define KART_RUN_MAX 8
static NOINLINE COLD void kart_count(u32 road, const Vertex *vtx, s32 total, s32 count, const NativeMesh *mesh);
typedef struct KartRec {
    const Vertex *vtx;
    NativeMesh *mesh;
    s32 total, count;
} KartRec;
static const Gfx *sKartSkipStart, *sKartSkipEnd; // A run whose box went past the guard band: its records go one by one
static u32 sKartSkipFrame;                        // (in that frame)
static u32 sKartCheckRuns, sKartCheckWrong, sKartCheckShown, sKartCheckLogFrame;
static s32 sKartBreakArmed = TRUE; // DKR_KART_BATCH_CHECK 2 and 4 break once

/* P68 bit 2: the mesh's corner triples, cull group 0's (BACKFACE_DRAW: no culling) then 1's, made once for its tables
 * (native_build clears gpuOk). FALSE when the pool is out of room (the lists are then made each draw). */
static NOINLINE COLD s32 kart_gpu_idx(NativeMesh *e) {
    u32 i, group, n;
    u16 *out;
    if (e->gpuIdx == NULL) {
        e->gpuIdx = (u16 *) native_alloc((u32) e->capTris * 3u * sizeof(u16));
        if (e->gpuIdx == NULL) {
            return FALSE;
        }
    }
    out = e->gpuIdx;
    for (group = 0; group < 2; group++) {
        n = 0;
        for (i = 0; i < e->numTris; i++) {
            if ((e->backface[i] ? 0u : 1u) == group) {
                out[0] = e->triCorners[i * 3];
                out[1] = e->triCorners[i * 3 + 1];
                out[2] = e->triCorners[i * 3 + 2];
                out += 3;
                n++;
            }
        }
        e->gpuN[group] = (u16) n;
    }
    e->gpuOk = 1;
    return TRUE;
}

/* Whether native_find can't forget every mesh making tables for count triangles (which would leave the run's meshes
 * pointing at emptied entries): the table and the pool have room for the most it could take. */
static inline s32 native_find_room(s32 count) {
    return sNativePool != NULL && sNativeMeshCount + 1 < NATIVE_TABLE_LIMIT &&
           sNativePoolUsed + (u32) count * (sizeof(Triangle) + 40u) + 64u <= NATIVE_POOL_LIMIT;
}

/*
 * P68 step 4 (DKR_KART_RESIDENT, default 0): kart pieces kept on the GPU. About 40% of the GPU-maths kart batches
 * (host, the 4 bench tracks) have vertices that haven't changed for 4 frames or more: the parts the animation doesn't
 * move, unlit by a changing light. Each is drawn from a mesh kept in the GPU's memory (gfxb_mesh_create: its corners
 * and both cull groups' index lists, made once), with this frame's matrix, texture factors, fog and light: no box loop,
 * no corner repack, no index copy and no vertices through the split ring (one OP_MESHES record of parts for a run).
 *  - A mesh (its tables, NativeMesh) gets a slot here the first time it is drawn this way: a copy of the game's
 *    vertices it was drawn from (the shadow) with their box, and how many frames in a row they were the same.
 *  - Each draw compares the vertices with the shadow (the same reads as the box loop). Different: the shadow is
 *    taken again and a kept mesh is freed (gfx_split_mesh_free: in order, and only once the GPU is done with it).
 *    The same for KART_RES_AFTER frames: the record is drawn the usual way once more, and its corners (just written)
 *    are kept as a GPU mesh (at most KART_RES_MAKES a frame). From then on, drawn from the mesh.
 *  - The tables changing (native_build, native_uv_update: resGen) or being forgotten (native_forget_all) drops it.
 * A run (DKR_KART_BATCH bit 1) only merges records that are all kept or all not, so the triangle order is the same.
 */
#define KART_RES_SLOTS 512
#define KART_RES_AFTER 4
#define KART_RES_MAKES 8
#define KART_RES_POOL (160 * 1024)

typedef struct KartRes {
    NativeMesh *owner; // NULL: free
    Vertex *shadow;    // The game's vertices last seen (cap of them)
    void *gpu;         // The kept mesh, or NULL
    u32 frame;         // The frame the streak last went up in
    u16 cap, numCorners;
    u16 checkCorners, checkIdxCap; // Room in checkVerts and checkIdx
    u8 total, streak, gen, pad;
    u16 n[2];          // The kept mesh's triangles in each cull group
    s16 boxMin[3], boxMax[3];
    GfxModelVertex *checkVerts; // DKR_KART_RESIDENT_CHECK: the kept corners and lists as made (pool), or NULL
    u16 *checkIdx;
    const Vertex *stampVtx; // P72 A: the last record's vertex buffer and stamp (0: none), and the frame it came
    u32 seen;
    u32 stampSince;         // The frame its stamp (or buffer) last changed
    u16 stamp;
    u8 lookKept, lookMake;  // kart_res_look's last decision, for the record (lookRec) it was made for in lookFrame
    const Gfx *lookRec;
    u32 lookFrame;
} KartRes;

static KartRes sKartRes[KART_RES_SLOTS];
static u32 sKartResMakeFrame, sKartResMakes, sKartResLevel;
static s32 sKartResBreakArmed = TRUE; // DKR_KART_RESIDENT_CHECK 2 and 3 break once
static u32 sKartResCheckShown;

static void kart_res_drop_all(void) {
    u32 i;
    for (i = 0; i < sKartResUsed; i++) {
        KartRes *s = &sKartRes[i];
        if (s->gpu != NULL) {
            gfx_split_mesh_free(s->gpu);
        }
        if (s->owner != NULL && s->owner->resSlot == i + 1) {
            s->owner->resSlot = 0;
        }
    }
    if (sKartResUsed != 0) {
        __builtin_memset(sKartRes, 0, sizeof(sKartRes[0]) * sKartResUsed);
    }
    sKartResUsed = 0;
    sKartResPoolUsed = 0;
}

static void *kart_res_alloc(u32 bytes) {
    void *p;
    bytes = (bytes + 7) & ~7u;
    if (sKartResPool == NULL) {
        sKartResPool = (u8 *) plat_malloc(KART_RES_POOL);
        if (sKartResPool == NULL) {
            return NULL;
        }
    }
    if (sKartResPoolUsed + bytes > KART_RES_POOL) {
        return NULL;
    }
    p = sKartResPool + sKartResPoolUsed;
    sKartResPoolUsed += bytes;
    return p;
}

static inline void kart_res_free_gpu(KartRes *s) {
    if (s->gpu != NULL) {
        gfx_split_mesh_free(s->gpu);
        s->gpu = NULL;
        sKartResStats[2]++;
    }
}

/* The shadow taken again from vtx, with its box. FALSE when there is no room for it. */
static COLD NOINLINE s32 kart_res_reshadow(KartRes *s, const Vertex *vtx, s32 total) {
    s32 i, k;
    if (total > s->cap) {
        Vertex *p = (Vertex *) kart_res_alloc((u32) total * sizeof(Vertex));
        if (p == NULL) {
            s->total = 0; // Never the same as a record's: tried again at each draw, counted as no slot
            sKartResStats[3]++;
            return FALSE;
        }
        s->shadow = p;
        s->cap = (u16) total;
    }
    __builtin_memcpy(s->shadow, vtx, (u32) total * sizeof(Vertex));
    s->total = (u8) total;
    s->boxMin[0] = s->boxMax[0] = vtx[0].x;
    s->boxMin[1] = s->boxMax[1] = vtx[0].y;
    s->boxMin[2] = s->boxMax[2] = vtx[0].z;
    for (i = 1; i < total; i++) {
        s16 c[3] = { vtx[i].x, vtx[i].y, vtx[i].z };
        for (k = 0; k < 3; k++) {
            s->boxMin[k] = c[k] < s->boxMin[k] ? c[k] : s->boxMin[k];
            s->boxMax[k] = c[k] > s->boxMax[k] ? c[k] : s->boxMax[k];
        }
    }
    return TRUE;
}

/*
 * The record's slot, its vertices compared with the shadow. Returns the slot when the record is drawn from its kept
 * mesh, else NULL; *make is set to the slot when the record, drawn the usual way, should have its corners kept
 * (kart_res_make), else NULL.
 */
/* P72 A's log line (with the kept pieces' one): the shares of racer records and triangles by what the stamp did. The
 * host count's numbers (proposals/3ds-racer-rdp-cost-p72.md section 6 A: stop line under 30% of racer triangles hit).
 */
static COLD NOINLINE void kart_stamp_log(void) {
    u32 recs = 0, tris = 0, k;
    for (k = 0; k < KST_KINDS; k++) {
        recs += sKartStampRecs[k];
        tris += sKartStampTris[k];
    }
    if (recs != 0) {
        double r = 100.0 / recs, t = tris ? 100.0 / tris : 0.0;
        plat_log("kart stamps (DKR_KART_STAMP): %u records, %u tris: stamped unchanged and kept %.1f%% / %.1f%% of tris, "
                 "stamped unchanged, kept now %.1f%% / %.1f%%, new stamp same vertices %.1f%% / %.1f%%, changed "
                 "%.1f%% / %.1f%%, no stamp %.1f%% / %.1f%%",
                 (unsigned) recs, (unsigned) tris, sKartStampRecs[KST_HIT] * r, sKartStampTris[KST_HIT] * t,
                 sKartStampRecs[KST_KEEP] * r, sKartStampTris[KST_KEEP] * t, sKartStampRecs[KST_SAME] * r,
                 sKartStampTris[KST_SAME] * t, sKartStampRecs[KST_CHANGED] * r, sKartStampTris[KST_CHANGED] * t,
                 sKartStampRecs[KST_NONE] * r, sKartStampTris[KST_NONE] * t);
    }
    if (sKartStampCheck) {
        plat_log("kart stamp check: %lu stamped records compared, %lu wrong%s (%lu rewritten by the game since their "
                 "record, %lu in no buffer the game listed)", (unsigned long) sKartStampChecks,
                 (unsigned long) sKartStampWrong, sKartStampCheck == 2 ? " (broken on purpose)" : "",
                 (unsigned long) sKartStampLate, (unsigned long) sKartStampUnknown);
    }
    __builtin_memset(sKartStampRecs, 0, sizeof(sKartStampRecs));
    __builtin_memset(sKartStampTris, 0, sizeof(sKartStampTris));
}

/*
 * P72 A, DKR_KART_STAMP_CHECK (test builds, rule K6): a record taken as unchanged by its stamp has its vertices compared
 * with the shadow anyway; any difference is a writer the game doesn't stamp (or a stamp mix-up). 2 is broken on
 * purpose: one changed record is taken as stamped unchanged, once.
 */
static NOINLINE COLD void kart_stamp_check(const KartRes *s, const Vertex *vtx, s32 total, u32 stamp, s32 planted) {
    s32 wrong = __builtin_memcmp(s->shadow, vtx, (u32) total * sizeof(Vertex)) != 0;
    u32 latest = wrong && !planted ? port_kart_stamp_latest(vtx) : stamp;
    if (latest == 0) {
        sKartStampUnknown++; // A buffer the game's table doesn't have (full): reported, never taken as late
    } else if (latest != stamp) {
        // The game has written (and stamped) the buffer again since it made this record: the walk reads the newer
        // vertices, the record's are the older ones it was drawn with. Not a missed writer.
        sKartStampLate++;
        return;
    }
    sKartStampChecks++;
    sKartStampWrong += (u32) wrong;
    plat_check_report("kart stamp", wrong); /* the race's checks_run / checks_wrong (CSV "chk" cells) */
    if (wrong && sKartStampCheckShown < 5) {
        sKartStampCheckShown++;
        plat_log("kart stamp check: a record stamped unchanged (stamp %u, %d vertices) has changed vertices%s",
                 (unsigned) stamp, (int) total, sKartStampCheck == 2 ? " (broken on purpose, DKR_KART_STAMP_CHECK=2)" : "");
    }
}

/* P72 A: a stamped piece is kept after this many unchanged frames (DKR_KART_STAMP 1) */
#define KART_STAMP_AFTER 2
/* DKR_KART_STAMP 2 makes many more meshes (an AI kart's moving pieces every other frame): its own cap a frame */
#define KART_STAMP_MAKES 32

/* The record, drawn the usual way, has its corners kept (kart_res_make) if this frame has room for another mesh */
static inline void kart_res_make_ok(KartRes *s, KartRes **make) {
    if (sKartResMakeFrame != (u32) sFrameCount) {
        sKartResMakeFrame = (u32) sFrameCount;
        sKartResMakes = 0;
    }
    if (sKartResMakes < (sKartStamp == 2 ? KART_STAMP_MAKES : KART_RES_MAKES)) {
        *make = s;
    }
}

static NOINLINE KartRes *kart_res_look_body(NativeMesh *m, const Vertex *vtx, s32 total, s32 count, u32 stamp,
                                            KartRes **make);

/*
 * The record's slot decision (kart_res_look_body), once a record: a run that ends at a record whose kept-ness differs
 * (native_gpu_run) hands it on to be drawn on its own, and looking at it again would count it twice and, under
 * DKR_KART_STAMP 2, drop the mesh the first look asked for (the second would see its stamp unchanged and no mesh).
 */
static inline KartRes *kart_res_look(NativeMesh *m, const Vertex *vtx, s32 total, s32 count, u32 stamp,
                                     const Gfx *rec, KartRes **make) {
    KartRes *s = m->resSlot != 0 && m->resSlot <= sKartResUsed ? &sKartRes[m->resSlot - 1] : NULL, *r;
    if (s != NULL && s->owner == m && s->lookRec == rec && s->lookFrame == (u32) sFrameCount &&
        sKartResLevel == gPortLevelLoads) {
        *make = s->lookMake ? s : NULL;
        return s->lookKept && s->gpu != NULL ? s : NULL;
    }
    r = kart_res_look_body(m, vtx, total, count, stamp, make);
    s = m->resSlot != 0 && m->resSlot <= sKartResUsed ? &sKartRes[m->resSlot - 1] : NULL;
    if (s != NULL && s->owner == m) {
        s->lookRec = rec;
        s->lookFrame = (u32) sFrameCount;
        s->lookKept = r != NULL;
        s->lookMake = *make != NULL;
    }
    return r;
}

static NOINLINE KartRes *kart_res_look_body(NativeMesh *m, const Vertex *vtx, s32 total, s32 count, u32 stamp,
                                            KartRes **make) {
    KartRes *s;
    s32 same = FALSE, kind;
    u32 interval = 0;
    *make = NULL;
    if (UNLIKELY(sKartResLevel != gPortLevelLoads)) {
        kart_res_drop_all(); // Another level: its karts' slots start again (else old levels' fill the table)
        sKartResLevel = gPortLevelLoads;
    }
    if (total <= 0 || total > MAX_VERTICES) {
        return NULL;
    }
    s = m->resSlot != 0 ? &sKartRes[m->resSlot - 1] : NULL;
    if (s == NULL || s->owner != m) {
        if (sKartResUsed >= KART_RES_SLOTS) {
            sKartResStats[3]++;
            return NULL;
        }
        s = &sKartRes[sKartResUsed++];
        __builtin_memset(s, 0, sizeof(*s));
        s->owner = m;
        s->gen = m->resGen;
        m->resSlot = (u16) sKartResUsed;
        kart_res_reshadow(s, vtx, total);
        s->stamp = (u16) stamp, s->stampVtx = vtx, s->seen = (u32) sFrameCount;
        return NULL;
    }
    if (s->gen != m->resGen || s->total != (u8) total) {
        kart_res_free_gpu(s);
        s->gen = m->resGen;
        s->streak = 0;
        kart_res_reshadow(s, vtx, total);
        s->stamp = (u16) stamp, s->stampVtx = vtx, s->seen = (u32) sFrameCount;
        return NULL;
    }
    if (sKartStamp) {
        // P72 A: the same buffer with the same stamp as this slot's last record, seen within the last 2 frames (a
        // stamp has 13 bits: in so few frames it can't have come round), was not written since: unchanged by
        // construction, so its vertices aren't read. Anything else goes to the compare below, as before.
        same = stamp != 0 && stamp == s->stamp && vtx == s->stampVtx && (u32) sFrameCount - s->seen <= 2;
        s32 planted = FALSE;
        if (PLAT_DEBUG_TOOLS && sKartStampCheck == 2 && !same && sKartStampBreakEpoch != plat_checks_epoch() &&
            s->gpu != NULL &&
            stamp != 0 && __builtin_memcmp(s->shadow, vtx, (u32) total * sizeof(Vertex)) != 0) {
            sKartStampBreakEpoch = plat_checks_epoch(); // Rule K6's break: a changed record taken as stamped unchanged,
                                                         // once a race (run 80's fired in the countdown, uncounted)
            same = planted = TRUE;
        }
        if (!same) {
            // How long the last stamp held: 2 frames or more is a piece written every other frame (an AI kart's)
            interval = (u32) sFrameCount - s->stampSince;
            s->stampSince = (u32) sFrameCount;
        }
        s->stamp = (u16) stamp, s->stampVtx = vtx, s->seen = (u32) sFrameCount;
        kind = stamp == 0 ? KST_NONE : same ? (s->gpu != NULL ? KST_HIT : KST_KEEP) : KST_SAME; // (changed: below)
        if (same) {
            if (PLAT_DEBUG_TOOLS && UNLIKELY(sKartStampCheck)) {
                kart_stamp_check(s, vtx, total, stamp, planted);
            }
            sKartStampRecs[kind]++;
            sKartStampTris[kind] += (u32) count;
            if (s->frame != (u32) sFrameCount) {
                s->frame = (u32) sFrameCount;
                s->streak += s->streak < 255;
            }
            if (s->gpu != NULL) {
                return s; // (the box is the slot's, kept with the shadow)
            }
            // Kept after KART_STAMP_AFTER unchanged frames, not KART_RES_AFTER: the stamp is exact, where the compare
            // only sees values. Not after 1: an AI kart's moving pieces are unchanged on every other frame only, and a
            // mesh made then is dropped at the next write without being drawn (host, Whale Bay: 18% of racer tris).
            if (s->streak >= KART_STAMP_AFTER && kart_res_reshadow(s, vtx, total)) {
                // (The shadow taken again from the vertices the mesh is made of: the game may have written them since
                // the record, see kart_stamp_check, and the shadow must be the mesh's for the compare to stay sound)
                kart_res_make_ok(s, make);
            }
            return NULL;
        }
    } else {
        kind = KST_NONE;
    }
    if (__builtin_memcmp(s->shadow, vtx, (u32) total * sizeof(Vertex)) != 0) {
        if (sKartStamp) {
            sKartStampRecs[stamp != 0 ? KST_CHANGED : KST_NONE]++;
            sKartStampTris[stamp != 0 ? KST_CHANGED : KST_NONE] += (u32) count;
            if (sKartStamp == 2 && stamp != 0 && interval >= 2) {
                // DKR_KART_STAMP 2: a piece rewritten every other frame (an AI kart's) is kept as soon as it is drawn
                // with its new vertices, for the frame after, when its stamp says it is unchanged
                kart_res_free_gpu(s);
                s->streak = 0;
                if (kart_res_reshadow(s, vtx, total)) {
                    kart_res_make_ok(s, make);
                }
                return NULL;
            }
        }
        if (PLAT_DEBUG_TOOLS && sKartResidentCheck == 2 && s->gpu != NULL && sKartResBreakArmed) {
            sKartResBreakArmed = FALSE; // Rule K6's break (2): changed vertices taken as unchanged, once
            return s;
        }
        kart_res_free_gpu(s);
        s->streak = 0;
        kart_res_reshadow(s, vtx, total);
        return NULL;
    }
    if (sKartStamp) {
        sKartStampRecs[kind]++;
        sKartStampTris[kind] += (u32) count;
    }
    if (s->frame != (u32) sFrameCount) {
        s->frame = (u32) sFrameCount;
        s->streak += s->streak < 255;
    }
    if (s->gpu != NULL) {
        if (PLAT_DEBUG_TOOLS && sKartResidentCheck == 3 && sKartResBreakArmed && s->boxMax[0] > s->boxMin[0]) {
            sKartResBreakArmed = FALSE; // Rule K6's break (3): the kept box made too small, once
            s->boxMax[0] = s->boxMin[0];
        }
        return s;
    }
    if (s->streak >= KART_RES_AFTER) {
        if (sKartResMakeFrame != (u32) sFrameCount) {
            sKartResMakeFrame = (u32) sFrameCount;
            sKartResMakes = 0;
        }
        if (sKartResMakes < KART_RES_MAKES) {
            *make = s;
        }
    }
    return NULL;
}

/* The record's corners (just written at verts, numCorners of them) and its mesh's lists made once (gpuIdx) kept as a
 * GPU mesh. */
static COLD NOINLINE void kart_res_make(KartRes *s, const NativeMesh *m, const GfxModelVertex *verts) {
    u32 numIdx = ((u32) m->gpuN[0] + m->gpuN[1]) * 3u;
    if (s->owner != m || s->gpu != NULL || numIdx == 0) {
        return;
    }
    sKartResMakes++;
    s->gpu = gfxb_mesh_create(verts, (int) m->numCorners, m->gpuIdx, (int) numIdx);
    if (s->gpu == NULL) {
        s->streak = 0; // No room in the arena: tried again after another KART_RES_AFTER frames
        return;
    }
    s->n[0] = m->gpuN[0];
    s->n[1] = m->gpuN[1];
    s->numCorners = m->numCorners;
    sKartResStats[1]++;
    if (PLAT_DEBUG_TOOLS && sKartResidentCheck) {
        // The copies' room is the slot's from then on (remade meshes of the same size use it again)
        if (s->checkCorners < m->numCorners) {
            s->checkVerts = (GfxModelVertex *) kart_res_alloc((u32) m->numCorners * sizeof(GfxModelVertex));
            s->checkCorners = s->checkVerts != NULL ? m->numCorners : 0;
        }
        if (s->checkIdxCap < numIdx) {
            s->checkIdx = (u16 *) kart_res_alloc(numIdx * sizeof(u16));
            s->checkIdxCap = s->checkIdx != NULL ? (u16) numIdx : 0;
        }
        if (s->checkVerts == NULL || s->checkIdx == NULL) {
            s->checkCorners = s->checkIdxCap = 0;
            s->checkVerts = NULL;
            s->checkIdx = NULL;
        } else {
            __builtin_memcpy(s->checkVerts, verts, (u32) m->numCorners * sizeof(GfxModelVertex));
            __builtin_memcpy(s->checkIdx, m->gpuIdx, numIdx * sizeof(u16));
        }
    }
}

/*
 * DKR_KART_RESIDENT_CHECK (test builds, rule K6): a record drawn from its kept mesh is made again the usual way and
 * compared: the game's vertices with the shadow (the unchanged decision against a full compare), the box with the kept
 * box, and each triangle's corners (from the tables, by cull group in order) with the kept mesh's (the copy taken when
 * it was made). Breaks: 2 takes changed vertices as unchanged once, 3 makes one kept box too small once.
 */
static NOINLINE COLD void kart_res_check(const KartRes *s, const NativeMesh *m, const Vertex *vtx, s32 total,
                                         s32 count) {
    s16 boxMin[3], boxMax[3];
    s32 i, c, k, group, wrong = 0, at[2] = { 0, 0 };
    wrong |= __builtin_memcmp(s->shadow, vtx, (u32) total * sizeof(Vertex)) != 0;
    boxMin[0] = boxMax[0] = vtx[0].x;
    boxMin[1] = boxMax[1] = vtx[0].y;
    boxMin[2] = boxMax[2] = vtx[0].z;
    for (i = 1; i < total; i++) {
        s16 v[3] = { vtx[i].x, vtx[i].y, vtx[i].z };
        for (k = 0; k < 3; k++) {
            boxMin[k] = v[k] < boxMin[k] ? v[k] : boxMin[k];
            boxMax[k] = v[k] > boxMax[k] ? v[k] : boxMax[k];
        }
    }
    for (k = 0; k < 3; k++) {
        wrong |= boxMin[k] != s->boxMin[k] || boxMax[k] != s->boxMax[k];
    }
    if (s->checkVerts != NULL && s->numCorners == m->numCorners) {
        for (i = 0; i < count && !wrong; i++) {
            group = m->backface[i] ? 0 : 1;
            if (at[group] >= s->n[group]) {
                wrong = 1;
                break;
            }
            for (c = 0; c < 3; c++) {
                GfxModelVertex ref;
                u32 corner = m->triCorners[i * 3 + c];
                u32 kept = s->checkIdx[(group == 0 ? 0u : (u32) s->n[0] * 3u) + (u32) at[group] * 3u + (u32) c];
                native_gpu_corner(&ref, &vtx[m->cornerVertex[corner]], m->cornerUv[corner]);
                wrong |= kept >= s->numCorners ||
                         __builtin_memcmp(&ref, &s->checkVerts[kept], sizeof(GfxModelVertex)) != 0;
            }
            at[group]++;
        }
        wrong |= at[0] != s->n[0] || at[1] != s->n[1];
    } else {
        wrong |= s->numCorners != m->numCorners;
    }
    sKartResStats[4]++;
    sKartResStats[5] += (u32) wrong;
    plat_check_report("kart resident", wrong); /* the race's checks_run / checks_wrong (CSV "chk" cells) */
    if (wrong && sKartResCheckShown < 5) {
        sKartResCheckShown++;
        plat_log("kart resident check: a kept mesh (%d corners, %d + %d triangles) differs from the record drawn the "
                 "usual way", (int) s->numCorners, (int) s->n[0], (int) s->n[1]);
    }
}

/* Rule K6 / DKR_KART_BATCH_CHECK: the draw as the old path makes it for each record (corners repacked on their own,
 * group indices from the backface flags, the state and params made afresh), compared triangle by triangle, each
 * corner resolved to its model vertex, with the merged draw's two groups. */
static NOINLINE COLD void kart_batch_check(NMat *mat, s32 textured, const KartRec *rec, s32 k, s32 matrix,
                                           const GfxDrawState *state, const GfxModelParams *params,
                                           const GfxModelVertex *verts, u16 *const idx[2], const s32 n[2]) {
    GfxDrawState refState;
    GfxModelParams refParams;
    GfxModelVertex ref[3];
    s32 r, i, c, group, at[2] = { 0, 0 }, wrong = 0;
    model_params_matrix(g.matrices[matrix], &refParams);
    native_gpu_params(mat, textured, &refState, &refParams);
    refState.cullMode = state->cullMode;
    wrong |= __builtin_memcmp(&refState, state, sizeof(refState)) != 0;
    wrong |= __builtin_memcmp(&refParams, params, sizeof(refParams)) != 0;
    for (r = 0; r < k && !wrong; r++) {
        const NativeMesh *m = rec[r].mesh;
        for (i = 0; i < rec[r].count && !wrong; i++) {
            group = m->backface[i] ? 0 : 1;
            if (at[group] >= n[group]) {
                wrong = 1; // The merged draw has fewer triangles in this group
                break;
            }
            for (c = 0; c < 3; c++) {
                u32 corner = m->triCorners[i * 3 + c];
                native_gpu_corner(&ref[c], &rec[r].vtx[m->cornerVertex[corner]], m->cornerUv[corner]);
                wrong |= __builtin_memcmp(&ref[c], &verts[idx[group][at[group] * 3 + c]], sizeof(GfxModelVertex)) != 0;
            }
            at[group]++;
        }
    }
    wrong |= at[0] != n[0] || at[1] != n[1];
    sKartCheckRuns++;
    sKartCheckWrong += (u32) wrong;
    plat_check_report("kart batch", wrong); /* the race's checks_run / checks_wrong (CSV "chk" cells) */
    if (wrong && sKartCheckShown < 5) {
        sKartCheckShown++;
        plat_log("kart batch check: a run of %d records (%d + %d triangles) differs from the records drawn one by one",
                 (int) k, (int) n[0], (int) n[1]);
    }
    if (sFrameCount != sKartCheckLogFrame && sFrameCount % 600 == 0) {
        unsigned int rec2, slim, cmp, bad;
        sKartCheckLogFrame = sFrameCount;
        gfx_split_model2_counts(&rec2, &slim, &cmp, &bad);
        plat_log("kart batch check: %lu runs compared, %lu wrong (backend params: %u compared, %u wrong)",
                 (unsigned long) sKartCheckRuns, (unsigned long) sKartCheckWrong, cmp, bad);
    }
}

static NOINLINE s32 native_gpu_run(NMat *mat, s32 textured, const Gfx *dl, s32 remaining, const Vertex *vtx,
                                   s32 total, s32 count, NativeMesh *mesh, s32 matrix, u8 frontCull) {
    KartRec rec[KART_RUN_MAX];
    u8 made[KART_RUN_MAX]; // Bit 2: the record's mesh has its lists made once (kart_gpu_idx)
    KartRes *res[KART_RUN_MAX], *make[KART_RUN_MAX]; // DKR_KART_RESIDENT: drawn from its kept mesh; to be kept
    s32 kept = 0, anyMake = 0, resOn = sKartResident;
    GfxDrawState state;
    GfxModelParams params;
    GfxModelVertex *verts;
    u16 *idx[2], *ringIdx = NULL;
    s16 boxMin[3], boxMax[3];
    s32 i, k = 1, r, used = 2, verdict, corners, tris, n[2] = { 0, 0 }, slim = (sKartBatch & 2) != 0, sortable, brk = 0;
    s32 late = 0; // A record so far has culled-group (1) triangles
    s32 check = PLAT_DEBUG_TOOLS ? sKartBatchCheck : 0;
    u32 ws, forgets = sNativeForgets;

    if (mesh->numCorners > NATIVE_MAX_CORNERS || count > MAX_BATCH_TRIANGLES || total <= 0) {
        return 0;
    }
    ws = walk_step(WS_KART_SETUP);
    nmat_state(mat, &state, textured);
    state.flat = 0;
    sortable = opaque_sortable(&state);
    rec[0].vtx = vtx, rec[0].mesh = mesh, rec[0].total = total, rec[0].count = count;
    corners = mesh->numCorners;
    tris = count;
    res[0] = make[0] = NULL;
    if (resOn) {
        res[0] = kart_res_look(mesh, vtx, total, count, dl[1].words.w0 >> PORT_KART_STAMP_SHIFT, dl, &make[0]);
        kept = res[0] != NULL;
        anyMake = make[0] != NULL;
    }
    for (i = 0; i < count; i++) {
        late |= !mesh->backface[i]; // (culled group: drawn after the record's uncull group)
    }
    if ((sKartBatch & 1) && sortable &&
        !(sKartSkipFrame == (u32) sFrameCount && dl > sKartSkipStart && dl < sKartSkipEnd)) {
        // The records that follow with the same tag (material) and one vertex load (see native_record_body).
        while (k < KART_RUN_MAX && remaining >= used + 3) {
            const Gfx *t = dl + used; // Its tag, then its two data words
            u32 flags = t[2].words.w0;
            s32 nv = (s32) (flags & 0xFF), st = (s32) ((flags >> 8) & 0xFF), cnt = (s32) t[2].words.w1;
            NativeMesh *m;
            if (t[0].words.w0 != dl[-1].words.w0 || t[0].words.w1 != dl[-1].words.w1 || (flags & 0x60000) ||
                (s32) ((flags >> 16) & 1) != textured || nv <= 0 || nv > MAX_VERTICES || st < nv || cnt <= 0 ||
                tris + cnt > MAX_BATCH_TRIANGLES || !native_find_room(cnt)) {
                break;
            }
            m = native_find((const Triangle *) seg_addr(t[1].words.w1), cnt, 0, 1);
            if (sNativeForgets != forgets) {
                walk_step(ws);
                return 0; // (can't happen with native_find_room) Every mesh pointer is stale: one by one
            }
            if (m == NULL || m->maxVertex >= nv || m->numCorners > NATIVE_MAX_CORNERS ||
                corners + m->numCorners > NATIVE_MAX_CORNERS) {
                break;
            }
            {
                // The merged draw has every record's group 0 before any group 1. That is the records' own order
                // only while no record with group 1 triangles comes before one with group 0 triangles: a run stops
                // there, so the GPU gets the triangles in exactly the order the one-by-one path gives (a depth tie
                // on EverFrost Peak showed one pixel otherwise).
                s32 g0 = 0, g1 = 0;
                for (i = 0; i < cnt; i++) {
                    g0 |= m->backface[i] != 0;
                    g1 |= m->backface[i] == 0;
                }
                if (late && g0) {
                    break;
                }
                if (resOn) {
                    // Kept and not kept records aren't merged: a run is one OP_MESHES record or one model draw
                    res[k] = kart_res_look(m, (const Vertex *) seg_addr(t[1].words.w0), nv, cnt,
                                           flags >> PORT_KART_STAMP_SHIFT, t + 1, &make[k]);
                    if ((res[k] != NULL) != kept) {
                        break;
                    }
                    anyMake |= make[k] != NULL;
                } else {
                    res[k] = make[k] = NULL;
                }
                late |= g1;
            }
            rec[k].vtx = (const Vertex *) seg_addr(t[1].words.w0);
            rec[k].mesh = m;
            rec[k].total = nv;
            rec[k].count = cnt;
            corners += m->numCorners;
            tris += cnt;
            k++;
            used += 3;
        }
    }
    if (k == 1 && !slim && !kept && !anyMake) {
        walk_step(ws);
        return 0; // native_gpu_draw as before
    }
    boxMin[0] = boxMax[0] = vtx[0].x;
    boxMin[1] = boxMax[1] = vtx[0].y;
    boxMin[2] = boxMax[2] = vtx[0].z;
    if (kept) {
        // The kept boxes (the vertices are the shadows')
        for (i = 0; i < 3; i++) {
            boxMin[i] = res[0]->boxMin[i];
            boxMax[i] = res[0]->boxMax[i];
        }
        for (r = 1; r < k; r++) {
            for (i = 0; i < 3; i++) {
                boxMin[i] = res[r]->boxMin[i] < boxMin[i] ? res[r]->boxMin[i] : boxMin[i];
                boxMax[i] = res[r]->boxMax[i] > boxMax[i] ? res[r]->boxMax[i] : boxMax[i];
            }
        }
    }
    for (r = 0; r < (kept ? 0 : k); r++) {
        const Vertex *v = rec[r].vtx;
        for (i = 0; i < rec[r].total; i++) {
            s16 c0 = v[i].x, c1 = v[i].y, c2 = v[i].z;
            boxMin[0] = c0 < boxMin[0] ? c0 : boxMin[0];
            boxMax[0] = c0 > boxMax[0] ? c0 : boxMax[0];
            boxMin[1] = c1 < boxMin[1] ? c1 : boxMin[1];
            boxMax[1] = c1 > boxMax[1] ? c1 : boxMax[1];
            boxMin[2] = c2 < boxMin[2] ? c2 : boxMin[2];
            boxMax[2] = c2 > boxMax[2] ? c2 : boxMax[2];
        }
    }
    model_params_matrix(g.matrices[matrix], &params);
    verdict = gfxb_model_check(params.mtx, boxMin, boxMax);
    if (verdict == GFX_MODEL_CPU) {
        // Past the guard band: the first record goes alone (its own box may pass), and so do the rest of this run.
        if (k > 1) {
            sKartRunStats[2]++;
            sKartSkipFrame = (u32) sFrameCount;
            sKartSkipStart = dl;
            sKartSkipEnd = dl + used;
        }
        walk_step(ws);
        return 0;
    }
    if (verdict != GFX_MODEL_HIDDEN && kept) {
        GfxMeshPart parts[2][KART_RUN_MAX];
        s32 np[2] = { 0, 0 };
        native_gpu_params(mat, textured, &state, &params);
        walk_step(WS_KART_QUEUE);
        for (r = 0; r < k; r++) {
            const KartRes *kr = res[r];
            if (UNLIKELY(sKartResidentCheck)) {
                // (Not with stamps: a piece kept by its stamp had its vertices left unread, and the game may have
                // written them since its record; DKR_KART_STAMP_CHECK checks those)
                if (!sKartStamp) {
                    kart_res_check(kr, rec[r].mesh, rec[r].vtx, rec[r].total, rec[r].count);
                }
            }
            if (kr->n[0] > 0) {
                parts[0][np[0]].mesh = kr->gpu;
                parts[0][np[0]].firstIndex = 0;
                parts[0][np[0]].numTriangles = kr->n[0];
                n[0] += kr->n[0];
                np[0]++;
            }
            if (kr->n[1] > 0) {
                parts[1][np[1]].mesh = kr->gpu;
                parts[1][np[1]].firstIndex = (int) kr->n[0] * 3;
                parts[1][np[1]].numTriangles = kr->n[1];
                n[1] += kr->n[1];
                np[1]++;
            }
        }
        if (sBatchCount > 0 || sModelCount > 0 || sMeshPartCount > 0) {
            flush_batch(); // What the CPU path left waiting came first
        }
        if (!sortable) {
            OPAQUE_FLUSH(); // Its order matters: after the held opaque draws, as the CPU path would be
        }
        for (i = 0; i < 2; i++) {
            if (np[i] > 0) {
                state.cullMode = i == 0 ? 0 : frontCull;
                gfx_split_draw_meshes(&state, &params, parts[i], np[i]);
                prof_count(PROF_TRIANGLES, n[i]);
                prof_count(PROF_DRAWS, 1);
                sMix.kinds[sDrawKind].draws++;
                sMix.kinds[sDrawKind].tris += (unsigned long) n[i];
            }
        }
        sTriStateValid = FALSE;
        sKartResStats[0] += (u32) k;
    } else if (verdict != GFX_MODEL_HIDDEN) {
        native_gpu_params(mat, textured, &state, &params);
        walk_step(WS_KART_LOOPS);
        // The group sizes, and with bit 2 each mesh's lists made once.
        for (r = 0; r < k; r++) {
            NativeMesh *m = rec[r].mesh;
            made[r] = (slim || make[r] != NULL) && (m->gpuOk || kart_gpu_idx(m));
            if (made[r]) {
                n[0] += m->gpuN[0];
                n[1] += m->gpuN[1];
            } else {
                for (i = 0; i < rec[r].count; i++) {
                    n[m->backface[i] ? 0 : 1]++;
                }
            }
        }
        if (check == 2 && k > 1 && sKartBreakArmed) {
            // Rule K6's break (2): the last record's triangles left out of this run, once.
            const NativeMesh *m = rec[k - 1].mesh;
            sKartBreakArmed = FALSE;
            brk = 2;
            for (i = 0; i < rec[k - 1].count; i++) {
                n[m->backface[i] ? 0 : 1]--;
            }
        }
        walk_step(WS_KART_QUEUE);
        if (sBatchCount > 0 || sModelCount > 0 || sMeshPartCount > 0) {
            flush_batch(); // What the CPU path left waiting came first
        }
        if (!sortable) {
            OPAQUE_FLUSH(); // Its order matters: after the held opaque draws, as the CPU path would be
        }
        verts = NULL;
        if (slim) {
            state.cullMode = 0;
            verts = gfx_split_model2_begin(&state, &params, corners, n[0], n[1], frontCull,
                                           check == 3 ? 3 : check != 0, &ringIdx);
        }
        if (verts != NULL) {
            idx[0] = ringIdx;
            idx[1] = ringIdx + 3 * n[0];
        } else {
            verts = sNGpuVerts;
            idx[0] = sNGpuIndices[0];
            idx[1] = sNGpuIndices[1];
        }
        walk_step(WS_KART_LOOPS);
        {
            u16 *out[2] = { idx[0], idx[1] };
            u32 base = 0;
            for (r = 0; r < k; r++) {
                const NativeMesh *m = rec[r].mesh;
                const Vertex *v = rec[r].vtx;
                u32 nc = m->numCorners;
                for (i = 0; i < (s32) nc; i++) {
                    native_gpu_corner(&verts[base + i], &v[m->cornerVertex[i]], m->cornerUv[i]);
                }
                if (UNLIKELY(make[r] != NULL) && made[r] && brk == 0) {
                    kart_res_make(make[r], m, &verts[base]); // Kept from the next frame on
                }
                if (brk == 2 && r == k - 1) {
                    // (the break: none of its triangles)
                } else if (made[r]) {
                    u32 add = base, j, g0 = (u32) m->gpuN[0] * 3u, g1 = (u32) m->gpuN[1] * 3u;
                    const u16 *src = m->gpuIdx;
                    if (check == 4 && r > 0 && sKartBreakArmed) {
                        sKartBreakArmed = FALSE; // Rule K6's break (4): a list made once without its base, once
                        add = 0;
                    }
                    for (j = 0; j < g0; j++) {
                        out[0][j] = (u16) (src[j] + add);
                    }
                    for (j = 0; j < g1; j++) {
                        out[1][j] = (u16) (src[g0 + j] + add);
                    }
                    out[0] += g0;
                    out[1] += g1;
                } else {
                    for (i = 0; i < rec[r].count; i++) {
                        s32 group = m->backface[i] ? 0 : 1;
                        u16 *o = out[group];
                        o[0] = (u16) (m->triCorners[i * 3] + base);
                        o[1] = (u16) (m->triCorners[i * 3 + 1] + base);
                        o[2] = (u16) (m->triCorners[i * 3 + 2] + base);
                        out[group] = o + 3;
                    }
                }
                base += nc;
            }
        }
        if (UNLIKELY(check)) {
            kart_batch_check(mat, textured, rec, k, matrix, &state, &params, verts, idx, n);
        }
        walk_step(WS_KART_QUEUE);
        if (ringIdx != NULL) {
            gfx_split_model2_end();
        }
        for (i = 0; i < 2; i++) {
            if (n[i] > 0) {
                if (ringIdx == NULL) {
                    state.cullMode = i == 0 ? 0 : frontCull;
                    gfx_split_draw_model(&state, &params, verts, corners, idx[i], n[i]);
                }
                prof_count(PROF_TRIANGLES, n[i]);
                prof_count(PROF_DRAWS, 1);
                sMix.kinds[sDrawKind].draws++;
                sMix.kinds[sDrawKind].tris += (unsigned long) n[i];
            }
        }
        sTriStateValid = FALSE;
        sKartRunStats[3] += (u32) slim;
    }
    // Each record's bookkeeping, as native_record_body and native_gpu_draw make it for one.
    for (r = 0; r < k; r++) {
        s32 nv = rec[r].total;
        if (r > 0) {
            if (sAnyPending) {
                forget_slots(0, nv);
            }
            if (UNLIKELY(sKartCounts) && sDrawKind == PORT_DRAW_RACERS) {
                kart_count(0 /* KC_ONE_LOAD */, rec[r].vtx, nv, rec[r].count, rec[r].mesh);
            }
        }
        g.vertexIndex = 0;
        g.flatVerts &= ~(((nv >= 64) ? ~0ULL : ((1ULL << nv) - 1)));
        sMix.kinds[sDrawKind].verts += (unsigned long) nv;
        sObjTris[sDrawObj] += rec[r].count;
        sNDrawStats[0]++;
        sNGpuStats[verdict == GFX_MODEL_HIDDEN ? 1 : 0]++;
    }
    if (k > 1) {
        sKartRunStats[0]++;
        sKartRunStats[1] += (u32) k - 1;
    }
    walk_step(ws);
    return used;
}

#define VERTEX_ASM_SECTION HOT
#include "gfx_vertex_asm.h"
#ifdef HAVE_VERTEX_ASM
_Static_assert(sizeof(Vertex) == VERTEX_ASM_SRC_SIZE && sizeof(RspVertex) == VERTEX_ASM_DST_SIZE &&
                   __builtin_offsetof(RspVertex, rgba) == VERTEX_ASM_DST_RGBA,
               "gfx_vertex_asm's layout");

static inline u32 f32_bits(float f) {
    u32 bits;
    __builtin_memcpy(&bits, &f, 4);
    return bits;
}

static RspVertex sVaVerts[MAX_VERTICES];
static float sVaSx[MAX_VERTICES], sVaSy[MAX_VERTICES];
static u8 sVaOut[MAX_VERTICES];
static u32 sVaChecked, sVaDiffer, sVaShown;
static s32 sVaLogFrame;

/*
 * DKR_VERTEX_ASM_CHECK (test builds): a load gfx_vertex_asm made is made again by native_record's C passes (the same
 * lines: transform_vertices_vfp, the colour and fog loop, the edges loop) into the check's own arrays, and every word
 * compared (vertex_asm_compare, which port/tools/vertex_asm_test.c also uses). Logs "vertex asm: N vertices checked, M
 * words differ" every 300 frames, and the first few loads that differ. DKR_VERTEX_ASM_CHECK=2 breaks it on purpose (rule
 * K6): the C leaves the fog out, so every fogged load must be reported.
 */
static COLD void vertex_asm_check(const Vertex *src, s32 c, s32 dest, const VertexAsmArgs *a, u32 all) {
    s32 i;
    int first = -1;
    u32 ref = 0x1F, differ;
    transform_vertices_vfp(src, c, sVaVerts, a->m);
    for (i = 0; i < c; i++) {
        u32 rgba;
        __builtin_memcpy(&rgba, &src[i].r, 4);
        if (a->fog && sVertexAsmCheck != 2) {
            rgba = (rgba & 0x00FFFFFFu) | ((u32) fog_factor(&sVaVerts[i], a->fogMul, a->fogOffset) << 24);
        }
        sVaVerts[i].rgba = rgba;
    }
    for (i = 0; i < c; i++) {
        const RspVertex *v = &sVaVerts[i];
        float w = v->w, x = v->x * a->scaleX + w * a->transX, y = v->y * a->scaleY + w * a->transY;
        u32 oc = float_sign(w - x) | (float_sign(x + w) << 1) | (float_sign(w - y) << 2) | (float_sign(y + w) << 3) |
                 ((float_sign(1e-3f - w) ^ 1u) << 4);
        sVaSx[i] = x;
        sVaSy[i] = y;
        sVaOut[i] = (u8) oc;
        ref &= oc;
    }
    differ = vertex_asm_compare(&sNativeVerts[dest], sVaVerts, a->sx, sVaSx, a->sy, sVaSy, a->out, sVaOut, c, &first) +
             (ref != all);
    sVaChecked += (u32) c;
    sVaDiffer += differ;
    plat_check_report("vertex asm", differ != 0); /* the race's checks_run / checks_wrong (CSV "chk" cells) */
    if (differ != 0 && sVaShown < 5) {
        sVaShown++;
        i = first >= 0 ? first : 0;
        plat_log("vertex asm: a load of %d (fog %u) differs from vertex %d: asm %08lX %08lX %08lX %08lX %08lX "
                 "%08lX %08lX %02X, C %08lX %08lX %08lX %08lX %08lX %08lX %08lX %02X; edges ANDed %02lX / %02lX",
                 (int) c, a->fog, (int) i, (unsigned long) f32_bits(sNativeVerts[dest + i].x),
                 (unsigned long) f32_bits(sNativeVerts[dest + i].y), (unsigned long) f32_bits(sNativeVerts[dest + i].z),
                 (unsigned long) f32_bits(sNativeVerts[dest + i].w), (unsigned long) sNativeVerts[dest + i].rgba,
                 (unsigned long) f32_bits(a->sx[i]), (unsigned long) f32_bits(a->sy[i]), a->out[i],
                 (unsigned long) f32_bits(sVaVerts[i].x), (unsigned long) f32_bits(sVaVerts[i].y),
                 (unsigned long) f32_bits(sVaVerts[i].z), (unsigned long) f32_bits(sVaVerts[i].w),
                 (unsigned long) sVaVerts[i].rgba, (unsigned long) f32_bits(sVaSx[i]), (unsigned long) f32_bits(sVaSy[i]),
                 sVaOut[i], (unsigned long) all, (unsigned long) ref);
    }
    if (sFrameCount != sVaLogFrame && sFrameCount % 300 == 0) {
        sVaLogFrame = sFrameCount;
        plat_log("vertex asm: %lu vertices checked, %lu words differ", (unsigned long) sVaChecked,
                 (unsigned long) sVaDiffer);
    }
}

/* DKR_VERTEX_ASM (P60 B): one load's vertices (transform, colour and fog), screen x and y and edges, as native_record's
 * passes make them, in one assembly loop (gfx_vertex_asm.h). Returns the load's edges ANDed. */
static NOINLINE HOT u32 native_vertices_asm(const Vertex *src, s32 c, s32 dest, float (*m)[4], const Viewport *vp, u32 fog,
                                      float fogMul, float fogOffset) {
    VertexAsmArgs a;
    u32 all;
    if (c <= 0) {
        return 0x1F;
    }
    a.m = m;
    a.sx = &sNativeSx[dest];
    a.sy = &sNativeSy[dest];
    a.out = &sNativeOut[dest];
    a.scaleX = vp->scaleX, a.transX = vp->transX, a.scaleY = vp->scaleY, a.transY = vp->transY;
    a.fogMul = fogMul, a.fogOffset = fogOffset;
    a.tiny = 0.0001f; // fog_factor's
    a.edge = 1e-3f;   // vertex_outcode's
    a.fog = fog;
    all = gfx_vertex_asm(src, c, &sNativeVerts[dest], &a);
    if (UNLIKELY(sVertexAsmCheck)) {
        vertex_asm_check(src, c, dest, &a, all);
    }
    return all;
}
#endif

/*
 * P65 rank 2's first experiment (DKR_KART_COUNTS, default 0; proposals/3ds-custom-shader-plan.md): what GPU-resident
 * kart meshes with a matrix palette would take off the game core. Every native kart (racers kind) batch is counted by
 * the road it would take: one vertex load and the native tables (what native_gpu_draw takes today, whose corners it
 * repacks into model vertices every frame), more than one load (two matrices: always the CPU path today), made anew
 * each frame (dynamic), a billboard, or no tables. For the one-load and two-load batches it also counts the corners
 * (one GfxModelVertex each in native_gpu_draw) and how many of the game's vertices changed since that vertex buffer was
 * last drawn: the model-space positions only change when obj_animate (or the game) rewrites them, so that is the share
 * a GPU-resident mesh would still have to send each frame. Logged with the renderer's other counts every 600 frames:
 * "kart batches: ..." (per frame). The count costs the walk a hash per batch and a copy of its positions, so it is
 * for host runs and 1-lap bench rows only; with the switch off it is one load and a branch per native record.
 */
enum { KC_ONE_LOAD, KC_TWO_LOADS, KC_DYNAMIC, KC_BILLBOARD, KC_NO_TABLES, KC_ROADS };
#define KC_SEEN 1024 // Vertex buffers remembered (positions of their last draw)
typedef struct KartSeen {
    const Vertex *vtx;
    u16 n;
    s16 pos[MAX_VERTICES][3];
} KartSeen;
static KartSeen *sKartSeen;
static u32 sKcBatches[KC_ROADS], sKcCorners[2], sKcVerts[2], sKcChanged[2], sKcNew[2], sKcTris[2];
static u32 sKcFrames, sKcLastFrame, sKcTableFull;

static NOINLINE COLD void kart_count(u32 road, const Vertex *vtx, s32 total, s32 count, const NativeMesh *mesh) {
    if (sKcLastFrame != (u32) sFrameCount) {
        sKcLastFrame = (u32) sFrameCount;
        sKcFrames++;
    }
    sKcBatches[road]++;
    if (road > KC_TWO_LOADS || vtx == NULL || total <= 0 || total > MAX_VERTICES) {
        return;
    }
    sKcCorners[road] += mesh != NULL ? mesh->numCorners : 0;
    sKcTris[road] += (u32) count;
    sKcVerts[road] += (u32) total;
    if (sKartSeen == NULL) {
        sKartSeen = (KartSeen *) plat_malloc(sizeof(KartSeen) * KC_SEEN);
        if (sKartSeen == NULL) {
            return;
        }
        __builtin_memset(sKartSeen, 0, sizeof(KartSeen) * KC_SEEN);
    }
    {
        u32 h = (u32) (((uintptr_t) vtx >> 3) * 2654435761u) % KC_SEEN, probe;
        KartSeen *e = NULL;
        s32 i, changed = 0;
        for (probe = 0; probe < 16; probe++) {
            KartSeen *c = &sKartSeen[(h + probe) % KC_SEEN];
            if (c->vtx == vtx || c->vtx == NULL) {
                e = c;
                break;
            }
        }
        if (e == NULL) {
            sKcTableFull++;
            return;
        }
        if (e->vtx != vtx || e->n != (u16) total) {
            sKcNew[road] += (u32) total; // First seen (or its size changed): no frame before to compare with
        } else {
            for (i = 0; i < total; i++) {
                changed += e->pos[i][0] != vtx[i].x || e->pos[i][1] != vtx[i].y || e->pos[i][2] != vtx[i].z;
            }
            sKcChanged[road] += (u32) changed;
        }
        e->vtx = vtx;
        e->n = (u16) total;
        for (i = 0; i < total; i++) {
            e->pos[i][0] = vtx[i].x;
            e->pos[i][1] = vtx[i].y;
            e->pos[i][2] = vtx[i].z;
        }
    }
}

/* The counts a frame, every 600 frames (frame_logs_600). A level load empties the buffers' memory. */
static COLD void kart_counts_log(void) {
    static u32 sLevel = 0xFFFFFFFFu;
    double f = sKcFrames ? (double) sKcFrames : 1.0;
    u32 seen0 = sKcVerts[0] - sKcNew[0], seen1 = sKcVerts[1] - sKcNew[1];
    if (sLevel != gPortLevelLoads && sKartSeen != NULL) {
        __builtin_memset(sKartSeen, 0, sizeof(KartSeen) * KC_SEEN);
    }
    sLevel = gPortLevelLoads;
    if (sKcFrames > 0) {
        plat_log("kart batches (a frame, %lu frames): one load %.1f (%.0f corners, %.0f vertices, %.0f tris, %.1f%% of "
                 "vertices moved since their last draw), two loads %.1f (%.0f corners, %.0f vertices, %.1f%% moved), "
                 "dynamic %.1f, billboard %.1f, no tables %.1f%s",
                 (unsigned long) sKcFrames, sKcBatches[KC_ONE_LOAD] / f, sKcCorners[0] / f, sKcVerts[0] / f,
                 sKcTris[0] / f, seen0 ? 100.0 * sKcChanged[0] / seen0 : 0.0, sKcBatches[KC_TWO_LOADS] / f,
                 sKcCorners[1] / f, sKcVerts[1] / f, seen1 ? 100.0 * sKcChanged[1] / seen1 : 0.0,
                 sKcBatches[KC_DYNAMIC] / f, sKcBatches[KC_BILLBOARD] / f, sKcBatches[KC_NO_TABLES] / f,
                 sKcTableFull ? " (buffer table full: some not compared)" : "");
    }
    __builtin_memset(sKcBatches, 0, sizeof(sKcBatches));
    __builtin_memset(sKcCorners, 0, sizeof(sKcCorners));
    __builtin_memset(sKcVerts, 0, sizeof(sKcVerts));
    __builtin_memset(sKcChanged, 0, sizeof(sKcChanged));
    __builtin_memset(sKcNew, 0, sizeof(sKcNew));
    __builtin_memset(sKcTris, 0, sizeof(sKcTris));
    sKcFrames = sKcTableFull = 0;
}

/* P55 S4 (DKR_FLAT_FRAME): the record path built twice from this one source. flat = 1 is the flat dispatcher's
 * (run_flat_frame): it runs only on frames with no walk steps timed, no census, no kart counts and no remote vertex maths
 * (port_gfx_run_frame, flat_frame_ok), so those marks and paths are left out of its code, which is all it changes. */
#define NR_STEP(s) ((flat) ? 0u : walk_step(s))
#define NR_CENSUS(tag, cls, op)                                                                                        \
    do {                                                                                                               \
        if (!(flat)) {                                                                                                 \
            CENSUS_NOTE(tag, cls, op);                                                                                 \
        }                                                                                                              \
    } while (0)
/*
 * P55 S4 stage 2 (DKR_FLAT_RES): a DRAW record's resident handle. A record's material id names one capture site, which
 * draws the same triangles frame after frame (a kart part, a track segment's batch), so the table entry native_find
 * found for it last is kept by that id and tried first: the triangles' pointer and count are compared with the
 * entry's, then native_hit does what native_find would have done on finding it (the same freshness rules). Anything
 * else (another list under that id, the tables emptied) takes native_find and keeps what it finds.
 */
typedef struct ResHandle {
    const Triangle *tris[2]; // Two ways: one material often draws two lists in turn (a kart's two sides, wheels)
    NativeMesh *mesh[2];
} ResHandle;
static ResHandle sResHandles[NMAT_MAX];

/* DKR_FLAT_RES_CHECK: the handle's entry against the table's own search (native_find's, which then draws). */
static COLD NOINLINE NativeMesh *res_find_checked(NativeMesh *kept, const Triangle *tris, s32 count) {
    NativeMesh *found = native_find(tris, count, FALSE, TRUE), *probe = NULL;
    u32 h = (u32) ((u32) ((size_t) tris >> 4) * 2654435761u) >> (32 - 11), probes;
    if (found == NULL) {
        found = native_find(tris, count, FALSE, TRUE);
    }
    for (probes = 0; probes < NATIVE_TABLE_SIZE; probes++) {
        NativeMesh *e = &sNativeMeshes[(h + probes) & (NATIVE_TABLE_SIZE - 1)];
        if (e->tris == NULL) {
            break;
        }
        if (e->tris == tris && e->numTris == count) {
            probe = e;
            break;
        }
    }
    if (sFlatResCheck == 2 && !sResBroken) {
        sResBroken = TRUE;
        kept = &sNativeMeshes[(kept - sNativeMeshes + 1) & (NATIVE_TABLE_SIZE - 1)];
    }
    sResStats[3]++;
    sResStats[4] += (u32) (probe != kept);
    plat_check_report("flat res", probe != kept);
    return found;
}

static NOINLINE NativeMesh *res_find_miss(ResHandle *h, const Triangle *tris, s32 count) {
    NativeMesh *mesh = native_find(tris, count, FALSE, TRUE);
    if (mesh == NULL) {
        mesh = native_find(tris, count, FALSE, TRUE); // The tables were full and have just been emptied
    }
    sResStats[2]++;
    h->tris[1] = h->tris[0]; // The newest first
    h->mesh[1] = h->mesh[0];
    h->tris[0] = tris;
    h->mesh[0] = mesh;
    return mesh;
}

static inline __attribute__((always_inline)) NativeMesh *res_find(u32 id, const Triangle *tris, s32 count) {
    ResHandle *h = &sResHandles[id & (NMAT_MAX - 1)];
    NativeMesh *e = h->mesh[0];
    if (h->tris[0] != tris && h->tris[1] == tris) {
        e = h->mesh[1];
    }
    if (__builtin_expect(e != NULL && e->tris == tris && e->numTris == count, 1)) {
        sResStats[1]++;
        if (UNLIKELY(sFlatResCheck)) {
            return res_find_checked(e, tris, count);
        }
        e = native_hit(e, tris, count, FALSE, TRUE);
        if (UNLIKELY(e == NULL)) {
            // Unusable now, or remade and the tables emptied: native_find as before (after a forget_all it retries)
            return res_find_miss(h, tris, count);
        }
        return e;
    }
    return res_find_miss(h, tris, count);
}

/*
 * A record that is not drawn: its material was never captured, or one of its textures has gone (textureGone, P61 W2).
 * Out of native_record_body since P93's track kit: rare, and the record's hot stretch had no room left (hot_size.py).
 */
static COLD NOINLINE s32 native_record_drop(const Gfx *dl, u32 id, NMat *mat, s32 flat, s32 textureGone) {
    if (textureGone) {
        mat->valid = FALSE;
        NMAT_KART_MOVED(id);
    }
    gPortNMatBad[id & (NMAT_MAX - 1)] = 1;
    sNDrawStats[2]++;
    NR_CENSUS(dl - 1, CENSUS_RECORD_DROP, textureGone ? CENSUS_OP_DROP_TEXTURE : CENSUS_OP_DROP_MATERIAL);
    if (UNLIKELY(sTracing)) {
        plat_log("NDRAW %03lX dropped: %s", (unsigned long) id, textureGone ? "texture gone" : "not captured");
    }
    return 2;
}

static inline __attribute__((always_inline)) s32 native_record_body(const Gfx *dl, s32 remaining, u32 id, const s32 flat) {
    struct {
        const Vertex *src;
        s32 count, dest, matrix;
    } loads[2];
    NMat *mat = &sNMats[id & (NMAT_MAX - 1)];
    s32 numLoads = 0, numVerts, start, textured, count, total, i, k, tex0, tex1, zeroTex1, cur = g.curMatrix, dynamic;
    s32 direct, directTris = 0, *vcount = NULL, axisFast, recFog;
    float su0 = 0.0f, ou0 = 0.0f, sv0 = 0.0f, ov0 = 0.0f;
    GfxVertex *vbase;
    OpaqueBucket *bucket = NULL;
    const Vertex *vtx;
    const Triangle *tris;
    NativeMesh *mesh;
    GfxDrawState state;
    const Tile *tile0 = &mat->tiles[0], *tile1 = &mat->tiles[1];
    TexAxis u0, v0, u1, v1;
    Viewport vp;
    u8 batchedKey = 0xFF, frontCull = g.vpScale[0] < 0.0f ? 2 : 1;
    u32 generation, stamp;
    float keepSign, fogMul = g.fogMul, fogOffset = g.fogOffset;
    s32 asmDone = FALSE; // DKR_VERTEX_ASM made the vertices, screen x and y and edges (asmAll: the edges ANDed)
    u32 asmAll = 0x1F;

    if (remaining < 2) {
        return 0;
    }
    vtx = (const Vertex *) seg_addr(dl[0].words.w0);
    tris = (const Triangle *) seg_addr(dl[0].words.w1);
    if (sWalkPrefetch && remaining >= 4 && dl[2].words.w0 == dl[-1].words.w0 &&
        (dl[2].words.w1 & 0xFFFF0000) == PORT_NDRAW_TAG) {
        // DKR_WALK_PREFETCH: the next command is another record (most are: a model's batches, the track's
        // segments). Its material, the first lines of its vertices and the line its tables' lookup reads first start
        // loading now, under this record's work. Hints only.
        const NMat *nextMat = &sNMats[dl[2].words.w1 & (NMAT_MAX - 1)];
        const u8 *nextVtx = seg_addr(dl[3].words.w0);
        size_t nextTris = (size_t) seg_addr(dl[3].words.w1);
        u32 h = (u32) ((u32) (nextTris >> 4) * 2654435761u) >> (32 - 11);
        __builtin_prefetch(nextMat);
        __builtin_prefetch((const u8 *) nextMat + 32);
        __builtin_prefetch((const u8 *) nextMat + 64);
        __builtin_prefetch(nextVtx);
        __builtin_prefetch(nextVtx + 32);
        __builtin_prefetch(&sNativeMeshes[h]);
        if (UNLIKELY(sWalkPld & 4) && nextMat->state.textures[0] != NULL && !nmat_textures_stamped(nextMat)) {
            // P61 W3 (c): the next material's first texture entry, when its check will read it (W2's stamp stale).
            __builtin_prefetch(&sTexCache[nextMat->texEntry[0]]);
        }
    }
    numVerts = dl[1].words.w0 & 0xFF;
    start = (dl[1].words.w0 >> 8) & 0xFF;
    textured = (dl[1].words.w0 >> 16) & 1;
    count = (s32) dl[1].words.w1;
    if (count <= 0 || numVerts > MAX_VERTICES || (numVerts <= 0 && !(dl[1].words.w0 & 0x40000))) {
        return 2;
    }
    if (start > numVerts) {
        start = numVerts; // (Bad data: the first load would have run past the vertex slots, sNativeVerts.)
    }
    if (!mat->valid) {
        return native_record_drop(dl, id, mat, flat, FALSE);
    }
    if (!nmat_textures_ok(mat)) { // P61 W2
        return native_record_drop(dl, id, mat, flat, TRUE);
    }
    if (dl[1].words.w0 & 0x40000) {
        if (!sNativeRecords) {
            NR_CENSUS(dl - 1, CENSUS_RECORD_SLOTS, CENSUS_OP_SLOTS_SPRITE);
        }
        NR_STEP(WS_SPRITES);
        native_record_append(mat, numVerts > 0 ? vtx : NULL, numVerts, tris, count, textured);
        sNDrawStats[0]++;
        return 2;
    }
    if (sAnyPending) {
        forget_slots(0, numVerts);
    }
    dynamic = (dl[1].words.w0 & 0x20000) != 0;
    if (dynamic && !g.billboard && native_dynamic_ok(start, numVerts, cur)) {
        // Geometry made anew each frame (shadows, water, particles, snow) through the tables too:
        // its vertices are transformed fresh here anyway, and a list whose triangles changed
        // gets its tables remade in place (native_find).
    } else if (dynamic || g.billboard) {
        if (!sNativeRecords) {
            NR_CENSUS(dl - 1, CENSUS_RECORD_SLOTS, g.billboard ? CENSUS_OP_SLOTS_BILLBOARD : CENSUS_OP_SLOTS_DYNAMIC);
        }
        if (!flat && UNLIKELY(sKartCounts) && sDrawKind == PORT_DRAW_RACERS) {
            kart_count(g.billboard ? KC_BILLBOARD : KC_DYNAMIC, vtx, numVerts, count, NULL);
        }
        NR_STEP(WS_PATHS);
        native_record_slots(mat, vtx, numVerts, start, tris, count, textured);
        sNDrawStats[0]++;
        return 2;
    }
    // The loads render_mesh would have made (gSPVertexDKR, gSPSelectMatrixDKR).
    if (start == numVerts) {
        loads[0].src = vtx, loads[0].count = numVerts, loads[0].dest = 0, loads[0].matrix = cur;
        numLoads = 1;
    } else {
        if (start > 0) {
            loads[numLoads].src = vtx, loads[numLoads].count = start, loads[numLoads].dest = 0;
            loads[numLoads].matrix = cur;
            numLoads++;
            loads[numLoads].src = vtx + start, loads[numLoads].count = numVerts - start, loads[numLoads].dest = start;
        } else {
            loads[numLoads].src = vtx, loads[numLoads].count = numVerts, loads[numLoads].dest = 0;
        }
        loads[numLoads].matrix = 2; // G_MTX_DKR_INDEX_2
        numLoads++;
        cur = 1; // G_MTX_DKR_INDEX_1 afterwards
    }
    total = numVerts;
    if (total > MAX_VERTICES || count <= 0) {
        return 2;
    }
    NR_STEP(WS_FIND);
    {
        s32 track = !dynamic; // The level's batches (tracks.c) and models' (render_mesh): see native_find
        if (flat && !dynamic && sFlatRes) {
            mesh = res_find(id, tris, count); // P55 S4 stage 2: the record's resident handle
        } else {
            mesh = native_find(tris, count, dynamic, track);
            if (mesh == NULL) {
                mesh = native_find(tris, count, dynamic, track); // The tables were full and have just been emptied
            }
        }
    }
    NR_STEP(WS_BOX);
    if (mesh == NULL || mesh->maxVertex >= total) {
        NR_STEP(WS_PATHS);
        sNativeDeclined++;
        if (!flat && UNLIKELY(sKartCounts) && sDrawKind == PORT_DRAW_RACERS) {
            kart_count(KC_NO_TABLES, vtx, total, count, NULL);
        }
        if (!sNativeRecords) {
            NR_CENSUS(dl - 1, CENSUS_RECORD_SLOTS, CENSUS_OP_SLOTS_DECLINED);
        }
        native_record_slots(mat, vtx, numVerts, start, tris, count, textured); // No tables: through the slots
        sNDrawStats[0]++;
        return 2;
    }
    if (numLoads == 1 && sDrawKind == PORT_DRAW_TRACK && !dynamic && !UNLIKELY(sTracing)) {
        // The track's batches keep their vertices: one past an edge of the screen as a whole is
        // left out before its vertices are transformed, by its box's eight corners.
        if (UNLIKELY(mesh->boxSrc != vtx || mesh->boxLoads != gPortLevelLoads)) {
            native_mesh_box(mesh, vtx, total);
        } else if (UNLIKELY(sBoxCheck)) {
            box_check(mesh, vtx, total);
        }
        if (!UNLIKELY(sGxMirrorOn) && box_off_screen(mesh->boxMin, mesh->boxMax, g.matrices[loads[0].matrix])) {
            g.curMatrix = cur;
            g.vertexIndex = 0;
            g.flatVerts &= ~(((total >= 64) ? ~0ULL : ((1ULL << total) - 1)));
            sObjTris[sDrawObj] += count;
            sNDrawStats[0]++;
            sWalkRejected++;
            sWalkRejectedTris += (u32) count;
            return 2;
        }
    }
    NR_STEP(WS_PATHS);
    if (!flat && UNLIKELY(sKartCounts) && sDrawKind == PORT_DRAW_RACERS) {
        kart_count(dynamic ? KC_DYNAMIC : numLoads == 1 ? KC_ONE_LOAD : KC_TWO_LOADS, vtx, total, count, mesh);
    }
    if (sNativeGpuSwitch && sGpuTransform && numLoads == 1 && !dynamic && !g.billboard &&
        (sDrawKind == PORT_DRAW_RACERS || (sNativeGpuSwitch >= 2 && sDrawKind == PORT_DRAW_OBJECTS)) &&
        !REF_ACTIVE() && !UNLIKELY(sTracing) && UNLIKELY(sKartBatch | sKartResident)) {
        s32 runUsed = native_gpu_run(mat, textured, dl, remaining, vtx, total, count, mesh, loads[0].matrix, frontCull);
        if (runUsed != 0) {
            return runUsed; // P68: this record and any merged with it, done
        }
    }
    if (sNativeGpuSwitch && sGpuTransform && numLoads == 1 && !dynamic && !g.billboard &&
        (sDrawKind == PORT_DRAW_RACERS || (sNativeGpuSwitch >= 2 && sDrawKind == PORT_DRAW_OBJECTS)) &&
        !REF_ACTIVE() && !UNLIKELY(sTracing) &&
        native_gpu_draw(mat, textured, vtx, total, count, mesh, loads[0].matrix, frontCull)) {
        g.curMatrix = cur;
        g.vertexIndex = 0;
        g.flatVerts &= ~(((total >= 64) ? ~0ULL : ((1ULL << total) - 1)));
        sMix.kinds[sDrawKind].verts += (unsigned long) total;
        sObjTris[sDrawObj] += count;
        sNDrawStats[0]++;
        return 2;
    }
    if (UNLIKELY(sGpuLeftovers) && sGpuTransform && numLoads == 1 && !g.billboard && !REF_ACTIVE() &&
        !UNLIKELY(sTracing)) {
        // P79 L4 (DKR_GPU_LEFTOVERS): the sky and the dynamic see-through, effects and shadow records (a perspective
        // matrix: native_dynamic_ok above) with the GPU's vertex maths, the karts' way.
        s32 bit = gpu_leftover_bit(dynamic);
        if (bit >= 0) {
            u32 hidden = sNGpuStats[1];
            if (native_gpu_draw(mat, textured, vtx, total, count, mesh, loads[0].matrix, frontCull)) {
                sGpuLeftStats[bit][sNGpuStats[1] != hidden ? 1 : 0]++;
                g.curMatrix = cur;
                g.vertexIndex = 0;
                g.flatVerts &= ~(((total >= 64) ? ~0ULL : ((1ULL << total) - 1)));
                sMix.kinds[sDrawKind].verts += (unsigned long) total;
                sObjTris[sDrawObj] += count;
                sNDrawStats[0]++;
                return 2;
            }
            sGpuLeftStats[bit][2]++;
        }
    }
    if (UNLIKELY(sKartMtx2) && sNativeGpuSwitch && sGpuTransform && numLoads == 2 && !dynamic && !g.billboard &&
        sDrawKind == PORT_DRAW_RACERS && !REF_ACTIVE() && !UNLIKELY(sTracing) &&
        native_gpu_draw2(mat, textured, vtx, total, start, count, mesh, loads[0].matrix, loads[1].matrix, frontCull)) {
        g.curMatrix = cur;
        g.vertexIndex = 0;
        g.flatVerts &= ~(((total >= 64) ? ~0ULL : ((1ULL << total) - 1)));
        sMix.kinds[sDrawKind].verts += (unsigned long) total;
        sObjTris[sDrawObj] += count;
        sNDrawStats[0]++;
        return 2;
    }
    if ((!flat && sRemote) && sModelCount == 0 && sMeshPartCount == 0) {
        // The backend thread makes this draw's vertices (DKR_NATIVE_REMOTE, see sRemote). With a batch of the walk's
        // waiting, the walk works out the screen edges first (below), as a draw wholly off the screen leaves it be.
        s32 ordered;
        nmat_state(mat, &state, textured);
        state.flat = 0;
        direct = opaque_direct_ok(&state); // Always the backend's with its buckets
        ordered = !direct && (sNativeRemote & 2) && ordered_remote_ok(&state);
        // P75 U3: only the remote share's part of these (remote_share_take; NR 3 as before at share 256). The rest
        // are made by the walk below, whose finished vertices still go to the backend's buckets (direct) or, for a
        // draw whose order matters, into the walk's batch.
        if ((direct || ordered) && remote_share_take(total, ordered)) {
            TexAxis ax[4];
            s32 matrices[2] = {loads[0].matrix, numLoads > 1 ? loads[1].matrix : 0};
            if (sBatchCount > 0) {
                // The walk's waiting batch is drawn first, in order, rather than the walk
                // making this draw's vertices itself to learn whether it is off the screen (it then splits a batch
                // that would have gone on: the same picture).
                remote_share_flush(); // (flush_cpu_batch; DKR_REMOTE_AUTO_CHECK 2 skips one, rule K6)
            }
            remote_share_sent();
            nmat_axes(mat, &state, textured, ax);
            if (direct && sAtlasOn && ((sAtlasKinds >> sDrawKind) & 1) && state.textures[0] != NULL &&
                state.textures[1] == NULL && !ax[0].divide && !ax[1].divide) {
                // The backend's draws from the atlas too (DKR_TEX_ATLAS with DKR_TEX_ATLAS_KINDS, Old 3DS
                // racers: their 23-35 pieces each, one per small texture, then share a page's buckets). The page
                // is uploaded (after the buckets holding draws from it) before a draw that needs what was added.
                GfxTexture *page = atlas_page_for(state.textures[0], &ax[0], &ax[1], mesh->minU, mesh->maxU,
                                                  mesh->minV, mesh->maxV, FALSE);
                if (page != NULL) {
                    atlas_upload(page);
                    state.textures[0] = page;
                }
            }
            g.curMatrix = cur;
            g.vertexIndex = 0;
            g.flatVerts &= ~(((total >= 64) ? ~0ULL : ((1ULL << total) - 1)));
            sMix.kinds[sDrawKind].verts += (unsigned long) total;
            sObjTris[sDrawObj] += count;
            sNDrawStats[0]++;
            native_remote_send(mat, &state, ax, vtx, total, count, mesh, numLoads, loads[0].count, matrices, frontCull,
                               ordered, FALSE);
            sTriStateValid = FALSE;
            return 2;
        }
    }
    viewport_init(&vp);
    recFog = mat->fog && fog_needed(mat->shadeAlpha, total); // P60 C (DKR_FOG_SKIP)
#ifdef HAVE_VERTEX_ASM
    if (sVertexAsm && !UNLIKELY(sLightOn)) {
        // DKR_VERTEX_ASM (P60 B): the loads' passes below (transform, colour and fog, screen edges) in one.
        for (i = 0; i < numLoads; i++) {
            asmAll &= native_vertices_asm(loads[i].src, loads[i].count, loads[i].dest, g.matrices[loads[i].matrix],
                                          &vp, recFog, fogMul, fogOffset);
        }
        asmDone = TRUE;
    }
#endif
    for (i = 0; !asmDone && i < numLoads; i++) {
        RspVertex *verts = &sNativeVerts[loads[i].dest];
        const Vertex *src = loads[i].src;
        s32 c = loads[i].count;
        float(*m)[4] = g.matrices[loads[i].matrix];
        NR_STEP(WS_TRANSFORM);
#ifdef HAVE_VFP_VECTORS
        // The VFP's short vectors, as the old path's loads use them on the Old 3DS (DKR_VFP_VECTORS; the native path
        // had been left on the scalar transform). P61 W3 (a): with the vertices prefetched ahead (DKR_WALK_PLD 1).
        if (sVfpVectors && (sWalkPld & 1)) {
            transform_vertices_vfp_pld(src, c, verts, m);
        } else if (sVfpVectors) {
            transform_vertices_vfp(src, c, verts, m);
        } else
#endif
        {
            transform_vertices(src, c, verts, m);
        }
        NR_STEP(WS_COLOUR);
        for (k = 0; k < c; k++) {
            u32 rgba;
            __builtin_memcpy(&rgba, &src[k].r, 4);
            if (UNLIKELY(sLightOn)) {
                u8 *cc = (u8 *) &rgba;
                cc[0] = cc[1] = cc[2] = gfx_light_shade(src[k].r, src[k].g, src[k].b, sLight);
            }
            if (recFog) {
                rgba = (rgba & 0x00FFFFFFu) | ((u32) fog_factor(&verts[k], fogMul, fogOffset) << 24);
            }
            verts[k].rgba = rgba;
        }
    }
    g.curMatrix = cur;
    g.vertexIndex = 0;
    g.flatVerts &= ~(((total >= 64) ? ~0ULL : ((1ULL << total) - 1)));
    sMix.kinds[sDrawKind].verts += (unsigned long) total;
    sObjTris[sDrawObj] += count;
    sNDrawStats[0]++;

    NR_STEP(WS_EDGES);
    {
        // The screen x and y each vertex's edges are found from are kept for its corners, which would work them out
        // again (the same sums, so the same values). A batch wholly past one edge is done here.
        u32 all = asmAll;
        for (i = 0; !asmDone && i < total; i++) {
            const RspVertex *v = &sNativeVerts[i];
            float w = v->w, x = v->x * vp.scaleX + w * vp.transX, y = v->y * vp.scaleY + w * vp.transY;
            u32 oc = float_sign(w - x) | (float_sign(x + w) << 1) | (float_sign(w - y) << 2) |
                     (float_sign(y + w) << 3) | ((float_sign(1e-3f - w) ^ 1u) << 4);
            sNativeSx[i] = x;
            sNativeSy[i] = y;
            sNativeOut[i] = (u8) oc;
            all &= oc;
        }
        if (all != 0) {
            sWalkRejected++;
            sWalkRejectedTris += (u32) count;
            return 2;
        }
    }
    NR_STEP(WS_STATE);
    nmat_state(mat, &state, textured);
    keepSign = (vp.scaleX * vp.scaleY < 0.0f) != (frontCull == 2) ? -1.0f : 1.0f;
    tex0 = state.textures[0] != NULL;
    tex1 = state.textures[1] != NULL;
    if (mat->axReady) {
        // The material's tiles and textures are its own, so their axes are worked out once.
        u0 = mat->axes[0], v0 = mat->axes[1], u1 = mat->axes[2], v1 = mat->axes[3];
    } else {
        if (tex0) {
            const GfxTexture *tex = state.textures[0];
            float shift = texel_centre_shift(tex);
            tex_axis_init(&u0, tile0->shifts, tile0->uls, tex->width, shift);
            tex_axis_init(&v0, tile0->shiftt, tile0->ult, tex->height, shift);
        }
        if (tex1) {
            const GfxTexture *tex = state.textures[1];
            float shift = texel_centre_shift(tex);
            tex_axis_init(&u1, tile1->shifts, tile1->uls, tex->width, shift);
            tex_axis_init(&v1, tile1->shiftt, tile1->ult, tex->height, shift);
        }
        if (textured) {
            mat->axes[0] = u0, mat->axes[1] = v0, mat->axes[2] = u1, mat->axes[3] = v1;
            mat->axReady = TRUE;
        }
    }
    zeroTex1 = !tex1 && !sWalkLean;
    state.flat = 0;
    if (!opaque_sortable(&state)) {
        OPAQUE_FLUSH();
    }
    axisFast = tex0 && !u0.divide && !v0.divide;
    if (axisFast) {
        su0 = u0.scale, ou0 = u0.offset, sv0 = v0.scale, ov0 = v0.offset;
    }
    direct = opaque_direct_ok(&state);
    if (direct && (!flat && sRemote)) {
        // A batch was waiting (see above): it is drawn, and the backend takes the finished vertices.
        TexAxis ax[4] = {u0, v0, u1, v1};
        s32 matrices[2] = {loads[0].matrix, numLoads > 1 ? loads[1].matrix : 0};
        NR_STEP(WS_PATHS);
        flush_batch();
        native_remote_send(mat, &state, ax, vtx, total, count, mesh, numLoads, loads[0].count, matrices, frontCull,
                           FALSE, TRUE);
        sTriStateValid = FALSE;
        return 2;
    }
    if (direct) {
        // Opaque triangles go straight into their bucket, as opaque_hold would have copied
        // them there from the batch; whatever the batch holds is drawn (or held) first, keeping the order.
        flush_batch();
        vbase = NULL;
    } else {
        vbase = sBatchVerts;
        vcount = &sBatchVertices;
    }
    sBatchGeneration++;
    generation = sBatchGeneration;
    stamp = ++sNativeStamp;
    NR_STEP(WS_TRIS);
    for (i = 0; i < count; i++) {
        const u16 *tc = &mesh->triCorners[i * 3];
        u8 batchKey;
        u16 *out;
        if ((sWalkPld & 2) && (i & 7) == 0) {
            // P61 W3 (b): the corner table (6 bytes a triangle) 16 triangles ahead and the back-face flags (a byte
            // each) 32 ahead start loading. Hints only.
            if (i + 16 < count) {
                __builtin_prefetch(&mesh->triCorners[(i + 16) * 3]);
            }
            if (i + 32 < count) {
                __builtin_prefetch(&mesh->backface[i + 32]);
            }
        }
        if ((sNativeOut[mesh->cornerVertex[tc[0]]] & sNativeOut[mesh->cornerVertex[tc[1]]] &
                           sNativeOut[mesh->cornerVertex[tc[2]]]) != 0) {
            sWalkRejectedTris++;
            continue;
        }
        state.cullMode = (sWalkBackface ? mesh->backface[i] : (mesh->copy[i].flags & BACKFACE_DRAW)) ? 0 : frontCull;
        if (sCpuCull && state.cullMode != 0) {
            s32 face = face_test(&sNativeVerts[mesh->cornerVertex[tc[0]]], &sNativeVerts[mesh->cornerVertex[tc[1]]],
                                   &sNativeVerts[mesh->cornerVertex[tc[2]]], keepSign);
            if (face == FACE_AWAY) {
                continue;
            }
            if (face == FACE_FRONT) {
                state.cullMode = 0;
            }
        }
        batchKey = state.cullMode;
        if (direct) {
            if (batchKey != batchedKey || bucket->numTris >= MAX_BATCH_TRIANGLES ||
                bucket->numVerts + 3 > MAX_BATCH_VERTICES) {
                u32 ws = NR_STEP(WS_BUCKET);
                if (batchKey != batchedKey) {
                    bucket = opaque_bucket_find(&state);
                    batchedKey = batchKey;
                }
                if (bucket->numTris >= MAX_BATCH_TRIANGLES || bucket->numVerts + 3 > MAX_BATCH_VERTICES) {
                    opaque_draw(bucket);
                }
                if (bucket->numTris == 0) {
                    sOpaqueStats[0]++;
                }
                vbase = bucket->verts;
                vcount = &bucket->numVerts;
                stamp = ++sNativeStamp; // Corner indices are the bucket's
                sOpaquePending = TRUE;
                NR_STEP(ws);
            }
            out = &bucket->indices[bucket->numTris++ * 3];
            directTris++;
        } else if (batchKey == batchedKey && sBatchCount > 0 && batch_has_room()) {
            out = &sBatchIndices[sBatchCount++ * 3];
        } else {
            u32 ws = NR_STEP(WS_BUCKET);
            out = batch_triangle(&state);
            NR_STEP(ws);
            batchedKey = batchKey;
            if (sBatchGeneration != generation) {
                generation = sBatchGeneration;
                stamp = ++sNativeStamp;
            }
        }
        for (k = 0; k < 3; k++) {
            u32 cn = tc[k];
            const RspVertex *in;
            GfxVertex *v;
            TexCoords uv;
            u16 index;
            if (sNativeCornerStamp[cn] == stamp) {
                out[k] = sNativeCornerIndex[cn];
                continue;
            }
            index = (u16) (*vcount)++;
            sNativeCornerStamp[cn] = stamp;
            sNativeCornerIndex[cn] = index;
            out[k] = index;
            v = &vbase[index];
            in = &sNativeVerts[mesh->cornerVertex[cn]];
            v->x = sNativeSx[mesh->cornerVertex[cn]];
            v->y = sNativeSy[mesh->cornerVertex[cn]];
            v->z = in->z;
            v->w = in->w;
            __builtin_memcpy(&v->r, &in->rgba, 4);
            uv.texCoords = mesh->cornerUv[cn];
            if (axisFast) {
                // Power of two sizes: tex_axis_coord's sum, with the axes held in registers.
                v->u0 = (float) uv.u * su0 - ou0;
                v->v0 = (float) uv.v * sv0 - ov0;
            } else if (tex0) {
                v->u0 = tex_axis_coord(&u0, uv.u);
                v->v0 = tex_axis_coord(&v0, uv.v);
            } else {
                v->u0 = v->v0 = 0.0f;
            }
            if (tex1) {
                v->u1 = tex_axis_coord(&u1, uv.u);
                v->v1 = tex_axis_coord(&v1, uv.v);
            } else if (zeroTex1) {
                v->u1 = v->v1 = 0.0f;
            }
        }
    }
    if (directTris > 0) {
        prof_count(PROF_TRIANGLES, directTris);
        sMix.kinds[sDrawKind].tris += directTris;
    }
    sTriStateValid = FALSE;
    return 2;
}

/* The record (native_record_body) with its steps timed from its entry (P61 M2, DKR_WALK_STEPS). */
static NOINLINE HOT s32 native_record(const Gfx *dl, s32 remaining, u32 id) {
    u32 ws = walk_step(WS_ENTRY);
    s32 used = native_record_body(dl, remaining, id, 0);
    walk_step(ws);
    return used;
}

/******************************** Wave tiles on the GPU (P65 rank 3) ********************************/

/*
 * DKR_WAVE_SHADER (port_drawtag.h PORT_WAVE_TAG, port/3ds/waves.v.pica). waves_render leaves the heights and colours of
 * the see-through water's high detail tiles to the renderer. Each tile comes as a tag and its record, then its strips
 * (N64 commands or native records). Here a tile is either drawn from a mesh of its own (made once a level: the grid,
 * the height table indices as the level started, the colour bytes), the GPU's vertex shader doing the game's sums
 * (gfx_waves.h), and its strips skipped; or, near the camera (the guard band), off screen tests, the reference
 * renderer and the rest, the game works the vertices out now (port_wave_tile_cpu) and the strips are walked as before.
 *
 * DKR_WAVE_SHADER_CHECK=1: every tile goes the CPU way, and its vertices as the game made them are compared with
 * gfx_wave_eval on the tile's mesh and values (the shader's sums, checked against waves.v.pica on the PC by
 * port/tools/pica_wave_check.py): the log line every 600 frames gives how many differ. =2 is the same with the index
 * offset broken on purpose (rule K6): most vertices must differ.
 */
#define WAVE_MESHES 64
#define WAVE_MAX_SUB 11
typedef struct WaveMesh {
    void *mesh; // NULL: unused
    u32 version, key;
    s16 block, quadrant, sub, pad;
} WaveMesh;
static WaveMesh sWaveMeshes[WAVE_MESHES];
static u32 sWaveMeshNext, sWaveMeshUsed;
static u32 sWaveTablesSent; // The version of the tables the backend has (0: none)
static s32 sWaveOn;         // This frame's DKR_WAVE_SHADER, with GPU vertex maths and a wave program that draws
static u32 sWaveStats[4];   // Tiles drawn by the GPU, left out, left to the CPU, meshes made
static u32 sWaveCheckStats[4]; // DKR_WAVE_SHADER_CHECK: vertices compared, differing, worst height, worst colour
static u32 sWaveCheckCpu;     // DKR_WAVE_SHADER_CHECK: vertices port_wave_tile_cpu makes differently from the game

static COLD void wave_drop_all(void) {
    s32 i;
    for (i = 0; i < WAVE_MESHES; i++) {
        if (sWaveMeshes[i].mesh != NULL) {
            gfx_split_mesh_free(sWaveMeshes[i].mesh);
        }
    }
    __builtin_memset(sWaveMeshes, 0, sizeof(sWaveMeshes));
    sWaveMeshUsed = 0;
    sWaveTablesSent = 0;
}

/* At a frame's start, after the switches: this frame's wave switch; the meshes go with it off. */
static void wave_frame_start(void) {
    sWaveOn = sWaveSwitch && sGpuTransform && gfxb_wave_shader_ok();
    if (sWaveMeshUsed > 0 && !sWaveOn) {
        gfx_split_drain(); // As track_frame_start: frees go through the backend's frame slot
        wave_drop_all();
    }
}

static COLD void wave_log_600(void) {
    if ((sWaveStats[0] | sWaveStats[1] | sWaveStats[2]) != 0) {
        plat_log("wave shader: %u tiles drawn by the GPU, %u left out, %u by the CPU, %u meshes made (600 frames)",
                 (unsigned) sWaveStats[0], (unsigned) sWaveStats[1], (unsigned) sWaveStats[2], (unsigned) sWaveStats[3]);
        __builtin_memset(sWaveStats, 0, sizeof(sWaveStats));
    }
    if (sWaveCheckStats[0] != 0) {
        plat_log("wave shader check%s: %u vertices against the game's own loop: the shader's sums differ on %u (worst "
                 "height %u, worst colour %u), the CPU way on %u",
                 sWaveCheck == 2 ? " (broken on purpose, K6)" : "", (unsigned) sWaveCheckStats[0],
                 (unsigned) sWaveCheckStats[1], (unsigned) sWaveCheckStats[2], (unsigned) sWaveCheckStats[3],
                 (unsigned) sWaveCheckCpu);
        __builtin_memset(sWaveCheckStats, 0, sizeof(sWaveCheckStats));
        sWaveCheckCpu = 0;
    }
}

static GfxModelVertex sWaveMeshVerts[(WAVE_MAX_SUB + 1) * (WAVE_MAX_SUB + 1)];
static u16 sWaveMeshIndices[WAVE_MAX_SUB * WAVE_MAX_SUB * 6];

/*
 * DKR_WAVE_SHADER_CHECK: the tile's vertices as the game's own loop made them (it stays on with the check) against the
 * shader's sums on the tile's mesh and values (gfx_wave_eval), and against port_wave_tile_cpu (the renderer's CPU way).
 * Counts: [0] vertices, [1] shader sums differing, [2] worst height, [3] worst colour step, [4] CPU way differing.
 */
static Vertex sWaveCheckVerts[(WAVE_MAX_SUB + 1) * (WAVE_MAX_SUB + 1)];
static COLD void wave_check(const PortWaveTile *t) {
    const float *heights, *scales;
    float unif[16];
    int count;
    s32 n, i;
    const Vertex *gv = (const Vertex *) t->verts;
    if (gv == NULL || t->sub > WAVE_MAX_SUB || port_wave_tables(&heights, &count, &scales) != t->version ||
        (n = port_wave_tile_mesh(t, sWaveMeshVerts, sWaveMeshIndices)) <= 0) {
        return;
    }
    __builtin_memcpy(unif, t->unif, sizeof(unif));
    if (sWaveCheck == 2) {
        unif[0] = (float) (((s32) unif[0] + 1) % (s32) unif[1]); // K6: every index one step on
    }
    port_wave_tile_cpu(t, sWaveCheckVerts);
    {
        u32 differBefore = sWaveCheckStats[1] + sWaveCheckCpu;
        for (i = 0; i < n; i++) {
            const GfxModelVertex *m = &sWaveMeshVerts[i];
            s16 y;
            u8 rgba[4];
            u32 dy, dc = 0, k;
            gfx_wave_eval(m->x, m->y, m->one, m->u, m->v, m->r, unif, heights, scales, &y, rgba);
            dy = (u32) (y > gv[i].y ? y - gv[i].y : gv[i].y - y);
            for (k = 0; k < 4; k++) {
                u8 c = k == 0 ? gv[i].r : k == 1 ? gv[i].g : k == 2 ? gv[i].b : gv[i].a;
                u32 d = (u32) (rgba[k] > c ? rgba[k] - c : c - rgba[k]);
                dc = d > dc ? d : dc;
            }
            if (m->x != gv[i].x || m->z != gv[i].z) {
                dc = 999;
            }
            sWaveCheckStats[0]++;
            if (dy | dc) {
                sWaveCheckStats[1]++;
                sWaveCheckStats[2] = dy > sWaveCheckStats[2] ? dy : sWaveCheckStats[2];
                sWaveCheckStats[3] = dc > sWaveCheckStats[3] ? dc : sWaveCheckStats[3];
            }
            if (__builtin_memcmp(&sWaveCheckVerts[i].y, &gv[i].y, 2) != 0 ||
                __builtin_memcmp(&sWaveCheckVerts[i].r, &gv[i].r, 4) != 0) {
                sWaveCheckCpu++;
            }
        }
        plat_check_report("wave shader", sWaveCheckStats[1] + sWaveCheckCpu != differBefore); // P59 E: the race's chk
    }
}

/* The tile the CPU way: its vertices worked out now (with the check on, the game's loop already did), its strips
 * walked (after the record). */
static COLD s32 wave_cpu(const PortWaveTile *t) {
    if (UNLIKELY(sWaveCheck)) {
        wave_check(t);
    } else {
        port_wave_tile_cpu(t, NULL);
    }
    sWaveStats[2]++;
    return 1;
}

/* The tile's mesh, made if it isn't yet. */
static WaveMesh *wave_mesh_for(const PortWaveTile *t) {
    WaveMesh *e;
    s32 i, n;
    for (i = 0; i < WAVE_MESHES; i++) {
        e = &sWaveMeshes[i];
        if (e->mesh != NULL && e->key == t->meshKey && e->block == t->block && e->quadrant == t->quadrant &&
            e->sub == t->sub) {
            if (e->version == t->version) {
                return e;
            }
            gfx_split_mesh_free(e->mesh); // Another level's (or the same level loaded again)
            e->mesh = NULL;
            sWaveMeshUsed--;
        }
    }
    n = port_wave_tile_mesh(t, sWaveMeshVerts, sWaveMeshIndices);
    if (n <= 0) {
        return NULL;
    }
    e = NULL;
    for (i = 0; i < WAVE_MESHES; i++) {
        if (sWaveMeshes[i].mesh == NULL) {
            e = &sWaveMeshes[i];
            break;
        }
    }
    if (e == NULL) {
        e = &sWaveMeshes[sWaveMeshNext++ % WAVE_MESHES]; // Full: the oldest made goes
        gfx_split_mesh_free(e->mesh);
        e->mesh = NULL;
        sWaveMeshUsed--;
    }
    e->mesh = gfxb_mesh_create(sWaveMeshVerts, n, sWaveMeshIndices, t->sub * t->sub * 6);
    if (e->mesh == NULL) {
        return NULL;
    }
    e->version = t->version;
    e->key = t->meshKey;
    e->block = t->block;
    e->quadrant = t->quadrant;
    e->sub = t->sub;
    sWaveMeshUsed++;
    sWaveStats[3]++;
    return e;
}

/*
 * The PORT_WAVE_TAG at dl[-1], its record's no-op at dl[0]: draws the tile on the GPU and returns the words to skip
 * (the record and the strips), or has its vertices made and returns 1 (the strips are walked).
 */
static NOINLINE s32 native_wave(const Gfx *dl, s32 remaining) {
    const PortWaveTile *t;
    WaveMesh *e;
    GfxDrawState state;
    GfxModelParams params;
    const Tile *tiles;
    float(*m)[4];
    s32 verdict, fog, textured = TRUE, slots;
    s16 boxMin[3], boxMax[3];

    if (remaining < 1) {
        return 0;
    }
    t = (const PortWaveTile *) (uintptr_t) dl[0].words.w1;
    if (t == NULL) {
        return 1;
    }
    if (!sWaveOn || UNLIKELY(sWaveCheck) || g.billboard || UNLIKELY(sTracing) || UNLIKELY(sAuditFrame | sGxBigOn) ||
        UNLIKELY(gGfxSweep) || REF_ACTIVE() || t->skip < 2 || t->skip > remaining || t->sub < 1 ||
        t->sub > WAVE_MAX_SUB) {
        return wave_cpu(t);
    }
    // The strips' material: a native record's, or the walk's settings
    if ((dl[1].words.w1 & 0xFFFF0000) == PORT_NDRAW_TAG && dl[1].words.w0 == dl[-1].words.w0) {
        NMat *mat = &sNMats[dl[1].words.w1 & (NMAT_MAX - 1)];
        if (remaining < 4 || !mat->valid || !nmat_textures_ok(mat)) {
            return wave_cpu(t);
        }
        state = mat->state;
        tiles = mat->tiles;
        fog = mat->fog;
        textured = (dl[3].words.w0 >> 16) & 1;
    } else {
        if (!sTriStateValid) {
            build_draw_state(&sTriState, FALSE);
            sTriStateValid = TRUE;
        }
        state = sTriState;
        tiles = g.tiles;
        fog = (g.geometryMode & G_FOG) != 0;
    }
    m = g.matrices[g.curMatrix];
    if (fog || (m[0][3] == 0.0f && m[1][3] == 0.0f && m[2][3] == 0.0f)) {
        return wave_cpu(t); // The shader has no fog (the see-through water turns it off); a flat matrix: the CPU's
    }
    model_params_matrix(m, &params);
    boxMin[0] = 0;
    boxMin[2] = 0;
    boxMax[0] = (s16) (t->boxX < 32000.0f ? t->boxX : 32000.0f);
    boxMax[2] = (s16) (t->boxZ < 32000.0f ? t->boxZ : 32000.0f);
    boxMax[1] = (s16) (t->boxY < 32000.0f ? t->boxY : 32000.0f);
    boxMin[1] = (s16) -boxMax[1];
    verdict = gfxb_model_check(params.mtx, boxMin, boxMax);
    if (verdict == GFX_MODEL_CPU) {
        return wave_cpu(t);
    }
    // The vertex slots the strips' loads would have filled: no longer what they held.
    slots = (t->sub + 1) * 2;
    if (sAnyPending) {
        forget_slots(0, slots);
    }
    g.vertexIndex = 0;
    g.flatVerts &= ~((1ULL << slots) - 1);
    if (verdict == GFX_MODEL_HIDDEN) {
        sWaveStats[1]++;
        return t->skip;
    }
    e = wave_mesh_for(t);
    if (e == NULL) {
        return wave_cpu(t);
    }
    if (sTrackPending) {
        track_flush();
    }
    flush_batch(); // What came before goes first, then the tile's values, then its draw
    if (sWaveTablesSent != t->version) {
        GfxWaveTable *tab;
        const float *heights, *scales;
        int count;
        if (port_wave_tables(&heights, &count, &scales) != t->version || count > GFX_WAVE_TABLE_MAX) {
            return wave_cpu(t);
        }
        tab = (GfxWaveTable *) remote_begin(gfxb_wave_table_call, sizeof(GfxWaveTable));
        if (tab == NULL) {
            return wave_cpu(t);
        }
        tab->count = count;
        __builtin_memcpy(tab->scales, scales, sizeof(tab->scales));
        __builtin_memset(tab->heights, 0, sizeof(tab->heights));
        __builtin_memcpy(tab->heights, heights, (size_t) count * sizeof(float));
        remote_end(tab);
        sWaveTablesSent = t->version;
    }
    {
        float *u = (float *) remote_begin(gfxb_wave_tile_call, sizeof(float) * 16);
        if (u == NULL) {
            return wave_cpu(t);
        }
        __builtin_memcpy(u, t->unif, sizeof(float) * 16);
        remote_end(u);
    }
    if (!textured) {
        state.textures[0] = NULL;
        state.textures[1] = NULL;
    }
    state.flat = 0;
    state.cullMode = 0; // The game's wave triangles are all BACKFACE_DRAW
    model_params_tiles(&state, tiles, FALSE, 0, 0, &params);
    params.pad[1] = GFX_MODEL_PROG_WAVES;
    mesh_part(&state, &params, e->mesh, 0, t->sub * t->sub * 2);
    flush_mesh_batch(); // A tile a draw: the next one has its own values
    sMix.kinds[sDrawKind].verts += (unsigned long) ((t->sub + 1) * (t->sub + 1));
    sObjTris[sDrawObj] += t->sub * t->sub * 2;
    sWaveStats[0]++;
    return t->skip;
}

/* P55 S4 (DKR_FLAT_FRAME): the flat dispatcher's record, with no step marks, census notes, kart counts or remote
 * vertex maths (native_record_body with flat = 1). Not in .text.hot.game since build 12: DKR_FLAT_FRAME is off on both
 * consoles (Bench 5 run 62 inconclusive), so default frames never run it, and its 7.5 KB stretched hot_span's tripwire. */
static NOINLINE s32 native_record_flat(const Gfx *dl, s32 remaining, u32 id) {
    return native_record_body(dl, remaining, id, 1);
}

#include "gfx_kart_kit.inc" // P77 kart kit (DKR_KART_KIT): a racer's opaque pass as one record (PORT_KART_TAG)

#include "gfx_water_kit.inc" // P93 item 6: the water kit (PORT_WATER_TAG), track boxes off the screen

#include "gfx_core1_kit.inc" // P93: parts of both kits on the backend's thread (DKR_KIT_CORE1)

#include "gfx_track_kit.inc" // P93 item 8: the track kit (PORT_TRACK_KIT_TAG)

/******************************** RDP rectangles ********************************/

static void screen_to_clip(GfxVertex *v, float sx, float sy) {
    v->x = sx / (GFX_SCREEN_WIDTH / 2.0f) - 1.0f;
    v->y = 1.0f - sy / (GFX_SCREEN_HEIGHT / 2.0f);
    v->z = -1.0f;
    v->w = 1.0f;
}

/*
 * P80 H (DKR_HUD_BATCH, proposals/3ds-sprite-hud-waves-cuts-p80-plan.md section 3): the HUD's texture rectangles
 * batched. Each rectangle has its own small texture (a digit, an icon) and coloured text its own primitive colour, so
 * each was a draw of two triangles. A HUD rectangle's texture goes in a pinned atlas page (never reset in a race; one
 * that doesn't fit is drawn the old way) and its corners' coordinates are moved there, and its colour goes in its
 * corners (fold_colour): the HUD's rectangles then share one state. The rectangles keep their order in the batch.
 * DKR_HUD_BATCH_CHECK=1 (test builds): each atlas rectangle's four corner texels and centre texel are read from the
 * page at the new coordinates and from the texture at the old ones and compared, and a folded rectangle's corners
 * against the colour they replaced; "hud batch" chk cell, a log line every 600 frames. =2 (rule K6): one placement is
 * read a texel to the right in the compare, once in each race (kept armed until a compare differs).
 */
static unsigned long sHudStats[5]; // Rectangles drawn from a page, declined, colours folded, checks, wrong
static u32 sHudBreakEpoch = ~0u;
static u32 sHudShown;

static NOINLINE COLD void hud_batch_check(const GfxTexture *tex, const GfxTexture *page, const GfxVertex *before,
                                          const GfxVertex *after, s32 folded, u32 rgba, s32 keepAlpha) {
    static const float kAt[5][2] = { { 0.02f, 0.02f }, { 0.98f, 0.02f }, { 0.02f, 0.98f }, { 0.98f, 0.98f },
                                     { 0.5f, 0.5f } };
    s32 i, wrong = 0, breakIt = sHudBatchCheck == 2 && sHudBreakEpoch != plat_checks_epoch();
    const char *what = NULL;
    if (page != NULL) {
        // Points just inside the rectangle (its corners and centre), as bilinear weights of the four corners
        for (i = 0; i < 5; i++) {
            float a = kAt[i][0], b = kAt[i][1];
            float ou = (1 - a) * (1 - b) * before[0].u0 + a * (1 - b) * before[1].u0 + (1 - a) * b * before[2].u0 +
                       a * b * before[3].u0;
            float ov = (1 - a) * (1 - b) * before[0].v0 + a * (1 - b) * before[1].v0 + (1 - a) * b * before[2].v0 +
                       a * b * before[3].v0;
            float nu = (1 - a) * (1 - b) * after[0].u0 + a * (1 - b) * after[1].u0 + (1 - a) * b * after[2].u0 +
                       a * b * after[3].u0;
            float nv = (1 - a) * (1 - b) * after[0].v0 + a * (1 - b) * after[1].v0 + (1 - a) * b * after[2].v0 +
                       a * b * after[3].v0;
            if (breakIt) {
                nu += 1.0f / ATLAS_SIZE; // Rule K6: one texel to the right
            }
            if (tex_texel_at(tex, ou, ov) != tex_texel_at(page, nu, nv)) {
                wrong = 1, what = "texel";
            }
        }
        if (breakIt && wrong) {
            sHudBreakEpoch = plat_checks_epoch();
        }
    }
    if (folded) {
        for (i = 0; i < 4; i++) {
            u32 c;
            __builtin_memcpy(&c, &after[i].r, 4);
            if ((keepAlpha ? (c & 0x00FFFFFFu) : c) != rgba) {
                wrong = 1, what = "colour";
            }
        }
    }
    sHudStats[3]++;
    sHudStats[4] += (unsigned long) wrong;
    plat_check_report("hud batch", wrong); /* the race's checks_run / checks_wrong (CSV "chk" cells) */
    if (wrong && sHudShown < 5 && !breakIt) {
        sHudShown++;
        plat_log("hud batch check: a rectangle's %s differs from the old way's, frame %d", what, (int) sFrameCount);
    }
}

/* draw_rect's HUD rectangle (its state and corners made the old way) moved to a pinned page and its colour folded. */
static NOINLINE void hud_batch_rect(GfxDrawState *state, GfxVertex corners[4]) {
    GfxTexture *tex = state->textures[0], *page = NULL;
    GfxVertex before[4];
    u32 rgba = 0;
    s32 i, f, folded = FALSE, keepAlpha = FALSE;
    if (UNLIKELY(sHudBatchCheck)) {
        __builtin_memcpy(before, corners, sizeof(before));
    }
    if (tex != NULL && state->textures[1] == NULL) {
        float du = 0.5f / tex->width, dv = 0.5f / tex->height;
        TexCacheEntry *e;
        s32 inside = TRUE;
        for (i = 0; i < 4; i++) {
            inside &= corners[i].u0 >= -du && corners[i].u0 <= 1.0f + du && corners[i].v0 >= -dv &&
                      corners[i].v0 <= 1.0f + dv;
        }
        if (inside && (e = atlas_pinned_place(tex, &f)) != NULL) {
            float kx = (float) tex->width / ATLAS_SIZE, ky = (float) tex->height / ATLAS_SIZE;
            float ox = (float) e->atlasX[f] / ATLAS_SIZE, oy = (float) e->atlasY[f] / ATLAS_SIZE;
            page = &sAtlas[e->atlasState[f] - ATLAS_PAGE0].tex;
            for (i = 0; i < 4; i++) {
                corners[i].u0 = corners[i].u0 * kx + ox;
                corners[i].v0 = corners[i].v0 * ky + oy;
            }
            state->textures[0] = page;
            sHudStats[0]++;
            sAtlasPinnedStats[0]++;
        } else {
            sHudStats[1]++;
        }
    }
    if (!state->fogEnabled && fold_colour(state, FALSE, &rgba, &keepAlpha)) {
        for (i = 0; i < 4; i++) {
            __builtin_memcpy(&corners[i].r, &rgba, 4);
        }
        folded = TRUE;
        sHudStats[2]++;
    }
    if (UNLIKELY(sHudBatchCheck) && (page != NULL || folded)) {
        hud_batch_check(tex, page, before, corners, folded, rgba, keepAlpha);
    }
}

/* The HUD batch's log line, every 600 frames while it is on. */
static COLD void hud_batch_log(void) {
    plat_log("hud batch: %lu rectangles from a pinned page, %lu declined, %lu colours folded; %lu textures found no "
             "room in a pinned page; checks %lu, wrong %lu",
             sHudStats[0], sHudStats[1], sHudStats[2], sAtlasPinnedStats[1], sHudStats[3], sHudStats[4]);
    __builtin_memset(sHudStats, 0, sizeof(sHudStats));
}

static HOT void draw_rect(float x0, float y0, float x1, float y1, float s0, float t0, float s1, float t1, s32 flip,
                      s32 textured) {
    GfxDrawState state;
    GfxVertex corners[4];
    u16 first[4], *out;
    s32 i;
    float w0 = 1.0f, h0 = 1.0f, w1 = 1.0f, h1 = 1.0f, shift0 = 0.0f, shift1 = 0.0f;
    Tile *tile = &g.tiles[g.rdpHalf1 & 7];
    Tile *tile1 = &g.tiles[(g.rdpHalf1 + 1) & 7];

    if (sRectOverride) {
        tile = &sRectTiles[0];
        tile1 = &sRectTiles[1];
    }
    build_draw_state(&state, TRUE);
    if (!textured) {
        state.textures[0] = NULL;
        state.textures[1] = NULL;
    } else if (x0 > 1.0f || x1 < GFX_SCREEN_WIDTH - 1.0f) {
        // Narrower than the screen: on a wide screen it keeps its size even where it ends at an edge (gfx_flat_x).
        state.flat = GFX_FLAT_PLACED;
    }
    if (state.textures[0] != NULL) {
        w0 = state.textures[0]->width;
        h0 = state.textures[0]->height;
        shift0 = texel_centre_shift(state.textures[0]);
    }
    if (state.textures[1] != NULL) {
        w1 = state.textures[1]->width;
        h1 = state.textures[1]->height;
        shift1 = texel_centre_shift(state.textures[1]);
    }
    screen_to_clip(&corners[0], x0, y0);
    screen_to_clip(&corners[1], x1, y0);
    screen_to_clip(&corners[2], x0, y1);
    screen_to_clip(&corners[3], x1, y1);
    for (i = 0; i < 4; i++) {
        float s = (i & 1) ? s1 : s0;
        float t = (i & 2) ? t1 : t0;
        if (flip) {
            s = (i & 2) ? s1 : s0;
            t = (i & 1) ? t1 : t0;
        }
        corners[i].u0 = (s - tile->uls * 0.25f + shift0) / w0;
        corners[i].v0 = (t - tile->ult * 0.25f + shift0) / h0;
        corners[i].u1 = (s - tile1->uls * 0.25f + shift1) / w1;
        corners[i].v1 = (t - tile1->ult * 0.25f + shift1) / h1;
        corners[i].r = corners[i].g = corners[i].b = corners[i].a = 255;
    }
    state.cullMode = 0;
    if (UNLIKELY(sHudBatch) && sDrawKind == PORT_DRAW_HUD && !UNLIKELY(sTracing)) {
        hud_batch_rect(&state, corners);
    }
    batch_reserve(&state, 2, 4);
    for (i = 0; i < 4; i++) {
        GfxVertex *v;
        first[i] = batch_vertex(&v);
        *v = corners[i];
    }
    out = &sBatchIndices[sBatchCount++ * 3];
    out[0] = first[0];
    out[1] = first[2];
    out[2] = first[1];
    out = &sBatchIndices[sBatchCount++ * 3];
    out[0] = first[1];
    out[1] = first[2];
    out[2] = first[3];
}

/* A rectangle's x (10.2 fixed point), read as signed: the game's x past the left edge wraps to 1023 and down, and the
 * port has it draw there (src/rcp_dkr.c, src/font.c), where the wide screen shows it. On the N64 screen both are off
 * the screen, and nothing the game draws starts 512 pixels or more to the right. */
static inline float rect_x(u32 field) {
    return (s32) ((field & 0xFFF) ^ 0x800) - 0x800;
}

static NOINLINE HOT void texture_rectangle(u32 w0, u32 w1, s32 flip) {
    float ulx = rect_x(w1 >> 12) * 0.25f;
    // The width, not the right edge, read as is: a rectangle across 512 pixels (the HUD sliding in from the right)
    // would otherwise turn around and cover the screen.
    float lrx = ulx + (((w0 >> 12) - (w1 >> 12)) & 0xFFF) * 0.25f;
    float lry = (w0 & 0xFFF) * 0.25f;
    float uly = (w1 & 0xFFF) * 0.25f;
    s32 tile = (w1 >> 24) & 7;
    float s = (s16) (g.rdpHalf1 >> 16) * (1.0f / 32.0f);
    float t = (s16) (g.rdpHalf1 & 0xFFFF) * (1.0f / 32.0f);
    float dsdx = (s16) (g.rdpHalf2 >> 16) * (1.0f / 1024.0f);
    float dtdy = (s16) (g.rdpHalf2 & 0xFFFF) * (1.0f / 1024.0f);
    float s1, t1;

    if (cycle_type() == G_CYC_COPY) {
        // Copy mode draws 4 pixels per step along x and includes the last column/row.
        if (flip) {
            dtdy *= 0.25f;
        } else {
            dsdx *= 0.25f;
        }
        lrx += 1.0f;
        lry += 1.0f;
    }
    if (flip) {
        // Flipped, s steps down the rectangle (by DsDx) and t across it (by DtDy).
        s1 = s + dsdx * (lry - uly);
        t1 = t + dtdy * (lrx - ulx);
    } else {
        s1 = s + dsdx * (lrx - ulx);
        t1 = t + dtdy * (lry - uly);
    }
    // draw_rect looks the tiles up through rdpHalf1, so stash the tile number there.
    g.rdpHalf1 = tile;
    draw_rect(ulx, uly, lrx, lry, s, t, s1, t1, flip, TRUE);
}

static NOINLINE void fill_rect_at(s32 ulx, s32 uly, s32 lrx, s32 lry);
static NOINLINE void fill_rectangle(u32 w0, u32 w1) {
    fill_rect_at((w1 >> 14) & 0x3FF, (w1 >> 2) & 0x3FF, (w0 >> 14) & 0x3FF, (w0 >> 2) & 0x3FF);
}

static NOINLINE void fill_rect_at(s32 ulx, s32 uly, s32 lrx, s32 lry) {
    s16 rect[4];
    u32 cyc = cycle_type();

    if (cyc == G_CYC_FILL || cyc == G_CYC_COPY) {
        lrx++;
        lry++;
    }
    rect[0] = ulx;
    rect[1] = uly;
    rect[2] = lrx;
    rect[3] = lry;
    // Clip to the scissor. In fill and copy modes the RDP includes the scissor's right edge column, and DKR relies on
    // that: it clears the screen with the scissor at 319, then draws the scene with it at 320.
    if (rect[0] < g.scissor[0]) rect[0] = g.scissor[0];
    if (rect[1] < g.scissor[1]) rect[1] = g.scissor[1];
    if (rect[2] > scissor_right(cyc)) rect[2] = scissor_right(cyc);
    if (rect[3] > g.scissor[3]) rect[3] = g.scissor[3];
    if (rect[2] <= rect[0] || rect[3] <= rect[1]) {
        return;
    }
    if (cyc == G_CYC_FILL) {
        u32 part;
        flush_batch();
        part = walk_switch(WALK_DRAWS);
        if (g.colorImage == g.depthImage) {
            OPAQUE_FLUSH();
            gfx_split_clear_depth(rect);
            REF_CALL(refb_clear_depth(rect));
        } else {
            u32 c = rgba5551_to_8888(g.fillColor >> 16);
            OPAQUE_FLUSH();
            gfx_split_clear_color(rect, c & 0xFF, (c >> 8) & 0xFF, (c >> 16) & 0xFF, 255);
            REF_CALL(refb_clear_color(rect, c & 0xFF, (c >> 8) & 0xFF, (c >> 16) & 0xFF, 255));
        }
        walk_switch(part);
        return;
    }
    if (g.colorImage == g.depthImage) {
        return;
    }
    g.rdpHalf1 = 0;
    draw_rect(rect[0], rect[1], rect[2], rect[3], 0, 0, 0, 0, FALSE, FALSE);
}

/******************************** Display list ********************************/

/* F3D defines its immediate opcodes as negative numbers. */

static void set_other_mode(u32 *mode, u32 shift, u32 len, u32 data) {
    u32 mask = ((1u << len) - 1) << shift;
    *mode = (*mode & ~mask) | (data & mask);
}

static void run_dl(const Gfx *dl, s32 maxCommands);
static void run_command_list(const Gfx *dl, s32 maxCommands, s32 depth);

/*
 * Per opcode: the walk part its time goes to (bits 0-2, WALK_COMMANDS unless listed) and whether it leaves what
 * build_draw_state builds alone (OP_KEEPS_STATE), so the walk reads one byte a command instead of running two
 * switches. Viewport and matrix changes don't change the draw state (culling is set per triangle), and of
 * G_MOVEWORD only G_MW_FOG does, which its case handles.
 */
#define OP_KEEPS_STATE 8
static const u8 sOpInfo[256] = {
    [OP(G_SPNOOP)] = OP_KEEPS_STATE,
    [OP(G_NOOP)] = OP_KEEPS_STATE,
    [OP(G_RDPLOADSYNC)] = OP_KEEPS_STATE,
    [OP(G_RDPPIPESYNC)] = OP_KEEPS_STATE,
    [OP(G_RDPTILESYNC)] = OP_KEEPS_STATE,
    [OP(G_RDPFULLSYNC)] = OP_KEEPS_STATE,
    [OP(G_MOVEMEM)] = OP_KEEPS_STATE,
    [OP(G_POPMTX)] = OP_KEEPS_STATE,
    [OP(G_DL)] = OP_KEEPS_STATE,
    [OP(G_DMADL)] = OP_KEEPS_STATE,
    [OP(G_ENDDL)] = OP_KEEPS_STATE,
    [OP(G_MOVEWORD)] = OP_KEEPS_STATE,
    [OP(G_MTX)] = OP_KEEPS_STATE | WALK_MATRICES,
    [OP(G_VTX)] = OP_KEEPS_STATE | WALK_VERTICES,
    [OP(G_TRIN)] = OP_KEEPS_STATE | WALK_TRIANGLES,
    [OP(G_TEXRECT)] = WALK_RECTS,
    [OP(G_TEXRECTFLIP)] = WALK_RECTS,
    [OP(G_FILLRECT)] = WALK_RECTS,
};

/* The traced frame's log of a command. */
static COLD void trace_command(s32 depth, u32 w0, u32 w1) {
    plat_log("%*s%08X %08X", (int) (depth * 2), "", (unsigned) w0, (unsigned) w1);
}

/*
 * Whether a display list call's target can't be a display list: not word aligned, or in the unmapped first 64 KB. The
 * N64 masks such an address and reads whatever is there; here it would be a crash (bug reports #178 and #181, both on
 * the first frame after a menu level load). The list holding the call is garbage too, so the caller stops reading it.
 */
static inline s32 bad_list_address(u32 addr) {
    return (addr & 3) != 0 || addr < 0x10000;
}

static COLD void log_bad_list_address(u32 addr, const Gfx *where) {
    static s32 sLastLogged = -1;
    if (sLastLogged != sFrameCount) {
        sLastLogged = sFrameCount;
        plat_log("renderer: skipped a display list at bad address %08X, called from %p (%08X %08X), frame %d",
                 (unsigned) addr, (const void *) where, (unsigned) where->words.w0, (unsigned) where->words.w1,
                 (int) sFrameCount);
    }
}

/*
 * G_DL and G_DMADL: runs the called list (up to DL_STACK_SIZE deep) and returns whether the calling list is done
 * (G_DL without a push, or a call to an address that can't be a list). Out of line so that the command loop holds
 * no test of the depth, which never changes within it: the compiler would otherwise unswitch the loop on it, into
 * two copies of the whole loop.
 */
#ifdef PORT_NATIVE_OPS
/*
 * The game's fixed lists (its gs* tables: render modes, menu and HUD settings, and the texture and sprite lists made
 * at load time while native ops were off) hold N64 commands. Each is turned into native ops once, in place, the
 * first time a frame calls it: the same number of words, the syncs becoming no-ops. Lists inside the frame buffers
 * (gDisplayLists) are the frame's own and are left alone.
 */
#define NOP_STATIC_SLOTS 4096
static const Gfx *sNopStatic[NOP_STATIC_SLOTS];
extern Gfx *gDisplayLists[];
extern s32 gPortDlBytes;

static s32 in_frame_buffers(const Gfx *dl) {
    s32 k;
    for (k = 0; k < PORT_DL_BUFFERS; k++) {
        const u8 *b = (const u8 *) gDisplayLists[k];
        if (b != NULL && (const u8 *) dl >= b && (const u8 *) dl < b + gPortDlBytes) {
            return TRUE;
        }
    }
    return FALSE;
}

/* One N64 state command as a native op; FALSE for any other command (left as it is). */
static s32 nop_from_n64(u32 w0, u32 w1, Gfx *out) {
    u32 op = w0 >> 24, k;
    switch (op) {
        case OP(G_RDPPIPESYNC):
        case OP(G_RDPLOADSYNC):
        case OP(G_RDPTILESYNC):
        case OP(G_RDPFULLSYNC):
            out->words.w0 = (u32) G_NOOP << 24;
            out->words.w1 = 0;
            return TRUE;
        case OP(G_SETGEOMETRYMODE):
            out->words.w0 = NOP_W0(NOP_GEOM_SET, 0);
            out->words.w1 = w1;
            return TRUE;
        case OP(G_CLEARGEOMETRYMODE):
            out->words.w0 = NOP_W0(NOP_GEOM_CLR, 0);
            out->words.w1 = w1;
            return TRUE;
        case OP(G_SETOTHERMODE_H):
        case OP(G_SETOTHERMODE_L):
            out->words.w0 = NOP_W0(op == OP(G_SETOTHERMODE_H) ? NOP_OMH : NOP_OML, w0 & 0xFFFF);
            out->words.w1 = w1;
            return TRUE;
        case OP(G_RDPSETOTHERMODE):
            out->words.w0 = NOP_W0(NOP_OMALL, 0);
            out->words.w1 = port_nop_intern(0, w0 & 0x00FFFFFF, w1);
            return TRUE;
        case OP(G_SETCOMBINE):
            out->words.w0 = NOP_W0(NOP_COMBINE, 0);
            out->words.w1 = port_nop_intern(1, w0 & 0x00FFFFFF, w1);
            return TRUE;
        case OP(G_SETPRIMCOLOR):
            out->words.w0 = NOP_W0(NOP_PRIM, w0 & 0xFFFF);
            out->words.w1 = w1;
            return TRUE;
        case OP(G_SETENVCOLOR):
        case OP(G_SETBLENDCOLOR):
        case OP(G_SETFOGCOLOR):
        case OP(G_SETFILLCOLOR):
            k = (op == OP(G_SETENVCOLOR)) ? 0 : (op == OP(G_SETBLENDCOLOR)) ? 1 : (op == OP(G_SETFOGCOLOR)) ? 2 : 3;
            out->words.w0 = NOP_W0(NOP_COLOR, k);
            out->words.w1 = w1;
            return TRUE;
        case OP(G_SETSCISSOR): {
            u32 x0 = (w0 >> 12) & 0xFFF, y0 = w0 & 0xFFF, x1 = (w1 >> 12) & 0xFFF, y1 = w1 & 0xFFF;
            out->words.w0 = NOP_W0(NOP_SCISSOR, ((w1 >> 24) & 3) << 17 | x0 << 5 | y0 >> 7);
            out->words.w1 = (y0 & 127) << 25 | x1 << 12 | y1;
            return TRUE;
        }
        case OP(G_FILLRECT):
            out->words.w0 = NOP_W0(NOP_FILLRECT, (w0 >> 2) & 0x3FF);
            out->words.w1 = ((w1 >> 14) & 0x3FF) << 20 | ((w1 >> 2) & 0x3FF) << 10 | ((w0 >> 14) & 0x3FF);
            return TRUE;
        case OP(G_SETCIMG):
        case OP(G_SETZIMG):
        case OP(G_SETTIMG):
            k = (op == OP(G_SETCIMG)) ? 0 : (op == OP(G_SETZIMG)) ? 1 : 2;
            out->words.w0 = NOP_W0(NOP_IMAGE, k << 17 | ((w0 >> 21) & 7) << 14 | ((w0 >> 19) & 3) << 12 | (w0 & 0xFFF));
            out->words.w1 = w1;
            return TRUE;
        case OP(G_SETTILE):
            out->words.w0 = NOP_W0(NOP_TILE, ((w1 >> 18) & 3) << 17 | ((w1 >> 24) & 7) << 14 | ((w0 >> 9) & 0x1FF) << 5 |
                                                 ((w0 >> 19) & 3) << 3 | ((w0 >> 21) & 7));
            out->words.w1 = (w1 & 0xF) << 27 | ((w1 >> 4) & 0xF) << 23 | ((w1 >> 8) & 3) << 21 |
                            ((w1 >> 10) & 0xF) << 17 | ((w1 >> 14) & 0xF) << 13 | ((w1 >> 20) & 0xF) << 9 | (w0 & 0x1FF);
            return TRUE;
        case OP(G_SETTILESIZE):
        case OP(G_LOADTILE):
        case OP(G_LOADBLOCK): {
            u32 a = (w0 >> 12) & 0xFFF, b = w0 & 0xFFF, c = (w1 >> 12) & 0xFFF, d = w1 & 0xFFF;
            u32 id = (op == OP(G_SETTILESIZE)) ? NOP_TILESIZE : (op == OP(G_LOADTILE)) ? NOP_LOADTILE : NOP_LOADBLOCK;
            out->words.w0 = NOP_W0(id, ((w1 >> 24) & 7) << 16 | a << 4 | ((b >> 8) & 15));
            out->words.w1 = (b & 255) << 24 | c << 12 | d;
            return TRUE;
        }
        case OP(G_LOADTLUT):
            out->words.w0 = NOPX_W0(NOPX_LOADTLUT, (w1 >> 24) & 7);
            out->words.w1 = (w1 >> 14) & 0x3FF;
            return TRUE;
        case OP(G_VTX):
            out->words.w0 = NOPX_W0(NOPX_VTX, ((w0 >> 19) & 31) << 3 | ((w0 >> 16) & 1));
            return TRUE;
        case OP(G_TRIN):
            out->words.w0 = NOPX_W0(NOPX_TRI, ((w0 >> 16) & 1) << 12 | ((w0 >> 4) & 0xFFF));
            return TRUE;
        case OP(G_MTX):
            out->words.w0 = NOPX_W0(NOPX_MTX, (w0 >> 22) & 3);
            return TRUE;
        case OP(G_MOVEMEM):
            if (((w0 >> 16) & 0xFF) != G_MV_VIEWPORT) {
                return FALSE;
            }
            out->words.w0 = NOPX_W0(NOPX_VIEWPORT, 0);
            return TRUE;
        case OP(G_PERSPNORMALIZE):
            out->words.w0 = (u32) G_NOOP << 24;
            out->words.w1 = 0;
            return TRUE;
        case OP(G_MOVEWORD):
            switch (w0 & 0xFF) {
                case G_MW_SEGMENT:
                    out->words.w0 = (u32) G_NOOP << 24;
                    out->words.w1 = 0;
                    return TRUE;
                case G_MW_FOG:
                    out->words.w0 = NOPX_W0(NOPX_FOG, 0);
                    return TRUE;
                case G_MW_BILLBOARD:
                    out->words.w0 = NOPX_W0(NOPX_BILLBOARD, 0);
                    return TRUE;
                case G_MW_MVPMATRIX:
                    out->words.w0 = NOPX_W0(NOPX_MVP, (w1 >> 6) & 3);
                    return TRUE;
                default: // The clip ratio and the rest: the renderer clips and lights by itself
                    out->words.w0 = (u32) G_NOOP << 24;
                    out->words.w1 = 0;
                    return TRUE;
            }
        case OP(G_TEXTURE): // Texture scaling and tile on/off: the renderer reads the tiles and the combiner
            out->words.w0 = (u32) G_NOOP << 24;
            out->words.w1 = 0;
            return TRUE;
        default:
            return FALSE;
    }
}

static NOINLINE void nop_static(const Gfx *list, s32 maxCommands) {
    u32 h = ((u32) (uintptr_t) list >> 3) * 2654435761u;
    u32 i, slot;
    Gfx *c;
    s32 n;
    if (!gPortNativeOps || in_frame_buffers(list)) {
        return;
    }
    for (i = 0; i < 16; i++) {
        slot = (h + i) & (NOP_STATIC_SLOTS - 1);
        if (sNopStatic[slot] == list) {
            return;
        }
        if (sNopStatic[slot] == NULL) {
            break;
        }
    }
    if (i == 16 || sNopStaticCount >= NOP_STATIC_SLOTS / 2) {
        return; // Full: drawn from the N64 commands, as ever
    }
    sNopStatic[slot] = list;
    sNopStaticCount++;
    for (c = (Gfx *) list, n = 0; maxCommands < 0 || n < maxCommands; c++, n++) {
        u32 op = c->words.w0 >> 24;
        PortCmd pc;
        s32 kind = port_cmd(c->words.w0, c->words.w1, &pc);
        if (kind == PCMD_END || (kind == PCMD_CALL && pc.flag) || n >= 1024) {
            if (op == OP(G_ENDDL)) {
                c->words.w0 = NOPX_W0(NOPX_END, 0);
                sNopStaticWords++;
            }
            break;
        }
        if (op == OP(G_DL) || op == OP(G_DMADL)) {
            // A call: a native call op (the called list is converted when it is first run)
            c->words.w0 = NOPX_W0(NOPX_CALL, op == OP(G_DMADL) ? (1 << 13 | ((c->words.w0 >> 16) & 0xFF)) : 0);
            sNopStaticWords++;
            continue;
        }
        if (op == OP(G_TEXRECT) || op == OP(G_TEXRECTFLIP)) {
            c += 2; // Its G_RDPHALF words follow
            n += 2;
            continue;
        }
        if (nop_from_n64(c->words.w0, c->words.w1, c)) {
            sNopStaticWords++;
        }
    }
}

/* A level load may free and reuse the memory of converted lists: they're forgotten then. */
void port_nop_static_forget(void) {
    __builtin_memset(sNopStatic, 0, sizeof(sNopStatic));
    sNopStaticCount = 0;
}
#endif

/******************************** Texture handles (roadmap R3, DKR_NATIVE_TEXHANDLE) ********************************/
/*
 * Every texture the game loads has a load list (material_init: its image, the load tile, the block load, the render
 * tile and its size; a colour indexed one also its palette's load). prewarm_textures runs that list once, against
 * scratch tiles and TMEM, to decode the texture at load time (P8). What the list left there is kept here, under the
 * list's address, with the cache entry the texture went to. A texture by handle (PORT_NTEX_TAG, from the game's
 * material captures) and, with the switch on, any list call to a known texture's list then put the same tiles, TMEM
 * load and palette in place without running the list's ops (handle_set), and the material captured next
 * (nmat_capture) takes the texture from the entry (handle_texture) instead of hashing the load and looking it up.
 *
 * Lifetimes. The table belongs to the walk's thread: prewarm_textures, the walk and the captures all run there. It
 * holds no texture pointers, only the cache entry's index and generation, checked at every use: a texture the cache
 * has freed since (its memory freed, swept as stale, replaced) is learned again from its list, which the game keeps
 * until it frees the texture, and which the walk would have run anyway. The frees the game reports (drop_entries)
 * drop their textures' handles in the same pass, and a lost report (a full queue) forgets the whole table, as it
 * does the remembered hashes. The backend's thread never sees a handle: draws still carry the cache's own textures,
 * freed through its queue (free_entry_later) as before.
 */

typedef struct TexHandle {
    const u8 *data;     // The texture's texels (the list's first image): for frees, and to tell the list still loads it
    Tile tile0, tile7;  // The render tile and the load tile as the list left them
    TmemLoad load;      // Its load, in TMEM slot "slot"
    __typeof__(g.timg) timg;
    const u8 *tlutAddr; // Its palette's load, when hasTlut
    u32 tlutCount;
    s32 tlutFirst;
    u16 entry;          // The cache entry the texture decoded to, while its generation is still gen
    u8 gen, slot, count, hasTlut;
    u8 sizeSet[2];      // The list set tile 0's / tile 7's size (else the tile keeps its own)
    u32 seq;            // The texture queue's position when it was learned (a later free of its memory spares it)
} TexHandle;

static TexHandle *sTexHandles; // Made with the switch's first use (192 KB): none with it off
static const Gfx *sBoundList; // The list set last (handle_set), for the next capture
static TexHandle *sBound;

static inline u32 handle_bucket(const Gfx *list) {
    return ((((u32) (uintptr_t) list >> 3) * 2654435761u) >> 24) * TEX_HANDLE_WAYS;
}

static inline TexHandle *handle_find(const Gfx *list) {
    const Gfx **k = &sTexHandleKey[handle_bucket(list)];
    s32 i;
    for (i = 0; i < TEX_HANDLE_WAYS; i++) {
        if (k[i] == list) {
            return &sTexHandles[&k[i] - sTexHandleKey];
        }
    }
    return NULL;
}

static void handle_drop(TexHandle *h) {
    sTexHandleKey[h - sTexHandles] = NULL;
    h->data = NULL;
    if (sBound == h) {
        sBound = NULL;
        sBoundList = NULL;
    }
}

static COLD void handle_forget_all(void) {
    __builtin_memset(sTexHandleKey, 0, sizeof(sTexHandleKey));
    sBound = NULL;
    sBoundList = NULL;
}

/* The game freed the texture data in [start, end) (drop_entries): the handles learned before the free (queue
 * position seq) go. */
static void handle_drop_range(const u8 *start, const u8 *end, u32 seq) {
    s32 i;
    if (sTexHandles == NULL) {
        return;
    }
    for (i = 0; i < TEX_HANDLES; i++) {
        if (sTexHandleKey[i] != NULL && sTexHandles[i].data >= start && sTexHandles[i].data < end &&
            (s32) (sTexHandles[i].seq - seq) <= 0) {
            handle_drop(&sTexHandles[i]);
        }
    }
}

static inline s32 tile_same(const Tile *a, const Tile *b) {
    return a->fmt == b->fmt && a->siz == b->siz && a->line == b->line && a->tmem == b->tmem &&
           a->palette == b->palette && a->cms == b->cms && a->cmt == b->cmt && a->masks == b->masks &&
           a->maskt == b->maskt && a->shifts == b->shifts && a->shiftt == b->shiftt && a->uls == b->uls &&
           a->ult == b->ult && a->lrs == b->lrs && a->lrt == b->lrt;
}

/* A tile size no list sets: tells which tiles' sizes the list left alone. */
#define TILE_SIZE_UNSET 0xFFFF

static HOT void forget_covered_loads(u32 tmem, u32 bytes);

/* A list handle_learn keeps no handle for, logged with DKR_NATIVE_TEXHANDLE=2 (the first few of each reason). */
static COLD GfxTexture *handle_rejected(GfxTexture *tex, const Gfx *list, s32 why) {
    static const char *const sWhy[] = { "no texture or not one load", "other tiles changed",
                                        "not read from the load's start", "other state changed" };
    static u8 sLogged[4];
    if (sTexHandleOn == 2 && sLogged[why] < 8) {
        sLogged[why]++;
        plat_log("texture handles: list %p kept none: %s (texture %p, TMEM %08X%08X, first %08X %08X)",
                 (const void *) list, sWhy[why], (const void *) tex, (unsigned) (g.tmemValid >> 32),
                 (unsigned) g.tmemValid, list != NULL ? (unsigned) list[0].words.w0 : 0u,
                 list != NULL ? (unsigned) list[0].words.w1 : 0u);
    }
    return tex;
}

/*
 * Runs a texture's load list "run" (a copy, at load time, or the list itself) against scratch state set up by the
 * caller (prewarm_textures, handle_learn_now: empty TMEM, the scratch other modes) and returns the texture it
 * decodes to, as prewarm_textures always did. Also keeps what the list left as the handle of "list", when it is a
 * plain texture load: one TMEM load that the render tile reads from its start, only tiles 0 and 7 changed, no other
 * state, and its first image the texels loaded. Any old handle of the list goes whatever happens.
 */
static GfxTexture *handle_learn(const Gfx *list, const Gfx *run, s32 count) {
    Tile others[6];
    u32 omH = g.omH, omL = g.omL, cw0 = g.combineW0, cw1 = g.combineW1, geometry = g.geometryMode;
    GfxTexture *tex;
    TexHandle *h;
    s32 slot, e, i;
    const Gfx **k;

    if (list != NULL) {
        h = handle_find(list);
        if (h != NULL) {
            handle_drop(h);
        }
    }
    if (!sTexHandleOn) {
        run_command_list(run, count, 0); // As prewarm_textures always did
        return lookup_texture(G_TX_RENDERTILE, NULL);
    }
    if (sTexHandles == NULL) {
        sTexHandles = plat_malloc(sizeof(TexHandle) * TEX_HANDLES);
        if (sTexHandles == NULL) {
            sTexHandleOn = 0;
            plat_log("texture handles: no memory for the table, off");
            run_command_list(run, count, 0);
            return lookup_texture(G_TX_RENDERTILE, NULL);
        }
    }
    g.tlutAddr = NULL;
    g.tlutCount = 0;
    g.tlutFirst = 0;
    g.tiles[0].uls = g.tiles[0].ult = g.tiles[0].lrs = g.tiles[0].lrt = TILE_SIZE_UNSET;
    g.tiles[7].uls = g.tiles[7].ult = g.tiles[7].lrs = g.tiles[7].lrt = TILE_SIZE_UNSET;
    __builtin_memcpy(others, &g.tiles[1], sizeof(others));
    run_command_list(run, count, 0);
    tex = lookup_texture(G_TX_RENDERTILE, NULL);
    if (tex == NULL || list == NULL || count <= 0 || count > 0xFF || g.tmemValid == 0 ||
        (g.tmemValid & (g.tmemValid - 1)) != 0) {
        return handle_rejected(tex, list, 0);
    }
    slot = __builtin_ctzll(g.tmemValid);
    for (i = 0; i < 6; i++) {
        if (!tile_same(&others[i], &g.tiles[1 + i])) {
            return handle_rejected(tex, list, 1);
        }
    }
    e = tex_entry_of(tex);
    if (e < 0 || (g.tiles[0].tmem & 7) || g.tiles[0].tmem / 8 != (u32) slot ||
        g.tmem[slot].addr != seg_addr(run[0].words.w1)) {
        return handle_rejected(tex, list, 2);
    }
    if (g.omH != omH || g.omL != omL || g.combineW0 != cw0 || g.combineW1 != cw1 || g.geometryMode != geometry) {
        return handle_rejected(tex, list, 3);
    }
    k = &sTexHandleKey[handle_bucket(list)];
    for (i = 0; i < TEX_HANDLE_WAYS && k[i] != NULL; i++) {
    }
    if (i == TEX_HANDLE_WAYS) {
        // A full bucket: a handle whose texture the cache has dropped goes (its memory was loaded over without a
        // free the game reported), else the oldest learned.
        static u8 sNextVictim[TEX_HANDLE_BUCKETS];
        u32 b = handle_bucket(list) / TEX_HANDLE_WAYS;
        for (i = 0; i < TEX_HANDLE_WAYS; i++) {
            const TexHandle *o = &sTexHandles[&k[i] - sTexHandleKey];
            if (!sTexCache[o->entry].used || sTexCache[o->entry].gen != o->gen) {
                break;
            }
        }
        if (i == TEX_HANDLE_WAYS) {
            i = sNextVictim[b]++ % TEX_HANDLE_WAYS;
            sHandleStats[5]++;
        }
        handle_drop(&sTexHandles[&k[i] - sTexHandleKey]);
    }
    h = &sTexHandles[&k[i] - sTexHandleKey];
    k[i] = list;
    h->data = g.tmem[slot].addr;
    h->tile0 = g.tiles[0];
    h->tile7 = g.tiles[7];
    h->sizeSet[0] = g.tiles[0].uls != TILE_SIZE_UNSET;
    h->sizeSet[1] = g.tiles[7].uls != TILE_SIZE_UNSET;
    h->load = g.tmem[slot];
    h->timg = g.timg;
    h->hasTlut = g.tlutAddr != NULL;
    h->tlutAddr = g.tlutAddr;
    h->tlutCount = g.tlutCount;
    h->tlutFirst = g.tlutFirst;
    h->entry = (u16) e;
    h->gen = sTexCache[e].gen;
    h->slot = (u8) slot;
    h->count = (u8) count;
    h->seq = sTexSeqNow;
    return tex;
}

static void scratch_tile_set(Tile *dst, const Tile *src, s32 sizeSet) {
    u16 uls = dst->uls, ult = dst->ult, lrs = dst->lrs, lrt = dst->lrt;
    *dst = *src;
    if (!sizeSet) {
        dst->uls = uls;
        dst->ult = ult;
        dst->lrs = lrs;
        dst->lrt = lrt;
    }
}

/* What the texture's list would have left, without its ops: the tiles, the image, the load (and the loads it
 * covered) and the palette. */
static void handle_set(TexHandle *h, const Gfx *list) {
    TmemLoad *load = &g.tmem[h->slot];
    scratch_tile_set(&g.tiles[0], &h->tile0, h->sizeSet[0]);
    scratch_tile_set(&g.tiles[7], &h->tile7, h->sizeSet[1]);
    g.timg = h->timg;
    load->addr = h->load.addr;
    load->size = h->load.size;
    load->rowStride = h->load.rowStride;
    if (h->load.rowStride != 0) {
        load->tmemLine = h->load.tmemLine;
    }
    load->lineSwapped = h->load.lineSwapped;
    load->valid = TRUE;
    forget_covered_loads((u32) h->slot * 8, h->load.size);
    if (h->hasTlut) {
        g.tlutAddr = h->tlutAddr;
        g.tlutCount = h->tlutCount;
        g.tlutFirst = h->tlutFirst;
    }
    sTriStateValid = FALSE;
    sBound = h;
    sBoundList = list;
    sHandleStats[0]++;
}

/* The scratch state of handle_learn during a frame: the walk's own state is put back after. */
static NOINLINE COLD GfxTexture *handle_learn_now(const Gfx *list, s32 count) {
    static Tile savedTiles[ARRAY_COUNT(g.tiles)];
    static TmemLoad savedTmem[ARRAY_COUNT(g.tmem)];
    static const TmemLoad noLoad;
    __typeof__(g.timg) savedTimg = g.timg;
    u64 savedValid = g.tmemValid;
    u32 savedOmH = g.omH;
    const u8 *savedTlut = g.tlutAddr;
    u32 savedTlutCount = g.tlutCount;
    s32 savedTlutFirst = g.tlutFirst, i;
    GfxTexture *tex;
    __builtin_memcpy(savedTiles, g.tiles, sizeof(savedTiles));
    __builtin_memcpy(savedTmem, g.tmem, sizeof(savedTmem));
    for (i = 0; i < ARRAY_COUNT(g.tmem); i++) {
        g.tmem[i] = noLoad;
    }
    g.tmemValid = 0;
    // As prewarm_textures: RGBA16 palettes, and the filter doesn't matter (texture_with_filter).
    g.omH = (g.omH & ~((3 << G_MDSFT_TEXTFILT) | (3 << G_MDSFT_TEXTLUT))) | G_TF_BILERP | G_TT_RGBA16;
    tex = handle_learn(list, list, count);
    __builtin_memcpy(g.tiles, savedTiles, sizeof(savedTiles));
    __builtin_memcpy(g.tmem, savedTmem, sizeof(savedTmem));
    g.tmemValid = savedValid;
    g.omH = savedOmH;
    g.timg = savedTimg;
    g.tlutAddr = savedTlut;
    g.tlutCount = savedTlutCount;
    g.tlutFirst = savedTlutFirst;
    sTriStateValid = FALSE;
    sHandleStats[1]++;
    return tex;
}

/*
 * A call to list (count commands, -1 uncounted): when it is a known texture's load list, its effect is set by handle
 * and TRUE returned; FALSE leaves the call to run. learn (a texture by handle, which names a texture's list): a list
 * not known yet, or whose texture the cache has dropped since, is learned now.
 */
static NOINLINE HOT s32 handle_call(const Gfx *list, s32 count, s32 learn) {
    TexHandle *h = handle_find(list);
    if (h != NULL) {
        const TexCacheEntry *e = &sTexCache[h->entry];
        if (count != (s32) h->count || seg_addr(list[0].words.w1) != h->data) {
            handle_drop(h); // Not the list it was (the game reuses memory it didn't report freed)
            h = NULL;
        } else if (!e->used || e->gen != h->gen) {
            h = NULL; // The texture left the cache: learned again below
            learn = TRUE;
        }
    }
    if (h == NULL) {
        if (!learn || count <= 0) {
            return FALSE;
        }
        handle_learn_now(list, count);
        h = handle_find(list);
        if (h == NULL) {
            return FALSE;
        }
    }
    handle_set(h, list);
    return TRUE;
}

/* A texture by handle (port_drawtag.h PORT_NTEX_TAG): the list's effect, or the list itself when it can't be had
 * that way (the switch is off, or the list isn't a plain texture load). */
static NOINLINE void native_texture(u32 addr, s32 count, const Gfx *where, s32 depth) {
    const Gfx *list = (const Gfx *) seg_addr(addr);
    if (UNLIKELY(bad_list_address(addr))) {
        log_bad_list_address(addr, where);
        return;
    }
    if (sTexHandleOn && handle_call(list, count, TRUE)) {
        return;
    }
    sHandleStats[2]++;
    if (depth < DL_STACK_SIZE) {
#ifdef PORT_NATIVE_OPS
        nop_static(list, count);
#endif
        run_command_list(list, count, depth + 1);
    }
}

/* The texture of the handle set last, for a capture (nmat_capture), when the tiles, TMEM and palette still hold
 * what it set and its cache entry still holds the texture, decoded for this palette type; else NULL (the capture
 * looks it up the old way). */
static GfxTexture *handle_texture(void) {
    TexHandle *h = sBound;
    const TmemLoad *l;
    TexCacheEntry *e;
    if (h == NULL || sTexHandleKey[h - sTexHandles] != sBoundList) {
        return NULL;
    }
    l = &g.tmem[h->slot];
    if (!l->valid || l->addr != h->load.addr || l->size != h->load.size || l->rowStride != h->load.rowStride ||
        l->lineSwapped != h->load.lineSwapped || !tile_same(&g.tiles[0], &h->tile0)) {
        return NULL;
    }
    if (h->hasTlut && (g.tlutAddr != h->tlutAddr || g.tlutCount != h->tlutCount || g.tlutFirst != h->tlutFirst)) {
        return NULL;
    }
    e = &sTexCache[h->entry];
    if (!e->used || e->gen != h->gen || e->addr != h->load.addr ||
        (e->tlut != NULL && e->tlutType != ((g.omH >> G_MDSFT_TEXTLUT) & 3))) {
        return NULL;
    }
    e->lastFrame = sFrameCount;
    return texture_with_filter(e, tex_filter());
}

static NOINLINE HOT_WALK s32 call_display_list(u32 w0, u32 w1, const Gfx *where, s32 depth) {
    u32 op = w0 >> 24;
    if (UNLIKELY(bad_list_address(w1))) {
        log_bad_list_address(w1, where);
        return TRUE;
    }
    if (depth < DL_STACK_SIZE) {
        s32 maxCommands = (op == OP(G_DMADL)) ? (s32) ((w0 >> 16) & 0xFF) : -1;
        if (sTexHandleOn && handle_call((const Gfx *) seg_addr(w1), maxCommands, FALSE)) {
            return op == OP(G_DL) && ((w0 >> 16) & G_DL_NOPUSH);
        }
#ifdef PORT_NATIVE_OPS
        nop_static((const Gfx *) seg_addr(w1), maxCommands);
#endif
        run_command_list((const Gfx *) seg_addr(w1), maxCommands, depth + 1);
    }
    return op == OP(G_DL) && ((w0 >> 16) & G_DL_NOPUSH);
}

/* A load at TMEM word tmem of bytes bytes overwrote the later 64 byte slots it covers: earlier loads there are gone.
 * Most of them are already gone, so only the valid ones (g.tmemValid) are visited. The load itself is marked valid. */
static HOT void forget_covered_loads(u32 tmem, u32 bytes) {
    u32 first = (tmem / 8) & 63, end = (tmem + (bytes + 7) / 8 + 7) / 8;
    u64 covered, m;
    if (end > 64) {
        end = 64;
    }
    covered = (end > first + 1) ? ((end >= 64 ? ~0ULL : (1ULL << end) - 1) & ~((2ULL << first) - 1)) : 0;
    for (m = g.tmemValid & covered; m != 0; m &= m - 1) {
        g.tmem[__builtin_ctzll(m)].valid = FALSE;
    }
    g.tmemValid = (g.tmemValid & ~covered) | (1ULL << first);
}


/* The texture loads, for the N64 commands and the native ops (native_op). */
static void load_block(u32 tile, u32 uls, u32 lastTexel, u32 dxt) {
    Tile *t = &g.tiles[tile & 7];
    u32 texels = lastTexel + 1;
    TmemLoad *load = &g.tmem[(t->tmem / 8) & 63];
    u32 bytes;
    switch (g.timg.siz) {
        case G_IM_SIZ_4b: bytes = texels / 2; break;
        case G_IM_SIZ_8b: bytes = texels; break;
        case G_IM_SIZ_16b: bytes = texels * 2; break;
        default: bytes = texels * 4; break;
    }
    load->addr = g.timg.addr + ((uls << g.timg.siz) >> 1);
    load->size = bytes;
    load->rowStride = 0;
    load->lineSwapped = (dxt == 0);
    load->dxt = (u16) dxt;
    load->valid = TRUE;
    forget_covered_loads(t->tmem, bytes);
}

static void load_tile(u32 tile, u32 uls10_2, u32 ult10_2, u32 lrt10_2) {
    Tile *t = &g.tiles[tile & 7];
    u32 uls = uls10_2 >> 2, ult = ult10_2 >> 2, lrt = lrt10_2 >> 2;
    TmemLoad *load = &g.tmem[(t->tmem / 8) & 63];
    u32 bpp4 = 2 << g.timg.siz; // bits per texel / 2
    u32 stride = g.timg.width * bpp4 / 4;
    load->addr = g.timg.addr + ult * stride + uls * bpp4 / 4;
    load->rowStride = stride;
    load->tmemLine = t->line * 8;
    load->size = (lrt - ult + 1) * stride;
    load->lineSwapped = FALSE;
    load->valid = TRUE;
    forget_covered_loads(t->tmem, load->size);
}

static void load_tlut(u32 tile, u32 countMinus1) {
    // TLUT entries sit from TMEM word 256, one per word: the tile's address says which entry this is.
    g.tlutAddr = g.timg.addr;
    g.tlutCount = countMinus1 + 1;
    g.tlutFirst = (s32) (g.tiles[tile & 7].tmem & 0x1FF) - 256;
}

#ifdef PORT_NATIVE_OPS
/*
 * Native renderer ops (include/port_nops.h): the game's draw-state calls as the renderer's own ops. The pairs too
 * wide for one op (combiners, whole other modes) sit in a table the game fills (port_nop_intern) and the op names.
 */
#define NOP_TABLE_SIZE 512
static u32 sNopTable[2][NOP_TABLE_SIZE][2];
static volatile u32 sNopCount[2];
int gPortNativeOps;
// sNopStats (above): native ops applied, table lookups that missed (full table)

static PlatSem *sNopLock;

/* The table entry for a pair, added if new. Two threads add entries: the game thread (the gbi macros in
 * include/port_nops.h) and the renderer walk (nop_static converting a static list), so adding takes a lock and looks
 * again under it. Entries are written before the count that publishes them, so the lookup without the lock only ever
 * sees whole entries; the frame that names one reaches the renderer through the frame queue's lock after it. */
unsigned int port_nop_intern(int table, unsigned int a, unsigned int b) {
    u32 n = __atomic_load_n(&sNopCount[table & 1], __ATOMIC_ACQUIRE), i;
    u32 (*t)[2] = sNopTable[table & 1];
    PlatSem *lock;
    for (i = 0; i < n; i++) {
        if (t[i][0] == a && t[i][1] == b) {
            return i;
        }
    }
    lock = __atomic_load_n(&sNopLock, __ATOMIC_ACQUIRE);
    if (lock == NULL) {
        PlatSem *expected = NULL;
        lock = plat_sem_create(1);
        if (!__atomic_compare_exchange_n(&sNopLock, &expected, lock, FALSE, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            lock = expected; // The other thread made it first (the one made here is never used: a one-off leak).
        }
    }
    plat_sem_wait(lock);
    // Entries the other thread added since the look above.
    for (n = __atomic_load_n(&sNopCount[table & 1], __ATOMIC_ACQUIRE); i < n; i++) {
        if (t[i][0] == a && t[i][1] == b) {
            plat_sem_post(lock);
            return i;
        }
    }
    if (n == NOP_TABLE_SIZE) {
        sNopStats[1]++;
        plat_sem_post(lock);
        return 0;
    }
    t[n][0] = a;
    t[n][1] = b;
    __atomic_store_n(&sNopCount[table & 1], n + 1, __ATOMIC_RELEASE);
    plat_sem_post(lock);
    return n;
}

static NOINLINE HOT void native_op(u32 w0, u32 w1) {
    u32 bits = w0 & 0x7FFFF;
    sTriStateValid = FALSE;
    sNopStats[0]++;
    switch ((w0 >> 19) & 15) {
        case NOP_GEOM_SET:
            g.geometryMode |= w1;
            break;
        case NOP_GEOM_CLR:
            g.geometryMode &= ~w1;
            break;
        case NOP_OMH:
            set_other_mode(&g.omH, (bits >> 8) & 0xFF, bits & 0xFF, w1);
            break;
        case NOP_OML:
            set_other_mode(&g.omL, (bits >> 8) & 0xFF, bits & 0xFF, w1);
            break;
        case NOP_OMALL:
            g.omH = sNopTable[0][w1 & (NOP_TABLE_SIZE - 1)][0] & 0x00FFFFFF;
            g.omL = sNopTable[0][w1 & (NOP_TABLE_SIZE - 1)][1];
            break;
        case NOP_COMBINE:
            g.combineW0 = sNopTable[1][w1 & (NOP_TABLE_SIZE - 1)][0] & 0x00FFFFFF;
            g.combineW1 = sNopTable[1][w1 & (NOP_TABLE_SIZE - 1)][1];
            decode_combiner();
            break;
        case NOP_PRIM:
            unpack_rgba(w1, g.prim);
            g.primLodFrac = bits & 0xFF;
            break;
        case NOP_COLOR:
            switch (bits & 3) {
                case 0: unpack_rgba(w1, g.env); break;
                case 1: unpack_rgba(w1, g.blendColor); break;
                case 2: unpack_rgba(w1, g.fogColor); break;
                default: g.fillColor = w1; break;
            }
            break;
        case NOP_SCISSOR:
            g.scissor[0] = ((bits >> 5) & 0xFFF) >> 2;
            g.scissor[1] = (((bits & 31) << 7) | (w1 >> 25)) >> 2;
            g.scissor[2] = ((w1 >> 12) & 0xFFF) >> 2;
            g.scissor[3] = (w1 & 0xFFF) >> 2;
            break;
        case NOP_FILLRECT:
            fill_rect_at((w1 >> 20) & 0x3FF, (w1 >> 10) & 0x3FF, w1 & 0x3FF, bits & 0x3FF);
            break;
        case NOP_IMAGE:
            switch ((bits >> 17) & 3) {
                case 0: g.colorImage = seg_addr(w1); break;
                case 1: g.depthImage = seg_addr(w1); break;
                default:
                    g.timg.fmt = (bits >> 14) & 7;
                    g.timg.siz = (bits >> 12) & 3;
                    g.timg.width = (bits & 0xFFF) + 1;
                    g.timg.addr = seg_addr(w1);
                    break;
            }
            break;
        case NOP_TILE: {
            Tile *t = &g.tiles[(bits >> 14) & 7];
            t->fmt = bits & 7;
            t->siz = (bits >> 3) & 3;
            t->line = (bits >> 5) & 0x1FF;
            t->cmt = (bits >> 17) & 3;
            t->tmem = w1 & 0x1FF;
            t->palette = (w1 >> 9) & 0xF;
            t->maskt = (w1 >> 13) & 0xF;
            t->shiftt = (w1 >> 17) & 0xF;
            t->cms = (w1 >> 21) & 3;
            t->masks = (w1 >> 23) & 0xF;
            t->shifts = (w1 >> 27) & 0xF;
            break;
        }
        case NOP_TILESIZE: {
            Tile *t = &g.tiles[(bits >> 16) & 7];
            t->uls = (bits >> 4) & 0xFFF;
            t->ult = ((bits & 15) << 8) | (w1 >> 24);
            t->lrs = (w1 >> 12) & 0xFFF;
            t->lrt = w1 & 0xFFF;
            break;
        }
        case NOP_LOADTILE:
            load_tile((bits >> 16) & 7, (bits >> 4) & 0xFFF, ((bits & 15) << 8) | (w1 >> 24), w1 & 0xFFF);
            break;
        case NOP_LOADBLOCK:
            load_block((bits >> 16) & 7, (bits >> 4) & 0xFFF, (w1 >> 12) & 0xFFF, w1 & 0xFFF);
            break;
        default:
            break;
    }
}

/*
 * The NOP_EXT ops: lists, geometry, matrices, viewport and the moveword settings. Returns 1 when the list is done
 * (its end, or a branch), else 0.
 */
static NOINLINE HOT s32 native_ext(u32 w0, u32 w1, const Gfx *where, s32 depth) {
    u32 bits = w0 & 0x7FFF;
    switch ((w0 >> 15) & 15) {
        case NOPX_LOADTLUT:
            load_tlut(bits & 7, w1 & 0x3FF);
            sTriStateValid = FALSE;
            break;
        case NOPX_CALL:
            if (UNLIKELY(bad_list_address(w1))) {
                log_bad_list_address(w1, where);
                return 1;
            }
            if (depth < DL_STACK_SIZE) {
                s32 maxCommands = (bits >> 13) & 1 ? (s32) (bits & 0xFF) : -1;
                // R3: a call to a known texture's load list is set by handle, without its ops.
                if (sTexHandleOn && handle_call((const Gfx *) seg_addr(w1), maxCommands, FALSE)) {
                    return (bits >> 14) & 1;
                }
                nop_static((const Gfx *) seg_addr(w1), maxCommands);
                run_command_list((const Gfx *) seg_addr(w1), maxCommands, depth + 1);
            }
            return (bits >> 14) & 1;
        case NOPX_END:
            return 1;
        case NOPX_VTX: {
            s32 count = ((bits >> 3) & 31) + 1;
            if (bits & 1) {
                if (g.billboard) {
                    g.vertexIndex = 1;
                }
            } else {
                g.vertexIndex = 0;
            }
            load_vertices((const Vertex *) seg_addr(w1), count, g.vertexIndex);
            g.vertexIndex += count;
            sMix.kinds[sDrawKind].verts += count;
            break;
        }
        case NOPX_TRI:
            draw_dkr_triangles((const Triangle *) seg_addr(w1), bits & 0xFFF, (bits >> 12) & 1);
            g.vertexIndex = 0;
            break;
        case NOPX_VIEWPORT: {
            const Vp *vp = (const Vp *) seg_addr(w1);
            s32 i;
            for (i = 0; i < 3; i++) {
                sMtxGen++;
                g.vpScale[i] = vp->vp.vscale[i] * 0.25f;
                g.vpTrans[i] = vp->vp.vtrans[i] * 0.25f;
            }
            sTriStateValid = FALSE;
            break;
        }
        case NOPX_FOG:
            sTriStateValid = FALSE;
            g.fogMul = (s16) (w1 >> 16);
            g.fogOffset = (s16) (w1 & 0xFFFF);
            break;
        case NOPX_BILLBOARD:
            g.billboard = w1 & 1;
            break;
        case NOPX_MVP:
            g.curMatrix = bits & 3;
            if (UNLIKELY(sIkeyOn)) {
                ikey_select();
            }
            break;
        case NOPX_MTX:
            load_matrix((const Mtx *) seg_addr(w1), bits & 3);
            g.curMatrix = bits & 3;
            if (UNLIKELY(sIkeyOn)) {
                ikey_load(bits & 3);
            }
            break;
        default:
            break;
    }
    return 0;
}
#endif

#ifdef PORT_NATIVE_OPS
/*
 * The walk census (DKR_WALK_CENSUS=1, gfx_census.h): every command the walk executes, counted by draw kind and class,
 * so the commands that are still N64-shaped (vertex slots, texture loads, fixed matrices, list calls) are listed.
 * Counts are logged every 600 frames ("census"); host builds also name the source line behind each command and
 * write census.csv (port/host/census_sites.c, port/tools/census_report.py). Off: one test per command.
 */
static u32 sCensusCount[PORT_DRAW_KINDS][CENSUS_CLASSES];
static s32 sCensusDepth; /* The depth of the list being walked, for the records' notes */
static s32 sCensusRecords; /* Counting for the record dispatcher (R4): list calls and fills are records there */
s32 level_id(void);

static inline void census_add(const Gfx *at, s32 depth, s32 cls, s32 op, const void *list) {
    u32 kind = (u32) sDrawKind < PORT_DRAW_KINDS ? sDrawKind : 0;
    sCensusCount[kind][cls]++;
    CENSUS_HOST_HIT(at, depth, (s32) kind, cls, op, list);
}

/* A record the renderer takes through the vertex slots after all, or drops (native_record), counted inside the records. */
static NOINLINE COLD void census_note(const Gfx *tag, s32 cls, s32 op) {
    census_add(tag, sCensusDepth, cls, op, NULL);
}

static NOINLINE COLD void census_command(const Gfx *at, u32 w0, u32 w1, s32 depth) {
    u32 op = w0 >> 24;
    sCensusDepth = depth;
    if (op == OP(G_NOOP)) {
        if (w0 & NOP_MARK) {
            u32 id = (w0 >> 19) & 15;
            if (id == NOP_EXT) {
                switch ((w0 >> 15) & 15) {
                    case NOPX_LOADTLUT: census_add(at, depth, CENSUS_TMEM, CENSUS_OP_LOADTLUT, NULL); break;
                    case NOPX_CALL:
                        // In the record dispatcher (R4) a call is a LIST record: its list's records, converted once.
                        census_add(at, depth, sCensusRecords ? CENSUS_RECORD : CENSUS_LIST_CALL,
                                   sCensusRecords ? CENSUS_OP_LIST : CENSUS_OP_CALL,
                                   bad_list_address(w1) ? NULL : (const void *) seg_addr(w1));
                        break;
                    case NOPX_VTX: census_add(at, depth, CENSUS_VERTEX_SLOT, CENSUS_OP_VTX, NULL); break;
                    case NOPX_TRI: census_add(at, depth, CENSUS_VERTEX_SLOT, CENSUS_OP_TRI, NULL); break;
                    case NOPX_MTX: census_add(at, depth, CENSUS_MATRIX, CENSUS_OP_MTX, NULL); break;
                    case NOPX_TEXRECT: census_add(at, depth, CENSUS_RECT, CENSUS_OP_TEXRECT, NULL); break;
                    case NOPX_VIEWPORT: census_add(at, depth, CENSUS_STATE, CENSUS_OP_VIEWPORT, NULL); break;
                    case NOPX_END:
                    case NOPX_DATA: break;
                    default: census_add(at, depth, CENSUS_STATE, CENSUS_OP_STATE, NULL); break;
                }
            } else {
                switch (id) {
                    case NOP_TILE: census_add(at, depth, CENSUS_TMEM, CENSUS_OP_TILE, NULL); break;
                    case NOP_TILESIZE: census_add(at, depth, CENSUS_TMEM, CENSUS_OP_TILESIZE, NULL); break;
                    case NOP_LOADBLOCK: census_add(at, depth, CENSUS_TMEM, CENSUS_OP_LOADBLOCK, NULL); break;
                    case NOP_LOADTILE: census_add(at, depth, CENSUS_TMEM, CENSUS_OP_LOADTILE, NULL); break;
                    case NOP_IMAGE:
                        if (((w0 >> 17) & 3) >= 2) {
                            census_add(at, depth, CENSUS_TMEM, CENSUS_OP_IMAGE_TEX, NULL);
                        } else {
                            census_add(at, depth, CENSUS_STATE, CENSUS_OP_STATE, NULL);
                        }
                        break;
                    case NOP_FILLRECT: // A FILL record in the record dispatcher (R4)
                        census_add(at, depth, sCensusRecords ? CENSUS_RECORD : CENSUS_RECT,
                                   sCensusRecords ? CENSUS_OP_FILL : CENSUS_OP_FILLRECT, NULL);
                        break;
                    default: census_add(at, depth, CENSUS_STATE, CENSUS_OP_STATE, NULL); break;
                }
            }
            return;
        }
        if ((w1 & 0xFFFF0000) == PORT_DRAW_TAG) {
            census_add(at, depth, CENSUS_STATE, CENSUS_OP_KIND_TAG, NULL);
        } else if (w1 == PORT_NATIVE_TAG) {
            census_add(at, depth, CENSUS_RECORD, CENSUS_OP_NATIVE_MESH, NULL);
        } else if (w1 == PORT_TRACK_TAG || (w1 & 0xFFFF0000) == PORT_NTRACK_TAG) {
            census_add(at, depth, CENSUS_RECORD, CENSUS_OP_NATIVE_TRACK, NULL);
        } else if (w1 == PORT_WAVE_TAG) {
            census_add(at, depth, CENSUS_RECORD, CENSUS_OP_NATIVE_TRACK, NULL); // P65 rank 3: a wave tile
        } else if (w1 == PORT_WATER_TAG) {
            census_add(at, depth, CENSUS_RECORD, CENSUS_OP_NATIVE_TRACK, NULL); // P93 item 6: the water's sheet
        } else if ((w1 & 0xFFFF0000) == PORT_NDRAW_TAG) {
            u32 flags = at[2].words.w0; /* The record's second data word (written with the tag) */
            census_add(at, depth, CENSUS_RECORD,
                       (flags & 0x40000) ? CENSUS_OP_SPRITE : ((flags & 0x20000) ? CENSUS_OP_NDRAW_DYNAMIC : CENSUS_OP_NDRAW),
                       NULL);
        } else if ((w1 & 0xFFFF0000) == PORT_WHEEL_TAG) {
            census_add(at, depth, CENSUS_RECORD, CENSUS_OP_SPRITE, NULL);
        } else if ((w1 & 0xFFFF0000) == PORT_NMAT_TAG) {
            census_add(at, depth, CENSUS_STATE, CENSUS_OP_NMAT, NULL);
            CENSUS_MATERIAL();
        } else if ((w1 & 0xFFFF0000) == PORT_NRECT_TAG) {
            census_add(at, depth, CENSUS_RECORD, CENSUS_OP_NRECT, NULL);
        } else if ((w1 & 0xFFFF0000) == PORT_MTXF_TAG) {
            census_add(at, depth, CENSUS_RECORD, CENSUS_OP_MTXF, NULL);
        } else if ((w1 & 0xFFFF0000) == PORT_PART_TAG) {
            census_add(at, depth, CENSUS_RECORD, CENSUS_OP_PARTICLE, NULL);
        } else if ((w1 & 0xFFFF0000) == PORT_LIGHT_TAG) {
            census_add(at, depth, CENSUS_STATE, CENSUS_OP_LIGHT_TAG, NULL);
        }
        return;
    }
    switch (op) {
        case OP(G_ENDDL):
        case OP(G_RDPHALF_1):
        case OP(G_RDPHALF_2): break;
        case OP(G_VTX): census_add(at, depth, CENSUS_VERTEX_SLOT, CENSUS_OP_VTX, NULL); break;
        case OP(G_TRIN): census_add(at, depth, CENSUS_VERTEX_SLOT, CENSUS_OP_TRI, NULL); break;
        default: census_add(at, depth, CENSUS_RAW_N64, CENSUS_OP_RAW + (s32) op, NULL); break;
    }
}

/* The census's counts a frame, in the log (every 600 frames, with DKR_WALK_CENSUS=1). */
static COLD void census_log(void) {
    static const char *const sNames[CENSUS_CLASSES] = {"records", "state ops", "vertex slots", "texture ops", "fixed matrices",
                                                         "list calls", "raw N64", "rects", "slot records", "dropped records"};
    static const char *const sKindNames[PORT_DRAW_KINDS] = {"other", "track", "racers", "objects", "sky",
                                                              "see-through", "effects", "shadows", "hud"};
    char line[512];
    u32 total[CENSUS_CLASSES], frames = sCensusFrames, c, k;
    s32 n = 0;
    for (c = 0; c < CENSUS_CLASSES; c++) {
        total[c] = 0;
        for (k = 0; k < PORT_DRAW_KINDS; k++) {
            total[c] += sCensusCount[k][c];
        }
        n += plat_snprintf(line + n, sizeof(line) - n, "%s%s %u.%u", c > 0 ? ", " : "", sNames[c],
                           (unsigned) (total[c] / frames), (unsigned) ((total[c] * 10 / frames) % 10));
    }
    plat_log("census over %u frames, a frame: %s", (unsigned) frames, line);
    for (k = 0; k < PORT_DRAW_KINDS; k++) {
        n = 0;
        for (c = 0; c < CENSUS_CLASSES; c++) {
            /* The leftovers only: vertex slots, texture ops, fixed matrices, list calls, raw N64, rects, slot records, drops */
            if (c >= CENSUS_VERTEX_SLOT && c != CENSUS_RECORD && sCensusCount[k][c] >= frames / 10 + 1) {
                n += plat_snprintf(line + n, sizeof(line) - n, " %s %u.%u", sNames[c],
                                   (unsigned) (sCensusCount[k][c] / frames),
                                   (unsigned) ((sCensusCount[k][c] * 10 / frames) % 10));
            }
        }
        if (n > 0) {
            plat_log("  census %s:%s", sKindNames[k], line);
        }
    }
    __builtin_memset(sCensusCount, 0, sizeof(sCensusCount));
    sCensusFrames = 0;
}
#endif

#if PLAT_DEBUG_TOOLS
/*
 * Stall finder (debug builds): logs any frame start/end step that takes 40 ms or more, with the drains (cross-core
 * waits for the backend, gfx_split_drain) and the log/SD queue waits (plat_log_waits) made during it.
 * P57 A1 (2026-11-20): the frame set-up is marked step by step ("frame set-up: ..."), and when the set-up as a whole
 * takes 40 ms or more one "STALL set-up" line gives every step's time, so a stall spread over several steps is named
 * too (the Old 3DS's race-start stall, 250-294 ms "in frame set-up" in run 45).
 */
#define SETUP_STEPS 16
static unsigned long long sStallT, sStallLimit, sStallDrainNs, sStallLogNs;
static u32 sStallW0, sStallW1;
static unsigned int sStallDrains, sStallLogWaits;
static const char *sStallWhat;
static const char *sSetupWhat[SETUP_STEPS];
static u32 sSetupUs[SETUP_STEPS];
static s32 sSetupSteps, sSetupOn;
static unsigned long long sSetupT, sSetupDrainNs, sSetupLogNs;
static unsigned int sSetupDrains, sSetupLogWaits;

static COLD void stall_mark(const char *what, u32 w0, u32 w1) {
    unsigned long long t = plat_ticks(), drainNs, logNs;
    unsigned int drains, logWaits;
    if (sStallLimit == 0) {
        sStallLimit = plat_ticks_per_second() / 25;
    }
    gfx_split_drain_counts(&drains, &drainNs);
    plat_log_waits(&logWaits, &logNs);
    if (sStallWhat != NULL) {
        if (sSetupOn && sSetupSteps < SETUP_STEPS) {
            sSetupWhat[sSetupSteps] = sStallWhat;
            sSetupUs[sSetupSteps++] = (u32) ((t - sStallT) * 1000000 / plat_ticks_per_second());
        }
        if (t - sStallT >= sStallLimit) {
            plat_log("STALL %d ms in %s (command %08x %08x, kind %d), frame %d; drains %u (%.1f ms), log waits %u "
                     "(%.1f ms)",
                     (int) ((t - sStallT) * 1000 / plat_ticks_per_second()), sStallWhat, (unsigned) sStallW0,
                     (unsigned) sStallW1, (int) sDrawKind, (int) sFrameCount, drains - sStallDrains,
                     (drainNs - sStallDrainNs) / 1e6, logWaits - sStallLogWaits, (logNs - sStallLogNs) / 1e6);
        }
    }
    sStallT = t;
    sStallWhat = what;
    sStallW0 = w0;
    sStallW1 = w1;
    sStallDrains = drains;
    sStallDrainNs = drainNs;
    sStallLogWaits = logWaits;
    sStallLogNs = logNs;
}

/* The set-up's steps are kept from here (after the frame's first mark)... */
static COLD void setup_begin(void) {
    sSetupOn = TRUE;
    sSetupSteps = 0;
    sSetupT = plat_ticks();
    gfx_split_drain_counts(&sSetupDrains, &sSetupDrainNs);
    plat_log_waits(&sSetupLogWaits, &sSetupLogNs);
}

/* ...to here (after the mark that ends it), and logged when they took 40 ms or more together. */
static COLD void setup_end(void) {
    unsigned long long t = plat_ticks(), drainNs, logNs;
    unsigned int drains, logWaits;
    char line[512];
    s32 i, n = 0;
    sSetupOn = FALSE;
    if (t - sSetupT < sStallLimit) {
        return;
    }
    gfx_split_drain_counts(&drains, &drainNs);
    plat_log_waits(&logWaits, &logNs);
    line[0] = '\0';
    for (i = 0; i < sSetupSteps && n < (s32) sizeof(line) - 1; i++) {
        const char *what = sSetupWhat[i];
        if (__builtin_strncmp(what, "frame set-up: ", 14) == 0) {
            what += 14;
        }
        n += plat_snprintf(line + n, sizeof(line) - n, "%s%s %u.%u", i > 0 ? ", " : "", what,
                           (unsigned) (sSetupUs[i] / 1000), (unsigned) (sSetupUs[i] / 100 % 10));
    }
    plat_log("STALL set-up %d ms, frame %d (ms): %s; drains %u (%.1f ms), log waits %u (%.1f ms)",
             (int) ((t - sSetupT) * 1000 / plat_ticks_per_second()), (int) sFrameCount, line, drains - sSetupDrains,
             (drainNs - sSetupDrainNs) / 1e6, logWaits - sSetupLogWaits, (logNs - sSetupLogNs) / 1e6);
}
#define STALL_MARK(what, w0, w1) stall_mark(what, w0, w1)
#define SETUP_BEGIN() setup_begin()
#define SETUP_END() setup_end()
#else
#define STALL_MARK(what, w0, w1)
#define SETUP_BEGIN()
#define SETUP_END()
#endif
/* A set-up step inside a function that also runs between frames (a level load's passes), where nothing is timed. */
#define SETUP_MARK(what)                                                                                               \
    do {                                                                                                               \
        if (!sBetweenFrames) {                                                                                         \
            STALL_MARK(what, 0, 0);                                                                                    \
        }                                                                                                              \
    } while (0)

/*
 * A sprite particle's records (P54 2b-D, DKR_NATIVE_PARTICLES, port_drawtag.h PORT_PART_TAG): what the game's
 * commands around its sprite did, in their order. The start: the environment and primitive colours (as NOP_COLOR and
 * NOP_PRIM), the anchor into slot 0 (as PORT_ANCHOR_TAG), the billboard matrix into index 2 (as PORT_MTXF_TAG) and
 * billboard mode on. The end: the matrix index, billboard mode off and the colours set back where the game did.
 */
static NOINLINE void native_particle_begin(const Gfx *dl) {
    BC(bc_sprite_start());
    sTriStateValid = FALSE;
    unpack_rgba(dl[1].words.w0, g.env);
    unpack_rgba(dl[1].words.w1, g.prim);
    g.primLodFrac = 0;
    if (sAnyPending) {
        forget_slots(0, 1);
    }
    g.vertexIndex = 0;
    load_vertices_now((const Vertex *) seg_addr(dl[0].words.w0), 1, 0, g.matrices[g.curMatrix],
                      (g.geometryMode & G_FOG) != 0, g.billboard);
    g.vertexIndex = 1;
    sMtxGen++;
    __builtin_memcpy(g.matrices[2], seg_addr(dl[0].words.w1), sizeof(g.matrices[2]));
    g.curMatrix = 2;
    g.billboard = 1;
    if (UNLIKELY(sIkeyOn)) {
        ikey_load(2);
    }
}

static inline void native_particle_end(u32 w1) {
    g.curMatrix = (w1 >> 1) & 1;
    g.billboard = 0;
    if (UNLIKELY(sIkeyOn)) {
        ikey_select();
    }
    if (w1 & (1 << 3)) {
        unpack_rgba(0xFFFFFFFFu, g.prim);
        g.primLodFrac = 0;
        sTriStateValid = FALSE;
    }
    if (w1 & (1 << 4)) {
        unpack_rgba(0xFFFFFF00u, g.env);
        sTriStateValid = FALSE;
    }
}

/*
 * P93 (DKR_PART_DIRECT, default 0; needs DKR_SPRITE_LANE): a billboard or sprite particle of one tile as one record
 * (port_drawtag.h PORT_PARTD_TAG, obj_asm.c port_particle_record). The usual way is three records for a particle (its
 * start, its sprite record, its end), six commands for any other billboard (anchor, matrix, billboard mode, sprite
 * record, matrix select, billboard mode off) and, for the tile, the record's path down to the lane: native_record,
 * native_record_append, native_sprite_free, lane_try. Here the one record does the start's work (part_direct_begin, as
 * native_particle_begin), loads the tile's vertices where native_sprite_free would have (part_direct_load) and hands
 * them to the lane (lane_tile) itself, then the end's work. The same corners and state go into the same batch. A tile
 * the lane leaves, and any record while the switch or the lane is off or a reference, trace or lane check frame is
 * on, is drawn by the usual records' own code (part_direct_usual).
 * DKR_PART_DIRECT_CHECK=1 (test builds): each particle is drawn the usual way, and what that brings to the lane (the
 * material, triangles, vertices, colours, tiles, matrix and modes: part_chk_hash, taken in lane_try) is compared with
 * what this path had ready for it ("particle direct" check); a particle this path would have drawn that the usual way
 * never brought to the lane is wrong too. =2 (rule K6): once a race this path's primitive colour is off by one.
 */
static unsigned long sPartDStats[5]; // Drawn here, the usual way, checked, wrong, left by the lane
static u32 sPartChkHash, sPartChkHits, sPartChkVerts, sPartDBreakEpoch = ~0u, sPartDShown;

static COLD void part_direct_log(void) {
    if ((sPartDStats[0] | sPartDStats[1]) != 0) {
        plat_log("particle direct (DKR_PART_DIRECT): %lu sprites drawn from one record, %lu the usual way (%lu left "
                 "by the lane); check%s %lu compared, %lu wrong (600 frames)",
                 sPartDStats[0], sPartDStats[1], sPartDStats[4],
                 sPartDirectCheck == 2 ? " (broken on purpose, K6)" : "", sPartDStats[2], sPartDStats[3]);
        __builtin_memset(sPartDStats, 0, sizeof(sPartDStats));
    }
}

/* Everything lane_tile reads of a particle's tile, as one number: the vertices (the anchor and the numVerts after
 * it), the colours, the tiles, the billboard's matrix and the modes. */
static NOINLINE COLD u32 part_chk_hash(const NMat *mat, const Triangle *tris, s32 count, u32 numVerts) {
    u32 h = 2166136261u, words[8], i;
    const u8 *b;
#define PART_HASH(ptr, size)                                                                                           \
    for (b = (const u8 *) (ptr), i = 0; i < (u32) (size); i++) {                                                       \
        h = (h ^ b[i]) * 16777619u;                                                                                    \
    }
    words[0] = (u32) (mat - sNMats);
    words[1] = (u32) (size_t) tris;
    words[2] = (u32) count;
    words[3] = g.geometryMode;
    words[4] = (u32) g.combinerShadeAlpha | (u32) g.curMatrix << 8 | (u32) g.billboard << 16 |
               (u32) sTabLoadNoted << 24;
    words[5] = sSprFlat;
    words[6] = (u32) sSprValid | (sSprFrame == (u32) sFrameCount ? 2u : 0u);
    words[7] = numVerts;
    PART_HASH(words, sizeof(words));
    PART_HASH(sSprVerts, (numVerts + 1) * sizeof(RspVertex));
    PART_HASH(g.prim, 4);
    PART_HASH(g.env, 4);
    PART_HASH(&g.tiles[0], sizeof(g.tiles[0]) * 2);
    PART_HASH(g.matrices[2], sizeof(g.matrices[2]));
#undef PART_HASH
    return h;
}

/* DKR_PART_DIRECT_CHECK: the usual way's tile has reached the lane (lane_try). */
static void part_chk_note(const NMat *mat, const Triangle *tris, s32 count) {
    sPartChkHash = part_chk_hash(mat, tris, count, sPartChkVerts);
    sPartChkHits++;
}

/* The start, as native_particle_begin does it from a particle's record, and a billboard's anchor, matrix load,
 * billboard mode and white primitive colour commands do. */
static inline void part_direct_begin(const Gfx *dl) {
    u32 info = dl[2].words.w0;
    BC(bc_sprite_start());
    sTriStateValid = FALSE;
    if (info & (1u << 28)) {
        unpack_rgba(dl[3].words.w0, g.env);
        unpack_rgba(dl[3].words.w1, g.prim);
        g.primLodFrac = 0;
    } else if (info & (1u << 29)) {
        unpack_rgba(0xFFFFFFFFu, g.prim); // (the game's white primitive colour before a billboard's sprite)
        g.primLodFrac = 0;
    }
    if (sAnyPending) {
        forget_slots(0, 1);
    }
    g.vertexIndex = 0;
    load_vertices_now((const Vertex *) seg_addr(dl[0].words.w1), 1, 0, g.matrices[g.curMatrix],
                      (g.geometryMode & G_FOG) != 0, g.billboard);
    g.vertexIndex = 1;
    sMtxGen++;
    __builtin_memcpy(g.matrices[2], seg_addr(dl[0].words.w0), sizeof(g.matrices[2]));
    g.curMatrix = 2;
    g.billboard = 1;
    if (UNLIKELY(sIkeyOn)) {
        ikey_load(2);
    }
}

/* The tile by the sprite record the usual way reads (as wheel_usual and sprite_run_tiles make it). */
static NOINLINE void part_direct_usual(const Gfx *dl) {
    Gfx rec[3];
    u32 info = dl[2].words.w0;
    rec[0].words.w0 = (u32) (u8) G_NOOP << 24;
    rec[0].words.w1 = PORT_NDRAW_TAG | (info & 0xFFFF);
    rec[1] = dl[1];
    rec[2].words.w0 = ((info >> 16) & 0xFF) | ((info >> 24) & 1) << 16 | (1u << 17) | (1u << 18);
    rec[2].words.w1 = dl[2].words.w1;
    native_record(&rec[1], 2, info & 0xFFFF);
    sPartDStats[1]++;
}

/* What the record's path sets before the lane (native_record_append, native_sprite_free): the material's alpha mode,
 * tiles and fog, and the tile's vertices after the anchor in sSprVerts. part_direct_unload puts back what it does
 * after the tile. */
typedef struct PartKeep {
    Tile t0, t1;
    u32 geometry;
    u8 shadeAlpha;
} PartKeep;

static NOINLINE void part_direct_load(NMat *mat, const Vertex *vtx, s32 numVerts, PartKeep *keep) {
    u32 f, flatBits, ws;
    keep->t0 = g.tiles[0];
    keep->t1 = g.tiles[1];
    keep->geometry = g.geometryMode;
    keep->shadeAlpha = g.combinerShadeAlpha;
    if (sFogMat) {
        g.combinerShadeAlpha = mat->shadeAlpha;
    }
    if (sAnyPending) {
        resolve_slots(0, 1); // The billboard's anchor
        forget_slots(1, 1 + numVerts);
    }
    sSprVerts[0] = g.verts[0];
    flatBits = sSprVerts[0].flat;
    g.tiles[0] = mat->tiles[0];
    g.tiles[1] = mat->tiles[1];
    g.geometryMode = mat->fog ? (keep->geometry | G_FOG) : (keep->geometry & ~G_FOG);
    ws = walk_step(WS_SPR_CORNERS);
    sTabLoadNoted = FALSE;
    load_vertices_core(sSprVerts, &g.verts[0], vtx, numVerts, 1, g.matrices[g.curMatrix], mat->fog, g.billboard, &f);
    sSprFlat = flatBits | f;
    walk_step(ws);
    sSprFrame = (u32) sFrameCount;
    sSprValid = TRUE;
}

static inline void part_direct_unload(const PartKeep *keep) {
    sPresetAxes = NULL;
    g.vertexIndex = 0;
    g.tiles[0] = keep->t0;
    g.tiles[1] = keep->t1;
    g.geometryMode = keep->geometry;
    g.combinerShadeAlpha = keep->shadeAlpha;
    sTriStateValid = FALSE;
}

#if PLAT_DEBUG_TOOLS
/* DKR_PART_DIRECT_CHECK: this path's vertices and settings made but not drawn, then the particle the usual way with
 * lane_try's note taken, and the two compared. */
static NOINLINE COLD void part_direct_checked(const Gfx *dl, NMat *mat, const Vertex *vtx, const Triangle *tris,
                                              s32 count, s32 numVerts, s32 curMatrix, s32 billboard) {
    PartKeep keep;
    u32 mine;
    s32 wrong, breakIt = sPartDirectCheck == 2 && sPartDBreakEpoch != plat_checks_epoch();
    part_direct_load(mat, vtx, numVerts, &keep);
    if (breakIt) {
        g.prim[0] ^= 1; // Rule K6: the check broken on purpose
    }
    mine = part_chk_hash(mat, tris, count, (u32) numVerts);
    if (breakIt) {
        // Put back: a billboard that sets no colour draws the usual way with the colour as it stands, so a colour
        // left off by one was off on both sides and the break went unreported (Old 3DS run 128, 0 wrong of 29,244).
        g.prim[0] ^= 1;
    }
    part_direct_unload(&keep);
    g.curMatrix = curMatrix; // The usual way's start again, from where the record began: the same colours, anchor
    g.billboard = billboard; // and matrix
    part_direct_begin(dl);
    sPartChkVerts = (u32) numVerts;
    sPartChkHits = 0;
    sPartChkArmed = 1;
    part_direct_usual(dl);
    sPartChkArmed = 0;
    if (sPartChkHits == 0 && sTabLoadNoted) {
        return; // (DKR_SPRITE_TABLE took the tile: not the lane's, nothing to compare)
    }
    wrong = sPartChkHits != 1 || sPartChkHash != mine;
    if (breakIt) {
        sPartDBreakEpoch = plat_checks_epoch();
    }
    sPartDStats[2]++;
    sPartDStats[3] += (unsigned long) wrong;
    plat_check_report("particle direct", wrong); /* the race's checks_run / checks_wrong (CSV "chk" cells) */
    if (wrong && sPartDShown < 5 && !breakIt) {
        sPartDShown++;
        plat_log("particle direct check: a particle's tile differs from the usual records' (%u lane notes), frame %d",
                 (unsigned) sPartChkHits, (int) sFrameCount);
    }
}
#endif

static NOINLINE s32 native_particle_direct(const Gfx *dl, s32 remaining) {
    u32 info, id, ws;
    s32 count, numVerts, curMatrix = g.curMatrix, billboard = g.billboard;
    NMat *mat;
    const Vertex *vtx;
    const Triangle *tris;
    if (remaining < 4) {
        return remaining; // (Bad data)
    }
    ws = walk_step(WS_ENTRY);
    info = dl[2].words.w0;
    id = info & (NMAT_MAX - 1);
    count = (s32) dl[2].words.w1;
    numVerts = (s32) ((info >> 16) & 0xFF);
    mat = &sNMats[id];
    vtx = (const Vertex *) seg_addr(dl[1].words.w0);
    tris = (const Triangle *) seg_addr(dl[1].words.w1);
    part_direct_begin(dl);
    // What the record's path tests on its way to the lane (native_record_body, native_record_append_now,
    // native_sprite_free); the lane tests the rest itself.
    if (sPartDirect && sSpriteLane && sNativeRecords && !sSpriteTable && !sSpriteLaneCheck && ((info >> 24) & 1) &&
        count > 0 && numVerts > 0 && 1 + numVerts <= MAX_VERTICES && mat->valid && nmat_textures_ok(mat)) {
#if PLAT_DEBUG_TOOLS
        if (UNLIKELY(sPartDirectCheck)) {
            part_direct_checked(dl, mat, vtx, tris, count, numVerts, curMatrix, billboard);
        } else
#endif
        {
            PartKeep keep;
            s32 did;
            if (UNLIKELY(sFogSkip)) {
                fog_mat_count(mat->shadeAlpha, mat->fog);
            }
            part_direct_load(mat, vtx, numVerts, &keep);
            did = lane_tile(mat, id, tris, count, FALSE);
            part_direct_unload(&keep);
            if (did) {
                sLaneStats[0]++;
                sNDrawStats[0]++;
                sPartDStats[0]++;
            } else {
                sPartDStats[4]++;
                part_direct_usual(dl); // (Its own lane_try counts the tile as left)
            }
        }
    } else {
        part_direct_usual(dl);
    }
    native_particle_end(((info >> 25) & 1) << 1 | ((info >> 26) & 1) << 3 | ((info >> 27) & 1) << 4);
    walk_step(ws);
    return 4;
}

/*
 * P93 (DKR_KART_WHEELS, default 0): a racer's wheels (port_drawtag.h PORT_WHEEL_TAG, one record each, in a row) drawn
 * in one go. The usual way ran five records and the whole sprite path for each wheel's two triangles, most of it
 * instruction cache misses. Here each wheel is its four vertices, its corners from what the sprite lane's table keeps
 * of its material (SprLane, lane_build; the table works with DKR_SPRITE_LANE off too) and one append to its opaque
 * bucket: the same corners and state in the same bucket and order as the usual way. A wheel on a screen edge or with a
 * triangle facing away, and a see-through one (a plane's propeller), goes into the batch by lane_tile; anything else
 * unusual (another kind of object, the 60 Hz picture, a reference or trace frame) is given to the usual records
 * (wheel_usual).
 * DKR_KART_WHEELS_CHECK=1 (test builds): each wheel is first drawn the usual way, taken back out of the batch and
 * compared with its corners and state here ("kart wheels" check). =2 (rule K6): once a race, one wheel's second corner
 * has its texture coordinate moved a texel.
 */
static unsigned long sWheelStats[5]; // Wheels drawn here, by lane_tile, the usual way; checked, wrong
static u32 sWheelBreakEpoch = ~0u, sWheelShown;

static COLD NOINLINE void wheel_log(void) {
    plat_log("kart wheels (DKR_KART_WHEELS): %lu wheels drawn in one go, %lu by the lane, %lu the usual way; "
             "check%s %lu compared, %lu wrong (600 frames)",
             sWheelStats[0], sWheelStats[1], sWheelStats[2],
             sWheelKitCheck == 2 ? " (broken on purpose, K6)" : "", sWheelStats[3], sWheelStats[4]);
    __builtin_memset(sWheelStats, 0, sizeof(sWheelStats));
}

/* A wheel's record as the ones it stands for (its three words at dl). */
static COLD NOINLINE void wheel_usual(const Gfx *dl) {
    Gfx rec[3];
    u32 info = dl[2].words.w0;
    sMtxGen++;
    __builtin_memcpy(g.matrices[2], seg_addr(dl[0].words.w0), sizeof(g.matrices[2]));
    g.curMatrix = 2;
    if (UNLIKELY(sIkeyOne)) {
        ikey_load(2); // (Otherwise its kart's delta, as the wheels drawn in one go take)
    }
    if (sAnyPending) {
        forget_slots(0, 1);
    }
    g.vertexIndex = 0;
    load_vertices_now((const Vertex *) seg_addr(dl[0].words.w1), 1, 0, g.matrices[2], (g.geometryMode & G_FOG) != 0,
                      g.billboard);
    g.vertexIndex = 1;
    BC(bc_sprite_start());
    rec[0].words.w0 = (u32) (u8) G_NOOP << 24;
    rec[0].words.w1 = PORT_NDRAW_TAG | (info & 0xFFFF);
    rec[1] = dl[1];
    rec[2].words.w0 = ((info >> 16) & 0xFF) | ((info >> 24) & 1) << 16 | (1u << 17) | (1u << 18);
    rec[2].words.w1 = dl[2].words.w1;
    native_record(&rec[1], 2, info & 0xFFFF);
    native_particle_end(((info >> 25) & 1) << 1); // (the matrix index, billboards off)
    sWheelStats[2]++;
}

/* A wheel's corners and indices from its vertices (sSprVerts), as lane_tile makes them. FALSE: a triangle is past an
 * edge or not plainly facing; -1: the whole wheel is past one edge. */
static inline s32 wheel_corners(const SprLane *e, const Triangle *tris, s32 count, s32 fog, float keepSign,
                                GfxVertex *out, u16 *indices) {
    u8 oc[SKIT_TRIS * 3], all = 0x1F;
    s32 i, k, nc = e->nc;
    for (k = 0; k < nc; k++, out++) {
        const RspVertex *in = &sSprVerts[e->cslot[k]];
        float w = in->w, x = in->x * sLaneVp.scaleX + w * sLaneVp.transX,
              y = in->y * sLaneVp.scaleY + w * sLaneVp.transY;
        u32 rgba = in->rgba;
        oc[k] = (u8) (float_sign(w - x) | (float_sign(x + w) << 1) | (float_sign(w - y) << 2) |
                      (float_sign(y + w) << 3) | ((float_sign(1e-3f - w) ^ 1u) << 4));
        all &= oc[k];
        out->x = x;
        out->y = y;
        out->z = in->z;
        out->w = w;
        if (fog) {
            rgba = (rgba & 0x00FFFFFFu) | (in->fogFlat << 24);
        }
        __builtin_memcpy(&out->r, &rgba, 4);
        out->u0 = e->cu[k];
        out->v0 = e->cv[k];
    }
    if (all != 0) {
        return -1;
    }
    for (i = 0; i < count; i++, indices += 3) {
        const u8 *tc = e->tcorner[i];
        if ((oc[tc[0]] & oc[tc[1]] & oc[tc[2]]) != 0 ||
            (!(tris[i].flags & BACKFACE_DRAW) &&
             !(sCpuCull && face_test(&sSprVerts[e->cslot[tc[0]]], &sSprVerts[e->cslot[tc[1]]],
                                     &sSprVerts[e->cslot[tc[2]]], keepSign) == FACE_FRONT))) {
            return FALSE;
        }
        indices[0] = tc[0];
        indices[1] = tc[1];
        indices[2] = tc[2];
    }
    return TRUE;
}

#if PLAT_DEBUG_TOOLS
/* DKR_KART_WHEELS_CHECK: the wheel the usual way into the (empty) batch, compared and taken back out. */
static NOINLINE COLD void wheel_check(NMat *mat, const SprLane *e, const Triangle *tris, s32 count,
                                      const GfxVertex *verts, const u16 *indices) {
    u32 flushes = sCpuFlushes, rejTris = sWalkRejectedTris, rej = sWalkRejected;
    unsigned long objTris = sObjTris[sDrawObj];
    s32 i, wrong;
    lane_reference(mat, tris, count);
    wrong = sCpuFlushes != flushes || sBatchCount != count || !draw_states_equal(&sBatchState, &e->state);
    for (i = 0; i < count * 3 && !wrong; i++) {
        const GfxVertex *a = &sBatchVerts[sBatchIndices[i]], *b = &verts[indices[i]];
        u32 ca, cb;
        __builtin_memcpy(&ca, &a->r, 4);
        __builtin_memcpy(&cb, &b->r, 4);
        wrong = a->x != b->x || a->y != b->y || a->z != b->z || a->w != b->w || ca != cb || a->u0 != b->u0 ||
                a->v0 != b->v0;
    }
    sBatchCount = 0;
    sBatchVertices = 0;
    sWalkRejectedTris = rejTris;
    sWalkRejected = rej;
    sObjTris[sDrawObj] = objTris;
    sTriStateValid = FALSE;
    sWheelStats[3]++;
    sWheelStats[4] += (unsigned long) wrong;
    plat_check_report("kart wheels", wrong); /* the race's checks_run / checks_wrong (CSV "chk" cells) */
    if (wrong && sWheelShown < 5) {
        sWheelShown++;
        plat_log("kart wheels check: a wheel differs from the usual way's, frame %d%s", (int) sFrameCount,
                 sWheelKitCheck == 2 ? " (broken on purpose, DKR_KART_WHEELS_CHECK=2)" : "");
    }
}
#endif

/* The wheel records from here on, dl at the first one's data words. Returns the words used after the first tag. */
static NOINLINE s32 native_wheels(const Gfx *dl, s32 remaining) {
    const Gfx *start = dl, *last = NULL;
    // What the usual way tests for each tile, the same for all of these
    s32 fast = sWheelKit && sNativeRecords && sWalkLean && !lane_paged_kind() && sOpaqueSortSwitch && !sRemote &&
               sDrawKind != PORT_DRAW_SKY && !g.billboard && !(sAtlasOn && ((sAtlasKinds >> sDrawKind) & 1)) &&
               !UNLIKELY(sAuditFrame | sGxBigOn | sGxMirrorOn | sGxWater | sLightOn | sIkeyOne) &&
               !UNLIKELY(sTracing) && !REF_ACTIVE();
    u8 shadeAlpha = g.combinerShadeAlpha;
    float keepSign = 1.0f;
    if (fast) {
        lane_viewport();
        keepSign = (sLaneVp.scaleX * sLaneVp.scaleY < 0.0f) != (g.vpScale[0] < 0.0f) ? -1.0f : 1.0f;
    }
    while (remaining >= 3) {
        u32 info = dl[2].words.w0, id = info & (NMAT_MAX - 1), flat;
        s32 count = (s32) dl[2].words.w1, numVerts = (s32) ((info >> 16) & 0xFF), fog, shown, done = FALSE;
        const Triangle *tris = (const Triangle *) seg_addr(dl[1].words.w1);
        NMat *mat = &sNMats[id];
        if (fast && mat->valid && ((info >> 24) & 1) && count > 0 && count <= SKIT_TRIS && numVerts <= 8 &&
            nmat_textures_ok(mat)) {
            SprLane *e = lane_entry(mat, id, tris, count);
            float(*m)[4] = (float(*)[4]) seg_addr(dl[0].words.w0);
            if (e->ok == 1 && e->nc != 0 && e->src == 0 && e->maxSlot <= numVerts &&
                (e->state.textures[0] == NULL || !e->state.textures[0]->atlas)) {
                GfxVertex verts[SKIT_TRIS * 3];
                u16 indices[SKIT_TRIS * 3];
                if (sFogMat) {
                    g.combinerShadeAlpha = mat->shadeAlpha;
                }
                load_vertices_core(sSprVerts, &sSprVerts[0], (const Vertex *) seg_addr(dl[1].words.w0), numVerts, 1, m,
                                   mat->fog, FALSE, &flat);
                if (!flat) {
                    u32 now[2];
                    __builtin_memcpy(&now[0], g.prim, 4);
                    __builtin_memcpy(&now[1], g.env, 4);
                    lane_state_now(e, now[0], now[1]);
                    fog = mat->fog && !(UNLIKELY(sFogSkip) && !g.combinerShadeAlpha); // P60 C, as draw_triangles_impl
                    // (A propeller or a fading kart's wheel is see-through: its order counts, so into the batch)
                    shown = opaque_sortable(&e->state)
                                ? wheel_corners(e, tris, count, fog, keepSign, verts, indices)
                                : FALSE;
                    if (shown < 0) {
                        // Nothing to draw (lane_tile's counts for a tile wholly past one edge)
                        sObjTris[sDrawObj] += count;
                        sWalkRejectedTris += (u32) count;
                        sWalkRejected += sWalkReject != 0;
                        sWheelStats[0]++;
                        done = TRUE;
                    } else if (shown) {
                        flush_batch(); // (what came before it, in order; almost always empty)
#if PLAT_DEBUG_TOOLS
                        if (UNLIKELY(sWheelKitCheck)) {
                            if (sWheelKitCheck == 2 && sWheelBreakEpoch != plat_checks_epoch()) {
                                sWheelBreakEpoch = plat_checks_epoch();
                                verts[1].u0 += 1.0f / 32.0f; // Rule K6: the check broken on purpose
                            }
                            wheel_check(mat, e, tris, count, verts, indices);
                        }
#endif
                        opaque_append(&e->state, verts, e->nc, indices, count);
                        sOpaquePending = TRUE;
                        sOpaqueStats[0]++;
                        prof_count(PROF_TRIANGLES, count);
                        sMix.kinds[sDrawKind].tris += count;
                        sObjTris[sDrawObj] += count;
                        sWheelStats[0]++;
                        done = TRUE;
                    } else {
                        sSprFlat = 0;
                        done = lane_tile(mat, id, tris, count, FALSE);
                        sWheelStats[1] += (unsigned long) done;
                    }
                    sNDrawStats[0] += (unsigned long) done;
                }
                g.combinerShadeAlpha = shadeAlpha;
            }
        }
        if (done) {
            last = dl;
        } else {
            wheel_usual(dl);
            last = NULL;
        }
        dl += 3;
        remaining -= 3;
        if (remaining < 4 || dl->words.w1 != PORT_WHEEL_TAG || (dl->words.w0 >> 24) != (u32) (u8) G_NOOP) {
            break;
        }
        dl++;
        remaining--;
    }
    if (last != NULL) {
        // What the usual records leave behind them
        sMtxGen++;
        __builtin_memcpy(g.matrices[2], seg_addr(last[0].words.w0), sizeof(g.matrices[2]));
        g.curMatrix = (last[2].words.w0 >> 25) & 1;
        g.vertexIndex = 0;
        if (sAnyPending) {
            forget_slots(0, 1);
        }
    }
    sTriStateValid = FALSE;
    return (s32) (dl - start);
}

/*
 * The port's tags in a frame (a no-op whose second word is a tag): draw kinds, the native records and the words they
 * own. dl is the word after the tag, remaining the words left in the list from there. Returns the words the tag used
 * after itself. Shared by the walk (run_command_list) and the record dispatcher (nframe.c, through gfx_frame_tag).
 */
/*
 * P55 S4 (DKR_FLAT_FRAME): whether this frame may run on the flat dispatcher. Its record path (native_record_flat) has
 * the step marks, census notes, kart counts and remote vertex maths compiled out, so it draws exactly what the record
 * dispatcher draws only while all of those are off. Read once at the frame start (port_gfx_run_frame).
 */
static u32 sFlatStats[3]; // Frames run flat; frames that could not be (the conditions below); the check's wrong records
static u32 sFlatChecked, sFlatLogFrame;
static s32 sFlatBroken; // DKR_FLAT_FRAME_CHECK=2 has turned the kart counts on in this frame (put back at its end)

static inline s32 flat_frame_conditions(void) {
    return !sRemote && !sWalkStepsOn && !(sCensusOn > 0 && !sCensusSkip) && !sKartCounts;
}

static s32 flat_frame_ok(void) {
    if (!sFlatFrame) {
        return FALSE;
    }
    if (!flat_frame_conditions()) {
        sFlatStats[1]++;
        return FALSE;
    }
    sFlatStats[0]++;
    sFlatNow = TRUE;
    sResMtxValid = FALSE; // P55 S4 stage 2: a matrix is reused within a frame only
    return TRUE;
}

/*
 * DKR_FLAT_FRAME_CHECK (test builds, rule K6): at every record the flat dispatcher runs, the conditions flat_frame_ok
 * found at the frame start must still hold (another thread may turn the census or the profiler's steps on mid-frame,
 * and a later change could make one of them change inside a frame); a record run flat while one of the paths it lacks
 * is live is counted wrong (the race's checks_wrong). =2 breaks it on purpose: it turns the kart counts on at the
 * frame's first record (put back at the frame end), so every later record must be reported. Logs "flat frame: N frames
 * flat, M not, K records checked, W wrong" every 600 frames.
 */
static COLD NOINLINE void flat_check_record(void) {
    s32 wrong;
    if (sFlatCheck == 2 && !sFlatBroken) {
        sFlatBroken = TRUE;
        sKartCounts = TRUE;
    }
    wrong = !flat_frame_conditions();
    sFlatChecked++;
    sFlatStats[2] += (u32) wrong;
    plat_check_report("flat frame", wrong);
}

static COLD void flat_frame_end(void) {
    sFlatNow = FALSE;
    sResBroken = FALSE;
    if (sFlatBroken) {
        sFlatBroken = FALSE;
        sKartCounts = FALSE;
    }
    if ((sFlatFrame || sFlatCheck) && sFrameCount - sFlatLogFrame >= 600) {
        sFlatLogFrame = sFrameCount;
        plat_log("flat frame: %lu frames flat, %lu not, %lu records checked, %lu wrong", (unsigned long) sFlatStats[0],
                 (unsigned long) sFlatStats[1], (unsigned long) sFlatChecked, (unsigned long) sFlatStats[2]);
        if (sFlatRes) {
            plat_log("flat res: %lu track matrices reused, %lu handle hits, %lu misses, %lu checked, %lu wrong",
                     (unsigned long) sResStats[0], (unsigned long) sResStats[1], (unsigned long) sResStats[2],
                     (unsigned long) sResStats[3], (unsigned long) sResStats[4]);
        }
    }
}

/* The tags a frame has few of (P93: the water kit's one, a racer's wheels), kept out of run_tag's copies in the walk's
 * hot code: run_tag comes here with any tag it doesn't know. Returns the commands used. */
static NOINLINE s32 rare_tag(const Gfx *dl, u32 w1, s32 remaining) {
    if (w1 == PORT_WATER_TAG) {
        return native_water_kit(dl, remaining);
    }
    if (w1 == PORT_TRACK_KIT_TAG) {
        return native_track_kit(dl, remaining);
    }
    if ((w1 & 0xFFFF0000) == PORT_WHEEL_TAG) {
        return native_wheels(dl, remaining);
    }
    if (w1 == PORT_PARTD_TAG) {
        return native_particle_direct(dl, remaining);
    }
    if ((w1 & 0xFFFF0000) == PORT_IMOVE_TAG) {
        return ikey_move(dl, w1, remaining); // DKR_INTERP60: draws that move with an object
    }
    return 0;
}

static inline __attribute__((always_inline)) s32 run_tag(const Gfx *dl, u32 w1, s32 remaining, s32 depth,
                                                         const s32 flat) {
    const Gfx *start = dl;
    if (flat && (w1 & 0xFFFF0000) == PORT_NDRAW_TAG) {
        // P55 S4: the commonest tag first (a race frame's records are ~60% DRAW), into the flat record path.
        if (UNLIKELY(sFlatCheck)) {
            flat_check_record();
        }
        return native_record_flat(dl, remaining, w1 & 0xFFFF);
    }
    if ((w1 & 0xFFFF0000) == PORT_DRAW_TAG) {
        kind_switch(w1);
#ifdef PORT_OBJ_VIEW_COUNT
    } else if ((w1 & 0xFFFF0000) == PORT_OVC_TAG) {
        // DKR_OBJ_VIEW_COUNT: the draws so far were the last tag's object; the renderer counts its pixels.
        unsigned long long now = ovc_walk_tris();
        unsigned int *p;
        flush_batch();
        p = gfx_split_call_reserve(port_ovc_mark_call, sizeof(unsigned int) * 2);
        if (p == NULL) {
            port_ovc_mark(w1, (unsigned int) (now - sOvcTrisLast));
        } else {
            p[0] = w1;
            p[1] = (unsigned int) (now - sOvcTrisLast);
            gfx_split_call_commit(p);
        }
        sOvcTrisLast = now;
#endif
    } else if (w1 == PORT_NATIVE_TAG) {
        s32 used = native_mesh(dl, remaining);
        dl += used;
    } else if (w1 == PORT_TRACK_TAG) {
        s32 used = native_track(dl, remaining, NULL);
        dl += used;
    } else if ((w1 & 0xFFFF0000) == PORT_NTRACK_TAG) {
        s32 used = native_track_tag(dl, remaining, w1 & 0xFFFF); // P79 L1 (DKR_TRACK_NMAT)
        dl += used;
    } else if (w1 == PORT_WAVE_TAG) {
        s32 used = native_wave(dl, remaining);
        dl += used;
    } else if ((w1 & 0xFFFF0000) == PORT_NDRAW_TAG) {
        s32 used = native_record(dl, remaining, w1 & 0xFFFF);
        dl += used;
    } else if ((w1 & 0xFFFF0000) == PORT_NMAT_TAG) {
        nmat_capture(w1 & 0xFFFF);
    } else if ((w1 & 0xFFFF0000) == PORT_SPRITE_TAG) {
        s32 used = native_sprite_run(dl, remaining, w1 & 0xFFFF); // P80 S (DKR_SPRITE_RUN)
        dl += used;
    } else if (UNLIKELY((w1 & 0xFFFF0000) == PORT_KART_TAG)) { // (a few a frame: kept out of the walk's hot code)
        s32 used = kart_kit_record(dl, remaining, w1 & 0xFFFF, flat);
        dl += used;
    } else if ((w1 & 0xFFFF0000) == PORT_NTEX_TAG && remaining >= 1) {
        native_texture(dl->words.w1, (s32) (w1 & 0xFF), dl - 1, depth);
        dl++;
    } else if ((w1 & 0xFFFF0000) == PORT_NRECT_TAG && remaining >= 3) {
        s32 used = native_rect(dl, w1 & 0xFFFF);
        dl += used;
    } else if (w1 == PORT_ANCHOR_TAG && remaining >= 1) {
        // G3 (DKR_NATIVE_CAMERA): the game's one vertex load into slot 0, as a record. Made at once (a load
        // that is only noted would have to be resolved before the billboard's vertices use it anyway).
        if (sAnyPending) {
            forget_slots(0, 1);
        }
        g.vertexIndex = 0;
        load_vertices_now((const Vertex *) seg_addr(dl->words.w0), 1, 0, g.matrices[g.curMatrix],
                          (g.geometryMode & G_FOG) != 0, g.billboard);
        g.vertexIndex = 1;
        BC(bc_sprite_start());
        dl++;
    } else if ((w1 & 0xFFFF0000) == PORT_PART_TAG) {
        // P54 2b-D (DKR_NATIVE_PARTICLES): a sprite particle's commands as two records (port_drawtag.h).
        if (w1 & 1) {
            native_particle_end(w1);
        } else if (remaining >= 2) {
            native_particle_begin(dl);
            dl += 2;
        }
    } else if ((w1 & 0xFFFF0000) == PORT_MTXF_TAG && remaining >= 1) {
        u32 index = w1 & 3;
        sMtxGen++;
        __builtin_memcpy(g.matrices[index], seg_addr(dl->words.w0), sizeof(g.matrices[index]));
        g.curMatrix = index;
        if (UNLIKELY(sIkeyOn)) {
            ikey_load(index);
        }
        dl++;
    } else if ((w1 & 0xFFFF0000) == PORT_IKEY_TAG) {
        // DKR_INTERP60: whose matrices come next (an object's, by a hash of it, or the world's).
        if (UNLIKELY(sIkeyOn)) {
            ikey_tag(w1);
        }
    } else if (w1 == (PORT_LIGHT_TAG | 1) && remaining >= 4) {
        s32 k;
        for (k = 0; k < 4; k++) {
            u32 bits = dl[k].words.w1;
            __builtin_memcpy(&sLight[k], &bits, 4);
        }
        sLightOn = TRUE;
        dl += 4;
    } else if (w1 == PORT_LIGHT_TAG) {
        sLightOn = FALSE;
    } else {
        dl += rare_tag(dl, w1, remaining); // (the water kit's and the wheels' records)
    }
    return (s32) (dl - start);
}

static HOT_WALK void run_command_list(const Gfx *dl, s32 maxCommands, s32 depth) {
    // Commands left to run: a G_DMADL's count, or (no list is that long) as good as no limit, so that the loop tests
    // one count rather than the limit and the count.
    s32 remaining = (maxCommands < 0) ? 0x7FFFFFFF : maxCommands;

    while (remaining > 0) {
        u32 w0 = dl->words.w0;
        u32 w1 = dl->words.w1;
        u32 op = w0 >> 24;
        u32 info = sOpInfo[op];
        if (UNLIKELY(sCensusOn > 0) && !sCensusSkip && !sPrewarming) { // (The texture prewarm runs load lists outside any frame)
            census_command(dl, w0, w1, depth);
        }
        if (UNLIKELY(sOpCountOn > 0)) {
            sOpCount[op]++;
            if (op != 0xC0 && (u32) sDrawKind < PORT_DRAW_KINDS) {
                sOpKind[sDrawKind][op]++;
            }
        }
        dl++;
        remaining--;
        if (UNLIKELY(sTracing)) {
            trace_command(depth, w0, w1);
        }
        if (sWalkTimed && (info & 7) != sWalkPart) {
            walk_switch_timed(info & 7);
        }
        if (!(info & OP_KEEPS_STATE)) {
            sTriStateValid = FALSE;
        }

        switch (op) {
            case OP(G_NOOP):
#ifdef PORT_NATIVE_OPS
                if (w0 & NOP_MARK) {
                    if (((w0 >> 19) & 15) == NOP_EXT && ((w0 >> 15) & 15) == NOPX_TEXRECT && remaining >= 2) {
                        u32 r0, r1;
                        s32 flip;
                        read_rect(dl - 1, &r0, &r1, &g.rdpHalf1, &g.rdpHalf2, &flip);
                        dl += 2;
                        remaining -= 2;
                        sTriStateValid = FALSE;
                        texture_rectangle(r0, r1, flip);
                    } else if (((w0 >> 19) & 15) == NOP_EXT) {
                        if (native_ext(w0, w1, dl - 1, depth)) {
                            return;
                        }
                    } else {
                        u32 ws = walk_step(WS_OPS);
                        native_op(w0, w1);
                        walk_step(ws);
                    }
                    break;
                }
#endif
                {
                    s32 used = run_tag(dl, w1, remaining, depth, 0);
                    dl += used;
                    remaining -= used;
                }
                break;
            case OP(G_SPNOOP):
            case OP(G_RDPLOADSYNC):
            case OP(G_RDPPIPESYNC):
            case OP(G_RDPTILESYNC):
            case OP(G_RDPFULLSYNC):
            case OP(G_SETKEYGB):
            case OP(G_SETKEYR):
            case OP(G_SETCONVERT):
            case OP(G_SETPRIMDEPTH):
            case OP(G_CULLDL):
                break;

            case OP(G_MTX):
                load_matrix((const Mtx *) seg_addr(w1), (w0 >> 22) & 3);
                g.curMatrix = (w0 >> 22) & 3;
                if (UNLIKELY(sIkeyOn)) {
                    ikey_load((w0 >> 22) & 3);
                }
                break;

            case OP(G_MOVEMEM):
                if (((w0 >> 16) & 0xFF) == G_MV_VIEWPORT) {
                    const Vp *vp = (const Vp *) seg_addr(w1);
                    s32 i;
                    for (i = 0; i < 3; i++) {
                        sMtxGen++;
                        g.vpScale[i] = vp->vp.vscale[i] * 0.25f;
                        g.vpTrans[i] = vp->vp.vtrans[i] * 0.25f;
                    }
                }
                break;

            case OP(G_VTX): {
                s32 count = ((w0 >> 19) & 0x1F) + 1;
                if (w0 & 0x00010000) {
                    if (g.billboard) {
                        g.vertexIndex = 1;
                    }
                } else {
                    g.vertexIndex = 0;
                }
                load_vertices((const Vertex *) seg_addr(w1), count, g.vertexIndex);
                g.vertexIndex += count;
                sMix.kinds[sDrawKind].verts += count;
                break;
            }

            case OP(G_TRIN):
                draw_dkr_triangles((const Triangle *) seg_addr(w1), (w0 >> 4) & 0xFFF, (w0 >> 16) & 1);
                g.vertexIndex = 0;
                break;

            case OP(G_DL):
            case OP(G_DMADL):
                if (call_display_list(w0, w1, dl - 1, depth)) {
                    return;
                }
                break;

            case OP(G_ENDDL):
                return;

            case OP(G_SETGEOMETRYMODE):
                g.geometryMode |= w1;
                break;

            case OP(G_CLEARGEOMETRYMODE):
                g.geometryMode &= ~w1;
                break;

            case OP(G_SETOTHERMODE_H):
                set_other_mode(&g.omH, (w0 >> 8) & 0xFF, w0 & 0xFF, w1);
                break;

            case OP(G_SETOTHERMODE_L):
                set_other_mode(&g.omL, (w0 >> 8) & 0xFF, w0 & 0xFF, w1);
                break;

            case OP(G_RDPSETOTHERMODE):
                g.omH = w0 & 0x00FFFFFF;
                g.omL = w1;
                break;

            case OP(G_TEXTURE):
                break;

            case OP(G_MOVEWORD):
                switch (w0 & 0xFF) {
                    case OP(G_MW_BILLBOARD):
                        g.billboard = w1 & 1;
                        break;
                    case OP(G_MW_MVPMATRIX):
                        g.curMatrix = (w1 >> 6) & 3;
                        if (UNLIKELY(sIkeyOn)) {
                            ikey_select();
                        }
                        break;
                    case OP(G_MW_FOG):
                        sTriStateValid = FALSE;
                        g.fogMul = (s16) (w1 >> 16);
                        g.fogOffset = (s16) (w1 & 0xFFFF);
                        break;
                    default:
                        break;
                }
                break;

            case OP(G_POPMTX):
                break;

            case OP(G_RDPHALF_1):
                g.rdpHalf1 = w1;
                break;

            case OP(G_RDPHALF_2):
                g.rdpHalf2 = w1;
                break;

            case OP(G_TEXRECT):
            case OP(G_TEXRECTFLIP): {
                // The texture coordinates follow in two G_RDPHALF commands.
                const Gfx *h1 = dl;
                const Gfx *h2 = dl + 1;
                g.rdpHalf1 = h1->words.w1;
                g.rdpHalf2 = h2->words.w1;
                dl += 2;
                remaining -= 2;
                texture_rectangle(w0, w1, op == G_TEXRECTFLIP);
                break;
            }

            case OP(G_FILLRECT):
                fill_rectangle(w0, w1);
                break;

            case OP(G_SETSCISSOR):
                g.scissor[0] = ((w0 >> 12) & 0xFFF) >> 2;
                g.scissor[1] = (w0 & 0xFFF) >> 2;
                g.scissor[2] = ((w1 >> 12) & 0xFFF) >> 2;
                g.scissor[3] = (w1 & 0xFFF) >> 2;
                break;

            case OP(G_SETCIMG):
                g.colorImage = seg_addr(w1);
                break;

            case OP(G_SETZIMG):
                g.depthImage = seg_addr(w1);
                break;

            case OP(G_SETTIMG):
                g.timg.fmt = (w0 >> 21) & 7;
                g.timg.siz = (w0 >> 19) & 3;
                g.timg.width = (w0 & 0xFFF) + 1;
                g.timg.addr = seg_addr(w1);
                break;

            case OP(G_SETCOMBINE):
                g.combineW0 = w0 & 0x00FFFFFF;
                g.combineW1 = w1;
                decode_combiner();
                break;

            case OP(G_SETENVCOLOR):
                unpack_rgba(w1, g.env);
                break;

            case OP(G_SETPRIMCOLOR):
                unpack_rgba(w1, g.prim);
                g.primLodFrac = w0 & 0xFF;
                break;

            case OP(G_SETBLENDCOLOR):
                unpack_rgba(w1, g.blendColor);
                break;

            case OP(G_SETFOGCOLOR):
                unpack_rgba(w1, g.fogColor);
                break;

            case OP(G_SETFILLCOLOR):
                g.fillColor = w1;
                break;

            case OP(G_SETTILE): {
                Tile *t = &g.tiles[(w1 >> 24) & 7];
                t->fmt = (w0 >> 21) & 7;
                t->siz = (w0 >> 19) & 3;
                t->line = (w0 >> 9) & 0x1FF;
                t->tmem = w0 & 0x1FF;
                t->palette = (w1 >> 20) & 0xF;
                t->cmt = (w1 >> 18) & 3;
                t->maskt = (w1 >> 14) & 0xF;
                t->shiftt = (w1 >> 10) & 0xF;
                t->cms = (w1 >> 8) & 3;
                t->masks = (w1 >> 4) & 0xF;
                t->shifts = w1 & 0xF;
                break;
            }

            case OP(G_SETTILESIZE): {
                Tile *t = &g.tiles[(w1 >> 24) & 7];
                t->uls = (w0 >> 12) & 0xFFF;
                t->ult = w0 & 0xFFF;
                t->lrs = (w1 >> 12) & 0xFFF;
                t->lrt = w1 & 0xFFF;
                break;
            }

            case OP(G_LOADBLOCK):
                load_block((w1 >> 24) & 7, (w0 >> 12) & 0xFFF, ((w1 >> 12) & 0xFFF), w1 & 0xFFF);
                break;

            case OP(G_LOADTILE):
                load_tile((w1 >> 24) & 7, (w0 >> 12) & 0xFFF, w0 & 0xFFF, w1 & 0xFFF);
                break;

            case OP(G_LOADTLUT):
                load_tlut((w1 >> 24) & 7, (w1 >> 14) & 0x3FF);
                break;

            default:
                break;
        }
    }
}

static void run_dl(const Gfx *dl, s32 maxCommands) {
    run_command_list(dl, maxCommands, 0);
}

#ifdef PORT_NATIVE_OPS
/*
 * The record dispatcher (roadmap R4, DKR_NATIVE_FRAME, nframe.c) shares the walk's own handlers instead of copies of
 * them: these are its way in (gfx_internal.h). Each does exactly what run_command_list does for the same words.
 */
HOT s32 gfx_frame_tag(const Gfx *data, u32 w1, s32 remaining, s32 depth) {
    return run_tag(data, w1, remaining, depth, 0);
}

void gfx_frame_op(u32 w0, u32 w1) {
    u32 ws = walk_step(WS_OPS);
    native_op(w0, w1);
    walk_step(ws);
}

/* P55 S4 (DKR_FLAT_FRAME, run_flat_frame): the same, for frames with nothing timed, counted or sent to the backend's
 * vertex maths (flat_frame_ok), so the record path is native_record_flat and a state op goes to native_op directly. */
HOT s32 gfx_frame_tag_flat(const Gfx *data, u32 w1, s32 remaining, s32 depth) {
    return run_tag(data, w1, remaining, depth, 1);
}

HOT void gfx_frame_op_flat(u32 w0, u32 w1) {
    native_op(w0, w1);
}

s32 gfx_frame_ext(u32 w0, u32 w1, const Gfx *where, s32 depth) {
    return native_ext(w0, w1, where, depth);
}

/* A texture rectangle's three words (the op at rect). */
void gfx_frame_texrect(const Gfx *rect) {
    u32 r0, r1;
    s32 flip;
    read_rect(rect, &r0, &r1, &g.rdpHalf1, &g.rdpHalf2, &flip);
    sTriStateValid = FALSE;
    texture_rectangle(r0, r1, flip);
}

/* Commands the dispatcher leaves to the walk (N64 commands, as the game or a list wrote them). */
void gfx_frame_walk(const Gfx *dl, s32 maxCommands, s32 depth) {
    run_command_list(dl, maxCommands, depth);
}

/*
 * A list call (NOPX_CALL, or an N64 G_DL / G_DMADL) at depth: what native_ext and call_display_list do before they run
 * the called list. Returns the list to run (its commands converted to native ops, nop_static), or NULL when there is
 * nothing to run: a bad address (*stop set: the calling list ends, as in the walk), the depth limit, or a texture's
 * load list set by handle (R3).
 */
HOT const Gfx *gfx_frame_list(u32 addr, s32 maxCommands, const Gfx *where, s32 depth, s32 *stop) {
    const Gfx *list;
    if (UNLIKELY(bad_list_address(addr))) {
        log_bad_list_address(addr, where);
        *stop = TRUE;
        return NULL;
    }
    if (depth >= DL_STACK_SIZE) {
        return NULL;
    }
    list = (const Gfx *) seg_addr(addr);
    if (sTexHandleOn && handle_call(list, maxCommands, FALSE)) {
        return NULL;
    }
    nop_static(list, maxCommands);
    return list;
}

/* The walk census for a word the dispatcher runs itself (DKR_WALK_CENSUS, while gfx_frame_census_on). */
void gfx_frame_census(const Gfx *at, s32 depth) {
    sCensusRecords = TRUE;
    census_command(at, at->words.w0, at->words.w1, depth);
    sCensusRecords = FALSE;
}
s32 gfx_frame_census_on(void) {
    return sCensusOn > 0 && !sCensusSkip && !sPrewarming;
}
#endif

/******************************** Decoding textures at load time ********************************/

/*
 * Textures used to be decoded the first time a frame drew them, a hitch whenever the camera turned to something new.
 * Now the game hands each texture it loads to the renderer (port_gfx_texture_loaded, from load_texture), and the
 * renderer decodes it before its next frame, while the level is still loading. Textures the game frees
 * (port_gfx_texture_freed) leave the cache at the same point, so it only ever holds what the level uses and has no
 * reason to evict any of it. The game thread only writes the queue and the renderer only reads it.
 * DKR_TEX_PREWARM=0 goes back to decoding on first use.
 */
#define TEX_QUEUE_SIZE 1024
#define TEX_QUEUE_COMMANDS 20

typedef struct TexQueueEntry {
    const u8 *start, *end;      // A freed texture's memory
    Gfx cmd[TEX_QUEUE_COMMANDS]; // A loaded texture's load commands (a copy: the texture may be freed before it runs)
    const Gfx *list;            // Where they are (R3: the key of the texture's handle, see TexHandle)
    s32 numCommands;            // 0 for a freed texture
} TexQueueEntry;

static TexQueueEntry sTexQueue[TEX_QUEUE_SIZE];
static u32 sTexQueueHead; // Written by the game threads, under sTexQueueLock
static u32 sTexQueueTail; // Written by the renderer
static u32 sTexQueueDropped;
static s32 sPrewarmOff = -1;
/* The game thread and the background track loader (thread30) both load and free textures, so writers take turns:
   otherwise both could fill the same slot, or the renderer read a slot still being filled. */
static PlatSem *sTexQueueLock;

/* Takes the writers' lock and returns the next free slot, or NULL (lock released) when the queue is full. */
static TexQueueEntry *tex_queue_slot(void) {
    u32 head;
    PlatSem *lock = __atomic_load_n(&sTexQueueLock, __ATOMIC_ACQUIRE);
    if (lock == NULL) {
        PlatSem *expected = NULL;
        lock = plat_sem_create(1);
        if (!__atomic_compare_exchange_n(&sTexQueueLock, &expected, lock, FALSE, __ATOMIC_ACQ_REL,
                                         __ATOMIC_ACQUIRE)) {
            lock = expected; // Another writer made it first (the one made here is never used: a one-off leak).
        }
    }
    plat_sem_wait(lock);
    head = sTexQueueHead;
    if (head - __atomic_load_n(&sTexQueueTail, __ATOMIC_ACQUIRE) >= TEX_QUEUE_SIZE) {
        sTexQueueDropped++; // The renderer catches up at its next frame; the texture is decoded when drawn instead.
        plat_sem_post(lock);
        return NULL;
    }
    return &sTexQueue[head % TEX_QUEUE_SIZE];
}

/* Publishes the slot from tex_queue_slot and releases the writers' lock. */
static void tex_queue_push(void) {
    __atomic_store_n(&sTexQueueHead, sTexQueueHead + 1, __ATOMIC_RELEASE);
    plat_sem_post(sTexQueueLock);
}

/* Game thread: a texture was loaded, and these commands (from material_init) load it for drawing. */
void port_gfx_texture_loaded(const void *commands, s32 numCommands) {
    const Gfx *cmd = (const Gfx *) commands;
    TexQueueEntry *e;
    s32 i;
    if (numCommands <= 0 || numCommands > TEX_QUEUE_COMMANDS || (e = tex_queue_slot()) == NULL) {
        return;
    }
    for (i = 0; i < numCommands; i++) {
        e->cmd[i] = cmd[i];
    }
    e->list = cmd;
    e->numCommands = numCommands;
    tex_queue_push();
}

/* Game thread: the texture data in [start, end) was freed. */
void port_gfx_texture_freed(const void *start, const void *end) {
    TexQueueEntry *e = tex_queue_slot();
    if (e == NULL) {
        return;
    }
    e->start = (const u8 *) start;
    e->end = (const u8 *) end;
    e->numCommands = 0;
    tex_queue_push();
}

/* For the memory line after each level load: how much the texture cache holds, to tell a leak from a full cache. */
PLAT_COLD void port_gfx_log_cache(void) {
    s32 i, used = 0, stale = 0;
    u32 bytes = 0;
    for (i = 0; i < TEX_CACHE_SIZE; i++) {
        if (sTexCache[i].used) {
            used++;
            bytes += (u32) sTexCache[i].width * sTexCache[i].height;
            if (sFrameCount - (s32) sTexCache[i].lastFrame > 600) {
                stale++;
            }
        }
    }
    plat_log("texture cache: %d of %d entries (%d not drawn for 600 frames), %u K texels", (int) used,
             TEX_CACHE_SIZE, (int) stale, (unsigned) (bytes / 1024));
}

/* Forgets the remembered hashes of texture data in [start, end). */
static void drop_hashes(const u8 *start, const u8 *end) {
    s32 i;
    for (i = 0; i < HASH_CACHE_SIZE; i++) {
        if (sHashCache[i].data >= start && sHashCache[i].data < end) {
            sHashCache[i].data = NULL;
        }
    }
}

/* Drops the cache entries of texture data in [start, end) decoded (or loaded again) before queue position seq (a
 * decode during a frame is stamped with the next position, so a free there drops it too), and their handles. */
static void drop_entries(const u8 *start, const u8 *end, u32 seq) {
    s32 i;
    for (i = 0; i < TEX_CACHE_SIZE; i++) {
        if (sTexCacheAddr[i] >= start && sTexCacheAddr[i] < end && (s32) (sTexCache[i].seq - seq) <= 0) {
            free_entry_later(&sTexCache[i]);
        }
    }
    handle_drop_range(start, end, seq);
}

/*
 * R3 (with DKR_NATIVE_TEXHANDLE): a texture the game frees while it builds a frame was often drawn earlier in that
 * same frame (a level load's last frame frees the old level's objects after drawing them), and its records would be
 * drawn without it: the walk ran the free first (prewarm_textures, before the frame), so the record found its
 * texture gone and was dropped (census record_dropped, objects.c:4648, the intro and every level load). Now a free
 * waits for the walk of the frame it was made in: os_sp.c notes the queue's head as each frame is handed over
 * (port_gfx_frame_textures), and a free at or past the head of the frame before the one being walked is kept here
 * until a later frame. Its remembered hashes still go at once, so a texture loaded over it is hashed afresh; and the
 * entries it drops are only those decoded before it (TexCacheEntry.seq): a texture loaded again at the same place,
 * which the cache finds as the same entry, is stamped by that load and stays.
 */
#define TEX_FREES_LATER 512
static struct {
    const u8 *start, *end;
    u32 seq;
} sTexFreeLater[TEX_FREES_LATER];
static s32 sTexFreeLaterCount;

/* DKR_TEX_REUSE: the entry's memory was freed by the game, the free kept for later (DKR_LOAD_FREES): it goes at the
 * load's end unless a load takes it over. */
static s32 tex_pending_free(s32 index) {
    const u8 *addr = sTexCacheAddr[index];
    s32 i;
    for (i = 0; i < sTexFreeLaterCount; i++) {
        if (addr >= sTexFreeLater[i].start && addr < sTexFreeLater[i].end &&
            (s32) (sTexCache[index].seq - sTexFreeLater[i].seq) <= 0) {
            return TRUE;
        }
    }
    return FALSE;
}
static u32 sFrameHeads[2]; // The queue's head as the frame before and the frame being walked were handed over
static s32 sFrameHeadsKnown;

/* os_sp.c, before each frame's walk: the queue's head when the game handed that frame over. */
void port_gfx_frame_textures(unsigned int head) {
    sFrameHeads[0] = sFrameHeads[1];
    sFrameHeads[1] = head;
    if (sFrameHeadsKnown < 2) {
        sFrameHeadsKnown++;
    }
}

/* Game thread, as it hands a frame over (os_sp.c). */
unsigned int port_gfx_texture_queue_head(void) {
    return __atomic_load_n(&sTexQueueHead, __ATOMIC_ACQUIRE);
}

/* The frees whose frame has been walked (all of them with all = TRUE). */
static void apply_frees_later(s32 all) {
    s32 i, n = 0;
    for (i = 0; i < sTexFreeLaterCount; i++) {
        if (all || (s32) (sTexFreeLater[i].seq - sFrameHeads[0]) < 0) {
            drop_entries(sTexFreeLater[i].start, sTexFreeLater[i].end, sTexFreeLater[i].seq);
        } else {
            sTexFreeLater[n++] = sTexFreeLater[i];
        }
    }
    sTexFreeLaterCount = n;
}

/* A free notice at queue position seq: now, or once its frame has been walked. */
/*
 * A free kept for later still ends its entries' life as textures the game can load again: the memory is the game's to
 * load something else into, and a sampled hash can take the new texture for the old one (one hub's 64x64 I4
 * texture, a near copy of the previous level's, kept the old pixels). So the entries no longer match a lookup (their
 * hash is turned over, and the lookup memo checks it again), and a texture loaded there is decoded afresh, as it is
 * when the free goes at once. Records and handles that already hold an entry keep drawing it until the free goes.
 */
static void retire_entries(const u8 *start, const u8 *end, u32 seq) {
    s32 i, any = FALSE;
    for (i = 0; i < TEX_CACHE_SIZE; i++) {
        if (sTexCacheAddr[i] >= start && sTexCacheAddr[i] < end && sTexCache[i].used &&
            (s32) (sTexCache[i].seq - seq) <= 0) {
            sTexCache[i].hash = ~sTexCache[i].hash;
            any = TRUE;
        }
    }
    if (any) {
        for (i = 0; i < TEX_MEMO_SETS * TEX_MEMO_WAYS; i++) {
            const u8 *a = sTexCacheAddr[sTexMemo[i].entry & (TEX_CACHE_SIZE - 1)];
            if (a >= start && a < end) {
                sTexMemo[i].frame = (u32) sFrameCount - 1; // Confirmed again (tex_memo_confirm), against the hash
            }
        }
    }
}

static void free_notice(const u8 *start, const u8 *end, u32 seq) {
    drop_hashes(start, end);
    if (!sTexHandleOn || sFrameHeadsKnown < 2 || (s32) (seq - sFrameHeads[0]) < 0) {
        drop_entries(start, end, seq);
        return;
    }
    if (sTexFreeLaterCount == TEX_FREES_LATER) {
        drop_entries(sTexFreeLater[0].start, sTexFreeLater[0].end, sTexFreeLater[0].seq); // Full: the oldest now
        __builtin_memmove(&sTexFreeLater[0], &sTexFreeLater[1], sizeof(sTexFreeLater[0]) * (TEX_FREES_LATER - 1));
        sTexFreeLaterCount--;
    }
    retire_entries(start, end, seq);
    sTexFreeLater[sTexFreeLaterCount].start = start;
    sTexFreeLater[sTexFreeLaterCount].end = end;
    sTexFreeLater[sTexFreeLaterCount].seq = seq;
    sTexFreeLaterCount++;
}

/*
 * Renderer, before a frame: decodes the textures loaded since the last one, and forgets the freed ones. The load
 * commands run against a scratch copy of the tile and TMEM state, with RGBA16 palettes. The filter doesn't matter: a
 * texture drawn with the other one shares the decoded copy (see texture_with_filter).
 */
/*
 * Not every texture the game stops using is freed where the cache hears of it (port_gfx_texture_freed): some sit in
 * memory that is simply loaded over later. Their entries stayed until the cache's 2048 slots wrapped round, and on
 * a PC autorun some 650 of 1400 entries were such leftovers after ten races, holding GPU memory. The Old 3DS ran out
 * of it after a few dozen races, and textures that couldn't be uploaded were drawn white (the HUD's numbers).
 * So at each level load, the entries not drawn during the last two levels (a race and the menus around it) whose
 * memory now holds something else are freed (DKR_TEX_SWEEP=1; 2 frees them whatever the memory holds, 0 never).
 */
static u32 sSweepFrames[2];

static s32 sweep_stale_textures(void) {
    u32 before = sSweepFrames[0];
    s32 mode = plat_switch("DKR_TEX_SWEEP", 1), i, swept = 0;
    if (mode != 0 && before != 0) {
        for (i = 0; i < TEX_CACHE_SIZE; i++) {
            TexCacheEntry *e = &sTexCache[i];
            if (e->used && e->lastFrame < before && !texture_in_use(e, NULL)) {
                if (mode == 1) {
                    // Kept while its memory still holds the same bytes: the game may draw it again (a texture
                    // loaded once and used in some races only), and dropping it would make a hitch then.
                    u32 hash = sample_hash(e->addr, e->hashSize);
                    if (e->tlut != NULL) {
                        hash ^= sample_hash(e->tlut, e->tlutBytes) * 31;
                    }
                    if (hash == e->hash) {
                        continue;
                    }
                }
                free_entry_later(e);
                swept++;
            }
        }
    }
    sSweepFrames[0] = sSweepFrames[1];
    sSweepFrames[1] = (u32) sFrameCount;
    return swept;
}

/* P53 (DKR_LOAD_PREWARM): what the passes during a level load did, for one log line at the load's end. */
static s32 sLoadDecoded, sLoadFreed, sLoadPasses;
static unsigned long long sLoadDecodeNs, sLoadFreeNs, sLoadPrewarmNs, sLoadUploadWaitNs;

static void prewarm_textures(void) {
    static Tile savedTiles[ARRAY_COUNT(g.tiles)];
    static TmemLoad savedTmem[ARRAY_COUNT(g.tmem)];
    static const TmemLoad noLoad;
    u32 head = __atomic_load_n(&sTexQueueHead, __ATOMIC_ACQUIRE);
    u32 tail = sTexQueueTail;
    u32 savedOmH;
    u64 savedTmemValid;
    const u8 *savedTlut;
    u32 savedTlutCount;
    s32 savedTlutFirst;
    s32 decoded = 0, freed = 0, swept = 0, i;
    unsigned long long start, elapsed, mark, decodeNs = 0, freeNs = 0, sweepNs = 0;
    static u32 sDropsSeen;
    u32 drops = __atomic_load_n(&sTexQueueDropped, __ATOMIC_RELAXED);

    if (drops != sDropsSeen) {
        // A full queue lost a free notice: forget every remembered hash, so a new texture loaded where a freed one
        // was (same size, within DKR_TEX_REHASH frames) is hashed afresh instead of matching the old one's entry.
        sDropsSeen = drops;
        __builtin_memset(sHashCache, 0, sizeof(sHashCache));
        handle_forget_all(); // (R3) Nor a handle of a list loaded over since
    }
    if (sTexFreeLaterCount > 0) {
        SETUP_MARK("frame set-up: frees kept for later");
        apply_frees_later(!sTexHandleOn);
    }
    sTexSeqNow = tail;
    if (tail == head) {
        return;
    }
    SETUP_MARK("frame set-up: texture queue (decodes, frees)");
    if (sPrewarmOff < 0) {
        const char *env = plat_getenv("DKR_TEX_PREWARM");
        sPrewarmOff = (env != NULL && env[0] == '0');
    }
    if (sPrewarmOff) {
        __atomic_store_n(&sTexQueueTail, head, __ATOMIC_RELEASE);
        return;
    }
    start = plat_time_ns();
    for (i = 0; i < ARRAY_COUNT(g.tiles); i++) {
        savedTiles[i] = g.tiles[i];
    }
    for (i = 0; i < ARRAY_COUNT(g.tmem); i++) {
        savedTmem[i] = g.tmem[i];
    }
    savedTmemValid = g.tmemValid;
    savedOmH = g.omH;
    savedTlut = g.tlutAddr;
    savedTlutCount = g.tlutCount;
    savedTlutFirst = g.tlutFirst;
    g.omH = (g.omH & ~((3 << G_MDSFT_TEXTFILT) | (3 << G_MDSFT_TEXTLUT))) | G_TF_BILERP | G_TT_RGBA16;
    sPrewarming = TRUE;
    for (; tail != head; tail++) {
        TexQueueEntry *e = &sTexQueue[tail % TEX_QUEUE_SIZE];
        sTexSeqNow = tail;
        mark = plat_time_ns();
        if (e->numCommands == 0) {
            free_notice(e->start, e->end, tail);
            freed++;
            freeNs += plat_time_ns() - mark;
        } else {
            for (i = 0; i < ARRAY_COUNT(g.tmem); i++) {
                g.tmem[i] = noLoad;
            }
            g.tmemValid = 0;
            // The list's run also kept as its texture's handle (R3, see TexHandle).
            {
                GfxTexture *tex = handle_learn(e->list, e->cmd, e->numCommands);
                if (tex != NULL) {
                    s32 k = tex_entry_of(tex);
                    if (k >= 0) {
                        sTexCache[k].seq = tail; // Loaded (again) now: a free before this spares it
                    }
                    decoded++;
                }
            }
            decodeNs += plat_time_ns() - mark;
        }
    }
    sPrewarming = FALSE;
    sTexSeqNow = tail;
    __atomic_store_n(&sTexQueueTail, tail, __ATOMIC_RELEASE);
    for (i = 0; i < ARRAY_COUNT(g.tiles); i++) {
        g.tiles[i] = savedTiles[i];
    }
    for (i = 0; i < ARRAY_COUNT(g.tmem); i++) {
        g.tmem[i] = savedTmem[i];
    }
    g.tmemValid = savedTmemValid;
    g.omH = savedOmH;
    g.tlutAddr = savedTlut;
    g.tlutCount = savedTlutCount;
    g.tlutFirst = savedTlutFirst;
    sTriStateValid = FALSE;
    if (sBetweenFrames) {
        // P53: one of a level load's passes. The sweep (once per load) and the log line wait for its last pass.
        sLoadDecoded += decoded;
        sLoadFreed += freed;
        sLoadDecodeNs += decodeNs;
        sLoadFreeNs += freeNs;
        return;
    }
    // Level loads, not the odd object texture coming and going mid-race.
    if (decoded + freed >= 16) {
        SETUP_MARK("frame set-up: stale sweep");
        mark = plat_time_ns();
        swept = sweep_stale_textures();
        sweepNs = plat_time_ns() - mark;
    }
    elapsed = plat_time_ns() - start;
    if (decoded + freed >= 16 || elapsed >= 1000000) {
        SETUP_MARK("frame set-up: textures log line");
        plat_log("textures: %d decoded at load, %d freed, %d stale dropped, %.1f ms (decodes %.1f, frees %.1f, sweep "
                 "%.1f; frame %d, %u replaced while in use, %u not queued)",
                 (int) decoded, (int) freed, (int) swept, elapsed / 1e6, decodeNs / 1e6, freeNs / 1e6, sweepNs / 1e6,
                 (int) sFrameCount, (unsigned) sRecentEvictions, (unsigned) sTexQueueDropped);
    }
}

/*
 * P53 round 3 (DKR_LOAD_VRAM, default on an Old 3DS; proposals/3ds-race-start-hub-hitch-plan.md): at the load's end,
 * after the uploads are drained, the backend copies every texture waiting for VRAM at once, behind the black screen
 * (gfxb_textures_to_vram_now), instead of 16 a frame in the first ~12 racing frames, each of which took 75-84 ms on an
 * Old 3DS (runs 88-90, #678). Through the split queue so it runs on the backend's thread in order with the uploads,
 * then drained so the frees and the track bake below see the final addresses. 0 = the old way (bench row "old way").
 */
static void load_vram_call(void *payload) {
    (void) payload;
    gfxb_textures_to_vram_now();
}

/* P85 (DKR_LOAD_VRAM_EARLY): a load's texture pass before its end starts the VRAM copies of what is uploaded so far,
 * on the backend's thread after those uploads (the split queue keeps the order), and nobody waits for them here. */
static void load_vram_early_call(void *payload) {
    (void) payload;
    gfxb_textures_to_vram_early();
}

static void load_vram_early(void) {
    void *rec;
    if (plat_switch("DKR_LOAD_VRAM", plat_old_3ds()) == 0 || plat_switch("DKR_LOAD_VRAM_EARLY", plat_old_3ds()) == 0) {
        return;
    }
    rec = gfx_split_call_reserve(load_vram_early_call, 8);
    if (rec == NULL) {
        gfxb_textures_to_vram_early(); // The calls aren't queued: this thread is the backend's
        return;
    }
    gfx_split_call_commit(rec);
    gfx_split_kick();
}

static void load_vram(void) {
    void *rec;
    if (plat_switch("DKR_LOAD_VRAM", plat_old_3ds()) == 0) {
        return;
    }
    rec = gfx_split_call_reserve(load_vram_call, 8);
    if (rec == NULL) {
        gfxb_textures_to_vram_now(); // The calls aren't queued: this thread is the backend's
        return;
    }
    gfx_split_call_commit(rec);
    gfx_split_kick();
    gfx_split_drain();
}

int gfx_load_vram_cells(char *out, int size) {
    return plat_snprintf(out, size, ",%.1f,%u,%u,%u", gGfxLoadVram.us / 1e3, gGfxLoadVram.copies, gGfxLoadVram.early,
                         gGfxLoadVram.jobs);
}

/* 2026-12-17 (#742): after load_sd_wait_ms: the least linear memory free during the load's copies, the staging peak
 * (KB) and the staged runs sent one job a texture for want of linear memory. */
int gfx_load_linear_cells(char *out, int size) {
    return plat_snprintf(out, size, ",%u,%u,%u", gGfxLoadVram.linearLowKb, gGfxLoadVram.stagePeakKb,
                         gGfxLoadVram.stageRefused);
}

/* A level load begins (port_load_begin): an earlier load's copy check result is dropped, so a race's chk cells count
 * only its own load's (Bench 31 run 117: the K6 row's menu load after its race left 1 wrong for the next race). */
void gfx_load_vram_check_clear(void) {
    gGfxLoadVram.checkRan = 0;
    sTexReuseCheckRan = 0; // DKR_TEX_REUSE_CHECK: likewise
    sTexReuseChecked = sTexReuseWrong = 0;
}

/* DKR_TEX_REUSE_CHECK: the reused textures compared since the last race took them, and how many differed. */
int gfx_tex_reuse_check_take(int *checked, int *wrong) {
    if (!sTexReuseCheckRan) {
        return FALSE;
    }
    sTexReuseCheckRan = 0;
    *checked = (int) sTexReuseChecked;
    *wrong = (int) sTexReuseWrong;
    sTexReuseChecked = sTexReuseWrong = 0;
    return TRUE;
}

int gfx_load_vram_check_take(int *wrong) {
    if (!gGfxLoadVram.checkRan) {
        return FALSE;
    }
    gGfxLoadVram.checkRan = 0;
    *wrong = gGfxLoadVram.checkWrong;
    return TRUE;
}

/*
 * P53 (DKR_LOAD_PREWARM): the renderer thread, between frames, during a level load (os_sp.c's textures-only item):
 * decodes the textures queued so far now, instead of at the next frame's set-up, and wakes the backend to upload them.
 * With drain set (the load's end) it also waits for the backend to finish the uploads, runs the load's one sweep of
 * stale textures and logs the load's line, so the first frame after the load starts with nothing left to do.
 */
void port_gfx_textures_between_frames(int drain) {
    unsigned long long start = plat_time_ns();
    s32 loadFrees = plat_switch("DKR_LOAD_FREES", 1) != 0, laterFrees = 0;
    port_gfx_init();
    sTexDyingMax = loadFrees ? TEX_DYING_MAX : 64;
    if (sOpaquePending) {
        plat_log("textures between frames: a batch was still open"); // The frame's end flushes it; never expected
        OPAQUE_FLUSH();
    }
    if (sLoadPasses == 0) {
        // P85: a new load's VRAM copy figures (the old way, LOAD_VRAM 0, leaves them 0)
        gGfxLoadVram.us = gGfxLoadVram.copies = gGfxLoadVram.early = gGfxLoadVram.jobs = gGfxLoadVram.kb = 0;
        gGfxLoadVram.linearLowKb = gGfxLoadVram.stagePeakKb = gGfxLoadVram.stageRefused = 0;
        sTexReuse = plat_switch("DKR_TEX_REUSE", 0) != 0 && loadFrees; // Its candidates are the load's kept frees
        sTexReuseCheck = plat_switch("DKR_TEX_REUSE_CHECK", 0);
        sTexReused = sTexReusedKb = 0;
        sTexReuseBroke = 0; // (K6: once a load, so a race's own load is broken; port_load_begin drops the others')
    }
    sTexReuseDrained = 0;
    texpack_frame(); // G8: the pack the setting names, opened before the load's textures are decoded
    if (sLoadPasses == 0) {
        texpack_load_begin();
    }
    sTexPackOn = texpack_active() || texpack_dumping();
    sBetweenFrames = TRUE;
    prewarm_textures();
    sBetweenFrames = FALSE;
    sLoadPasses++;
    gfx_split_kick(); // Uploads queued: the backend starts on them now, not once 16 KB or a frame's end are queued
    if (!drain) {
        load_vram_early(); // P85 (DKR_LOAD_VRAM_EARLY): their VRAM copies start now, while the load goes on
    }
    sLoadPrewarmNs += plat_time_ns() - start;
    if (drain) {
        s32 swept = 0;
        unsigned long long mark = plat_time_ns(), waitNs, sweepNs;
        gfx_split_drain();
        waitNs = plat_time_ns() - mark;
        sLoadUploadWaitNs += waitNs;
        load_vram(); // P53 round 3 (DKR_LOAD_VRAM): logs its own line with its time
        mark = plat_time_ns();
        if (loadFrees && sTexFreeLaterCount > 0) {
            // P57 A3 (DKR_LOAD_FREES, default 1): the frees the load noted (the old level's textures, kept until a
            // frame after them was walked, R3) go now, behind the black screen, after the drain above (nothing queued
            // still uses them), not in the first racing frame's set-up. Every frame handed over has been walked
            // (port_rcp_textures_now waits for them), so none still draws them. 0 = as before.
            laterFrees = sTexFreeLaterCount;
            apply_frees_later(TRUE);
            dying_reclaim(TRUE);
            mark = plat_time_ns();
        }
        if (sLoadDecoded + sLoadFreed >= 16) {
            swept = sweep_stale_textures();
        }
        track_bake_at_load(); // P55 S1 (DKR_TRACK_BAKE): the native track's meshes, while the screen is black
        sweepNs = plat_time_ns() - mark;
        if (sLoadDecoded + sLoadFreed > 0) {
            plat_log("textures before the first frame: %d decoded, %d freed, %d stale dropped in %.1f ms during the "
                     "load (%d passes; decodes %.1f, frees %.1f, sweep %.1f), uploads done %.1f ms after (frame %d, %u "
                     "not queued; %d kept frees applied at the load's end)",
                     (int) sLoadDecoded, (int) sLoadFreed, (int) swept, (sLoadPrewarmNs + sweepNs) / 1e6,
                     (int) sLoadPasses, sLoadDecodeNs / 1e6, sLoadFreeNs / 1e6, sweepNs / 1e6,
                     sLoadUploadWaitNs / 1e6, (int) sFrameCount, (unsigned) sTexQueueDropped, (int) laterFrees);
        }
        if (sTexReuse) {
            plat_log("textures reused at the load: %u (%u KB), not decoded, uploaded, copied or freed; hashing and "
                     "search %.1f ms (frames since the last load %.1f); check: %u compared, %u differ",
                     (unsigned) sTexReused, (unsigned) sTexReusedKb, sTexReuseNs / 1e6, sTexReuseFrameNs / 1e6,
                     (unsigned) sTexReuseChecked, (unsigned) sTexReuseWrong);
            sTexReuseNs = sTexReuseFrameNs = 0;
        }
        texpack_load_end(); // G8: the pack's cache file reaches the card; its line in the log
        sLoadDecoded = sLoadFreed = sLoadPasses = 0;
        sLoadDecodeNs = sLoadFreeNs = sLoadPrewarmNs = sLoadUploadWaitNs = 0;
    }
}

/******************************** Entry points ********************************/

static s32 sGfxInitialised;

void port_gfx_init(void) {
    if (!sGfxInitialised) {
        const char *trace = plat_getenv("DKR_TRACE_FRAME");
        sGfxInitialised = TRUE;
        sTraceFrame = (trace != NULL) ? port_atoi(trace) : -1;
        gfxb_init();
#ifdef PORT_GFX_REFERENCE
        {
            const char *diff = plat_getenv("DKR_DIFF_EVERY");
            sDiffEvery = (diff != NULL) ? port_atoi(diff) : 0;
            if (sDiffEvery > 0) {
                refb_init();
                sRefInitialised = TRUE;
                if (!refb_ready()) {
                    plat_log("DKR_DIFF_EVERY: no memory for the reference renderer, left off");
                    sDiffEvery = 0;
                }
            }
        }
#endif
    }
}

#ifdef PORT_GFX_REFERENCE
/* A snapshot: the frame is also drawn by the reference renderer, both images are saved as for DKR_DIFF_EVERY, and
 * every draw is logged. */
static COLD void start_snapshot(void) {
    char path[256];
    gPlatSnapshotRequested = 0;
    if (!sRefInitialised || !refb_ready()) {
        refb_init(); // (Tries the heap again if it was short last time)
        sRefInitialised = TRUE;
    }
    sRefActive = refb_ready(); // Without its buffers, the snapshot has the GPU's picture and the log only
    if (!sRefActive) {
        sSnapGpuOnly = TRUE;
        plat_log("snapshot: no memory for the reference renderer's picture");
    }
    sTraceFrame = sFrameCount;
    plat_log_keep();
    plat_snprintf(path, sizeof(path), "%s/diff_%05d_log.txt", plat_data_dir(), (int) sFrameCount);
    plat_log_copy_to(path);
    gfxb_log_draws((int) sFrameCount);
    plat_log("snapshot of frame %d", (int) sFrameCount);
}

/* Saves the reference renderer's and the GPU's pictures of a snapshot or DKR_DIFF_EVERY frame. */
static COLD void end_reference_frame(void) {
    char path[256];
    refb_end_frame();
    plat_snprintf(path, sizeof(path), "%s/diff_%05d_ref.png", plat_data_dir(), (int) sFrameCount);
    refb_save_png(path);
    plat_snprintf(path, sizeof(path), "%s/diff_%05d_gpu.bin", plat_data_dir(), (int) sFrameCount);
    gfxb_capture_frame(path);
    sRefActive = FALSE;
    // The renderer closes the snapshot's log once the GPU has drawn the frame.
}
#endif

/* P60 C (DKR_FOG_SKIP): the fogged vertices whose fog factor was left out and worked out, every 600 frames while the
 * switch is on (CI's fog skip check looks for a line with some left out). */
static COLD void fog_skip_log_600(void) {
    plat_log("fog skip: %u fog factors left out, %u worked out in 600 frames", (unsigned) sFogSkipped,
             (unsigned) sFogWorked);
    // Review E: fogged record replays, how many found the walk's combiner flag not their material's (what DKR_FOG_MAT
    // corrects), and how many materials' combiners read the shade alpha (only those can draw differently).
    plat_log("fog skip records: %u fogged replays, %u with the walk's combiner not the material's, %u read the shade "
             "alpha (DKR_FOG_MAT %d)",
             (unsigned) sFogMatReplays, (unsigned) sFogMatDiffer, (unsigned) sFogMatReads, (int) sFogMat);
    sFogSkipped = sFogWorked = 0;
    sFogMatReplays = sFogMatDiffer = sFogMatReads = 0;
}

/* The GPU vertex maths' meshes, every 600 frames (port_gfx_run_frame). */
static COLD void mesh_log_600(void) {
    plat_log("meshes: %u KB, %u draws, %u made, %u not recorded, %u data changes", (unsigned) (sMeshBytes / 1024),
             (unsigned) sMeshStats[0], (unsigned) sMeshStats[1], (unsigned) sMeshStats[2], (unsigned) sMeshStats[3]);
}

void port_gfx_run_task(void *taskPtr) {
    port_gfx_run_frame((const void *) ((OSTask *) taskPtr)->t.data_ptr, FALSE);
}

/*
 * One frame, from its record buffer (R5: the native frame queue hands it over without an OSTask). solo (DKR_FRAME_DIRECT
 * 2): the whole frame on the calling thread, off the game's core, with the two-core renderer's calls made directly and
 * the system core's share it lends kept.
 */
/* NOINLINE (P57 D): kept out of frame_thread, which LTO otherwise grows by this whole function. */
NOINLINE void port_gfx_run_frame(const void *frameDl, int solo) {
    int snapshot;
    plat_core0_set(PLAT_C0_WALK_WORKING, 1); // P75 U3: core 0 busy with the walk (until the frame is handed over)
    port_gfx_init();
    plat_vfp_frame("walk"); // P60 A2: logs the VFP mode once; DKR_VFP_RUNFAST
    sFrameCount++;
    texpack_frame(); // G8: follows the Texture pack setting (a compare when nothing changed)
    sTexPackOn = texpack_active() || texpack_dumping();
    if (UNLIKELY(sFogSkip) && sFrameCount % 600 == 0) {
        fog_skip_log_600();
    }
    kind_frame_start(sFrameCount);
#ifdef PORT_BREAK_COUNT
    if (bc_on()) {
        bc_frame();
    }
#endif
    if (UNLIKELY(sSpriteKit) && sFrameCount % 600 == 0) {
        sprite_kit_log();
    }
    if (UNLIKELY(sSpriteLane)) {
        atlas_pinned_frame();
        if (sFrameCount % 600 == 0) {
            sprite_lane_log();
            part_direct_log();
        }
    }
    if (UNLIKELY(sTrackKeep | sBoxQuick) && sFrameCount % 600 == 0) {
        track_keep_log();
    }
    if (UNLIKELY(sWheelKit) && sFrameCount % 600 == 0) {
        wheel_log();
    }
    if (UNLIKELY(sHudBatch | sSpriteBatch)) {
        atlas_pinned_frame();
        if (sFrameCount % 600 == 0) {
            if (sHudBatch) {
                hud_batch_log();
            }
            if (sSpriteBatch) {
                spr_batch_log();
            }
            if (sSpriteRunOn) {
                sprite_run_log();
            }
        }
    }
#ifdef PORT_GFX_REFERENCE
    sRefActive = (sDiffEvery > 0 && sFrameCount % sDiffEvery == 0);
#endif
    // A frame the walk needs drawn at once (a snapshot, a traced frame, the reference renderer's) is made directly.
    // On a New 3DS so are frames with GPU vertex maths, whose walk asks the backend about each model
    // (gfxb_model_check, the guard band of the backend's last frame); the Old 3DS races them on the two-core renderer.
    snapshot = gPlatSnapshotRequested; // Read once: another thread sets it
    gfx_split_frame_start(solo || REF_ACTIVE() || snapshot || sFrameCount == sTraceFrame ||
                          (!plat_old_3ds() && plat_switch("DKR_GPU_TRANSFORM", plat_gpu_maths_setting() >= 1)),
                          solo);
    if (UNLIKELY(sGpuKindMarks)) {
        gpu_kind_send(PORT_DRAW_OTHER); // The frame's first kind (kind_frame_start set it without a switch)
    }
#ifdef PORT_GFX_REFERENCE
    if (UNLIKELY(snapshot)) {
        start_snapshot();
    }
#endif
    STALL_MARK(NULL, 0, 0);
    SETUP_BEGIN();
    STALL_MARK("frame set-up: switches", 0, 0);
    REF_CALL(refb_start_frame());
    sTracing = sFrameCount == sTraceFrame;
    read_switches();
    gx_tex_frame();
    gx_fx_frame();
    if (UNLIKELY(sGxTexCheck)) {
        gx_tex_check(sFrameCount);
    }
    STALL_MARK("frame set-up: native maths hand-over", 0, 0);
    {
        // The buckets change threads only with the queue empty (see sRemote).
        static s32 hooked;
        s32 remote = sNativeRemote != 0 && gfx_split_active();
        if (remote && !hooked) {
            gfx_split_set_hooks(eng_close, native_piece_run);
            hooked = TRUE;
        }
        if (remote != sRemote) {
            gfx_split_drain();
            sRemote = remote;
        }
        native_remote_take();
        gfx_governor_frame(); // P75 U3 (gfx_governor.inc)
    }
    if (UNLIKELY(sSplitRef)) {
        split_ref_frame(sFrameCount);
    }
    STALL_MARK("frame set-up: triangle lists", 0, 0);
    native_tris_take();
    STALL_MARK("frame set-up: dying textures", 0, 0);
    dying_reclaim(FALSE);
    STALL_MARK("frame set-up: textures", 0, 0);
    prewarm_textures();
    decode_late_frame(); // DKR_TEX_LATE_CHECK, after the frees
    STALL_MARK("frame set-up: loads forgotten", 0, 0);
    forget_all_loads();
    sLightOn = FALSE;
    // The native track (NR4) works with the two-core renderer on either console, as the Old 3DS's model draws do.
    sGpuTransform = (plat_old_3ds() || !gfx_split_active() || sNativeTrackSwitch || sNativeGpuSwitch || sWaveSwitch) &&
                    !sGxBigOn && // (gx_big.inc: every corner is made by the CPU, as the New 3DS's are)
                    gfxb_gpu_transform();
    sCpuCull = sCpuCullSwitch && gfxb_cpu_cull_ok() && !gGfxSweep;
    sCullMargin = sCpuCull ? gfxb_cpu_cull_margin() : 0.0f;
    sTrackMesh = sGpuTransform && sTrackMeshSwitch;
    sModelMesh = sGpuTransform && sModelMeshSwitch;
    STALL_MARK("frame set-up: track", 0, 0);
    track_frame_start();
    wave_frame_start();
    ikey_frame_start(); // DKR_INTERP60 (gfx_interp.inc)
    STALL_MARK("frame set-up: meshes", 0, 0);
    if (!sTrackMesh && !sModelMesh) {
        if (sMeshBytes > 0) {
            gfx_split_drain(); // Frees go through the backend's frame slot, which the second renderer thread may be using
            mesh_drop_all();
        }
    } else {
        mesh_age();
        if (UNLIKELY(sFrameCount % 600 == 0)) {
            mesh_log_600();
        }
    }
    g.vertexIndex = 0;
    g.billboard = 0;
    sTriStateValid = FALSE;
    if (g.scissor[2] == 0) {
        g.scissor[2] = GFX_SCREEN_WIDTH;
        g.scissor[3] = GFX_SCREEN_HEIGHT;
    }
    gPlatGfxStage = "running a display list";
    STALL_MARK("frame start (switches, textures, meshes)", 0, 0);
    SETUP_END();
    walk_begin();
    walk_steps_begin();
    sCensusSkip = TRUE;
    if (UNLIKELY(sCensusOn > 0) && gPortNativeOps) { // (Frames before the first level load still write N64 commands)
        sCensusSkip = FALSE;
        sCensusFrames++;
        CENSUS_FRAME_BEGIN(level_id(), gPortLevelLoads);
    }
    // R4: with every native switch on, the frame is records, run by the record dispatcher. Frames that are traced,
    // snapshot, drawn by the reference renderer or op counted keep the walk, which those tools read.
    if (sNativeFrame && gPortNativeOps && sNativeRecords && sTexHandleOn && port_native_leftovers() &&
        port_native_camera() && !sTracing && !snapshot && !REF_ACTIVE() && sOpCountOn <= 0) {
        if (flat_frame_ok()) {
            run_flat_frame((const Gfx *) frameDl); // P55 S4 (DKR_FLAT_FRAME)
        } else {
            run_native_frame((const Gfx *) frameDl);
        }
    } else {
        run_dl((const Gfx *) frameDl, -1);
    }
    if (UNLIKELY(sFlatFrame || sFlatCheck)) {
        flat_frame_end();
    }
    STALL_MARK("track flush", 0, 0);
    track_flush();
    STALL_MARK("batch flush", 0, 0);
    flush_batch();
    if (UNLIKELY(sGxFxOn)) {
        if (sGxBigOn) {
            gx_big_frame_end();
        }
        gx_fx_frame_end(); // Graphics upgrades: the screen effects, when no HUD followed the scene
    }
    if (UNLIKELY(sCensusOn > 0) && !sCensusSkip) {
        CENSUS_FRAME_END();
    }
    kind_frame_end(); // The frame end's waits are no kind's.
    gPlatGfxStage = "ending the frame";
    walk_switch(WALK_FRAMEEND);
    STALL_MARK("opaque flush", 0, 0);
    OPAQUE_FLUSH();
    if (UNLIKELY(sIkeyOn)) {
        ikey_frame_end(); // DKR_INTERP60: the frame's verdict (gfx_interp.inc)
    }
    if (sKartKit) {
        gfxb_kit_flush(); // P77: the kit's slots written this frame, one cache flush (before the backend can submit)
    }
    STALL_MARK("backend frame end", 0, 0);
    gfx_split_frame_end();
    walk_steps_end();
    walk_end();
    plat_core0_set(PLAT_C0_WALK_WORKING, 0);
    STALL_MARK(NULL, 0, 0); // Not timed until the next frame starts
#ifdef PORT_GFX_REFERENCE
    if (UNLIKELY(sRefActive)) {
        end_reference_frame();
    } else if (UNLIKELY(sSnapGpuOnly)) {
        char path[256];
        sSnapGpuOnly = FALSE;
        plat_snprintf(path, sizeof(path), "%s/diff_%05d_gpu.bin", plat_data_dir(), (int) sFrameCount);
        gfxb_capture_frame(path);
    }
#endif
}

/* The number of frames drawn so far, for logs that need to line up with frame dumps. */
s32 port_gfx_frame_count(void) {
    return sFrameCount;
}
