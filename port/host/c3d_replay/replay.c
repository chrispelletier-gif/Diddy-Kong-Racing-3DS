/*
 * Backend replay (roadmap P56 package D2): plays a record file of the host build's backend calls
 * (port/host/backend_record.c) through the 3DS backend, port/3ds/gfx_c3d.c, and the real citro3d, compiled for the
 * PC, and writes down what the GPU would have been given.
 *
 *   c3d_replay RECORD [--words FILE] [--state FILE] [--frames N]
 *
 * Every command list the backend hands to the GPU is decoded (PICA200 command headers: register, byte mask, extra
 * parameters, consecutive registers) into a model of the GPU's registers, and of the memories behind its data
 * ports (vertex shader uniforms, code and operand descriptors, the fog, lighting and procedural texture tables, the
 * fixed vertex attributes). At each draw (a write of GPUREG_DRAWARRAYS or GPUREG_DRAWELEMENTS):
 *  --words: one line, "frame draw: words... | hash", the command words written since the previous draw (in the order
 *    the GPU reads them) and a hash of the vertex and index data the draw reads (found from the registers). GPU jobs
 *    that are not command lists (fills, transfers, copies) get a line of their own. Two commits' backends replaying
 *    one record are compared with this (port/tools/backend_replay.py, the "words" check).
 *  --state: the registers and port memory words whose value changed since the previous draw, binary: per draw u32
 *    frame, u32 draw, u32 count, then count (u32 key, u32 value) pairs; a key is a register number (below 0x400) or
 *    0x10000 * (port + 1) + the word's index in that port's memory. Two runs of one backend with different switches
 *    are compared with this (the "state" check, e.g. DKR_STATE_CACHE=0 against the default): fewer words by design,
 *    but the same registers at every draw.
 * Registers that start work rather than hold a setting (draws, flushes, the end of a list) and the data ports
 * themselves are left out of the state; so is GPUREG_TEXUNIT_CONFIG's "clear texture cache" bit.
 *
 * What this does not model: timing and ordering against the GPU (which register a draw still reads while the next
 * list is written: the Crescent Island hang was that kind of bug, texture registers written right after a draw),
 * the pictures themselves, and stereo 3D (the host build never asks for it).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

#include "gfx/gfx_backend.h"
#include "plat/plat.h" // plat_log (stubs_plat.c): an implicit declaration is an error in GCC 14
#include "record_format.h"
#include "replay.h"

extern unsigned int linearSpaceFree(void), vramSpaceFree(void); // stubs_ctru.c

/*
 * DKR_WALK_VERTS (P54 step 2, PR #563): with REPLAY_WALK=1 each frame's draws go through the walk's side as on the
 * 3DS's two-core renderer: gfxb_walk_frame_start after the frame's start, then gfxb_walk_draw_indexed for each
 * indexed draw (its record runs at once, stubs_plat.c gfx_split_call_*); a draw it leaves goes to gfxb_draw_indexed.
 * Weak: a backend without them (before #563) replays as before. gfxb_walk_stats gives the self-check's counts.
 */
extern void gfxb_walk_frame_start(void) __attribute__((weak));
extern int gfxb_walk_draw_indexed(const GfxDrawState *state, const GfxVertex *verts, int numVerts,
                                  const unsigned short *indices, int numTriangles) __attribute__((weak));
extern void gfxb_walk_stats(unsigned int *drawn, unsigned int *checked, unsigned int *differ) __attribute__((weak));
/* DKR_RAW_REGS (P55 S3): the raw path's counts, with DKR_RAW_REGS_CHECK's. Weak: older backends have none. */
extern void gfxb_raw_stats(unsigned int *draws, unsigned int *hits, unsigned int *checked, unsigned int *differ)
    __attribute__((weak));
/* P84 A (DKR_RAW_GROUPS): draws written by groups, group words, and DKR_RAW_GROUPS_CHECK's counts. Weak, as above. */
extern void gfxb_raw_group_stats(unsigned int *deltas, unsigned int *words, unsigned int *checked, unsigned int *wrong)
    __attribute__((weak));
/* P84 s7 #2 (DKR_KART_CHUNK): hits, kept, live, declined, checked, wrong, words copied. Weak, as above. */
extern void gfxb_kart_chunk_stats(unsigned int out[7]) __attribute__((weak));
extern int gfxb_frame_cuts_line(int reader, char *out, int size) __attribute__((weak)); // (+ kart chunks)
extern void gfxb_kart_chunk_log(void) __attribute__((weak));
/* P85 (DKR_LOAD_VRAM_BATCH / _EARLY / _CHECK): a load's VRAM copies, and the run's totals: textures copied, GPU jobs,
 * started early, compared by the check, differing. Weak, as above (gfxb_textures_to_vram_now is older: round 3). */
extern void gfxb_textures_to_vram_early(void) __attribute__((weak));
extern void gfxb_load_vram_stats(unsigned int out[5]) __attribute__((weak));
extern unsigned int gfxb_load_stage_peak(void) __attribute__((weak));
extern unsigned int gfxb_load_stages_held(void) __attribute__((weak));
static int sWalk; // REPLAY_WALK=1 and the backend has the walk's side

/*
 * REPLAY_GS_PROBE=N (GPU freeze ladder 2; port/tools/pica_switch_lint.py's "role" rule and backend_replay.py's switch
 * check): the records hold no sprite points (the host backend takes none, so the frontend expands them into indexed
 * draws), so every Nth textured indexed draw is followed by a batch of four points made from its first vertex, drawn
 * with its state by gfxb_draw_sprites. With DKR_SPRITE_GS=2 and no GPU vertex maths the geometry shader draws them,
 * between two ordinary draws as in a race, so the words show how the backend turns the geometry stage on and off
 * around a draw. Not a picture of anything: only the words count.
 */
static int sGsProbe, sGsProbeCount;
static void gs_probe(const GfxDrawState *state, const GfxVertex *v) {
    GfxSpritePoint pts[4];
    int i;
    memset(pts, 0, sizeof(pts));
    for (i = 0; i < 4; i++) {
        pts[i].p[0] = v->x + 8.0f * (float) i;
        pts[i].p[1] = v->y;
        pts[i].p[2] = v->z;
        pts[i].p[3] = v->w;
        pts[i].e1[0] = 4.0f;
        pts[i].e2[1] = 4.0f;
        pts[i].uv[2] = 1.0f;
        pts[i].uv[5] = 1.0f;
        memset(pts[i].rgba, 255, 4);
        memset(pts[i].alpha, 255, 3);
    }
    gfxb_draw_sprites(state, pts, 4);
}

/******** GPU register model ********/

#define NUM_REGS 0x400
enum {
    REG_FINALIZE = 0x010,
    REG_TEXUNIT_CONFIG = 0x080,
    REG_FB_INVALIDATE = 0x110,
    REG_FB_FLUSH = 0x111,
    REG_ATTRIBBUFFERS_LOC = 0x200,
    REG_ATTRIBBUFFERS_FORMAT_HIGH = 0x202,
    REG_ATTRIBBUFFER0_OFFSET = 0x203,
    REG_INDEXBUFFER_CONFIG = 0x227,
    REG_NUMVERTICES = 0x228,
    REG_VERTEX_OFFSET = 0x22A,
    REG_DRAWARRAYS = 0x22E,
    REG_DRAWELEMENTS = 0x22F,
    REG_VTX_FUNC = 0x231,
    REG_START_DRAW_FUNC0 = 0x245,
    REG_VSH_CODETRANSFER_END = 0x2BF,
};

/* A data port: writes to its index register set where the next data write goes; each data write fills one word. */
typedef struct Port {
    const char *name;
    unsigned int indexReg, dataFirst, dataLast, size;
    unsigned int ptr;
    uint32_t *mem;
} Port;

static Port sPorts[] = {
    { "fog table", 0x0E6, 0x0E8, 0x0EF, 128 },
    { "proctex table", 0x0AF, 0x0B0, 0x0B7, 16 * 256 },
    { "light table", 0x1C5, 0x1C8, 0x1CF, 32 * 256 },
    { "fixed attributes", 0x232, 0x233, 0x235, 16 * 3 },
    { "gs uniforms", 0x290, 0x291, 0x298, 96 * 4 },
    { "gs code", 0x29B, 0x29C, 0x2A3, 4096 },
    { "gs opdesc", 0x2A5, 0x2A6, 0x2AD, 128 },
    { "vs uniforms", 0x2C0, 0x2C1, 0x2C8, 96 * 4 },
    { "vs code", 0x2CB, 0x2CC, 0x2D3, 4096 },
    { "vs opdesc", 0x2D5, 0x2D6, 0x2DD, 128 },
};
#define NUM_PORTS (int) (sizeof(sPorts) / sizeof(sPorts[0]))

static uint32_t sRegs[NUM_REGS];
static signed char sPortOfReg[NUM_REGS]; // port + 1 for a data register, -(port + 1) for an index register
static unsigned char sNotState[NUM_REGS]; // Left out of the state: triggers

/* Keys changed since the last draw, for --state: a list and a mark per key. */
#define MAX_DIRTY 65536
static uint32_t sDirty[MAX_DIRTY];
static int sNumDirty;
static unsigned char sDirtyReg[NUM_REGS];
static unsigned char *sDirtyPort[NUM_PORTS];
static uint32_t sShadowRegs[NUM_REGS]; // Each key's value at the last draw written out
static uint32_t *sShadowPort[NUM_PORTS];

static FILE *sWordsOut, *sStateOut;
/* P84 s7 #2 (REC_KART): a backend from before it has no kart call: its draws are then made one by one. */
#ifndef GFX_KART_MAX_DRAWS
#define GFX_KART_MAX_DRAWS 64
typedef struct GfxKartDraw {
    GfxDrawState state;
    GfxModelParams params;
    GfxMeshPart part;
} GfxKartDraw;
typedef struct GfxKartHead {
    int numDraws, hasMtx2;
    float mtx2[4][4];
} GfxKartHead;
#endif
extern void gfxb_draw_kart(const GfxKartHead *head) __attribute__((weak));
extern void gfxb_model_mtx2(const float m[4][4]) __attribute__((weak));
#ifdef GFX_HAS_WATER2
extern void gfxb_draw_water2_call(void *payload) __attribute__((weak));
#endif
#ifdef GFX_BIG_SUN
extern void gfxb_gx_big_call(void *payload) __attribute__((weak));
#endif
static void replay_kart(const GfxKartHead *head) {
    const GfxKartDraw *d = (const GfxKartDraw *) (head + 1);
    int i;
    if (gfxb_draw_kart != NULL) {
        gfxb_draw_kart(head);
        return;
    }
    if (head->hasMtx2 && gfxb_model_mtx2 != NULL) {
        gfxb_model_mtx2(head->mtx2);
    }
    for (i = 0; i < head->numDraws; i++) {
        gfxb_draw_meshes(&d[i].state, &d[i].params, &d[i].part, 1);
    }
}

/* REPLAY_KIND_WORDS=1 (P84 s7 #2 step 0): per draw kind (gfxb_gpu_kind), the backend calls, the command words they
 * wrote (gpuCmdBufOffset before and after each call) and the triangles; printed at the end as "kind_K calls/words/tris". */
extern unsigned int gpuCmdBufOffset;
extern unsigned int *gpuCmdBuf;
static int sKindWords, sKindNow;
static unsigned long long sKindCalls[16], sKindWordsN[16], sKindTris[16];
/* ... and the words by what their command sets: 0 settings, 1 float uniforms, 2 program (shader code, entry, outmaps,
 * attribute layout), 3 draw (index buffer, count, start), 4 vertex buffers; and the draws (DRAWELEMENTS). */
enum { KW_SET, KW_UNIF, KW_PROG, KW_DRAW, KW_VBUF, KW_KINDS };
static unsigned long long sKindCat[16][KW_KINDS], sKindDraws[16];
static int kw_cat(unsigned int reg) {
    if (reg >= 0x2C0 && reg <= 0x2C8) {
        return KW_UNIF;
    }
    if (reg >= 0x200 && reg <= 0x226) {
        return KW_VBUF;
    }
    if (reg == 0x227 || reg == 0x228 || reg == 0x22A || reg == 0x22E || reg == 0x22F || reg == 0x231 || reg == 0x232 ||
        reg == 0x245 || reg == 0x25F || reg == 0x229 || reg == 0x253 || reg == 0x25E) {
        return KW_DRAW;
    }
    if ((reg >= 0x280 && reg <= 0x2DF) || reg == 0x242 || reg == 0x24A || reg == 0x251 || reg == 0x252 ||
        reg == 0x254 || (reg >= 0x04F && reg <= 0x056) || reg == 0x064 || reg == 0x06F || reg == 0x2B9) {
        return KW_PROG;
    }
    return KW_SET;
}
static void kw_scan(int kind, unsigned int from, unsigned int to) {
    unsigned int i = from;
    while (i + 1 < to) {
        unsigned int header = gpuCmdBuf[i + 1], reg = header & 0x3FF, extra = (header >> 20) & 0xFF;
        unsigned int n = 2 + extra + (extra & 1);
        sKindCat[kind][kw_cat(reg)] += n;
        sKindDraws[kind] += reg == 0x22F || reg == 0x22E;
        i += n;
    }
}
static unsigned int sFrame, sDrawInFrame;
static unsigned long long sDraws, sWordsTotal, sJobs;
static unsigned long long sLists; // Command lists handed to the GPU (build 11: DKR_ONCE_JOIN's one a 3D frame)
static uint32_t *sPending; // The words since the last draw
static unsigned int sNumPending, sMaxPending;

static void model_init(void) {
    int p;
    unsigned int r;
    for (p = 0; p < NUM_PORTS; p++) {
        sPorts[p].mem = calloc(sPorts[p].size, 4);
        sShadowPort[p] = calloc(sPorts[p].size, 4);
        sDirtyPort[p] = calloc(sPorts[p].size, 1);
        sPortOfReg[sPorts[p].indexReg] = (signed char) -(p + 1);
        for (r = sPorts[p].dataFirst; r <= sPorts[p].dataLast; r++) {
            sPortOfReg[r] = (signed char) (p + 1);
            sNotState[r] = 1;
        }
    }
    sNotState[REG_FINALIZE] = sNotState[REG_FB_INVALIDATE] = sNotState[REG_FB_FLUSH] = 1;
    sNotState[REG_DRAWARRAYS] = sNotState[REG_DRAWELEMENTS] = sNotState[REG_VTX_FUNC] = 1;
    sNotState[REG_VSH_CODETRANSFER_END] = 1;
    sNotState[0x28F] = 1; // GPUREG_GSH_CODETRANSFER_END
}

static void mark_dirty(uint32_t key) {
    if (sNumDirty < MAX_DIRTY) {
        sDirty[sNumDirty++] = key;
    } else {
        replay_log("too many changes between two draws");
        exit(3);
    }
}

static void set_port_word(int p, unsigned int i, uint32_t value) {
    Port *port = &sPorts[p];
    if (i >= port->size) {
        return;
    }
    port->mem[i] = value;
    if (!sDirtyPort[p][i]) {
        sDirtyPort[p][i] = 1;
        mark_dirty(0x10000u * (unsigned int) (p + 1) + i);
    }
}

static void port_index(int p, uint32_t v) {
    Port *port = &sPorts[p];
    switch (port->indexReg) {
        case 0x0AF: port->ptr = (v & 0xFF) + ((v >> 8) & 0xF) * 256; break;
        case 0x1C5: port->ptr = (v & 0xFF) + ((v >> 8) & 0x1F) * 256; break;
        case 0x232: port->ptr = (v & 0xF) * 3; break;
        case 0x290:
        case 0x2C0: port->ptr = (v & 0xFF) * 4; break; // f32 uniforms take 4 words, f24 3: either way from there
        default: port->ptr = v & (port->size - 1); break;
    }
}

static void reg_write(unsigned int reg, uint32_t mask, uint32_t value) {
    int port = sPortOfReg[reg];
    uint32_t v = (sRegs[reg] & ~mask) | (value & mask);
    if (port > 0) {
        set_port_word(port - 1, sPorts[port - 1].ptr++, value);
        return;
    }
    sRegs[reg] = v;
    if (port < 0) {
        port_index(-port - 1, v);
    }
    if (!sNotState[reg] && !sDirtyReg[reg]) {
        sDirtyReg[reg] = 1;
        mark_dirty(reg);
    }
}

/* FNV-1a, 64 bits. */
static uint64_t hash_bytes(uint64_t h, const void *p, uint32_t n) {
    const unsigned char *b = p;
    uint32_t i;
    for (i = 0; i < n; i++) {
        h = (h ^ b[i]) * 0x100000001b3ULL;
    }
    return h;
}

/* The vertex and index data the draw reads, as the registers point at it. */
static uint64_t draw_data_hash(int elements) {
    uint64_t h = 0xcbf29ce484222325ULL;
    uint32_t base = (sRegs[REG_ATTRIBBUFFERS_LOC] & 0x1FFFFFFF) << 3, count = sRegs[REG_NUMVERTICES], first = 0,
             last = 0, i;
    int b;
    if (count == 0) {
        return h;
    }
    if (elements) {
        uint32_t cfg = sRegs[REG_INDEXBUFFER_CONFIG], shorts = cfg >> 31, bytes = count << shorts;
        const void *idx = replay_phys_to_virt(base + (cfg & 0x0FFFFFFF), bytes);
        if (idx == NULL) {
            return 0; // Points outside the GPU's memory: shows up as a hash of 0
        }
        h = hash_bytes(h, idx, bytes);
        first = 0xFFFFFFFF;
        for (i = 0; i < count; i++) {
            uint32_t v = shorts ? ((const uint16_t *) idx)[i] : ((const uint8_t *) idx)[i];
            first = v < first ? v : first;
            last = v > last ? v : last;
        }
    } else {
        first = sRegs[REG_VERTEX_OFFSET];
        last = first + count - 1;
    }
    for (b = 0; b < 12; b++) {
        uint32_t off = sRegs[REG_ATTRIBBUFFER0_OFFSET + b * 3], cfg2 = sRegs[REG_ATTRIBBUFFER0_OFFSET + b * 3 + 2];
        uint32_t stride = (cfg2 >> 16) & 0xFF, comps = cfg2 >> 28;
        const void *v;
        if (comps == 0 || stride == 0) {
            continue;
        }
        v = replay_phys_to_virt(base + off + first * stride, (last - first + 1) * stride);
        if (v == NULL) {
            return 0;
        }
        h = hash_bytes(h, v, (last - first + 1) * stride);
    }
    return h;
}

/*
 * REPLAY_PAIRS=path (backend_replay.py interp; DKR_INTERP60): one PairDraw a draw. run counts the display transfers,
 * so a frame shown as two pictures is two runs of the same draws: the in-between picture's, then the real one's
 * (chain 2). regs is a hash of every setting but the matrices, given beside it.
 */
extern void gfxb_interp_layout(int out[6]) __attribute__((weak)); // Uniform rows: mtx, mtx2, dlt, ipk; sInterpChain;
                                                                  // the two-matrix program's entry point
extern void gfxb_interp_stats(unsigned int out[6]) __attribute__((weak));
extern void gfxb_interp_call(void *payload) __attribute__((weak));
typedef struct PairDraw {
    uint32_t run, chain, prog, at; // at: where its vertices are
    uint64_t data, regs;
    uint32_t mtx[16], mtx2[16], dlt[16], ipk[4];
} PairDraw;
static FILE *sPairsOut;
static unsigned int sRunCount;

/* As draw_data_hash, but only the vertices the draw uses: between a joined mesh draw's first and last vertex lie other
 * meshes', which may be written again before the second run. */
static uint64_t pair_data_hash(int elements) {
    uint64_t h = 0xcbf29ce484222325ULL;
    uint32_t base = (sRegs[REG_ATTRIBBUFFERS_LOC] & 0x1FFFFFFF) << 3, count = sRegs[REG_NUMVERTICES], i;
    uint32_t cfg = sRegs[REG_INDEXBUFFER_CONFIG], stride = (sRegs[REG_ATTRIBBUFFER0_OFFSET + 2] >> 16) & 0xFF;
    uint32_t off = sRegs[REG_ATTRIBBUFFER0_OFFSET];
    const uint16_t *idx = replay_phys_to_virt(base + (cfg & 0x0FFFFFFF), count * 2);
    if (!elements || !(cfg >> 31) || idx == NULL) {
        return draw_data_hash(elements);
    }
    for (i = 0; i < count; i++) {
        const void *v = replay_phys_to_virt(base + off + idx[i] * stride, stride);
        if (v == NULL) {
            return 0;
        }
        h = hash_bytes(h, v, stride);
    }
    return h;
}

static void write_pair(int elements) {
    static int sPortVs = -1;
    PairDraw d;
    int loc[6] = { -1, -1, -1, -1, 0, -1 }, k;
    unsigned int r;
    uint64_t h = 0xcbf29ce484222325ULL;
    const uint32_t *vs;
    memset(&d, 0, sizeof(d));
    for (k = 0; k < NUM_PORTS && sPortVs < 0; k++) {
        sPortVs = sPorts[k].indexReg == 0x2C0 ? k : -1;
    }
    vs = sPorts[sPortVs].mem;
    if (gfxb_interp_layout != NULL) {
        gfxb_interp_layout(loc);
    }
    d.run = sRunCount;
    d.chain = (uint32_t) loc[4];
    d.prog = sRegs[0x2BA] & 0xFFFF; // GPUREG_VSH_ENTRYPOINT
    d.at = sRegs[REG_ATTRIBBUFFER0_OFFSET];
    d.data = pair_data_hash(elements);
    for (r = 0; r < NUM_REGS; r++) {
        uint32_t v = sRegs[r];
        if (sNotState[r] || sPortOfReg[r] != 0) {
            continue;
        }
        if (r == REG_TEXUNIT_CONFIG) {
            v &= ~(1u << 16);
        }
        if (r == REG_ATTRIBBUFFERS_LOC || r == REG_ATTRIBBUFFER0_OFFSET || r == REG_INDEXBUFFER_CONFIG ||
            (r >= 0x085 && r <= 0x08A) || r == 0x095 || r == 0x09D || r == 0x11C || r == 0x11D) {
            continue; // Addresses: another run's memory is laid out otherwise (data has what is there)
        }
        h = (h ^ v ^ ((uint64_t) r << 32)) * 0x100000001b3ULL;
    }
    if ((sRegs[0x0E0] & 7) == 5) { // GPUREG_TEXENV_UPDATE_BUFFER's fog mode: GPU_FOG
        h = hash_bytes(h, sPorts[0].mem, sPorts[0].size * 4); // The fog table
    }
    for (r = 0; r < 96; r++) {
        int in = 0;
        for (k = 0; k < 4; k++) {
            uint32_t *to = k == 0 ? d.mtx : k == 1 ? d.mtx2 : k == 2 ? d.dlt : d.ipk;
            unsigned int rows = k == 3 ? 1 : 4;
            if (loc[k] >= 0 && r >= (unsigned) loc[k] && r < (unsigned) loc[k] + rows) {
                if (k != 1 || (int) d.prog == loc[5]) { // (another program's draw: the second matrix isn't read)
                    memcpy(&to[(r - (unsigned) loc[k]) * 4], &vs[r * 4], 16);
                }
                in = 1;
            }
        }
        if (!in) {
            h = hash_bytes(h, &vs[r * 4], 16);
        }
    }
    d.regs = h;
    fwrite(&d, sizeof(d), 1, sPairsOut);
}

static void write_draw(int elements) {
    unsigned int i;
    if (sPairsOut != NULL) {
        write_pair(elements);
    }
    if (sWordsOut != NULL) {
        fprintf(sWordsOut, "%u %u:", sFrame, sDrawInFrame);
        for (i = 0; i < sNumPending; i++) {
            fprintf(sWordsOut, " %08x", sPending[i]);
        }
        fprintf(sWordsOut, " | %016llx\n", (unsigned long long) draw_data_hash(elements));
    }
    if (sStateOut != NULL) {
        uint32_t head[3] = { sFrame, sDrawInFrame, 0 };
        long at = ftell(sStateOut);
        int k;
        fwrite(head, 4, 3, sStateOut);
        for (k = 0; k < sNumDirty; k++) {
            uint32_t key = sDirty[k], value;
            if (key < NUM_REGS) {
                value = sRegs[key];
                if (key == REG_TEXUNIT_CONFIG) {
                    value &= ~(1u << 16); // The texture cache clear: an action, not a setting
                }
                sDirtyReg[key] = 0;
                if (value == sShadowRegs[key]) {
                    continue;
                }
                sShadowRegs[key] = value;
            } else {
                int p = (int) (key >> 16) - 1;
                unsigned int w = key & 0xFFFF;
                value = sPorts[p].mem[w];
                sDirtyPort[p][w] = 0;
                if (value == sShadowPort[p][w]) {
                    continue;
                }
                sShadowPort[p][w] = value;
            }
            fwrite(&key, 4, 1, sStateOut);
            fwrite(&value, 4, 1, sStateOut);
            head[2]++;
        }
        fseek(sStateOut, at + 8, SEEK_SET);
        fwrite(&head[2], 4, 1, sStateOut);
        fseek(sStateOut, 0, SEEK_END);
    }
    sNumDirty = 0;
    sWordsTotal += sNumPending;
    sNumPending = 0;
    sDraws++;
    sDrawInFrame++;
}

static void pending_add(const uint32_t *w, unsigned int n) {
    if (sNumPending + n > sMaxPending) {
        sMaxPending = (sNumPending + n) * 2 + 1024;
        sPending = realloc(sPending, sMaxPending * 4);
    }
    memcpy(sPending + sNumPending, w, n * 4);
    sNumPending += n;
}

void replay_command_list(const uint32_t *words, uint32_t count) {
    sLists++;
    uint32_t i = 0;
    if (words == NULL) {
        replay_log("frame %u: a command list outside the GPU's memory", sFrame);
        return;
    }
    while (i + 2 <= count) {
        uint32_t header = words[i + 1], reg = header & 0x3FF, extra = (header >> 20) & 0xFF, k, n;
        uint32_t m = (header >> 16) & 0xF, mask = ((m & 1) ? 0xFFu : 0) | ((m & 2) ? 0xFF00u : 0) |
                                                  ((m & 4) ? 0xFF0000u : 0) | ((m & 8) ? 0xFF000000u : 0);
        int consecutive = (header >> 31) != 0;
        n = 2 + extra + (extra & 1);
        if (i + n > count) {
            replay_log("frame %u: a command runs past the end of its list", sFrame);
            n = count - i;
            extra = n - 2;
        }
        pending_add(words + i, n);
        for (k = 0; k <= extra; k++) {
            uint32_t r = consecutive ? (reg + k) & 0x3FF : reg, v = k == 0 ? words[i] : words[i + 1 + k];
            reg_write(r, mask, v);
            if ((r == REG_DRAWARRAYS || r == REG_DRAWELEMENTS) && (mask & 1)) {
                write_draw(r == REG_DRAWELEMENTS);
            }
        }
        i += n;
    }
}

void replay_gx_job(const char *what, uint32_t a, uint32_t b, uint32_t c, uint32_t d, uint32_t e, uint32_t f, uint32_t g,
                   uint32_t h) {
    sJobs++;
    sRunCount += strcmp(what, "transfer") == 0;
    if (sWordsOut != NULL) {
        fprintf(sWordsOut, "%u job %s %08x %08x %08x %08x %08x %08x %08x %08x\n", sFrame, what, a, b, c, d, e, f, g, h);
    }
}

/******** Record file ********/

static FILE *sIn;
static const char *sInName;

static void read_bytes(void *p, size_t n) {
    if (n > 0 && fread(p, 1, n, sIn) != n) {
        replay_log("%s: ends in the middle of a record", sInName);
        exit(2);
    }
}

static int read_s32(void) {
    int v;
    read_bytes(&v, 4);
    return v;
}

static void *scratch(int which, size_t bytes) {
    static void *sBuf[4];
    static size_t sSize[4];
    if (bytes > sSize[which]) {
        sSize[which] = bytes * 2;
        sBuf[which] = realloc(sBuf[which], sSize[which]);
    }
    return sBuf[which];
}

/* Textures and meshes by the file's id. */
typedef struct Thing {
    void *p;
    unsigned int *pixels; // A texture's
} Thing;
static Thing *sThings;
static unsigned int sNumThings;

static Thing *thing(unsigned int id) {
    if (id >= sNumThings) {
        unsigned int n = id * 2 + 256;
        sThings = realloc(sThings, n * sizeof(Thing));
        memset(sThings + sNumThings, 0, (n - sNumThings) * sizeof(Thing));
        sNumThings = n;
    }
    return &sThings[id];
}

static void read_state(GfxDrawState *s) {
    int i;
    read_bytes(s, sizeof(*s));
    for (i = 0; i < 2; i++) {
        unsigned int id = (unsigned int) (unsigned long) s->textures[i];
        s->textures[i] = id != 0 ? thing(id)->p : NULL;
        if (id != 0 && s->textures[i] == NULL) {
            replay_log("frame %u: a draw uses texture %u, never uploaded", sFrame, id);
        }
    }
}

static GfxTexture *read_texture(unsigned int id) {
    Thing *t = thing(id);
    GfxTexture in, *tex = t->p;
    read_bytes(&in, sizeof(in));
    if (tex == NULL) {
        tex = t->p = calloc(1, sizeof(GfxTexture));
    }
    in.backendData = tex->backendData; // A texture uploaded again keeps the backend's copy
    in.pixels = tex->pixels;
    *tex = in;
    return tex;
}

/*
 * REPLAY_MODES="load3+5:aa0,load5+20:aa2,..." (the "room" check, #761): at that replayed frame after the record's 3rd
 * level load (5th, ...) anti-aliasing
 * (aa0 off, aa1 4x, aa2 2x: PLAT_AA_*, as Settings or a test run sets it) or the 3D slider (3d1 up, 3d0 down) is
 * changed, so the backend makes its render targets again while textures fill VRAM.
 */
extern void plat_set_gpu_config(int aa);
extern void plat_3ds_set_screen_setting(int which, int on);
extern int plat_antialias(void);
static int sModeChanged;
static int sLoads, sSinceLoad = -1; // The record's level loads so far (REC_TO_VRAM 0), frames since the last one
static void modes_frame(void) {
    const char *at = getenv("REPLAY_MODES");
    while (at != NULL && *at != '\0') {
        int load = 0, frame = -1;
        char what[8] = "";
        if (sscanf(at, "load%d+%d:%7[a-z0-9]", &load, &frame, what) == 3 && load == sLoads && frame == sSinceLoad) {
            if (strncmp(what, "aa", 2) == 0) {
                plat_set_gpu_config(atoi(what + 2));
            } else {
                *(volatile float *) (0x1FF81000 + 0x80) = what[2] == '1' ? 1.0f : 0.0f; // osGet3DSliderState
                plat_3ds_set_screen_setting(2, 1);
            }
            replay_log("frame %u: mode %s", sFrame, what);
            sModeChanged = 1;
        }
        at = strchr(at, ',');
        at = at != NULL ? at + 1 : NULL;
    }
}

/* The "room" check: how many textures the game holds have no GPU copy (drawn white), at each load's end. */
static unsigned int missing_now(void) {
    unsigned int i, n = 0;
    for (i = 0; i < sNumThings; i++) {
        n += sThings[i].pixels != NULL && sThings[i].p != NULL && ((GfxTexture *) sThings[i].p)->backendData == NULL;
    }
    return n;
}
static unsigned int sWorstMissing, sPixelsChecked, sPixelsWrong;
static unsigned int sWorstShown; // The same at the end of every frame drawn: what the player would see white
extern int gfxb_texture_right(const GfxTexture *tex) __attribute__((weak)); // Weak: older backends have none

/* Every texture's GPU copy against its picture: after render targets were made again among them. */
static void pixels_check(void) {
    unsigned int i;
    for (i = 0; gfxb_texture_right != NULL && i < sNumThings; i++) {
        if (sThings[i].pixels != NULL && sThings[i].p != NULL) {
            int right = gfxb_texture_right(sThings[i].p);
            sPixelsChecked += right >= 0;
            sPixelsWrong += right == 0;
        }
    }
}
static void room_note(void) {
    unsigned int n = missing_now();
    sWorstMissing = n > sWorstMissing ? n : sWorstMissing;
    replay_log("load %d (frame %u): %u textures failed so far, %u missing, linear free %u KB, VRAM free %u KB", sLoads,
               sFrame, gPlatCounters[PLAT_COUNTER_TEXTURE_FAILED], n, linearSpaceFree() / 1024, vramSpaceFree() / 1024);
}

int main(int argc, char **argv) {
    RecHeader h;
    int i, frames = -1, keptFrames = 0, op;
    const char *wordsPath = NULL, *statePath = NULL;
    for (i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--words") == 0 && i + 1 < argc) {
            wordsPath = argv[++i];
        } else if (strcmp(argv[i], "--state") == 0 && i + 1 < argc) {
            statePath = argv[++i];
        } else if (strcmp(argv[i], "--frames") == 0 && i + 1 < argc) {
            frames = atoi(argv[++i]);
        } else if (sInName == NULL && argv[i][0] != '-') {
            sInName = argv[i];
        } else {
            fprintf(stderr, "usage: c3d_replay RECORD [--words FILE] [--state FILE] [--frames N]\n");
            return 2;
        }
    }
    if (sInName == NULL || (sIn = fopen(sInName, "rb")) == NULL) {
        fprintf(stderr, "c3d_replay: can't read %s\n", sInName != NULL ? sInName : "(no record file)");
        return 2;
    }
    read_bytes(&h, sizeof(h));
    if (h.magic != REC_MAGIC || h.version != REC_VERSION || h.sizeofVertex != sizeof(GfxVertex) ||
        h.sizeofDrawState != sizeof(GfxDrawState) || h.sizeofTexture != sizeof(GfxTexture) ||
        h.sizeofModelVertex != sizeof(GfxModelVertex) || h.sizeofModelParams != sizeof(GfxModelParams) ||
        h.sizeofMeshPart != sizeof(GfxMeshPart) || h.sizeofPointer != sizeof(void *)) {
        fprintf(stderr, "c3d_replay: %s was recorded with other structs (version %u; vertex %u/%u, state %u/%u, "
                "texture %u/%u, model vertex %u/%u, params %u/%u, part %u/%u): record it again with this build\n",
                sInName, h.version, h.sizeofVertex, (unsigned) sizeof(GfxVertex), h.sizeofDrawState,
                (unsigned) sizeof(GfxDrawState), h.sizeofTexture, (unsigned) sizeof(GfxTexture), h.sizeofModelVertex,
                (unsigned) sizeof(GfxModelVertex), h.sizeofModelParams, (unsigned) sizeof(GfxModelParams),
                h.sizeofMeshPart, (unsigned) sizeof(GfxMeshPart));
        return 4;
    }
    if (wordsPath != NULL && (sWordsOut = fopen(wordsPath, "w")) == NULL) {
        fprintf(stderr, "c3d_replay: can't write %s\n", wordsPath);
        return 2;
    }
    if (statePath != NULL && (sStateOut = fopen(statePath, "wb")) == NULL) {
        fprintf(stderr, "c3d_replay: can't write %s\n", statePath);
        return 2;
    }
    setenv("DKR_NO_GPU_TEST", "1", 0); // Its frames wait on the GPU's results
    // The 3DS's shared system pages, which libctru's inline functions read at fixed addresses (osGet3DSliderState:
    // the 3D slider is down, so no 3D).
    if (mmap((void *) 0x1FF80000, 0x2000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1,
             0) != (void *) 0x1FF80000) {
        fprintf(stderr, "c3d_replay: can't map the 3DS's shared pages at 0x1FF80000\n");
        return 2;
    }
    model_init();
    replay_memory_init();
    if (getenv("REPLAY_PAIRS") != NULL && (sPairsOut = fopen(getenv("REPLAY_PAIRS"), "wb")) == NULL) {
        fprintf(stderr, "c3d_replay: can't write %s\n", getenv("REPLAY_PAIRS"));
        return 2;
    }
    {
        const char *walk = getenv("REPLAY_WALK");
        sWalk = walk != NULL && atoi(walk) != 0 && gfxb_walk_frame_start != NULL && gfxb_walk_draw_indexed != NULL;
        if (walk != NULL && atoi(walk) != 0 && !sWalk) {
            printf("walk_none 1 ");
        }
    }

    sKindWords = getenv("REPLAY_KIND_WORDS") != NULL && atoi(getenv("REPLAY_KIND_WORDS")) != 0;
    sGsProbe = getenv("REPLAY_GS_PROBE") != NULL ? atoi(getenv("REPLAY_GS_PROBE")) : 0;
    while ((op = fgetc(sIn)) != EOF) {
        GfxDrawState state;
        GfxModelParams params;
        int n, m;
        unsigned int kindAt = gpuCmdBufOffset, kindTris = 0;
        switch (op) {
            case REC_INIT:
                replay_home_init();
                gfxb_init();
                break;
            case REC_START_FRAME:
                if (frames >= 0 && keptFrames >= frames) {
                    goto done;
                }
                sFrame = (unsigned int) read_s32();
                sDrawInFrame = 0;
                sSinceLoad += sLoads > 0;
                modes_frame();
                replay_home_frame_start();
                gfxb_start_frame();
                if (sModeChanged) {
                    pixels_check();
                    sModeChanged = 0;
                }
                if (sWalk) {
                    gfxb_walk_frame_start();
                }
                break;
            case REC_END_FRAME:
                replay_home_frame_mid();
                gfxb_end_frame();
                if ((n = (int) missing_now()) > 0) {
                    replay_log("frame %u (load %d+%d): drawn with %d textures missing", sFrame, sLoads, sSinceLoad, n);
                    sWorstShown = (unsigned) n > sWorstShown ? (unsigned) n : sWorstShown;
                }
                replay_home_frame_end();
                keptFrames++;
                break;
            case REC_CLEAR_COLOR: {
                short rect[4];
                unsigned char rgba[4];
                read_bytes(rect, 8);
                read_bytes(rgba, 4);
                gfxb_clear_color(rect, rgba[0], rgba[1], rgba[2], rgba[3]);
                break;
            }
            case REC_CLEAR_DEPTH: {
                short rect[4];
                read_bytes(rect, 8);
                gfxb_clear_depth(rect);
                break;
            }
            case REC_DRAW_TRIANGLES: {
                GfxVertex *v;
                read_state(&state);
                n = read_s32();
                v = scratch(0, sizeof(GfxVertex) * 3 * (size_t) n);
                read_bytes(v, sizeof(GfxVertex) * 3 * (size_t) n);
                gfxb_draw_triangles(&state, v, n);
                break;
            }
            case REC_DRAW_INDEXED: {
                GfxVertex *v;
                unsigned short *idx;
                read_state(&state);
                n = read_s32();
                v = scratch(0, sizeof(GfxVertex) * (size_t) n);
                read_bytes(v, sizeof(GfxVertex) * (size_t) n);
                m = read_s32();
                idx = scratch(1, 6 * (size_t) m);
                read_bytes(idx, 6 * (size_t) m);
                if (!sWalk || !gfxb_walk_draw_indexed(&state, v, n, idx, m)) {
                    gfxb_draw_indexed(&state, v, n, idx, m);
                }
                if (sGsProbe > 0 && n > 0 && state.textures[0] != NULL && state.textures[1] == NULL &&
                    ++sGsProbeCount % sGsProbe == 0) {
                    gs_probe(&state, v);
                }
                break;
            }
            case REC_DRAW_MODEL: {
                GfxModelVertex *v;
                unsigned short *idx;
                read_state(&state);
                read_bytes(&params, sizeof(params));
                n = read_s32();
                v = scratch(0, sizeof(GfxModelVertex) * (size_t) n);
                read_bytes(v, sizeof(GfxModelVertex) * (size_t) n);
                m = read_s32();
                idx = scratch(1, 6 * (size_t) m);
                read_bytes(idx, 6 * (size_t) m);
                gfxb_draw_model(&state, &params, v, n, idx, m);
                kindTris = (unsigned int) m;
                break;
            }
            case REC_DRAW_MESHES: {
                GfxMeshPart *parts;
                int k, kept = 0;
                read_state(&state);
                read_bytes(&params, sizeof(params));
                n = read_s32();
                parts = scratch(0, sizeof(GfxMeshPart) * (size_t) (n > 0 ? n : 1));
                read_bytes(parts, sizeof(GfxMeshPart) * (size_t) n);
                for (k = 0; k < n; k++) {
                    unsigned int id = (unsigned int) (unsigned long) parts[k].mesh;
                    parts[kept] = parts[k];
                    parts[kept].mesh = id != 0 ? thing(id)->p : NULL;
                    kept += parts[kept].mesh != NULL; // A mesh the 3DS backend had no room for is left out
                }
                if (kept > 0) {
                    gfxb_draw_meshes(&state, &params, parts, kept);
                }
                for (k = 0; k < kept; k++) {
                    kindTris += (unsigned int) parts[k].numTriangles;
                }
                break;
            }
            case REC_MESH_CREATE: {
                unsigned int id = (unsigned int) read_s32();
                GfxModelVertex *v;
                unsigned short *idx;
                n = read_s32();
                v = scratch(0, sizeof(GfxModelVertex) * (size_t) n);
                read_bytes(v, sizeof(GfxModelVertex) * (size_t) n);
                m = read_s32();
                idx = scratch(1, 2 * (size_t) m);
                read_bytes(idx, 2 * (size_t) m);
                if (id != 0) {
                    thing(id)->p = gfxb_mesh_create(v, n, idx, m);
                    if (thing(id)->p == NULL) {
                        replay_log("frame %u: no room for mesh %u", sFrame, id);
                    }
                }
                break;
            }
            case REC_MESH_FREE: {
                Thing *t = thing((unsigned int) read_s32());
                if (t->p != NULL) {
                    gfxb_mesh_free(t->p);
                    t->p = NULL;
                }
                break;
            }
            case REC_TEXTURE_UPLOAD: {
                unsigned int id = (unsigned int) read_s32();
                GfxTexture *tex = read_texture(id);
                unsigned int *old = thing(id)->pixels, *px = malloc(4 * (size_t) tex->width * tex->height + 4);
                read_bytes(px, 4 * (size_t) tex->width * tex->height);
                tex->pixels = thing(id)->pixels = px;
                gfxb_texture_upload(tex);
                free(old);
                break;
            }
            case REC_TEXTURE_FREE: {
                Thing *t = thing((unsigned int) read_s32());
                if (t->p != NULL) {
                    gfxb_texture_free(t->p);
                    free(t->p);
                    free(t->pixels);
                    t->p = NULL;
                    t->pixels = NULL;
                }
                break;
            }
            case REC_TEXTURE_SHARE: {
                unsigned int id = (unsigned int) read_s32();
                GfxTexture *dst = read_texture(id);
                Thing *src = thing((unsigned int) read_s32());
                if (src->p != NULL) {
                    dst->pixels = ((GfxTexture *) src->p)->pixels;
                    gfxb_texture_share(dst, src->p);
                } else {
                    replay_log("frame %u: texture %u shares one never uploaded", sFrame, id);
                }
                break;
            }
            case REC_GPU_KIND:
                sKindNow = read_s32();
                gfxb_gpu_kind(sKindNow);
                break;
            case REC_GPU_KINDS_FRAME:
                gfxb_gpu_kinds_frame(read_s32());
                break;
            case REC_GPU_TRANSFORM:
                gfxb_gpu_transform();
                break;
#ifdef GFX_HAS_WATER2
            case REC_WATER2: {
                // Shader water: the payload made again as the walk queued it (GfxWater2Draw, vertices, indices)
                GfxWater2Draw head;
                GfxWater2Draw *d;
                read_state(&head.state);
                read_bytes((char *) &head + sizeof(GfxDrawState), sizeof(GfxWater2Draw) - sizeof(GfxDrawState));
                d = scratch(0, sizeof(GfxWater2Draw) + sizeof(GfxWater2Vertex) * (size_t) head.numVerts +
                                   6 * (size_t) head.numTriangles + 4);
                *d = head;
                read_bytes(d + 1, sizeof(GfxWater2Vertex) * (size_t) head.numVerts);
                read_bytes((GfxWater2Vertex *) (d + 1) + head.numVerts, 6 * (size_t) head.numTriangles);
                if (gfxb_draw_water2_call != NULL) {
                    gfxb_draw_water2_call(d);
                }
                break;
            }
#endif
#ifdef GFX_BIG_SUN
            case REC_GX_BIG: {
                // The two big upgrades: the marker call before a pass's draws (which are ordinary draws)
                int which;
                read_bytes(&which, sizeof(which));
                if (gfxb_gx_big_call != NULL) {
                    gfxb_gx_big_call(&which);
                }
                break;
            }
#endif
            case REC_INTERP: {
                GfxInterpCall call;
                read_bytes(&call, sizeof(call));
                if (gfxb_interp_call != NULL) {
                    gfxb_interp_call(&call);
                }
                break;
            }
            case REC_TO_VRAM:
                if (read_s32() == 0) {
                    gfxb_textures_to_vram_now();
                    sLoads++;
                    sSinceLoad = -1;
                    room_note();
                } else if (gfxb_textures_to_vram_early != NULL) {
                    gfxb_textures_to_vram_early();
                }
                break;
            case REC_KART: {
                // P84 s7 #2: a kit kart's draws in one call (gfxb_draw_kart)
                GfxKartHead *head = scratch(0, sizeof(GfxKartHead) + sizeof(GfxKartDraw) * GFX_KART_MAX_DRAWS);
                GfxKartDraw *d = (GfxKartDraw *) (head + 1);
                int k, kept = 0;
                read_bytes(head, sizeof(*head));
                if (head->numDraws < 0 || head->numDraws > GFX_KART_MAX_DRAWS) {
                    replay_log("frame %u: a kart call with %d draws", sFrame, head->numDraws);
                    return 2;
                }
                for (k = 0; k < head->numDraws; k++) {
                    unsigned int id;
                    read_state(&d[kept].state);
                    read_bytes(&d[kept].params, sizeof(d[kept].params));
                    read_bytes(&d[kept].part, sizeof(d[kept].part));
                    id = (unsigned int) (unsigned long) d[kept].part.mesh;
                    d[kept].part.mesh = id != 0 ? thing(id)->p : NULL;
                    kindTris += (unsigned int) d[kept].part.numTriangles;
                    kept += d[kept].part.mesh != NULL; // A mesh the 3DS backend had no room for is left out
                }
                head->numDraws = kept;
                replay_kart(head);
                break;
            }
            default:
                replay_log("%s: unknown record %d", sInName, op);
                return 2;
        }
        if (sKindWords && (op == REC_DRAW_TRIANGLES || op == REC_DRAW_INDEXED || op == REC_DRAW_MODEL ||
                           op == REC_DRAW_MESHES || op == REC_KART || op == REC_WATER2 || op == REC_CLEAR_COLOR ||
                           op == REC_CLEAR_DEPTH)) {
            int k = sKindNow & 15;
            sKindCalls[k]++;
            sKindWordsN[k] += gpuCmdBufOffset >= kindAt ? gpuCmdBufOffset - kindAt : 0;
            if (gpuCmdBufOffset > kindAt) {
                kw_scan(k, kindAt, gpuCmdBufOffset);
            }
            sKindTris[k] += kindTris;
        }
    }
done:
    if (sWalk && gfxb_walk_stats != NULL) {
        unsigned int drawn, checked, differ;
        gfxb_walk_stats(&drawn, &checked, &differ);
        printf("walk_drawn %u walk_checked %u walk_differ %u ", drawn, checked, differ);
    }
    if (gfxb_raw_stats != NULL) {
        unsigned int draws, hits, checked, differ;
        gfxb_raw_stats(&draws, &hits, &checked, &differ);
        printf("raw_draws %u raw_hits %u raw_checked %u raw_differ %u ", draws, hits, checked, differ);
    }
    if (gfxb_raw_group_stats != NULL) {
        unsigned int deltas, words, checked, wrong;
        gfxb_raw_group_stats(&deltas, &words, &checked, &wrong);
        printf("group_draws %u group_words %u group_checked %u group_wrong %u ", deltas, words, checked, wrong);
    }
    if (gfxb_kart_chunk_stats != NULL) {
        unsigned int k[7];
        gfxb_kart_chunk_stats(k);
        if (gfxb_kart_chunk_log != NULL && k[1] + k[2] + k[3] != 0) {
            gfxb_kart_chunk_log(); // (its log line, before the counts line)
        }
        if (gfxb_frame_cuts_line != NULL) {
            // Build 11: a race's line as autorun_cores.txt gets it (the kart chunks' part; its "compared nothing"
            // report goes to plat_check_report as in a race)
            static char line[2048];
            if (gfxb_frame_cuts_line(1, line, sizeof(line)) > 0) {
                plat_log("race line:%s", line);
            }
        }
        printf("kc_hits %u kc_kept %u kc_live %u kc_declined %u kc_checked %u kc_wrong %u kc_words %u ", k[0], k[1],
               k[2], k[3], k[4], k[5], k[6]);
    }
    {
        void replay_away_line(void); // stubs_plat.c: the "home" check
        replay_away_line();
        replay_home_line();
        replay_screens_line();
    }
    if (gfxb_load_vram_stats != NULL) {
        unsigned int v[5];
        gfxb_load_vram_stats(v);
        printf("lv_copies %u lv_jobs %u lv_early %u lv_checked %u lv_wrong %u ", v[0], v[1], v[2], v[3], v[4]);
        if (gfxb_load_stage_peak != NULL) {
            printf("lv_stage_peak_kb %u ", gfxb_load_stage_peak() / 1024);
        }
        if (gfxb_load_stages_held != NULL) {
            printf("lv_stages_held %u ", gfxb_load_stages_held());
        }
    }
    if (gfxb_interp_stats != NULL) {
        unsigned int v[6];
        gfxb_interp_stats(v);
        printf("in_two %u in_one %u in_rows_max %u in_checked %u in_wrong %u ", v[0], v[1], v[2], v[3], v[4]);
    }
    printf("tex_checked %u tex_wrong %u ", sPixelsChecked, sPixelsWrong);
    printf("tex_failed %u tex_missing %u tex_missing_worst %u tex_missing_shown %u linear_low_kb %u aa_end %d ",
           gPlatCounters[PLAT_COUNTER_TEXTURE_FAILED], missing_now(), sWorstMissing, sWorstShown,
           replay_linear_low() / 1024, plat_antialias());
    if (sKindWords) {
        for (i = 0; i < 16; i++) {
            if (sKindCalls[i] != 0) {
                printf("kind_%d_calls %llu kind_%d_words %llu kind_%d_tris %llu kind_%d_draws %llu kind_%d_set %llu "
                       "kind_%d_unif %llu kind_%d_prog %llu kind_%d_draw %llu kind_%d_vbuf %llu ", i, sKindCalls[i], i,
                       sKindWordsN[i], i, sKindTris[i], i, sKindDraws[i], i, sKindCat[i][KW_SET], i, sKindCat[i][KW_UNIF],
                       i, sKindCat[i][KW_PROG], i, sKindCat[i][KW_DRAW], i, sKindCat[i][KW_VBUF]);
            }
        }
    }
    printf("frames %d draws %llu words %llu words/draw %.2f jobs %llu lists %llu\n", keptFrames, sDraws, sWordsTotal,
           sDraws ? (double) sWordsTotal / (double) sDraws : 0.0, sJobs, sLists);
    if (sWordsOut != NULL) {
        fclose(sWordsOut);
    }
    if (sStateOut != NULL) {
        fclose(sStateOut);
    }
    if (sPairsOut != NULL) {
        fclose(sPairsOut);
    }
    return 0;
}
