/*
 * Raw GPU register words (roadmap P55 S3 / P60 F, DKR_RAW_REGS, on by default on both consoles). Included by
 * gfx_c3d.c after write_settings_twice; the few hooks it needs in gfx_c3d.c are marked "DKR_RAW_REGS".
 *
 * Through citro3d a draw costs the renderer core the setters (C3D_AlphaBlend, C3D_TexBind, C3D_SetTexEnv...), then
 * C3Di_UpdateContext encoding every group they marked and scanning all 2 x 96 float uniforms, 2 x 4 integer ones and
 * the light settings for changes, then C3D_DrawElements writing the draw command by command. The F-Zero X 3DS port
 * cut its per-draw cost from 10.9 to 0.7 us by writing the PICA200's register words itself.
 *
 * Here a draw's settings (blending, alpha test, depth, culling, depth map, scissor, both texture units, the combiner
 * stages and buffer, the fog mode and colour) become one block of register words the first time a draw state is
 * seen. The block is made by citro3d itself: with every group marked (forget_gpu_state, then set_all_state), the
 * words C3Di_UpdateContext writes are the block, so the encoding is citro3d's, word for word: the same words the
 * every-setting path (DKR_STATE_CACHE=0) writes. Later draws with the same state copy the block into the command list
 * (twice where drain_before_draw wants the settings written twice), the vertex shader's uniforms are written as words
 * (only the changed ones, as before), and the draw itself is a copy of C3D_DrawElements's 15 commands with the index
 * buffer and count filled in. citro3d is still used for everything else (targets, vertex formats, the frame), and its
 * pending groups are written before a raw draw whenever any are marked.
 *
 * A block is only valid while what it was made from holds. Its textures: a block keeps, for each unit, the citro3d
 * texture it bound and that texture's six words C3Di_SetTex writes from (address, format, size, filter and wrap,
 * border, mipmap levels) and its coordinate scales, and is only reused while they are all the same (an upload, a
 * move to VRAM or back, a share or a free changes them; raw_tex_same); otherwise it is made again. And the frame's
 * settings that set_all_state reads besides the draw state (wide screen, the 3D width, render scale, colour boost,
 * mipmaps, the camera's near plane): raw_frame_start compares them and empties the cache when one changed; a switch
 * change empties it too. The fog table is not in a block: it is
 * written by itself when a fogged draw needs another one. The colour fill's clamped scissor and the alpha diagnostic
 * stay on the citro3d path, and so do frames in 3D unless DKR_RAW_STEREO=1 (P62 R3D, the New 3DS default since its
 * 3D bench #666): then each eye's draw is raw too (draw_prims_stereo: both eyes share one draw state, so the first
 * eye writes the block and the second only the draw words, as citro3d does with its groups clean). Stereo frames made once
 * (DKR_STEREO_ONCE) stay on citro3d unless DKR_RAW_ONCE=1 (G5g, Old 3DS 3D at 30 fps; the Old 3DS default since build
 * 11, Bench 35 run 110): the frame's words are then raw as in 2D and the GPU runs them for each eye. The second run starts from the
 * settings the first ended on, so the frame must write everything a draw reads before that draw: the first draw
 * writes its block, the fog table and the uniforms it uses (raw_frame_start forgets them, before the frame's first
 * clear too), and citro3d's groups are all marked (C3D_ONCE_FLAGS). The backend replay's "once" check compares the
 * registers at every draw of both runs with the citro3d frame made once.
 *
 * The raw functions are out of line and not in .text.hot, so the default path's per-draw code (the Old 3DS hot-code
 * budget, port/tools/hot_size.py) only gains the tests that call them; if the bench keeps raw words, they move into
 * the hot set in place of the citro3d calls they replace.
 *
 * DKR_RAW_REGS_CHECK=1 (not in release builds): every draw that reuses a block also makes it again through citro3d,
 * compares the two by the registers they set (the fog colour only when fog is on), logs any difference and throws
 * the second copy away. A difference means a block was used after something it depends on changed.
 * DKR_RAW_REGS_CHECK=2 breaks the cache on purpose (rule K6): the textures are left out of the key (raw_key) and not
 * compared on reuse (raw_tex_same), so draws that differ only in their textures share a block, which the check must
 * report ("raw GPU words" wrong, the log's "... N differ" above 0). The picture is wrong in that race.
 */

#define RAW_BLOCKS 512         // Draw states kept
#define RAW_BUCKETS 256        // Hash chains (a power of two)
#define RAW_POOL_WORDS (RAW_BLOCKS * 176) // Their words
#define RAW_MAX_WORDS 320      // The most one block may have (a full set is ~120-170)
#define RAW_KEY_WORDS 15       // A GfxDrawState is 60 bytes; byte 37 is padding (masked off)
#define RAW_LUT_UNKNOWN 0x7FFF

_Static_assert(sizeof(GfxDrawState) == RAW_KEY_WORDS * 4 && offsetof(GfxDrawState, fogEnabled) == 36 &&
                   offsetof(GfxDrawState, fogMul) == 38,
               "the raw block key is the draw state's words, padding byte 37 masked");

typedef struct RawBlock {
    u32 key[RAW_KEY_WORDS];
    u32 pool;  // First word in sRawPool
    u16 words; // Its length
    s16 next;  // Next in the hash chain, -1 for none
    u8 depthOnly;
    u8 fogPixel; // The fog table is used (written separately, raw_fog_lut)
    float su0, sv0, su1, sv1; // bind_texture's texture coordinate scales
    const C3D_Tex *tex[2];    // The textures bound (the white one for none)
    u32 texWords[2][6];       // Their words C3Di_SetTex reads, when the block was made
    u16 gid[12];              // P84 A (DKR_RAW_GROUPS): each settings group's run (RAW_GROUP_NONE: none), see below
    u8 grouped;               // The block was made group by group (its gid are valid)
    u8 primStages;            // DKR_KC_PRIM: the combiner stages whose constant colour is the kart's (bit per stage)
    u8 primA[6];              // and those constants' alpha
} RawBlock;
_Static_assert(offsetof(C3D_Tex, lodParam) == 20, "C3D_Tex's first six words are what C3Di_SetTex reads");

static RawBlock *sRawBlocks;
static u32 *sRawPool;
static s16 sRawHeads[RAW_BUCKETS];
static int sRawUsed;          // Blocks made
static u32 sRawPoolUsed;      // Words used
static int sRawCapturing;     // set_all_state is making a block (or the check's copy): no raw path inside it
static int sRawNoRoom;        // Allocation failed: raw stays off
static int sRawCheck;         // DKR_RAW_REGS_CHECK (2: broken on purpose, K6)
static int sRawStereo;        // DKR_RAW_STEREO: raw words in 3D too
static const u32 *sRawAgain;  // The settings words just written, for raw_again (a block, or a block too big to keep)
static u32 sRawAgainWords;    // Their count, 0 when the draw's settings went through citro3d
static u32 sRawDrawWords[30]; // C3D_DrawElements's commands for triangles (raw_draw_elements fills two in)

static struct {
    float scale3D, near;
    int wide, renderScale, scaleX, boost, mipUsed, mipShown, stereo;
    C3D_RenderTarget *target;
} sRawSig;

static struct {
    unsigned int draws, hits, made, uncached, declined, emitted, words, flushes, lut, unifs, checked,
        differ, stale;
} sRawStats;
static unsigned int sRawLogFrame;

/* The citro3d texture a unit binds for a draw (as bind_texture), with its coordinate scales. */
static inline const C3D_Tex *raw_bound(const GfxTexture *tex, float *scaleU, float *scaleV) {
    const C3DTexture *t = tex != NULL ? (const C3DTexture *) tex->backendData : NULL;
    if (t == NULL) {
        *scaleU = 1.0f;
        *scaleV = 1.0f;
        return &sWhiteTex;
    }
    *scaleU = t->scaleU;
    *scaleV = t->scaleV;
    return &t->tex;
}

/* Whether a block's textures are still what it was made with: the same citro3d textures, words and scales. */
static inline int raw_tex_same(const RawBlock *b, const GfxDrawState *state) {
    int u;
    for (u = 0; u < 2; u++) {
        float su, sv;
        const C3D_Tex *t = raw_bound(state->textures[u], &su, &sv);
        if (t != b->tex[u] || !same_words(t, b->texWords[u], 6) || su != (u ? b->su1 : b->su0) ||
            sv != (u ? b->sv1 : b->sv0)) {
            return 0;
        }
    }
    return 1;
}

/*
 * P84 A (DKR_RAW_GROUPS, default 0 until the Old 3DS bench): a block is written whole whenever a draw's state differs
 * from the last draw's, ~102 words, though most such draws (a kart's parts, sprites) differ only in a texture: ~10-20
 * of them. The Old 3DS has no second-level cache, so each 32-byte line written to the command list (and read from the
 * block pool) is a trip to main memory; with the uniforms and the draw words that was ~160 words a draw (backend
 * replay, Old 3DS bench tracks: 167.7), "state" 1.2 of the 5.1 ms of model/mesh draws on a Whale Bay frame.
 *
 * With groups on, raw_make writes the block's settings group by group, in citro3d's own order (C3Di_UpdateContext:
 * scissor, effect, each texture unit with the unit enables and cache clear after it, the combiner buffer and fog
 * colour, the six combiner stages), and keeps each group's run once in a group pool (the same words get the same id,
 * whichever blocks have them). The GPU then gets only the groups whose id differs from the one it last got, as the
 * citro3d state cache (P4) wrote only changed groups before raw words; when a texture unit is written, the effect
 * group is written before it too (the Crescent Island hang, 2026-10-22: texture words right after a draw). Every
 * draw that must have all its settings (forget_gpu_state: the frame's first draw, a draw written twice, anything after
 * citro3d wrote settings) gets the whole block as before, and raw_again repeats the whole block. Not for a New 3DS:
 * every draw is written whole and twice there (DKR_REWRITE 2), and a block made by groups has the texture unit enables
 * once per unit, so groups only add words (backend replay: 235.5 -> 247.5 a draw), and the switch is ignored there.
 * Old 3DS replay (bench tracks, 590 frames): 167.7 -> 135.9 words a draw, 60% of draws by groups, the registers at
 * every one of 83,943 draws the same as with whole blocks; the check 50,351 checked 0 wrong, broken 41 wrong.
 *
 * DKR_RAW_GROUPS_CHECK=1 (not in release builds): a register file of what the raw words have set (sRawGpu) is kept
 * from each whole block and each group run written; after a draw's groups, every register the whole block sets must
 * hold the block's value there. A difference is logged and counted ("raw settings groups" in the checks). =2 breaks
 * it on purpose (rule K6): a change of the first combiner stage alone is not written, which the check must report.
 */
#define RAW_GROUP_KINDS 12
#define RAW_GROUP_NONE 0xFFFFu
#define RAW_GROUPS_MAX 2048
#define RAW_GPOOL_WORDS 32768
enum { RG_SCISSOR, RG_EFFECT, RG_TEX0, RG_TEX1, RG_TEX2, RG_TEXENVBUF, RG_TEXENV0 };
static const u32 sRawGroupFlags[RAW_GROUP_KINDS] = {
    1u << 7, 1u << 4, 1u << 23, 1u << 24, 1u << 25, 1u << 9, 1u << 26, 1u << 27, 1u << 28, 1u << 29, 1u << 30, 1u << 31,
};
typedef struct RawGroup {
    u32 pool;  // First word in sRawGPool
    u16 words;
    s16 next;  // Next in its hash chain
    u32 hash;
} RawGroup;
static int sRawGroups;        // DKR_RAW_GROUPS
static int sRawGroupsCheck;   // DKR_RAW_GROUPS_CHECK
static RawGroup *sRawGroupTab;
static u32 *sRawGPool;
static s16 sRawGHeads[RAW_BUCKETS];
static int sRawGUsed;
static u32 sRawGPoolUsed;
static u16 sRawGLast[RAW_GROUP_KINDS]; // The group runs the GPU last got (valid while sRawLast != NULL)
static struct {
    unsigned int deltas, groupsWritten, groupsSkipped, words, checked, wrong;
} sRawGStats;

#ifndef PORT_RELEASE
static void raw_gpu_whole(const u32 *w, u32 n);
/* DKR_RAW_GROUPS_CHECK: the registers the raw words have set, as the GPU has them. */
static u32 sRawGpu[0x400];
static u8 sRawGpuSet[0x400];
#endif
static void raw_emit_groups(const RawBlock *b);

static void __attribute__((noinline, cold)) raw_groups_flush(void) {
    int i;
    for (i = 0; i < RAW_BUCKETS; i++) {
        sRawGHeads[i] = -1;
    }
    sRawGUsed = 0;
    sRawGPoolUsed = 0;
    sKcEpoch++; // P84 s7 #2: kept kart words name group runs
}

static void raw_flush(void) {
    int i;
    for (i = 0; i < RAW_BUCKETS; i++) {
        sRawHeads[i] = -1;
    }
    sRawUsed = 0;
    sRawPoolUsed = 0;
    sRawLast = NULL;
    sRawStats.flushes++;
    raw_groups_flush(); // (blocks hold group ids)
}

/* The id of a group run (kept in the group pool if it is new); RAW_GROUP_NONE when there is no room. */
static u16 raw_group_id(const u32 *w, u32 n) {
    u32 h = n * 0x9E3779B1u, i;
    int g;
    for (i = 0; i < n; i++) {
        h = (h ^ w[i]) * 0x9E3779B1u;
    }
    for (g = sRawGHeads[h & (RAW_BUCKETS - 1)]; g >= 0; g = sRawGroupTab[g].next) {
        const RawGroup *r = &sRawGroupTab[g];
        if (r->hash == h && r->words == n && same_words(sRawGPool + r->pool, w, n)) {
            return (u16) g;
        }
    }
    if (sRawGUsed == RAW_GROUPS_MAX || sRawGPoolUsed + n > RAW_GPOOL_WORDS) {
        return RAW_GROUP_NONE;
    }
    g = sRawGUsed++;
    sRawGroupTab[g].pool = sRawGPoolUsed;
    sRawGroupTab[g].words = (u16) n;
    sRawGroupTab[g].hash = h;
    sRawGroupTab[g].next = sRawGHeads[h & (RAW_BUCKETS - 1)];
    sRawGHeads[h & (RAW_BUCKETS - 1)] = (s16) g;
    memcpy(sRawGPool + sRawGPoolUsed, w, n * 4);
    sRawGPoolUsed += n;
    return (u16) g;
}

static void PLAT_COLD raw_build_draw_words(void) {
    static const struct {
        u16 reg;
        u8 mask;
        u32 value;
    } sCmds[15] = {
        { GPUREG_PRIMITIVE_CONFIG, 2, GPU_GEOMETRY_PRIM }, { GPUREG_RESTART_PRIMITIVE, 0xF, 1 },
        { GPUREG_INDEXBUFFER_CONFIG, 0xF, 0 }, { GPUREG_NUMVERTICES, 0xF, 0 }, { GPUREG_VERTEX_OFFSET, 0xF, 0 },
        { GPUREG_GEOSTAGE_CONFIG, 2, 0x100 }, { GPUREG_GEOSTAGE_CONFIG2, 2, 0x100 }, { GPUREG_START_DRAW_FUNC0, 1, 0 },
        { GPUREG_DRAWELEMENTS, 0xF, 1 }, { GPUREG_START_DRAW_FUNC0, 1, 1 }, { GPUREG_GEOSTAGE_CONFIG, 2, 0 },
        { GPUREG_GEOSTAGE_CONFIG2, 2, 0 }, { GPUREG_VTX_FUNC, 0xF, 1 }, { GPUREG_PRIMITIVE_CONFIG, 8, 0 },
        { GPUREG_PRIMITIVE_CONFIG, 8, 0 },
    };
    int i;
    for (i = 0; i < 15; i++) {
        sRawDrawWords[i * 2] = sCmds[i].value;
        sRawDrawWords[i * 2 + 1] = GPUCMD_HEADER(0, sCmds[i].mask, sCmds[i].reg);
    }
}

/* Read with the other switches (read_switches): whether raw words are wanted, and the check. */
static void PLAT_COLD raw_read_switches(void) {
    // On by default on an Old 3DS (bench run 50 on 62ac36e: renderer core -4.3 ms on every track; with the karts'
    // vertex maths on the GPU, DKR_NATIVE_GPU 1, game core -4.3 ms and renderer core -3.6 ms) and, since New 3DS run 33
    // (#607: renderer core -2.2 ms on every track, GPU unchanged; P62 R), on a New 3DS too. In stereo 3D see
    // sRawStereo.
    sRawWanted = plat_switch("DKR_RAW_REGS", 1) != 0;
#ifndef PORT_RELEASE
    sRawCheck = plat_switch("DKR_RAW_REGS_CHECK", 0);
#endif
    // P62 R3D: New 3DS default since its 3D bench (run 34, #666: renderer core -0.05..-0.3 ms, GPU -0.1..-0.3 ms
    // against the third buffer row on all four tracks; check 0 wrong of 299,612, K6 caught 212,404). Not benched on an
    // Old 3DS.
    sRawStereo = plat_switch("DKR_RAW_STEREO", !plat_old_3ds()) != 0;
    // G5g; DKR_STEREO_FAST is its default. 2 (rule K6, the replay's "once" check): nothing forgotten at a frame's start
    // (Old 3DS default since build 11, see read_switches)
    sRawOnce = plat_switch("DKR_RAW_ONCE", plat_switch("DKR_STEREO_FAST", plat_old_3ds()) != 0);
    // P84 A: settings written group by group (default 0 until the Old 3DS bench decides)
    sRawGroups = plat_switch("DKR_RAW_GROUPS", 0) != 0 && plat_old_3ds();
#ifndef PORT_RELEASE
    sRawGroupsCheck = plat_switch("DKR_RAW_GROUPS_CHECK", 0);
    if (sRawGroupsCheck && plat_old_3ds()) {
        sRawGroups = 1; // (the check turns the groups on itself)
        memset(sRawGpuSet, 0, sizeof(sRawGpuSet));
    }
#endif
    if (sRawGroups && sRawGroupTab == NULL) {
        sRawGroupTab = malloc(sizeof(RawGroup) * RAW_GROUPS_MAX);
        sRawGPool = malloc(sizeof(u32) * RAW_GPOOL_WORDS);
        if (sRawGroupTab == NULL || sRawGPool == NULL) {
            free(sRawGroupTab);
            free(sRawGPool);
            sRawGroupTab = NULL;
            sRawGPool = NULL;
            plat_log("raw settings groups: no memory for the group pool, left off");
        }
    }
    if (sRawGroupTab == NULL) {
        sRawGroups = 0;
    }
    if (sRawWanted && sRawBlocks == NULL && !sRawNoRoom) {
        sRawBlocks = malloc(sizeof(RawBlock) * RAW_BLOCKS);
        sRawPool = malloc(sizeof(u32) * RAW_POOL_WORDS);
        if (sRawBlocks == NULL || sRawPool == NULL) {
            free(sRawBlocks);
            free(sRawPool);
            sRawBlocks = NULL;
            sRawPool = NULL;
            sRawNoRoom = 1;
            plat_log("raw GPU words: no memory for the block cache, left off");
        } else {
            raw_build_draw_words();
        }
    }
    if (sRawBlocks != NULL) {
        raw_flush(); // A switch may change what set_all_state makes of a state
    }
    plat_log("switches: GPU settings as %s%s%s", sRawWanted && !sRawNoRoom ? "raw register words" : "citro3d calls",
             !sRawWanted ? "" : sRawStereo && sRawOnce ? ", in 3D too (frames made once as well)"
                               : sRawStereo ? ", in 3D too" : sRawOnce ? ", in 3D frames made once too" : "",
             !sRawWanted || !sRawCheck ? "" : sRawCheck == 2 ? " (checked, cache broken on purpose)"
                                                             : " (each reuse checked against citro3d)");
}

static void PLAT_COLD raw_log_stats(void) {
    plat_log("raw GPU words: %u draws, %u block reuses, %u made, %u not kept, %u on citro3d, %u blocks written "
             "(%u words), %u fog tables, %u uniform writes, cache emptied %u times, %u remade (textures changed); "
             "checked %u, %u differ",
             sRawStats.draws, sRawStats.hits, sRawStats.made, sRawStats.uncached, sRawStats.declined,
             sRawStats.emitted, sRawStats.words, sRawStats.lut, sRawStats.unifs, sRawStats.flushes,
             sRawStats.stale, sRawStats.checked, sRawStats.differ);
    if (sRawGroups) {
        plat_log("raw settings groups: %u draws by groups, %u groups written (%u words), %u skipped, %u kept; "
                 "checked %u, %u wrong%s",
                 sRawGStats.deltas, sRawGStats.groupsWritten, sRawGStats.words, sRawGStats.groupsSkipped, sRawGUsed,
                 sRawGStats.checked, sRawGStats.wrong, sRawGroupsCheck == 2 ? " (broken on purpose)" : "");
    }
}

/* Whether 2D frames are drawn raw (DKR_INTERP60_ROWS asks before the frame starts, gpu_interp.inc). */
static int PLAT_COLD raw_ready_2d(void) {
    return sRawWanted && sRawBlocks != NULL;
}

/* At the end of gfxb_start_frame: whether this frame's draws are raw, and whether the blocks still hold. */
static void raw_frame_start(void) {
    float nearPlane;
    // In 3D only with DKR_RAW_STEREO (each eye's draw, never with DKR_STEREO_ONCE set) or, for a stereo frame made
    // once, DKR_RAW_ONCE (G5g, Old 3DS 3D at 30 fps: the frame's words are run for each eye, see stereo_once_lists).
    sRawDraw = sRawWanted && sRawBlocks != NULL &&
               (!sStereo || (sOnceFrame ? sRawOnce : (sRawStereo && !sStereoOnce)));
    if (!sRawDraw) {
        return;
    }
    nearPlane = plat_camera_near();
    if (sRawSig.scale3D != sScale3D || sRawSig.near != nearPlane || sRawSig.wide != sWide ||
        sRawSig.renderScale != sRenderScale || sRawSig.scaleX != sScaleX || sRawSig.boost != sColourBoost ||
        sRawSig.mipUsed != sMipmapsUsed || sRawSig.mipShown != sMipmapsShown || sRawSig.target != sTarget ||
        sRawSig.stereo != sStereo) {
        sRawSig.scale3D = sScale3D;
        sRawSig.near = nearPlane;
        sRawSig.wide = sWide;
        sRawSig.renderScale = sRenderScale;
        sRawSig.scaleX = sScaleX;
        sRawSig.boost = sColourBoost;
        sRawSig.mipUsed = sMipmapsUsed;
        sRawSig.mipShown = sMipmapsShown;
        sRawSig.target = sTarget;
        sRawSig.stereo = sStereo;
        raw_flush();
    }
    // The GPU's state isn't assumed across frames (the HOME menu, another frame's citro3d groups): the first draw
    // writes its block, the fog table and the uniforms again, and citro3d's pending groups are written first.
    if (__builtin_expect(sRawOnce == 2 && sStereo && sOnceFrame, 0)) {
        // Rule K6: broken on purpose. The right eye's run then starts with the block and uniforms the left one ended
        // on while its first draws were written for the ones the last frame ended on.
    } else {
        sRawLast = NULL;
        sRawLutMul = RAW_LUT_UNKNOWN;
        sUnifKnown = 0;
    }
    sRawPrimSt = 0; // (the first draw writes its whole block)
    sRawPrimGpu = RAW_PRIM_UNKNOWN;
    sRawSynced = 0;
    if (++sRawLogFrame % 600 == 0) {
        raw_log_stats();
    }
}

/* Writes citro3d's pending groups (and its uniform scan) when there may be any, so that they land before the raw
 * words that follow and never after them. */
static void __attribute__((noinline, cold)) raw_sync_now(void) {
    if (sRawGroups && (__C3D_Context.flags & C3D_SETTINGS_FLAGS)) {
        sRawLast = NULL; // P84 A: citro3d writes settings now, so the GPU's groups are no longer known
    }
    C3Di_UpdateContext();
    sRawSynced = 1;
}

static inline void raw_sync(void) {
    if (__builtin_expect(!sRawSynced || (__C3D_Context.flags & ~(u32) (C3D_FLAG_ACTIVE | C3D_FLAG_DRAW_USED)), 0)) {
        raw_sync_now();
    }
}

static inline u32 *raw_words(u32 n) {
    u32 *p = gpuCmdBuf + gpuCmdBufOffset;
    gpuCmdBufOffset += n;
    return p;
}

/*
 * Build 12, DKR_KC_PRIM (default 0): the kart's colour. A racer's primitive colour is a grey, its brightness from
 * the track's light and shade, and on Windmill Plains it changes almost every frame (PC count, a 60 s race: 254
 * values of it against 5-7 of every other part of a kart's state). It is part of the draw state, so each new grey made
 * new raw blocks (which fills the block table: raw_flush, and every kart chunk ends) and a new kart chunk: 608 of 3,027
 * karts were misses, 360 for a state never seen and 209 after a flush; Bench 35 run 112 had 22-24% on the console.
 *
 * With the switch on, a kart chunk's draws (sRawPrimSt & RAW_PRIM_ON) look their block up with the primitive colour's
 * rgb replaced by one fixed value (RAW_PRIM_RGB) and a bit in the key's padding byte that no other draw's key has, and
 * the block is made from that state. raw_make finds the block's combiner stages whose constant colour came out as that
 * value (raw_prim_scan): those take it from the primitive colour (const_value: a stage's constant rgb is the
 * primitive, environment or fog colour, white, the LOD fraction as a grey, or one of add_colour_boost's fixed greys
 * and weights; a kart whose environment or fog colour is the fixed value itself is drawn the old way, kc_hash). After
 * the block's words (all of them, some groups of them, or none: the block the GPU has already) the stages' constants
 * are written with the draw's own colour, 2 words a stage, whenever block words were written or the colour differs
 * from the one last written; and again after raw_again's copy of the block. A kept kart notes those words
 * (KC_SRC_PRIM) and a copied one gets this frame's colours in them (kc_patch), as it gets its matrix and light.
 * The first draw that isn't a kart's then takes the stages' group runs as unknown (raw_prim_key), so it never leaves
 * a kart's colour where its own block's group has the same id.
 */
#define RAW_PRIM_RGB 0xC35AA5u // (r, g, b) = (0xA5, 0x5A, 0xC3)
_Static_assert(offsetof(GfxDrawState, prim) == 17 && offsetof(GfxDrawState, env) == 21 &&
               offsetof(GfxDrawState, fog) == 25, "DKR_KC_PRIM: the colours in a draw state's key words 4-6");
static const u16 sRawPrimReg[6] = { GPUREG_TEXENV0_COLOR, GPUREG_TEXENV1_COLOR, GPUREG_TEXENV2_COLOR,
                                    GPUREG_TEXENV3_COLOR, GPUREG_TEXENV4_COLOR, GPUREG_TEXENV5_COLOR };
static struct {
    u32 rgb;
    u8 stages, a[6];
} sRawPrimCur; // The kart draw being drawn: its colour and its block's stages
static unsigned int sRawPrimWords;

/* The stages (bit per stage, their alpha in a) whose constant colour a run of command words leaves as RAW_PRIM_RGB. */
static u32 PLAT_COLD raw_prim_scan(const u32 *w, u32 n, u8 a[6]) {
    u32 i = 0, stages = 0;
    while (i + 1 < n) {
        u32 header = w[i + 1], reg = header & 0x3FF, extra = (header >> 20) & 0xFF, k;
        for (k = 0; k <= extra; k++) {
            u32 r = header >> 31 ? reg + k : reg, v = k == 0 ? w[i] : w[i + 1 + k];
            int s;
            for (s = 0; s < 6; s++) {
                if (r == sRawPrimReg[s]) {
                    if (((header >> 16) & 0xF) == 0xF && (v & 0xFFFFFFu) == RAW_PRIM_RGB) {
                        stages |= 1u << s;
                        a[s] = (u8) (v >> 24);
                    } else {
                        stages &= ~(1u << s);
                    }
                }
            }
        }
        i += 2 + extra + (extra & 1);
    }
    return stages;
}

/* The state a kart draw's block is made from. */
static const GfxDrawState *PLAT_COLD raw_prim_state(const GfxDrawState *state, GfxDrawState *copy) {
    if (!(sRawPrimSt & RAW_PRIM_ON)) {
        return state;
    }
    *copy = *state;
    copy->prim[0] = (u8) RAW_PRIM_RGB;
    copy->prim[1] = (u8) (RAW_PRIM_RGB >> 8);
    copy->prim[2] = (u8) (RAW_PRIM_RGB >> 16);
    return copy;
}

/* raw_set_all_state with sRawPrimSt set: a kart draw's key; or the first draw after karts that isn't one. */
static void PLAT_COLD __attribute__((noinline)) raw_prim_key(u32 *key, u32 *hash) {
    u32 h = sDepthOnly;
    int i;
    if (!(sRawPrimSt & RAW_PRIM_ON)) {
        for (i = 0; i < 6; i++) {
            if (sRawPrimSt & (1u << i)) {
                sRawGLast[RG_TEXENV0 + i] = RAW_GROUP_NONE;
            }
        }
        sRawPrimSt = 0;
        sRawPrimGpu = RAW_PRIM_UNKNOWN;
        return;
    }
    key[4] = (key[4] & 0xFFu) | (RAW_PRIM_RGB << 8);
    key[9] |= 0x100u; // Byte 37, the padding raw_key masks off: a kart's blocks are no other draw's
    for (i = 0; i < RAW_KEY_WORDS; i++) {
        h = (h ^ key[i]) * 0x9E3779B1u;
    }
    *hash = (h ^ (h >> 15)) & (RAW_BUCKETS - 1);
}

/* The kart draw's colour to its block's stages. */
static void PLAT_COLD __attribute__((noinline)) raw_prim_words(void) {
    int s;
    for (s = 0; s < 6; s++) {
        if (sRawPrimCur.stages & (1u << s)) {
            u32 *p = raw_words(2);
            kc_note_words(KC_SRC_PRIM, p);
            p[0] = sRawPrimCur.rgb | ((u32) sRawPrimCur.a[s] << 24);
            p[1] = GPUCMD_HEADER(0, 0xF, sRawPrimReg[s]);
            sRawPrimWords += 2;
        }
    }
    sRawPrimGpu = sRawPrimCur.rgb;
    sRawPrimSt |= sRawPrimCur.stages;
}

/* After a kart draw's block (b; NULL: one too big to keep, its words at sRawAgain): written, when its words were. */
static void PLAT_COLD __attribute__((noinline)) raw_prim_after(const RawBlock *b, const GfxDrawState *state,
                                                               int written) {
    if (b != NULL) {
        sRawPrimCur.stages = b->primStages;
        memcpy(sRawPrimCur.a, b->primA, sizeof(sRawPrimCur.a));
    } else {
        sRawPrimCur.stages = (u8) raw_prim_scan(sRawAgain, sRawAgainWords, sRawPrimCur.a);
        written = 1;
    }
    sRawPrimCur.rgb = (u32) state->prim[0] | (u32) state->prim[1] << 8 | (u32) state->prim[2] << 16;
    if (written || sRawPrimCur.rgb != sRawPrimGpu) {
        raw_prim_words();
    }
}

static inline void raw_emit(const RawBlock *b) {
    memcpy(raw_words(b->words), sRawPool + b->pool, b->words * 4);
    sRawStats.emitted++;
    sRawStats.words += b->words;
}

/* The fog table for a draw with per-pixel fog, written by itself when the GPU has another one. */
static void raw_fog_lut(const GfxDrawState *state) {
    u32 *p;
    int i;
    if (state->fogMul == sRawLutMul && state->fogOffset == sRawLutOffset) {
        return;
    }
    if (state->fogMul != sLutMul || state->fogOffset != sLutOffset) {
        bind_fog_lut(state);
    }
    __C3D_Context.flags &= ~C3D_FLAG_FOG_LUT; // Written here, not by citro3d
    // As citro3d writes it: the index, then the 128 entries to the data port (one command, 128 parameters).
    p = raw_words(132);
    p[0] = 0;
    p[1] = GPUCMD_HEADER(0, 0xF, GPUREG_FOG_LUT_INDEX);
    p[2] = sFogLutData.data[0];
    p[3] = GPUCMD_HEADER(0, 0xF, GPUREG_FOG_LUT_DATA0) | (127u << 20);
    for (i = 1; i < 128; i++) {
        p[3 + i] = sFogLutData.data[i];
    }
    p[131] = 0; // Padding to an even count
    sRawLutMul = state->fogMul;
    sRawLutOffset = state->fogOffset;
    sRawStats.lut++;
}

static inline void raw_key(const GfxDrawState *state, u32 *key, u32 *hash) {
    const u32 *w = (const u32 *) state;
    u32 h = sDepthOnly;
    int i;
    for (i = 0; i < RAW_KEY_WORDS; i++) {
        u32 v = w[i];
        if (i == 9) {
            v &= 0xFFFF00FFu; // Byte 37: padding after fogEnabled
        }
#ifndef PORT_RELEASE
        if (__builtin_expect(sRawCheck == 2, 0) && i >= (int) (offsetof(GfxDrawState, textures) / 4) &&
            i < (int) (offsetof(GfxDrawState, scissor) / 4)) {
            v = 0; // DKR_RAW_REGS_CHECK=2, broken on purpose (K6): the textures left out of the key
        }
#endif
        key[i] = v;
        h = (h ^ v) * 0x9E3779B1u;
    }
    *hash = (h ^ (h >> 15)) & (RAW_BUCKETS - 1);
}

/*
 * Makes a block: every group marked and set through citro3d, written by C3Di_UpdateContext straight into the command
 * list (so this draw is drawn with it already), and the words kept. Returns NULL if it couldn't be kept; the draw's
 * settings are written either way.
 */
static RawBlock *__attribute__((noinline)) raw_make(const GfxDrawState *state, const u32 *key, u32 hash, float *su0,
                                                     float *sv0, float *su1, float *sv1) {
    RawBlock *b;
    GfxDrawState primState;
    u32 from, words;
    u16 gid[RAW_GROUP_KINDS];
    int i, grouped = 0;
    state = raw_prim_state(state, &primState); // DKR_KC_PRIM: a kart's block, made with the fixed colour
    raw_sync(); // Whatever citro3d has pending goes before the block, not into it
    if (sRawGroups && (sRawGUsed > RAW_GROUPS_MAX - RAW_GROUP_KINDS ||
                       sRawGPoolUsed > RAW_GPOOL_WORDS - RAW_MAX_WORDS)) {
        raw_flush(); // The group pool is full: start both again
    }
    forget_gpu_state();
    sRawCapturing = 1;
    set_all_state(state, su0, sv0, su1, sv1);
    sRawCapturing = 0;
    __C3D_Context.flags &= ~C3D_FLAG_FOG_LUT; // The fog table is written by itself (raw_fog_lut)
    from = gpuCmdBufOffset;
    if (sRawGroups) {
        // P84 A: group by group in citro3d's order (their runs, end to end, are the block)
        u32 all = __C3D_Context.flags, rest = all & ~(u32) C3D_SETTINGS_FLAGS;
        int k;
        grouped = 1;
        for (k = 0; k < RAW_GROUP_KINDS; k++) {
            u32 at = gpuCmdBufOffset;
            gid[k] = RAW_GROUP_NONE;
            if (!(all & sRawGroupFlags[k])) {
                continue;
            }
            __C3D_Context.flags = rest | sRawGroupFlags[k];
            C3Di_UpdateContext();
            rest = __C3D_Context.flags & ~(u32) C3D_SETTINGS_FLAGS;
            if (gpuCmdBufOffset == at) {
                continue; // (a texture unit with nothing bound)
            }
            gid[k] = ((gpuCmdBufOffset - at) & 1) ? RAW_GROUP_NONE : raw_group_id(gpuCmdBuf + at, gpuCmdBufOffset - at);
            grouped &= gid[k] != RAW_GROUP_NONE;
        }
        __C3D_Context.flags = rest;
        C3Di_UpdateContext(); // Anything else marked (nothing, normally)
    } else {
        C3Di_UpdateContext();
    }
    words = gpuCmdBufOffset - from;
    if (state->fogEnabled && fog_mode() == FOG_PIXEL) {
        raw_fog_lut(state);
    }
    sGpu.known = 0; // sGpu describes citro3d's copy, which later blocks leave behind
    sRawAgain = gpuCmdBuf + from; // Still there for raw_again, whether kept or not
    sRawAgainWords = words;
    if (sRawGroups) {
        // The GPU has all of this state now: these are its groups (none known if a run wasn't kept)
        for (i = 0; i < RAW_GROUP_KINDS; i++) {
            sRawGLast[i] = grouped ? gid[i] : RAW_GROUP_NONE;
        }
#ifndef PORT_RELEASE
        if (sRawGroupsCheck) {
            raw_gpu_whole(gpuCmdBuf + from, words);
        }
#endif
    }
    if (words == 0 || words > RAW_MAX_WORDS || (words & 1)) {
        sRawStats.uncached++;
        return NULL;
    }
    if (sRawUsed == RAW_BLOCKS || sRawPoolUsed + words > RAW_POOL_WORDS) {
        raw_flush(); // (the group pool too: this block's groups are lost, so it is kept whole only)
        grouped = 0;
        for (i = 0; i < RAW_GROUP_KINDS; i++) {
            sRawGLast[i] = RAW_GROUP_NONE;
        }
    }
    b = &sRawBlocks[sRawUsed];
    memcpy(b->key, key, sizeof(b->key));
    b->pool = sRawPoolUsed;
    b->words = (u16) words;
    b->depthOnly = (u8) sDepthOnly;
    b->fogPixel = state->fogEnabled && fog_mode() == FOG_PIXEL;
    b->su0 = *su0;
    b->sv0 = *sv0;
    b->su1 = *su1;
    b->sv1 = *sv1;
    for (i = 0; i < 2; i++) {
        float su, sv;
        b->tex[i] = raw_bound(state->textures[i], &su, &sv);
        memcpy(b->texWords[i], b->tex[i], sizeof(b->texWords[i])); // After set_all_state (bind_texture's mipmaps)
    }
    memcpy(sRawPool + sRawPoolUsed, gpuCmdBuf + from, words * 4);
    sRawPoolUsed += words;
    memcpy(b->gid, gid, sizeof(b->gid));
    b->grouped = (u8) grouped;
    b->primStages = (sRawPrimSt & RAW_PRIM_ON) ? (u8) raw_prim_scan(gpuCmdBuf + from, words, b->primA) : 0;
    b->next = sRawHeads[hash];
    sRawHeads[hash] = (s16) sRawUsed;
    sRawUsed++;
    sRawStats.made++;
    sRawStats.emitted++;
    sRawStats.words += words;
    return b;
}

#ifndef PORT_RELEASE
/* The registers a run of command words sets, for raw_check (as port/host/c3d_replay reads them). */
static u32 sRawRegA[0x400], sRawRegB[0x400];
static u8 sRawSetA[0x400], sRawSetB[0x400];

static void PLAT_COLD raw_regs(const u32 *w, u32 n, u32 *regs, u8 *set) {
    u32 i = 0;
    memset(set, 0, 0x400);
    while (i + 1 < n) {
        u32 header = w[i + 1], reg = header & 0x3FF, mask = (header >> 16) & 0xF, extra = (header >> 20) & 0xFF, k;
        u32 bytes = (mask & 1 ? 0xFFu : 0) | (mask & 2 ? 0xFF00u : 0) | (mask & 4 ? 0xFF0000u : 0) |
                    (mask & 8 ? 0xFF000000u : 0);
        for (k = 0; k <= extra; k++) {
            u32 r = header >> 31 ? (reg + k) & 0x3FF : reg, v = k == 0 ? w[i] : w[i + 1 + k];
            regs[r] = (regs[r] & ~bytes) | (v & bytes);
            set[r] = 1;
        }
        i += 2 + extra + (extra & 1);
    }
}

/* DKR_RAW_REGS_CHECK: the block about to be reused against what citro3d makes of the state now. */
static void PLAT_COLD __attribute__((noinline)) raw_check(const RawBlock *b, const GfxDrawState *state) {
    GfxDrawState primState;
    u32 from, r, fogA, fogB;
    float su0, sv0, su1, sv1;
    int differ = 0;
    state = raw_prim_state(state, &primState);
    raw_sync();
    forget_gpu_state();
    sRawCapturing = 1;
    set_all_state(state, &su0, &sv0, &su1, &sv1);
    sRawCapturing = 0;
    __C3D_Context.flags &= ~C3D_FLAG_FOG_LUT;
    from = gpuCmdBufOffset;
    C3Di_UpdateContext();
    raw_regs(sRawPool + b->pool, b->words, sRawRegA, sRawSetA);
    raw_regs(gpuCmdBuf + from, gpuCmdBufOffset - from, sRawRegB, sRawSetB);
    gpuCmdBufOffset = from; // Thrown away: the block is written instead
    sGpu.known = 0;
    sRawStats.checked++;
    fogA = sRawSetA[GPUREG_TEXENV_UPDATE_BUFFER] ? sRawRegA[GPUREG_TEXENV_UPDATE_BUFFER] & 7 : 0;
    fogB = sRawSetB[GPUREG_TEXENV_UPDATE_BUFFER] ? sRawRegB[GPUREG_TEXENV_UPDATE_BUFFER] & 7 : 0;
    for (r = 0; r < 0x400; r++) {
        if (!sRawSetA[r] && !sRawSetB[r]) {
            continue;
        }
        if (r == GPUREG_FOG_COLOR && fogA == GPU_NO_FOG && fogB == GPU_NO_FOG) {
            continue; // citro3d writes its last fog colour with fog off too: no effect
        }
        if (sRawSetA[r] != sRawSetB[r] || sRawRegA[r] != sRawRegB[r]) {
            if (sRawStats.differ + differ < 8) {
                plat_log("raw GPU words check: frame %d draw %u: register 0x%03x block %s0x%08lx, citro3d %s0x%08lx",
                         sFrameCount, sRawStats.draws, (unsigned) r, sRawSetA[r] ? "" : "(unset) ",
                         (unsigned long) sRawRegA[r], sRawSetB[r] ? "" : "(unset) ", (unsigned long) sRawRegB[r]);
            }
            differ = 1;
        }
    }
    if (differ) {
        sRawStats.differ++;
    }
    if (su0 != b->su0 || sv0 != b->sv0 || su1 != b->su1 || sv1 != b->sv1) {
        if (sRawStats.differ < 8) {
            plat_log("raw GPU words check: frame %d draw %u: texture scales differ", sFrameCount, sRawStats.draws);
        }
        sRawStats.differ += !differ;
        differ = 1;
    }
    plat_check_report("raw GPU words", differ); /* the race's checks_run / checks_wrong (CSV "chk" cells) */
}
#endif

#ifndef PORT_RELEASE

/* A whole block was written: the GPU has its registers (and earlier ones it doesn't set). */
static void PLAT_COLD raw_gpu_whole(const u32 *w, u32 n) {
    u32 r;
    raw_regs(w, n, sRawRegA, sRawSetA);
    for (r = 0; r < 0x400; r++) {
        if (sRawSetA[r]) {
            sRawGpu[r] = sRawRegA[r];
            sRawGpuSet[r] = 1;
        }
    }
}

/* After a draw's groups: every register the whole block sets must hold the block's value. */
static void PLAT_COLD __attribute__((noinline)) raw_gpu_check(const RawBlock *b) {
    u32 r;
    int wrong = 0;
    raw_regs(sRawPool + b->pool, b->words, sRawRegB, sRawSetB);
    for (r = 0; r < 0x400; r++) {
        if (!sRawSetB[r] || r == GPUREG_TEXUNIT_CONFIG) {
            continue; // (the unit enables and cache clear: masked writes, written with every texture group)
        }
        if (!sRawGpuSet[r] || sRawGpu[r] != sRawRegB[r]) {
            if (sRawGStats.wrong + wrong < 8) {
                plat_log("raw settings groups check: frame %d draw %u: register 0x%03x is %s0x%08lx, block 0x%08lx",
                         sFrameCount, sRawStats.draws, (unsigned) r, sRawGpuSet[r] ? "" : "(unset) ",
                         (unsigned long) sRawGpu[r], (unsigned long) sRawRegB[r]);
            }
            wrong = 1;
        }
    }
    sRawGStats.checked++;
    sRawGStats.wrong += wrong;
    plat_check_report("raw settings groups", wrong);
}
#endif

/* P84 A: the block's groups that differ from what the GPU last got, in citro3d's order; a texture unit's run brings
 * the effect group before it (see above). */
static void __attribute__((noinline)) raw_emit_groups(const RawBlock *b) {
    int k, tex = 0;
    for (k = RG_TEX0; k <= RG_TEX2; k++) {
        tex |= b->gid[k] != RAW_GROUP_NONE && b->gid[k] != sRawGLast[k];
    }
    for (k = 0; k < RAW_GROUP_KINDS; k++) {
        u16 g = b->gid[k];
        const RawGroup *r;
        if (g == RAW_GROUP_NONE || (g == sRawGLast[k] && !(k == RG_EFFECT && tex))) {
            sRawGStats.groupsSkipped += g != RAW_GROUP_NONE;
            continue;
        }
#ifndef PORT_RELEASE
        if (__builtin_expect(sRawGroupsCheck == 2, 0) && k == RG_TEXENV0 && sRawGLast[k] != RAW_GROUP_NONE && !tex) {
            continue; // Broken on purpose (K6): a change of the first combiner stage alone is not written
        }
#endif
        r = &sRawGroupTab[g];
        memcpy(raw_words(r->words), sRawGPool + r->pool, r->words * 4);
#ifndef PORT_RELEASE
        if (sRawGroupsCheck) {
            raw_gpu_whole(sRawGPool + r->pool, r->words);
        }
#endif
        sRawGLast[k] = g;
        sRawGStats.groupsWritten++;
        sRawGStats.words += r->words;
    }
    sRawGStats.deltas++;
#ifndef PORT_RELEASE
    if (sRawGroupsCheck) {
        raw_gpu_check(b);
    }
#endif
}

/*
 * set_all_state's raw way (DKR_RAW_REGS). Returns 0 to leave the draw to citro3d (inside a block being made, the
 * colour fill's clamped scissor, the alpha diagnostic). A block is written unless it is the one the GPU has from the
 * last draw (forget_gpu_state, as for a draw whose settings are written twice, makes it write again).
 */
static int __attribute__((noinline)) raw_set_all_state(const GfxDrawState *state, float *su0, float *sv0, float *su1, float *sv1) {
    u32 key[RAW_KEY_WORDS], hash;
    int i, written = 0;
    RawBlock *b = NULL;

    if (sRawCapturing) {
        return 0;
    }
    if (__builtin_expect(sScissorClamp || sDiagAlpha != 0, 0)) {
        sRawLast = NULL;
        sRawAgainWords = 0;
        sRawStats.declined++;
        return 0;
    }
    sRawStats.draws++;
    raw_key(state, key, &hash);
    if (__builtin_expect(sRawPrimSt != 0, 0)) {
        raw_prim_key(key, &hash); // DKR_KC_PRIM
    }
    for (i = sRawHeads[hash]; i >= 0; i = sRawBlocks[i].next) {
        RawBlock *c = &sRawBlocks[i];
        if (c->depthOnly == sDepthOnly && same_words(c->key, key, RAW_KEY_WORDS)) {
            if (!raw_tex_same(c, state) && sRawCheck != 2) { // (2: broken on purpose, K6)
                c->depthOnly = 2; // Stale: never matches again; made anew below
                sRawStats.stale++;
                if (sRawLast == c) {
                    sRawLast = NULL;
                }
                break;
            }
            b = c;
            break;
        }
    }
    if (b == NULL) {
        sRawLast = raw_make(state, key, hash, su0, sv0, su1, sv1);
        if (__builtin_expect(sRawPrimSt != 0, 0)) {
            raw_prim_after(sRawLast, state, 1);
        }
        return 1;
    }
    sRawStats.hits++;
#ifndef PORT_RELEASE
    if (__builtin_expect(sRawCheck, 0)) {
        raw_check(b, state);
    }
#endif
    *su0 = b->su0;
    *sv0 = b->sv0;
    *su1 = b->su1;
    *sv1 = b->sv1;
    sRawAgain = sRawPool + b->pool;
    sRawAgainWords = b->words;
    if (b != sRawLast) {
        raw_sync();
        if (sRawGroups && sRawLast != NULL && b->grouped && sRawGLast[RG_EFFECT] != RAW_GROUP_NONE) {
            raw_emit_groups(b); // P84 A: only the groups that changed
        } else {
            raw_emit(b);
            if (sRawGroups) {
                for (i = 0; i < RAW_GROUP_KINDS; i++) {
                    sRawGLast[i] = b->grouped ? b->gid[i] : RAW_GROUP_NONE;
                }
#ifndef PORT_RELEASE
                if (sRawGroupsCheck) {
                    raw_gpu_whole(sRawPool + b->pool, b->words);
                }
#endif
            }
        }
        sRawLast = b;
        sGpu.known = 0; // citro3d's copy no longer matches the GPU (a later draw on citro3d sets everything)
        written = 1;
    }
    if (__builtin_expect(sRawPrimSt != 0, 0)) {
        raw_prim_after(b, state, written); // DKR_KC_PRIM: the kart's own colour
    }
    if (b->fogPixel) {
        raw_fog_lut(state);
    }
    return 1;
}

/* write_settings_twice's raw way: the block just written, once more. Returns 0 if the draw went through citro3d. */
static int __attribute__((noinline)) raw_again(void) {
    if (sRawAgainWords == 0) {
        return 0;
    }
    memcpy(raw_words(sRawAgainWords), sRawAgain, sRawAgainWords * 4);
    sRawStats.emitted++;
    sRawStats.words += sRawAgainWords;
    if (__builtin_expect(sRawPrimSt != 0, 0)) {
        raw_prim_words(); // DKR_KC_PRIM: the block has the fixed colour
    }
    return 1;
}

/* The changed vertex shader uniforms as words (unif_write_twice_now's raw way): twice unless DKR_UNIF_TWICE=0, as
 * citro3d would write them once now and once with the draw. Their values are in citro3d's copy (set_unif). */
static void raw_emit_uniforms(unsigned changed) {
    int t, u;
    raw_sync();
    for (t = sUnifTwice ? 2 : 1; t > 0; t--) {
        for (u = 0; u < UNIF_COUNT; u++) {
            if (changed & (1u << u)) {
                const u32 *v = (const u32 *) C3D_FVUnif[GPU_VERTEX_SHADER][sUnifLoc[u]].c;
                u32 *p = raw_words(8);
                if (__builtin_expect(sKcCap, 0) && (u <= UNIF_CAMOFF || u == UNIF_LIGHT)) {
                    kc_note_words(u <= UNIF_CAMOFF ? u : KC_SRC_LIGHT, p); // P84 s7 #2: patched when copied
                }
                p[0] = 0x80000000u | (u32) sUnifLoc[u];
                p[1] = GPUCMD_HEADER(0, 0xF, GPUREG_VSH_FLOATUNIFORM_CONFIG);
                p[2] = v[0];
                p[3] = GPUCMD_HEADER(0, 0xF, GPUREG_VSH_FLOATUNIFORM_DATA) | (3u << 20);
                p[4] = v[1];
                p[5] = v[2];
                p[6] = v[3];
                p[7] = 0;
                sRawStats.unifs++;
            }
        }
    }
}

/* C3D_DrawElements for 16-bit indexed triangles, as words. */
static void __attribute__((noinline)) raw_draw_elements(int count, const u16 *indices) {
    u32 pa = osConvertVirtToPhys(indices), *p;
    if (pa < 0x18000000u) { // citro3d's vertex buffer base (BufInfo_Init), as C3D_DrawElements checks
        return;
    }
    raw_sync();
    p = raw_words(30);
    if (__builtin_expect(sKcCap, 0)) {
        kc_note_words(KC_SRC_IBO, p); // P84 s7 #2: the kart's slot meshes change from frame to frame
    }
    memcpy(p, sRawDrawWords, sizeof(sRawDrawWords));
    p[4] = (pa - 0x18000000u) | (1u << 31); // GPUREG_INDEXBUFFER_CONFIG: offset, 16-bit indices
    p[6] = (u32) count;                     // GPUREG_NUMVERTICES
    __C3D_Context.flags |= C3D_FLAG_DRAW_USED;
}

/* For the backend replay: P84 A's counts. */
void gfxb_raw_group_stats(unsigned int *deltas, unsigned int *words, unsigned int *checked, unsigned int *wrong) {
    *deltas = sRawGStats.deltas;
    *words = sRawGStats.words;
    *checked = sRawGStats.checked;
    *wrong = sRawGStats.wrong;
}

/* For the backend replay (port/host/c3d_replay): the raw path's counts. */
void gfxb_raw_stats(unsigned int *draws, unsigned int *hits, unsigned int *checked, unsigned int *differ) {
    *draws = sRawStats.draws;
    *hits = sRawStats.hits;
    *checked = sRawStats.checked;
    *differ = sRawStats.differ;
}
