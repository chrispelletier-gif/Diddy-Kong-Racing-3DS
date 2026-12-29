/*
 * citro3d (PICA200) rendering backend for the 3DS.
 *
 * Vertices arrive in clip space already (gfx_backend.h); the vertex shader only fits them to the top screen.
 * The RDP colour combiner is compiled into TEV stages, see compile_combiner().
 */
#include <3ds.h>
#include <citro3d.h>
#include <math.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gfx/gfx_backend.h"
#include "gfx/gfx_frame_cuts.h"
#include "gfx/gfx_split.h"
#include "gfx/gfx_waves.h"
#include "gfx/gx_water2.h"
#include "plat/plat.h"
#include "plat/profile.h"
#include "plat/recorder.h"
#include "plat/settings.h"
#include "plat/shown.h"
#include "shader_shbin.h"
#include "gsl_shbin.h"
#include "gs_ladder.h"
#include "shader_marker.h" // DKR_MTX2_RACE_ARM: what a hang marker says (port/tools/shader_marker_test.c)

/* v28: textures in VRAM by default on the Old 3DS in the PICA_ALL build (benches #432/#436: steadier frames on
 * Whale Bay, even elsewhere); off elsewhere, as before. DKR_TEX_VRAM=0/1 still decides. */
static int tex_vram_default(void) {
#ifdef PICA_ALL
    return plat_old_3ds();
#else
    return 0;
#endif
}

/* The display transfer converts the RGBA8 target to the screen's RGB8 and, with anti-aliasing, averages each 2x2 (or
 * 2x1) block of pixels. */
#define DISPLAY_TRANSFER_FLAGS(scaling)                                                                                \
    (GX_TRANSFER_FLIP_VERT(0) | GX_TRANSFER_OUT_TILED(0) | GX_TRANSFER_RAW_COPY(0) |                                 \
     GX_TRANSFER_IN_FORMAT(GX_TRANSFER_FMT_RGBA8) | GX_TRANSFER_OUT_FORMAT(GX_TRANSFER_FMT_RGB8) |                    \
     GX_TRANSFER_SCALING(scaling))

#define TOP_WIDTH 400
#define TOP_HEIGHT 240
/* The GPU queue is made longer than citro3d's 32 entries, for a 3D frame: two targets to clear and copy. */
#define GX_QUEUE_ENTRIES 64

/* The start of citro3d's context, which is not in its public header: the GPU command queue comes first. */
typedef struct C3DContextStart {
    gxCmdQueue_s gxQueue;
    u32 *cmdBuf;
    size_t cmdBufSize;
    float cmdBufUsage;
    u32 flags; // Which groups of settings C3Di_UpdateContext writes next (citro3d's C3DiF_ bits, below)
    shaderProgram_s *program; // The bound program (C3D_BindProgram; DKR_PROG_SWITCH's light switch reads it)
} C3DContextStart;
extern C3DContextStart __C3D_Context;
// Where citro3d's own code (C3D_TexBind) finds the flags.
_Static_assert(offsetof(C3DContextStart, flags) == 32, "citro3d's context changed");
/* Bytes of vertices per frame. Each of the two frame slots has its own buffer (see FrameSlot); races draw at most
 * about 3000 triangles, 9000 vertices, a frame, which is 48K of the largest vertices. */
#define VBO_BYTES (48 * 1024 * 48)
/* Bytes of vertex indices per frame (gfxb_draw_indexed, and the meshes' copied by gfxb_draw_meshes): three 16-bit
 * indices a triangle, more for triangles the guard band cuts up. */
#define IBO_BYTES (192 * 1024)

/*
 * What the vertex shader receives (roadmap item P5): the position already in the 3DS screen's clip space, the first
 * texture's coordinates, the colour as four bytes (the shader scales them to 0 to 1) and, only for draws that bind a
 * second texture, its coordinates; without them the shader gets (0, 0) from a fixed attribute. That makes most
 * vertices 28 bytes instead of 48. The formats can change from one draw to the next, see use_vertex_format.
 * DKR_VERTEX_FORMAT=48 writes every vertex with float colours and both coordinates, as before P5 (except that the
 * colours now run from 0 to 255, for the shader).
 */
typedef struct C3DVertex { // VFMT_SHORT
    float pos[4];
    float tc0[2];
    u8 color[4];
} C3DVertex;
typedef struct C3DVertex2 { // VFMT_LONG
    float pos[4];
    float tc0[2];
    u8 color[4];
    float tc1[2];
} C3DVertex2;
typedef struct C3DVertexOld { // VFMT_OLD
    float pos[4];
    float tc0[2];
    float tc1[2];
    float color[4];
} C3DVertexOld;
/* VFMT_MODEL is the game's own vertices for GPU vertex maths (P30, GfxModelVertex): s16 position and texture
 * coordinates and byte colours, 16 bytes; the second coordinates come from the fixed attribute. */
/* VFMT_SPRITE is a sprite point for the geometry shader (P60 D, SpriteGpuPoint below): seven attributes, v0 to v6. */
/* VFMT_STAB is a sprite table vertex (P65 rank 1, gfx_backend.h GfxTabVertex): two s16 x 4 and a byte x 4 attribute. */
typedef struct SpriteGpuPoint {
    float p[4], e1[4], e2[4]; // In the 3DS screen's clip space (to_screen's, z not yet pinned)
    float tc[4];              // p's texture coordinates, then e1's
    float tc2[4];             // e2's, then 0, 0
    u8 color[4];              // The colour, with p's alpha
    u8 alpha[4];              // q's, r's and d's alpha, then 0
} SpriteGpuPoint;
enum { VFMT_SHORT, VFMT_LONG, VFMT_OLD, VFMT_MODEL, VFMT_SPRITE, VFMT_STAB, VFMT_COUNT };
static const int sVfmtStride[VFMT_COUNT] = { sizeof(C3DVertex), sizeof(C3DVertex2), sizeof(C3DVertexOld),
                                             sizeof(GfxModelVertex), sizeof(SpriteGpuPoint), sizeof(GfxTabVertex) };
_Static_assert(sizeof(SpriteGpuPoint) == 88, "the sprite point format's attributes must add up to its stride");
_Static_assert(sizeof(GfxModelVertex) == 16, "the model vertex format's attributes must add up to its stride");
static C3D_AttrInfo sVfmtAttr[VFMT_COUNT];
static int sVfmtOld;       // DKR_VERTEX_FORMAT=48
static int sVfmtAttrSet;   // The format of citro3d's attribute setting
static int sVfmtBound = -1; // The format the vertex buffer setting reads, -1 for none yet this frame
static int sVfmtBase;      // Where in sVbo (bytes) the vertex buffer setting starts
static int sVfmtSwitches;   // Format changes in the frame
static const void *sBufMesh; // The mesh arena when the vertex buffer setting points at it (gfxb_draw_meshes), NULL for the frame's

typedef struct C3DTexture {
    C3D_Tex tex;
    float scaleU, scaleV;
    int resample;
    int shared; // tex's memory belongs to another texture (gfxb_texture_share)
    int levels; // Mipmap levels after the first that tex holds (see mip_levels)
    int point;  // Point sampled, so the levels are never used
    int tinted; // The levels are tinted (the "Show" mipmap setting)
    struct C3DTexture *prev, *next; // In sTextures (textures in VRAM, P17)
    int toVram;                     // Waiting to be copied to VRAM (promote_textures)
} C3DTexture;
_Static_assert(offsetof(C3DTexture, tex) == 0, "a C3DTexture's address is its C3D_Tex's (hang_draw_start)");

static C3D_RenderTarget *sTarget;
static C3D_RenderTarget *sTargetRight; // The right eye's, while the screen is in 3D (see the stereo section)
/* Render target size relative to the screen: 2 draws at twice the resolution and downsamples (anti-aliasing).
 * sRenderScale is the vertical one (anti-aliasing), sScaleX the horizontal one, which the 800 pixel mode also sets to
 * 2 (see apply_screen_mode). PLAT_AA_4X doubles both, PLAT_AA_2X only the vertical one: half the GPU's extra work,
 * smoothing the edges closer to horizontal. */
static int sRenderScale = 1, sScaleX = 1;
static int sDefaultAa = PLAT_AA_4X;              // The setting (settings.txt, else DKR_AA).
static volatile int sWantedAa = PLAT_AA_4X;      // plat_set_gpu_config, applied by the renderer between frames.
/* A memory fill of the colour buffer takes a pixel in the buffer's format (RGBA8): black. The 16-bit buffers setting
 * (RGB565 colour, 16-bit depth) was removed on 2026-10-29 because it changed the picture (fog went missing). */
#define CLEAR_BLACK 0x000000FF
static DVLB_s *sShaderDvlb;
static shaderProgram_s sProgram;
static u8 *sVbo; // The vertex buffer of the frame being built
static int sVboUsed; // Bytes
/* Vertices before this one have been flushed from the CPU cache this frame (see flush_new_vertices). */
static int sVboFlushed;
static u16 *sIbo; // The index buffer of the frame being built
static int sIboUsed, sIboFlushed; // Indices
static C3D_Tex sWhiteTex;
extern u32 __ctru_linear_heap, __ctru_linear_heap_size;
static int sFrameStarted;
static int sDepthOnly;
static int sClearing; // draw_clear_rect is drawing
static int sFrameFirstDraw; // No draw yet in this frame's command list
static int sDepthFillPending; // The frame's depth clear is a memory fill (see gfxb_clear_depth)
static int sFrameCount, sFrameTriangles;
// This frame's draws, those of a texture the GPU has no copy of (drawn white instead), and the times every GPU
// setting was forgotten and so written again: the per-frame list in a bug report (record_timing).
static int sFrameDraws, sFrameNoGpuTex, sFrameForgets;
/* For the hang report: the size of the last frame handed to the GPU. */
static int sLastFrameTriangles;
static float sLastFrameUsage;
static int sDrawsLeftOut;
/* Command list splits made this frame to let the GPU finish before a blended draw (see drain_before_draw). */
static int sDrainSplits, sLastDrainSplits;

/* The graphics settings, as the Settings menu sets them (any thread) and as the renderer applies them, from the start
 * of each frame: mipmaps on or off (G1, see mip_levels), and the colour boost level (G2, see add_colour_boost). */
static volatile int sMipmapSetting = 1, sColourSetting;
static int sMipmapsUsed = 1, sMipmapsShown, sColourBoost;

/*
 * The top screen (roadmap phase 6). The N64 picture is 320 pixels wide and was shown in the middle of the 400 pixel
 * wide screen.
 *  - Widescreen (G3): the game's camera is widened to 5:3 (plat_aspect_scale), so 3D draws fill the screen; flat ones
 *    (HUD, text, menus) keep their shape in the middle, see gfx_flat_x.
 *  - 800 pixel mode (G4): the screen can show 800x240 when it isn't in 3D (except on the original 2DS). The render
 *    target is twice as wide, which costs the GPU what anti-aliasing costs it; with anti-aliasing on the target is the
 *    same 800x480 as before and only its height is halved, so the extra detail across reaches the screen.
 *  - Stereo 3D (G5): see the stereo section further down.
 * The Settings menu changes them from its thread; the renderer applies them between frames (apply_screen_mode).
 */
#define NARROW (320.0f / 400.0f) // The width of the 4:3 picture on the 400 pixel screen
static volatile int sWideSetting = 1, s800Setting = 1, sStereoSetting = 1;
static int sWide;               // This frame is drawn wide
static float sScale3D = NARROW; // Clip x of 3D draws: NARROW, or 1 for widescreen
/* Edge trimming as this frame draws it (plat_3ds_guard_band_setting, read once a frame: the per-draw path stays off
 * the switch lookup, a string search that costs an Old 3DS instruction-cache refills). */
static int sGuardBandFrame = 1;
int plat_3ds_guard_band_setting(void);
static int sStereo;             // This frame is drawn twice, once for each eye
volatile int gGfx3dsStereoFrame; // The same, for the sound callback (P91, audio_ndsp.c ndsp_cb_on_core1)
static int s800;                // The screen shows 800 pixels across
static int sWideUnsupported;    // An original 2DS, which can't show 800 pixels
/* Stereo: the shader moves each vertex across by sEyeSep * (w - sEyeConv) in clip space, in opposite directions for
 * the two eyes, so what is sEyeConv away from the camera stays at the depth of the screen. Flat draws (HUD, text) get
 * w = sEyeConv * sHudW. The player's tuning (roadmap G5a-G5e, "stereo tuning" below) sets all three each frame. */
static float sEyeSep, sEyeConv = 130.0f, sHudW = 1.0f;

/*
 * DKR_WALK_VERTS (P54 step 2, see "The walk writes the vertices" below): the frame settings that converting and
 * cutting a draw's vertices read. The backend publishes its own at each frame's start (walk_publish_consts); the walk
 * takes a copy at its frame's start and converts with it, and the backend checks that copy against its own when it
 * comes to that frame. Every member is 4 bytes, so two copies compare with memcmp.
 */
typedef struct VertConsts {
    float bandX, bandY; // The guard band (sBandX, sBandY) of the main render target (see walk_publish_consts)
    float scale3D;      // sScale3D
    float conv;         // sEyeConv * sHudW: where flat draws sit in 3D
    int stereo, wide;   // sStereo, sWide
    int fastClip;       // sFastClip
    int usable;         // The lean draw would take the frame's draws (see walk_publish_consts)
} VertConsts;
static int sEyeUniform = -1; // The shader's eye uniform register, if found
static int sStereoOnce;      // DKR_STEREO_ONCE (P33): stereo frames made once and drawn twice, see stereo_once_lists
static int sOnceFrame;       // This frame is
static int sInterpFrame;     // DKR_INTERP60: this frame is made for two runs, two pictures (gpu_interp.inc)
static int sInterpRows;      // ... by its matrix rows (DKR_INTERP60_ROWS): no shader of its own, all programs draw
static int interp_no_programs(void);
static unsigned interp_rows_changed(unsigned changed);
static void interp_note_uniforms(unsigned changed);
static void interp_note_mtx2(u32 *p);
static int interp_mtx2_same(void);
static int sInterpWanted, sInterpCheck; // DKR_INTERP60, DKR_INTERP60_CHECK (gpu_interp.inc)
static volatile int sInterpChain; // gpu_interp.inc: 0 idle, 1 and 2 its runs on the GPU, 3 its second picture waits
static shaderProgram_s sProgramI; // interp.v.pica (gpu_interp.inc)
static int sEyeUniformI;
static void init_interp(void);
static int stereo_wanted(float slider);
#define EYE_CMD_WORDS 128
/* citro3d's flags (internal.h C3DiF_*): the target, and the groups of settings a frame made once writes again at its
 * start: attributes, buffers, effect, viewport, scissor, program, combiner buffer and fog, texture status, fog table,
 * textures and combiner stages. */
#define C3D_FLAG_FRAMEBUF (1u << 5)
#define C3D_ONCE_FLAGS ((1u << 2) | (1u << 3) | (1u << 4) | (1u << 6) | (1u << 7) | (1u << 8) | (1u << 9) | \
                        (1u << 14) | (1u << 17) | (7u << 23) | (0x3Fu << 26))
void C3Di_DirtyUniforms(GPU_SHADER_TYPE type);
/* DKR_RAW_REGS (P55 S3, gpu_raw.inc): citro3d's always-on flag, the draw flag, and the fog table's. */
#define C3D_FLAG_ACTIVE (1u << 0)
#define C3D_FLAG_DRAW_USED (1u << 1)
#define C3D_FLAG_FOG_LUT (1u << 17)
#define C3D_FLAG_GAS (1u << 18)
static int sRawWanted;            // DKR_RAW_REGS
static int sRawDraw;              // This frame's settings and draws are written as raw words
static int sRawOnce;              // DKR_RAW_ONCE (G5g): raw words in a stereo frame made once (DKR_STEREO_ONCE) too
static int sKcOnce;               // DKR_KC_ONCE (G5g): kart chunks (DKR_KART_CHUNK) in such a frame too
// DKR_ONCE_JOIN (G5g, build 11): a stereo frame made once handed to the GPU as one command list, not four (once_join);
// 2 is rule K6's break (the right eye's target and offset left out), 3 always finds no room. sJoinReserve: this frame's list starts that many
// words in, kept for the left eye's target and offset, which are only known at the frame's end.
static int sOnceJoin;
static u32 sJoinReserve;
static struct {
    unsigned int joined, noRoom, split, words;
} sJoinStats;
#define ONCE_JOIN_WORDS 32 // (an eye's target, formats and offset are 30 words)
static int sRawSynced;            // citro3d has nothing pending beyond what its flags say (gpu_raw.inc raw_sync)
static const struct RawBlock *sRawLast; // The block the GPU has from the last draw, NULL if unknown
static int raw_set_all_state(const GfxDrawState *state, float *su0, float *sv0, float *su1, float *sv1);
static int raw_again(void);
static void raw_emit_uniforms(unsigned changed);
static void init_model_programs(void);            // P65 slim programs (below, with model_program)
static void model_programs_frame_drawn(int frame); // Their hang markers: a frame drawn with them
static void init_water2(void);                     // Shader water (DKR_GX_WATER2, with draw_water2)
typedef struct ShaderTest ShaderTest;
static void water2_frame_start(void);
static void water2_frame_drawn(int frame);
static void raw_draw_elements(int count, const u16 *indices);
static void raw_frame_start(void);
static void raw_read_switches(void);
static inline int same_words(const void *a, const void *b, unsigned int n);

/* C3D_DrawElements for indexed triangles, or its raw words (DKR_RAW_REGS). */
static inline void draw_elements(int count, const u16 *indices) {
    if (__builtin_expect(sRawDraw, 0)) {
        raw_draw_elements(count, indices);
    } else {
        C3D_DrawElements(GPU_TRIANGLES, count, C3D_UNSIGNED_SHORT, indices);
    }
}

/*
 * The GPU reads vertices and textures from memory, not from the CPU's cache, so whatever the CPU wrote has to be
 * flushed before a command list that uses it is handed over. citro3d's default is to flush the whole linear heap
 * (tens of megabytes) at the end of every frame, and the command buffer split did the same in the middle of one
 * (roadmap item P12). Instead each texture is flushed when it is uploaded and the vertex buffer only from where the
 * last flush stopped; the command list itself is flushed by GX_CMDLIST_FLUSH. DKR_FULL_FLUSH=1 is the old way.
 */
static int sNoCull = -1;  // DKR_NO_CULL, read on set_draw_state's first use
/*
 * DKR_XLU_ALPHA_TEST (on, New 3DS; boss fights, 2026-11-08): a blended draw (alpha or additive) that writes no depth
 * leaves a pixel as it was where its alpha is 0 (dst * 1 + src * 0), so the GPU's alpha test can drop those pixels
 * before the blend reads and writes the colour buffer: the same picture for less of the GPU's memory traffic. Wizpig
 * 1's rain draws two whole-screen layers of a mostly clear 64x64 texture every frame (PC pixel count: 2 of its 4.7
 * screens a frame), and see-through water and smoke are mostly clear too. Draws with their own alpha test keep it.
 * 0 leaves the test off, as before.
 */
static int sXluAlphaTest = -1;
static int sFlushMode = -1; // drain_before_draw's settings, read on its first call (read_drain_settings)
static int sFogMode = -1; // DKR_NO_FOG / DKR_VERTEX_FOG, read on first use
static int sStateCache = -1; // DKR_STATE_CACHE, read on set_all_state's first use
static int sIndexed = -1;    // DKR_INDEXED, read on first use
static int sFull = -1; // DKR_FULL_FLUSH, re-read when the switches change (switch bench)
static int sIboAlign;   // DKR_IBO_ALIGN: each draw's indices start on an 8-index (16-byte) boundary

/* DKR_FLUSH_TEST (Old 3DS tunnel dropout bench, #306: the whole-memory flush row had no dropout): 1 = the whole
 * linear heap flushed before the frame is handed over, the written ranges as usual; 2 = no extra flush, but the frame
 * end waits as long as a whole-heap flush takes (only its timing). Read with sFull. */
static int sFlushTest;
static unsigned long long sHeapFlushNs, sHeapFlushTotalNs;
static unsigned int sHeapFlushes;

static int full_flush(void) {
    if (sFull < 0) {
        sFull = plat_switch("DKR_FULL_FLUSH", 0) != 0;
        sFlushTest = plat_switch("DKR_FLUSH_TEST", 0);
        plat_log("GPU cache flush: %s%s", sFull ? "whole linear heap" : "written ranges only",
                 sFlushTest == 1 ? ", whole heap before the hand-over" : sFlushTest == 2 ? ", heap flush's time waited" : "");
    }
    return sFull;
}

/* The whole linear heap through the GSP service, as C3D_FrameEnd(0) does, timed (logged every 600 frames). */
static void heap_flush(void) {
    unsigned long long start = plat_time_ns();
    GSPGPU_FlushDataCache((const void *) __ctru_linear_heap, __ctru_linear_heap_size);
    sHeapFlushNs = plat_time_ns() - start;
    sHeapFlushTotalNs += sHeapFlushNs;
    if (++sHeapFlushes % 600 == 0) {
        plat_log("whole-heap cache flush: %.2f ms on average (%lu KB)", sHeapFlushTotalNs / 600 / 1e6,
                 (unsigned long) (__ctru_linear_heap_size / 1024));
        sHeapFlushTotalNs = 0;
    }
}

// DKR_IBO_ALIGN (head flicker bench): pads the index buffer so a draw's indices start 16-byte aligned.
static inline void ibo_align(void) {
    if (sIboAlign) {
        sIboUsed = (sIboUsed + 7) & ~7;
    }
}

/*
 * GSPGPU_FlushDataCache asks the GSP service to write a range of the CPU's data cache out to memory for the GPU: an
 * IPC round trip to another process each time (the vertices and each command list part every frame, every texture
 * upload). svcFlushProcessDataCache does the same cache maintenance as a plain system call (roadmap item P24).
 * DKR_SVC_FLUSH=1 uses it. Switch bench #176 measured no difference (since P19 there are only a few a frame), so it
 * stays off.
 */
static int sSvcFlush;
static const void *volatile sLastFlushData; /* P59 C: the last range gpu_flush wrote out, for gpu_hang.txt */
static volatile u32 sLastFlushSize;

static void gpu_flush(const void *data, u32 size) {
    sLastFlushData = data;
    sLastFlushSize = size;
    if (sSvcFlush) {
        svcFlushProcessDataCache(CUR_PROCESS_HANDLE, (u32) data, size);
    } else {
        GSPGPU_FlushDataCache(data, size);
    }
}

/*
 * P57 E step 2 (proposals/3ds-old3ds-frame-start-end-plan.md): cuts for the parts of the backend's frame start and end
 * (GFXB_FPART_*), each behind its own switch (read_switches), default off until the Old 3DS switch bench picks them:
 *  - DKR_FE_FLUSH (vertex flush, command lists, C3D_FrameEnd): the frame's command list parts and the rest of the list
 *    (split off here instead of in C3D_FrameEnd, so the GSP service no longer flushes it in its own process) written
 *    out of the data cache by one system call over the span they share in the slot's buffer, not one per part.
 *    1 = clean and invalidate (svcFlushProcessDataCache, as now); 2 = clean only (svcStoreProcessDataCache: the GPU
 *    only reads these, so nothing needs dropping from the cache), for the vertices and indices too.
 *    DKR_FE_FLUSH_CHECK (1 default, 2 broken on purpose: the merged range left out of the check, rule K6): every list
 *    handed to the GPU lies inside a flushed range (gfx_frame_cuts.h).
 *  - DKR_FE_PRESENT_EVENT (present): a frame whose screen swap is still pending waits for the top screen's VBlank
 *    event instead of polling in 0.5 ms sleeps (each of which can cost the system core's time slice).
 *    DKR_FE_PRESENT_CHECK (1 default, 2 broken on purpose: counted before the wait): the swap is shown after it.
 *    Paced frames end long after their last swap was shown, so a race may make no wait at all and the check counts
 *    nothing (runs 57 and 63: the broken check said "ok" with 0 waits). DKR_FE_PRESENT_PROBE (bench check rows only,
 *    default 0) makes one every 8th frame: once the frame's own swap is queued, the event wait (present_probe).
 *  - DKR_FE_QUEUE_HELPER (C3D_FrameEnd): the GPU queue's start (its first jobs' submission and the GSP request) handed
 *    to a thread on the game core, 1 above the game (as libctru's GSP event thread), 2 below it (the game's idle time).
 *    The queue is only waited on, stopped or cleared once that thread (or, after 3 ms, the renderer itself) started
 *    it. DKR_FE_QUEUE_CHECK (1 default, 2 broken on purpose: one job more counted): every clear finds the queue done.
 * gfxb_frame_cuts_line reports them (the log and autorun_cores.txt) and puts the checks in the results' chk cells.
 */
static int sFeFlush, sFeFlushCheck = 1, sFePresent, sFePresentCheck = 1, sFeHelper, sFeQueueCheck = 1;
static unsigned int sFeFlushFrames, sFeFlushCalls, sFeFlushLists, sFeFlushMissing, sFeFlushChecked;
static unsigned long long sFeFlushBytes;
static unsigned int sFePresentWaits, sFePresentStill;
static int sFePresentProbe;
static unsigned int sFeProbeFrame, sFeProbeSwaps;
static volatile unsigned int sFeHanded, sFeByHelper, sFeBySelf, sFeClears, sFeClearsWrong;

/* DKR_FE_FLUSH: a range written out for the GPU, by one system call (clean only with 2). */
static void fe_store(const void *data, u32 size) {
    sLastFlushData = data;
    sLastFlushSize = size;
    if (sFeFlush == 2) {
        svcStoreProcessDataCache(CUR_PROCESS_HANDLE, (u32) data, size);
    } else {
        svcFlushProcessDataCache(CUR_PROCESS_HANDLE, (u32) data, size);
    }
    sFeFlushCalls++;
    sFeFlushBytes += size;
}

/*
 * Textures in VRAM (roadmap item P17). Every texture used to live in the linear heap in main memory, so the GPU
 * fetched its texels over the bus the CPU uses too; VRAM is the GPU's own. The CPU may not write VRAM (a write there
 * is a data abort, bug report #172), so with DKR_TEX_VRAM=1 a texture is still made and written in the linear heap,
 * then copied to VRAM by the GPU at the start of a later frame (promote_textures, a few a frame so the GPU queue
 * doesn't overflow), while that leaves vram_reserve free (room for the right eye's target when the 3D slider goes up).
 * Its linear copy is freed once the frames that may have used it are drawn. A render target that later finds no room
 * (anti-aliasing turned up, 3D) has the textures in its way moved and tries again (make_target_room, gpu_tex_room.inc;
 * before #761 evict_vram_textures moved them all), so the settings get the VRAM they always did. A texture written
 * again gets new linear memory first, as the CPU writes it (and the "Show" mipmap setting leaves the levels of one in VRAM as they were).
 * Switch bench #176 measured no gain from it (the GPU's time isn't in texel fetches), so it stays off.
 */
#define VRAM_RESERVE (TOP_WIDTH * TOP_HEIGHT * 8)
#define PROMOTE_PER_FRAME 16
static void forget_gpu_state(void);
static void defer_delete(C3DTexture *t);
/* gpu_tex_room.inc: room for a render target (DKR_TEX_ROOM), textures that found no memory (DKR_TEX_RETRY) */
static int tex_room_setting(void);
static int make_target_room(u32 size);
static void target_room_done(void);
static void missing_note(GfxTexture *tex, const GfxTexture *src);
static void missing_between_frames(void);
static int sMissingNew; // Textures that found no memory since missing_between_frames last ran
static void missing_forget(const GfxTexture *tex);
static void missing_frame(void);
static void missing_load_end(void);
static int sMissingCount, sMissingRetrying;
static int sLinearShort; // An upload found no linear memory since the render target was made
static int tex_retry_setting(void);

/* The VRAM textures leave free. None of it while main memory is short (DKR_TEX_RETRY), nor beside a 4x target, whose
 * 3 MB leave the textures too little: a target that needs room later has them moved (make_target_room). */
static u32 vram_reserve(void) {
    if (tex_retry_setting() != 0 && tex_room_setting() != 0 &&
        (sLinearShort || (sRenderScale == 2 && sScaleX == 2 && sTarget != NULL))) {
        return 0;
    }
    return VRAM_RESERVE;
}
#if PLAT_DEBUG_TOOLS
/* DKR_TEX_LATE_CHECK (gpu_late_check.inc) */
static void late_forget(const GfxTexture *tex);
static void late_note_upload(GfxTexture *tex, C3DTexture *t);
static void late_frame_start(void);
static void late_slot_drawn(int slot);
#else
#define late_forget(tex) ((void) 0)
#define late_note_upload(tex, t) ((void) 0)
#define late_frame_start() ((void) 0)
#define late_slot_drawn(slot) ((void) 0)
#endif

static int in_vram(const void *data) {
    return (u32) data >= OS_VRAM_VADDR && (u32) data < OS_VRAM_VADDR + OS_VRAM_SIZE;
}
static C3DTexture *sTextures; // Every texture, those sharing another's memory included
static int sToVram;           // How many wait to be copied to VRAM
static u32 sVramTextureBytes;
static unsigned int sPromotedFrame; // P53 round 3: textures promote_textures copied this frame (the hitch event)
static void vram_copies_settle(void); // P85 (DKR_LOAD_VRAM_BATCH): a load's copies done: their linear memory freed
static unsigned int raw_stale_total(void) __attribute__((unused)); // gpu_raw.inc: raw blocks remade because their textures changed

static void texture_link(C3DTexture *t) {
    t->prev = NULL;
    t->next = sTextures;
    if (sTextures != NULL) {
        sTextures->prev = t;
    }
    sTextures = t;
}

/* Called before a texture is deleted. */
static void texture_unlink(C3DTexture *t) {
    if (t->prev == NULL && sTextures != t) {
        return; // Not in the list.
    }
    if (t->prev != NULL) {
        t->prev->next = t->next;
    } else {
        sTextures = t->next;
    }
    if (t->next != NULL) {
        t->next->prev = t->prev;
    }
    t->prev = t->next = NULL;
    if (t->toVram) {
        t->toVram = 0;
        sToVram--;
    }
    if (!t->shared && in_vram(t->tex.data)) {
        sVramTextureBytes -= C3D_TexCalcTotalSize(t->tex.size, t->levels);
    }
}

/* Points the textures that share from's memory at to. */
static void move_shares(const void *from, void *to) {
    C3DTexture *t;
    for (t = sTextures; t != NULL; t = t->next) {
        if (t->shared && t->tex.data == from) {
            t->tex.data = to;
        }
    }
}

/*
 * Start of a frame: queues GPU copies of a few waiting textures to VRAM. The copies go in the GPU queue ahead of this
 * frame's command list, which already uses the VRAM copy; the frame being drawn now may still read the linear one,
 * which is freed with this frame's other deleted textures.
 */
#ifdef DKR_BACKEND_REPLAY
void replay_frame_copies(int on); // The replay's "home" check: these copies are the frame's, not a load's
#else
#define replay_frame_copies(on) ((void) 0)
#endif

static void promote_textures(void) {
    C3DTexture *t;
    int done = 0;
    vram_copies_settle(); // P85: the frame's start waited for the GPU, so a load's copies left over are done
    if (__builtin_expect(sMissingCount > 0, 0)) {
        missing_frame(); // DKR_TEX_RETRY
    }
    if (sToVram == 0 || sInterpChain == 1 || sInterpChain == 2) {
        // The 60 Hz picture's second run is queued from the GSP's thread (gpu_interp.inc): not two threads adding
        // to the queue at once. The textures go to VRAM on a later frame.
        return;
    }
    replay_frame_copies(1);
    for (t = sTextures; t != NULL && sToVram > 0 && done < PROMOTE_PER_FRAME; t = t->next) {
        u32 total;
        void *vram;
        C3DTexture *old;
        if (!t->toVram) {
            continue;
        }
        t->toVram = 0;
        sToVram--;
        total = C3D_TexCalcTotalSize(t->tex.size, t->levels);
        if (vramSpaceFree() < total + vram_reserve() || (old = calloc(1, sizeof(C3DTexture))) == NULL) {
            continue;
        }
        if ((vram = vramAlloc(total)) == NULL) {
            free(old);
            continue;
        }
        GX_TextureCopy((u32 *) t->tex.data, 0, (u32 *) vram, 0, total, GX_TRANSFER_RAW_COPY(1));
        old->tex.data = t->tex.data;
        move_shares(t->tex.data, vram);
        t->tex.data = vram;
        sVramTextureBytes += total;
        defer_delete(old);
        done++;
    }
    replay_frame_copies(0);
    sPromotedFrame = (unsigned int) done;
    if (done > 0) {
        forget_gpu_state(); // The bound textures' addresses changed.
    }
}

/* Moves one texture's memory from VRAM to the linear heap, with the GPU idle and outside a citro3d frame. */
PLAT_COLD static int texture_to_linear(C3DTexture *t) {
    u32 total = C3D_TexCalcTotalSize(t->tex.size, t->levels);
    void *data = linearAlloc(total);
    if (data == NULL) {
        return 0;
    }
    gpu_flush(data, total); // No dirty cache lines left to land on the copy later.
    C3D_SyncTextureCopy((u32 *) t->tex.data, 0, (u32 *) data, 0, total, GX_TRANSFER_RAW_COPY(1));
    move_shares(t->tex.data, data);
    vramFree(t->tex.data);
    t->tex.data = data;
    sVramTextureBytes -= total;
    return 1;
}

/*
 * With the GPU idle: moves every texture in VRAM to the linear heap, for a render target that needs the room.
 * Returns how many moved.
 */
PLAT_COLD static int evict_vram_textures(void) {
    C3DTexture *t;
    int moved = 0, count = 0;
    for (t = sTextures; t != NULL; t = t->next) {
        if (t->toVram) {
            t->toVram = 0; // They would only take the room back.
            sToVram--;
        }
        if (!t->shared && in_vram(t->tex.data)) {
            count++;
            moved += texture_to_linear(t);
        }
    }
    if (count > 0) {
        plat_log("textures: moved %d of %d from VRAM to main memory for a render target (%lu KB left in VRAM)",
                 moved, count, (unsigned long) (sVramTextureBytes / 1024));
        forget_gpu_state();
    }
    return moved;
}

static void flush_new_vertices(void) {
    if (sVboFlushed > sVboUsed) {
        sVboFlushed = 0; // The buffer was started again.
    }
    if (sVboUsed > sVboFlushed) {
        gpu_flush(sVbo + sVboFlushed, sVboUsed - sVboFlushed);
    }
    sVboFlushed = sVboUsed;
    if (sIboFlushed > sIboUsed) {
        sIboFlushed = 0;
    }
    if (sIboUsed > sIboFlushed && sIbo != NULL) {
        gpu_flush(sIbo + sIboFlushed, (sIboUsed - sIboFlushed) * sizeof(u16));
    }
    sIboFlushed = sIboUsed;
}

/* DKR_FE_FLUSH: flush_new_vertices by system call (clean only with 2), whatever DKR_SVC_FLUSH says. */
static void fe_flush_new_vertices(void) {
    if (sVboFlushed > sVboUsed) {
        sVboFlushed = 0;
    }
    if (sVboUsed > sVboFlushed) {
        fe_store(sVbo + sVboFlushed, sVboUsed - sVboFlushed);
    }
    sVboFlushed = sVboUsed;
    if (sIboFlushed > sIboUsed) {
        sIboFlushed = 0;
    }
    if (sIboUsed > sIboFlushed && sIbo != NULL) {
        fe_store(sIbo + sIboFlushed, (sIboUsed - sIboFlushed) * sizeof(u16));
    }
    sIboFlushed = sIboUsed;
}


/*
 * Each citro3d setter marks its group of GPU settings for writing to the command list, even when the value does not
 * change, and a batch used to call all of them: six combiner stages, blending, depth, culling, scissor, fog colour
 * and both textures, although most batches only change their texture. So the settings last passed to citro3d are
 * kept here and a setter is only called when its value changes (roadmap item P4). This mirrors citro3d's own copy
 * of the settings, not the GPU's registers, so citro3d still rewrites everything itself after the HOME menu.
 * Forgotten at the start of each frame (binding the render target resets the scissor) and when a texture is
 * uploaded (its settings may change in place). DKR_STATE_CACHE=0 sets everything for every batch, as before.
 */
static struct {
    int known; // The fields below hold what citro3d has.
    C3D_Tex *tex[2];
    C3D_TexEnv texEnv[6];
    u8 texEnvBuf; // Stages that write the combiner buffer
    u32 fogColor;
    u8 blend;
    u8 alphaTest, alphaRef;
    u8 depthEnable, depthFunc, depthMask;
    u8 earlyDepth;
    u8 decal;
    u8 cull;
    short scissor[4];
    u8 scissorFlat;
} sGpu;

PLAT_HOT static void forget_gpu_state(void) {
    sGpu.known = 0;
    sRawLast = NULL; // DKR_RAW_REGS: the next draw writes its block
    sFrameForgets++;
}

/******************************** Setup ********************************/

/*
 * Vertices arrive in clip space for the N64 screen. To fit them to the 3DS top screen (in gfxb_draw_triangles):
 *  - x is scaled into the middle of the screen, or to fill it in widescreen,
 *  - z is remapped from [-w, w] (near to far) to [-w, 0] with depth = -z / w, so nearer is larger; the N64 has no far
 *    plane, so anything beyond it is pinned to the farthest depth instead of being clipped,
 *  - then everything is rotated a quarter turn for the 3DS screen: x' = y, y' = -x.
 */
static inline void to_screen_scaled(const GfxVertex *v, float *pos, float scale3D) {
    float z = 0.5f * (v->z - v->w);
    pos[0] = v->y;
    pos[1] = -v->x * scale3D;
    pos[2] = z < 0.0f ? z : 0.0f;
    pos[3] = v->w;
}

static inline void to_screen(const GfxVertex *v, float *pos) {
    to_screen_scaled(v, pos, sScale3D);
}

/* The same for a flat draw: its 4:3 shape kept on a wide screen (gfx_flat_x), and in stereo its w made sEyeConv, so
 * that it sits at the depth of the screen, or nearer or farther by the HUD depth setting (scaling the whole position
 * leaves where it lands unchanged). */
/* stereo, conv (sEyeConv * sHudW) and wide are the frame's sStereo, sEyeConv * sHudW and sWide, passed in so that the
 * walk (DKR_WALK_VERTS, which has its own copies of them, VertConsts) converts with the very same code. */
static inline void to_screen_flat_k(const GfxVertex *v, float *pos, int flat, int stereo, float conv, int wide) {
    float z = 0.5f * (v->z - v->w);
    float f = (stereo && v->w > 0.0f) ? conv / v->w : 1.0f;
    pos[0] = v->y * f;
    pos[1] = -(wide ? gfx_flat_x(v->x, v->w, NARROW, flat) : v->x * NARROW) * f;
    pos[2] = (z < 0.0f ? z : 0.0f) * f;
    pos[3] = v->w * f;
}

static inline void to_screen_flat(const GfxVertex *v, float *pos, int flat) {
    to_screen_flat_k(v, pos, flat, sStereo, sEyeConv * sHudW, sWide);
}

static inline void place(const GfxVertex *v, float *pos, int flat) {
    if (flat) {
        to_screen_flat(v, pos, flat);
    } else {
        to_screen(v, pos);
    }
}

/* The attribute settings of the vertex formats. The shader's inputs are v0 position, v1 and v2 the texture
 * coordinates, v3 colour; the new formats list them in the same order so that only the last one differs. */
PLAT_COLD static void init_vertex_formats(void) {
    C3D_AttrInfo *attr;
    int i;
    sVfmtOld = plat_getenv("DKR_VERTEX_FORMAT") != NULL && atoi(plat_getenv("DKR_VERTEX_FORMAT")) == 48;
    for (i = 0; i < VFMT_COUNT; i++) {
        attr = &sVfmtAttr[i];
        AttrInfo_Init(attr);
        if (i == VFMT_STAB) {
            AttrInfo_AddLoader(attr, 0, GPU_SHORT, 4);
            AttrInfo_AddLoader(attr, 1, GPU_SHORT, 4);
            AttrInfo_AddLoader(attr, 2, GPU_UNSIGNED_BYTE, 4);
            continue;
        }
        if (i == VFMT_SPRITE) {
            int k;
            for (k = 0; k < 5; k++) {
                AttrInfo_AddLoader(attr, k, GPU_FLOAT, 4);
            }
            AttrInfo_AddLoader(attr, 5, GPU_UNSIGNED_BYTE, 4);
            AttrInfo_AddLoader(attr, 6, GPU_UNSIGNED_BYTE, 4);
            continue;
        }
        if (i == VFMT_MODEL) {
            AttrInfo_AddLoader(attr, 0, GPU_SHORT, 4);
            AttrInfo_AddLoader(attr, 1, GPU_SHORT, 2);
            AttrInfo_AddLoader(attr, 3, GPU_UNSIGNED_BYTE, 4);
            AttrInfo_AddFixed(attr, 2);
            continue;
        }
        AttrInfo_AddLoader(attr, 0, GPU_FLOAT, 4);
        AttrInfo_AddLoader(attr, 1, GPU_FLOAT, 2);
        if (i == VFMT_OLD) {
            AttrInfo_AddLoader(attr, 2, GPU_FLOAT, 2);
            AttrInfo_AddLoader(attr, 3, GPU_FLOAT, 4);
        } else {
            AttrInfo_AddLoader(attr, 3, GPU_UNSIGNED_BYTE, 4);
            if (i == VFMT_LONG) {
                AttrInfo_AddLoader(attr, 2, GPU_FLOAT, 2);
            } else {
                AttrInfo_AddFixed(attr, 2);
            }
        }
    }
    sVfmtAttrSet = sVfmtOld ? VFMT_OLD : VFMT_SHORT;
    C3D_SetAttrInfo(&sVfmtAttr[sVfmtAttrSet]);
    // Attribute 3 of the short and model formats: v2. The old format loads that attribute, so it doesn't mind.
    C3D_FixedAttribSet(3, 0.0f, 0.0f, 0.0f, 0.0f);
    plat_log("vertex format: %s", sVfmtOld ? "48 bytes (DKR_VERTEX_FORMAT=48)" : "28 bytes, 36 with a second texture");
}

/*
 * Makes the GPU read the vertices from sVboUsed on in format fmt, and returns the index of the first. A change of
 * format starts the buffer setting at sVboUsed (rounded up to 16 bytes) with the new stride; the same format carries
 * on from the last draw's vertices, so the settings stay as they are.
 */
/* The new buffer setting (and attribute setting) of a format change: out of line, as most draws keep the format. */
static void __attribute__((noinline)) bind_vertex_format(int fmt) {
    C3D_BufInfo *buf = C3D_GetBufInfo();
    sVboUsed = (sVboUsed + 15) & ~15;
    sVfmtBase = sVboUsed;
    if (fmt != sVfmtAttrSet) {
        C3D_SetAttrInfo(&sVfmtAttr[fmt]);
        sVfmtAttrSet = fmt;
    }
    BufInfo_Init(buf);
    BufInfo_Add(buf, sVbo + sVfmtBase, sVfmtStride[fmt],
                fmt == VFMT_SPRITE ? 7 : fmt == VFMT_SHORT || fmt == VFMT_MODEL || fmt == VFMT_STAB ? 3 : 4,
                fmt == VFMT_SPRITE ? 0x6543210 : fmt == VFMT_SHORT || fmt == VFMT_MODEL || fmt == VFMT_STAB ? 0x210 : 0x3210);
    sBufMesh = NULL;
    if (sVfmtBound >= 0) {
        sVfmtSwitches++;
    }
    sVfmtBound = fmt;
}

PLAT_HOT static int use_vertex_format(int fmt) {
    if (fmt != sVfmtBound) {
        bind_vertex_format(fmt);
    }
    // Divided by a constant for each format: the ARM11 has no divide instruction, and this is on the per-draw path.
    return fmt == VFMT_SHORT   ? (sVboUsed - sVfmtBase) / (int) sizeof(C3DVertex)
           : fmt == VFMT_LONG  ? (sVboUsed - sVfmtBase) / (int) sizeof(C3DVertex2)
           : fmt == VFMT_MODEL ? (sVboUsed - sVfmtBase) / (int) sizeof(GfxModelVertex)
                               : (sVboUsed - sVfmtBase) / (int) sizeof(C3DVertexOld);
}

/*
 * GPU self test, for finding what hangs a real 3DS when an emulator copes. Before the game starts, a few frames are
 * drawn that each add one feature of the renderer to the one before, and the bottom screen says which one never
 * finished. Once it has passed, gpu_test.txt in the data directory remembers that and later starts skip it, until
 * GPU_SELF_TEST_VERSION changes. DKR_GPU_TEST=1 runs it anyway and DKR_NO_GPU_TEST=1 never runs it.
 */

// Bump when the self test, the vertex format or the shader changes, so that the test runs again once.
#define GPU_SELF_TEST_VERSION 4
static void draw_clear_rect(const short rect[4], u32 rgba, int depthOnly);
static void apply_combiner(const GfxDrawState *state);
static void apply_fog(const GfxDrawState *state);
static void write_eye(float mul, float add);
static void hand_over_draw_parts(void);
static void init_transform(void);
static void transform_frame_drawn(int frame);
static void sprite_gs_init(void);
static void sprite_gs_frame_drawn(int frame);
static void sprite_gs_log(void);
static void sprite_table_init(void);
static void prog_light_init(void); // With the model programs (DKR_PROG_SWITCH)
static void sprite_table_frame_drawn(int frame);
static void sprite_table_log(void);
/* citro3d's own function that writes the changed settings to the command list (not in its public header). */
void C3Di_UpdateContext(void);

static int sGpuTestStep;

static void gpu_test_wait(const char *what) {
    unsigned long long start = plat_time_ns();
    while (!C3D_FrameBegin(C3D_FRAME_NONBLOCK)) {
        if (plat_time_ns() - start > 2000000000ULL) {
            plat_status("GPU test %d HUNG: %s", sGpuTestStep, what);
            gPlatGfxStage = "GPU test hung";
            for (;;) {
                plat_sleep_ns(1000000000ULL);
            }
        }
        plat_sleep_ns(250000);
    }
    C3D_FrameEnd(0); // Nothing in it: only used to wait for the GPU.
}

/* Writes a white triangle at sVboUsed in format fmt (the game's short one if -1); returns its first vertex. */
static int gpu_test_triangle(int fmt) {
    static const float xs[3] = { -0.5f, 0.5f, 0.0f }, ys[3] = { -0.5f, -0.5f, 0.5f };
    int i, first;
    if (fmt < 0) {
        fmt = sVfmtOld ? VFMT_OLD : VFMT_SHORT;
    }
    first = use_vertex_format(fmt);
    for (i = 0; i < 3; i++) {
        u8 *v = sVbo + sVboUsed + i * sVfmtStride[fmt];
        float *pos = (float *) v;
        memset(v, 0, sVfmtStride[fmt]);
        pos[0] = xs[i];
        pos[1] = ys[i];
        pos[3] = 1.0f;
        if (fmt == VFMT_OLD) {
            float *color = ((C3DVertexOld *) v)->color;
            color[0] = color[1] = color[2] = color[3] = 255.0f;
        } else {
            memset(((C3DVertex *) v)->color, 255, 4);
        }
    }
    sVboUsed += 3 * sVfmtStride[fmt];
    flush_new_vertices();
    return first;
}

static void gpu_test_step(const char *what) {
    sGpuTestStep++;
    plat_log("GPU test %d: %s", sGpuTestStep, what);
    gpu_test_wait(what);
    sVboUsed = 0;
    sVfmtBound = -1;
    C3D_FrameBegin(0);
    C3D_RenderTargetClear(sTarget, C3D_CLEAR_ALL, CLEAR_BLACK, 0);
    C3D_FrameDrawOn(sTarget);
    write_eye(0.0f, 0.0f);
}

static void gpu_test_end(const char *what) {
    C3D_FrameEnd(0);
    gpu_test_wait(what);
}

static void gpu_test_marker_path(char *out, size_t size) {
    snprintf(out, size, "%s/gpu_test.txt", plat_data_dir());
}

static int gpu_test_passed_before(void) {
    char path[256], text[32];
    int got;
    gpu_test_marker_path(path, sizeof(path));
    got = plat_load_file_start(path, text, sizeof(text) - 1);
    if (got <= 0) {
        return 0;
    }
    text[got] = '\0';
    return strncmp(text, "passed ", 7) == 0 && atoi(text + 7) == GPU_SELF_TEST_VERSION;
}

static void gpu_test_mark_passed(void) {
    char path[256], text[32];
    gpu_test_marker_path(path, sizeof(path));
    snprintf(text, sizeof(text), "passed %d\n", GPU_SELF_TEST_VERSION);
    plat_save_file(path, text, strlen(text));
}

PLAT_COLD static void gpu_self_test(void) {
    static const char *const sNames[] = {
        "empty frame",
        "triangle",
        "+ texture unit 1",
        "+ fog unit off",
        "+ scissor",
        "+ depth test",
        "+ game combiner",
        "+ fog table",
        "+ second texture coordinates",
        "+ vertex format changes",
        "game clear rectangles",
        "+ stereo eye offset",
        "+ indexed triangles",
    };
    GfxDrawState state;
    C3D_TexEnv *env;
    int i, first;

    if (plat_getenv("DKR_NO_GPU_TEST") != NULL) {
        return;
    }
    if (plat_getenv("DKR_GPU_TEST") == NULL && gpu_test_passed_before()) {
        plat_log("GPU test skipped: passed before (gpu_test.txt)");
        return;
    }
    plat_status("GPU test...");
    gPlatGfxStage = "GPU test";

    // 1: an empty frame, like the game's first one.
    gpu_test_step(sNames[0]);
    gpu_test_end(sNames[0]);

    // 2: one flat triangle with the simplest state.
    gpu_test_step(sNames[1]);
    first = gpu_test_triangle(-1);
    C3D_TexBind(0, &sWhiteTex);
    env = C3D_GetTexEnv(0);
    C3D_TexEnvInit(env);
    C3D_TexEnvSrc(env, C3D_Both, GPU_PRIMARY_COLOR, GPU_PRIMARY_COLOR, GPU_PRIMARY_COLOR);
    C3D_TexEnvFunc(env, C3D_Both, GPU_REPLACE);
    for (i = 1; i < 6; i++) {
        C3D_TexEnvInit(C3D_GetTexEnv(i));
    }
    C3D_DepthTest(false, GPU_ALWAYS, GPU_WRITE_COLOR);
    C3D_AlphaTest(false, GPU_ALWAYS, 0);
    C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_ONE, GPU_ZERO, GPU_ONE, GPU_ZERO);
    C3D_CullFace(GPU_CULL_NONE);
    C3D_SetScissor(GPU_SCISSOR_DISABLE, 0, 0, 0, 0);
    C3D_DrawArrays(GPU_TRIANGLES, first, 3);
    gpu_test_end(sNames[1]);

    // 3 to 8: add the renderer's features one at a time.
    gpu_test_step(sNames[2]);
    first = gpu_test_triangle(-1);
    C3D_TexBind(1, &sWhiteTex);
    C3D_DrawArrays(GPU_TRIANGLES, first, 3);
    gpu_test_end(sNames[2]);

    gpu_test_step(sNames[3]);
    first = gpu_test_triangle(-1);
    C3D_FogGasMode(GPU_NO_FOG, GPU_PLAIN_DENSITY, false);
    C3D_DrawArrays(GPU_TRIANGLES, first, 3);
    gpu_test_end(sNames[3]);

    gpu_test_step(sNames[4]);
    first = gpu_test_triangle(-1);
    C3D_SetScissor(GPU_SCISSOR_NORMAL, 40, 40, 200, 360);
    C3D_DrawArrays(GPU_TRIANGLES, first, 3);
    gpu_test_end(sNames[4]);

    gpu_test_step(sNames[5]);
    first = gpu_test_triangle(-1);
    C3D_DepthTest(true, GPU_GEQUAL, GPU_WRITE_ALL);
    C3D_DepthMap(true, -1.0f, 0.0002f);
    C3D_DrawArrays(GPU_TRIANGLES, first, 3);
    gpu_test_end(sNames[5]);

    memset(&state, 0, sizeof(state));
    state.combiner.numCycles = 1;
    state.combiner.rgb[0].a = GFX_CC_TEXEL0;
    state.combiner.rgb[0].b = GFX_CC_ZERO;
    state.combiner.rgb[0].c = GFX_CC_SHADE;
    state.combiner.rgb[0].d = GFX_CC_ZERO;
    state.combiner.alpha[0] = state.combiner.rgb[0];
    state.prim[0] = state.prim[1] = state.prim[2] = state.prim[3] = 255;

    gpu_test_step(sNames[6]);
    first = gpu_test_triangle(-1);
    apply_combiner(&state);
    C3D_DrawArrays(GPU_TRIANGLES, first, 3);
    gpu_test_end(sNames[6]);

    gpu_test_step(sNames[7]);
    first = gpu_test_triangle(-1);
    state.fogEnabled = 1;
    state.fogMul = 256;
    state.fogOffset = -100;
    apply_fog(&state);
    C3D_DrawArrays(GPU_TRIANGLES, first, 3);
    state.fogEnabled = 0;
    apply_fog(&state);
    gpu_test_end(sNames[7]);

    // 9 and 10: the vertex format with both texture coordinates, then changes of format within a frame (P5).
    gpu_test_step(sNames[8]);
    first = gpu_test_triangle(sVfmtOld ? VFMT_OLD : VFMT_LONG);
    C3D_DrawArrays(GPU_TRIANGLES, first, 3);
    gpu_test_end(sNames[8]);

    gpu_test_step(sNames[9]);
    for (i = 0; i < 4; i++) {
        first = gpu_test_triangle(sVfmtOld ? VFMT_OLD : (i & 1) ? VFMT_LONG : VFMT_SHORT);
        C3D_DrawArrays(GPU_TRIANGLES, first, 3);
    }
    gpu_test_end(sNames[9]);

    gpu_test_step(sNames[10]);
    {
        static const short sFull[4] = { 0, 0, GFX_SCREEN_WIDTH, GFX_SCREEN_HEIGHT };
        sVboUsed = 0;
        draw_clear_rect(sFull, 0x204080FF, 0);
        draw_clear_rect(sFull, 0, 1);
        sVboUsed = 0;
        sFrameTriangles = 0;
    }
    gpu_test_end(sNames[10]);

    // 12: the shader's stereo offset (G5) moving the triangle across.
    gpu_test_step(sNames[11]);
    first = gpu_test_triangle(-1);
    write_eye(0.05f, -0.05f);
    C3D_DrawArrays(GPU_TRIANGLES, first, 3);
    write_eye(0.0f, 0.0f);
    gpu_test_end(sNames[11]);

    // 14: vertices drawn by index (P16), the index buffer in linear memory next to the vertices.
    gpu_test_step(sNames[12]);
    first = gpu_test_triangle(-1);
    {
        static const u16 sOrder[3] = { 2, 0, 1 };
        for (i = 0; i < 3; i++) {
            sIbo[i] = (u16) (first + sOrder[i]);
        }
        gpu_flush(sIbo, 3 * sizeof(u16));
        C3D_DrawElements(GPU_TRIANGLES, 3, C3D_UNSIGNED_SHORT, sIbo);
    }
    gpu_test_end(sNames[12]);
    sVfmtBound = -1;

    plat_status("GPU test passed");
    gpu_test_mark_passed();
}

/*
 * GS hang ladder (roadmap P65 rank 4, DKR_GS_LADDER, default 0; proposals/3ds-custom-shader-plan.md section 3): which
 * rule the sprite geometry shader (P60 D, DKR_SPRITE_GS=2) broke when it froze an Old 3DS in bench run 50. After
 * Test run > GS freeze test (or with DKR_GS_LADDER=1 in env.txt), before the game starts, six steps of 30 frames each
 * are drawn, one more risky than the one before, with shaders of their own blob (gsl_*.pica, the game's shader.shbin
 * untouched):
 *   1. the geometry shader's program alone, one GS triangle a frame and nothing else;
 *   2. a GS draw, then ordinary indexed draws (citro3d issue #53's order that works);
 *   3. ordinary draws, then a GS draw (#53's order that hung, with a hard power-off);
 *   4. 20 switches a frame between the ordinary program and the GS one (our sprites' pattern);
 *   5. control for 6: the ordinary draws through a pass-through geometry shader, no other program;
 *   6. 20 switches a frame with that pass-through GS on the ordinary program too (citro3d issue #56's workaround).
 * Each step's file (gs_ladder_N.txt) says "testing" before its first draw and "passed" after its last frame, so a
 * freeze points to its step: the next start records "hung" for it and goes on with the steps after it, so every step
 * gets an answer, one power-off per hang. A GPU stall the console survives is written "gpu-hung" by the watchdog. The
 * answers are logged ("GS ladder: ...") and kept in gs_ladder.txt; a step already answered is not run again
 * (DKR_GS_LADDER=2 runs them all again). If 3 or 4 hang while 5 and 6 pass, #56's cause is ours and fix (a) works.
 * On the Old 3DS (b2096b8, 2026-11-23) all six passed, so GS freeze test 2 (plan section 3b) adds three steps that
 * come closer to P60 D's real draw (DKR_SPRITE_GS=2, which froze run 50):
 *   7. P60 D's own sprite shaders (sprite.v/g.pica: 7 outputs, stride-7 GS, 88-byte VFMT_SPRITE points), in the
 *      ladder's blob, simple state, four points a frame and nothing else;
 *   8. 20 switches a frame between those and the ladder's copy of the game's program, in a game-like state
 *      (textured and combined, fog table on, alpha blend and alpha test, depth test and write, back faces culled);
 *   9. step 8 with the game's own blob (shader.shbin's sProgram, transform.v.pica's program and P60 D's sprite GS
 *      program, as draw_sprites_gs switches them), the eye uniform written back after each, as in a race.
 * Step 10 (capped GS batches in a race) is the Old 3DS bench's sprite GS rows (DKR_SPRITE_GS_CAP).
 */
#define GS_LADDER_STEPS 9
#define GS_LADDER_FRAMES 30
#define GS_LADDER_SWITCHES 20
static const char *const sGslNames[GS_LADDER_STEPS + 2] = {
    "",
    "GS program alone, one GS triangle a frame",
    "a GS draw, then ordinary indexed draws",
    "ordinary indexed draws, then a GS draw",
    "20 switches a frame between the ordinary and GS programs",
    "control: ordinary draws through a pass-through GS, no switches",
    "20 switches a frame, pass-through GS on the ordinary program too",
    "P60 D's sprite shaders (stride 7, VFMT_SPRITE) alone",
    "20 switches a frame, sprite GS and ordinary program, game-like state",
    "20 switches a frame in the game's own blob (game, transform, sprite GS)",
    "restore of the game's program",
};
static DVLB_s *sGslDvlb;
static shaderProgram_s sGslNormal, sGslPoint, sGslThrough, sGslSprite;
static shaderProgram_s sProgramT, sProgramS; // The game's transform and sprite GS programs (defined below)
static int sProgramTUsable, sSpriteGsUsable;
static void forget_fog_lut(void);
static int sGslEyeN = -1, sGslEyeT = -1, sGslStep, sGslIdx;

static void gsl_marker_path(char *out, size_t size, int step) {
    snprintf(out, size, "%s/gs_ladder_%d.txt", plat_data_dir(), step);
}

static void gsl_marker_write(int step, const char *what) {
    char path[256], text[32];
    gsl_marker_path(path, sizeof(path), step);
    snprintf(text, sizeof(text), "%s %d\n", what, GS_LADDER_VERSION);
    plat_save_file(path, text, strlen(text));
}

/* Waits for the GPU as gpu_test_wait does; a stall writes "gpu-hung" for the step and stops there. */
static void gsl_wait(void) {
    unsigned long long start = plat_time_ns();
    while (!C3D_FrameBegin(C3D_FRAME_NONBLOCK)) {
        if (plat_time_ns() - start > 2000000000ULL) {
            gsl_marker_write(sGslStep, "gpu-hung");
            plat_log("GS ladder step %d: the GPU hung, the console still runs (%s)", sGslStep, sGslNames[sGslStep]);
            plat_status("GS ladder step %d hung the GPU: turn the console off and start again", sGslStep);
            gPlatGfxStage = "GS ladder hung";
            for (;;) {
                plat_sleep_ns(1000000000ULL);
            }
        }
        plat_sleep_ns(250000);
    }
    C3D_FrameEnd(0);
}

/* The self test's simplest state (its step 2), for every program of the ladder. */
static void gsl_state(void) {
    C3D_TexEnv *env;
    int i;
    C3D_TexBind(0, &sWhiteTex);
    env = C3D_GetTexEnv(0);
    C3D_TexEnvInit(env);
    C3D_TexEnvSrc(env, C3D_Both, GPU_PRIMARY_COLOR, GPU_PRIMARY_COLOR, GPU_PRIMARY_COLOR);
    C3D_TexEnvFunc(env, C3D_Both, GPU_REPLACE);
    for (i = 1; i < 6; i++) {
        C3D_TexEnvInit(C3D_GetTexEnv(i));
    }
    C3D_FogGasMode(GPU_NO_FOG, GPU_PLAIN_DENSITY, false);
    C3D_DepthTest(false, GPU_ALWAYS, GPU_WRITE_COLOR);
    C3D_AlphaTest(false, GPU_ALWAYS, 0);
    C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_ONE, GPU_ZERO, GPU_ONE, GPU_ZERO);
    C3D_CullFace(GPU_CULL_NONE);
    C3D_SetScissor(GPU_SCISSOR_DISABLE, 0, 0, 0, 0);
}

/* The ordinary program (or the one with the pass-through GS), set on the GPU now and its eye uniform written, as the
 * sprite shader's draw went back to the game's program (P60 D draw_sprites_gs). */
static void gsl_bind(int through) {
    C3D_BindProgram(through ? &sGslThrough : &sGslNormal);
    C3Di_UpdateContext();
    C3D_FVUnifSet(GPU_VERTEX_SHADER, through ? sGslEyeT : sGslEyeN, 0.0f, 0.0f, 0.0f, 0.0f);
}

/* One white triangle drawn by index with the bound program (prim: GPU_GEOMETRY_PRIM through the pass-through GS). */
static void gsl_ordinary_draw(GPU_Primitive_t prim) {
    int first = gpu_test_triangle(-1), i;
    u16 *idx = &sIbo[sGslIdx];
    for (i = 0; i < 3; i++) {
        idx[i] = (u16) (first + i);
    }
    gpu_flush(idx, 3 * sizeof(u16));
    sGslIdx += 8; // 16 bytes apart
    C3D_DrawElements(prim, 3, C3D_UNSIGNED_SHORT, idx);
}

/* One point through the GS program (a green triangle around the screen's middle). */
static void gsl_point_draw(void) {
    int first;
    C3D_BindProgram(&sGslPoint);
    first = gpu_test_triangle(-1); // Its first vertex is the point
    C3D_DrawArrays(GPU_GEOMETRY_PRIM, first, 1);
}

/* A game-like draw state (GS freeze test 2, steps 8 and 9): the white texture combined with the vertex colour and a
 * constant, the fog table on, alpha blend and alpha test, depth test and write, back faces culled, a scissor. */
static void gsl_game_state(void) {
    static C3D_FogLut sGslFog;
    static int made;
    C3D_TexEnv *env;
    int i;
    if (!made) {
        float data[256];
        for (i = 0; i < 128; i++) {
            data[i] = 1.0f - i / 256.0f;
            data[i + 128] = -1.0f / 256.0f;
        }
        FogLut_FromArray(&sGslFog, data);
        made = 1;
    }
    C3D_TexBind(0, &sWhiteTex);
    env = C3D_GetTexEnv(0);
    C3D_TexEnvInit(env);
    C3D_TexEnvSrc(env, C3D_Both, GPU_TEXTURE0, GPU_PRIMARY_COLOR, GPU_PRIMARY_COLOR);
    C3D_TexEnvFunc(env, C3D_Both, GPU_MODULATE);
    env = C3D_GetTexEnv(1);
    C3D_TexEnvInit(env);
    C3D_TexEnvSrc(env, C3D_Both, GPU_PREVIOUS, GPU_CONSTANT, GPU_PRIMARY_COLOR);
    C3D_TexEnvFunc(env, C3D_Both, GPU_MODULATE);
    C3D_TexEnvColor(env, 0xFFC0E0FF);
    for (i = 2; i < 6; i++) {
        C3D_TexEnvInit(C3D_GetTexEnv(i));
    }
    C3D_FogLutBind(&sGslFog);
    C3D_FogColor(0x806040);
    C3D_FogGasMode(GPU_FOG, GPU_PLAIN_DENSITY, false);
    C3D_DepthTest(true, GPU_GEQUAL, GPU_WRITE_ALL);
    C3D_AlphaTest(true, GPU_GREATER, 0);
    C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_SRC_ALPHA, GPU_ONE_MINUS_SRC_ALPHA, GPU_SRC_ALPHA,
                   GPU_ONE_MINUS_SRC_ALPHA);
    C3D_CullFace(GPU_CULL_BACK_CCW);
    C3D_SetScissor(GPU_SCISSOR_NORMAL, 8, 8, 232, 392);
}

/* Four sprite points (88-byte VFMT_SPRITE, as draw_sprites_gs writes them) through a sprite GS program: P60 D's
 * sprite.v/g.pica, the ladder blob's copy (step 7, 8) or the game's (sProgramS, step 9). */
static void gsl_sprite_draw(shaderProgram_s *prog) {
    SpriteGpuPoint *o;
    int first, i;
    use_vertex_format(VFMT_SPRITE);
    first = (sVboUsed - sVfmtBase) / (int) sizeof(SpriteGpuPoint);
    o = (SpriteGpuPoint *) (sVbo + sVboUsed);
    memset(o, 0, 4 * sizeof(SpriteGpuPoint));
    for (i = 0; i < 4; i++) {
        o[i].p[0] = -0.6f + 0.3f * i;
        o[i].p[1] = -0.6f + 0.3f * i;
        o[i].p[2] = -0.5f;
        o[i].p[3] = 1.0f;
        o[i].e1[0] = 0.2f;
        o[i].e2[1] = 0.25f;
        o[i].tc[1] = 1.0f;
        o[i].tc[2] = 1.0f;
        o[i].tc2[1] = -1.0f;
        memset(o[i].color, 255, 4);
        o[i].alpha[0] = o[i].alpha[1] = o[i].alpha[2] = 255;
    }
    sVboUsed += 4 * (int) sizeof(SpriteGpuPoint);
    flush_new_vertices();
    C3D_BindProgram(prog);
    C3D_DrawArrays(GPU_GEOMETRY_PRIM, first, 4);
}

/* Step 9's game program: shader.shbin's sProgram set on the GPU and its eye uniform written, as draw_sprites_gs goes
 * back to it. */
static void gsl_bind_game(void) {
    C3D_BindProgram(&sProgram);
    C3Di_UpdateContext();
    write_eye(0.0f, 0.0f);
}

static void gsl_run_step(int step) {
    int f, k;
    sGslStep = step;
    gsl_marker_write(step, "testing");
    plat_log("GS ladder step %d: %s: starting (a freeze from here is this step)", step, sGslNames[step]);
    plat_status("GS ladder step %d of %d...", step, GS_LADDER_STEPS);
    for (f = 0; f < GS_LADDER_FRAMES; f++) {
        gsl_wait();
        sVboUsed = 0;
        sVfmtBound = -1;
        sGslIdx = 0;
        C3D_FrameBegin(0);
        C3D_RenderTargetClear(sTarget, C3D_CLEAR_ALL, CLEAR_BLACK, 0);
        C3D_FrameDrawOn(sTarget);
        if (step == 8 || step == 9) {
            gsl_game_state();
        } else {
            gsl_state();
        }
        switch (step) {
            case 1:
                gsl_point_draw();
                break;
            case 2:
                gsl_point_draw();
                gsl_bind(0);
                for (k = 0; k < 8; k++) {
                    gsl_ordinary_draw(GPU_TRIANGLES);
                }
                break;
            case 3:
                gsl_bind(0);
                for (k = 0; k < 8; k++) {
                    gsl_ordinary_draw(GPU_TRIANGLES);
                }
                gsl_point_draw();
                gsl_bind(0);
                break;
            case 4:
            case 6:
                for (k = 0; k < GS_LADDER_SWITCHES; k++) {
                    gsl_bind(step == 6);
                    gsl_ordinary_draw(step == 6 ? GPU_GEOMETRY_PRIM : GPU_TRIANGLES);
                    gsl_point_draw();
                }
                gsl_bind(step == 6);
                break;
            case 5:
                gsl_bind(1);
                for (k = 0; k < 8; k++) {
                    gsl_ordinary_draw(GPU_GEOMETRY_PRIM);
                }
                break;
            case 7:
                gsl_sprite_draw(&sGslSprite);
                break;
            case 8:
                for (k = 0; k < GS_LADDER_SWITCHES; k++) {
                    gsl_bind(0);
                    gsl_ordinary_draw(GPU_TRIANGLES);
                    gsl_sprite_draw(&sGslSprite);
                }
                gsl_bind(0);
                break;
            default: // 9: the game's blob, as a race switches it
                for (k = 0; k < GS_LADDER_SWITCHES; k++) {
                    gsl_bind_game();
                    gsl_ordinary_draw(GPU_TRIANGLES);
                    if (sProgramTUsable) {
                        C3D_BindProgram(&sProgramT);
                        C3Di_UpdateContext();
                    }
                    if (sSpriteGsUsable) {
                        gsl_sprite_draw(&sProgramS);
                    }
                }
                gsl_bind_game();
                break;
        }
        C3D_FrameEnd(0);
    }
    gsl_wait();
    gsl_marker_write(step, "passed");
    plat_log("GS ladder step %d: passed (%d frames)", step, GS_LADDER_FRAMES);
}

static void gsl_armed_path(char *out, size_t size) {
    snprintf(out, size, "%s/gs_ladder_armed.txt", plat_data_dir());
}

/*
 * The Test run page's GS freeze test button (menu_3ds.c): a fresh ladder (every step's file removed) armed on the SD
 * card for the next start, which the button then makes. It stays armed until every step has an answer, so a start
 * after a power-off carries on with the next step by itself, with no env.txt line.
 */
PLAT_COLD void gfxb_gs_ladder_arm(void) {
    char path[256];
    int step;
    for (step = 1; step <= GS_LADDER_STEPS; step++) {
        gsl_marker_path(path, sizeof(path), step);
        remove(path);
    }
    gsl_armed_path(path, sizeof(path));
    plat_save_file(path, "1\n", 2);
    plat_log("GS ladder: armed by the Test run button, runs at the next start");
}

PLAT_COLD static void gs_ladder(void) {
    const char *e = plat_getenv("DKR_GS_LADDER");
    char summary[256], path[256], text[32];
    int mode = e != NULL ? atoi(e) : 0, step, at, armed = 0;
    if (!PLAT_DEBUG_TOOLS) {
        return;
    }
    if (mode <= 0) {
        gsl_armed_path(path, sizeof(path));
        armed = plat_load_file_start(path, text, sizeof(text) - 1) > 0;
        mode = armed;
    }
    if (mode <= 0) {
        return;
    }
    sGslDvlb = DVLB_ParseFile((u32 *) gsl_shbin, gsl_shbin_size);
    shaderProgramInit(&sGslNormal);
    shaderProgramInit(&sGslPoint);
    shaderProgramInit(&sGslThrough);
    shaderProgramInit(&sGslSprite);
    if (sGslDvlb == NULL || sGslDvlb->numDVLE < 7 || shaderProgramSetVsh(&sGslNormal, &sGslDvlb->DVLE[0]) != 0 ||
        shaderProgramSetVsh(&sGslPoint, &sGslDvlb->DVLE[1]) != 0 ||
        shaderProgramSetGsh(&sGslPoint, &sGslDvlb->DVLE[2], 1) != 0 ||
        shaderProgramSetVsh(&sGslThrough, &sGslDvlb->DVLE[3]) != 0 ||
        shaderProgramSetGsh(&sGslThrough, &sGslDvlb->DVLE[4], 12) != 0 ||
        shaderProgramSetVsh(&sGslSprite, &sGslDvlb->DVLE[5]) != 0 ||
        shaderProgramSetGsh(&sGslSprite, &sGslDvlb->DVLE[6], 7) != 0) {
        plat_log("GS ladder: its shaders could not be set up, not run");
        return;
    }
    sGslEyeN = shaderInstanceGetUniformLocation(sGslNormal.vertexShader, "eye");
    sGslEyeT = shaderInstanceGetUniformLocation(sGslThrough.vertexShader, "eye");
    plat_log("GS ladder (DKR_GS_LADDER=%d, version %d): %d steps of %d frames", mode, GS_LADDER_VERSION,
             GS_LADDER_STEPS, GS_LADDER_FRAMES);
    at = snprintf(summary, sizeof(summary), "GS ladder:");
    for (step = 1; step <= GS_LADDER_STEPS; step++) {
        int got, action;
        const char *answer;
        gsl_marker_path(path, sizeof(path), step);
        got = plat_load_file_start(path, text, sizeof(text) - 1);
        if (got > 0) {
            text[got] = '\0';
        }
        action = gs_ladder_marker_action(got > 0 ? text : NULL, GS_LADDER_VERSION, mode == 2);
        if (action == GSL_LOCKED_NOW) {
            gsl_marker_write(step, "hung");
            plat_log("GS ladder step %d: %s: LOCKED THE CONSOLE in the last start (left \"testing\")", step,
                     sGslNames[step]);
            answer = "HUNG (console)";
        } else if (action == GSL_PASSED) {
            answer = "passed";
        } else if (action == GSL_HUNG) {
            answer = strncmp(text, "gpu-hung", 8) == 0 ? "HUNG (GPU)" : "HUNG (console)";
        } else {
            gsl_run_step(step);
            answer = "passed";
        }
        if (at < (int) sizeof(summary)) {
            at += snprintf(summary + at, sizeof(summary) - at, " %d %s%s", step, answer,
                           step < GS_LADDER_STEPS ? "," : "");
        }
    }
    plat_log("%s", summary);
    snprintf(path, sizeof(path), "%s/gs_ladder.txt", plat_data_dir());
    plat_save_file(path, summary, strlen(summary));
    if (armed) {
        gsl_armed_path(path, sizeof(path));
        remove(path); // Every step has its answer: the next start is a normal one
    }
    plat_status("%s", summary);
    // Back to the game's program and state, inside a frame of its own: between frames citro3d has no command buffer
    // (C3D_FrameEnd sets it to NULL), and a command written then (C3Di_UpdateContext, write_eye) stops the game with
    // libctru's svcBreak(USERBREAK_PANIC). That froze the console after all six steps passed (Old 3DS, b2096b8, 2026-11-23).
    // The switch from the ladder's GS program back to shader.shbin's program (another blob: the vertex code is sent
    // again) is drawn here, so a hang in it is logged as the restore, not the game's first frame.
    sGslStep = GS_LADDER_STEPS + 1;
    plat_log("GS ladder: restoring the game's program (a freeze from here is the restore)");
    gsl_wait();
    sVboUsed = 0;
    sVfmtBound = -1;
    C3D_FrameBegin(0);
    C3D_RenderTargetClear(sTarget, C3D_CLEAR_ALL, CLEAR_BLACK, 0);
    C3D_FrameDrawOn(sTarget);
    gsl_state(); // Steps 8 and 9 left fog, depth, blending and the scissor on
    gsl_bind_game();
    C3D_FrameEnd(0);
    gsl_wait();
    forget_gpu_state(); // The game's own GPU state cache and fog table don't know what the ladder set
    forget_fog_lut();
    plat_log("GS ladder: the game's program is back");
    sVboUsed = 0;
    sVfmtBound = -1;
    plat_sleep_ns(3000000000ULL); // The answers stay on the bottom screen a moment
}

static const char *aa_name(int aa) {
    return aa == PLAT_AA_4X ? "4x" : aa == PLAT_AA_2X ? "2x" : "off";
}

/*
 * The depth buffer's format (DKR_DEPTH24, roadmap P42): 24-bit depth with 8 bits of stencil (4 bytes a pixel, the
 * default), or 24-bit depth alone (3 bytes). Nothing uses the stencil, and the track's pixels read and write depth:
 * the switch bench's cost rows put a pixel of track (depth read, depth write, colour write) at about twice the sky's
 * (colour write only), so if filling pixels is limited by memory traffic, a quarter less depth traffic shows.
 * Every target is made again when it changes (apply_screen_mode).
 */
static int sDepth24;

/* A render target: RGBA8 colour, 24-bit depth and stencil (or 24-bit depth alone, sDepth24). */
static C3D_RenderTarget *new_target(int width, int height) {
    C3D_RenderTarget *target = NULL;
    int tries;
    // Textures in VRAM (P17) give way to a target: the second try is with them moved out.
    for (tries = 0; tries < 2 && target == NULL; tries++) {
        if (tries == 1 && (tex_room_setting() != 0 ? make_target_room((u32) width * height * 4)
                                                   : evict_vram_textures()) == 0) {
            break;
        }
        target = C3D_RenderTargetCreate(width, height, GPU_RB_RGBA8,
                                        sDepth24 ? GPU_RB_DEPTH24 : GPU_RB_DEPTH24_STENCIL8);
    }
    target_room_done();
    sLinearShort = 0;
    return target;
}

/*
 * The render target for the top screen: twice the screen's resolution down for anti-aliasing (scale), and across for
 * 4x anti-aliasing or the 800 pixel mode (across). The doubled one needs 3MB of VRAM, so fall back if it does not fit.
 */
static void create_target(int scale, int across) {
    sTarget = NULL;
    if (scale == 2 || across == 2) {
        sTarget = new_target(TOP_HEIGHT * scale, TOP_WIDTH * across);
        sRenderScale = scale;
        sScaleX = across;
    }
    if (sTarget == NULL && scale == 2 && across == 2 && tex_room_setting() != 0) {
        sTarget = new_target(TOP_HEIGHT * 2, TOP_WIDTH); // DKR_TEX_ROOM: no room for 4x, so 2x before none at all
        sScaleX = 1;
    }
    if (sTarget == NULL) {
        sTarget = new_target(TOP_HEIGHT, TOP_WIDTH);
        sRenderScale = 1;
        sScaleX = 1;
    }
}

/*
 * How the display transfer copies the target to the screen: anti-aliased targets are halved down, and across too
 * unless the screen shows 800 pixels. In 3D, sTarget is the left eye's and sTargetRight the right eye's.
 */
static u32 sTransferFlags;
static C3D_RenderTarget *sLinked; // The target the top screen shows (link_target)

static void link_target(void) {
    u32 scaling = GX_TRANSFER_SCALE_NO;
    if (sRenderScale == 2) {
        scaling = sScaleX == 2 && !s800 ? GX_TRANSFER_SCALE_XY : GX_TRANSFER_SCALE_X;
    }
    sTransferFlags = DISPLAY_TRANSFER_FLAGS(scaling);
    C3D_RenderTargetSetOutput(sTarget, GFX_TOP, GFX_LEFT, sTransferFlags);
    sLinked = sTarget;
    if (sStereo && sTargetRight != NULL) {
        C3D_RenderTargetSetOutput(sTargetRight, GFX_TOP, GFX_RIGHT, sTransferFlags);
    } else {
        C3D_RenderTargetSetOutput(NULL, GFX_TOP, GFX_RIGHT, 0);
    }
}

/*
 * Adaptive anti-aliasing (DKR_ADAPTIVE_AA, on by default on a New 3DS since switch bench #309 (2026-10-31): at 800
 * pixels with 4x anti-aliasing it held 100% of frames at 60 against 93-96%; off on an Old 3DS, which races without
 * anti-aliasing; #246 at 400 pixels never switched): with anti-aliasing on, a frame the GPU took nearly a whole
 * frame's time to draw (over 92% of it, see adaptive_observe) sends the next ones to a target at the screen's own
 * resolution (sLowTarget, made when first needed) for sAdaptHoldLen frames; the first anti-aliased frame after that
 * is a probe, and if it is slow again the hold doubles (up to ADAPT_HOLD_MAX), so a heavy stretch of track stays at
 * the low resolution instead of flickering between the two. Never in 3D (which has no anti-aliasing) or while a
 * snapshot is taken. The main target keeps its sizes in sMainScale and sMainScaleX while the low one is in use.
 * Switching targets needs no wait for the GPU: the screen is linked to the frame's target just before it is handed
 * over (adaptive_link, inside citro3d's frame). DKR_ADAPTIVE_AA=2 counts every anti-aliased frame as slow, to see the
 * switching itself (each hold, then one probe frame).
 */
#define ADAPT_HOLD 60
#define ADAPT_HOLD_MAX 960
#define ADAPT_PROBE 30
static int sAdaptive;
static C3D_RenderTarget *sLowTarget, *sMainTarget;
static int sMainScale, sMainScaleX, sLowActive, sLowFresh, sLowFailed;
static int sAdaptHold, sAdaptHoldLen = ADAPT_HOLD, sAdaptProbe, sAdaptLastFrame = -1;
static int sAdaptSeen, sAdaptLow, sAdaptSlow;

/* Back to the main target (the frame's choice is made again in adaptive_pick). */
static void adaptive_restore_main(void) {
    if (sLowActive) {
        sTarget = sMainTarget;
        sRenderScale = sMainScale;
        sScaleX = sMainScaleX;
        sLowActive = 0;
    }
}

/* With the GPU idle and not in a citro3d frame (apply_screen_mode): the low target is made again for the new mode. */
static void adaptive_delete_low(void) {
    if (sLowTarget != NULL) {
        C3D_RenderTargetDelete(sLowTarget);
        sLowTarget = NULL;
    }
    sLowFailed = 0;
}

/* From any thread (the GPU benchmark): anti-aliasing (PLAT_AA_*) for the frames from the next one; -1 is the player's
 * setting. */
void plat_set_gpu_config(int aa) {
    sWantedAa = aa < 0 ? sDefaultAa : aa;
}

/* The Settings menu: the player's anti-aliasing choice (PLAT_AA_*), saved, and used from the next frame. */
void plat_3ds_set_antialias_setting(int aa) {
    sDefaultAa = aa < PLAT_AA_OFF || aa > PLAT_AA_2X ? PLAT_AA_OFF : aa;
    sWantedAa = sDefaultAa;
    settings_set("aa", sDefaultAa);
}

int plat_3ds_antialias_setting(void) {
    return sDefaultAa;
}

/* The Settings menu: the colour boost level (0 off, 1 to 3 stronger; see add_colour_boost), from the next frame. */
void plat_3ds_set_colour_setting(int level) {
    sColourSetting = level < 0 ? 0 : level > 3 ? 3 : level;
    settings_set("colour", sColourSetting);
}

int plat_3ds_colour_setting(void) {
    return sColourSetting;
}

/* The anti-aliasing (PLAT_AA_*) of the frames being drawn now. With 800 pixels across, either is 2x. */
int plat_antialias(void) {
    return sRenderScale != 2 ? PLAT_AA_OFF : sScaleX == 2 && !s800 ? PLAT_AA_4X : PLAT_AA_2X;
}

int plat_wide800_active(void) {
    return s800;
}

/* The Settings menu's screen page (phase 6, see sWideSetting): each is saved and used from the next frame. */
void plat_3ds_set_screen_setting(int which, int on) {
    static const char *const sKeys[3] = { "widescreen", "wide800", "stereo3d" };
    volatile int *settings[3] = { &sWideSetting, &s800Setting, &sStereoSetting };
    if (which >= 0 && which < 3) {
        // Widescreen is 0 off, or its style: 1 Wide, 2 Balanced, 3 Zoomed (plat_camera_fov). The others are on or off.
        int value = which == 0 ? (on < 0 || on > 3 ? 0 : on) : on != 0;
        *settings[which] = value;
        settings_set(sKeys[which], value);
    }
}

int plat_3ds_screen_setting(int which) {
    return which == 0 ? sWideSetting : which == 1 ? s800Setting : which == 2 ? sStereoSetting : 0;
}

/* The first-run setup's picture choice (port_setup.c): sharp is 30 fps with 4x anti-aliasing, smooth 60 fps without. */
int plat_picture_style(void) {
    return plat_60fps_setting();
}

void plat_set_picture_style(int smooth) {
    plat_set_60fps_setting(smooth);
    plat_3ds_set_antialias_setting(smooth ? PLAT_AA_OFF : PLAT_AA_4X);
}

int plat_widescreen_style(void) {
    return sWideSetting;
}

void plat_set_widescreen_style(int style) {
    plat_3ds_set_screen_setting(0, style);
}

/* Whether the 800 pixel mode can be shown (not on an original 2DS). */
int plat_3ds_wide800_supported(void) {
    return !sWideUnsupported;
}

/* The widescreen setting, unless the switch bench sets its own (BENCH_WIDESCREEN). */
static int wide_setting(void) {
    return plat_switch("BENCH_WIDESCREEN", sWideSetting);
}

/* The widescreen style as frames use it: read once a frame (apply_screen_mode), as the renderer asks for it at every
 * billboard load and the switch lookup is a string search; -1 until the first frame. */
static volatile int sWideStyleFrame = -1;

static int wide_style(void) {
    int style = sWideStyleFrame;
    return style >= 0 ? style : wide_setting();
}

float plat_aspect_scale(void) {
    return wide_style() ? (float) TOP_WIDTH / GFX_SCREEN_WIDTH : 1.0f;
}

float plat_fov_tan_scale(void) {
    // Wide 1, Balanced 1 / sqrt(1.25), Zoomed 1 / 1.25 (the 4:3 picture's sides).
    static const float sTanScale[4] = { 1.0f, 1.0f, 0.894427f, 0.8f };
    int style = wide_style();
    return style >= 0 && style <= 3 ? sTanScale[style] : 1.0f;
}

float plat_camera_fov(float fovy) {
    float scale = plat_fov_tan_scale();
    if (scale == 1.0f) {
        return fovy;
    }
    // Half the angle in radians, and the whole angle back in degrees.
    return 2.0f * atanf(tanf(fovy * (3.14159265f / 360.0f)) * scale) * (180.0f / 3.14159265f);
}

/*
 * The stereo depth: how far apart the eyes' pictures are, as a fraction of the screen's half width, for the farthest
 * things with the 3D slider all the way up (DKR_STEREO_SEP, in thousandths), and the distance from the camera that
 * stays at the screen's depth (DKR_STEREO_CONV, in the game's units: the camera follows the kart about 130 behind).
 * The player's 3D depth and convergence settings scale these.
 */
static float sBaseConv = 130.0f;

static float stereo_max_sep(void) {
    static float sSep = -1.0f;
    if (sSep < 0.0f) {
        const char *env = plat_getenv("DKR_STEREO_SEP");
        const char *conv = plat_getenv("DKR_STEREO_CONV");
        sSep = (env != NULL ? atoi(env) : 25) / 1000.0f;
        if (conv != NULL && atoi(conv) > 0) {
            sBaseConv = (float) atoi(conv);
        }
        plat_log("stereo: separation %.3f, screen depth at %.0f", sSep, sBaseConv);
    }
    return sSep;
}

/******************************** Stereo tuning ********************************/

/*
 * The 3D settings on the Screen page (roadmap G5a-G5e, after the Donkey Kong 64 3DS port's): 3D depth (percent of the
 * usual separation), convergence (percent of the usual screen depth: higher brings the kart and what is near it out
 * of the screen), HUD depth (steps out of the screen, or into it when negative), auto convergence and its comfort
 * target. Saved in settings.txt, changed from the menu's thread and read by the renderer between frames.
 */
enum { STEREO_DEPTH, STEREO_CONV, STEREO_HUD, STEREO_AUTO, STEREO_COMFORT, STEREO_TUNING_COUNT };
static const struct {
    const char *key;
    int lo, hi, step, usual;
} sTuningRange[STEREO_TUNING_COUNT] = {
    { "stereo_depth", 25, 200, 25, 100 }, { "stereo_conv", 50, 200, 10, 100 },  { "stereo_hud", -5, 5, 1, 0 },
    { "stereo_auto", 0, 1, 1, 1 },        { "stereo_comfort", 0, 100, 25, 50 },
};
static volatile int sTuning[STEREO_TUNING_COUNT];

static void read_stereo_tuning(void) {
    int i, v;
    for (i = 0; i < STEREO_TUNING_COUNT; i++) {
        v = settings_get(sTuningRange[i].key, sTuningRange[i].usual);
        sTuning[i] = v < sTuningRange[i].lo || v > sTuningRange[i].hi ? sTuningRange[i].usual : v;
    }
    plat_log("stereo tuning: depth %d%%, convergence %d%%, HUD %d, auto convergence %d, comfort %d%%",
             sTuning[STEREO_DEPTH], sTuning[STEREO_CONV], sTuning[STEREO_HUD], sTuning[STEREO_AUTO],
             sTuning[STEREO_COMFORT]);
}

int plat_3ds_stereo_tuning(int which) {
    return which >= 0 && which < STEREO_TUNING_COUNT ? sTuning[which] : 0;
}

/* Steps a setting by step, wrapping round at either end, and saves it. */
void plat_3ds_step_stereo_tuning(int which, int step) {
    int v;
    if (which < 0 || which >= STEREO_TUNING_COUNT) {
        return;
    }
    v = sTuning[which] + (step < 0 ? -1 : 1) * sTuningRange[which].step;
    v = v > sTuningRange[which].hi ? sTuningRange[which].lo : v < sTuningRange[which].lo ? sTuningRange[which].hi : v;
    sTuning[which] = v;
    settings_set(sTuningRange[which].key, v);
}

/*
 * Auto convergence (G5d/G5e). While a frame is drawn in 3D, near_depth_note keeps the nearest vertex of the 3D draws in
 * each patch of a grid over the screen (leaving out its bottom quarter, where the track under the kart is always
 * close, and the very edges). Between frames, near_depth_take makes one value of them: the second nearest patch, so
 * one small thing (a banana, a spark) is not the whole story, or none when fewer than three patches had anything (a
 * sky). auto_convergence then smooths it, quick to follow something coming close and slow to let go, jumping at a
 * camera cut, and brings the screen's depth near enough that the nearest thing comes out of the screen by at most the
 * comfort target: a percentage of how far the farthest things go into it. The CPU path's vertices are already
 * transformed; for draws the GPU transforms (P30 models and meshes) near_depth_note_model transforms a sample of their
 * vertices on the CPU, so nothing has to be read back from the GPU.
 *
 * DKR_STEREO_NEAR (G5g, Old 3DS 3D at 30 fps; default 0 until the Old 3DS 3D bench): noting every vertex of the CPU's
 * draws and 32 of each GPU draw's was, on the backend replay of the Old 3DS bench tracks, more than half of what a
 * whole 2D frame's draws cost the renderer's core (two divides a vertex). With 1 a vertex no nearer than the second
 * nearest patch so far (sNearReject, once three patches have something) is left out before any divide: it can lower
 * neither of the two nearest patches, and the second nearest only ever comes nearer during a frame, so
 * near_depth_take's answer is the same to the bit (the replay's "once" check compares the eye uniform at every draw).
 */
#define NEAR_COLS 8
#define NEAR_ROWS 4
#define NEAR_SAMPLES_MAX 32
#define NEAR_NO_REJECT 3.0e38f
static float sNear[NEAR_COLS * NEAR_ROWS];
static float sNearReject = NEAR_NO_REJECT; // DKR_STEREO_NEAR: vertices this far or farther can't change the answer
static int sNearFast;                      // DKR_STEREO_NEAR
static int sStereoLean; // DKR_STEREO_LEAN (G5g): the lean draw in 3D with auto convergence too (it notes its vertices)

static void near_depth_clear(void) {
    int i;
    for (i = 0; i < NEAR_COLS * NEAR_ROWS; i++) {
        sNear[i] = 0.0f;
    }
    sNearReject = NEAR_NO_REJECT;
}

/* DKR_STEREO_NEAR, after a patch came nearer: the second nearest patch, once three have something. */
static void __attribute__((noinline)) near_depth_reject_update(void) {
    float a = NEAR_NO_REJECT, b = NEAR_NO_REJECT;
    int i, n = 0;
    for (i = 0; i < NEAR_COLS * NEAR_ROWS; i++) {
        float w = sNear[i];
        if (w > 0.0f) {
            n++;
            if (w < a) {
                b = a;
                a = w;
            } else if (w < b) {
                b = w;
            }
        }
    }
    sNearReject = n >= 3 ? b : NEAR_NO_REJECT;
}

static void near_depth_note(const GfxVertex *verts, int numVerts) {
    int i, col, row, lowered = 0;
    const float reject = sNearReject; // Only comes nearer in this call; a late one costs divides, not the answer
    for (i = 0; i < numVerts; i++) {
        const GfxVertex *v = &verts[i];
        float w = v->w, x, y;
        if (!(w > 1.0f) || w >= reject) {
            continue;
        }
        // Over x -0.9..0.9 and y -0.5..0.9 of the screen (+y up).
        x = (v->x / w + 0.9f) * (NEAR_COLS / 1.8f);
        y = (v->y / w + 0.5f) * (NEAR_ROWS / 1.4f);
        if (!(x >= 0.0f && x < NEAR_COLS && y >= 0.0f && y < NEAR_ROWS)) {
            continue;
        }
        col = (int) x;
        row = (int) y;
        if (sNear[row * NEAR_COLS + col] == 0.0f || w < sNear[row * NEAR_COLS + col]) {
            sNear[row * NEAR_COLS + col] = w;
            lowered = 1;
        }
    }
    if (lowered && sNearFast) {
        near_depth_reject_update();
    }
}

/* A GPU-transformed draw's vertices for auto convergence: up to 32 of them, spread over the model, transformed here. */
static void near_depth_note_model(const GfxModelParams *params, const GfxModelVertex *verts, int numVerts) {
    GfxVertex sample[NEAR_SAMPLES_MAX];
    const float reject = sNearReject;
    const int step = numVerts > NEAR_SAMPLES_MAX ? (numVerts + NEAR_SAMPLES_MAX - 1) / NEAR_SAMPLES_MAX : 1;
    int n = 0, taken = 0, i;
    for (i = 0; i < numVerts && taken < NEAR_SAMPLES_MAX; i += step) {
        const GfxModelVertex *in = &verts[i];
        float x = in->x, y = in->y, z = in->z, w;
        GfxVertex *v;
        taken++;
        w = x * params->mtx[0][3] + y * params->mtx[1][3] + z * params->mtx[2][3] + params->mtx[3][3];
        if (w >= reject) {
            continue; // DKR_STEREO_NEAR (near_depth_note would leave it out)
        }
        v = &sample[n++];
        v->x = x * params->mtx[0][0] + y * params->mtx[1][0] + z * params->mtx[2][0] + params->mtx[3][0];
        v->y = x * params->mtx[0][1] + y * params->mtx[1][1] + z * params->mtx[2][1] + params->mtx[3][1];
        v->w = w;
    }
    if (n > 0) {
        near_depth_note(sample, n);
    }
}

static float near_depth_take(void) {
    float nears[NEAR_COLS * NEAR_ROWS], t;
    int i, j, n = 0;
    for (i = 0; i < NEAR_COLS * NEAR_ROWS; i++) {
        if (sNear[i] > 0.0f) {
            // Kept in order, nearest first.
            for (j = n++; j > 0 && nears[j - 1] > sNear[i]; j--) {
                nears[j] = nears[j - 1];
            }
            nears[j] = sNear[i];
        }
    }
    near_depth_clear();
    if (n < 3) {
        return -1.0f;
    }
    t = nears[1];
    return t;
}

static struct {
    float history[5];
    int count, cursor, cutFrames;
    float near;    // The smoothed nearest distance
    float invConv; // 1 / the screen's depth, eased
    float last;
} sAuto;

static void auto_convergence_reset(void) {
    memset(&sAuto, 0, sizeof(sAuto));
}

static float auto_convergence(float nearest, float manual, float comfort) {
    float sorted[5], median, target;
    int i, j;

    if (nearest <= 0.0f) {
        // Nothing to go by this frame: keep the last.
        return sAuto.last > 0.0f && sAuto.last < manual ? sAuto.last : manual;
    }
    sAuto.history[sAuto.cursor] = nearest;
    sAuto.cursor = (sAuto.cursor + 1) % 5;
    sAuto.count = sAuto.count < 5 ? sAuto.count + 1 : 5;
    for (i = 0; i < sAuto.count; i++) {
        float h = sAuto.history[(sAuto.cursor + 4 - i) % 5];
        for (j = i; j > 0 && sorted[j - 1] > h; j--) {
            sorted[j] = sorted[j - 1];
        }
        sorted[j] = h;
    }
    median = sorted[sAuto.count / 2];
    if (sAuto.near <= 0.0f) {
        sAuto.near = median;
    } else {
        // A camera cut stays changed for a second frame, a flicker does not: then jump straight to it.
        sAuto.cutFrames = nearest * 2.0f < sAuto.near ? sAuto.cutFrames + 1 : 0;
        if (sAuto.cutFrames >= 2) {
            sAuto.near = nearest;
            sAuto.invConv = 0.0f;
            sAuto.cutFrames = 0;
        } else {
            sAuto.near += (median - sAuto.near) * (median < sAuto.near ? 0.3f : 0.05f);
        }
    }
    // What is at distance d comes out of the screen by sep * (conv / d - 1); the farthest go in by sep.
    target = sAuto.near * (1.0f + comfort);
    target = target < manual ? target : manual;
    target = target > sAuto.near * 0.25f ? target : sAuto.near * 0.25f;
    target = target > 10.0f ? target : 10.0f;
    if (sAuto.invConv <= 0.0f) {
        sAuto.invConv = 1.0f / target;
    } else {
        sAuto.invConv += (1.0f / target - sAuto.invConv) * (1.0f / target > sAuto.invConv ? 0.25f : 0.04f);
    }
    sAuto.last = 1.0f / sAuto.invConv;
    return sAuto.last < manual ? sAuto.last : manual;
}

/* Between frames: the separation for the slider, the screen's depth and the HUD's for the coming frame. */
static void apply_stereo_tuning(int stereo, float slider) {
    float manual;
    sEyeSep = stereo ? slider * stereo_max_sep() * sTuning[STEREO_DEPTH] / 100.0f : 0.0f;
    manual = sBaseConv * sTuning[STEREO_CONV] / 100.0f;
    if (stereo && sTuning[STEREO_AUTO]) {
        static float sLogged;
        float nearest = near_depth_take();
        sEyeConv = auto_convergence(nearest, manual, sTuning[STEREO_COMFORT] / 100.0f);
        if (sEyeConv < sLogged * 0.8f || sEyeConv > sLogged * 1.25f) {
            // Only when it moves a good way, so the log shows what it does without a line every frame.
            plat_log("stereo: auto convergence %.0f of %.0f (nearest %.0f)", sEyeConv, manual, nearest);
            sLogged = sEyeConv;
        }
    } else {
        near_depth_clear();
        auto_convergence_reset();
        sEyeConv = manual;
    }
    // Each step out of the screen brings the HUD an eighth of the way to the eyes.
    sHudW = 1.0f - sTuning[STEREO_HUD] * 0.08f;
}

/*
 * Renderer thread, between frames: applies the anti-aliasing and screen settings, and the 3D slider. 3D is on while
 * the setting is and the slider is up; it turns anti-aliasing and the 800 pixel mode off, which come back with the
 * slider down. A new render target, or a new screen mode, needs the GPU idle, so this waits for it (an empty frame)
 * first; a new target is cleared like the very first one.
 */
static void apply_screen_mode(void) {
    float slider;
    adaptive_restore_main();
    slider = osGet3DSliderState();
    // The switch bench sets DKR_STEREO3D for each race, so the player's 3D setting doesn't change what it measures.
    // DKR_STEREO3D=2 (the switch bench's 3D races) draws in 3D whatever the slider says: as with it all the way up.
    int stereo = stereo_wanted(slider) && __C3D_Context.gxQueue.maxEntries >= GX_QUEUE_ENTRIES;
    if (stereo && slider <= 0.0f) {
        slider = 1.0f;
    }
    // The Old 3DS 60 fps mode (plat.h plat_o3ds_60_live): its 60 fps frames drop anti-aliasing and 800 pixels
    // (DKR_O3DS_60_AA=1, the 60 fps bench's row, keeps them, to measure what they cost); 3D frames run at 30.
    int sixty;
    gPlatStereoFrames = stereo;
    sixty = plat_o3ds_60_mode() && plat_frame_retraces() == 1 && !plat_switch("DKR_O3DS_60_AA", 0);
    int wide800 = plat_switch("BENCH_WIDE800", s800Setting) && !stereo && !sixty && !sWideUnsupported;
    int depth24 = plat_switch("DKR_DEPTH24", 0) != 0;
    int aa = stereo || sixty ? PLAT_AA_OFF : sWantedAa;
    int scale = aa != PLAT_AA_OFF ? 2 : 1;
    int across = (aa == PLAT_AA_4X || wide800) ? 2 : 1;
    int newTarget;

    sWideStyleFrame = wide_setting();
    if ((sWideStyleFrame != 0) != sWide && sTarget != NULL) {
        // The game only clears its 4:3 part of the screen: clear the sides of the last wide picture.
        sFrameStarted = 0;
    }
    sWide = sWideStyleFrame != 0;
    sScale3D = sWide ? 1.0f : NARROW;
    apply_stereo_tuning(stereo, slider);
    if (sTarget == NULL ||
        (stereo == sStereo && wide800 == s800 && scale == sRenderScale && across == sScaleX && depth24 == sDepth24)) {
        return;
    }
    while (!C3D_FrameBegin(C3D_FRAME_NONBLOCK)) {
        plat_3ds_quit_point(PLAT_3DS_PARKED_GPU_BUSY);
        plat_sleep_ns(250000);
    }
    C3D_FrameEnd(0);
    adaptive_delete_low();
    newTarget = scale != sRenderScale || across != sScaleX || depth24 != sDepth24;
    sDepth24 = depth24;
    if (newTarget) {
        C3D_RenderTargetDelete(sTarget); // Waits for the empty frame.
        if (sTargetRight != NULL) {
            C3D_RenderTargetDelete(sTargetRight); // Made again below, in the new formats.
            sTargetRight = NULL;
        }
        create_target(scale, across);
        sFrameStarted = 0;
        if (wide800 && sScaleX != 2) {
            sWideUnsupported = 1; // No VRAM for the wide target: don't try again every frame.
            wide800 = 0;
        }
    }
    if (stereo && sTargetRight == NULL) {
        // The right eye's target, the same size as the left one's (3D has anti-aliasing off).
        sTargetRight = new_target(TOP_HEIGHT, TOP_WIDTH);
        if (sTargetRight == NULL) {
            plat_log("top screen: no VRAM for the right eye's target, 3D off");
            sStereoSetting = 0;
            stereo = 0;
        } else {
            sFrameStarted = 0; // Cleared like a new target.
        }
    } else if (!stereo && sTargetRight != NULL) {
        C3D_RenderTargetDelete(sTargetRight);
        sTargetRight = NULL;
    }
    if (stereo != sStereo || wide800 != s800) {
        // Takes effect when the next frame is shown. libctru keeps one mode for both: 3D, 800 pixels or neither.
        if (stereo) {
            gfxSet3D(true);
        } else {
            gfxSetWide(wide800);
        }
    }
    sStereo = stereo;
    gGfx3dsStereoFrame = stereo; // P91 (DKR_NDSP_CORE_3D, audio_ndsp.c): the sound callback's core while frames are 3D
    s800 = wide800;
    link_target();
    plat_log("top screen: %s, render target %dx%d (anti-aliasing %s)", sStereo ? "3D" : s800 ? "800 pixels" : "400 pixels",
             sScaleX, sRenderScale, aa_name(plat_antialias()));
    if (newTarget && scale == 2 && sRenderScale != 2) {
        sWantedAa = PLAT_AA_OFF; // Didn't fit: don't try again every frame.
    } else if (newTarget && aa == PLAT_AA_4X && sRenderScale == 2 && sScaleX == 1) {
        sWantedAa = PLAT_AA_2X; // Only 2x did (create_target), the same
    }
}

static void alloc_frame_slots(void);

/* An Old 3DS (roadmap O8): the defaults it starts with (until the player picks in Settings) leave out 800 pixels and
 * stereo 3D (which draws everything twice). With the two-core renderer its GPU is mostly idle, and switch bench #266
 * (Jungle Falls) kept 97-98% of frames at 30 with anti-aliasing 2x or Balanced widescreen, so those are its defaults
 * now, as on a New 3DS (whose anti-aliasing default is 4x). The player's choice always wins. */
static int is_old_3ds(void) {
    bool isNew3DS = false;
    APT_CheckNew3DS(&isNew3DS);
    return !isNew3DS;
}

/* The screen settings (see sWideSetting), and whether the console can show 800 pixels across. */
PLAT_COLD static void read_screen_settings(void) {
    u8 model = 0;
    int old3ds = is_old_3ds();
    // An Old 3DS starts with the N64's own 4:3 picture: it is being made to run well at that size first (O8).
    sWideSetting = settings_get("widescreen", 2);
    sWideSetting = sWideSetting < 0 || sWideSetting > 3 ? 2 : sWideSetting;
    s800Setting = settings_get("wide800", !old3ds) != 0;
    sStereoSetting = settings_get("stereo3d", !old3ds) != 0;
    read_stereo_tuning();
    if (R_SUCCEEDED(cfguInit())) {
        if (R_SUCCEEDED(CFGU_GetSystemModel(&model))) {
            sWideUnsupported = model == CFG_MODEL_2DS;
        }
        cfguExit();
    }
    sWide = sWideSetting != 0;
    sScale3D = sWide ? 1.0f : NARROW;
    plat_log("screen: widescreen %d, 800 pixels %d%s, 3D %d", sWideSetting, s800Setting,
             sWideUnsupported ? " (not on a 2DS)" : "", sStereoSetting);
}

void gfxb_init(void) {
    static int sDone;
    u32 white[64];
    int i;

    // Called early from the main thread (plat_init), and again by the renderer thread.
    if (sDone) {
        return;
    }
    sDone = 1;
    C3D_Init(C3D_DEFAULT_CMDBUF_SIZE * 2);
    {
        // Anti-aliasing is the Settings menu's choice; until one is made, 4x unless DKR_AA says otherwise (0 off, 1 4x,
        // 2 2x, as settings.txt has it). An fb16 line left in settings.txt by an older build is ignored.
        const char *aa = plat_getenv("DKR_AA");
        sDefaultAa = settings_get("aa", aa != NULL ? atoi(aa) : is_old_3ds() ? PLAT_AA_2X : PLAT_AA_4X);
        if (sDefaultAa < PLAT_AA_OFF || sDefaultAa > PLAT_AA_2X) {
            sDefaultAa = PLAT_AA_4X;
        }
        sWantedAa = sDefaultAa;
        read_screen_settings();
        s800 = s800Setting && !sWideUnsupported;
        sDepth24 = plat_switch("DKR_DEPTH24", 0) != 0;
        create_target(sDefaultAa != PLAT_AA_OFF ? 2 : 1, (sDefaultAa == PLAT_AA_4X || s800) ? 2 : 1);
        if (s800 && sScaleX != 2) {
            sWideUnsupported = 1; // No VRAM for the wide target.
            s800 = 0;
        }
        if (s800) {
            gfxSetWide(true);
        }
        link_target();
        plat_status("Graphics started (anti-aliasing %s%s)", aa_name(plat_antialias()), s800 ? ", 800 pixels" : "");
    }
    sMipmapSetting = settings_get("mipmaps", 1);
    // 2, "Show" (each level tinted), is a debug build's view.
    if (sMipmapSetting < 0 || sMipmapSetting > (PLAT_DEBUG_TOOLS ? 2 : 1)) {
        sMipmapSetting = 1;
    }
    sMipmapsUsed = sMipmapSetting != 0;
    sMipmapsShown = sMipmapSetting == 2;
    sColourSetting = sColourBoost = settings_get("colour", 0);
    if (sColourSetting < 0 || sColourSetting > 3) {
        sColourSetting = sColourBoost = 0;
    }
    plat_log("mipmaps %d, colour boost %d", sMipmapSetting, sColourSetting);

    sShaderDvlb = DVLB_ParseFile((u32 *) shader_shbin, shader_shbin_size);
    shaderProgramInit(&sProgram);
    shaderProgramSetVsh(&sProgram, &sShaderDvlb->DVLE[0]);
    C3D_BindProgram(&sProgram);
    sEyeUniform = shaderInstanceGetUniformLocation(sProgram.vertexShader, "eye");
    init_transform();
    init_model_programs();
    init_interp(); // gpu_interp.inc
    sprite_gs_init();
    sprite_table_init();
    prog_light_init(); // DKR_PROG_SWITCH=1: which programs can be switched the light way

    init_vertex_formats();
    alloc_frame_slots();

    for (i = 0; i < 64; i++) {
        white[i] = 0xFFFFFFFF;
    }
    C3D_TexInit(&sWhiteTex, 8, 8, GPU_RGBA8);
    C3D_TexUpload(&sWhiteTex, white);
    gpu_flush(sWhiteTex.data, 8 * 8 * 4);

    C3D_DepthMap(true, -1.0f, 0.0f);
    gpu_self_test();
    gs_ladder();
}

/******************************** Frames ********************************/

/*
 * Frame capture for differential testing: the render target is copied to a
 * linear buffer once the GPU has finished the frame, just before the next one begins, and written out raw: a header
 * of width and height (u32 each) then RGBA8 rows, still in the framebuffer's rotated orientation.
 */
static char sCapturePath[256];

/*
 * Recent frames for bug reports. A glitch that lasts a second is gone by the time the snapshot is taken, so every
 * RECENT_EVERY-th frame the screen's picture is copied, exactly as it was shown, into a ring of RECENT_SLOTS
 * (about a second), both eyes in 3D. The slots are taken at start-up, before textures fill linear memory. A snapshot keeps the two that look most like they hold a bright vertical
 * line (a screen column is a row of the rotated picture). Off unless DKR_RECENT_FRAMES=1: it was for the white
 * vertical line, since fixed (the banana counter icon's sprite overran its buffer).
 */
#define RECENT_SLOTS 8
#define RECENT_EVERY 3 // Odd, so the ring holds both even and odd frames
#define RECENT_KEEP 2
#define RECENT_MAX_BYTES (TOP_HEIGHT * TOP_WIDTH * 2 * 3) // 800 pixels across, 3 bytes each (RGB8, 2 in 16-bit)
static u8 *sRecent[RECENT_SLOTS];
static int sRecentFrame[RECENT_SLOTS], sRecentRows[RECENT_SLOTS], sRecentBpp[RECENT_SLOTS], sRecentEyes[RECENT_SLOTS];
static int sRecentCount, sRecentNext, sRecentFrozen;
static int sRecentOn; // DKR_RECENT_FRAMES (read_switches)

/* Called before C3D_FrameEnd with the screen buffer the frame's display transfer will write (the back buffer until
 * citro3d swaps it in once the GPU is done), and after it to queue the copy. */
static u8 *sRecentScreen;
static int sRecentScreenRows, sRecentScreenBpp; // Bytes per pixel: 3 (BGR8) or 2 (RGB565, with 16-bit buffers)

static u8 *sRecentRight; // The right eye's, in 3D (then 400 rows each, so both fit a slot)

/*
 * Every frame's timing and what the player's kart was doing (plat_get_game_note), so a report shows what happened
 * around the glitch: the CPU time between frame ends, how long the GPU took, and when the top screen's pictures were
 * actually handed to the display. Two pictures handed over in one 16.7 ms screen refresh replace each other (the
 * first is never shown), which is what "replaced" counts.
 */
#define TIMING_FRAMES 180 // 3 seconds at 60 fps, as many as the frame history (HISTORY_FRAMES)
static struct {
    int frame;
    unsigned int gapUs, gpuUs;
    unsigned int swaps, replaced, swapGapUs; // Since the previous frame end; swapGapUs is between the last two swaps.
    int draws, noGpuTex, forgets;            // sFrameDraws, sFrameNoGpuTex, sFrameForgets
    int flash;                               // The frame history's score for it (history_score), -1 if none
    int step;                                // The frame's logic step, in retraces (the game time it covers).
    int haveNote;
    PlatGameNote note;
} sTiming[TIMING_FRAMES];
static int sTimingNext;
static u64 sLastEndTick;

/* Top screen swaps, counted as they happen. citro3d swaps once the GPU has finished a frame (from the GSP event
 * thread), so the swap is wrapped (-Wl,--wrap=gfxScreenSwapBuffers) to see when, not when the CPU ended the frame. */
static volatile unsigned int sSwapCount, sSwapReplaced, sSwapGapUs;
static u64 sLastSwapTick;
/*
 * A third top screen buffer (DKR_TRIPLE_BUFFER, roadmap P35, on by default since switch bench #246: 48 to 60 fps
 * on Crescent Island and Haunted Woods with the same GPU time; off on an Old 3DS, where #251 had it at most 1 fps
 * ahead but its memory left textures without a GPU copy, #252). libctru has two, so a frame finished before the last one reached the screen waits for it
 * (wait_for_present). With three, of our own in linear memory, it is copied into one that is neither on screen nor
 * waiting to be, and carries on. citro3d copies a frame into what gfxGetFramebuffer returns and shows it with
 * gfxScreenSwapBuffers, both wrapped (-Wl,--wrap=...) to use ours: the first while sTripleGet is set (only around
 * the frame's C3D_FrameEnd, so the error console still gets libctru's), the second for a frame handed over with
 * sTripleFrame set (triple_choose). The swap runs on the GSP thread after the GPU finishes, which libctru may report
 * before it has run, so triple_choose first waits for the last one (sTripleSwaps catching up with sTripleQueued)
 * before it changes anything the swap reads.
 * sTripleShown is the buffer on screen, sTripleMaybe one that may have reached it (presented while another was still
 * waiting, just as the screen took that), sTriplePresented the last presented: none of them is written next. They are
 * kept while frames go to libctru's buffers, as one of ours may still be on screen then.
 */
#define TRIPLE_BYTES (GSP_SCREEN_WIDTH * GSP_SCREEN_HEIGHT_TOP_2X * 3) // 800 pixels across or two eyes, 24-bit
#define TRIPLE_TEXTURE_RESERVE (8 * 1024 * 1024) // Linear memory that must stay free for textures (Old 3DS)
static int sTripleWanted, sTripleInterp; // sTripleInterp: only for the 60 Hz picture, in libctru's two (sTriple60)
static volatile int sTripleFrame, sTripleGet;
static volatile unsigned int sTripleQueued, sTripleSwaps;
static u8 *sTriple[3];
static int sTripleNext, sTripleShown = -1, sTripleMaybe = -1, sTriplePresented = -1, sTripleFail;
static unsigned int sTripleId;
static int sTripleSetNow = -1; // 0: the buffers are in main memory, 1: in VRAM (triple_use_set)
/*
 * P76 T3D (DKR_TRIPLE_STEREO, New 3DS only, default 1 since the 3D bench #666): the three buffers in stereo 3D too.
 * They are sized for two eyes (TRIPLE_BYTES), __wrap_gfxGetFramebuffer hands out the right eye's half and
 * triple_present_buf sets the 3D mode bit, so only triple_choose's gate changes. New 3DS run 33 (#607): in 3D the
 * renderer core waited 6.1 ms a frame for the screen (double buffered), 2% of frames fell to 30 and a race had 168 pace
 * changes.
 * When the frame goes into or out of 3D, one frame is handed to libctru's buffers first (sTripleWasStereo), so no
 * buffer of ours is presented in a mode it wasn't drawn for.
 * DKR_TRIPLE_STEREO_CHECK=1 (not in release builds): each buffer presented in 3D must be neither the one on screen,
 * nor one that may be, nor the one presented last (plat_check_report "triple stereo"). 2 breaks it on purpose (rule
 * K6): triple_free may pick the buffer on screen or the one presented last, which the check must report.
 */
static int sTripleStereo, sTripleCheck, sTripleWasStereo = -1;
static int sTripleOnTop, sTripleOnTopRight; // The top screen's last picture is in sTriple[sTriplePresented], with a
                                            // right eye's of its own (gfxb_3ds_home_picture)
static int sTripleOnTop3D, sTripleOnTopWide; // The screen mode it was shown in
#if PLAT_DEBUG_TOOLS
static volatile int sHomeFirst; // DKR_HOME_VRAM_CHECK (gpu_home_check.inc)
static void home_check_shown(const void *a, const void *b, u32 mode);
#endif
/*
 * P93 (DKR_O3DS_60_TRIPLE, Old 3DS, default 0; proposals/3ds-60fps-05-plan.md item 1): the three buffers while frames
 * run at the 60 cap. At 30 a frame never ends before the last one is on screen, so two buffers cost nothing there
 * (#251). At 60 they do: run 97's 60-cap races waited 5.4-5.8 ms a frame for the screen on Jungle Falls (48 fps, with
 * every core under 16.7 ms), as a New 3DS did before its third buffer (#246).
 * They take no memory. An Old 3DS has about 0.9 MB of linear memory free in a race (lean run 11: 761-1,127 KB during
 * loads), so nothing can be allocated for them (#252, build 14's missing textures). But libctru (2.7.0, gfx.c
 * gfxSetScreenFormat) always makes the top screen's two buffers 800 pixels across or two eyes in size, 576,000 bytes
 * each, and a 2D 400 pixel picture uses the first 288,000 of one. So the three are libctru's own memory: the first
 * halves of its two buffers and the second half of the first (sTripleBorrow, triple_borrow). They hold one 400 pixel
 * picture each: a frame that is 800 pixels across or in 3D goes libctru's way, as with two.
 * Going between the two ways (the 3D slider). In: only after two 2D frames of libctru's in a row, so that neither
 * picture that may be on screen uses a second half; the first frame of ours then takes the second half, and the next
 * waits until that one is on screen, when both first halves are free whichever libctru had shown. Out: before a frame
 * of libctru's, which may write all of its back buffer, the picture on screen is moved out of that buffer if it is in
 * it (triple_borrow_leave).
 * The 60 Hz picture (DKR_INTERP60) uses the same three on an Old 3DS (DKR_INTERP60_BORROW, default 1; 0: buffers of its
 * own, 1.7 MB): it is only drawn for 400 pixel 2D frames. Its first two frames after libctru's go the way in as one
 * picture each (interp_pick_buffers).
 * DKR_O3DS_60_TRIPLE_CHECK=1 (not in release builds): each buffer presented must be neither on screen, nor one that
 * may be, nor the one presented last ("third buffer"), and a race where no frame used three reports wrong, so an
 * empty check can't pass. 2 breaks it on purpose (K6): triple_free may pick the buffer on screen.
 */
static int sTriple60, sTriple60Now, sTriple60Check, sTripleHalf, sTriple60Logged;
static unsigned int sTriple60Frames;
static u8 *sTripleBorrow[2]; // libctru's two top screen buffers, once each has been seen (__wrap_gfxGetFramebuffer)
static int sTripleBorrowed;  // The three are in them (sTripleSets[0])
static int sTripleOurs;      // The last frame went to our three (a borrowed set's way in and out)
static int sTripleEntering;  // That frame was the first of ours: in the second half, not known to be on screen yet
static int sTripleLibFits;   // libctru's frames in a row that were one 400 pixel picture (triple_borrow_out)
#include "gfx/gfx_triple_pick.h"

u8 *__real_gfxGetFramebuffer(gfxScreen_t screen, gfx3dSide_t side, u16 *width, u16 *height);
__attribute__((used)) u8 *__wrap_gfxGetFramebuffer(gfxScreen_t screen, gfx3dSide_t side, u16 *width, u16 *height) {
    u8 *fb = __real_gfxGetFramebuffer(screen, side, width, height); // libctru's sizes for the mode
    if (screen == GFX_TOP && side == GFX_LEFT && fb != sTripleBorrow[0] && sTripleBorrow[1] == NULL) {
        sTripleBorrow[sTripleBorrow[0] != NULL] = fb; // (P93: the left eye's is the buffer's start in every mode)
    }
    if (screen == GFX_TOP && sTripleGet) {
        fb = sTriple[sTripleNext] + (gfxIs3D() && side != GFX_LEFT && !sTripleHalf ? TRIPLE_BYTES / 2 : 0);
    }
    return fb;
}

/* What libctru's gfxPresentFramebuffer does for the top screen, with our buffer (in linear memory). */
static void triple_present_buf(int buf, bool hasStereo);
static void triple_present(bool hasStereo) {
    triple_present_buf(sTripleNext, hasStereo);
    sTripleSwaps++;
}

/* Buffer buf presented (triple_present; the 60 Hz picture's own presents, gpu_interp.inc). */
static void triple_present_buf(int buf, bool hasStereo) {
    GSPGPU_FramebufferFormat format = gfxGetScreenFormat(GFX_TOP);
    // Bits 8-9 say where the buffer lives: 1 main memory, 3 VRAM (as libctru's gfxPresentFramebuffer sets them). The
    // screen shows either way, but the HOME menu's picture of the game is read the way they say: a VRAM buffer
    // (DKR_FB_VRAM) marked as main memory came out as a white and grey box when the HOME menu opened and closed
    // ("Fix grey box after HOME resume", 2026-11-12).
    u32 mode = format | ((sTripleSetNow == 1 ? 3u : 1u) << 8);
    const u8 *fbA = sTriple[buf], *fbB = fbA;
    if (gfxIs3D()) {
        mode |= BIT(5);
        fbB = hasStereo ? fbA + TRIPLE_BYTES / 2 : fbA;
    } else if (!gfxIsWide()) {
        mode |= BIT(6);
    }
#ifndef PORT_RELEASE
    if (__builtin_expect(sTripleCheck, 0) && sStereo) {
        plat_check_report("triple stereo", buf == sTripleShown || buf == sTripleMaybe || buf == sTriplePresented);
    }
    if (__builtin_expect(sTriple60Check | sInterpCheck, 0) && (sTriple60Now || sInterpWanted) && !sStereo) {
        plat_check_report("third buffer", triple_pick_wrong(buf, sTripleShown, sTripleMaybe, sTriplePresented));
    }
#endif
    triple_pick_present(buf, gspIsPresentPending(GSP_SCREEN_TOP), &sTripleShown, &sTripleMaybe, &sTriplePresented);
    sTripleOnTop = 1;
    sTripleOnTopRight = hasStereo;
    sTripleOnTop3D = gfxIs3D();
    sTripleOnTopWide = gfxIsWide();
    sTripleId ^= 1;
#if PLAT_DEBUG_TOOLS
    if (__builtin_expect(sHomeFirst == 1, 0)) {
        home_check_shown(fbA, fbB, mode);
    }
#endif
    gspPresentBuffer(GSP_SCREEN_TOP, sTripleId, fbA, fbB, GSP_SCREEN_WIDTH * gspGetBytesPerPixel(format), mode);
}

/* P56 K7: the pictures that reached the screen (plat/shown.h), from the top screen's swaps. GSP thread; the
 * profiler's windows are restarted from the game's. */
static PlatShown sShown;

int plat_shown_stats(int window, int restart, unsigned int *replaced, unsigned int *longestGapUs) {
    plat_shown_read(&sShown, window, restart, sSwapReplaced, replaced, longestGapUs);
    return 1;
}

void __real_gfxScreenSwapBuffers(gfxScreen_t scr, bool hasStereo);
__attribute__((used)) void __wrap_gfxScreenSwapBuffers(gfxScreen_t scr, bool hasStereo) {
    if (scr == GFX_TOP) {
        u64 now = svcGetSystemTick();
        // Still pending: the previous picture has not reached the screen yet, and this one replaces it.
        int pending = gspIsPresentPending(GSP_SCREEN_TOP);
        if (pending) {
            sSwapReplaced++;
        }
        plat_shown_swap(&sShown, pending, now, SYSCLOCK_ARM11 / 1000000);
        sSwapGapUs = sLastSwapTick != 0 ? (unsigned int) ((now - sLastSwapTick) / (SYSCLOCK_ARM11 / 1000000)) : 0;
        sLastSwapTick = now;
        sSwapCount++;
        if (sTripleFrame) {
            triple_present(hasStereo);
            return;
        }
        sTripleOnTop = 0;
#if PLAT_DEBUG_TOOLS
        if (__builtin_expect(sHomeFirst == 1, 0)) { // (libctru's back buffer is the one it shows next)
            gfx3dSide_t second = gfxIs3D() && hasStereo ? GFX_RIGHT : GFX_LEFT;
            home_check_shown(__real_gfxGetFramebuffer(GFX_TOP, GFX_LEFT, NULL, NULL),
                             __real_gfxGetFramebuffer(GFX_TOP, second, NULL, NULL),
                             gfxGetScreenFormat(GFX_TOP) | (1u << 8) |
                                 (gfxIs3D() ? BIT(5) : gfxIsWide() ? 0 : BIT(6)));
        }
#endif
    }
    __real_gfxScreenSwapBuffers(scr, hasStereo);
}

/*
 * Renderer thread, with the GPU done with the last frame and before C3D_FrameEnd: whether this frame goes to our three
 * buffers, and which. Returns 0 when it must wait for the screen as with two (wait_for_present): the setting is off,
 * or the three buffers are all in use (two frames presented within one refresh).
 */
/* Polls (at most ~35 ms) until done() says so; returns whether it did. */
static int triple_poll(int (*done)(void)) {
    int i;
    for (i = 0; i < 70 && !done(); i++) {
        svcSleepThread(500 * 1000);
    }
    return done();
}

static int triple_swapped(void) {
    return sTripleSwaps == sTripleQueued;
}

static int triple_shown(void) {
    return !gspIsPresentPending(GSP_SCREEN_TOP);
}

static int triple_interp_shown(void) {
    return sInterpChain == 0;
}

/* Picks a buffer that is neither on screen, nor may be, nor waiting to be; -1 if there is none. */
static int triple_free(void) {
    int i;
    if (sTriplePresented >= 0 && !gspIsPresentPending(GSP_SCREEN_TOP)) {
        sTripleShown = sTriplePresented;
        sTripleMaybe = -1;
    }
    // DKR_TRIPLE_STEREO_CHECK=2 and DKR_O3DS_60_TRIPLE_CHECK=2, broken on purpose (K6): the buffer on screen (and the
    // one presented last, which the screen has usually taken by now at a steady 60) may be picked, which the check
    // must report.
    (void) i;
    return triple_pick(sTripleShown, sTripleMaybe, sTriplePresented,
                       sTripleCheck == 2 || (sTriple60Check == 2 && sTriple60Now));
}

static int fb_vram_wanted(void);   // gpu_cuts.inc
static int triple_poll(int (*done)(void));
static int triple_shown(void);
static int triple_use_set(int vram);
static u8 *sTripleSets[2][3];

/* P93: the three in libctru's two top screen buffers. 0 until both have been seen (a frame each, at start-up), or
 * for good if they are not what libctru 2.7.0 makes: in linear memory and two pictures in size. */
static int triple_borrow(void) {
    if (sTripleBorrow[1] == NULL) {
        return 0;
    }
    if (plat_getenv("DKR_VRAM_SCREEN") != NULL || linearGetSize(sTripleBorrow[0]) < TRIPLE_BYTES ||
        linearGetSize(sTripleBorrow[1]) < TRIPLE_BYTES) {
        plat_log("top screen: its buffers are not two pictures in size in linear memory, no third buffer");
        sTripleFail = 1;
        return 0;
    }
    sTripleHalf = 1;
    sTripleBorrowed = 1;
    sTripleSets[0][0] = sTripleBorrow[0];
    sTripleSets[0][1] = sTripleBorrow[1];
    sTripleSets[0][2] = sTripleBorrow[0] + TRIPLE_BYTES / 2;
    return 1;
}

/* P93: before a frame of libctru's that follows frames of ours. It may write its whole back buffer (two eyes), so the
 * picture on screen must not be in it: if it is, it is copied to a buffer outside and shown from there first. Then
 * libctru's two buffers are its own again: one on screen, one to draw into. */
static void triple_borrow_leave(void) {
    int back = __real_gfxGetFramebuffer(GFX_TOP, GFX_LEFT, NULL, NULL) == sTripleBorrow[1], wrong;
    (void) triple_poll(triple_shown);
    if (sTriplePresented >= 0) {
        sTripleShown = sTriplePresented;
        sTripleMaybe = -1;
    }
    if (triple_pick_leave_conflict(sTripleShown, back) && sTriple60Check != 2) { // (2: left there on purpose, K6)
        int dest = triple_pick_leave_dest(back);
        GSPGPU_FramebufferFormat format = gfxGetScreenFormat(GFX_TOP);
        memcpy(sTriple[dest], sTriple[sTripleShown], TRIPLE_BYTES / 2);
        GSPGPU_FlushDataCache(sTriple[dest], TRIPLE_BYTES / 2);
        sTripleId ^= 1;
        // One 400 pixel picture, whatever mode the frame to come has set (triple_present_buf goes by that mode)
        gspPresentBuffer(GSP_SCREEN_TOP, sTripleId, sTriple[dest], sTriple[dest],
                         GSP_SCREEN_WIDTH * gspGetBytesPerPixel(format), format | (1u << 8) | BIT(6));
        (void) triple_poll(triple_shown);
        sTripleShown = sTriplePresented = dest;
    }
    wrong = triple_pick_leave_conflict(sTripleShown, back);
#ifndef PORT_RELEASE
    if (sTriple60Check) {
        plat_check_report("third buffer", wrong);
    }
#endif
    (void) wrong;
    sTripleOurs = 0;
    sTripleEntering = 0;
    sTripleLibFits = 0;
}

/* This frame goes libctru's way (triple_choose's 0). */
static int triple_borrow_out(void) {
    if (sTripleBorrowed) {
        if (sTripleOurs) {
            triple_borrow_leave();
        }
        sTripleLibFits = triple_pick_fits(1, gfxIsWide(), sStereo) ? sTripleLibFits + 1 : 0;
    }
    return 0;
}

/* The three buffers made (or moved) if they need to be; 0 if there is no room for them. */
static int triple_alloc(void) {
    if (fb_vram_wanted() != sTripleSetNow || sTriple[0] == NULL) {
        // The buffers in VRAM (DKR_FB_VRAM, gpu_cuts.inc), else in linear memory.
        if (!(fb_vram_wanted() && triple_use_set(1))) {
            // Textures come first: an Old 3DS has about 5 MB of linear memory for them, and taking 1.7 MB of it here
            // left 35 textures without a GPU copy (bug report #252).
            if (sTripleSets[0][0] == NULL && plat_old_3ds() && (sTripleInterp || (sTriple60Now && !sTripleWanted))) {
                // P93: the 60 fps mode's three, or the 60 Hz picture's, in libctru's two buffers (see sTriple60)
                if (!triple_borrow()) {
                    return 0;
                }
            }
            if (sTripleSets[0][0] == NULL && plat_old_3ds() &&
                linearSpaceFree() < 3 * TRIPLE_BYTES + TRIPLE_TEXTURE_RESERVE) {
                plat_log("top screen: %lu KB of linear memory free, too little for a third buffer: two kept",
                         (unsigned long) (linearSpaceFree() / 1024));
                sTripleFail = 1;
                return 0;
            }
            if (!triple_use_set(0)) {
                plat_log("top screen: no memory for a third buffer, two kept");
                sTripleFail = 1;
                return 0;
            }
        }
    }
    return 1;
}

static int triple_choose(void) {
    int i;
    sTriple60Now = sTriple60 && plat_o3ds_60_live(); // (once a frame: the 3D slider ends the 60 fps frames)
    if (sTripleFrame && !triple_poll(triple_swapped)) {
        plat_log("top screen: the last frame's swap never came, two buffers from now");
        sTripleFail = 1;
    }
    sTripleFrame = 0;
    if (sInterpChain != 0) {
        (void) triple_poll(triple_interp_shown); // The 60 Hz picture's last real one is still to be presented
    }
    if (sTripleStereo && sStereo != sTripleWasStereo) {
        sTripleWasStereo = sStereo; // Into or out of 3D: this frame on libctru's buffers (see sTripleStereo)
        return 0;
    }
    if (!(sTripleWanted || sTriple60Now) || (sStereo && !sTripleStereo) || sTripleFail || !triple_alloc() ||
        !triple_pick_fits(sTripleHalf, gfxIsWide(), sStereo)) { // (P93: the borrowed three hold a 400 pixel picture)
        return triple_borrow_out();
    }
    if (sTripleBorrowed && sTripleEntering) {
        // P93: the first frame of ours is on screen once its present is no longer pending; nothing else is then
        (void) triple_poll(triple_shown);
        sTripleShown = sTriplePresented = 2;
        sTripleMaybe = -1;
        sTripleEntering = 0;
    } else if (sTripleBorrowed && !sTripleOurs) {
        // P93: after frames of libctru's (see sTriple60)
        if (!triple_pick_enter_ok(sTripleLibFits)) {
            return triple_borrow_out();
        }
        sTripleShown = sTripleMaybe = sTriplePresented = -1;
        sTripleEntering = 1;
        sTripleOurs = 1;
        sTripleNext = 2;
        sTripleQueued++;
        sTripleFrame = 1;
        sTriple60Frames += sTriple60Now;
        return 1;
    }
    if (sTriple60Now && !sTriple60Logged) {
        sTriple60Logged = 1;
        plat_log("top screen: three buffers for the 60 fps frames, in the two it had (no memory taken; %lu KB of "
                 "linear memory free)", (unsigned long) (linearSpaceFree() / 1024));
    }
    i = triple_free();
    if (i < 0 && triple_poll(triple_shown)) {
        i = triple_free(); // All three were in use (two frames presented within one refresh): one is free now.
    }
    if (i < 0) {
        return triple_borrow_out(); // Still none: wait like two (libctru's back buffer isn't on screen).
    }
    sTripleNext = i;
    sTripleQueued++;
    sTripleFrame = 1;
    sTriple60Frames += sTriple60Now;
    return 1;
}

unsigned int plat_gfx_linear_free_kb(void) {
    return (unsigned int) (linearSpaceFree() / 1024);
}

/* The race's own check reports, made before a test run takes its checks (plat.h). DKR_O3DS_60_TRIPLE_CHECK: a race in
 * which no 60 fps frame went to the three buffers (no memory for them, 800 pixels, 3D, or no frame at the 60 cap) is
 * wrong, so the check can't pass with nothing tested. */
void plat_gfx_checks_report(void) {
    static unsigned int sFramesAt;
    if (sTriple60Check) {
        plat_check_report("third buffer", sTriple60Frames == sFramesAt);
    }
    sFramesAt = sTriple60Frames;
}

/*
 * citro3d picks the screen buffer a frame's picture is copied into when the frame ends: the one libctru's last swap
 * made the back buffer. But a swap only reaches the screen at the next VBlank, so a frame ending before that (one
 * finished quickly after a slow one, as when a banana or balloon is picked up, or "LAP 2" appears) would have its
 * picture copied into the buffer still on screen, while the screen reads it: a tear down the screen, the white line.
 * So a frame waits, only then, for the last swap to be shown (the GPU carries on drawing it meanwhile).
 * DKR_PRESENT_WAIT=0 = old.
 */
static int sPresentWait = -1;
static unsigned int sPresentWaits;

/* DKR_FE_PRESENT_EVENT (P57 E step 2): woken by the VBlank that shows the pending swap, not by polling in short
 * sleeps; then the check (DKR_FE_PRESENT_CHECK): the swap no longer pending. */
static void present_event_wait(void) {
    gspWaitForEvent(GSPGPU_EVENT_VBlank0, true);
    sFePresentWaits++;
    if (sFePresentCheck != 0) {
        // Broken on purpose (2, rule K6): counted as still pending, as it was before the wait.
        sFePresentStill += sFePresentCheck == 2 || gspIsPresentPending(GSP_SCREEN_TOP);
    }
}

/*
 * DKR_FE_PRESENT_PROBE (the Confirm bench's present check rows): every 8th frame, after C3D_FrameEnd, waits (at most
 * ~35 ms) for the frame's own swap (citro3d's GSP event thread makes it once the GPU has finished the frame), which
 * stays pending until the next VBlank, and makes the event wait on it, so the check has a real pending swap to count.
 * Costs up to a refresh on those frames: a 1-lap check row's setting only.
 */
static void present_probe(void) {
    int i;
    if (!sFePresent || !sFePresentProbe || (++sFeProbeFrame & 7) != 0) {
        return;
    }
    for (i = 0; i < 70 && sSwapCount == sFeProbeSwaps; i++) {
        svcSleepThread(500 * 1000);
    }
    if (sSwapCount != sFeProbeSwaps && gspIsPresentPending(GSP_SCREEN_TOP)) {
        present_event_wait();
    }
}

static void wait_for_present(void) {
    unsigned long long start;
    int i;
    if (sPresentWait < 0) {
        const char *env = plat_getenv("DKR_PRESENT_WAIT");
        sPresentWait = env == NULL || atoi(env) != 0;
    }
    if (!sPresentWait || !gspIsPresentPending(GSP_SCREEN_TOP)) {
        return;
    }
    sPresentWaits++;
    start = plat_time_ns();
    if (sFePresent) {
        present_event_wait();
    }
    // Polled, at most two refreshes: the next VBlank shows it.
    for (i = 0; i < 70 && gspIsPresentPending(GSP_SCREEN_TOP); i++) {
        svcSleepThread(500 * 1000);
    }
    if (prof_recording()) {
        // Waiting, like waiting for the GPU, not renderer work.
        unsigned long long ns = plat_time_ns() - start;
        prof_add(PROF_GPU_WAIT, ns);
        prof_part(PROF_PART_PRESENT_WAIT, ns);
    }
}

/*
 * Frame pacing (Old 3DS, roadmap O8). Each frame moves the game on by its logic step: the retraces its main loop
 * measured for the frame before. On an Old 3DS with the renderer on the game's core, the renderer and the game take
 * turns, so a frame is shown whenever its drawing happens to end: steps of 3, 3, 3 could reach the screen 2, 4 and 3
 * retraces apart, and the race jumps although the frame rate looks fine. So a frame that is ready early waits until
 * its step has passed since the last one was shown; one that is late goes at once and the count starts again from
 * it. The wait never makes the gap longer than the last one: the game measures its steps from how long its own
 * frames took, and a frame held back holds the game back too (it waits for a free frame slot), so waiting for whole
 * steps fed on itself and pulled the frame rate down (switch bench #247: 15.0 fps, 17.9 without pacing).
 * DKR_FRAME_PACE=0 = old; on by default on an Old 3DS only, and there only while the frames are handed over from the
 * game's core: on the system core (Renderer System 80%, or the two-core renderer's second half there) its short sleeps
 * wait for the core's next time slice, and bench #261 (Crescent Island, System 80%) ran 15.0 fps with it and 21.1
 * without.
 */
static u32 sPaceShown;    // The retrace the last frame was handed over for.
static int sPaceInterval; // Retraces between the last two hand-overs.
static unsigned int sPaceFrames, sPaceWaits, sPaceLate;

/* Every 300 frames: how many waited to be on time, and how many were late (shown later than their step). */
static void pace_count(int waited, int late) {
    sPaceFrames++;
    sPaceWaits += waited;
    sPaceLate += late;
    if (sPaceFrames == 300) {
        plat_log("frame pacing: of %u frames, %u waited to be on time, %u were late", sPaceFrames, sPaceWaits,
                 sPaceLate);
        sPaceFrames = sPaceWaits = sPaceLate = 0;
    }
}

static void pace_frame(void) {
    u32 now = gPlatCounters[PLAT_COUNTER_VI];
    int step = plat_frame_step();
    s32 ahead;
    if (!plat_switch("DKR_FRAME_PACE", plat_old_3ds() && svcGetProcessorID() == 0) || step < 1 || step > 6) {
        sPaceInterval = (int) (now - sPaceShown);
        sPaceShown = now;
        return;
    }
    if (step > sPaceInterval) {
        step = sPaceInterval;
    }
    // A frame handed over now reaches the screen at the next retrace (the GPU takes a few ms): the last one handed
    // over at retrace P was shown at P + 1, so this one, due step retraces after it, is handed over at P + step.
    ahead = (s32) (sPaceShown + step - now);
    if (ahead <= 0 || ahead > 6) {
        sPaceInterval = (int) (now - sPaceShown);
        sPaceShown = now; // Late (or after a load or the HOME menu): shown at once, the next counts from it.
        pace_count(0, ahead < 0);
        return;
    }
    pace_count(1, 0);
    {
        unsigned long long start = plat_time_ns();
        while ((s32) (gPlatCounters[PLAT_COUNTER_VI] - (now + ahead)) < 0) {
            svcSleepThread(1000 * 1000);
        }
        if (prof_enabled()) {
            unsigned long long ns = plat_time_ns() - start;
            prof_add(PROF_GPU_WAIT, ns);
            prof_part(PROF_PART_PRESENT_WAIT, ns);
        }
    }
    sPaceInterval = (int) (now + ahead - sPaceShown);
    sPaceShown = now + ahead;
}

static u8 *sScreenSeen[2], *sShownScreen;

static void find_recent_screen(void) {
    u16 w = 0, h = 0;
    GSPGPU_FramebufferFormat format = gfxGetScreenFormat(GFX_TOP);
    sRecentScreen = gfxGetFramebuffer(GFX_TOP, GFX_LEFT, &w, &h);
    sRecentScreenBpp = format == GSP_BGR8_OES ? 3 : format == GSP_RGB565_OES ? 2 : 0;
    sRecentScreenRows = (w == TOP_HEIGHT && sRecentScreenBpp != 0) ? h : 0;
    sRecentRight = sStereo && h == TOP_WIDTH ? gfxGetFramebuffer(GFX_TOP, GFX_RIGHT, NULL, NULL) : NULL;
    if (sTripleFrame) {
        // Ours (see triple_choose); sTripleGet isn't set yet. In 3D (DKR_TRIPLE_STEREO) the left eye is the first
        // half and the right eye the second, as __wrap_gfxGetFramebuffer hands them out.
        sRecentScreen = sTriple[sTripleNext];
        if (sRecentRight != NULL) {
            sRecentRight = sTriple[sTripleNext] + TRIPLE_BYTES / 2;
        }
    }
    // The other of the two screen buffers is the one on screen (once both have been seen).
    if (sRecentScreen != sScreenSeen[0] && sRecentScreen != sScreenSeen[1]) {
        sScreenSeen[1] = sScreenSeen[0];
        sScreenSeen[0] = sRecentScreen;
    }
    sShownScreen = sRecentScreen == sScreenSeen[0] ? sScreenSeen[1] : sScreenSeen[0];
}

/*
 * Graphics upgrades (gfx_backend.h, "the last finished picture"): the picture shown last, read from its screen buffer
 * by the CPU at half size (a quarter across in the 800 pixel mode), the left eye's in 3D. Called once the last
 * frame's picture has reached its buffer (after the wait for its swap) and before this frame's is queued, so the
 * buffer read is whole. A screen buffer is 240 pixels a row, a row for each screen column from the left, each row
 * from the screen's bottom up. Nothing here when the buffers are in VRAM (DKR_VRAM_SCREEN, DKR_FB_VRAM: too slow to
 * read) or in a format other than the two libctru modes the port uses: the effects that need the picture then stay
 * off (gGfxScreenReady 0).
 */
static void screen_sample(void) {
    const u8 *src = sTripleFrame && sTriplePresented >= 0 ? sTriple[sTriplePresented] : sShownScreen;
    const int rows = sRecentScreenRows, bpp = sRecentScreenBpp, step = rows / GFX_SCREEN_W;
    unsigned int *out;
    int x, y;
    if ((gGfxScreenWant & 3) == 0 && gGfxScreenReady == 0) {
        return;
    }
    if (src == NULL || bpp == 0 || step < 2 || in_vram(src)) {
        gGfxScreenReady = 0;
        return;
    }
    out = gfx_screen_begin();
    if (out == NULL) {
        return;
    }
    svcInvalidateProcessDataCache(CUR_PROCESS_HANDLE, (u32) src, rows * TOP_HEIGHT * bpp);
    for (x = 0; x < GFX_SCREEN_W; x++) {
        const u8 *a = src + (x * step) * TOP_HEIGHT * bpp, *b = a + (step / 2) * TOP_HEIGHT * bpp;
        for (y = 0; y < GFX_SCREEN_H; y++) {
            const u8 *p[4] = { a + (TOP_HEIGHT - 1 - y * 2) * bpp, a + (TOP_HEIGHT - 2 - y * 2) * bpp,
                               b + (TOP_HEIGHT - 1 - y * 2) * bpp, b + (TOP_HEIGHT - 2 - y * 2) * bpp };
            unsigned int r = 0, g = 0, bl = 0;
            int k;
            for (k = 0; k < 4; k++) {
                if (bpp == 3) { // BGR8
                    bl += p[k][0];
                    g += p[k][1];
                    r += p[k][2];
                } else { // RGB565
                    unsigned int c = p[k][0] | (p[k][1] << 8);
                    r += (c >> 11) << 3;
                    g += ((c >> 5) & 0x3F) << 2;
                    bl += (c & 0x1F) << 3;
                }
            }
            out[y * GFX_SCREEN_TEX_W + x] = (r / 4) | ((g / 4) << 8) | ((bl / 4) << 16) | 0xFF000000u;
        }
    }
    gfx_screen_end();
}

static void record_timing(void) {
    static unsigned int lastSwaps, lastReplaced;
    static int cleared;
    u64 now = svcGetSystemTick();
    unsigned int swaps = sSwapCount, replaced = sSwapReplaced;
    int i;
    if (!cleared) {
        for (i = 0; i < TIMING_FRAMES; i++) {
            sTiming[i].frame = -1; // Empty (frame 0 is a real frame).
        }
        cleared = 1;
    }
    if (!sRecentFrozen) {
        sTiming[sTimingNext].frame = sFrameCount - 1;
        sTiming[sTimingNext].gapUs = sLastEndTick != 0 ? (unsigned int) ((now - sLastEndTick) / (SYSCLOCK_ARM11 / 1000000)) : 0;
        sTiming[sTimingNext].gpuUs = (unsigned int) (C3D_GetDrawingTime() * 1000.0f);
        sTiming[sTimingNext].swaps = swaps - lastSwaps;
        sTiming[sTimingNext].replaced = replaced - lastReplaced;
        sTiming[sTimingNext].swapGapUs = sSwapGapUs;
        sTiming[sTimingNext].step = plat_frame_step();
        sTiming[sTimingNext].haveNote = plat_get_game_note(&sTiming[sTimingNext].note);
        sTiming[sTimingNext].draws = sFrameDraws;
        sTiming[sTimingNext].noGpuTex = sFrameNoGpuTex;
        sTiming[sTimingNext].forgets = sFrameForgets;
        sTiming[sTimingNext].flash = -1;
        sTimingNext = (sTimingNext + 1) % TIMING_FRAMES;
    }
    sFrameDraws = sFrameNoGpuTex = sFrameForgets = 0;
    lastSwaps = swaps;
    lastReplaced = replaced;
    sLastEndTick = now;
}

PLAT_COLD static void log_timing(void) {
    int i;
    plat_log("last %d frames (CPU time since the previous frame ended, GPU time of the one before, top screen swaps "
             "since then and the time between the last two, draws, those of a texture the GPU had no copy of, GPU "
             "settings all written again, how much the picture looks like a flash (see frame history), logic step, "
             "player):",
             TIMING_FRAMES);
    for (i = 0; i < TIMING_FRAMES; i++) {
        int k = (sTimingNext + i) % TIMING_FRAMES;
        char note[80];
        if (sTiming[k].frame < 0) {
            continue;
        }
        if (sTiming[k].haveNote) {
            plat_format_game_note(&sTiming[k].note, note, sizeof(note));
        } else {
            plat_snprintf(note, sizeof(note), "(player note busy)");
        }
        plat_log("  frame %d: +%u.%u ms, gpu %u.%u ms, %u swap%s +%u.%u ms%s, %d draws, %d missing textures, "
                 "%d resets, flash %d, step %d, %s", sTiming[k].frame, sTiming[k].gapUs / 1000,
                 sTiming[k].gapUs / 100 % 10, sTiming[k].gpuUs / 1000, sTiming[k].gpuUs / 100 % 10, sTiming[k].swaps,
                 sTiming[k].swaps == 1 ? "" : "s", sTiming[k].swapGapUs / 1000, sTiming[k].swapGapUs / 100 % 10,
                 sTiming[k].replaced != 0 ? " (REPLACED one before it was shown)" : "", sTiming[k].draws,
                 sTiming[k].noGpuTex, sTiming[k].forgets, sTiming[k].flash, sTiming[k].step, note);
    }
}

/* Takes the ring's slots, as many as fit; called at start-up, or when the switch bench turns the ring on. Slots once
 * taken are kept. */
PLAT_COLD static void allocate_recent_frames(void) {
    // Leave most of linear memory for textures (each slot is 576 KB).
    while (sRecentCount < RECENT_SLOTS && linearSpaceFree() >= RECENT_MAX_BYTES + 14 * 1024 * 1024) {
        sRecent[sRecentCount] = linearAlloc(RECENT_MAX_BYTES);
        if (sRecent[sRecentCount] == NULL) {
            break;
        }
        sRecentFrame[sRecentCount++] = -1;
    }
    plat_log("recent frames for bug reports: %d slots, one frame in %d (%lu KB of linear memory left)", sRecentCount,
             RECENT_EVERY, (unsigned long) (linearSpaceFree() / 1024));
}

/*
 * The line watch: every frame, the last finished picture (the back buffer, before this frame's transfer is queued
 * into it) is checked for a bright vertical line, sampling every 8th pixel down each screen column. The first one
 * found sends a bug report by itself, so its snapshot (the next frame's draws, while the line is still there) shows
 * what drew it. Every frame, so a line shown only on odd or only on even frames is caught too; races score up to
 * about 12 of 30. Off unless DKR_LINE_WATCH=1 (or 2), as the line is fixed.
 */
#define LINE_WATCH_SAMPLES (TOP_HEIGHT / 8)
#define LINE_WATCH_FOUND (LINE_WATCH_SAMPLES / 2)
void bugreport_request(void);
static int sLineWatch, sLineReported, sLineLogged, sLineBest, sLineBestColumn;

/* How much a picture looks like it holds a bright vertical line: the most pixels in one screen column (a row here)
 * that are clearly brighter than the columns 3 to each side, checking every step-th pixel down it. */
static inline int pixel_luma(const u8 *p, int bpp) {
    if (bpp == 2) {
        int c = p[0] | (p[1] << 8); // RGB565
        return ((c >> 11) << 3) + (((c >> 5) & 0x3F) << 3) + ((c & 0x1F) << 3); // 0..1020
    }
    return p[0] + p[1] * 2 + p[2]; // 0..1020
}

/* In 3D (eyes 2) each eye is scored on its own, so rows at the edge of one eye are never compared with the other's. */
static int line_score(const u8 *pixels, int rows, int bpp, int first, int step, int eyes, int *where) {
    int r, x, best = 0, stride = TOP_HEIGHT * bpp, eyeRows = rows / eyes;
    *where = -1;
    for (r = 3; r < rows - 3; r++) {
        if (r % eyeRows < 3 || r % eyeRows >= eyeRows - 3) {
            continue;
        }
        const u8 *row = pixels + r * stride, *left = row - 3 * stride, *right = row + 3 * stride;
        int count = 0;
        for (x = first; x < TOP_HEIGHT; x += step) {
            int c = pixel_luma(row + x * bpp, bpp);
            if (c > pixel_luma(left + x * bpp, bpp) + 80 && c > pixel_luma(right + x * bpp, bpp) + 80) {
                count++;
            }
        }
        if (count > best) {
            best = count;
            *where = r;
        }
    }
    return best;
}

/* Logs where a line was found and the bytes under it, to tell a stray memory write (samples, a game structure) from
 * something drawn. */
PLAT_COLD static void log_line_bytes(const u8 *buffer, int row) {
    const u8 *p = buffer + row * TOP_HEIGHT * sRecentScreenBpp;
    char hex[3 * 48 + 1];
    int i;
    for (i = 0; i < 48; i++) {
        snprintf(hex + i * 3, 4, "%02x ", p[i]);
    }
    plat_log("line watch: at %p (screen buffer %p + %d): %s", (const void *) p, (const void *) buffer,
             row * TOP_HEIGHT * sRecentScreenBpp, hex);
}

static void watch_for_line(void) {
    // The finished picture about to be replaced (each eye), and the one on screen: something written into that one
    // after its picture was copied in is only ever seen there.
    u8 *eyes[3] = { sRecentScreen, sRecentRight, sShownScreen };
    static const char *const names[3] = { "left eye", "right eye", "shown picture" };
    int e, where, score;
    if (!sLineWatch || sRecentScreenRows == 0 || sRecentFrozen) {
        return;
    }
    if ((u32) sRecentScreen >= OS_VRAM_VADDR && (u32) sRecentScreen < OS_VRAM_VADDR + OS_VRAM_SIZE &&
        sLineWatch != 2) {
        return; // Reading VRAM from the CPU is too slow to do every frame.
    }
    for (e = 0; e < 3; e++) {
        if (eyes[e] == NULL) {
            continue;
        }
        GSPGPU_InvalidateDataCache(eyes[e], sRecentScreenRows * TOP_HEIGHT * sRecentScreenBpp);
        if (sLineWatch == 2 && sFrameCount >= 1800 && sFrameCount < 1830) {
            // DKR_LINE_WATCH=2 tests it: a white line down the middle of the old picture a minute in.
            memset(eyes[e] + sRecentScreenRows / 2 * TOP_HEIGHT * sRecentScreenBpp, 255, TOP_HEIGHT * sRecentScreenBpp);
        }
        // Every 8th pixel down the column, starting 4 further on odd frames.
        score = line_score(eyes[e], sRecentScreenRows, sRecentScreenBpp, (sFrameCount & 1) * 4, 8, 1, &where);
        if (score > sLineBest) {
            sLineBest = score;
            sLineBestColumn = where * TOP_WIDTH / sRecentScreenRows;
        }
        if (score >= LINE_WATCH_FOUND && sLineLogged < 20) {
            PlatGameNote gameNote;
            char note[96] = "player unknown";
            if (plat_get_game_note(&gameNote)) {
                plat_format_game_note(&gameNote, note, sizeof(note));
            }
            sLineLogged++;
            plat_log("line watch: frame %d %s has a line at column %d (%d of %d), %s", sFrameCount - 2, names[e],
                     where * TOP_WIDTH / sRecentScreenRows, score, LINE_WATCH_SAMPLES, note);
            log_line_bytes(eyes[e], where);
            if (!sLineReported) {
                sLineReported = 1;
                bugreport_request();
            }
        }
    }
    if (sFrameCount % 150 == 0) {
        plat_log("line watch: best %d of %d at column %d in the last 5 s; %u frames waited for the screen", sLineBest,
                 LINE_WATCH_SAMPLES, sLineBestColumn, sPresentWaits);
        sPresentWaits = 0;
        sLineBest = 0;
    }
}

static void record_recent_frame(void) {
    u32 bytes = sRecentScreenRows * TOP_HEIGHT * sRecentScreenBpp;
    u8 *slot;

    record_timing();
    if (!sRecentOn || sRecentCount <= 0 || sRecentFrozen || sFrameCount % RECENT_EVERY != 0 || sRecentScreen == NULL ||
        bytes == 0 || bytes > RECENT_MAX_BYTES) {
        return;
    }
    slot = sRecent[sRecentNext];
    // A plain copy of the screen buffer, queued after the frame's display transfer, so it holds what was shown. The
    // buffer is only drawn into again two frames later, and the next frame waits for this queue to finish.
    GX_TextureCopy((u32 *) sRecentScreen, 0, (u32 *) slot, 0, bytes, GX_TRANSFER_RAW_COPY(1));
    sRecentFrame[sRecentNext] = sFrameCount - 1; // The frame just ended (sFrameCount already counts it).
    sRecentRows[sRecentNext] = sRecentScreenRows;
    sRecentBpp[sRecentNext] = sRecentScreenBpp;
    sRecentEyes[sRecentNext] = 1;
    if (sRecentRight != NULL && bytes * 2 <= RECENT_MAX_BYTES) {
        // In 3D the right eye goes after the left, so the saved picture shows the two side by side.
        GX_TextureCopy((u32 *) sRecentRight, 0, (u32 *) (slot + bytes), 0, bytes, GX_TRANSFER_RAW_COPY(1));
        sRecentRows[sRecentNext] *= 2;
        sRecentEyes[sRecentNext] = 2;
    }
    sRecentNext = (sRecentNext + 1) % sRecentCount;
}

/*
 * The frame history for bug reports. A glitch seen for a moment is over by the time the player presses SELECT and
 * touches the screen, and the snapshot only has the frame after that. So every frame's picture (the left eye) is kept
 * small, HISTORY_W by HISTORY_H, for the last HISTORY_FRAMES frames: 3 seconds at 60 fps. Each frame, just before the
 * screen buffer about to be written is written, its picture (finished at least a frame ago, so never one being drawn)
 * is sampled by the CPU, every 2nd pixel down and every 2nd (4th at 800 pixels) across. The buffers' last frames
 * (sHistoryBuf) say which frame that was. A snapshot scores every frame for how much it looks like a flash
 * (history_score) and saves the three that do most, each with the frames it is compared with, as
 * diff_NNNNN_flash.bin, which the bug report sends; each frame's score is in the snapshot's list of recent frames.
 * On by default in builds with bug reports; DKR_FRAME_HISTORY=0 turns it off. Its time is logged every 10 s.
 * DKR_FRAME_HISTORY=2 tests it: a white box in frame 1200's picture, and a snapshot 90 frames later.
 */
void plat_save_file_later(const char *path, void *data, unsigned int size);

#define HISTORY_W 200
#define HISTORY_H 120
#define HISTORY_PIXELS (HISTORY_W * HISTORY_H)
#define HISTORY_FRAMES 180
#define HISTORY_PICKS 3
// sHistorySlots pictures, RGB565, as the screen buffers hold them (each screen column bottom to top, left to right),
// so that sampling writes them in order; turned upright when saved (history_save).
static u16 *sHistory;
static int sHistoryFrame[HISTORY_FRAMES], sHistorySlots, sHistoryNext, sHistoryOn = -1, sHistoryTest;
static unsigned long long sHistoryNs, sHistoryInvalidateNs;
static int sHistorySampled;
static struct {
    const u8 *buffer;
    int frame;
    int rows, bpp; // Its size and format when that frame was copied in (sRecentScreenRows, sRecentScreenBpp)
} sHistoryBuf[6]; // The screen buffers (two of libctru's, three of ours) and the frame last copied into each

/*
 * P54 step 1 (DKR_HISTORY_CORE, Old 3DS default 1; 0 = as before, on the renderer's backend thread): the sampling and
 * the flash watch run on a worker thread on the game's core (0), below the game's threads, so in its retrace wait: on
 * an Old 3DS the backend's core is the one that limits the frame rate, and the history cost it ~4 ms a frame (#560).
 * The backend hands the worker the screen buffer of the frame before (the GPU is done with it by the frame's end, and
 * it is written again a frame later at the earliest), or skips the frame while the worker is still busy. The worker
 * checks after reading that no newer frame was queued into that buffer meanwhile (else the sample is dropped).
 * sHistoryLock guards sHistoryBuf between the backend (history_note_copy) and the worker; sHistory, sHistoryFrame and
 * sHistoryNext are the worker's while it is busy (history_wait_idle before anyone else reads them).
 */
typedef struct {
    const u8 *buffer;
    int rows, bpp, frame;
} HistoryJob;
static HistoryJob sHistoryJob;
static LightEvent sHistoryEvent;
static LightLock sHistoryLock;
static volatile int sHistoryBusy, sHistoryWorker; // sHistoryWorker: 1 running, -1 couldn't be started
static unsigned int sHistorySkipped;              // Frames not sampled: the worker busy, or its sample dropped

static void history_start(void) {
#ifdef PORT_RELEASE
    sHistoryOn = 0; // No bug reports to send it.
#else
    sHistoryOn = plat_switch("DKR_FRAME_HISTORY", 1);
    sHistoryTest = sHistoryOn == 2;
#endif
    LightLock_Init(&sHistoryLock);
    if (sHistoryOn) {
        // An Old 3DS keeps 1 s at its 30 fps: its heap was down to 1 MB with 2 s (v35), and bug reports failed to send.
        int slots = is_old_3ds() ? HISTORY_FRAMES / 6 : HISTORY_FRAMES;
        while (slots >= 30 && (sHistory = malloc((size_t) slots * HISTORY_PIXELS * 2)) == NULL) {
            slots /= 2;
        }
        sHistorySlots = sHistory != NULL ? slots : 0;
        for (int i = 0; i < HISTORY_FRAMES; i++) {
            sHistoryFrame[i] = -1;
        }
        plat_log("frame history for bug reports: last %d frames, %dx%d", sHistorySlots, HISTORY_W, HISTORY_H);
    }
}

static int history_use_worker(void) {
    return is_old_3ds() ? plat_switch("DKR_HISTORY_CORE", 1) != 0 : plat_switch("DKR_HISTORY_CORE", 0) != 0;
}

/* Waits (at most ~0.5 s) for the worker to finish its sample, so that sHistory can be read or written here. */
static void history_wait_idle(void) {
    int i;
    for (i = 0; i < 500 && __atomic_load_n(&sHistoryBusy, __ATOMIC_ACQUIRE); i++) {
        svcSleepThread(1000 * 1000);
    }
}

static int *history_buffer_frame(const u8 *buffer, int add) {
    int i;
    for (i = 0; i < 6; i++) {
        if (sHistoryBuf[i].buffer == buffer) {
            return &sHistoryBuf[i].frame;
        }
    }
    if (!add) {
        return NULL;
    }
    memmove(&sHistoryBuf[1], &sHistoryBuf[0], 5 * sizeof(sHistoryBuf[0])); // The oldest buffer seen is dropped.
    sHistoryBuf[0].buffer = buffer;
    sHistoryBuf[0].frame = -1;
    return &sHistoryBuf[0].frame;
}

static void flash_watch(void);

/* Reads one picture into out (HISTORY_W x HISTORY_H): every step-th column, every 2nd pixel down. */
static void history_read(const u8 *src, int bpp, int step, u16 *out) {
    int x, y;
    // Each buffer row is a screen column, bottom to top; the next one sampled is fetched ahead while this one is read.
    for (x = 0; x < HISTORY_W; x++) {
        const u8 *column = src + x * step * TOP_HEIGHT * bpp, *next = column + step * TOP_HEIGHT * bpp;
        u16 *o = out + x * HISTORY_H;
        if (x + 1 < HISTORY_W) {
            for (y = 0; y < TOP_HEIGHT * bpp; y += 32) {
                __builtin_prefetch(next + y);
            }
        }
        if (bpp == 3) {
            for (y = 0; y < HISTORY_H; y++, column += 6) {
                *o++ = ((column[2] >> 3) << 11) | ((column[1] >> 2) << 5) | (column[0] >> 3); // BGR8
            }
        } else {
            for (y = 0; y < HISTORY_H; y++, column += 4) {
                *o++ = column[0] | (column[1] << 8);
            }
        }
    }
}

/* DKR_FRAME_HISTORY=2's white box in frame 1200's picture, and its snapshot 90 frames later. */
static void history_test(int frame, u16 *out) {
    int x, y;
    if (sHistoryTest && frame >= 1200 && sHistoryTest == 1) {
        sHistoryTest = 2;
        for (x = HISTORY_W / 3; x < HISTORY_W / 2; x++) {
            for (y = HISTORY_H / 2; y < HISTORY_H * 2 / 3; y++) {
                out[x * HISTORY_H + y] = 0xFFFF;
            }
        }
        plat_log("frame history test: white box in frame %d", frame);
    } else if (sHistoryTest == 2 && frame >= 1290) {
        sHistoryTest = 0;
        gPlatSnapshotRequested = 1;
    }
}

/* The history's time, logged every 600 samples (on the worker: with the frames it skipped). */
static void history_count_time(unsigned long long start, int worker) {
    sHistoryNs += plat_time_ns() - start;
    if (++sHistorySampled == 600) {
        if (worker) {
            plat_log("frame history: %llu us a frame (%llu of it cache invalidate) (on the game core, %u skipped)",
                     sHistoryNs / 1000 / 600, sHistoryInvalidateNs / 1000 / 600, sHistorySkipped);
            sHistorySkipped = 0;
        } else {
            plat_log("frame history: %llu us a frame (%llu of it cache invalidate)", sHistoryNs / 1000 / 600,
                     sHistoryInvalidateNs / 1000 / 600);
        }
        sHistoryInvalidateNs = 0;
        sHistorySampled = 0;
        sHistoryNs = 0;
    }
}

/* The worker's sample of sHistoryJob (game core). */
static void history_job_run(void) {
    const HistoryJob job = sHistoryJob;
    const int step = job.rows >= 2 * TOP_WIDTH ? 4 : 2, slot = sHistoryNext;
    unsigned long long start = plat_time_ns();
    u16 *out = sHistory + slot * HISTORY_PIXELS;
    int *frame, same;
    sHistoryFrame[slot] = -1; // Until it holds the picture
    svcInvalidateProcessDataCache(CUR_PROCESS_HANDLE, (u32) job.buffer, job.rows * TOP_HEIGHT * job.bpp);
    sHistoryInvalidateNs += plat_time_ns() - start;
    history_read(job.buffer, job.bpp, step, out);
    // A newer frame queued into the buffer while it was read may have overwritten part of it: dropped.
    LightLock_Lock(&sHistoryLock);
    frame = history_buffer_frame(job.buffer, 0);
    same = frame != NULL && *frame == job.frame;
    LightLock_Unlock(&sHistoryLock);
    if (!same) {
        sHistorySkipped++;
        return;
    }
    history_test(job.frame, out);
    sHistoryFrame[slot] = job.frame;
    sHistoryNext = (slot + 1) % sHistorySlots;
    flash_watch();
    history_count_time(start, 1);
}

static void history_worker(void *arg) {
    (void) arg;
    for (;;) {
        LightEvent_Wait(&sHistoryEvent);
        history_job_run();
        __atomic_store_n(&sHistoryBusy, 0, __ATOMIC_RELEASE);
    }
}

/* Backend thread, with sRecentScreen found for this frame: hands the frame before's picture to the worker. */
static void history_hand_off(void) {
    const int previous = sFrameCount - 2; // The frame before this one (sFrameCount already counts this one)
    int i, rows, bpp;
    if (sHistoryWorker == 0) {
        LightEvent_Init(&sHistoryEvent, RESET_ONESHOT);
        sHistoryWorker = threadCreate(history_worker, NULL, 16 * 1024, 0x3D, 0, true) != NULL ? 1 : -1;
        plat_log("frame history: worker on the game core %s", sHistoryWorker > 0 ? "started" : "not started");
    }
    if (__atomic_load_n(&sHistoryBusy, __ATOMIC_ACQUIRE)) {
        sHistorySkipped++; // (Its slot isn't written, so the flash watch doesn't compare across the gap.)
        return;
    }
    for (i = 0; i < 6; i++) {
        if (sHistoryBuf[i].frame == previous && previous >= 0 && sHistoryBuf[i].buffer != sRecentScreen) {
            break;
        }
    }
    if (i == 6) {
        return; // Not seen (the first frames, or a buffer the history doesn't know)
    }
    rows = sHistoryBuf[i].rows;
    bpp = sHistoryBuf[i].bpp;
    if (rows == 0 || bpp == 0 || rows / (rows >= 2 * TOP_WIDTH ? 4 : 2) < HISTORY_W || in_vram(sHistoryBuf[i].buffer)) {
        return;
    }
    sHistoryJob.buffer = sHistoryBuf[i].buffer;
    sHistoryJob.rows = rows;
    sHistoryJob.bpp = bpp;
    sHistoryJob.frame = previous;
    __atomic_store_n(&sHistoryBusy, 1, __ATOMIC_RELEASE);
    LightEvent_Signal(&sHistoryEvent);
}

/* Called with sRecentScreen found for this frame, before its picture is copied in. */
static void history_sample(void) {
    const int rows = sRecentScreenRows, bpp = sRecentScreenBpp, step = rows >= 2 * TOP_WIDTH ? 4 : 2;
    const u8 *src = sRecentScreen;
    unsigned long long start;
    int *frame;
    u16 *out;

    if (sHistoryOn < 0) {
        history_start();
    }
    if (sHistorySlots != 0 && plat_switch("DKR_PROF_LEAN", 0)) {
        return; // v33: the switch bench's lean profiling (port_profile.c), as in a player's build
    }
    if (sHistorySlots == 0 || sRecentFrozen) {
        return;
    }
    if (sHistoryWorker >= 0 && history_use_worker()) {
        history_hand_off();
        return;
    }
    history_wait_idle(); // (The switch bench may have just turned the worker off.)
    if (src == NULL || rows == 0 || rows / step < HISTORY_W || in_vram(src)) {
        return; // In VRAM it is too slow to read from the CPU (not used for the top screen).
    }
    frame = history_buffer_frame(src, 0);
    if (frame == NULL || *frame < 0 || sFrameCount - 1 - *frame > 6) {
        // Nothing drawn into it yet, or not for a long time: a buffer back in use after frames went to others (our
        // three and libctru's two take turns as the third buffer comes and goes), whose picture isn't a recent one.
        return;
    }
    start = plat_time_ns();
    // A system call, not a request to the GSP service (which costs a round trip to another process).
    svcInvalidateProcessDataCache(CUR_PROCESS_HANDLE, (u32) src, rows * TOP_HEIGHT * bpp);
    sHistoryInvalidateNs += plat_time_ns() - start;
    out = sHistory + sHistoryNext * HISTORY_PIXELS;
    history_read(src, bpp, step, out);
    history_test(*frame, out);
    sHistoryFrame[sHistoryNext] = *frame;
    sHistoryNext = (sHistoryNext + 1) % sHistorySlots;
    flash_watch();
    history_count_time(start, 0);
}

/* Called once this frame's picture has been queued for sRecentScreen. */
static void history_note_copy(void) {
    int *frame;
    if (sHistorySlots == 0 || sRecentScreen == NULL) {
        return;
    }
    LightLock_Lock(&sHistoryLock); // (The worker looks buffers up too.)
    frame = history_buffer_frame(sRecentScreen, 1);
    *frame = sFrameCount - 1; // The frame just ended (sFrameCount already counts it).
    for (int i = 0; i < 6; i++) {
        if (&sHistoryBuf[i].frame == frame) {
            sHistoryBuf[i].rows = sRecentScreenRows;
            sHistoryBuf[i].bpp = sRecentScreenBpp;
        }
    }
    LightLock_Unlock(&sHistoryLock);
}

static inline int history_luma(u16 c) {
    return (((c >> 11) << 3) + ((c >> 5) & 0x3F) * 8 + ((c & 0x1F) << 3)) >> 2; // 0..255
}

/*
 * How much picture b looks like a flash between a and c, the frames `gap` before and after it: the pixels clearly
 * different from both, while those two agree. A camera turning or a picture fading changes b about half as much as
 * it changes the two, so it scores little; a scene change scores nothing.
 */
static int history_flash_pixels(const u16 *a, const u16 *b, const u16 *c) {
    int i, count = 0;
    for (i = 0; i < HISTORY_PIXELS; i++) {
        int la = history_luma(a[i]), lb = history_luma(b[i]), lc = history_luma(c[i]);
        int da = abs(lb - la), dc = abs(lb - lc), d = da < dc ? da : dc;
        if (d - abs(la - lc) > 40) {
            count++;
        }
    }
    return count;
}

/*
 * The flash watch (Old 3DS tunnel dropout, #306): as each picture comes in, the one FLASH_LAG pictures back is
 * scored against those 1 and 2 before and after it (when they are all the frames after one another), on one pixel
 * in sixteen (v45's one in four and gap 4 cost the Old 3DS's system core some 5 ms a frame). A score over FLASH_SHARE of the pixels counts as a flash; a run of flashed pictures counts once
 * (PLAT_COUNTER_FLASHES, the switch bench's flashes column) and is logged. DKR_FLASH_WATCH=0 turns it off.
 */
#define FLASH_LAG 4
#define FLASH_SHARE 20 // per cent (#306's tunnel: 32%; 8% caught some 25 a race of other things in v45)
static int sFlashWatch = -1, sFlashRun;

static int flash_pixels_sparse(const u16 *a, const u16 *b, const u16 *c) {
    int x, y, count = 0;
    for (x = 0; x < HISTORY_W; x += 4) {
        for (y = 0; y < HISTORY_H; y += 4) {
            int i = x * HISTORY_H + y;
            int la = history_luma(a[i]), lb = history_luma(b[i]), lc = history_luma(c[i]);
            int da = abs(lb - la), dc = abs(lb - lc), d = da < dc ? da : dc;
            if (d - abs(la - lc) > 40) {
                count++;
            }
        }
    }
    return count;
}

static void flash_watch(void) {
    static const int gaps[2] = { 1, 2 };
    const int sampled = (HISTORY_W / 4) * (HISTORY_H / 4);
    int mid, g, best = 0, newest;
    if (sFlashWatch < 0) {
        sFlashWatch = plat_switch("DKR_FLASH_WATCH", 1) != 0;
    }
    if (!sFlashWatch || sHistorySlots < 2 * FLASH_LAG + 1) {
        return;
    }
    newest = (sHistoryNext + sHistorySlots - 1) % sHistorySlots;
    mid = (newest + sHistorySlots - FLASH_LAG) % sHistorySlots;
    for (g = 0; g < 2; g++) {
        int a = (mid + sHistorySlots - gaps[g]) % sHistorySlots, c = (mid + gaps[g]) % sHistorySlots, sc;
        if (sHistoryFrame[a] < 0 || sHistoryFrame[c] < 0 || sHistoryFrame[mid] < 0 ||
            sHistoryFrame[mid] - sHistoryFrame[a] != gaps[g] || sHistoryFrame[c] - sHistoryFrame[mid] != gaps[g]) {
            continue;
        }
        sc = flash_pixels_sparse(sHistory + a * HISTORY_PIXELS, sHistory + mid * HISTORY_PIXELS,
                                 sHistory + c * HISTORY_PIXELS);
        if (sc > best) {
            best = sc;
        }
    }
    if (best * 100 > sampled * FLASH_SHARE) {
        if (!sFlashRun) {
            gPlatCounters[PLAT_COUNTER_FLASHES]++;
            plat_log("picture flash: frame %d, %d%% of the picture unlike the frames around it", sHistoryFrame[mid],
                     best * 100 / sampled);
        }
        sFlashRun = 1;
    } else {
        sFlashRun = 0;
    }
}

/*
 * Scores every frame of the history (oldest first in order[]): its flash pixels against the frames 1, 2, 4 and 8
 * before and after it, whichever is most, so a glitch lasting a few frames is found too. Frames that aren't each the
 * next one drawn (a gap in the history) are compared all the same.
 */
static void history_score(int *order, int count, int *score, int *gapOf) {
    static const int gaps[4] = { 1, 2, 4, 8 };
    int i, g;
    for (i = 0; i < count; i++) {
        score[i] = 0;
        gapOf[i] = 1;
        for (g = 0; g < 4; g++) {
            int k = gaps[g], s;
            if (i - k < 0 || i + k >= count) {
                break;
            }
            s = history_flash_pixels(sHistory + order[i - k] * HISTORY_PIXELS, sHistory + order[i] * HISTORY_PIXELS,
                                     sHistory + order[i + k] * HISTORY_PIXELS);
            if (s > score[i]) {
                score[i] = s;
                gapOf[i] = k;
            }
        }
    }
}

/* Scores the history, puts each frame's score in the list of recent frames, and saves the frames that look most
 * like a flash with those they were compared with: diff_NNNNN_flash.bin, a header (the letters DKRH, width, height,
 * pictures) then for each picture its frame number and RGB565 pixels, three for each flash (before, it, after). */
static void history_save(int snapshotFrame) {
    static int order[HISTORY_FRAMES], score[HISTORY_FRAMES], gapOf[HISTORY_FRAMES];
    int pick[HISTORY_PICKS], picks = 0, count = 0, i, k;
    unsigned long long start = plat_time_ns();
    char path[256];
    u32 *file;

    if (sHistorySlots == 0) {
        return;
    }
    history_wait_idle(); // (A sample the worker is writing would be half the picture.)
    for (i = 0; i < sHistorySlots; i++) {
        int slot = (sHistoryNext + i) % sHistorySlots;
        if (sHistoryFrame[slot] >= 0) {
            order[count++] = slot;
        }
    }
    history_score(order, count, score, gapOf);
    for (i = 0; i < count; i++) {
        for (k = 0; k < TIMING_FRAMES; k++) {
            if (sTiming[k].frame == sHistoryFrame[order[i]]) {
                sTiming[k].flash = score[i];
            }
        }
    }
    // The highest scores, at least 8 frames apart (one flash is one pick).
    while (picks < HISTORY_PICKS) {
        int best = -1;
        for (i = 0; i < count; i++) {
            int near = 0;
            for (k = 0; k < picks; k++) {
                near |= abs(i - pick[k]) < 8;
            }
            if (!near && score[i] > 0 && (best < 0 || score[i] > score[best])) {
                best = i;
            }
        }
        if (best < 0) {
            break;
        }
        pick[picks++] = best;
    }
    plat_log("frame history: %d frames (%d to %d), scored in %llu ms; most like a flash:", count,
             count > 0 ? sHistoryFrame[order[0]] : -1, count > 0 ? sHistoryFrame[order[count - 1]] : -1,
             (plat_time_ns() - start) / 1000000ULL);
    for (k = 0; k < picks; k++) {
        i = pick[k];
        plat_log("  frame %d: %d of %d pixels, against frames %d and %d", sHistoryFrame[order[i]], score[i],
                 HISTORY_PIXELS, sHistoryFrame[order[i - gapOf[i]]], sHistoryFrame[order[i + gapOf[i]]]);
    }
    if (picks == 0) {
        plat_log("  none");
        return;
    }
    file = malloc(16 + (size_t) picks * 3 * (4 + HISTORY_PIXELS * 2));
    if (file == NULL) {
        plat_log("frame history: no memory to save it");
        return;
    }
    file[0] = 0x48524B44; // "DKRH"
    file[1] = HISTORY_W;
    file[2] = HISTORY_H;
    file[3] = picks * 3;
    {
        u8 *p = (u8 *) (file + 4);
        for (k = 0; k < picks; k++) {
            int j, at[3] = { pick[k] - gapOf[pick[k]], pick[k], pick[k] + gapOf[pick[k]] };
            for (j = 0; j < 3; j++) {
                u32 frameNumber = (u32) sHistoryFrame[order[at[j]]];
                const u16 *picture = sHistory + order[at[j]] * HISTORY_PIXELS;
                u16 *upright = (u16 *) (p + 4);
                int x, y;
                memcpy(p, &frameNumber, 4);
                for (x = 0; x < HISTORY_W; x++) {
                    for (y = 0; y < HISTORY_H; y++) {
                        upright[(HISTORY_H - 1 - y) * HISTORY_W + x] = picture[x * HISTORY_H + y];
                    }
                }
                p += 4 + HISTORY_PIXELS * 2;
            }
        }
    }
    plat_snprintf(path, sizeof(path), "%s/diff_%05d_flash.bin", plat_data_dir(), snapshotFrame);
    plat_save_file_later(path, file, 16 + picks * 3 * (4 + HISTORY_PIXELS * 2)); /* Frees file. */
}

/* Saves the recent frames most likely to show a line as diff_NNNNN_recentK.bin (width, height, then BGR8), and
 * logs every frame's score. Called once the GPU has finished the snapshot frame, so the ring is idle. */
PLAT_COLD static void save_recent_frames(int snapshotFrame) {
    int score[RECENT_SLOTS], where[RECENT_SLOTS], i, k;
    char path[256];

    history_save(snapshotFrame);
    log_timing();
    for (i = 0; i < sRecentCount; i++) {
        score[i] = -1;
        if (sRecentFrame[i] >= 0) {
            int eyeRows = sRecentRows[i] / sRecentEyes[i];
            GSPGPU_InvalidateDataCache(sRecent[i], sRecentRows[i] * TOP_HEIGHT * sRecentBpp[i]);
            score[i] = line_score(sRecent[i], sRecentRows[i], sRecentBpp[i], 0, 1, sRecentEyes[i], &where[i]);
            // Columns are counted in the 400-pixel screen, whatever the render width.
            plat_log("recent frame %d: line score %d at %scolumn %d", sRecentFrame[i], score[i],
                     sRecentEyes[i] == 1 || where[i] < 0 ? "" : (where[i] < eyeRows ? "left eye, " : "right eye, "),
                     where[i] < 0 ? -1 : (where[i] % eyeRows) * TOP_WIDTH / eyeRows);
        }
    }
    for (k = 0; k < RECENT_KEEP; k++) {
        int pick = -1;
        for (i = 0; i < sRecentCount; i++) {
            if (score[i] >= 0 && (pick < 0 || score[i] > score[pick])) {
                pick = i;
            }
        }
        if (pick >= 0) {
            u32 header[2] = { TOP_HEIGHT, (u32) sRecentRows[pick] };
            u32 pixels = sRecentRows[pick] * TOP_HEIGHT, bytes = pixels * 3, p;
            u8 *file = malloc(8 + bytes);
            score[pick] = -1;
            if (file != NULL) {
                memcpy(file, header, 8);
                if (sRecentBpp[pick] == 3) {
                    memcpy(file + 8, sRecent[pick], bytes);
                } else {
                    // 16-bit buffers: saved as BGR8 all the same.
                    for (p = 0; p < pixels; p++) {
                        int c = sRecent[pick][p * 2] | (sRecent[pick][p * 2 + 1] << 8);
                        file[8 + p * 3] = (c & 0x1F) << 3;
                        file[8 + p * 3 + 1] = ((c >> 5) & 0x3F) << 2;
                        file[8 + p * 3 + 2] = (c >> 11) << 3;
                    }
                }
                plat_snprintf(path, sizeof(path), "%s/diff_%05d_recent%d.bin", plat_data_dir(), snapshotFrame, k + 1);
                plat_save_file_later(path, file, 8 + bytes); /* Frees file. */
                plat_log("kept recent frame %d as recent%d", sRecentFrame[pick], k + 1);
            }
        }
    }
}

void gfxb_capture_frame(const char *path) {
    snprintf(sCapturePath, sizeof(sCapturePath), "%s", path);
}

static void capture_pending_frame(void) {
    // The framebuffer is rotated (240 wide, 400 tall, times the render scale). It is copied at full resolution; the
    // comparison tool downsamples anti-aliased captures itself. 2x anti-aliasing (doubled one way only) is halved
    // here, which the tool doesn't expect.
    const int halve = sRenderScale == 2 && sScaleX == 1;
    const u32 w = TOP_HEIGHT * (halve ? 1 : sRenderScale), h = TOP_WIDTH * sScaleX;
    u32 *pixels;
    FILE *file;

    if (sCapturePath[0] == '\0') {
        return;
    }
    pixels = linearAlloc(w * h * 4);
    if (pixels != NULL) {
        gpu_flush(pixels, w * h * 4);
        C3D_SyncDisplayTransfer((u32 *) sTarget->frameBuf.colorBuf,
                                GX_BUFFER_DIM(TOP_HEIGHT * sRenderScale, TOP_WIDTH * sScaleX), pixels,
                                GX_BUFFER_DIM(w, h),
                                GX_TRANSFER_FLIP_VERT(0) | GX_TRANSFER_OUT_TILED(0) | GX_TRANSFER_RAW_COPY(0) |
                                    GX_TRANSFER_IN_FORMAT(GX_TRANSFER_FMT_RGBA8) |
                                    GX_TRANSFER_OUT_FORMAT(GX_TRANSFER_FMT_RGBA8) |
                                    GX_TRANSFER_SCALING(halve ? GX_TRANSFER_SCALE_X : GX_TRANSFER_SCALE_NO));
        GSPGPU_InvalidateDataCache(pixels, w * h * 4);
        file = fopen(sCapturePath, "wb");
        if (file != NULL) {
            fwrite(&w, 4, 1, file);
            fwrite(&h, 4, 1, file);
            fwrite(pixels, 4, w * h, file);
            fclose(file);
        }
        linearFree(pixels);
    }
    sCapturePath[0] = '\0';
}

static void draw_clear_rect(const short rect[4], u32 rgba, int depthOnly);

static int sLogFrame = -2; // Frame whose draws are logged (DKR_LOG_DRAWS, or a snapshot)
static int sSnapshotFrame = -1;

/*
 * Snapshots also check that the textures the frame used still hold the same data once the GPU has drawn it (they are
 * checked when drawn too), and save the frame's GPU command list, to see exactly what the GPU was told.
 */
#define MAX_CHECKED_TEXTURES 512
static struct {
    const C3DTexture *tex;
    const void *data;
    u32 *copy; // What the memory held when the texture was drawn
} sChecked[MAX_CHECKED_TEXTURES];
static int sNumChecked;
static int sSnapshotPending;

static u32 texture_words(const C3DTexture *t) {
    return t->tex.size / 4;
}

/* Makes the CPU see the memory the GPU reads (flushing first, so nothing the CPU wrote is thrown away). */
static void sync_from_memory(const void *data, u32 size) {
    GSPGPU_FlushDataCache(data, size);
    GSPGPU_InvalidateDataCache(data, size);
}

PLAT_COLD static void remember_texture(const C3DTexture *t) {
    u32 size = texture_words(t) * 4;
    u32 *copy;
    int i;
    for (i = 0; i < sNumChecked; i++) {
        if (sChecked[i].tex == t) {
            return;
        }
    }
    if (sNumChecked == MAX_CHECKED_TEXTURES || (copy = malloc(size)) == NULL) {
        return;
    }
    sync_from_memory(t->tex.data, size);
    memcpy(copy, t->tex.data, size);
    sChecked[sNumChecked].tex = t;
    sChecked[sNumChecked].data = t->tex.data;
    sChecked[sNumChecked].copy = copy;
    sNumChecked++;
}

static void save_words(const char *what, int index, const void *data, u32 words) {
    char path[256];
    FILE *f;
    plat_snprintf(path, sizeof(path), "%s/diff_%05d_tex%d_%s.bin", plat_data_dir(), sSnapshotFrame, index, what);
    f = fopen(path, "wb");
    if (f != NULL) {
        fwrite(data, 4, words, f);
        fclose(f);
    }
}

/* Once the GPU has finished the snapshot frame, and before any texture is deleted. */
PLAT_COLD static void check_textures_after_frame(void) {
    int i, j, changed = 0;
    for (i = 0; i < sNumChecked; i++) {
        const C3DTexture *t = sChecked[i].tex;
        const u32 *now = (const u32 *) sChecked[i].data;
        u32 n = texture_words(t), k, wrong = 0, first = 0;
        u32 values[4] = { 0 }, counts[4] = { 0 };
        sync_from_memory(now, n * 4);
        for (k = 0; k < n; k++) {
            if (now[k] != sChecked[i].copy[k]) {
                if (wrong++ == 0) {
                    first = k;
                }
                // The most common new values say what overwrote it.
                for (j = 0; j < 4; j++) {
                    if (counts[j] == 0 || values[j] == now[k]) {
                        values[j] = now[k];
                        counts[j]++;
                        break;
                    }
                }
            }
        }
        if (wrong > 0 || t->tex.data != sChecked[i].data) {
            plat_log("after the GPU: texture %d at %p (%dx%d, now at %p): %lu of %lu words changed from word %lu; new "
                     "values %08lX x%lu, %08lX x%lu, %08lX x%lu, %08lX x%lu",
                     i, sChecked[i].data, t->tex.width, t->tex.height, t->tex.data, (unsigned long) wrong,
                     (unsigned long) n, (unsigned long) first, (unsigned long) values[0], (unsigned long) counts[0],
                     (unsigned long) values[1], (unsigned long) counts[1], (unsigned long) values[2],
                     (unsigned long) counts[2], (unsigned long) values[3], (unsigned long) counts[3]);
            if (changed < 4) {
                save_words("drawn", i, sChecked[i].copy, n);
                save_words("after", i, now, n);
            }
            changed++;
        }
        free(sChecked[i].copy);
    }
    plat_log("after the GPU: %d of %d textures changed", changed, sNumChecked);
    sNumChecked = 0;
}

/* Where the other buffers in GPU memory are, to see what lies next to a texture that changed. */
PLAT_COLD static void log_buffers(void) {
    u16 w, h;
    u8 *top0, *top1, *bottom;
    top0 = gfxGetFramebuffer(GFX_TOP, GFX_LEFT, &w, &h);
    plat_log("buffers: command list %p (%lu bytes), vertices %p (%lu bytes), white texture %p, colour %p, depth %p",
             (void *) gpuCmdBuf, (unsigned long) gpuCmdBufSize * 4, (void *) sVbo,
             (unsigned long) VBO_BYTES, sWhiteTex.data, sTarget->frameBuf.colorBuf,
             sTarget->frameBuf.depthBuf);
    top1 = gfxGetFramebuffer(GFX_TOP, GFX_RIGHT, &w, &h);
    bottom = gfxGetFramebuffer(GFX_BOTTOM, GFX_LEFT, &w, &h);
    plat_log("buffers: top screen %p / %p (%ux%u), bottom screen %p, linear heap %p (%lu bytes), %lu free, %lu KB "
             "of VRAM free",
             (void *) top0, (void *) top1, w, h, (void *) bottom, (void *) (uintptr_t) __ctru_linear_heap,
             (unsigned long) __ctru_linear_heap_size, (unsigned long) linearSpaceFree(),
             (unsigned long) (vramSpaceFree() / 1024));
}

PLAT_COLD static void save_command_list(void) {
    char path[256];
    FILE *f;
    plat_snprintf(path, sizeof(path), "%s/diff_%05d_cmd.bin", plat_data_dir(), sSnapshotFrame);
    f = fopen(path, "wb");
    if (f != NULL) {
        fwrite(gpuCmdBuf, 4, gpuCmdBufOffset, f);
        fclose(f);
    }
    plat_log("command list: %lu words at %p saved to %s", (unsigned long) gpuCmdBufOffset, (void *) gpuCmdBuf,
             f != NULL ? path : "nowhere (could not open the file)");
}

/*
 * For a GPU hang. Each draw of a frame is noted in a few words, always: if the GPU then stops responding, the frame it
 * is stuck on is still the last one drawn, and gpu_hang.txt lists its draws next to the GPU's command queue, which
 * shows the command list the GPU was working on. gpu_hang_cmd.bin holds the frame's whole command list.
 */
typedef struct HangDraw {
    u32 cmdStart, cmdEnd; // Word offsets of the draw's commands in the frame's command list
    /* The draw's settings (a GfxDrawState) up to its textures: one block copy a draw, instead of picking the fields
     * the report prints out one by one (hang_draw_start is on the per-draw path). */
    u8 state[offsetof(GfxDrawState, textures)];
    u16 triangles;
    const C3D_Tex *tex[2];
} HangDraw;
#define HANG_DRAWS 1024
static int sHangSaved;

/*
 * The CPU and the GPU work on different frames at the same time (roadmap item P3). The renderer used to wait for the
 * GPU to finish the last frame before building the next one, because there was one vertex buffer and one command
 * list, so a frame cost the renderer's time plus the GPU's. Now there are two frame slots: while the GPU draws the
 * frame in one, the renderer builds the next in the other, and only waits for the GPU when it hands that frame over
 * (gfxb_end_frame). Nothing of a frame reaches the GPU before then: the command list splits that let the GPU finish
 * before a blended draw (drain_before_draw) are kept as parts and queued with the rest.
 * Everything a slot holds lives in linear memory (FCRAM), which the GPU reads directly; VRAM only holds the render
 * target. Textures freed while a frame is built are deleted once the GPU has drawn that frame.
 * DKR_OVERLAP=0 waits for the GPU before building each frame, as before (still alternating the slots).
 */
#define MAX_LIST_PARTS 26 // With the rest of the list, the display transfer and a clear, under citro3d's 32 entries
typedef struct FrameSlot {
    u8 *vbo;             // VBO_BYTES of vertices
    u16 *ibo;            // IBO_BYTES of vertex indices
    u32 *cmd;            // The command list, sCmdWords long
    u32 *partAddr[MAX_LIST_PARTS];
    u32 partWords[MAX_LIST_PARTS];
    int numParts;        // Parts split off the list, queued before the rest when the frame is handed over
    C3DTexture **frees;  // Textures freed while the frame was built
    int numFrees, freesCapacity;
    HangDraw draws[HANG_DRAWS];
    int numDraws;        // Draws in the frame, which can be more than HANG_DRAWS
    int frame;           // sFrameCount when it was built
    u32 words;           // Command list words used
    u32 *eyeCmd;         // EYE_CMD_WORDS: the two eyes' short command lists of a stereo frame made once
    void **meshFrees;    // Meshes freed while the frame was built (gfxb_mesh_free)
    int numMeshFrees, meshFreesCapacity;
    u32 kitFence;        // P77: the highest walk frame whose kart kit draws went into this frame (gfxb_kit_fence_call)
    int adaptAa;         // Adaptive anti-aliasing: 0 not in use, 1 drawn anti-aliased, 2 at the low resolution
} FrameSlot;
static FrameSlot sSlots[2];
static int sNumSlots = 1; // 2 unless the second slot didn't fit
static int sRec;          // The slot being built
static int sOnGpu = -1;   // The slot last handed to the GPU
static u32 sCmdWords;
static int sOverlap;      // This frame is built while the GPU draws the last one

bool C3Di_SplitFrame(u32 **pBuf, u32 *pSize);

static u32 cmd_position(void) {
    return (u32) (gpuCmdBuf + gpuCmdBufOffset - sSlots[sRec].cmd);
}

/* Two frame slots, each with a vertex buffer and a command list as large as citro3d's own. */
PLAT_COLD static void alloc_frame_slots(void) {
    gxCmdQueue_s *queue = &__C3D_Context.gxQueue;
    gxCmdEntry_s *entries;
    int i;
    sCmdWords = __C3D_Context.cmdBufSize;
    for (i = 0; i < 2; i++) {
        sSlots[i].vbo = linearAlloc(VBO_BYTES);
        sSlots[i].ibo = linearAlloc(IBO_BYTES);
        sSlots[i].cmd = linearAlloc(sCmdWords * 4);
        sSlots[i].eyeCmd = linearAlloc(EYE_CMD_WORDS * 4);
        if (sSlots[i].vbo == NULL || sSlots[i].ibo == NULL || sSlots[i].cmd == NULL) {
            if (sSlots[i].vbo != NULL) {
                linearFree(sSlots[i].vbo);
            }
            if (sSlots[i].ibo != NULL) {
                linearFree(sSlots[i].ibo);
            }
            if (sSlots[i].cmd != NULL) {
                linearFree(sSlots[i].cmd);
            }
            sSlots[i].vbo = NULL;
            sSlots[i].ibo = NULL;
            sSlots[i].cmd = NULL;
            break;
        }
    }
    // The queue is empty and stopped this early. Without the longer one, 3D stays off (apply_screen_mode).
    entries = malloc(GX_QUEUE_ENTRIES * sizeof(gxCmdEntry_s));
    if (entries != NULL) {
        free(queue->entries);
        queue->entries = entries;
        queue->maxEntries = GX_QUEUE_ENTRIES;
    }
    sNumSlots = i > 0 ? i : 1; // None can't happen this early, and nothing could be drawn.
    plat_log("frame slots: %d, each %lu KB of vertices and %lu KB of commands in linear memory, %lu KB left",
             sNumSlots, (unsigned long) (VBO_BYTES / 1024),
             (unsigned long) (sCmdWords * 4 / 1024), (unsigned long) (linearSpaceFree() / 1024));
    sVbo = sSlots[0].vbo;
    sIbo = sSlots[0].ibo;
    if (plat_switch("DKR_RECENT_FRAMES", 0)) {
        allocate_recent_frames();
    }
}

/* Ends the part of the command list so far, which the GPU then finishes before it starts on the rest. */
static void split_command_list(void) {
    FrameSlot *slot = &sSlots[sRec];
    u32 *addr, words;
    if (slot->numParts < MAX_LIST_PARTS && C3Di_SplitFrame(&addr, &words)) {
        if (sJoinReserve != 0 && slot->numParts == 0) {
            // DKR_ONCE_JOIN: a frame split in mid-list is not joined; its first part starts after the words kept
            addr += sJoinReserve;
            words -= sJoinReserve;
            sJoinReserve = 0;
            sJoinStats.split++;
        }
        slot->partAddr[slot->numParts] = addr;
        slot->partWords[slot->numParts] = words;
        slot->numParts++;
    }
}

/*
 * DKR_FE_QUEUE_HELPER (P57 E step 2, see fe_store): C3D_FrameEnd's start of the GPU queue (gxCmdQueueRun: the first
 * jobs written to the GSP's shared memory and, for the first, the request to the GSP service) run by a thread on the
 * game core, so that the system core's renderer goes on at once. libctru's queue may not be waited on, stopped or
 * cleared before it has been started (a clear while it runs is a panic), so those calls are wrapped
 * (-Wl,--wrap=gxCmdQueueWait/Stop/Clear in port/Makefile, DKR_FE_QUEUE_WRAPS) to first wait for the hand-off: up to
 * FE_GRACE_NS for the helper, then the renderer starts the queue itself. Who starts it is decided by one atomic swap
 * (sFeState 1 -> 2), so it is started once. Built only where the wraps are (not in the backend replay).
 */
void __real_gxCmdQueueRun(gxCmdQueue_s *queue);
#if DKR_FE_QUEUE_WRAPS
#define FE_GRACE_NS 3000000LL
bool __real_gxCmdQueueWait(gxCmdQueue_s *queue, s64 timeout);
void __real_gxCmdQueueStop(gxCmdQueue_s *queue);
void __real_gxCmdQueueClear(gxCmdQueue_s *queue);
static volatile int sFeState; // 0 nothing handed over, 1 handed over, 2 being started
static gxCmdQueue_s *volatile sFeQueue;
static LightEvent sFeGo, sFeDone;
static int sFeHelperUp, sFeHelperPrio; // 1 running (at sFeHelperPrio), -1 couldn't be started
static Thread sFeThread;
static int sFeHandOff;                 // Set around C3D_FrameEnd: its queue start may be handed over

static void fe_helper(void *arg) {
    (void) arg;
    for (;;) {
        LightEvent_Wait(&sFeGo);
        if (__sync_bool_compare_and_swap(&sFeState, 1, 2)) {
            __real_gxCmdQueueRun(sFeQueue);
            sFeByHelper++;
            __atomic_store_n(&sFeState, 0, __ATOMIC_RELEASE);
            LightEvent_Signal(&sFeDone);
        }
    }
}

/* Before anything else touches the queue: it has been started (by the helper, or here after FE_GRACE_NS). */
static void fe_queue_sync(void) {
    unsigned long long start;
    if (__atomic_load_n(&sFeState, __ATOMIC_ACQUIRE) == 0) {
        return;
    }
    start = plat_time_ns();
    while (__atomic_load_n(&sFeState, __ATOMIC_ACQUIRE) == 1 && plat_time_ns() - start < (unsigned long long) FE_GRACE_NS) {
        LightEvent_WaitTimeout(&sFeDone, 500000);
    }
    if (__sync_bool_compare_and_swap(&sFeState, 1, 2)) {
        __real_gxCmdQueueRun(sFeQueue); // The helper is late: started here, as without it
        sFeBySelf++;
        __atomic_store_n(&sFeState, 0, __ATOMIC_RELEASE);
        return;
    }
    while (__atomic_load_n(&sFeState, __ATOMIC_ACQUIRE) != 0) {
        LightEvent_WaitTimeout(&sFeDone, 500000); // The helper is starting it now
    }
}

/* From __wrap_gxCmdQueueRun (gpu_cuts.inc): TRUE when the start was handed to the helper. */
static int fe_take_run(gxCmdQueue_s *queue) {
    if (!sFeHandOff || !sFeHelper) {
        fe_queue_sync(); // (Nothing should start a queue while one waits for the helper, but never twice.)
        return 0;
    }
    if (sFeHelperUp == 0) {
        LightEvent_Init(&sFeGo, RESET_ONESHOT);
        LightEvent_Init(&sFeDone, RESET_ONESHOT);
        sFeHelperPrio = sFeHelper == 1 ? 0x1A : 0x3E;
        sFeThread = threadCreate(fe_helper, NULL, 8 * 1024, sFeHelperPrio, 0, true);
        sFeHelperUp = sFeThread != NULL ? 1 : -1;
        plat_log("frame end: GPU queue start helper on the game core %s (priority 0x%X)",
                 sFeHelperUp > 0 ? "started" : "NOT started", sFeHelperPrio);
    } else if (sFeHelperUp > 0 && sFeHelperPrio != (sFeHelper == 1 ? 0x1A : 0x3E)) {
        // The switch bench moved it to the other setting: its priority follows.
        sFeHelperPrio = sFeHelper == 1 ? 0x1A : 0x3E;
        svcSetThreadPriority(threadGetHandle(sFeThread), sFeHelperPrio);
        plat_log("frame end: GPU queue start helper now at priority 0x%X", sFeHelperPrio);
    }
    if (sFeHelperUp <= 0) {
        return 0;
    }
    sFeQueue = queue;
    __atomic_store_n(&sFeState, 1, __ATOMIC_RELEASE);
    sFeHanded++;
    LightEvent_Signal(&sFeGo);
    return 1;
}

__attribute__((used)) bool __wrap_gxCmdQueueWait(gxCmdQueue_s *queue, s64 timeout) {
    fe_queue_sync();
    return __real_gxCmdQueueWait(queue, timeout);
}

__attribute__((used)) void __wrap_gxCmdQueueStop(gxCmdQueue_s *queue) {
    fe_queue_sync();
    __real_gxCmdQueueStop(queue);
}

__attribute__((used)) void __wrap_gxCmdQueueClear(gxCmdQueue_s *queue) {
    fe_queue_sync();
    if (sFeHelper && sFeQueueCheck != 0 && queue->numEntries > 0) {
        // DKR_FE_QUEUE_CHECK: every job the queue held was done before it is cleared (2: broken on purpose, K6).
        sFeClears++;
        sFeClearsWrong += gfx_fc_clear_wrong(queue->lastEntry, queue->numEntries, sFeQueueCheck == 2);
    }
    __real_gxCmdQueueClear(queue);
}
#else
static inline void fe_queue_sync(void) {
}
static inline int fe_take_run(gxCmdQueue_s *queue) {
    (void) queue;
    return 0;
}
#endif

#include "gpu_cuts.inc"

/******************************** Stereo ********************************/

/*
 * Stereo 3D (roadmap item G5), the way the SM64 3DS port does it: each eye has its own render target (sTarget for the
 * left, sTargetRight for the right), and every draw is sent twice, once to each, with the shader's eye offset
 * (shader.v.pica) set for that eye in between. citro3d copies both targets to their framebuffers at the end of the
 * frame. Everything is transformed on the CPU, so both draws read the same vertices. The GPU draws everything twice:
 * anti-aliasing and the 800 pixel mode are off while 3D is on. Flat draws (HUD, text, menus) sit at the depth of the
 * screen (to_screen_flat).
 */

/* Writes the shader's eye offset to the command list: the vertex moves across by mul * w + add (in clip space). */
static void write_eye(float mul, float add) {
    C3D_FVec v;
    if (sEyeUniform < 0) {
        return;
    }
    v.x = mul;
    v.y = add;
    v.z = 0.0f;
    v.w = 0.0f;
    GPUCMD_AddWrite(GPUREG_VSH_FLOATUNIFORM_CONFIG, 0x80000000u | (u32) sEyeUniform);
    GPUCMD_AddWrites(GPUREG_VSH_FLOATUNIFORM_DATA, (u32 *) v.c, 4);
}

/*
 * Points the GPU at a render target, written straight to the command list as citro3d's C3D_FrameBufBind does (both
 * targets have the same size and formats). citro3d's C3D_SetFrameBuf only works inside one of its frames, and a frame
 * is mostly built before citro3d's begins (while the GPU draws the last one, see wait_for_gpu), so it can't be used
 * here: it left every draw on the left eye's target.
 */
static void bind_target(C3D_RenderTarget *target) {
    const C3D_FrameBuf *fb = &target->frameBuf;
    u32 param[3];
    GPUCMD_AddWrite(GPUREG_FRAMEBUFFER_FLUSH, 1);
    GPUCMD_AddWrite(GPUREG_FRAMEBUFFER_INVALIDATE, 1);
    param[0] = osConvertVirtToPhys(fb->depthBuf) >> 3;
    param[1] = osConvertVirtToPhys(fb->colorBuf) >> 3;
    param[2] = 0x01000000 | (((u32) (fb->height - 1) & 0xFFF) << 12) | (fb->width & 0xFFF);
    GPUCMD_AddIncrementalWrites(GPUREG_DEPTHBUFFER_LOC, param, 3);
    GPUCMD_AddWrite(GPUREG_RENDERBUF_DIM, param[2]);
}

/*
 * The rest of what C3D_FrameBufBind writes: the buffers' formats and which of them are read and written. A stereo
 * frame made once has citro3d's framebuffer flag cleared (the body runs once per eye and must not bind a target), so
 * each eye's list writes these itself rather than rely on an earlier frame (or the HOME menu) having left them so.
 */
static void bind_target_formats(C3D_RenderTarget *target) {
    static const u8 sColorFmtSizes[] = { 2, 1, 0, 0, 0 }; // citro3d's, by GPU_COLORBUF
    const C3D_FrameBuf *fb = &target->frameBuf;
    u32 param[4];
    GPUCMD_AddWrite(GPUREG_DEPTHBUFFER_FORMAT, fb->depthFmt);
    GPUCMD_AddWrite(GPUREG_COLORBUFFER_FORMAT,
                    ((u32) fb->colorFmt < 5 ? sColorFmtSizes[fb->colorFmt] : 0) | ((u32) fb->colorFmt << 16));
    GPUCMD_AddWrite(GPUREG_FRAMEBUFFER_BLOCK32, fb->block32 ? 1 : 0);
    param[0] = param[1] = fb->colorBuf != NULL ? fb->colorMask : 0;
    param[2] = param[3] = fb->depthBuf != NULL ? fb->depthMask : 0;
    GPUCMD_AddIncrementalWrites(GPUREG_COLORBUFFER_READ, param, 4);
}

/* Draws count vertices from vertex on, or the count vertices the indices name, once for each eye (3D). Out of line
 * so that the per-draw path of a frame drawn once (draw_prims) stays short. */
static void __attribute__((noinline)) draw_prims_stereo(int vertex, int count, const u16 *indices) {
    // sEyeSep is positive for the left eye's offset; what is sEyeConv away stays at the depth of the screen.
    bind_target(sTarget);
    write_eye(sEyeSep, -sEyeSep * sEyeConv);
    if (indices != NULL) {
        draw_elements(count, indices); // Raw words in 3D too with DKR_RAW_STEREO (gpu_raw.inc), else citro3d
    } else {
        C3D_DrawArrays(GPU_TRIANGLES, vertex, count);
    }
    bind_target(sTargetRight);
    write_eye(-sEyeSep, sEyeSep * sEyeConv);
    if (indices != NULL) {
        draw_elements(count, indices); // Raw words in 3D too with DKR_RAW_STEREO (gpu_raw.inc), else citro3d
    } else {
        C3D_DrawArrays(GPU_TRIANGLES, vertex, count);
    }
}

/* Draws count vertices from vertex on, or the count vertices the indices name; once, or in 3D once for each eye. */
static inline void draw_prims(int vertex, int count, const u16 *indices) {
    sFrameDraws++;
    if (sStereo && !sOnceFrame) {
        draw_prims_stereo(vertex, count, indices);
    } else if (indices != NULL) {
        draw_elements(count, indices);
    } else {
        C3D_DrawArrays(GPU_TRIANGLES, vertex, count);
    }
}

/*
 * Stereo frames made once (roadmap item P33, DKR_STEREO_ONCE=1): instead of every draw being sent twice, the frame's
 * commands are made once and the GPU runs them twice, the way the F-Zero X 3DS port does it. Each eye gets a short
 * command list of its own that sets its target and eye offset, and the GPU queue gets the left eye's, the frame's,
 * the right eye's and the frame's again. That saves the CPU writing every draw a second time, and the GPU a
 * framebuffer flush and a change of target between every two draws. The frame's commands make no assumption about
 * the settings they start with (see gfxb_start_frame), and command list splits (DKR_GPU_SPLIT) leave it off.
 */
/* An eye's words before the frame's: its target, the target's formats and its offset. */
static void once_eye_words(int right) {
    bind_target(right ? sTargetRight : sTarget);
    bind_target_formats(right ? sTargetRight : sTarget);
    write_eye(right ? -sEyeSep : sEyeSep, right ? sEyeSep * sEyeConv : -sEyeSep * sEyeConv);
}

/*
 * DKR_ONCE_JOIN (G5g, build 11): the stereo frame made once as ONE command list,
 *   [left eye's words][the frame's words][right eye's words][the frame's words, copied][finalize],
 * where stereo_once_lists queues four lists (eye, frame, eye, frame). Why: on the Old 3DS each list after the first
 * waits for the GSP service to pass the GPU's "done" on and take the next request, and that service shares core 1
 * with the renderer and the sound. Bench 35 (run 110): the same picture took the GPU 15.6 ms as one list (3D drawn
 * for each eye) and 25.4 ms as four (made once) on Whale Bay, 13.8 against 22.4 on Windmill Plains.
 *
 * The left eye's words are only known at the frame's end (auto convergence), so the frame's list starts
 * ONCE_JOIN_WORDS in (gfxb_start_frame) and they are written just before it. The right eye's words and a copy of the
 * frame's go where the list ended (over its finalize). The target changes in mid-list as it does on every draw of a
 * 3D frame drawn for each eye (draw_prims_stereo). Returns 0 with nothing changed when the copy has no room: the four
 * lists then, as before.
 */
static int once_join(FrameSlot *slot, u32 *body, u32 bodyWords, u32 reserve) {
    u32 *saved = gpuCmdBuf, savedSize = gpuCmdBufSize, n = bodyWords, own, left, *addr, words;
    while (n >= reserve + 2 && body[n - 2] == 0x12345678u && body[n - 1] == GPUCMD_HEADER(0, 0xF, GPUREG_FINALIZE)) {
        n -= 2; // GPUCMD_Split's finalize (twice when it pads the list to 16 bytes)
    }
    own = n - reserve;
    // (3: the host check's way to the four lists of a frame that kept the words, as when the copy has no room)
    if (own == 0 || n == bodyWords || sOnceJoin == 3 ||
        n + ONCE_JOIN_WORDS + own + 4 + sCmdWords / 16 > bodyWords + savedSize) {
        sJoinStats.noRoom++;
        return 0;
    }
    GPUCMD_SetBuffer(slot->eyeCmd, EYE_CMD_WORDS, 0);
    once_eye_words(0);
    if (gpuCmdBufOffset & 3) {
        // The list must start on 16 bytes, as every list handed over so far has: one more flush of nothing in front
        // (bind_target's own first word)
        gpuCmdBufOffset = 0;
        GPUCMD_AddWrite(GPUREG_FRAMEBUFFER_FLUSH, 1);
        once_eye_words(0);
    }
    left = gpuCmdBufOffset;
    if ((left & 3) || left > reserve) {
        GPUCMD_SetBuffer(saved, savedSize, 0);
        sJoinStats.noRoom++;
        return 0;
    }
    memcpy(body + reserve - left, slot->eyeCmd, left * 4);
    GPUCMD_SetBuffer(body, bodyWords + savedSize, n);
    if (sOnceJoin != 2) { // (2: rule K6, the right eye's run draws on the left eye's target with its offset)
        once_eye_words(1);
    }
    memcpy(gpuCmdBuf + gpuCmdBufOffset, body + reserve, own * 4);
    gpuCmdBufOffset += own;
    GPUCMD_Split(&addr, &words); // (the frame's end goes on after it)
    slot->partAddr[slot->numParts] = body + reserve - left;
    slot->partWords[slot->numParts++] = words - (reserve - left);
    sJoinStats.joined++;
    sJoinStats.words += own;
    return 1;
}

static void stereo_once_lists(FrameSlot *slot) {
    u32 *body, bodyWords, *eye[2], eyeWords[2], *saved = gpuCmdBuf, savedSize = gpuCmdBufSize;
    u32 reserve = sJoinReserve;
    int i;
    sJoinReserve = 0;
    if (reserve != 0 && gpuCmdBufOffset == reserve) {
        gpuCmdBufOffset = 0; // Nothing was drawn: no list, as without the words kept
        reserve = 0;
    }
    if (slot->eyeCmd == NULL || slot->numParts + 4 > MAX_LIST_PARTS || !C3Di_SplitFrame(&body, &bodyWords)) {
        return;
    }
    if (reserve != 0) {
        if (once_join(slot, body, bodyWords, reserve)) {
            return;
        }
        body += reserve; // The four lists: the frame's starts after the words kept
        bodyWords -= reserve;
    }
    saved = gpuCmdBuf; // After the frame's commands: the frame's end goes on from there.
    savedSize = gpuCmdBufSize;
    GPUCMD_SetBuffer(slot->eyeCmd, EYE_CMD_WORDS, 0);
    for (i = 0; i < 2; i++) {
        once_eye_words(i);
        GPUCMD_Split(&eye[i], &eyeWords[i]);
    }
    GPUCMD_SetBuffer(saved, savedSize, 0);
    for (i = 0; i < 2; i++) {
        slot->partAddr[slot->numParts] = eye[i];
        slot->partWords[slot->numParts++] = eyeWords[i];
        slot->partAddr[slot->numParts] = body;
        slot->partWords[slot->numParts++] = bodyWords;
    }
}

PLAT_HOT static HangDraw *hang_draw_start(const GfxDrawState *state, int numTriangles) {
    FrameSlot *slot = &sSlots[sRec];
    HangDraw *d;
    int i;
    if (slot->numDraws >= HANG_DRAWS) {
        slot->numDraws++;
        return NULL;
    }
    d = &slot->draws[slot->numDraws++];
    d->cmdStart = cmd_position();
    d->cmdEnd = d->cmdStart;
    d->triangles = numTriangles;
    memcpy(d->state, state, sizeof(d->state));
    for (i = 0; i < 2; i++) {
        // The C3D_Tex is the first member of a C3DTexture, which outlives the frame (process_pending_frees).
        d->tex[i] = (state->textures[i] != NULL) ? (const C3D_Tex *) state->textures[i]->backendData : NULL;
    }
    return d;
}

/*
 * P59 C, DKR_GPU_HANG_INFO (default 1): gpu_hang.txt's section "GPU and system state at the hang", to tell a lost
 * P3D interrupt (the GPU idle, its queue entry never marked done) from a GPU really stuck (busy), and what the bottom
 * screen and the other threads were doing (#576 stopped within a frame of the profiler's readout update).
 *
 * Registers, read through GSP (GSPGPU_ReadHWRegs takes the offset from physical 0x10000000, up to 0x80 bytes), per
 * 3dbrew "GPU/External Registers" (https://www.3dbrew.org/wiki/GPU/External_Registers):
 *  - 0x10400034 "GPU Busy": bit 26 PSC0 (memory fill 1), bit 27 PSC1 (memory fill 2), bit 30 PPF, bit 31 P3D; the
 *    other bits are not documented.
 *  - 0x10401000 + 4 * reg: the GPU's internal registers ("GPU/Internal Registers"): regs 0x0000-0x0017 the P3D
 *    interrupt registers (IRQ_ACK 0x00-0x07, IRQ_REQ 0x08-0x0F, IRQ_CMP 0x10-0x13, IRQ_MASK 0x14-0x15, IRQ_AUTOSTOP
 *    0x16), regs 0x0238-0x023D the command list ones (GPUREG_CMDBUF_SIZE0/1, ADDR0/1, JUMP0/1; 3dbrew's external page
 *    lists the same words at 0x104018E0 as P3D's "command list" size, address and start).
 * Each is read twice, 100 ms apart, to show whether anything still moves. The GSP interrupt queue's header (current
 * index, count, error flag) is in GSP shared memory, which libctru keeps private (gspgpu.c), and the P3D/PPF/VBlank
 * events can't be counted without replacing gxqueue's own handler (gspSetEventCallback holds one callback an event),
 * so neither is printed.
 */
static void hang_state_info(char *text, int *lengthIo, int size, const FrameSlot *slot) {
    static const struct {
        u32 addr;
        int words;
        const char *name;
    } sRegs[] = {
        { 0x400034, 1, "GPU busy 0x10400034" },
        { 0x401000, 24, "P3D interrupt regs 0x0000-0x0017" },
        { 0x4018E0, 6, "P3D command list regs 0x0238-0x023D" },
    };
    u32 values[2][3][24];
    Result res[2][3];
    int length = *lengthIo, pass, r, k;
    static char screen[2048];
#define ADD_AT(...)                                                                                                    \
    do {                                                                                                               \
        if (length < size) {                                                                                           \
            length += snprintf(text + length, size - length, __VA_ARGS__);                                            \
        }                                                                                                              \
    } while (0)
    memset(values, 0, sizeof(values));
    for (pass = 0; pass < 2; pass++) {
        if (pass == 1) {
            svcSleepThread(100000000LL);
        }
        for (r = 0; r < 3; r++) {
            res[pass][r] = GSPGPU_ReadHWRegs(sRegs[r].addr, values[pass][r], (u8) (sRegs[r].words * 4));
        }
    }
    ADD_AT("\nGPU and system state at the hang (DKR_GPU_HANG_INFO; read twice, 100 ms apart)\n");
    for (r = 0; r < 3; r++) {
        for (pass = 0; pass < 2; pass++) {
            ADD_AT("  %-36s %s:", sRegs[r].name, pass == 0 ? "first" : "+100ms");
            if (R_FAILED(res[pass][r])) {
                ADD_AT(" n/a (0x%08lX)\n", (unsigned long) res[pass][r]);
                continue;
            }
            for (k = 0; k < sRegs[r].words; k++) {
                ADD_AT(" %08lX", (unsigned long) values[pass][r][k]);
            }
            ADD_AT("\n");
        }
    }
    for (pass = 0; pass < 2; pass++) {
        if (R_SUCCEEDED(res[pass][0])) {
            u32 busy = values[pass][0][0];
            ADD_AT("  GPU busy %s: P3D %s, PPF %s, PSC0 %s, PSC1 %s\n", pass == 0 ? "first" : "+100ms",
                   busy & (1u << 31) ? "busy" : "idle", busy & (1u << 30) ? "busy" : "idle",
                   busy & (1u << 26) ? "busy" : "idle", busy & (1u << 27) ? "busy" : "idle");
        }
    }
    {
        const gxCmdQueue_s *queue = &__C3D_Context.gxQueue;
        ADD_AT("  GX queue now: %u entries, %u sent, %u done (P3D idle with entries not done: a lost interrupt)\n",
               queue->numEntries, queue->curEntry, queue->lastEntry);
    }
    ADD_AT("  renderer: last cache flush %p, %lu bytes; slot frame %d; %s\n", sLastFlushData,
           (unsigned long) sLastFlushSize, slot->frame,
           sOverlap ? "built while the GPU drew the frame before" : "built with the GPU idle");
    plat_screen_hang_info(screen, (int) sizeof(screen));
    ADD_AT("%s", screen);
#undef ADD_AT
    *lengthIo = length;
}

/* Writes gpu_hang.txt and gpu_hang_cmd.bin, once, when the GPU stops responding during the frame last handed over. */
PLAT_COLD static void save_gpu_hang(void) {
    const gxCmdQueue_s *queue = &__C3D_Context.gxQueue;
    const FrameSlot *slot = sOnGpu >= 0 ? &sSlots[sOnGpu] : NULL;
    const u32 *base = slot != NULL ? slot->cmd : NULL;
    char path[256];
    char *text;
    int size = 64 * 1024 + 48 * 1024, length = 0, i, stuckEntry = -1;
    u32 listStart = 0, listEnd = 0, words = 0;
    FILE *f;

    if (sHangSaved || slot == NULL) {
        return;
    }
    sHangSaved = 1;
    text = malloc(size);
    if (text == NULL) {
        return;
    }
#define ADD(...)                                                                                                       \
    do {                                                                                                               \
        if (length < size) {                                                                                           \
            length += snprintf(text + length, size - length, __VA_ARGS__);                                            \
        }                                                                                                              \
    } while (0)
    ADD("GPU not responding after frame %d (%d draws, %d triangles, AA %s, %s)\n\n", slot->frame, slot->numDraws,
        sLastFrameTriangles, aa_name(plat_antialias()),
        sOverlap ? "built while the GPU drew the frame before" : "built with the GPU idle");
    // The queue's entries before lastEntry are done; GX runs them in order, so the first one after is where it stopped.
    ADD("GPU command queue: %u entries, %u sent, %u done (the first not done is marked)\n", queue->numEntries,
        queue->curEntry, queue->lastEntry);
    for (i = 0; i < queue->numEntries && queue->entries != NULL; i++) {
        const u32 *data = queue->entries[i].data;
        const char *mark = (i == queue->lastEntry) ? " <-" : "";
        if ((data[0] & 0xFF) == 0x01) {
            u32 start = (u32) ((const u32 *) data[1] - base), end = start + data[2] / 4;
            ADD("  %2d: command list, words %lu to %lu%s\n", i, (unsigned long) start, (unsigned long) end, mark);
            if (end > words && end <= sCmdWords) {
                words = end;
            }
            if (i == queue->lastEntry) {
                stuckEntry = i;
                listStart = start;
                listEnd = end;
            }
        } else {
            ADD("  %2d: GX command %lu (%08lX %08lX %08lX)%s\n", i, (unsigned long) (data[0] & 0xFF),
                (unsigned long) data[1], (unsigned long) data[2], (unsigned long) data[3], mark);
        }
    }
    if (plat_switch("DKR_GPU_HANG_INFO", 1)) {
        hang_state_info(text, &length, size, slot);
    }
    ADD("\nDraws (cmd = word offsets in gpu_hang_cmd.bin; cc = combiner rgb/alpha per cycle; tex = GPU size, format, "
        "address; '*' = in the command list the GPU stopped in)\n");
    for (i = 0; i < slot->numDraws && i < HANG_DRAWS; i++) {
        const HangDraw *d = &slot->draws[i];
        const GfxDrawState *s = (const GfxDrawState *) d->state; // Only the fields before the textures are there.
        int inStuck = stuckEntry >= 0 && d->cmdEnd > listStart && d->cmdStart < listEnd;
        int t;
        ADD("%c%4d cmd %5lu-%5lu tris %3u blend %u at %u/%u z %u/%u dec %u fog %u cull %u cyc %u", inStuck ? '*' : ' ',
            i, (unsigned long) d->cmdStart, (unsigned long) d->cmdEnd, d->triangles, s->blend, s->alphaTest,
            s->alphaRef, s->depthTest, s->depthWrite, s->decal, s->fogEnabled, s->cullMode, s->combiner.numCycles);
        for (t = 0; t < s->combiner.numCycles && t < 2; t++) {
            const GfxCCEquation *rgb = &s->combiner.rgb[t], *alpha = &s->combiner.alpha[t];
            ADD(" cc %u,%u,%u,%u/%u,%u,%u,%u", rgb->a, rgb->b, rgb->c, rgb->d, alpha->a, alpha->b, alpha->c,
                alpha->d);
        }
        for (t = 0; t < 2; t++) {
            if (d->tex[t] != NULL) {
                ADD(" tex%d %ux%u f%u %p", t, d->tex[t]->width, d->tex[t]->height, (unsigned) d->tex[t]->fmt,
                    d->tex[t]->data);
            }
        }
        ADD("\n");
    }
    if (slot->numDraws > HANG_DRAWS) {
        ADD("(%d more draws not noted)\n", slot->numDraws - HANG_DRAWS);
    }
    ADD("\nRecent log:\n");
    if (length < size) {
        length += plat_log_recent(text + length, size - length);
    }
#undef ADD
    if (length > size - 1) {
        length = size - 1;
    }
    plat_snprintf(path, sizeof(path), "%s/gpu_hang.txt", plat_data_dir());
    plat_save_file(path, text, length);
    free(text);

    plat_snprintf(path, sizeof(path), "%s/gpu_hang_cmd.bin", plat_data_dir());
    f = fopen(path, "wb");
    if (f != NULL) {
        fwrite(base, 4, words, f);
        fclose(f);
    }
    if (stuckEntry >= 0) {
        plat_log("GPU hang saved to gpu_hang.txt: stopped in queue entry %d, command list words %lu to %lu",
                 stuckEntry, (unsigned long) listStart, (unsigned long) listEnd);
    } else {
        plat_log("GPU hang saved to gpu_hang.txt: stopped at queue entry %u of %u", queue->lastEntry,
                 queue->numEntries);
    }
}

/* Logs every draw of the current frame. */
PLAT_COLD void gfxb_log_draws(int snapshotFrame) {
    sLogFrame = sFrameCount;
    sSnapshotFrame = snapshotFrame;
    sSnapshotPending = snapshotFrame >= 0;
    if (sSnapshotPending) {
        sRecentFrozen = 1; // Keep the frames from before the snapshot.
        log_buffers();
    }
}

/* Called on the main thread when the application closes, once the renderer has stopped with the GPU idle. */
void gfxb_3ds_shutdown(void) {
    C3D_Fini();
}

/*
 * DKR_HOME_GAS (default 1 both consoles, 0 = builds up to 19): back from the HOME menu, once citro3d's own hook has
 * marked its state to be sent again (main_3ds.c apt_hook_last, the renderer still stopped). That marks gas too, which
 * only a draw with gas fog clears, and the game has none: the flag stayed until a restart, so every kart was refused
 * a chunk (KCW_PENDING) and raw_sync called citro3d at every draw. Sleep's hooks don't mark anything.
 */
void __attribute__((noinline, cold)) gfxb_3ds_home_restored(void) {
    if (plat_switch("DKR_HOME_GAS", 1)) {
        __C3D_Context.flags &= ~C3D_FLAG_GAS;
    }
}

/*
 * DKR_HOME_PICTURE (default 1; 0 = builds up to 22; only a New 3DS has its screen buffers in VRAM): on the way to the
 * HOME menu, the picture on the top screen is copied to libctru's own back buffer in main memory and shown from there.
 * GSPGPU_SaveVramSysArea, libctru's next step, saves VRAM and then copies the pictures on screen into it, at 0x273000
 * (left eye), 0x2B9800 (right eye) and 0x4C7800 (bottom screen), as Citra's gsp_gpu.h has it. With the 3D slider
 * raised after a start in 2D, two of our three buffers (DKR_FB_VRAM, DKR_TRIPLE_STEREO) have their right eye's half
 * there, so the HOME menu's picture of the game was overwritten: a glitchy flash on the way out and back. Up to 0.3, 3D
 * pictures were always in libctru's buffers.
 * Main thread, after citro3d's own hook (main_3ds.c apt_hook_last), which has waited for the GPU and stopped the queue.
 * The renderer has stopped too, or not within its 2 s (plat_3ds_pause_renderer; mostly idle while a level loads). So
 * the copy has a queue of its own, citro3d's is not touched, and a renderer about to start citro3d's waits for the
 * copy (__wrap_gxCmdQueueRun, gpu_cuts.inc): the picture shown stays the last finished one either way.
 */
static void home_picture_copy(gxCmdQueue_s *queue, const u8 *from, u8 *to, u32 bytes) {
    // (GX_TextureCopy would put it in the queue bound, citro3d's)
    gxCmdEntry_s entry = { { 0x01000104, (u32) from, (u32) to, bytes, 0, 0, GX_TRANSFER_RAW_COPY(1), 0 } };
    gxCmdQueueAdd(queue, &entry);
}

static void home_picture_mode(int is3D, int isWide) {
    if (isWide) {
        gfxSetWide(true);
    } else {
        gfxSet3D(is3D);
    }
}

void __attribute__((noinline, cold)) gfxb_3ds_home_picture(void) {
    static gxCmdEntry_s sEntries[2];
    static gxCmdQueue_s sQueue = { .entries = sEntries, .maxEntries = 2 };
    const u32 eye = TRIPLE_BYTES / 2;
    const u8 *from;
    u8 *left, *right;
    int is3D, isWide;
    if (!sTripleOnTop || sTripleSetNow != 1 || !plat_switch("DKR_HOME_PICTURE", 1)) {
        return;
    }
    sHomePictureBusy = 1;
    __sync_synchronize();
    gxCmdQueueWait(NULL, -1); // (Whatever queue a late renderer had just started)
    from = sTriple[sTriplePresented];
    // Shown in the mode the picture was made for: the next frame's may be set already (the 3D slider just moved).
    is3D = gfxIs3D();
    isWide = gfxIsWide();
    home_picture_mode(sTripleOnTop3D, sTripleOnTopWide);
    left = __real_gfxGetFramebuffer(GFX_TOP, GFX_LEFT, NULL, NULL);
    // 3D: the right eye's buffer; 800 pixels: the rest of the picture, straight after its first half; else nothing.
    right = sTripleOnTop3D ? (sTripleOnTopRight ? __real_gfxGetFramebuffer(GFX_TOP, GFX_RIGHT, NULL, NULL) : NULL)
                           : (sTripleOnTopWide ? left + eye : NULL);
    GSPGPU_FlushDataCache(left, TRIPLE_BYTES); // No old line of the CPU's may be written over the copy later
    gxCmdQueueStop(NULL); // (citro3d's hook has, unless a late renderer started it again)
    gxCmdQueueClear(&sQueue);
    home_picture_copy(&sQueue, from, left, eye);
    if (right != NULL) {
        home_picture_copy(&sQueue, from + eye, right, eye);
    }
    __real_gxCmdQueueRun(&sQueue);
    gxCmdQueueWait(&sQueue, -1);
    gxCmdQueueStop(&sQueue);
    __real_gfxScreenSwapBuffers(GFX_TOP, sTripleOnTopRight);
    home_picture_mode(is3D, isWide);
    sTripleOnTop = 0;
    triple_poll(triple_shown); // On the screen before the system reads which picture that is
    __sync_synchronize();
    sHomePictureBusy = 0;
}

#include "gpu_home_check.inc"

static void delete_mesh(void *mesh);

/*
 * P77 kart kit (gfx_backend.h gfxb_kit_fence_call / gfxb_kit_done): the walk rewrites a kart's vertex slot (a mesh in
 * the arena) only once the GPU has drawn every frame that drew from it. Each frame slot keeps the highest walk frame
 * number fenced while it was built; once the GPU has finished that frame (process_pending_frees, after wait_for_gpu,
 * the same point that deletes the meshes freed in it), the number is published for the walk's core. Frames are built
 * and drawn in order, so the published number only goes up.
 */
static volatile u32 sKitDone;

static void kit_frame_drawn(FrameSlot *slot) {
    if (slot->kitFence != 0) {
        if (slot->kitFence > sKitDone) {
            __sync_synchronize(); // (the GPU's work, waited for above, before the number the walk reads)
            sKitDone = slot->kitFence;
        }
        slot->kitFence = 0;
    }
}

void gfxb_kit_fence_call(void *payload) {
    u32 w;
    memcpy(&w, payload, sizeof(w));
    if (w > sSlots[sRec].kitFence) {
        sSlots[sRec].kitFence = w;
    }
}

unsigned int gfxb_kit_done(void) {
    u32 done = sKitDone;
    __sync_synchronize(); // (the number before the walk's writes to the slots it frees)
    return done;
}

/* P86: a kart page's texels (gfx_backend.h). Linear memory has megabytes free in a race; the heap has no such block. */
void *gfxb_scratch_alloc(unsigned int bytes) {
    return linearAlloc(bytes);
}

void gfxb_scratch_free(void *memory) {
    linearFree(memory);
}

/* Deletes the textures (and meshes) freed while the slot's frame was built, once the GPU has drawn it. */
static void process_pending_frees(FrameSlot *slot) {
    int i;
    for (i = 0; i < slot->numFrees; i++) {
        texture_unlink(slot->frees[i]);
        if (!slot->frees[i]->shared) {
            C3D_TexDelete(&slot->frees[i]->tex);
        }
        free(slot->frees[i]);
    }
    slot->numFrees = 0;
    for (i = 0; i < slot->numMeshFrees; i++) {
        delete_mesh(slot->meshFrees[i]);
    }
    slot->numMeshFrees = 0;
    kit_frame_drawn(slot);
    late_slot_drawn((int) (slot - sSlots));
}

static int overlap_setting(void) {
    // Re-read when the switches change (the Old 3DS tunnel bench turns it off for a race).
    static int sSetting = -1, sEpoch = -1;
    if (sEpoch != gPlatSwitchEpoch) {
        int setting = plat_switch("DKR_OVERLAP", 1) != 0;
        sEpoch = gPlatSwitchEpoch;
        if (setting != sSetting) {
            sSetting = setting;
            plat_log("frames built while the GPU draws the last one: %s",
                     !sSetting ? "no (DKR_OVERLAP=0)" : sNumSlots < 2 ? "no (one slot)" : "yes");
        }
    }
    return sSetting && sNumSlots == 2;
}

/* Renderer thread, after apply_screen_mode: the target for the frame about to be built (see sAdaptive). */
static void adaptive_pick(void) {
    if (!sAdaptive || sAdaptHold <= 0 || sRenderScale != 2 || sStereo || sSnapshotPending || sTarget == NULL) {
        return;
    }
    if (sLowTarget == NULL) {
        if (sLowFailed) {
            return;
        }
        sLowTarget = new_target(TOP_HEIGHT, TOP_WIDTH * (s800 ? 2 : 1));
        if (sLowTarget == NULL) {
            sLowFailed = 1; // Until the screen mode changes.
            plat_log("adaptive anti-aliasing: no VRAM for the low resolution target");
            return;
        }
        sLowFresh = 1;
    }
    sMainTarget = sTarget;
    sMainScale = sRenderScale;
    sMainScaleX = sScaleX;
    sTarget = sLowTarget;
    sRenderScale = 1;
    sScaleX = s800 ? 2 : 1;
    sLowActive = 1;
    if (sLowFresh) {
        sLowFresh = 0;
        sFrameStarted = 0; // Cleared like a new target.
    }
}

/* Just before a frame is handed over, inside citro3d's frame: the screen shows the frame's target. */
static void adaptive_link(FrameSlot *slot) {
    slot->adaptAa = !sAdaptive ? 0 : sLowActive ? 2 : (sRenderScale == 2 && !sStereo) ? 1 : 0;
    if (sLinked != sTarget) {
        link_target();
    }
}

/* Once the GPU has drawn a frame: how long it took (ms) decides the next frames' resolution (see sAdaptive). */
static void adaptive_observe(const FrameSlot *slot, float gpuMs) {
    float budget;
    if (slot->frame == sAdaptLastFrame) {
        return; // Already seen (wait_for_gpu again with nothing new handed over).
    }
    sAdaptLastFrame = slot->frame;
    if (!sAdaptive) {
        sAdaptHold = 0;
        sAdaptHoldLen = ADAPT_HOLD;
        sAdaptProbe = 0;
        return;
    }
    if (slot->adaptAa == 0) {
        return;
    }
    budget = 1000.0f / 60.0f * (float) plat_frame_retraces();
    sAdaptSeen++;
    gPlatCounters[PLAT_COUNTER_AA_FRAMES]++;
    if (slot->adaptAa == 2) {
        sAdaptLow++;
        gPlatCounters[PLAT_COUNTER_AA_LOW_FRAMES]++;
        if (sAdaptHold > 0 && --sAdaptHold == 0) {
            sAdaptProbe = ADAPT_PROBE;
        }
    } else if (gpuMs > budget * 0.92f || sAdaptive == 2) {
        sAdaptSlow++;
        if (sAdaptProbe > 0 && sAdaptHoldLen < ADAPT_HOLD_MAX) {
            sAdaptHoldLen *= 2; // Slow again straight after a hold: hold longer.
        }
        sAdaptProbe = 0;
        sAdaptHold = sAdaptHoldLen;
    } else if (sAdaptProbe > 0 && --sAdaptProbe == 0) {
        sAdaptHoldLen = ADAPT_HOLD; // Anti-aliased frames are fast enough again.
    }
    if (sAdaptSeen >= 600) {
        plat_log("adaptive anti-aliasing: %d of the last %d frames at the low resolution, %d slow anti-aliased "
                 "frames, hold %d frames",
                 sAdaptLow, sAdaptSeen, sAdaptSlow, sAdaptHoldLen);
        sAdaptSeen = sAdaptLow = sAdaptSlow = 0;
    }
}

/*
 * Waits for the GPU to finish the frame it was given last, and begins a citro3d frame (which sets citro3d's own
 * command buffer: the caller sets the slot's). Then that frame's freed textures are deleted.
 */
/* citro3d's frame begun, if the GPU has finished: also the 60 Hz picture's second run, which the GSP's thread queues
 * once the first is done (the queue is idle for a moment in between). */
static int frame_begin(void) {
    return sInterpChain != 1 && sInterpChain != 2 && C3D_FrameBegin(C3D_FRAME_NONBLOCK);
}

static void wait_for_gpu(int measure) {
    unsigned long long waitStart;
    if (sFrameCount < 3) {
        plat_log("frame %d: waiting for the GPU", sFrameCount);
    }
    gPlatGfxStage = "waiting for the GPU";
    waitStart = plat_time_ns();
    if (sFrameCount == 120 && plat_switch("DKR_GPU_HANG_TEST", 0)) {
        // P59 C: a test of gpu_hang.txt's writing (its state section above all) with no hang: once, at frame 120.
        plat_log("DKR_GPU_HANG_TEST: writing gpu_hang.txt as a hang would");
        save_gpu_hang();
    }
    if (!frame_begin()) {
        // Poll instead of blocking, so that a GPU that never finishes the previous frame gets reported.
        unsigned long long start = plat_time_ns();
        int reported = 0;
        while (!frame_begin()) {
            if (!reported && plat_time_ns() - start > 3000000000ULL) {
                reported = 1;
                gPlatGfxStage = "GPU not responding";
                plat_status("GPU stuck after frame %d (%d triangles, cmd buffer %.0f%%)",
                            sOnGpu >= 0 ? sSlots[sOnGpu].frame : -1, sLastFrameTriangles, sLastFrameUsage * 100.0f);
                save_gpu_hang();
            }
            plat_3ds_quit_point(PLAT_3DS_PARKED_GPU_BUSY);
            plat_sleep_ns(250000);
        }
    }
    if (sOnGpu >= 0) {
        transform_frame_drawn(sSlots[sOnGpu].frame);
        model_programs_frame_drawn(sSlots[sOnGpu].frame);
        sprite_gs_frame_drawn(sSlots[sOnGpu].frame);
        sprite_table_frame_drawn(sSlots[sOnGpu].frame);
        adaptive_observe(&sSlots[sOnGpu], C3D_GetDrawingTime());
    }
    timeline_take(sOnGpu); // gpu_cuts.inc
    probe_take(sOnGpu);
    if (measure && prof_recording()) {
        prof_add(PROF_GPU_WAIT, plat_time_ns() - waitStart);
        if (sOnGpu >= 0) {
            // How long the GPU took to draw the previous frame, which it has just finished.
            prof_add(PROF_GPU_DRAW, (unsigned long long) (C3D_GetDrawingTime() * 1000000.0f));
        }
    }
    if (sSnapshotPending && sOnGpu >= 0 && sSlots[sOnGpu].frame == sLogFrame) {
        // The snapshot's log file is closed here, once the GPU has drawn the frame and its textures are checked.
        sSnapshotPending = 0;
        check_textures_after_frame();
        save_recent_frames(sSnapshotFrame);
        sRecentFrozen = 0;
        plat_log_copy_to(NULL);
        plat_status("Snapshot saved (frame %d)", sSnapshotFrame);
        gPlatSnapshotSaved = sSnapshotFrame;
    }
    if (sFrameCount < 3) {
        plat_log("frame %d: GPU ready", sFrameCount);
    }
    if (sFrameCount == 1) {
        plat_status("First frame drawn");
    }
    if (sOnGpu >= 0) {
        process_pending_frees(&sSlots[sOnGpu]);
    }
}

/******************************** GPU vertex maths ********************************/

/*
 * GPU vertex maths (roadmap item P30, DKR_GPU_TRANSFORM=1): every draw goes through transform.v.pica instead of the
 * pass-through shader. The frontend hands most 3D triangles over as the game's own vertices with their matrix
 * (gfxb_draw_model, gfxb_draw_meshes), and the GPU transforms them; the rest still arrive transformed by the CPU
 * (gfxb_draw_indexed), drawn by the same shader with an identity matrix (set_cpu_uniforms).
 *
 * The first shader that transformed on the GPU hung a real New 3DS on its first triangle (2026-10-16), while
 * emulators ran it. So the first frames drawn with it are watched: gpu_transform.txt says "testing" until 30 frames
 * have been drawn, then "passed". If the console hangs meanwhile, the next start finds "testing", writes "hung" and
 * leaves GPU vertex maths off (DKR_GPU_TRANSFORM is ignored) until TRANSFORM_TEST_VERSION changes with a new shader.
 */
#define TRANSFORM_TEST_VERSION 2 /* 2: PICA_ALL test build, vertex lighting */
#define TRANSFORM_TEST_FRAMES 30

// sProgramT and sProgramTUsable (transform.v.pica's uniforms were all found) are declared with the GS ladder
static int sTransformHung;   // It hung the GPU in an earlier run (gpu_transform.txt)
static int sTransformWanted; // DKR_GPU_TRANSFORM
static int sTransformOn;     // This frame is drawn with transform.v.pica
static int sTransformTestFrame = -1; // The first frame drawn with it this run, until it is known to work
static int sEyeUniformP, sEyeUniformT; // The eye uniform of each program

/* UNIF_DLT: the 60 Hz picture's delta rows (interp.v.pica only, DKR_INTERP60, gpu_interp.inc); set only while that
 * program is bound. */
enum { UNIF_MTX, UNIF_CAMOFF = 4, UNIF_TEXA, UNIF_TEXC, UNIF_TEXB, UNIF_FOGP, UNIF_LIGHT, UNIF_DLT, UNIF_COUNT = UNIF_DLT + 4 };
static int sUnifLoc[UNIF_COUNT];
static float sUnifVal[UNIF_COUNT][4];
static int sUnifKnown; // sUnifVal holds what citro3d has
static int sUnifModel; // The uniforms are a model draw's (else the CPU draws' identity)
static unsigned sUnifChanged; // Uniforms set since they were last written (bit per UNIF_*)
static int sUnifTwice;        // DKR_UNIF_TWICE: changed uniforms written twice (unif_write_twice)
/* P84 s7 #2 (DKR_KART_CHUNK, gpu_kart_chunk.inc): while a kart's command words are being kept, the uniform words they
 * will patch are noted where they are written (raw_emit_uniforms: KC_SRC_MTX + row, KC_SRC_CAMOFF, KC_SRC_LIGHT;
 * mtx2_uniforms_write: KC_SRC_MTX2; raw_draw_elements: KC_SRC_IBO, the index list's address), and a kart's draws take their indices from the mesh's own list (sKcResident) instead of a copy. */
enum { KC_SRC_MTX, KC_SRC_CAMOFF = 4, KC_SRC_LIGHT, KC_SRC_MTX2, KC_SRC_IBO, KC_SRC_PRIM };
static int sKcCap, sKcResident;
/* Build 12 (DKR_KC_PRIM, gpu_raw.inc "the kart's colour"): RAW_PRIM_ON while a kart chunk's draws are drawn with the
 * switch on, and in bits 0-5 the combiner stages whose constant colour the GPU has from a kart (not from a block). */
#define RAW_PRIM_ON 0x80000000u
static u32 sRawPrimSt;
#define RAW_PRIM_UNKNOWN 0xFFFFFFFFu
static u32 sRawPrimGpu = RAW_PRIM_UNKNOWN; // The colour last written to those stages
static u32 sKcEpoch; // Chunks hold while it stays (raw_flush, raw_groups_flush, read_switches change it)
static void kc_note_words(int src, const u32 *p);
static void kc_read_switches(void);

static void transform_marker_path(char *out, size_t size) {
    snprintf(out, size, "%s/gpu_transform.txt", plat_data_dir());
}

static void transform_marker_write(const char *what) {
    char path[256], text[32];
    transform_marker_path(path, sizeof(path));
    snprintf(text, sizeof(text), "%s %d\n", what, TRANSFORM_TEST_VERSION);
    plat_save_file(path, text, strlen(text));
}

/* At start-up: finds the transform program's uniforms and reads what happened in earlier runs. */
static void init_transform(void) {
    static const char *const sNames[] = { "mtx", "camoff", "texa", "texc", "texb", "fogp", "lightv" };
    char path[256], text[32];
    int i, got;

    shaderProgramInit(&sProgramT);
    sProgramTUsable = sShaderDvlb->numDVLE >= 2 && shaderProgramSetVsh(&sProgramT, &sShaderDvlb->DVLE[1]) == 0;
    sEyeUniformP = sEyeUniform;
    sEyeUniformT = sProgramTUsable ? shaderInstanceGetUniformLocation(sProgramT.vertexShader, "eye") : -1;
    for (i = UNIF_DLT; i < UNIF_COUNT; i++) {
        sUnifLoc[i] = -1; // transform.v.pica has no delta rows (interp.v.pica, gpu_interp.inc)
    }
    for (i = 0; i < UNIF_DLT; i++) {
        int name = i < UNIF_CAMOFF ? 0 : i - UNIF_CAMOFF + 1;
        int loc = sProgramTUsable ? shaderInstanceGetUniformLocation(sProgramT.vertexShader, sNames[name]) : -1;
        sUnifLoc[i] = loc >= 0 && i < UNIF_CAMOFF ? loc + i : loc;
        if (sUnifLoc[i] < 0) {
            sProgramTUsable = 0;
        }
    }
    if (sEyeUniformT < 0) {
        sProgramTUsable = 0;
    }
    plat_log("GPU vertex maths: shader %s, uniforms eye %d mtx %d camoff %d texa %d texc %d texb %d fogp %d",
             sProgramTUsable ? "found" : "NOT usable", sEyeUniformT, sUnifLoc[UNIF_MTX], sUnifLoc[UNIF_CAMOFF],
             sUnifLoc[UNIF_TEXA], sUnifLoc[UNIF_TEXC], sUnifLoc[UNIF_TEXB], sUnifLoc[UNIF_FOGP]);

    transform_marker_path(path, sizeof(path));
    got = plat_load_file_start(path, text, sizeof(text) - 1);
    if (got > 0) {
        text[got] = '\0';
        if ((strncmp(text, "testing ", 8) == 0 && atoi(text + 8) == TRANSFORM_TEST_VERSION) ||
            (strncmp(text, "hung ", 5) == 0 && atoi(text + 5) == TRANSFORM_TEST_VERSION)) {
            sTransformHung = 1;
            transform_marker_write("hung");
            plat_log("GPU vertex maths: left off, the GPU hung with it in an earlier run (gpu_transform.txt)");
        }
    }
}

/* Writes the uniform if it changed (through citro3d, which writes it again after the HOME menu). */
static void set_unif(int u, float x, float y, float z, float w) {
    float *c = sUnifVal[u];
    if (sUnifKnown && c[0] == x && c[1] == y && c[2] == z && c[3] == w) {
        return;
    }
    c[0] = x;
    c[1] = y;
    c[2] = z;
    c[3] = w;
    if (sRawDraw) {
        // DKR_RAW_REGS: citro3d's copy is kept (for after the HOME menu) but not marked: written as words.
        C3D_FVec *v = &C3D_FVUnif[GPU_VERTEX_SHADER][sUnifLoc[u]];
        v->x = x;
        v->y = y;
        v->z = z;
        v->w = w;
    } else {
        C3D_FVUnifSet(GPU_VERTEX_SHADER, sUnifLoc[u], x, y, z, w);
    }
    sUnifChanged |= 1u << u;
}

/*
 * The GPU misses some settings written right after a draw (see drain_before_draw), and a model draw changes the
 * matrix uniforms right after the CPU draw before it. Missed, the draw lands with the identity matrix, nowhere on the
 * screen: a tunnel's walls and ceiling vanished at one spot of a track with GPU vertex maths on (bug report #234),
 * the reference renderer drawing them from the same draw. So the changed uniforms are written now and once more with
 * the draw, as write_settings_twice does for the other settings. DKR_UNIF_TWICE=0 writes them once.
 */
static void PLAT_COLD unif_write_twice_now(void) {
    unsigned changed = sUnifChanged;
    int u;
    sUnifChanged = 0;
    if (sRawDraw) {
        if (__builtin_expect(sInterpRows, 0)) {
            changed = interp_rows_changed(changed);
        }
        raw_emit_uniforms(changed); // Written now, twice unless DKR_UNIF_TWICE=0
        if (__builtin_expect(sInterpRows, 0)) {
            interp_note_uniforms(changed); // DKR_INTERP60_ROWS: where the matrix rows are, for the in-between picture
        }
        return;
    }
    if (!sUnifTwice) {
        return;
    }
    C3Di_UpdateContext();
    for (u = 0; u < UNIF_COUNT; u++) {
        if (changed & (1u << u)) {
            C3D_FVUnifDirty[GPU_VERTEX_SHADER][sUnifLoc[u]] = true;
        }
    }
}

/* Only GPU vertex maths (P30) changes uniforms between draws: the test stays in the draws, the work out of their way
 * (it would put the per-draw code past the Old 3DS's instruction cache). */
static inline void unif_write_twice(void) {
    if (__builtin_expect(sUnifChanged != 0, 0)) {
        unif_write_twice_now();
    }
}

/* The uniforms for a draw the CPU transformed: the shader passes it through, as shader.v.pica does. */
static void model_program(int prog);
static int sProgCur;
static void PLAT_COLD set_cpu_uniforms_now(void) {
    if (sProgCur != 0) { // A slim program (P65) drew the last model draw: transform.v.pica again
        model_program(0);
    }
    set_unif(UNIF_MTX + 0, 1.0f, 0.0f, 0.0f, 0.0f);
    set_unif(UNIF_MTX + 1, 0.0f, 1.0f, 0.0f, 0.0f);
    set_unif(UNIF_MTX + 2, 0.0f, 0.0f, 1.0f, 0.0f);
    set_unif(UNIF_MTX + 3, 0.0f, 0.0f, 0.0f, 1.0f);
    set_unif(UNIF_CAMOFF, 0.0f, 0.0f, 0.0f, 0.0f);
    set_unif(UNIF_TEXA, 1.0f, 1.0f, 0.0f, 0.0f);
    set_unif(UNIF_TEXC, 0.0f, 0.0f, 1.0f, 1.0f);
    set_unif(UNIF_TEXB, 0.0f, 0.0f, 0.0f, 0.0f);
    set_unif(UNIF_FOGP, 0.0f, 0.0f, 0.0f, 0.0f);
    set_unif(UNIF_LIGHT, 0.0f, 0.0f, 0.0f, 0.0f);
    sUnifKnown = 1;
    sUnifModel = 0;
}

static inline void set_cpu_uniforms(void) {
    if (__builtin_expect(sTransformOn && !(sUnifKnown && !sUnifModel), 0)) {
        set_cpu_uniforms_now();
    }
}

/*
 * The uniforms for a model draw: its matrix with what to_screen does folded in (the quarter turn, the 3D width, the
 * depth remap; the clamp is the shader's), and its texture factors with the padded size and flipped t of
 * write_vertices.
 *
 * The GPU works in 24-bit floats, with 16 bits after the point. A track's matrix takes the camera's position off
 * coordinates in the thousands, and doing that inside the matrix loses the low bits: the nearby world would shake by
 * pixels. So, as the F-Zero X 3DS port does, the whole-number part of the camera position (the model space point the
 * matrix takes to x = y = w = 0) is taken off each vertex first, which is exact for whole numbers this size, and the
 * matrix only keeps what is left of its offset.
 */
/* P68 step 5 (transform2.v.pica, GFX_MODEL_PROG_MTX2): the second matrix as given (gfxb_model_mtx2), where its four
 * uniform rows go (stab rows 54..57: the waves use 0..53, and the sprite table program rewrites all of stab on its own
 * draws, so they are written before every two-matrix draw), and the camera offset the last model draw's matrix was
 * given (set_model_uniforms), which the second matrix shares. */
static float sMtx2[4][4];
static int sMtx2Loc = -1;
static double sLastCam[3];

static void set_model_uniforms(const GfxModelParams *p, float su0, float sv0, float su1, float sv1) {
#ifdef PICA_ALL
    // PICA_ALL: the camera solve in single precision (the camera is rounded to whole numbers anyway, and only the
    // final offsets need double), with the 3x3 inverse's cofactors shared by the three unknowns.
    float a[3][3], b[3], det, cof[3][3];
    double rows[4][4], cam[3] = { 0.0, 0.0, 0.0 };
    static const int sCols[3] = { 0, 1, 3 };
    // DKR_RAW_REGS: the last matrix's uniforms, as most of a kart's draws share one matrix (P61 K, hypothesis 1). The
    // same matrix and 3D width give the same words, so the solve is skipped; set_unif writes nothing that is unchanged.
    static float sMemoIn[4][4], sMemoMtx[4][4], sMemoCam[3], sMemoScale;
    static int sMemoOk;
    int r, k;

    if (sRawDraw && sMemoOk && sMemoScale == sScale3D && same_words(p->mtx, sMemoIn, 16)) {
        for (k = 0; k < 4; k++) {
            set_unif(UNIF_MTX + k, sMemoMtx[k][0], sMemoMtx[k][1], sMemoMtx[k][2], sMemoMtx[k][3]);
        }
        for (k = 0; k < 3; k++) {
            cam[k] = sMemoCam[k];
        }
        goto rest;
    }
    for (r = 0; r < 4; r++) {
        rows[0][r] = p->mtx[r][1];
        rows[1][r] = -(double) p->mtx[r][0] * sScale3D;
        rows[2][r] = 0.5 * ((double) p->mtx[r][2] - p->mtx[r][3]);
        rows[3][r] = p->mtx[r][3];
    }
    for (k = 0; k < 3; k++) {
        for (r = 0; r < 3; r++) {
            a[k][r] = p->mtx[r][sCols[k]];
        }
        b[k] = -p->mtx[3][sCols[k]];
    }
    cof[0][0] = a[1][1] * a[2][2] - a[1][2] * a[2][1];
    cof[0][1] = a[0][2] * a[2][1] - a[0][1] * a[2][2];
    cof[0][2] = a[0][1] * a[1][2] - a[0][2] * a[1][1];
    cof[1][0] = a[1][2] * a[2][0] - a[1][0] * a[2][2];
    cof[1][1] = a[0][0] * a[2][2] - a[0][2] * a[2][0];
    cof[1][2] = a[0][2] * a[1][0] - a[0][0] * a[1][2];
    cof[2][0] = a[1][0] * a[2][1] - a[1][1] * a[2][0];
    cof[2][1] = a[0][1] * a[2][0] - a[0][0] * a[2][1];
    cof[2][2] = a[0][0] * a[1][1] - a[0][1] * a[1][0];
    det = a[0][0] * cof[0][0] + a[0][1] * cof[1][0] + a[0][2] * cof[2][0];
    if (det > 1e-30f || det < -1e-30f) {
        float inv = 1.0f / det;
        for (k = 0; k < 3; k++) {
            float c = (cof[k][0] * b[0] + cof[k][1] * b[1] + cof[k][2] * b[2]) * inv;
            c = c < -60000.0f ? -60000.0f : c > 60000.0f ? 60000.0f : c;
            cam[k] = floorf(c + 0.5f);
        }
    }
    for (k = 0; k < 4; k++) {
        double t = rows[k][3] + cam[0] * rows[k][0] + cam[1] * rows[k][1] + cam[2] * rows[k][2];
        sMemoMtx[k][0] = (float) rows[k][0];
        sMemoMtx[k][1] = (float) rows[k][1];
        sMemoMtx[k][2] = (float) rows[k][2];
        sMemoMtx[k][3] = (float) t;
        set_unif(UNIF_MTX + k, sMemoMtx[k][0], sMemoMtx[k][1], sMemoMtx[k][2], sMemoMtx[k][3]);
    }
    memcpy(sMemoIn, p->mtx, sizeof(sMemoIn));
    for (k = 0; k < 3; k++) {
        sMemoCam[k] = (float) cam[k];
    }
    sMemoScale = sScale3D;
    sMemoOk = 1;
rest:
#else

    double rows[4][4], cam[3] = { 0.0, 0.0, 0.0 }, a[3][3], b[3], det;
    static const int sCols[3] = { 0, 1, 3 };
    int r, k;

    for (r = 0; r < 4; r++) {
        rows[0][r] = p->mtx[r][1];
        rows[1][r] = -(double) p->mtx[r][0] * sScale3D;
        rows[2][r] = 0.5 * ((double) p->mtx[r][2] - p->mtx[r][3]);
        rows[3][r] = p->mtx[r][3];
    }
    for (k = 0; k < 3; k++) {
        for (r = 0; r < 3; r++) {
            a[k][r] = p->mtx[r][sCols[k]];
        }
        b[k] = -(double) p->mtx[3][sCols[k]];
    }
    det = a[0][0] * (a[1][1] * a[2][2] - a[1][2] * a[2][1]) - a[0][1] * (a[1][0] * a[2][2] - a[1][2] * a[2][0]) +
          a[0][2] * (a[1][0] * a[2][1] - a[1][1] * a[2][0]);
    if (det > 1e-30 || det < -1e-30) {
        for (k = 0; k < 3; k++) {
            double m[3][3];
            int i, j;
            for (i = 0; i < 3; i++) {
                for (j = 0; j < 3; j++) {
                    m[i][j] = j == k ? b[i] : a[i][j];
                }
            }
            cam[k] = (m[0][0] * (m[1][1] * m[2][2] - m[1][2] * m[2][1]) - m[0][1] * (m[1][0] * m[2][2] - m[1][2] * m[2][0]) +
                      m[0][2] * (m[1][0] * m[2][1] - m[1][1] * m[2][0])) / det;
            cam[k] = cam[k] < -60000.0 ? -60000.0 : cam[k] > 60000.0 ? 60000.0 : floor(cam[k] + 0.5);
        }
    }
    for (k = 0; k < 4; k++) {
        double t = rows[k][3] + cam[0] * rows[k][0] + cam[1] * rows[k][1] + cam[2] * rows[k][2];
        set_unif(UNIF_MTX + k, (float) rows[k][0], (float) rows[k][1], (float) rows[k][2], (float) t);
    }
#endif
    sLastCam[0] = cam[0], sLastCam[1] = cam[1], sLastCam[2] = cam[2]; // (P68 step 5: the second matrix's too)
    set_unif(UNIF_CAMOFF, (float) cam[0], (float) cam[1], (float) cam[2], 0.0f);
    set_unif(UNIF_TEXA, p->texScale[0] * su0, -p->texScale[1] * sv0, p->texScale[2] * su1, -p->texScale[3] * sv1);
    set_unif(UNIF_TEXC, 0.0f, 0.0f, 0.0f, 0.0f);
    set_unif(UNIF_TEXB, p->texOffset[0] * su0, 1.0f - p->texOffset[1] * sv0, p->texOffset[2] * su1,
             1.0f - p->texOffset[3] * sv1);
    if (p->fog) {
        // The shader has z' = (z - w) / 2, so z / w = 2 z' / w + 1.
        set_unif(UNIF_FOGP, 2.0f * p->fogMul / 255.0f, (p->fogMul + p->fogOffset) / 255.0f, 1.0f, p->pad[0] ? 1.0f : 0.0f);
    } else {
        set_unif(UNIF_FOGP, 0.0f, 0.0f, 0.0f, p->pad[0] ? 1.0f : 0.0f);
    }
    // GPU vertex lighting (PICA_ALL): fogp.w = 1 lights the vertex colours (normals) with lightv.
    if (p->pad[0]) {
        set_unif(UNIF_LIGHT, p->light[0], p->light[1], p->light[2], p->light[3]);
    } else {
        set_unif(UNIF_LIGHT, 0.0f, 0.0f, 0.0f, 0.0f);
    }
    sUnifKnown = 1;
    sUnifModel = 1;
}

/* At the start of a frame: binds the program the frame is drawn with, and watches the first frames drawn with the
 * transform one (see above). */
static int sInterpBound;
static shaderProgram_s *sProgBase; // The frame's program (set here; defined with the model programs below)
static void interp_use_locations(int interp);
static void transform_frame_start(void) {
    int on = sTransformWanted && sProgramTUsable && !sTransformHung;
    // DKR_INTERP60: interp.v.pica, transform.v.pica with the delta (gpu_interp.inc); not with DKR_INTERP60_ROWS
    int interp = on && sInterpFrame && !sInterpRows;
    if (on != sTransformOn || interp != sInterpBound) {
        sInterpBound = interp;
        C3D_BindProgram(!on ? &sProgram : interp ? &sProgramI : &sProgramT);
        sProgBase = !on ? &sProgram : interp ? &sProgramI : &sProgramT; // What model_program(PROG_T) binds
        sEyeUniform = !on ? sEyeUniformP : interp ? sEyeUniformI : sEyeUniformT;
        interp_use_locations(interp);
        sUnifKnown = 0;
    }
    if (on != sTransformOn) {
        sTransformOn = on;
        plat_log("GPU vertex maths %s (frame %d)", on ? "on" : "off", sFrameCount);
        if (on && sTransformTestFrame == -1) {
            transform_marker_write("testing");
            sTransformTestFrame = sFrameCount;
        }
    }
}

/* Once the GPU has drawn a frame: marks the transform program as working after its first frames. */
static void transform_frame_drawn(int frame) {
    if (sTransformTestFrame >= 0 && frame >= sTransformTestFrame + TRANSFORM_TEST_FRAMES) {
        sTransformTestFrame = -2;
        transform_marker_write("passed");
        plat_log("GPU vertex maths: %d frames drawn, the shader works on this console", TRANSFORM_TEST_FRAMES);
    }
}

/*
 * Slimmer vertex shaders for some kinds of model draws (custom shader plan P65, proposals/3ds-custom-shader-plan.md
 * 5b and rank 3). Both are in the game's blob next to transform.v.pica and share its uniforms (picasso gives uniforms
 * of the same name the same registers), so a switch between them keeps every uniform the GPU has:
 *  - track.v.pica (DVLE 6, DKR_TRACK_SLIM): the native track's batches (gfx_rdp.c native_track marks them
 *    GFX_MODEL_PROG_TRACK) without the light path and second texture factor the track never uses: 26 instructions of
 *    the 39, the same results bit for bit (port/tools/pica_sim.py checks it in CI);
 *  - waves.v.pica (DVLE 7, DKR_WAVE_SHADER): wave tiles' heights and colours worked out on the GPU (gfxb_draw_waves);
 *  - transform2.v.pica (DVLE 8, DKR_KART_MTX2): kart batches of two vertex loads, each with its own matrix.
 * The program is switched only where the kind of draw changes: the sorted opaque track is drawn as a run of buckets,
 * and the waves as a run of tiles, so a frame has a few switches. Each switch is written twice (the GPU misses some
 * settings written right after a draw, see drain_before_draw) and its draw's settings and uniforms too.
 * Each shader is watched like transform.v.pica: track_slim.txt / wave_shader.txt / kart_mtx2.txt say "testing" from
 * its first draw until 30 frames with it have been drawn, then "passed"; a start that finds "testing" (the console
 * hung) writes "hung" and leaves that shader off until its version below changes.
 *
 * How a switch is written (DKR_PROG_SWITCH, Old 3DS bench race 19 freeze, proposals/3ds-race19-slim-freeze-plan.md):
 *  0: as before, citro3d's whole program set-up (GEOSTAGE_CONFIG, VSH_COM_MODE, entry point, outmaps, AttrInfo) twice,
 *     right after the previous draw. The slim track row froze an Old 3DS so (run of 2faee86, race 19);
 *  1: light: the programs share one DVLP, have no geometry shader and the same outmaps (checked at start-up, light_ok),
 *     so only the entry point, the program's constants and bool uniforms are written (each twice); nothing that
 *     reconfigures the shader units while the previous draw's vertices may still be in them;
 *  2: diagnosis: the command list split before each switch (the GPU finishes everything before it), then the old way.
 *     It froze too (run 57 race 54, Bench 14 race 4), with the GPU idle at every switch: so not a timing matter;
 *  3: the fix for 0 and 2 (2026-12-10, proposals/3ds-o3ds-gpu-freeze-root.md): the whole set-up twice as in 0, but
 *     each time in citro3d's own order, the program set-up and then the attribute set-up. libctru's program set-up
 *     ends with GPUREG_GSH_INPUTBUFFER_CONFIG = 0xA0000000: the fourth shader unit (the geometry shader's, which
 *     shades vertices beside the other three when there is no geometry shader) told to expect ONE input attribute.
 *     Only the attribute set-up after it (GPUREG_VSH_INPUTBUFFER_CONFIG, which reaches all four units while no
 *     geometry shader is in use) tells it the real number. C3D_BindProgram always marks both, in that order; modes 0
 *     and 2 wrote the program set-up "once more" by itself, so every draw until the next attribute set-up ran with
 *     the fourth unit expecting one attribute and being fed four. Every freeze of a model program switch had that
 *     (4 of 4), and nothing else did: the frame start's bind and the GS ladder's 20 switches a frame (steps 4 and 6,
 *     which passed) are in citro3d's order. port/tools/pica_switch_lint.py follows the fourth unit through a
 *     replay's command words and reports such draws (CI: backend_replay.py's switch check);
 *  4: as 3 but once: the program set-up and the attribute set-up a single time, word for word what citro3d writes
 *     for C3D_BindProgram before a draw, and what the GS ladder's switches wrote. It is the form with a console's
 *     pass behind it, so GPU freeze ladder 2 races it first: if 4 passes and 3 locks, the second writing is at fault
 *     and not the order. 3 is the one meant to stay (a setting written once right behind a draw can be missed, which
 *     is why every other setting is written twice).
 * Each mode has its own marker files (track_slim_m1.txt ...), so a freeze in one mode leaves the others to be tried.
 * The marker is written at the start of a frame that wants the shader (before any draw) or once a frame is done, never
 * from the middle of building a frame's command list.
 * The default is 1 (2026-12-01): Old 3DS Bench 24 (run 87, c92e9ab) froze the console at its two-matrix row, the first
 * two-matrix race ever run with mode 0 (Bench 13 and the Confirm bench, which it passed, both set mode 1). Mode 0 froze
 * the slim track (race 19) before; mode 1 passed every time it ran, and by construction: it writes none of the
 * program set-up, so the fourth unit keeps the attribute count the frame start gave it. DKR_PROG_SWITCH=0 is the old
 * way, to be raced only on purpose. (The sprite GS's freeze, run 50, was not this: its binds are in citro3d's order.
 * See DKR_GS_GUARD at draw_sprites_gs.) Modes 3 and 4 stay off until Test run > GPU freeze ladder 2 has raced them.
 */
#define PROG_SWITCH_DEFAULT 1
#define PROG_SWITCH_LAST 4 // The highest mode (file[] of ShaderTest has a marker for each)
#define SLIM_TEST_VERSION 1
#define WAVE_TEST_VERSION 1
// 2: the "hung" Bench 24 left on the Old 3DS (mode 0, run 87) goes stale, so the kart kit draws again with no file to
// delete; a real two-matrix hang in the first 30 frames is caught again.
// 3 (2026-12-07, DKR_MTX2_RACE_ARM): the "hung 2" a start closed before a race left (Confirm bench run 99,
// kart_mtx2_m1.txt, no GPU hang) goes stale, so the kit draws again with no file to delete.
#define MTX2_TEST_VERSION 3
enum { PROG_T, PROG_K, PROG_W, PROG_2 };
struct ShaderTest {
    const char *file[5], *what; // file: the marker for each DKR_PROG_SWITCH mode (0 keeps the name it always had)
    int version, hung, testFrame; // testFrame: the first frame drawn with it, -1 before, -2 once it passed
    int mode;    // The DKR_PROG_SWITCH mode file[] was read for, -1 before
    int armed;   // "testing" is on the SD card for this mode (written at a frame start that wanted the shader)
    int pending; // Drawn before it was armed: "testing" written once a frame is done (model_programs_frame_drawn)
};
static ShaderTest sWater2Test; // (Defined with draw_water2)
static ShaderTest sGxBigTest[2]; // (Defined after it: the two big upgrades' markers)
static ShaderTest sSlimTest = { { "track_slim.txt", "track_slim_m1.txt", "track_slim_m2.txt", "track_slim_m3.txt",
                                  "track_slim_m4.txt" },
                                "slim track shader", SLIM_TEST_VERSION, 0, -1, -1, 0, 0 };
static ShaderTest sWaveTest = { { "wave_shader.txt", "wave_shader_m1.txt", "wave_shader_m2.txt", "wave_shader_m3.txt",
                                  "wave_shader_m4.txt" },
                                "wave shader", WAVE_TEST_VERSION, 0, -1, -1, 0, 0 };
static ShaderTest sMtx2Test = { { "kart_mtx2.txt", "kart_mtx2_m1.txt", "kart_mtx2_m2.txt", "kart_mtx2_m3.txt",
                                  "kart_mtx2_m4.txt" },
                                "two-matrix shader", MTX2_TEST_VERSION, 0, -1, -1, 0, 0 };
static shaderProgram_s sProgramK, sProgramW, sProgram2;
static int sProgramKUsable, sProgramWUsable, sProgram2Usable;
static int sProgCur = PROG_T;  // The model program citro3d has bound while sTransformOn
static int sSlimWanted;        // DKR_TRACK_SLIM
static int sSlimOn;            // This frame's
static int sProgFirst;         // The program was just switched: the draw's settings and uniforms are written twice
// Switches, slim draws, wave draws, slim draws declined (not marked unlit), two-matrix draws, light switches, list
// splits before a switch (mode 2), shader draws left to the frame's program in a 60 Hz picture frame.
static unsigned int sProgStats[8];
static unsigned int sProgFrameSwitches, sProgMaxFrame; // This frame's switches, and the most in a frame (600 frames)
static int sProgSwitchMode;    // DKR_PROG_SWITCH (read with the frame's switches)
static int sWaveSwitchOn, sMtx2SwitchOn; // DKR_WAVE_SHADER, DKR_KART_MTX2 (or its check): the walk may tag draws for them
// DKR_MTX2_RACE_ARM (shader_marker.h, default 1): the two-matrix marker is armed only once the walk asks for the
// program (gfxb_model_mtx2_ok, a race's karts), it draws only once armed, and a pass from an earlier start is kept.
static int sMtx2RaceArm = 1;
static volatile int sMtx2Asked; // The walk asked for the program since the last frame start (core 0 writes, core 1 reads)
static shaderProgram_s *sProgBase = &sProgramT; // The frame's program (transform_frame_start): what PROG_T binds
static int sInterpWanted;      // DKR_INTERP60 (defined with the frame's switches below)
static shaderProgram_s sProgramST; // sprite_table.v.pica (defined with the sprite table below)
static int sSpriteTableUsable;     // (Likewise)
// Whether a program may be switched to and from the light way (light_ok), for PROG_T..PROG_2, then these:
enum { LIGHT_I = 4, LIGHT_P, LIGHT_ST, LIGHT_COUNT };
static u8 sProgLight[LIGHT_COUNT];

static void shader_test_write(const ShaderTest *t, const char *what) {
    char path[256], text[32];
    snprintf(path, sizeof(path), "%s/%s", plat_data_dir(), t->file[t->mode > 0 ? t->mode : 0]);
    snprintf(text, sizeof(text), "%s %d\n", what, t->version);
    plat_save_file(path, text, strlen(text));
}

/* What an earlier run left in the marker of this switch mode; again whenever the mode changes (bench races do). */
static void PLAT_COLD shader_test_read(ShaderTest *t, int mode) {
    char path[256], text[32];
    int got;
    if (mode < 0 || mode > PROG_SWITCH_LAST) {
        mode = 0;
    }
    if (t->mode >= 0 && t->armed && t->testFrame == -1) {
        shader_test_write(t, "unused"); // Armed but never drawn in that mode: not a hang
    }
    t->mode = mode;
    t->hung = 0;
    t->testFrame = -1;
    t->armed = 0;
    t->pending = 0;
    snprintf(path, sizeof(path), "%s/%s", plat_data_dir(), t->file[mode]);
    got = plat_load_file_start(path, text, sizeof(text) - 1);
    if (got > 0) {
        int action;
        text[got] = '\0';
        action = shader_marker_action(text, t->version,
                                      (t == &sMtx2Test && sMtx2RaceArm) || t == &sWater2Test ||
                                          t == &sGxBigTest[0] || t == &sGxBigTest[1]);
        if (action == SHM_HUNG) {
            t->hung = 1;
            shader_test_write(t, "hung");
            plat_log("%s: left off, the GPU hung with it in an earlier run (%s)", t->what, t->file[mode]);
        } else if (action == SHM_PASSED) {
            t->testFrame = -2; // Passed in an earlier start (DKR_MTX2_RACE_ARM): drawn with no marker written
            plat_log("%s: passed in an earlier run (%s), kept", t->what, t->file[mode]);
        }
    }
}

/* At a frame start (model_programs_frame_start, before any draw of the frame): "testing" on the SD card once the
 * shader is wanted, so that a lock at its first draws leaves the marker; "unused" again if it is no longer wanted
 * before it was ever drawn. */
static void PLAT_COLD shader_test_arm(ShaderTest *t, int wanted) {
    if (wanted && !t->armed && !t->hung && t->testFrame == -1) {
        shader_test_write(t, "testing"); // On the SD card before the walk may draw with it (DKR_MTX2_RACE_ARM)
        __sync_synchronize();
        t->armed = 1;
    } else if (!wanted && t->armed && t->testFrame == -1) {
        t->armed = 0;
        shader_test_write(t, "unused");
    }
}

/* At its draws, in the middle of building a frame: only notes it (no SD card access there, plan 5c). */
static inline void shader_test_used(ShaderTest *t) {
    if (__builtin_expect(t->testFrame == -1, 0)) {
        t->testFrame = sFrameCount;
        t->pending = !t->armed;
        plat_log("%s: first drawn (frame %d, program switch mode %d)", t->what, sFrameCount, t->mode);
    }
}

static void shader_test_drawn(ShaderTest *t, int frame) {
    if (__builtin_expect(t->pending, 0)) {
        t->pending = 0;
        t->armed = 1;
        shader_test_write(t, "testing");
    }
    if (t->testFrame >= 0 && frame >= t->testFrame + TRANSFORM_TEST_FRAMES) {
        t->testFrame = -2;
        shader_test_write(t, "passed");
        plat_log("%s: %d frames drawn, the shader works on this console", t->what, TRANSFORM_TEST_FRAMES);
    }
}

static void model_programs_frame_drawn(int frame) {
    shader_test_drawn(&sSlimTest, frame);
    shader_test_drawn(&sWaveTest, frame);
    shader_test_drawn(&sMtx2Test, frame);
    water2_frame_drawn(frame);
}

/* Whether a program of the blob has transform.v.pica's uniforms at transform.v.pica's registers. */
static int PLAT_COLD same_uniforms(shaderProgram_s *p) {
    static const char *const sNames[] = { "eye", "mtx", "camoff", "texa", "texc", "texb", "fogp" };
    int i;
    for (i = 0; i < (int) (sizeof(sNames) / sizeof(sNames[0])); i++) {
        int a = shaderInstanceGetUniformLocation(sProgramT.vertexShader, sNames[i]);
        int b = shaderInstanceGetUniformLocation(p->vertexShader, sNames[i]);
        if (a < 0 || a != b) {
            return 0;
        }
    }
    return 1;
}

/*
 * The wave shader's uniforms (waves.v.pica: its tables in stab rows 0..49, the tile's four in rows 50..53; gfx_backend.h
 * gfxb_wave_*). stab is shared with the sprite table program (the blob has room for one 75-row table beside the 60 Hz
 * picture's uniforms), which rewrites it on each of its draws, so draw_table_gpu marks the wave tables and tile as
 * needing writing again. They are written as words when a wave tile is drawn: the tile's four each wave draw, the tables at the first
 * wave draw of a frame (and when they change or a sprite table draw came between), each twice, as the other uniforms
 * are (unif_write_twice). citro3d's copy is kept for after the HOME menu but not marked.
 */
static int sWaveLocTile = -1, sWaveLocTab = -1, sWaveLocSc = -1;
static C3D_FVec sWaveTileVec[4], sWaveTabVec[GFX_WAVE_TABLE_MAX / 4], sWaveScVec[GFX_WAVE_SCALES / 4];
static int sWaveTileNew, sWaveTabFrame = -1, sWaveTabGiven;

static void PLAT_COLD wave_init_uniforms(void) {
    sWaveLocTab = shaderInstanceGetUniformLocation(sProgramW.vertexShader, "stab");
    sWaveLocSc = sWaveLocTab < 0 ? -1 : sWaveLocTab + GFX_WAVE_TABLE_MAX / 4;
    sWaveLocTile = sWaveLocTab < 0 ? -1 : sWaveLocSc + GFX_WAVE_SCALES / 4; // stab rows 50..53 (waves.v.pica)
    if (sWaveLocTab < 0 || sWaveLocTile + 4 > 96 ||
        shaderInstanceGetUniformLocation(sProgramW.vertexShader, "mtx") < 0) {
        sProgramWUsable = 0;
    }
    plat_log("wave shader: uniforms stab %d (scales %d, tile %d)", sWaveLocTab, sWaveLocSc, sWaveLocTile);
}

static void wave_vecs(C3D_FVec *out, const float *in, int count) {
    int i;
    for (i = 0; i < count; i++) {
        out[i].x = in[i * 4 + 0];
        out[i].y = in[i * 4 + 1];
        out[i].z = in[i * 4 + 2];
        out[i].w = in[i * 4 + 3];
    }
}

void gfxb_wave_table(const GfxWaveTable *table) {
    float h[GFX_WAVE_TABLE_MAX];
    int n = table->count < GFX_WAVE_TABLE_MAX ? table->count : GFX_WAVE_TABLE_MAX;
    memset(h, 0, sizeof(h));
    memcpy(h, table->heights, (size_t) (n > 0 ? n : 0) * sizeof(float));
    wave_vecs(sWaveTabVec, h, GFX_WAVE_TABLE_MAX / 4);
    wave_vecs(sWaveScVec, table->scales, GFX_WAVE_SCALES / 4);
    sWaveTabFrame = -1;
    sWaveTabGiven = 1;
}

void gfxb_wave_table_call(void *payload) {
    gfxb_wave_table((const GfxWaveTable *) payload);
}

void gfxb_wave_tile(const float unif[16]) {
    wave_vecs(sWaveTileVec, unif, 4);
    sWaveTileNew = 1;
}

void gfxb_wave_tile_call(void *payload) {
    gfxb_wave_tile((const float *) payload);
}

int gfxb_wave_shader_ok(void) {
    return sProgramWUsable && !sWaveTest.hung && !interp_no_programs(); // (No interpolation delta in waves.v.pica)
}

/* Uniform vectors as words: the start register, then their values (the order citro3d's C3D_FVec keeps). */
static void wave_unif_words(int loc, const C3D_FVec *v, int count) {
    int i;
    for (i = 0; i < count; i++) {
        C3D_FVUnif[GPU_VERTEX_SHADER][loc + i] = v[i];
    }
    GPUCMD_AddWrite(GPUREG_VSH_FLOATUNIFORM_CONFIG, 0x80000000u | (u32) loc);
    GPUCMD_AddWrites(GPUREG_VSH_FLOATUNIFORM_DATA, (const u32 *) v, (u32) count * 4);
}

/* Before a wave draw (model_program_for, the wave program bound): what it needs that the GPU doesn't have yet. */
static void PLAT_COLD wave_uniforms_write(void) {
    int t, tab = sWaveTabFrame != sFrameCount && sWaveTabGiven;
    if (!tab && !sWaveTileNew) {
        return;
    }
    C3Di_UpdateContext(); // citro3d's waiting settings first, so the words land after them
    for (t = 0; t < 2; t++) {
        if (tab) {
            wave_unif_words(sWaveLocTab, sWaveTabVec, GFX_WAVE_TABLE_MAX / 4);
            wave_unif_words(sWaveLocSc, sWaveScVec, GFX_WAVE_SCALES / 4);
        }
        if (sWaveTileNew) {
            wave_unif_words(sWaveLocTile, sWaveTileVec, 4);
        }
    }
    if (tab) {
        sWaveTabFrame = sFrameCount;
    }
    sWaveTileNew = 0;
}

/* At start-up, after init_transform: the slim programs, and what happened with them in earlier runs. */
static void PLAT_COLD init_model_programs(void) {
    shaderProgramInit(&sProgramK);
    shaderProgramInit(&sProgramW);
    sProgramKUsable = sProgramTUsable && sShaderDvlb->numDVLE >= 7 &&
                      shaderProgramSetVsh(&sProgramK, &sShaderDvlb->DVLE[6]) == 0 && same_uniforms(&sProgramK);
    sProgramWUsable = sProgramTUsable && sShaderDvlb->numDVLE >= 8 &&
                      shaderProgramSetVsh(&sProgramW, &sShaderDvlb->DVLE[7]) == 0 && same_uniforms(&sProgramW);
    if (sProgramWUsable) {
        wave_init_uniforms();
    }
    shaderProgramInit(&sProgram2);
    sProgram2Usable = sProgramTUsable && sShaderDvlb->numDVLE >= 9 &&
                      shaderProgramSetVsh(&sProgram2, &sShaderDvlb->DVLE[8]) == 0 && same_uniforms(&sProgram2);
    if (sProgram2Usable) {
        int stab = shaderInstanceGetUniformLocation(sProgram2.vertexShader, "stab");
        sMtx2Loc = stab < 0 ? -1 : stab + 54;
        if (sMtx2Loc < 0 || sMtx2Loc + 4 > 96) {
            sProgram2Usable = 0;
        }
    }
    plat_log("slim shaders: track %s, waves %s, two matrices %s (stab row %d)", sProgramKUsable ? "found" : "NOT usable",
             sProgramWUsable ? "found" : "NOT usable", sProgram2Usable ? "found" : "NOT usable", sMtx2Loc);
    sProgSwitchMode = plat_switch("DKR_PROG_SWITCH", PROG_SWITCH_DEFAULT);
    if (sProgSwitchMode < 0 || sProgSwitchMode > PROG_SWITCH_LAST) {
        sProgSwitchMode = PROG_SWITCH_DEFAULT;
    }
    sMtx2RaceArm = plat_switch("DKR_MTX2_RACE_ARM", 1) != 0; // (Before the marker is read: whether a pass is kept)
    shader_test_read(&sSlimTest, sProgSwitchMode);
    shader_test_read(&sWaveTest, sProgSwitchMode);
    shader_test_read(&sMtx2Test, sProgSwitchMode);
    init_water2();
}

/* Whether a switch between p and transform.v.pica can be the light one (DKR_PROG_SWITCH=1): the same shader code (one
 * DVLP, so no code upload), no geometry shader on either, and the same outputs (outmap mask, mode, clock and all 8
 * outmap words), so the only program set-up words that differ are the entry point. */
static int PLAT_COLD light_ok(const shaderProgram_s *p) {
    const DVLE_s *a, *b;
    int i;
    if (p == NULL || p->vertexShader == NULL || sProgramT.vertexShader == NULL || p->geometryShader != NULL ||
        sProgramT.geometryShader != NULL) {
        return 0;
    }
    a = p->vertexShader->dvle;
    b = sProgramT.vertexShader->dvle;
    if (a == NULL || b == NULL || a->dvlp != b->dvlp || a->outmapMask != b->outmapMask || a->outmapMode != b->outmapMode ||
        a->outmapClock != b->outmapClock) {
        return 0;
    }
    for (i = 0; i < 8; i++) {
        if (a->outmapData[i] != b->outmapData[i]) {
            return 0;
        }
    }
    return 1;
}

static void PLAT_COLD prog_light_init(void) {
    sProgLight[PROG_T] = sProgramTUsable;
    sProgLight[PROG_K] = sProgramTUsable && sProgramKUsable && light_ok(&sProgramK);
    sProgLight[PROG_W] = sProgramTUsable && sProgramWUsable && light_ok(&sProgramW);
    sProgLight[PROG_2] = sProgramTUsable && sProgram2Usable && light_ok(&sProgram2);
    sProgLight[LIGHT_I] = sProgramTUsable && sProgramI.vertexShader != NULL && light_ok(&sProgramI);
    sProgLight[LIGHT_P] = sProgramTUsable && light_ok(&sProgram);
    sProgLight[LIGHT_ST] = sProgramTUsable && sSpriteTableUsable && light_ok(&sProgramST);
    plat_log("program switch: light for track %d, waves %d, two matrices %d, 60 Hz picture %d, pass-through %d, sprite "
             "table %d",
             sProgLight[PROG_K], sProgLight[PROG_W], sProgLight[PROG_2], sProgLight[LIGHT_I], sProgLight[LIGHT_P],
             sProgLight[LIGHT_ST]);
}

/* The light flag of a program (sProgLight), 0 for one not known here. */
static int prog_light_of(const shaderProgram_s *p) {
    return p == &sProgramT    ? sProgLight[PROG_T]
           : p == &sProgramK  ? sProgLight[PROG_K]
           : p == &sProgramW  ? sProgLight[PROG_W]
           : p == &sProgram2  ? sProgLight[PROG_2]
           : p == &sProgramI  ? sProgLight[LIGHT_I]
           : p == &sProgram   ? sProgLight[LIGHT_P]
           : p == &sProgramST ? sProgLight[LIGHT_ST]
                              : 0;
}

/*
 * Binds p now, inside the frame being built, the light way (DKR_PROG_SWITCH=1): citro3d binds it (its bookkeeping:
 * the context's program, constants and bool uniforms marked), but its program set-up (shaderProgramConfigure) and
 * AttrInfo are not written unless they were already waiting for another reason; the constants and bool uniforms go out
 * (C3Di_UpdateContext), then the entry point and the constants once more each, twice in all, as every switch setting
 * is. The context's program is p, so a later full bind (frame start, HOME menu return) still configures it all.
 * DKR_PROG_SWITCH_BREAK (K6, host check only): the entry point left out, which the replay's state compare must report.
 * 0: the old program or p can't be switched the light way, or citro3d wants a code upload (nothing done then).
 */
static int PLAT_COLD prog_bind_light(shaderProgram_s *p) {
    const u32 keep = (1u << 8) | (1u << 2); // citro3d's C3DiF_Program, C3DiF_AttrInfo
    const u32 code = (1u << 11) | (1u << 12); // C3DiF_VshCode, C3DiF_GshCode
    static int sBreak = -1;
    const shaderProgram_s *old = (const shaderProgram_s *) __C3D_Context.program;
    shaderInstance_s *vs = p->vertexShader;
    u32 pending, entry;
    int t, i;
    if (old == p) {
        return 1;
    }
    if (!prog_light_of(p) || !prog_light_of(old) || (__C3D_Context.flags & code) != 0) {
        return 0;
    }
    if (sBreak < 0) {
        sBreak = plat_switch("DKR_PROG_SWITCH_BREAK", 0) != 0;
    }
    pending = __C3D_Context.flags & keep;
    C3D_BindProgram(p);
    if ((__C3D_Context.flags & code) != 0) {
        return -1; // (Not reached with one DVLP: the caller does the full set-up then)
    }
    __C3D_Context.flags &= ~keep | pending;
    C3Di_UpdateContext();
    entry = 0x7FFF0000u | (vs->dvle->mainOffset & 0xFFFF);
    for (t = 0; t < 2; t++) {
        if (!sBreak) {
            GPUCMD_AddWrite(GPUREG_VSH_ENTRYPOINT, entry);
        }
        for (i = 0; i < vs->numFloat24Uniforms; i++) {
            GPUCMD_AddIncrementalWrites(GPUREG_VSH_FLOATUNIFORM_CONFIG, (u32 *) &vs->float24Uniforms[i], 4);
        }
    }
    sProgStats[5]++;
    return 1;
}

/* Binds a program that isn't a model program's switch (the sprite table's and sprite GS's returns, ...) the light way
 * when DKR_PROG_SWITCH=1 allows, else citro3d's way (C3D_BindProgram + C3Di_UpdateContext). */
static void PLAT_COLD prog_bind_now(shaderProgram_s *p) {
    int r = sProgSwitchMode == 1 ? prog_bind_light(p) : 0;
    if (r == 0) {
        C3D_BindProgram(p);
    }
    if (r <= 0) {
        C3Di_UpdateContext(); // (citro3d's order: the program set-up, then the attribute set-up)
        if (sProgSwitchMode >= 3) {
            gPlatCounters[PLAT_COUNTER_PROG_FULL]++;
        }
    }
}

void gfxb_model_mtx2(const float m[4][4]) {
    memcpy(sMtx2, m, sizeof(sMtx2));
}

void gfxb_model_mtx2_call(void *payload) {
    gfxb_model_mtx2((const float(*)[4]) payload);
}

int gfxb_model_mtx2_ok(void) {
    sMtx2Asked = 1; // (DKR_MTX2_RACE_ARM: the next frame start arms the marker)
    // (No interpolation delta in transform2.v.pica)
    return shader_marker_may_draw(sProgram2Usable && !interp_no_programs(), sMtx2Test.hung, sMtx2RaceArm,
                                  sMtx2Test.armed, sMtx2Test.testFrame);
}

/* The two-matrix program's marker when a hang marker left it off this start (bench reports), else NULL. */
const char *gfxb_mtx2_left_off(void) {
    return sProgram2Usable && sMtx2Test.hung ? sMtx2Test.file[sMtx2Test.mode > 0 ? sMtx2Test.mode : 0] : NULL;
}

static const char *sprite_table_left_off(void);
static const char *sprite_gs_left_off(void);

/* GPU freeze ladder 2 (port_autorun.c ladder_race_problem): the marker file that left a shader off (a console lock
 * in an earlier run of this DKR_PROG_SWITCH mode, or of this sprite GS cap), else NULL. which: GFX_SHADER_*. */
const char *gfxb_shader_left_off(int which) {
    const ShaderTest *t = which == GFX_SHADER_SLIM ? &sSlimTest : which == GFX_SHADER_WAVES ? &sWaveTest : NULL;
    if (which == GFX_SHADER_MTX2) {
        return gfxb_mtx2_left_off();
    }
    if (which == GFX_SHADER_TABLE) {
        return sprite_table_left_off();
    }
    if (which == GFX_SHADER_GS) {
        return sprite_gs_left_off();
    }
    return t != NULL && t->hung ? t->file[t->mode > 0 ? t->mode : 0] : NULL;
}

/* Before a two-matrix draw (model_draw_begin, after set_model_uniforms gave the camera offset): the second matrix's
 * four rows, mapped to the 3DS screen and moved by the same camera offset as the first (set_model_uniforms), written
 * twice as the other uniforms are. */
/*
 * P84 B (DKR_MTX2_MEMO, default 1): a kart's draws share one second matrix, so it is written only when it, the camera
 * offset or the 3D width changed since it was last written, or something else wrote over its stab rows since (the
 * sprite table program rewrites all of stab: draw_table_gpu forgets the memo), or a new frame began (the HOME menu,
 * a GPU reset). The waves use stab rows 0..53 only. DKR_MTX2_MEMO_CHECK=1: every memo hit works the rows out anyway
 * and compares them with what the GPU holds in those rows (sMtx2Gpu, which the sprite table's writes update too); a
 * difference is counted ("second matrix memo: N wrong") and the rows are written. =2 breaks the memo on purpose (rule
 * K6): the sprite table no longer forgets it, so a frame with a sprite table draw between two kart draws must report
 * WRONG.
 */
static int sMtx2MemoOn = 1, sMtx2MemoValid, sMtx2MemoCheck;
static float sMtx2MemoIn[4][4], sMtx2MemoScale;
static double sMtx2MemoCam[3];
static unsigned int sMtx2MemoHits, sMtx2MemoWrites, sMtx2MemoWrong, sMtx2MemoLogFrame;

/* What the GPU holds in the second matrix's rows as far as the check knows: written by mtx2_uniforms_write and by the
 * sprite table (mtx2_rows_seen), so the check sees a sprite table's rows that the memo missed. */
static C3D_FVec sMtx2Gpu[4];

static void mtx2_rows_seen(int first, const C3D_FVec *rows, int count) {
    int k;
    if (sMtx2Loc < 0) {
        return;
    }
    for (k = 0; k < 4; k++) {
        int at = sMtx2Loc + k - first;
        if (at >= 0 && at < count) {
            sMtx2Gpu[k] = rows[at];
        }
    }
}

static inline void mtx2_memo_forget(int bySpriteTable) {
#ifndef PORT_RELEASE
    if (bySpriteTable && sMtx2MemoCheck == 2) {
        return; // Broken on purpose (K6)
    }
#else
    (void) bySpriteTable;
#endif
    sMtx2MemoValid = 0;
}

/* The second matrix's four uniform rows: mapped to the 3DS screen, moved by the last model draw's camera offset. */
static void mtx2_rows(C3D_FVec v[4]) {
    double rows[4][4];
    int r, k;
    for (r = 0; r < 4; r++) {
        rows[0][r] = sMtx2[r][1];
        rows[1][r] = -(double) sMtx2[r][0] * sScale3D;
        rows[2][r] = 0.5 * ((double) sMtx2[r][2] - sMtx2[r][3]);
        rows[3][r] = sMtx2[r][3];
    }
    for (k = 0; k < 4; k++) {
        double tr = rows[k][3] + sLastCam[0] * rows[k][0] + sLastCam[1] * rows[k][1] + sLastCam[2] * rows[k][2];
        v[k].x = (float) rows[k][0];
        v[k].y = (float) rows[k][1];
        v[k].z = (float) rows[k][2];
        v[k].w = (float) tr;
    }
}

static void PLAT_COLD mtx2_uniforms_write(void) {
    C3D_FVec v[4];
    int t, hit;
    hit = sMtx2MemoOn && sMtx2MemoValid && sMtx2MemoScale == sScale3D && sMtx2MemoCam[0] == sLastCam[0] &&
          sMtx2MemoCam[1] == sLastCam[1] && sMtx2MemoCam[2] == sLastCam[2] &&
          memcmp(sMtx2MemoIn, sMtx2, sizeof(sMtx2)) == 0 && (!sInterpRows || interp_mtx2_same());
    if (hit && !sMtx2MemoCheck) {
        sMtx2MemoHits++;
        return;
    }
    mtx2_rows(v);
    if (hit) {
        // DKR_MTX2_MEMO_CHECK: the memo said skip; the GPU must already have these rows
        if (memcmp(v, sMtx2Gpu, sizeof(v)) == 0) {
            sMtx2MemoHits++;
            plat_check_report("second matrix memo", 0);
            return;
        }
        sMtx2MemoWrong++;
        plat_check_report("second matrix memo", 1); /* the race's checks_run / checks_wrong (CSV "chk" cells) */
    }
    C3Di_UpdateContext(); // citro3d's waiting settings first, so the words land after them
    for (t = 0; t < 2; t++) {
        if (__builtin_expect(sKcCap, 0)) {
            kc_note_words(KC_SRC_MTX2, gpuCmdBuf + gpuCmdBufOffset); // P84 s7 #2: patched when the kart's words are copied
        }
        if (__builtin_expect(sInterpRows, 0)) {
            interp_note_mtx2(gpuCmdBuf + gpuCmdBufOffset); // DKR_INTERP60_ROWS: the in-between picture's rows
        }
        wave_unif_words(sMtx2Loc, v, 4);
    }
    memcpy(sMtx2Gpu, v, sizeof(v));
    memcpy(sMtx2MemoIn, sMtx2, sizeof(sMtx2));
    sMtx2MemoCam[0] = sLastCam[0], sMtx2MemoCam[1] = sLastCam[1], sMtx2MemoCam[2] = sLastCam[2];
    sMtx2MemoScale = sScale3D;
    sMtx2MemoValid = 1;
    sMtx2MemoWrites++;
}

/* Once a frame (gfxb_start_frame): forgets the memo, and logs its counts now and then. */
static void mtx2_memo_frame(void) {
    sMtx2MemoValid = 0;
    if (++sMtx2MemoLogFrame % 900 == 0 && sMtx2MemoHits + sMtx2MemoWrites != 0) {
        plat_log("second matrix memo: %u written, %u skipped, %u wrong%s", sMtx2MemoWrites, sMtx2MemoHits,
                 sMtx2MemoWrong, sMtx2MemoCheck ? (sMtx2MemoCheck == 2 ? " (check, broken on purpose)" : " (check)") : "");
    }
}

/* Binds a model program now, inside the frame being built, and writes its settings twice. */
/* PROG_T is the frame's program (sProgBase: transform.v.pica, or interp.v.pica in a 60 Hz picture frame). How it is
 * written: DKR_PROG_SWITCH (sProgSwitchMode, see above). */
static void PLAT_COLD model_program(int prog) {
    shaderProgram_s *p = prog == PROG_K ? &sProgramK : prog == PROG_W ? &sProgramW : prog == PROG_2 ? &sProgram2 : sProgBase;
    int light = 0;
    if (sProgSwitchMode == 2 && sSlots[sRec].numParts < MAX_LIST_PARTS - 2) {
        // Diagnosis: the GPU finishes everything so far (vertices flushed for its first part) before the switch.
        flush_new_vertices();
        split_command_list();
        sProgStats[6]++;
    }
    if (sProgSwitchMode == 1) {
        light = prog_bind_light(p);
    }
    if (light <= 0) {
        if (light == 0) {
            C3D_BindProgram(p);
        }
        C3Di_UpdateContext();
        if (sProgSwitchMode != 4) { // (4: once, as citro3d writes it)
            // citro3d's C3DiF_Program: the program's settings (not its code) once more. Mode 3 marks C3DiF_AttrInfo
            // with it, as C3D_BindProgram does, so that the attribute set-up follows the program set-up again: by
            // itself the program set-up leaves the fourth shader unit expecting one input attribute (DKR_PROG_SWITCH
            // above), which is what modes 0 and 2 drew with.
            __C3D_Context.flags |= sProgSwitchMode == 3 ? (1u << 8) | (1u << 2) : 1u << 8;
            C3Di_UpdateContext();
        }
        if (sProgSwitchMode >= 3) {
            gPlatCounters[PLAT_COUNTER_PROG_FULL]++;
        }
    }
    if (prog != PROG_T) {
        // (GPU freeze ladder 2: a row whose shader was never switched to proved nothing, port_autorun.c)
        gPlatCounters[prog == PROG_K ? PLAT_COUNTER_PROG_SLIM : prog == PROG_W ? PLAT_COUNTER_PROG_WAVES
                                                                              : PLAT_COUNTER_PROG_MTX2]++;
    }
    sProgCur = prog;
    sProgFirst = 1;
    sProgStats[0]++;
    sProgFrameSwitches++;
}

/* The program a model draw uses (model_draw_begin), bound if it isn't. */
static inline void model_program_for(const GfxModelParams *params) {
    int want = PROG_T;
    if (__builtin_expect(params->pad[1] != GFX_MODEL_PROG_ANY, 0)) {
        if (sInterpBound) {
            // A 60 Hz picture frame: the slim programs have no interpolation delta, so the frame's program draws it
            // (the walk doesn't tag wave or two-matrix draws while DKR_INTERP60 is on: gfxb_wave_shader_ok).
            sProgStats[7]++;
        } else if (params->pad[1] == GFX_MODEL_PROG_WAVES) {
            want = PROG_W;
            sProgStats[2]++;
            shader_test_used(&sWaveTest);
        } else if (params->pad[1] == GFX_MODEL_PROG_MTX2) {
            want = PROG_2;
            sProgStats[4]++;
            shader_test_used(&sMtx2Test);
        } else if (sSlimOn && !params->pad[0]) {
            want = PROG_K;
            sProgStats[1]++;
            shader_test_used(&sSlimTest);
        } else if (sSlimOn) {
            sProgStats[3]++;
        }
    }
    if (__builtin_expect(want != sProgCur, 0)) {
        model_program(want);
    }
    if (__builtin_expect(want == PROG_W, 0)) {
        wave_uniforms_write();
    }
}

/* At the start of a frame (with transform_frame_start): transform.v.pica bound again, this frame's slim switch, and
 * the counts every 600 frames. */
static void model_programs_frame_start(void) {
    if (sTransformOn && sProgCur != PROG_T) {
        C3D_BindProgram(sProgBase); // Before the frame's first draw, in a new command list: the full set-up
    }
    sProgCur = PROG_T;
    water2_frame_start();
    if (sProgSwitchMode != sSlimTest.mode) { // DKR_PROG_SWITCH changed (a bench race): that mode's markers
        shader_test_read(&sSlimTest, sProgSwitchMode);
        shader_test_read(&sWaveTest, sProgSwitchMode);
        shader_test_read(&sMtx2Test, sProgSwitchMode);
    }
    sSlimOn = sSlimWanted && sProgramKUsable && !sSlimTest.hung && sTransformOn && !sInterpBound;
    shader_test_arm(&sSlimTest, sSlimOn);
    shader_test_arm(&sWaveTest, sWaveSwitchOn && sProgramWUsable && sTransformOn && !interp_no_programs());
    {
        // DKR_MTX2_RACE_ARM: armed only once the walk asked for it (and kept armed until drawn), not from start-up
        int asked = sMtx2Asked || sMtx2Test.armed;
        sMtx2Asked = 0;
        shader_test_arm(&sMtx2Test, shader_marker_arm_wanted(sMtx2SwitchOn && sProgram2Usable && sTransformOn &&
                                                                 !interp_no_programs(),
                                                             sMtx2RaceArm, asked));
    }
    if (sProgFrameSwitches > sProgMaxFrame) {
        sProgMaxFrame = sProgFrameSwitches;
    }
    sProgFrameSwitches = 0;
    if (sFrameCount % 600 == 0 && (sProgStats[0] | sProgStats[1] | sProgStats[2] | sProgStats[7]) != 0) {
        plat_log("slim shaders: %u program switches (most %u in a frame; %u light, %u after a list split; switch mode "
                 "%d), %u slim track draws, %u wave draws, %u track draws lit (left to the transform shader), %u "
                 "two-matrix kart draws, %u left to the 60 Hz picture's program, in 600 frames",
                 sProgStats[0], sProgMaxFrame, sProgStats[5], sProgStats[6], sProgSwitchMode, sProgStats[1],
                 sProgStats[2], sProgStats[3], sProgStats[4], sProgStats[7]);
        memset(sProgStats, 0, sizeof(sProgStats));
        sProgMaxFrame = 0;
    }
}

/* Whether the frame may be in 3D: the setting on (or forced by DKR_STEREO3D=2, the switch bench's 3D races) and the
 * slider up. */
static int stereo_wanted(float slider) {
    int setting = plat_switch("DKR_STEREO3D", sStereoSetting);
    return setting != 0 && (slider > 0.0f || setting == 2);
}

/* Whether the walk may see a 3D frame: with the two-core renderer sStereo is the backend's, up to two frames behind,
 * so the slider is read here too, and a raised slider counts before the backend turns 3D on. */
static int stereo_maybe(void) {
    return sStereo || (gfx_split_active() && stereo_wanted(osGet3DSliderState()));
}

/*
 * Whether the walk may drop back faces itself (P40). Not with DKR_NO_CULL. In 3D each eye's offset can turn a nearly
 * edge-on triangle round, so the walk only culls there with DKR_STEREO_CULL (Old 3DS 3D work, 2026-11-09), testing
 * both eyes (gfxb_cpu_cull_margin); without it, not at all, as before.
 */
int gfxb_cpu_cull_ok(void) {
    static int noCull = -1;

    if (noCull < 0) {
        noCull = plat_getenv("DKR_NO_CULL") != NULL;
    }
    // (Old 3DS default since build 11, with the fast 3D frame: Bench 35 run 110, Whale Bay 1% low 25.2 without it and
    // 29.6 with it, GPU 25.1 against 16.9 ms; =0 is the walk leaving every back face to the GPU in 3D, as before)
    return !noCull && (!stereo_maybe() || plat_switch("DKR_STEREO_CULL", plat_old_3ds()) != 0);
}

/*
 * The walk's both-eyes back face test (DKR_STEREO_CULL). An eye's offset moves a vertex's screen position (shader
 * eye uniform: pos.y += mul * w + add, write_eye) by add = -+sEyeSep * sEyeConv in clip units, the mul * w part
 * leaving the triangle's facing as it is. In the walk's clip x that is add / sScale3D (to_screen). So the most any
 * eye moves x by is sep * conv / scale, taken here at its largest for the frame (slider up, the manual convergence,
 * which auto convergence never exceeds, the narrow 4:3 scale), as the walk may run a frame ahead of the backend.
 * 0 when the frame can't be in 3D: the plain test.
 */
float gfxb_cpu_cull_margin(void) {
    float sep, conv;
    if (!stereo_maybe()) {
        return 0.0f;
    }
    sep = stereo_max_sep() * sTuning[STEREO_DEPTH] / 100.0f;
    conv = sBaseConv * sTuning[STEREO_CONV] / 100.0f;
    return 1.125f * sep * conv / NARROW;
}

int gfxb_gpu_transform(void) {
    return sTransformOn;
}

/*
 * The experimental switches the switch bench (roadmap P29) flips between races, read again at the start of a frame
 * when one changes: DKR_GPU_SPLIT (command list splits before blended draws, P19; 0 off, the default, 1 before
 * blending, 2 on every state change; see drain_before_draw), DKR_LINE_WATCH and DKR_RECENT_FRAMES (the white-line
 * diagnostics, P28), DKR_EARLY_DEPTH (the early depth test, P20), DKR_SVC_FLUSH (cache flushes as a system call,
 * P24, see gpu_flush) and DKR_DEPTH_FILL (the depth clear as a memory fill, P18, on by default on a New 3DS, see
 * gfxb_clear_depth). DKR_TEX_VRAM (P17) is read when a texture is made instead, as the switch bench sets it while a
 * level loads its textures.
 */
static int sSwitchEpoch = -1;
static int sSplitMode, sEarlyDepth, sDepthFill;
static int sFillWait;          // DKR_FILL_WAIT: the frame's memory fills finish before its command list starts (fill_wait)
static int sCheckBandSafe = 1; // DKR_CHECK_BAND: gfxb_model_check's band, the narrowest the next frame may need
static int sDrawLean; // DKR_DRAW_LEAN: the one-pass draw, see gfxb_draw_indexed
static void set_frame_band(void);
static int sFastState = 1; // DKR_FAST_STATE (roadmap P23): the cheaper per-draw settings path
static int sFastClip = 1;  // DKR_FAST_CLIP (roadmap P22): triangles wholly beyond the band dropped, not clipped
static int sBackendLoadMs; // DKR_BACKEND_LOAD: milliseconds of busy waiting at each frame end (tunnel bench)
static int sDrawParts;     // DKR_DRAW_PARTS: time each draw's parts while the profiler is on (gfxb_draw_indexed)

static int sInterpWanted;
static void interp_read_switches(void);
static void read_switches(void) {
    int recent, i;
    if (sSwitchEpoch == gPlatSwitchEpoch) {
        return;
    }
    sSwitchEpoch = gPlatSwitchEpoch;
    sSplitMode = plat_switch("DKR_GPU_SPLIT", 0);
    sLineWatch = plat_switch("DKR_LINE_WATCH", 0);
    sEarlyDepth = plat_switch("DKR_EARLY_DEPTH", 0) != 0;
    // On by default on an Old 3DS only (switch bench #241: with the renderer on the system core the GPU service's
    // flushes are slow there). The New 3DS's #176 showed no difference.
    sSvcFlush = plat_switch("DKR_SVC_FLUSH", plat_old_3ds()) != 0;
    // Off on an Old 3DS: switch bench run 22 (v46) counted no Jungle Falls tunnel flashes in two races with the depth
    // clear drawn, 5-11 in every other pair (#306: walls and ceiling missing for a frame or two).
    sDepthFill = plat_switch("DKR_DEPTH_FILL", !plat_old_3ds()) != 0;
    // On by default on both consoles. The Old 3DS since run 54 (with the native track: -0.7 ms game core and -1.0 ms
    // renderer core against the usual races, the best of the native track rows); the New 3DS since 2026-12-01 (thread
    // "Code intro line fix for New 3DS": the line flashing at the left of the title intro's Banjo flyby is the fill
    // race below fill_wait; bench #570 found the wait cheap there). DKR_FILL_WAIT=0 is the old way.
    sFillWait = plat_switch("DKR_FILL_WAIT", 1) != 0;
    sFillRace = plat_switch("DKR_FILL_RACE", 1) != 0; // gpu_cuts.inc: the frames that still race (fill_race_take)
    sCheckBandSafe = plat_switch("DKR_CHECK_BAND", 1) != 0;
    sBackendLoadMs = plat_switch("DKR_BACKEND_LOAD", 0);
    sFastState = plat_switch("DKR_FAST_STATE", 1) != 0;
    // P57 E step 2: the frame start/end cuts (see fe_store)
    sFeFlush = plat_switch("DKR_FE_FLUSH", 0);
    sFeFlushCheck = plat_switch("DKR_FE_FLUSH_CHECK", 1);
    sFePresent = plat_switch("DKR_FE_PRESENT_EVENT", 0) != 0;
    sFePresentCheck = plat_switch("DKR_FE_PRESENT_CHECK", 1);
    sFePresentProbe = plat_switch("DKR_FE_PRESENT_PROBE", 0) != 0;
    // Old 3DS default 1 (Confirm bench run 77 on 5972fdd: renderer core -2.8..-3.7 ms on Whale Bay and Jungle Falls,
    // game core tie, queue check ok in 30 of 30 races). DKR_FE_QUEUE_HELPER=0 in env.txt brings back the renderer's
    // own queue start. New 3DS, host and PC keep 0. Flush and present stay off: they lost in run 77.
    sFeHelper = plat_switch("DKR_FE_QUEUE_HELPER", plat_old_3ds() ? 1 : 0);
    sFeQueueCheck = plat_switch("DKR_FE_QUEUE_CHECK", 1);
    if (sFeFlush || sFePresent || sFeHelper) {
        plat_log("frame start/end cuts: flush %s, present wait %s, queue start %s",
                 sFeFlush == 2 ? "merged, clean only" : sFeFlush ? "merged" : "per part",
                 sFePresent ? "on the VBlank event" : "polled",
                 sFeHelper == 1 ? "game core helper above the game" : sFeHelper ? "game core helper below the game"
                                                                       : "renderer");
    }
    sColourFill = -1; // gpu_cuts.inc: DKR_COLOUR_FILL, DKR_GPU_TIMELINE, DKR_GPU_KINDS and DKR_FB_VRAM read again
    sTimeline = -1;
    sGpuKinds = -1;
    sFbVram = -1;
    sTexCacheKeep = -1;
    sSkipInvisible = -1;
    sSkipKinds = -1;
    sGpuDraws = -1;
    sRectFill = -1;
    sXluAlphaTest = -1;
    sFillEdgeStrip = -1;
    // Re-read on their next use (the head flicker bench switches them between races).
    sFull = -1;
    sStateCache = -1;
    sIndexed = -1;
    sNoCull = -1;  // DKR_NO_CULL and the fog mode too (head flicker bench)
    sFlashWatch = -1; // DKR_FLASH_WATCH
    sFlushMode = -1; // drain_before_draw's settings (DKR_REWRITE, head flicker bench)
    sFogMode = -1;
    sIboAlign = plat_switch("DKR_IBO_ALIGN", 0) != 0;
    sFastClip = plat_switch("DKR_FAST_CLIP", 1) != 0;
    interp_read_switches(); // DKR_INTERP60 (gpu_interp.inc): needs the third top screen buffer and GPU vertex maths
    sTripleWanted = plat_switch("DKR_TRIPLE_BUFFER", !plat_old_3ds()) != 0;
    sTripleInterp = sInterpWanted && !sTripleWanted && plat_switch("DKR_INTERP60_BORROW", 1) != 0;
    sTripleWanted |= sInterpWanted;
    // P93: an Old 3DS's third buffer while frames are at the 60 cap (the mode live, or a bench row's pin).
    sTriple60 = plat_old_3ds() && plat_switch("DKR_O3DS_60_TRIPLE", 0) != 0;
#ifndef PORT_RELEASE
    sTriple60Check = sTriple60 ? plat_switch("DKR_O3DS_60_TRIPLE_CHECK", 0) : 0;
#endif
    // P76 T3D: never on an Old 3DS; New 3DS default since the 3D bench (run 34, #666: 1% low 30 -> 56-58, pace changes
    // 118-162 -> 0-18 a race, renderer core no longer the limit; check 0 wrong of 1,710, K6 caught 1,705 of 1,706).
    sTripleStereo = !plat_old_3ds() && plat_switch("DKR_TRIPLE_STEREO", 1) != 0;
#ifndef PORT_RELEASE
    sTripleCheck = plat_switch("DKR_TRIPLE_STEREO_CHECK", 0);
#endif
    // The lean draw (gfxb_draw_indexed): on by default on an Old 3DS only, until a New 3DS bench has measured it.
    sDrawLean = plat_switch("DKR_DRAW_LEAN", plat_old_3ds()) != 0;
    // Off on an Old 3DS: the five to seven clock reads a draw are system calls there (see the draws' parts below).
    sDrawParts = plat_switch("DKR_DRAW_PARTS", !plat_old_3ds()) != 0;
    // GPU vertex maths (P30) and stereo frames made once (P33): Settings > Picture rows, off by default.
    // The native track (NR4, gfx_rdp.c native_track) draws with GPU vertex maths, whatever DKR_GPU_TRANSFORM says.
    sTransformWanted = plat_switch("DKR_GPU_TRANSFORM", plat_gpu_maths_setting() >= 1) != 0 ||
                       plat_switch("DKR_NATIVE_TRACK", plat_old_3ds()) != 0 ||
                       plat_switch("DKR_NATIVE_GPU", plat_old_3ds()) != 0 || sInterpWanted ||
                       plat_switch("DKR_WAVE_SHADER", 0) != 0; // P65 rank 3: wave tiles need it too
    sUnifTwice = plat_switch("DKR_UNIF_TWICE", 1) != 0;
    sSlimWanted = plat_switch("DKR_TRACK_SLIM", 0) != 0; // P65 5b: the native track's slim shader (model_program_for)
    // How a program switch is written (model_program)
    sProgSwitchMode = plat_switch("DKR_PROG_SWITCH", PROG_SWITCH_DEFAULT);
    if (sProgSwitchMode < 0 || sProgSwitchMode > PROG_SWITCH_LAST) {
        sProgSwitchMode = PROG_SWITCH_DEFAULT;
    }
    sWaveSwitchOn = plat_switch("DKR_WAVE_SHADER", 0) != 0;
    sMtx2SwitchOn = plat_switch("DKR_KART_MTX2", 0) != 0 || plat_switch("DKR_KART_MTX2_CHECK", 0) != 0 ||
                    plat_switch("DKR_KART_KIT", PLAT_KART_KIT_DEFAULT()) != 0 || plat_switch("DKR_KART_KIT_CHECK", 0) != 0; // (P77: the kit
                    // draws its heads with the two-matrix program, so its hang test is armed as with DKR_KART_MTX2)
    sMtx2RaceArm = plat_switch("DKR_MTX2_RACE_ARM", 1) != 0;
    raw_read_switches(); // DKR_RAW_REGS, DKR_RAW_REGS_CHECK
    sMtx2MemoOn = plat_switch("DKR_MTX2_MEMO", 1) != 0; // P84 B
#ifndef PORT_RELEASE
    sMtx2MemoCheck = plat_switch("DKR_MTX2_MEMO_CHECK", 0);
#endif
    // P84 s7 #2: DKR_KART_CHUNK, DKR_KART_CHUNK_CHECK. In a player's build too: this call sat inside the #ifndef
    // above from 985af9a to b0bfa08, so RELEASE=1 builds never turned the Old 3DS's default kart chunks on
    // (found 2026-12-10; port/tools/release_switch_check.py now compares the switches the two builds read).
    kc_read_switches();
    sStereoOnce = plat_switch("DKR_STEREO_ONCE", plat_stereo_once_setting()) != 0;
    // G5g (Old 3DS 3D at 30 fps): a stereo frame made once keeps the 2D frame's fast paths. DKR_RAW_ONCE is read with
    // the raw switches (raw_read_switches). DKR_STEREO_FAST is the four together (each one's default).
    // Old 3DS default since build 11 (owner's OK 2026-12-13), with frames made once (the "stereoonce" setting's Old
    // 3DS default, plat_stereo_once_setting) and the walk's culls in 3D (DKR_STEREO_CULL): Bench 35 run 110 (#715)
    // held a 1% low of 29.6 fps on Whale Bay and Jungle Falls (each eye drawn: 19.3 on Whale Bay); Windmill Plains
    // 20.7 (run 112: still short at high racer triangle counts, with DKR_ONCE_JOIN too). DKR_STEREO_FAST=0 with DKR_STEREO_ONCE=0 and DKR_STEREO_CULL=0
    // is the 3D of 0.3. The New 3DS's 3D is as it was.
    {
        const int fast = plat_switch("DKR_STEREO_FAST", plat_old_3ds()) != 0;
        sKcOnce = plat_switch("DKR_KC_ONCE", fast) != 0;
        sStereoLean = plat_switch("DKR_STEREO_LEAN", fast) != 0;
        sNearFast = plat_switch("DKR_STEREO_NEAR", fast) != 0;
    }
    // Old 3DS default since build 12 (owner's OK 2026-12-13): Bench 35 run 112 (#723), Whale Bay GPU 6-8 ms less and
    // core 1 1-4 ms more, 1% low 29.6 either way, hitches 1 and 4 against 3 and 4; Jungle Falls hitches 2 and 1
    // against 4 and 5. 0 is the four lists. It only acts on 3D frames made once, so the New 3DS's default stays 0.
    sOnceJoin = plat_switch("DKR_ONCE_JOIN", plat_old_3ds());
#ifdef PICA_ALL
    // Off in the PICA_ALL build (user 2026-11-06): test run #430 (4x, 800 pixels) spent 80-100% of its frames at the
    // low resolution after only 0-6 slow anti-aliased frames in 600, the doubled holds keeping it there.
    sAdaptive = plat_switch("DKR_ADAPTIVE_AA", 0);
#else
    sAdaptive = plat_switch("DKR_ADAPTIVE_AA", !plat_old_3ds());
#endif
    recent = plat_switch("DKR_RECENT_FRAMES", 0) != 0;
    if (recent && sRecentCount == 0) {
        allocate_recent_frames();
    }
    if (recent != sRecentOn) {
        for (i = 0; i < sRecentCount; i++) {
            sRecentFrame[i] = -1; // Old pictures, from before it was turned off.
        }
        sRecentOn = recent;
    }
    plat_log("switches: command list split %s, line watch %d, recent frames %s (%d slots), early depth test %s, "
             "settings path %s",
             sSplitMode == 0 ? "off" : sSplitMode == 1 ? "before blending" : "on state changes", sLineWatch,
             sRecentOn ? "on" : "off", sRecentCount, sEarlyDepth ? "on" : "off", sFastState ? "short" : "full");
    plat_log("switches: cache flush by %s, depth clear by %s, textures in VRAM %s, edge trimming %s, draws timed in "
             "parts %s",
             sSvcFlush ? "system call" : "GSP service", sDepthFill ? "memory fill" : "drawing",
             plat_switch("DKR_TEX_VRAM", tex_vram_default()) ? "on" : "off", sFastClip ? "drops what is wholly outside" : "clips all",
             sDrawParts ? "on" : "off");
    plat_log("switches: draw path %s", sDrawLean ? "lean (vertices tested and written in one pass)" : "full");
    plat_log("switches: fills %s, model box check %s", sFillWait ? "finished before the command list" : "queued with it",
             sCheckBandSafe ? "narrowest band" : "last frame's band");
    plat_log("switches: GPU vertex maths %s%s, stereo frames %s", sTransformWanted ? "on" : "off",
             sTransformHung ? " (but it hung before: left off)" : !sProgramTUsable ? " (shader not usable)" : "",
             sStereoOnce ? "made once, drawn twice" : "made for each eye");
    if (sKcOnce || sStereoLean || sNearFast || sRawOnce || sOnceJoin) {
        plat_log("switches: 3D frames made once: raw words %s, kart chunks %s; in 3D the lean draw %s, auto "
                 "convergence notes %s; handed to the GPU as %s",
                 sRawOnce ? "on" : "off", sKcOnce ? "on" : "off", sStereoLean ? "on" : "off",
                 sNearFast ? "only vertices that can change it" : "every vertex",
                 sOnceJoin == 2 ? "one list, broken on purpose" : sOnceJoin ? "one list (DKR_ONCE_JOIN)" : "four lists");
    }
    plat_log("switches: adaptive anti-aliasing %s, top screen buffers %d (in 3D %d%s), queue wake-ups %s, depth %s, "
             "sky %s",
             sAdaptive ? "on" : "off", sTripleWanted ? 3 : 2, sTripleWanted && sTripleStereo ? 3 : 2,
             sTripleCheck == 2 ? ", check broken on purpose" : sTripleCheck ? ", checked" : "",
             plat_switch("DKR_QUEUE_WAKE", !plat_old_3ds()) ? "per queue" : "all threads",
             plat_switch("DKR_DEPTH24", 0) ? "24-bit" : "24-bit + stencil",
             plat_switch("DKR_SKY_LAST", 0) ? "drawn last" : "drawn first");
}

static void walk_publish_consts(void);

#include "gpu_interp.inc" // DKR_INTERP60 (S8 / P39): the 60 Hz picture
/*
 * P57 E (gfx_backend.h GFXB_FPART_*, DKR_FRAME_PARTS default 1): the frame start and end in named parts, on the
 * backend mix's timed frames only (an Old 3DS's 1 in 8). Each mark adds the span since the last to its part, so the
 * parts cover the two functions end to end; gfx_split.c checks their sum against its own "frame start/end" bucket.
 */
volatile int gGfxbFramePartsOn;
static int sFpOn;
static unsigned long long sFpLast, sFpTicks[GFXB_FPART_COUNT];
static unsigned int sFpFrames, sFpReads, sFpListParts;

static inline void fpart(int part) {
    unsigned long long now;
    if (__builtin_expect(!sFpOn, 1)) {
        return;
    }
    now = plat_ticks();
    sFpTicks[part] += now - sFpLast;
    sFpLast = now;
    sFpReads++;
}

void gfxb_frame_parts_totals(unsigned long long ticks[GFXB_FPART_COUNT], unsigned int *frames, unsigned int *reads,
                             unsigned int *listParts) {
    memcpy(ticks, sFpTicks, sizeof(sFpTicks)); // (another core's: a torn value is one rough frame)
    *frames = sFpFrames;
    *reads = sFpReads;
    *listParts = sFpListParts;
}

/* Graphics upgrades: the linear memory left, for the walk's larger texture copies (read once a frame here, on the
 * renderer's thread, so the walk's thread never walks the allocator's lists). */
static volatile unsigned int sTextureRoomKb = ~0u;
unsigned int gfxb_texture_room_kb(void) {
    return sTextureRoomKb;
}

#if PLAT_DEBUG_TOOLS
/* Test run > Crash report check (panic_check.h): one command more than the GPU queue holds, as Bench 38 once queued by
 * mistake, from the same place in the frame. The commands are copies between two halves of a small buffer. */
static volatile int sPanicCheck;
PLAT_COLD void gfxb_panic_check(void) {
    sPanicCheck = 1;
}

PLAT_COLD static void panic_check_overfill(void) {
    u8 *buffer = linearAlloc(256);
    int i, n = __C3D_Context.gxQueue.maxEntries + 1;
    sPanicCheck = 0;
    if (buffer == NULL) {
        plat_status("Crash report check: no memory, not run");
        return;
    }
    plat_log("crash report check: overfilling the GPU queue (%d entries) on purpose", n - 1);
    for (i = 0; i < n; i++) {
        GX_TextureCopy((u32 *) buffer, 0, (u32 *) (buffer + 128), 0, 128, GX_TRANSFER_RAW_COPY(1));
    }
    plat_status("Crash report check: FAIL, libctru did not stop"); // The buffer is left to the GPU
}
#endif

void gfxb_start_frame(void) {
    FrameSlot *slot;
    int rawEarly, awayStop;
    mtx2_memo_frame(); // P84 B
    sTextureRoomKb = (unsigned int) (linearSpaceFree() / 1024);
    sFpOn = gGfxbFramePartsOn && plat_switch("DKR_FRAME_PARTS", 1) != 0;
    if (sFpOn) {
        sFpLast = plat_ticks();
        sFpReads++;
    }
#if PLAT_DEBUG_TOOLS
    // P56 K2 (DKR_PMU): the renderer's core counted once a frame, when it is not the game's (a New 3DS's renderer, or
    // an Old 3DS's two-core renderer backend on the system core). Once a frame: a few system calls.
    if (__builtin_expect(plat_pmu_on() != 0, 0) && svcGetProcessorID() != 0) {
        plat_pmu_frame(PLAT_PMU_RENDER);
    }
#endif
    plat_vfp_frame("renderer backend"); // P60 A2: logs the VFP mode once; DKR_VFP_RUNFAST
    // DKR_HOME_SAFE (plat_3ds.c): the HOME menu or sleep waited out before anything here touches the GPU (a pending
    // capture, a screen mode change). Work already handed to the GPU is finished by citro3d's own HOME hook.
    // DKR_HOME_QUEUE (A3, proposals/3ds-code-review-0.4.md; default 1 both consoles, 0 = builds 16-18): that hook also
    // stops citro3d's GPU queue, and nothing starts it before this frame's end. An overlapped frame then queued
    // promote_textures' copies (up to 16) that never ran: C3D_FrameBegin at the frame's end cleared them, and the
    // textures' old memory was freed (wrong texels until reloaded). So the frame after a stop is not overlapped: it
    // begins (and its copies wait for C3D_FrameEnd's start of the queue) as every frame used to.
    awayStop = plat_3ds_away_requested();
    plat_3ds_away_point();
    // No vblank throttling here: the emulated VI already paces the game.
    capture_pending_frame(); // Outside a frame, so the copy waits for the GPU to finish the previous one.
    apply_screen_mode();
    if (__builtin_expect(sMissingNew > 0, 0)) {
        missing_between_frames(); // DKR_TEX_RETRY
    }
    adaptive_pick();
    fpart(GFXB_FPART_CAPTURE);
    // The first frame of a render target clears it with the GPU idle, and a snapshot frame is checked once the GPU
    // has drawn it, before the next is built: those wait for the GPU first, as every frame used to.
    // A suspend or exit asked for while the renderer was idle (the HOME hook stops waiting after 2 s) is taken here,
    // before anything is handed to the GPU: an overlapped frame would otherwise only park after drawing.
    sOverlap = overlap_setting() && sFrameStarted < 0 && !sSnapshotPending && !plat_3ds_renderer_should_park() &&
               !(awayStop && plat_switch("DKR_HOME_QUEUE", 1) != 0);
    if (!sOverlap) {
        wait_for_gpu(1);
        // The application is closing or suspended: stop here, with the GPU idle and no frame being built.
        plat_3ds_quit_point(PLAT_3DS_PARKED_GPU_IDLE);
    }
    fpart(GFXB_FPART_START_WAIT);
    gPlatGfxStage = "drawing";

    slot = &sSlots[sRec];
    slot->numParts = 0;
    slot->numDraws = 0;
    slot->frame = sFrameCount;
    sVbo = slot->vbo;
    sVboUsed = 0;
    sVboFlushed = 0;
    sIbo = slot->ibo;
    sIboUsed = 0;
    sIboFlushed = 0;
    sVfmtBound = -1; // The first draw points the GPU at this slot's buffer.
    sVfmtSwitches = 0;
    sBufMesh = NULL;
    GPUCMD_SetBuffer(slot->cmd, sCmdWords, 0);
    read_switches();
    sInterpFrame = interp_frame_wanted(); // DKR_INTERP60: made like a stereo frame made once (gpu_interp.inc)
    sJoinReserve = 0;
    if (sOnceJoin && sStereo && sStereoOnce && sSplitMode == 0 && !sInterpFrame && slot->eyeCmd != NULL &&
        gpuCmdBufOffset == 0) {
        gpuCmdBufOffset = sJoinReserve = ONCE_JOIN_WORDS; // DKR_ONCE_JOIN: the left eye's words go here (once_join)
    }
    sInterpValid = 0;
    sInterpIdentity = 1;
    transform_frame_start();
    model_programs_frame_start();
    sOnceFrame = (sStereo && sStereoOnce && sSplitMode == 0) || sInterpFrame;
    if (!sStereo) {
        write_eye(0.0f, 0.0f); // In 3D, each draw sets it (draw_arrays), or each eye's pass (stereo_once_lists).
    }
    // Like an N64 framebuffer, the colour buffer keeps the last image: the game clears it itself, and a frame that
    // draws nothing (while a level loads) must not show up as a black flash. So only the first frame uses a memory
    // fill; after that the depth buffer is cleared by drawing. (A memory fill of the depth buffer alone never finished
    // on a real New 3DS, which hung the game after its first frame. Emulators complete it.)
    if (sFrameStarted >= 0) {
        C3D_RenderTargetClear(sTarget, C3D_CLEAR_ALL, CLEAR_BLACK, 0);
        if (sStereo) {
            C3D_RenderTargetClear(sTargetRight, C3D_CLEAR_ALL, CLEAR_BLACK, 0);
        }
    }
    // What C3D_FrameDrawOn does, which needs a citro3d frame begun; the target is marked used when handed over.
    C3D_SetFrameBuf(&sTarget->frameBuf);
    if (sOnceFrame) {
        // The frame's commands are run once for each eye, the target and eye offset set before each run
        // (stereo_once_lists). So they must not set the target themselves, and the first draw writes every setting
        // the draws rely on, which the second run would otherwise find as the first left them.
        __C3D_Context.flags = (__C3D_Context.flags & ~C3D_FLAG_FRAMEBUF) | C3D_ONCE_FLAGS;
        C3Di_DirtyUniforms(GPU_VERTEX_SHADER);
    } else {
        bind_target(sTarget); // In case citro3d's frame hasn't begun, or the last frame ended on the right eye's.
    }
    C3D_SetViewport(0, 0, sTarget->frameBuf.width, sTarget->frameBuf.height);
    set_frame_band();
    fpart(GFXB_FPART_SETUP);
    promote_textures();
    late_frame_start(); // DKR_TEX_LATE_CHECK: its reads go in the GPU queue beside promote_textures' copies
#if PLAT_DEBUG_TOOLS
    if (__builtin_expect(sPanicCheck, 0)) {
        panic_check_overfill();
    }
#endif
    fpart(GFXB_FPART_PROMOTE);
    forget_gpu_state();
    // The switch bench sets these itself (BENCH_*), so the player's settings don't change what it measures.
    sGuardBandFrame = plat_3ds_guard_band_setting();
    sMipmapsUsed = plat_switch("BENCH_MIPMAPS", sMipmapSetting) != 0;
    sMipmapsShown = plat_switch("BENCH_MIPMAPS", sMipmapSetting) == 2;
    sColourBoost = plat_switch("BENCH_COLOUR", sColourSetting);
    sFrameFirstDraw = 1;
    sDepthFillPending = 0;
    sColourFillPending = 0;
    tex_cache_dirty(); // gpu_cuts.inc: the CPU may have written textures while the GPU drew the last frame
    sKindFrame[sRec] = 0; // gpu_cuts.inc: the slot's last frame has been taken (wait_for_gpu)
    dp_frame_start();
    sKindParts[sRec] = 0;
    sProbe[sRec].after = -1;
    // DKR_RAW_ONCE (G5g): a stereo frame made once runs its words a second time for the right eye, which finds the
    // GPU as the first run left it. So nothing in it may rely on what an earlier frame left, the clear below included
    // (it would draw with the uniforms and block the last frame ended on): the raw path forgets them first.
    // DKR_INTERP60's two pictures are two runs of the words as well.
    rawEarly = sOnceFrame && (sStereo ? sRawOnce != 0 : 1);
    if (rawEarly) {
        raw_frame_start();
    }
    if (sFrameStarted < 0) {
        static const short sFullScreen[4] = { 0, 0, GFX_SCREEN_WIDTH, GFX_SCREEN_HEIGHT };
        gfxb_clear_depth(sFullScreen);
    }
    sFrameStarted = 1;
    walk_publish_consts(); // DKR_WALK_VERTS: this frame's settings, for the walk
    if (!rawEarly) {
        raw_frame_start(); // DKR_RAW_REGS
    }
    fpart(GFXB_FPART_START_REST);
}

/* DKR_GFX_TEST draws a reference quad: a 16x16 texture, red on top, blue at the bottom, with a green left column. */
static int sTestMode;
PLAT_COLD static void draw_test_pattern(void) {
    static GfxTexture sTex;
    static unsigned int sPixels[16 * 16];
    GfxDrawState state;
    GfxVertex v[6];
    static const float xs[6] = { -0.9f, -0.9f, -0.1f, -0.1f, -0.9f, -0.1f };
    static const float ys[6] = { 0.9f, 0.1f, 0.9f, 0.9f, 0.1f, 0.1f };
    int i;

    if (sTex.width == 0) {
        for (i = 0; i < 16 * 16; i++) {
            int x = i % 16, y = i / 16;
            sPixels[i] = (x < 2) ? 0xFF00FF00 : (0xFF000000 | (y * 16 + 15));
        }
        sTex.width = 16;
        sTex.height = 16;
        sTex.pixels = sPixels;
        sTex.filter = GFX_FILTER_POINT;
        gfxb_texture_upload(&sTex);
    }
    memset(&state, 0, sizeof(state));
    state.combiner.numCycles = 1;
    state.combiner.rgb[0].a = GFX_CC_ZERO;
    state.combiner.rgb[0].b = GFX_CC_ZERO;
    state.combiner.rgb[0].c = GFX_CC_ZERO;
    state.combiner.rgb[0].d = GFX_CC_TEXEL0;
    state.combiner.alpha[0] = state.combiner.rgb[0];
    if (sTestMode == 3) {
        GfxCCEquation alpha = { GFX_CC_TEXEL0, GFX_CC_ZERO, GFX_CC_PRIM, GFX_CC_ZERO };
        state.combiner.alpha[0] = alpha;
        state.prim[0] = state.prim[1] = state.prim[2] = state.prim[3] = 255;
        state.blend = GFX_BLEND_ALPHA;
    }
    if (sTestMode == 4) {
        GfxCCEquation alpha = { GFX_CC_ZERO, GFX_CC_ZERO, GFX_CC_ZERO, GFX_CC_PRIM };
        state.combiner.alpha[0] = alpha;
        state.prim[3] = 255;
        state.blend = GFX_BLEND_ALPHA;
    }
    if (sTestMode == 5) {
        GfxCCEquation alpha = { GFX_CC_TEXEL0, GFX_CC_ZERO, GFX_CC_PRIM, GFX_CC_ZERO };
        state.combiner.alpha[0] = alpha;
        state.prim[3] = 255;
        state.alphaTest = 1;
        state.alphaRef = 128;
    }
    if (sTestMode == 2) {
        // The menu font combiner: lerp(TEXEL0, ENV, ENV_ALPHA), alpha TEXEL0 * PRIM.
        GfxCCEquation rgb = { GFX_CC_ENV, GFX_CC_TEXEL0, GFX_CC_ENV_ALPHA, GFX_CC_TEXEL0 };
        GfxCCEquation alpha = { GFX_CC_TEXEL0, GFX_CC_ZERO, GFX_CC_PRIM, GFX_CC_ZERO };
        state.combiner.rgb[0] = rgb;
        state.combiner.alpha[0] = alpha;
        state.env[0] = state.env[1] = state.env[2] = 255;
        state.env[3] = 0;
        state.prim[0] = state.prim[1] = state.prim[2] = state.prim[3] = 255;
        state.blend = GFX_BLEND_ALPHA;
    }
    state.textures[0] = &sTex;
    state.flat = 1;
    state.scissor[2] = GFX_SCREEN_WIDTH;
    state.scissor[3] = GFX_SCREEN_HEIGHT;
    for (i = 0; i < 6; i++) {
        memset(&v[i], 0, sizeof(v[i]));
        v[i].x = xs[i];
        v[i].y = ys[i];
        v[i].z = 0.0f;
        v[i].w = 1.0f;
        v[i].u0 = (xs[i] + 0.9f) / 0.8f;
        v[i].v0 = (0.9f - ys[i]) / 0.8f;
        v[i].r = v[i].g = v[i].b = v[i].a = 255;
    }
    gfxb_draw_triangles(&state, v, 2);
}

/*
 * Gate G-T (T1, the vanishing tunnel walls #234/#306): the frame's fills (the depth clear, P18, and the colour clear,
 * P44) are queued ahead of its command list, but libctru's GPU queue hands the GSP up to three jobs at once
 * (gxqueue.c MAX_PARALLEL_CMDS) and the GSP only turns a job down when one "of the same kind" is running (3dbrew, GSP
 * Shared Memory). So the fill and the first command lists can run together: what the GPU draws early in the frame
 * (the sky, then the track's first buckets: often the walls round the camera) gets its depth wiped as the fill sweeps
 * past, and what lies behind them, drawn later, shows through for that frame. Turning the fill off made the flashes
 * go on the Old 3DS (bench run 22). DKR_FILL_WAIT=1 runs the queue with only the fills in it and waits for them
 * (the GPU is idle here, and a fill takes well under a millisecond), so the command list starts on a cleared buffer.
 * The citro3d frame stays open; the queue is left stopped and empty, as C3D_FrameBegin left it.
 * The New 3DS too (2026-12-01, thread "Code intro line fix for New 3DS", proposals/3ds-intro-line-fill-race-plan.md):
 * there the colour clear is a memory fill as well (P44, DKR_COLOUR_FILL), and as it sweeps the buffer in address order
 * it paints over what the first draws (the sky, the first track buckets) had put where it had not reached yet: a dark
 * strip with a sharp edge at one side of the screen for one frame, the line flashing at the left of the top screen as
 * Banjo's plane passes the cave in the title intro (Wide, 800 pixels). It looked bigger once raw words (7ce7ebd) made
 * the renderer reach its first draws sooner. So the wait is the default on both consoles; DKR_FILL_RACE (gpu_cuts.inc,
 * fill_race_take) counts the frames that still race (Test run > Intro line check raced the old way, K6, and this
 * until build 13).
 */
static unsigned long long sFillWaitTicks;
static u32 sFillWaits;
static u32 sFillWaitTimeouts;
// A fill finishes well under a millisecond; 100 ms means the GSP is stuck or very late. Waiting forever would hang
// this thread for good, so give up and log it. The queue is then left running with its fills still in it (stopping or
// clearing it under a job in flight is not safe), so the command list queues behind them: the frame without the wait.
#define FILL_WAIT_TIMEOUT_NS 100000000LL
static void fill_wait(void) {
    gxCmdQueue_s *queue = &__C3D_Context.gxQueue;
    unsigned long long t0;
    u32 events, jobs;
    int i;
    if (!sFillWait) {
        return;
    }
    t0 = svcGetSystemTick();
    events = sFillEvents;
    jobs = queue->numEntries;
    gxCmdQueueRun(queue);
    if (!gxCmdQueueWait(queue, FILL_WAIT_TIMEOUT_NS)) {
        if (sFillWaitTimeouts++ < 8) {
            plat_log("fill wait: timed out after 100 ms (%u so far)", (unsigned) sFillWaitTimeouts);
        }
        return;
    }
    gxCmdQueueStop(queue);
    gxCmdQueueClear(queue);
    // DKR_FILL_RACE: libctru's queue is told a job ended before the GSP thread runs that job's event callback (see
    // timeline_take), so wait (at most 1 ms) for the fills' own events: their end is then kept before the list starts.
    for (i = 0; sFillRace && i < 20 && sFillEvents - events < jobs; i++) {
        svcSleepThread(50 * 1000);
    }
    sFillWaitTicks += svcGetSystemTick() - t0;
    if (++sFillWaits == 600) {
        plat_log("fill wait: %.3f ms a frame before the command list", sFillWaitTicks * 1000.0 / SYSCLOCK_ARM11 / 600.0);
        sFillWaits = 0;
        sFillWaitTicks = 0;
    }
}

/*
 * DKR_FE_FLUSH (see fe_store): the frame's command list parts queued for the GPU, with the rest of the list split off
 * here (what C3D_FrameEnd's C3D_FrameSplit would do: the same words, as nothing writes commands in between) and queued
 * after them, all written out of the cache by one system call over their span in the slot's buffer (and one for any
 * list outside it). C3D_FrameEnd then finds nothing left to split, so the GSP service doesn't flush it.
 */
static void fe_hand_over_lists(FrameSlot *slot) {
    GfxFcRange lists[MAX_LIST_PARTS + 1], ranges[MAX_LIST_PARTS + 2];
    u32 *tailAddr = NULL, tailWords = 0;
    int i, n = 0, count;
    if (!C3Di_SplitFrame(&tailAddr, &tailWords)) {
        tailAddr = NULL;
    }
    for (i = 0; i < slot->numParts; i++) {
        lists[n].lo = (unsigned long) slot->partAddr[i];
        lists[n].hi = lists[n].lo + slot->partWords[i] * 4;
        n++;
    }
    if (tailAddr != NULL) {
        lists[n].lo = (unsigned long) tailAddr;
        lists[n].hi = lists[n].lo + tailWords * 4;
        n++;
    }
    count = gfx_fc_merge(lists, n, (unsigned long) slot->cmd, (unsigned long) (slot->cmd + sCmdWords), ranges,
                         MAX_LIST_PARTS + 2);
    for (i = 0; i < count; i++) {
        fe_store((const void *) ranges[i].lo, (u32) (ranges[i].hi - ranges[i].lo));
    }
    if (sFeFlushCheck != 0) {
        // Every list inside a flushed range; 2 leaves the merged range out (broken on purpose, rule K6).
        sFeFlushMissing += gfx_fc_uncovered(ranges, count, lists, n, sFeFlushCheck == 2 ? 0 : -1);
        sFeFlushChecked += n;
    }
    for (i = 0; i < slot->numParts; i++) {
        GX_ProcessCommandList(slot->partAddr[i], slot->partWords[i] * 4, 0);
        probe_after_part(i);
    }
    if (tailAddr != NULL) {
        GX_ProcessCommandList(tailAddr, tailWords * 4, 0);
    }
    sFeFlushLists += n;
    sFeFlushFrames++;
}

/*
 * P57 E step 2: the frame start/end cuts' counts since this reader last read (0 the log, 1 the race's core window,
 * which also puts the switched-on cuts' self-checks in the results' chk cells). Returns the length written, 0 when no
 * cut is on.
 */
static int kc_race_line(int reader, char *out, int size); // gpu_kart_chunk.inc

static int frame_cuts_line(int reader, char *out, int size);

/* ... and, since build 11, the kart chunks' counts in the same window (kc_race_line) after them. */
int gfxb_frame_cuts_line(int reader, char *out, int size) {
    int at = frame_cuts_line(reader, out, size);
    if (size <= 0) {
        kc_race_line(reader, out, 0); // (the window's start: its counts are taken, nothing is written)
        return at;
    }
    if (at > 0 && at < size - 2) {
        int n = kc_race_line(reader, out + at + 1, size - at - 1);
        if (n > 0) {
            out[at] = ';';
            at += 1 + n;
        }
    } else if (at == 0) {
        at = kc_race_line(reader, out, size);
    }
    return at;
}

static int frame_cuts_line(int reader, char *out, int size) {
    static unsigned int sRead[2][11];
    unsigned int now[11], d[11];
    static unsigned long long sReadBytes[2];
    unsigned long long bytes = sFeFlushBytes - sReadBytes[reader & 1];
    int k, at = 0;
    now[0] = sFeFlushFrames;
    now[1] = sFeFlushCalls;
    now[2] = sFeFlushLists;
    now[3] = sFeFlushMissing;
    now[4] = sFeFlushChecked;
    now[5] = sFePresentWaits;
    now[6] = sFePresentStill;
    now[7] = sFeHanded;
    now[8] = sFeByHelper;
    now[9] = sFeBySelf;
    now[10] = sFeClearsWrong;
    for (k = 0; k < 11; k++) {
        d[k] = now[k] - sRead[reader & 1][k];
        sRead[reader & 1][k] = now[k];
    }
    sReadBytes[reader & 1] = sFeFlushBytes;
    if (size <= 0) {
        return 0;
    }
    out[0] = '\0';
    if (!sFeFlush && !sFePresent && !sFeHelper) {
        return 0;
    }
    at = plat_snprintf(out, size, "frame start/end cuts:");
    if (sFeFlush && at < size) {
        at += plat_snprintf(out + at, size - at, " flush %s: %.1f calls, %.1f lists, %.0f KB a frame",
                            sFeFlush == 2 ? "merged, clean only" : "merged", d[0] ? (double) d[1] / d[0] : 0.0,
                            d[0] ? (double) d[2] / d[0] : 0.0, d[0] ? bytes / 1024.0 / d[0] : 0.0);
        if (sFeFlushCheck != 0 && at < size) {
            at += plat_snprintf(out + at, size - at, ", check%s: %u of %u lists not flushed, %s",
                                sFeFlushCheck == 2 ? " (broken on purpose)" : "", d[3], d[4], d[3] ? "WRONG" : "ok");
            if (reader == 1 && d[4] > 0) {
                plat_check_report("frame end flush", d[3] != 0);
            }
        }
        at += at < size ? plat_snprintf(out + at, size - at, ";") : 0;
    }
    if (sFePresent && at < size) {
        at += plat_snprintf(out + at, size - at, " present: %u VBlank waits%s", d[5],
                            sFePresentProbe ? " (probe every 8th frame)" : "");
        if (sFePresentCheck != 0 && d[5] == 0 && at < size) {
            // Nothing to check: no swap was pending at a frame's end (paced frames). Said, not "ok" (runs 57 and 63).
            at += plat_snprintf(out + at, size - at, ", check%s: not counted (no swap pending; DKR_FE_PRESENT_PROBE=1)",
                                sFePresentCheck == 2 ? " (broken on purpose)" : "");
        } else if (sFePresentCheck != 0 && at < size) {
            // The swap may be applied just after the VBlank event wakes this thread: wrong only if most still wait.
            int wrong = d[5] > 0 && d[6] * 2 > d[5];
            at += plat_snprintf(out + at, size - at, ", check%s: %u still pending after it, %s",
                                sFePresentCheck == 2 ? " (broken on purpose)" : "", d[6], wrong ? "WRONG" : "ok");
            if (reader == 1 && d[5] > 0) {
                plat_check_report("present event", wrong);
            }
        }
        at += at < size ? plat_snprintf(out + at, size - at, ";") : 0;
    }
    if (sFeHelper && at < size) {
        at += plat_snprintf(out + at, size - at, " queue start: %u handed over, %u by the helper, %u by the renderer",
                            d[7], d[8], d[9]);
        if (sFeQueueCheck != 0 && at < size) {
            at += plat_snprintf(out + at, size - at, ", check%s: %u clears before the queue was done, %s",
                                sFeQueueCheck == 2 ? " (broken on purpose)" : "", d[10], d[10] ? "WRONG" : "ok");
            if (reader == 1 && d[7] > 0) {
                plat_check_report("queue helper", d[10] != 0);
            }
        }
    }
    return at < size ? at : size - 1;
}

void gfxb_end_frame(void) {
    if (sFpOn) {
        // The span since the start's last mark is the frame's draws (other records): not a part of the start or end.
        sFpLast = plat_ticks();
        sFpReads++;
    }
    if (sBackendLoadMs > 0) {
        // DKR_BACKEND_LOAD (tunnel bench): this core kept busy that long, as a heavier frame would.
        unsigned long long until = plat_time_ns() + (unsigned long long) sBackendLoadMs * 1000000ULL;
        while (plat_time_ns() < until) {
        }
    }
    {
        static int sTest = -1;
        if (sTest < 0) {
            const char *env = plat_getenv("DKR_GFX_TEST");
            sTest = env != NULL;
            sTestMode = env != NULL ? atoi(env) : 0;
        }
        if (sTest) {
            draw_test_pattern();
        }
    }
    if (sFrameCount == sLogFrame && sSnapshotFrame >= 0) {
        save_command_list();
    }
    hand_over_draw_parts();
    gpu_kind_end_frame();
    dp_frame_end();
    int interpLists = 0;
    if (sInterpFrame) {
        interpLists = interp_lists(&sSlots[sRec]); // DKR_INTERP60 (gpu_interp.inc)
    } else if (sOnceFrame) {
        stereo_once_lists(&sSlots[sRec]);
    }
    {
        static float sMaxUsage;
        FrameSlot *slot = &sSlots[sRec];
        u32 *tail = gpuCmdBuf, tailSize = gpuCmdBufSize, tailOffset = gpuCmdBufOffset;
        float usage;
        int i;

        fpart(GFXB_FPART_TALLIES);
        if (full_flush()) {
            gpu_flush(sVbo, sVboUsed);
            if (sIboUsed > 0) {
                gpu_flush(sIbo, sIboUsed * sizeof(u16));
            }
        } else if (sFeFlush && sFlushTest == 0 && !sOnceFrame) {
            fe_flush_new_vertices(); // DKR_FE_FLUSH
        } else {
            flush_new_vertices();
        }
        fpart(GFXB_FPART_VERTICES);
        slot->words = (u32) (gpuCmdBuf + gpuCmdBufOffset - slot->cmd);
        usage = (float) slot->words / sCmdWords;
        if (usage > sMaxUsage) {
            sMaxUsage = usage;
        }
        if ((sFrameCount++ % 120) == 0) {
            plat_log("frame %d: %d triangles at %llu ms, command buffer %.0f%% (max %.0f%%), %d splits, %d KB of "
                     "vertices, %d format changes", sFrameCount, sFrameTriangles, plat_time_ns() / 1000000ULL,
                     usage * 100.0f, sMaxUsage * 100.0f, sDrainSplits, sVboUsed / 1024, sVfmtSwitches);
        }
        if (sFrameCount % 600 == 1) {
            if (sOnceJoin && sJoinStats.joined + sJoinStats.noRoom + sJoinStats.split != 0) {
                plat_log("3D frames as one list (DKR_ONCE_JOIN): %u joined (%u words copied a frame), %u as four lists "
                         "(no room for the copy), %u split in mid-frame",
                         sJoinStats.joined, sJoinStats.joined ? sJoinStats.words / sJoinStats.joined : 0,
                         sJoinStats.noRoom, sJoinStats.split);
            }
            sprite_gs_log();
            sprite_table_log();
        }
#if PLAT_DEBUG_TOOLS
        {
            // P53 round 3 (race-start hitch proof): a frame that copied textures to VRAM, or had raw GPU blocks made
            // again because a texture moved, says so on the timeline, so a hitch line's "during" shows it.
            static unsigned int sRawStaleSeen;
            unsigned int stale = raw_stale_total();
            if (sPromotedFrame > 0 || stale != sRawStaleSeen) {
                rec_event("VRAM copies %u, raw blocks remade %u", sPromotedFrame, stale - sRawStaleSeen);
            }
            sRawStaleSeen = stale;
            sPromotedFrame = 0;
        }
#endif
        {
            static u32 sLoggedVramBytes;
            if (sVramTextureBytes != sLoggedVramBytes) {
                sLoggedVramBytes = sVramTextureBytes;
                plat_log("textures in VRAM: %lu KB, %lu KB of VRAM free", (unsigned long) (sVramTextureBytes / 1024),
                         (unsigned long) (vramSpaceFree() / 1024));
            }
        }
        fpart(GFXB_FPART_LOGS);
        if (sOverlap) {
            // Built while the GPU drew the last frame: wait for it now, then hand this one over.
            unsigned long long start = prof_enabled() ? plat_time_ns() : 0;
            wait_for_gpu(1);
            if (start != 0) {
                prof_part(PROF_PART_END_GPU_WAIT, plat_time_ns() - start);
            }
        }
        // C3D_FrameBegin set citro3d's own command buffer: carry on in the slot's, where the frame is.
        GPUCMD_SetBuffer(tail, tailSize, tailOffset);
        fpart(GFXB_FPART_END_WAIT);
        if (colour_fill_queue()) {
            // The colour clear's fill, with the depth clear's if it is one too (gpu_cuts.inc).
            fill_race_queued();
            fill_wait();
        } else if (sDepthFillPending) {
            // With the GPU idle: the fill runs before the frame's command list in the GPU queue.
            C3D_RenderTargetClear(sTarget, C3D_CLEAR_DEPTH, 0, 0);
            if (sStereo) {
                C3D_RenderTargetClear(sTargetRight, C3D_CLEAR_DEPTH, 0, 0);
            }
            fill_race_queued();
            fill_wait();
        }
        if (!sFull && sFlushTest == 1) {
            heap_flush();
        }
        fpart(GFXB_FPART_FILLS);
        if (sFpOn) {
            sFpListParts += slot->numParts;
        }
        // DKR_INTERP60: a frame made for two runs is queued after pace_frame (interp_hand_over).
        if (sFeFlush && !sFull && sFlushTest == 0 && !sOnceFrame && !interpLists) {
            fe_hand_over_lists(slot); // DKR_FE_FLUSH: one flush, the rest of the list with them
        } else {
            for (i = 0; i < slot->numParts && !interpLists; i++) {
                if (sSvcFlush) {
                    gpu_flush(slot->partAddr[i], slot->partWords[i] * 4);
                    GX_ProcessCommandList(slot->partAddr[i], slot->partWords[i] * 4, 0);
                } else {
                    GX_ProcessCommandList(slot->partAddr[i], slot->partWords[i] * 4, GX_CMDLIST_FLUSH);
                }
                probe_after_part(i);
            }
        }
        fpart(GFXB_FPART_LISTS);
        adaptive_link(slot);
        sTarget->used = true;
        if (sStereo) {
            sTargetRight->used = true;
        }
        sLastFrameTriangles = sFrameTriangles;
        sLastFrameUsage = usage;
        sFrameTriangles = 0;
        sLastDrainSplits = sDrainSplits;
        sDrainSplits = 0;
        sOnGpu = sRec;
        sRec = (sRec + 1) % sNumSlots;
        pace_frame();
        if (interpLists && interp_hand_over(slot, interpLists)) {
            goto handed_over; // Both pictures queued, citro3d's frame ended (gpu_interp.inc)
        }
        for (i = 0; i < slot->numParts && interpLists; i++) {
            // Drawn once after all: the real picture's short list was queued first.
            GX_ProcessCommandList(slot->partAddr[i], slot->partWords[i] * 4, GX_CMDLIST_FLUSH);
        }
        if (!triple_choose()) {
            wait_for_present();
        }
        fpart(GFXB_FPART_PRESENT);
        find_recent_screen();
        screen_sample(); // Graphics upgrades: the last finished picture as a texture
        history_sample();
        watch_for_line();
        sTripleGet = sTripleFrame; // citro3d's display transfer goes to our buffer (see sTripleFrame)
        timeline_arm();
        fill_race_arm(); // DKR_FILL_RACE (gpu_cuts.inc)
        fpart(GFXB_FPART_SCREEN);
        sFeProbeSwaps = sSwapCount; // (present_probe: this frame's swap is the next)
        if (full_flush()) {
            heap_flush(); // What C3D_FrameEnd(0) would do, timed
            C3D_FrameEnd(GX_CMDLIST_FLUSH);
        } else if (sFlushTest == 2) {
            if (sHeapFlushNs == 0) {
                heap_flush(); // Once, for its time
            } else {
                svcSleepThread(sHeapFlushNs);
            }
            C3D_FrameEnd(GX_CMDLIST_FLUSH);
        } else {
#if DKR_FE_QUEUE_WRAPS
            sFeHandOff = 1; // DKR_FE_QUEUE_HELPER: the queue's start may go to the game core's helper
#endif
            C3D_FrameEnd(GX_CMDLIST_FLUSH);
#if DKR_FE_QUEUE_WRAPS
            sFeHandOff = 0;
#endif
        }
        fpart(GFXB_FPART_C3D_END);
        sTripleGet = 0;
        present_probe();
    handed_over:
        timeline_expect(); // gpu_cuts.inc
        history_note_copy();
        record_recent_frame();
    }
    sFrameStarted = -1; // A frame has been drawn, so the target holds an image.
    if (sOverlap && plat_3ds_renderer_should_park()) {
        // The application is closing or being suspended: stop with the GPU idle. The HOME menu changes the GPU's
        // settings, so no frame built before it may be handed over after it (citro3d rewrites them all afterwards).
        wait_for_gpu(0);
        plat_3ds_quit_point(PLAT_3DS_PARKED_GPU_IDLE);
        C3D_FrameEnd(GX_CMDLIST_FLUSH); // Empty: ends the frame wait_for_gpu began.
    }
    if (sFpOn) {
        fpart(GFXB_FPART_AFTER);
        sFpFrames++;
        sFpOn = 0;
    }
}

/******************************** Textures ********************************/

static const u8 sTileOrder[64] = { 0,  1,  4,  5,  16, 17, 20, 21, 2,  3,  6,  7,  18, 19, 22, 23,
                                   8,  9,  12, 13, 24, 25, 28, 29, 10, 11, 14, 15, 26, 27, 30, 31,
                                   32, 33, 36, 37, 48, 49, 52, 53, 34, 35, 38, 39, 50, 51, 54, 55,
                                   40, 41, 44, 45, 56, 57, 60, 61, 42, 43, 46, 47, 58, 59, 62, 63 };

static unsigned int next_pot(unsigned int v) {
    unsigned int p = 8;
    while (p < v && p < 1024) {
        p <<= 1;
    }
    return p;
}

static GPU_TEXTURE_WRAP_PARAM wrap_param(unsigned char mode) {
    switch (mode) {
        case GFX_WRAP_MIRROR:
            return GPU_MIRRORED_REPEAT;
        case GFX_WRAP_CLAMP:
            return GPU_CLAMP_TO_EDGE;
        default:
            return GPU_REPEAT;
    }
}

/*
 * The GPU format a texture is stored in: the frontend's pick (16 or 8 bits a texel for most of DKR's textures), or
 * RGBA8 for all of them with DKR_TEX_NATIVE=0.
 */
static int gpu_format(const GfxTexture *tex) {
    static int sNative = -1;
    if (sNative < 0) {
        const char *env = plat_getenv("DKR_TEX_NATIVE");
        sNative = env == NULL || env[0] != '0';
    }
    return sNative ? tex->format : GFX_TEXFMT_RGBA8;
}

static GPU_TEXCOLOR gpu_texcolor(int format) {
    switch (format) {
        case GFX_TEXFMT_RGBA5551:
            return GPU_RGBA5551;
        case GFX_TEXFMT_LA8:
            return GPU_LA8;
        case GFX_TEXFMT_LA4:
            return GPU_LA4;
        default:
            return GPU_RGBA8;
    }
}

/*
 * The texel at (px, py) of the power of two sized texture, as RGBA8888. Wrapping textures that aren't a power of two
 * are stretched to fit, others are padded (repeating their edge texels) and their coordinates scaled.
 */
static u32 pot_texel(const GfxTexture *tex, unsigned int pw, unsigned int ph, int resample, unsigned int px,
                     unsigned int py) {
    unsigned int w, h;
    const unsigned int *image = gfx_tex_image(tex, &w, &h); // (G8: a texture pack's picture, when it has one)
    unsigned int sx, sy;
    if (resample) {
        // pw and ph are powers of two: shifts, not the ARM11's slow software divides (one per texel).
        sx = (px * w) >> __builtin_ctz(pw);
        sy = (py * h) >> __builtin_ctz(ph);
    } else {
        sx = (px < w) ? px : w - 1;
        sy = (py < h) ? py : h - 1;
    }
    return image[sy * w + sx];
}

/* The same texel in the GPU format's bits. */
static u32 gpu_texel(const GfxTexture *tex, int format, unsigned int pw, unsigned int ph, int resample,
                     unsigned int px, unsigned int py) {
    return gfx_texel_encode(pot_texel(tex, pw, ph, resample, px, py), format);
}

/* Writes texel i of an 8x8 tile (in the GPU's order) to a texture of the given format. */
static inline void put_texel(void *tile, int format, int i, u32 v) {
    switch (gfx_texel_bytes(format)) {
        case 4:
            ((u32 *) tile)[i] = v;
            break;
        case 2:
            ((u16 *) tile)[i] = v;
            break;
        default:
            ((u8 *) tile)[i] = v;
            break;
    }
}

static inline u32 get_texel(const void *tile, int format, int i) {
    switch (gfx_texel_bytes(format)) {
        case 4:
            return ((const u32 *) tile)[i];
        case 2:
            return ((const u16 *) tile)[i];
        default:
            return ((const u8 *) tile)[i];
    }
}

/*
 * Mipmaps (roadmap item G1). Without them, a distant track texture is sampled a few texels apart from one pixel to
 * the next, so it shimmers as the kart moves. Each texture gfx_wants_mipmaps picks (bilinear ones that are opaque,
 * or repeat on both axes) gets a chain of smaller copies down to 8 texels on its short side (the GPU's smallest), box
 * filtered on the CPU when it is uploaded, which costs a third more texture memory. The GPU then picks the level,
 * blending between two (trilinear). The Settings menu switches between using the levels and level 0 only, from the
 * next frame; the levels are built either way so that switching shows the difference at once. DKR_MIPMAP=0 never
 * builds them; DKR_MIP_FILTER=0 takes the nearest level instead of blending two.
 */
static int mipmaps_built(void) {
    static int sBuild = -1;
    if (sBuild < 0) {
        const char *env = plat_getenv("DKR_MIPMAP");
        sBuild = env == NULL || env[0] != '0';
        plat_log("mipmaps: %s", sBuild ? "built for bilinear textures" : "never built");
    }
    return sBuild;
}

/* How many levels later textures clamped both ways (signs) switch to smaller ones: see gfx_mip_lod_bias.
 * DKR_MIP_SIGN_BIAS changes it (0 treats them like the rest, as before; -1 is the default). */
static float sign_bias(void) {
    static int sRead;
    static float sBias = -1.0f;
    if (!sRead) {
        const char *env = plat_getenv("DKR_MIP_SIGN_BIAS");
        sRead = 1;
        if (env != NULL) {
            sBias = (float) atof(env);
        }
        plat_log("mipmaps: signs %.2f levels sharper", -sBias);
    }
    return sBias;
}

static GPU_TEXTURE_FILTER_PARAM mip_filter(void) {
    static int sFilter = -1;
    if (sFilter < 0) {
        const char *env = plat_getenv("DKR_MIP_FILTER");
        sFilter = (env != NULL && env[0] == '0') ? GPU_NEAREST : GPU_LINEAR;
    }
    return (GPU_TEXTURE_FILTER_PARAM) sFilter;
}

/* 0 off, 1 on, 2 on with each level tinted (see tint_level), for seeing where the GPU uses which. */
void plat_3ds_set_mipmap_setting(int mode) {
    sMipmapSetting = mode < 0 ? 0 : mode > 2 ? 2 : mode;
    settings_set("mipmaps", sMipmapSetting);
}

int plat_3ds_mipmap_setting(void) {
    return sMipmapSetting;
}

/* The number of levels after the first to give a texture of the GPU size pw x ph. */
static int mip_levels(const GfxTexture *tex, unsigned int pw, unsigned int ph) {
    if (!mipmaps_built() || !gfx_wants_mipmaps(tex)) {
        return 0;
    }
    // (P86: a kart's page keeps only its first smaller level, the one its rectangles are laid out for)
    return tex->kartPage ? 1 : C3D_TexCalcMaxLevel(pw, ph);
}

/* Sets the sampler: point or bilinear, with the mipmap levels in use or not, and their bias. */
static void set_texture_filter(C3DTexture *t, const GfxTexture *tex, int point) {
    if (point) {
        C3D_TexSetFilter(&t->tex, GPU_NEAREST, GPU_NEAREST);
        C3D_TexSetFilterMipmap(&t->tex, GPU_NEAREST);
    } else {
        C3D_TexSetFilter(&t->tex, GPU_LINEAR, GPU_LINEAR);
        C3D_TexSetFilterMipmap(&t->tex, mip_filter());
    }
    t->point = point;
    t->tex.maxLevel = (sMipmapsUsed && !point) ? t->levels : 0;
    C3D_TexSetLodBias(&t->tex, t->levels > 0 ? gfx_mip_lod_bias(tex, sign_bias()) : 0.0f);
}

/* Swizzles an RGBA8888 image (w x h, both multiples of 8) into the GPU's 8x8 tiles, top row first. */
static void swizzle_level(u8 *data, const unsigned int *pixels, unsigned int w, unsigned int h, int format) {
    unsigned int bytes = gfx_texel_bytes(format), tx, ty;
    int i;
    for (ty = 0; ty < h; ty += 8) {
        for (tx = 0; tx < w; tx += 8) {
            u8 *tile = &data[((ty / 8) * (w / 8) + tx / 8) * 64 * bytes];
            for (i = 0; i < 64; i++) {
                u32 c = pixels[(ty + (i >> 3)) * w + tx + (i & 7)];
                put_texel(tile, format, sTileOrder[i], gfx_texel_encode(c, format));
            }
        }
    }
}

/*
 * The "Show" mipmap setting: the levels are tinted halfway towards red (level 1), green (2), blue (3), then yellow,
 * so the picture shows where each level is used. A texture whose levels don't match the setting has them built
 * again when it is next drawn (bind_texture), so switching takes effect at once, with a one-off hitch.
 */
static void tint_level(unsigned int *pixels, unsigned int count, int level) {
    static const unsigned int sTints[4] = { 0x0000FF, 0x00FF00, 0xFF0000, 0x00FFFF };
    unsigned int tint = sTints[(level - 1) & 3], i, k;
    for (i = 0; i < count; i++) {
        unsigned int c = pixels[i], out = c & 0xFF000000u;
        for (k = 0; k < 3; k++) {
            out |= ((((c >> (8 * k)) & 0xFF) + ((tint >> (8 * k)) & 0xFF)) / 2) << (8 * k);
        }
        pixels[i] = out;
    }
}

/* Builds and uploads the levels after the first, from the texture at GPU size. Returns 0 if out of memory. */
PLAT_NOINLINE static int upload_mip_levels(C3DTexture *t, const GfxTexture *tex, int format) {
    unsigned int pw = t->tex.width, ph = t->tex.height, x, y;
    unsigned int *pixels = malloc(pw * ph * sizeof(unsigned int));
    int level;
    if (pixels == NULL) {
        return 0;
    }
    for (y = 0; y < ph; y++) {
        for (x = 0; x < pw; x++) {
            pixels[y * pw + x] = pot_texel(tex, pw, ph, t->resample, x, y);
        }
    }
    t->tinted = sMipmapsShown;
    for (level = 1; level <= t->levels; level++) {
        gfx_mip_downsample(pixels, pw, ph, pixels);
        pw /= 2;
        ph /= 2;
        if (t->tinted) {
            // Tints the copy the next level is made from too, which only makes the tints of later levels stronger.
            tint_level(pixels, pw * ph, level);
        }
        swizzle_level(C3D_Tex2DGetImagePtr(&t->tex, level, NULL), pixels, pw, ph, format);
    }
    free(pixels);
    return 1;
}

/* DKR_TEX_SLOW_UPLOAD=1: textures written texel by texel through gpu_texel, as before upload_level0. */
static int sSlowUpload = -1;

/*
 * One 8x8 tile row of the texture's first level, for one GPU format: the same texels as gpu_texel and put_texel
 * give, with the format's choice made once per texture and each texel's source row and column worked out once per
 * tile row instead of per texel. Level loads upload hundreds of textures in one frame.
 */
#define UPLOAD_LEVEL0(type, fmt)                                                                                       \
    do {                                                                                                               \
        type *out_ = (type *) data;                                                                                    \
        for (ty = 0; ty < ph; ty += 8) {                                                                               \
            const unsigned int *rows_[8];                                                                              \
            for (r = 0; r < 8; r++) {                                                                                  \
                unsigned int py_ = ty + r;                                                                             \
                unsigned int sy_ = resample ? (py_ * h) >> shiftH : (py_ < h ? py_ : h - 1);                          \
                rows_[r] = image + sy_ * w;                                                                            \
            }                                                                                                          \
            for (tx = 0; tx < pw; tx += 8, out_ += 64) {                                                               \
                unsigned int cols_[8];                                                                                 \
                for (r = 0; r < 8; r++) {                                                                              \
                    unsigned int px_ = tx + r;                                                                         \
                    cols_[r] = resample ? (px_ * w) >> shiftW : (px_ < w ? px_ : w - 1);                              \
                }                                                                                                      \
                for (i = 0; i < 64; i++) {                                                                             \
                    out_[sTileOrder[i]] = (type) gfx_texel_encode(rows_[i >> 3][cols_[i & 7]], fmt);                   \
                }                                                                                                      \
            }                                                                                                          \
        }                                                                                                              \
    } while (0)

static void upload_level0(u8 *data, const GfxTexture *tex, int format, unsigned int pw, unsigned int ph,
                          int resample) {
    unsigned int w, h, tx, ty, r, i;
    const unsigned int *image = gfx_tex_image(tex, &w, &h); // (G8)
    unsigned int shiftW = __builtin_ctz(pw), shiftH = __builtin_ctz(ph);
    switch (format) {
        case GFX_TEXFMT_RGBA5551:
            UPLOAD_LEVEL0(u16, GFX_TEXFMT_RGBA5551);
            break;
        case GFX_TEXFMT_LA8:
            UPLOAD_LEVEL0(u16, GFX_TEXFMT_LA8);
            break;
        case GFX_TEXFMT_LA4:
            UPLOAD_LEVEL0(u8, GFX_TEXFMT_LA4);
            break;
        default:
            UPLOAD_LEVEL0(u32, GFX_TEXFMT_RGBA8);
            break;
    }
}
#undef UPLOAD_LEVEL0

static int upload_find_memory(void);

void gfxb_texture_upload(GfxTexture *tex) {
    tex_cache_dirty(); // gpu_cuts.inc
    C3DTexture *t = (C3DTexture *) tex->backendData;
    unsigned int w, h;
    unsigned int pw, ph;
    (void) gfx_tex_image(tex, &w, &h); // (G8: the GPU copy is the size of the texture pack's picture, when it has one)
    pw = next_pot(w);
    ph = next_pot(h);
    int resample = (tex->wrapS != GFX_WRAP_CLAMP && pw != w) || (tex->wrapT != GFX_WRAP_CLAMP && ph != h);
    int format = gpu_format(tex);
    int levels = mip_levels(tex, pw, ph);
    unsigned int bytes = gfx_texel_bytes(format);
    u8 *data;
    unsigned int tx, ty;
    int i;

    if (t != NULL && (t->tex.fmt != gpu_texcolor(format) || t->levels != levels)) {
        gfxb_texture_free(tex); // Uploaded again in another format or with other levels: start afresh.
        t = NULL;
    }
    if (t == NULL && tex->hdPixels != NULL && !tex->hdFailed) {
        // G8: a texture pack's picture only goes up while the GPU's memory keeps room for the game's own textures
        // (DKR_TEX_PACK_RESERVE_KB of linear memory, 3 MB); else the game's texels do, and the log counts it.
        static int sReserveKb = -1, sRefused;
        if (sReserveKb < 0) {
            sReserveKb = plat_switch("DKR_TEX_PACK_RESERVE_KB", 3072);
        }
        if (linearSpaceFree() < pw * ph * bytes * 4 / 3 + (u32) sReserveKb * 1024u) {
            tex->hdFailed = 1;
            if ((sRefused++ % 50) == 0) {
                plat_log("texture pack: no GPU memory for a %ux%u picture (%d refused, linear free %lu KB)", w, h,
                         sRefused, (unsigned long) linearSpaceFree() / 1024);
            }
            gfxb_texture_upload(tex); // Again, as the game's own texture
            return;
        }
    }
    if (t == NULL) {
        t = calloc(1, sizeof(C3DTexture));
        if (t != NULL && levels > 0 &&
            !C3D_TexInitWithParams(&t->tex, NULL,
                                   (C3D_TexInitParams) { pw, ph, levels, gpu_texcolor(format), GPU_TEX_2D, false })) {
            levels = 0; // No room for the levels: try one.
        }
        if (t != NULL && levels == 0) {
            int made = C3D_TexInit(&t->tex, pw, ph, gpu_texcolor(format));
            if (!made && tex_retry_setting() != 0 && upload_find_memory()) {
                made = C3D_TexInit(&t->tex, pw, ph, gpu_texcolor(format));
            }
            if (!made) {
                free(t);
                t = NULL;
            }
        }
        if (t == NULL) {
            static int sFailures;
            missing_note(tex, NULL); // DKR_TEX_RETRY
            if (sMissingRetrying) {
                return; // Counted when it first failed
            }
            gPlatCounters[PLAT_COUNTER_TEXTURE_FAILED]++;
            if ((sFailures++ % 50) == 0) {
                plat_log("texture %ux%u allocation failed (%d failures, linear free %lu)", pw, ph, sFailures,
                         (unsigned long) linearSpaceFree());
            }
            return;
        }
        t->levels = levels;
        texture_link(t);
        tex->backendData = t;
    } else if (in_vram(t->tex.data)) {
        // Written again, by the CPU, which can't write VRAM: into new linear memory (P17).
        u32 total = C3D_TexCalcTotalSize(t->tex.size, t->levels);
        void *data = linearAlloc(total);
        C3DTexture *old = calloc(1, sizeof(C3DTexture));
        if (data == NULL || old == NULL) {
            linearFree(data);
            free(old);
            return; // Keeps the old picture.
        }
        old->tex.data = t->tex.data;
        move_shares(t->tex.data, data);
        t->tex.data = data;
        sVramTextureBytes -= total;
        defer_delete(old);
    }
    // Swizzled straight into the texture's memory in 8x8 tiles, top row first (the GPU samples t = 0 from the start
    // of the data). No temporary buffer: when the heap was short, skipping the upload left whatever the memory held
    // before, such as an old solid black texture.
    data = (u8 *) t->tex.data;
    if (sSlowUpload < 0) {
        sSlowUpload = plat_switch("DKR_TEX_SLOW_UPLOAD", 0);
    }
    if (!sSlowUpload) {
        upload_level0(data, tex, format, pw, ph, resample);
    } else {
        for (ty = 0; ty < ph; ty += 8) {
            for (tx = 0; tx < pw; tx += 8) {
                u8 *tile = &data[((ty / 8) * (pw / 8) + tx / 8) * 64 * bytes];
                for (i = 0; i < 64; i++) {
                    put_texel(tile, format, sTileOrder[i], gpu_texel(tex, format, pw, ph, resample, tx + (i & 7),
                                                                      ty + (i >> 3)));
                }
            }
        }
    }
    t->resample = resample;
    t->scaleU = resample ? 1.0f : (float) w / pw;
    t->scaleV = resample ? 1.0f : (float) h / ph;
    if (t->levels > 0 && !upload_mip_levels(t, tex, format)) {
        t->levels = 0; // Out of memory for the temporary image: the levels hold nothing, so they aren't used.
    }
    set_texture_filter(t, tex, tex->filter == GFX_FILTER_POINT);
    C3D_TexSetWrap(&t->tex, wrap_param(tex->wrapS), wrap_param(tex->wrapT));
    gpu_flush(data, C3D_TexCalcTotalSize(t->tex.size, t->levels));
    if (!t->toVram && plat_switch("DKR_TEX_VRAM", tex_vram_default())) {
        t->toVram = 1; // Copied over by promote_textures.
        sToVram++;
    }
    late_note_upload(tex, t);
    forget_gpu_state();
}

/* For snapshots: logs a texture whose memory no longer holds what was uploaded. */
PLAT_COLD static void verify_texture(const GfxTexture *tex) {
    const C3DTexture *t = (const C3DTexture *) tex->backendData;
    unsigned int pw, ph, tx, ty, wrong = 0, firstAt = 0;
    u32 firstGot = 0, firstWant = 0;
    const u8 *data;
    int format, i;

    if (t == NULL) {
        plat_log("  texture %p %dx%d has no GPU copy", (const void *) tex, tex->width, tex->height);
        return;
    }
    pw = t->tex.width;
    ph = t->tex.height;
    format = gpu_format(tex);
    data = (const u8 *) t->tex.data;
    // Read what is in memory, not what the CPU cache holds.
    GSPGPU_FlushDataCache(data, t->tex.size);
    GSPGPU_InvalidateDataCache(data, t->tex.size);
    for (ty = 0; ty < ph; ty += 8) {
        for (tx = 0; tx < pw; tx += 8) {
            const u8 *tile = &data[((ty / 8) * (pw / 8) + tx / 8) * 64 * gfx_texel_bytes(format)];
            for (i = 0; i < 64; i++) {
                u32 want = gpu_texel(tex, format, pw, ph, t->resample, tx + (i & 7), ty + (i >> 3));
                u32 got = get_texel(tile, format, sTileOrder[i]);
                if (got != want) {
                    if (wrong++ == 0) {
                        firstAt = (ty + (i >> 3)) * pw + tx + (i & 7);
                        firstGot = got;
                        firstWant = want;
                    }
                }
            }
        }
    }
    if (wrong > 0) {
        plat_log("  texture %p %dx%d at %p: %u of %u texels changed, first at %u: %08lX instead of %08lX",
                 (const void *) tex, tex->width, tex->height, (const void *) data, wrong, pw * ph, firstAt,
                 (unsigned long) firstGot, (unsigned long) firstWant);
    }
}

void gfxb_texture_free(GfxTexture *tex) {
    tex_cache_dirty(); // gpu_cuts.inc
    C3DTexture *t = (C3DTexture *) tex->backendData;
    if (__builtin_expect(sMissingCount > 0, 0)) {
        missing_forget(tex);
    }
    if (t == NULL) {
        return;
    }
    tex->backendData = NULL;
    late_forget(tex);
    defer_delete(t);
}

#include "gpu_late_check.inc" // DKR_TEX_LATE_CHECK

/* The GPU may still be drawing with the texture, and this frame may have used it: deletes it once the GPU has drawn
 * this frame (process_pending_frees). */
static void defer_delete(C3DTexture *t) {
    FrameSlot *slot = &sSlots[sRec];
    if (slot->numFrees == slot->freesCapacity) {
        int capacity = slot->freesCapacity ? slot->freesCapacity * 2 : 256;
        C3DTexture **list = realloc(slot->frees, capacity * sizeof(C3DTexture *));
        if (list == NULL) {
            texture_unlink(t);
            if (!t->shared) {
                C3D_TexDelete(&t->tex); // Out of memory: delete now and risk a glitch.
            }
            free(t);
            return;
        }
        slot->frees = list;
        slot->freesCapacity = capacity;
    }
    slot->frees[slot->numFrees++] = t;
}

void gfxb_texture_share(GfxTexture *dst, const GfxTexture *src) {
    tex_cache_dirty(); // gpu_cuts.inc
    const C3DTexture *s = (const C3DTexture *) src->backendData;
    C3DTexture *t;
    if (s == NULL || (t = malloc(sizeof(C3DTexture))) == NULL) {
        missing_note(dst, src);
        return; // Drawn white, like a texture that couldn't be uploaded, until it is (DKR_TEX_RETRY).
    }
    // The same memory with another sampler setting: only the C3D_Tex's parameters differ.
    *t = *s;
    t->shared = 1;
    t->toVram = 0;
    texture_link(t); // Follows its memory when that moves (move_shares).
    set_texture_filter(t, dst, dst->filter == GFX_FILTER_POINT);
    dst->backendData = t;
}

/******************************** Combiner ********************************/

/* What a stage's constant colour holds. */
typedef struct ConstSlot {
    int rgb;   // GFX_CC_* source in the RGB channels, or -1 if unused
    int alpha; // GFX_CC_* source in the alpha channel, or -1 if unused
} ConstSlot;

/* A ConstSlot.rgb that means the stage's constant is TevStage.rawConst. */
#define CONST_RAW (-3)

typedef struct TevStage {
    GPU_TEVSRC rgbSrc[3], alphaSrc[3];
    int rgbOp[3], alphaOp[3];
    GPU_COMBINEFUNC rgbFunc, alphaFunc;
    ConstSlot konst;
    u32 rawConst;
} TevStage;

typedef struct TevProgram {
    TevStage stages[6];
    int numStages;
    int bufferMask; // Stages whose RGB result goes to the combiner buffer (bit 0 = stage 0)
} TevProgram;

static int is_const_input(int in) {
    return in == GFX_CC_PRIM || in == GFX_CC_ENV || in == GFX_CC_PRIM_ALPHA || in == GFX_CC_ENV_ALPHA ||
           in == GFX_CC_ONE || in == GFX_CC_PRIM_LOD_FRACTION || in == GFX_CC_ZERO;
}

/* Reserves a place in the stage's constant for "in". Returns 0 if the constant is already used for something else. */
static int claim_const(ConstSlot *k, int in, int isAlphaChannel) {
    int want;
    switch (in) {
        case GFX_CC_PRIM_ALPHA:
        case GFX_CC_ENV_ALPHA:
            // Read through the alpha channel of the constant.
            want = (in == GFX_CC_PRIM_ALPHA) ? GFX_CC_PRIM : GFX_CC_ENV;
            if (k->alpha == -1 || k->alpha == want) {
                k->alpha = want;
                return 1;
            }
            return 0;
        case GFX_CC_ONE:
        case GFX_CC_ZERO:
        case GFX_CC_PRIM_LOD_FRACTION:
        default:
            if (isAlphaChannel) {
                if (k->alpha == -1 || k->alpha == in) {
                    k->alpha = in;
                    return 1;
                }
                return 0;
            }
            if (k->rgb == -1 || k->rgb == in) {
                k->rgb = in;
                return 1;
            }
            return 0;
    }
}

/* Maps a combiner input to a TEV source and operand. "prev" is what COMBINED refers to in this stage. */
static void map_input(int in, int isAlpha, GPU_TEVSRC prev, GPU_TEVSRC *src, int *op) {
    int alphaOperand = isAlpha ? GPU_TEVOP_A_SRC_ALPHA : GPU_TEVOP_RGB_SRC_ALPHA;
    int colorOperand = isAlpha ? GPU_TEVOP_A_SRC_ALPHA : GPU_TEVOP_RGB_SRC_COLOR;
    switch (in) {
        case GFX_CC_TEXEL0: *src = GPU_TEXTURE0; *op = colorOperand; break;
        case GFX_CC_TEXEL1: *src = GPU_TEXTURE1; *op = colorOperand; break;
        case GFX_CC_TEXEL0_ALPHA: *src = GPU_TEXTURE0; *op = alphaOperand; break;
        case GFX_CC_TEXEL1_ALPHA: *src = GPU_TEXTURE1; *op = alphaOperand; break;
        case GFX_CC_SHADE: *src = GPU_PRIMARY_COLOR; *op = colorOperand; break;
        case GFX_CC_SHADE_ALPHA: *src = GPU_PRIMARY_COLOR; *op = alphaOperand; break;
        case GFX_CC_COMBINED: *src = prev; *op = colorOperand; break;
        case GFX_CC_COMBINED_ALPHA: *src = prev; *op = alphaOperand; break;
        case GFX_CC_PRIM_ALPHA:
        case GFX_CC_ENV_ALPHA: *src = GPU_CONSTANT; *op = alphaOperand; break;
        default: *src = GPU_CONSTANT; *op = colorOperand; break; // PRIM, ENV, ONE, ZERO, LOD
    }
}

/* Compiles one (a - b) * c + d equation into a stage's RGB or alpha half. Returns 0 if constants conflict. */
static int compile_equation(TevStage *st, const GfxCCEquation *eq, int isAlpha, GPU_TEVSRC prev) {
    GPU_TEVSRC *src = isAlpha ? st->alphaSrc : st->rgbSrc;
    int *op = isAlpha ? st->alphaOp : st->rgbOp;
    GPU_COMBINEFUNC *func = isAlpha ? &st->alphaFunc : &st->rgbFunc;
    int a = eq->a, b = eq->b, c = eq->c, d = eq->d;
    int inputs[3];
    int n, i;

    if (c == GFX_CC_ZERO || a == b) {
        // Just d.
        *func = GPU_REPLACE;
        inputs[0] = d;
        n = 1;
    } else if (b == GFX_CC_ZERO && d == GFX_CC_ZERO) {
        // Checked before the interpolation below, which would otherwise need a constant for the zero.
        if (c == GFX_CC_ONE) {
            *func = GPU_REPLACE;
            inputs[0] = a;
            n = 1;
        } else {
            *func = GPU_MODULATE;
            inputs[0] = a;
            inputs[1] = c;
            n = 2;
        }
    } else if (b == d) {
        // a * c + b * (1 - c)
        *func = GPU_INTERPOLATE;
        inputs[0] = a;
        inputs[1] = b;
        inputs[2] = c;
        n = 3;
    } else if (b == GFX_CC_ZERO) {
        *func = GPU_MULTIPLY_ADD;
        inputs[0] = a;
        inputs[1] = c;
        inputs[2] = d;
        n = 3;
    } else if (a == GFX_CC_ONE && b != GFX_CC_ZERO && d == b) {
        *func = GPU_INTERPOLATE;
        inputs[0] = a;
        inputs[1] = b;
        inputs[2] = c;
        n = 3;
    } else {
        // (a - b) * c + d is approximated as a * c + d. None of the combiners DKR uses get here.
        *func = GPU_MULTIPLY_ADD;
        inputs[0] = a;
        inputs[1] = c;
        inputs[2] = d;
        n = 3;
    }
    for (i = 0; i < n; i++) {
        if (is_const_input(inputs[i]) && !claim_const(&st->konst, inputs[i], isAlpha)) {
            return 0;
        }
        map_input(inputs[i], isAlpha, prev, &src[i], &op[i]);
    }
    for (; i < 3; i++) {
        src[i] = GPU_PRIMARY_COLOR;
        op[i] = 0;
    }
    return 1;
}

static void init_stage(TevStage *st) {
    int i;
    memset(st, 0, sizeof(*st));
    st->konst.rgb = -1;
    st->konst.alpha = -1;
    for (i = 0; i < 3; i++) {
        st->rgbSrc[i] = GPU_PREVIOUS;
        st->alphaSrc[i] = GPU_PREVIOUS;
    }
    st->rgbFunc = GPU_REPLACE;
    st->alphaFunc = GPU_REPLACE;
}

/*
 * Fog. The N64 computes a fog factor per vertex from z / w. Interpolating that is wrong once the GPU clips a triangle
 * at the near plane (the N64 recomputes it for the new vertices), which washed out geometry close to the camera.
 * So by default the GPU's fog unit applies the same linear function per pixel, from a lookup table indexed by depth.
 * DKR_VERTEX_FOG=1 restores the per vertex version, DKR_NO_FOG=1 turns fog off.
 */
enum { FOG_PIXEL, FOG_VERTEX, FOG_OFF };

static void __attribute__((noinline, cold)) read_fog_mode(void) {
    sFogMode = plat_switch("DKR_NO_FOG", 0) != 0 ? FOG_OFF : plat_switch("DKR_VERTEX_FOG", 0) != 0 ? FOG_VERTEX : FOG_PIXEL;
}

static inline int fog_mode(void) {
    if (__builtin_expect(sFogMode < 0, 0)) {
        read_fog_mode();
    }
    return sFogMode;
}

static int sLutMul = 0x7FFFFFFF, sLutOffset; // What the fog table was made for
static int sFogOn = -1;

/* Builds and binds the fog table for the draw's fog settings. Out of line: a draw's fog settings mostly match the
 * table's, so the per-draw code doesn't carry this. */
static C3D_FogLut sFogLutData; // The table sLutMul and sLutOffset made (also written as words, gpu_raw.inc)
static short sRawLutMul = 0x7FFF, sRawLutOffset; // DKR_RAW_REGS: the table the GPU has (gpu_raw.inc raw_fog_lut)

static void __attribute__((noinline)) bind_fog_lut(const GfxDrawState *state) {
    float data[256];
    int i;
    // Depth d runs from 1 at the near plane to 0 at the far plane, and z / w = 1 - 2d (see to_screen).
    for (i = 0; i <= 128; i++) {
        float zw = 1.0f - 2.0f * (i / 128.0f);
        float fog = zw * state->fogMul + state->fogOffset;
        float keep;
        fog = (fog < 0.0f) ? 0.0f : (fog > 255.0f) ? 255.0f : fog;
        keep = 1.0f - fog / 255.0f; // The table holds how much of the original colour remains.
        if (i < 128) {
            data[i] = keep;
        }
        if (i > 0) {
            data[i + 127] = keep - data[i - 1];
        }
    }
    FogLut_FromArray(&sFogLutData, data);
    C3D_FogLutBind(&sFogLutData);
    sRawLutMul = 0x7FFF; // citro3d may write it: unknown to the raw path
    sLutMul = state->fogMul;
    sLutOffset = state->fogOffset;
}

/* The fog table bound is not known (the GS ladder bound its own): the next fogged draw makes and binds it again. */
static void forget_fog_lut(void) {
    sLutMul = 0x7FFFFFFF;
    sRawLutMul = 0x7FFF;
}

PLAT_HOT static void apply_fog(const GfxDrawState *state) {
    int on = state->fogEnabled && fog_mode() == FOG_PIXEL;

    if (on && (state->fogMul != sLutMul || state->fogOffset != sLutOffset)) {
        bind_fog_lut(state);
    }
    if (on) {
        u32 color = state->fog[0] | (state->fog[1] << 8) | (state->fog[2] << 16);
        if (!sGpu.known || color != sGpu.fogColor) {
            C3D_FogColor(color);
            sGpu.fogColor = color;
        }
    }
    if (!sGpu.known || on != sFogOn) {
        C3D_FogGasMode(on ? GPU_FOG : GPU_NO_FOG, GPU_PLAIN_DENSITY, false);
        sFogOn = on;
    }
}

/*
 * Colour boost (roadmap item G2). The 3DS screen looks washed out next to a CRT, so the colour of every draw can be
 * pushed away from its grey: out = c + t * (c - L), where L is c's luma (0.299 R + 0.587 G + 0.114 B) and t the
 * strength. That keeps black, white and greys as they were, and as it is linear, blending and fog come out as if it
 * were applied to the finished picture. The combiner has six stages and DKR's combiners use one or two; four more
 * work it out, each stage's result clamped to 0..1, so every step is arranged to stay in range:
 *  - the game's last stage also writes its colour c to the combiner buffer,
 *  - y = K c + A                                      (K = t / (2 (1 - t)), A = 1/2 - 1/(4 (1 - t)))
 *  - f = dot3(1 - y, w / 2 + 1/2) = 1/2 + ... = (1/2 - t L) / (1 - t)
 *  - D = t c + (1 - t) f = t (c - L) + 1/2            (the buffer's c, then f)
 *  - out = c + D - 1/2                                (signed add)
 * dot3 computes 4 * sum((a - 1/2) (b - 1/2)), which is where the halves go. t is at most 1/2 so that A stays above
 * zero. The alpha is passed through untouched (or worked out by a stage the game's combiner needed for alpha only,
 * see alpha_only_stage). A combiner that still needs more than two stages is drawn without it: the buffer can only
 * be written by the first four stages. (The first version missed that DKR's track combiner takes three, so the boost
 * left most of the picture as it was.)
 */
static const float sBoostStrength[4] = { 0.0f, 0.15f, 0.3f, 0.5f };

static u8 unit_byte(float v) {
    return (u8) (v * 255.0f + 0.5f);
}

static void boost_stage(TevStage *st, GPU_COMBINEFUNC func, GPU_TEVSRC a, int aOp, GPU_TEVSRC b, int bOp, GPU_TEVSRC c,
                        int cOp, u32 konst) {
    init_stage(st);
    st->rgbFunc = func;
    st->rgbSrc[0] = a;
    st->rgbSrc[1] = b;
    st->rgbSrc[2] = c;
    st->rgbOp[0] = aOp;
    st->rgbOp[1] = bOp;
    st->rgbOp[2] = cOp;
    st->konst.rgb = CONST_RAW;
    st->rawConst = konst;
}

/*
 * Whether a stage only works on alpha and passes the colour through: the second half of a cycle whose colour and
 * alpha equations needed different constants (compile_combiner). Its alpha half can ride along in a colour boost
 * stage, whose alpha half is free.
 */
static int alpha_only_stage(const TevStage *st) {
    int i;
    if (st->rgbFunc != GPU_REPLACE || st->rgbSrc[0] != GPU_PREVIOUS || st->rgbOp[0] != GPU_TEVOP_RGB_SRC_COLOR ||
        st->konst.rgb != -1) {
        return 0;
    }
    for (i = 0; i < 3; i++) {
        if (st->alphaSrc[i] == GPU_CONSTANT && st->konst.alpha == -1) {
            return 0; // Reads the zero constant of a first cycle: keep it where it is.
        }
    }
    return 1;
}

static void add_colour_boost(TevProgram *prog, int level) {
    float t = sBoostStrength[level];
    u8 k = unit_byte(t / (2.0f * (1.0f - t))), a = unit_byte(0.5f - 0.25f / (1.0f - t)), lerp = unit_byte(t);
    u32 weights = unit_byte(0.5f + 0.299f / 2) | (unit_byte(0.5f + 0.587f / 2) << 8) |
                  (unit_byte(0.5f + 0.114f / 2) << 16);
    TevStage *st, alphaStage;
    int moveAlpha;

    if (level <= 0 || prog->numStages < 1) {
        return;
    }
    // DKR's most common combiner (track geometry: texture times shade, then a blend towards the environment colour
    // with the primitive alpha) takes three stages, the last for alpha only. Its alpha moves into the dot3 stage.
    moveAlpha = prog->numStages == 3 && alpha_only_stage(&prog->stages[2]);
    if (moveAlpha) {
        alphaStage = prog->stages[2];
        prog->numStages = 2;
    }
    if (prog->numStages > 2) {
        static int sLogged;
        if (!sLogged) {
            sLogged = 1;
            plat_log("colour boost: a combiner of %d stages is drawn without it", prog->numStages);
        }
        return;
    }
    prog->bufferMask = 1 << (prog->numStages - 1);
    st = &prog->stages[prog->numStages++];
    boost_stage(st, GPU_MULTIPLY_ADD, GPU_PREVIOUS, GPU_TEVOP_RGB_SRC_COLOR, GPU_CONSTANT, GPU_TEVOP_RGB_SRC_COLOR,
                GPU_CONSTANT, GPU_TEVOP_RGB_SRC_ALPHA, k | (k << 8) | (k << 16) | ((u32) a << 24));
    st = &prog->stages[prog->numStages++];
    boost_stage(st, GPU_DOT3_RGB, GPU_PREVIOUS, GPU_TEVOP_RGB_ONE_MINUS_SRC_COLOR, GPU_CONSTANT,
                GPU_TEVOP_RGB_SRC_COLOR, GPU_PREVIOUS, GPU_TEVOP_RGB_SRC_COLOR, weights);
    if (moveAlpha) {
        memcpy(st->alphaSrc, alphaStage.alphaSrc, sizeof(st->alphaSrc));
        memcpy(st->alphaOp, alphaStage.alphaOp, sizeof(st->alphaOp));
        st->alphaFunc = alphaStage.alphaFunc;
        st->konst.alpha = alphaStage.konst.alpha;
    }
    st = &prog->stages[prog->numStages++];
    boost_stage(st, GPU_INTERPOLATE, GPU_PREVIOUS_BUFFER, GPU_TEVOP_RGB_SRC_COLOR, GPU_PREVIOUS,
                GPU_TEVOP_RGB_SRC_COLOR, GPU_CONSTANT, GPU_TEVOP_RGB_SRC_COLOR, lerp | (lerp << 8) | (lerp << 16));
    st = &prog->stages[prog->numStages++];
    boost_stage(st, GPU_ADD_SIGNED, GPU_PREVIOUS_BUFFER, GPU_TEVOP_RGB_SRC_COLOR, GPU_PREVIOUS,
                GPU_TEVOP_RGB_SRC_COLOR, GPU_PREVIOUS, GPU_TEVOP_RGB_SRC_COLOR, 0);
}

/* Out of line: only a draw whose combiner differs from the last one compiled runs it, so the per-draw code doesn't
 * carry it. */
static void __attribute__((noinline)) compile_combiner(const GfxDrawState *state, TevProgram *prog, int boost) {
    static const GfxCCEquation passthrough = { GFX_CC_ZERO, GFX_CC_ZERO, GFX_CC_ZERO, GFX_CC_COMBINED };
    int cycle;

    prog->numStages = 0;
    prog->bufferMask = 0;
    for (cycle = 0; cycle < state->combiner.numCycles; cycle++) {
        TevStage *st = &prog->stages[prog->numStages];
        // COMBINED reads the previous stage. In the first cycle there is none, so it reads zero (a constant).
        GPU_TEVSRC prev = (prog->numStages == 0) ? GPU_CONSTANT : GPU_PREVIOUS;

        init_stage(st);
        if (compile_equation(st, &state->combiner.rgb[cycle], 0, prev) &&
            compile_equation(st, &state->combiner.alpha[cycle], 1, prev)) {
            prog->numStages++;
            continue;
        }
        // The colour and alpha equations need different constants: split them over two stages.
        init_stage(st);
        compile_equation(st, &state->combiner.rgb[cycle], 0, prev);
        compile_equation(st, &passthrough, 1, prev);
        prog->numStages++;
        st = &prog->stages[prog->numStages];
        init_stage(st);
        compile_equation(st, &passthrough, 0, GPU_PREVIOUS);
        compile_equation(st, &state->combiner.alpha[cycle], 1, prev == GPU_CONSTANT ? GPU_CONSTANT : GPU_PREVIOUS);
        prog->numStages++;
    }
    if (state->fogEnabled && fog_mode() == FOG_VERTEX) {
        // Blend towards the fog colour by the vertex alpha, keeping the combined alpha.
        TevStage *st = &prog->stages[prog->numStages++];
        init_stage(st);
        st->rgbFunc = GPU_INTERPOLATE;
        st->rgbSrc[0] = GPU_CONSTANT;
        st->rgbSrc[1] = GPU_PREVIOUS;
        st->rgbSrc[2] = GPU_PRIMARY_COLOR;
        st->rgbOp[0] = GPU_TEVOP_RGB_SRC_COLOR;
        st->rgbOp[1] = GPU_TEVOP_RGB_SRC_COLOR;
        st->rgbOp[2] = GPU_TEVOP_RGB_SRC_ALPHA;
        st->konst.rgb = -2; // fog colour
    }
    add_colour_boost(prog, boost);
}

static u32 const_value(const GfxDrawState *state, int source, int channel) {
    const unsigned char *c;
    switch (source) {
        case GFX_CC_PRIM: c = state->prim; break;
        case GFX_CC_ENV: c = state->env; break;
        case -2: c = state->fog; break;
        case GFX_CC_ONE: return 255;
        case GFX_CC_PRIM_LOD_FRACTION: return state->primLodFrac;
        default: return 0;
    }
    return c[channel];
}

/* What the combiner stages are made from. */
typedef struct CombinerInputs {
    GfxCombiner combiner;
    unsigned char prim[4], env[4], fog[4];
    unsigned char primLodFrac;
    unsigned char fogStage;
    unsigned char boost;
} __attribute__((aligned(4))) CombinerInputs; // Whole words, compared as such (apply_combiner)

/* Whether two blocks of n words are the same: in place of a library memcmp, a call into code that is otherwise never
 * in the instruction cache (what the per-draw code pays for it). */
static inline int same_words(const void *a, const void *b, unsigned int n) {
    const u32 *wa = (const u32 *) a, *wb = (const u32 *) b;
    unsigned int i;
#pragma GCC unroll 1
    for (i = 0; i < n; i++) {
        if (wa[i] != wb[i]) {
            return 0;
        }
    }
    return 1;
}

PLAT_HOT static void apply_combiner(const GfxDrawState *state) {
    // The last combiner compiled, which most batches share with the one before.
    static TevProgram sProg;
    static CombinerInputs sLast;
    static int sCompiled;
    CombinerInputs in;
    int i;

    memset(&in, 0, sizeof(in));
    in.combiner = state->combiner;
    memcpy(in.prim, state->prim, 4);
    memcpy(in.env, state->env, 4);
    memcpy(in.fog, state->fog, 4);
    in.primLodFrac = state->primLodFrac;
    in.fogStage = state->fogEnabled && fog_mode() == FOG_VERTEX;
    // Not for the depth only draws that clear the depth buffer, which write no colour.
    in.boost = sDepthOnly ? 0 : sColourBoost;
    _Static_assert(sizeof(in) % 4 == 0 && sizeof(C3D_TexEnv) % 4 == 0, "the combiner inputs and stages are compared as words");
    if (sCompiled && same_words(&in, &sLast, sizeof(in) / 4)) {
        if (sGpu.known) {
            return; // Same stages as the last batch.
        }
    } else if (!sCompiled || memcmp(&in.combiner, &sLast.combiner, sizeof(in.combiner)) != 0 ||
               in.fogStage != sLast.fogStage || in.boost != sLast.boost) {
#ifdef PICA_ALL
        // TEV program cache (PICA_ALL test build): the combiners compiled lately, looked up by their inputs, so
        // alternating between a few combiners doesn't compile them again each time.
        enum { TEV_CACHE = 16 };
        static struct {
            GfxCombiner combiner;
            unsigned char fogStage, boost, used;
            TevProgram prog;
        } sTevCache[TEV_CACHE];
        static unsigned int sTevNext;
        unsigned int t;
        for (t = 0; t < TEV_CACHE; t++) {
            if (sTevCache[t].used && sTevCache[t].fogStage == in.fogStage && sTevCache[t].boost == in.boost &&
                memcmp(&sTevCache[t].combiner, &in.combiner, sizeof(in.combiner)) == 0) {
                break;
            }
        }
        if (t < TEV_CACHE) {
            sProg = sTevCache[t].prog;
        } else {
            compile_combiner(state, &sProg, in.boost);
            t = sTevNext++ % TEV_CACHE;
            sTevCache[t].combiner = in.combiner;
            sTevCache[t].fogStage = in.fogStage;
            sTevCache[t].boost = in.boost;
            sTevCache[t].used = 1;
            sTevCache[t].prog = sProg;
        }
#else
        compile_combiner(state, &sProg, in.boost);
#endif
        sCompiled = 1;
    }
    sLast = in;
    for (i = 0; i < 6; i++) {
        C3D_TexEnv stage;
        C3D_TexEnv *env = &stage;
        C3D_TexEnvInit(env);
        if (i < sProg.numStages) {
            const TevStage *st = &sProg.stages[i];
            u32 r, g, b, a;
            C3D_TexEnvSrc(env, C3D_RGB, st->rgbSrc[0], st->rgbSrc[1], st->rgbSrc[2]);
            C3D_TexEnvSrc(env, C3D_Alpha, st->alphaSrc[0], st->alphaSrc[1], st->alphaSrc[2]);
            C3D_TexEnvOpRgb(env, st->rgbOp[0], st->rgbOp[1], st->rgbOp[2]);
            C3D_TexEnvOpAlpha(env, st->alphaOp[0], st->alphaOp[1], st->alphaOp[2]);
            C3D_TexEnvFunc(env, C3D_RGB, st->rgbFunc);
            C3D_TexEnvFunc(env, C3D_Alpha, st->alphaFunc);
            if (st->konst.rgb == CONST_RAW) {
                a = st->rawConst >> 24;
                if (st->konst.alpha != -1) {
                    a = const_value(state, st->konst.alpha, 3);
                    if (st->konst.alpha == GFX_CC_ONE || st->konst.alpha == GFX_CC_PRIM_LOD_FRACTION) {
                        a = const_value(state, st->konst.alpha, 0);
                    }
                }
                C3D_TexEnvColor(env, (st->rawConst & 0xFFFFFF) | (a << 24));
            } else {
                r = const_value(state, st->konst.rgb, 0);
                g = const_value(state, st->konst.rgb, 1);
                b = const_value(state, st->konst.rgb, 2);
                a = const_value(state, st->konst.alpha, 3);
                if (st->konst.alpha == GFX_CC_ONE || st->konst.alpha == GFX_CC_PRIM_LOD_FRACTION) {
                    a = const_value(state, st->konst.alpha, 0);
                }
                C3D_TexEnvColor(env, r | (g << 8) | (b << 16) | (a << 24));
            }
        } else {
            // Unused stages pass the previous stage through.
            C3D_TexEnvSrc(env, C3D_Both, GPU_PREVIOUS, GPU_PREVIOUS, GPU_PREVIOUS);
            C3D_TexEnvFunc(env, C3D_Both, GPU_REPLACE);
        }
        if (!sGpu.known || !same_words(&stage, &sGpu.texEnv[i], sizeof(stage) / 4)) {
            C3D_SetTexEnv(i, &stage);
            sGpu.texEnv[i] = stage;
        }
    }
    if (!sGpu.known || sProg.bufferMask != sGpu.texEnvBuf) {
        C3D_TexEnvBufUpdate(C3D_RGB, sProg.bufferMask);
        sGpu.texEnvBuf = sProg.bufferMask;
    }
}

/******************************** Drawing ********************************/

/* The Show mipmap setting changed since a texture's levels were built: builds them again. The GPU may still be
 * drawing the last frame with them, which can show one frame of mixed levels. Off the per-draw path: cold. */
static void __attribute__((noinline, cold)) retint_levels(C3DTexture *t, GfxTexture *tex) {
    tex_cache_dirty(); // gpu_cuts.inc
    if (upload_mip_levels(t, tex, gpu_format(tex))) {
        gpu_flush(t->tex.data, C3D_TexCalcTotalSize(t->tex.size, t->levels));
    }
    t->tinted = sMipmapsShown;
}

/* Returns whether the texture changed. */
PLAT_HOT static int bind_texture(int unit, GfxTexture *tex, float *scaleU, float *scaleV) {
    C3DTexture *t = (tex != NULL) ? (C3DTexture *) tex->backendData : NULL;
    C3D_Tex *bind = (t != NULL) ? &t->tex : &sWhiteTex;
    int changed = !sGpu.known || bind != sGpu.tex[unit];
    if (tex != NULL && t == NULL) {
        sFrameNoGpuTex++;
    }
    if (t != NULL) {
        *scaleU = t->scaleU;
        *scaleV = t->scaleV;
        // Only a texture with levels has mipmap settings to keep up to date: without them its maxLevel is 0 already
        // (set_texture_filter).
        if (t->levels > 0) {
            int maxLevel;
            if (t->tinted != sMipmapsShown && tex->pixels != NULL && !in_vram(t->tex.data)) {
                retint_levels(t, tex);
            }
            maxLevel = (sMipmapsUsed && !t->point) ? t->levels : 0;
            if (t->tex.maxLevel != maxLevel) {
                t->tex.maxLevel = maxLevel; // The mipmap setting changed since it was set.
                changed = 1;
            }
        }
    } else {
        *scaleU = 1.0f;
        *scaleV = 1.0f;
    }
    if (changed) {
        C3D_TexBind(unit, bind);
        sGpu.tex[unit] = bind;
    }
    return changed;
}

/* Converts a scissor rectangle on the N64 screen to the rotated framebuffer, for a flat draw or a 3D one. Out of
 * line: it runs when the scissor changes, a few times a frame, not for every draw. */
static void __attribute__((noinline)) set_scissor(const short rect[4], int flat) {
    float x0, x1;
    int left, right, top, bottom;
    if (flat && sWide) {
        x0 = gfx_flat_px(rect[0], NARROW, TOP_WIDTH);
        x1 = gfx_flat_px(rect[2], NARROW, TOP_WIDTH);
    } else {
        float scale = (flat ? NARROW : sScale3D) * ((float) TOP_WIDTH / GFX_SCREEN_WIDTH);
        x0 = TOP_WIDTH / 2 + (rect[0] - GFX_SCREEN_WIDTH / 2) * scale;
        x1 = TOP_WIDTH / 2 + (rect[2] - GFX_SCREEN_WIDTH / 2) * scale;
    }
    if (sWide && rect[2] >= GFX_SCREEN_WIDTH - 1) {
        // A scissor ending at x = 319 would leave the last columns of the wide screen undrawn (flat: 398.75 pixels,
        // so the post-race screen's tiles stopped two columns short of the right edge).
        x1 = TOP_WIDTH;
    }
    // Framebuffer x runs along the screen's y axis (bottom to top), framebuffer y along the screen's x axis.
    left = TOP_HEIGHT - rect[3];
    right = TOP_HEIGHT - rect[1];
    top = TOP_WIDTH - (int) x1;
    bottom = TOP_WIDTH - (int) x0;
    if (left < 0) left = 0;
    if (top < 0) top = 0;
    if (right > TOP_HEIGHT) right = TOP_HEIGHT;
    if (bottom > TOP_WIDTH) bottom = TOP_WIDTH;
    {
        static int sNoScissor = -1;
        if (sNoScissor < 0) {
            sNoScissor = plat_getenv("DKR_NO_SCISSOR") != NULL;
        }
        if (sNoScissor) {
            C3D_SetScissor(GPU_SCISSOR_DISABLE, 0, 0, 0, 0);
            return;
        }
    }
    if (right <= left || bottom <= top) {
        // Nothing inside: citro3d would wrap an empty rectangle's right - 1 round to 1023, turning the scissor off on
        // that side. Keeping out everything inside the whole screen draws nothing instead.
        C3D_SetScissor(GPU_SCISSOR_INVERT, 0, 0, TOP_HEIGHT * sRenderScale, TOP_WIDTH * sScaleX);
        return;
    }
    if (__builtin_expect(sScissorClamp, 0)) {
        // The colour fill's edges (gpu_cuts.inc colour_fill): only the lines the fill leaves out.
        int from = top * sScaleX, to = bottom * sScaleX;
        if (from < sScissorClampFrom) from = sScissorClampFrom;
        if (to > sScissorClampTo) to = sScissorClampTo;
        if (to <= from) {
            C3D_SetScissor(GPU_SCISSOR_INVERT, 0, 0, TOP_HEIGHT * sRenderScale, TOP_WIDTH * sScaleX);
            return;
        }
        C3D_SetScissor(GPU_SCISSOR_NORMAL, left * sRenderScale, from, right * sRenderScale, to);
        return;
    }
    C3D_SetScissor(GPU_SCISSOR_NORMAL, left * sRenderScale, top * sScaleX, right * sRenderScale, bottom * sScaleX);
}

/*
 * Snapshots on a real New 3DS showed small blended draws (a kart shadow, one letter of text) drawn as if their
 * texture were fully opaque, or their blending off: the shadow came out as a solid black square, the letter as a white
 * box, although the command list set exactly the same state as for the same draws that came out right. Each time the
 * draw before was a large opaque one, so the GPU looks to still be busy with it while the next draw's settings are
 * written. Flushing the framebuffer between them (DKR_FB_FLUSH=1, or 2 for every draw) did not help.
 *
 * DKR_GPU_SPLIT ends the command list before such a draw and starts a new one, which the GPU only begins once it has
 * finished the previous list: 1 before a blended draw that follows an unblended one, 2 whenever the blending, alpha
 * test or depth settings change, 0 (the default, see below) never. This fixed the letter but not the shadows, which
 * come later in a race frame than the first 12 splits allowed. The GPU's command queue holds 32 entries a frame and a
 * frame needs 3 of its own, so at most MAX_DRAIN_SPLITS are made; past SMALL_DRAWS_ONLY, only for draws of a few
 * triangles, which are the ones that showed the problem.
 */
#define MAX_DRAIN_SPLITS 24
#define SMALL_DRAWS_ONLY 16
#define IS_BLENDED(blend) ((blend) == GFX_BLEND_ALPHA || (blend) == GFX_BLEND_ADD || (blend) >= GFX_BLEND_GAIN)

/*
 * The kart shadow still came out as a black square in the hub with the split above. Testing on a New 3DS showed that
 * writing the settings of the first blended draw twice fixes it (an empty triangle before it only sometimes did): the
 * GPU seems to miss some of the settings written right after an unblended draw. Both the split and the second write
 * are done.
 *
 * With the settings written twice the splits turned out not to be needed, and they cost a lot: the switch bench
 * (issue #152, 60 fps) raced the three heaviest tracks with them off at the same average GPU and renderer times, but
 * with no frame over 17 ms instead of 33-50 ms. So since roadmap P19 they are off by default (DKR_GPU_SPLIT=0), with
 * the second write kept; DKR_GPU_SPLIT=1 puts them back.
 */

/*
 * The log behind the character select screen came and went from frame to frame on a New 3DS (issue #25). It is the
 * first draw after the screen clears, which are full screen draws with fog, depth and culling off, and the sky drawn
 * after it would cover it wherever the GPU drew it without its depth settings. So the draw after a clear rectangle is treated like
 * the first blended draw above: its settings are written twice (and with DKR_GPU_SPLIT=1 the command list is split
 * before it).
 * DKR_AFTER_CLEAR=0 leaves that out, for testing.
 */
#define KEY_CLEAR (1u << 19)

/*
 * The Rareware logo in the intro came and went on a New 3DS too. Each fault so far was a draw whose blending or depth
 * settings differ from the draw before it, and only the cases already seen were covered. Two more are left that the
 * intro has every frame: the first draw of a frame (the depth clear, after the previous frame's full screen blended
 * fade; if the GPU missed its depth settings the depth buffer keeps the last frame's logo, and the turning logo fails
 * the depth test against itself), and any other change of the blending, alpha test or depth settings (the sky after
 * the black fill, opaque logo parts after its blended decals). So every such draw now has its settings written twice.
 * Only the known cases also split the command list, as the GPU allows few splits a frame. A race frame has about 35
 * such draws out of about 155. DKR_REWRITE=0 writes twice only in the known cases, as before.
 */

static int sAfterClear = -1, sRewrite = -1; // drain_before_draw's other settings, read with sFlushMode
static unsigned int sLastKey = ~0u;

static void __attribute__((noinline, cold)) read_drain_settings(void) {
    const char *env = plat_getenv("DKR_FB_FLUSH");
    sFlushMode = env != NULL ? atoi(env) : 0;
    plat_log("framebuffer flush between draws: %s",
             sFlushMode == 0 ? "off" : sFlushMode == 1 ? "on state changes" : "always");
    env = plat_getenv("DKR_AFTER_CLEAR");
    sAfterClear = env != NULL ? atoi(env) : 1;
    // DKR_REWRITE=2: every draw's settings written twice, as the GPU also misses texture or combiner settings written
    // right after a draw: an AI Diddy's head and far cliffs dropped out on a New 3DS, more under GPU load, and the
    // switch bench's =2 races were clean where the usual ones flickered (2026-11-01). New 3DS default; the Old 3DS
    // never showed it and keeps =1. A switch, read again for each bench race.
    sRewrite = plat_switch("DKR_REWRITE", plat_old_3ds() ? 1 : 2);
    plat_log("settings written twice: %s", sRewrite == 2   ? "on every draw"
                                           : sRewrite == 3 ? "on every blend, depth or texture change"
                                           : sRewrite    ? "on every blend or depth change"
                                                         : "known cases only");
}

/* Returns whether the draw's settings are to be written twice: a draw whose blending or depth settings differ from
 * the draw before, or the first draw of a frame. */
PLAT_HOT static int drain_before_draw(const GfxDrawState *state, int numTriangles) {
    unsigned int key;
    int split, first;

    if (__builtin_expect(sFlushMode < 0, 0)) {
        read_drain_settings();
    }
    key = state->blend | (state->alphaTest << 4) | (state->alphaRef << 8) | (state->depthTest << 16) |
          (state->depthWrite << 17) | (sDepthOnly << 18) | (sClearing ? KEY_CLEAR : 0);
    if (sFlushMode == 2 || (sFlushMode == 1 && key != sLastKey)) {
        GPUCMD_AddWrite(GPUREG_FRAMEBUFFER_FLUSH, 1);
        GPUCMD_AddWrite(GPUREG_FRAMEBUFFER_INVALIDATE, 1);
    }
    first = (IS_BLENDED(state->blend) && !IS_BLENDED(sLastKey & 0xF)) ||
            (sAfterClear && !sClearing && sLastKey != ~0u && (sLastKey & KEY_CLEAR));
    split = sSplitMode == 2 ? key != sLastKey : sSplitMode == 1 ? first : 0;
    if (split && sVboUsed > 0 && sDrainSplits < MAX_DRAIN_SPLITS &&
        (sDrainSplits < SMALL_DRAWS_ONLY || numTriangles <= 4)) {
        // The GPU reads the vertices so far when it runs the first part of the list.
        flush_new_vertices();
        split_command_list();
        sDrainSplits++;
    }
    if (sRewrite == 3) {
        // DKR_REWRITE=3: also when the draw's texture changes, the cheaper middle way (bench).
        static const GfxTexture *sLastTex;
        if (state->textures[0] != sLastTex) {
            sLastTex = state->textures[0];
            first = 1;
        }
    }
    if (sRewrite && (sFrameFirstDraw || key != sLastKey || sRewrite == 2)) {
        first = 1;
    }
    sFrameFirstDraw = 0;
    sLastKey = key;
    return first;
}

/*
 * DKR_DIAG_ALPHA=1, for finding the cause of the boxes above: blended draws show their texture's alpha as grey and
 * are drawn half transparent. A box that comes out grey has the right blending but an opaque texture; one that shows
 * the letter or shadow shape at full brightness has the right texture but no blending.
 */
static int sDiagAlpha = -1; // Read on the first call; set_all_state only calls while it isn't known to be off

static int __attribute__((noinline, cold)) apply_alpha_diagnostic(const GfxDrawState *state) {
    int i;

    if (sDiagAlpha < 0) {
        sDiagAlpha = plat_getenv("DKR_DIAG_ALPHA") != NULL;
    }
    if (!sDiagAlpha || !IS_BLENDED(state->blend)) {
        return 0;
    }
    for (i = 0; i < 6; i++) {
        C3D_TexEnv *env = C3D_GetTexEnv(i);
        C3D_TexEnvInit(env);
        if (i == 0) {
            C3D_TexEnvSrc(env, C3D_RGB, GPU_TEXTURE0, GPU_PRIMARY_COLOR, GPU_PRIMARY_COLOR);
            C3D_TexEnvOpRgb(env, GPU_TEVOP_RGB_SRC_ALPHA, GPU_TEVOP_RGB_SRC_COLOR, GPU_TEVOP_RGB_SRC_COLOR);
            C3D_TexEnvSrc(env, C3D_Alpha, GPU_CONSTANT, GPU_PRIMARY_COLOR, GPU_PRIMARY_COLOR);
            C3D_TexEnvFunc(env, C3D_Both, GPU_REPLACE);
            C3D_TexEnvColor(env, 0x80FFFFFF);
        } else {
            C3D_TexEnvSrc(env, C3D_Both, GPU_PREVIOUS, GPU_PREVIOUS, GPU_PREVIOUS);
            C3D_TexEnvFunc(env, C3D_Both, GPU_REPLACE);
        }
    }
    return 1;
}

static void __attribute__((noinline, cold)) read_cull_setting(void) {
    sNoCull = plat_switch("DKR_NO_CULL", 0) != 0;
}

PLAT_HOT static void set_draw_state(const GfxDrawState *state) {
    u8 depthEnable, depthFunc, depthMask, cull, early;

    if (!sGpu.known || state->blend != sGpu.blend) {
        switch (state->blend) {
            case GFX_BLEND_ALPHA:
                C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_SRC_ALPHA, GPU_ONE_MINUS_SRC_ALPHA, GPU_ONE, GPU_ZERO);
                break;
            case GFX_BLEND_ADD:
                C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_SRC_ALPHA, GPU_ONE, GPU_ONE, GPU_ZERO);
                break;
            case GFX_BLEND_GAIN: // Graphics upgrades (gfx_backend.h)
                C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_DST_COLOR, GPU_ONE, GPU_ZERO, GPU_ONE);
                break;
            case GFX_BLEND_SUB:
                C3D_AlphaBlend(GPU_BLEND_REVERSE_SUBTRACT, GPU_BLEND_ADD, GPU_SRC_ALPHA, GPU_ONE, GPU_ZERO, GPU_ONE);
                break;
            // Mirror water (gfx_backend.h): the colour buffer's alpha channel (the target is RGBA8) as a weight
            case GFX_BLEND_DSTA_ZERO:
                C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_ZERO, GPU_ONE, GPU_ZERO, GPU_ZERO);
                break;
            case GFX_BLEND_DSTA_SET:
                C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_ZERO, GPU_ONE, GPU_ONE, GPU_ZERO);
                break;
            case GFX_BLEND_KEEP:
                C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_ZERO, GPU_ONE, GPU_ZERO, GPU_ONE);
                break;
            case GFX_BLEND_DSTA_MIX:
                C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_DST_ALPHA, GPU_ONE_MINUS_DST_ALPHA, GPU_ZERO,
                               GPU_ONE);
                break;
            default:
                C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_ONE, GPU_ZERO, GPU_ONE, GPU_ZERO);
                break;
        }
        sGpu.blend = state->blend;
    }
    {
        u8 alphaTest = state->alphaTest, alphaRef = state->alphaRef;
        if (__builtin_expect(sXluAlphaTest < 0, 0)) {
            sXluAlphaTest = plat_switch("DKR_XLU_ALPHA_TEST", !plat_old_3ds()) != 0;
        }
        if (sXluAlphaTest && !alphaTest && !state->depthWrite && !sDepthOnly &&
            (state->blend == GFX_BLEND_ALPHA || state->blend == GFX_BLEND_ADD)) {
            alphaTest = 1;
            alphaRef = 1; // GEQUAL 1: every pixel whose alpha isn't 0
        }
        if (!sGpu.known || alphaTest != sGpu.alphaTest || alphaRef != sGpu.alphaRef) {
            C3D_AlphaTest(alphaTest, GPU_GEQUAL, alphaRef);
            sGpu.alphaTest = alphaTest;
            sGpu.alphaRef = alphaRef;
        }
    }
    if (sDepthOnly) {
        depthEnable = true;
        depthFunc = GPU_ALWAYS;
        depthMask = GPU_WRITE_DEPTH;
    } else if (state->depthTest || state->depthWrite) {
        depthEnable = true;
        depthFunc = state->depthTest ? GPU_GEQUAL : GPU_ALWAYS;
        depthMask = state->depthWrite ? GPU_WRITE_ALL : GPU_WRITE_COLOR;
    } else {
        depthEnable = false;
        depthFunc = GPU_ALWAYS;
        depthMask = GPU_WRITE_COLOR;
    }
    if (!sGpu.known || depthEnable != sGpu.depthEnable || depthFunc != sGpu.depthFunc ||
        depthMask != sGpu.depthMask) {
        C3D_DepthTest(depthEnable, depthFunc, depthMask);
        sGpu.depthEnable = depthEnable;
        sGpu.depthFunc = depthFunc;
        sGpu.depthMask = depthMask;
    }
    // Early depth (P20) only for solid draws with the usual depth test and depth writes: it would hide what a draw
    // without the test (the sky, the HUD) puts in front, and a cutout (alpha test: fences, trees) or blended draw
    // marks its whole triangles in the early depth buffer, gaps included, which left black blocks behind the fences
    // of Jungle Falls on a New 3DS. Not in 3D, where both eyes' draws share the one early depth buffer.
    // Even so a New 3DS still lost random blocks all over the picture (stale early depth?), so it stays off by default
    // and out of the switch bench until P20 sorts it out.
    early = sEarlyDepth && !sStereo && !sDepthOnly && depthEnable && depthFunc == GPU_GEQUAL &&
            depthMask == GPU_WRITE_ALL && !state->alphaTest && !IS_BLENDED(state->blend);
    if (!sGpu.known || early != sGpu.earlyDepth) {
        C3D_EarlyDepthTest(early, GPU_EARLYDEPTH_GEQUAL, 0);
        sGpu.earlyDepth = early;
    }
    if (!sGpu.known || state->decal != sGpu.decal) {
        // Widescreen's camera cuts 4 times closer (plat_camera_near), which spreads depth 4 times as far: decals are
        // pulled a quarter as much to stay as close to their surfaces.
        // GFX_DEPTH_FAR: depth 0 everywhere, the farthest (and the depth buffer's clear value).
        C3D_DepthMap(true, state->decal == GFX_DEPTH_FAR ? 0.0f : -1.0f,
                     state->decal == 1 ? 0.0002f * plat_camera_near() / 10.0f : 0.0f);
        sGpu.decal = state->decal;
    }
    if (__builtin_expect(sNoCull < 0, 0)) {
        read_cull_setting();
    }
    cull = (sNoCull || state->cullMode == 0) ? GPU_CULL_NONE
           : state->cullMode == 1             ? GPU_CULL_BACK_CCW
                                              : GPU_CULL_FRONT_CCW;
    if (!sGpu.known || cull != sGpu.cull) {
        C3D_CullFace(cull);
        sGpu.cull = cull;
    }
    if (!sGpu.known || memcmp(state->scissor, sGpu.scissor, sizeof(sGpu.scissor)) != 0 ||
        (state->flat != 0) != sGpu.scissorFlat) {
        set_scissor(state->scissor, state->flat);
        memcpy(sGpu.scissor, state->scissor, sizeof(sGpu.scissor));
        sGpu.scissorFlat = state->flat != 0;
    }
}

/*
 * With only changed settings sent, a batch that only changes its texture put the texture unit settings and the
 * texture cache clear straight after the previous draw in the command list. Twice on a real New 3DS the GPU hung in
 * a stretch of Crescent Island made of such batches (small cutout trees, 2 to 4 triangles each), which had never
 * happened in 200 races while every setting was sent for every batch. So a texture change also sends the blending,
 * depth and culling settings again, which citro3d writes before the texture ones, as it always did before.
 * DKR_STATE_CACHE=2 leaves that out, for testing.
 */

/*
 * More than half of a race frame's draws differ from the draw before only in their textures (PC count, P23). For
 * those the combiner, fog and draw settings below would only find again that nothing changed, so with DKR_FAST_STATE
 * (the default) they are skipped: the draw is compared with the last one whose settings were all checked, which is
 * kept here. The comparison leaves out the padding byte after fogEnabled. What else the settings depend on (colour
 * boost, wide screen, 3D, early depth) only changes between frames, when the settings are forgotten anyway; the depth
 * clear's sDepthOnly is compared too.
 */
static GfxDrawState sCheckedState;
static int sCheckedDepthOnly;

/* Compared a word at a time in place (the fields up to fogEnabled are the first nine words and a byte): a library
 * memcmp is a call into code that is otherwise never in the instruction cache, which is what a draw pays for here. */
static inline int same_but_textures(const GfxDrawState *a, const GfxDrawState *b) {
    const u32 *wa = (const u32 *) a, *wb = (const u32 *) b;
    int i;
    _Static_assert(offsetof(GfxDrawState, fogEnabled) == 36 && offsetof(GfxDrawState, scissor) % 4 == 0 &&
                       sizeof(a->scissor) == 8,
                   "same_but_textures compares the draw state's words");
    for (i = 0; i < 9; i++) {
        if (wa[i] != wb[i]) {
            return 0;
        }
    }
    return a->fogEnabled == b->fogEnabled && a->fogMul == b->fogMul && a->fogOffset == b->fogOffset &&
           a->cullMode == b->cullMode && a->flat == b->flat &&
           wa[offsetof(GfxDrawState, scissor) / 4] == wb[offsetof(GfxDrawState, scissor) / 4] &&
           wa[offsetof(GfxDrawState, scissor) / 4 + 1] == wb[offsetof(GfxDrawState, scissor) / 4 + 1];
}

static void __attribute__((noinline, cold)) read_state_cache_setting(void) {
    sStateCache = plat_switch("DKR_STATE_CACHE", 1);
    plat_log("GPU settings: %s", sStateCache == 0   ? "all set for every draw"
                                 : sStateCache == 2 ? "only changes are set"
                                                    : "only changes are set, all draw settings with a new texture");
}

/* Sets every GPU setting a draw uses. */
PLAT_HOT static void set_all_state(const GfxDrawState *state, float *su0, float *sv0, float *su1, float *sv1) {
    int newTexture;

    if (__builtin_expect(sInterpFrame, 0)) {
        interp_draw_now(state->flat); // DKR_INTERP60: the draw's delta rows (gpu_interp.inc)
    }
    if (__builtin_expect(sRawDraw, 0) && raw_set_all_state(state, su0, sv0, su1, sv1)) {
        return; // DKR_RAW_REGS (gpu_raw.inc)
    }
    if (__builtin_expect(sStateCache < 0, 0)) {
        read_state_cache_setting();
    }
    if (sFastState && sGpu.known && sDepthOnly == sCheckedDepthOnly && same_but_textures(state, &sCheckedState)) {
        newTexture = bind_texture(0, state->textures[0], su0, sv0);
        newTexture |= bind_texture(1, state->textures[1], su1, sv1);
        if (newTexture && sStateCache == 1) {
            C3D_CullFace((GPU_CULLMODE) sGpu.cull); // As below
        }
        return;
    }
    newTexture = bind_texture(0, state->textures[0], su0, sv0);
    newTexture |= bind_texture(1, state->textures[1], su1, sv1);
    apply_combiner(state);
    apply_fog(state);
    set_draw_state(state);
    if (newTexture && sGpu.known && sStateCache == 1) {
        C3D_CullFace((GPU_CULLMODE) sGpu.cull); // Same value: only marks the group for writing.
    }
    sGpu.known = sStateCache != 0;
    if (__builtin_expect(sDiagAlpha != 0, 0) && apply_alpha_diagnostic(state)) {
        // It wrote the combiner stages itself.
        forget_gpu_state();
    }
    sCheckedState = *state;
    sCheckedDepthOnly = sDepthOnly;
}

/*
 * citro3d's flags for the groups of settings that set_all_state sets when nothing is known (sGpu forgotten): the
 * effect (blending, depth, culling), the scissor, the combiner buffer and fog, the texture units and the combiner
 * stages. From citro3d's internal.h (C3DiF_Effect, _Scissor, _TexEnvBuf, _TexAll, _TexEnvAll).
 */
#define C3D_SETTINGS_FLAGS ((1u << 4) | (1u << 7) | (1u << 9) | (7u << 23) | (0x3Fu << 26))

/*
 * Writes all of a draw's settings now, and leaves them all marked for the draw to write a second time
 * (drain_before_draw says why). The settings were all just set with nothing known. The full way sets them all again
 * after the first write; the short way (DKR_FAST_STATE) puts back the flags the first write cleared, which marks the
 * same groups with the same values, so the command list comes out the same for less work.
 */
PLAT_HOT static void write_settings_twice(const GfxDrawState *state, float *su0, float *sv0, float *su1, float *sv1) {
    if (__builtin_expect(sRawDraw, 0) && raw_again()) {
        return; // DKR_RAW_REGS: the block once more
    }
    if (sFastState) {
        u32 again = __C3D_Context.flags & C3D_SETTINGS_FLAGS;
        C3Di_UpdateContext();
        __C3D_Context.flags |= again;
        return;
    }
    C3Di_UpdateContext();
    forget_gpu_state();
    set_all_state(state, su0, sv0, su1, sv1);
}

#include "gpu_raw.inc" // DKR_RAW_REGS (P55 S3): settings, uniforms and draws as raw register words

static unsigned int raw_stale_total(void) {
    return sRawStats.stale;
}

/*
 * P53 round 3 (DKR_LOAD_VRAM, default on an Old 3DS): at a level load's end (gfx_rdp.c's load-end drain, the screen
 * black), copies every texture waiting for VRAM now, instead of 16 a frame in the race's first frames
 * (promote_textures). Old 3DS runs 88-90 (#678): every race start had 10-12 frames of 75-84 ms, each with a "textures
 * in VRAM" change: a moved texture's raw GPU blocks are made again through citro3d (raw_tex_same), so most of those
 * frames' draws took the slow path. Backend thread, between frames (no citro3d frame begun): waits for the GPU to be
 * idle (at most 100 ms, else leaves the textures to promote_textures), copies each one with the GPU (C3D_SyncTextureCopy
 * waits for it), frees the linear copies at once (nothing queued or on the GPU uses them), then empties the raw block
 * cache so the first frame makes each block once, with the final addresses.
 *
 * P85 (2026-12-03, black load; 3ds/3ds-run9-c34973f-o3ds-results.md): that took ~2 ms a texture on an Old 3DS (run 9:
 * 443 copied, 1090 KB, in 887 ms; 1.2 MB/s), the waits, not the copying: each C3D_SyncTextureCopy is one GPU job and
 * one wait for its interrupt. DKR_LOAD_VRAM_BATCH=1: the copies go into citro3d's own GPU queue (libctru's gxCmdQueue,
 * which hands the GPU the next job from the GSP's interrupt, up to three at once) and the backend waits once, when the
 * queue is full (GX_QUEUE_ENTRIES jobs) and at the end; textures next to each other both in linear memory and in VRAM
 * (allocated oldest first, as uploaded) go as one job. Their linear memory is freed after the wait.
 * DKR_LOAD_VRAM_EARLY=1 (with BATCH): each of the load's texture passes before its end (gfxb_textures_to_vram_early)
 * starts the copies of what is uploaded so far without waiting, so they run while the load goes on; the end waits once.
 * DKR_LOAD_VRAM_CHECK=1: before the linear memory is freed, each texture's VRAM copy is copied back (one GPU copy each,
 * waited for) and compared with it byte for byte; a differing one is copied again. The load's line says how many
 * differ, and the next race's chk cells count it (port_autorun.c, gGfxLoadVram). =2 is rule K6's break: the load's
 * first copy job is left out, so its textures' VRAM holds whatever was there (the check must find them, and mends them).
 */
#define VC_WAIT_TICKS ((s64) SYSCLOCK_ARM11) // One second for a queue of copies: then logged, and waited for anyway

typedef struct VramCopy {
    void *linear, *vram;
    u32 total;
} VramCopy;
static VramCopy *sVc;          // Copies queued in this load, oldest first
static int sVcCount, sVcCap;
static int sVcFreed;           // sVc[0 .. sVcFreed) done and their linear memory freed
static int sVcOpen;            // The GPU was found idle and citro3d's queue started: copies can be added to it
static u32 sVcRunSrc, sVcRunDst, sVcRunSize; // The job being gathered (textures next to each other)
static int sVcRunFirst;  // Its first texture's index in sVc (its sources are kept until it is sent)
static int sVcRunContig; // Its textures are next to each other in linear memory too: one job straight from them
/* DKR_LOAD_VRAM_STAGE (default 0 again since build 14, #742: textures failed to allocate, linear memory exhausted; was
 * the Old 3DS default from Bench 31 run 117, #735, build 13, owner OK 2026-12-16: Whale Bay
 * load 1.6 -> 1.2 s, hub 1.6 -> 1.3, Jungle Falls 1.6 = 1.6, 0 start hitches, check 0 wrong, K6 reported; run 98: ~2 ms a GPU job however queued, 286 jobs for 298 textures, as their linear
 * copies are never next to each other): textures whose VRAM is next to each other are first copied by the CPU into
 * one staging buffer in linear memory, sent as one job. The buffers are freed after the wait. */
/* Fixed 2026-12-17 (build 16; #742's cause, 3ds/patches/stage-revert-b15/cause.md): every buffer was a full 256 KB
 * and all of them were kept until the load's end (the queue of 64 never filled), 1.75-2.75 MB of linear memory, about
 * all there was. Now a buffer is made when its job is sent, sized to its textures (4 KB steps); at most
 * DKR_LOAD_VRAM_STAGE_HELD (2) are kept: the next one waits for the queued copies first (and frees the sources copied);
 * none is made with less than VC_STAGE_RESERVE linear memory free (that run's textures then go one job each). The
 * load's peak of staging bytes is kept for the results (ld cells) and the backend replay's check (budget 512 KB). */
#define VC_STAGE_BYTES (256 * 1024)
#define VC_STAGES_MAX 8
#define VC_STAGE_RESERVE (1536 * 1024)
static u8 *sVcStage[VC_STAGES_MAX];
static u32 sVcStageSize[VC_STAGES_MAX];
static int sVcStages;
static int sVcStageOn = -1;
static int sVcStageHeld = 2;         // DKR_LOAD_VRAM_STAGE_HELD (K6 of the replay's peak check: a high cap must fail it)
static u32 sVcStageBytes;            // Staging bytes held now
static u32 sVcStagePeak;             // This load's peak of them
static u32 sVcStagePeakAll;          // Since start-up (the backend replay's check)
static int sVcStagesMostAll;         // The most staging buffers held at once since start-up (the same check)
static unsigned int sVcStageRefused; // Runs sent one job a texture for want of linear memory
static u32 sVcLinearLow = 0xFFFFFFFFu; // The least linear memory free seen during this load's copies
/* DKR_LOAD_VRAM_CPU (0.4 loading, 2026-12-10; REFUSED on the 3DS since crash #730, the CPU can't write VRAM there,
 * so it only runs in the PC's backend replay): no GPU job at all: the CPU copies each texture into its VRAM (mapped
 * for the application at 0x1F000000) and flushes it out of its data cache. Run 98's ~2 ms a job was fixed cost (the
 * GSP's handling and interrupt), not bytes: ~1 MB by the CPU is est. 10-40 ms. Needs BATCH (the same lists, waits and
 * frees, with an empty queue); the check reads the VRAM back with the GPU, so it checks this path too. */
static int sVcCpuOn = -1;
static int sVcCheck = -1;      // DKR_LOAD_VRAM_CHECK, read at the load's first copy
static unsigned int sVcJobs, sVcCopies, sVcEarly, sVcBytes, sVcWaits, sVcLateWaits;
static unsigned int sVcAwayStops; // DKR_HOME_SAFE: loads stopped between two copies for the HOME menu or sleep
GfxLoadVram gGfxLoadVram;
static unsigned int sVcTotals[5]; // Since start-up: copied, jobs, early, compared by the check, differing

/* The backend replay's "vram" check (port/host/c3d_replay/replay.c). */
/* DKR_LOAD_VRAM_STAGE: the highest staging peak of any load since start-up, bytes (the backend replay's check). */
unsigned int gfxb_load_stage_peak(void) {
    return sVcStagePeakAll;
}
unsigned int gfxb_load_stages_held(void) {
    return (unsigned) sVcStagesMostAll;
}

void gfxb_load_vram_stats(unsigned int out[5]) {
    int i;
    for (i = 0; i < 5; i++) {
        out[i] = sVcTotals[i];
    }
}

/* Waits for every copy queued so far (the queue is then cleared); frees the linear memory of those copied, unless the
 * check still needs it. */
PLAT_COLD static void vc_wait(void) {
    gxCmdQueue_s *queue = &__C3D_Context.gxQueue;
    int i;
    if (!gxCmdQueueWait(queue, VC_WAIT_TICKS)) {
        sVcLateWaits++;
        plat_log("textures to VRAM: the GPU queue was still busy after a second (%u jobs, %u of them done)",
                 (unsigned) queue->numEntries, (unsigned) queue->lastEntry);
        gxCmdQueueWait(queue, -1);
    }
    if (queue->lastEntry < queue->numEntries) {
        // Never expected: the queue was stopped with jobs in it (nothing ran them). Started again and waited for, so
        // no linear memory is freed under a copy.
        plat_log("textures to VRAM: the GPU queue was stopped with %u of %u jobs left: started again",
                 (unsigned) (queue->numEntries - queue->lastEntry), (unsigned) queue->numEntries);
        gxCmdQueueRun(queue);
        gxCmdQueueWait(queue, -1);
    }
    gxCmdQueueClear(queue);
    sVcWaits++;
    while (sVcStages > 0) {
        sVcStages--;
        linearFree(sVcStage[sVcStages]); // Their copies are done
        sVcStageBytes -= sVcStageSize[sVcStages];
    }
    if (sVcCheck > 0) {
        return; // The check compares them with their sources first (vc_check)
    }
    {
        // A job being sent (vc_issue_run) keeps its textures' sources: not copied yet
        int upto = sVcRunSize != 0 ? sVcRunFirst : sVcCount;
        for (i = sVcFreed; i < upto; i++) {
            linearFree(sVc[i].linear);
        }
        if (upto > sVcFreed) {
            sVcFreed = upto;
        }
    }
}

static void vc_linear_mark(void) {
    u32 free = linearSpaceFree();
    if (free < sVcLinearLow) {
        sVcLinearLow = free;
    }
}

/* One GPU copy job (waiting for room in the queue first). */
PLAT_COLD static void vc_job(u32 src, u32 dst, u32 size) {
    if (__C3D_Context.gxQueue.numEntries >= __C3D_Context.gxQueue.maxEntries) {
        vc_wait();
    }
    GX_TextureCopy((u32 *) src, 0, (u32 *) dst, 0, size, GX_TRANSFER_RAW_COPY(1));
    sVcJobs++;
}

PLAT_COLD static int vc_open(unsigned long long waitNs);

/* Hands the gathered job to the GPU queue (waiting for room first when it is full). A run whose textures are next to
 * each other in VRAM only (DKR_LOAD_VRAM_STAGE) is first copied into a staging buffer of its size. */
PLAT_COLD static void vc_issue_run(void) {
    gxCmdQueue_s *queue = &__C3D_Context.gxQueue;
    if (sVcRunSize == 0) {
        return;
    }
    vc_linear_mark();
    if (sVcOpen && plat_3ds_away_requested()) {
        // DKR_HOME_SAFE (plat_3ds.c): the HOME menu or sleep, between two copies: those queued are waited for, the
        // load stops with the GPU idle, and the queue (stopped by citro3d's HOME hook meanwhile) is started again.
        vc_wait();
        plat_3ds_away_point();
        sVcOpen = 0;
        sVcAwayStops++;
        if (!vc_open(1000000000ULL)) {
            plat_log("textures to VRAM: the GPU still busy a second after the HOME menu");
        }
    }
    if (sVcCheck == 2 && sVcJobs == 0) {
        // K6: the load's first job is not copied, its VRAM filled with a pattern instead (run 98: left out, the VRAM
        // still held the same texture from the race before, so the check found nothing).
        if (queue->numEntries >= queue->maxEntries) {
            vc_wait();
        }
        GX_MemoryFill((u32 *) sVcRunDst, 0xDEADBEEF, (u32 *) (sVcRunDst + sVcRunSize), GX_FILL_TRIGGER | GX_FILL_32BIT_DEPTH,
                      NULL, 0, NULL, 0);
        sVcJobs++;
    } else if (sVcRunContig) {
        vc_job(sVcRunSrc, sVcRunDst, sVcRunSize);
    } else {
        u32 size = (sVcRunSize + 0xFFFu) & ~0xFFFu;
        u8 *buf = NULL;
        int i;
        if (sVcStages >= sVcStageHeld || sVcStages >= VC_STAGES_MAX) {
            vc_wait(); // The held buffers' copies done and freed (and the sources before this run)
        }
        if (sVcStages < VC_STAGES_MAX && linearSpaceFree() >= size + VC_STAGE_RESERVE) {
            buf = linearAlloc(size);
        }
        if (buf != NULL) {
            u32 at = 0;
            for (i = sVcRunFirst; i < sVcCount; i++) {
                memcpy(buf + at, sVc[i].linear, sVc[i].total);
                at += sVc[i].total;
            }
            gpu_flush(buf, sVcRunSize); // The CPU's copies in memory before the GPU reads them
            vc_job((u32) buf, sVcRunDst, sVcRunSize);
            sVcStage[sVcStages] = buf; // (After the job: a wait for room above must not free it)
            sVcStageSize[sVcStages++] = size;
            sVcStageBytes += size;
            if (sVcStages > sVcStagesMostAll) {
                sVcStagesMostAll = sVcStages;
            }
            if (sVcStageBytes > sVcStagePeak) {
                sVcStagePeak = sVcStageBytes;
            }
            vc_linear_mark();
        } else {
            sVcStageRefused++;
            for (i = sVcRunFirst; i < sVcCount; i++) {
                vc_job((u32) sVc[i].linear, (u32) sVc[i].vram, sVc[i].total);
            }
        }
    }
    sVcRunSize = 0;
}

/* Waits (at most waitNs) for the GPU to be idle, outside a citro3d frame, and starts citro3d's queue, empty: copies
 * added to it then start at once. FALSE: still busy. */
PLAT_COLD static int vc_open(unsigned long long waitNs) {
    unsigned long long start = plat_time_ns();
    if (sVcOpen) {
        return 1;
    }
    while (!C3D_FrameBegin(C3D_FRAME_NONBLOCK)) {
        if (plat_time_ns() - start >= waitNs) {
            return 0;
        }
        plat_3ds_quit_point(PLAT_3DS_PARKED_GPU_BUSY);
        plat_sleep_ns(250000);
    }
    C3D_FrameEnd(0); // Nothing in it: waits for the GPU, and starts the queue (as apply_screen_mode)
    sVcOpen = 1;
    return 1;
}

/* Queues the GPU copies of every texture waiting for VRAM, oldest first (so that neighbours in linear memory get
 * neighbours in VRAM and share a job). Returns how many. */
PLAT_COLD static unsigned int vc_queue_all(void) {
    static C3DTexture **sOrder;
    static int sOrderCap;
    C3DTexture *t;
    int n = 0, i;
    unsigned int copied = 0;
    if (sVcCheck < 0) {
        sVcCheck = plat_switch("DKR_LOAD_VRAM_CHECK", 0);
        sVcStageOn = plat_switch("DKR_LOAD_VRAM_STAGE", 0); // Off again: build 14 #742, linear memory ran out (missing textures)
        sVcStageHeld = plat_switch("DKR_LOAD_VRAM_STAGE_HELD", 2);
        sVcCpuOn = plat_switch("DKR_LOAD_VRAM_CPU", 0);
#ifndef DKR_BACKEND_REPLAY
        if (sVcCpuOn > 0) {
            // Refused on the 3DS (crash #730, build 11, Bench 31 run 115): the application's VRAM mapping is read-only
            // to the CPU, so the first memcpy into it was a write permission fault. The normal path runs instead. The
            // code stays for the PC's backend replay, which has no such mapping, until the owner decides on it.
            plat_log("textures to VRAM: DKR_LOAD_VRAM_CPU refused (the CPU can't write VRAM on a 3DS, #730): GPU copies");
            sVcCpuOn = 0;
        }
#endif
    }
    for (t = sTextures; t != NULL && n < sToVram; t = t->next) {
        if (!t->toVram) {
            continue;
        }
        if (n == sOrderCap) {
            int capacity = sOrderCap ? sOrderCap * 2 : 512;
            C3DTexture **list = realloc(sOrder, capacity * sizeof(C3DTexture *));
            if (list == NULL) {
                break; // The rest wait for promote_textures
            }
            sOrder = list;
            sOrderCap = capacity;
        }
        sOrder[n++] = t;
    }
    for (i = n - 1; i >= 0; i--) { // sTextures is newest first
        u32 total;
        void *vram, *linear;
        t = sOrder[i];
        total = C3D_TexCalcTotalSize(t->tex.size, t->levels);
        if (vramSpaceFree() < total + vram_reserve()) {
            continue; // Left for promote_textures (which has the same rule)
        }
        if (sVcCount == sVcCap) {
            int capacity = sVcCap ? sVcCap * 2 : 512;
            VramCopy *list = realloc(sVc, capacity * sizeof(VramCopy));
            if (list == NULL) {
                break;
            }
            sVc = list;
            sVcCap = capacity;
        }
        if ((vram = vramAlloc(total)) == NULL) {
            continue;
        }
        t->toVram = 0;
        sToVram--;
        linear = t->tex.data;
        if (sVcCpuOn > 0) {
            if (sVcCheck == 2 && sVcCopies == 0 && copied == 0) {
                memset(vram, 0xEF, total); // K6: the load's first texture not copied, its VRAM a pattern instead
            } else {
                memcpy(vram, linear, total); // DKR_LOAD_VRAM_CPU
            }
            gpu_flush(vram, total);
        } else {
            int nextVram = sVcRunSize != 0 && sVcRunDst + sVcRunSize == (u32) vram;
            int nextLinear = nextVram && sVcRunContig && sVcRunSrc + sVcRunSize == (u32) linear;
            if (nextLinear || (nextVram && sVcStageOn > 0 && sVcRunSize + total <= VC_STAGE_BYTES)) {
                sVcRunSize += total; // Next to the last one in VRAM (and in linear memory, or staged): the same job
                sVcRunContig = nextLinear;
            } else {
                vc_issue_run();
                sVcRunSrc = (u32) linear;
                sVcRunDst = (u32) vram;
                sVcRunSize = total;
                sVcRunFirst = sVcCount;
                sVcRunContig = 1;
            }
        }
        sVc[sVcCount].linear = linear;
        sVc[sVcCount].vram = vram;
        sVc[sVcCount].total = total;
        sVcCount++;
        move_shares(linear, vram);
        t->tex.data = vram; // Nothing draws until the load's end has waited for the copies
        sVramTextureBytes += total;
        sVcBytes += total;
        copied++;
    }
    vc_issue_run();
    sVcCopies += copied;
    if (copied > 0) {
        forget_gpu_state(); // The bound textures' addresses changed.
    }
    return copied;
}

/* DKR_LOAD_VRAM_CHECK: each copy read back from VRAM and compared with its source, mended when it differs. */
PLAT_COLD static void vc_check(void) {
    u8 *back = NULL;
    u32 backSize = 0;
    unsigned int wrong = 0, compared = 0, firstAt = 0;
    int i;
    for (i = sVcFreed; i < sVcCount; i++) {
        const VramCopy *c = &sVc[i];
        plat_3ds_away_point(); // DKR_HOME_SAFE: between two read-backs (each waited for), the GPU idle
        if (c->total > backSize) {
            linearFree(back);
            backSize = c->total;
            back = linearAlloc(backSize);
            if (back == NULL) {
                plat_log("VRAM copy check: no linear memory for a %lu byte texture", (unsigned long) c->total);
                break;
            }
        }
        C3D_SyncTextureCopy((u32 *) c->vram, 0, (u32 *) back, 0, c->total, GX_TRANSFER_RAW_COPY(1));
        GSPGPU_InvalidateDataCache(back, c->total);
        compared++;
        if (memcmp(back, c->linear, c->total) != 0) {
            if (wrong++ == 0) {
                firstAt = (unsigned) i;
            }
            C3D_SyncTextureCopy((u32 *) c->linear, 0, (u32 *) c->vram, 0, c->total, GX_TRANSFER_RAW_COPY(1));
        }
    }
    linearFree(back);
    plat_log("VRAM copy check: %u textures compared, %u differ%s (first: copy %u of the load)%s", compared, wrong,
             wrong ? " WRONG" : ", ok", firstAt, sVcCheck == 2 ? " (broken on purpose: first job left out)" : "");
    sVcTotals[3] += compared;
    sVcTotals[4] += wrong;
    gGfxLoadVram.checkWrong = (int) wrong;
    gGfxLoadVram.checkRan = 1; // Counted in the next race's chk cells (port_autorun.c)
}

/* The frees left over after a load whose end did not wait (never expected): the GPU has finished since (a frame's
 * start waited for it). */
static void vram_copies_settle(void) {
    int i;
    sVcOpen = 0; // A frame began: citro3d's queue is the frame's again
    if (sVcFreed == sVcCount) {
        return;
    }
    gxCmdQueueWait(&__C3D_Context.gxQueue, -1); // The copies done before their linear memory goes
    while (sVcStages > 0) {
        linearFree(sVcStage[--sVcStages]);
    }
    sVcStageBytes = 0;
    for (i = sVcFreed; i < sVcCount; i++) {
        linearFree(sVc[i].linear);
    }
    plat_log("textures to VRAM: %d copies of a load settled at a frame's start", sVcCount - sVcFreed);
    sVcFreed = sVcCount = 0;
}

void gfxb_textures_to_vram_early(void) {
    if (sToVram == 0 || sInterpChain != 0 || !plat_switch("DKR_LOAD_VRAM_EARLY", plat_old_3ds()) ||
        !plat_switch("DKR_LOAD_VRAM_BATCH", plat_old_3ds())) {
        return;
    }
    if (!vc_open(0)) {
        return; // The GPU is busy: the next pass, or the end, copies them
    }
    sVcEarly += vc_queue_all();
}

/* DKR_LOAD_VRAM_BATCH: the load's end. The copies all queued, waited for once, checked, their linear memory freed. */
PLAT_COLD static void textures_to_vram_batched(unsigned long long start) {
    unsigned int left;
    if (!vc_open(100000000ULL)) {
        if (sVcCount > sVcFreed) {
            vc_wait(); // The early copies are queued: waited for, whatever else the GPU does
        }
        plat_log("textures to VRAM at the load: skipped, the GPU was still busy after 100 ms");
    } else {
        vc_queue_all();
        vc_wait();
    }
    if (sVcCheck > 0 && sVcCount > sVcFreed) {
        int i;
        vc_check();
        for (i = sVcFreed; i < sVcCount; i++) {
            linearFree(sVc[i].linear);
        }
    }
    left = (unsigned) sToVram;
    gGfxLoadVram.us = (unsigned) ((plat_time_ns() - start) / 1000ULL);
    gGfxLoadVram.copies = sVcCopies;
    gGfxLoadVram.early = sVcEarly;
    gGfxLoadVram.jobs = sVcJobs;
    gGfxLoadVram.kb = sVcBytes / 1024;
    vc_linear_mark();
    gGfxLoadVram.linearLowKb = sVcLinearLow == 0xFFFFFFFFu ? 0 : sVcLinearLow / 1024;
    gGfxLoadVram.stagePeakKb = sVcStagePeak / 1024;
    gGfxLoadVram.stageRefused = sVcStageRefused;
    if (sVcStagePeak > sVcStagePeakAll) {
        sVcStagePeakAll = sVcStagePeak;
    }
    sVcTotals[0] += sVcCopies;
    sVcTotals[1] += sVcJobs;
    sVcTotals[2] += sVcEarly;
    plat_log("textures to VRAM at the load (batched): %u copied (%lu KB) in %u jobs, %u started during the load; %.1f ms "
             "at its end (%u waits, %u late), %u left; %lu KB in VRAM, %lu KB free",
             sVcCopies, (unsigned long) (sVcBytes / 1024), sVcJobs, sVcEarly, (plat_time_ns() - start) / 1e6, sVcWaits,
             sVcLateWaits, left, (unsigned long) (sVramTextureBytes / 1024), (unsigned long) (vramSpaceFree() / 1024));
    if (sVcStageOn > 0) {
        plat_log("textures to VRAM at the load: staging peak %lu KB (held at most %d), %u runs one job a texture for want "
                 "of linear memory; linear free at least %lu KB during the copies",
                 (unsigned long) (sVcStagePeak / 1024), sVcStageHeld, sVcStageRefused,
                 (unsigned long) (sVcLinearLow / 1024));
    }
    sVcStagePeak = 0;
    sVcStageRefused = 0;
    sVcLinearLow = 0xFFFFFFFFu;
    if (sVcAwayStops > 0) {
        plat_log("textures to VRAM at the load: stopped %u times for the HOME menu or sleep (DKR_HOME_SAFE)",
                 sVcAwayStops);
    }
    sVcFreed = sVcCount = 0;
    sVcOpen = 0;
    sVcCheck = -1;
    sVcStageOn = -1;
    sVcCpuOn = -1;
    sVcJobs = sVcCopies = sVcEarly = sVcBytes = sVcWaits = sVcLateWaits = sVcAwayStops = 0;
}

/* An upload found no linear memory (DKR_TEX_RETRY): in a load whose copies to VRAM have begun (the GPU idle, no frame
 * being made), the linear memory of all uploaded so far can be had back at once. Returns 0 when there is none. */
PLAT_COLD static int upload_find_memory(void) {
    u32 before = linearSpaceFree();
    sLinearShort = 1;
    if (!sVcOpen || (sVcCount == sVcFreed && sToVram == 0)) {
        return 0;
    }
    sVcEarly += vc_queue_all();
    vc_wait();
    return linearSpaceFree() > before;
}

PLAT_COLD static void textures_to_vram_now(void) {
    unsigned long long start = plat_time_ns();
    unsigned int copied = 0, left = 0;
    u32 bytes = 0;
    C3DTexture *t;
    if (sToVram == 0 && sVcCount == sVcFreed) {
        return;
    }
    if (sInterpChain != 0) {
        plat_log("textures to VRAM at the load: skipped, the 60 Hz picture's second run is queued");
        return;
    }
    if (sVcCount > sVcFreed || plat_switch("DKR_LOAD_VRAM_BATCH", plat_old_3ds())) {
        textures_to_vram_batched(start);
    } else {
        while (!C3D_FrameBegin(C3D_FRAME_NONBLOCK)) {
            if (plat_time_ns() - start > 100000000ULL) {
                plat_log("textures to VRAM at the load: skipped, the GPU was still busy after 100 ms");
                return;
            }
            plat_3ds_quit_point(PLAT_3DS_PARKED_GPU_BUSY);
            plat_sleep_ns(250000);
        }
        C3D_FrameEnd(0); // Nothing in it: only used to wait for the GPU (as apply_screen_mode).
        for (t = sTextures; t != NULL && sToVram > 0; t = t->next) {
            u32 total;
            void *vram, *linear;
            if (!t->toVram) {
                continue;
            }
            plat_3ds_away_point(); // DKR_HOME_SAFE: between two copies (each waited for), the GPU idle
            t->toVram = 0;
            sToVram--;
            total = C3D_TexCalcTotalSize(t->tex.size, t->levels);
            if (vramSpaceFree() < total + vram_reserve() || (vram = vramAlloc(total)) == NULL) {
                left++;
                continue;
            }
            linear = t->tex.data;
            C3D_SyncTextureCopy((u32 *) linear, 0, (u32 *) vram, 0, total, GX_TRANSFER_RAW_COPY(1));
            move_shares(linear, vram);
            t->tex.data = vram;
            linearFree(linear);
            sVramTextureBytes += total;
            bytes += total;
            copied++;
        }
        gGfxLoadVram.us = (unsigned) ((plat_time_ns() - start) / 1000ULL);
        gGfxLoadVram.copies = gGfxLoadVram.jobs = copied;
        gGfxLoadVram.early = 0;
        gGfxLoadVram.kb = bytes / 1024;
        plat_log("textures to VRAM at the load: %u copied (%lu KB) in %.1f ms, %u left (no room); %lu KB in VRAM, %lu "
                 "KB free", copied, (unsigned long) (bytes / 1024), (plat_time_ns() - start) / 1e6, left,
                 (unsigned long) (sVramTextureBytes / 1024), (unsigned long) (vramSpaceFree() / 1024));
    }
    forget_gpu_state();
    if (sRawBlocks != NULL) {
        raw_flush(); // Each block made again once, by the first frame, with the textures' VRAM addresses
    }
}

#include "gpu_tex_room.inc" // DKR_TEX_ROOM, DKR_TEX_RETRY

PLAT_COLD void gfxb_textures_to_vram_now(void) {
    textures_to_vram_now();
    if (__builtin_expect(sMissingCount > 0, 0)) {
        missing_load_end();
    }
}

/* Triangles reaching far off the screen, such as the sky dome and big stretches of ground around the camera, are cut
 * down to a guard band before they reach the GPU, as the N64 does. The 3DS's GPU can drop such triangles or draw them
 * with stray lines of pixels. Its rasterizer seems to take corners only up to about 1024 pixels from the corner of the
 * render target: a band twice the screen's size put corners at 1200 pixels on an 800-pixel target, and those
 * triangles vanished (the hub's grass, #147). So the band stays within GUARD_PIXELS of the target's corner on each
 * axis, and at most twice the screen. Flat draws are cut before gfx_flat_x narrows them, which moves the texture a
 * little only on what crosses the band. Settings > Screen > Edge trimming Off (or DKR_GUARD_BAND=0) = no cutting. */
#define GUARD_BAND 2.0f
#define GUARD_PIXELS 1000.0f

static volatile int sGuardBand = -1; // Settings > Screen > Edge trimming (settings.txt "guardband"), else DKR_GUARD_BAND
static float sBandX = GUARD_BAND, sBandY = GUARD_BAND; // The band in clip space: |x| <= sBandX * w, |y| <= sBandY * w
static volatile float sCheckBandX = GUARD_BAND, sCheckBandY = GUARD_BAND; // The frame's band for gfxb_model_check
static GfxVertex *sClipVerts;
static u16 *sClipIndices;
static u8 *sClipOutside; // For each vertex of the draw: outside the guard band
static int sClipCapacity, sClipIndexCapacity, sClipOutsideCapacity;

/* The band for an axis of the render target that many pixels long: its far edge at GUARD_PIXELS, at most GUARD_BAND. */
static float band_for(int pixels) {
    float band = 2.0f * GUARD_PIXELS / pixels - 1.0f;
    return band < GUARD_BAND ? band : GUARD_BAND;
}

/* The band for the frame's render target, once a frame for the lean draw (the full draw works it out for each draw,
 * as it always did; the GPU self test draws before the first frame). Clip x runs along the target's height (the
 * screen's 400 or 800 pixels across), clip y along its width. */
static void set_frame_band(void) {
    float checkX, checkY;
    sBandX = band_for(sTarget->frameBuf.height);
    sBandY = band_for(sTarget->frameBuf.width);
    checkX = sBandX;
    checkY = sBandY;
    // DKR_CHECK_BAND (gate G-T, T1): with the two-core renderer the walk checks the next frame's model draws against
    // this frame's band, and adaptive anti-aliasing can switch the target in between (4x: 400 <-> 800 pixels across,
    // so a band of 2 against the real 1.5). Corners past 1000 pixels are what the PICA drops (#147), so the check
    // takes the narrowest band of the targets the next frame may use.
    if (sCheckBandSafe && sAdaptive) {
        C3D_RenderTarget *other = sLowActive ? sMainTarget : sLowTarget;
        if (other != NULL) {
            float x = band_for(other->frameBuf.height), y = band_for(other->frameBuf.width);
            checkX = x < checkX ? x : checkX;
            checkY = y < checkY ? y : checkY;
        }
    }
    sCheckBandX = checkX;
    sCheckBandY = checkY;
}

/* Which sides of the band a vertex is beyond: bit p for clip_distance's plane p, OUTSIDE_BEHIND for w <= 0. */
#define OUTSIDE_PLANES 0xF
#define OUTSIDE_BEHIND 0x10
static inline int outside_band_of(const GfxVertex *v, float bandX, float bandY) {
    float gx = bandX * v->w, gy = bandY * v->w;
    return (v->x > gx) | ((-v->x > gx) << 1) | ((v->y > gy) << 2) | ((-v->y > gy) << 3) |
           (v->w <= 0.0f ? OUTSIDE_BEHIND : 0);
}

static inline int outside_band(const GfxVertex *v) {
    return outside_band_of(v, sBandX, sBandY);
}

static inline float clip_distance(const GfxVertex *v, int plane, float bandX, float bandY) {
    switch (plane) {
        case 0: return bandX * v->w - v->x;
        case 1: return bandX * v->w + v->x;
        case 2: return bandY * v->w - v->y;
        default: return bandY * v->w + v->y;
    }
}

static void lerp_vertex(GfxVertex *out, const GfxVertex *a, const GfxVertex *b, float t) {
    out->x = a->x + (b->x - a->x) * t;
    out->y = a->y + (b->y - a->y) * t;
    out->z = a->z + (b->z - a->z) * t;
    out->w = a->w + (b->w - a->w) * t;
    out->u0 = a->u0 + (b->u0 - a->u0) * t;
    out->v0 = a->v0 + (b->v0 - a->v0) * t;
    out->u1 = a->u1 + (b->u1 - a->u1) * t;
    out->v1 = a->v1 + (b->v1 - a->v1) * t;
    out->r = (unsigned char) (a->r + (b->r - a->r) * t + 0.5f);
    out->g = (unsigned char) (a->g + (b->g - a->g) * t + 0.5f);
    out->b = (unsigned char) (a->b + (b->b - a->b) * t + 0.5f);
    out->a = (unsigned char) (a->a + (b->a - a->a) * t + 0.5f);
}

static int grow(void **buf, int *capacity, int needed, size_t size) {
    void *grown;
    int capacity2;
    if (needed <= *capacity) {
        return 1;
    }
    capacity2 = *capacity * 2 > needed ? *capacity * 2 : needed;
    grown = realloc(*buf, capacity2 * size);
    if (grown == NULL) {
        return 0;
    }
    *buf = grown;
    *capacity = capacity2;
    return 1;
}

/* The Screen page's Edge trimming row: 1 trims to the guard band, 0 sends triangles as the game made them. */
void plat_3ds_set_guard_band_setting(int on) {
    sGuardBand = on != 0;
    settings_set("guardband", sGuardBand);
}

static void __attribute__((noinline, cold)) read_guard_band_setting(void) {
    const char *env = plat_getenv("DKR_GUARD_BAND");
    sGuardBand = settings_get("guardband", env == NULL || atoi(env) != 0) != 0;
}

int plat_3ds_guard_band_setting(void) {
    if (__builtin_expect(sGuardBand < 0, 0)) {
        read_guard_band_setting();
    }
    return plat_switch("BENCH_GUARD_BAND", sGuardBand);
}

/*
 * Cuts one triangle (its corners a, b, c) to the guard band (bandX, bandY: sBandX and sBandY, or the walk's copies
 * with DKR_WALK_VERTS) and writes the fan of the polygon that is left (at most 7 corners, so 5 triangles) to out,
 * each triangle of the fan with its own three corners, as the triangle list before indexing had. Returns how many
 * corners were written (a multiple of 3, at most 15).
 */
static int __attribute__((noinline)) clip_triangle_band(const GfxVertex *a, const GfxVertex *b, const GfxVertex *c,
                                                        GfxVertex *out, float bandX, float bandY) {
    GfxVertex poly[2][16];
    int j, k, n, m = 0, plane;
    poly[0][0] = *a;
    poly[0][1] = *b;
    poly[0][2] = *c;
    n = 3;
    for (plane = 0; plane < 4 && n >= 3; plane++) {
        const GfxVertex *pin = poly[plane & 1];
        GfxVertex *pout = poly[(plane & 1) ^ 1];
        int cnt = 0;
        for (j = 0; j < n; j++) {
            const GfxVertex *p = &pin[j], *q = &pin[(j + 1) % n];
            float dp = clip_distance(p, plane, bandX, bandY), dq = clip_distance(q, plane, bandX, bandY);
            if (dp >= 0.0f) {
                pout[cnt++] = *p;
            }
            if ((dp >= 0.0f) != (dq >= 0.0f)) {
                lerp_vertex(&pout[cnt++], p, q, dp / (dp - dq));
            }
        }
        n = cnt;
    }
    // After four planes the polygon is back in poly[0]. Anything left with w <= 0 is behind the camera.
    for (k = 1; k + 1 < n; k++) {
        if (poly[0][0].w <= 0.0f || poly[0][k].w <= 0.0f || poly[0][k + 1].w <= 0.0f) {
            continue;
        }
        out[m] = poly[0][0];
        out[m + 1] = poly[0][k];
        out[m + 2] = poly[0][k + 1];
        m += 3;
    }
    return m;
}

static inline int clip_triangle(const GfxVertex *a, const GfxVertex *b, const GfxVertex *c, GfxVertex *out) {
    return clip_triangle_band(a, b, c, out, sBandX, sBandY);
}

/*
 * Clips the triangles that leave the guard band to it. Each vertex is tested once; when none is outside, the draw is
 * left as it is. Otherwise the vertices are copied, and the clipped triangles' new corners added after them, into
 * buffers of their own, which replace verts and indices: triangles within the band keep their indices, the others
 * are replaced by the fan of their clipped polygon (at most 7 corners, so 5 triangles).
 *
 * Roadmap P22: in a race about a third of the draws reach past the band and some 500 triangles a frame are outside it,
 * but more than 80% of those lie wholly beyond one of its sides (PC count), so clipping leaves nothing of them. With
 * DKR_FAST_CLIP (the default) they are dropped as soon as their corners' sides show it, and the vertices are only
 * copied once a triangle really has to be cut, which most draws never reach (their indices then point into the
 * draw's own vertices). What is drawn is the same.
 *
 * The cutting itself (from the first vertex found outside on) is out of line, so that only the test of the vertices
 * is in the per-draw path. With DKR_DRAW_LEAN that test is part of writing the vertices (gfxb_draw_indexed) and this
 * is only used for draws the lean path leaves to the full one.
 */
static void __attribute__((noinline)) clip_cut_triangles(const GfxVertex **verts, int *numVerts, const u16 **indices,
                                                         int *numTriangles) {
    const GfxVertex *in = *verts;
    const u16 *idx = *indices;
    int i, k, n, count = *numTriangles * 3, used, usedIdx, copied;

    // A triangle cut by all four planes has up to 7 corners: a fan of 5 triangles, each with its own 3 copies.
    if (!grow((void **) &sClipVerts, &sClipCapacity, *numVerts + *numTriangles * 15, sizeof(GfxVertex)) ||
        !grow((void **) &sClipIndices, &sClipIndexCapacity, *numTriangles * 15, sizeof(u16))) {
        return;
    }
    copied = !sFastClip;
    if (copied) {
        memcpy(sClipVerts, in, *numVerts * sizeof(GfxVertex));
    }
    used = *numVerts;
    usedIdx = 0;
    for (i = 0; i < count; i += 3) {
        int a = sClipOutside[idx[i]], b = sClipOutside[idx[i + 1]], c = sClipOutside[idx[i + 2]];
        if (!(a | b | c)) {
            sClipIndices[usedIdx++] = idx[i];
            sClipIndices[usedIdx++] = idx[i + 1];
            sClipIndices[usedIdx++] = idx[i + 2];
            continue;
        }
        if (sFastClip) {
            if (a & b & c & OUTSIDE_PLANES) {
                continue; // Wholly beyond one side: the clipper would leave nothing.
            }
            if (!copied) {
                memcpy(sClipVerts, in, *numVerts * sizeof(GfxVertex));
                copied = 1;
            }
        }
        n = clip_triangle(&in[idx[i]], &in[idx[i + 1]], &in[idx[i + 2]], &sClipVerts[used]);
        for (k = 0; k < n; k++) {
            sClipIndices[usedIdx++] = (u16) (used + k);
        }
        used += n;
    }
    if (copied) {
        *verts = sClipVerts;
        *numVerts = used;
    }
    *indices = sClipIndices;
    *numTriangles = usedIdx / 3;
}

static void clip_to_guard_band(const GfxVertex **verts, int *numVerts, const u16 **indices, int *numTriangles) {
    const GfxVertex *in = *verts;
    int i, any = 0;

    if (!sGuardBandFrame || !grow((void **) &sClipOutside, &sClipOutsideCapacity, *numVerts, 1)) {
        return;
    }
    // Clip x runs along the target's height (the screen's 400 or 800 pixels across), clip y along its width.
    sBandX = band_for(sTarget->frameBuf.height);
    sBandY = band_for(sTarget->frameBuf.width);
    for (i = 0; i < *numVerts; i++) {
        sClipOutside[i] = outside_band(&in[i]);
        any |= sClipOutside[i];
    }
    if (any) {
        clip_cut_triangles(verts, numVerts, indices, numTriangles);
    }
}

/*
 * The draws' parts (profile.h PROF_PART_BACKEND to _WRITE), timed while the profiler is on. They are kept in clock
 * ticks and handed over at the end of the frame: converting a reading to nanoseconds takes three 64-bit divisions,
 * which cost more than some of the parts (P23). As in the display list walk, each span between two readings holds
 * about one reading's cost, which is taken back out of its part and, through PROF_PART_WALK_TIMER, of the renderer's.
 * A reading is a system call (svcGetSystemTick), and a draw takes five to seven of them: on an Old 3DS, with its
 * 137 or so draws a frame, that is about half a millisecond as calibrated, and each one also evicts the draw's code
 * and data from the 16 KB caches. DKR_DRAW_PARTS=0 (the Old 3DS's default) takes no readings; the readings are out
 * of line and cold, so a draw without them carries one test per reading in its hot path.
 */
enum { DRAW_PART_BACKEND, DRAW_PART_CLIP, DRAW_PART_STATE, DRAW_PART_TWICE, DRAW_PART_WRITE, DRAW_PART_COUNT };
static const int sDrawPartProf[DRAW_PART_COUNT] = { PROF_PART_BACKEND, PROF_PART_CLIP, PROF_PART_STATE,
                                                     PROF_PART_STATE_TWICE, PROF_PART_WRITE };
static unsigned long long sDrawPartTicks[DRAW_PART_COUNT];
static unsigned int sDrawPartSpanReads[DRAW_PART_COUNT]; // Readings within each part's spans
static unsigned int sDrawPartReads;                      // All the readings taken

static inline void draw_part(int part, unsigned long long ticks, int reads) {
    sDrawPartTicks[part] += ticks;
    sDrawPartSpanReads[part] += reads;
}

/* A reading: the time since the reading before is charged to part (-1: none), with the readings within that span. */
static __attribute__((noinline, cold)) unsigned long long draw_reading(unsigned long long since, int part,
                                                                       int spanReads) {
    unsigned long long now = plat_ticks();
    if (part >= 0) {
        draw_part(part, now - since, spanReads);
    }
    return now;
}

/* The draw's last reading: the whole draw since its first one, and the readings the draw took in all. */
static __attribute__((noinline, cold)) void draw_readings_end(unsigned long long start, int spanReads, int reads) {
    draw_part(DRAW_PART_BACKEND, plat_ticks() - start, spanReads);
    sDrawPartReads += reads;
}

/* A draw that ends after its second reading with nothing left to draw: the whole of it was its first part (the
 * clipping, or the lean draw's vertex pass). */
static __attribute__((noinline, cold)) void draw_readings_empty(unsigned long long t0, unsigned long long t1) {
    draw_part(DRAW_PART_BACKEND, t1 - t0, 1);
    sDrawPartReads += 2;
}

static void hand_over_draw_parts(void) {
    unsigned long long cost, perSecond;
    int i;
    if (sDrawPartReads == 0) {
        return;
    }
    cost = prof_clock_read_cost();
    perSecond = plat_ticks_per_second();
    for (i = 0; i < DRAW_PART_COUNT; i++) {
        unsigned long long reads = sDrawPartSpanReads[i] * cost / 256;
        unsigned long long ticks = sDrawPartTicks[i] > reads ? sDrawPartTicks[i] - reads : 0;
        prof_part(sDrawPartProf[i], ticks * 1000000000ULL / perSecond);
        sDrawPartTicks[i] = 0;
        sDrawPartSpanReads[i] = 0;
    }
    prof_part(PROF_PART_WALK_TIMER, sDrawPartReads * cost / 256 * 1000000000ULL / perSecond);
    sDrawPartReads = 0;
}

/*
 * Indexed drawing (roadmap item P16): the frontend hands each vertex over once, however many triangles share it, so
 * it is converted and the GPU transforms it once. DKR_INDEXED=0 writes the triangles' corners one by one as before.
 */
static void __attribute__((noinline, cold)) read_indexed_setting(void) {
    sIndexed = plat_switch("DKR_INDEXED", 1) != 0;
    plat_log("vertices: %s", sIndexed ? "shared, drawn by index" : "one for each triangle corner (DKR_INDEXED=0)");
}

static inline int indexed_enabled(void) {
    if (__builtin_expect(sIndexed < 0, 0)) {
        read_indexed_setting();
    }
    return sIndexed;
}

/* A converted vertex's texture coordinates and colour: scaled for padded textures, and t flipped (the GPU's t = 0 is
 * the last row). */
static inline void convert_vertex_rest(const GfxVertex *v, u8 *out, int fmt, float su0, float sv0, float su1,
                                       float sv1) {
    C3DVertex *o = (C3DVertex *) out;
    o->tc0[0] = v->u0 * su0;
    o->tc0[1] = 1.0f - v->v0 * sv0;
    memcpy(o->color, &v->r, 4);
    if (fmt == VFMT_LONG) {
        C3DVertex2 *o2 = (C3DVertex2 *) out;
        o2->tc1[0] = v->u1 * su1;
        o2->tc1[1] = 1.0f - v->v1 * sv1;
    }
}

/* Converts one vertex to the GPU's short format at out (or the long one, with the second texture's coordinates
 * after it). scale3D is sScale3D, passed in so that a loop can keep it in a register (see test_and_write_vertices). */
static inline void convert_vertex(const GfxVertex *v, u8 *out, int fmt, int flat, float scale3D, float su0,
                                  float sv0, float su1, float sv1) {
    C3DVertex *o = (C3DVertex *) out;
    if (flat) {
        to_screen_flat(v, o->pos, flat);
    } else {
        to_screen_scaled(v, o->pos, scale3D);
    }
    convert_vertex_rest(v, out, fmt, su0, sv0, su1, sv1);
}

/* The same with the flat path's frame settings passed in (the walk's copies of them, DKR_WALK_VERTS). */
static inline void convert_vertex_k(const GfxVertex *v, u8 *out, int fmt, int flat, float scale3D, int stereo,
                                    float conv, int wide, float su0, float sv0, float su1, float sv1) {
    C3DVertex *o = (C3DVertex *) out;
    if (flat) {
        to_screen_flat_k(v, o->pos, flat, stereo, conv, wide);
    } else {
        to_screen_scaled(v, o->pos, scale3D);
    }
    convert_vertex_rest(v, out, fmt, su0, sv0, su1, sv1);
}

/* The 48-byte vertices of DKR_VERTEX_FORMAT=48, kept out of the usual path. */
static void __attribute__((noinline, cold)) write_vertices_old(u8 *out, const GfxVertex *verts, int count,
                                                               const u16 *indices, int flat, float su0, float sv0,
                                                               float su1, float sv1) {
    C3DVertexOld *o = (C3DVertexOld *) out;
    int i;
    for (i = 0; i < count; i++) {
        const GfxVertex *v = &verts[indices != NULL ? indices[i] : i];
        place(v, o[i].pos, flat);
        o[i].tc0[0] = v->u0 * su0;
        o[i].tc0[1] = 1.0f - v->v0 * sv0;
        o[i].tc1[0] = v->u1 * su1;
        o[i].tc1[1] = 1.0f - v->v1 * sv1;
        o[i].color[0] = v->r;
        o[i].color[1] = v->g;
        o[i].color[2] = v->b;
        o[i].color[3] = v->a;
    }
}

/* Writes the vertices in format fmt at out, stride apart, or if indices is given the vertices they name in order. */
static void write_vertices(int fmt, u8 *out, const GfxVertex *verts, int count, const u16 *indices, int flat, float su0,
                           float sv0, float su1, float sv1) {
    int stride = sVfmtStride[fmt], i;
    if (fmt == VFMT_OLD) {
        write_vertices_old(out, verts, count, indices, flat, su0, sv0, su1, sv1);
        return;
    }
    for (i = 0; i < count; i++) {
        const GfxVertex *v = &verts[indices != NULL ? indices[i] : i];
        convert_vertex(v, out + i * stride, fmt, flat, sScale3D, su0, sv0, su1, sv1);
    }
}

/* The frame's buffer (vertices, indices or commands) is full: logs it, for the first few draws left out. */
static void __attribute__((noinline, cold)) log_draw_left_out(int vertBytes, int count, int indexed) {
    if (sDrawsLeftOut++ < 5) {
        plat_log("frame %d: %s full (%d bytes of vertices, %d indices, %lu command words), triangles left out",
                 sFrameCount,
                 sVboUsed + 15 + vertBytes > VBO_BYTES ? "vertex buffer"
                 : indexed && sIboUsed + count > (IBO_BYTES / (int) sizeof(u16) - 8) ? "index buffer"
                                                                                   : "command list",
                 sVboUsed, sIboUsed, (unsigned long) cmd_position());
    }
}

/* DKR_LOG_DRAWS (or a snapshot): logs a draw, and checks its texture against what was uploaded. verts holds numVerts
 * vertices; the lean draw's cut corners are only in the vertex buffer, so its first index may be past them. */
static void __attribute__((noinline, cold)) log_draw(const GfxDrawState *state, const GfxVertex *verts, int numVerts,
                                                     int written, const u16 *indices, int numTriangles) {
    const GfxCombiner *c = &state->combiner;
    const GfxTexture *tex = state->textures[0];
    const C3DTexture *t = (tex != NULL) ? (const C3DTexture *) tex->backendData : NULL;
    const GfxVertex *v0 = &verts[indices[0] < numVerts ? indices[0] : 0];
    if (tex != NULL) {
        verify_texture(tex);
        if (t != NULL) {
            remember_texture(t);
        }
    }
    plat_log("draw %d tris %d verts blend %d at %d/%d z %d/%d dec %d fog %d cull %d cc %d,%d,%d,%d/%d,%d,%d,%d "
             "cyc %d tex %p (%dx%d gpu %dx%d at %p param %08lX) v0 %.3f %.3f %.3f %.3f uv %.3f %.3f rgba %d %d %d "
             "%d cmd %lu",
             numTriangles, written, state->blend, state->alphaTest, state->alphaRef, state->depthTest,
             state->depthWrite, state->decal, state->fogEnabled, state->cullMode, c->rgb[0].a, c->rgb[0].b,
             c->rgb[0].c, c->rgb[0].d, c->alpha[0].a, c->alpha[0].b, c->alpha[0].c, c->alpha[0].d, c->numCycles,
             (void *) tex, tex != NULL ? tex->width : 0, tex != NULL ? tex->height : 0,
             t != NULL ? t->tex.width : 0, t != NULL ? t->tex.height : 0, t != NULL ? t->tex.data : NULL,
             (unsigned long) (t != NULL ? t->tex.param : 0), v0->x, v0->y, v0->z, v0->w, v0->u0, v0->v0, v0->r,
             v0->g, v0->b, v0->a, (unsigned long) gpuCmdBufOffset);
}

static void __attribute__((noinline, cold)) read_log_draws_setting(void) {
    const char *env = plat_getenv("DKR_LOG_DRAWS");
    sLogFrame = env != NULL ? atoi(env) : -1;
}

/* A draw's texture coordinate scales (bind_texture's), without binding anything. */
static inline void texture_scales(const GfxTexture *tex, float *scaleU, float *scaleV) {
    const C3DTexture *t = (tex != NULL) ? (const C3DTexture *) tex->backendData : NULL;
    *scaleU = (t != NULL) ? t->scaleU : 1.0f;
    *scaleV = (t != NULL) ? t->scaleV : 1.0f;
}

/* The draw as it was before DKR_DRAW_LEAN (below): the guard band test, then the settings, then the vertices. */
static void __attribute__((noinline)) draw_indexed_full(const GfxDrawState *state, const GfxVertex *verts,
                                                        int numVerts, const u16 *indices, int numTriangles) {
    HangDraw *hangDraw;
    float su0, sv0, su1, sv1;
    int first, vertex, count, fmt, flat = gfx_flat_mode(state), indexed = indexed_enabled();
    int vertBytes, written;
    u16 *ibo = NULL;
    // Timed in parts while the profiler is on and DKR_DRAW_PARTS says so (draw_part).
    int timed = sDrawParts && prof_enabled(), twiceReads = 0;
    unsigned long long t0 = 0, t1 = 0, t2 = 0;

    if (timed) {
        t0 = draw_reading(0, -1, 0);
    }
    if (sStereo && !flat && sTuning[STEREO_AUTO]) {
        // The draw's own vertices: the clip below adds corners on the near plane, nearer than anything really is.
        near_depth_note(verts, numVerts);
    }
    clip_to_guard_band(&verts, &numVerts, &indices, &numTriangles);
    if (timed) {
        t1 = draw_reading(t0, DRAW_PART_CLIP, 1);
    }
    if (numTriangles == 0) {
        if (timed) {
            draw_readings_empty(t0, t1);
        }
        return;
    }
    count = numTriangles * 3;
    // Coordinates for a second texture only when the draw binds one (else it is the white texture).
    fmt = sVfmtOld ? VFMT_OLD : state->textures[1] != NULL ? VFMT_LONG : VFMT_SHORT;
    written = indexed ? numVerts : count; // Vertices written to the buffer
    vertBytes = written * sVfmtStride[fmt];

    if (sVboUsed + 15 + vertBytes > VBO_BYTES || (indexed && sIboUsed + count > (IBO_BYTES / (int) sizeof(u16) - 8)) ||
        gpuCmdBufSize - gpuCmdBufOffset < sCmdWords / 16) {
        // Out of room in the frame's vertex buffer or command list (a full command list stops the program, and
        // nothing of the frame reaches the GPU before it ends, so splitting it would not make room): leave the rest
        // of the frame's triangles out. Races use under a fifth of either.
        log_draw_left_out(vertBytes, count, indexed);
        if (timed) {
            sDrawPartReads += 2;
        }
        return;
    }
    if (__builtin_expect(sLogFrame == -2, 0)) {
        read_log_draws_setting();
    }
    if (__builtin_expect(sFrameCount == sLogFrame, 0)) {
        log_draw(state, verts, numVerts, numVerts, indices, numTriangles);
    }
    hangDraw = hang_draw_start(state, numTriangles);
    first = drain_before_draw(state, numTriangles);
    if (first) {
        forget_gpu_state();
    }
    set_all_state(state, &su0, &sv0, &su1, &sv1);
    if (first) {
        unsigned long long tw = timed ? draw_reading(0, -1, 0) : 0;
        write_settings_twice(state, &su0, &sv0, &su1, &sv1);
        if (timed) {
            draw_reading(tw, DRAW_PART_TWICE, 1);
            twiceReads = 2;
        }
    }

    set_cpu_uniforms();
    unif_write_twice();
    if (timed) {
        t2 = draw_reading(t1, DRAW_PART_STATE, 1 + twiceReads);
    }
    vertex = use_vertex_format(fmt);
    if (indexed && vertex + numVerts > 0xFFFF) {
        // The indices are 16 bits from the start of the buffer setting: start a new one here.
        sVfmtBound = -1;
        vertex = use_vertex_format(fmt);
    }
    write_vertices(fmt, sVbo + sVboUsed, verts, written, indexed ? NULL : indices, flat, su0, sv0, su1, sv1);
    if (indexed) {
        int i;
        ibo_align();
        ibo = sIbo + sIboUsed;
        for (i = 0; i < count; i++) {
            ibo[i] = (u16) (vertex + indices[i]);
        }
        sIboUsed += count;
    }
    if (timed) {
        draw_reading(t2, DRAW_PART_WRITE, 1);
    }
    draw_prims(vertex, count, ibo);
    if (hangDraw != NULL) {
        hangDraw->cmdEnd = cmd_position();
    }
    sVboUsed += vertBytes;
    sFrameTriangles += numTriangles;
    if (timed) {
        draw_readings_end(t0, 4 + twiceReads, 5 + twiceReads);
    }
}

/*
 * The lean draw (DKR_DRAW_LEAN, on by default on an Old 3DS). The draw above went over a draw's vertices up to three
 * times: the guard band test read each one, a draw with a cut triangle copied them all, and writing them to the
 * vertex buffer read them again; and the code for all of that, with its cold branches, was far more than the Old
 * 3DS's 16 KB instruction cache holds along with the display list walk, so each draw fetched much of it from memory
 * again. Here each vertex is read once: it is tested against the band and written to the vertex buffer in the same
 * pass, where the draw's vertices would go. Only when a vertex is outside the band are the triangles gone over
 * (clip_cut_lean, out of line): the corners of those that are cut are written after the draw's own vertices, exactly
 * as the full draw appended them to its copy, so the vertex and index buffers come out the same bytes, and the
 * settings are written in the same order. What the full draw does that this one doesn't (the 48-byte vertex format,
 * DKR_INDEXED=0, edge trimming off, or a frame's buffer nearly full) is left to it.
 */
static u8 sLeanOutside[GFX_MAX_BATCH_VERTICES];           // Each vertex's sides of the band (outside_band)
static u16 sLeanIndices[GFX_MAX_BATCH_TRIANGLES * 15];   // The indices of a draw with a vertex outside the band

/*
 * The triangles of a draw with a vertex outside the band: those within it keep their indices, those wholly beyond
 * one side are dropped (DKR_FAST_CLIP) and the rest are cut, their fans' corners converted after the draw's own
 * vertices (used of them so far at out). Returns the vertex count; *count gets the index count.
 */
static int __attribute__((noinline)) clip_cut_k(const VertConsts *kc, const u8 *outside, u16 *outIdx,
                                                const GfxVertex *verts, const u16 *idx, int numTriangles, u8 *out,
                                                int stride, int fmt, int flat, float su0, float sv0, float su1,
                                                float sv1, int used, int *count) {
    int i, k, n, usedIdx = 0, indexCount = numTriangles * 3;
    for (i = 0; i < indexCount; i += 3) {
        int a = outside[idx[i]], b = outside[idx[i + 1]], c = outside[idx[i + 2]];
        if (!(a | b | c)) {
            outIdx[usedIdx++] = idx[i];
            outIdx[usedIdx++] = idx[i + 1];
            outIdx[usedIdx++] = idx[i + 2];
            continue;
        }
        if (kc->fastClip && (a & b & c & OUTSIDE_PLANES)) {
            continue; // Wholly beyond one side: the clipper would leave nothing.
        }
        {
            GfxVertex fan[15];
            n = clip_triangle_band(&verts[idx[i]], &verts[idx[i + 1]], &verts[idx[i + 2]], fan, kc->bandX, kc->bandY);
            for (k = 0; k < n; k++) {
                convert_vertex_k(&fan[k], out + (used + k) * stride, fmt, flat, kc->scale3D, kc->stereo, kc->conv,
                                 kc->wide, su0, sv0, su1, sv1);
                outIdx[usedIdx++] = (u16) (used + k);
            }
            used += n;
        }
    }
    *count = usedIdx;
    return used;
}

/* The cutting with the frame's own settings, into sLeanIndices (the walk has its own, DKR_WALK_VERTS). Out of line, as
 * it was before the walk shared it: gfxb_draw_indexed's per-draw code stays as short. */
static int __attribute__((noinline)) clip_cut_lean(const GfxVertex *verts, const u16 *idx, int numTriangles, u8 *out, int stride, int fmt,
                         int flat, float su0, float sv0, float su1, float sv1, int used, int *count) {
    VertConsts kc;
    kc.bandX = sBandX;
    kc.bandY = sBandY;
    kc.scale3D = sScale3D;
    kc.conv = sEyeConv * sHudW;
    kc.stereo = sStereo;
    kc.wide = sWide;
    kc.fastClip = sFastClip;
    kc.usable = 1;
    return clip_cut_k(&kc, sLeanOutside, sLeanIndices, verts, idx, numTriangles, out, stride, fmt, flat, su0, sv0, su1,
                      sv1, used, count);
}

/*
 * The lean draw's one pass over the vertices: each is tested against the band (its sides noted in outside, and all
 * of them or'ed into the result) and written to the vertex buffer. The band and the 3D scale are copied out of their
 * variables first, as the compiler reloads those after every vertex written otherwise (`out` could point at them).
 * The empty asm keeps the compiler from taking the flat and format branches out of the loop into a copy of it for
 * each case (three copies of this loop, of which a frame's draws use all three): one copy with the branches in it
 * costs each vertex two predictable branches and keeps the per-draw code a few cache lines shorter. The same for the
 * stereo and wide screen settings the flat path reads, which the loop isn't unswitched on either (the attribute: an
 * asm on them too would cost the loop register moves). Out of line too: inlined, the loop came out twice in
 * gfxb_draw_indexed.
 */
PLAT_HOT static int __attribute__((noinline, optimize("no-unswitch-loops")))
test_and_write_vertices(const GfxVertex *verts, u8 *out, u8 *outside, int numVerts, int stride, int fmt, int flat,
                        float su0, float sv0, float su1, float sv1) {
    const float bandX = sBandX, bandY = sBandY, scale3D = sScale3D;
    int i, any = 0;
    for (i = 0; i < numVerts; i++) {
        const GfxVertex *v = &verts[i];
        int b = outside_band_of(v, bandX, bandY);
        __asm__("" : "+r"(flat), "+r"(fmt));
        outside[i] = (u8) b;
        any |= b;
        convert_vertex(v, out + i * stride, fmt, flat, scale3D, su0, sv0, su1, sv1);
    }
    return any;
}

/* The buffer setting has 16-bit indices from its start, and the lean draw's vertices (already written at out) would
 * reach past them: starts a new setting here, and moves them where it starts. Rare (races use under a fifth of the
 * buffer), so out of the per-draw code. */
static int __attribute__((noinline, cold)) restart_vertex_buffer(int fmt, const u8 *out, int bytes) {
    int vertex;
    sVfmtBound = -1;
    vertex = use_vertex_format(fmt);
    if (sVbo + sVboUsed != out) {
        memmove(sVbo + sVboUsed, out, bytes); // Only after the new buffer setting moved the start.
    }
    return vertex;
}

/*
 * The lean draw's last part, once its vertices are at out (where use_vertex_format will start them) and its indices
 * (count of them, relative to the first vertex) are known: the settings, the indices and the draw. Also the end of a
 * draw whose vertices the walk wrote (DKR_WALK_VERTS, walk_draw_ready), so the two cannot drift apart; inlined into
 * each, so the lean draw's code is what it was.
 */
static inline __attribute__((always_inline)) void lean_draw_tail(const GfxDrawState *state, u8 *out, int fmt,
                                                                 int stride, int written, const u16 *indices,
                                                                 int count, int numTriangles, float su0, float sv0,
                                                                 float su1, float sv1, int timed,
                                                                 unsigned long long t0, unsigned long long t1) {
    HangDraw *hangDraw;
    int first, vertex, i, twiceReads = 0;
    unsigned long long t2 = 0;
    u16 *ibo;
    hangDraw = hang_draw_start(state, numTriangles);
    first = drain_before_draw(state, numTriangles);
    if (first) {
        forget_gpu_state();
    }
    set_all_state(state, &su0, &sv0, &su1, &sv1);
    if (first) {
        unsigned long long tw = timed ? draw_reading(0, -1, 0) : 0;
        write_settings_twice(state, &su0, &sv0, &su1, &sv1);
        if (timed) {
            draw_reading(tw, DRAW_PART_TWICE, 1);
            twiceReads = 2;
        }
    }
    // With GPU vertex maths on, the one shader also draws the CPU path: after a model draw its
    // uniforms must be set back to the identity, exactly as the full draw above does.
    set_cpu_uniforms();
    unif_write_twice();
    if (timed) {
        t2 = draw_reading(t1, DRAW_PART_STATE, 1 + twiceReads);
    }
    vertex = use_vertex_format(fmt);
    if (__builtin_expect(vertex + written > 0xFFFF, 0)) {
        vertex = restart_vertex_buffer(fmt, out, written * stride);
    }
    ibo_align();
    ibo = sIbo + sIboUsed;
    for (i = 0; i < count; i++) {
        ibo[i] = (u16) (vertex + indices[i]);
    }
    sIboUsed += count;
    if (timed) {
        draw_reading(t2, DRAW_PART_WRITE, 1);
    }
    // (As draw_prims: a stereo frame made once draws each eye by running the whole frame again.)
    if (sStereo && !sOnceFrame) {
        draw_prims_stereo(vertex, count, ibo);
    } else {
        draw_elements(count, ibo);
    }
    if (hangDraw != NULL) {
        hangDraw->cmdEnd = cmd_position();
    }
    sVboUsed += written * stride;
    sFrameTriangles += numTriangles;
    if (timed) {
        draw_readings_end(t0, 4 + twiceReads, 5 + twiceReads);
    }
}

PLAT_HOT void gfxb_draw_indexed(const GfxDrawState *state, const GfxVertex *verts, int numVerts, const u16 *indices,
                       int numTriangles) {
    float su0, sv0, su1, sv1;
    int count, fmt, stride, flat, start, written, any;
    u8 *out;
    // Timed in parts while the profiler is on and DKR_DRAW_PARTS says so (draw_part). Here the vertex pass, band test
    // and cutting included, is counted as writing the vertices (PROF_PART_WRITE), and PROF_PART_CLIP stays empty.
    int timed;
    unsigned long long t0 = 0, t1 = 0;

    if (skip_invisible(state)) {
        return;
    }
    if (__builtin_expect(sFrameFirstDraw, 0) && numTriangles == 2 && rect_as_fill(state, verts, numVerts, indices)) {
        return; // A whole-screen solid rectangle before anything else: the frame's memory fill (gpu_cuts.inc 7)
    }
    dp_draw(state, numTriangles, 0, verts, numVerts);
    // Coordinates for a second texture only when the draw binds one (else it is the white texture).
    fmt = state->textures[1] != NULL ? VFMT_LONG : VFMT_SHORT;
    stride = sVfmtStride[fmt];
    // In 3D with auto convergence the full draw notes each draw's nearest vertices first (near_depth_note); with
    // DKR_STEREO_LEAN the lean draw does that itself, below.
    if (!sDrawLean || sVfmtOld || !indexed_enabled() || !sGuardBandFrame ||
        (sStereo && sTuning[STEREO_AUTO] && !sStereoLean) || numVerts > GFX_MAX_BATCH_VERTICES ||
        numTriangles > GFX_MAX_BATCH_TRIANGLES ||
        // Room for the most that cutting can add (the full draw checks what it really needs, and may still draw).
        sVboUsed + 15 + (numVerts + numTriangles * 15) * stride > VBO_BYTES ||
        sIboUsed + numTriangles * 15 > (IBO_BYTES / (int) sizeof(u16) - 8) ||
        gpuCmdBufSize - gpuCmdBufOffset < sCmdWords / 16) {
        draw_indexed_full(state, verts, numVerts, indices, numTriangles);
        return;
    }
    timed = sDrawParts && prof_enabled();
    if (timed) {
        t0 = draw_reading(0, -1, 0);
    }
    flat = gfx_flat_mode(state);
    if (__builtin_expect(sStereo, 0) && !flat && sTuning[STEREO_AUTO]) {
        near_depth_note(verts, numVerts); // DKR_STEREO_LEAN: as the full draw does, before any cutting
    }
    texture_scales(state->textures[0], &su0, &sv0);
    texture_scales(state->textures[1], &su1, &sv1);
    // Where use_vertex_format will start the vertices: the same format carries on, a new one starts 16-byte aligned.
    start = fmt != sVfmtBound ? (sVboUsed + 15) & ~15 : sVboUsed;
    out = sVbo + start;
    any = test_and_write_vertices(verts, out, sLeanOutside, numVerts, stride, fmt, flat, su0, sv0, su1, sv1);
    written = numVerts;
    count = numTriangles * 3;
    if (count == 0) { // Nothing to draw (no caller passes 0 today): touch no GPU state, as the full path does not
        if (timed) {
            t1 = draw_reading(t0, DRAW_PART_WRITE, 1);
            draw_readings_empty(t0, t1);
        }
        return;
    }
    if (__builtin_expect(any, 0)) {
        written = clip_cut_lean(verts, indices, numTriangles, out, stride, fmt, flat, su0, sv0, su1, sv1, numVerts,
                                &count);
        indices = sLeanIndices;
        numTriangles = count / 3;
        if (count == 0) {
            if (timed) {
                t1 = draw_reading(t0, DRAW_PART_WRITE, 1);
                draw_readings_empty(t0, t1);
            }
            return;
        }
    }
    if (timed) {
        t1 = draw_reading(t0, DRAW_PART_WRITE, 1);
    }
    if (__builtin_expect(sLogFrame == -2, 0)) {
        read_log_draws_setting();
    }
    if (__builtin_expect(sFrameCount == sLogFrame, 0)) {
        log_draw(state, verts, numVerts, written, indices, numTriangles);
    }
    lean_draw_tail(state, out, fmt, stride, written, indices, count, numTriangles, su0, sv0, su1, sv1, timed, t0, t1);
}

/* A triangle list: each corner its own vertex. */
void gfxb_draw_triangles(const GfxDrawState *state, const GfxVertex *verts, int numTriangles) {
    static u16 sIdentity[GFX_MAX_BATCH_VERTICES];
    int i;
    if (numTriangles * 3 > GFX_MAX_BATCH_VERTICES) {
        numTriangles = GFX_MAX_BATCH_VERTICES / 3;
    }
    if (sIdentity[1] == 0) {
        for (i = 0; i < GFX_MAX_BATCH_VERTICES; i++) {
            sIdentity[i] = (u16) i;
        }
    }
    gfxb_draw_indexed(state, verts, numTriangles * 3, sIdentity, numTriangles);
}

/******************************** Sprite points (P60 D) ********************************/

/*
 * Roadmap P60 D (DKR_SPRITE_GS, default off): the walk hands sprite tiles of the 3D world over as points
 * (gfx_backend.h GfxSpritePoint), not as four vertices and two triangles, which saves the game's core the corners'
 * bookkeeping and most of the bytes queued for this one. With DKR_SPRITE_GS=1 this backend makes the four vertices
 * itself (gfx_sprite_expand) and draws them as any other draw; with 2 the GPU's geometry shader makes them
 * (sprite.v.pica passes the point through, sprite.g.pica emits the two triangles): one 88-byte point written per tile
 * instead of four converted vertices and six indices. Where the geometry shader can't take a batch (3D, GPU vertex
 * maths on, the 48-byte vertex format, a corner past the guard band, no room) it is drawn the first way.
 *
 * The PICA's geometry shader has never run in this port on real hardware, and its first vertex shader hung a New 3DS
 * that emulators ran (see the GPU vertex maths section). So it is watched the same way: sprite_gs.txt says "testing"
 * from the first frame drawn with it until 600 frames have been drawn, then "passed"; a start that finds "testing"
 * writes "hung" and leaves it off (the points still drawn the first way) until SPRITE_GS_TEST_VERSION changes.
 *
 * GS freeze test 2 (roadmap P65, proposals/3ds-custom-shader-plan.md section 3b, step 10): DKR_SPRITE_GS=2 froze an
 * Old 3DS in bench run 50 while the GS hang ladder's six steps all passed. DKR_SPRITE_GS_CAP=N (default 0, every
 * batch) draws only the first N sprite batches of a frame with the geometry shader and the rest the first way, so the
 * Old 3DS bench rows (1, 4, then every batch, 1 lap each) separate "any GS draw in the real frame" from volume or one
 * batch. Each cap has its own marker (sprite_gs_capN.txt; every batch: sprite_gs.txt), read when its row starts.
 *
 * Switching to the geometry program and back costs a program setting (both programs' code is one 109-word blob, under
 * the 512 words at which citro3d would send the code again). The vertex units' uniform registers: sprite.v.pica has
 * none, but the fourth unit runs the geometry shader with its own constants meanwhile, so the eye uniform is written
 * again once the main program is back.
 */
#define SPRITE_GS_TEST_VERSION 2 // 2: GS freeze test 2 (a run 50 "hung 1" in sprite_gs.txt doesn't count)
#define SPRITE_GS_TEST_FRAMES 600 // 20 s at 30 fps, so a freeze from volume is still caught by "testing"

// sProgramS and sSpriteGsUsable (sprite.v.pica and sprite.g.pica were found and set up) are declared with the GS ladder

static int sSpriteGsHung;      // It hung the GPU in an earlier run (sprite_gs.txt)
static int sSpriteGsTestFrame = -1; // The first frame drawn with it this run, until it is known to work
static int sSpriteGsEpoch = -1, sSpriteGsMode;
static int sSpriteGsCap, sSpriteGsCapLoaded = -1; // DKR_SPRITE_GS_CAP (0 every batch), the cap whose marker is read
static int sSpriteGsGuardLoaded; // DKR_GS_GUARD when that marker was read (the guard's rows have markers of their own)
static int sSpriteGsFrameSeen = -1, sSpriteGsFrameBatches; // GS batches drawn in that frame
static unsigned long sSpriteGsStats[4]; // Batches by the geometry shader, points, batches drawn the first way, why not
static int sGsGuard;            // DKR_GS_GUARD (gs_guard_drain)
static unsigned long sGsGuardDrains; // Its flushes written (600 frames)

/* The marker of a cap (DKR_SPRITE_GS_CAP; 0, every batch: sprite_gs.txt, as P60 D's), so each bench row of GS freeze
 * test 2 gets its own answer; and of the guard (DKR_GS_GUARD: sprite_gs_guard... , GPU freeze ladder 2's rows). */
static void sprite_gs_marker_path(char *out, size_t size, int cap, int guard) {
    char name[40];
    sprite_gs_marker_name(name, sizeof(name), cap, guard);
    snprintf(out, size, "%s/%s", plat_data_dir(), name);
}

static void sprite_gs_marker_write(const char *what) {
    char path[256], text[32];
    sprite_gs_marker_path(path, sizeof(path), sSpriteGsCapLoaded, sSpriteGsGuardLoaded);
    snprintf(text, sizeof(text), "%s %d\n", what, SPRITE_GS_TEST_VERSION);
    plat_save_file(path, text, strlen(text));
}

static PLAT_COLD void sprite_gs_init(void) {
    shaderProgramInit(&sProgramS);
    sSpriteGsUsable = sShaderDvlb->numDVLE >= 4 && shaderProgramSetVsh(&sProgramS, &sShaderDvlb->DVLE[2]) == 0 &&
                      shaderProgramSetGsh(&sProgramS, &sShaderDvlb->DVLE[3], 7) == 0;
    plat_log("sprite geometry shader: %s", sSpriteGsUsable ? "found" : "NOT usable");
}

/* The cap's marker, read when DKR_SPRITE_GS=2 first comes with that cap and guard (a bench row's start): "testing" (the
 * console locked in that row before) or "hung" leaves the geometry shader off for it; anything else tests it again. */
static PLAT_COLD void sprite_gs_load_marker(int cap, int guard) {
    char path[256], text[32];
    int got;
    sSpriteGsCapLoaded = cap;
    sSpriteGsGuardLoaded = guard;
    sSpriteGsHung = 0;
    sSpriteGsTestFrame = -1;
    sprite_gs_marker_path(path, sizeof(path), cap, guard);
    got = plat_load_file_start(path, text, sizeof(text) - 1);
    if (got > 0) {
        text[got] = '\0';
    }
    if (sprite_gs_marker_off(got > 0 ? text : NULL, SPRITE_GS_TEST_VERSION)) {
        sSpriteGsHung = 1;
        sprite_gs_marker_write("hung");
    }
    if (cap > 0) {
        plat_log("sprite geometry shader, first %d batches a frame%s: %s", cap, guard ? ", guard on" : "",
                 sSpriteGsHung ? "LEFT OFF: the console locked with this cap in an earlier run" : "testing");
    } else {
        plat_log("sprite geometry shader, every batch%s: %s", guard ? ", guard on" : "",
                 sSpriteGsHung ? "LEFT OFF: the console locked with it in an earlier run" : "testing");
    }
}

static void sprite_gs_frame_drawn(int frame) {
    if (sSpriteGsTestFrame >= 0 && frame >= sSpriteGsTestFrame + SPRITE_GS_TEST_FRAMES) {
        sSpriteGsTestFrame = -2;
        sprite_gs_marker_write("passed");
        plat_log("sprite geometry shader: %d frames drawn, it works on this console", SPRITE_GS_TEST_FRAMES);
    }
}

int gfxb_sprite_points(void) {
    return 1;
}

/* A point's position, or an edge's (offset false: no w term in z, as the sum of the corners' own), in the 3DS screen's
 * clip space, as to_screen_scaled does it but for pinning z (the geometry shader pins each corner's). */
static inline void sprite_gpu_pos(float *out, const float *in, float scale3D) {
    out[0] = in[1];
    out[1] = -in[0] * scale3D;
    out[2] = 0.5f * (in[2] - in[3]);
    out[3] = in[3];
}

/* Whether every corner of the points lies inside the guard band (the CPU's cutting would leave them as they are). */
static int sprite_points_in_band(const GfxSpritePoint *pts, int n) {
    const float bandX = sBandX, bandY = sBandY;
    int i, k;
    for (i = 0; i < n; i++) {
        const GfxSpritePoint *s = &pts[i];
        for (k = 0; k < 4; k++) {
            GfxVertex v;
            v.x = s->p[0] + ((k & 1) ? s->e1[0] : 0.0f) + ((k & 2) ? s->e2[0] : 0.0f);
            v.y = s->p[1] + ((k & 1) ? s->e1[1] : 0.0f) + ((k & 2) ? s->e2[1] : 0.0f);
            v.w = s->p[3] + ((k & 1) ? s->e1[3] : 0.0f) + ((k & 2) ? s->e2[3] : 0.0f);
            if (outside_band_of(&v, bandX, bandY)) {
                return 0;
            }
        }
    }
    return 1;
}

static const char *sprite_gs_left_off(void) {
    static char sName[40];
    if (!sSpriteGsUsable || !sSpriteGsHung) {
        return NULL;
    }
    sprite_gs_marker_name(sName, sizeof(sName), sSpriteGsCapLoaded, sSpriteGsGuardLoaded);
    return sName;
}

/*
 * DKR_GS_GUARD (default 0; GPU freeze ladder 2's sprite GS rows, proposals/3ds-o3ds-gpu-freeze-root.md): the GPU
 * finishes what it is drawing before the fourth shader unit changes its job. A program with a geometry shader turns
 * that unit from a fourth vertex unit into the geometry stage (GPUREG_GEOSTAGE_CONFIG, GPUREG_VSH_COM_MODE) and the
 * main program turns it back, and citro3d writes both changes right behind the draw before them: C3D_DrawArrays has
 * neither the two dummy GPUREG_PRIMITIVE_CONFIG writes that citro3d's own freeze fix put after C3D_DrawElements
 * (46117ec, "Fix some cases of GPU freezing when changing programs") nor the GPUREG_FRAMEBUFFER_FLUSH the standard
 * driver writes after every draw. So the way in (behind an indexed draw) has citro3d's fix and the way back (the main
 * program's set-up, first word GPUREG_GEOSTAGE_CONFIG, right behind the geometry shader's own C3D_DrawArrays) does
 * not; citro3d's issue 56 ("GPU hangs if one shader program has a geo component and the other doesn't", open) is the
 * same pattern. With the guard: a flush (as drain_before_draw's) before the geometry shader's program set-up when the
 * list has a draw before it, and the two dummy writes and a flush after the geometry shader's draw, before the main
 * program's set-up. Whether that order is what locked run 50 (within 30 frames of its first geometry shader draw) is
 * NOT known: the GS ladder's 20 switches a frame (one point each, steps 4 and 6) passed without it, and the geometry
 * shader has not drawn in a race since run 50 (Bench 15's rows left every batch to the CPU, "not GS: GPU maths"). The
 * ladder's rows find out; pica_switch_lint.py's "role" rule checks the order on the PC. One more difference from the
 * ladder's steps is left untested: sprite.g.pica is in the game's one shader blob (361 words; C3D_BindProgram sends
 * a geometry shader's code to the fourth unit only when its blob is not the vertex shader's, or has 512 words or
 * more), so the fourth unit runs it from the copy the vertex shader's upload left there, where the ladder's own blob
 * was sent to it directly at step 1. If the guarded rows lock, that is next (Test run > GS freeze test, step 9).
 */
static void PLAT_COLD gs_guard_drain(int afterGs) {
    if (afterGs) {
        GPUCMD_AddMaskedWrite(GPUREG_PRIMITIVE_CONFIG, 0x8, 0);
        GPUCMD_AddMaskedWrite(GPUREG_PRIMITIVE_CONFIG, 0x8, 0);
    } else if ((__C3D_Context.flags & (1u << 1)) == 0) { // citro3d's C3DiF_DrawUsed: no draw in this list yet
        return;
    }
    GPUCMD_AddWrite(GPUREG_FRAMEBUFFER_FLUSH, 1);
    GPUCMD_AddWrite(GPUREG_FRAMEBUFFER_INVALIDATE, 1);
    sGsGuardDrains++;
}

/* The batch drawn by the geometry shader; 0: it can't be (nothing done). */
static int __attribute__((noinline)) draw_sprites_gs(const GfxDrawState *state, const GfxSpritePoint *pts, int n) {
    HangDraw *hangDraw;
    float su0, sv0, su1, sv1;
    const float scale3D = sScale3D;
    int first, vertex, i, why = 0;
    SpriteGpuPoint *o;
    if (sStereo) {
        why = 1;
    } else if (sTransformOn || sVfmtOld) {
        why = 2;
    } else if (sGuardBandFrame && !sprite_points_in_band(pts, n)) {
        why = 3;
    } else if (sVboUsed + 15 + n * (int) sizeof(SpriteGpuPoint) > VBO_BYTES ||
               gpuCmdBufSize - gpuCmdBufOffset < sCmdWords / 16) {
        why = 4;
    }
    if (why) {
        sSpriteGsStats[3] |= 1u << why;
        return 0;
    }
    dp_draw(state, n * 2, 0, NULL, 0);
    texture_scales(state->textures[0], &su0, &sv0);
    su1 = sv1 = 1.0f;
    hangDraw = hang_draw_start(state, n * 2);
    first = drain_before_draw(state, n * 2);
    if (first) {
        forget_gpu_state();
    }
    set_all_state(state, &su0, &sv0, &su1, &sv1);
    if (first) {
        write_settings_twice(state, &su0, &sv0, &su1, &sv1);
    }
    if (__builtin_expect(sGsGuard, 0)) {
        gs_guard_drain(0);
    }
    C3D_BindProgram(&sProgramS);
    if (sVfmtBound != VFMT_SPRITE) {
        bind_vertex_format(VFMT_SPRITE);
    }
    vertex = (sVboUsed - sVfmtBase) / (int) sizeof(SpriteGpuPoint);
    o = (SpriteGpuPoint *) (sVbo + sVboUsed);
    for (i = 0; i < n; i++) {
        const GfxSpritePoint *s = &pts[i];
        sprite_gpu_pos(o[i].p, s->p, scale3D);
        sprite_gpu_pos(o[i].e1, s->e1, scale3D);
        sprite_gpu_pos(o[i].e2, s->e2, scale3D);
        o[i].tc[0] = s->uv[0] * su0;
        o[i].tc[1] = 1.0f - s->uv[1] * sv0;
        o[i].tc[2] = s->uv[2] * su0;
        o[i].tc[3] = -s->uv[3] * sv0;
        o[i].tc2[0] = s->uv[4] * su0;
        o[i].tc2[1] = -s->uv[5] * sv0;
        o[i].tc2[2] = 0.0f;
        o[i].tc2[3] = 0.0f;
        memcpy(o[i].color, s->rgba, 4);
        memcpy(o[i].alpha, s->alpha, 4);
    }
    C3D_DrawArrays(GPU_GEOMETRY_PRIM, vertex, n);
    if (__builtin_expect(sGsGuard, 0)) {
        gs_guard_drain(1);
    }
    if (hangDraw != NULL) {
        hangDraw->cmdEnd = cmd_position();
    }
    sVboUsed += n * (int) sizeof(SpriteGpuPoint);
    sFrameTriangles += n * 2;
    // Back to the main program, set on the GPU now (the fourth vertex unit runs vertex shaders again from here), and
    // its eye uniform written again (3D is never on here, so it is (0, 0)).
    C3D_BindProgram(&sProgram);
    C3Di_UpdateContext();
    write_eye(0.0f, 0.0f);
    sProgCur = PROG_T; // (Only drawn without GPU vertex maths, where sProgBase is sProgram)
    sSpriteGsStats[0]++;
    sSpriteGsStats[1] += (unsigned long) n;
    gPlatCounters[PLAT_COUNTER_GS_BATCHES]++; // (GPU freeze ladder 2: a GS row that drew none proved nothing)
    if (sSpriteGsTestFrame == -1) {
        sSpriteGsTestFrame = sFrameCount;
        sprite_gs_marker_write("testing");
    }
    return 1;
}

/* A batch of sprite points (the walk's flush_point_batch). */
void gfxb_draw_sprites(const GfxDrawState *state, const GfxSpritePoint *pts, int numPoints) {
    static GfxVertex sVerts[GFX_MAX_SPRITE_POINTS * 4];
    static u16 sIdx[GFX_MAX_SPRITE_POINTS * 6];
    if (numPoints <= 0) {
        return;
    }
    if (numPoints > GFX_MAX_SPRITE_POINTS) {
        numPoints = GFX_MAX_SPRITE_POINTS;
    }
    if (sSpriteGsEpoch != gPlatSwitchEpoch) {
        sSpriteGsEpoch = gPlatSwitchEpoch;
        sSpriteGsMode = plat_switch("DKR_SPRITE_GS", 0);
        sGsGuard = plat_switch("DKR_GS_GUARD", 0) != 0;
        sSpriteGsCap = plat_switch("DKR_SPRITE_GS_CAP", 0);
        if (sSpriteGsCap < 0) {
            sSpriteGsCap = 0;
        }
        if (sSpriteGsMode == 2 && sSpriteGsUsable &&
            (sSpriteGsCap != sSpriteGsCapLoaded || sGsGuard != sSpriteGsGuardLoaded)) {
            sprite_gs_load_marker(sSpriteGsCap, sGsGuard);
        }
    }
    if (sSpriteGsMode == 2 && sSpriteGsUsable && !sSpriteGsHung) {
        if (sSpriteGsFrameSeen != sFrameCount) {
            sSpriteGsFrameSeen = sFrameCount;
            sSpriteGsFrameBatches = 0;
        }
        if (sSpriteGsCap == 0 || sSpriteGsFrameBatches < sSpriteGsCap) {
            if (skip_invisible(state)) {
                return;
            }
            if (draw_sprites_gs(state, pts, numPoints)) {
                sSpriteGsFrameBatches++;
                return;
            }
        } else {
            sSpriteGsStats[3] |= 32;
        }
    }
    sSpriteGsStats[2]++;
    gPlatCounters[PLAT_COUNTER_POINT_BATCHES_CPU]++;
    gfx_sprite_expand(pts, numPoints, sVerts, sIdx);
    gfxb_draw_indexed(state, sVerts, numPoints * 4, sIdx, numPoints * 2);
}

/* The profiler's log line (every 600 frames, from gfxb_end_frame's logs). */
static PLAT_COLD void sprite_gs_log(void) {
    if (sSpriteGsStats[0] + sSpriteGsStats[2] == 0) {
        return;
    }
    plat_log("sprite points: %lu batches (%lu points) by the geometry shader, %lu by the CPU (not GS:%s%s%s%s%s%s); "
             "guard %s, %lu flushes",
             sSpriteGsStats[0], sSpriteGsStats[1], sSpriteGsStats[2],
             sSpriteGsMode != 2 ? " mode" : "", (sSpriteGsStats[3] & 2) ? " 3D" : "",
             (sSpriteGsStats[3] & 4) ? " GPU maths/format" : "", (sSpriteGsStats[3] & 8) ? " band" : "",
             (sSpriteGsStats[3] & 16) ? " room" : "", (sSpriteGsStats[3] & 32) ? " cap" : "",
             sGsGuard ? "on" : "off", sGsGuardDrains);
    memset(sSpriteGsStats, 0, sizeof(sSpriteGsStats));
    sGsGuardDrains = 0;
}

/******************************** Sprite tables (P65 rank 1) ********************************/

/*
 * Roadmap P65 rank 1 (DKR_SPRITE_TABLE, default off; proposals/3ds-sprite-table-plan.md): billboard sprite tiles come
 * as the game's own vertices with a 4x4 matrix per load (gfx_backend.h GfxTabGroup), and sprite_table.v.pica works out
 * the corners from a table of uniforms, so the game's core no longer does. Each draw writes its groups' rows (the
 * matrix mapped as to_screen maps a position, and the texture axes with the padded size and flipped t of
 * write_vertices), binds the table program, draws the triangles straight from its vertices (no indices) and binds the
 * frame's program back. The rows sit in registers of their own (sprite_table.v.pica), so the other programs' uniforms
 * stay as they were. They are written twice, as unif_write_twice writes uniforms changed right after a draw.
 *
 * Where it can't take a draw (3D, the 48-byte vertex format, a group whose box reaches past the guard band, no room,
 * the program not found, or after a hang) gfx_tab_expand makes the corners on this core and the draw goes the usual
 * way. Its first frames are watched as GPU vertex maths' were: sprite_table.txt says "testing" from the first frame
 * drawn with it until 600 frames have been drawn, then "passed"; a start that finds "testing" writes "hung" and leaves
 * it off until SPRITE_TABLE_TEST_VERSION changes.
 */
#define SPRITE_TABLE_TEST_VERSION 1
#define SPRITE_TABLE_TEST_FRAMES 600

static shaderProgram_s sProgramST;
static int sSpriteTableUsable, sSpriteTableHung, sSpriteTableTestFrame = -1;
static int sStabLoc = -1, sStfogLoc = -1;
static unsigned long sStabStats[5]; // Draws by the shader, vertices, draws by the CPU, why not (bits), model draws

static void sprite_table_marker_path(char *out, size_t size) {
    snprintf(out, size, "%s/sprite_table.txt", plat_data_dir());
}

static const char *sprite_table_left_off(void) {
    return sSpriteTableUsable && sSpriteTableHung ? "sprite_table.txt" : NULL;
}

static void sprite_table_marker_write(const char *what) {
    char path[256], text[32];
    sprite_table_marker_path(path, sizeof(path));
    snprintf(text, sizeof(text), "%s %d\n", what, SPRITE_TABLE_TEST_VERSION);
    plat_save_file(path, text, strlen(text));
}

static PLAT_COLD void sprite_table_init(void) {
    char path[256], text[32];
    int got;
    shaderProgramInit(&sProgramST);
    sSpriteTableUsable = sShaderDvlb->numDVLE >= 5 && shaderProgramSetVsh(&sProgramST, &sShaderDvlb->DVLE[4]) == 0;
    if (sSpriteTableUsable) {
        sStabLoc = shaderInstanceGetUniformLocation(sProgramST.vertexShader, "stab");
        sStfogLoc = shaderInstanceGetUniformLocation(sProgramST.vertexShader, "stfog");
        sSpriteTableUsable = sStabLoc >= 0 && sStfogLoc >= 0 && sStabLoc + GFX_TAB_GROUPS * GFX_TAB_ROWS <= 96;
    }
    sprite_table_marker_path(path, sizeof(path));
    got = plat_load_file_start(path, text, sizeof(text) - 1);
    if (got > 0) {
        text[got] = '\0';
        if ((strncmp(text, "testing ", 8) == 0 && atoi(text + 8) == SPRITE_TABLE_TEST_VERSION) ||
            (strncmp(text, "hung ", 5) == 0 && atoi(text + 5) == SPRITE_TABLE_TEST_VERSION)) {
            sSpriteTableHung = 1;
            sprite_table_marker_write("hung");
        }
    }
    plat_log("sprite table shader: %s, uniforms stab %d stfog %d%s", sSpriteTableUsable ? "found" : "NOT usable",
             sStabLoc, sStfogLoc,
             sSpriteTableHung ? "; LEFT OFF: the console locked with it in an earlier run (sprite_table.txt)" : "");
}

static void sprite_table_frame_drawn(int frame) {
    if (sSpriteTableTestFrame >= 0 && frame >= sSpriteTableTestFrame + SPRITE_TABLE_TEST_FRAMES) {
        sSpriteTableTestFrame = -2;
        sprite_table_marker_write("passed");
        plat_log("sprite table shader: %d frames drawn, it works on this console", SPRITE_TABLE_TEST_FRAMES);
    }
}

int gfxb_sprite_table(void) {
    return 1;
}

/* Whether every group's box lies inside the guard band (the CPU's cutting would leave its triangles as they are). */
static int table_groups_in_band(const GfxTabGroup *groups, int numGroups) {
    const float bandX = sBandX, bandY = sBandY;
    int i, k;
    for (i = 0; i < numGroups; i++) {
        const GfxTabGroup *gr = &groups[i];
        for (k = 0; k < 8; k++) {
            float x = (k & 1) ? gr->boxMax[0] : gr->boxMin[0], y = (k & 2) ? gr->boxMax[1] : gr->boxMin[1];
            float z = (k & 4) ? gr->boxMax[2] : gr->boxMin[2];
            GfxVertex v;
            v.x = x * gr->m[0][0] + y * gr->m[0][1] + z * gr->m[0][2] + gr->m[0][3];
            v.y = x * gr->m[1][0] + y * gr->m[1][1] + z * gr->m[1][2] + gr->m[1][3];
            v.w = x * gr->m[3][0] + y * gr->m[3][1] + z * gr->m[3][2] + gr->m[3][3];
            if (outside_band_of(&v, bandX, bandY)) {
                return 0;
            }
        }
    }
    return 1;
}

/* Writes uniform rows from first on, at most 16 rows a command. */
static void table_write_rows(int first, const C3D_FVec *rows, int count) {
    while (count > 0) {
        int n = count > 16 ? 16 : count;
        GPUCMD_AddWrite(GPUREG_VSH_FLOATUNIFORM_CONFIG, 0x80000000u | (u32) first);
        GPUCMD_AddWrites(GPUREG_VSH_FLOATUNIFORM_DATA, (u32 *) rows, (u32) n * 4);
        first += n;
        rows += n;
        count -= n;
    }
}

/* The draw by the table shader; 0: it can't be (nothing done). */
static int __attribute__((noinline)) draw_table_gpu(const GfxDrawState *state, const GfxTabGroup *groups,
                                                    int numGroups, float fogMul, float fogOffset,
                                                    const GfxTabVertex *verts, int numVerts) {
    static C3D_FVec sRows[GFX_TAB_GROUPS * GFX_TAB_ROWS];
    HangDraw *hangDraw;
    float su0, sv0, su1, sv1;
    const float scale3D = sScale3D;
    int first, vertex, i, k, why = 0, tris = numVerts / 3, bytes = numVerts * (int) sizeof(GfxTabVertex);
    C3D_FVec fogv;
    if (!sSpriteTableUsable || sSpriteTableHung) {
        why = 1;
    } else if (sStereo || sVfmtOld) {
        why = 2;
    } else if (numGroups > GFX_TAB_GROUPS) {
        why = 4;
    } else if (sGuardBandFrame && !table_groups_in_band(groups, numGroups)) {
        why = 8;
    } else if (sVboUsed + 15 + bytes > VBO_BYTES || gpuCmdBufSize - gpuCmdBufOffset < sCmdWords / 16) {
        why = 16;
    }
    if (why) {
        sStabStats[3] |= (unsigned long) why;
        return 0;
    }
    dp_draw(state, tris, 0, NULL, 0);
    texture_scales(state->textures[0], &su0, &sv0);
    su1 = sv1 = 1.0f;
    hangDraw = hang_draw_start(state, tris);
    first = drain_before_draw(state, tris);
    if (first) {
        forget_gpu_state();
    }
    set_all_state(state, &su0, &sv0, &su1, &sv1);
    if (first) {
        write_settings_twice(state, &su0, &sv0, &su1, &sv1);
    }
    prog_bind_now(&sProgramST); // The light way with DKR_PROG_SWITCH=1, where its outputs allow (prog_light_init)
    // Each group's rows: the matrix as to_screen maps a position (x' = y, y' = -x * 3D width, z' = (z - w) / 2), then
    // the texture row: s = u * x + y, t = v * z + w with the padded size and flipped t (write_vertices).
    for (i = 0; i < numGroups; i++) {
        const GfxTabGroup *gr = &groups[i];
        C3D_FVec *r = &sRows[i * GFX_TAB_ROWS];
        for (k = 0; k < 4; k++) {
            r[0].c[3 - k] = gr->m[1][k];
            r[1].c[3 - k] = -gr->m[0][k] * scale3D;
            r[2].c[3 - k] = 0.5f * (gr->m[2][k] - gr->m[3][k]);
            r[3].c[3 - k] = gr->m[3][k];
        }
        r[4].x = gr->tex[0] * su0;
        r[4].y = -gr->tex[1] * su0;
        r[4].z = -gr->tex[2] * sv0;
        r[4].w = 1.0f + gr->tex[3] * sv0;
    }
    // The shader has z' = (z - w) / 2, so z / w = 2 z' / w + 1 (as set_model_uniforms).
    fogv.x = 2.0f * fogMul / 255.0f;
    fogv.y = (fogMul + fogOffset) / 255.0f;
    fogv.z = 0.0f;
    fogv.w = 0.0f;
    for (k = 0; k < 2; k++) {
        table_write_rows(sStabLoc, sRows, numGroups * GFX_TAB_ROWS);
        table_write_rows(sStfogLoc, &fogv, 1);
    }
    sWaveTabFrame = -1; // the wave tables and tile share stab's rows (waves.v.pica): written again at the next wave draw
    sWaveTileNew = 1;
    mtx2_memo_forget(1); // P84 B: and the second matrix's rows (54..57)
    if (sMtx2MemoCheck) {
        mtx2_rows_seen(sStabLoc, sRows, numGroups * GFX_TAB_ROWS);
    }
    if (sVfmtBound != VFMT_STAB) {
        bind_vertex_format(VFMT_STAB);
    }
    vertex = (sVboUsed - sVfmtBase) / (int) sizeof(GfxTabVertex);
    memcpy(sVbo + sVboUsed, verts, (size_t) bytes);
    sFrameDraws++;
    C3D_DrawArrays(GPU_TRIANGLES, vertex, numVerts);
    if (hangDraw != NULL) {
        hangDraw->cmdEnd = cmd_position();
    }
    sVboUsed += bytes;
    sFrameTriangles += tris;
    // Back to the frame's program, set on the GPU now (transform.v.pica, or interp.v.pica in a 60 Hz picture frame).
    prog_bind_now(sProgBase);
    sProgCur = PROG_T; // A slim program bound before the table draw is no longer bound
    gPlatCounters[PLAT_COUNTER_TABLE_DRAWS]++; // (GPU freeze ladder 2: a table row that drew none proved nothing)
    sStabStats[0]++;
    sStabStats[1] += (unsigned long) numVerts;
    if (sSpriteTableTestFrame == -1) {
        sSpriteTableTestFrame = sFrameCount;
        sprite_table_marker_write("testing");
    }
    return 1;
}

/*
 * A group's triangles as a model draw of the frame's transform program (transform.v.pica, GPU vertex maths: the Old
 * 3DS's karts since #592), which needs no program switch: most sprite table draws hold one load, as the tiles before
 * and after it are drawn with other textures. The group's matrix is the model draw's (rows to columns), its texture
 * axes the draw's factors; gfxb_draw_model does the rest (3D included). verts: the group's, numVerts of them.
 */
static void draw_table_model(const GfxDrawState *state, const GfxTabGroup *gr, float fogMul, float fogOffset,
                             const GfxTabVertex *verts, int numVerts) {
    static GfxModelVertex sMv[GFX_TAB_MAX_VERTS];
    static u16 sMi[GFX_TAB_MAX_VERTS];
    GfxModelParams p;
    int i, k;
    for (i = 0; i < 4; i++) {
        for (k = 0; k < 4; k++) {
            p.mtx[i][k] = gr->m[k][i];
        }
    }
    p.texScale[0] = gr->tex[0], p.texOffset[0] = -gr->tex[1];
    p.texScale[1] = gr->tex[2], p.texOffset[1] = -gr->tex[3];
    p.texScale[2] = p.texScale[3] = p.texOffset[2] = p.texOffset[3] = 0.0f;
    p.fogMul = (short) fogMul;
    p.fogOffset = (short) fogOffset;
    p.fog = verts[0].fog != 0;
    p.pad[0] = p.pad[1] = p.pad[2] = 0;
    p.light[0] = p.light[1] = p.light[2] = p.light[3] = 0.0f;
    for (i = 0; i < numVerts; i++) {
        const GfxTabVertex *s = &verts[i];
        GfxModelVertex *o = &sMv[i];
        o->x = s->x, o->y = s->y, o->z = s->z, o->one = 1;
        o->u = s->u, o->v = s->v;
        o->r = s->r, o->g = s->g, o->b = s->b, o->a = s->a;
        sMi[i] = (u16) i;
    }
    gfxb_draw_model(state, &p, sMv, numVerts, sMi, numVerts / 3);
    sStabStats[4]++;
}

/*
 * Shader water (DKR_GX_WATER2, New 3DS Picture page "Shader water"; gx_fx.inc gx_water2_pass, gx_water2.h): the
 * water's triangles a second time through water.v.pica (DVLE 9), lit per pixel by the GPU's fragment lighting. The
 * normal map (texture unit 0) bends the normal (bump mode), the sun is one directional light: its highlight through
 * the D0 table (on |N.H|, 0 where N.L <= 0: clamp highlights) makes the secondary colour, which the glint mask
 * (texture unit 1) thins out; the Fresnel table (FR, on |N.V|) goes to the primary colour's alpha and lets the
 * material's emission, the sky's colour, in at grazing angles. Combiner: stage 0 = secondary x mask, the vertex alpha
 * (fog fade); stage 1 = primary x primary alpha + stage 0. Added to the water with that alpha (GFX_BLEND_ADD).
 * The program set-up is citro3d's whole one, in its order (program, then attributes), written twice, as
 * DKR_PROG_SWITCH=3 does (proposals/3ds-o3ds-gpu-freeze-root.md): its outputs differ from every other program's (the
 * normal quaternion and the view vector), so the light switch can't be used. After the draw the program and
 * attribute set-up in use before it are put back the same way, lighting is turned off (twice), and the draw state the
 * renderer knows is forgotten. Its hang marker is water2.txt ("testing" from a frame start that wanted it until 30
 * frames were drawn with it; a start that finds "testing" leaves it off, as the other shaders).
 */
#define WATER2_TEST_VERSION 1
static ShaderTest sWater2Test = { { "water2.txt", "water2.txt", "water2.txt", "water2.txt", "water2.txt" },
                                  "shader water", WATER2_TEST_VERSION, 0, -1, -1, 0, 0 };
static shaderProgram_s sProgramWater2;
static int sWater2Usable;
static int sWater2Asked; // A draw came before the marker was armed (both on the renderer's core)
static C3D_AttrInfo sWater2Attr;
static C3D_LightEnv sWater2Env;
static C3D_Light sWater2Light;
static C3D_LightLut sWater2LutD0, sWater2LutFR;
static int sWater2EnvMade, sWater2LutFrame = -1;
static unsigned int sWater2Stats[5]; // Draws, triangles in, triangles out, cut, declined (bits of why)

typedef struct Water2Gpu {
    float pos[4], tc[4], view[4];
} Water2Gpu;

static float water2_d0(float x, float unused) {
    (void) unused;
    return gx_water2_d0(x);
}

static float water2_fr(float x, float unused) {
    (void) unused;
    return gx_water2_fresnel(x);
}

/* At start-up (init_model_programs): the program, its eye uniform at the other programs' register, the marker. */
static void PLAT_COLD init_water2(void) {
    shaderProgramInit(&sProgramWater2);
    sWater2Usable = sShaderDvlb->numDVLE >= 10 && shaderProgramSetVsh(&sProgramWater2, &sShaderDvlb->DVLE[9]) == 0 &&
                    sEyeUniformP >= 0 &&
                    shaderInstanceGetUniformLocation(sProgramWater2.vertexShader, "eye") == sEyeUniformP;
    AttrInfo_Init(&sWater2Attr);
    AttrInfo_AddLoader(&sWater2Attr, 0, GPU_FLOAT, 4);
    AttrInfo_AddLoader(&sWater2Attr, 1, GPU_FLOAT, 4);
    AttrInfo_AddLoader(&sWater2Attr, 2, GPU_FLOAT, 4);
    plat_log("shader water: program %s", sWater2Usable ? "found" : "NOT usable");
    shader_test_read(&sWater2Test, 0);
    shader_test_read(&sGxBigTest[0], 0);
    shader_test_read(&sGxBigTest[1], 0);
}

/* The light set-up, made once: material = the sky as emission and white highlights, one directional light. */
static void PLAT_COLD water2_env_make(const GfxWater2Draw *d) {
    C3D_Material m;
    C3D_FVec sun;
    memset(&m, 0, sizeof(m));
    // citro3d's colour arrays are blue, green, red (C3D_LightAmbient)
    m.emission[0] = (float) ((d->skyRgb >> 16) & 0xFF) / 255.0f;
    m.emission[1] = (float) ((d->skyRgb >> 8) & 0xFF) / 255.0f;
    m.emission[2] = (float) (d->skyRgb & 0xFF) / 255.0f;
    m.specular0[0] = m.specular0[1] = m.specular0[2] = 1.0f;
    C3D_LightEnvInit(&sWater2Env);
    C3D_LightEnvMaterial(&sWater2Env, &m);
    LightLut_FromFunc(&sWater2LutD0, water2_d0, 0.0f, false);
    LightLut_FromFunc(&sWater2LutFR, water2_fr, 0.0f, false);
    C3D_LightEnvLut(&sWater2Env, GPU_LUT_D0, GPU_LUTINPUT_NH, false, &sWater2LutD0);
    C3D_LightEnvLut(&sWater2Env, GPU_LUT_FR, GPU_LUTINPUT_NV, false, &sWater2LutFR);
    C3D_LightEnvFresnel(&sWater2Env, GPU_PRI_ALPHA_FRESNEL);
    C3D_LightEnvBumpMode(&sWater2Env, GPU_BUMP_AS_BUMP);
    C3D_LightEnvBumpSel(&sWater2Env, 0);
    C3D_LightEnvClampHighlights(&sWater2Env, true);
    C3D_LightInit(&sWater2Light, &sWater2Env);
    C3D_LightColor(&sWater2Light, 0.0f, 0.0f, 0.0f);
    C3D_LightSpecular0(&sWater2Light, (float) (d->sunRgb & 0xFF) / 255.0f, (float) ((d->sunRgb >> 8) & 0xFF) / 255.0f,
                       (float) ((d->sunRgb >> 16) & 0xFF) / 255.0f);
    C3D_LightSpecular1(&sWater2Light, 0.0f, 0.0f, 0.0f);
    sun.x = d->sun[0];
    sun.y = d->sun[1];
    sun.z = d->sun[2];
    sun.w = 0.0f; // Directional
    C3D_LightPosition(&sWater2Light, &sun);
    sWater2EnvMade = 1;
}

/* The combiner: stage 0 = secondary (the sun's highlight) x mask, alpha the vertex's; stage 1 = primary (the sky) x
 * primary alpha (Fresnel) + stage 0; the rest pass it on. */
static void water2_tev(void) {
    C3D_TexEnv st;
    int i;
    C3D_TexEnvInit(&st);
    C3D_TexEnvSrc(&st, C3D_RGB, GPU_FRAGMENT_SECONDARY_COLOR, GPU_TEXTURE1, GPU_PRIMARY_COLOR);
    C3D_TexEnvSrc(&st, C3D_Alpha, GPU_PRIMARY_COLOR, GPU_PRIMARY_COLOR, GPU_PRIMARY_COLOR);
    C3D_TexEnvFunc(&st, C3D_RGB, GPU_MODULATE);
    C3D_TexEnvFunc(&st, C3D_Alpha, GPU_REPLACE);
    C3D_SetTexEnv(0, &st);
    C3D_TexEnvInit(&st);
    C3D_TexEnvSrc(&st, C3D_RGB, GPU_FRAGMENT_PRIMARY_COLOR, GPU_FRAGMENT_PRIMARY_COLOR, GPU_PREVIOUS);
    C3D_TexEnvOpRgb(&st, GPU_TEVOP_RGB_SRC_COLOR, GPU_TEVOP_RGB_SRC_ALPHA, GPU_TEVOP_RGB_SRC_COLOR);
    C3D_TexEnvSrc(&st, C3D_Alpha, GPU_PREVIOUS, GPU_PREVIOUS, GPU_PREVIOUS);
    C3D_TexEnvFunc(&st, C3D_RGB, GPU_MULTIPLY_ADD);
    C3D_TexEnvFunc(&st, C3D_Alpha, GPU_REPLACE);
    C3D_SetTexEnv(1, &st);
    for (i = 2; i < 6; i++) {
        C3D_TexEnvInit(&st);
        C3D_TexEnvSrc(&st, C3D_Both, GPU_PREVIOUS, GPU_PREVIOUS, GPU_PREVIOUS);
        C3D_TexEnvFunc(&st, C3D_Both, GPU_REPLACE);
        C3D_SetTexEnv(i, &st);
    }
}

/* A corner as the GPU reads it: the position as to_screen_scaled makes it, t flipped as every texture's. */
static inline void water2_put(Water2Gpu *o, const GfxWater2Vertex *v, float scale3D, float su0, float sv0, float su1,
                              float sv1) {
    float z = 0.5f * (v->z - v->w);
    o->pos[0] = v->y;
    o->pos[1] = -v->x * scale3D;
    o->pos[2] = z < 0.0f ? z : 0.0f;
    o->pos[3] = v->w;
    o->tc[0] = v->u0 * su0;
    o->tc[1] = 1.0f - v->v0 * sv0;
    o->tc[2] = v->u1 * su1;
    o->tc[3] = 1.0f - v->v1 * sv1;
    o->view[0] = v->vx;
    o->view[1] = v->vy;
    o->view[2] = v->vz;
    o->view[3] = v->a;
}

static inline float water2_dist(const GfxWater2Vertex *v, int plane) {
    switch (plane) {
        case 0: return sBandX * v->w - v->x;
        case 1: return sBandX * v->w + v->x;
        case 2: return sBandY * v->w - v->y;
        default: return sBandY * v->w + v->y;
    }
}

static void water2_lerp(GfxWater2Vertex *o, const GfxWater2Vertex *a, const GfxWater2Vertex *b, float t) {
    const float *pa = &a->x, *pb = &b->x;
    float *po = &o->x;
    int k;
    for (k = 0; k < (int) (sizeof(GfxWater2Vertex) / sizeof(float)); k++) {
        po[k] = pa[k] + (pb[k] - pa[k]) * t;
    }
}

/* One triangle cut to the guard band (as clip_triangle_band), its fan written to out; returns the corners written. */
static int __attribute__((noinline)) water2_cut(const GfxWater2Vertex *a, const GfxWater2Vertex *b,
                                                const GfxWater2Vertex *c, GfxWater2Vertex *out) {
    GfxWater2Vertex poly[2][16];
    int j, k, n = 3, m = 0, plane;
    poly[0][0] = *a;
    poly[0][1] = *b;
    poly[0][2] = *c;
    for (plane = 0; plane < 4 && n >= 3; plane++) {
        const GfxWater2Vertex *pin = poly[plane & 1];
        GfxWater2Vertex *pout = poly[(plane & 1) ^ 1];
        int cnt = 0;
        for (j = 0; j < n; j++) {
            const GfxWater2Vertex *p = &pin[j], *q = &pin[(j + 1) % n];
            float dp = water2_dist(p, plane), dq = water2_dist(q, plane);
            if (dp >= 0.0f) {
                pout[cnt++] = *p;
            }
            if ((dp >= 0.0f) != (dq >= 0.0f)) {
                water2_lerp(&pout[cnt++], p, q, dp / (dp - dq));
            }
        }
        n = cnt;
    }
    for (k = 1; k + 1 < n; k++) {
        if (poly[0][0].w <= 0.0f || poly[0][k].w <= 0.0f || poly[0][k + 1].w <= 0.0f) {
            continue;
        }
        out[m++] = poly[0][0];
        out[m++] = poly[0][k];
        out[m++] = poly[0][k + 1];
    }
    return m;
}

static inline int water2_outside(const GfxWater2Vertex *v) {
    float gx = sBandX * v->w, gy = sBandY * v->w;
    return (v->x > gx) | ((-v->x > gx) << 1) | ((v->y > gy) << 2) | ((-v->y > gy) << 3) |
           (v->w <= 0.0f ? OUTSIDE_BEHIND : 0);
}

/* The program and attribute set-up of p (with attr) in citro3d's order, written twice (DKR_PROG_SWITCH=3's way). */
static void water2_bind(shaderProgram_s *p, C3D_AttrInfo *attr) {
    C3D_BindProgram(p);
    if (attr != NULL) {
        C3D_SetAttrInfo(attr);
    }
    C3Di_UpdateContext();
    __C3D_Context.flags |= (1u << 8) | (1u << 2); // C3DiF_Program, C3DiF_AttrInfo
    C3Di_UpdateContext();
    gPlatCounters[PLAT_COUNTER_PROG_FULL]++;
}

/* DKR_GX_WATER2_RAW (default 1): with raw words, the draw's settings written again as its raw block (draw_water2). */
static int water2_raw_again(void) {
    static int sEpoch = -1, sOn;
    if (sEpoch != gPlatSwitchEpoch) {
        sEpoch = gPlatSwitchEpoch;
        sOn = plat_switch("DKR_GX_WATER2_RAW", 1) != 0;
    }
    return sOn;
}

/* The draw; 0: it can't be (nothing done). */
static int __attribute__((noinline)) draw_water2(const GfxWater2Draw *d, const GfxWater2Vertex *verts,
                                                 const u16 *idx) {
    HangDraw *hangDraw;
    float su0, sv0, su1, sv1;
    const float scale3D = sScale3D;
    shaderProgram_s *old = (shaderProgram_s *) __C3D_Context.program;
    int first, i, n = 0, cut = 0, why = 0, base, oldAttr = sVfmtAttrSet;
    int room = (VBO_BYTES - 16 - ((sVboUsed + 15) & ~15)) / (int) sizeof(Water2Gpu);
    Water2Gpu *o;
    if (!sWater2Usable || sWater2Test.hung) {
        why = 1;
    } else if (!sWater2Test.armed && sWater2Test.testFrame != -2) { // (-2: passed in an earlier start, kept)
        sWater2Asked = 1; // The next frame start writes "testing"; the draws after it go ahead
        why = 32;
    } else if (sVfmtOld || old == NULL || sInterpBound) {
        why = 2;
    } else if (room < d->numTriangles * 3 || gpuCmdBufSize - gpuCmdBufOffset < sCmdWords / 16) {
        why = 4;
    } else if (sKcCap) {
        why = 8; // (Never inside a kart chunk's words)
    }
    if (why) {
        sWater2Stats[4] |= (unsigned) why;
        return 0;
    }
    // The corners first (cut to the band where they must be), straight into the vertex buffer.
    base = (sVboUsed + 15) & ~15;
    o = (Water2Gpu *) (sVbo + base);
    texture_scales(d->state.textures[0], &su0, &sv0);
    texture_scales(d->state.textures[1], &su1, &sv1);
    for (i = 0; i < d->numTriangles; i++) {
        const GfxWater2Vertex *a = &verts[idx[i * 3]], *b = &verts[idx[i * 3 + 1]], *c = &verts[idx[i * 3 + 2]];
        int oa = sGuardBandFrame ? water2_outside(a) : 0, ob = sGuardBandFrame ? water2_outside(b) : 0,
            oc = sGuardBandFrame ? water2_outside(c) : 0;
        if ((oa | ob | oc) == 0) {
            if (n + 3 > room) {
                break;
            }
            water2_put(&o[n++], a, scale3D, su0, sv0, su1, sv1);
            water2_put(&o[n++], b, scale3D, su0, sv0, su1, sv1);
            water2_put(&o[n++], c, scale3D, su0, sv0, su1, sv1);
        } else if ((oa & ob & oc & OUTSIDE_PLANES) == 0 && n + 15 <= room) {
            GfxWater2Vertex fan[15];
            int k, m = water2_cut(a, b, c, fan);
            for (k = 0; k < m; k++) {
                water2_put(&o[n++], &fan[k], scale3D, su0, sv0, su1, sv1);
            }
            cut++;
        }
    }
    if (n == 0) {
        return 1; // All of it off the screen
    }
    dp_draw(&d->state, n / 3, 0, NULL, 0);
    hangDraw = hang_draw_start(&d->state, n / 3);
    first = drain_before_draw(&d->state, n / 3);
    if (first) {
        forget_gpu_state();
    }
    set_all_state(&d->state, &su0, &sv0, &su1, &sv1); // Blending, depth, culling, scissor and both textures
    if (first) {
        write_settings_twice(&d->state, &su0, &sv0, &su1, &sv1);
    }
    if (!sWater2EnvMade) {
        water2_env_make(d);
    }
    if (sWater2LutFrame != sFrameCount) {
        // The tables once a frame (the HOME menu may have used the lighting's memory)
        sWater2Env.flags |= C3DF_LightEnv_LutDirty(0) | C3DF_LightEnv_LutDirty(2);
        sWater2LutFrame = sFrameCount;
    }
    {
        C3D_BufInfo *buf = C3D_GetBufInfo();
        BufInfo_Init(buf);
        BufInfo_Add(buf, o, sizeof(Water2Gpu), 3, 0x210);
    }
    water2_bind(&sProgramWater2, &sWater2Attr);
    water2_tev();
    C3D_LightEnvBind(&sWater2Env);
    C3Di_UpdateContext();
    // Every setting of the draw once more (the GPU misses some settings written right after a draw). With raw words
    // (DKR_RAW_REGS) set_all_state wrote the draw's block and left citro3d's copy of the settings as an older draw's,
    // so the block goes again (raw_again) before the combiner (the block has the draw state's own stages);
    // DKR_GX_WATER2_RAW=0 marks citro3d's groups as before, which drew the water with the last draw's textures and
    // depth offset (backend replay, raw words against citro3d).
    if (!(sRawDraw && water2_raw_again() && raw_again())) {
        __C3D_Context.flags |= C3D_SETTINGS_FLAGS & ~(0x3Fu << 26);
    }
    sWater2Env.flags |= C3DF_LightEnv_Dirty;
    sWater2Light.flags |= C3DF_Light_Dirty;
    __C3D_Context.flags |= (0x3Fu << 26) | (1u << 10); // C3DiF_TexEnvAll, C3DiF_LightEnv (the enable words)
    C3Di_UpdateContext();
    sFrameDraws++;
    if (sStereo && !sOnceFrame) {
        bind_target(sTarget);
        write_eye(sEyeSep, -sEyeSep * sEyeConv);
        C3D_DrawArrays(GPU_TRIANGLES, 0, n);
        bind_target(sTargetRight);
        write_eye(-sEyeSep, sEyeSep * sEyeConv);
        C3D_DrawArrays(GPU_TRIANGLES, 0, n);
    } else {
        C3D_DrawArrays(GPU_TRIANGLES, 0, n);
    }
    if (hangDraw != NULL) {
        hangDraw->cmdEnd = cmd_position();
    }
    sVboUsed = base + n * (int) sizeof(Water2Gpu);
    sFrameTriangles += n / 3;
    // Back: lighting off (twice), the program and attribute set-up from before, the buffer setting made again by the
    // next draw (sVfmtBound), and the settings the renderer knows forgotten.
    C3D_LightEnvBind(NULL);
    C3Di_UpdateContext();
    GPUCMD_AddWrite(GPUREG_LIGHTING_ENABLE0, 0);
    GPUCMD_AddWrite(GPUREG_LIGHTING_ENABLE1, 1);
    water2_bind(old, oldAttr >= 0 ? &sVfmtAttr[oldAttr] : NULL);
    sVfmtBound = -1;
    sBufMesh = NULL;
    forget_gpu_state();
    sWater2Stats[0]++;
    sWater2Stats[1] += (unsigned) d->numTriangles;
    sWater2Stats[2] += (unsigned) n / 3;
    sWater2Stats[3] += (unsigned) cut;
    shader_test_used(&sWater2Test);
    gPlatCounters[PLAT_COUNTER_WATER2]++; // (A test run row that drew none proved nothing)
    return 1;
}

/*
 * The two big upgrades (gx_big.inc: 0 sun shadows, 1 mirror water) are ordinary draws the walk adds; mirror water's
 * use four blend settings nothing else does (GFX_BLEND_DSTA_*). Each has a hang marker like a new shader's
 * (sunshadow.txt, mirror.txt: "testing" from the frame start after the walk first asks, "passed" and kept once 30
 * frames were drawn with it; a start that finds "testing" leaves it off).
 */
static ShaderTest sGxBigTest[2] = {
    { { "sunshadow.txt", "sunshadow.txt", "sunshadow.txt", "sunshadow.txt", "sunshadow.txt" }, "sun shadows", 1, 0,
      -1, -1, 0, 0 },
    { { "mirror.txt", "mirror.txt", "mirror.txt", "mirror.txt", "mirror.txt" }, "mirror water", 1, 0, -1, -1, 0, 0 },
};
static volatile int sGxBigAsked[2];

int gfxb_gx_big_ok(int which) {
    // The walk asks in each frame it has such draws. Not until the marker is on the SD card (armed at the frame start
    // after the first asking), or it passed in an earlier start.
    const ShaderTest *t = &sGxBigTest[which];
    sGxBigAsked[which] = 1;
    return !plat_old_3ds() && !t->hung && (t->armed || t->testFrame != -1);
}

void gfxb_gx_big_call(void *payload) {
    shader_test_used(&sGxBigTest[*(const int *) payload & 1]);
}

static void water2_frame_drawn(int frame) {
    shader_test_drawn(&sWater2Test, frame);
    shader_test_drawn(&sGxBigTest[0], frame);
    shader_test_drawn(&sGxBigTest[1], frame);
}

void gfxb_draw_water2_call(void *payload) {
    const GfxWater2Draw *d = (const GfxWater2Draw *) payload;
    const GfxWater2Vertex *verts = (const GfxWater2Vertex *) (d + 1);
    if (d->numTriangles <= 0 || d->numVerts <= 0 || skip_invisible(&d->state)) {
        return;
    }
    draw_water2(d, verts, (const u16 *) (verts + d->numVerts));
}

int gfxb_water2_ok(void) {
    // (Its first draw arms the marker at the next frame start: draw_water2. No interpolation delta in water.v.pica.)
    return sWater2Usable && !plat_old_3ds() && !sWater2Test.hung && !sInterpWanted;
}

/* At a frame start (model_programs_frame_start): the marker armed once the walk asked; the counts now and then. */
static void water2_frame_start(void) {
    int asked = sWater2Asked;
    sWater2Asked = 0;
    shader_test_arm(&sWater2Test, sWater2Usable && !sWater2Test.hung && (asked || sWater2Test.armed));
    {
        int i;
        for (i = 0; i < 2; i++) {
            int big = sGxBigAsked[i];
            sGxBigAsked[i] = 0;
            shader_test_arm(&sGxBigTest[i], !sGxBigTest[i].hung && big); // (Not asked again before a draw: "unused")
        }
    }
    if (sFrameCount % 600 == 0 && sWater2Stats[0] != 0) {
        plat_log("shader water: %u draws, %u triangles in, %u drawn, %u cut to the band, declined 0x%x, in 600 frames",
                 sWater2Stats[0], sWater2Stats[1], sWater2Stats[2], sWater2Stats[3], sWater2Stats[4]);
        memset(sWater2Stats, 0, sizeof(sWater2Stats));
    }
}

/* A sprite table batch (the walk's flush_table_batch). DKR_SPRITE_TABLE: 1 one-load draws by the transform program and
 * the rest by the table shader, 2 all by the table shader, 3 all by the transform program (one draw per load). */
void gfxb_draw_sprite_table(const GfxDrawState *state, const GfxTabGroup *groups, int numGroups, float fogMul,
                            float fogOffset, const GfxTabVertex *verts, int numVerts) {
    static GfxVertex sVerts[GFX_TAB_MAX_VERTS];
    static u16 sIdx[GFX_TAB_MAX_VERTS];
    static int sEpoch = -1, sMode;
    if (numVerts <= 0) {
        return;
    }
    if (numVerts > GFX_TAB_MAX_VERTS) {
        numVerts = GFX_TAB_MAX_VERTS - GFX_TAB_MAX_VERTS % 3;
    }
    if (sEpoch != gPlatSwitchEpoch) {
        sEpoch = gPlatSwitchEpoch;
        sMode = plat_switch("DKR_SPRITE_TABLE", 0);
    }
    if (sTransformOn && (sMode == 3 || (sMode != 2 && numGroups == 1)) &&
        (!sGuardBandFrame || table_groups_in_band(groups, numGroups))) {
        int i = 0;
        while (i < numVerts) {
            int row = verts[i].row, n = 0;
            while (i + n < numVerts && verts[i + n].row == row) {
                n++;
            }
            draw_table_model(state, &groups[row / GFX_TAB_ROWS], fogMul, fogOffset, &verts[i], n - n % 3);
            i += n;
        }
        return;
    }
    if (skip_invisible(state)) {
        return;
    }
    if (draw_table_gpu(state, groups, numGroups, fogMul, fogOffset, verts, numVerts)) {
        return;
    }
    sStabStats[2]++;
    gfx_tab_expand(groups, fogMul, fogOffset, verts, numVerts, sVerts, sIdx);
    gfxb_draw_indexed(state, sVerts, numVerts, sIdx, numVerts / 3);
}

/* The profiler's log line (every 600 frames, from gfxb_end_frame's logs). */
static PLAT_COLD void sprite_table_log(void) {
    if (sStabStats[0] + sStabStats[2] + sStabStats[4] == 0) {
        return;
    }
    plat_log("sprite table draws: %lu by the transform program, %lu by the table shader (%lu vertices), %lu by the CPU "
             "(not shader:%s%s%s%s%s)",
             sStabStats[4], sStabStats[0], sStabStats[1], sStabStats[2], (sStabStats[3] & 1) ? " off/hung" : "",
             (sStabStats[3] & 2) ? " 3D/format" : "", (sStabStats[3] & 4) ? " groups" : "",
             (sStabStats[3] & 8) ? " band" : "", (sStabStats[3] & 16) ? " room" : "");
    memset(sStabStats, 0, sizeof(sStabStats));
}

/*
 * The walk writes the vertices (DKR_WALK_VERTS, roadmap P54 step 2; off by default until an Old 3DS bench has raced
 * it). With the two-core renderer the walk (the game's core) queued each draw's GfxVertex data, and the backend (the
 * other core, the one that limits an Old 3DS) tested it against the guard band, converted it to the GPU's format,
 * cut the triangles crossing the band and rebased the indices. With this switch the walk does the testing, converting
 * and cutting itself (gfxb_walk_draw_indexed, on the walk's thread) and queues the finished vertices and indices; the
 * backend copies them into the frame's vertex buffer and draws (walk_draw_ready), with the lean draw's own last part
 * (lean_draw_tail). The vertex buffer and index buffer come out the same bytes as the lean draw's.
 *
 * What the conversion reads from the frame (the band, the 3D scale, 3D and widescreen, where flat draws sit in 3D,
 * DKR_FAST_CLIP) is a VertConsts: the backend publishes its own at each frame's start, and the walk, up to two frames
 * ahead, takes the latest at its own frame's start and sends that copy first (walk_frame_consts). The backend
 * compares it with its own for that frame: they differ only for a frame or two after a setting changes (widescreen,
 * 3D, anti-aliasing, edge trimming), and those frames are drawn with the walk's (counted, and logged). The band is
 * the main render target's even while adaptive anti-aliasing draws on the smaller one, whose band is wider, so the
 * walk's cuts always stay within what either target's rasterizer takes.
 *
 * The texture coordinate scales (a padded texture's) are worked out from the GfxTexture as its upload does
 * (walk_tex_scales), since the walk may be ahead of the upload. A texture whose upload failed is drawn with scale 1
 * by the backend: the walk can't know that, so such a draw's texture coordinates differ, on a texture that draws
 * white anyway.
 *
 * The walk leaves a draw to the backend as before (returns 0) when the lean draw wouldn't take it (48-byte vertices,
 * DKR_INDEXED=0, edge trimming off, 3D with auto convergence, which notes each draw's nearest vertex), when it is too
 * big for a batch or the queue, while DKR_LOG_DRAWS is set (the log needs the vertices), and for the two-triangle
 * untextured flat draws that the frame's first draw may turn into a memory fill (rect_as_fill). The GPU-draw
 * profiler (DKR_GPU_DRAWS, New 3DS) gets no vertex box for the walk's draws.
 *
 * DKR_WALK_VERTS_CHECK (test builds): the walk also queues the original vertices and indices, and the backend makes
 * the lean draw's vertices from them as before and compares (walk_check): "walk verts: N draws checked, M differ".
 */
typedef struct WalkFrame {
    VertConsts k;
    int check; // DKR_WALK_VERTS_CHECK: the draws carry their GfxVertex data too
    int pad;
} WalkFrame;

/* A draw the walk made: the record's bytes are this, then (check frames) numVerts GfxVertex and 3 * numTriangles
 * indices as the walk had them (checkBytes in all), then idxBytes of indices relative to the first vertex (count of
 * them, already cut), then written vertices in format fmt. */
typedef struct WalkReady {
    GfxDrawState state;
    int fmt, numVerts, numTriangles; // numVerts and numTriangles: before cutting
    int written, count;
    int checkBytes, idxBytes;
    int pad;
} WalkReady;
#define WALK_READY_BYTES ((sizeof(WalkReady) + 7u) & ~7u)

static volatile unsigned int sWalkConstsSeq; // Odd while the backend writes sWalkConstsPub; 0 until first written
static VertConsts sWalkConstsPub;            // The backend's frame settings, for the walk
static VertConsts sBackConsts;               // The same, the backend's own copy for this frame
// Walk thread:
static VertConsts sWalkK;                    // The walk's copy for the frame it is walking
static int sWalkOn, sWalkCheck;              // Its draws are made here this frame; with the check
static u8 sWalkOutside[GFX_MAX_BATCH_VERTICES];
static unsigned int sWalkLeft;               // Draws it left to the backend (for the log; read there unlocked)
// Backend thread:
static int sWalkFrameCheck;                  // This frame's draws carry their GfxVertex data
static VertConsts sWalkFrameK;               // The walk's settings this frame's draws were made with
static int sWalkWideFrame;                   // DKR_WALK_SAFE_BAND: their band is wider than the frame's (walk_recut)
static unsigned int sWalkWideFrames, sWalkRecut; // Frames and draws cut again so (for the log)
static unsigned int sWalkDrawn, sWalkStale, sWalkFrames, sWalkChecked, sWalkDiffer, sWalkNoRoom;
#ifndef PORT_RELEASE
static u8 *sWalkCheckBuf; // walk_check's own vertices
static int sWalkCheckCap;
#endif

/* Backend, at each frame's start (gfxb_start_frame): its frame settings, for the walk. */
static void walk_publish_consts(void) {
    VertConsts k;
    const C3D_RenderTarget *main = sLowActive && sMainTarget != NULL ? sMainTarget : sTarget;
    if (main == NULL) {
        return;
    }
    k.bandX = band_for(main->frameBuf.height);
    k.bandY = band_for(main->frameBuf.width);
    k.scale3D = sScale3D;
    k.conv = sEyeConv * sHudW;
    k.stereo = sStereo;
    k.wide = sWide;
    k.fastClip = sFastClip;
    k.usable = sDrawLean && !sVfmtOld && indexed_enabled() && sGuardBandFrame && !(sStereo && sTuning[STEREO_AUTO]);
    sBackConsts = k;
    if (memcmp(&k, &sWalkConstsPub, sizeof(k)) == 0 && sWalkConstsSeq != 0) {
        return;
    }
    sWalkConstsSeq++;
    __sync_synchronize();
    sWalkConstsPub = k;
    __sync_synchronize();
    sWalkConstsSeq++;
}

/* Walk: the backend's latest frame settings; FALSE before it has drawn a frame. */
static int walk_take_consts(VertConsts *k) {
    unsigned int seq;
    do {
        seq = sWalkConstsSeq;
        __sync_synchronize();
        *k = sWalkConstsPub;
        __sync_synchronize();
    } while ((seq & 1) || seq != sWalkConstsSeq);
    return seq != 0;
}

/* Backend: the walk's settings for the frame now being made (queued right after its start). */
static void walk_frame_consts(void *payload) {
    const WalkFrame *f = payload;
    sWalkFrameCheck = f->check;
    sWalkFrames++;
    sWalkFrameK = f->k;
    // DKR_WALK_SAFE_BAND (default 1): the walk is up to two frames ahead, so for a frame or two after the render
    // target grows (widescreen or anti-aliasing turned on: 400 -> 800 pixels across) its draws were cut to the old,
    // wider band, and corners past ~1000 pixels would make the PICA drop their triangles (#147). Those frames' draws
    // are cut again here to the frame's own band (walk_recut).
    sWalkWideFrame = (f->k.bandX > sBackConsts.bandX || f->k.bandY > sBackConsts.bandY) &&
                     plat_switch("DKR_WALK_SAFE_BAND", 1) != 0;
    sWalkWideFrames += sWalkWideFrame;
    if (memcmp(&f->k, &sBackConsts, sizeof(VertConsts)) != 0) {
        if (sWalkStale++ < 5) {
            plat_log("walk verts: frame %d made with the walk's settings of an earlier frame (band %.2f/%.2f, "
                     "scale %.2f, 3D %d, wide %d; the frame's %.2f/%.2f, %.2f, %d, %d)",
                     sFrameCount, f->k.bandX, f->k.bandY, f->k.scale3D, f->k.stereo, f->k.wide, sBackConsts.bandX,
                     sBackConsts.bandY, sBackConsts.scale3D, sBackConsts.stereo, sBackConsts.wide);
        }
    }
    if (sWalkFrames % 1800 == 1 || (sWalkFrameCheck && sWalkFrames % 300 == 0)) {
        plat_log("walk verts: %u frames, %u draws made by the walk (%u left to this core as before), %u left out "
                 "for room, %u frames with older settings (%u with a wider band: %u draws cut again)",
                 sWalkFrames, sWalkDrawn, sWalkLeft, sWalkNoRoom, sWalkStale, sWalkWideFrames, sWalkRecut);
        if (sWalkFrameCheck) {
            plat_log("walk verts: %u draws checked, %u differ", sWalkChecked, sWalkDiffer);
        }
    }
}

void gfxb_walk_coverage(unsigned int counts[4]) {
    counts[0] = sWalkFrames;
    counts[1] = sWalkDrawn;
    counts[2] = sWalkLeft;
    counts[3] = sWalkNoRoom;
}

/* For the PC's backend replay (port/host/c3d_replay, REPLAY_WALK): draws the walk made, and the self-check's counts. */
void gfxb_walk_stats(unsigned int *drawn, unsigned int *checked, unsigned int *differ) {
    *drawn = sWalkDrawn;
    *checked = sWalkChecked;
    *differ = sWalkDiffer;
}

/* A texture's coordinate scales as gfxb_texture_upload sets them, from the GfxTexture alone (see above). */
static inline void walk_tex_scales(const GfxTexture *tex, float *scaleU, float *scaleV) {
    unsigned int w, h, pw, ph;
    int resample;
    if (tex == NULL) {
        *scaleU = 1.0f;
        *scaleV = 1.0f;
        return;
    }
    (void) gfx_tex_image(tex, &w, &h); // (G8: as gfxb_texture_upload sized the GPU copy)
    pw = next_pot(w);
    ph = next_pot(h);
    resample = (tex->wrapS != GFX_WRAP_CLAMP && pw != w) || (tex->wrapT != GFX_WRAP_CLAMP && ph != h);
    *scaleU = resample ? 1.0f : (float) w / pw;
    *scaleV = resample ? 1.0f : (float) h / ph;
}

/* Walk thread, at each queued frame's start (gfx_split_frame_start, after its start record). */
void gfxb_walk_frame_start(void) {
    static int sEpoch = -1, sSetting, sCheckSetting, sLogDraws;
    WalkFrame *f;
    VertConsts k;
    sWalkOn = 0;
    if (sEpoch != gPlatSwitchEpoch) {
        sEpoch = gPlatSwitchEpoch;
        sSetting = plat_switch("DKR_WALK_VERTS", 0) != 0;
#ifdef PORT_RELEASE
        sCheckSetting = 0;
#else
        sCheckSetting = plat_switch("DKR_WALK_VERTS_CHECK", 0) != 0;
#endif
        sLogDraws = plat_getenv("DKR_LOG_DRAWS") != NULL;
    }
    if (!sSetting || sLogDraws || !walk_take_consts(&k) || !k.usable) {
        return;
    }
    f = gfx_split_call_reserve(walk_frame_consts, sizeof(WalkFrame));
    if (f == NULL) {
        return;
    }
    f->k = k;
    f->check = sCheckSetting;
    f->pad = 0;
    gfx_split_call_commit(f);
    sWalkK = k;
    sWalkCheck = sCheckSetting;
    sWalkOn = 1;
}

/* Backend: a draw the walk made (see above). */
static void walk_draw_ready(void *payload);

/* Walk thread (gfx_split_draw_indexed): makes the draw's vertices and queues them; 0 = queue it as before. */
int gfxb_walk_draw_indexed(const GfxDrawState *state, const GfxVertex *verts, int numVerts,
                           const unsigned short *indices, int numTriangles) {
    const VertConsts *kc = &sWalkK;
    WalkReady *r;
    float su0, sv0, su1, sv1;
    const float bandX = kc->bandX, bandY = kc->bandY;
    int fmt, stride, flat, any = 0, i, maxVerts, maxIdx, written, count;
    unsigned int checkBytes, idxBytes;
    u8 *base, *out;
    u16 *idxOut;
    if (!sWalkOn) {
        return 0;
    }
    if (numTriangles <= 0 || numVerts <= 0 || numVerts > GFX_MAX_BATCH_VERTICES ||
        numTriangles > GFX_MAX_BATCH_TRIANGLES ||
        (numTriangles == 2 && state->flat && state->textures[0] == NULL)) { // rect_as_fill may take it
        sWalkLeft++;
        return 0;
    }
    fmt = state->textures[1] != NULL ? VFMT_LONG : VFMT_SHORT;
    stride = sVfmtStride[fmt];
    flat = gfx_flat_mode(state);
    for (i = 0; i < numVerts; i++) {
        int b = outside_band_of(&verts[i], bandX, bandY);
        sWalkOutside[i] = (u8) b;
        any |= b;
    }
    // Room for the most that cutting can add: 15 corners (and indices) for each triangle that is cut.
    maxVerts = numVerts;
    maxIdx = numTriangles * 3;
    if (any) {
        for (i = 0; i < numTriangles * 3; i += 3) {
            int a = sWalkOutside[indices[i]], b = sWalkOutside[indices[i + 1]], c = sWalkOutside[indices[i + 2]];
            if ((a | b | c) && !(kc->fastClip && (a & b & c & OUTSIDE_PLANES))) {
                maxVerts += 15;
                maxIdx += 12;
            }
        }
    }
    checkBytes = sWalkCheck ? (numVerts * sizeof(GfxVertex) + numTriangles * 3u * sizeof(u16) + 7u) & ~7u : 0;
    idxBytes = (maxIdx * sizeof(u16) + 7u) & ~7u;
    r = gfx_split_call_reserve(walk_draw_ready, WALK_READY_BYTES + checkBytes + idxBytes + maxVerts * stride);
    if (r == NULL) {
        sWalkLeft++;
        return 0;
    }
    base = (u8 *) r + WALK_READY_BYTES;
    if (checkBytes != 0) {
        memcpy(base, verts, numVerts * sizeof(GfxVertex));
        memcpy(base + numVerts * sizeof(GfxVertex), indices, numTriangles * 3 * sizeof(u16));
    }
    idxOut = (u16 *) (base + checkBytes);
    out = base + checkBytes + idxBytes;
    walk_tex_scales(state->textures[0], &su0, &sv0);
    walk_tex_scales(state->textures[1], &su1, &sv1);
    for (i = 0; i < numVerts; i++) {
        convert_vertex_k(&verts[i], out + i * stride, fmt, flat, kc->scale3D, kc->stereo, kc->conv, kc->wide, su0, sv0,
                         su1, sv1);
    }
    written = numVerts;
    count = numTriangles * 3;
    if (any) {
        written = clip_cut_k(kc, sWalkOutside, idxOut, verts, indices, numTriangles, out, stride, fmt, flat, su0, sv0,
                             su1, sv1, numVerts, &count);
    } else {
        memcpy(idxOut, indices, count * sizeof(u16));
    }
    r->state = *state;
    r->fmt = fmt;
    r->numVerts = numVerts;
    r->numTriangles = numTriangles;
    r->written = written;
    r->count = count;
    r->checkBytes = (int) checkBytes;
    r->idxBytes = (int) idxBytes;
    r->pad = 0;
    gfx_split_call_commit_shrink(r, WALK_READY_BYTES + checkBytes + idxBytes + written * stride);
    return 1;
}

#ifndef PORT_RELEASE
/* DKR_WALK_VERTS_CHECK: makes the draw's vertices and indices from its GfxVertex data as the lean draw does, with
 * this frame's own settings and the textures' uploaded scales, and compares them with the walk's. */
static void __attribute__((noinline, cold)) walk_check(const WalkReady *r, const u8 *walkVerts, const u16 *walkIdx) {
    const u8 *base = (const u8 *) r + WALK_READY_BYTES;
    const GfxVertex *verts = (const GfxVertex *) base;
    const u16 *idx = (const u16 *) (base + r->numVerts * sizeof(GfxVertex));
    const u16 *ind = idx;
    int stride = sVfmtStride[r->fmt], flat = gfx_flat_mode(&r->state), written = r->numVerts, any, k;
    int count = r->numTriangles * 3, numTriangles = r->numTriangles;
    float su0, sv0, su1, sv1;
    const char *what = NULL;
    if (r->checkBytes == 0) {
        return;
    }
    if (!grow((void **) &sWalkCheckBuf, &sWalkCheckCap, (r->numVerts + numTriangles * 15) * stride, 1)) {
        return;
    }
    texture_scales(r->state.textures[0], &su0, &sv0);
    texture_scales(r->state.textures[1], &su1, &sv1);
    if (sWalkFrameK.bandX == sBandX && sWalkFrameK.bandY == sBandY) {
        any = test_and_write_vertices(verts, sWalkCheckBuf, sLeanOutside, r->numVerts, stride, r->fmt, flat, su0, sv0,
                                      su1, sv1);
        if (any) {
            written = clip_cut_lean(verts, idx, numTriangles, sWalkCheckBuf, stride, r->fmt, flat, su0, sv0, su1, sv1,
                                    r->numVerts, &count);
            ind = sLeanIndices;
        }
    } else {
        // The walk cut to another band than this target's: the main target's while adaptive anti-aliasing draws on
        // the smaller one (or the band of an earlier frame, see walk_frame_consts). The lean draw's own code with
        // that band, so the check compares the conversion and cutting, not the choice of band.
        VertConsts kc = sBackConsts;
        int i;
        kc.bandX = sWalkFrameK.bandX;
        kc.bandY = sWalkFrameK.bandY;
        for (i = 0, any = 0; i < r->numVerts; i++) {
            sLeanOutside[i] = (u8) outside_band_of(&verts[i], kc.bandX, kc.bandY);
            any |= sLeanOutside[i];
            convert_vertex(&verts[i], sWalkCheckBuf + i * stride, r->fmt, flat, sScale3D, su0, sv0, su1, sv1);
        }
        if (any) {
            written = clip_cut_k(&kc, sLeanOutside, sLeanIndices, verts, idx, numTriangles, sWalkCheckBuf, stride,
                                 r->fmt, flat, su0, sv0, su1, sv1, r->numVerts, &count);
            ind = sLeanIndices;
        }
    }
    sWalkChecked++;
    if (written != r->written) {
        what = "vertex count";
    } else if (count != r->count) {
        what = "index count";
    } else if (memcmp(sWalkCheckBuf, walkVerts, written * stride) != 0) {
        what = "vertices";
    } else if (memcmp(ind, walkIdx, count * sizeof(u16)) != 0) {
        what = "indices";
    }
    plat_check_report("walk verts", what != NULL); /* P59 E: the race's checks_run / checks_wrong */
    if (what == NULL) {
        return;
    }
    sWalkDiffer++;
    if (sWalkDiffer <= 5) {
        k = 0;
        if (written == r->written) {
            while (k < written * stride && sWalkCheckBuf[k] == walkVerts[k]) {
                k++;
            }
        }
        plat_log("walk verts: frame %d, kind %d: the walk's %s differ (%d/%d vertices, %d/%d indices, %d triangles, "
                 "flat %d, tex %ux%u, first differing vertex byte %d)",
                 sFrameCount, sKindCur, what, r->written, written, r->count, count, numTriangles, flat,
                 r->state.textures[0] != NULL ? r->state.textures[0]->width : 0,
                 r->state.textures[0] != NULL ? r->state.textures[0]->height : 0, k);
    }
}
#endif

/*
 * DKR_WALK_SAFE_BAND: a draw the walk cut to a wider band than this frame's (see walk_frame_consts) is cut again,
 * here, to the frame's band, from its converted vertices: the conversion of a 3D draw is linear in x, y and w
 * (to_screen_scaled: pos = (y, -x * scale3D, z, w)), so the band test works on them, and the new corners'
 * coordinates and colours are interpolated as the clipper would have made them (depth is clamped at 0 by the
 * conversion, so a new corner's depth can differ slightly; for a frame or two). New corners go after the draw's
 * vertices at out (room for count * 5 more is checked by the caller); the indices go to sRecutIdx. Returns the vertex
 * count, *count the index count. Flat draws are left as they are (their x is reshaped by gfx_flat_x).
 */
#define RECUT_MAX_INDICES (GFX_MAX_BATCH_TRIANGLES * 15 * 5)
static u16 sRecutIdx[RECUT_MAX_INDICES];
static u8 sRecutOutside[GFX_MAX_BATCH_VERTICES + GFX_MAX_BATCH_TRIANGLES * 15];

static inline float recut_distance(const C3DVertex *v, int plane, float bandX, float bandY, float invScale) {
    float x = -v->pos[1] * invScale, y = v->pos[0], w = v->pos[3];
    switch (plane) {
        case 0: return bandX * w - x;
        case 1: return bandX * w + x;
        case 2: return bandY * w - y;
        default: return bandY * w + y;
    }
}

static void recut_lerp(u8 *out, const u8 *a, const u8 *b, float t, int fmt) {
    C3DVertex *o = (C3DVertex *) out;
    const C3DVertex *p = (const C3DVertex *) a, *q = (const C3DVertex *) b;
    int i;
    for (i = 0; i < 4; i++) {
        o->pos[i] = p->pos[i] + (q->pos[i] - p->pos[i]) * t;
        o->color[i] = (u8) ((float) p->color[i] + ((float) q->color[i] - (float) p->color[i]) * t + 0.5f);
    }
    o->tc0[0] = p->tc0[0] + (q->tc0[0] - p->tc0[0]) * t;
    o->tc0[1] = p->tc0[1] + (q->tc0[1] - p->tc0[1]) * t;
    if (fmt == VFMT_LONG) {
        C3DVertex2 *o2 = (C3DVertex2 *) out;
        const C3DVertex2 *p2 = (const C3DVertex2 *) a, *q2 = (const C3DVertex2 *) b;
        o2->tc1[0] = p2->tc1[0] + (q2->tc1[0] - p2->tc1[0]) * t;
        o2->tc1[1] = p2->tc1[1] + (q2->tc1[1] - p2->tc1[1]) * t;
    }
}

static int __attribute__((noinline, cold)) walk_recut(u8 *out, int fmt, int stride, int written, const u16 *idx,
                                                      int *count) {
    const float bandX = sBackConsts.bandX, bandY = sBackConsts.bandY;
    const float invScale = sWalkFrameK.scale3D != 0.0f ? 1.0f / sWalkFrameK.scale3D : 1.0f;
    int i, k, j, plane, any = 0, used = written, n = 0, indexCount = *count;
    for (i = 0; i < written; i++) {
        const C3DVertex *v = (const C3DVertex *) (out + i * stride);
        int b = 0;
        for (plane = 0; plane < 4; plane++) {
            b |= (recut_distance(v, plane, bandX, bandY, invScale) < 0.0f) << plane;
        }
        sRecutOutside[i] = (u8) b;
        any |= b;
    }
    if (!any) {
        return -1; // Nothing past the frame's band: drawn as the walk made it
    }
    sWalkRecut++;
    for (i = 0; i < indexCount; i += 3) {
        int a = sRecutOutside[idx[i]], b = sRecutOutside[idx[i + 1]], c = sRecutOutside[idx[i + 2]];
        u8 poly[2][16][sizeof(C3DVertex2)];
        int m, cnt;
        if (!(a | b | c)) {
            sRecutIdx[n++] = idx[i];
            sRecutIdx[n++] = idx[i + 1];
            sRecutIdx[n++] = idx[i + 2];
            continue;
        }
        if (a & b & c) {
            continue; // Wholly beyond one side: nothing is left
        }
        for (k = 0; k < 3; k++) {
            memcpy(poly[0][k], out + idx[i + k] * stride, stride);
        }
        m = 3;
        for (plane = 0; plane < 4 && m > 0; plane++) {
            u8(*pin)[sizeof(C3DVertex2)] = poly[plane & 1];
            u8(*pout)[sizeof(C3DVertex2)] = poly[(plane & 1) ^ 1];
            cnt = 0;
            for (j = 0; j < m; j++) {
                const u8 *p = pin[j], *q = pin[(j + 1) % m];
                float dp = recut_distance((const C3DVertex *) p, plane, bandX, bandY, invScale);
                float dq = recut_distance((const C3DVertex *) q, plane, bandX, bandY, invScale);
                if (dp >= 0.0f) {
                    memcpy(pout[cnt++], p, stride);
                }
                if ((dp >= 0.0f) != (dq >= 0.0f)) {
                    recut_lerp(pout[cnt++], p, q, dp / (dp - dq), fmt);
                }
            }
            m = cnt;
        }
        // The polygon left (at most 7 corners) as a fan of triangles, each with its own corners, as clip_triangle.
        for (k = 1; k + 1 < m; k++) {
            if (n + 3 > RECUT_MAX_INDICES) {
                break;
            }
            memcpy(out + used * stride, poly[0][0], stride);
            memcpy(out + (used + 1) * stride, poly[0][k], stride);
            memcpy(out + (used + 2) * stride, poly[0][k + 1], stride);
            sRecutIdx[n++] = (u16) used;
            sRecutIdx[n++] = (u16) (used + 1);
            sRecutIdx[n++] = (u16) (used + 2);
            used += 3;
        }
    }
    *count = n;
    return used;
}

static void walk_draw_ready(void *payload) {
    const WalkReady *r = payload;
    const GfxDrawState *state = &r->state;
    const u8 *base = (const u8 *) r + WALK_READY_BYTES;
    const u16 *indices = (const u16 *) (base + r->checkBytes);
    const u8 *verts = base + r->checkBytes + r->idxBytes;
    float su0, sv0, su1, sv1;
    int fmt = r->fmt, stride = sVfmtStride[fmt], written = r->written, count = r->count, start, timed;
    unsigned long long t0 = 0, t1 = 0;
    u8 *out;

    if (skip_invisible(state)) {
        return;
    }
    dp_draw(state, r->numTriangles, 0, NULL, 0);
#ifndef PORT_RELEASE
    if (__builtin_expect(sWalkFrameCheck, 0)) {
        walk_check(r, verts, indices);
    }
#endif
    if (count == 0) {
        return; // Every triangle beyond the band: nothing to draw, and no GPU state touched (as the lean draw)
    }
    if (sVboUsed + 15 + written * stride > VBO_BYTES || sIboUsed + count > (IBO_BYTES / (int) sizeof(u16) - 8) ||
        gpuCmdBufSize - gpuCmdBufOffset < sCmdWords / 16) {
        // Out of room, as the full draw finds it: the rest of the frame's triangles are left out.
        sWalkNoRoom++;
        log_draw_left_out(written * stride, count, 1);
        return;
    }
    timed = sDrawParts && prof_enabled();
    if (timed) {
        t0 = draw_reading(0, -1, 0);
    }
    // Where use_vertex_format will start the vertices: the same format carries on, a new one starts 16-byte aligned.
    start = fmt != sVfmtBound ? (sVboUsed + 15) & ~15 : sVboUsed;
    out = sVbo + start;
    memcpy(out, verts, written * stride);
    if (__builtin_expect(sWalkWideFrame, 0) && !gfx_flat_mode(state) &&
        sVboUsed + 15 + (written + count * 5) * stride <= VBO_BYTES && written + count * 5 <= 0xFFFF &&
        written <= (int) sizeof(sRecutOutside)) {
        int recut = count, used = walk_recut(out, fmt, stride, written, indices, &recut);
        if (used >= 0) {
            if (recut == 0) {
                return; // Every triangle beyond the frame's band
            }
            if (sIboUsed + recut > (IBO_BYTES / (int) sizeof(u16) - 8)) {
                sWalkNoRoom++;
                log_draw_left_out(used * stride, recut, 1);
                return;
            }
            written = used;
            count = recut;
            indices = sRecutIdx;
        }
    }
    if (timed) {
        t1 = draw_reading(t0, DRAW_PART_WRITE, 1);
    }
    texture_scales(state->textures[0], &su0, &sv0);
    texture_scales(state->textures[1], &su1, &sv1);
    sWalkDrawn++;
    lean_draw_tail(state, out, fmt, stride, written, indices, count, count / 3, su0, sv0, su1, sv1, timed, t0, t1);
}

/*
 * GPU vertex maths (P30): whether a model draw can go to the GPU. The CPU path trims triangles to the guard band
 * (clip_to_guard_band), which needs their positions; here only the corners of the vertices' box are transformed. A box
 * wholly beyond one side of the band is drawn by neither path; one reaching past the band, or behind the camera, is
 * left to the CPU path. With the two-core renderer the walk calls this ahead of the backend, so it reads only what
 * the backend's last frame left (the band, the settings), never the state of the draw being built.
 */
int gfxb_model_check(const float mtx[4][4], const short boxMin[3], const short boxMax[3]) {
    int all = ~0, any = 0, i;
    float bandX = sCheckBandX, bandY = sCheckBandY;
    if (!sTransformOn) {
        return GFX_MODEL_CPU;
    }
    if (!sGuardBandFrame) {
        return GFX_MODEL_GPU;
    }
    for (i = 0; i < 8; i++) {
        float x = (i & 1) ? boxMax[0] : boxMin[0], y = (i & 2) ? boxMax[1] : boxMin[1], z = (i & 4) ? boxMax[2] : boxMin[2];
        GfxVertex c;
        int out;
        c.x = x * mtx[0][0] + y * mtx[1][0] + z * mtx[2][0] + mtx[3][0];
        c.y = x * mtx[0][1] + y * mtx[1][1] + z * mtx[2][1] + mtx[3][1];
        c.w = x * mtx[0][3] + y * mtx[1][3] + z * mtx[2][3] + mtx[3][3];
        out = outside_band_of(&c, bandX, bandY);
        all &= out;
        any |= out;
    }
    return (all & OUTSIDE_PLANES) ? GFX_MODEL_HIDDEN : any ? GFX_MODEL_CPU : GFX_MODEL_GPU;
}

int gfxb_box_test_band(float *bandX, float *bandY, float *nearW) {
    *bandX = sCheckBandX;
    *bandY = sCheckBandY;
    *nearW = 0.0f;
    return !sTransformOn ? 0 : !sGuardBandFrame ? 1 : 2;
}

int gfxb_model_band(float *bandX, float *bandY) {
    *bandX = sGuardBandFrame ? sCheckBandX : 1e6f;
    *bandY = sGuardBandFrame ? sCheckBandY : 1e6f;
    return sTransformOn != 0;
}

/*
 * A model draw that reaches a frame without GPU vertex maths: with the two-core renderer the walk decides on a frame's
 * model draws from the backend's last frame, so the frame GPU vertex maths turns off (the setting, or a hang) may
 * still get some. They are transformed here the way the CPU path would have (indices less base: a mesh's are into
 * the arena).
 */
static GfxVertex *sModelCpuVerts;
static u16 *sModelCpuIndices;
static int sModelCpuVertCapacity, sModelCpuIndexCapacity;

static void model_draw_on_cpu(const GfxDrawState *state, const GfxModelParams *params, const GfxModelVertex *verts,
                              int numVerts, const unsigned short *indices, int numTriangles, u32 base) {
    int i;
    if (!grow((void **) &sModelCpuVerts, &sModelCpuVertCapacity, numVerts, sizeof(GfxVertex)) ||
        !grow((void **) &sModelCpuIndices, &sModelCpuIndexCapacity, numTriangles * 3, sizeof(u16))) {
        return;
    }
    if (__builtin_expect(params->pad[1] == GFX_MODEL_PROG_MTX2, 0)) {
        GfxModelParams second = *params;
        memcpy(second.mtx, sMtx2, sizeof(sMtx2));
        for (i = 0; i < numVerts; i++) {
            gfx_model_to_vertex(&sModelCpuVerts[i], &verts[i], verts[i].one == 2 ? &second : params);
        }
    } else {
        for (i = 0; i < numVerts; i++) {
            gfx_model_to_vertex(&sModelCpuVerts[i], &verts[i], params);
        }
    }
    for (i = 0; i < numTriangles * 3; i++) {
        sModelCpuIndices[i] = (u16) (indices[i] - base);
    }
    gfxb_draw_indexed(state, sModelCpuVerts, numVerts, sModelCpuIndices, numTriangles);
}

/* P61 M3 (gfx_backend.h GFXB_MSPLIT_*): model and mesh draws' parts, on the backend mix's timed frames. */
volatile int gGfxbModelSplitOn;
static unsigned long long sMsplitTicks[GFXB_MSPLIT_COUNT];
static unsigned int sMsplitDraws, sMsplitReads;

/* The span since t (0: not timed) to the part; the new start. */
static inline unsigned long long msplit(unsigned long long t, int part) {
    unsigned long long now;
    if (__builtin_expect(t == 0, 1)) {
        return 0;
    }
    now = plat_ticks();
    sMsplitTicks[part] += now - t;
    sMsplitReads++;
    return now;
}

void gfxb_model_split_totals(unsigned long long ticks[GFXB_MSPLIT_COUNT], unsigned int *draws, unsigned int *reads) {
    memcpy(ticks, sMsplitTicks, sizeof(sMsplitTicks)); // (another core's: a torn value is one rough frame)
    *draws = sMsplitDraws;
    *reads = sMsplitReads;
}

/* What a model or mesh draw does before its vertices: room, hang report, settings, uniforms. Returns FALSE if the draw
 * is to be left out (no room left in the frame). */
static int model_draw_begin(const GfxDrawState *state, const GfxModelParams *params, int vertBytes, int numIndices,
                            int numTriangles, HangDraw **hangDraw) {
    float su0, sv0, su1, sv1;
    int first;
    unsigned long long t = gGfxbModelSplitOn ? plat_ticks() : 0;
    if (t != 0) {
        sMsplitDraws++;
        sMsplitReads++;
    }
    if (sVboUsed + 15 + vertBytes > VBO_BYTES || sIboUsed + numIndices > (IBO_BYTES / (int) sizeof(u16) - 8) ||
        gpuCmdBufSize - gpuCmdBufOffset < sCmdWords / 16) {
        if (sDrawsLeftOut++ < 5) {
            plat_log("frame %d: buffers full (%d bytes of vertices, %d indices, %lu command words), model triangles "
                     "left out", sFrameCount, sVboUsed, sIboUsed, (unsigned long) cmd_position());
        }
        return 0;
    }
    model_program_for(params); // P65: the slim programs (before the draw's settings, which come after the switch)
    *hangDraw = hang_draw_start(state, numTriangles);
    first = drain_before_draw(state, numTriangles);
    if (__builtin_expect(sProgFirst, 0)) {
        first = 1; // A program switch: this draw's settings and uniforms written twice too
        sProgFirst = 0;
        sUnifKnown = 0;
    }
    if (first) {
        forget_gpu_state();
    }
    t = msplit(t, GFXB_MSPLIT_DRAIN);
    set_all_state(state, &su0, &sv0, &su1, &sv1);
    t = msplit(t, GFXB_MSPLIT_STATE);
    if (first) {
        write_settings_twice(state, &su0, &sv0, &su1, &sv1);
        t = msplit(t, GFXB_MSPLIT_TWICE);
    }
    set_model_uniforms(params, su0, sv0, su1, sv1);
    unif_write_twice();
    if (__builtin_expect(sProgCur == PROG_2, 0)) {
        mtx2_uniforms_write(); // P68 step 5: the second matrix, with this draw's camera offset
    }
    msplit(t, GFXB_MSPLIT_UNIFORMS);
    return 1;
}

void gfxb_draw_model(const GfxDrawState *state, const GfxModelParams *params, const GfxModelVertex *verts, int numVerts,
                     const unsigned short *indices, int numTriangles) {
    HangDraw *hangDraw;
    int vertex, i, count = numTriangles * 3, vertBytes = numVerts * (int) sizeof(GfxModelVertex);
    unsigned long long t0, ts;
    u16 *ibo;

    if (skip_invisible(state)) {
        return;
    }
    dp_draw(state, numTriangles, 1, NULL, 0);
    t0 = prof_enabled() ? plat_ticks() : 0;
    if (__builtin_expect(!sTransformOn, 0)) {
        model_draw_on_cpu(state, params, verts, numVerts, indices, numTriangles, 0);
        return;
    }
    if (!model_draw_begin(state, params, vertBytes, count, numTriangles, &hangDraw)) {
        return;
    }
    ts = gGfxbModelSplitOn ? plat_ticks() : 0;
    sMsplitReads += ts != 0;
    if (sStereo && !state->flat && sTuning[STEREO_AUTO]) {
        near_depth_note_model(params, verts, numVerts);
    }
    vertex = use_vertex_format(VFMT_MODEL);
    if (vertex + numVerts > 0xFFFF) {
        sVfmtBound = -1;
        vertex = use_vertex_format(VFMT_MODEL);
    }
    ts = msplit(ts, GFXB_MSPLIT_OTHER);
    memcpy(sVbo + sVboUsed, verts, vertBytes);
    ts = msplit(ts, GFXB_MSPLIT_COPY);
    ibo_align();
    ibo = sIbo + sIboUsed;
    for (i = 0; i < count; i++) {
        ibo[i] = (u16) (vertex + indices[i]);
    }
    sIboUsed += count;
    ts = msplit(ts, GFXB_MSPLIT_INDICES);
    draw_prims(vertex, count, ibo);
    ts = msplit(ts, GFXB_MSPLIT_DRAW);
    if (hangDraw != NULL) {
        hangDraw->cmdEnd = cmd_position();
    }
    sVboUsed += vertBytes;
    sFrameTriangles += numTriangles;
    msplit(ts, GFXB_MSPLIT_OTHER);
    if (t0 != 0) {
        draw_part(DRAW_PART_BACKEND, plat_ticks() - t0, 2);
        sDrawPartReads += 2;
    }
}

/*
 * Meshes (P31, P34). Their vertices live in one arena of linear memory, MESH_ARENA_VERTS model vertices, so that the
 * GPU reads any mesh from the same vertex buffer setting with 16-bit indices: gfxb_draw_meshes then draws parts of
 * many meshes as one draw, copying their indices (made relative to the arena when the mesh is created) into the
 * frame's index buffer. The arena is handed out in runs of vertices, first fit, from a list of free runs.
 */
#define MESH_ARENA_VERTS 65536
#define MESH_FREE_RUNS 2048

typedef struct C3DMesh {
    u32 base, numVerts;
    u16 *indices; // Arena indices
    u16 *gpuIndices; // P84 s7 #2: the same in linear memory, made the first time a kart chunk draws from the mesh
    u32 numIndices;
} C3DMesh;

static GfxModelVertex *sMeshArena;
static LightLock sArenaLock; // With the two-core renderer the walk creates meshes while the backend deletes them
static int sArenaLockMade;
static struct {
    u32 start, count;
} sArenaFree[MESH_FREE_RUNS];
static int sArenaFreeRuns;

static int arena_alloc(u32 count, u32 *start) {
    int i;
    if (sMeshArena == NULL) {
        sMeshArena = linearAlloc(MESH_ARENA_VERTS * sizeof(GfxModelVertex));
        if (sMeshArena == NULL) {
            return 0;
        }
        sArenaFree[0].start = 0;
        sArenaFree[0].count = MESH_ARENA_VERTS;
        sArenaFreeRuns = 1;
        plat_log("meshes: %d KB arena", (int) (MESH_ARENA_VERTS * sizeof(GfxModelVertex) / 1024));
    }
    for (i = 0; i < sArenaFreeRuns; i++) {
        if (sArenaFree[i].count >= count) {
            *start = sArenaFree[i].start;
            sArenaFree[i].start += count;
            sArenaFree[i].count -= count;
            if (sArenaFree[i].count == 0) {
                memmove(&sArenaFree[i], &sArenaFree[i + 1], (sArenaFreeRuns - i - 1) * sizeof(sArenaFree[0]));
                sArenaFreeRuns--;
            }
            return 1;
        }
    }
    return 0;
}

/* Gives a run back, joined to its free neighbours. With no room left in the list it is lost (logged once). */
static void arena_free(u32 start, u32 count) {
    int i = 0;
    while (i < sArenaFreeRuns && sArenaFree[i].start < start) {
        i++;
    }
    if (i > 0 && sArenaFree[i - 1].start + sArenaFree[i - 1].count == start) {
        sArenaFree[i - 1].count += count;
        if (i < sArenaFreeRuns && start + count == sArenaFree[i].start) {
            sArenaFree[i - 1].count += sArenaFree[i].count;
            memmove(&sArenaFree[i], &sArenaFree[i + 1], (sArenaFreeRuns - i - 1) * sizeof(sArenaFree[0]));
            sArenaFreeRuns--;
        }
        return;
    }
    if (i < sArenaFreeRuns && start + count == sArenaFree[i].start) {
        sArenaFree[i].start = start;
        sArenaFree[i].count += count;
        return;
    }
    if (sArenaFreeRuns == MESH_FREE_RUNS) {
        static int sWarned;
        if (!sWarned) {
            sWarned = 1;
            plat_log("meshes: arena free list full, a run is lost");
        }
        return;
    }
    memmove(&sArenaFree[i + 1], &sArenaFree[i], (sArenaFreeRuns - i) * sizeof(sArenaFree[0]));
    sArenaFree[i].start = start;
    sArenaFree[i].count = count;
    sArenaFreeRuns++;
}

static void arena_lock(void) {
    if (!sArenaLockMade) {
        LightLock_Init(&sArenaLock); // First made on the walk's thread, before the backend has a mesh to delete
        sArenaLockMade = 1;
    }
    LightLock_Lock(&sArenaLock);
}

void *gfxb_mesh_create(const GfxModelVertex *verts, int numVerts, const unsigned short *indices, int numIndices) {
    C3DMesh *m = malloc(sizeof(C3DMesh));
    GfxModelVertex *arena;
    int i, ok;
    if (m == NULL || (m->indices = malloc(numIndices * sizeof(u16))) == NULL) {
        free(m);
        return NULL;
    }
    arena_lock();
    ok = arena_alloc(numVerts, &m->base);
    arena = sMeshArena; // Stays while this mesh is in it, whatever the backend frees meanwhile
    LightLock_Unlock(&sArenaLock);
    if (!ok) {
        free(m->indices);
        free(m);
        return NULL;
    }
    m->numVerts = numVerts;
    m->gpuIndices = NULL;
    m->numIndices = (u32) numIndices;
    memcpy(&arena[m->base], verts, numVerts * sizeof(GfxModelVertex));
    for (i = 0; i < numIndices; i++) {
        m->indices[i] = (u16) (m->base + indices[i]);
    }
    gpu_flush(&arena[m->base], numVerts * sizeof(GfxModelVertex));
    return m;
}

/* P77 kart kit: a mesh's vertices in the arena, rewritten in place by the walk (gfx_backend.h). The arena stays where
 * it is while any mesh is in it. */
GfxModelVertex *gfxb_mesh_vertices(void *mesh) {
    return &sMeshArena[((const C3DMesh *) mesh)->base];
}

/* P77 kart kit: the arena ranges the walk wrote this frame, flushed together by gfxb_kit_flush (one system call a
 * range, not a GSP IPC call a kart). Neighbouring ranges merge; with the list full the last one grows to cover. */
#define KIT_DIRTY_MAX 16
static u32 sKitDirty[KIT_DIRTY_MAX][2], sKitDirtyN;

void gfxb_mesh_written(void *mesh, int first, int count) {
    const C3DMesh *m = mesh;
    u32 lo, hi, i;
    if (count <= 0) {
        return;
    }
    lo = (u32) &sMeshArena[m->base + (u32) first];
    hi = lo + (u32) count * sizeof(GfxModelVertex);
    for (i = 0; i < sKitDirtyN; i++) {
        if (lo <= sKitDirty[i][1] + 32 && hi + 32 >= sKitDirty[i][0]) {
            sKitDirty[i][0] = lo < sKitDirty[i][0] ? lo : sKitDirty[i][0];
            sKitDirty[i][1] = hi > sKitDirty[i][1] ? hi : sKitDirty[i][1];
            return;
        }
    }
    if (sKitDirtyN < KIT_DIRTY_MAX) {
        sKitDirty[sKitDirtyN][0] = lo;
        sKitDirty[sKitDirtyN][1] = hi;
        sKitDirtyN++;
        return;
    }
    i = KIT_DIRTY_MAX - 1;
    sKitDirty[i][0] = lo < sKitDirty[i][0] ? lo : sKitDirty[i][0];
    sKitDirty[i][1] = hi > sKitDirty[i][1] ? hi : sKitDirty[i][1];
}

void gfxb_kit_flush(void) {
    u32 i;
    for (i = 0; i < sKitDirtyN; i++) {
        sLastFlushData = (const void *) sKitDirty[i][0]; // (gpu_hang.txt's last range, as gpu_flush)
        sLastFlushSize = sKitDirty[i][1] - sKitDirty[i][0];
        svcFlushProcessDataCache(CUR_PROCESS_HANDLE, sKitDirty[i][0], sKitDirty[i][1] - sKitDirty[i][0]);
    }
    sKitDirtyN = 0;
}

/* The GPU may still draw the mesh in the frames it was handed: deleted once it has (process_pending_frees). */
void gfxb_mesh_free(void *mesh) {
    FrameSlot *slot = &sSlots[sRec];
    if (mesh == NULL) {
        return;
    }
    if (slot->numMeshFrees == slot->meshFreesCapacity) {
        int capacity = slot->meshFreesCapacity ? slot->meshFreesCapacity * 2 : 64;
        void **list = realloc(slot->meshFrees, capacity * sizeof(void *));
        if (list == NULL) {
            return; // Out of memory: the mesh is kept (a leak, but nothing the GPU reads is freed).
        }
        slot->meshFrees = list;
        slot->meshFreesCapacity = capacity;
    }
    slot->meshFrees[slot->numMeshFrees++] = mesh;
}

static void delete_mesh(void *mesh) {
    C3DMesh *m = mesh;
    arena_lock();
    arena_free(m->base, m->numVerts);
    if (sArenaFreeRuns == 1 && sArenaFree[0].count == MESH_ARENA_VERTS) {
        // The last mesh is gone (meshes turned off, or a level left): the arena's megabyte goes back to the linear
        // heap, which an Old 3DS needs for textures. Every frame that drew from it is done, as frees wait for that.
        linearFree(sMeshArena);
        sMeshArena = NULL;
        sArenaFreeRuns = 0;
        if (sBufMesh != NULL) {
            sBufMesh = NULL; // The vertex buffer setting pointed into it: the next mesh draw points it again
        }
        plat_log("meshes: arena freed");
    }
    LightLock_Unlock(&sArenaLock);
    if (m->gpuIndices != NULL) {
        linearFree(m->gpuIndices); // (every frame that drew from it is done, as frees wait for that)
    }
    free(m->indices);
    free(m);
}

void gfxb_draw_meshes(const GfxDrawState *state, const GfxModelParams *params, const GfxMeshPart *parts,
                      int numParts) {
    HangDraw *hangDraw;
    unsigned long long t0, ts;
    int i, count = 0;
    u16 *ibo;

    if (skip_invisible(state)) {
        return;
    }
    if (__builtin_expect(sDpFrame[sRec], 0)) {
        for (i = 0; i < numParts; i++) {
            count += parts[i].numTriangles;
        }
        dp_draw(state, count, 2, NULL, 0);
        count = 0;
    }
    t0 = prof_enabled() ? plat_ticks() : 0;
    if (__builtin_expect(!sTransformOn, 0)) {
        for (i = 0; i < numParts; i++) {
            const C3DMesh *m = parts[i].mesh;
            model_draw_on_cpu(state, params, &sMeshArena[m->base], m->numVerts, m->indices + parts[i].firstIndex,
                              parts[i].numTriangles, m->base);
        }
        return;
    }
    for (i = 0; i < numParts; i++) {
        count += parts[i].numTriangles * 3;
    }
    if (count == 0 || !model_draw_begin(state, params, 0, count, count / 3, &hangDraw)) {
        return;
    }
    if (sStereo && !state->flat && sTuning[STEREO_AUTO]) {
        for (i = 0; i < numParts; i++) {
            const C3DMesh *m = parts[i].mesh;
            near_depth_note_model(params, &sMeshArena[m->base], m->numVerts);
        }
    }
    if (sBufMesh != sMeshArena) {
        // The vertex buffer setting points at the arena until a draw from the frame's buffer points it back.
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
    ts = gGfxbModelSplitOn ? plat_ticks() : 0; // P61 M3
    sMsplitReads += ts != 0;
    if (__builtin_expect(sKcResident, 0)) {
        // P84 s7 #2: a kart chunk's draw (one part) reads the mesh's own list, which its kept words name
        const C3DMesh *m = parts[0].mesh;
        ibo = m->gpuIndices + parts[0].firstIndex;
        count = parts[0].numTriangles * 3;
    } else {
        ibo_align();
        ibo = sIbo + sIboUsed;
        for (i = 0, count = 0; i < numParts; i++) {
            const C3DMesh *m = parts[i].mesh;
            memcpy(ibo + count, m->indices + parts[i].firstIndex, parts[i].numTriangles * 3 * sizeof(u16));
            count += parts[i].numTriangles * 3;
        }
        sIboUsed += count;
    }
    ts = msplit(ts, GFXB_MSPLIT_COPY);
    draw_prims(0, count, ibo);
    msplit(ts, GFXB_MSPLIT_DRAW);
    if (hangDraw != NULL) {
        hangDraw->cmdEnd = cmd_position();
    }
    sFrameTriangles += count / 3;
    if (t0 != 0) {
        draw_part(DRAW_PART_BACKEND, plat_ticks() - t0, 2);
        sDrawPartReads += 2;
    }
}

#include "gpu_kart_chunk.inc" // P84 s7 #2 (DKR_KART_CHUNK): a kit kart's command words kept and copied

/* Draws a screen rectangle with a flat colour, optionally only writing depth. */
static void draw_clear_rect(const short rect[4], u32 rgba, int depthOnly) {
    GfxDrawState state;
    GfxVertex v[6];
    float x0 = rect[0] / (GFX_SCREEN_WIDTH / 2.0f) - 1.0f, x1 = rect[2] / (GFX_SCREEN_WIDTH / 2.0f) - 1.0f;
    float y0 = 1.0f - rect[1] / (GFX_SCREEN_HEIGHT / 2.0f), y1 = 1.0f - rect[3] / (GFX_SCREEN_HEIGHT / 2.0f);
    const float xs[6] = { x0, x0, x1, x1, x0, x1 };
    const float ys[6] = { y0, y1, y0, y0, y1, y1 };
    int i;

    memset(&state, 0, sizeof(state));
    state.combiner.numCycles = 1;
    state.combiner.rgb[0].a = state.combiner.rgb[0].b = state.combiner.rgb[0].c = GFX_CC_ZERO;
    state.combiner.rgb[0].d = GFX_CC_SHADE;
    state.combiner.alpha[0] = state.combiner.rgb[0];
    state.scissor[0] = rect[0];
    state.scissor[1] = rect[1];
    state.scissor[2] = rect[2];
    state.scissor[3] = rect[3];
    state.flat = 1;
    for (i = 0; i < 6; i++) {
        memset(&v[i], 0, sizeof(v[i]));
        v[i].x = xs[i];
        v[i].y = ys[i];
        v[i].z = 1.0f; // The far plane, so a depth clear writes the farthest depth.
        v[i].w = 1.0f;
        v[i].r = rgba >> 24;
        v[i].g = rgba >> 16;
        v[i].b = rgba >> 8;
        v[i].a = rgba;
    }
    sDepthOnly = depthOnly;
    sClearing = 1;
    gfxb_draw_triangles(&state, v, 2);
    if (depthOnly && sEarlyDepth && !sStereo) {
        // The early depth buffer is cleared with the depth buffer, to the farthest depth (0, as in the depth buffer).
        GPUCMD_AddWrite(GPUREG_EARLYDEPTH_CLEAR, 1);
    }
    sDepthOnly = 0;
    sClearing = 0;
}

void gfxb_clear_color(const short rect[4], unsigned char r, unsigned char g, unsigned char b, unsigned char a) {
    // Colour fills are drawn so that they cover only the game's part of the screen, leaving black bars at the sides.
    // The frame's first, over the whole screen, is a memory fill instead (gpu_cuts.inc, DKR_COLOUR_FILL).
    if (colour_fill(rect, (r << 24) | (g << 16) | (b << 8) | a)) {
        return;
    }
    draw_clear_rect(rect, (r << 24) | (g << 16) | (b << 8) | a, 0);
}

/*
 * Each frame starts with a depth clear drawn over the whole screen, and the game draws its own right after (roadmap
 * item P18): two passes over every pixel. Instead, a whole-screen depth clear before anything else is drawn becomes
 * one memory fill of the depth buffer, queued ahead of the frame's command list in gfxb_end_frame. A depth-only fill
 * was blamed for hanging a real New 3DS after the first frame in October, but that hang turned out to be the vertex
 * shader, which hung the GPU with plain drawn clears too; switch bench #176 ran it on a New 3DS without trouble and
 * saved 0.4-1.6 ms of GPU time a frame. Other depth clears (part of the screen, or after a draw) are drawn.
 * DKR_DEPTH_FILL=0 draws them all, as before.
 */
void gfxb_clear_depth(const short rect[4]) {
    // The game's own clear leaves out the bottom row (its scissor ends at 239), which the frame's first clear has
    // just cleared anyway.
    if (sDepthFill && sFrameFirstDraw && rect[0] <= 0 && rect[1] <= 0 && rect[2] >= GFX_SCREEN_WIDTH - 1 &&
        rect[3] >= GFX_SCREEN_HEIGHT - 1) {
        sDepthFillPending = 1;
        if (sEarlyDepth && !sStereo) {
            GPUCMD_AddWrite(GPUREG_EARLYDEPTH_CLEAR, 1);
        }
        return;
    }
    if (rect[0] <= 0 && rect[1] <= 0 && rect[2] >= GFX_SCREEN_WIDTH - 1 && rect[3] >= GFX_SCREEN_HEIGHT - 1) {
        sDepthDrawnWhole++; // gpu_cuts.inc's count
    } else {
        sDepthDrawnPart++;
    }
    draw_clear_rect(rect, 0, 1);
}
