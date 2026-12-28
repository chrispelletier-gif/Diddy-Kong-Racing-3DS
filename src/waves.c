#include "waves.h"
#include "camera.h"
#include "macros.h"
#include "math_util.h"
#include "memory.h"
#include "objects.h"
#include "PRinternal/viint.h"
#include "printf.h"
#include "racer.h"
#include "textures_sprites.h"
#include "tracks.h"
#include "types.h"
#include <ultra64.h>
#ifdef TARGET_PORT
#include "plat/plat.h"
#ifdef TARGET_PORT
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#endif
#include "port_drawtag.h"
static void port_wave_snapshot(void);
static void port_wave_forget(void);
static Gfx *port_wave_tag(s32 block, s32 quadrant, s32 viewportID, Vertex *verts);
static void port_wave_tag_end(Gfx *data);
static s32 sPortWavesFrame; // This waves_render leaves the tiles' heights to the renderer (DKR_WAVE_SHADER)
static s32 sWaveColourStart[26]; // D_8012A5E8's unk8 as this waves_render started
static void water_kit_table(s32 start);
static void water_kit_advance(s32 updateRate);
static void wave_tris_fresh(void);
static s32 water_kit_draw(s32 waveMat, s32 viewportID);
static s32 sWaterKit;      // DKR_WATER_KIT as the level loaded (see water_kit_draw)
static s32 sWaterKitCheck; // DKR_WATER_KIT_CHECK as the level loaded
static s32 sWaveTrisStale; // The current buffer's texture coordinates have yet to be made (wave_tris_fresh)
static s32 sWaveTrisOnly;  // waves_update only makes them
static s32 sWaveHeightOff; // Entries gWaveHeightTable is ahead of its memory (water_kit_table; 0 without the kit)
#endif

/************ .data ************/

f32 *gWaveHeightTable = NULL;     // indexed by values of gWaveHeightIndices
Vec2s *gWaveHeightIndices = NULL; // holds some sort of index?
TexCoords *gWaveUVTable = NULL;
f32 *D_800E304C[9] = { NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL };

Vertex *gWaveVertices[FRAME_BUFFERS * 2];
Triangle *gWaveTriangles[FRAME_BUFFERS * 2];
#ifdef TARGET_PORT
/*
 * P79 L3 (DKR_WAVE_PACK, port_drawtag.h port_wave_pack): a tile's strip rows drawn as one record per group of rows
 * (as many as fit 64 vertices) instead of one record a row. Row j's triangles are gWaveTriangles' with each vertex
 * index moved by (j % rows a group) rows of vertices, so a group's record reads its vertices from its first row's.
 * Made again whenever waves_update writes a buffer's texture coordinates (gWavePackedOk: made since).
 */
static Triangle *gWavePacked[FRAME_BUFFERS * 2];
static u8 gWavePackedOk[FRAME_BUFFERS * 2];

#endif
Triangle D_800E3090[FRAME_BUFFERS * 2] = {
    { { { BACKFACE_DRAW, 0, 2, 1 } }, { { { 0, 0 } } }, { { { 0, 0 } } }, { { { 0, 0 } } } },
    { { { BACKFACE_DRAW, 1, 2, 3 } }, { { { 0, 0 } } }, { { { 0, 0 } } }, { { { 0, 0 } } } },
    { { { BACKFACE_DRAW, 0, 2, 1 } }, { { { 0, 0 } } }, { { { 0, 0 } } }, { { { 0, 0 } } } },
    { { { BACKFACE_DRAW, 1, 2, 3 } }, { { { 0, 0 } } }, { { { 0, 0 } } }, { { { 0, 0 } } } },
#ifdef TARGET_PORT
    { { { BACKFACE_DRAW, 0, 2, 1 } }, { { { 0, 0 } } }, { { { 0, 0 } } }, { { { 0, 0 } } } },
    { { { BACKFACE_DRAW, 1, 2, 3 } }, { { { 0, 0 } } }, { { { 0, 0 } } }, { { { 0, 0 } } } },
#endif
};

TextureHeader *gWaveTextureHeader = NULL;
s32 *D_800E30D4 = NULL; // indexed by gWaveModel.unkC
LevelModel_Alternate *gWaveModel = NULL;
s32 gVisibleWaveTiles = 0; // Tracks an index into gWaveBlockIDs
s16 *D_800E30E0 = NULL;    // Points to either D_800E30E8 or D_800E3110 and is used for D_800E30D4
s16 *D_800E30E4 = NULL;    // Points to either D_800E30FC or D_800E3144 and is used to index D_800E304C

s16 D_800E30E8[10] = { 1, 2, 3, 4, 5, 6, 7, 8, 9, 0 };

s16 D_800E30FC[10] = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 0 };

s16 D_800E3110[26] = { 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 0 };

s16 D_800E3144[26] = { 0, 1, 1, 1, 2, 3, 4, 4, 4, 5, 3, 4, 4, 4, 5, 3, 4, 4, 4, 5, 6, 7, 7, 7, 8, 0 };

u8 *D_800E3178 = NULL;
s32 gWaveTileTotal = 0; // some sort of count? Relative to gWaveController.subdivisions
LevelHeader_70 *D_800E3180 = NULL;
unk800E3184 *D_800E3184 = NULL; // tracks an index into gWaveGenList
s32 gWaveGenCount = 0;      // counter for something, incremented in wavegen_register, decremented in wavegen_destroy
s32 gWaveTileGridCount = 0; // used in mempool_alloc_safe size calculation, multiplied with 8
WaveGen *gWaveGenList = NULL;
Object **gWaveGenObjs = NULL; // might be a length of 32
Object *gWaveGeneratorObj = NULL;

/*******************************/

/************ .rodata ************/

const char D_800E9160[] = "\nCouldn't find a block to pick wave details from.\nUsing block 0 as default.";
const char D_800E91AC[] = "\n\nBlock may be specified using 'P' on water group node.";

/*********************************/

/************ .bss ************/

Gfx *gWaveDL;
Mtx *gWaveMtx;
WaveControl gWaveController; // holds lots of control information used in this file
s32 gWaveVertexFlip;         // either 1 or 0, toggled in waves_update, used to index vertices and triangles
f32 gWaveLowerY;             // is set to lowest value of gWaveHeightTable
f32 gWaveUpperY;             // is set to highest value of gWaveHeightTable
UNUSED s32 D_8012A024;
Vertex D_8012A028[FRAME_BUFFERS][4]; // stores values of gWaveVertices to be used in waves_render
s32 gWavePlayerCount;    // controls whether 2 or 4 items are used in gWaveVertices / gWaveTriangles
TriangleBatchInfo *gWaveBatch;
TextureHeader *gWaveTexture;
s32 gWaveUVBaseX;      // u value for gWaveUVTable
s32 gWaveUVBaseY;      // v value for gWaveUVTable
s32 gWaveUVStepX;      // is added onto u of gWaveUVBaseX, is multiplied with texture width
s32 gWaveUVStepY;      // is added onto v of gWaveUVBaseX, is multiplied with texture height
s32 gWaveTexUVMaskX;   // bitmask / something width (related to texture)
s32 gWaveTexUVMaskY;   // bitmask / something height (related to texture)
s32 gWaveTexAnimFrame; // stores / relates to frameAdvanceDelay, used in waves_render
f32 gWaveBoundingBoxW; // copy of gWaveBoundingBoxDiffX
f32 gWaveBoundingBoxH; // copy of gWaveBoundingBoxDiffZ
s32 gWaveBoundingBoxDiffX;
s32 gWaveBoundingBoxDiffZ;
s32 gWaveBoundingBoxX1;
s32 gWaveBoundingBoxZ1;
f32 gWaveVtxStepX;      // some sort of ratio for x
f32 gWaveVtxStepZ;      // some sort of ratio for z
s32 gWaveBlockBoundsX1; // level bounding box x1
s32 gWaveBlockBoundsZ1; // level bounding box x2
s32 gWaveBlockBoundsX2; // level bounding box z1
s32 gWaveBlockBoundsZ2; // level bounding box x2
s32 gWaveBlockPosX;     // copy of gWaveBoundingBoxX1
s32 gWaveBlockPosZ;     // copy of gWaveBoundingBoxZ1
s32 gWaveTileCountX;    // used in mempool_alloc_safe size calculation
s32 gWaveTileCountZ;    // used in mempool_alloc_safe size calculation
s32 gNumberOfLevelSegments;
s32 D_8012A0E8[64];
s16 gWaveBlockIDs[512]; // used to index gWaveModel and as arg0 for func_800B92F4 and func_800B97A8
#ifdef AVOID_UB
// The code indexes D_8012A5E8 past its end into D_8012A600, so keep them as one array.
unk8012A5E8 D_8012A5E8[2 + 24];
#define D_8012A600 (*(unk8012A5E8(*)[24]) & D_8012A5E8[2])
#else
unk8012A5E8 D_8012A5E8[2];
unk8012A5E8 D_8012A600[24];
#endif
f32 gWavePowerBase;
f32 gWaveMagnitude;
s32 gWavePowerDivisor;

/*****************************/

#define FREE_MEM(mem)          \
    tempMem = (s32 *) mem;     \
    if (tempMem != NULL) {     \
        mempool_free(tempMem); \
        mem = NULL;            \
    }
#define FREE_TEX(tex)      \
    tempTex = tex;         \
    if (tempTex != NULL) { \
        tex_free(tempTex); \
        tex = NULL;        \
    }

/**
 * Free all Wavegen data from memory.
 * Has safety checks to ensure what it's freeing exists, first.
 */
#ifdef TARGET_PORT
static s32 wave_pack_group(void) {
    s32 rows = 64 / (gWaveController.subdivisions + 1) - 1;
    return rows > gWaveController.subdivisions ? gWaveController.subdivisions : rows;
}

static void wave_pack_build(s32 buf) {
    s32 sub = gWaveController.subdivisions, group = wave_pack_group(), j, t, n = sub << 1;
    Triangle *dst = gWavePacked[buf];
    const Triangle *src = gWaveTriangles[buf];
    if (dst == NULL || group < 1) {
        return;
    }
    for (j = 0; j < sub; j++) {
        s32 add = (j % group) * (sub + 1);
        for (t = 0; t < n; t++) {
            Triangle *d = &dst[j * n + t];
            *d = src[j * n + t];
            d->vi0 += add;
            d->vi1 += add;
            d->vi2 += add;
        }
    }
    gWavePackedOk[buf] = TRUE;
}

/* A tile's strips (its vertices from vtx) as records of a group of rows each. FALSE: not packed, draw them row by row. */
static s32 wave_pack_draw(s32 buf, s32 waveMat, Vertex *vtx) {
    s32 sub = gWaveController.subdivisions, group = wave_pack_group(), j;
    if (waveMat < 0 || group < 1 || !gWavePackedOk[buf] || !port_wave_pack()) {
        return FALSE;
    }
    for (j = 0; j < sub; j += group) {
        s32 rows = (sub - j) < group ? (sub - j) : group;
        // (DKR_WAVE_PACK=2: each record's last row left out, rule K6's break for the host frame test)
        s32 drawn = (port_wave_pack() == 2 && rows > 1) ? rows - 1 : rows;
        port_native_record(&gWaveDL, waveMat, &vtx[j * (sub + 1)], (rows + 1) * (sub + 1),
                           &gWavePacked[buf][j * (sub << 1)], drawn * (sub << 1), 1, 1);
    }
    return TRUE;
}
#endif

void waves_free(void) {
    TextureHeader *tempTex;
    s32 *tempMem;
#ifdef TARGET_PORT
    water_kit_table(FALSE);
#endif
    FREE_MEM(gWaveHeightTable);
    FREE_MEM(gWaveHeightIndices);
    FREE_MEM(gWaveUVTable);
    FREE_MEM(D_800E304C[0]);
    FREE_MEM(gWaveVertices[0]);
    FREE_MEM(gWaveTriangles[0]);
#ifdef TARGET_PORT
    FREE_MEM(gWavePacked[0]);
    __builtin_memset(gWavePacked, 0, sizeof(gWavePacked));
    __builtin_memset(gWavePackedOk, 0, sizeof(gWavePackedOk));
#endif
    FREE_TEX(gWaveTextureHeader);
    FREE_MEM(D_800E30D4);
    FREE_MEM(gWaveModel);
    FREE_MEM(D_800E3178);
    gWaveGenList = NULL;
    gWaveGenObjs = NULL;
    D_800E3184 = NULL;
    gWaveGenCount = 0;
#ifdef TARGET_PORT
    port_wave_forget();
#endif
}

/**
 * Allocates and sets up pointers for all wave geometry and data.
 * Allocates a set for each viewport, up to 2.
 * Calls waves_free as a precautionary.
 */
void waves_alloc(void) {
    s32 temp;
    s32 allocSize;
    s32 i;

    waves_free();
#ifdef TARGET_PORT
    sWaterKitCheck = PLAT_DEBUG_TOOLS ? plat_switch("DKR_WATER_KIT_CHECK", 0) : 0;
    sWaterKit = gWavePlayerCount != 2 && (plat_switch("DKR_WATER_KIT", 0) != 0 || sWaterKitCheck != 0);
    // The kit holds the table twice over, one copy after the other (water_kit_table)
    gWaveHeightTable =
        (f32 *) mempool_alloc_safe((gWaveController.seedSize << sWaterKit) * sizeof(f32), COLOUR_TAG_CYAN);
#else
    gWaveHeightTable = (f32 *) mempool_alloc_safe(gWaveController.seedSize * sizeof(f32), COLOUR_TAG_CYAN);
#endif
    gWaveHeightIndices = (Vec2s *) mempool_alloc_safe(
        (gWaveController.tileCount * sizeof(Vec2s *)) * gWaveController.tileCount, COLOUR_TAG_CYAN);
    gWaveUVTable = (TexCoords *) mempool_alloc_safe(((gWaveController.subdivisions + 1) * sizeof(TexCoords *)) *
                                                        (gWaveController.subdivisions + 1),
                                                    COLOUR_TAG_CYAN);
    allocSize = ((gWaveController.subdivisions + 1) << 2) * (gWaveController.subdivisions + 1);
    D_800E304C[0] = mempool_alloc_big(allocSize * ARRAY_COUNT(D_800E304C), COLOUR_TAG_CYAN);
    for (i = 1; i < ARRAY_COUNT(D_800E304C); i++) {
        D_800E304C[i] = (f32 *) (((u32) D_800E304C[0]) + (allocSize * i));
    }
    temp = (gWaveController.subdivisions + 1);
    allocSize = (temp * 250 * (gWaveController.subdivisions + 1));
    // One set of FRAME_BUFFERS copies for each player's viewport (set k is at index k * FRAME_BUFFERS).
    temp = gWavePlayerCount != 2 ? FRAME_BUFFERS : FRAME_BUFFERS * 2;
    gWaveVertices[0] = (Vertex *) mempool_alloc_big(allocSize * temp, COLOUR_TAG_CYAN);
    for (i = 1; i < temp; i++) {
        gWaveVertices[i] = (Vertex *) (((u32) gWaveVertices[0]) + allocSize * i);
    }
    allocSize = (gWaveController.subdivisions * 32) * gWaveController.subdivisions;
    gWaveTriangles[0] = (Triangle *) mempool_alloc_big(allocSize * temp, COLOUR_TAG_CYAN);
    for (i = 1; i < temp; i++) {
        gWaveTriangles[i] = (Triangle *) (((u32) gWaveTriangles[0]) + allocSize * i);
    }
#ifdef TARGET_PORT
    gWavePacked[0] = (Triangle *) mempool_alloc_big(allocSize * temp, COLOUR_TAG_CYAN);
    for (i = 0; i < FRAME_BUFFERS * 2; i++) {
        gWavePacked[i] = i < temp ? (Triangle *) (((u32) gWavePacked[0]) + allocSize * i) : NULL;
        gWavePackedOk[i] = FALSE;
    }
#endif
    gWaveTextureHeader = load_texture(gWaveController.textureId);
}

/**
 * Initialise wave controller variables using the level header.
 * Two player waves hardset the subdivision level to 4.
 */
void waves_init_header(LevelHeader *header) {
    if (gWavePlayerCount != 2) {
        gWaveController.subdivisions = header->waveSubdivisons;
    } else {
        gWaveController.subdivisions = 4;
    }
    gWaveController.tileCount = header->unk57;
    gWaveController.initSine[0].sineStep = header->waveSineStep0;
    gWaveController.initSine[0].height = header->waveSineHeight0 / 256.0f;
    gWaveController.initSine[0].sineBase = header->waveSineBase0 << 8;
    gWaveController.initSine[1].sineStep = header->waveSineStep1;
    gWaveController.initSine[1].height = header->waveSineHeight1 / 256.0f;
    gWaveController.initSine[1].sineBase = header->waveSineBase1 << 8;
    gWaveController.seedSize = header->waveSeedSize & ~1; // Always an even number.
    if (gWavePlayerCount != 2) {
        gWaveController.waveViewDist = header->waveViewDist;
    } else {
        gWaveController.waveViewDist = 3;
    }
    gWaveController.doubleDensity = header->waveDoubleDensity;
    gWaveController.textureId = header->waveTexID & 0xFFFF;
    gWaveController.uvScaleX = header->waveUVScaleX;
    gWaveController.uvScaleY = header->waveUVScaleY;
    gWaveController.uvScrollX = header->waveUVScrollX;
    gWaveController.uvScrollY = header->waveUVScrollY;
    gWaveController.magnitude = header->wavePower / 256.0f;
    gWaveController.unk44 = header->unk64 / 256.0f;
    gWaveController.unk48 = header->unk66 / 256.0f;
    gWaveController.xlu = header->wavesXlu;
}

void waves_init(LevelModel *model, LevelHeader *header, s32 playerCount) {
    s32 k;
    s32 sineVar2;
    s32 j_2;
    s32 var_s3;
    s32 var_s5;
    s32 sineVar1;
    s32 sineStep1;
    s32 i;
    s32 sineStep2;
    s32 j;
    s32 i_2;
    s32 var_t0;
    s32 var_v1;
    s32 var_t7;
    s32 var_a1;
    s32 var_t2;

    gWavePlayerCount = playerCount;
    waves_init_header(header);
    waves_alloc();
    func_800BBDDC(model, header);
    gWaveBoundingBoxW = gWaveBoundingBoxDiffX;
    gWaveBoundingBoxH = gWaveBoundingBoxDiffZ;
    gWaveVtxStepX = gWaveBoundingBoxW / gWaveController.subdivisions;
    gWaveVtxStepZ = gWaveBoundingBoxH / gWaveController.subdivisions;
    gWaveUVBaseX = 0;
    gWaveUVBaseY = 0;
    gWaveUVStepX = ((gWaveTexture->width * gWaveController.uvScaleX) * 32) / gWaveController.subdivisions;
    gWaveUVStepY = ((gWaveTexture->height * gWaveController.uvScaleY) * 32) / gWaveController.subdivisions;
    gWaveTexUVMaskX = (gWaveTexture->width * 32) - 1;
    gWaveTexUVMaskY = (gWaveTexture->height * 32) - 1;
    gWaveTexAnimFrame = 0;
    sineVar1 = gWaveController.initSine[0].sineBase;
    sineStep1 = (gWaveController.initSine[0].sineStep << 16) / gWaveController.seedSize;
    sineVar2 = gWaveController.initSine[1].sineBase;
    sineStep2 = (gWaveController.initSine[1].sineStep << 16) / gWaveController.seedSize;
    gWaveLowerY = 10000.0f;
    gWaveUpperY = -10000.0f;
    for (i_2 = 0; i_2 < gWaveController.seedSize; i_2++) {
        gWaveHeightTable[i_2] = (sins_f(sineVar1) * gWaveController.initSine[0].height) +
                                (gWaveController.initSine[1].height * sins_f(sineVar2));
        if (gWaveController.doubleDensity) {
            gWaveHeightTable[i_2] *= 2.0f;
        }
        if (gWaveHeightTable[i_2] < gWaveLowerY) {
            gWaveLowerY = gWaveHeightTable[i_2];
        }
        if (gWaveUpperY < gWaveHeightTable[i_2]) {
            gWaveUpperY = gWaveHeightTable[i_2];
        }
        sineVar1 += sineStep1;
        sineVar2 += sineStep2;
    };
    save_rng_seed();
    set_rng_seed('WAVF');

    var_s5 = 0;
    for (i_2 = 0; i_2 < gWaveController.tileCount; i_2++) {
        for (j_2 = 0; j_2 < gWaveController.tileCount; j_2++) {
            gWaveHeightIndices[var_s5].s[0] = rand_range(0, gWaveController.seedSize - 1);
            gWaveHeightIndices[var_s5].s[1] = rand_range(0, gWaveController.seedSize - 1);
            var_s5++;
        }
    }
#ifdef TARGET_PORT
    port_wave_snapshot(); // P65 rank 3: the indices as the level starts (the wave shader's meshes)
    water_kit_table(TRUE);
#endif
    var_s5 = 0;
    i_2 = 0;
    load_rng_seed();
    if (playerCount != 2) {
        playerCount = FRAME_BUFFERS;
    } else {
        playerCount = FRAME_BUFFERS * 2;
    }
    for (var_s3 = 0; var_s3 < 25; var_s3++) {
        if (0 <= gWaveController.subdivisions) {
            do {
                for (j_2 = 0; gWaveController.subdivisions >= j_2; j_2++) {
                    for (k = 0; k < playerCount; k++) {
                        gWaveVertices[k][var_s5].x = (j_2 * gWaveVtxStepX) + 0.5;
                        gWaveVertices[k][var_s5].z = (i_2 * gWaveVtxStepZ) + 0.5;
                        // this is only 0 for hot top volcano
                        if (gWaveController.xlu == FALSE) {
                            gWaveVertices[k][var_s5].r = 255;
                            gWaveVertices[k][var_s5].g = 255;
                            gWaveVertices[k][var_s5].b = 255;
                        } else {
                            gWaveVertices[k][var_s5].r = 0;
                            gWaveVertices[k][var_s5].g = 0;
                            gWaveVertices[k][var_s5].b = 0;
                        }
                        gWaveVertices[k][var_s5].a = 255;
                    }
                    var_s5++;
                }
                i_2++;
            } while (gWaveController.subdivisions >= i_2);
            i_2 = 0;
        }
    }

    var_s5 = 0;
    for (i_2 = 0; i_2 < gWaveController.subdivisions; i_2++) {
        for (j_2 = 0; j_2 < gWaveController.subdivisions; j_2++) {
            for (k = 0; k < playerCount; k++) {
                gWaveTriangles[k][var_s5].flags = BACKFACE_DRAW;
                gWaveTriangles[k][var_s5].vi0 = j_2;
                gWaveTriangles[k][var_s5].vi1 = (j_2 + gWaveController.subdivisions) + 1;
                gWaveTriangles[k][var_s5].vi2 = j_2 + 1;
                var_s5++;
                gWaveTriangles[k][var_s5].flags = BACKFACE_DRAW;
                gWaveTriangles[k][var_s5].vi0 = j_2 + 1;
                gWaveTriangles[k][var_s5].vi1 = (j_2 + gWaveController.subdivisions) + 1;
                gWaveTriangles[k][var_s5].vi2 = (j_2 + gWaveController.subdivisions) + 2;
                var_s5--;
            }
            var_s5 += 2;
        }
    }
    func_800BC6C8();

    var_s5 = (gWaveController.subdivisions + 1) * gWaveController.subdivisions;
    for (i = 0; i < ARRAY_COUNT(D_8012A028); i++) {
        D_8012A028[i][0].x = gWaveVertices[i][0].x;
        D_8012A028[i][0].y = 0;
        D_8012A028[i][0].z = gWaveVertices[i][0].z;
        D_8012A028[i][0].r = gWaveVertices[i][0].r;
        D_8012A028[i][0].g = gWaveVertices[i][0].g;
        D_8012A028[i][0].b = gWaveVertices[i][0].b;
        D_8012A028[i][0].a = gWaveVertices[i][0].a;

        D_8012A028[i][1].x = gWaveVertices[i][gWaveController.subdivisions].x;
        D_8012A028[i][1].y = 0;
        D_8012A028[i][1].z = gWaveVertices[i][gWaveController.subdivisions].z;
        D_8012A028[i][1].r = gWaveVertices[i][gWaveController.subdivisions].r;
        D_8012A028[i][1].g = gWaveVertices[i][gWaveController.subdivisions].g;
        D_8012A028[i][1].b = gWaveVertices[i][gWaveController.subdivisions].b;
        D_8012A028[i][1].a = gWaveVertices[i][gWaveController.subdivisions].a;

        D_8012A028[i][2].x = gWaveVertices[i][var_s5].x;
        D_8012A028[i][2].y = 0;
        D_8012A028[i][2].z = gWaveVertices[i][var_s5].z;
        D_8012A028[i][2].r = gWaveVertices[i][var_s5].r;
        D_8012A028[i][2].g = gWaveVertices[i][var_s5].g;
        D_8012A028[i][2].b = gWaveVertices[i][var_s5].b;
        D_8012A028[i][2].a = gWaveVertices[i][var_s5].a;

        D_8012A028[i][3].x = gWaveVertices[i][var_s5 + gWaveController.subdivisions].x;
        D_8012A028[i][3].y = 0;
        D_8012A028[i][3].z = gWaveVertices[i][var_s5 + gWaveController.subdivisions].z;
        D_8012A028[i][3].r = gWaveVertices[i][var_s5 + gWaveController.subdivisions].r;
        D_8012A028[i][3].g = gWaveVertices[i][var_s5 + gWaveController.subdivisions].g;
        D_8012A028[i][3].b = gWaveVertices[i][var_s5 + gWaveController.subdivisions].b;
        D_8012A028[i][3].a = gWaveVertices[i][var_s5 + gWaveController.subdivisions].a;
    }

    func_800BCC70(model);
    if (gWaveController.waveViewDist == 3) {
        D_800E30E0 = D_800E30E8;
        D_800E30E4 = D_800E30FC;
    } else {
        gWaveController.waveViewDist = 5;
        D_800E30E0 = D_800E3110;
        D_800E30E4 = D_800E3144;
    }
    gWaveGenCount = 0;
    gWavePowerDivisor = 0;
    gWaveGeneratorObj = NULL;
    gWaveVertexFlip = 0;
}

/**
 * Set wave visiblity variables to zero.
 */
#ifdef TARGET_PORT
/* v27: the first level segment whose wave tile is each tile (gWaveModel[i].unkC), so the visibility pass finds a
 * tile's segment without scanning every segment for every visible tile. Built on first use after the waves are set up
 * (the tiles are fixed from then on). Same first match as the scans. DKR_WAVES_OLD=1 scans as before. */
static s16 *sWaveTileFirst;
static s32 sWaveTileMapSize;
static s32 sWaveTileMapValid;

static s32 wave_tile_segment(s32 tile) {
    s32 i, count = gWaveTileCountX * gWaveTileCountZ;
    if (plat_switch("DKR_WAVES_OLD", 0)) {
        for (i = 0; i < gNumberOfLevelSegments; i++) {
            if (gWaveModel[i].unkC == tile) {
                return i;
            }
        }
        return -1;
    }
    if (!sWaveTileMapValid) {
        if (count > sWaveTileMapSize) {
            free(sWaveTileFirst);
            sWaveTileFirst = malloc(count * sizeof(s16));
            sWaveTileMapSize = sWaveTileFirst != NULL ? count : 0;
        }
        if (sWaveTileFirst == NULL || gNumberOfLevelSegments > 0x7FFF) {
            sWaveTileMapSize = 0;
            for (i = 0; i < gNumberOfLevelSegments; i++) {
                if (gWaveModel[i].unkC == tile) {
                    return i;
                }
            }
            return -1;
        }
        for (i = 0; i < count; i++) {
            sWaveTileFirst[i] = -1;
        }
        for (i = gNumberOfLevelSegments - 1; i >= 0; i--) {
            s32 t = gWaveModel[i].unkC;
            if (t >= 0 && t < count) {
                sWaveTileFirst[t] = (s16) i;
            }
        }
        sWaveTileMapValid = TRUE;
    }
    if (tile < 0 || tile >= count) {
        // Not a tile the map holds: scan, as the original does.
        for (i = 0; i < gNumberOfLevelSegments; i++) {
            if (gWaveModel[i].unkC == tile) {
                return i;
            }
        }
        return -1;
    }
    return sWaveTileFirst[tile];
}
#endif

void waves_visibility_reset(void) {
    s32 i;

    gVisibleWaveTiles = 0;
    for (i = 0; i < gWaveTileCountX * gWaveTileCountZ; i++) {
        D_800E30D4[i] = 0;
    }
}

void waves_visibility(s32 xPosition, s32 yPosition, s32 zPosition, s32 currentViewport, s32 updateRate) {
    s32 xPosRatio;
    s32 zPosRatio;
    s32 tempXPosRatio;
    s32 var_v1;
    s32 var_s5;
    u32 var_t2;
    s32 var_t5;
    s32 i;
    s32 var_s4;
    s32 var_a3;
    s32 blockDist;

    xPosRatio = (xPosition - gWaveBlockPosX) / gWaveBoundingBoxDiffX;
    zPosRatio = (zPosition - gWaveBlockPosZ) / gWaveBoundingBoxDiffZ;

    if (0) {}

    for (var_v1 = 0; var_v1 != ARRAY_COUNT(D_8012A600); var_v1 += 4) {
        D_8012A5E8[0].blockID = -1;
        D_8012A5E8[1].blockID = -1;
        D_8012A600[var_v1].blockID = -1;
        D_8012A600[var_v1 + 1].blockID = -1;
        D_8012A600[var_v1 + 2].blockID = -1;
        D_8012A600[var_v1 + 3].blockID = -1;
    }

    if (gWaveController.doubleDensity) {
        xPosition -= (xPosRatio * gWaveBoundingBoxDiffX) + gWaveBlockPosX;
        zPosition -= (zPosRatio * gWaveBoundingBoxDiffZ) + gWaveBlockPosZ;
        if ((gWaveBoundingBoxDiffX >> 1) < xPosition) {
            var_v1 = 8;
        } else {
            var_v1 = 0;
        }

        if ((gWaveBoundingBoxDiffZ >> 1) < zPosition) {
            var_s4 = 16;
        } else {
            var_s4 = 0;
        }

        for (var_v1 -= (gWaveController.waveViewDist >> 1) * 8; var_v1 < 0; var_v1 += 16) {
            xPosRatio -= 1;
        }

        for (var_s4 -= (gWaveController.waveViewDist >> 1) * 16; var_s4 < 0; var_s4 += 32) {
            zPosRatio -= 1;
        }

        for (blockDist = 0, var_a3 = 0; blockDist < gWaveController.waveViewDist; blockDist++) {
            if (zPosRatio >= 0 && zPosRatio < gWaveTileCountZ) {
                tempXPosRatio = xPosRatio;
                var_t5 = var_v1;
                var_t2 = (zPosRatio * gWaveTileCountX) + xPosRatio;
                for (var_s5 = 0; var_s5 < gWaveController.waveViewDist; var_s5++) {
                    // clang-format off
                    if (
                        (tempXPosRatio >= 0) &&
                        (tempXPosRatio < gWaveTileCountX) &&
                        (D_8012A0E8[zPosRatio] & (1 << tempXPosRatio))
                    ) {
                        // clang-format on
                        D_800E30D4[var_t2] |= D_800E30E0[blockDist * gWaveController.waveViewDist + var_s5]
                                              << (var_t5 + var_s4);
#ifdef TARGET_PORT
                        i = wave_tile_segment(var_t2);
                        for (; i >= 0 && i < gNumberOfLevelSegments; i++) {
#else
                        for (i = 0; i < gNumberOfLevelSegments; i++) {
#endif
                            if (var_t2 == gWaveModel[i].unkC) {
                                D_8012A5E8[var_a3].blockID = i;
                                D_8012A5E8[var_a3].unk2 = (var_t5 + var_s4) >> 3;
                                D_8012A5E8[var_a3].unk8 = i * gWaveTileTotal;
                                D_8012A5E8[var_a3].unk4 = gWaveModel[i].unk12;
                                if (var_t5 != 0) {
                                    D_8012A5E8[var_a3].unk8 += gWaveController.subdivisions;
                                    D_8012A5E8[var_a3].unk4 += gWaveController.subdivisions;
                                    while (D_8012A5E8[var_a3].unk4 >= gWaveController.tileCount) {
                                        D_8012A5E8[var_a3].unk4 -= gWaveController.tileCount;
                                    }
                                }
                                D_8012A5E8[var_a3].unk6 = gWaveModel[i].unk10;
                                if (var_s4 != 0) {
                                    D_8012A5E8[var_a3].unk8 +=
                                        ((gWaveController.subdivisions * 2) + 1) * gWaveController.subdivisions;
                                    D_8012A5E8[var_a3].unk6 += gWaveController.subdivisions;
                                    while (D_8012A5E8[var_a3].unk6 >= gWaveController.tileCount) {
                                        D_8012A5E8[var_a3].unk6 -= gWaveController.tileCount;
                                    }
                                }
                                var_a3++;
                                i = 0x7FFF;
                            }
                        }
                    }
                    var_t5 += 8;
                    if (var_t5 > 8) {
                        var_t5 -= 16;
                        tempXPosRatio++;
                        var_t2++;
                    }
                }
            }
            var_s4 += 16;
            if (var_s4 > 16) {
                var_s4 -= 32;
                zPosRatio++;
            }
        }
    } else {
        xPosRatio -= gWaveController.waveViewDist >> 1;
        zPosRatio -= gWaveController.waveViewDist >> 1;
        for (blockDist = 0, var_a3 = 0; blockDist < gWaveController.waveViewDist; blockDist++, zPosRatio++) {
            if ((zPosRatio >= 0) && (zPosRatio < gWaveTileCountZ)) {
                tempXPosRatio = xPosRatio;
                var_t2 = (zPosRatio * gWaveTileCountX) + xPosRatio;
                for (var_s5 = 0; var_s5 < gWaveController.waveViewDist; var_s5++, tempXPosRatio++, var_t2++) {
                    // clang-format off
                    if (
                        (tempXPosRatio >= 0) &&
                        (tempXPosRatio < gWaveTileCountX) &&
                        (D_8012A0E8[zPosRatio] & (1 << tempXPosRatio))
                    ) {
                        // clang-format on
                        D_800E30D4[var_t2] = D_800E30E0[blockDist * gWaveController.waveViewDist + var_s5];
#ifdef TARGET_PORT
                        i = wave_tile_segment(var_t2);
                        for (; i >= 0 && i < gNumberOfLevelSegments; i++) {
#else
                        for (i = 0; i < gNumberOfLevelSegments; i++) {
#endif
                            if (var_t2 == gWaveModel[i].unkC) {
                                D_8012A5E8[var_a3].blockID = i;
                                D_8012A5E8[var_a3].unk2 = 0;
                                D_8012A5E8[var_a3].unk4 = gWaveModel[i].unk12;
                                D_8012A5E8[var_a3].unk6 = gWaveModel[i].unk10;
                                D_8012A5E8[var_a3].unk8 = i * gWaveTileTotal;
                                var_a3++;
                                i = 0x7FFF;
                            }
                        }
                    }
                }
            }
        }
    }

    func_800BA288(currentViewport, updateRate);
}

/**
 * Returns whether the current wave tile is expected to be the high quality wavegen, over the standard flat plane.
 */
s32 waves_block_hq(LevelModelSegment *block) {
    s32 indexNum = 0;
    s32 result = FALSE;
#ifdef TARGET_PORT
    // v27: the wave models' blocks are the level's segments in order, so the block's place gives its index straight
    // away when it is one of them (checked); anything else is looked for as before.
    if (gNumberOfLevelSegments > 0 && !plat_switch("DKR_WAVES_OLD", 0)) {
        s32 at = (s32) (block - gWaveModel[0].block);
        if (at >= 0 && at < gNumberOfLevelSegments && gWaveModel[at].block == block) {
            indexNum = at; // Each model's block is its own segment (set up in order), so no earlier match exists.
            goto found;
        }
    }
#endif
    while (indexNum < gNumberOfLevelSegments && block != gWaveModel[indexNum].block) {
        indexNum++;
    };
#ifdef TARGET_PORT
found:
#endif
    if (D_800E30D4[gWaveModel[indexNum].unkC]) {
        result = TRUE;
        gWaveBlockIDs[gVisibleWaveTiles++] = indexNum;
    }
    return result;
}

#ifdef TARGET_PORT
/*
 * One visible tile's wave heights and colours (func_800B92F4's work for its entry k of D_8012A5E8), the port's
 * faster loop (v27): the controller's settings and the tables held in locals; the original reads them from memory for
 * every vertex, as its vertex writes might change them as far as the compiler knows (they can't). Same operations in
 * the same order, so the same results. Also run on its own by the renderer for a tile it doesn't draw with the wave
 * shader (port_wave_tile_cpu, P65 rank 3).
 */
static void wave_k_heights(s32 blockID, s32 viewportID, s32 k) {
    s32 i, j, var_s2, var_s1, var_v0, vertexCol, vertexIdx, sp98, sp90, sp8C, sp88, sp84;
    f32 temp_f22, vertexY;
    Vertex *vertices;
    LevelModel_Alternate *sp6C;
    temp_f22 = (1.0f - gWaveController.unk44) / 255.0f;
    sp6C = &gWaveModel[blockID];
    sp90 = (gWaveController.subdivisions + 1) * (gWaveController.subdivisions + 1);
    if (gWaveController.doubleDensity) {
        sp98 = (((u32) D_800E30D4[sp6C->unkC] >> (D_8012A5E8[k].unk2 * 8)) & 0xFF) - 1;
        sp8C = (D_8012A5E8[k].unk2 & 1) * gWaveController.subdivisions;
        sp88 = ((D_8012A5E8[k].unk2 & 2) >> 1) * gWaveController.subdivisions;
    } else {
        sp98 = (D_800E30D4[sp6C->unkC] & 0xFF) - 1;
        sp8C = 0;
        sp88 = 0;
    }
    sp84 = D_8012A5E8[k].unk6;
    vertices = &gWaveVertices[gWaveVertexFlip + (viewportID >> 1) * FRAME_BUFFERS][sp90 * sp98];
    sp98 = D_800E30E4[sp98];
    vertexIdx = 0;
    {
            const s32 subdivisions = gWaveController.subdivisions, tileCount = gWaveController.tileCount;
            const s32 doubleDensity = gWaveController.doubleDensity, genCount = gWaveGenCount;
            const f32 magnitude = gWaveController.magnitude, unk44 = gWaveController.unk44;
            const f32 unk48 = gWaveController.unk48;
            const f32 *heightTable = gWaveHeightTable, *scaleRow = D_800E304C[sp98];
            const Vec2s *heightIndices = gWaveHeightIndices;
            const u8 *colourTable = D_800E3178;
            const s32 shade = sp6C->unk14[viewportID >> 1].unk0[D_8012A5E8[k].unk2];
            s32 unk8 = D_8012A5E8[k].unk8;
            for (i = 0; i <= subdivisions; i++) {
                var_s1 = D_8012A5E8[k].unk4;
                var_s2 = (sp84 * tileCount) + var_s1;
                for (j = 0; j <= subdivisions; j++) {
                    vertexY = (heightTable[heightIndices[var_s2].s[0]] + heightTable[heightIndices[var_s2].s[1]]) *
                              magnitude;
                    if (genCount > 0) {
                        D_8012A5E8[k].unk8 = unk8;
                        vertexY += waves_get_y(blockID, j + sp8C, i + sp88);
                    }
                    vertexY *= scaleRow[vertexIdx];
                    var_v0 = colourTable[unk8];
                    var_v0 <<= 1;
                    unk8++;
                    if (var_v0 < 255) {
                        vertexY *= unk44 + ((f32) var_v0 * temp_f22);
                    }
                    var_v0 += (s32) (vertexY * unk48);
                    if (var_v0 > 255) {
                        var_v0 = 255;
                    } else if (var_v0 < 0) {
                        var_v0 = 0;
                    }
                    var_v0 += ((255 - var_v0) * shade) >> 7;
                    vertices[vertexIdx].y = vertexY;
                    vertexCol = var_v0 < 192 ? 255 : ((255 - var_v0) * 4) & 255;
                    vertices[vertexIdx].r = vertexCol;
                    vertices[vertexIdx].g = vertexCol;
                    vertices[vertexIdx].b = vertexCol;
                    vertexCol = var_v0 < 64 ? (var_v0 * 4) & 255 : 255;
                    vertices[vertexIdx].a = vertexCol;
                    vertexIdx++;
                    var_s1++;
                    var_s2++;
                    if (var_s1 >= tileCount) {
                        var_s1 -= tileCount;
                        var_s2 -= tileCount;
                    }
                }
                sp84++;
                if (sp84 >= tileCount) {
                    sp84 -= tileCount;
                }
                if (doubleDensity) {
                    unk8 += subdivisions;
                }
            }
            D_8012A5E8[k].unk8 = unk8;
    }
}
#endif

void func_800B92F4(s32 blockID, s32 viewportID) {
    s32 i;
    s32 var_s2;
    s32 j;
    f32 temp_f22;
    f32 vertexY;
    s32 sp98;
    s32 var_v0;
    s32 sp90;
    s32 sp8C;
    s32 sp88;
    s32 sp84;
    s32 vertexCol;
    s32 vertexIdx;
    s32 var_s1;
    s32 k;
    Vertex *vertices;
    LevelModel_Alternate *sp6C;

    temp_f22 = (1.0f - gWaveController.unk44) / 255.0f;
    sp6C = &gWaveModel[blockID];
    sp90 = (gWaveController.subdivisions + 1) * (gWaveController.subdivisions + 1);
    for (k = 0; D_8012A5E8[k].blockID != -1; k++) {
        if (blockID != D_8012A5E8[k].blockID) {
            continue;
        }

        if (gWaveController.doubleDensity) {
            sp98 = (((u32) D_800E30D4[sp6C->unkC] >> (D_8012A5E8[k].unk2 * 8)) & 0xFF) - 1;
            sp8C = (D_8012A5E8[k].unk2 & 1) * gWaveController.subdivisions;
            sp88 = ((D_8012A5E8[k].unk2 & 2) >> 1) * gWaveController.subdivisions;
        } else {
            sp98 = (D_800E30D4[sp6C->unkC] & 0xFF) - 1;
            sp8C = 0;
            sp88 = 0;
        }

        sp84 = D_8012A5E8[k].unk6;
        vertices = &gWaveVertices[gWaveVertexFlip + (viewportID >> 1) * FRAME_BUFFERS][sp90 * sp98];
        sp98 = D_800E30E4[sp98];
        vertexIdx = 0;
#ifdef TARGET_PORT
        // v27: the faster loop (wave_k_heights). DKR_WAVES_OLD=1 is the old loop.
        if (!plat_switch("DKR_WAVES_OLD", 0)) {
            wave_k_heights(blockID, viewportID, k);
            continue;
        }
#endif
        for (i = 0; i <= gWaveController.subdivisions; i++) {
            var_s1 = D_8012A5E8[k].unk4;
            var_s2 = (sp84 * gWaveController.tileCount) + var_s1;
            for (j = 0; j <= gWaveController.subdivisions; j++) {
                vertexY = (gWaveHeightTable[gWaveHeightIndices[var_s2].s[0]] +
                           gWaveHeightTable[gWaveHeightIndices[var_s2].s[1]]) *
                          gWaveController.magnitude;
                if (gWaveGenCount > 0) {
                    vertexY += waves_get_y(blockID, j + sp8C, i + sp88);
                }
                vertexY *= D_800E304C[sp98][vertexIdx];
                var_v0 = D_800E3178[D_8012A5E8[k].unk8];

                // clang-format off
                var_v0 <<= 1; \
                D_8012A5E8[k].unk8++;
                // clang-format on
                if (var_v0 < 255) {
                    vertexY *= gWaveController.unk44 + ((f32) var_v0 * temp_f22);
                }
                var_v0 += (s32) (vertexY * gWaveController.unk48);
                if (var_v0 > 255) {
                    var_v0 = 255;
                } else if (var_v0 < 0) {
                    var_v0 = 0;
                }
                var_v0 += ((255 - var_v0) * sp6C->unk14[viewportID >> 1].unk0[D_8012A5E8[k].unk2]) >> 7;
                vertices[vertexIdx].y = vertexY;

                vertexCol = var_v0 < 192 ? 255 : ((255 - var_v0) * 4) & 255;
                vertices[vertexIdx].r = vertexCol;
                vertices[vertexIdx].g = vertexCol;
                vertices[vertexIdx].b = vertexCol;

                vertexCol = var_v0 < 64 ? (var_v0 * 4) & 255 : 255;
                vertices[vertexIdx].a = vertexCol;
                vertexIdx++;
                var_s1++;
                var_s2++;
                if (var_s1 >= gWaveController.tileCount) {
                    var_s1 -= gWaveController.tileCount;
                    var_s2 -= gWaveController.tileCount;
                }
            }
            sp84++;
            if (sp84 >= gWaveController.tileCount) {
                sp84 -= gWaveController.tileCount;
            }
            if (gWaveController.doubleDensity) {
                D_8012A5E8[k].unk8 += gWaveController.subdivisions;
            }
        }
    }
}

void func_800B97A8(s32 blockID, s32 arg1) {
    s32 var_v0;
    f32 temp_f26;
    s32 vertexIdx;
    s32 spA8;
    f32 y;
    s32 spA0;
    s32 sp9C;
    s32 sp98;
    s32 var_a0;
    f32 var_f28;
    s32 var_s1;
    s32 i;
    s32 var_s2;
    s32 j;
    Vertex *vertices;
    LevelModel_Alternate *sp78;
    s32 k;

    k = 0;
    temp_f26 = (gWaveUpperY * 2.0f) - (gWaveLowerY * 2.0f);
    spA0 = (gWaveController.subdivisions + 1) * (gWaveController.subdivisions + 1);
    sp78 = &gWaveModel[blockID];
    var_f28 = temp_f26 <= 0 ? 0 : 1.0f / temp_f26;

    temp_f26 = gWaveLowerY * 2.0f;
    for (; D_8012A5E8[k].blockID != -1; k++) {
        if (blockID != D_8012A5E8[k].blockID) {
            continue;
        }

        if (gWaveController.doubleDensity) {
            spA8 = (((u32) D_800E30D4[sp78->unkC] >> (D_8012A5E8[k].unk2 * 8)) & 0xFF) - 1;
            sp9C = (D_8012A5E8[k].unk2 & 1) * gWaveController.subdivisions;
            sp98 = ((s32) (D_8012A5E8[k].unk2 & 2) >> 1) * gWaveController.subdivisions;
        } else {
            spA8 = (D_800E30D4[sp78->unkC] & 0xFF) - 1;
            sp9C = 0;
            sp98 = 0;
        }

        var_a0 = D_8012A5E8[k].unk6;
        vertices = &gWaveVertices[gWaveVertexFlip + (arg1 >> 1) * FRAME_BUFFERS][spA0 * spA8];
        spA8 = D_800E30E4[spA8];
        for (i = 0, vertexIdx = 0; i <= gWaveController.subdivisions; i++) {
            var_s1 = D_8012A5E8[k].unk4;
            var_s2 = (var_a0 * gWaveController.tileCount) + var_s1;
            for (j = 0; j <= gWaveController.subdivisions; j++) {
                y = (gWaveHeightTable[gWaveHeightIndices[var_s2].s[0]] +
                     gWaveHeightTable[gWaveHeightIndices[var_s2].s[1]]) *
                    gWaveController.magnitude;
                if (gWaveGenCount > 0) {
                    y += waves_get_y(blockID, j + sp9C, i + sp98);
                }
                y *= D_800E304C[spA8][vertexIdx];
                vertices[vertexIdx].y = y;
                y = (y - temp_f26) * var_f28;
                if (y > 1.0f) {
                    y = 1.0f;
                } else if (y < 0) {
                    y = 0;
                }
                var_v0 = (0 * y);
                var_v0 += 0xFF;
                vertices[vertexIdx].r = var_v0;
                vertices[vertexIdx].g = var_v0;
                vertices[vertexIdx].b = var_v0;
                vertices[vertexIdx].a = 0xFF;
                vertexIdx++;
                var_s1++;
                var_s2++;
                if (var_s1 >= gWaveController.tileCount) {
                    var_s1 -= gWaveController.tileCount;
                    var_s2 -= gWaveController.tileCount;
                }
            }
            var_a0++;
            if (var_a0 >= gWaveController.tileCount) {
                var_a0 -= gWaveController.tileCount;
            }
            if (gWaveController.doubleDensity) {
                D_8012A5E8[k].unk8 += gWaveController.subdivisions;
            }
        }
    }
}

/**
 * Updates the animations and UV mapping of the waves.
 */
void waves_update(s32 updateRate) {
    s32 i;
    s32 j;
    s32 k;
    s32 var_a2;
    s32 var_ra;
    s32 var_v1;
    s32 var_t5;
    s32 var_t2;
    s32 var_s0;
    s32 k_2;
    s32 j_2;
    s32 i_2;

#ifdef TARGET_PORT
    if (sWaveTrisOnly) {
        goto texture_coords;
    }
#endif
    gWaveVertexFlip = FRAME_FLIP(gWaveVertexFlip);
#ifdef TARGET_PORT
    if (sWaterKit) {
        water_kit_advance(updateRate);
    } else
#endif
    for (i_2 = 0, j_2 = 0; i_2 < gWaveController.tileCount; i_2++) {
        for (k_2 = 0; k_2 < gWaveController.tileCount; k_2++) {
            gWaveHeightIndices[j_2].s[0] += updateRate;
            while (gWaveHeightIndices[j_2].s[0] >= gWaveController.seedSize) {
                gWaveHeightIndices[j_2].s[0] -= gWaveController.seedSize;
            }
            gWaveHeightIndices[j_2].s[1] += updateRate;
            while (gWaveHeightIndices[j_2].s[1] >= gWaveController.seedSize) {
                gWaveHeightIndices[j_2].s[1] -= gWaveController.seedSize;
            }
            j_2++;
        }
    }

    gWaveTexAnimFrame += gWaveTextureHeader->frameAdvanceDelay * updateRate;
    if (gWaveTexAnimFrame < 0) {
        gWaveTexAnimFrame = 0;
    } else {
        while (gWaveTexAnimFrame >= gWaveTextureHeader->numOfTextures) {
            gWaveTexAnimFrame -= gWaveTextureHeader->numOfTextures;
        }
    }

    gWaveUVBaseX = ((gWaveController.uvScrollX * updateRate) + gWaveUVBaseX) & gWaveTexUVMaskX;
    gWaveUVBaseY = ((gWaveController.uvScrollY * updateRate) + gWaveUVBaseY) & gWaveTexUVMaskY;
#ifdef TARGET_PORT
    if (sWaterKit) {
        sWaveTrisStale = TRUE; // Made when something draws from them (wave_tris_fresh)
        goto texture_coords_done;
    }
texture_coords:
#endif
    var_a2 = gWaveUVBaseY;
    for (i = 0, var_s0 = 0; i <= gWaveController.subdivisions; i++) {
        var_v1 = gWaveUVBaseX;
        for (j = 0; j <= gWaveController.subdivisions; j++) {
            gWaveUVTable[var_s0].u = var_v1;
            gWaveUVTable[var_s0].v = var_a2;
            var_v1 += gWaveUVStepX;
            var_s0++;
        }
        var_a2 += gWaveUVStepY;
    }

    if (gWavePlayerCount != 2) {
        var_t2 = 1;
    } else {
        var_t2 = 2;
    }

    var_s0 = 0;
    var_t5 = 0;
    var_ra = gWaveController.subdivisions + 1;
    for (i = 0; i < gWaveController.subdivisions; i++) {
        for (j = 0; j < gWaveController.subdivisions; j++) {
            for (k = 0; k < var_t2; k++) {
                gWaveTriangles[gWaveVertexFlip + k * FRAME_BUFFERS][var_s0].uv0.u = gWaveUVTable[var_t5].u;
                gWaveTriangles[gWaveVertexFlip + k * FRAME_BUFFERS][var_s0].uv0.v = gWaveUVTable[var_t5 + 1].v;
                gWaveTriangles[gWaveVertexFlip + k * FRAME_BUFFERS][var_s0].uv1.u = gWaveUVTable[var_ra].u;
                gWaveTriangles[gWaveVertexFlip + k * FRAME_BUFFERS][var_s0].uv1.v = gWaveUVTable[var_ra].v;
                gWaveTriangles[gWaveVertexFlip + k * FRAME_BUFFERS][var_s0].uv2.u = gWaveUVTable[var_t5 + 1].u;
                gWaveTriangles[gWaveVertexFlip + k * FRAME_BUFFERS][var_s0].uv2.v = gWaveUVTable[var_t5 + 1].v;
                gWaveTriangles[gWaveVertexFlip + k * FRAME_BUFFERS][var_s0 + 1].uv0.u = gWaveUVTable[var_t5 + 1].u;
                gWaveTriangles[gWaveVertexFlip + k * FRAME_BUFFERS][var_s0 + 1].uv0.v = gWaveUVTable[var_t5 + 1].v;
                gWaveTriangles[gWaveVertexFlip + k * FRAME_BUFFERS][var_s0 + 1].uv1.u = gWaveUVTable[var_ra].u;
                gWaveTriangles[gWaveVertexFlip + k * FRAME_BUFFERS][var_s0 + 1].uv1.v = gWaveUVTable[var_ra + 1].v;
                gWaveTriangles[gWaveVertexFlip + k * FRAME_BUFFERS][var_s0 + 1].uv2.u = gWaveUVTable[var_ra + 1].u;
                gWaveTriangles[gWaveVertexFlip + k * FRAME_BUFFERS][var_s0 + 1].uv2.v = gWaveUVTable[var_ra + 1].v;
            }
            var_t5++;
            var_ra++;
            var_s0 += 2;
        }
        var_t5++;
        var_ra++;
    }
#ifdef TARGET_PORT
    for (k = 0; k < var_t2; k++) {
        wave_pack_build(gWaveVertexFlip + k * FRAME_BUFFERS); // P79 L3: this buffer's texture coordinates changed
    }
#endif

    D_800E3090[2 * gWaveVertexFlip].uv0.u = gWaveUVTable[0].u;
    D_800E3090[2 * gWaveVertexFlip].uv0.v = gWaveUVTable[0].v;
    D_800E3090[2 * gWaveVertexFlip].uv1.u =
        gWaveUVTable[gWaveController.subdivisions * (gWaveController.subdivisions + 1)].u;
    D_800E3090[2 * gWaveVertexFlip].uv1.v =
        gWaveUVTable[gWaveController.subdivisions * (gWaveController.subdivisions + 1)].v;
    D_800E3090[2 * gWaveVertexFlip].uv2.u = gWaveUVTable[gWaveController.subdivisions].u;
    D_800E3090[2 * gWaveVertexFlip].uv2.v = gWaveUVTable[gWaveController.subdivisions].v;
    D_800E3090[2 * gWaveVertexFlip + 1].uv0.u = gWaveUVTable[gWaveController.subdivisions].u;
    D_800E3090[2 * gWaveVertexFlip + 1].uv0.v = gWaveUVTable[gWaveController.subdivisions].v;
    D_800E3090[2 * gWaveVertexFlip + 1].uv1.u =
        gWaveUVTable[gWaveController.subdivisions * (gWaveController.subdivisions + 1)].u;
    D_800E3090[2 * gWaveVertexFlip + 1].uv1.v =
        gWaveUVTable[gWaveController.subdivisions * (gWaveController.subdivisions + 1)].v;
    D_800E3090[2 * gWaveVertexFlip + 1].uv2.u =
        gWaveUVTable[gWaveController.subdivisions * (gWaveController.subdivisions + 1) + gWaveController.subdivisions]
            .u;
    D_800E3090[2 * gWaveVertexFlip + 1].uv2.v =
        gWaveUVTable[gWaveController.subdivisions * (gWaveController.subdivisions + 1) + gWaveController.subdivisions]
            .v;
#ifdef TARGET_PORT
    if (sWaveTrisOnly) {
        return;
    }
texture_coords_done:
#endif

    if (gWaveGenCount > 0) {
        func_800BFE98(updateRate);
    }

    if (gWavePowerDivisor <= 0) {
        return;
    }

    if (updateRate < gWavePowerDivisor) {
        gWaveController.magnitude += (f32) updateRate * gWaveMagnitude;
        gWavePowerDivisor -= updateRate;
    } else {
        gWaveController.magnitude = gWavePowerBase;
        gWavePowerDivisor = 0;
    }
}

void func_800BA288(s32 arg0, s32 arg1) {
    s32 i;
    s32 j;

    arg1 <<= 3;
    for (i = 0; i < gNumberOfLevelSegments; i++) {
        if (D_8012A0E8[gWaveModel[i].unkB] & (1 << gWaveModel[i].unkA)) {
            if (gWaveController.doubleDensity) {
                for (j = 0; j < 4; j++) {
                    if (D_800E30D4[gWaveModel[i].unkC] & (0xFF << (j << 3))) {
                        if (arg1 < gWaveModel[i].unk14[arg0].unk0[j]) {
                            gWaveModel[i].unk14[arg0].unk0[j] -= arg1;
                        } else {
                            gWaveModel[i].unk14[arg0].unk0[j] = 0;
                        }
                    } else {
                        if ((gWaveModel[i].unk14[arg0].unk0[j] + arg1) < 0x80) {
                            gWaveModel[i].unk14[arg0].unk0[j] += arg1;
                        } else {
                            gWaveModel[i].unk14[arg0].unk0[j] = 0x80;
                        }
                    }
                }
            } else {
                if (D_800E30D4[gWaveModel[i].unkC]) {
                    if (arg1 < gWaveModel[i].unk14[arg0].unk0[0]) {
                        gWaveModel[i].unk14[arg0].unk0[0] -= arg1;
                    } else {
                        gWaveModel[i].unk14[arg0].unk0[0] = 0;
                    }
                } else {
                    if (gWaveModel[i].unk14[arg0].unk0[0] + arg1 < 0x80) {
                        gWaveModel[i].unk14[arg0].unk0[0] += arg1;
                    } else {
                        gWaveModel[i].unk14[arg0].unk0[0] = 0x80;
                    }
                }
            }
        }
    }
}

/**
 * Loads a texture into texture memory.
 * Can offset the texture address in bytes, since waves use multi-texturing.
 */
void wave_load_material(TextureHeader *tex, s32 rtile) {
    s32 txmask;
    s32 tmem;
    u32 texWidth;

    texWidth = tex->width;
    tmem = 0;
    if (texWidth == 16) {
        txmask = 4;
        if (rtile != G_TX_RENDERTILE) {
            tmem = 384;
        }
    } else if (texWidth == 32) {
        txmask = 5;
        if (rtile != G_TX_RENDERTILE) {
            tmem = 256;
        }
    } else {
        //!@bug: txmask is not set, so it's value will be UB. I wonder if they accidentally set the width to 3 instead
        //! of the mask?
        texWidth = 3;
        if (rtile != G_TX_RENDERTILE) {
            tmem = 384;
        }
    }

    // difference is G_IM_SIZ_32b vs G_IM_SIZ_16b
    if (TEX_FORMAT(tex->format) == TEX_FORMAT_RGBA32) {
        gDPLoadMultiBlock(gWaveDL++, OS_K0_TO_PHYSICAL(tex + 1), tmem, rtile, G_IM_FMT_RGBA, G_IM_SIZ_32b, texWidth,
                          texWidth, 0, 0, 0, txmask, txmask, 0, 0);
    } else {
        gDPLoadMultiBlock(gWaveDL++, OS_K0_TO_PHYSICAL(tex + 1), tmem, rtile, G_IM_FMT_RGBA, G_IM_SIZ_16b, texWidth,
                          texWidth, 0, 0, 0, txmask, txmask, 0, 0);
    }
}

/**
 * Renders waves in the current viewport.
 */
void waves_render(Gfx **dList, Mtx **mtx, s32 viewportID) {
    s32 sp11C;
    Vertex *vtx;
    Triangle *tri;
    s32 numTris;
    s32 numVerts;
    s32 j;
    s32 sp104;
    s32 var_fp;
    s32 var_t0;
    ObjectTransform transform;
    LevelModel_Alternate *spE0;
    s32 i;
    TextureHeader *tex1;
    TextureHeader *tex2;
    s32 waveMat = -1;

    if (viewportID != VIEWPORT_LAYOUT_2_PLAYERS || gWavePlayerCount != 2) {
        viewportID = 0;
    } else {
        viewportID = 2;
    }

    if (gVisibleWaveTiles > 0) {
        gWaveDL = *dList;
        gWaveMtx = *mtx;
        i = 0;
        rendermode_reset(&gWaveDL);
        gSPSetGeometryMode(gWaveDL++, G_ZBUFFER);
        // Low Quality water. Sets up material data here too.
        if (gWaveController.xlu) {
            gSPClearGeometryMode(gWaveDL++, G_FOG);
            tex1 = set_animated_texture_header(gWaveTextureHeader, gWaveTexAnimFrame * (16 * 16));
            tex2 = set_animated_texture_header(gWaveTexture, gWaveBatch->texOffset * (128 * 128));
            wave_load_material(tex1, 1);
            wave_load_material(tex2, 0);
            gDPSetCombineMode(gWaveDL++, G_CC_BLENDTEX_MODULATEA_1_PRIM, G_CC_BLENDI_ENV_ALPHA_MODULATEA2);
            if (TEX_FORMAT(tex1->format) == TEX_FORMAT_RGBA32 &&
                cam_get_viewport_layout() <= VIEWPORT_LAYOUT_1_PLAYER) {
                gDPSetOtherMode(gWaveDL++, DKR_OMH_2CYC_BILERP, DKR_OML_COMMON | G_RM_AA_ZB_XLU_INTER2);
            } else {
                gDPSetOtherMode(gWaveDL++, DKR_OMH_2CYC_BILERP, DKR_OML_COMMON | G_RM_AA_ZB_OPA_SURF2);
            }
            gDPSetPrimColor(gWaveDL++, 0, 0, 255, 255, 255, 0);
            if (D_800E3180 != NULL) {
                gDPSetEnvColor(gWaveDL++, D_800E3180->rgba.r, D_800E3180->rgba.g, D_800E3180->rgba.b,
                               D_800E3180->rgba.a);
            } else {
                gDPSetEnvColor(gWaveDL++, 255, 255, 255, 0);
            }
        } else {
            gSPSetGeometryMode(gWaveDL++, G_FOG);
            tex1 = set_animated_texture_header(gWaveTexture, gWaveBatch->texOffset * (128 * 128));
            gDkrDmaDisplayList(gWaveDL++, OS_K0_TO_PHYSICAL(tex1->cmd), tex1->numberOfCommands);
            gDPSetCombineMode(gWaveDL++, G_CC_BLENDT_ENV_ALPHA_A_PRIM, G_CC_MODULATEIDECALA2);
            gDPSetOtherMode(gWaveDL++, DKR_OMH_2CYC_BILERP, DKR_OML_COMMON | G_RM_FOG_SHADE_A | G_RM_AA_ZB_OPA_SURF2);
            gDPSetPrimColor(gWaveDL++, 0, 0, 255, 255, 255, 255);
            if (D_800E3180 != NULL) {
                gDPSetEnvColor(gWaveDL++, D_800E3180->rgba.r, D_800E3180->rgba.g, D_800E3180->rgba.b,
                               D_800E3180->rgba.a);
            } else {
                gDPSetEnvColor(gWaveDL++, 255, 255, 255, 0);
            }
        }
        waveMat = port_native_material_here(&gWaveDL, gWaveTexture, gWaveController.xlu);
        if (gWaveController.doubleDensity) {
            transform.scale = 0.5f;
        } else {
            transform.scale = 1.0f;
        }

        transform.rotation.x = transform.rotation.y = transform.rotation.z = 0;
#ifdef TARGET_PORT
        // P65 rank 3 (DKR_WAVE_SHADER): the see-through water's heights are left to the renderer, which has the GPU
        // work them out or asks for them tile by tile (port_wave_tile_cpu). Not with wave generators (boats' waves
        // add terms per vertex), two players, or the old loops.
        sPortWavesFrame = gWaveController.xlu && viewportID == 0 && gWavePlayerCount != 2 && gWaveGenCount == 0 &&
                          port_wave_shader() && !plat_switch("DKR_WAVES_OLD", 0) &&
                          gWaveController.seedSize <= 188 && gWaveController.subdivisions <= 11;
        if (sPortWavesFrame) {
            s32 kk;
            // The tiles' first colour entries before the game's loop moves them on (it stays on with
            // DKR_WAVE_SHADER_CHECK, and runs before each block's tags)
            for (kk = 0; kk < 26 && D_8012A5E8[kk].blockID != -1; kk++) {
                sWaveColourStart[kk] = D_8012A5E8[kk].unk8;
            }
        }
        if (!sPortWavesFrame && water_kit_draw(waveMat, viewportID)) {
            i = gVisibleWaveTiles; // P93 item 6: the whole sheet is in the list
        } else {
            wave_tris_fresh();
        }
#endif
        // High Quality water
        for (; i < gVisibleWaveTiles; i++) {
#ifdef TARGET_PORT
            if (sPortWavesFrame && !plat_switch("DKR_WAVE_SHADER_CHECK", 0)) {
                // The renderer works the tile out (DKR_WAVE_SHADER_CHECK: the game still does, for the comparison)
            } else
#endif
            if (gWaveController.xlu) {
                func_800B92F4(gWaveBlockIDs[i], viewportID);
            } else {
                func_800B97A8(gWaveBlockIDs[i], viewportID);
            }
            spE0 = &gWaveModel[gWaveBlockIDs[i]];
            transform.x_position = spE0->originX;
            transform.y_position = spE0->originY;
            transform.z_position = spE0->originZ;
            sp104 = D_800E30D4[spE0->unkC];
            if (gWaveController.doubleDensity) {
                for (sp11C = 0; sp11C < 2; sp11C++) {
                    transform.x_position = spE0->originX;
                    for (var_fp = 0; var_fp < 2; var_fp++) {
                        mtx_cam_push(&gWaveDL, &gWaveMtx, &transform, 1.0f, 0.0f);
                        if (sp104 & 0xFF) {
#ifdef TARGET_PORT
                            Gfx *waveTag;
#endif
                            numTris = gWaveController.subdivisions << 1;
                            numVerts = gWaveController.subdivisions + 1;
                            var_t0 = ((sp104 & 0xFF) - 1) * numVerts * numVerts;
#ifdef TARGET_PORT
                            waveTag = sPortWavesFrame ? port_wave_tag(gWaveBlockIDs[i], sp11C * 2 + var_fp, viewportID,
                                &gWaveVertices[gWaveVertexFlip + (viewportID >> 1) * FRAME_BUFFERS][var_t0]) : NULL;
                            if (!sPortWavesFrame &&
                                wave_pack_draw(gWaveVertexFlip + (viewportID >> 1) * FRAME_BUFFERS, waveMat,
                                               &gWaveVertices[gWaveVertexFlip + (viewportID >> 1) * FRAME_BUFFERS][var_t0])) {
                                j = gWaveController.subdivisions; // P79 L3: drawn by groups of rows
                            } else
#endif
                            for (j = 0; j < gWaveController.subdivisions; j++) {
                                vtx = &gWaveVertices[gWaveVertexFlip + (viewportID >> 1) * FRAME_BUFFERS][var_t0];
                                tri = &gWaveTriangles[gWaveVertexFlip + (viewportID >> 1) * FRAME_BUFFERS]
                                                     [j * (gWaveController.subdivisions << 1)];

                                if (waveMat >= 0) {
                                    port_native_record(&gWaveDL, waveMat, vtx, numVerts << 1, tri, numTris, 1, 1);
                                } else
                                {
                                    gSPVertexDKR(gWaveDL++, OS_K0_TO_PHYSICAL(vtx), numVerts << 1, 0);
                                    gSPPolygon(gWaveDL++, OS_K0_TO_PHYSICAL(tri), numTris, TRIN_ENABLE_TEXTURE);
                                }

                                var_t0 += gWaveController.subdivisions + 1;
                            }
#ifdef TARGET_PORT
                            port_wave_tag_end(waveTag);
#endif
                        } else {
                            if (waveMat >= 0) {
                                port_native_record(&gWaveDL, waveMat, &D_8012A028[gWaveVertexFlip], 4, &D_800E3090[gWaveVertexFlip * 2], 2, 1, 1);
                            } else
                            {
                                gSPVertexDKR(gWaveDL++, OS_K0_TO_PHYSICAL(&D_8012A028[gWaveVertexFlip]), 4, 0);
                                gSPPolygon(gWaveDL++, OS_K0_TO_PHYSICAL(&D_800E3090[gWaveVertexFlip * 2]), 2,
                                           TRIN_ENABLE_TEXTURE);
                            }
                        }
                        mtx_pop(&gWaveDL);
                        sp104 >>= 8;
                        transform.x_position += gWaveBoundingBoxW * 0.5f;
                    }
                    transform.z_position += gWaveBoundingBoxH * 0.5f;
                }
            } else {
#ifdef TARGET_PORT
                Gfx *waveTag;
#endif
                mtx_cam_push(&gWaveDL, &gWaveMtx, &transform, 1.0f, 0.0f);
                numTris = gWaveController.subdivisions << 1;
                numVerts = gWaveController.subdivisions + 1;
                var_t0 = ((sp104 & 0xFF) - 1) * numVerts * numVerts;
#ifdef TARGET_PORT
                waveTag = sPortWavesFrame ? port_wave_tag(gWaveBlockIDs[i], 0, viewportID,
                    &gWaveVertices[gWaveVertexFlip + (viewportID >> 1) * FRAME_BUFFERS][var_t0]) : NULL;
                if (!sPortWavesFrame &&
                    wave_pack_draw(gWaveVertexFlip + (viewportID >> 1) * FRAME_BUFFERS, waveMat,
                                   &gWaveVertices[gWaveVertexFlip + (viewportID >> 1) * FRAME_BUFFERS][var_t0])) {
                    j = gWaveController.subdivisions; // P79 L3: drawn by groups of rows
                } else
#endif
                for (j = 0; j < gWaveController.subdivisions; j++) {
                    vtx = &gWaveVertices[gWaveVertexFlip + (viewportID >> 1) * FRAME_BUFFERS][var_t0];
                    tri = &gWaveTriangles[gWaveVertexFlip + (viewportID >> 1) * FRAME_BUFFERS][j * (gWaveController.subdivisions << 1)];

                    if (waveMat >= 0) {
                        port_native_record(&gWaveDL, waveMat, vtx, numVerts << 1, tri, numTris, 1, 1);
                    } else
                    {
                        gSPVertexDKR(gWaveDL++, OS_K0_TO_PHYSICAL(vtx), numVerts << 1, 0);
                        gSPPolygon(gWaveDL++, OS_K0_TO_PHYSICAL(tri), numTris, TRIN_ENABLE_TEXTURE);
                    }

                    var_t0 += gWaveController.subdivisions + 1;
                }
#ifdef TARGET_PORT
                port_wave_tag_end(waveTag);
#endif
                mtx_pop(&gWaveDL);
            }
        }
        if (waveMat >= 0) {
            port_native_end();
        }
        if (gWaveController.xlu) {
            gSPSetGeometryMode(gWaveDL++, G_FOG);
            gDPSetPrimColor(gWaveDL++, 0, 0, 255, 255, 255, 255);
        }
        *dList = gWaveDL;
        *mtx = gWaveMtx;
    }
    gVisibleWaveTiles = 0;
}

f32 func_800BB2F4(s32 arg0, f32 arg1, f32 arg2, Vec3f *arg3) {
    f32 spA4;
    f32 spA0;
    f32 var_f12;
    f32 var_f2;
    f32 sp94;
    f32 sp90;
    f32 var_f16;
    f32 arg3X;
    f32 arg3Y;
    f32 arg3Z;
    s32 var_a0;
    f32 sp78;
    s32 var_v0;
    s32 sp70;
    s32 sp6C;
    s32 var_t0;
    s32 var_a3;
    s32 sp60;
    u8 *tempD_800E3178;
    s32 sp58;
    s32 pad;

    if (arg0 < 0 || arg0 >= gNumberOfLevelSegments) {
        arg0 = 0;
    }

    sp78 = gWaveModel[arg0].originY;

    sp90 = gWaveVtxStepZ;
    sp94 = gWaveVtxStepX;
    var_f16 = (1.0f - gWaveController.unk44) / 127.0f;
    sp58 = arg0 * gWaveTileTotal;

    if (gWaveController.doubleDensity) {
        sp90 /= 2.0f;
        sp94 /= 2.0f;
        sp60 = (gWaveController.subdivisions * 2) + 1;
    } else {
        sp60 = gWaveController.subdivisions + 1;
    }

    arg1 -= gWaveModel[arg0].originX;
    if (arg1 < 0.0f) {
        arg1 = 0.0f;
    } else if (gWaveBoundingBoxW <= arg1) {
        arg1 = gWaveBoundingBoxW - 1; // needs to be 1 instead of 1.0f
    }

    arg2 -= gWaveModel[arg0].originZ;
    if (arg2 < 0.0f) {
        arg2 = 0.0f;
    } else if (gWaveBoundingBoxH <= arg2) {
        arg2 = gWaveBoundingBoxH - 1; // needs to be 1 instead of 1.0f
    }

    sp70 = arg1 / sp94;
    sp6C = arg2 / sp90;
    arg1 -= sp70 * sp94;
    arg2 -= sp6C * sp90;

    var_t0 = gWaveModel[arg0].unk12 + sp70;
    while (var_t0 >= gWaveController.tileCount) {
        var_t0 -= gWaveController.tileCount;
    }

    var_a3 = gWaveModel[arg0].unk10 + sp6C;
    while (var_a3 >= gWaveController.tileCount) {
        var_a3 -= gWaveController.tileCount;
    }

    var_v0 = 0;
    if (arg2 != sp90 && arg1 < (((sp90 - arg2) / sp90) * sp94)) {
        var_v0 = 1;
    }

    if (var_v0) {
        var_a0 = (var_a3 * gWaveController.tileCount) + var_t0;
        spA0 = (gWaveHeightTable[gWaveHeightIndices[var_a0].s[0]] + gWaveHeightTable[gWaveHeightIndices[var_a0].s[1]]) *
               gWaveController.magnitude;
        var_a0 = sp58 + sp70 + (sp6C * sp60);
        if (gWaveGenCount > 0) {
            spA0 += waves_get_y(arg0, sp70, sp6C);
        }

        var_v0 = D_800E3178[var_a0];
        if (D_800E3178[var_a0] < 0x7F) {
            spA0 *= gWaveController.unk44 + (var_v0 * var_f16);
        }

        var_a0 =
            (var_a3 + 1) >= gWaveController.tileCount ? var_t0 : ((var_a3 + 1) * gWaveController.tileCount) + var_t0;
        var_f12 =
            (gWaveHeightTable[gWaveHeightIndices[var_a0].s[0]] + gWaveHeightTable[gWaveHeightIndices[var_a0].s[1]]) *
            gWaveController.magnitude;
        if (gWaveGenCount > 0) {
            var_f12 += waves_get_y(arg0, sp70, sp6C + 1);
        }
        var_a0 = sp58 + sp70 + ((sp6C + 1) * sp60);
        var_v0 = D_800E3178[var_a0];
        if (D_800E3178[var_a0] < 0x7F) {
            var_f12 *= gWaveController.unk44 + (var_v0 * var_f16);
        }

        if ((var_t0 + 1) >= gWaveController.tileCount) {
            var_a0 = var_a3 * gWaveController.tileCount;
        } else {
            var_a0 = (var_t0 + 0) + (var_a3 * gWaveController.tileCount) + 1;
        }
        var_f2 =
            (gWaveHeightTable[gWaveHeightIndices[var_a0].s[0]] + gWaveHeightTable[gWaveHeightIndices[var_a0].s[1]]) *
            gWaveController.magnitude;
        if (gWaveGenCount > 0) {
            var_f2 += waves_get_y(arg0, sp70 + 1, sp6C);
        }
        var_a0 = sp58 + sp70 + (sp6C * sp60);
        var_a0++;
        var_v0 = D_800E3178[var_a0];
        if (D_800E3178[var_a0] < 0x7F) {
            var_f2 *= gWaveController.unk44 + (var_v0 * var_f16);
        }

        if (gWaveController.doubleDensity) {
            spA0 /= 2.0f;
            var_f12 /= 2.0f;
            var_f2 /= 2.0f;
        }

        spA4 = 0.0f;
        arg3X = (spA0 - var_f2) * sp90;
        arg3Y = sp90 * sp94;
        arg3Z = (spA0 - var_f12) * sp94;
    } else {
        if ((var_t0 + 1) >= gWaveController.tileCount) {
            var_a0 = var_a3 * gWaveController.tileCount;
        } else {
            var_a0 = (var_t0 + 0) + (var_a3 * gWaveController.tileCount) + 1;
        }
        spA0 = (gWaveHeightTable[gWaveHeightIndices[var_a0].s[0]] + gWaveHeightTable[gWaveHeightIndices[var_a0].s[1]]) *
               gWaveController.magnitude;
        if (gWaveGenCount > 0) {
            spA0 += waves_get_y(arg0, sp70 + 1, sp6C);
        }
        var_a0 = sp58 + sp70 + (sp6C * sp60);
        var_a0++;
        var_v0 = D_800E3178[var_a0];
        if (D_800E3178[var_a0] < 0x7F) {
            spA0 *= gWaveController.unk44 + (var_v0 * var_f16);
        }

        var_a0 =
            (var_a3 + 1) >= gWaveController.tileCount ? var_t0 : ((var_a3 + 1) * gWaveController.tileCount) + var_t0;
        var_f12 =
            (gWaveHeightTable[gWaveHeightIndices[var_a0].s[0]] + gWaveHeightTable[gWaveHeightIndices[var_a0].s[1]]) *
            gWaveController.magnitude;
        if (gWaveGenCount > 0) {
            var_f12 += waves_get_y(arg0, sp70, sp6C + 1);
        }
        var_a0 = sp58 + sp70 + ((sp6C + 1) * sp60);
        var_v0 = (tempD_800E3178 = D_800E3178)[var_a0];
        if (var_v0 < 0x7F) {
            var_f12 *= gWaveController.unk44 + (var_v0 * var_f16);
        }

        var_a0 = (var_t0 + 1) >= gWaveController.tileCount ? 0 : (var_t0 + 1);
        if ((var_a3 + 1) < gWaveController.tileCount) {
            var_a0 += (var_a3 + 1) * gWaveController.tileCount;
        }

        var_f2 =
            (gWaveHeightTable[gWaveHeightIndices[var_a0].s[0]] + gWaveHeightTable[gWaveHeightIndices[var_a0].s[1]]) *
            gWaveController.magnitude;
        if (gWaveGenCount > 0) {
            var_f2 += waves_get_y(arg0, sp70 + 1, sp6C + 1);
        }
        var_a0 = sp58 + sp70 + ((sp6C + 1) * sp60);
        var_a0++;
        var_v0 = D_800E3178[var_a0];
        if (var_v0 < 0x7F) {
            var_f2 *= gWaveController.unk44 + (var_v0 * var_f16);
        }

        if (gWaveController.doubleDensity) {
            spA0 /= 2.0f;
            var_f12 /= 2.0f;
            var_f2 /= 2.0f;
        }

        spA4 = sp94;
        arg3X = sp90 * (var_f12 - var_f2);
        arg3Y = sp90 * sp94;
        arg3Z = sp94 * (spA0 - var_f2);
    }

    var_f16 = sqrtf((arg3X * arg3X) + (arg3Y * arg3Y) + (arg3Z * arg3Z));
    if (var_f16 != 0.0 && arg3Y != 0.0) {
        arg3X /= var_f16;
        arg3Y /= var_f16;
        arg3Z /= var_f16;
        sp78 -= (((arg3X * arg1) + (arg3Z * arg2)) - ((spA4 * arg3X) + (spA0 * arg3Y))) / arg3Y;
    }

    if (arg3 != NULL) {
        arg3->x = arg3X;
        arg3->y = arg3Y;
        arg3->z = arg3Z;
    }

    return sp78;
}

void func_800BBDDC(LevelModel *level, LevelHeader *header) {
    func_800BBE08(level, header);
    func_800BBF78(level);
}

// determines current bounding box, batch and texture
void func_800BBE08(LevelModel *level, LevelHeader *header) {
    s16 numSegments;
    s32 j;
    TriangleBatchInfo *curBatch;
    s32 i;
    s32 colourID;
    LevelModelSegmentBoundingBox *bb;
    LevelModelSegment *segment;

    numSegments = level->numberOfSegments;
    curBatch = 0;

    for (i = 0; curBatch == 0 && i < numSegments; i++) {
        segment = &level->segments[i];
        for (j = 0; curBatch == 0 && j < segment->numberOfBatches; j++) {
            if ((segment->batches[j].flags & (RENDER_UNK_1000000 | RENDER_WATER | RENDER_HIDDEN)) ==
                (RENDER_UNK_1000000 | RENDER_WATER)) {
                curBatch = &segment->batches[j];
            }
        }
    }

    if (curBatch == 0) {
        i = 0;
    } else {
        i--;
    }
    bb = &level->segmentsBoundingBoxes[i];
    gWaveBoundingBoxDiffX = bb->x2 - bb->x1;
    gWaveBoundingBoxDiffZ = bb->z2 - bb->z1;
    gWaveBoundingBoxX1 = bb->x1;
    gWaveBoundingBoxZ1 = bb->z1;
    gWaveBatch = curBatch;
    gWaveTexture = level->textures[curBatch->textureIndex].texture;
    // Change these batch flags to 0, 1, 2 and 4
    colourID = (curBatch->flags & (RENDER_UNK_40000000 | RENDER_UNK_20000000 | RENDER_UNK_10000000)) >> 28;
    if (colourID > 0) {
        D_800E3180 = header->unk70[colourID];
    } else {
        D_800E3180 = NULL;
    }
}

void func_800BBF78(LevelModel *model) {
    LevelModelSegmentBoundingBox *levelSegmentBoundingBoxes;
    s32 j;
    s32 temp_t1;
    s32 segmentVertexY;
    s32 temp_t2;
    s32 pad;
    s32 subdivisions;
    LevelModelSegment *levelSegments;
    s32 i;
    s32 var_v0;
    LevelModel_Alternate *otherModel;

    levelSegments = model->segments;
    levelSegmentBoundingBoxes = model->segmentsBoundingBoxes;
    subdivisions = gWaveController.subdivisions;
    if (gWaveController.doubleDensity) {
        subdivisions *= 2;
    }
    gWaveBlockBoundsX1 = levelSegmentBoundingBoxes->x1;
    gWaveBlockBoundsX2 = levelSegmentBoundingBoxes->x2;
    gWaveBlockBoundsZ1 = levelSegmentBoundingBoxes->z1;
    gWaveBlockBoundsZ2 = levelSegmentBoundingBoxes->z2;
    for (i = 1; i < model->numberOfSegments; i++) {
        if (levelSegmentBoundingBoxes[i].x1 < gWaveBlockBoundsX1) {
            gWaveBlockBoundsX1 = levelSegmentBoundingBoxes[i].x1;
        }
        if (gWaveBlockBoundsX2 < levelSegmentBoundingBoxes[i].x2) {
            gWaveBlockBoundsX2 = levelSegmentBoundingBoxes[i].x2;
        }
        if (levelSegmentBoundingBoxes[i].z1 < gWaveBlockBoundsZ1) {
            gWaveBlockBoundsZ1 = levelSegmentBoundingBoxes[i].z1;
        }
        if (gWaveBlockBoundsZ2 < levelSegmentBoundingBoxes[i].z2) {
            gWaveBlockBoundsZ2 = levelSegmentBoundingBoxes[i].z2;
        }
    }

    gWaveBlockPosX = gWaveBoundingBoxX1;
    while (gWaveBlockBoundsX1 < gWaveBlockPosX) {
        gWaveBlockPosX -= gWaveBoundingBoxDiffX;
    }

    gWaveBlockPosZ = gWaveBoundingBoxZ1;
    while (gWaveBlockBoundsZ1 < gWaveBlockPosZ) {
        gWaveBlockPosZ -= gWaveBoundingBoxDiffZ;
    }

    gWaveTileCountX = ((gWaveBlockBoundsX2 - gWaveBlockPosX) / gWaveBoundingBoxDiffX) + 1;
    gWaveTileCountZ = ((gWaveBlockBoundsZ2 - gWaveBlockPosZ) / gWaveBoundingBoxDiffZ) + 1;
    gWaveTileGridCount = (subdivisions * gWaveTileCountX) + 1;

    if (D_800E30D4 != NULL) {
        mempool_free(D_800E30D4);
    }
    D_800E30D4 = mempool_alloc_safe(gWaveTileCountX * gWaveTileCountZ * sizeof(uintptr_t), COLOUR_TAG_CYAN);

    if (gWaveModel != NULL) {
        mempool_free(gWaveModel);
    }

    // clang-format off
    gWaveModel = mempool_alloc_safe(
        (model->numberOfSegments * sizeof(LevelModel_Alternate)) + (gWaveTileGridCount * 8) + 0x880,
        COLOUR_TAG_CYAN
    );
    // clang-format on

    gWaveGenList = (WaveGen *) ((u32) gWaveModel + model->numberOfSegments * sizeof(LevelModel_Alternate));
    gWaveGenObjs = (Object **) (gWaveGenList + sizeof(WaveGen *) * 8);
    D_800E3184 = (unk800E3184 *) (gWaveGenObjs + 32);

    for (i = 0; i < (gWaveTileGridCount * 8); i++) {
        D_800E3184->unk0[i] = 0xFF;
    }

    // 0x20 / 32 sizeof what?
    for (i = 0; i < 32; i++) {
        gWaveGenObjs[i] = 0;
    }

    gWaveGenCount = 0;

    for (i = 0; i < (gWaveTileCountX * gWaveTileCountZ); i++) {
        D_800E30D4[i] = 0;
    }

    for (i = 0; i < ARRAY_COUNT(D_8012A0E8); i++) {
        D_8012A0E8[i] = 0;
    }

#ifdef TARGET_PORT
    sWaveTileMapValid = FALSE;
#endif
    gNumberOfLevelSegments = model->numberOfSegments;
    for (i = 0; i < gNumberOfLevelSegments; i++) {
        temp_t1 = levelSegmentBoundingBoxes[i].x1 - gWaveBlockPosX + 8;
        temp_t2 = levelSegmentBoundingBoxes[i].z1 - gWaveBlockPosZ + 8;
        temp_t1 = ((temp_t1 / gWaveBoundingBoxDiffX) * gWaveBoundingBoxDiffX) + gWaveBlockPosX;
        temp_t2 = ((temp_t2 / gWaveBoundingBoxDiffZ) * gWaveBoundingBoxDiffZ) + gWaveBlockPosZ;
        segmentVertexY = 0;
        for (j = 0; j < levelSegments[i].numberOfBatches; j++) {
            if ((levelSegments[i].batches[j].flags & RENDER_WATER) &&
                (levelSegments[i].batches[j].flags & RENDER_UNK_0400000)) {
                segmentVertexY = levelSegments[i].vertices[levelSegments[i].batches[j].verticesOffset].y;
            }
        }

        otherModel = &gWaveModel[i];
        otherModel->block = &levelSegments[i];
        otherModel->originX = temp_t1;
        otherModel->originY = segmentVertexY;
        otherModel->originZ = temp_t2;
        otherModel->unkA = (temp_t1 - gWaveBlockPosX) / gWaveBoundingBoxDiffX;
        otherModel->unkB = (temp_t2 - gWaveBlockPosZ) / gWaveBoundingBoxDiffZ;
        otherModel->unkC = otherModel->unkA + (otherModel->unkB * gWaveTileCountX);
        otherModel->unk12 = 0;
        otherModel->unk10 = 0;
        if (levelSegments[i].hasWaves != 0) {
            var_v0 = otherModel->unkA * subdivisions;
            while (var_v0 >= gWaveController.tileCount) {
                var_v0 -= gWaveController.tileCount;
            }
            otherModel->unk12 = var_v0;
            var_v0 = otherModel->unkB * subdivisions;
            while (var_v0 >= gWaveController.tileCount) {
                var_v0 -= gWaveController.tileCount;
            }
            otherModel->unk10 = var_v0;
            D_8012A0E8[otherModel->unkB] |= (1 << otherModel->unkA);
        }

        for (j = 0; j < 4; j++) {
            otherModel->unk14[0].unk0[j] = 0x80;
            otherModel->unk14[1].unk0[j] = 0x80;
        }
    }
}

void func_800BC6C8(void) {
    s32 i;
    s32 j;
    s32 k;
    s32 var_s0;
    s32 var_v0;
    f32 sp34[0x80];

    var_v0 = 0x4000 / gWaveController.subdivisions;
    var_s0 = 0;
    for (i = 0; i < gWaveController.subdivisions;) {
        sp34[i++] = sins_f(var_s0);
        var_s0 += var_v0;
    }
    sp34[0] = 0.0f;
    sp34[gWaveController.subdivisions] = 1.0f;

    k = 0;
    for (i = 0; i <= gWaveController.subdivisions; i++) {
        for (j = 0; j <= gWaveController.subdivisions; j++) {
            D_800E304C[4][k] = 1.0f;
            k++;
        }
    }

    k = 0;
    for (i = 0; i <= gWaveController.subdivisions; i++) {
        for (j = 0; j <= gWaveController.subdivisions; j++) {
            D_800E304C[1][k] = sp34[i];
            k++;
        }
    }

    k = 0;
    for (i = 0; i <= gWaveController.subdivisions; i++) {
        for (j = 0; j <= gWaveController.subdivisions;) {
            D_800E304C[3][k++] = sp34[j++];
        }
    }

    k = 0;
    for (i = 0; i <= gWaveController.subdivisions; i++) {
        for (j = 0; j <= gWaveController.subdivisions;) {
            D_800E304C[5][k++] = sp34[gWaveController.subdivisions - j++];
        }
    }

    k = 0;
    for (i = 0; i <= gWaveController.subdivisions; i++) {
        for (j = 0; j <= gWaveController.subdivisions; j++) {
            D_800E304C[7][k] = sp34[gWaveController.subdivisions - i];
            k++;
        }
    }

    for (i = 0; i <= gWaveController.subdivisions; i++) {
        for (j = i; j <= gWaveController.subdivisions; j++) {
            D_800E304C[0][i * (gWaveController.subdivisions + 1) + j] = sp34[i];
            D_800E304C[0][j * (gWaveController.subdivisions + 1) + i] = sp34[i];
        }
    }

    for (i = 0; i <= gWaveController.subdivisions; i++) {
        for (j = i; j <= gWaveController.subdivisions; j++) {
            D_800E304C[2][(i * (gWaveController.subdivisions + 1)) + gWaveController.subdivisions - j] = sp34[i];
            D_800E304C[2][(j * (gWaveController.subdivisions + 1)) + gWaveController.subdivisions - i] = sp34[i];
        }
    }

    for (i = 0; i <= gWaveController.subdivisions; i++) {
        for (j = i; j <= gWaveController.subdivisions; j++) {
            D_800E304C[6][(gWaveController.subdivisions * (gWaveController.subdivisions + 1)) -
                          (i * (gWaveController.subdivisions + 1)) + j] = sp34[i];
            D_800E304C[6][(gWaveController.subdivisions * (gWaveController.subdivisions + 1)) -
                          (j * (gWaveController.subdivisions + 1)) + i] = sp34[i];
        }
    }

    for (i = 0; i <= gWaveController.subdivisions; i++) {
        for (j = i; j <= gWaveController.subdivisions; j++) {
            // clang-format off
            D_800E304C[8][(gWaveController.subdivisions * (gWaveController.subdivisions + 1)) - (i * (gWaveController.subdivisions + 1)) + gWaveController.subdivisions - j] = sp34[i];
            D_800E304C[8][(gWaveController.subdivisions * (gWaveController.subdivisions + 1)) - (j * (gWaveController.subdivisions + 1)) + gWaveController.subdivisions - i] = sp34[i];
            // clang-format on
        }
    }
}

void func_800BCC70(LevelModel *model) {
    s32 i;
    u32 pad_sp188;
    s32 sp184;
    s32 k;
    s32 var_t4;
    s32 var_t8;
    f32 y;
    f32 x;
    f32 z;
    f32 stepX;
    f32 stepZ;
    s32 collisionCount;
    s32 sp140[8];
    s32 j;
    s32 var_a1;
    s32 var_a2;
    s32 var_a3;
    s32 var_s2;
    s32 subdivisions;
    s32 var_s5;
    f32 colY[30];
    f32 *spA8;
    Vec2i *spA4;
    u8 *spA0;

    subdivisions = gWaveController.subdivisions;
    if (gWaveController.doubleDensity) {
        subdivisions *= 2;
    }
    gWaveTileTotal = (subdivisions + 1) * (subdivisions + 1);
    if (D_800E3178 != NULL) {
        mempool_free(D_800E3178);
    }
    D_800E3178 = mempool_alloc_safe(model->numberOfSegments * gWaveTileTotal, COLOUR_TAG_CYAN);
    spA0 = mempool_alloc_safe(model->numberOfSegments * 4, COLOUR_TAG_CYAN);
    spA4 = mempool_alloc_safe((gWaveTileCountX * gWaveTileCountZ) * 8, COLOUR_TAG_CYAN);
    spA8 = mempool_alloc_safe((subdivisions * 4) + 4, COLOUR_TAG_CYAN);

    // temp assignment required for match
    pad_sp188 = -1;
    for (var_a3 = 0; var_a3 < (gWaveTileCountX * gWaveTileCountZ); var_a3++) {
        spA4[var_a3].i[0] = -1;
        spA4[var_a3].i[1] = pad_sp188;
    }

    for (k = 0; k <= subdivisions; k++) {
        spA8[k] = ((subdivisions - (k << 1)) / (f32) subdivisions) * 8.0f;
    }

    stepX = gWaveBoundingBoxW / subdivisions;
    stepZ = gWaveBoundingBoxH / subdivisions;
    for (i = 0, var_s5 = 0; i < model->numberOfSegments; i++) {
        if (D_8012A0E8[gWaveModel[i].unkB] & (1 << gWaveModel[i].unkA)) {
            spA4[(gWaveModel[i].unkB * gWaveTileCountX) + gWaveModel[i].unkA].i[0] = i;
            spA4[(gWaveModel[i].unkB * gWaveTileCountX) + gWaveModel[i].unkA].i[1] = var_s5;
            y = gWaveModel[i].originY;
            z = gWaveModel[i].originZ;
            for (sp184 = 0; sp184 <= subdivisions; sp184++) {
                x = gWaveModel[i].originX;
                for (k = 0; k <= subdivisions; k++) {
                    // var_v0 stores the length of spAC
                    collisionCount = collision_get_y(i, spA8[k] + x, spA8[sp184] + z, colY);
                    if (collisionCount == 0) {
                        var_a2 = 255;
                    } else {
                        j = 0;
                        while (j < collisionCount - 1 && y <= colY[j]) {
                            j++;
                        }
                        if (y < colY[j]) {
                            var_a2 = 0;
                        } else if (y == colY[j]) {
                            var_a2 = 255;
                        } else {
                            var_a2 = (y - colY[j]) * gWaveController.unk48;
                            if (var_a2 > 511) {
                                var_a2 = 511;
                            }
                            var_a2 >>= 1;
                        }
                    }
                    D_800E3178[var_s5++] = var_a2;
                    x += stepX;
                }
                z += stepZ;
            }
        } else {
            // clang-format off
            // @note \ required here
            for (k = 0; k < gWaveTileTotal; k++) { \
                D_800E3178[var_s5++] = 255;
            }
            // clang-format on
        }
    }

    for (sp184 = 0; sp184 < gWaveTileCountZ; sp184++) {
        for (k = 0; k < gWaveTileCountX; k++) {
            var_t4 = spA4[(sp184 * gWaveTileCountX) + k].i[1];
            if (var_t4 != -1) {
                if (sp184 < (gWaveTileCountZ - 1)) {
                    collisionCount = spA4[((sp184 + 1) * gWaveTileCountX) + k].i[1];
                    if (collisionCount != -1) {
                        var_a1 = ((subdivisions + 1) * subdivisions) + var_t4 + 1;
                        j = collisionCount + 1;
                        for (var_a3 = 0; var_a3 < subdivisions - 1; var_a3++) {
                            var_a2 = (D_800E3178[var_a1] + D_800E3178[j]) >> 1;
                            D_800E3178[var_a1] = var_a2;
                            D_800E3178[j] = var_a2;
                            j++;
                            var_a1++;
                        }
                    }
                }
                if (k < (gWaveTileCountX - 1)) {
                    collisionCount = spA4[(sp184 * gWaveTileCountX) + k + 1].i[1];
                    if (collisionCount != -1) {
                        var_a1 = (subdivisions * 2) + var_t4 + 1;
                        j = collisionCount + subdivisions + 1;
                        for (var_a3 = 0; var_a3 < subdivisions - 1; var_a3++) {
                            var_a2 = (D_800E3178[var_a1] + D_800E3178[j]) >> 1;
                            D_800E3178[var_a1] = var_a2;
                            if (!j) {}
                            D_800E3178[j] = var_a2;
                            j += subdivisions;
                            j++;
                            var_a1 += subdivisions;
                            var_a1++;
                        }
                    }
                }
            }
        }
    }

    for (var_t4 = 0, i = 0; i < model->numberOfSegments; i++, var_t4 += gWaveTileTotal) {
        spA0[(i * 4) + 0] = D_800E3178[var_t4];
        spA0[(i * 4) + 1] = D_800E3178[var_t4 + (subdivisions)];
        spA0[(i * 4) + 2] = D_800E3178[var_t4 + ((subdivisions + 1) * subdivisions)];
        spA0[(i * 4) + 3] = D_800E3178[var_t4 + ((subdivisions + 1) * (subdivisions + 1)) - 1];
    }

    for (var_t4 = 0, i = 0; i < model->numberOfSegments; i++, var_t4 += gWaveTileTotal) {
        var_s5 = (gWaveModel[i].unkB * gWaveTileCountX) + gWaveModel[i].unkA;
        if (spA4[var_s5].i[0] != -1) {
            for (var_a3 = 0; var_a3 < ARRAY_COUNT(sp140); var_a3++) {
                sp140[var_a3] = -1;
            }

            if (gWaveModel[i].unkB > 0) {
                if (gWaveModel[i].unkA > 0) {
                    sp140[0] = spA4[var_s5 - gWaveTileCountX - 1].i[0];
                }
                sp140[1] = spA4[var_s5 - gWaveTileCountX].i[0];
                if (gWaveModel[i].unkA < gWaveTileCountX - 1) {
                    sp140[2] = spA4[var_s5 - gWaveTileCountX + 1].i[0];
                }
            }

            if (gWaveModel[i].unkA > 0) {
                sp140[3] = spA4[var_s5 - 1].i[0];
            }

            if (gWaveModel[i].unkA < (gWaveTileCountX - 1)) {
                sp140[4] = spA4[var_s5 + 1].i[0];
            }

            if (gWaveModel[i].unkB < (gWaveTileCountZ - 1)) {
                if (gWaveModel[i].unkA > 0) {
                    sp140[5] = spA4[var_s5 + gWaveTileCountX - 1].i[0];
                }
                sp140[6] = spA4[var_s5 + gWaveTileCountX].i[0];
                if (gWaveModel[i].unkA < gWaveTileCountX - 1) {
                    sp140[7] = spA4[var_s5 + gWaveTileCountX + 1].i[0];
                }
            }

            var_a3 = 1;
            var_a2 = spA0[i * 4];
            if (sp140[0] != -1) {
                var_a3++;
                var_a2 += spA0[(sp140[0] * 4) + 3];
            }

            if (sp140[1] != -1) {
                var_a3++;
                var_a2 += spA0[(sp140[1] * 4) + 2];
            }

            if (sp140[3] != -1) {
                var_a3++;
                var_a2 += spA0[(sp140[3] * 4) + 1];
            }
            D_800E3178[var_t4] = var_a2 / var_a3;

            var_a2 = spA0[(i * 4) + 1];
            var_a3 = 1;
            if (sp140[1] != -1) {
                var_a3++;
                var_a2 += spA0[(sp140[1] * 4) + 3];
            }

            if (sp140[2] != -1) {
                var_a3++;
                var_a2 += spA0[(sp140[2] * 4) + 2];
            }

            if (sp140[4] != -1) {
                var_a3++;
                var_a2 += spA0[sp140[4] * 4];
            }
            D_800E3178[var_t4 + subdivisions] = var_a2 / var_a3;

            var_a2 = spA0[(i * 4) + 2];
            var_a3 = 1;
            if (sp140[3] != -1) {
                var_a3++;
                var_a2 += spA0[(sp140[3] * 4) + 3];
            }

            if (sp140[5] != -1) {
                var_a3++;
                var_a2 += spA0[(sp140[5] * 4) + 1];
            }

            if (sp140[6] != -1) {
                var_a3++;
                var_a2 += spA0[sp140[6] * 4];
            }
            D_800E3178[var_t4 + ((subdivisions + 1) * subdivisions)] = var_a2 / var_a3;

            var_a2 = spA0[(i * 4) + 3];
            var_a3 = 1;
            if (sp140[4] != -1) {
                var_a3++;
                var_a2 += spA0[(sp140[4] * 4) + 2];
            }

            if (sp140[6] != -1) {
                var_a3++;
                var_a2 += spA0[(sp140[6] * 4) + 1];
            }

            if (sp140[7] != -1) {
                var_a3++;
                var_a2 += spA0[sp140[7] * 4];
            }

            D_800E3178[var_t4 + ((subdivisions + 1) * (subdivisions + 1)) - 1] = var_a2 / var_a3;
        }
    }

    mempool_free(spA8);
    mempool_free(spA4);
    mempool_free(spA0);
}

s32 func_800BDC80(s32 arg0, unk8011C3B8 *arg1, unk8011C8B8 *arg2, f32 shadowXNegPosition, f32 shadowZNegPosition,
                  f32 shadowXPosition, f32 shadowZPosition) {
    s32 colCount;
    s32 startCol;
    s32 startRow;
    s32 currentRow;
    s32 currentCol;
    s32 endCol;
    s32 endRow;
    s32 colOffset;
    s32 rowOffset;
    s32 counter;
    f32 temp_fs0;
    f32 temp_fs1;
    f32 temp_fs3;
    f32 var_fs0;
    f32 var_fs1;
    s16 sp332;
    s16 spD8[300];
    s16 temp_fp;
    s16 temp_s2;
    s16 var_s3_2;
    f32 stepX;
    f32 stepZ;
    f32 temp_fs2;
    s32 var_s0;
    s32 var_s2;
    s32 var_s4;
    s32 temp_t0;

    temp_t0 = arg0 * gWaveTileTotal;
    stepX = gWaveVtxStepX;
    stepZ = gWaveVtxStepZ;
    temp_fs2 = (1.0f - gWaveController.unk44) / 127.0f;
    if (gWaveController.doubleDensity != 0) {
        var_fs1 = 0.5f;
        stepX *= 0.5;
        stepZ *= 0.5;
        colCount = gWaveController.subdivisions * 2;
    } else {
        var_fs1 = 1.0f;
        colCount = gWaveController.subdivisions;
    }

    shadowXNegPosition -= gWaveModel[arg0].originX;
    shadowZNegPosition -= gWaveModel[arg0].originZ;
    shadowXPosition -= gWaveModel[arg0].originX;
    shadowZPosition -= gWaveModel[arg0].originZ;
    if (shadowXNegPosition < 0.0f) {
        startCol = 0;
    } else {
        startCol = (s32) (shadowXNegPosition / stepX);
    }
    if (shadowZNegPosition < 0.0f) {
        startRow = 0;
    } else {
        startRow = (s32) (shadowZNegPosition / stepZ);
    }
    if (gWaveBoundingBoxW <= shadowXPosition) {
        endCol = colCount;
    } else {
        endCol = (s32) (shadowXPosition / stepX) + 1;
    }
    if (gWaveBoundingBoxH <= shadowZPosition) {
        endRow = colCount;
    } else {
        endRow = (s32) (shadowZPosition / stepX) + 1;
    }
    colOffset = gWaveModel[arg0].unk12 + startCol;
    while (colOffset >= gWaveController.tileCount) {
        colOffset -= gWaveController.tileCount;
    }
    rowOffset = gWaveModel[arg0].unk10 + startRow;
    while (rowOffset >= gWaveController.tileCount) {
        rowOffset -= gWaveController.tileCount;
    }

    for (currentRow = startRow, counter = 0; currentRow <= endRow; currentRow++) {
        var_s0 = colOffset;

        var_s2 = (rowOffset * gWaveController.tileCount) + var_s0;
        var_s4 = temp_t0 + startCol + (currentRow * colCount);
        for (currentCol = startCol; currentCol <= endCol; currentCol++) {

            var_fs0 =
                (gWaveHeightTable[gWaveHeightIndices[var_s2].x] + gWaveHeightTable[gWaveHeightIndices[var_s2].y]) *
                gWaveController.magnitude;
            if (gWaveGenCount > 0) {
                var_fs0 += waves_get_y(arg0, currentCol, currentRow);
            }

            if (D_800E3178[var_s4] < 0x7F) {
                var_fs0 *= gWaveController.unk44 + ((s32) D_800E3178[var_s4] * temp_fs2);
            }
            spD8[counter] = gWaveModel[arg0].originY + (s16) (var_fs0 * var_fs1);
            counter++;
            var_s0++;
            var_s4++;
            var_s2++;
            if (var_s0 >= gWaveController.tileCount) {
                var_s0 -= gWaveController.tileCount;
                var_s2 -= gWaveController.tileCount;
            }
        }
        rowOffset++;
        if (rowOffset >= gWaveController.tileCount) {
            rowOffset -= gWaveController.tileCount;
        }
    }

    // FAKE
    temp_fs3 = (stepX * stepZ) * (stepX * stepZ);
    colCount = (endCol - startCol) + 1;
    sp332 = gWaveModel[arg0].originZ + (s16) (startRow * stepZ);

    for (currentRow = startRow, counter = 0; currentRow < endRow; currentRow++) {
        temp_fp = gWaveModel[arg0].originZ + (s16) ((currentRow + 1) * stepZ);
        var_s3_2 = gWaveModel[arg0].originX + (s16) (startCol * stepX);

        for (currentCol = startCol; currentCol < endCol; currentCol++) {
            temp_s2 = gWaveModel[arg0].originX + (s16) ((currentCol + 1) * stepX);

            arg1[counter].x1 = var_s3_2;
            arg1[counter].x2 = var_s3_2;
            arg1[counter].x3 = temp_s2;
            arg1[counter].y1 = spD8[(currentCol - startCol) + ((currentRow - startRow) * colCount)];
            arg1[counter].y2 = spD8[(currentCol - startCol) + (((currentRow - startRow) + 1) * colCount)];
            arg1[counter].y3 = spD8[((currentCol - startCol) + 1) + ((currentRow - startRow) * colCount)];
            arg1[counter].z1 = sp332;
            arg1[counter].z2 = temp_fp;
            arg1[counter].z3 = sp332;
            temp_fs0 = (arg1[counter].y1 - arg1[counter].y3) * stepZ;
            temp_fs3 = stepX * stepZ;
            temp_fs1 = (arg1[counter].y1 - arg1[counter].y2) * stepX;
            temp_fs2 = sqrtf((temp_fs0 * temp_fs0) + (temp_fs3 * temp_fs3) + (temp_fs1 * temp_fs1));
            if (temp_fs2 > 0.0f) {
                temp_fs2 = 1 / temp_fs2;
                arg2[counter].x = temp_fs0 * temp_fs2;
                arg2[counter].y = temp_fs3 * temp_fs2;
                arg2[counter].z = temp_fs1 * temp_fs2;

                arg2[counter].unkC_union.w =
                    -((arg1[counter].x1 * arg2[counter].x) + (arg1[counter].y1 * arg2[counter].y) +
                      (arg1[counter].z1 * arg2[counter].z));
                counter++;
            }
            arg1[counter].x1 = temp_s2;
            arg1[counter].x2 = var_s3_2;
            arg1[counter].x3 = temp_s2;
            arg1[counter].y1 = spD8[((currentCol - startCol) + 1) + ((currentRow - startRow) * colCount)];
            arg1[counter].y2 = spD8[(currentCol - startCol) + (((currentRow - startRow) + 1) * colCount)];
            arg1[counter].y3 = spD8[((currentCol - startCol) + 1) + (((currentRow - startRow) + 1) * colCount)];
            arg1[counter].z1 = sp332;
            arg1[counter].z2 = temp_fp;
            arg1[counter].z3 = temp_fp;
            temp_fs0 = (arg1[counter].y2 - arg1[counter].y3) * stepZ;
            temp_fs3 = stepX * stepZ;
            temp_fs1 = (arg1[counter].y1 - arg1[counter].y3) * stepX;
            temp_fs2 = sqrtf((temp_fs0 * temp_fs0) + (temp_fs3 * temp_fs3) + (temp_fs1 * temp_fs1));
            if (temp_fs2 > 0.0f) {
                temp_fs2 = 1 / temp_fs2;
                arg2[counter].x = temp_fs0 * temp_fs2;
                arg2[counter].y = temp_fs3 * temp_fs2;
                arg2[counter].z = temp_fs1 * temp_fs2;

                arg2[counter].unkC_union.w =
                    -((arg1[counter].x1 * arg2[counter].x) + (arg1[counter].y1 * arg2[counter].y) +
                      (arg1[counter].z1 * arg2[counter].z));
                counter++;
            }

            var_s3_2 = temp_s2;
        }
        sp332 = temp_fp;
    }

    return counter;
}

Object_Log *obj_wave_init(s32 blockID, f32 x, f32 z) {
    f32 spE4;
    f32 temp_f;
    s32 pad;
    f32 var_f0;
    s32 pad2;
    f32 var_f12;
    s32 var_t4;
    f32 temp_f2;
    s32 spC4;
    s32 spC0;
    f32 var_f18;
    f32 var_f20;
    f32 var_f22;
    s32 spB0;
    s32 var_t1;
    s32 var_a0;
    s16 var_t0;
    s16 var_v1;
    s16 var_a3;
    s16 var_a1;
    f32 var_f2;
    s32 var_v0;
    f32 var_f14;
    s32 var_v0_2;
    s32 var_a2;
    s32 sp80[3];
    s32 sp68[6];
    s32 sp5C[3];
    f32 sp50[3];
    Object_Log *object;

    var_t0 = 128;
    object = NULL;
    if (gWaveHeightTable != NULL && blockID >= 0 && blockID < gNumberOfLevelSegments) {
        object = mempool_alloc_safe((gWaveController.seedSize >> 1) + (sizeof(Object_Log) - 2), COLOUR_TAG_CYAN);
        object->unk0 = gWaveModel[blockID].originY;
        object->unk2 = 0;
        object->unk3 = 1;
        object->unk4 = 0;
        object->unk6 = gWaveController.seedSize;
        var_f20 = gWaveVtxStepZ;
        var_f22 = gWaveVtxStepX;
        temp_f2 = (1.0f - gWaveController.unk44) / 127.0f;
        var_f2 = temp_f2;
        spB0 = (blockID * gWaveTileTotal);
        if (gWaveController.doubleDensity) {
            var_t4 = (gWaveController.subdivisions * 2) + 1;
            var_f20 /= 2.0f;
            var_f22 /= 2.0f;
        } else {
            var_t4 = gWaveController.subdivisions + 1;
        }
        // clang-format off
        x -= gWaveModel[blockID].originX;
        if (x < 0.0f) { x = 0.0f; }
        else if (x >= gWaveBoundingBoxW) { x = gWaveBoundingBoxW - 1; }
        z -= gWaveModel[blockID].originZ;
        if (z < 0.0f) { z = 0.0f; }
        else if (z >= gWaveBoundingBoxH) { z = gWaveBoundingBoxH - 1; }
        // clang-format on
        spC4 = x / var_f22;
        spC0 = z / var_f20;
        object->unk8 = spC4;
        object->unkA = spC0;
        object->blockID = blockID;
        x -= (spC4 * var_f22);
        z -= (spC0 * var_f20);
        var_a0 = gWaveModel[blockID].unk12 + spC4;
        while (var_a0 >= gWaveController.tileCount) {
            var_a0 -= gWaveController.tileCount;
        }

        var_v0 = gWaveModel[blockID].unk10 + spC0;
        while (var_v0 >= gWaveController.tileCount) {
            var_v0 -= gWaveController.tileCount;
        }

        var_t1 = FALSE;
        if (z != var_f20 && x < (((var_f20 - z) / var_f20) * var_f22)) {
            var_t1 = TRUE;
        }

        if (var_t1 != FALSE) {
            sp80[0] = (var_v0 * gWaveController.tileCount) + var_a0;

            if ((var_v0 + 1) >= gWaveController.tileCount) {
                sp80[1] = var_a0;
            } else {
                sp80[1] = ((var_v0 + 1) * gWaveController.tileCount) + var_a0;
            }

            if ((var_a0 + 1) >= gWaveController.tileCount) {
                sp80[2] = (var_v0 * gWaveController.tileCount);
            } else {
                sp80[2] = (var_v0 * gWaveController.tileCount) + var_a0 + 1;
            }

            spE4 = 0.0f;
            sp5C[0] = (spB0 + spC4) + (spC0 * var_t4);
            sp5C[1] = (spB0 + spC4) + ((spC0 + 1) * var_t4);
            sp5C[2] = (spB0 + spC4) + (spC0 * var_t4) + 1;
        } else {
            if ((var_a0 + 1) >= gWaveController.tileCount) {
                sp80[0] = var_v0 * gWaveController.tileCount;
            } else {
                sp80[0] = var_a0 + 1 + (var_v0 * gWaveController.tileCount);
            }

            if ((var_v0 + 1) >= gWaveController.tileCount) {
                sp80[1] = var_a0;
            } else {
                sp80[1] = ((var_v0 + 1) * gWaveController.tileCount) + var_a0;
            }

            if ((var_a0 + 1) >= gWaveController.tileCount) {
                sp80[2] = 0;
            } else {
                sp80[2] = var_a0 + 1;
            }

            if ((var_v0 + 1) < gWaveController.tileCount) {
                sp80[2] += (var_v0 + 1) * gWaveController.tileCount;
            }

            spE4 = var_f22;
            sp5C[0] = (spC4 + spB0) + (spC0 * var_t4) + 1;
            sp5C[1] = (spC4 + spB0) + (spC0 + 1) * var_t4;
            sp5C[2] = (spC4 + spB0) + (spC0 + 1) * var_t4 + 1;
        }

        for (var_a3 = 0; var_a3 < 3; var_a3++) {
            sp68[var_a3 * 2] = gWaveHeightIndices[sp80[var_a3]].s[0];
            sp68[var_a3 * 2 + 1] = gWaveHeightIndices[sp80[var_a3]].s[1];
            sp50[var_a3] = 1.0f;

            var_a2 = D_800E3178[sp5C[var_a3]];
            if (var_a2 < 0x7F) {
                sp50[var_a3] *= gWaveController.unk44 + (var_a2 * var_f2);
            }
        }

        if (gWaveController.doubleDensity) {
            sp50[0] /= 2.0;
            sp50[1] /= 2.0;
            sp50[2] /= 2.0;
        }

        for (var_a3 = 0; var_a3 < (gWaveController.seedSize >> 1); var_a3++) {
            temp_f = (gWaveHeightTable[sp68[0]] + gWaveHeightTable[sp68[1]]) * sp50[0];
            var_f12 = (gWaveHeightTable[sp68[2]] + gWaveHeightTable[sp68[3]]) * sp50[1];
            var_f0 = (gWaveHeightTable[sp68[4]] + gWaveHeightTable[sp68[5]]) * sp50[2];
            if (var_t1 != FALSE) {
                var_f2 = (temp_f - var_f0) * var_f20;
                var_f14 = (temp_f - var_f12) * var_f22;
            } else {
                var_f2 = (var_f12 - var_f0) * var_f20;
                var_f14 = (temp_f - var_f0) * var_f22;
            }
            var_f18 = var_f20 * var_f22;
            var_f0 = sqrtf((var_f2 * var_f2) + (var_f18 * var_f18) + (var_f14 * var_f14));
            var_f2 /= var_f0;
            var_f14 /= var_f0;
            var_f12 = var_f18 / var_f0;
            var_v0_2 =
                -(s32) (((var_f2 * x) + (var_f14 * z) - ((spE4 * var_f2) + (temp_f * var_f12))) * 16.0f / var_f12);
            if (var_v0_2 >= var_t0 || var_v0_2 < -var_t0) {
                var_v1 = 0;
                do {
                    var_t0 += var_t0;
                    var_v1++;
                } while (var_v0_2 >= var_t0 || var_v0_2 < -var_t0);

                for (var_a1 = 0; var_a1 < var_a3; var_a1++) {
                    object->unkE[var_a1] >>= var_v1;
                }
                object->unk2 += var_v1;
            }
            object->unkE[var_a3] = (var_v0_2 >> object->unk2);
            for (var_a1 = 0; var_a1 < 6; var_a1++) {
                sp68[var_a1] += 2;
                while (sp68[var_a1] >= gWaveController.seedSize) {
                    sp68[var_a1] -= gWaveController.seedSize;
                }
            }
        }
    }

    return object;
}

/**
 * Finds the wave height and returns it for the given object.
 */
f32 obj_wave_height(Object_Log *log, s32 updateRate) {
    s32 var_t0;
    f32 y;

    log->unk4 += updateRate;
    while (log->unk4 >= log->unk6) {
        log->unk4 -= log->unk6;
    }
    var_t0 = log->unkE[log->unk4 >> 1];
    if (log->unk4 & 1) {
        if (log->unk4 + 1 >= log->unk6) {
            var_t0 += log->unkE[0];
        } else {
            var_t0 += log->unkE[(log->unk4 >> 1) + 1];
        }
        if (log->unk2 > 0) {
            var_t0 <<= (log->unk2 - 1);
        } else {
            var_t0 >>= 1;
        }
    } else {
        var_t0 <<= log->unk2;
    }
    y = (((f32) var_t0 / 16.0) + (f32) log->unk0);
    y *= gWaveController.magnitude;
    y += waves_get_y(log->blockID, log->unk8, log->unkA);
    return y;
}

// height related calculation?
f32 waves_get_y(s32 blockID, s32 arg1, s32 arg2) {
    f32 dist;
    f32 distSq;
    f32 diffX;
    f32 diffZ;
    f32 temp_f24;
    f32 zeroCheck;
    f32 temp_f30;
    f32 stepX;
    f32 y;
    f32 stepZ;
    u32 var_s0;
    s32 temp_a1;
    s32 i;
    s32 subdivisons;
    s32 temp_0;
    unk800E3184 *temp_a3;
    WaveGen *gen;

    y = 0.0f;
    if (gWaveGenCount <= 0) {
        return y;
    }

    subdivisons = gWaveController.subdivisions;
    stepX = gWaveVtxStepX;
    stepZ = gWaveVtxStepZ;
    if (gWaveController.doubleDensity) {
        subdivisons *= 2;
        stepX /= 2.0f;
        stepZ /= 2.0f;
    }
    temp_a1 = (gWaveModel[blockID].unkA * subdivisons) + arg1;
    temp_a3 = &D_800E3184[temp_a1];
    if (temp_a3->unk0[0] != 0xFF) {
        temp_0 = arg2 + (subdivisons * gWaveModel[blockID].unkB);
        temp_f30 = gWaveBlockPosX + (temp_a1 * stepX);
        temp_f24 = gWaveBlockPosZ + (temp_0 * stepZ);
        zeroCheck = 0;
        i = 0;
        do {
            gen = &gWaveGenList[temp_a3->unk0[i]];
            if (gen->minZ <= temp_f24 && temp_f24 <= gen->maxZ) {
                diffX = temp_f30 - gen->x_position;
                diffZ = temp_f24 - gen->z_position;
                distSq = (diffX * diffX) + (diffZ * diffZ);
                if (distSq < gen->radiusSq) {
                    dist = sqrtf(distSq);
                    var_s0 = gen->unk1A;
                    if (gen->unk30) {
                        if (diffX < zeroCheck) {
                            var_s0 -= (s32) (diffX * gen->unk20);
                        } else {
                            var_s0 += (s32) (diffX * gen->unk20);
                        }
                    } else if (gen->unk31) {
                        if (diffX < zeroCheck) {
                            var_s0 -= (s32) (diffZ * gen->unk20);
                        } else {
                            var_s0 += (s32) (diffZ * gen->unk20);
                        }
                    } else {
                        var_s0 += (s32) (dist * gen->unk20);
                    }
                    diffX = coss_f(F2S16((dist * 65536.0f) / gen->radius));
                    y += gen->unk24 * sins_f(var_s0) * diffX;
                }
            }
            i++;
        } while (i < 8 && temp_a3->unk0[i] != 0xFF);
    }

    return y;
}

/**
 * Removes a wave generator object from the list.
 */
void wavegen_destroy(Object *obj) {
    s32 i;
    s32 k;
    s32 j;
    s32 hasWave;
    unk800E3184 *temp_a1;

    if (gWaveGenList == NULL) {
        return;
    }

    for (i = 0, hasWave = FALSE; i < gWaveGenCount && hasWave == FALSE; i++) {
        if (obj == gWaveGenObjs[i]) {
            hasWave = -1;
        }
    }

    if (hasWave == FALSE) {
        stubbed_printf("\nError :: can not remove a wave swell object which doesn't exist !");
        return;
    }

    i--;
    for (j = 0; j < gWaveTileGridCount; j++) {
        for (k = 0, temp_a1 = &D_800E3184[j]; k < 8 && temp_a1->unk0[k] != 0xFF; k++) {
            if (i != temp_a1->unk0[k]) {
                continue;
            }

            while (k < 7) {
                temp_a1->unk0[k] = temp_a1->unk0[k + 1];
                k++;
            }
            temp_a1->unk0[k] = 0xFF;
            k++;
        }
    }

    gWaveGenObjs[j] = NULL;
    gWaveGenCount--;
}

/**
 * Adds a wave generator point.
 */
void wavegen_add(Object *obj) {
    LevelObjectEntry_WaveGenerator *waveGen;
    s32 flags;

    waveGen = &obj->level_entry->waveGenerator;
    flags = 0;
    if (waveGen->unk10 != 0) {
        flags = 1;
    }

    if (waveGen->unk11 != 0) {
        flags |= 2;
    }

    wavegen_register(obj, obj->trans.x_position, obj->trans.z_position, (f32) waveGen->waveSize, waveGen->unk9 << 8,
                     (f32) waveGen->unk8 / 16.0, (f32) waveGen->unkE, (f32) waveGen->unkC / 16.0, flags);
}

const char gWavesOverlapErrorMsg[] = "\nError :: more than eight swells overlap on column %d.";

/**
 * Registers a new wave generator point with the given properties.
 */
WaveGen *wavegen_register(Object *obj, f32 xPos, f32 zPos, f32 waveSize, s32 arg4, f32 arg5, f32 arg6, f32 arg7,
                          s32 flags) {
    f32 stepSize;
    s32 emptyWave;
    s32 minX;
    s32 j;
    s32 maxX;
    s32 k;
    s32 i;
    unk800E3184 *temp;
    WaveGen *result;

    result = NULL;
    if (gWaveGenList != NULL) {
        for (i = 0, emptyWave = FALSE; i < 32 && emptyWave == FALSE; i++) {
            if (gWaveGenObjs[i] == NULL) {
                emptyWave = -1; // Why it is -1 is anyone's guess. Though all that's important is that it's nonzero.
            }
        }

        i--;
        if (emptyWave) {
            gWaveGenObjs[i] = obj;
            gWaveGenCount++;
            stepSize = gWaveVtxStepX;
            if (gWaveController.doubleDensity) {
                stepSize /= 2.0f;
            }

            minX = ((xPos - waveSize) - gWaveBlockPosX) / stepSize;
            if (minX >= gWaveTileGridCount) {
                stubbed_printf("\nError :: can not add another wave swell, reached limit of %d.", gWaveTileGridCount);
                return result;
            }

            maxX = ((xPos + waveSize) - gWaveBlockPosX) / stepSize;
            if (maxX < 0) {
                return result;
            }

            if (minX < 0) {
                minX = 0;
            }

            if (maxX >= gWaveTileGridCount) {
                maxX = gWaveTileGridCount - 1;
            }

            for (j = minX; j <= maxX; j++) {
                temp = &D_800E3184[j];
                if (temp->unk0[7] != 0xFF) {
                    continue;
                }

                k = 0;
                while (temp->unk0[k] != 0xFF) {
                    k++;
                }
                temp->unk0[k] = i;
            }
            result = &gWaveGenList[i];
            result->minZ = zPos - waveSize;
            result->maxZ = zPos + waveSize;
            result->x_position = xPos;
            result->z_position = zPos;
            result->radius = waveSize;
            result->index = i;
            result->radiusSq = waveSize * waveSize;
            result->unk1A = arg4;
            if (osTvType == OS_TV_TYPE_PAL) {
                result->unk1C = arg5 * 20971.52; //(f64) (0x80000 / 25.0);
            } else {
                result->unk1C = arg5 * 17476.27; //(f64) ((0x80000 / 1.2) / 25.0);
            }
            result->unk20 = 65536.0f / arg6;
            result->unk24 = arg7;
            result->unk28 = arg5;
            result->unk30 = flags & 1;
            result->unk31 = flags & 2;
            result->unk2C = arg6;
        }
    }

    return result;
}

UNUSED void func_800BF9F8(WaveGen *gen, f32 arg1, f32 arg2) {
    UNUSED s32 pad[4];
    s32 sp1C;
    f32 var_f0;
    s32 var_a1;
    s32 i;
    s32 var_a2;
    s32 j;
    s32 iteration;
    s32 index;
    u8 *var_a2_2;

    if (gen == NULL) {
        return;
    }

    var_f0 = gWaveVtxStepX;
    iteration = 0;
    if (gWaveController.doubleDensity) {
        var_f0 /= 2.0f;
    }
    index = gen->index;
    while (iteration != 2) {
        var_a1 = TRUE;
        var_a2 = ((gen->x_position - gen->radius) - gWaveBlockPosX) / var_f0;
        if (var_a2 >= gWaveTileGridCount) {
            var_a1 = FALSE;
        } else if (var_a2 < 0) {
            var_a2 = 0;
        }

        if (var_a1) {
            sp1C = ((gen->x_position + gen->radius) - gWaveBlockPosX) / var_f0;
            if (sp1C < 0) {
                var_a1 = FALSE;
            } else if (sp1C >= gWaveTileGridCount) {
                sp1C = gWaveTileGridCount - 1;
            }
        }

        if (var_a1) {
            for (i = var_a2; i <= sp1C; i++) {
                var_a2_2 = &D_800E3184[i].unk0[0];
                j = 0;
                if (iteration != 0) {
                    if (var_a2_2[7] == 0xFF) {
                        while (var_a2_2[0] != 0xFF) {
                            var_a2_2++;
                        }
                        var_a2_2[0] = index;
                    }
                } else {
                    while (j < 8) {
                        if (index == var_a2_2[j]) {
                            while (j < 7) {
                                var_a2_2[j] = var_a2_2[j + 1];
                                j++;
                            }
                            var_a2_2[j] = 0xFF;
                            j++;
                        }
                        j++;
                    }
                }
            }
        }

        if (iteration == 0) {
            gen->x_position += arg1;
            gen->z_position += arg2;
            gen->minZ += arg2;
            gen->maxZ += arg2;
        }
        iteration++;
    }
}

UNUSED void wavegen_scale(WaveGen *gen, f32 radiusAdd, f32 arg2, f32 arg3, f32 arg4) {
    if (gen == NULL) {
        return;
    }

    gen->radius += radiusAdd;
    if (gen->radius < 1.0) {
        gen->radius = 1.0f;
    }

    gen->minZ = (gen->z_position - gen->radius);
    gen->maxZ = (gen->z_position + gen->radius);
    gen->unk28 += arg2;
    if (osTvType == OS_TV_TYPE_PAL) {
        gen->unk1C = gen->unk28 * 20971.52; //(f64) (0x80000 / 25.0);
    } else {
        gen->unk1C = gen->unk28 * 17476.27; //(f64) ((0x80000 / 1.2) / 25.0);
    }

    gen->unk2C = gen->unk2C + arg3;
    if (gen->unk2C < 1.0) {
        gen->unk2C = 1.0f;
    }

    gen->unk20 = 65536.0f / gen->unk2C; // 0x10000
    gen->unk24 += arg4;
}

void func_800BFE98(s32 updateRate) {
    s32 i;

    for (i = 0; i < 32; i++) {
        if (gWaveGenObjs[i] != NULL) {
            gWaveGenList[i].unk1A += (0, gWaveGenList[i].unk1C * updateRate) >> 4;
        }
    }
}

/**
 * Wave Power loop func.
 * Waits for racers to pass through, then sets itself as the current baseline for how strong the waves should be.
 */
void obj_loop_wavepower(Object *obj) {
    LevelObjectEntry_WavePower *entry;
    s32 numRacers;
    Object *racerObj;
    Object_Racer *racer;
    Object **racers;
    s32 i;
    f32 diffY;
    f32 diffZ;
    f32 diffX;
    f32 distance;

    if (obj == gWaveGeneratorObj) {
        return;
    }

    racers = get_racer_objects(&numRacers);
    if (numRacers <= 0) {
        return;
    }

    racerObj = NULL;
    for (i = 0; i < numRacers && racerObj == NULL; i++) {
        racer = racers[i]->racer;
        if (racer->playerIndex == PLAYER_ONE) {
            racerObj = racers[i];
        }
    }

    if (racerObj == NULL) {
        return;
    }

    entry = &obj->level_entry->wavePower;
    distance = entry->radius;
    distance *= distance;
    diffX = racerObj->trans.x_position - obj->trans.x_position;
    diffY = racerObj->trans.y_position - obj->trans.y_position;
    diffZ = racerObj->trans.z_position - obj->trans.z_position;
    if ((diffX * diffX) + (diffY * diffY) + (diffZ * diffZ) < distance) {
        gWavePowerBase = entry->power / 256.0f;
        gWaveMagnitude = (gWavePowerBase - gWaveController.magnitude) / (f32) entry->divisor;
        gWavePowerDivisor = entry->divisor;
        gWaveGeneratorObj = obj;
    }
}

#ifdef TARGET_PORT
/******************************** Wave tiles on the GPU (P65 rank 3) ********************************/
/*
 * DKR_WAVE_SHADER (port_drawtag.h PORT_WAVE_TAG, port/3ds/waves.v.pica). Every height index moves on by the same step
 * each frame (waves_update), so a vertex's index now is its index as the level started plus one offset for the whole
 * level, modulo the table's size: the mesh keeps the starting indices and each tile sends the offset. The tiles' own
 * values (shade, scale table row, texture scroll) go with the tag; the height and scale tables once a level.
 */
#define PORT_WAVE_RECS 1024 // Tag records, reused in turn (a frame has at most a few dozen tiles)
static Vec2s *sWaveIndicesStart;
static s32 sWaveIndicesCount;
static unsigned int sWaveVersion = 1;
static f32 sWaveScales[12];
static PortWaveTile sWaveRecs[PORT_WAVE_RECS];
static s32 sWaveRecNext;

static void port_wave_forget(void) {
    free(sWaveIndicesStart);
    sWaveIndicesStart = NULL;
    sWaveIndicesCount = 0;
    sWaveVersion++;
}

static void port_wave_snapshot(void) {
    s32 n = gWaveController.tileCount * gWaveController.tileCount, i;
    port_wave_forget();
    sWaveIndicesStart = (Vec2s *) malloc(n * sizeof(Vec2s));
    if (sWaveIndicesStart != NULL) {
        for (i = 0; i < n; i++) { // a loop: the game's files see no memcpy declaration on the 3DS
            sWaveIndicesStart[i] = gWaveHeightIndices[i];
        }
        sWaveIndicesCount = n;
    }
    for (i = 0; i < 12; i++) {
        sWaveScales[i] = 1.0f; // func_800BC6C8's sp34 is filled in once its rows are (port_wave_tables)
    }
}

int port_wave_shader(void) {
    return plat_switch("DKR_WAVE_SHADER", 0) != 0;
}

unsigned int port_wave_tables(const float **heights, int *count, const float **scales) {
    s32 i, sub = gWaveController.subdivisions;
    // sp34 of func_800BC6C8, read back from its row 1 (D_800E304C[1][i * (sub + 1)] = sp34[i]); 1.0 past sub.
    for (i = 0; i <= sub && i < 12; i++) {
        sWaveScales[i] = D_800E304C[1][i * (sub + 1)];
    }
    for (; i < 12; i++) {
        sWaveScales[i] = 1.0f;
    }
    *heights = gWaveHeightTable - sWaveHeightOff;
    *count = gWaveController.seedSize;
    *scales = sWaveScales;
    return sWaveVersion;
}

/* The entry of the visible tiles list for a model and quarter, or -1. */
static s32 wave_find_k(s32 block, s32 quadrant) {
    s32 k;
    for (k = 0; k < 26 && D_8012A5E8[k].blockID != -1; k++) { // (the bound first: review F, finding 15)
        if (D_8012A5E8[k].blockID == block && (!gWaveController.doubleDensity || D_8012A5E8[k].unk2 == quadrant)) {
            return k;
        }
    }
    return -1;
}

/* Index offset of every height index since the level started: -1 if they don't all agree (then no tags). */
static s32 wave_index_offset(void) {
    s32 S = gWaveController.seedSize, off;
    if (sWaveIndicesStart == NULL || sWaveIndicesCount != gWaveController.tileCount * gWaveController.tileCount) {
        return -1;
    }
    if (sWaterKit) {
        return sWaveHeightOff; // The indices stay as they started
    }
    off = gWaveHeightIndices[0].s[0] - sWaveIndicesStart[0].s[0];
    if (off < 0) {
        off += S;
    }
    return off;
}

/* The tag and record before a tile's strips; returns the record's no-op (for port_wave_tag_end), NULL for none. */
static Gfx *port_wave_tag(s32 block, s32 quadrant, s32 viewportID, Vertex *verts) {
    PortWaveTile *t;
    LevelModel_Alternate *model = &gWaveModel[block];
    s32 k = wave_find_k(block, quadrant), off = wave_index_offset(), lod, sub = gWaveController.subdivisions;
    f32 bound, f, unk44 = gWaveController.unk44;
    Gfx *data;
    if (k < 0 || off < 0) {
        // The strips then come without a tag: their heights worked out here instead
        if (k >= 0) {
            wave_k_heights(block, viewportID, k);
        }
        return NULL;
    }
    lod = gWaveController.doubleDensity ? (((u32) D_800E30D4[model->unkC] >> (D_8012A5E8[k].unk2 * 8)) & 0xFF)
                                        : (D_800E30D4[model->unkC] & 0xFF);
    t = &sWaveRecs[sWaveRecNext];
    sWaveRecNext = (sWaveRecNext + 1) % PORT_WAVE_RECS;
    t->block = block;
    t->k = k;
    t->viewport = viewportID;
    t->quadrant = D_8012A5E8[k].unk2;
    t->sub = sub;
    t->textured = 1;
    t->version = sWaveVersion;
    t->meshKey = ((u32) D_8012A5E8[k].unk4 & 0x3FF) | (((u32) D_8012A5E8[k].unk6 & 0x3FF) << 10) |
                 (((u32) sWaveColourStart[k] & 0xFFF) << 20);
    t->gridX = D_8012A5E8[k].unk4;
    t->gridZ = D_8012A5E8[k].unk6;
    t->colour = sWaveColourStart[k];
    t->scaleRow = D_800E30E4[lod - 1];
    t->shade = model->unk14[viewportID >> 1].unk0[D_8012A5E8[k].unk2];
    t->verts = verts;
    t->unif[0] = (f32) off;
    t->unif[1] = (f32) gWaveController.seedSize;
    t->unif[2] = 1.0f / (f32) gWaveController.seedSize;
    t->unif[3] = gWaveController.magnitude;
    t->unif[4] = unk44;
    t->unif[5] = (1.0f - unk44) / 255.0f;
    t->unif[6] = gWaveController.unk48;
    t->unif[7] = (f32) model->unk14[viewportID >> 1].unk0[D_8012A5E8[k].unk2] / 128.0f;
    {
        // func_800BC6C8's rows as selections (gfx_waves.h): row r is sp34[min(i * ai + bi, j * aj + bj)]
        static const s8 sSel[9][2] = { { 1, 1 }, { 1, 0 }, { 1, -1 }, { 0, 1 }, { 0, 0 },
                                        { 0, -1 }, { -1, 1 }, { -1, 0 }, { -1, -1 } };
        s32 row = D_800E30E4[lod - 1], ai = sSel[row][0], aj = sSel[row][1];
        t->unif[8] = (f32) ai;
        t->unif[9] = (f32) aj;
        t->unif[10] = ai == 0 ? 100.0f : ai > 0 ? 0.0f : (f32) sub;
        t->unif[11] = aj == 0 ? 100.0f : aj > 0 ? 0.0f : (f32) sub;
    }
    t->unif[12] = (f32) gWaveUVBaseX;
    t->unif[13] = (f32) gWaveUVBaseY;
    t->unif[14] = (f32) gWaveUVStepX;
    t->unif[15] = (f32) gWaveUVStepY;
    // The box: |y| <= (|lowest| or |highest| table entry) * 2 * |magnitude| * the largest colour factor (scale <= 1).
    bound = gWaveUpperY > -gWaveLowerY ? gWaveUpperY : -gWaveLowerY;
    f = (unk44 < 0.0f ? -unk44 : unk44) + 255.0f * (t->unif[5] < 0.0f ? -t->unif[5] : t->unif[5]);
    f = f > 1.0f ? f : 1.0f;
    t->boxY = bound * 2.0f * (gWaveController.magnitude < 0.0f ? -gWaveController.magnitude
                                                               : gWaveController.magnitude) * f + 2.0f;
    t->boxX = (f32) sub * gWaveVtxStepX + 1.0f;
    t->boxZ = (f32) sub * gWaveVtxStepZ + 1.0f;
    gDPNoOpTag(gWaveDL++, PORT_WAVE_TAG);
    data = gWaveDL;
    gDPNoOpTag(gWaveDL++, (u32) (uintptr_t) t);
    t->skip = 1;
    return data;
}

static void port_wave_tag_end(Gfx *data) {
    if (data != NULL) {
        ((PortWaveTile *) (uintptr_t) data->words.w1)->skip = (s32) (gWaveDL - data);
    }
}

/*
 * The tile's vertices worked out the CPU way, from its record (the renderer may run a frame behind the game, whose
 * lists and vertex buffer have moved on by then): wave_k_heights' sums in the same order, the height table indices
 * being the ones as the level started moved on by the record's offset (as every index moves by the same step).
 */
void port_wave_tile_cpu(const PortWaveTile *t, void *out) {
    s32 i, j, col, row, at, i0, i1, v, c, vertexIdx = 0;
    s32 S, tc, sub, off, unk8;
    f32 y, temp;
    Vertex *vertices;
    const f32 *heightTable, *scaleRow;
    f32 magnitude, unk44, unk48;
    if (t == NULL || t->version != sWaveVersion || sWaveIndicesStart == NULL || t->verts == NULL) {
        return;
    }
    S = gWaveController.seedSize;
    tc = gWaveController.tileCount;
    sub = t->sub;
    off = (s32) t->unif[0];
    unk8 = t->colour;
    magnitude = gWaveController.magnitude;
    unk44 = gWaveController.unk44;
    unk48 = gWaveController.unk48;
    temp = (1.0f - unk44) / 255.0f;
    heightTable = gWaveHeightTable - sWaveHeightOff;
    scaleRow = D_800E304C[t->scaleRow];
    vertices = (Vertex *) (out != NULL ? out : t->verts);
    row = t->gridZ;
    for (i = 0; i <= sub; i++) {
        col = t->gridX;
        for (j = 0; j <= sub; j++) {
            at = row * tc + col;
            i0 = sWaveIndicesStart[at].s[0] + off;
            i0 -= i0 >= S ? S : 0;
            i1 = sWaveIndicesStart[at].s[1] + off;
            i1 -= i1 >= S ? S : 0;
            y = (heightTable[i0] + heightTable[i1]) * magnitude;
            y *= scaleRow[vertexIdx];
            v = D_800E3178[unk8] << 1;
            unk8++;
            if (v < 255) {
                y *= unk44 + ((f32) v * temp);
            }
            v += (s32) (y * unk48);
            if (v > 255) {
                v = 255;
            } else if (v < 0) {
                v = 0;
            }
            v += ((255 - v) * t->shade) >> 7;
            vertices[vertexIdx].y = y;
            c = v < 192 ? 255 : ((255 - v) * 4) & 255;
            vertices[vertexIdx].r = c;
            vertices[vertexIdx].g = c;
            vertices[vertexIdx].b = c;
            vertices[vertexIdx].a = v < 64 ? (v * 4) & 255 : 255;
            vertexIdx++;
            if (++col >= tc) {
                col -= tc;
            }
        }
        if (++row >= tc) {
            row -= tc;
        }
        if (gWaveController.doubleDensity) {
            unk8 += sub;
        }
    }
}

int port_wave_tile_mesh(const PortWaveTile *t, void *out, unsigned short *indices) {
    // GfxWaveVertex (gfx_waves.h): x, first index, z, second index, column, row (s16), colour byte, 3 zero bytes.
    typedef struct {
        s16 x, a0, z, a1, j, i;
        u8 c, pad[3];
    } WaveMeshVertex;
    WaveMeshVertex *v = (WaveMeshVertex *) out;
    s32 sub = t->sub, tc = gWaveController.tileCount, i, j, n = 0, row, col, colour, stride;
    if (t->version != sWaveVersion || sWaveIndicesStart == NULL) {
        return 0;
    }
    stride = gWaveController.doubleDensity ? 2 * sub + 1 : sub + 1;
    for (i = 0; i <= sub; i++) {
        row = t->gridZ + i;
        while (row >= tc) {
            row -= tc;
        }
        for (j = 0; j <= sub; j++) {
            s32 at;
            col = t->gridX + j;
            while (col >= tc) {
                col -= tc;
            }
            at = row * tc + col;
            colour = t->colour + i * stride + j;
            // The grid as waves_init lays out every vertex set (the same for each)
            v[n].x = (s16) ((j * gWaveVtxStepX) + 0.5);
            v[n].z = (s16) ((i * gWaveVtxStepZ) + 0.5);
            v[n].a0 = sWaveIndicesStart[at].s[0];
            v[n].a1 = sWaveIndicesStart[at].s[1];
            v[n].j = (s16) j;
            v[n].i = (s16) i;
            v[n].c = D_800E3178[colour];
            v[n].pad[0] = v[n].pad[1] = v[n].pad[2] = 0;
            n++;
        }
    }
    // The strips' triangles (waves_init: gWaveTriangles), per strip of two rows
    for (i = 0, j = 0; i < sub; i++) {
        s32 c;
        for (c = 0; c < sub; c++) {
            s32 base = i * (sub + 1);
            indices[j++] = (u16) (base + c);
            indices[j++] = (u16) (base + c + sub + 1);
            indices[j++] = (u16) (base + c + 1);
            indices[j++] = (u16) (base + c + 1);
            indices[j++] = (u16) (base + c + sub + 1);
            indices[j++] = (u16) (base + c + sub + 2);
        }
    }
    return n;
}

/******************************** The water kit (P93 item 6) ********************************/
/*
 * DKR_WATER_KIT (default 0, read as a level loads; port_drawtag.h PORT_WATER_TAG, port/src/gfx/gfx_water_kit.inc). The
 * see-through water near the camera is a sheet of tiles. The game made every tile's heights and colours, a matrix and
 * a record or more each, also for those behind the camera, and moved a whole grid of height indices and all the
 * triangles' texture coordinates on each frame. With the kit:
 *  - The height table is held twice in a row and gWaveHeightTable itself moves on by a step, wrapping after one table:
 *    entry i of it is then what entry (i + steps) modulo the size was, for every reader, and the indices stay put.
 *  - The sheet goes to the renderer as one matrix and one record that lists the tiles. The renderer works out the
 *    heights of the tiles on the screen only, and draws them together.
 *  - The triangles' texture coordinates are made only when the old way draws (wave_tris_fresh): lava, two players,
 *    boats' waves (wave generators add terms per vertex).
 * DKR_WATER_KIT_CHECK=1 (test builds): the game's own loop runs too, and the renderer compares its vertices with it.
 */
#define WATER_KIT_RECS 8 // Used in turn: one a frame, two in a hub, at most three frames on their way
static PortWaterKit sWaterRecs[WATER_KIT_RECS];
static u32 sWaterRecFrame[WATER_KIT_RECS]; // The display list each was last written for, as the renderer counts them
static s32 sWaterRecNext;
// A tile this far from its record's origin starts another record (its place is kept in 16 bits)
#define WATER_KIT_FAR(v) ((v) < -20000 || (v) > 20000)

/* The table ready for the level (start), or as it was allocated, to be freed. */
static void water_kit_table(s32 start) {
    s32 i;
    if (gWaveHeightTable != NULL) {
        gWaveHeightTable -= sWaveHeightOff;
        for (i = 0; start && sWaterKit && i < gWaveController.seedSize; i++) {
            gWaveHeightTable[gWaveController.seedSize + i] = gWaveHeightTable[i];
        }
    }
    sWaveHeightOff = 0;
    sWaveTrisStale = FALSE;
}

/* Every height index one frame on (waves_update's loop over them all). */
static void water_kit_advance(s32 updateRate) {
    gWaveHeightTable -= sWaveHeightOff;
    sWaveHeightOff += updateRate;
    while (sWaveHeightOff >= gWaveController.seedSize) {
        sWaveHeightOff -= gWaveController.seedSize;
    }
    gWaveHeightTable += sWaveHeightOff;
}

static void wave_tris_fresh(void) {
    if (sWaveTrisStale) {
        sWaveTrisStale = FALSE;
        sWaveTrisOnly = TRUE;
        waves_update(0);
        sWaveTrisOnly = FALSE;
    }
}

/*
 * Whether the records the sheet takes are free. The renderer reads a record on its own thread, up to two frames after
 * the game wrote it (three with two frames queued), so a record is free once the display list it was written for is
 * done. Counted as water_kit_draw's loop takes them: a view over more water than usual takes more records a frame
 * than the ring was sized for, and the next in turn would then be one a frame on its way still reads.
 * FALSE: the old way draws this frame's sheet.
 */
static s32 water_kit_room(s32 dd) {
    static u32 sRefused;
    u32 done = gPlatCounters[PLAT_COUNTER_GFX_DONE];
    s32 i, q, x, y, z, need = 0, count = 0, baseX = 0, baseY = 0, baseZ = 0;
    for (i = 0; i < gVisibleWaveTiles; i++) {
        LevelModel_Alternate *model = &gWaveModel[gWaveBlockIDs[i]];
        for (q = 0; q < (dd ? 4 : 1); q++) {
            x = ((model->originX - baseX) << dd) + (q & 1) * gWaveBoundingBoxDiffX;
            y = (model->originY - baseY) << dd;
            z = ((model->originZ - baseZ) << dd) + (q >> 1) * gWaveBoundingBoxDiffZ;
            if (need == 0 || count == PORT_WATER_TILES || WATER_KIT_FAR(x) || WATER_KIT_FAR(y) || WATER_KIT_FAR(z)) {
                if (need == WATER_KIT_RECS ||
                    (s32) (done - sWaterRecFrame[(sWaterRecNext + need) % WATER_KIT_RECS]) < 0) {
                    if ((sRefused & (sRefused + 1)) == 0) { // (the 1st, 2nd, 4th, 8th...)
                        plat_log("water kit: no free record for a sheet's record %d, the old way draws it (%u times)",
                                 (int) need + 1, (unsigned) sRefused + 1);
                    }
                    sRefused++;
                    return FALSE;
                }
                need++;
                count = 0;
                baseX = model->originX;
                baseY = model->originY;
                baseZ = model->originZ;
            }
            count++;
        }
    }
    return TRUE;
}

/* The frame's sheet into the list. FALSE: not water the kit draws, nothing written. */
static s32 water_kit_draw(s32 waveMat, s32 viewportID) {
    PortWaterKit *w = NULL;
    ObjectTransform transform;
    s32 i, q, k, lod, x, y, z, baseX = 0, baseY = 0, baseZ = 0;
    s32 sub = gWaveController.subdivisions, dd = gWaveController.doubleDensity != 0, side = sub + 1;
    f32 unk44 = gWaveController.unk44, bound, f;
    if (!sWaterKit || waveMat < 0 || !gWaveController.xlu || viewportID != 0 || gWaveGenCount > 0 || sub < 1 ||
        sub > PORT_WATER_MAX_SUB || gWaveBoundingBoxDiffX > 8000 || gWaveBoundingBoxDiffZ > 8000) {
        return FALSE;
    }
    // |y| <= the largest table entry * 2 * |magnitude| * the largest colour factor (scale rows <= 1): port_wave_tag's
    bound = gWaveUpperY > -gWaveLowerY ? gWaveUpperY : -gWaveLowerY;
    f = (unk44 < 0.0f ? -unk44 : unk44) + (unk44 > 1.0f ? unk44 - 1.0f : 1.0f - unk44);
    bound *= 2.0f * (gWaveController.magnitude < 0.0f ? -gWaveController.magnitude : gWaveController.magnitude) *
             (f > 1.0f ? f : 1.0f);
    if (!(bound < 8000.0f) || !water_kit_room(dd)) {
        return FALSE;
    }
    transform.rotation.x = transform.rotation.y = transform.rotation.z = 0;
    transform.scale = dd ? 0.5f : 1.0f;
    for (i = 0; i < gVisibleWaveTiles; i++) {
        s32 block = gWaveBlockIDs[i];
        LevelModel_Alternate *model = &gWaveModel[block];
        u32 lods = D_800E30D4[model->unkC];
        for (q = 0; q < (dd ? 4 : 1); q++, lods >>= 8) {
            PortWaterTile *t;
            // From the sheet's origin, in the matrix's units (half the world's in double density)
            x = ((model->originX - baseX) << dd) + (q & 1) * gWaveBoundingBoxDiffX;
            y = (model->originY - baseY) << dd;
            z = ((model->originZ - baseZ) << dd) + (q >> 1) * gWaveBoundingBoxDiffZ;
            if (w == NULL || w->count == PORT_WATER_TILES || WATER_KIT_FAR(x) || WATER_KIT_FAR(y) || WATER_KIT_FAR(z)) {
                if (w != NULL) {
                    mtx_pop(&gWaveDL);
                }
                baseX = model->originX;
                baseY = model->originY;
                baseZ = model->originZ;
                x = (q & 1) * gWaveBoundingBoxDiffX;
                y = 0;
                z = (q >> 1) * gWaveBoundingBoxDiffZ;
                transform.x_position = baseX;
                transform.y_position = baseY;
                transform.z_position = baseZ;
                mtx_cam_push(&gWaveDL, &gWaveMtx, &transform, 1.0f, 0.0f);
                w = &sWaterRecs[sWaterRecNext];
                // (This frame's list is the next one handed over: done when the renderer has counted that many)
                sWaterRecFrame[sWaterRecNext] = gPlatCounters[PLAT_COUNTER_GFX_QUEUED] + 1;
                sWaterRecNext = (sWaterRecNext + 1) % WATER_KIT_RECS;
                w->mat = waveMat;
                w->count = 0;
                w->sub = sub;
                w->tileCount = gWaveController.tileCount;
                w->colourStride = dd ? sub * 2 + 1 : side;
                w->boxY = (s16) bound + 2;
                w->u = gWaveUVBaseX;
                w->v = gWaveUVBaseY;
                w->stepU = gWaveUVStepX;
                w->stepV = gWaveUVStepY;
                w->stepX = gWaveVtxStepX;
                w->stepZ = gWaveVtxStepZ;
                w->magnitude = gWaveController.magnitude;
                w->unk44 = unk44;
                w->unk48 = gWaveController.unk48;
                w->heights = gWaveHeightTable;
                w->indices = &gWaveHeightIndices[0].s[0];
                w->colours = D_800E3178;
                w->checkTris = sWaterKitCheck ? gWaveTriangles[gWaveVertexFlip] : NULL;
                gDPNoOpTag(gWaveDL++, PORT_WATER_TAG);
                gDPNoOpTag(gWaveDL++, (u32) (uintptr_t) w);
            }
            t = &w->tiles[w->count++];
            t->x = x;
            t->y = y;
            t->z = z;
            lod = lods & 0xFF;
            k = lod != 0 ? wave_find_k(block, q) : -1;
            t->scales = NULL; // A flat quarter
            t->check = NULL;
            if (k >= 0) {
                t->scales = D_800E304C[D_800E30E4[lod - 1]];
                t->gridX = D_8012A5E8[k].unk4;
                t->gridZ = D_8012A5E8[k].unk6;
                t->colour = D_8012A5E8[k].unk8;
                t->shade = model->unk14[0].unk0[D_8012A5E8[k].unk2];
                if (sWaterKitCheck) {
                    t->check = &gWaveVertices[gWaveVertexFlip][(lod - 1) * side * side];
                }
            }
        }
    }
    if (w != NULL) {
        mtx_pop(&gWaveDL);
    }
    if (sWaterKitCheck) {
        wave_tris_fresh();
        for (i = 0; i < gVisibleWaveTiles; i++) {
            func_800B92F4(gWaveBlockIDs[i], viewportID); // (moves the tiles' unk8 on: after the records)
        }
    }
    return TRUE;
}
#endif
