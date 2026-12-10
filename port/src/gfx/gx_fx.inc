/*
 * Graphics upgrades, round two: water and screen effects (roadmap Phase 8b; plat/gx_settings.h). Included by gfx_rdp.c.
 *
 * Every effect here is ordinary extra draws the walk adds to the frame, through the same call as the game's own
 * (gfx_split_draw_indexed), with textures uploaded like any other. The first version (2026-11-06, never merged) made
 * them inside the 3DS renderer with copies between the GPU's buffers in the middle of a frame, and one of those froze
 * the console. Nothing here asks the GPU for anything a race doesn't already do thousands of times a frame:
 *  - G22 sparkles and G23 ripples: the water's own triangles drawn again (tracks.c tags them, PORT_DRAW_WATER) with a
 *    small generated texture, added on top;
 *  - G13 reflections: the water's triangles drawn again with the last finished picture (gGfxScreenTex, which the
 *    renderer's CPU reads from the screen buffer: gfx_backend.h) mirrored about the water's horizon, stronger towards
 *    the horizon as real water is. A picture mirrored on the screen isn't a perspective mapping of the water, so the
 *    triangles are cut up until each one's error is under a texel (gx_reflect_tri);
 *  - G10a bloom: the glow picture (gGfxGlowTex: the last picture's bright parts, blurred by the CPU) added over the 3D
 *    scene, before the HUD is drawn;
 *  - G10b boost blur: the last picture drawn over the scene a little larger, see-through, fading to nothing at the
 *    middle of the screen, while player one boosts (gGxBoost);
 *  - G25 cinematic look: the scene's contrast raised about its middle (two screen-sized blends: GFX_BLEND_GAIN, then
 *    GFX_BLEND_SUB) and a vignette.
 * The last finished picture is one or two frames old. For a glow or a blur that can't be seen; a reflection trails a
 * fast turn slightly.
 *
 * Only water drawn through the CPU batch gets the water effects: the New 3DS's and the PC's default path. With the
 * native track on (DKR_NATIVE_TRACK, the Old 3DS default) the water is left as it is; the upgrades are New 3DS only.
 */
#define GX_FX_TRIS GFX_MAX_BATCH_TRIANGLES
#define GX_REFLECT_NEAR 4.0f     /* Clip w: nearer than this the water isn't reflected (the plane in front of the camera) */
#define GX_REFLECT_ERROR 2.0f    /* Screen pixels: the most a cut triangle's mapping may be off (a texel of the picture) */
#define GX_REFLECT_DEPTH 7       /* The most cuts along one triangle's edge */
#define GX_REFLECT_FRAME_TRIS 3072 /* The most reflection triangles a frame (then the rest of the water has none) */

static const u8 sBloomStrength[3] = { 0, 90, 150 }; // (150 and 220 turned bright snow white on the PC, 2026-12-10)
static GfxTexture sGxSparkleTex, sGxRippleTex, sGxVignetteTex;
static s32 sGxTexturesMade;
static s32 sGxBloom, sGxBoostBlur, sGxCinema;
static s32 sGxWorldSeen, sGxPostDone;
static float sGxHorizonX, sGxHorizonC; // The water's horizon on the screen: y = -(sGxHorizonX * x + sGxHorizonC)
static s32 sGxHorizonOk;
static GfxVertex sGxVerts[GX_FX_TRIS * 3];
static u16 sGxIndices[GX_FX_TRIS * 3];
static s32 sGxTris;
static GfxDrawState sGxState;
static u32 sGxReflectTris;      // This frame's
static u32 sGxFxStats[6];       // Frames with an effect; water passes; reflection draws, triangles; frames cut short; post
static s32 sGxFxCheck;          // DKR_GX_FX_CHECK: every reflection piece's mapping measured (gx_reflect_check)
static s32 sGxFxBreak;          // DKR_GX_FX_CHECK 2 (K6): the water's triangles aren't cut up
static u32 sGxFxChecked, sGxFxWrong;
static s32 sGxBoostShow;        // DKR_GX_BOOST_SHOW (developers' pictures): the boost blur at full strength always

static void gx_draw(const GfxDrawState *st, const GfxVertex *verts, s32 numVerts, const u16 *indices, s32 numTris) {
    OPAQUE_FLUSH();
    gfx_split_draw_indexed(st, verts, numVerts, indices, numTris);
    prof_count(PROF_TRIANGLES, numTris);
    prof_count(PROF_DRAWS, 1);
    sMix.kinds[sDrawKind].draws++;
    sMix.kinds[sDrawKind].tris += numTris;
    REF_CALL(refb_draw_indexed(st, verts, numVerts, indices, numTris));
}

static void gx_texture_init(GfxTexture *tex, u32 *pixels, u32 size, u8 wrap) {
    __builtin_memset(tex, 0, sizeof(*tex));
    tex->width = tex->height = size;
    tex->pixels = (const unsigned int *) pixels;
    tex->format = GFX_TEXFMT_LA8;
    tex->filter = GFX_FILTER_BILINEAR;
    tex->wrapS = tex->wrapT = wrap;
    tex->atlas = 1; // No mipmaps: averaged out, glints and thin ripple lines would vanish a few metres away
    gfx_split_texture_upload(tex);
}

/* The three generated textures, 64x64, once: luminance and alpha (LA8), the picture in the alpha. */
static COLD NOINLINE void gx_fx_textures(void) {
    u32 *sparkle = plat_malloc(64 * 64 * 4), *ripple = plat_malloc(64 * 64 * 4), *vignette = plat_malloc(64 * 64 * 4);
    u32 seed = 0x2545F491u;
    s32 x, y, i;
    sGxTexturesMade = TRUE;
    if (sparkle == NULL || ripple == NULL || vignette == NULL) {
        plat_free(sparkle);
        plat_free(ripple);
        plat_free(vignette);
        sGxTexturesMade = -1;
        return;
    }
    // Sparkles: a few dozen glints, each a bright texel with a faint cross.
    for (i = 0; i < 64 * 64; i++) {
        sparkle[i] = 0x00FFFFFFu;
    }
    for (i = 0; i < 24; i++) {
        static const s8 dx[9] = { 0, 1, -1, 0, 0, 2, -2, 0, 0 }, dy[9] = { 0, 0, 0, 1, -1, 0, 0, 2, -2 };
        static const u8 a[9] = { 255, 120, 120, 120, 120, 36, 36, 36, 36 };
        s32 k, big;
        seed = seed * 1664525u + 1013904223u;
        x = (seed >> 8) & 63;
        y = (seed >> 16) & 63;
        big = (seed >> 24) & 3;
        for (k = 0; k < (big == 0 ? 9 : 5); k++) {
            u32 *p = &sparkle[((y + dy[k]) & 63) * 64 + ((x + dx[k]) & 63)];
            u32 v = (u32) a[k] * (big == 0 ? 255u : 170u) / 255u;
            if ((*p >> 24) < v) {
                *p = (v << 24) | 0x00FFFFFFu;
            }
        }
    }
    // Ripples: two sets of wavy bright lines crossing, the light the surface's ridges catch. Whole waves across the
    // texture, so it repeats without a seam.
    for (y = 0; y < 64; y++) {
        for (x = 0; x < 64; x++) {
            const float tau = 6.2831853f, fx = x / 64.0f, fy = y / 64.0f;
            float a1 = __builtin_fabsf(__builtin_sinf(tau * (2.0f * fx + 0.25f * __builtin_sinf(tau * fy))));
            float a2 = __builtin_fabsf(__builtin_sinf(tau * (3.0f * fy + 0.20f * __builtin_sinf(tau * 2.0f * fx))));
            float r1 = 1.0f - a1, r2 = 1.0f - a2, v;
            r1 = r1 * r1 * r1;
            r2 = r2 * r2 * r2;
            v = (r1 * r1 + r2 * r2) * 230.0f;
            ripple[y * 64 + x] = ((u32) (v > 255.0f ? 255.0f : v) << 24) | 0x00FFFFFFu;
        }
    }
    // The vignette: black, see-through in the middle, darker towards the corners (a little more top and bottom than
    // at the sides).
    for (y = 0; y < 64; y++) {
        for (x = 0; x < 64; x++) {
            float dx = (x + 0.5f) / 32.0f - 1.0f, dy = (y + 0.5f) / 32.0f - 1.0f;
            float r = __builtin_sqrtf(dx * dx * 0.8f + dy * dy * 1.1f), k = (r - 0.55f) / 0.75f;
            k = k < 0.0f ? 0.0f : (k > 1.0f ? 1.0f : k);
            vignette[y * 64 + x] = (u32) (k * k * 150.0f) << 24;
        }
    }
    gx_texture_init(&sGxSparkleTex, sparkle, 64, GFX_WRAP_REPEAT);
    gx_texture_init(&sGxRippleTex, ripple, 64, GFX_WRAP_REPEAT);
    gx_texture_init(&sGxVignetteTex, vignette, 64, GFX_WRAP_CLAMP);
}

/* Once a walk frame, after gx_tex_frame (which read the settings). */
static NOINLINE void gx_fx_frame(void) {
    static const u8 sThreshold[3] = { 0, 170, 140 };
    s32 water = (gx_get(GX_SPARKLE) ? 1 : 0) | (gx_get(GX_RIPPLES) ? 2 : 0) | (gx_get(GX_REFLECT) ? 4 : 0);
    s32 want = 0;
    sGxBloom = gx_get(GX_BLOOM);
    sGxBoostBlur = gx_get(GX_BOOST_BLUR);
    sGxCinema = gx_get(GX_CINEMATIC);
    if ((water & 4) || sGxBoostBlur) {
        want |= 1;
    }
    if (sGxBloom) {
        want |= 2 | (sThreshold[sGxBloom] << 8) | (sBloomStrength[sGxBloom] << 16);
    }
    if (REF_ACTIVE() || UNLIKELY(sTracing)) {
        water = want = sGxBloom = sGxBoostBlur = sGxCinema = 0; // A compared or traced frame is the game's own
    }
    gGfxScreenWant = want;
    sGxWaterFx = water;
    sGxFxOn = water || sGxBloom || sGxBoostBlur || sGxCinema;
    sGxWater = FALSE;
    sGxWorldSeen = sGxPostDone = FALSE;
    sGxReflectTris = 0;
    if (sGxFxOn) {
        sGxFxStats[0]++;
        if (!sGxTexturesMade) {
            sGxFxCheck = plat_switch("DKR_GX_FX_CHECK", 0);
            sGxBoostShow = plat_switch("DKR_GX_BOOST_SHOW", 0) != 0;
            sGxFxBreak = sGxFxCheck == 2;
            gx_fx_textures();
        }
        if (sGxTexturesMade < 0) {
            sGxFxOn = sGxWaterFx = 0; // No memory for three small textures: nothing
            gGfxScreenWant = 0;
        }
    }
}

/* One texture times the vertex colour, its alpha times the vertex alpha: the state the passes start from. */
static void gx_state_init(GfxDrawState *st, GfxTexture *tex, u8 blend) {
    static const GfxCCEquation sTexShade = { GFX_CC_TEXEL0, GFX_CC_ZERO, GFX_CC_SHADE, GFX_CC_ZERO };
    static const GfxCCEquation sShade = { GFX_CC_ZERO, GFX_CC_ZERO, GFX_CC_ZERO, GFX_CC_SHADE };
    __builtin_memset(st, 0, sizeof(*st));
    st->combiner.numCycles = 1;
    st->combiner.rgb[0] = st->combiner.alpha[0] = tex != NULL ? sTexShade : sShade;
    st->blend = blend;
    st->textures[0] = tex;
}

/* A water pass's state: on the water's surface (tested against depth, never written), with the batch's culling and
 * scissor. */
static void gx_water_state(GfxDrawState *st, GfxTexture *tex, u8 blend) {
    gx_state_init(st, tex, blend);
    st->depthTest = 1;
    st->decal = 1;
    st->cullMode = sBatchState.cullMode;
    __builtin_memcpy(st->scissor, sBatchState.scissor, sizeof(st->scissor));
}

/* The frame's count times a speed, as a fraction of a texture (0..1), so a scroll never loses precision. */
static inline float gx_scroll(u32 speed) {
    return (float) (((u32) sFrameCount * speed) & 0xFFFF) * (1.0f / 65536.0f);
}

/* Sparkles (bit 0) or ripples (bit 1): the batch's triangles again with their texture coordinates scaled and moved. */
static void gx_water_layer(GfxTexture *tex, float scale, float du, float dv, u32 rgb, u32 alpha) {
    GfxDrawState st;
    s32 i, fog = sBatchState.fogEnabled;
    gx_water_state(&st, tex, GFX_BLEND_ADD);
    for (i = 0; i < sBatchVertices; i++) {
        GfxVertex *v = &sGxVerts[i];
        *v = sBatchVerts[i];
        v->u0 = v->u0 * scale + du;
        v->v0 = v->v0 * scale + dv;
        v->r = (u8) rgb;
        v->g = (u8) (rgb >> 8);
        v->b = (u8) (rgb >> 16);
        // Fogged water's vertex alpha is its fog factor: the layer fades into the fog with it.
        v->a = (u8) (fog ? alpha * (255u - sBatchVerts[i].a) / 255u : alpha);
    }
    gx_draw(&st, sGxVerts, sBatchVertices, sBatchIndices, sBatchCount);
    sGxFxStats[1]++;
}

/* The reflection's working vertex: clip space, and the fog factor. */
typedef struct GxRVert {
    float x, y, z, w, fog;
} GxRVert;

static void gx_reflect_flush(void) {
    if (sGxTris > 0) {
        gx_draw(&sGxState, sGxVerts, sGxTris * 3, sGxIndices, sGxTris);
        sGxFxStats[2]++;
        sGxFxStats[3] += (u32) sGxTris;
        sGxReflectTris += (u32) sGxTris;
        sGxTris = 0;
    }
}

/*
 * DKR_GX_FX_CHECK=1 (rule K6; 2 breaks it: gx_reflect_tri cuts nothing): a finished piece's mapping measured where it
 * is worst, in its middle. The GPU blends the corners' picture coordinates in perspective; the reflection wants the
 * place on the screen mirrored. The two may be GX_REFLECT_ERROR apart along each edge, so more than twice that in
 * the middle of a piece on the screen is a piece the cutting missed. Reported as the "gx reflections" check.
 */
static COLD NOINLINE void gx_reflect_check(const GxRVert *tri) {
    float sx = 0.0f, sy = 0.0f, sq = 0.0f, px = 0.0f, py = 0.0f, ex, ey;
    s32 k, wrong;
    for (k = 0; k < 3; k++) {
        float q = 1.0f / tri[k].w, xn = tri[k].x * q, yn = tri[k].y * q;
        if (xn < -1.0f || xn > 1.0f || yn < -1.0f || yn > 1.0f) {
            return; // Partly off the screen: its corners' coordinates are clamped, and what is seen of it is less
        }
        sx += xn;
        sy += yn;
        // (The mirrored y is the horizon's line less y, both linear on the screen: y itself measures the error.)
        px += xn * q;
        py += yn * q;
        sq += q;
    }
    ex = (px / sq - sx / 3.0f) * 200.0f;
    ey = (py / sq - sy / 3.0f) * 120.0f;
    wrong = ex * ex + ey * ey > 4.0f * GX_REFLECT_ERROR * GX_REFLECT_ERROR;
    sGxFxChecked++;
    sGxFxWrong += (u32) wrong;
    plat_check_report("gx reflections", wrong);
}

/* A finished piece: each corner looks up the picture at its own place mirrored about the horizon. */
static void gx_reflect_emit(const GxRVert *tri, s32 strength) {
    s32 k;
    if (sGxTris >= GX_FX_TRIS) {
        gx_reflect_flush();
    }
    if (UNLIKELY(sGxFxCheck)) {
        gx_reflect_check(tri);
    }
    for (k = 0; k < 3; k++) {
        GfxVertex *v = &sGxVerts[sGxTris * 3 + k];
        const GxRVert *p = &tri[k];
        float xn = p->x / p->w, yn = p->y / p->w, yh = -(sGxHorizonX * xn + sGxHorizonC);
        float below = yh - yn, ym = yh + below, fade, top;
        // Strongest at the horizon, where the water is seen at a shallow angle, gone 0.9 of the half screen below it;
        // and gone before the mirrored place reaches the top of the picture, where the HUD is.
        fade = 1.0f - below * (1.0f / 0.9f);
        top = (0.74f - ym) * (1.0f / 0.3f);
        fade = fade < top ? fade : top;
        fade = fade < 0.0f ? 0.0f : (fade > 1.0f ? 1.0f : fade);
        fade *= 1.0f - p->fog * (1.0f / 255.0f);
        v->x = p->x;
        v->y = p->y;
        v->z = p->z;
        v->w = p->w;
        xn = xn < -1.0f ? -1.0f : (xn > 1.0f ? 1.0f : xn);
        ym = ym < -1.0f ? -1.0f : (ym > 1.0f ? 1.0f : ym);
        v->u0 = (xn * 0.5f + 0.5f) * ((float) GFX_SCREEN_W / GFX_SCREEN_TEX_W);
        v->v0 = (0.5f - ym * 0.5f) * ((float) GFX_SCREEN_H / GFX_SCREEN_TEX_H);
        v->u1 = v->v1 = 0.0f;
        v->r = 225;
        v->g = 238;
        v->b = 255; // A touch of blue: water doesn't mirror every colour alike
        v->a = (u8) (fade * (float) strength);
        sGxIndices[sGxTris * 3 + k] = (u16) (sGxTris * 3 + k);
    }
    sGxTris++;
}

/* How far off (in screen pixels) the picture would be in the middle of an edge drawn in one piece: the screen is
 * linear in x / w, the GPU's mapping in what the corners hold, and they part most where w is the two ends' geometric
 * mean. 0 when the ends are the same distance away. */
static inline float gx_edge_error(const GxRVert *a, const GxRVert *b) {
    float sa = __builtin_sqrtf(a->w), sb = __builtin_sqrtf(b->w);
    float dx = (a->x / a->w - b->x / b->w) * 200.0f, dy = (a->y / a->w - b->y / b->w) * 120.0f;
    float part = (sa - sb) / (sa + sb);
    return __builtin_fabsf(part) * __builtin_sqrtf(dx * dx + dy * dy);
}

static inline void gx_edge_cut(const GxRVert *a, const GxRVert *b, GxRVert *out) {
    float sa = __builtin_sqrtf(a->w), sb = __builtin_sqrtf(b->w), t = sa / (sa + sb);
    out->x = a->x + (b->x - a->x) * t;
    out->y = a->y + (b->y - a->y) * t;
    out->z = a->z + (b->z - a->z) * t;
    out->w = a->w + (b->w - a->w) * t;
    out->fog = a->fog + (b->fog - a->fog) * t;
}

/*
 * One water triangle (in front of GX_REFLECT_NEAR): cut at every edge whose error is over GX_REFLECT_ERROR, again and
 * again. Whether an edge is cut, and where, depends on its two ends alone, so the triangles on its two sides cut it
 * alike and no gap opens between them.
 */
static void gx_reflect_tri(const GxRVert *first, s32 strength) {
    struct {
        GxRVert v[3];
        s32 depth;
    } stack[GX_REFLECT_DEPTH * 3 + 4], cur;
    s32 top = 0, k;
    __builtin_memcpy(stack[0].v, first, sizeof(stack[0].v));
    stack[0].depth = 0;
    top = 1;
    while (top > 0) {
        GxRVert mid[3];
        s32 cut = 0, outside[4] = { 0, 0, 0, 0 };
        cur = stack[--top];
        for (k = 0; k < 3; k++) {
            const GxRVert *p = &cur.v[k];
            outside[0] += p->x > p->w;
            outside[1] += p->x < -p->w;
            outside[2] += p->y > p->w;
            outside[3] += p->y < -p->w;
        }
        if (outside[0] == 3 || outside[1] == 3 || outside[2] == 3 || outside[3] == 3) {
            continue; // Off the screen
        }
        if (cur.depth < GX_REFLECT_DEPTH && sGxReflectTris + (u32) sGxTris < GX_REFLECT_FRAME_TRIS && !sGxFxBreak) {
            for (k = 0; k < 3; k++) {
                if (gx_edge_error(&cur.v[k], &cur.v[(k + 1) % 3]) > GX_REFLECT_ERROR) {
                    gx_edge_cut(&cur.v[k], &cur.v[(k + 1) % 3], &mid[k]);
                    cut |= 1 << k;
                }
            }
        }
        if (cut == 0) {
            gx_reflect_emit(cur.v, strength);
            continue;
        }
        // The pieces, each keeping the triangle's winding. mid[k] lies on the edge from corner k to corner k + 1.
#define GX_PUSH(a, b, c)                                                                                               \
    do {                                                                                                               \
        stack[top].v[0] = (a);                                                                                         \
        stack[top].v[1] = (b);                                                                                         \
        stack[top].v[2] = (c);                                                                                         \
        stack[top++].depth = cur.depth + 1;                                                                            \
    } while (0)
        if (cut == 7) {
            GX_PUSH(cur.v[0], mid[0], mid[2]);
            GX_PUSH(mid[0], cur.v[1], mid[1]);
            GX_PUSH(mid[2], mid[1], cur.v[2]);
            GX_PUSH(mid[0], mid[1], mid[2]);
        } else {
            // One or two edges: turned so that edge 0 is cut (and edge 2 isn't, when only two are).
            s32 r = (cut == 1 || cut == 3) ? 0 : ((cut == 2 || cut == 6) ? 1 : 2);
            const GxRVert a = cur.v[r], b = cur.v[(r + 1) % 3], c = cur.v[(r + 2) % 3];
            const GxRVert mab = mid[r], mbc = mid[(r + 1) % 3];
            if (cut & (1 << ((r + 1) % 3))) {
                GX_PUSH(a, mab, c);
                GX_PUSH(mab, mbc, c);
                GX_PUSH(mab, b, mbc);
            } else {
                GX_PUSH(a, mab, c);
                GX_PUSH(mab, b, c);
            }
        }
#undef GX_PUSH
    }
}

/* Reflections (bit 2): each of the batch's triangles, cut by the plane in front of the camera, then gx_reflect_tri. */
static void gx_water_reflect(void) {
    s32 strength = gx_get(GX_REFLECT) >= 2 ? 170 : 115, t, k, fog = sBatchState.fogEnabled;
    if (!sGxHorizonOk || gGfxScreenReady == 0) {
        return;
    }
    gx_water_state(&sGxState, &gGfxScreenTex, GFX_BLEND_ALPHA);
    sGxTris = 0;
    for (t = 0; t < sBatchCount; t++) {
        GxRVert in[3], poly[4];
        s32 n = 0;
        for (k = 0; k < 3; k++) {
            const GfxVertex *v = &sBatchVerts[sBatchIndices[t * 3 + k]];
            in[k].x = v->x;
            in[k].y = v->y;
            in[k].z = v->z;
            in[k].w = v->w;
            in[k].fog = fog ? (float) v->a : 0.0f;
        }
        for (k = 0; k < 3; k++) {
            const GxRVert *a = &in[k], *b = &in[(k + 1) % 3];
            if (a->w >= GX_REFLECT_NEAR) {
                poly[n++] = *a;
            }
            if ((a->w >= GX_REFLECT_NEAR) != (b->w >= GX_REFLECT_NEAR)) {
                float s = (GX_REFLECT_NEAR - a->w) / (b->w - a->w);
                GxRVert *p = &poly[n++];
                p->x = a->x + (b->x - a->x) * s;
                p->y = a->y + (b->y - a->y) * s;
                p->z = a->z + (b->z - a->z) * s;
                p->w = GX_REFLECT_NEAR;
                p->fog = a->fog + (b->fog - a->fog) * s;
            }
        }
        if (n >= 3) {
            gx_reflect_tri(poly, strength);
        }
        if (n == 4) {
            const GxRVert second[3] = { poly[0], poly[2], poly[3] };
            gx_reflect_tri(second, strength);
        }
    }
    gx_reflect_flush();
    if (sGxReflectTris >= GX_REFLECT_FRAME_TRIS) {
        sGxFxStats[4]++;
    }
}

/* From flush_cpu_batch, after a water batch was drawn (sGxWater and a water effect on): its extra passes. */
static NOINLINE void gx_water_passes(void) {
    if (sBatchState.flat || sBatchCount <= 0 || sBatchVertices > GX_FX_TRIS * 3) {
        return;
    }
    if (sGxWaterFx & 4) {
        gx_water_reflect(); // First: the lights below are added on top of what the water mirrors
    }
    if (sGxWaterFx & 2) {
        gx_water_layer(&sGxRippleTex, 2.0f, gx_scroll(131), 1.0f - gx_scroll(89), 0xFFE6C8u, 40);
    }
    if (sGxWaterFx & 1) {
        gx_water_layer(&sGxSparkleTex, 3.0f, 1.0f - gx_scroll(211), gx_scroll(157), 0xD6F4FFu, 210);
    }
}

/*
 * The water's horizon on the screen, from the matrix in force when the water's tag comes (the track's: world space to
 * clip space). The points at infinity along the world's x and z axes are that matrix's rows 0 and 2; with the viewport
 * folded in as the vertices have it, the line through them is the horizon (their cross product). Not found when the
 * camera is rolled right over, or looks straight down.
 */
static void gx_horizon(void) {
    float(*m)[4] = g.matrices[g.curMatrix];
    Viewport vp;
    float a[3], b[3], l[3];
    viewport_init(&vp);
    a[0] = m[0][0] * vp.scaleX + m[0][3] * vp.transX;
    a[1] = m[0][1] * vp.scaleY + m[0][3] * vp.transY;
    a[2] = m[0][3];
    b[0] = m[2][0] * vp.scaleX + m[2][3] * vp.transX;
    b[1] = m[2][1] * vp.scaleY + m[2][3] * vp.transY;
    b[2] = m[2][3];
    l[0] = a[1] * b[2] - a[2] * b[1];
    l[1] = a[2] * b[0] - a[0] * b[2];
    l[2] = a[0] * b[1] - a[1] * b[0];
    sGxHorizonOk = __builtin_fabsf(l[1]) > 4.0f * __builtin_fabsf(l[0]) && __builtin_fabsf(l[1]) > 1e-12f;
    if (sGxHorizonOk) {
        sGxHorizonX = l[0] / l[1];
        sGxHorizonC = l[2] / l[1];
        if (sGxHorizonC > 1.5f || sGxHorizonC < -1.5f) {
            sGxHorizonOk = FALSE; // Far off the screen: looking up at the sky or down at the water
        }
    }
}

/* A screen-sized rectangle as two triangles, the picture's (u0, v0)-(u1, v1) across it, one colour. */
static void gx_screen_quad(const GfxDrawState *st, float u0, float v0, float u1, float v1, u32 rgba) {
    static const u16 sIdx[6] = { 0, 1, 2, 2, 1, 3 };
    GfxVertex v[4];
    s32 i;
    for (i = 0; i < 4; i++) {
        __builtin_memset(&v[i], 0, sizeof(v[i]));
        v[i].x = (i & 1) ? 1.0f : -1.0f;
        v[i].y = (i & 2) ? -1.0f : 1.0f;
        v[i].w = 1.0f;
        v[i].u0 = (i & 1) ? u1 : u0;
        v[i].v0 = (i & 2) ? v1 : v0;
        v[i].r = (u8) rgba;
        v[i].g = (u8) (rgba >> 8);
        v[i].b = (u8) (rgba >> 16);
        v[i].a = (u8) (rgba >> 24);
    }
    gx_draw(st, v, 4, sIdx, 2);
}

/* The boost blur: the last picture a little larger, as eight triangles round the middle of the screen, see-through
 * at the rim and clear in the middle, so the kart stays sharp and the edges streak. */
static void gx_boost_ring(const GfxDrawState *st, float zoom, u32 alpha) {
    static const s8 sRimX[8] = { -1, 0, 1, 1, 1, 0, -1, -1 }, sRimY[8] = { 1, 1, 1, 0, -1, -1, -1, 0 };
    const float su = 0.5f * GFX_SCREEN_W / GFX_SCREEN_TEX_W, sv = 0.5f * GFX_SCREEN_H / GFX_SCREEN_TEX_H;
    GfxVertex v[9];
    u16 idx[24];
    s32 i;
    __builtin_memset(v, 0, sizeof(v));
    for (i = 0; i < 9; i++) {
        float x = i < 8 ? sRimX[i] : 0.0f, y = i < 8 ? sRimY[i] : 0.0f;
        v[i].x = x;
        v[i].y = y;
        v[i].w = 1.0f;
        v[i].u0 = su + x / zoom * su;
        v[i].v0 = sv - y / zoom * sv;
        v[i].r = v[i].g = v[i].b = 255;
        v[i].a = (u8) (i < 8 ? alpha : 0);
    }
    for (i = 0; i < 8; i++) {
        idx[i * 3] = 8;
        idx[i * 3 + 1] = (u16) i;
        idx[i * 3 + 2] = (u16) ((i + 1) & 7);
    }
    gx_draw(st, v, 9, idx, 8);
}

/* The screen effects, once a frame: when the HUD's first tag comes after the 3D scene (so the HUD stays as it is), or
 * at the frame's end when none came. */
static NOINLINE void gx_post(void) {
    GfxDrawState st;
    s32 boost = sGxBoostShow ? 255 : gGxBoost;
    sGxPostDone = TRUE;
    flush_batch();
    sGxFxStats[5]++;
    if (sGxBoostBlur && boost > 0 && gGfxScreenReady != 0) {
        static const GfxCCEquation sTexAlphaShade = { GFX_CC_ZERO, GFX_CC_ZERO, GFX_CC_ZERO, GFX_CC_SHADE };
        gx_state_init(&st, &gGfxScreenTex, GFX_BLEND_ALPHA);
        st.combiner.alpha[0] = sTexAlphaShade; // (The picture has no alpha of its own)
        st.flat = 1;
        st.scissor[2] = GFX_SCREEN_WIDTH;
        st.scissor[3] = GFX_SCREEN_HEIGHT;
        gx_boost_ring(&st, 1.05f, (u32) (120 * boost / 255));
        gx_boost_ring(&st, 1.12f, (u32) (80 * boost / 255));
    }
    if (sGxBloom && gGfxScreenReady != 0) {
        static const GfxCCEquation sAlphaShade = { GFX_CC_ZERO, GFX_CC_ZERO, GFX_CC_ZERO, GFX_CC_SHADE };
        gx_state_init(&st, &gGfxGlowTex, GFX_BLEND_ADD);
        st.combiner.alpha[0] = sAlphaShade;
        st.flat = 1;
        st.scissor[2] = GFX_SCREEN_WIDTH;
        st.scissor[3] = GFX_SCREEN_HEIGHT;
        gx_screen_quad(&st, 0.0f, 0.0f, (float) GFX_GLOW_W / GFX_GLOW_TEX_W, (float) GFX_GLOW_H / GFX_GLOW_TEX_H,
                       0x00FFFFFFu | ((u32) sBloomStrength[sGxBloom] << 24));
    }
    if (sGxCinema) {
        // Contrast about the middle: out = in * (1 + g) - g / 2, g = 50 / 255.
        gx_state_init(&st, NULL, GFX_BLEND_GAIN);
        st.flat = 1;
        st.scissor[2] = GFX_SCREEN_WIDTH;
        st.scissor[3] = GFX_SCREEN_HEIGHT;
        gx_screen_quad(&st, 0.0f, 0.0f, 0.0f, 0.0f, 0xFF323232u);
        st.blend = GFX_BLEND_SUB;
        gx_screen_quad(&st, 0.0f, 0.0f, 0.0f, 0.0f, 0xFF191919u);
        gx_state_init(&st, &sGxVignetteTex, GFX_BLEND_ALPHA);
        st.flat = 1;
        st.scissor[2] = GFX_SCREEN_WIDTH;
        st.scissor[3] = GFX_SCREEN_HEIGHT;
        gx_screen_quad(&st, 0.0f, 0.0f, 1.0f, 1.0f, 0xFF000000u);
    }
}

/* From kind_switch while an effect is on: the water's tag bit, and the screen effects' moment. */
static NOINLINE void gx_fx_kind(u32 tag) {
    u32 kind = tag & (PROF_KINDS - 1);
    s32 water = (tag >> 12) & 1;
    if (water != sGxWater) {
        flush_batch(); // The batch so far is (or isn't) water
        sGxWater = water;
        if (water && (sGxWaterFx & 4)) {
            gx_horizon();
        }
    }
    if (kind == PORT_DRAW_TRACK || kind == PORT_DRAW_SKY) {
        sGxWorldSeen = TRUE;
    } else if (kind == PORT_DRAW_HUD && sGxWorldSeen && !sGxPostDone && (sGxBloom | sGxBoostBlur | sGxCinema)) {
        if (sTrackPending) {
            track_flush();
        }
        gx_post();
    }
}

/* The frame's end (before the last flush): the screen effects, if no HUD tag came after the 3D scene. */
static NOINLINE void gx_fx_frame_end(void) {
    if (sGxWorldSeen && !sGxPostDone && (sGxBloom | sGxBoostBlur | sGxCinema)) {
        gx_post();
    }
    if (sGxFxOn && sFrameCount % 600 == 0) {
        plat_log("gx effects: %u frames, %u water layers, %u reflection draws (%u triangles, %u frames at the cap), "
                 "%u frames with screen effects; picture ready %d",
                 (unsigned) sGxFxStats[0], (unsigned) sGxFxStats[1], (unsigned) sGxFxStats[2],
                 (unsigned) sGxFxStats[3], (unsigned) sGxFxStats[4], (unsigned) sGxFxStats[5], (int) gGfxScreenReady);
        if (sGxFxCheck) {
            plat_log("gx reflections check: %u pieces measured, %u wrong%s", (unsigned) sGxFxChecked,
                     (unsigned) sGxFxWrong, sGxFxBreak ? " (broken on purpose, DKR_GX_FX_CHECK=2)" : "");
        }
    }
}
