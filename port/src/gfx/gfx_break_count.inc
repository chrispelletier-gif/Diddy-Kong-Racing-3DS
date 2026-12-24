/*
 * P80 X0 (DKR_BREAK_COUNT, host only: PORT_BREAK_COUNT, proposals/3ds-sprite-hud-waves-cuts-p80-plan.md section 2):
 * why the walk's CPU batches end, per draw kind, and what the sprite tiles of objects and effects are like, so the
 * HUD and sprite batching steps (H, E, S) know what they can take. Off by default; nothing here runs on the 3DS.
 *  1. Batch breaks (batch_reserve): when the next triangle's state differs from the batch's, the first differing group
 *     (textures, prim, env, combiner, blend/alpha/depth, fog, cull, scissor/flat, other), and whether only textures and
 *     the prim/env colours differ (what an atlas plus colours in the corners would remove), or only the colours.
 *  2. Sprite tiles (native_sprite_free): tiles a sprite (from one anchor load to the next), their distinct textures,
 *     sizes, formats, mipmaps, wrap modes and tiles whose coordinates leave their texture.
 *  3. The atlas (with DKR_TEX_ATLAS on): textures declined and why, page uploads.
 * Log lines every 600 frames: "break count ...", "sprite tiles ...", "atlas fill ...".
 */
#ifdef PORT_BREAK_COUNT
enum { BC_TEX, BC_PRIM, BC_ENV, BC_CC, BC_BLEND, BC_FOG, BC_CULL, BC_SCISSOR, BC_OTHER, BC_ROOM, BC_GROUPS };
static const char *const sBcGroupNames[BC_GROUPS] = { "tex", "prim", "env", "cc", "blend", "fog", "cull", "scissor",
                                                      "other", "room" };
static const char *const sBcKindNames[PORT_DRAW_KINDS] = { "other", "track", "racers", "objects", "sky",
                                                           "see-through", "effects", "shadows", "hud" };
static s32 sBcOn = -1;
static unsigned long sBcBreaks[PORT_DRAW_KINDS][BC_GROUPS];
static unsigned long sBcTexColour[PORT_DRAW_KINDS]; // Only textures and prim/env differ
static unsigned long sBcColour[PORT_DRAW_KINDS];    // Same textures, only prim/env differ
static unsigned long sBcDraws0[PORT_DRAW_KINDS];
static s32 sBcFrames, sBcLastFrame = -1;

// Sprite tiles
#define BC_TEX_MAX 512
static const GfxTexture *sBcTex[BC_TEX_MAX];
static s32 sBcTexCount;
static unsigned long sBcTiles[PORT_DRAW_KINDS], sBcSprites[PORT_DRAW_KINDS], sBcHist[PORT_DRAW_KINDS][5];
static unsigned long sBcTileMip, sBcTileWrap, sBcTileOutside, sBcTileBig, sBcTileFmt[4], sBcTileTex1, sBcTileSameState;
static unsigned long sBcTileSameSettings, sBcTilePairs;
static s32 sBcSpriteTiles = -1, sBcSpriteKind;
static GfxDrawState sBcPrevTileState;
static s32 sBcPrevTileValid;

// Atlas
static unsigned long sBcAtlasNever, sBcAtlasOutside, sBcAtlasNoRoom, sBcAtlasUploads, sBcAtlasDrawn;

static inline s32 bc_on(void) {
    if (UNLIKELY(sBcOn < 0)) {
        sBcOn = plat_switch("DKR_BREAK_COUNT", 0) != 0;
    }
    return sBcOn;
}

static COLD void bc_break(const GfxDrawState *a, const GfxDrawState *b, s32 room) {
    s32 kind = sDrawKind < PORT_DRAW_KINDS ? sDrawKind : PORT_DRAW_OTHER;
    s32 tex, prim, env, rest, group;
    if (room) {
        sBcBreaks[kind][BC_ROOM]++;
        return;
    }
    tex = a->textures[0] != b->textures[0] || a->textures[1] != b->textures[1];
    prim = __builtin_memcmp(a->prim, b->prim, 4) != 0 || a->primLodFrac != b->primLodFrac;
    env = __builtin_memcmp(a->env, b->env, 4) != 0;
    {
        GfxDrawState x = *a, y = *b;
        x.textures[0] = y.textures[0];
        x.textures[1] = y.textures[1];
        __builtin_memcpy(x.prim, y.prim, 4);
        x.primLodFrac = y.primLodFrac;
        __builtin_memcpy(x.env, y.env, 4);
        rest = __builtin_memcmp(&x, &y, sizeof(x)) != 0;
    }
    if (tex) {
        group = BC_TEX;
    } else if (prim) {
        group = BC_PRIM;
    } else if (env) {
        group = BC_ENV;
    } else if (__builtin_memcmp(&a->combiner, &b->combiner, sizeof(a->combiner)) != 0) {
        group = BC_CC;
    } else if (a->blend != b->blend || a->alphaTest != b->alphaTest || a->alphaRef != b->alphaRef ||
               a->depthTest != b->depthTest || a->depthWrite != b->depthWrite || a->decal != b->decal) {
        group = BC_BLEND;
    } else if (a->fogEnabled != b->fogEnabled || a->fogMul != b->fogMul || a->fogOffset != b->fogOffset ||
               __builtin_memcmp(a->fog, b->fog, 4) != 0) {
        group = BC_FOG;
    } else if (a->cullMode != b->cullMode) {
        group = BC_CULL;
    } else if (a->flat != b->flat || __builtin_memcmp(a->scissor, b->scissor, sizeof(a->scissor)) != 0) {
        group = BC_SCISSOR;
    } else {
        group = BC_OTHER;
    }
    sBcBreaks[kind][group]++;
    if (!rest) {
        sBcTexColour[kind]++;
        if (!tex) {
            sBcColour[kind]++;
        }
    }
}

/* At an anchor load: a new sprite starts. */
static inline void bc_sprite_start(void) {
    if (UNLIKELY(sBcOn > 0)) {
        if (sBcSpriteTiles > 0) {
            s32 n = sBcSpriteTiles, b = n <= 1 ? 0 : n == 2 ? 1 : n <= 4 ? 2 : n <= 8 ? 3 : 4;
            sBcHist[sBcSpriteKind][b]++;
            sBcSprites[sBcSpriteKind]++;
        }
        sBcSpriteTiles = 0;
        sBcPrevTileValid = FALSE;
    }
}

/* A sprite tile drawn (native_sprite_free) with its state and triangles. */
static COLD void bc_sprite_tile(const GfxDrawState *st, const Triangle *tris, s32 count, s32 textured) {
    s32 kind = sDrawKind < PORT_DRAW_KINDS ? sDrawKind : PORT_DRAW_OTHER, i, k;
    const GfxTexture *tex = textured ? st->textures[0] : NULL;
    sBcTiles[kind]++;
    if (sBcSpriteTiles >= 0) {
        sBcSpriteTiles++;
        sBcSpriteKind = kind;
    }
    if (sBcPrevTileValid) {
        GfxDrawState x = *st;
        x.textures[0] = sBcPrevTileState.textures[0];
        x.textures[1] = sBcPrevTileState.textures[1];
        x.cullMode = sBcPrevTileState.cullMode;
        x.flat = sBcPrevTileState.flat;
        sBcTilePairs++;
        sBcTileSameSettings += __builtin_memcmp(&x, &sBcPrevTileState, sizeof(x)) == 0;
        sBcTileSameState += __builtin_memcmp(st, &sBcPrevTileState, sizeof(x)) == 0;
    }
    sBcPrevTileState = *st;
    sBcPrevTileValid = TRUE;
    if (tex == NULL) {
        return;
    }
    if (st->textures[1] != NULL) {
        sBcTileTex1++;
    }
    for (i = 0; i < sBcTexCount && sBcTex[i] != tex; i++) {
    }
    if (i == sBcTexCount && sBcTexCount < BC_TEX_MAX) {
        sBcTex[sBcTexCount++] = tex;
        sBcTileFmt[tex->format & 3]++;
        sBcTileMip += gfx_wants_mipmaps(tex) != 0;
        sBcTileWrap += tex->wrapS == GFX_WRAP_REPEAT || tex->wrapT == GFX_WRAP_REPEAT;
        sBcTileBig += tex->width > ATLAS_MAX_TEX || tex->height > ATLAS_MAX_TEX;
    }
    {
        // Texel coordinates (10.5) against the texture's size, with the tile's offset (uls/ult are 10.2)
        const Tile *t = &g.tiles[0];
        for (i = 0; i < count; i++) {
            const TexCoords *c = &tris[i].uv0;
            for (k = 0; k < 3; k++) {
                float u = c[k].u / 32.0f - t->uls * 0.25f, v = c[k].v / 32.0f - t->ult * 0.25f;
                if (u < -0.5f || v < -0.5f || u > tex->width + 0.5f || v > tex->height + 0.5f) {
                    sBcTileOutside++;
                    i = count;
                    break;
                }
            }
        }
    }
}

/* Once a frame (frame start): the log lines every 600 frames. */
static COLD void bc_frame(void) {
    s32 k, j;
    if (sBcLastFrame == sFrameCount) {
        return;
    }
    sBcLastFrame = sFrameCount;
    sBcFrames++;
    if (sFrameCount % 600 != 0 || sBcFrames < 2) {
        return;
    }
    for (k = 0; k < PORT_DRAW_KINDS; k++) {
        unsigned long total = 0, draws = sMix.kinds[k].draws - sBcDraws0[k];
        char line[400];
        s32 n = 0;
        for (j = 0; j < BC_GROUPS; j++) {
            total += sBcBreaks[k][j];
        }
        sBcDraws0[k] = sMix.kinds[k].draws;
        if (total == 0) {
            continue;
        }
        for (j = 0; j < BC_GROUPS && n < (s32) sizeof(line) - 40; j++) {
            if (sBcBreaks[k][j] != 0) {
                n += plat_snprintf(line + n, sizeof(line) - n, " %s %.2f", sBcGroupNames[j],
                              (double) sBcBreaks[k][j] / sBcFrames);
            }
        }
        plat_log("break count %s: %.2f breaks a frame (%.2f draws), first cause:%s; only tex+prim/env %.0f%%, only "
                 "prim/env %.0f%%",
                 sBcKindNames[k], (double) total / sBcFrames, (double) draws / sBcFrames, line,
                 100.0 * sBcTexColour[k] / total, 100.0 * sBcColour[k] / total);
        __builtin_memset(sBcBreaks[k], 0, sizeof(sBcBreaks[k]));
        sBcTexColour[k] = sBcColour[k] = 0;
    }
    for (k = 0; k < PORT_DRAW_KINDS; k++) {
        if (sBcTiles[k] != 0) {
            plat_log("sprite tiles %s: %.2f tiles a frame, %.2f sprites a frame, tiles a sprite 1:%lu 2:%lu 3-4:%lu "
                     "5-8:%lu 9+:%lu",
                     sBcKindNames[k], (double) sBcTiles[k] / sBcFrames, (double) sBcSprites[k] / sBcFrames,
                     sBcHist[k][0], sBcHist[k][1], sBcHist[k][2], sBcHist[k][3], sBcHist[k][4]);
        }
        sBcTiles[k] = sBcSprites[k] = 0;
        __builtin_memset(sBcHist[k], 0, sizeof(sBcHist[k]));
    }
    plat_log("sprite tiles: %d distinct textures so far (rgba8 %lu rgba5551 %lu la8 %lu la4 %lu), mipmapped %lu, "
             "repeat wrap %lu, over %d texels %lu; tiles with coordinates outside the texture %lu, with a second "
             "texture %lu; next tile same state %lu / same but texture %lu of %lu",
             (int) sBcTexCount, sBcTileFmt[0], sBcTileFmt[1], sBcTileFmt[2], sBcTileFmt[3], sBcTileMip, sBcTileWrap,
             ATLAS_MAX_TEX, sBcTileBig, sBcTileOutside, sBcTileTex1, sBcTileSameState, sBcTileSameSettings,
             sBcTilePairs);
    sBcTileOutside = sBcTileTex1 = sBcTileSameState = sBcTileSameSettings = sBcTilePairs = 0;
    if (sAtlasOn) {
        s32 p, used = 0;
        for (p = 0; p < ATLAS_KINDS * ATLAS_PAGES_PER_KIND; p++) {
            used += sAtlas[p].used;
        }
        plat_log("atlas fill: drawn from a page %.2f a frame, declined: never %lu, outside %lu, no room %lu; uploads "
                 "%.2f a frame; pages in use %d",
                 (double) sBcAtlasDrawn / sBcFrames, sBcAtlasNever, sBcAtlasOutside, sBcAtlasNoRoom,
                 (double) sBcAtlasUploads / sBcFrames, (int) used);
        sBcAtlasNever = sBcAtlasOutside = sBcAtlasNoRoom = sBcAtlasUploads = sBcAtlasDrawn = 0;
    }
    sBcFrames = 0;
}
#define BC_ON() UNLIKELY(sBcOn > 0)
#define BC(x)                                                                                                          \
    do {                                                                                                               \
        if (BC_ON()) {                                                                                                 \
            x;                                                                                                         \
        }                                                                                                              \
    } while (0)
#else
#define BC_ON() 0
#define BC(x) ((void) 0)
#endif
