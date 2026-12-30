#include "port_drawtag.h"
#ifdef TARGET_PORT
#include "plat/profile.h"
#endif
#include "tracks.h"

#include "asset_loading.h"
#include "camera.h"
#include "collision.h"
#include "common.h"
#include "f3ddkr.h"
#include "fade_transition.h"
#include "game.h"
#include "game_ui.h"
#include "gzip.h"
#include "macros.h"
#include "math_util.h"
#include "memory.h"
#include "menu.h"
#include "objects.h"
#include "particles.h"
#include "PR/gu.h"
#include "PRinternal/viint.h"
#include "racer.h"
#include "structs.h"
#include "textures_sprites.h"
#include "thread3_main.h"
#include "types.h"
#include "port_step.h"
#include "port_loadtime.h"
#include "video.h"
#include "waves.h"
#include "weather.h"
#ifdef TARGET_PORT
#include "port.h"
#include "plat/plat.h"
#include "port_track_cells.h"
#include "port_cam_walls.h"
#include "plat/gx_settings.h"
#ifdef TARGET_PORT
static s32 sPortClipOnce; // v31 DKR_SHADOW_CLIP_ONCE (func_8002FF6C), read at each shadow_update
static s32 sPortShc; // P74 DKR_SHADOW_COUNT (port_profile.c), read at each shadow_update
#endif
#endif

// Maximum size for a level model is 522.5 KiB
#define LEVEL_MODEL_MAX_SIZE 0x82A00
#define LEVEL_SEGMENT_MAX 128

#define FLAGS_8002E904 (RENDER_HIDDEN | RENDER_DECAL | RENDER_WATER | RENDER_NO_SHADOW)

/************ .data ************/

s32 D_800DC870 = 0; // Currently unknown, might be a different type.
//!@bug These two transition effects are marked to not clear when done, meaning they stay active the whole time.
FadeTransition gFullFadeToBlack = FADE_TRANSITION(FADE_FULLSCREEN, FADE_FLAG_OUT, FADE_COLOR_BLACK, 40, FADE_STAY);
FadeTransition gCircleFadeToBlack = FADE_TRANSITION(FADE_CIRCLE, FADE_FLAG_OUT, FADE_COLOR_BLACK, 70, FADE_STAY);

f32 D_800DC884[10] = { 0.0f, 0.125f, 0.25f, 0.375f, 0.5f, 0.625f, 0.75f, 0.875f };

Vec3f D_800DC8AC[3][3] = {
    { { { { 50.0f, 0.0f, 32.0f } } }, { { { -50.0f, 0.0f, 32.0f } } }, { { { -50.0f, 100.0f, 32.0f } } } },
    { { { { 0.0f, 0.0f, 32.0f } } }, { { { 130.0f, 60.0f, -68.0f } } }, { { { 130.0f, -60.0f, -68.0f } } } },
    { { { { 0.0f, 0.0f, 32.0f } } }, { { { -130.0f, -60.0f, -68.0f } } }, { { { -130.0f, 60.0f, -68.0f } } } },
};

LevelModel *gCurrentLevelModel = NULL; // Official Name: track
LevelHeader *gCurrentLevelHeader2 = NULL;

s32 D_800DC920 = -1;
#if REGION == REGION_JP
// T.T.カメラ  -  T.T. Camera
char gJpnTTCam[] = { 0x80, 0x2D, 0x80, 0x3C, 0x80, 0x2D, 0x80, 0x3C, 0x80, 0x55, 0x80, 0x71, 0x80, 0x76 };
#endif
u8 *gVoidData = NULL;
s32 D_800DC928 = 0; // Currently unknown, might be a different type.

u8 D_800DC92C[24] = {
    0, 1, 4, 1, 2, 4, 2, 3, 4, 3, 0, 4, 5,
    6, 1, 1, 0, 5, 3, 2, 7, 7, 8, 3
    // There may or may not be extra zeroes here.
};

/*******************************/

/************ .bss ************/

Gfx *gTrackDL;
Mtx *gTrackMtxPtr;
Vertex *gTrackVtxPtr;
Triangle *gTrackTriPtr;

Camera *gSceneActiveCamera;

s32 gSceneCurrentPlayerID;
Object *gSkydomeSegment;
UNUSED s32 gIsNearCurrBBox; // Set to true if the current visible segment is close to the camera.
UNUSED s32 D_8011B0C0;      // Set to 0 then never read.
UNUSED s32 gDisableShadows; // Never not 0.
s32 gShadowHeapFlip;        // Flips between 0 and 1 to prevent incorrect access between frames.
s32 gShadowIndex;
s32 gWaterEffectIndex;
s32 gSceneStartSegment;
s32 D_8011B0D8;
s32 gSceneRenderSkyDome;
s8 gDrawLevelSegments;
u8 gVoidColourR; // R of RGB
u8 gVoidColourG; // G of RGB
u8 gVoidColourB; // B of RGB
f32 gCollisionNormalX;
f32 gCollisionNormalY;
f32 gCollisionNormalZ;
s32 gHitWall;
s32 gCollisionMode;
s32 D_8011B0F8; // gIsInCutscene?
s32 gAntiAliasing;
s32 gTTCamPlayerID;
s32 gTTCamID;
s32 gTTCamSmoothTimer;
s32 D_8011B10C;
s32 gTrackTexAnimOffset;
u32 gTrackTexAnimFlags;
s32 D_8011B118;
s32 D_8011B11C;
unk8011B120 D_8011B120[32]; // Struct sizeof(0x10) / sizeof(16)
s32 D_8011B320[4];
unk8011B330 D_8011B330[120]; // Struct sizeof(0x20) / sizeof(32)
s32 D_8011C230;
s32 D_8011C234;
unk8011C238 D_8011C238[32]; // Struct sizeof(0xC) / sizeof(12)
unk8011C3B8 D_8011C3B8[64];
unk8011C8B8 D_8011C8B8[128];
s32 D_8011D0B8;
unk8011C8B8 *D_8011D0BC;
TextureHeader *gNewShadowTexture;
Object *gNewShadowObj;
f32 D_8011D0C8;
s16 gNewShadowY1;
s16 gNewShadowY2;
s16 D_8011D0D0;
f32 gShadowOpacity;
f32 gNewShadowScale;
f32 gNewShadowWidth;
f32 gNewShadowLength;
f32 D_8011D0E4;
s32 D_8011D0E8;
s32 D_8011D0EC;
f32 D_8011D0F0;
f32 D_8011D0F4;
Vec4f D_8011D0F8[3];
WaterProperties D_8011D128[20];
WaterProperties *gTrackWaves[20];
s8 D_8011D308;
LevelModel *gTrackModelHeap;
s32 *gLevelModelTable;
UNUSED f32 gPrevCameraX;          // Set but never read
UNUSED f32 gPrevCameraY;          // Set but never read
UNUSED f32 gPrevCameraZ;          // Set but never read
Triangle *gShadowHeapTris[FRAME_BUFFERS * 2]; // Triangle Data for shadows
Triangle *gCurrShadowTris;
UNUSED s32 D_8011D334;
Vertex *gShadowHeapVerts[FRAME_BUFFERS * 2]; // Vertex Data for shadows
Vertex *gCurrShadowVerts;
UNUSED s32 D_8011D34C;
ShadowHeapProperties *gShadowHeapData[FRAME_BUFFERS * 2]; // General data for shadows. Texture and geometry size.
ShadowHeapProperties *gCurrShadowHeapData;
#ifdef TARGET_PORT
static void shadow_keeps_forget(void);
#endif
s32 gShadowTail;           // Position in the heap the shadow data ends at.
s32 gNewShadowTriCount;    // xOffset?
s32 gNewShadowVtxCount;    // yOffset?
s32 *gCollisionCandidates; // Allocated 0x7D0
s8 *gCollisionSurfaces;
s32 gNumCollisionCandidates;
s32 gScenePlayerViewports;
UNUSED f32 gCurrBBoxDistanceToCamera; // Used in a comparison check, but functionally unused.
u32 gWaveBlockCount;
FogData gFogData[4];
#ifdef TARGET_PORT
static u32 gPortSkyTicks; // Game ticks drawn (60 a second), for the drifting clouds (plat/gx_settings.h)
#endif
Vec3i gScenePerspectivePos;
VoidMesh *gVoidMesh;     // 0x10 bytes struct?
unk8011D478 *D_8011D478; // 0xC bytes struct?
s8 *D_8011D47C;
Vertex *gVoidVerts[FRAME_BUFFERS];
Vertex *gVoidCurrVerts;
s32 D_8011D48C;
Triangle *gVoidTris[FRAME_BUFFERS];
Triangle *gVoidCurrTris;
s16 D_8011D49C;
s16 D_8011D49E;
f32 D_8011D4A0; // something x coordinate related
f32 D_8011D4A4; // something z coordinate related
f32 D_8011D4A8;
f32 D_8011D4AC; // something x coordinate related
f32 D_8011D4B0; // something z coordinate related
s8 gVoidVertexFlip;
s16 gVoidVertCount;
s16 gVoidPrimCount;
s16 D_8011D4BA;
s16 gVoidPrimLimit;

/******************************/

/**
 * Sets the number of expected viewports in the scene.
 * Like most other viewport vars, it's 0-3 rather than 1-4.
 * Set as an s32 for some reason.
 */
s32 set_scene_viewport_num(s32 numPorts) {
    gScenePlayerViewports = numPorts;
    return 0;
}

/**
 * Initialises the level.
 * Allocates RAM to load generate the level geometry, spawn objects and generate shadows.
 */
void init_track(u32 geometry, u32 skybox, s32 numberOfPlayers, Vehicle vehicle, u32 entranceId, u32 collectables,
                u32 arg6) {
    s32 i;

    gCurrentLevelHeader2 = level_header();
    D_8011B0F8 = FALSE;
    gTTCamPlayerID = 0;
    gTTCamID = 0;
    gTTCamSmoothTimer = 0;
    D_8011B10C = 0;

    if (gCurrentLevelHeader2->race_type == RACETYPE_CUTSCENE_1 ||
        gCurrentLevelHeader2->race_type == RACETYPE_CUTSCENE_2) {
        D_8011B0F8 = TRUE;
    }

    generate_track(geometry);
#ifdef TARGET_PORT
    gPortLevelLoads++;
#endif
    PORT_LOAD_STEP("track");

    gWaveBlockCount = 0;

    if (numberOfPlayers < 2) {
        for (i = 0; i < gCurrentLevelModel->numberOfSegments; i++) {
            if (gCurrentLevelModel->segments[i].hasWaves != 0) {
                gWaveBlockCount++;
                gCurrentLevelModel->segments[i].hasWaves = 1;
            }
        }
    }

    if (is_in_two_player_adventure() &&
        (gCurrentLevelHeader2->race_type == RACETYPE_DEFAULT || gCurrentLevelHeader2->race_type & RACETYPE_CHALLENGE)) {
        i = 2;
    } else {
        i = numberOfPlayers + 1;
    }

    if (gWaveBlockCount) {
        waves_init(gCurrentLevelModel, gCurrentLevelHeader2, i);
    }

    cam_set_layout(numberOfPlayers);
    skydome_spawn(skybox);
    PORT_LOAD_STEP("sky");
    gTrackTexAnimOffset = 0;
    gTrackTexAnimFlags = RENDER_TEX_ANIM;
    path_enable();
    track_spawn_objects(arg6, 0);
    track_spawn_objects(collectables, 1);
    PORT_LOAD_STEP("objects");
    gScenePlayerViewports = numberOfPlayers;
    track_setup_racers(vehicle, entranceId, numberOfPlayers);
    racerfx_alloc(72, 64);
    PORT_LOAD_STEP("racers");

    if (geometry == 0 && entranceId == 0) {
        transition_begin(&gCircleFadeToBlack);
    } else {
        transition_begin(&gFullFadeToBlack);
    }
    cam_set_layout(gScenePlayerViewports);

    numberOfPlayers = gScenePlayerViewports;
    gAntiAliasing = FALSE;
#ifdef TARGET_PORT
    shadow_keeps_forget();
#endif
    // All shadow groups are double buffered. Environment shadows never change, so they could've single buffered them.
    for (i = 0; i < ARRAY_COUNT(gShadowHeapData); i++) {
        gShadowHeapData[i] =
            (ShadowHeapProperties *) mempool_alloc_big(sizeof(ShadowHeapProperties) * 400, COLOUR_TAG_YELLOW);
        gShadowHeapTris[i] = (Triangle *) mempool_alloc_big(sizeof(Triangle) * 800, COLOUR_TAG_YELLOW);
        gShadowHeapVerts[i] = (Vertex *) mempool_alloc_big(sizeof(Vertex) * 2000, COLOUR_TAG_YELLOW);
    }

    for (i = 0; i < FRAME_BUFFERS; i++) {
        gShadowHeapFlip = i;
        shadow_update(SHADOW_SCENERY, SHADOW_SCENERY, LOGIC_NULL);
        shadow_update(SHADOW_ACTORS, SHADOW_ACTORS, LOGIC_NULL);
    }
    gShadowHeapFlip = 0;
    PORT_LOAD_STEP("shadows");
    if (gCurrentLevelHeader2->useVoid) {
        gVoidColourR = gCurrentLevelHeader2->voidColour.red;
        gVoidColourG = gCurrentLevelHeader2->voidColour.green;
        gVoidColourB = gCurrentLevelHeader2->voidColour.blue;
        void_init(numberOfPlayers + 1);
    }
}

/**
 * The root function for rendering the entire scene.
 * Handles drawing the track, objects and the majority of the HUD in single player.
 * Official name: trackDraw
 */
void render_scene(Gfx **dList, Mtx **mtx, Vertex **vtx, Triangle **tris, s32 updateRate) {
    s32 i;
    s32 numViewports;
    s32 tempUpdateRate;
    s8 flip;
    s32 posX;
    s32 posY;
    s32 j;

    gTrackDL = *dList;
    gTrackMtxPtr = *mtx;
    gTrackVtxPtr = *vtx;
    gTrackTriPtr = *tris;
    gSceneRenderSkyDome = TRUE;
    gDisableShadows = FALSE;
    D_8011B0C0 = 0;
    gIsNearCurrBBox = FALSE;
    numViewports = cam_set_layout(gScenePlayerViewports);
    if (is_game_paused()) {
        tempUpdateRate = 0;
    } else {
        tempUpdateRate = updateRate;
    }
    port_game_section(PORT_SEC_WAVES);
    if (gWaveBlockCount) {
        waves_update(tempUpdateRate);
    }
    port_game_section(PORT_SEC_SHADOWS);
    shadow_update(SHADOW_ACTORS, SHADOW_ACTORS, updateRate);
    port_game_section(PORT_SEC_PRELUDE);
    for (i = 0; i < 7; i++) {
        if ((s32) gCurrentLevelHeader2->unk74[i] != -1) {
            update_colour_cycle(gCurrentLevelHeader2->unk74[i], tempUpdateRate);
        }
    }
    if (gCurrentLevelHeader2->pulseLightData != (PulsatingLightData *) -1) {
        update_pulsating_light_data(gCurrentLevelHeader2->pulseLightData, tempUpdateRate);
    }
    gDrawLevelSegments = TRUE;
    if (gCurrentLevelHeader2->race_type == RACETYPE_CUTSCENE_2) {
        gDrawLevelSegments = FALSE;
        gAntiAliasing = TRUE;
    }
    if (gCurrentLevelHeader2->race_type == RACETYPE_CUTSCENE_1 || gCurrentLevelHeader2->unkBD) {
        gAntiAliasing = TRUE;
    }

    if (gCurrentLevelHeader2->skyDome == -1) {
        i = (gCurrentLevelHeader2->unkA4->width << 9) - 1;
        gCurrentLevelHeader2->unkA8 =
            (gCurrentLevelHeader2->unkA8 + (gCurrentLevelHeader2->unkA2 * tempUpdateRate)) & i;
        i = (gCurrentLevelHeader2->unkA4->height << 9) - 1;
        gCurrentLevelHeader2->unkAA =
            (gCurrentLevelHeader2->unkAA + (gCurrentLevelHeader2->unkA3 * tempUpdateRate)) & i;
        tex_animate_texture(gCurrentLevelHeader2->unkA4, &gTrackTexAnimFlags, &gTrackTexAnimOffset, tempUpdateRate);
    }
    flip = FALSE;
    if (get_filtered_cheats() & CHEAT_MIRRORED_TRACKS) {
        flip = TRUE;
    }
#ifdef ANTI_TAMPER
    // Antipiracy measure
    if (IO_READ(0x200) != 0xAC290000) {
        flip = TRUE;
    }
#endif
    rendermode_reset(&gTrackDL);
    gDkrDisableBillboard(gTrackDL++);
    gSPClearGeometryMode(gTrackDL++, G_CULL_FRONT);
    gDPSetBlendColor(gTrackDL++, 0, 0, 0, 100);
    gDPSetPrimColor(gTrackDL++, 0, 0, 255, 255, 255, 255);
    gDPSetEnvColor(gTrackDL++, 255, 255, 255, 0);
    rain_fog();
    update_fog(numViewports, tempUpdateRate);
#ifdef TARGET_PORT
    {
        // Graphics upgrades (plat/gx_settings.h): the clouds drift with the game's time, and the boost blur follows
        // player one's boost (both read where the frame is drawn; neither changes anything the game works with).
        Object *portRacer = get_racer_object_by_port(0);
        s32 portBoost = (portRacer != NULL && portRacer->racer != NULL) ? portRacer->racer->boostTimer : 0;
        gPortSkyTicks += (u32) tempUpdateRate;
        gGxBoost = portBoost > 0 ? (portBoost >= 16 ? 255 : portBoost * 16) : 0;
    }
#endif
    scroll_particle_textures(tempUpdateRate);
    if (gCurrentLevelModel->numberOfAnimatedTextures > 0) {
        track_tex_anim(tempUpdateRate);
    }
    for (j = gSceneCurrentPlayerID = 0; j < numViewports; gSceneCurrentPlayerID++, j = gSceneCurrentPlayerID) {
        if (gCurrentLevelHeader2 && !gCurrentLevelHeader2 && !gCurrentLevelHeader2) {} // Fakematch
        if (j == 0) {
            if (is_player_two_in_control() && numViewports == 1) {
                gSceneCurrentPlayerID = PLAYER_TWO;
            }
        }
        if (flip) {
            gSPSetGeometryMode(gTrackDL++, G_CULL_FRONT);
        }
        port_game_section(PORT_SEC_SKY);
        apply_fog(gSceneCurrentPlayerID);
        gDPPipeSync(gTrackDL++);
        set_active_camera(gSceneCurrentPlayerID);
#ifdef TARGET_PORT
        port_portrait_camera(cam_get_active_camera());
        if (port_portrait_active()) {
            gSPFogPosition(gTrackDL++, 996, 1000); // No fog or shadows on the portrait.
            gDisableShadows = TRUE;
        }
#endif
        viewport_main(&gTrackDL, &gTrackMtxPtr);
        func_8002A31C();
        // Show detailed skydome in single player.
#ifdef TARGET_PORT
        if (port_portrait_active()) {
            mtx_world_origin(&gTrackDL, &gTrackMtxPtr);
        } else
#endif
        port_draw_tag(gTrackDL++, PORT_DRAW_SKY);
        if (numViewports < 2) {
            mtx_world_origin(&gTrackDL, &gTrackMtxPtr);
            if (gCurrentLevelHeader2->skyDome == -1) {
                trackbg_render_flashy();
            } else {
                skydome_render();
            }
        } else {
            mtx_perspective(&gTrackDL, &gTrackMtxPtr);
            trackbg_render_gradient();
            func_80067D3C(&gTrackDL, &gTrackMtxPtr);
            mtx_world_origin(&gTrackDL, &gTrackMtxPtr);
        }
        gDPPipeSync(gTrackDL++);
        port_draw_tag(gTrackDL++, PORT_DRAW_OTHER);
        initialise_player_viewport_vars(updateRate);
        weather_clip_planes(-1, -512);
        port_game_section(PORT_SEC_WEATHER);
        port_draw_tag(gTrackDL++, PORT_DRAW_EFFECTS);
        // Show weather effects in single player.
        if (gCurrentLevelHeader2->weatherEnable > 0 && numViewports < 2
#ifdef TARGET_PORT
            && !port_portrait_active() && !port_skip_game_kind(PORT_DRAW_EFFECTS) // (cost rows: weather is an effect)
#endif
        ) {
            weather_update(&gTrackDL, &gTrackMtxPtr, &gTrackVtxPtr, &gTrackTriPtr, tempUpdateRate);
        }
        lensflare_override(cam_get_active_camera());
#ifdef TARGET_PORT
        if (!port_skip_game_kind(PORT_DRAW_EFFECTS))
#endif
        lensflare_render(&gTrackDL, &gTrackMtxPtr, &gTrackVtxPtr, cam_get_active_camera());
        port_draw_tag(gTrackDL++, PORT_DRAW_HUD);
        port_game_section(PORT_SEC_HUD);
#ifdef TARGET_PORT
        if (port_skip_game_kind(PORT_DRAW_HUD)) {
            // DKR_SKIP_GAME_KINDS bit 8 (switch bench cost row): the HUD's draws, not its logic. The HUD runs (it starts
            // the race: race_starting), and what it wrote is dropped, so the renderer never sees it: the most a cached
            // HUD command list could save on the walk and core 1 (its build time is the "hud" game core section).
            Gfx *hudDL = gTrackDL;
            Mtx *hudMtx = gTrackMtxPtr;
            Vertex *hudVtx = gTrackVtxPtr;
            if (!port_portrait_active()) {
                hud_render_player(&gTrackDL, &gTrackMtxPtr, &gTrackVtxPtr,
                                  get_racer_object_by_port(gSceneCurrentPlayerID), updateRate);
            }
            gTrackDL = hudDL;
            gTrackMtxPtr = hudMtx;
            gTrackVtxPtr = hudVtx;
        } else if (!port_portrait_active())
#endif
        hud_render_player(&gTrackDL, &gTrackMtxPtr, &gTrackVtxPtr, get_racer_object_by_port(gSceneCurrentPlayerID),
                          updateRate);
        port_draw_tag(gTrackDL++, PORT_DRAW_OTHER);
    }
    // Show TT Cam toggle for the fourth viewport when playing 3 player.
    if (numViewports == 3 && level_type() != RACETYPE_CHALLENGE_EGGS && level_type() != RACETYPE_CHALLENGE_BATTLE &&
        level_type() != RACETYPE_CHALLENGE_BANANAS) {
        if (hud_setting() == 0) {
            if (flip) {
                gSPSetGeometryMode(gTrackDL++, G_CULL_FRONT);
            }
            apply_fog(PLAYER_FOUR);
            gDPPipeSync(gTrackDL++);
            set_active_camera(PLAYER_FOUR);
            disable_cutscene_camera();
            ttcam_update(updateRate);
            viewport_main(&gTrackDL, &gTrackMtxPtr);
            func_8002A31C();
            mtx_perspective(&gTrackDL, &gTrackMtxPtr);
            trackbg_render_gradient();
            func_80067D3C(&gTrackDL, &gTrackMtxPtr);
            mtx_world_origin(&gTrackDL, &gTrackMtxPtr);
            gDPPipeSync(gTrackDL++);
            initialise_player_viewport_vars(updateRate);
            weather_clip_planes(-1, -512);
            lensflare_override(cam_get_active_camera());
            lensflare_render(&gTrackDL, &gTrackMtxPtr, &gTrackVtxPtr, cam_get_active_camera());
            set_text_font(FONT_COLOURFUL);
            if (osTvType == OS_TV_TYPE_PAL) {
                posX = SCREEN_WIDTH_HALF + 6;
                posY = SCREEN_HEIGHT_HALF_PAL + 6;
            } else {
                posX = SCREEN_WIDTH_HALF + 10;
                posY = SCREEN_HEIGHT_HALF + 5;
            }
#if REGION == REGION_JP
            draw_text(&gTrackDL, posX, posY, gJpnTTCam, ALIGN_TOP_LEFT);
#else
            draw_text(&gTrackDL, posX, posY, "TT CAM", ALIGN_TOP_LEFT);
#endif
        } else {
            set_active_camera(PLAYER_FOUR);
            ttcam_update(updateRate);
        }
    }
    viewport_reset(&gTrackDL);
    gDPPipeSync(gTrackDL++);
    gDkrDisableBillboard(gTrackDL++);
    gShadowHeapFlip = FRAME_FLIP(gShadowHeapFlip);
    *dList = gTrackDL;
    *mtx = gTrackMtxPtr;
    *vtx = gTrackVtxPtr;
    *tris = gTrackTriPtr;
}

/************ .rodata ************/
UNUSED const char gTrackClippingErrorString[] = "Solid Clipping x0=x1 Error!!!\n";
UNUSED const char gTrackHeightOverflowString[] = "TrackGetHeight() - Overflow!!!\n";

/**
 * Allocates control data and geometry for the void.
 * The void refers to the flat coloured background that's shaped in real time to prevent
 * being able to see through level geometry, breaking immersion.
 */
void void_init(s32 viewportCount) {
    s32 i;
    s32 sp30;
    s32 sp2C;
    s32 vtxLimit;
    s32 triLimit;
    u8 *ptr;

    D_8011D4BA = 175;
    gVoidPrimLimit = 45;
    // Halve the primitive limit for multiplayer.
    if (viewportCount >= 2) {
        gVoidPrimLimit >>= 1;
    }

    sp30 = (D_8011D4BA + 6) * sizeof(unk8011D478);
    sp2C = D_8011D4BA + 5;
    vtxLimit = (gVoidPrimLimit + 5) * 4 * sizeof(Vertex);
    triLimit = (gVoidPrimLimit + 5) * 2 * sizeof(Triangle);

    gVoidMesh = mempool_alloc_safe(viewportCount * sizeof(VoidMesh), COLOUR_TAG_CYAN);
    gVoidData = mempool_alloc_big(sp30 + sp2C + (vtxLimit + triLimit) * FRAME_BUFFERS * viewportCount, COLOUR_TAG_CYAN);

    ptr = gVoidData;

    if (ptr != NULL) {
        D_8011D478 = (unk8011D478 *) ptr;
        ptr += sp30;

        D_8011D47C = (s8 *) ptr;
        // Align by 8
        ptr = (u8 *) ((s32) (ptr + sp2C + 8) & ~7);

        for (i = 0; i < viewportCount; i++) {
            s32 b;
            for (b = 0; b < FRAME_BUFFERS; b++) {
                gVoidMesh[i].tris[b] = (Triangle *) ptr;
                ptr += triLimit;
            }
            for (b = 0; b < FRAME_BUFFERS; b++) {
                gVoidMesh[i].verts[b] = (Vertex *) ptr;
                ptr += vtxLimit;
            }
        }
    }
    gVoidVertexFlip = 0;
}

/**
 * Free the void mesh and control data if it exists.
 */
void void_free(void) {
    if (gVoidData != NULL) {
        mempool_free(gVoidMesh);
        mempool_free(gVoidData);
        gVoidData = NULL;
    }
}

// root func for the out of bounds void rendering
static s32 sVoidNative;

/* The void mesh gathered so far, drawn. */
static void void_draw_batch(void) {
    if (sVoidNative && port_native_batch(&gTrackDL, NULL, RENDER_ANTI_ALIASING | RENDER_Z_COMPARE, 0, gVoidCurrVerts,
                                         gVoidVertCount, gVoidCurrTris, gVoidVertCount >> 1, 0, 1)) {
        return;
    }
    gSPVertexDKR(gTrackDL++, OS_K0_TO_PHYSICAL(gVoidCurrVerts), gVoidVertCount, 0);
    gSPPolygon(gTrackDL++, OS_K0_TO_PHYSICAL(gVoidCurrTris), gVoidVertCount >> 1, TRIN_DISABLE_TEXTURE);
}

void void_check(u8 *segmentIds, s32 numberOfSegments, s32 viewportIndex) {
    s16 i;
    s16 j;
    f32 yCameraSins;
    f32 yCameraCoss;
    f32 temp_f22;
    Vertex *vtx;
    Triangle *tri;
    s16 temp_s3;
    s16 var_s0;
    s16 var_s4;
    s16 breakLoop;
    s32 *ptr2;
    LevelModelSegmentBoundingBox *bbox;
    s16 sum;
    s8 sp7C[24]; // possible UB here, real size is unknown
    s32 pad;

    for (var_s0 = 0; var_s0 < FRAME_BUFFERS; var_s0++) {
        gVoidTris[var_s0] = gVoidMesh[viewportIndex].tris[var_s0];
        gVoidVerts[var_s0] = gVoidMesh[viewportIndex].verts[var_s0];
    }
    sVoidNative = port_native_draw();
    if (!sVoidNative)
        material_set_no_tex_offset(&gTrackDL, NULL, RENDER_ANTI_ALIASING | RENDER_Z_COMPARE);
    D_8011D49C = 0;
    D_8011D49E = 0;

    yCameraSins = sins_f(-gSceneActiveCamera->trans.rotation.y_rotation);
    yCameraCoss = coss_f(-gSceneActiveCamera->trans.rotation.y_rotation);

    D_8011D4AC = gSceneActiveCamera->trans.x_position + yCameraSins * 250.0;
    D_8011D4B0 = gSceneActiveCamera->trans.z_position + yCameraCoss * 250.0;

    temp_f22 = -(yCameraSins * D_8011D4AC + yCameraCoss * D_8011D4B0);

    D_8011D4A0 = -yCameraCoss;
    D_8011D4A4 = yCameraSins;
    D_8011D4A8 = -(D_8011D4A0 * D_8011D4AC + D_8011D4A4 * D_8011D4B0);

    i = 0;
    for (; i < numberOfSegments; i++) {
        bbox = &gCurrentLevelModel->segmentsBoundingBoxes[segmentIds[i]];
        breakLoop = 0;
        breakLoop += bbox->x1 * yCameraSins + yCameraCoss * bbox->z1 + temp_f22 <= 0.0;
        breakLoop += yCameraSins * bbox->x2 + yCameraCoss * bbox->z1 + temp_f22 <= 0.0;
        breakLoop += bbox->x1 * yCameraSins + yCameraCoss * bbox->z2 + temp_f22 <= 0.0;
        breakLoop += yCameraSins * bbox->x2 + yCameraCoss * bbox->z2 + temp_f22 <= 0.0;
        if (breakLoop & 3) {
            func_80026430(&gCurrentLevelModel->segments[segmentIds[i]], yCameraSins, yCameraCoss, temp_f22);
            if (gCurrentLevelModel->segments[segmentIds[i]].unk3C & 2) {
                func_80026070(bbox, yCameraSins, yCameraCoss, temp_f22);
            }
        }
    }

    func_80026C14(300, gCurrentLevelModel->lowerYBounds - 195, 1);
    func_80026C14(-300, gCurrentLevelModel->lowerYBounds - 195, 1);
    func_80026C14(300, gCurrentLevelModel->upperYBounds + 195, 0);
    func_80026C14(-300, gCurrentLevelModel->upperYBounds + 195, 0);

    if (D_8011D49E >= D_8011D4BA || D_8011D49E == 0) {
        return;
    }

    do {
        breakLoop = TRUE;
        ptr2 = (s32 *) D_8011D478;
        for (i = 0; i < D_8011D49E - 1; i++, ptr2 += 2) {
            if (D_8011D478[i + 1].unk0 < D_8011D478[i].unk0) {
                s32 tmp;

                tmp = ptr2[0];
                ptr2[0] = ptr2[2];
                ptr2[2] = tmp;

                tmp = ptr2[1];
                ptr2[1] = ptr2[3];
                ptr2[3] = tmp;

                breakLoop = FALSE;
            }
        }
    } while (!breakLoop);

    var_s0 = 0;

    for (i = 0; i < D_8011D49E; i++) {
        j = D_8011D478[i].unk7 * 2;
        if (D_8011D47C[j] == -1) {
            D_8011D478[i].unk6 |= 2;
            D_8011D47C[j] = i;
        } else {
            D_8011D47C[j + 1] = i;
        }
    }
    var_s4 = temp_s3 = D_8011D478[0].unk0;

    vtx = gTrackVtxPtr;
    tri = gTrackTriPtr;
    gTrackVtxPtr = gVoidVerts[gVoidVertexFlip];
    gTrackTriPtr = gVoidTris[gVoidVertexFlip];

    gVoidVertexFlip = FRAME_FLIP(gVoidVertexFlip);
    gVoidCurrVerts = gTrackVtxPtr;
    gVoidCurrTris = gTrackTriPtr;
    gVoidVertCount = 0;
    gVoidPrimCount = 0;

    i = 0;
    while (i < D_8011D49E) {
        while (i < D_8011D49E && var_s4 == D_8011D478[i].unk0) {
            if (D_8011D478[i].unk6 & 2) {
                sp7C[var_s0] = D_8011D478[i].unk7;
                var_s0++;
            } else {
                for (j = 0; j < var_s0; j++) {
                    if (sp7C[j] == D_8011D478[i].unk7) {
                        var_s0--;
                        while (j < var_s0) {
                            sp7C[j] = sp7C[j + 1];
                            j++;
                        }
                    }
                }
            }
            i++;
        }
        if (i < D_8011D49E) {
            temp_s3 = D_8011D478[i].unk0;
            if (var_s4 != temp_s3) {
                func_80026E54(var_s0, sp7C, temp_s3, var_s4);
                var_s4 = temp_s3;
            }
        }
    }
    if (gVoidVertCount != 0) {
        void_draw_batch();
    }
    if (sVoidNative) {
        port_native_end();
    }
    gTrackVtxPtr = vtx;
    gTrackTriPtr = tri;
}

void func_80026070(LevelModelSegmentBoundingBox *arg0, f32 arg1, f32 arg2, f32 arg3) {
    f32 sp80[4];
    f32 sp70[4];
    f32 sp60[4];
    f32 temp;
    f32 sp54[2];
    f32 sp4C[2];
    s16 index;
    s16 nextIndex;
    s16 sp40[4];
    s16 var_t0;
    s16 temp2;

    sp80[0] = arg0->x1;
    sp70[0] = arg0->z1;
    sp80[1] = arg0->x2;
    sp70[1] = arg0->z1;
    sp80[2] = arg0->x2;
    sp70[2] = arg0->z2;
    sp80[3] = arg0->x1;
    sp70[3] = arg0->z2;

    temp2 = 0;
    for (index = 0; index < 4; index++) {
        sp60[index] = (arg1 * sp80[index]) + (sp70[index] * arg2) + arg3;
        sp40[index] = sp60[index] <= 0.0;
        temp2 += sp40[index];
    }
    if (temp2 != 0) {
        var_t0 = 0;
        if (temp2 == 4) {
            return;
        }
        for (index = 0; index < 4; index++) {
            nextIndex = index + 1;
            if (nextIndex >= 4) {
                nextIndex = 0;
            }
            if ((sp40[nextIndex] != sp40[index]) != 0U) {
                temp = sp60[index] / (sp60[index] - sp60[nextIndex]);
                sp54[var_t0] = sp80[index] + ((sp80[nextIndex] - sp80[index]) * temp);
                sp4C[var_t0] = sp70[index] + ((sp70[nextIndex] - sp70[index]) * temp);
                var_t0++;
            }
        }
        if (var_t0 != 2) {
            return;
        }

        sp60[0] = (D_8011D4A0 * sp54[0]) + (D_8011D4A4 * sp4C[0]) + D_8011D4A8;
        sp60[1] = (D_8011D4A0 * sp54[1]) + (D_8011D4A4 * sp4C[1]) + D_8011D4A8;

        if (sp60[1] < sp60[0]) {
            temp = sp60[0];
            sp60[0] = sp60[1];
            sp60[1] = temp;
        }

        // Returns must be on the same line.
        // clang-format off
        if (-300.0 > sp60[1]) { return; }
        if (sp60[0] > 300.0) { return; }
        // clang-format on

        if (sp60[0] < -300.0) {
            sp60[0] = -300.0f;
        }
        if (sp60[1] > 300.0) {
            sp60[1] = 300.0f;
        }
        func_80026C14(sp60[1], gCurrentLevelModel->lowerYBounds - 195, 0);
        func_80026C14(sp60[0], gCurrentLevelModel->lowerYBounds - 195, 0);
    }
}

void func_80026430(LevelModelSegment *segment, f32 arg1, f32 arg2, f32 arg3) {
    s16 i;
    s16 index;
    s16 verticesOffset;
    s16 nextFaceOffset;
    s16 nextIndex;
    s16 currFaceOffset;
    s16 j;
    Vertex *vert;
    s8 spF8[3];
    f32 temp;
    s16 var_s0;
    s16 var_t0;
#ifdef AVOID_UB
    f32 spE8[3]; // This really should be size of 3, but something is keeping it from matching that way.
#else
    f32 spE8[2];
#endif
    f32 spDC[3];
    f32 spD0[3];
    f32 spC4[3];
    f32 spB8[3];
    f32 spB0[2];
    f32 spA8[2];
    f32 spA0[2];

    if (D_8011D49E >= D_8011D4BA) {
        return;
    }

    for (i = 0; i < segment->numberOfBatches; i++) {
        currFaceOffset = segment->batches[i].facesOffset;
        verticesOffset = segment->batches[i].verticesOffset;
        nextFaceOffset = segment->batches[i + 1].facesOffset;
        if (segment->batches[i].flags & (RENDER_HIDDEN | RENDER_NO_COLLISION)) {
            currFaceOffset = nextFaceOffset;
        }
        for (j = currFaceOffset; j < nextFaceOffset; j++) {
            if ((segment->triangles[j].flags & BACKFACE_DRAW)) {
                continue;
            }
            var_t0 = 0;
            for (index = 0; index < 3; index++) {
                vert = &(segment->triangles[j].verticesArray[index + 1] + verticesOffset)[segment->vertices];
                spE8[index] = vert->x;
                spDC[index] = vert->y;
                spD0[index] = vert->z;
                spC4[index] = (arg1 * spE8[index]) + (arg2 * spD0[index]) + arg3;

                spF8[index] = (spC4[index] <= 0.0);
                var_t0 += (spF8[index] <= 0.0);
            }
            if ((var_t0 == 1) || (var_t0 == 2)) {
                for (var_s0 = 0, index = 0; index < 3; index++) {
                    nextIndex = index + 1;
                    if (nextIndex >= 3) {
                        nextIndex = 0;
                    }
                    if ((spF8[nextIndex] != spF8[index]) != 0) {
                        temp = spC4[index] / (spC4[index] - spC4[nextIndex]);
                        spB0[var_s0] = spE8[index] + ((spE8[nextIndex] - spE8[index]) * temp);
                        spB8[var_s0] = spDC[index] + ((spDC[nextIndex] - spDC[index]) * temp);
                        spA0[var_s0] = spB8[var_s0];
                        spA8[var_s0] = spD0[index] + ((spD0[nextIndex] - spD0[index]) * temp);
                        var_s0++;
                    }
                }

                var_s0 = 0;
                spF8[0] = 0;
                spF8[1] = 0;
                spC4[0] = (D_8011D4A0 * spB0[0]) + (D_8011D4A4 * spA8[0]) + D_8011D4A8;
                spC4[1] = (D_8011D4A0 * spB0[1]) + (D_8011D4A4 * spA8[1]) + D_8011D4A8;
                if (spC4[0] < -300.0) {
                    spF8[0] = 1;
                }
                if (spC4[0] > 300.0) {
                    spF8[0] |= 2;
                }
                if (spC4[1] < -300.0) {
                    spF8[1] = 1;
                }
                if (spC4[1] > 300.0) {
                    spF8[1] |= 2;
                }
                // clang-format off
                if ((spF8[0] | spF8[1]) == 0) {  var_s0 = 1; }
                // clang-format on
                else if ((spF8[1] != spF8[0]) != 0) {
                    index = 0;
                    if (spC4[1] < spC4[0]) {
                        index = 1;
                    }
                    nextIndex = 1 - index;
                    if (spF8[index] == 1) {
                        temp = ((-spC4[index] - 300.0) / (spC4[nextIndex] - spC4[index]));
                        spB8[index] = spB8[index] + ((spB8[nextIndex] - spB8[index]) * temp);
                        spC4[index] = -300.0f;
                    }
                    if (spF8[nextIndex] == 2) {
                        temp = ((spC4[nextIndex] - 300.0) / (spC4[nextIndex] - spC4[index]));
                        spB8[nextIndex] = spB8[nextIndex] + ((spB8[index] - spB8[nextIndex]) * temp);
                        spC4[nextIndex] = 300.0f;
                    }
                    var_s0 = 1;
                }
                if (var_s0 != 0) {
                    var_t0 = (segment->collisionFacets[j].basePlaneIndex << 2);
                    temp = (spB0[0] + D_8011D4A0) * segment->collisionPlanes[var_t0];
                    temp += spB8[0] * segment->collisionPlanes[var_t0 + 1];
                    temp += (spA8[0] + D_8011D4A4) * segment->collisionPlanes[var_t0 + 2];
                    temp += segment->collisionPlanes[var_t0 + 3];
                    var_s0 = (temp > 0.0) << 2;
                    if (segment->collisionPlanes[var_t0 + 1] < 0.0f) {
                        var_s0 |= 1;
                    }
                    if (spC4[0] == spC4[1]) {
                        var_s0 |= 8;
                    }
                    func_80026C14(spC4[0], spB8[0], var_s0);
                    func_80026C14(spC4[1], spB8[1], var_s0);
                }
            }
        }
    }
}

void func_80026C14(s16 arg0, s16 arg1, s32 arg2) {
    s16 i;
    s16 j;

    if (D_8011D49E < D_8011D4BA) {
        i = 0;
        while (i < D_8011D49E && D_8011D478[i].unk0 < arg0) {
            i++;
        }
        while (i < D_8011D49E && arg0 == D_8011D478[i].unk0 && D_8011D478[i].unk2 < arg1) {
            i++;
        }
        j = D_8011D49E;
        while (i < j) {
            D_8011D478[j].unk0 = D_8011D478[j - 1].unk0;
            D_8011D478[j].unk2 = D_8011D478[j - 1].unk2;
            D_8011D478[j].unk7 = D_8011D478[j - 1].unk7;
            D_8011D478[j].unk6 = D_8011D478[j - 1].unk6;
            j--;
        }
        D_8011D478[i].unk0 = arg0;
        D_8011D478[i].unk2 = arg1;
        D_8011D478[i].unk4 = 0;
        D_8011D478[i].unk7 = D_8011D49C;
        D_8011D478[i].unk6 = arg2;
        D_8011D47C[D_8011D49E] = -1;
        if (D_8011D49E & 1) {
            D_8011D49C++;
        }
        D_8011D49E++;
    }
}

void func_80026E54(s16 arg0, s8 *arg1, f32 arg2, f32 arg3) {
    unk8011D478 *next;
    unk8011D478 *curr;
    s16 temp3;
    s16 temp4;
    f32 curr_unk0;
    f32 curr_unk2;
    f32 next_unk0;
    f32 next_unk2;
    s32 noSwap;
    s16 i;
    s16 j;
    f32 sp94[20];
    f32 sp6C[10];
    s8 sp60[10];
    s8 temp;
    s8 temp0;
    s8 temp1;
    s8 swapByte;

    if (arg0 >= 10 || arg0 == 0) {
        return;
    }

    for (j = 0, i = 0; i < arg0;) {
        temp = arg1[i];
        curr = &D_8011D478[D_8011D47C[(s16) (temp * 2)]];
        next = &D_8011D478[D_8011D47C[((s16) (temp * 2)) + 1]];
        curr_unk0 = (f32) curr->unk0;
        curr_unk2 = (f32) curr->unk2;
        next_unk0 = (f32) next->unk0;
        next_unk2 = (f32) next->unk2;
        if (curr_unk0 == next_unk0) {
            return;
        }
        sp94[j++] = ((next_unk2 - curr_unk2) * ((curr_unk0 - arg3) / ((curr_unk0 - next_unk0)))) + curr_unk2;
        sp6C[i] = sp94[j - 1];
        sp60[i] = i;
        sp94[j++] = ((curr_unk2 - next_unk2) * ((arg2 - next_unk0) / ((curr_unk0 - next_unk0)))) + next_unk2;
        sp6C[i] += sp94[j - 1];
        i++;
    }

    do {
        noSwap = TRUE;
        for (i = 0; i < arg0 - 1; i++) {
            if (sp6C[sp60[i + 1]] < sp6C[sp60[i]]) {
                swapByte = arg1[i];
                arg1[i] = arg1[i + 1];
                arg1[i + 1] = swapByte;
                swapByte = sp60[i];
                sp60[i] = sp60[i + 1];
                sp60[i + 1] = swapByte;
                noSwap = FALSE;
            }
        }
    } while (noSwap == FALSE);

    for (i = 0; i < arg0 - 1; i++) {
        temp0 = D_8011D478[D_8011D47C[arg1[i] * 2]].unk6 & 1;
        temp1 = D_8011D478[D_8011D47C[arg1[i + 1] * 2]].unk6 & 1;
        if (temp0 && !temp1) {
            temp3 = (sp60[i] * 2);
            temp4 = (sp60[i + 1] * 2);
            void_generate_primitive(&sp94[temp3], &sp94[temp4], arg3, arg2);
        }
    }
}

s32 void_generate_primitive(f32 *arg0, f32 *arg1, f32 arg2, f32 arg3) {
    Vertex *verts;
    Triangle *tris;
    s32 triIndex;
    s16 vertZ1;
    s16 vertX2;
    s16 vertZ2;
    s16 vertX1;
    u8 colour_r;
    u8 colour_g;
    u8 colour_b;
    u8 colour_a;

    if (gVoidPrimCount >= gVoidPrimLimit) {
        return NULL;
    }

    if (gVoidVertCount == 24) {
        void_draw_batch();
        gVoidCurrVerts = gTrackVtxPtr;
        gVoidVertCount = 0;
        gVoidCurrTris = gTrackTriPtr;
    }

    vertX1 = arg2 * D_8011D4A0 + D_8011D4AC;
    vertZ1 = arg2 * D_8011D4A4 + D_8011D4B0;
    vertX2 = arg3 * D_8011D4A0 + D_8011D4AC;
    vertZ2 = arg3 * D_8011D4A4 + D_8011D4B0;

    colour_r = gVoidColourR;
    colour_g = gVoidColourG;
    colour_b = gVoidColourB;
    colour_a = 0xFF;

    verts = gTrackVtxPtr;
    verts[0].x = vertX1;
    verts[0].y = arg0[0] + 2.0f;
    verts[0].z = vertZ1;
    verts[0].r = colour_r;
    verts[0].g = colour_g;
    verts[0].b = colour_b;
    verts[0].a = colour_a;

    verts[1].x = vertX2;
    verts[1].y = arg0[1] + 2.0f;
    verts[1].z = vertZ2;
    verts[1].r = colour_r;
    verts[1].g = colour_g;
    verts[1].b = colour_b;
    verts[1].a = colour_a;

    verts[2].x = vertX1;
    verts[2].y = arg1[0] - 2.0f;
    verts[2].z = vertZ1;
    verts[2].r = colour_r;
    verts[2].g = colour_g;
    verts[2].b = colour_b;
    verts[2].a = colour_a;

    verts[3].x = vertX2;
    verts[3].y = arg1[1] - 2.0f;
    verts[3].z = vertZ2;
    verts[3].r = colour_r;
    verts[3].g = colour_g;
    verts[3].b = colour_b;
    verts[3].a = colour_a;
    // @fake
    if (1) {}
    verts += 4;
    gTrackVtxPtr = verts;

    tris = gTrackTriPtr;
    triIndex = (u8) gVoidVertCount;

    // @fake, using index 0 directly doesn't match
    vertX2 = 0;
    tris[vertX2].flags = BACKFACE_DRAW;
    tris[vertX2].vi0 = triIndex + 2;
    tris[vertX2].vi1 = triIndex + 1;
    tris[vertX2].vi2 = triIndex;
    tris[vertX2].uv0.u = 1024 - 32;
    tris[vertX2].uv0.v = 1024 - 32;
    tris[vertX2].uv1.u = 1024 - 32;
    tris[vertX2].uv1.v = 0;
    tris[vertX2].uv2.u = 1;
    tris[vertX2].uv2.v = 0;

    tris[1].flags = BACKFACE_DRAW;
    tris[1].vi0 = triIndex + 3;
    tris[1].vi1 = triIndex + 1;
    tris[1].vi2 = triIndex + 2;
    tris[1].uv0.u = 1;
    tris[1].uv0.v = 1024 - 32;
    tris[1].uv1.u = 1024 - 32;
    tris[1].uv1.v = 1024 - 32;
    tris[1].uv2.u = 1;
    tris[1].uv2.v = 0;
    tris += 2;
    gTrackTriPtr = tris;

    gVoidVertCount += 4;
    gVoidPrimCount++;
    return NULL;
}

s32 func_80027568(void) {
    LevelModelSegment *segment; // spE4
    s32 ret;
    s32 var_t4;
    f32 playerDist;
    f32 camDist;
    f32 scalingFactor;
    s32 curViewport;
    s32 flipSide;
    s32 numRacers; // spC4
    s32 i;
    s32 j;
    f32 var_f18;
    f32 A1, B1, C1, D1;
    f32 var_f20;
    f32 var_f22;
    f32 var_f24;
    CollisionNode *colNode;
    Object_Racer *racer;
    f32 A, B, C, D;
    Object **racerObjects; // sp80
    Object *racerObj;      // sp7C
    f32 *planes;

    racerObjects = get_racer_objects(&numRacers);
    if (numRacers == 0) {
        return FALSE;
    }
    if ((check_if_showing_cutscene_camera() != 0) || (gSceneActiveCamera->mode >= 5) ||
        (gSceneActiveCamera->mode == 3)) {
        return FALSE;
    }
    curViewport = get_current_viewport();
    racerObj = NULL;
    for (i = 0; i < numRacers; i++) {
        racer = racerObjects[i]->racer;
        if (curViewport == racer->playerIndex) {
            racerObj = racerObjects[i];
            i = numRacers; // Come on! Just use break!
        }
    }
    if (racerObj == NULL) {
        return FALSE;
    }
    generate_collision_candidates(1, &racerObj->trans.position, &gSceneActiveCamera->trans.position,
                                  VEHICLE_NO_OVERRIDE);
    ret = FALSE;
    for (var_t4 = 0; var_t4 < gNumCollisionCandidates && ret == FALSE; var_t4++) {
        flipSide = gCollisionCandidates[var_t4];
        if (flipSide > 0) {
            // this is segment Entry
#ifdef TARGET_PORT
            segment = COLLISION_SEGMENT_PTR(flipSide);
        } else {
            colNode = (CollisionNode *) COLLISION_FACET_PTR(flipSide);
#else
            segment = (LevelModelSegment *) PHYS_TO_K0(flipSide);
        } else {
            colNode = (CollisionNode *) flipSide;
#endif
            curViewport = colNode->colPlaneIndex << 2;
            planes = &segment->collisionPlanes[curViewport];
            A = planes[0];
            B = planes[1];
            C = planes[2];
            D = planes[3];

            camDist = A * gSceneActiveCamera->trans.x_position + B * gSceneActiveCamera->trans.y_position +
                      C * gSceneActiveCamera->trans.z_position + D - 14.0;
            if (camDist < -0.1) {
                playerDist = A * racerObj->trans.x_position + B * racerObj->trans.y_position +
                             C * racerObj->trans.z_position + D;
                if (playerDist >= -0.1) {
                    var_f20 = (gSceneActiveCamera->trans.x_position - racerObj->trans.x_position);
                    var_f22 = (gSceneActiveCamera->trans.y_position - racerObj->trans.y_position);
                    var_f24 = (gSceneActiveCamera->trans.z_position - racerObj->trans.z_position);

                    if (playerDist != camDist) {
                        scalingFactor = playerDist / (playerDist - camDist);
                    } else {
                        scalingFactor = 0.0f;
                    }

                    var_f20 = racerObj->trans.x_position + (var_f20 * scalingFactor);
                    var_f22 = racerObj->trans.y_position + (var_f22 * scalingFactor);
                    var_f24 = racerObj->trans.z_position + (var_f24 * scalingFactor);

                    for (j = 0, ret = TRUE; j < 3 && ret == TRUE; j++) {
                        flipSide = FALSE;
                        curViewport = colNode->closestTri[j];
                        if (curViewport & 0x8000) {
                            curViewport &= 0x7FFF;
                            flipSide = TRUE;
                        }
                        curViewport = curViewport << 2;
                        planes = &segment->collisionPlanes[curViewport];
                        A1 = planes[0];
                        B1 = planes[1];
                        C1 = planes[2];
                        D1 = planes[3];
                        var_f18 = A1 * var_f20 + B1 * var_f22 + C1 * var_f24 + D1;
                        if (flipSide) {
                            var_f18 = -var_f18;
                        }
                        if (var_f18 > 4.0f) {
                            ret = FALSE;
                        }
                    }
                }
            }
        }
    }
    return ret;
}

/**
 * Sets up the camera placement for the 4th viewport when using T.T Cam in 3 player.
 * It utilises spectate points then points at the race leader.
 * Uses lookat smoothing when changing which player, otherwise, snaps if the camera itself changes.
 */
#ifdef TARGET_PORT
/* The share of its angle gap the T.T. camera closes in a 60 fps half step: the per-retrace version of the 30 fps
   frame's 1 / (16 * timer / 180) (which can pass 1 near the end, where it is left as it is). */
static f32 ttcam_half_step_share(void) {
    f32 share = 1.0f / (16.0f * (gTTCamSmoothTimer / 180.0f));
    return share < 1.0f ? PORT_LERP(share) : share;
}
#endif

void ttcam_update(s32 updateRate) {
    s16 angleDiff;
    f32 xDelta;
    f32 yDelta;
    f32 zDelta;
    f32 xzSqr;
    Camera *camera;
    Object *thisObject;
    Object **racerGroup;
    Object *lastObject;
    Object *objectFirstPlace;
    Object_Racer *currentRacer;
    Object_Racer *lastRacer;
    Object_Racer *racerFirstPlace;
    s32 numRacers;
    s32 i;
    s32 cameraId;
    Object *camObj;

    racerGroup = get_racer_objects(&numRacers);
    lastRacer = NULL;
    for (i = 0; i < numRacers; i++) {
        if (1) {} // fake
        if (racerGroup[i] != NULL) {
            currentRacer = racerGroup[i]->racer;
            cameraId = currentRacer->cameraIndex;
            spectate_nearest(racerGroup[i], &cameraId);
            currentRacer->cameraIndex = cameraId;
            if (currentRacer->raceFinished) {
                if (currentRacer->finishPosition == 1) {
                    racerFirstPlace = currentRacer;
                    objectFirstPlace = racerGroup[i];
                }
            } else if (lastRacer == NULL) {
                lastRacer = currentRacer;
                lastObject = racerGroup[i];
            } else if (currentRacer->racePosition < lastRacer->racePosition) {
                lastRacer = currentRacer;
                lastObject = racerGroup[i];
            }
        }
    }
    if (lastRacer != NULL) {
        currentRacer = lastRacer;
        thisObject = lastObject;
    } else {
        currentRacer = racerFirstPlace;
        thisObject = objectFirstPlace;
    }
    camObj = spectate_object(currentRacer->cameraIndex);
    if (gTTCamID != currentRacer->cameraIndex) {
        gTTCamSmoothTimer = 0;
    } else if (gTTCamPlayerID != currentRacer->playerIndex) {
        gTTCamSmoothTimer = 180;
        gTTCamPlayerID = currentRacer->playerIndex;
    }
    if (camObj != NULL) {
        camera = cam_get_active_camera_no_cutscenes();
        camera->trans.x_position = camObj->trans.x_position;
        camera->trans.y_position = camObj->trans.y_position;
        camera->trans.z_position = camObj->trans.z_position;
        xDelta = camera->trans.x_position - thisObject->trans.x_position;
        yDelta = camera->trans.y_position - thisObject->trans.y_position;
        zDelta = camera->trans.z_position - thisObject->trans.z_position;
        xzSqr = sqrtf((xDelta * xDelta) + (zDelta * zDelta));
        if (gTTCamSmoothTimer != 0) {
            angleDiff = ((s32) (-atan2s(xDelta, zDelta) - camera->trans.rotation.y_rotation) + 0x8000);
            //!@bug Never true, since angleDiff is signed. Should be >=.
            if (angleDiff > 0x8000) {
                angleDiff = -(0xFFFF - angleDiff);
            }
#ifdef TARGET_PORT
            if (gPortHalfStep) {
                camera->trans.rotation.y_rotation += ((s32) (angleDiff * ttcam_half_step_share())) & 0xFFFF;
            } else
#endif
            camera->trans.rotation.y_rotation += ((s32) (angleDiff / (16.0f * (gTTCamSmoothTimer / 180.0f)))) & 0xFFFF;
            angleDiff = atan2s(yDelta, xzSqr) - camera->trans.rotation.x_rotation;
            //!@bug Never true, since angleDiff is signed. Should be >=.
            if (angleDiff > 0x8000) {
                angleDiff = -(0xFFFF - angleDiff);
            }
#ifdef TARGET_PORT
            if (gPortHalfStep) {
                camera->trans.rotation.x_rotation += ((s32) (angleDiff * ttcam_half_step_share())) & 0xFFFF;
            } else
#endif
            camera->trans.rotation.x_rotation += ((s32) (angleDiff / (16.0f * (gTTCamSmoothTimer / 180.0f)))) & 0xFFFF;
            gTTCamSmoothTimer -= updateRate;
            if (gTTCamSmoothTimer < 0) {
                gTTCamSmoothTimer = 0;
            }
        } else {
            camera->trans.rotation.y_rotation = 0x8000 - atan2s(xDelta, zDelta);
            camera->trans.rotation.x_rotation = atan2s(yDelta, xzSqr);
        }
        camera->trans.rotation.z_rotation = 0;
        camera->cameraSegmentID = get_level_segment_index_from_position(camera->trans.x_position, currentRacer->oy1,
                                                                        camera->trans.z_position);
        gTTCamID = currentRacer->cameraIndex;
    }
}

/**
 * Handle the flipbook effect for level geometry textures.
 */
void track_tex_anim(s32 updateRate) {
    s32 segmentNumber, batchNumber;
    LevelModelSegment *segment;
    TextureHeader *texture;
    TriangleBatchInfo *batch;
    s32 temp;

    segment = gCurrentLevelModel->segments;
#ifdef TARGET_PORT
    // v29: the batches with animated textures, found once per level (a scan of every batch of the level each frame
    // was a cache miss per batch on the Old 3DS). A level batch's RENDER_TEX_ANIM and texture never change; the
    // same batches in the same order. DKR_TEXANIM_OLD=1 scans every frame as before.
    if (!plat_switch("DKR_TEXANIM_OLD", 0)) {
#define TEXANIM_MAX 512
        static TriangleBatchInfo *sAnim[TEXANIM_MAX];
        static s32 sAnimCount = -1;
        static LevelModel *sAnimModel;
        static unsigned int sAnimLevel;
        s32 n;
        if (sAnimModel != gCurrentLevelModel || sAnimLevel != gPortLevelLoads) {
            sAnimModel = gCurrentLevelModel;
            sAnimLevel = gPortLevelLoads;
            n = 0;
            for (segmentNumber = 0; segmentNumber < gCurrentLevelModel->numberOfSegments && n >= 0; segmentNumber++) {
                batch = segment[segmentNumber].batches;
                for (batchNumber = 0; batchNumber < segment[segmentNumber].numberOfBatches; batchNumber++) {
                    if ((batch[batchNumber].flags & RENDER_TEX_ANIM) && batch[batchNumber].textureIndex != 0xFF) {
                        if (n == TEXANIM_MAX) {
                            n = -1;
                            break;
                        }
                        sAnim[n++] = &batch[batchNumber];
                    }
                }
            }
            sAnimCount = n;
        }
        if (sAnimCount >= 0) {
            for (n = 0; n < sAnimCount; n++) {
                TriangleBatchInfo *b = sAnim[n];
                texture = gCurrentLevelModel->textures[b->textureIndex].texture;
                if (texture->numOfTextures != 0x100 && texture->frameAdvanceDelay) {
                    temp = b->texOffset << 6;
                    if (b->flags & RENDER_UNK_80000000) {
                        temp |= b->miscData;
                        tex_animate_texture(texture, &b->flags, &temp, updateRate);
                        b->miscData = temp & 0x3F;
                    } else {
                        tex_animate_texture(texture, &b->flags, &temp, updateRate);
                    }
                    b->texOffset = (temp >> 6) & 0xFF;
                }
            }
            return;
        }
#undef TEXANIM_MAX
    }
#endif
    for (segmentNumber = 0; segmentNumber < gCurrentLevelModel->numberOfSegments; segmentNumber++) {
        batch = segment[segmentNumber].batches;
        for (batchNumber = 0; batchNumber < segment[segmentNumber].numberOfBatches; batchNumber++) {
            if (batch[batchNumber].flags & RENDER_TEX_ANIM) {
                if (batch[batchNumber].textureIndex != 0xFF) {
                    texture = gCurrentLevelModel->textures[batch[batchNumber].textureIndex].texture;
                    if (texture->numOfTextures != 0x100 && texture->frameAdvanceDelay) {
                        temp = batch[batchNumber].texOffset << 6;
                        if (batch[batchNumber].flags & RENDER_UNK_80000000) {
                            temp |= batch[batchNumber].miscData;
                            tex_animate_texture(texture, &batch[batchNumber].flags, &temp, updateRate);
                            batch[batchNumber].miscData = temp & 0x3F;
                        } else {
                            tex_animate_texture(texture, &batch[batchNumber].flags, &temp, updateRate);
                        }
                        batch[batchNumber].texOffset = (temp >> 6) & 0xFF;
                    }
                }
            }
        }
    }
}

/**
 * Spawns and initialises the skydome object seen ingame.
 * Skipped if the object ID doesn't exist.
 * Also compares a checksum which can potentially trigger anti-tamper measures.
 * Official name: initSky
 */
void skydome_spawn(s32 objectID) {
    LevelObjectEntryCommon spawnObject;

#ifdef ANTI_TAMPER
    // Antipiracy measure
    drm_checksum_balloon();
#endif
    if (objectID == -1) {
        gSkydomeSegment = NULL;
        return;
    }
    spawnObject.x = 0;
    spawnObject.y = 0;
    spawnObject.z = 0;
    spawnObject.size = sizeof(LevelObjectEntryCommon);
    spawnObject.objectID = objectID;
    gSkydomeSegment = spawn_object(&spawnObject, OBJECT_SPAWN_UNK02);
    if (gSkydomeSegment != NULL) {
        gSkydomeSegment->level_entry = NULL;
        gSkydomeSegment->objectID = -1;
    }
}

/**
 * Sets the status to render the sky.
 * If set to false, will skip the background and skydome rendering.
 * Official name: trackSkySet
 */
void set_skydome_visbility(s32 renderSky) {
    gSceneRenderSkyDome = renderSky;
}

// This function creates the flashy sky effect in the wizpig 2 race.
void trackbg_render_flashy(void) {
    Triangle *tris;
    Vertex *verts;
    s32 vCoordMask;
    s32 uCoordMask;
    f32 scaledXSin;
    f32 scaledXCos;
    f32 var_f16;
    s16 uCoords[9];
    s16 vCoords[9];
    f32 xCos;
    f32 xSin;
    f32 pad_sp108;
    Camera *camera;
    f32 pad_sp100;
    f32 xPositions[9];
    f32 zPositions[9];
    Vec3f pos;
    s32 i;
    s32 var_v0;
    s32 var_v1;
    s32 var_a1;
    s32 var_a2;
    s32 var_a3;
    u8 *var_v0_3;
    f32 var_f14;
    s16 vertY;
    s16 vTempCoord;
    s16 uTempCoord;
    LevelHeader_70 *pad2;
    LevelHeader_70 *var_t2;
    LevelHeader_70 *levelHeader;
    TextureHeader *texHeader;
    s32 pad[4];

    verts = gTrackVtxPtr;
    tris = gTrackTriPtr;

    camera = cam_get_active_camera();
    texHeader = gCurrentLevelHeader2->unkA4;
    uCoordMask = (texHeader->width << 5) - 1;
    vCoordMask = (texHeader->height << 5) - 1;
    xSin = sins_f(-camera->trans.rotation.x);
    xCos = coss_f(-camera->trans.rotation.x);

    scaledXSin = xSin * 1280.0f;
    scaledXCos = xCos * 1280.0f;
    pad_sp100 = 2.0f * scaledXSin;
    xPositions[0] = -scaledXCos - (xSin * 1280.0f);
    zPositions[0] = -scaledXCos + (xSin * 1280.0f);
    xPositions[1] = scaledXCos - (xSin * 1280.0f);
    zPositions[1] = -scaledXCos - (xSin * 1280.0f);
    xPositions[2] = scaledXCos + scaledXSin;
    zPositions[2] = scaledXCos - (xSin * 1280.0f);
    xPositions[3] = -scaledXCos + (xSin * 1280.0f);
    zPositions[3] = scaledXCos + (xSin * 1280.0f);
    xPositions[4] = 0.0f;
    zPositions[4] = 0.0f;

    xPositions[5] = -(xCos * 1280.0f) - (2.0f * scaledXSin);
    zPositions[5] = scaledXSin + -(2.0f * (xCos * 1280.0f));
    xPositions[6] = (xCos * 1280.0f) - (2.0f * scaledXSin);
    zPositions[6] = -(2.0f * (xCos * 1280.0f)) - scaledXSin;
    xPositions[7] = (xCos * 1280.0f) + (2.0f * scaledXSin);
    zPositions[7] = (2.0f * (xCos * 1280.0f)) - scaledXSin;
    xPositions[8] = -(xCos * 1280.0f) + (2.0f * scaledXSin);
    zPositions[8] = (2.0f * (xCos * 1280.0f)) + scaledXSin;

    scaledXCos = 1280.0f;
    var_f14 = scaledXCos * 0.25f;

    var_a1 = texHeader->width * 16 * gCurrentLevelHeader2->unkA0;
    var_a2 = texHeader->height * 16 * gCurrentLevelHeader2->unkA1;

    var_v0 = ((s32) (camera->trans.x_position * ((scaledXCos * 0.25f) / var_a1)) + (gCurrentLevelHeader2->unkA8 >> 4)) &
             uCoordMask;
    var_v1 = ((s32) (camera->trans.z_position * ((scaledXCos * 0.25f) / var_a2)) + (gCurrentLevelHeader2->unkAA >> 4)) &
             vCoordMask;

    var_f14 = var_a1 * xCos;
    pos.z = var_a1 * xCos;
    pos.x = var_a1 * xCos;
    var_f16 = var_a2 * xSin;
    xCos = var_f16;
    pad_sp108 = var_f16;

    // @fake
    var_a2 = texHeader->height * 16 * gCurrentLevelHeader2->unkA1;

    uCoords[0] = (s16) (-var_f14 - pad_sp108) + var_v0;
    vCoords[0] = (s16) (var_f16 - var_f14) + var_v1;
    uCoords[1] = (s16) (var_f14 - pad_sp108) + var_v0;
    vCoords[1] = (s16) (-var_f14 - var_f16) + var_v1;
    uCoords[2] = (s16) (var_f14 + var_f16) + var_v0;
    vCoords[2] = (s16) (var_f14 - var_f16) + var_v1;
    uCoords[3] = (s16) (var_f16 - var_f14) + var_v0;
    vCoords[3] = (s16) (var_f14 + var_f16) + var_v1;

    uCoords[4] = var_v0;
    vCoords[4] = var_v1;

    uCoords[5] = (s16) (-var_f14 - (2.0f * xCos)) + var_v0;
    vCoords[5] = (s16) (var_f16 - (2.0f * var_f14)) + var_v1;
    uCoords[6] = (s16) (var_f14 - (2.0f * xCos)) + var_v0;
    vCoords[6] = (s16) ((-(2.0f * var_f14)) - var_f16) + var_v1;
    uCoords[7] = (s16) (pos.f[2] + (2.0f * xCos)) + var_v0;
    vCoords[7] = (s16) ((2.0f * pos.x) - var_f16) + var_v1;
    uCoords[8] = (s16) ((2.0f * xCos) - pos.z) + var_v0;
    vCoords[8] = (s16) ((2.0f * pos.x) + var_f16) + var_v1;

    mtx_world_origin(&gTrackDL, &gTrackMtxPtr);

    var_t2 = *gCurrentLevelHeader2->unk74;
    var_a2 = -1;

    if ((u32) var_t2 != -1U) {
        levelHeader = gCurrentLevelHeader2->unk74[1];
        if ((u32) levelHeader == -1U) {
            levelHeader = var_t2;
        }
    } else {
        var_t2 = NULL;
    }

    var_a3 = COLOUR_RGBA32(255, 255, 255, 0);
    if (var_t2 != NULL) {
        var_a2 = COLOUR_WORD(var_t2->rgba);
        var_a3 = COLOUR_WORD(levelHeader->rgba) & (~0xFF);
    }

    texHeader = set_animated_texture_header(texHeader, gTrackTexAnimOffset << 8);
    if (port_native_batch_xlu(&gTrackDL, 1, var_a2, var_a3, texHeader, gTrackVtxPtr, 9, gTrackTriPtr, 8)) {
        port_native_end();
    } else
    {
        gfx_init_basic_xlu(&gTrackDL, 1, var_a2, var_a3);
        gDkrDmaDisplayList(gTrackDL++, OS_K0_TO_PHYSICAL(texHeader->cmd), texHeader->numberOfCommands);
        gSPVertexDKR(gTrackDL++, OS_K0_TO_PHYSICAL(gTrackVtxPtr), 9, 0);
        gSPPolygon(gTrackDL++, OS_K0_TO_PHYSICAL(gTrackTriPtr), 8, 1);
    }
    gDPPipeSync(gTrackDL++);
    if (var_t2 != NULL) {
        gDPSetPrimColor(gTrackDL++, 0, 0, 255, 255, 255, 255);
        gDPSetEnvColor(gTrackDL++, 255, 255, 255, 0);
    }
    rendermode_reset(&gTrackDL);

    vertY = camera->trans.y_position + 192.0f;
    for (i = 0; i < 9; i++) {
        verts->x = xPositions[i] + camera->trans.x_position;
        verts->y = vertY;
        verts->z = zPositions[i] + camera->trans.z_position;
        verts->r = 0xFF;
        verts->g = 0xFF;
        verts->b = 0xFF;
        verts->a = (i <= 4) ? (255) : (0);
        verts++;
    }

    var_v0_3 = D_800DC92C;
    for (i = 0; i < 8; i++) {
        tris->flags = BACKFACE_DRAW;
        tris->vi0 = *var_v0_3;
        tris->uv0.u = uCoords[*var_v0_3];
        tris->uv0.v = vCoords[*var_v0_3];
        var_v0_3 += 1;
        tris->vi1 = *var_v0_3;
        tris->uv1.u = uCoords[*var_v0_3];
        tris->uv1.v = vCoords[*var_v0_3];
        var_v0_3 += 1;
        tris->vi2 = *var_v0_3;
        tris->uv2.u = uCoords[*var_v0_3];
        tris->uv2.v = vCoords[*var_v0_3];
        var_v0_3 += 1;
        tris++;
    }

    gTrackVtxPtr = verts;
    gTrackTriPtr = tris;
}

/**
 * Instead of drawing the skydome with textures, draw a solid coloured background.
 * Using different colours set in the level header, the vertices are coloured and
 * it gives the background a gradient effect.
 */
void trackbg_render_gradient(void) {
    s16 z;
    UNUSED s16 pad;
    s16 y0;
    s16 y1;
    u8 headerRed0;
    u8 headerGreen0;
    u8 headerBlue0;
    u8 headerRed1;
    u8 headerGreen1;
    u8 headerBlue1;
    Vertex *verts;
    Triangle *tris;

    verts = (Vertex *) gTrackVtxPtr;
    tris = (Triangle *) gTrackTriPtr;

    headerRed0 = gCurrentLevelHeader2->BGColourTopR;
    headerGreen0 = gCurrentLevelHeader2->BGColourTopG;
    headerBlue0 = gCurrentLevelHeader2->BGColourTopB;
    headerRed1 = gCurrentLevelHeader2->BGColourBottomR;
    headerGreen1 = gCurrentLevelHeader2->BGColourBottomG;
    headerBlue1 = gCurrentLevelHeader2->BGColourBottomB;
    rendermode_reset(&gTrackDL);
    if (port_native_batch(&gTrackDL, NULL, RENDER_FOG_ACTIVE, 0, verts, 4, tris, 2, 0, 1)) {
        port_native_end();
    } else
    {
        material_set_no_tex_offset(&gTrackDL, NULL, RENDER_FOG_ACTIVE);
        gSPVertexDKR(gTrackDL++, OS_K0_TO_PHYSICAL(verts), 4, 0);
        gSPPolygon(gTrackDL++, OS_K0_TO_PHYSICAL(tris), 2, 0);
    }

    z = 20;
    if (osTvType == OS_TV_TYPE_PAL) {
        y0 = -180;
        y1 = 180;
    } else {
        y0 = -150;
        y1 = 150;
    }
    if (cam_get_viewport_layout() == TWO_PLAYERS) {
        y0 >>= 1;
        y1 >>= 1;
    }
    verts->x = -200;
    verts->y = y0;
    verts->z = z;
    verts->r = headerRed0;
    verts->g = headerGreen0;
    verts->b = headerBlue0;
    verts->a = 255;
    verts++;

    verts->x = 200;
    verts->y = y0;
    verts->z = z;
    verts->r = headerRed0;
    verts->g = headerGreen0;
    verts->b = headerBlue0;
    verts->a = 255;
    verts++;

    verts->x = -200;
    verts->y = y1;
    verts->z = z;
    verts->r = headerRed1;
    verts->g = headerGreen1;
    verts->b = headerBlue1;
    verts->a = 255;
    verts++;

    verts->x = 200;
    verts->y = y1;
    verts->z = z;
    verts->r = headerRed1;
    verts->g = headerGreen1;
    verts->b = headerBlue1;
    verts->a = 255;
    verts++;

    tris->flags = BACKFACE_DRAW;
    tris->vi0 = 2;
    tris->vi1 = 1;
    tris->vi2 = 0;
    tris->uv0.u = 0;
    tris->uv0.v = 0;
    tris->uv1.u = 0;
    tris->uv1.v = 0;
    tris->uv2.u = 0;
    tris->uv2.v = 0;
    tris++;

    tris->flags = BACKFACE_DRAW;
    tris->vi0 = 3;
    tris->vi1 = 2;
    tris->vi2 = 1;
    tris->uv0.u = 0;
    tris->uv0.v = 0;
    tris->uv1.u = 0;
    tris->uv1.v = 0;
    tris->uv2.u = 0;
    tris->uv2.v = 0;
    tris++;

    gTrackVtxPtr = verts;
    gTrackTriPtr = tris;
}

/**
 * Sets the position to the current camera's position then renders the skydome if set to be visible.
 */
void skydome_render(void) {
    Camera *cam;
    if (gSkydomeSegment == NULL) {
        return;
    }

    cam = cam_get_active_camera();
    if (gCurrentLevelHeader2->skyDome == 0) {
        gSkydomeSegment->trans.x_position = cam->trans.x_position;
        gSkydomeSegment->trans.y_position = cam->trans.y_position;
        gSkydomeSegment->trans.z_position = cam->trans.z_position;
    }

    mtx_world_origin(&gTrackDL, &gTrackMtxPtr);
    if (gSceneRenderSkyDome) {
#ifdef TARGET_PORT
        // Graphics upgrades (G24, plat/gx_settings.h): the dome turns slowly, so its clouds drift. Only for the draw:
        // the object's own angle is put back.
        s16 portYaw = gSkydomeSegment->trans.rotation.y_rotation;
        if (gx_get(GX_CLOUDS)) {
            gSkydomeSegment->trans.rotation.y_rotation = (s16) (portYaw + gx_sky_yaw(gPortSkyTicks));
        }
#endif
        render_object(&gTrackDL, &gTrackMtxPtr, &gTrackVtxPtr, gSkydomeSegment);
#ifdef TARGET_PORT
        gSkydomeSegment->trans.rotation.y_rotation = portYaw;
#endif
    }
}

/**
 * Sets up all of the required variables for the player's view perspective.
 * This includes setting up the camera index, viewport and
 */
void initialise_player_viewport_vars(s32 updateRate) {
    s32 i;
    s32 numRacers;
    s32 viewportID;
    Object **racers;
    s32 segmentIndex;
    Object_Racer *racer;

    port_game_section(PORT_SEC_VIEW);
    gSceneActiveCamera = cam_get_active_camera();
    viewportID = get_current_viewport();
    compute_scene_camera_transform_matrix();
    update_envmap_position(gScenePerspectivePos.x / 65536.0f, gScenePerspectivePos.y / 65536.0f,
                           gScenePerspectivePos.z / 65536.0f);
    segmentIndex = gSceneActiveCamera->cameraSegmentID;
    if (segmentIndex > -1 && (segmentIndex < gCurrentLevelModel->numberOfSegments)) {
        gSceneStartSegment = gCurrentLevelModel->segments[segmentIndex].unk28;
    } else {
        gSceneStartSegment = -1;
    }
    gPrevCameraX = gSceneActiveCamera->trans.x_position;
    gPrevCameraY = gSceneActiveCamera->trans.y_position;
    gPrevCameraZ = gSceneActiveCamera->trans.z_position;
    if (gWaveBlockCount != 0) {
        waves_visibility_reset();
        racers = get_racer_objects(&numRacers);
        if (gSceneActiveCamera->mode != CAMERA_FINISH_RACE && numRacers > 0 && !check_if_showing_cutscene_camera()) {
            i = -1;
            do {
                i++;
                racer = racers[i]->racer;
            } while (i < numRacers - 1 && viewportID != racer->playerIndex);
            waves_visibility(racers[i]->trans.x_position, racers[i]->trans.y_position, racers[i]->trans.z_position,
                             get_current_viewport(), updateRate);
        } else {
            waves_visibility(gSceneActiveCamera->trans.x_position, gSceneActiveCamera->trans.y_position,
                             gSceneActiveCamera->trans.z_position, get_current_viewport(), updateRate);
        }
    }
    level_header()->unk3 = 1;
    port_game_section(PORT_SEC_SEGMENTS);
    render_level_geometry_and_objects();
}

/**
 * Enable or disable anti aliasing.
 * Improves visual quality at the cost of performance.
 */
void set_anti_aliasing(s32 setting) {
    gAntiAliasing = setting;
}

/**
 * Find which segments can and should be rendered, then render their opaque geometry.
 * Render all objects inside visible segments then render the level's semitransparent geometry.
 * Afterwards, render particles.
 */
#ifdef TARGET_PORT
static s32 sPortSegmentsAllowed;
#endif
#ifdef PORT_OCCL_COUNT
extern MtxF gViewProjMatrixF;
void port_occl_frame(const float *viewProj, int cameraSegment, const void *level, int levelId);
#endif
#ifdef PORT_OBJ_VIEW_COUNT
/* DKR_OBJ_VIEW_COUNT (host only, port/src/game/obj_view_count.c): a tag before each object's draws with what a view
 * test would have done with it, and one after them. */
extern Object *gSkydomeSegment;
#define OVC_TAG(obj, cls)                                                                                              \
    do {                                                                                                               \
        if (port_ovc_on()) {                                                                                           \
            gDPNoOpTag(gTrackDL++, (obj) == gSkydomeSegment ? PORT_OVC_END : port_ovc_object(obj, cls));               \
        }                                                                                                              \
    } while (0)
#define OVC_END()                                                                                                      \
    do {                                                                                                               \
        if (port_ovc_on()) {                                                                                           \
            gDPNoOpTag(gTrackDL++, PORT_OVC_END);                                                                      \
        }                                                                                                              \
    } while (0)
#define OVC_OBJ_CLASS(obj)                                                                                             \
    ((obj)->trans.flags & OBJ_FLAGS_PARTICLE ? OVC_EFFECT                                                              \
     : (obj)->behaviorId == BHV_RACER        ? OVC_RACER                                                               \
     : (obj)->header != NULL && (obj)->header->modelType == OBJECT_MODEL_TYPE_3D_MODEL ? OVC_OBJECT                    \
                                                                                       : OVC_EFFECT)
#else
#define OVC_TAG(obj, cls)
#define OVC_END()
#endif

#ifdef TARGET_PORT
/*
 * DKR_OBJ_LISTS (port_drawtag.h): the next object from i on, up or down, that a pass has something to do with (the
 * end, or one below the start, when there is none), with the one after it started loading. With DKR_OBJ_LISTS_CHECK
 * each object left out is looked at with the pass's own first tests; one with work after all counts as wrong and is
 * drawn.
 */
extern s32 port_obj_skip_wrong(Object *obj, s32 bits);
extern void port_obj_skip_count(s32 wrong);
extern s32 port_obj_lists_break(void);

static s32 port_obj_pass_wrong(Object *obj, s32 bits, s32 visibleFlags) {
    s32 flags = obj->trans.flags;
    s32 visible = (flags & OBJ_FLAGS_PARTICLE) ? 255 : obj->opacity;
    s32 wrong;

    if (bits == PORT_OBJ_D_SHADOW) {
        wrong = obj->shadow != NULL && !(flags & (OBJ_FLAGS_PARTICLE | OBJ_FLAGS_UNK_0080 | visibleFlags)) &&
                visible == 255;
    } else if (bits == PORT_OBJ_D_SOLID) {
        wrong = !(flags & (OBJ_FLAGS_UNK_0080 | visibleFlags)) && visible == 255;
    } else if (bits == PORT_OBJ_D_FLAG100) {
        wrong = !(flags & visibleFlags) && (flags & OBJ_FLAGS_UNK_0100);
    } else {
        wrong = (flags & (OBJ_FLAGS_UNK_0080 | visibleFlags)) || visible < 255 || obj->behaviorId == BHV_RACER;
    }
    port_obj_skip_count(wrong);
    return wrong;
}

static s32 port_obj_pass_up(Object **list, s32 i, s32 end, s32 bits, s32 visibleFlags) {
    s32 n = port_obj_up(&gPortObjDraw, i, end, bits);
    s32 after;
    if (gPortObjClsCheck) {
        for (; i < n; i++) {
            if (port_obj_pass_wrong(list[i], bits, visibleFlags)) {
                return i;
            }
        }
    }
    if (n < end && gPortObjPrefetch) {
        after = port_obj_up(&gPortObjDraw, n + 1, end, bits);
        if (after < end) {
            PORT_PREFETCH_ONE(list, after);
        }
    }
    return n;
}

static s32 port_obj_pass_down(Object **list, s32 i, s32 start, s32 bits, s32 visibleFlags) {
    s32 n = port_obj_down(&gPortObjDraw, i, start, bits);
    s32 after;
    if (gPortObjClsCheck) {
        for (; i > n; i--) {
            if (port_obj_pass_wrong(list[i], bits, visibleFlags)) {
                return i;
            }
        }
    }
    if (n >= start && gPortObjPrefetch) {
        after = port_obj_down(&gPortObjDraw, n - 1, start, bits);
        if (after >= start) {
            PORT_PREFETCH_ONE(list, after);
        }
    }
    return n;
}

/* The solid pass's range test: the shadows-first pass's answer where it asked (nothing it reads changes between). */
static s32 port_obj_in_range(Object *obj, s32 i) {
    s32 known, opacity, inside;

    if (i >= gPortObjDraw.count || !(gPortObjDraw.cls[i] & PORT_OBJ_D_TESTED)) {
        return check_if_in_draw_range(obj);
    }
    known = (gPortObjDraw.cls[i] & PORT_OBJ_D_INSIDE) != 0;
    if (gPortObjClsCheck) {
        opacity = obj->opacity;
        inside = check_if_in_draw_range(obj);
        port_obj_skip_count(inside != known || opacity != obj->opacity);
        return inside;
    }
    return known;
}
#else
#define port_obj_in_range(obj, i) check_if_in_draw_range(obj)
#endif

void render_level_geometry_and_objects(void) {
    s32 objCount;
    s32 numberOfSegments;
    s32 objFlags;
    s32 sp160;
    s32 i;
    s32 visibleFlags;
    u8 segmentIds[LEVEL_SEGMENT_MAX];
    u8 objectsVisible[LEVEL_SEGMENT_MAX];
    s32 visible;
    Object *obj;

    func_80012C30();

    if (get_settings()->courseId == ASSET_LEVEL_OPENINGSEQUENCE) {
        gAntiAliasing = TRUE;
    }

    sp160 = get_first_active_object(&objCount);

#ifdef TARGET_PORT
    s32 portFirst, portCount;
    Object **portObjs = objGetObjList(&portFirst, &portCount); // v31: for PORT_PREFETCH_OBJS
    s32 portShadowsFirst; // DKR_SHADOWS_FIRST (below)
    s32 portLate = FALSE; // P74 DKR_LATE_PARTS (port_late_begin)
    sPortSegmentsAllowed = gCurrentLevelModel->numberOfSegments > 1 ? 0 : 1;
#else
#define portShadowsFirst 0
#endif
    if (gCurrentLevelModel->numberOfSegments > 1) {
        numberOfSegments = 0;
        traverse_segments_bsp_tree(0, 0, gCurrentLevelModel->numberOfSegments - 1, segmentIds, &numberOfSegments);
    } else {
        numberOfSegments = 1;
        segmentIds[0] = 0;
    }
#ifdef TARGET_PORT
    prof_scene_frame(gCurrentLevelModel->numberOfSegments, sPortSegmentsAllowed, gDrawLevelSegments ? numberOfSegments : 0,
                     objCount - sp160);
#endif

#ifdef PORT_TRACK_TILES_COUNT
    {
        extern volatile int gPortTtcLevel; // DKR_TRACK_TILES_COUNT (port/host/track_tiles.c): the course, for its lines
        gPortTtcLevel = get_settings()->courseId;
    }
#endif
#ifdef PORT_OCCL_COUNT
    // DKR_OCCL_COUNT (host only, port/host/occl_count.c): counts the track batches hidden behind the track.
    port_occl_frame(&gViewProjMatrixF[0][0], gSceneActiveCamera->cameraSegmentID, gCurrentLevelModel,
                    get_settings()->courseId);
#endif
#ifdef PORT_OBJ_VIEW_COUNT
    if (port_ovc_on()) {
        port_ovc_frame(&gViewProjMatrixF[0][0], get_settings()->courseId, gSceneActiveCamera->cameraSegmentID);
        gDPNoOpTag(gTrackDL++, port_ovc_frame_tag());
    }
#endif
    for (i = 1; i <= gCurrentLevelModel->numberOfSegments; i++) {
        objectsVisible[i] = FALSE; // why not a bzero?
    }

    objectsVisible[0] = TRUE;

    if (gDrawLevelSegments) {
#ifdef TARGET_PORT
        // P93 item 8 (DKR_TRACK_KIT, port_drawtag.h PORT_TRACK_KIT_TAG): the pass as one record
        s32 kit = port_track_kit_draw(&gTrackDL, segmentIds, numberOfSegments, FALSE);
#endif
        for (i = 0; i < numberOfSegments; i++) {
#ifdef TARGET_PORT
            if (kit != 1) // (2: the pulsing lights are still to draw)
#endif
            render_level_segment(segmentIds[i], FALSE); // Render opaque segments
            objectsVisible[segmentIds[i] + 1] = TRUE;
        }
    }

    if (gCurrentLevelModel->numberOfSegments < 2) {
        objectsVisible[1] = TRUE;
    }

    rendermode_reset(&gTrackDL);
    port_game_section(PORT_SEC_SORT);
    sort_objects_by_dist(sp160, objCount - 1);
    port_game_section(PORT_SEC_OBJECTS);
    visibleFlags = OBJ_FLAGS_INVIS_PLAYER1 << (get_current_viewport() & 1);
#ifdef TARGET_PORT
    // DKR_OBJ_VIEW_CULL (P71, port/src/game/obj_view_cull.c): the loops below may leave out scenery objects wholly off
    // the screen, tested against this list's camera (the one mtx_cam_push uses); one viewport only.
    {
        extern MtxF gViewProjMatrixF;
        port_ovcull_scene(&gViewProjMatrixF[0][0], cam_get_viewport_layout() == VIEWPORT_LAYOUT_1_PLAYER);
    }
    /*
     * DKR_SHADOWS_FIRST (Old 3DS, Taj's pond in the Central Area, bug report #482): the solid objects' shadows are
     * drawn together before the objects instead of each just before its own object. A draw costs the Old 3DS
     * renderer far more than its triangles, and with each shadow between two objects' models no two shadows ever
     * share a draw; together, the shadows of objects with the same shadow texture (the pond's ten frogs) batch. The
     * shadows don't write depth and lie on the ground under their objects, so the picture only changes where a
     * shadow is seen in front of a farther object.
     */
    if (port_obj_lists_break()) { // DKR_OBJ_LISTS_CHECK=2 (K6): one object of each pass loses its byte
        s32 seen = 0;
        for (i = sp160; i < gPortObjDraw.count; i++) {
            s32 cls = gPortObjDraw.cls[i] & ~seen;
            seen |= cls;
            gPortObjDraw.cls[i] &= ~cls;
        }
    }
    portShadowsFirst = port_shadows_first();
    if (portShadowsFirst) {
        for (i = sp160; i < objCount; i++) {
            if (gPortObjDraw.count) { // DKR_OBJ_LISTS
                i = port_obj_pass_up(portObjs, i, objCount, PORT_OBJ_D_SHADOW, visibleFlags);
                if (i >= objCount) {
                    break;
                }
            }
            obj = get_object(i);
            objFlags = obj->trans.flags;
            if (obj->shadow == NULL || (objFlags & (OBJ_FLAGS_PARTICLE | OBJ_FLAGS_UNK_0080 | visibleFlags)) ||
                obj->opacity != 255) {
                continue;
            }
            s32 portInside = check_if_in_draw_range(obj);
            if (i < gPortObjDraw.count) {
                gPortObjDraw.cls[i] |= PORT_OBJ_D_TESTED | (portInside ? PORT_OBJ_D_INSIDE : 0);
            }
            if (portInside && (objectsVisible[obj->segmentID + 1] || obj->unk34 > 1000.0)) {
                OVC_TAG(obj, OVC_SHADOW);
                port_draw_tag(gTrackDL++, PORT_DRAW_SHADOWS);
                shadow_render(obj, obj->shadow);
                OVC_END();
            }
        }
    }
#endif

    for (i = sp160; i < objCount; i++) {
#ifdef TARGET_PORT
        if (gPortObjDraw.count) { // DKR_OBJ_LISTS
            i = port_obj_pass_up(portObjs, i, objCount, PORT_OBJ_D_SOLID, visibleFlags);
            if (i >= objCount) {
                break;
            }
        } else {
            PORT_PREFETCH_OBJS(portObjs, i, objCount);
        }
#endif
        obj = get_object(i);
        visible = 255;
        objFlags = obj->trans.flags;
        if (objFlags & OBJ_FLAGS_UNK_0080) {
            visible = 0;
        } else if (!(objFlags & OBJ_FLAGS_PARTICLE)) {
            visible = obj->opacity;
        }
        if (objFlags & visibleFlags) {
            visible = 0;
        }
        if (obj != NULL && visible == 255 && port_obj_in_range(obj, i) &&
            (objectsVisible[obj->segmentID + 1] || obj->unk34 > 1000.0)) {
            if (obj->trans.flags & OBJ_FLAGS_PARTICLE) {
                OVC_TAG(obj, OVC_EFFECT);
                render_object(&gTrackDL, &gTrackMtxPtr, &gTrackVtxPtr, obj);
                OVC_END();
                continue;
            } else if (obj->shadow != NULL && !portShadowsFirst) {
                OVC_TAG(obj, OVC_SHADOW);
                port_draw_tag(gTrackDL++, PORT_DRAW_SHADOWS);
                shadow_render(obj, obj->shadow);
            }
            OVC_TAG(obj, OVC_OBJ_CLASS(obj));
            render_object(&gTrackDL, &gTrackMtxPtr, &gTrackVtxPtr, obj);
            OVC_END();
            if (obj->waterEffect != NULL && obj->header->flags & HEADER_FLAGS_WATER_EFFECT) {
                port_draw_tag(gTrackDL++, PORT_DRAW_SHADOWS);
                watereffect_render(obj, obj->waterEffect);
            }
        }
#ifdef TARGET_PORT
        // DKR_OBJ_LISTS: still fully solid after its range test and its drawing: the last pass passes it over.
        if (i < gPortObjDraw.count && !(objFlags & (OBJ_FLAGS_PARTICLE | OBJ_FLAGS_UNK_0100 | visibleFlags)) &&
            obj->opacity == 255 && obj->behaviorId != BHV_RACER) {
            gPortObjDraw.cls[i] &= ~PORT_OBJ_D_LATE;
        }
#endif
    }

    for (i = objCount - 1; i >= sp160; i--) {
#ifdef TARGET_PORT
        if (gPortObjDraw.count) { // DKR_OBJ_LISTS
            i = port_obj_pass_down(portObjs, i, sp160, PORT_OBJ_D_FLAG100, visibleFlags);
            if (i < sp160) {
                break;
            }
        } else {
            PORT_PREFETCH_OBJS_DOWN(portObjs, i, sp160);
        }
#endif
        obj = get_object(i);
        objFlags = obj->trans.flags;
        if (objFlags & visibleFlags) {
            visible = FALSE;
        } else {
            visible = TRUE;
        }
        if (obj != NULL && visible && objFlags & OBJ_FLAGS_UNK_0100 && objectsVisible[obj->segmentID + 1] &&
            check_if_in_draw_range(obj)) {
            if (obj->trans.flags & OBJ_FLAGS_PARTICLE) {
                OVC_TAG(obj, OVC_EFFECT);
                render_object(&gTrackDL, &gTrackMtxPtr, &gTrackVtxPtr, obj);
                OVC_END();
                continue;
            } else if (obj->shadow != NULL) {
                OVC_TAG(obj, OVC_SHADOW);
                port_draw_tag(gTrackDL++, PORT_DRAW_SHADOWS);
                shadow_render(obj, obj->shadow);
            }
            OVC_TAG(obj, OVC_OBJ_CLASS(obj));
            render_object(&gTrackDL, &gTrackMtxPtr, &gTrackVtxPtr, obj);
            OVC_END();
            if (obj->waterEffect != NULL && obj->header->flags & HEADER_FLAGS_WATER_EFFECT) {
                port_draw_tag(gTrackDL++, PORT_DRAW_SHADOWS);
                watereffect_render(obj, obj->waterEffect);
            }
        }
    }

    port_game_section(PORT_SEC_LATE);
#ifdef TARGET_PORT
    portLate = port_late_begin(); // P74 DKR_LATE_PARTS: the late section's parts (starts the see-through track's)
#endif
    if (gDrawLevelSegments) {
#ifdef TARGET_PORT
        if (!port_track_kit_draw(&gTrackDL, segmentIds, numberOfSegments, TRUE))
#endif
        for (i = numberOfSegments - 1; i >= 0; i--) {
            render_level_segment(segmentIds[i], TRUE); // Render transparent segments
        }
    }

    PORT_LATE_PART(portLate, PORT_LATE_WAVES);
    if (gWaveBlockCount != 0
#ifdef TARGET_PORT
        && !port_skip_game_kind(PORT_DRAW_SEE_THROUGH) // (cost rows: the waves are drawn as see-through)
#endif
    ) {
        port_draw_tag(gTrackDL++, PORT_DRAW_SEE_THROUGH);
#ifdef TARGET_PORT
        gDPNoOpTag(gTrackDL++, PORT_DRAW_TAG | PORT_DRAW_WATER | PORT_DRAW_SEE_THROUGH); // Graphics upgrades: water
#endif
        waves_render(&gTrackDL, &gTrackMtxPtr, get_current_viewport());
#ifdef TARGET_PORT
        gDPNoOpTag(gTrackDL++, PORT_DRAW_TAG | PORT_DRAW_SEE_THROUGH);
#endif
    }

    PORT_LATE_PART(portLate, PORT_LATE_SETUP);
    rendermode_reset(&gTrackDL);
    material_set_no_tex_offset(&gTrackDL, NULL, RENDER_FOG_ACTIVE | RENDER_Z_COMPARE);
    func_80012C3C(&gTrackDL);

    PORT_LATE_PART(portLate, PORT_LATE_LOOP);
    // Particles and FX
    for (i = objCount - 1; i >= sp160; i--) {
#ifdef TARGET_PORT
        if (gPortObjDraw.count) { // DKR_OBJ_LISTS
            i = port_obj_pass_down(portObjs, i, sp160, PORT_OBJ_D_LATE, visibleFlags);
            if (i < sp160) {
                break;
            }
        } else {
            PORT_PREFETCH_OBJS_DOWN(portObjs, i, sp160);
        }
#endif
        obj = get_object(i);
        visible = 255;
        objFlags = obj->trans.flags;
        if (objFlags & OBJ_FLAGS_UNK_0080) {
            visible = 1;
        } else if (!(objFlags & OBJ_FLAGS_PARTICLE)) {
            visible = obj->opacity;
        }
        if (objFlags & visibleFlags) {
            visible = 0;
        }
        if (obj->behaviorId == BHV_RACER && visible >= 255) {
            visible = 0;
        }
        if (obj != NULL && visible < 255 && objectsVisible[obj->segmentID + 1] && check_if_in_draw_range(obj)) {
            if (visible > 0) {
                if (obj->trans.flags & OBJ_FLAGS_PARTICLE) {
                    PORT_LATE_PART(portLate, PORT_LATE_PARTICLES);
                    OVC_TAG(obj, OVC_EFFECT);
                    render_object(&gTrackDL, &gTrackMtxPtr, &gTrackVtxPtr, obj);
                    OVC_END();
                    goto skip;
                } else if (obj->shadow != NULL) {
                    PORT_LATE_PART(portLate, PORT_LATE_SHADOWS);
                    OVC_TAG(obj, OVC_SHADOW);
                    port_draw_tag(gTrackDL++, PORT_DRAW_SHADOWS);
                    shadow_render(obj, obj->shadow);
                }
                PORT_LATE_PART(portLate, PORT_LATE_OBJECTS);
                OVC_TAG(obj, OVC_OBJ_CLASS(obj));
                render_object(&gTrackDL, &gTrackMtxPtr, &gTrackVtxPtr, obj);
                OVC_END();
                if ((obj->waterEffect != 0) && (obj->header->flags & HEADER_FLAGS_WATER_EFFECT)) {
                    PORT_LATE_PART(portLate, PORT_LATE_WATER);
                    port_draw_tag(gTrackDL++, PORT_DRAW_SHADOWS);
                    watereffect_render(obj, obj->waterEffect);
                }
            }
        skip:
            if (obj->behaviorId == BHV_RACER) {
                PORT_LATE_PART(portLate, PORT_LATE_SHIELDS);
                OVC_TAG(obj, OVC_RACER_PARTS);
                port_draw_tag(gTrackDL++, PORT_DRAW_EFFECTS);
#ifdef TARGET_PORT
                if (!port_skip_game_kind(PORT_DRAW_EFFECTS)) // (cost rows)
#endif
                {
                    render_racer_shield(&gTrackDL, &gTrackMtxPtr, &gTrackVtxPtr, obj);
                    render_racer_magnet(&gTrackDL, &gTrackMtxPtr, &gTrackVtxPtr, obj);
                }
                OVC_END();
            }
            PORT_LATE_PART(portLate, PORT_LATE_LOOP); // (Back to the pass's own work)
        }
    }

    PORT_LATE_PART(portLate, PORT_LATE_END);
#ifdef TARGET_PORT
    port_ovcull_scene_end();
    gPortObjDraw.count = 0;
#endif
    port_draw_tag(gTrackDL++, PORT_DRAW_OTHER);
    if (gVoidData != NULL && func_80027568()) {
        void_check(segmentIds, numberOfSegments, get_current_viewport());
    }
#ifdef TARGET_PORT
    if (portLate) {
        port_late_done();
    }
#endif
    gAntiAliasing = FALSE;
}

/**
 * Render a batch of level geometry.
 * Since opaque and transparent are done in two separate runs, it will skip over the other.
 * Has a special case for the flashing lights in Spaceport Alpha, too.
 */
extern s16 gForceFlags;
extern TextureHeader *gCurrentTextureHeader;
#ifdef PORT_OCCL_COUNT
void port_occl_batch(int segment, int batch, const void *verts, int numVerts, const void *tris, int numTris,
                     int occluder);
#endif
void render_level_segment(s32 segmentId, s32 nonOpaque) {
    LevelModelSegment *segment;
    s32 i;
    TriangleBatchInfo *batchInfo;
    TextureHeader *texture;
    s32 renderBatch;
    s32 numberVertices;
    s32 numberTriangles;
    s32 vertices;
    s32 triangles;
    s32 color;
    s32 isInvisible;
    s32 levelHeaderIndex;
    s32 texOffset;
    s32 sp78;
    s32 startPos;
    s32 endPos;
    s32 batchFlags;
    s32 textureFlags;
#ifdef TARGET_PORT
    s32 nativeTrack;
    s32 nativeDraw, anyNative = FALSE, trackNmat;
    s32 portWater = FALSE;
    if (port_portrait_active()) {
        return; // The portrait camera shows the model alone.
    }
    if (port_skip_game_kind(nonOpaque ? PORT_DRAW_SEE_THROUGH : PORT_DRAW_TRACK)) {
        return;
    }
    nativeTrack = port_native_track();
    nativeDraw = port_native_draw();
    trackNmat = (nativeTrack && nativeDraw) ? port_track_nmat() : 0;
#endif
    port_draw_tag(gTrackDL++, nonOpaque ? PORT_DRAW_SEE_THROUGH : PORT_DRAW_TRACK);
    //! @bug: batchInfo is uninitalized
    numberVertices = (batchInfo + 1)->verticesOffset - batchInfo->verticesOffset;
    segment = &gCurrentLevelModel->segments[segmentId];
    sp78 = (nonOpaque && gWaveBlockCount) ? waves_block_hq(segment) : 0;
    if (nonOpaque) {
        startPos = segment->numberofOpaqueBatches;
        endPos = segment->numberOfBatches;
    } else {
        startPos = 0;
        endPos = segment->numberofOpaqueBatches;
    }
    for (i = startPos; i < endPos; i++) {
        batchInfo = &segment->batches[i];
        textureFlags = RENDER_NONE;
        isInvisible = batchInfo->flags & RENDER_HIDDEN;
        if (isInvisible) {
            continue;
        }
        batchFlags = batchInfo->flags;
        renderBatch = 0;
        if (batchInfo->textureIndex == 0xFF) {
            texture = FALSE;
        } else {
            texture = gCurrentLevelModel->textures[batchInfo->textureIndex].texture;
            textureFlags = texture->flags;
        }
        batchFlags |= RENDER_FOG_ACTIVE | RENDER_Z_COMPARE;
        if (!(batchFlags & RENDER_CUTOUT) && !(batchFlags & RENDER_DECAL)) {
            batchFlags |= gAntiAliasing;
        }
        if ((!(textureFlags & RENDER_SEMI_TRANSPARENT) && !(batchFlags & RENDER_WATER)) || batchFlags & RENDER_DECAL) {
            renderBatch = TRUE;
        }
        if (nonOpaque) {
            renderBatch = (renderBatch + 1) & 1;
        }
        if (sp78 && batchFlags & RENDER_WATER) {
            renderBatch = FALSE;
        }
        if (!renderBatch) {
            continue;
        }
#ifdef TARGET_PORT
        if (!(batchFlags & RENDER_PULSING_LIGHTS) && port_track_kit_pulse()) {
            continue; // P93 item 8 (DKR_TRACK_KIT): the record before has it
        }
        if (nonOpaque && (s32) ((batchFlags & RENDER_WATER) != 0) != portWater) {
            // Graphics upgrades (port_drawtag.h PORT_DRAW_WATER): the water batches are marked for the renderer.
            portWater = (batchFlags & RENDER_WATER) != 0;
            gDPNoOpTag(gTrackDL++, PORT_DRAW_TAG | (portWater ? PORT_DRAW_WATER : 0) | PORT_DRAW_SEE_THROUGH);
        }
#endif
        numberTriangles = batchInfo->facesOffset;
        do { // Fakematch
            numberVertices = (batchInfo + 1)->verticesOffset - batchInfo->verticesOffset;
            numberTriangles = (batchInfo + 1)->facesOffset - numberTriangles;
            vertices = (s32) &segment->vertices[batchInfo->verticesOffset];
        } while (0);
        triangles = (s32) &segment->triangles[batchInfo->facesOffset];
#ifdef PORT_OCCL_COUNT
        // A batch drawn this frame (bit 1: in the opaque pass); only opaque ones without cut-outs, decals or vertex
        // alpha can hide others (bit 0).
        port_occl_batch(segmentId, i, (const void *) vertices, numberVertices, (const void *) triangles, numberTriangles,
                        (nonOpaque ? 0 : 2) |
                            (!nonOpaque && !((batchFlags | textureFlags) &
                                             (RENDER_CUTOUT | RENDER_DECAL | RENDER_SEMI_TRANSPARENT |
                                              RENDER_VTX_ALPHA | RENDER_WATER))));
#endif
        texOffset = batchInfo->texOffset << 14;
        levelHeaderIndex = (batchFlags >> 28) & 7;
        if (levelHeaderIndex != (batchInfo->verticesOffset * 0)) {
            gDPSetEnvColor(
                gTrackDL++,
                ((LevelHeader_70 *) ((u8 **) (&((LevelHeader **) gCurrentLevelHeader2)[levelHeaderIndex]))[28])->rgba.r,
                ((LevelHeader_70 *) ((u8 **) (&((LevelHeader **) gCurrentLevelHeader2)[levelHeaderIndex]))[28])->rgba.g,
                ((LevelHeader_70 *) ((u8 **) (&((LevelHeader **) gCurrentLevelHeader2)[levelHeaderIndex]))[28])->rgba.b,
                ((LevelHeader_70 *) ((u8 **) (&((LevelHeader **) gCurrentLevelHeader2)[levelHeaderIndex]))[28])
                    ->rgba.a);
        } else {
            gDPSetEnvColor(gTrackDL++, 255, 255, 255, 0);
        }
        if (batchFlags & RENDER_PULSING_LIGHTS) {
            color = gCurrentLevelHeader2->pulseLightData->outColorValue;
            gDPSetPrimColor(gTrackDL++, 0, 0, color, color, color, color);
#ifdef PICA_ALL
            if (nativeDraw && port_native_leftovers()) {
                // DKR_NATIVE_LEFTOVERS: the blinking-light batch as a record too (its own material key, bit 31).
                int capture;
                s32 id = port_nmat_key(texture, (int) ((u32) batchFlags | 0x80000000u), texOffset, &capture);
                if (capture) {
                    gForceFlags = TRUE;
                    gCurrentTextureHeader = NULL;
                    material_set_blinking_lights(&gTrackDL, texture, batchFlags, texOffset);
                    gDPNoOpTag(gTrackDL++, PORT_NMAT_TAG | id);
                }
                gDPNoOpTag(gTrackDL++, PORT_NDRAW_TAG | id);
                gTrackDL->words.w0 = OS_K0_TO_PHYSICAL(vertices);
                gTrackDL->words.w1 = OS_K0_TO_PHYSICAL(triangles);
                gTrackDL++;
                gTrackDL->words.w0 = (u32) numberVertices | ((u32) numberVertices << 8) |
                                     ((u32) (texture != NULL) << 16);
                gTrackDL->words.w1 = (u32) numberTriangles;
                gTrackDL++;
                gDPSetPrimColor(gTrackDL++, 0, 0, 255, 255, 255, 255);
                anyNative = TRUE;
                continue;
            }
#endif
            material_set_blinking_lights(&gTrackDL, texture, batchFlags, texOffset);
#ifdef TARGET_PORT
            if (nativeTrack) {
                gDPNoOpTag(gTrackDL++, PORT_TRACK_TAG);
            }
#endif
            gSPVertexDKR(gTrackDL++, OS_K0_TO_PHYSICAL(vertices), numberVertices, 0);
            gSPPolygon(gTrackDL++, OS_K0_TO_PHYSICAL(triangles), numberTriangles, TRIN_ENABLE_TEXTURE);
            gDPSetPrimColor(gTrackDL++, 0, 0, 255, 255, 255, 255);
        } else {
#ifdef PICA_ALL
            if (trackNmat) {
                // P79 L1 (DKR_TRACK_NMAT, port_drawtag.h PORT_NTRACK_TAG): the material by id; its lists only when
                // captured (with the self-check, every time as before, so the renderer can compare).
                int capture;
                s32 id = port_nmat_key(texture, batchFlags, texOffset, &capture);
                if (capture) {
                    gForceFlags = TRUE;
                    gCurrentTextureHeader = NULL;
                    material_set(&gTrackDL, texture, batchFlags, texOffset);
                    gDPNoOpTag(gTrackDL++, PORT_NMAT_TAG | id);
                } else if (trackNmat == 2) {
                    material_set(&gTrackDL, texture, batchFlags, texOffset);
                }
                gDPNoOpTag(gTrackDL++, PORT_NTRACK_TAG | id);
                gSPVertexDKR(gTrackDL++, OS_K0_TO_PHYSICAL(vertices), numberVertices, 0);
                gSPPolygon(gTrackDL++, OS_K0_TO_PHYSICAL(triangles), numberTriangles, texture != NULL);
                anyNative = TRUE;
                continue;
            }
            // With the native track (NR4, DKR_NATIVE_TRACK) the batch goes to gfx_rdp.c native_track instead, which
            // draws it from a GPU copy with the GPU's vertex maths (T1, 2026-11-14: the records left it unused).
            if (nativeDraw && !nativeTrack) {
                // Native draw (port_drawtag.h PORT_NDRAW_TAG): the material's commands once, then a record.
                int capture; s32 id = port_nmat_key(texture, batchFlags, texOffset, &capture);
                if (capture) {
                    gForceFlags = TRUE;
                    gCurrentTextureHeader = NULL;
                    material_set(&gTrackDL, texture, batchFlags, texOffset);
                    gDPNoOpTag(gTrackDL++, PORT_NMAT_TAG | id);
                }
                gDPNoOpTag(gTrackDL++, PORT_NDRAW_TAG | id);
                gTrackDL->words.w0 = OS_K0_TO_PHYSICAL(vertices);
                gTrackDL->words.w1 = OS_K0_TO_PHYSICAL(triangles);
                gTrackDL++;
                gTrackDL->words.w0 = (u32) numberVertices | ((u32) numberVertices << 8) |
                                     ((u32) (texture != NULL) << 16);
                gTrackDL->words.w1 = (u32) numberTriangles;
                gTrackDL++;
                anyNative = TRUE;
                continue;
            }
#endif
            material_set(&gTrackDL, texture, batchFlags, texOffset);
            batchFlags = TRUE;
            if (texture == NULL) {
                batchFlags = FALSE;
            }
#ifdef TARGET_PORT
            if (nativeTrack) {
                gDPNoOpTag(gTrackDL++, PORT_TRACK_TAG);
            }
#endif
            gSPVertexDKR(gTrackDL++, OS_K0_TO_PHYSICAL(vertices), numberVertices, 0);
            gSPPolygon(gTrackDL++, OS_K0_TO_PHYSICAL(triangles), numberTriangles, batchFlags);
        }
    }
#ifdef TARGET_PORT
    if (portWater) {
        gDPNoOpTag(gTrackDL++, PORT_DRAW_TAG | PORT_DRAW_SEE_THROUGH); // The water mark ends with the segment
    }
#endif
    if (anyNative) {
        // The renderer's settings are the last captured material's: the next material_set sets everything again.
        gForceFlags = TRUE;
        gCurrentTextureHeader = NULL;
    }
}

/**
 * Parse through applicable segments in the level.
 * Uses function recursion to ensure adjacent segments remain next to each other in the list.
 */
void traverse_segments_bsp_tree(s32 nodeIndex, s32 segmentIndex, s32 segmentIndex2, u8 *segmentsOrder,
                                s32 *segmentsOrderIndex) {
    BspTreeNode *curNode;
    s32 camValue;

    curNode = &gCurrentLevelModel->segmentsBspTree[nodeIndex];
    if (curNode->splitType == 0) {
        camValue = gSceneActiveCamera->trans.x_position; // Camera X
    } else if (curNode->splitType == 1) {
        camValue = gSceneActiveCamera->trans.y_position; // Camera Y
    } else {
        camValue = gSceneActiveCamera->trans.z_position; // Camera Z
    }

    if (camValue < curNode->splitValue) {
        if (curNode->leftNode != -1) {
            traverse_segments_bsp_tree(curNode->leftNode, segmentIndex, curNode->segmentIndex - 1, segmentsOrder,
                                       segmentsOrderIndex);
        } else {
            add_segment_to_order(segmentIndex, segmentsOrderIndex, segmentsOrder);
        }

        if (curNode->rightNode != -1) {
            traverse_segments_bsp_tree(curNode->rightNode, curNode->segmentIndex, segmentIndex2, segmentsOrder,
                                       segmentsOrderIndex);
        } else {
            add_segment_to_order(segmentIndex2, segmentsOrderIndex, segmentsOrder);
        }
    } else {
        if (curNode->rightNode != -1) {
            traverse_segments_bsp_tree(curNode->rightNode, curNode->segmentIndex, segmentIndex2, segmentsOrder,
                                       segmentsOrderIndex);
        } else {
            add_segment_to_order(segmentIndex2, segmentsOrderIndex, segmentsOrder);
        }

        if (curNode->leftNode != -1) {
            traverse_segments_bsp_tree(curNode->leftNode, segmentIndex, curNode->segmentIndex - 1, segmentsOrder,
                                       segmentsOrderIndex);
        } else {
            add_segment_to_order(segmentIndex, segmentsOrderIndex, segmentsOrder);
        }
    }
}

/**
 * Add this segment index to the specified segment ordering table if the segment in question is in view of the camera.
 */
void add_segment_to_order(s32 segmentIndex, s32 *segmentsOrderIndex, u8 *segmentsOrder) {
    u32 temp;
    if (segmentIndex < gCurrentLevelModel->numberOfSegments) {
        if (gSceneStartSegment != -1) {
            temp = gCurrentLevelModel->segmentsBitfields[gSceneStartSegment + (segmentIndex >> 3)];
            temp >>= segmentIndex & 7;
            temp &= 0xFF;
        } else {
            temp = 1;
        }
#ifdef TARGET_PORT
        sPortSegmentsAllowed += temp & 1; // The profiler's scene counts: allowed by the visibility table.
#endif
        if (temp & 1 && block_visible(&gCurrentLevelModel->segmentsBoundingBoxes[segmentIndex])) {
            segmentsOrder[(*segmentsOrderIndex)++] = segmentIndex;
        }
    }
}

/**
 * Checks if the active camera is currently inside this segment.
 * Has a small inner margin where it doesn't consider the camera inside.
 * Goes unused.
 */
UNUSED s32 check_if_inside_segment(Object *obj, s32 segmentIndex) {
    LevelModelSegmentBoundingBox *bb;
    s32 x, y, z;
    if (segmentIndex >= gCurrentLevelModel->numberOfSegments) {
        return FALSE;
    }
    bb = &gCurrentLevelModel->segmentsBoundingBoxes[segmentIndex];
    x = obj->trans.x_position;
    y = obj->trans.y_position;
    z = obj->trans.z_position;
    if ((x < (bb->x2 + 25)) && ((bb->x1 - 25) < x) && (z < (bb->z2 + 25)) && ((bb->z1 - 25) < z) &&
        (y < (bb->y2 + 25)) && ((bb->y1 - 25) < y)) {
        return TRUE;
    }

    return FALSE;
}

/**
 * Iterates through every existing segment to see which one the active camera is inside.
 * Uses mainly a two dimensional axis check here, instead of the function above.
 * Returns the segment currently inside.
 * Official Name: trackGetBlock
 */
s32 get_level_segment_index_from_position(f32 xPos, f32 yPos, f32 zPos) {
    LevelModelSegmentBoundingBox *bb;
    s32 i;
    s32 z = zPos;
    s32 x = xPos;
    s32 y = yPos;
    s32 minVal;
    s32 result;
    s32 heightDiff;

    if (gCurrentLevelModel == NULL) {
        return -1;
    }

    minVal = 1000000;
    result = -1;

    for (i = 0; i < gCurrentLevelModel->numberOfSegments; i++) {
        bb = &gCurrentLevelModel->segmentsBoundingBoxes[i];
        if (x < bb->x2 && bb->x1 < x && z < bb->z2 && bb->z1 < z) {
            heightDiff = (bb->y2 + bb->y1) >> 1; // Couldn't get / 2 to match, but >> 1 does.
            heightDiff = y - heightDiff;
            if (heightDiff < 0) {
                heightDiff = -heightDiff;
            }
            if (heightDiff < minVal) {
                minVal = heightDiff;
                result = i;
            }
        }
    }

    return result;
}

/**
 * Iterates through every existing segment to see which one the active camera is inside.
 * Uses mainly a two dimensional axis check here, instead of the function above.
 * Increments a counter based on if it's got a camera inside.
 * Because there's a tiny margin, multiple segments can be considered populated,
 * meaning that sometimes it will 2 instead of 1.
 */
s32 get_inside_segment_count_xz(s32 x, s32 z, s32 *arg2) {
    s32 i;
    s32 cnt = 0;
    LevelModelSegmentBoundingBox *bb;
    for (i = 0; i < gCurrentLevelModel->numberOfSegments; i++) {
        bb = gCurrentLevelModel->segmentsBoundingBoxes + i;
        if (x < bb->x2 + 4 && bb->x1 - 4 < x && z < bb->z2 + 4 && bb->z1 - 4 < z) {
            *arg2 = i;
            cnt++;
            arg2++;
        }
    }
    return cnt;
}

/**
 * Carbon copy of the above function, but takes into account the Y axis, too.
 * Official name: trackGetCubeBlockList
 */
s32 get_inside_segment_count_xyz(s32 *arg0, s16 xPos1, s16 yPos1, s16 zPos1, s16 xPos2, s16 yPos2, s16 zPos2) {
    s32 cnt;
    s32 i;
    LevelModelSegmentBoundingBox *bb;

    xPos1 -= 4;
    yPos1 -= 4;
    zPos1 -= 4;
    xPos2 += 4;
    yPos2 += 4;
    zPos2 += 4;

    i = 0;
    cnt = 0;

    while (i < gCurrentLevelModel->numberOfSegments) {
        bb = &gCurrentLevelModel->segmentsBoundingBoxes[i];
        if ((bb->x2 >= xPos1) && (xPos2 >= bb->x1) && (bb->z2 >= zPos1) && (zPos2 >= bb->z1) && (bb->y2 >= yPos1) &&
            (yPos2 >= bb->y1)) {
            cnt++;
            *arg0++ = i;
        }
        i++;
    }
    return cnt;
}

/**
 * Returns this block data.
 */
LevelModelSegment *block_get(s32 segmentID) {
    if (segmentID < 0 || gCurrentLevelModel->numberOfSegments < segmentID) {
        return NULL;
    }

    return &gCurrentLevelModel->segments[segmentID];
}

/**
 * Returns the bounding box data of this block.
 * Official name: trackBlockDim
 */
LevelModelSegmentBoundingBox *block_boundbox(s32 segmentID) {
    if (segmentID < 0 || gCurrentLevelModel->numberOfSegments < segmentID) {
        return NULL;
    }

    return &gCurrentLevelModel->segmentsBoundingBoxes[segmentID];
}

void func_8002A31C(void) {
    f32 ox1;
    f32 oy1;
    f32 oz1;
    f32 ox2;
    f32 oy2;
    f32 oz2;
    f32 ox3;
    f32 oy3;
    f32 oz3;
    MtxF *cameraMatrix;
    f32 inverseMagnitude;
    f32 x;
    f32 y;
    f32 z;
    s32 i;
    f32 w;

    cameraMatrix = get_projection_matrix_f32();
    for (i = 0; i < ARRAY_COUNT(D_8011D0F8);) {
        x = D_800DC8AC[i][0].x;
        y = D_800DC8AC[i][0].y;
        z = D_800DC8AC[i][0].z;
        ox1 = x;
        oy1 = y;
        oz1 = z;
        mtxf_transform_point(*cameraMatrix, x, y, z, &ox1, &oy1, &oz1);
        x = D_800DC8AC[i][1].x;
        y = D_800DC8AC[i][1].y;
        z = D_800DC8AC[i][1].z;
        ox2 = x;
        oy2 = y;
        oz2 = z;
        mtxf_transform_point(*cameraMatrix, x, y, z, &ox2, &oy2, &oz2);
        x = D_800DC8AC[i][2].x;
        y = D_800DC8AC[i][2].y;
        z = D_800DC8AC[i][2].z;
        ox3 = x;
        oy3 = y;
        oz3 = z;
        mtxf_transform_point(*cameraMatrix, x, y, z, &ox3, &oy3, &oz3);
        x = ((oz2 - oz3) * oy1) + (oy2 * (oz3 - oz1)) + (oy3 * (oz1 - oz2));
        y = ((ox2 - ox3) * oz1) + (oz2 * (ox3 - ox1)) + (oz3 * (ox1 - ox2));
        z = ((oy2 - oy3) * ox1) + (ox2 * (oy3 - oy1)) + (ox3 * (oy1 - oy2));
        inverseMagnitude = (1.0 / sqrtf((x * x) + (y * y) + (z * z)));
        if (inverseMagnitude > 0.0) {
            x *= inverseMagnitude;
            y *= inverseMagnitude;
            z *= inverseMagnitude;
        }
        w = -((ox1 * x) + (oy1 * y) + (oz1 * z));
        D_8011D0F8[i].x = x;
        D_8011D0F8[i].y = y;
        D_8011D0F8[i].z = z;
        D_8011D0F8[i].w = w;
        i++;
    }
}

/**
 * Takes a normalised (0-1) face direction of the active camera, then adds together a magnitude
 * to a total figure to determine whether or not a segment should be visible.
 * There's a large unused portion at the bottom writing to two vars, that are never later read.
 */
s32 block_visible(LevelModelSegmentBoundingBox *bb) {
    UNUSED u8 unknown[0x28];
    s64 sp48;
    s32 i, j;
    s32 isVisible;
    f32 dirX, dirY, dirZ, dirW;
    f32 x, y, z;

#ifdef TARGET_PORT
    // v27: the same sums with 32-bit conversions. The original keeps the running sum in an s64, so every step is a
    // float to 64-bit integer conversion and back: library calls on the 3DS (no VFP instruction), 4 each for up to
    // 24 corners of every segment box, every frame (3.4% of the game thread on PC). A float inside the s32 range
    // truncates to the same integer either way, and an integer converts to the same float whatever its type, so
    // the answer is the same; outside that range the original's s64 steps are kept. DKR_BOX_S64=1 is the old code.
    if (!plat_switch("DKR_BOX_S64", 0)) {
#define BOX_TRUNC(f) (((f) > -2147483648.0f && (f) < 2147483648.0f) ? (s64) (s32) (f) : (s64) (f))
#define BOX_FLOAT(l) (((l) >= -2147483647LL - 1 && (l) <= 2147483647LL) ? (f32) (s32) (l) : (f32) (l))
        for (j = 0; j < 3; j++) {
            dirX = D_8011D0F8[j].x;
            dirY = D_8011D0F8[j].y;
            dirZ = D_8011D0F8[j].z;
            dirW = D_8011D0F8[j].w;
            {
                // Each step (multiply, add, truncate) never lowers the result when one of its terms grows, so some
                // corner passes exactly when the corner with the larger term on each axis does: one corner a plane
                // instead of up to eight. Anything not a number takes the eight corners, as the original.
                f32 ax = bb->x2 * dirX, bx = bb->x1 * dirX, ay = bb->y2 * dirY, by = bb->y1 * dirY;
                f32 az = bb->z2 * dirZ, bz = bb->z1 * dirZ;
                if (ax == ax && bx == bx && ay == ay && by == by && az == az && bz == bz && dirW == dirW) {
                    f32 f = ax > bx ? ax : bx;
                    sp48 = BOX_TRUNC(f);
                    f = BOX_FLOAT(sp48) + (ay > by ? ay : by);
                    sp48 = BOX_TRUNC(f);
                    f = BOX_FLOAT(sp48) + (az > bz ? az : bz);
                    sp48 = BOX_TRUNC(f);
                    f = BOX_FLOAT(sp48) + dirW;
                    sp48 = BOX_TRUNC(f);
                    if (sp48 > 0) {
                        continue;
                    }
                    return FALSE;
                }
            }
            for (i = 0, isVisible = FALSE; i < 8 && !isVisible; i++) {
                f32 f = ((i & 1) ? bb->x1 : bb->x2) * dirX;
                sp48 = BOX_TRUNC(f);
                f = BOX_FLOAT(sp48) + ((i & 2) ? bb->y1 : bb->y2) * dirY;
                sp48 = BOX_TRUNC(f);
                f = BOX_FLOAT(sp48) + ((i & 4) ? bb->z1 : bb->z2) * dirZ;
                sp48 = BOX_TRUNC(f);
                f = BOX_FLOAT(sp48) + dirW;
                sp48 = BOX_TRUNC(f);
                if (sp48 > 0) {
                    isVisible = TRUE;
                }
            }
            if (i == 8 && !isVisible) {
                return FALSE;
            }
        }
#undef BOX_TRUNC
#undef BOX_FLOAT
        goto visible;
    }
#endif
    for (j = 0; j < 3; j++) {
        dirX = D_8011D0F8[j].x;
        dirY = D_8011D0F8[j].y;
        dirZ = D_8011D0F8[j].z;
        dirW = D_8011D0F8[j].w;

        for (i = 0, isVisible = FALSE; i < 8 && !isVisible; i++) {
            if (i & 1) {
                sp48 = bb->x1 * dirX;
            } else {
                sp48 = bb->x2 * dirX;
            }
            if (i & 2) {
                sp48 += bb->y1 * dirY;
            } else {
                sp48 += bb->y2 * dirY;
            }
            if (i & 4) {
                sp48 += bb->z1 * dirZ;
            } else {
                sp48 += bb->z2 * dirZ;
            }
            sp48 += dirW;
            if (sp48 > 0) {
                isVisible = TRUE;
            }
        }
        if (i == 8 && !isVisible) {
            return FALSE;
        }
    }
#ifdef TARGET_PORT
visible:
#endif
    // From here until the "return TRUE" goes completely unused, functionally.
    x = (bb->x2 + bb->x1) >> 1;
    y = (bb->y2 + bb->y1) >> 1;
    z = (bb->z2 + bb->z1) >> 1;
    gCurrBBoxDistanceToCamera = get_distance_to_active_camera(x, y, z);
    if (gCurrBBoxDistanceToCamera < 1000.0) {
        gIsNearCurrBBox = TRUE;
    } else {
        gIsNearCurrBBox = FALSE;
    }
    return TRUE;
}

/**
 * Get the draw distance of the object, then compare it to the active camera position.
 * At the edge of its view distance, it will set its alpha based on distance, giving it a fade in or out effect.
 * Objects in range return true, objects out of range return false.
 */
s32 check_if_in_draw_range(Object *obj) {
    f32 w;
    f32 y;
    f32 fadeDist;
    f32 z;
    f32 x;
    s32 viewDistance;
    s32 alpha;
    s32 i;
    Object_AnimatedObject *animatedObj;
    f32 accum;
    s32 temp2;
    f32 dist;
    Object_Racer *racer;

    if (!(obj->trans.flags & OBJ_FLAGS_PARTICLE)) {
        alpha = 255;
        viewDistance = obj->header->drawDistance;
        if (obj->header->drawDistance) {
            if (gScenePlayerViewports == 3) {
                viewDistance *= 0.5;
            }

            dist = get_distance_to_active_camera(obj->trans.x_position, obj->trans.y_position, obj->trans.z_position);

            if (viewDistance < dist) {
                return FALSE;
            }

            fadeDist = viewDistance * 0.8;
            if (fadeDist < dist) {
                temp2 = viewDistance - fadeDist;
                if (temp2 > 0) {
                    fadeDist = dist - fadeDist;
                    alpha = ((f32) (1.0 - ((fadeDist) / temp2)) * 255.0);
                }
                if (alpha == 0) {
                    alpha = 1;
                }
            }
        }
        switch (obj->behaviorId) {
            case BHV_RACER:
                racer = obj->racer;
                obj->opacity = ((racer->transparency + 1) * alpha) >> 8;
                break;
            case BHV_TIMETRIAL_GHOST: // Ghost Object?
                racer = obj->racer;
                obj->opacity = racer->transparency;
                break;
            case BHV_ANIMATED_OBJECT: // Cutscene object?
            case BHV_CAMERA_ANIMATION:
            case BHV_CAR_ANIMATION:
            case BHV_CHARACTER_SELECT:
            case BHV_VEHICLE_ANIMATION: // Title screen actor
            case BHV_HIT_TESTER:        // hittester
            case BHV_HIT_TESTER_2:      // animated objects?
            case BHV_ANIMATED_OBJECT_2: // space ships
                animatedObj = obj->animatedObject;
                obj->opacity = animatedObj->unk42;
                break;
            case BHV_PARK_WARDEN:
            case BHV_GOLDEN_BALLOON:
            case BHV_PARK_WARDEN_2: // GBParkwarden
                break;
            default:
                obj->opacity = alpha;
                break;
        }
        for (i = 0; i < 3; i++) {
            x = D_8011D0F8[i].x;
            z = D_8011D0F8[i].z;
            w = D_8011D0F8[i].w;
            y = D_8011D0F8[i].y;
            accum = (x * obj->trans.x_position) + (y * obj->trans.y_position) + (z * obj->trans.z_position) + w +
                    obj->unk34;
            if (accum < 0.0f) {
                return FALSE;
            }
        }
    }
    return TRUE;
}

UNUSED void func_8002AC00(s32 arg0, s32 arg1, s32 arg2) {
    s32 index;
    s32 index2;
    u8 temp;

    if (arg0 < gCurrentLevelModel->numberOfSegments && arg1 < gCurrentLevelModel->numberOfSegments) {
        index = gCurrentLevelModel->segments[arg0].unk28;
        index2 = arg1 >> 3;
        temp = 1 << (arg1 & 7);
        if (arg2 != 0) {
            (&gCurrentLevelModel->segmentsBitfields[index])[index2] |= temp;
        } else {
            (&gCurrentLevelModel->segmentsBitfields[index])[index2] &= ~temp;
        }
    }
}

/**
 * Writes back the track collision data pointers.
 */
UNUSED void get_collision_candidate_data(s32 *numCollsionCandidates, s32 **collisionCandidates,
                                         s8 **collisionSurfaces) {
    *numCollsionCandidates = gNumCollisionCandidates;
    *collisionCandidates = gCollisionCandidates;
    *collisionSurfaces = gCollisionSurfaces;
}

/**
 * Change the collision response method.
 * For instance, can choose to ignore wall response.
 */
void set_collision_mode(s32 mode) {
    gCollisionMode = mode;
}

/**
 * Returns the surface normals of the current collision point.
 */
s32 get_collision_normal(f32 *outX, f32 *outY, f32 *outZ) {
    *outX = gCollisionNormalX;
    *outY = gCollisionNormalY;
    *outZ = gCollisionNormalZ;
    return gHitWall;
}

/**
 * Iterates through active waves on the track, then saves its rotation vector and height if found.
 * Returns zero if no waves are found, or if too high up.
 * Two types exist: calm, which have no means of displacement, and wavy, which do.
 */
s32 get_wave_properties(f32 yPos, f32 *waterHeight, Vec3f *rotation) {
    s32 var_a0;
    WaterProperties **wave;
    s32 i;
    s32 index;
    s32 len;
    f32 height;

    len = D_8011D308;
    if (rotation != NULL) {
        rotation->f[0] = 0.0f;
        rotation->f[2] = 0.0f;
        rotation->f[1] = 1.0f;
    }
    wave = gTrackWaves;
    for (var_a0 = i = 0; i < len; i++) {
        if (wave[i]->type == SURFACE_WATER_CALM || wave[i]->type == SURFACE_WATER_WAVY) {
            var_a0++;
        }
    }
    if (var_a0 == 0) {
        return SURFACE_DEFAULT;
    }
    wave = gTrackWaves;
    index = -1;
    for (i = 0; i < len; i++) {
        height = wave[i]->waveHeight;
        if (wave[i]->type == SURFACE_WATER_CALM || wave[i]->type == SURFACE_WATER_WAVY) {
            if (yPos < height + 25.0 && (wave[i]->rot.y > 0.5 || var_a0 == 1)) {
                index = i;
            }
        } else if (index >= 0 && var_a0 >= 2 && yPos < height - 20.0) {
            index = -1;
        }
    }
    if (index < 0) {
        return SURFACE_DEFAULT;
    }
    *waterHeight = gTrackWaves[index]->waveHeight;
    if (rotation != NULL) {
        rotation->f[0] = gTrackWaves[index]->rot.x;
        rotation->f[1] = gTrackWaves[index]->rot.y;
        rotation->f[2] = gTrackWaves[index]->rot.z;
    }
    return gTrackWaves[index]->type;
}

/**
 * Finds the waves in the current level segment, sorts them by height, outputs the sorted list into
 * waterProps and returns the number of waves.
 */
s32 get_level_segment_waves(s32 levelSegmentIndex, f32 xIn, f32 zIn, WaterProperties ***waterProps) {
    LevelModelSegmentBoundingBox *currentBoundingBox;
    Triangle *tri;
    Vertex *vert;
    s16 temp_a2;
    s32 currentVerticesOffset;
    LevelModelSegment *currentSegment;
    s32 j;
    s32 segmentCount;
    s16 vert1X;
    s16 vert1Z;
    s16 vert2X;
    s16 vert2Z;
    s16 vert3X;
    s16 vert3Z;
    s32 nextFaceOffset;
    s16 var_a1;
    s32 currentFaceOffset;
    s32 faceNum;
    s16 var_s1;
    s16 var_t0;
    s16 var_t1;
    s32 XInInt;
    s32 ZInInt;
    s32 side1;
    s32 side2;
    s32 side3;
    s32 segmentsInside[8];
    s32 yOutCount;
    s32 batchNum;
    s32 i;
    s32 stopSorting;
    f32 A, B, C, D;
    s32 temp;
    s32 surfaceType;
    s32 unused_bool;
    s32 pad;
    WaterProperties *wave;
    WaterProperties **waves;

    unused_bool = FALSE;
    D_8011D308 = 0;
    *waterProps = NULL;
    XInInt = xIn;
    ZInInt = zIn;
    segmentCount = get_inside_segment_count_xz(XInInt, ZInInt, segmentsInside);
    if (segmentCount == 0 || segmentCount >= 8) {
        return 0;
    }

    yOutCount = 0;
    for (i = 0; i < segmentCount; i++) {
        currentSegment = &gCurrentLevelModel->segments[segmentsInside[i]];
        currentBoundingBox = &gCurrentLevelModel->segmentsBoundingBoxes[segmentsInside[i]];

        var_a1 = 1;
        var_s1 = 0;

        temp_a2 = ((currentBoundingBox->x2 - currentBoundingBox->x1) >> 3) + 1;
        var_t0 = temp_a2 + currentBoundingBox->x1;
        var_t1 = currentBoundingBox->x1;

        for (j = 0; j < 8; j++) {
            if (var_t0 >= XInInt && XInInt >= var_t1) {
                var_s1 |= var_a1;
            }
            var_t0 += temp_a2;
            var_t1 += temp_a2;
            var_a1 <<= 1;
        }

        temp_a2 = ((currentBoundingBox->z2 - currentBoundingBox->z1) >> 3) + 1;
        var_t0 = temp_a2 + currentBoundingBox->z1;
        var_t1 = currentBoundingBox->z1;

        for (j = 0; j < 8; j++) {
            if (var_t0 >= ZInInt && ZInInt >= var_t1) {
                var_s1 |= var_a1;
            }
            var_t0 += temp_a2;
            var_t1 += temp_a2;
            var_a1 <<= 1;
        }

#ifdef TARGET_PORT
        const u64 *portCells = port_cells_segment_maps(gCurrentLevelModel, currentSegment);
        u64 portNeed = port_cells_all(var_s1);
#endif
        for (batchNum = 0; batchNum < currentSegment->numberOfBatches; batchNum++) {
            surfaceType = gCurrentLevelModel->textures[currentSegment->batches[batchNum].textureIndex].surfaceType;
            currentFaceOffset = currentSegment->batches[batchNum].facesOffset;
            currentVerticesOffset = currentSegment->batches[batchNum].verticesOffset;
            nextFaceOffset = currentSegment->batches[batchNum + 1].facesOffset;
            if ((surfaceType != SURFACE_WATER_CALM && surfaceType != SURFACE_WATER_UNK_F) &&
                (currentSegment->batches[batchNum].flags & (RENDER_HIDDEN | RENDER_NO_COLLISION))) {
                currentFaceOffset = nextFaceOffset;
            }
#ifdef TARGET_PORT
            if (PORT_CELLS_SKIP(portCells, batchNum, portNeed)) {
                currentFaceOffset = nextFaceOffset;
            }
#endif
            for (faceNum = currentFaceOffset; faceNum < nextFaceOffset; faceNum++) {
                if (var_s1 == (currentSegment->unk10[faceNum] & var_s1)) {
                    tri = &currentSegment->triangles[faceNum];
                    vert = &currentSegment->vertices[tri->verticesArray[1] + currentVerticesOffset];
                    vert1X = vert->x;
                    vert1Z = vert->z;
                    vert = &currentSegment->vertices[tri->verticesArray[2] + currentVerticesOffset];
                    vert2X = vert->x;
                    vert2Z = vert->z;
                    vert = &currentSegment->vertices[tri->verticesArray[3] + currentVerticesOffset];
                    vert3X = vert->x;
                    vert3Z = vert->z;
                    side1 = (((XInInt - vert2X) * (vert3Z - vert2Z)) - ((vert3X - vert2X) * (ZInInt - vert2Z))) >= 0;
                    side2 = (((XInInt - vert1X) * (vert2Z - vert1Z)) - ((vert2X - vert1X) * (ZInInt - vert1Z))) >= 0;
                    side3 = (((XInInt - vert1X) * (vert3Z - vert1Z)) - ((vert3X - vert1X) * (ZInInt - vert1Z))) >= 0;
                    if (side1 == side2 && side2 != side3) {
                        temp = currentSegment->collisionFacets[faceNum].basePlaneIndex;
                        A = currentSegment->collisionPlanes[(temp * 4) + 0];
                        B = currentSegment->collisionPlanes[(temp * 4) + 1];
                        C = currentSegment->collisionPlanes[(temp * 4) + 2];
                        D = currentSegment->collisionPlanes[(temp * 4) + 3];
                        if (B != 0.0) {
                            D_8011D128[yOutCount].type = surfaceType;
                            D_8011D128[yOutCount].waveHeight = -((((A * xIn) + (C * zIn)) + D) / B);
                            D_8011D128[yOutCount].rot.x = A;
                            D_8011D128[yOutCount].rot.y = B;
                            D_8011D128[yOutCount].rot.z = C;
                            yOutCount++;
                            if (yOutCount >= 20) {
                                batchNum = currentSegment->numberOfBatches;
                                faceNum = nextFaceOffset;
                                i = segmentCount;
                            } else if (unused_bool) {
                                // Fake to set to this to basically any variable in currentSegment as a break for
                                // optimization. This code should never run.
                                currentSegment->numberOfBatches = 1;
                            }
                        }
                    }
                }
            }
        }
    }

    if (levelSegmentIndex >= 0 && levelSegmentIndex < gCurrentLevelModel->numberOfSegments) {
        currentSegment = &gCurrentLevelModel->segments[levelSegmentIndex];
        D_8011D128[yOutCount].type = SURFACE_WATER_WAVY;
        if (currentSegment->hasWaves && gWaveBlockCount != 0) {
            wave = yOutCount + D_8011D128; // fake?
            D_8011D128[yOutCount].waveHeight = func_800BB2F4(levelSegmentIndex, xIn, zIn, &wave->rot);
        } else {
            D_8011D128[yOutCount].waveHeight = currentSegment->unk38;
            D_8011D128[yOutCount].rot.x = 0.0f;
            D_8011D128[yOutCount].rot.y = 1.0f;
            D_8011D128[yOutCount].rot.z = 0.0f;
        }
        yOutCount++;
    }

    waves = gTrackWaves;
    wave = D_8011D128;

    // clang-format off
    for (j = 0; j < yOutCount; j++) { waves[j] = &wave[j]; }
    // clang-format on

    do {
        stopSorting = TRUE;

        for (j = 0; j < (yOutCount - 1); j++) {
            if (waves[j]->waveHeight < waves[j + 1]->waveHeight) {
                stopSorting = FALSE;
                wave = waves[j];
                waves[j] = waves[j + 1];
                waves[j + 1] = wave;
            }
        }

    } while (!stopSorting);

    *waterProps = gTrackWaves;
    D_8011D308 = yOutCount;

    return yOutCount;
}

s32 func_8002B9BC(Object *obj, f32 *arg1, Vec3f *arg2, s32 arg3) {
    LevelModelSegment *seg;

    if (arg2 != NULL) {
        arg2->x = 0.0f;
        arg2->z = 0.0f;
        arg2->y = 1.0f;
    }
    if ((obj->segmentID < 0) || (obj->segmentID >= gCurrentLevelModel->numberOfSegments)) {
        return FALSE;
    }
    seg = &gCurrentLevelModel->segments[obj->segmentID];
    if ((seg->hasWaves != 0) && (gWaveBlockCount != 0) && (arg3 == 1)) {
        *arg1 = func_800BB2F4(obj->segmentID, obj->trans.x_position, obj->trans.z_position, arg2);
        return TRUE;
    } else {
        *arg1 = seg->unk38;
        return TRUE;
    }
}

/**
 * Searches for intersecting surfaces, then returns the Y values of all the intersecting points, in order.
 * There is no limit for surfaces returned, so not feeding a large enough yOut array could cause problems.
 */
s32 collision_get_y(s32 levelSegmentIndex, f32 xIn, f32 zIn, f32 *yOut) {
    LevelModelSegment *currentSegment;
    LevelModelSegmentBoundingBox *currentBoundingBox;
    Triangle *tri;
    Vertex *vert;
    f32 temp_f2_2;
    s16 vert2X;
    s16 vert2Z;
    s16 temp_a2;
    s16 vert3X;
    s16 vert3Z;
    s32 currentVerticesOffset;
    s16 nextFaceOffset;
    s16 vert1X;
    s16 currentFaceOffset;
    s16 vert1Z;
    s16 var_a1;
    s32 faceNum;
    s16 var_s1;
    s16 var_t0;
    s16 var_t1;
    s32 XInInt;
    s32 ZInInt;
    s32 temp_ra_1;
    s32 temp_ra_2;
    s32 temp_ra_3;
    s32 yOutCount;
    s32 batchNum;
    s32 i;
    s32 var_v0;
    s32 stopSorting;
    TriangleBatchInfo *currentBatch;
    f32 *temp_v1_4;
    Vec4f tempVec4f;
    u16 temp;

    if (levelSegmentIndex < 0 || levelSegmentIndex >= gCurrentLevelModel->numberOfSegments) {
        return 0;
    }

    vert = NULL; // fake?

    currentSegment = &gCurrentLevelModel->segments[levelSegmentIndex];
    currentBoundingBox = &gCurrentLevelModel->segmentsBoundingBoxes[levelSegmentIndex];
    var_a1 = 1;
    var_s1 = 0;
    XInInt = xIn;
    ZInInt = zIn;

    temp_a2 = ((currentBoundingBox->x2 - currentBoundingBox->x1) >> 3) + 1;
    var_t0 = temp_a2 + currentBoundingBox->x1;
    var_t1 = currentBoundingBox->x1;
    for (i = 0; i < 8; i++) {
        if (var_t0 >= XInInt && XInInt >= var_t1) {
            var_s1 |= var_a1;
        }
        var_t0 += temp_a2;
        var_t1 += temp_a2;
        var_a1 *= 2;
    }

    // Same as above, but for Z
    temp_a2 = ((currentBoundingBox->z2 - currentBoundingBox->z1) >> 3) + 1;
    var_t0 = temp_a2 + currentBoundingBox->z1;
    var_t1 = currentBoundingBox->z1;
    for (i = 0; i < 8; i++) {
        if (var_t0 >= ZInInt && ZInInt >= var_t1) {
            var_s1 |= var_a1;
        }
        var_t0 += temp_a2;
        var_t1 += temp_a2;
        var_a1 *= 2;
    }

    yOutCount = 0;
#ifdef TARGET_PORT
    const u64 *portCells = port_cells_segment_maps(gCurrentLevelModel, currentSegment);
    u64 portNeed = port_cells_all(var_s1);
#endif
    for (batchNum = 0; batchNum < currentSegment->numberOfBatches; batchNum++) {
        do {
        } while (0); // fakematch
        currentFaceOffset = currentSegment->batches[batchNum].facesOffset;
        nextFaceOffset = currentSegment->batches[batchNum + 1].facesOffset;
        currentVerticesOffset = currentSegment->batches[batchNum].verticesOffset;
#ifdef TARGET_PORT
        if (PORT_CELLS_SKIP(portCells, batchNum, portNeed)) {
            continue;
        }
#endif
        for (faceNum = currentFaceOffset; faceNum < nextFaceOffset; faceNum++) {
            if (var_s1 == (currentSegment->unk10[faceNum] & var_s1)) {
                tri = &currentSegment->triangles[faceNum];

                vert = &currentSegment->vertices[tri->verticesArray[1] + currentVerticesOffset];
                vert1X = vert->x;
                vert1Z = vert->z;

                vert = &currentSegment->vertices[tri->verticesArray[2] + currentVerticesOffset];
                vert2X = vert->x;
                vert2Z = vert->z;

                vert = &currentSegment->vertices[tri->verticesArray[3] + currentVerticesOffset];
                vert3X = vert->x;
                vert3Z = vert->z;

                temp_ra_1 = (((XInInt - vert2X) * (vert3Z - vert2Z)) - ((vert3X - vert2X) * (ZInInt - vert2Z))) >= 0;
                temp_ra_2 = (((XInInt - vert1X) * (vert2Z - vert1Z)) - ((vert2X - vert1X) * (ZInInt - vert1Z))) >= 0;
                temp_ra_3 = (((XInInt - vert1X) * (vert3Z - vert1Z)) - ((vert3X - vert1X) * (ZInInt - vert1Z))) >= 0;
                var_v0 = faceNum; // fake?
                if (temp_ra_1 == temp_ra_2 && temp_ra_2 != temp_ra_3) {
                    temp = currentSegment->collisionFacets[faceNum].basePlaneIndex;
                    tempVec4f.x = currentSegment->collisionPlanes[4 * temp + 0];
                    tempVec4f.y = currentSegment->collisionPlanes[4 * temp + 1];
                    tempVec4f.z = currentSegment->collisionPlanes[4 * temp + 2];
                    tempVec4f.w = currentSegment->collisionPlanes[4 * temp + 3];
                    if (tempVec4f.y != 0.0) {
                        yOut[yOutCount] = -(((tempVec4f.x * xIn) + (tempVec4f.z * zIn) + tempVec4f.w) / tempVec4f.y);
                        yOutCount++;
                    }
                }
            }
        }
    }

    do {
        stopSorting = TRUE;
        for (var_v0 = 0; var_v0 < yOutCount - 1; var_v0++) {
            if (yOut[var_v0] > yOut[var_v0 + 1]) {
                stopSorting = FALSE;
                temp_f2_2 = yOut[var_v0];
                yOut[var_v0] = yOut[var_v0 + 1];
                yOut[var_v0 + 1] = temp_f2_2;
            }
        }
    } while (!stopSorting);

    return yOutCount;
}

// Loads a level track from the index in the models table.
void generate_track(s32 modelId) {
    s32 i, j, k;
    s32 temp_s4;
    s32 temp;
    s32 mdl;

    set_texture_colour_tag(COLOUR_TAG_GREEN);
    gTrackModelHeap = mempool_alloc_safe(LEVEL_MODEL_MAX_SIZE, COLOUR_TAG_YELLOW);
    gCurrentLevelModel = gTrackModelHeap;
    gCollisionCandidates = mempool_alloc_safe(MAX_COLLISION_CANDIDATES * 4, COLOUR_TAG_YELLOW);
    gCollisionSurfaces = mempool_alloc_safe(MAX_COLLISION_CANDIDATES, COLOUR_TAG_YELLOW);
    gNumCollisionCandidates = 0;
    gLevelModelTable = (s32 *) asset_table_load(ASSET_LEVEL_MODELS_TABLE);

    for (i = 0; gLevelModelTable[i] != -1; i++) {}
    i--;
    if (modelId >= i) {
        modelId = 0;
    }

    mdl = gLevelModelTable[modelId];
    temp_s4 = gLevelModelTable[modelId + 1] - mdl;

    temp = (s32) gCurrentLevelModel;
    temp += (LEVEL_MODEL_MAX_SIZE - temp_s4);
    temp -= ((s32) temp % 16); // Align to 16-byte boundary.

    asset_load(ASSET_LEVEL_MODELS, temp, mdl, temp_s4);
    gzip_inflate((u8 *) temp, (u8 *) gCurrentLevelModel);
#ifdef TARGET_PORT
    port_swap_level_model(gCurrentLevelModel);
#endif
    mempool_free(gLevelModelTable); // Done with the level models table, so free it.

    mdl = (s32) gCurrentLevelModel;

    LOCAL_OFFSET_TO_RAM_ADDRESS(TextureInfo *, gCurrentLevelModel->textures);
    LOCAL_OFFSET_TO_RAM_ADDRESS(LevelModelSegment *, gCurrentLevelModel->segments);
    LOCAL_OFFSET_TO_RAM_ADDRESS(LevelModelSegmentBoundingBox *, gCurrentLevelModel->segmentsBoundingBoxes);
    LOCAL_OFFSET_TO_RAM_ADDRESS(u8 *, gCurrentLevelModel->unkC);
    LOCAL_OFFSET_TO_RAM_ADDRESS(u8 *, gCurrentLevelModel->segmentsBitfields);
    LOCAL_OFFSET_TO_RAM_ADDRESS(BspTreeNode *, gCurrentLevelModel->segmentsBspTree);

    for (k = 0; k < gCurrentLevelModel->numberOfSegments; k++) {
        LOCAL_OFFSET_TO_RAM_ADDRESS(Vertex *, gCurrentLevelModel->segments[k].vertices);
        LOCAL_OFFSET_TO_RAM_ADDRESS(Triangle *, gCurrentLevelModel->segments[k].triangles);
        LOCAL_OFFSET_TO_RAM_ADDRESS(TriangleBatchInfo *, gCurrentLevelModel->segments[k].batches);
        LOCAL_OFFSET_TO_RAM_ADDRESS(CollisionFacetPlanes *, gCurrentLevelModel->segments[k].collisionFacets);
    }
    for (k = 0; k < gCurrentLevelModel->numberOfTextures; k++) {
        gCurrentLevelModel->textures[k].texture =
            load_texture(((s32) gCurrentLevelModel->textures[k].texture) | 0x8000);
    }
    j = (s32) gCurrentLevelModel + gCurrentLevelModel->modelSize;
    for (k = 0; k < gCurrentLevelModel->numberOfSegments; k++) {
        gCurrentLevelModel->segments[k].unk10 = (s16 *) j;
        j = (s32) align16(((u8 *) (gCurrentLevelModel->segments[k].numberOfTriangles * 2)) + j);
        gCurrentLevelModel->segments[k].collisionPlanes = (f32 *) j;
        j = (s32) & ((u8 *) j)[track_init_collision(&gCurrentLevelModel->segments[k])];
        func_8002C954(&gCurrentLevelModel->segments[k], &gCurrentLevelModel->segmentsBoundingBoxes[k], k);
        gCurrentLevelModel->segments[k].unk30 = 0;
        gCurrentLevelModel->segments[k].unk34 = (s16 *) j;
        func_8002C71C(&gCurrentLevelModel->segments[k]);
        j = (s32) align16(((u8 *) (gCurrentLevelModel->segments[k].unk32 * 2)) + j);
    }
#ifdef TARGET_PORT
    port_cells_build(gCurrentLevelModel);
#endif
    temp_s4 = j - (s32) gCurrentLevelModel;
    if (temp_s4 > LEVEL_MODEL_MAX_SIZE) {
        rmonPrintf("ERROR!! TrackMem overflow .. %d\n", temp_s4);
    }
#ifdef TARGET_PORT
    // P88: a track heap that overflowed a smaller pool to the C heap (DKR_POOL_KB) is kept whole: it can't be shrunk
    // in place by freeing it and taking its start again.
    if (!port_native_heap_owns(gTrackModelHeap)) {
#endif
    mempool_free_timer(0);
    mempool_free(gTrackModelHeap);
    mempool_alloc_fixed(temp_s4, (u8 *) gTrackModelHeap, COLOUR_TAG_YELLOW);
    mempool_free_timer(2);
#ifdef TARGET_PORT
    }
#endif
    minimap_init(gCurrentLevelModel);

    for (i = 0; i < gCurrentLevelModel->numberOfSegments; i++) {
        for (temp_s4 = 0; temp_s4 < gCurrentLevelModel->segments[i].numberOfBatches; temp_s4++) {
            for (k = gCurrentLevelModel->segments[i].batches[temp_s4].verticesOffset;
                 k < gCurrentLevelModel->segments[i].batches[temp_s4 + 1].verticesOffset; k++) {
                // Why do this? Why not just set the vertex colors in the model itself?
                if (gCurrentLevelModel->segments[i].vertices[k].r == 1 &&
                    gCurrentLevelModel->segments[i].vertices[k].g == 1) {
                    gCurrentLevelModel->segments[i].vertices[k].a = gCurrentLevelModel->segments[i].vertices[k].b;
                    gCurrentLevelModel->segments[i].vertices[k].r = 0x80;
                    gCurrentLevelModel->segments[i].vertices[k].g = 0x80;
                    gCurrentLevelModel->segments[i].vertices[k].b = 0x80;
                    gCurrentLevelModel->segments[i].batches[temp_s4].flags |= 0x08000000;
                }
            }
        }
    }
    set_texture_colour_tag(COLOUR_TAG_MAGENTA);
}

void func_8002C71C(LevelModelSegment *segment) {
    s32 curVertY;
    s32 numVerts;
    s32 i;

    segment->unk38 = -10000;
    numVerts = 0;
    for (i = 0; i < segment->numberOfBatches; i++) {
        if (segment->batches[i].flags & 0x2000) {
            segment->unk34[numVerts++] = i;
            curVertY = segment->vertices[segment->batches[i].verticesOffset].y;
            if (segment->unk38 == -10000 || segment->unk38 < curVertY) {
                segment->unk38 = curVertY;
            }
        }
    }
    segment->unk32 = numVerts;
}

/**
 * Returns the current loaded level geometry
 * Official Name: trackGetTrack
 */
LevelModel *get_current_level_model(void) {
    return gCurrentLevelModel;
}

#ifdef TARGET_PORT
#define CUTSCENE_INTRO_BANJO 7 // The title intro's cutscenes are its shots
#define INTRO_WALLS_SEGMENT 3
#define INTRO_WALLS_TRIANGLE 361 // And the one after it
extern unsigned int gPortLevelLoads;

/* How far a point is from the nearest point of a level triangle. */
static f32 cam_walls_distance(f32 x, f32 y, f32 z, Vertex *v[3]) {
    f32 best = 1e18f, a[3], n[3], len, side;
    s32 i, inside = 0;
    for (i = 0; i < 3; i++) {
        Vertex *p = v[i], *q = v[(i + 1) % 3];
        f32 ex = q->x - p->x, ey = q->y - p->y, ez = q->z - p->z, dx = x - p->x, dy = y - p->y, dz = z - p->z;
        f32 t = (dx * ex + dy * ey + dz * ez) / (ex * ex + ey * ey + ez * ez + 1e-6f);
        t = t < 0.0f ? 0.0f : t > 1.0f ? 1.0f : t;
        dx -= ex * t, dy -= ey * t, dz -= ez * t;
        if (dx * dx + dy * dy + dz * dz < best) {
            best = dx * dx + dy * dy + dz * dz;
        }
    }
    a[0] = v[1]->x - v[0]->x, a[1] = v[1]->y - v[0]->y, a[2] = v[1]->z - v[0]->z;
    n[0] = a[1] * (v[2]->z - v[0]->z) - a[2] * (v[2]->y - v[0]->y);
    n[1] = a[2] * (v[2]->x - v[0]->x) - a[0] * (v[2]->z - v[0]->z);
    n[2] = a[0] * (v[2]->y - v[0]->y) - a[1] * (v[2]->x - v[0]->x);
    for (i = 0; i < 3; i++) {
        Vertex *p = v[i], *q = v[(i + 1) % 3];
        f32 ex = q->x - p->x, ey = q->y - p->y, ez = q->z - p->z, dx = x - p->x, dy = y - p->y, dz = z - p->z;
        side = (ey * dz - ez * dy) * n[0] + (ez * dx - ex * dz) * n[1] + (ex * dy - ey * dx) * n[2];
        inside += side >= 0.0f;
    }
    if (inside == 3) {
        len = sqrtf(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
        return fabsf((x - v[0]->x) * n[0] + (y - v[0]->y) * n[1] + (z - v[0]->z) * n[2]) / len;
    }
    return sqrtf(best);
}

/**
 * The title intro's Banjo shot: its camera flies through two one-sided cave walls about 6 units apart, and just in front
 * of each it sees the wall edge-on, as a strip or a 1-pixel line down the screen for a frame. The N64 draws it too.
 * DKR_CAM_HIDE_WALLS (default 1): those two triangles are not drawn while that shot runs. Nothing else of them is ever
 * seen in it. They are drawn in every other shot (one is a visible wall behind Conker). The camera is left alone:
 * stepping the view past walls (DKR_CAM_OFF_WALL, used when this is 0) moved it on some 30 frames of the intro, and
 * the racers jumped on screen.
 * Called for each move of a cutscene camera. Returns whether this switch looks after the walls.
 */
s32 track_hide_cutscene_walls(void) {
    static const s16 corners[2][3][3] = {
        { { 3629, 322, -4056 }, { 3629, 34, -4079 }, { 3536, 54, -3955 } },
        { { 3536, 338, -3955 }, { 3629, 322, -4056 }, { 3536, 54, -3955 } },
    };
    static u32 kept[2], level; // The triangles' first words, and the level load they are from
    static s32 hidden;
    LevelModel *model = gCurrentLevelModel;
    LevelModelSegment *seg;
    TriangleBatchInfo *batch;
    s32 hide, i, k;

    if (!plat_switch("DKR_CAM_HIDE_WALLS", 1)) {
        return FALSE;
    }
    if (level != gPortLevelLoads) {
        level = gPortLevelLoads; // Another level's data, with nothing hidden in it
        hidden = FALSE;
    }
    hide = level_id() == ASSET_LEVEL_TITLESCREENSEQUENCE && cutscene_id() == CUTSCENE_INTRO_BANJO;
    if (hide == hidden || model == NULL) {
        return TRUE;
    }
    hidden = hide;
    if (model->numberOfSegments <= INTRO_WALLS_SEGMENT) {
        return TRUE;
    }
    seg = &model->segments[INTRO_WALLS_SEGMENT];
    for (batch = seg->batches; batch < &seg->batches[seg->numberOfBatches]; batch++) {
        if (batch[0].facesOffset <= INTRO_WALLS_TRIANGLE && batch[1].facesOffset >= INTRO_WALLS_TRIANGLE + 2) {
            break;
        }
    }
    if (batch == &seg->batches[seg->numberOfBatches]) {
        return TRUE;
    }
    if (hide) {
        for (i = 0; i < 2; i++) {
            Triangle *tri = &seg->triangles[INTRO_WALLS_TRIANGLE + i];
            for (k = 0; k < 3; k++) {
                Vertex *v = &seg->vertices[batch->verticesOffset + tri->verticesArray[k + 1]];
                if (v->x != corners[i][k][0] || v->y != corners[i][k][1] || v->z != corners[i][k][2]) {
                    port_log("intro walls: not where they should be, left drawn");
                    kept[0] = kept[1] = 0;
                    return TRUE;
                }
            }
        }
    } else if (kept[0] == 0) {
        return TRUE;
    }
    for (i = 0; i < 2; i++) {
        Triangle *tri = &seg->triangles[INTRO_WALLS_TRIANGLE + i];
        if (hide) {
            kept[i] = tri->vertices;
            tri->vi1 = tri->vi2 = tri->vi0; // No area: nothing is drawn
        } else {
            tri->vertices = kept[i];
        }
    }
    port_tris_changed(&seg->triangles[batch->facesOffset]);
    port_log("intro walls: %s", hide ? "hidden for Banjo's shot" : "drawn again");
    return TRUE;
}

/**
 * Steps a cutscene camera across the plane of a level wall that it would otherwise stop on.
 * Only with DKR_CAM_HIDE_WALLS=0: the step makes the picture jump (see track_hide_cutscene_walls).
 * In the intro's Banjo shot the camera moves about 12 units a frame and crosses the plane of a one-sided cave wall
 * (segment 3, triangle 362 of the intro level). On one frame it lands 0.4 units in front of that plane, so it sees
 * the wall exactly edge-on and the whole wall is squeezed into a 1-pixel line down the screen. The N64 draws that
 * line too. On the next frame the camera is behind the wall and the wall is culled. The Bumper shot does the same
 * with a rock face (a brown wedge for one frame).
 * When a camera will cross a one-sided wall's plane before its next frame and is within a few units in front of it,
 * it is taken on along its own move until it is just behind the wall, so the wall is culled one frame early. That is
 * at most one more frame's move along the path it is already flying (about 2 units in the Banjo shot), and never
 * after a cut. A camera
 * that holds still, or moves along or away from a wall, is never moved.
 * Floors and ceilings are left alone, so a low camera never drops below the ground.
 * (prevX, prevY, prevZ) is where this camera was on the previous frame.
 * DKR_CAM_OFF_WALLS (default 1) looks at all the walls the camera is passing together (port_cam_walls.h). One at a
 * time, the step past the Banjo shot's first wall ended in front of its second one, seen in widescreen as a wide
 * bar for one frame.
 */
void track_camera_off_wall(f32 prevX, f32 prevY, f32 prevZ, f32 *x, f32 *y, f32 *z) {
    const f32 reach = 8.0f;   // A wall this close to edge-on is at most a few pixels wide on screen.
    const f32 around = 256.0f; // Walls further than this from the camera are too small to matter.
    LevelModel *model = gCurrentLevelModel;
    f32 ahead = 0.0f; // How far along this frame's move to take the camera on (1 = one more whole move).
    f32 wallAt[CAM_WALLS_MAX], move;
    s32 si, bi, ti, k, wallCount = 0;
    s32 together = plat_switch("DKR_CAM_OFF_WALLS", 1);

    if (model == NULL || !plat_switch("DKR_CAM_OFF_WALL", 1)) {
        return;
    }
    move = sqrtf((*x - prevX) * (*x - prevX) + (*y - prevY) * (*y - prevY) + (*z - prevZ) * (*z - prevZ));
    if (move > 100.0f) {
        return; // A cut to another shot, not a move.
    }
    for (si = 0; si < model->numberOfSegments; si++) {
        LevelModelSegmentBoundingBox *box = &model->segmentsBoundingBoxes[si];
        LevelModelSegment *seg = &model->segments[si];
        if (*x < box->x1 - around || *x > box->x2 + around || *y < box->y1 - around || *y > box->y2 + around ||
            *z < box->z1 - around || *z > box->z2 + around) {
            continue;
        }
        for (bi = 0; bi < seg->numberOfBatches; bi++) {
            TriangleBatchInfo *batch = &seg->batches[bi];
            if (batch->flags & RENDER_HIDDEN) {
                continue;
            }
            for (ti = batch->facesOffset; ti < batch[1].facesOffset; ti++) {
                Triangle *tri = &seg->triangles[ti];
                Vertex *v[3];
                f32 nx, ny, nz, len, dist, close, ax, ay, az, bx, by, bz;
                s32 nearby = FALSE;
                if (tri->flags & 0x40) {
                    continue; // Drawn from both sides: stepping across would not hide it.
                }
                v[0] = &seg->vertices[batch->verticesOffset + tri->vi0];
                v[1] = &seg->vertices[batch->verticesOffset + tri->vi1];
                v[2] = &seg->vertices[batch->verticesOffset + tri->vi2];
                ax = v[1]->x - v[0]->x, ay = v[1]->y - v[0]->y, az = v[1]->z - v[0]->z;
                bx = v[2]->x - v[0]->x, by = v[2]->y - v[0]->y, bz = v[2]->z - v[0]->z;
                nx = ay * bz - az * by, ny = az * bx - ax * bz, nz = ax * by - ay * bx;
                len = sqrtf(nx * nx + ny * ny + nz * nz);
                if (len < 1.0f) {
                    continue;
                }
                nx /= len, ny /= len, nz /= len;
                if (ny > 0.7f || ny < -0.7f) {
                    continue; // A floor or a ceiling.
                }
                // Positive on the side the wall is drawn from.
                dist = (*x - v[0]->x) * nx + (*y - v[0]->y) * ny + (*z - v[0]->z) * nz;
                close = (prevX - *x) * nx + (prevY - *y) * ny + (prevZ - *z) * nz;
                for (k = 0; k < 3 && !nearby; k++) {
                    f32 dx = *x - v[k]->x, dy = *y - v[k]->y, dz = *z - v[k]->z;
                    nearby = dx * dx + dy * dy + dz * dz < around * around;
                }
                // A wall beside the camera that it is flying into (not along), just ahead or just passed.
                if (together && close > 0.1f * move && wallCount < CAM_WALLS_MAX &&
                    dist * move < 3.0f * CAM_WALLS_FRONT * close && dist * move > -3.0f * CAM_WALLS_FRONT * close &&
                    cam_walls_distance(*x, *y, *z, v) < CAM_WALLS_NEAR) {
                    wallAt[wallCount++] = dist * move / close;
                }
                if (dist <= 0.0f || dist >= reach) {
                    continue;
                }
                // Only a camera that will cross the wall's plane before its next frame.
                if (close <= dist) {
                    continue;
                }
                if (nearby && (dist + 0.5f) / close > ahead) {
                    ahead = (dist + 0.5f) / close;
                }
            }
        }
    }
    if (ahead > 1.0f) {
        ahead = 1.0f;
    }
    if (wallCount > 0) {
        ahead = cam_walls_shift(wallAt, wallCount, ahead * move, gPlatStereoFrames ? CAM_WALLS_EYES : 0.0f) / move;
    }
    if (ahead != 0.0f) {
        *x += (*x - prevX) * ahead;
        *y += (*y - prevY) * ahead;
        *z += (*z - prevZ) * ahead;
    }
}
#endif

/**
 * Frees and unloads level data from RAM.
 */
void free_track(void) {
    s32 i;

    racerfx_free();
    if (gWaveBlockCount != 0) {
        waves_free();
    }
    for (i = 0; i < gCurrentLevelModel->numberOfTextures; i++) {
        tex_free(gCurrentLevelModel->textures[i].texture);
    }
    mempool_free(gTrackModelHeap);
    mempool_free(gCollisionCandidates);
    mempool_free(gCollisionSurfaces);
    sprite_free((Sprite *) gCurrentLevelModel->minimapSpriteIndex);
    for (i = 0; i < ARRAY_COUNT(gShadowHeapData); i++) {
        mempool_free(gShadowHeapData[i]);
        mempool_free(gShadowHeapTris[i]);
        mempool_free(gShadowHeapVerts[i]);
    }
    void_free();
    if (gSkydomeSegment != NULL) {
        free_object(gSkydomeSegment);
        gParticlePtrList_flush();
    }
    free_all_objects();
    gCurrentLevelModel = NULL;
}

void func_8002C954(LevelModelSegment *segment, LevelModelSegmentBoundingBox *bbox, UNUSED s32 arg2) {
    Vertex *vert;
    s16 boxDelta;
    s32 vertZ;
    s32 vertX;
    s16 boxMin;
    s16 bit;
    s16 maxX;
    s32 j;
    s16 minX;
    s16 val;
    s16 maxZ;
    s16 minZ;
    s16 k;
    s16 boxMax;
    s32 i;
    s32 l;
    s32 startTri;
    s32 endTri;
    s32 vertsOffset;

    for (i = 0; i < segment->numberOfBatches; i++) {
        startTri = segment->batches[i].facesOffset;
        endTri = segment->batches[i + 1].facesOffset;
        vertsOffset = segment->batches[i].verticesOffset;
        for (j = startTri; j < endTri; j++) {
            if (segment->triangles[j].flags & TRI_FLAG_80) {
                segment->unk10[j] = 0;
            } else {
                maxX = -32000;
                maxZ = -32000;
                minZ = 32000;
                minX = 32000;

                for (l = 0; l < 3; l++) {
                    vert = &segment->vertices[segment->triangles[j].verticesArray[l + 1] + vertsOffset];
                    k = vert->x;
                    vertX = k; // This is probably fake, but it matches.
                    vertZ = vert->z;
                    if (maxX < vertX) {
                        maxX = vertX;
                    }
                    if (vertX < minX) {
                        minX = vertX;
                    }
                    if (maxZ < vertZ) {
                        maxZ = vertZ;
                    }
                    if (vertZ < minZ) {
                        minZ = vertZ;
                    }
                }
                boxDelta = ((bbox->x2 - bbox->x1) >> 3) + 1;
                bit = 1;
                boxMax = boxDelta + bbox->x1;
                boxMin = bbox->x1;
                val = 0;
                for (k = 0; k < 8; k++) {
                    if (boxMax >= minX && maxX >= boxMin) {
                        val |= bit;
                    }
                    boxMax += boxDelta;
                    boxMin += boxDelta;
                    bit <<= 1;
                }
                boxDelta = ((bbox->z2 - bbox->z1) >> 3) + 1;
                boxMax = boxDelta + bbox->z1;
                boxMin = bbox->z1;
                for (k = 0; k < 8; k++) {
                    if (boxMax >= minZ && maxZ >= boxMin) {
                        val |= bit;
                    }
                    boxMax += boxDelta;
                    boxMin += boxDelta;
                    bit <<= 1;
                }
                segment->unk10[j] = val;
            }
        }
    }
}

s32 track_init_collision(LevelModelSegment *block) {
    s32 facesOffset;
    s32 verticesOffset;
    s32 nextFacesOffset;
    Vertex *v;
    s32 batchIndex;
    s32 triIndex;
    s32 i;
    f32 mag;
    s32 counter;
    s32 colPlaneIndex;
    s32 next;
    s32 numColPlanes;
    s32 vertIndex, nextVertIndex;
    f32 x1, y1, z1;
    f32 x2, y2, z2;
    f32 x3, y3, z3;
    f32 nx, ny, nz;
    f32 x5, y5, z5;
    s32 j;

    counter = 0;

    for (batchIndex = 0; batchIndex < block->numberOfBatches; batchIndex++) {
        facesOffset = block->batches[batchIndex].facesOffset;
        verticesOffset = block->batches[batchIndex].verticesOffset;
        nextFacesOffset = block->batches[batchIndex + 1].facesOffset;

        for (triIndex = facesOffset; triIndex < nextFacesOffset; triIndex++) {
            if (block->triangles[triIndex].flags & TRI_FLAG_80) {
                continue;
            }

            v = &block->vertices[block->triangles[triIndex].vi0 + verticesOffset];
            x1 = v->x;
            y1 = v->y;
            z1 = v->z;

            v = &block->vertices[block->triangles[triIndex].vi1 + verticesOffset];
            x2 = v->x;
            y2 = v->y;
            z2 = v->z;

            v = &block->vertices[block->triangles[triIndex].vi2 + verticesOffset];
            x3 = v->x;
            y3 = v->y;
            z3 = v->z;

            nx = y1 * (z2 - z3) + y2 * (z3 - z1) + y3 * (z1 - z2);
            ny = z1 * (x2 - x3) + z2 * (x3 - x1) + z3 * (x1 - x2);
            nz = x1 * (y2 - y3) + x2 * (y3 - y1) + x3 * (y1 - y2);

            mag = sqrtf(nx * nx + ny * ny + nz * nz);
            if (mag > 0.0) {
                nx /= mag;
                ny /= mag;
                nz /= mag;
            }

            // looks like a macro
            {
                s32 temp = counter++;
                block->collisionPlanes[4 * temp + 0] = nx;
                block->collisionPlanes[4 * temp + 1] = ny;
                block->collisionPlanes[4 * temp + 2] = nz;
                block->collisionPlanes[4 * temp + 3] = -(x1 * nx + y1 * ny + z1 * nz);
            }
        }
    }

    numColPlanes = counter;

    if (D_8011B0F8) {
        return counter * 0x10;
    }

    for (batchIndex = 0; batchIndex < block->numberOfBatches; batchIndex++) {
        facesOffset = block->batches[batchIndex].facesOffset;
        verticesOffset = block->batches[batchIndex].verticesOffset;
        nextFacesOffset = block->batches[batchIndex + 1].facesOffset;

        if (block->batches[batchIndex].flags & RENDER_NO_COLLISION) {
            facesOffset = nextFacesOffset;
        }

        for (triIndex = facesOffset; triIndex < nextFacesOffset; triIndex++) {
            if (block->triangles[triIndex].flags & TRI_FLAG_80) {
                continue;
            }

            colPlaneIndex = block->collisionFacets[triIndex].basePlaneIndex;
            nx = block->collisionPlanes[4 * colPlaneIndex + 0];
            ny = block->collisionPlanes[4 * colPlaneIndex + 1];
            nz = block->collisionPlanes[4 * colPlaneIndex + 2];

            for (i = 0; i < 3; i++) {
                next = i + 1;
                if (next > 2) {
                    next = 0;
                }

                vertIndex = block->triangles[triIndex].verticesArray[1 + i] + verticesOffset;
                nextVertIndex = block->triangles[triIndex].verticesArray[1 + next] + verticesOffset;

                next = block->collisionFacets[triIndex].edgeBisectorPlane[i];
                if (next < numColPlanes) {
                    {
                        s32 temp = next;
                        x5 = nx + block->collisionPlanes[4 * temp + 0];
                        y5 = ny + block->collisionPlanes[4 * temp + 1];
                        z5 = nz + block->collisionPlanes[4 * temp + 2];
                    }

                    v = &block->vertices[vertIndex];
                    x1 = v->x;
                    y1 = v->y;
                    z1 = v->z;

                    v = &block->vertices[nextVertIndex];
                    x2 = v->x;
                    y2 = v->y;
                    z2 = v->z;

                    x3 = x5 * 10.0f + x1;
                    y3 = y5 * 10.0f + y1;
                    z3 = z5 * 10.0f + z1;

                    x5 = y1 * (z2 - z3) + y2 * (z3 - z1) + y3 * (z1 - z2);
                    y5 = z1 * (x2 - x3) + z2 * (x3 - x1) + z3 * (x1 - x2);
                    z5 = x1 * (y2 - y3) + x2 * (y3 - y1) + x3 * (y1 - y2);

                    mag = sqrtf(x5 * x5 + y5 * y5 + z5 * z5);
                    if (mag > 0.0) {
                        x5 /= mag;
                        y5 /= mag;
                        z5 /= mag;
                    }

                    if (next != colPlaneIndex) {
                        for (j = 0; j < 3; j++) {
                            if (colPlaneIndex == block->collisionFacets[next].edgeBisectorPlane[j]) {
                                block->collisionFacets[next].edgeBisectorPlane[j] = counter | 0x8000;
                            }
                        }
                    }

                    block->collisionFacets[triIndex].edgeBisectorPlane[i] = counter;

                    {
                        s32 temp = counter++;
                        block->collisionPlanes[4 * temp + 0] = x5;
                        block->collisionPlanes[4 * temp + 1] = y5;
                        block->collisionPlanes[4 * temp + 2] = z5;
                        block->collisionPlanes[4 * temp + 3] = -(x1 * x5 + y1 * y5 + z1 * z5);
                    }
                }
            }
        }
    }
    return counter * 0x10;
}

typedef struct unk8002D30C_a0 {
    u8 pad00[0x04];
    struct unk8002D30C_a0 *unk04;
    struct unk8002D30C_a0 *unk08;
} unk8002D30C_a0;

void trackMakeAbsolute(unk8002D30C_a0 *arg0, s32 arg1) {
    while (1) {
        if (!arg0) {
            return;
        }
        if (arg0->unk04) {
            arg0->unk04 = (unk8002D30C_a0 *) ((s32) arg0->unk04 + arg1);
        }
        if (arg0->unk08) {
            arg0->unk08 = (unk8002D30C_a0 *) ((s32) arg0->unk08 + arg1);
        }

        trackMakeAbsolute(arg0->unk04, arg1);
        arg0 = arg0->unk08;
    }
}

/**
 * Render the shadow of an object on the ground as a decal.
 * Can subdivide itself to wrap around the terrain properly, as the N64 lacks stencil buffering.
 */
void shadow_render(Object *obj, ShadowData *shadow) {
    s32 i;
    s32 numVerts;
    s32 numTris;
    Vertex *vtx;
    Triangle *tri;
    s32 flags;
    UNUSED s32 tri2;
    s32 vtx2;
    s32 vtxCount;
    s32 triCount;
    s32 alpha;

    if (obj->header->shadowGroup) {
        if (shadow->meshStart != -1 && gDisableShadows == FALSE) {
            gShadowIndex = gShadowHeapFlip;
            if (obj->header->shadowGroup == SHADOW_SCENERY) {
                gShadowIndex += FRAME_BUFFERS;
            }
            i = shadow->meshStart;
            gCurrShadowHeapData = gShadowHeapData[gShadowIndex];
            gCurrShadowTris = gShadowHeapTris[gShadowIndex];
            gCurrShadowVerts = gShadowHeapVerts[gShadowIndex];
            alpha = gCurrShadowVerts[gCurrShadowHeapData[i].vtxCount].a;
            flags = RENDER_FOG_ACTIVE | RENDER_Z_COMPARE;
            if (alpha == 0 || obj->opacity == 0) {
                i = shadow->meshEnd; // It'd be easier to just return...
            } else if (alpha != 255 || obj->opacity != 255) {
                flags = RENDER_FOG_ACTIVE | RENDER_SEMI_TRANSPARENT | RENDER_Z_COMPARE;
                alpha = (obj->opacity * alpha) >> 8;
                gDPSetPrimColor(gTrackDL++, 0, 0, 255, 255, 255, alpha);
            }
#ifdef TARGET_PORT
            if (port_interp_tags() && i < shadow->meshEnd) { // DKR_INTERP60: these polygons move with the object
                port_imove_ground(&gTrackDL, shadow, obj->trans.x_position, obj->trans.z_position,
                                  &gCurrShadowVerts[gCurrShadowHeapData[i].vtxCount],
                                  gCurrShadowHeapData[shadow->meshEnd].vtxCount - gCurrShadowHeapData[i].vtxCount);
            }
#endif
            while (i < shadow->meshEnd) {
                if (port_native_batch(&gTrackDL, gCurrShadowHeapData[i].texture, flags, 0,
                                      &gCurrShadowVerts[gCurrShadowHeapData[i].vtxCount],
                                      gCurrShadowHeapData[i + 1].vtxCount - gCurrShadowHeapData[i].vtxCount,
                                      &gCurrShadowTris[gCurrShadowHeapData[i].triCount],
                                      gCurrShadowHeapData[i + 1].triCount - gCurrShadowHeapData[i].triCount, 1, 1)) {
                    port_native_end();
                    i++;
                    continue;
                }
                material_set_no_tex_offset(&gTrackDL, gCurrShadowHeapData[i].texture, flags);
                // I hope we can clean this part up.
                tri2 = triCount = gCurrShadowHeapData[i].triCount; // Fakematch
                vtx2 = vtxCount = gCurrShadowHeapData[i].vtxCount;
                numTris = gCurrShadowHeapData[i + 1].triCount - triCount;
                numVerts = gCurrShadowHeapData[i + 1].vtxCount - vtxCount;
                tri = &gCurrShadowTris[triCount];
                vtx = &gCurrShadowVerts[vtx2];
                gSPVertexDKR(gTrackDL++, OS_K0_TO_PHYSICAL(vtx), numVerts, 0);
                gSPPolygon(gTrackDL++, OS_K0_TO_PHYSICAL(tri), numTris, 1);
                i++;
            }
#ifdef TARGET_PORT
            port_imove_end(gTrackDL);
#endif

            if (flags != RENDER_Z_COMPARE) {
                gDPSetPrimColor(gTrackDL++, 0, 0, 255, 255, 255, 255);
            }
        }
    }
}

/**
 * Used only by cars, render a texture on the surface of the water where the car is
 * to give the wave effect. Works almost identically to shadows, since water can be wavy.
 */
void watereffect_render(Object *obj, WaterEffect *effect) {
    s32 i;
    s32 numVerts;
    s32 numTris;
    Vertex *vtx;
    Triangle *tri;
    s32 flags;
    UNUSED s32 triCount;
    UNUSED s32 vtxCount;

    if (obj->header->waterEffectGroup) {
        if (effect->meshStart != -1 && gDisableShadows == FALSE) {
            gWaterEffectIndex = gShadowHeapFlip;
            i = effect->meshStart;
            if (obj->header->waterEffectGroup == SHADOW_SCENERY) {
                gWaterEffectIndex += FRAME_BUFFERS;
                if (get_distance_to_active_camera(obj->trans.x_position, obj->trans.y_position, obj->trans.z_position) >
                    768.0f) {
                    i = effect->meshEnd; // Just return.
                }
            }
            flags = RENDER_FOG_ACTIVE | RENDER_Z_COMPARE;
            gCurrShadowHeapData = gShadowHeapData[gWaterEffectIndex];
            gCurrShadowTris = gShadowHeapTris[gWaterEffectIndex];
            gCurrShadowVerts = gShadowHeapVerts[gWaterEffectIndex];
#ifdef TARGET_PORT
            if (port_interp_tags() && i < effect->meshEnd) { // DKR_INTERP60: these polygons move with the object
                port_imove_ground(&gTrackDL, effect, obj->trans.x_position, obj->trans.z_position,
                                  &gCurrShadowVerts[gCurrShadowHeapData[i].vtxCount],
                                  gCurrShadowHeapData[effect->meshEnd].vtxCount - gCurrShadowHeapData[i].vtxCount);
            }
#endif
            while (i < effect->meshEnd) {
                if (port_native_batch(&gTrackDL, gCurrShadowHeapData[i].texture, flags, 0,
                                      &gCurrShadowVerts[gCurrShadowHeapData[i].vtxCount],
                                      gCurrShadowHeapData[i + 1].vtxCount - gCurrShadowHeapData[i].vtxCount,
                                      &gCurrShadowTris[gCurrShadowHeapData[i].triCount],
                                      gCurrShadowHeapData[i + 1].triCount - gCurrShadowHeapData[i].triCount, 1, 1)) {
                    port_native_end();
                    i++;
                    continue;
                }
                material_set_no_tex_offset(&gTrackDL, gCurrShadowHeapData[i].texture, flags);
                triCount = gCurrShadowHeapData[i].triCount; // Fakematch
                vtxCount = gCurrShadowHeapData[i].vtxCount; // Fakematch
                numTris = gCurrShadowHeapData[i + 1].triCount - gCurrShadowHeapData[i].triCount;
                numVerts = gCurrShadowHeapData[i + 1].vtxCount - gCurrShadowHeapData[i].vtxCount;
                tri = &gCurrShadowTris[gCurrShadowHeapData[i].triCount];
                vtx = &gCurrShadowVerts[gCurrShadowHeapData[i].vtxCount];
                gSPVertexDKR(gTrackDL++, OS_K0_TO_PHYSICAL(vtx), numVerts, 0);
                gSPPolygon(gTrackDL++, OS_K0_TO_PHYSICAL(tri), numTris, 1);
                i++;
            }
#ifdef TARGET_PORT
            port_imove_end(gTrackDL);
#endif
        }
    }
}

#ifdef TARGET_PORT
static void shadow_generate_inner(Object *obj, s32 isWater);

/*
 * DKR_KART_SHADOW_ALT (port_kart_shadow_alt in port_rate.c): at 60 fps a computer kart's shadow is cut from the ground
 * every other frame, half of the karts on each. The cut covers the shadow's picture where the kart is and where it will
 * be a frame later (the N64 clips the ground to a square big enough for the picture at any angle, 1.4 times its side;
 * this one follows the kart's heading, so it is about as big). On the frame between, those polygons are drawn again:
 * they are the ground's own triangles, so they still lie exactly on the ground, and only the texture coordinates are
 * worked out again, for where the kart is now. The shadow moves with its kart every frame. A kart that went somewhere
 * else (a jolt, a slow frame) has its shadow cut as usual. The polygons are copied from last frame's buffers, as the
 * renderer may still be reading those.
 */
#define KART_SHADOW_KEEPS 10
#define KART_SHADOW_EDGE 1.0f         // Ground kept around the picture, for the corners' rounding
#define KART_SHADOW_AHEAD 1.2f        // Of the last frame's move: how far ahead the cut reaches
#define KART_SHADOW_NO_GROUND -0x8000 // D_8011D0D0 with no ground right under the kart
#define KART_SHADOW_LEDGE 12.0f       // The check: the ground under the kart rises or falls less than this in a frame
#define KART_SHADOW_FAR 30.0f         // A longer move than this in a frame is not driving
typedef struct {
    Object *obj;
    s32 frame;        // sKartShadowFrame at the cut
    s32 heap;         // The buffers it was cut into (gShadowIndex)
    s32 start, end;   // Its batches there
    f32 x, y, z;      // Where the kart was at the cut
    f32 width;        // gNewShadowWidth
    f32 ground;       // D_8011D0D0, the ground's height for the fade
    f32 box[4];       // The ground cut: x from, z from, x to, z to
    f32 lastX, lastZ; // Where the kart was at the last frame drawn (lastFrame)
    s32 lastFrame;
} KartShadowKeep;
static KartShadowKeep sKartShadowKeeps[KART_SHADOW_KEEPS];
static s32 sKartShadowFrame; // Counts shadow_update's frames
static s32 sKartShadowAlt;   // port_kart_shadow_alt(), read at each shadow_update
/* The ground the shadow being made is clipped to (x from, z from, x to, z to), when it isn't the N64's square. */
static const f32 *sShadowBox;
static s32 sShadowBoxFull; // Its polygons didn't fit func_8002E904's lists: cut the N64's square instead.

static KartShadowKeep *kart_shadow_keep(Object *obj) {
    s32 index;
    if (!sKartShadowAlt || obj->behaviorId != BHV_RACER || obj->racer->playerIndex != PLAYER_COMPUTER) {
        return NULL;
    }
    index = obj->racer->racerIndex;
    return index >= 0 && index < KART_SHADOW_KEEPS ? &sKartShadowKeeps[index] : NULL;
}

/* Notes a shadow just cut (shadow_generate_inner's globals are still its own). */
static void kart_shadow_note(KartShadowKeep *keep, Object *obj) {
    keep->obj = obj;
    keep->frame = sKartShadowFrame;
    keep->heap = gShadowIndex;
    keep->start = obj->shadow->meshStart;
    keep->end = obj->shadow->meshEnd;
    keep->x = obj->trans.x_position;
    keep->y = obj->trans.y_position;
    keep->z = obj->trans.z_position;
    keep->width = gNewShadowWidth;
    keep->ground = D_8011D0D0;
}

/* Whether one more triangle may overrun the lists the shadow's polygons are gathered in (the game doesn't check). */
static s32 shadow_lists_full(void) {
    s32 i;
    if (D_8011C230 >= ARRAY_COUNT(D_8011C238) || D_8011B118 > ARRAY_COUNT(D_8011B120) - 3) {
        return TRUE;
    }
    for (i = 0; i < ARRAY_COUNT(D_8011B320); i++) {
        // (A list's points start at 32 times its number, func_8002F2AC, and the last ends with the array.)
        if (D_8011B320[i] > ARRAY_COUNT(D_8011B330) - 3 * (s32) sizeof(unk8011B330) - 2) {
            return TRUE;
        }
    }
    return FALSE;
}

/* The ground obj's shadow picture covers at any point of the frame it is drawn in. */
static void kart_shadow_picture(Object *obj, f32 width, f32 box[4]) {
    f32 yRotSin = sins_f(obj->trans.rotation.y_rotation), yRotCos = coss_f(obj->trans.rotation.y_rotation);
    f32 half = width * 0.7072f * (ABSF(yRotSin) + ABSF(yRotCos)) + KART_SHADOW_EDGE;
    box[0] = obj->trans.x_position - half;
    box[1] = obj->trans.z_position - half;
    box[2] = obj->trans.x_position + half;
    box[3] = obj->trans.z_position + half;
}

/* The ground to cut for this frame and the next. */
static void kart_shadow_box(KartShadowKeep *keep, Object *obj, f32 width) {
    f32 dx = 0.0f, dz = 0.0f;
    if (keep->obj == obj && keep->lastFrame == sKartShadowFrame - 1) {
        dx = (obj->trans.x_position - keep->lastX) * KART_SHADOW_AHEAD;
        dz = (obj->trans.z_position - keep->lastZ) * KART_SHADOW_AHEAD;
        if (dx > KART_SHADOW_FAR || dx < -KART_SHADOW_FAR || dz > KART_SHADOW_FAR || dz < -KART_SHADOW_FAR) {
            dx = dz = 0.0f;
        }
    }
    kart_shadow_picture(obj, width, keep->box);
    keep->box[dx < 0.0f ? 0 : 2] += dx + (dx < 0.0f ? -KART_SHADOW_EDGE : KART_SHADOW_EDGE);
    keep->box[dz < 0.0f ? 1 : 3] += dz + (dz < 0.0f ? -KART_SHADOW_EDGE : KART_SHADOW_EDGE);
}

/* The texture scale and opacity func_8002F440 gives obj's shadow, from the height of the ground under it. */
static s32 kart_shadow_fade(Object *obj, const KartShadowKeep *keep, f32 *scale) {
    s32 alpha = 255;
    f32 fade = obj->header->unk42 * 0.125f;
    f32 height = obj->trans.y_position - keep->ground;
    *scale = ((obj->shadow->texture->width * 16) / keep->width) * 1.4142f;
    if (fade < 0.0f) {
        fade = -fade;
    }
    if (fade > 0.0f) {
        if (fade < height) {
            alpha -= (s32) ((255 * (height - fade)) / (7.0f * fade));
            if (alpha < 0) {
                alpha = 0;
            }
        }
        if (height > 0.0f) {
            *scale *= 1.0f + (0.005f * height);
        }
    }
    return alpha * gShadowOpacity;
}

/* Draws last frame's polygons again under where the kart is now. FALSE: they don't fit, cut it. */
static s32 kart_shadow_again(KartShadowKeep *keep, Object *obj) {
    const ShadowHeapProperties *data;
    const Triangle *tris;
    const Vertex *verts;
    f32 box[4], dx, dy, dz, scale, yRotCos, yRotSin, mid, x, z;
    s16 u[32], v[32];
    s32 alpha, i, j, numVerts, numTris;

    if (keep->obj != obj || keep->frame != sKartShadowFrame - 1 || keep->start >= keep->end ||
        keep->heap == gShadowIndex || keep->ground == KART_SHADOW_NO_GROUND ||
        gShadowHeapData[keep->heap][keep->start].texture != obj->shadow->texture) {
        return FALSE;
    }
    dy = obj->trans.y_position - keep->y;
    kart_shadow_picture(obj, keep->width, box);
    if (box[0] < keep->box[0] || box[1] < keep->box[1] || box[2] > keep->box[2] || box[3] > keep->box[3] ||
        dy > KART_SHADOW_FAR || dy < -KART_SHADOW_FAR) {
        return FALSE;
    }
    data = gShadowHeapData[keep->heap];
    tris = gShadowHeapTris[keep->heap];
    verts = gShadowHeapVerts[keep->heap];
    alpha = kart_shadow_fade(obj, keep, &scale);
    yRotSin = sins_f(obj->trans.rotation.y_rotation);
    yRotCos = coss_f(obj->trans.rotation.y_rotation);
    mid = obj->shadow->texture->width * 16;
    x = obj->trans.x_position;
    z = obj->trans.z_position;
    if (port_kart_shadow_alt_break()) {
        x = keep->x; // (Rule K6: the check, broken on purpose: the picture left where it was cut.)
        z = keep->z;
    }
    obj->shadow->meshStart = gShadowTail;
    for (i = keep->start; i < keep->end; i++) {
        const Vertex *src = &verts[data[i].vtxCount];
        const Triangle *srcTri = &tris[data[i].triCount];
        Vertex *dst = &gCurrShadowVerts[gNewShadowVtxCount];
        Triangle *dstTri = &gCurrShadowTris[gNewShadowTriCount];
        numVerts = data[i + 1].vtxCount - data[i].vtxCount;
        numTris = data[i + 1].triCount - data[i].triCount;
        gCurrShadowHeapData[gShadowTail].texture = obj->shadow->texture;
        gCurrShadowHeapData[gShadowTail].triCount = gNewShadowTriCount;
        gCurrShadowHeapData[gShadowTail].vtxCount = gNewShadowVtxCount;
        gShadowTail++;
        for (j = 0; j < numVerts; j++) {
            dx = src[j].x - x;
            dz = src[j].z - z;
            dst[j] = src[j];
            dst[j].a = alpha;
            u[j] = F2S16((((dx * yRotCos) - (dz * yRotSin)) * scale) + mid);
            v[j] = F2S16((((dz * yRotCos) + (dx * yRotSin)) * scale) + mid);
        }
        for (j = 0; j < numTris; j++) {
            dstTri[j] = srcTri[j];
            dstTri[j].uv0.u = u[srcTri[j].vi0];
            dstTri[j].uv0.v = v[srcTri[j].vi0];
            dstTri[j].uv1.u = u[srcTri[j].vi1];
            dstTri[j].uv1.v = v[srcTri[j].vi1];
            dstTri[j].uv2.u = u[srcTri[j].vi2];
            dstTri[j].uv2.v = v[srcTri[j].vi2];
        }
        gNewShadowVtxCount += numVerts;
        gNewShadowTriCount += numTris;
    }
    obj->shadow->meshEnd = gShadowTail;
    return TRUE;
}

/* DKR_KART_SHADOW_ALT_CHECK: the shadow at (x, z) in this frame's batches start..end-1: height and texture
 * coordinates, of the triangle nearest nearY. 0: none there; -1: only slivers or walls, where the corners' rounding to
 * whole units says too little about the inside. edge: how far inside a triangle counts (the rounding leaves hairlines
 * between them, so the one compared with is looked for a little outside its triangles, from a point well inside). */
static s32 kart_shadow_sample(s32 start, s32 end, f32 x, f32 z, f32 nearY, f32 edge, f32 out[3]) {
    f32 best = 1.0e9f;
    s32 i, j, found = 0;
    for (i = start; i < end; i++) {
        const Vertex *v = &gCurrShadowVerts[gCurrShadowHeapData[i].vtxCount];
        for (j = gCurrShadowHeapData[i].triCount; j < gCurrShadowHeapData[i + 1].triCount; j++) {
            const Triangle *t = &gCurrShadowTris[j];
            const Vertex *a = &v[t->vi0], *b = &v[t->vi1], *c = &v[t->vi2];
            f32 area = (f32) (b->x - a->x) * (c->z - a->z) - (f32) (c->x - a->x) * (b->z - a->z);
            f32 wb, wc, wa, y, slopeX, slopeZ;
            if (area == 0.0f) {
                continue;
            }
            wb = ((x - a->x) * (c->z - a->z) - (c->x - a->x) * (z - a->z)) / area;
            wc = ((b->x - a->x) * (z - a->z) - (x - a->x) * (b->z - a->z)) / area;
            wa = 1.0f - wb - wc;
            if (wa < edge || wb < edge || wc < edge) {
                continue;
            }
            slopeX = ((f32) (b->y - a->y) * (c->z - a->z) - (f32) (c->y - a->y) * (b->z - a->z)) / area;
            slopeZ = ((f32) (b->x - a->x) * (c->y - a->y) - (f32) (c->x - a->x) * (b->y - a->y)) / area;
            if (ABSF(area) < 40.0f || ABSF(slopeX) > 1.5f || ABSF(slopeZ) > 1.5f) {
                found = found == 0 ? -1 : found;
                continue;
            }
            found = 1;
            y = wa * a->y + wb * b->y + wc * c->y;
            if (ABSF(y - nearY) < best) {
                best = ABSF(y - nearY);
                out[0] = y;
                out[1] = wa * t->uv0.u + wb * t->uv1.u + wc * t->uv2.u;
                out[2] = wa * t->uv0.v + wb * t->uv1.v + wc * t->uv2.v;
            }
        }
    }
    return found;
}

/* Cuts the shadow just drawn again as well, compares the two at five points under the kart, then drops the cut one. */
static void kart_shadow_check(Object *obj, f32 ground) {
    static const f32 sPoints[5][2] = { { 0, 0 }, { 0.4f, 0 }, { -0.4f, 0 }, { 0, 0.4f }, { 0, -0.4f } };
    s32 start = obj->shadow->meshStart, end = obj->shadow->meshEnd;
    s32 tail = gShadowTail, triCount = gNewShadowTriCount, vtxCount = gNewShadowVtxCount;
    f32 light = obj->shading != NULL ? obj->shading->unk0 : 0.0f;
    f32 again[3], cut[3], unit, x, z;
    s32 i, seen, found, wrong = FALSE;

    gCurrShadowHeapData[gShadowTail].triCount = gNewShadowTriCount; // (Where the last batch ends)
    gCurrShadowHeapData[gShadowTail].vtxCount = gNewShadowVtxCount;
    shadow_generate_inner(obj, FALSE);
    gCurrShadowHeapData[gShadowTail].triCount = gNewShadowTriCount;
    gCurrShadowHeapData[gShadowTail].vtxCount = gNewShadowVtxCount;
    // Texture units in one unit of ground (func_8002F440: the picture shrinks as the kart leaves the ground).
    unit = obj->shadow->texture->width * 16 * 1.4142f / gNewShadowWidth;
    if (obj->trans.y_position > D_8011D0D0) {
        unit *= 1.0f + 0.005f * (obj->trans.y_position - D_8011D0D0);
    }
    // (A kart too high for a shadow, or with no ground under it, has one of no opacity, which shadow_render leaves
    // out.) Over a crack between two triangles the N64 drops the shadow for a frame, and this one stays; over a ledge
    // the picture's size follows the ground's height a frame late. Neither is wrong.
    seen = ABSF(D_8011D0D0 - ground) < KART_SHADOW_LEDGE &&
           (gCurrShadowVerts[vtxCount].a != 0 || gCurrShadowVerts[gCurrShadowHeapData[start].vtxCount].a != 0);
    for (i = 0; seen && i < 5; i++) {
        x = obj->trans.x_position + sPoints[i][0] * gNewShadowWidth;
        z = obj->trans.z_position + sPoints[i][1] * gNewShadowWidth;
        if (kart_shadow_sample(tail, gShadowTail, x, z, obj->trans.y_position, 0.05f, cut) != 1) {
            continue;
        }
        found = kart_shadow_sample(start, end, x, z, cut[0], -0.05f, again);
        if (found == 0 || (found == 1 && (ABSF(again[0] - cut[0]) > 3.0f || ABSF(again[1] - cut[1]) > 3.0f * unit ||
                                          ABSF(again[2] - cut[2]) > 3.0f * unit))) {
            wrong = TRUE;
        }
    }
    port_kart_shadow_alt_checked(wrong);
    if (obj->shading != NULL) {
        obj->shading->unk0 = light;
    }
    obj->shadow->meshStart = start;
    obj->shadow->meshEnd = end;
    gShadowTail = tail;
    gNewShadowTriCount = triCount;
    gNewShadowVtxCount = vtxCount;
}

/*
 * DKR_SHADOW_STILL (port_shadow_still in port_rate.c): an object that hasn't moved since the last frame (the bananas on
 * the track, about a third of the shadows' cost in a race) has its shadow's polygons and texture coordinates copied
 * from that frame's buffers instead of cut from the ground again. Only the opacity (it fades with the distance) is new.
 * The N64 also lifts a shadow a little off the ground with the distance: it is cut again once that is half a unit off,
 * and every SHADOW_STILL_FRAMES frames, in case the track under it changed.
 */
#define SHADOW_STILL_KEEPS 16
#define SHADOW_STILL_FRAMES 32
typedef struct {
    Object *obj;
    TextureHeader *texture;
    s32 frame;      // sKartShadowFrame when last drawn
    s32 cutFrame;   // And when cut
    s32 heap;       // The buffers it was drawn from last (gShadowIndex)
    s32 start, end; // Its batches there
    f32 x, y, z;
    f32 scale;  // ShadowData.scale
    f32 lift;   // D_8011D0C8
    f32 ground; // D_8011D0D0
    s16 angle;
} ShadowStillKeep;
static ShadowStillKeep sShadowStillKeeps[SHADOW_STILL_KEEPS];
static s32 sShadowStill; // port_shadow_still(), read at each shadow_update

/* The shadows' buffers are new: nothing in them can be drawn again. */
static void shadow_keeps_forget(void) {
    s32 i;
    for (i = 0; i < KART_SHADOW_KEEPS; i++) {
        sKartShadowKeeps[i].obj = NULL;
    }
    for (i = 0; i < SHADOW_STILL_KEEPS; i++) {
        sShadowStillKeeps[i].obj = NULL;
    }
}

/* obj's keep, or the one longest unused. */
static ShadowStillKeep *shadow_still_keep(Object *obj) {
    ShadowStillKeep *oldest = &sShadowStillKeeps[0];
    s32 i;
    for (i = 0; i < SHADOW_STILL_KEEPS; i++) {
        ShadowStillKeep *keep = &sShadowStillKeeps[i];
        if (keep->obj == obj) {
            return keep;
        }
        if (keep->obj == NULL || (oldest->obj != NULL && keep->frame < oldest->frame)) {
            oldest = keep;
        }
    }
    return oldest;
}

/* How far off the ground shadow_generate_inner draws obj's shadow (no racer's). */
static f32 shadow_lift(Object *obj) {
    f32 dist = ABSF(obj->distanceToCamera) - 512.0f;
    return 2.0f + (dist < 0.0f ? 0.0f : dist > 1024.0f ? 1024.0f : dist) * 0.005f;
}

static s32 shadow_still_fits(const ShadowStillKeep *keep, Object *obj) {
    f32 lift;
    if (keep->obj != obj || keep->frame != sKartShadowFrame - 1 || keep->heap == gShadowIndex ||
        keep->texture != obj->shadow->texture || sKartShadowFrame - keep->cutFrame >= SHADOW_STILL_FRAMES ||
        keep->x != obj->trans.x_position || keep->y != obj->trans.y_position || keep->z != obj->trans.z_position ||
        keep->scale != obj->shadow->scale || keep->angle != obj->trans.rotation.y_rotation) {
        return FALSE;
    }
    lift = shadow_lift(obj) - keep->lift;
    return lift < 0.5f && lift > -0.5f;
}

/* The opacity func_8002F440 gives obj's shadow. */
static s32 shadow_still_alpha(const ShadowStillKeep *keep, Object *obj) {
    s32 alpha = 255;
    f32 fade = ABSF(obj->header->unk42 * 0.125f);
    f32 height = obj->trans.y_position - keep->ground;
    if (fade > 0.0f && fade < height) {
        alpha -= (s32) ((255 * (height - fade)) / (7.0f * fade));
        if (alpha < 0) {
            alpha = 0;
        }
    }
    return alpha * gShadowOpacity;
}

static void shadow_still_again(ShadowStillKeep *keep, Object *obj) {
    const ShadowHeapProperties *data = gShadowHeapData[keep->heap];
    s32 vtxFrom = data[keep->start].vtxCount, triFrom = data[keep->start].triCount;
    s32 numVerts = data[keep->end].vtxCount - vtxFrom, numTris = data[keep->end].triCount - triFrom;
    Vertex *verts = &gCurrShadowVerts[gNewShadowVtxCount];
    s32 alpha = shadow_still_alpha(keep, obj);
    s32 i;

    obj->shadow->meshStart = gShadowTail;
    for (i = keep->start; i < keep->end; i++) {
        gCurrShadowHeapData[gShadowTail].texture = data[i].texture;
        gCurrShadowHeapData[gShadowTail].triCount = data[i].triCount - triFrom + gNewShadowTriCount;
        gCurrShadowHeapData[gShadowTail].vtxCount = data[i].vtxCount - vtxFrom + gNewShadowVtxCount;
        gShadowTail++;
    }
    __builtin_memcpy(verts, &gShadowHeapVerts[keep->heap][vtxFrom], numVerts * sizeof(Vertex));
    __builtin_memcpy(&gCurrShadowTris[gNewShadowTriCount], &gShadowHeapTris[keep->heap][triFrom],
                     numTris * sizeof(Triangle));
    for (i = 0; i < numVerts; i++) {
        verts[i].a = alpha;
    }
    if (numVerts > 0 && port_shadow_still_break()) {
        verts[0].x++; // (Rule K6: the check, broken on purpose.)
    }
    gNewShadowVtxCount += numVerts;
    gNewShadowTriCount += numTris;
    obj->shadow->meshEnd = gShadowTail;
}

/* DKR_SHADOW_STILL_CHECK: cuts the shadow just copied as well, compares the two whole, then drops the cut one. Only the
 * heights may differ, by the unit the lift is rounded to. */
static void shadow_still_check(Object *obj) {
    s32 start = obj->shadow->meshStart, end = obj->shadow->meshEnd, tail = gShadowTail;
    s32 triEnd = gNewShadowTriCount, vtxEnd = gNewShadowVtxCount, triFrom, vtxFrom, i;
    f32 light = obj->shading != NULL ? obj->shading->unk0 : 0.0f;
    s32 wrong;

    gCurrShadowHeapData[tail].triCount = triEnd; // (Where the last batch ends)
    gCurrShadowHeapData[tail].vtxCount = vtxEnd;
    triFrom = gCurrShadowHeapData[start].triCount;
    vtxFrom = gCurrShadowHeapData[start].vtxCount;
    shadow_generate_inner(obj, FALSE);
    wrong = gShadowTail - tail != end - start || gNewShadowTriCount - triEnd != triEnd - triFrom ||
            gNewShadowVtxCount - vtxEnd != vtxEnd - vtxFrom || (obj->shading != NULL && obj->shading->unk0 != light);
    for (i = 0; !wrong && i < end - start; i++) {
        wrong = gCurrShadowHeapData[tail + i].texture != gCurrShadowHeapData[start + i].texture ||
                gCurrShadowHeapData[tail + i].triCount - triEnd != gCurrShadowHeapData[start + i].triCount - triFrom ||
                gCurrShadowHeapData[tail + i].vtxCount - vtxEnd != gCurrShadowHeapData[start + i].vtxCount - vtxFrom;
    }
    for (i = 0; !wrong && i < vtxEnd - vtxFrom; i++) {
        const Vertex *a = &gCurrShadowVerts[vtxFrom + i], *b = &gCurrShadowVerts[vtxEnd + i];
        wrong = a->x != b->x || a->z != b->z || a->a != b->a || a->y - b->y > 1 || b->y - a->y > 1;
    }
    wrong = wrong || __builtin_memcmp(&gCurrShadowTris[triFrom], &gCurrShadowTris[triEnd],
                                      (triEnd - triFrom) * sizeof(Triangle)) != 0;
    port_shadow_still_checked(wrong);
    if (obj->shading != NULL) {
        obj->shading->unk0 = light;
    }
    obj->shadow->meshStart = start;
    obj->shadow->meshEnd = end;
    gShadowTail = tail;
    gNewShadowTriCount = triEnd;
    gNewShadowVtxCount = vtxEnd;
}

/* The shadow of an object that is no racer. */
static void shadow_generate_still(Object *obj) {
    ShadowStillKeep *keep = shadow_still_keep(obj);
    if (shadow_still_fits(keep, obj)) {
        shadow_still_again(keep, obj);
        if (port_shadow_still_check()) {
            shadow_still_check(obj);
        }
    } else {
        shadow_generate_inner(obj, FALSE);
        keep->obj = obj;
        keep->texture = obj->shadow->texture;
        keep->cutFrame = sKartShadowFrame;
        keep->x = obj->trans.x_position;
        keep->y = obj->trans.y_position;
        keep->z = obj->trans.z_position;
        keep->scale = obj->shadow->scale;
        keep->lift = D_8011D0C8;
        keep->ground = D_8011D0D0;
        keep->angle = obj->trans.rotation.y_rotation;
    }
    keep->frame = sKartShadowFrame;
    keep->heap = gShadowIndex;
    keep->start = obj->shadow->meshStart;
    keep->end = obj->shadow->meshEnd;
}

/* A shadow for this frame: a computer kart's cut or drawn again (DKR_KART_SHADOW_ALT), every other one cut. */
static void shadow_generate_kept(Object *obj, s32 isWater) {
    KartShadowKeep *keep = isWater ? NULL : kart_shadow_keep(obj);
    s32 again;
    if (keep == NULL) {
        if (sShadowStill && !isWater && obj->behaviorId != BHV_RACER) {
            shadow_generate_still(obj);
        } else {
            shadow_generate_inner(obj, isWater);
        }
        return;
    }
    again = ((sKartShadowFrame + obj->racer->racerIndex) & 1) && kart_shadow_again(keep, obj);
    if (!again) {
        kart_shadow_box(keep, obj, obj->shadow->scale * 10.0f);
        sShadowBox = keep->box;
        sShadowBoxFull = FALSE;
        shadow_generate_inner(obj, FALSE);
        sShadowBox = NULL;
        keep->obj = NULL;
        if (sShadowBoxFull) {
            shadow_generate_inner(obj, FALSE);
        } else {
            kart_shadow_note(keep, obj);
        }
    } else if (port_kart_shadow_alt_check()) {
        kart_shadow_check(obj, keep->ground);
    }
    keep->lastX = obj->trans.x_position;
    keep->lastZ = obj->trans.z_position;
    keep->lastFrame = sKartShadowFrame;
}
#endif

/**
 * Updates shadow and water effect properties for each relevant object in the scene.
 * The first argument decides whether to update shadows for static objects or moving objects.
 * In multiplayer, only important objects get shadows.
 */
void shadow_update(s32 group, s32 waterGroup, s32 updateRate) {
    s32 objIndex;
    s32 objectCount;
    Object *obj;
    ObjectHeader *objHeader;
    f32 dist;
    s32 radius;
    s32 numViewports;
    Object **objects;
    s32 skipShading;
    TextureHeader *waterTex;
    ShadowData *shadow;
    WaterEffect *waterEffect;
    s32 playerIndex;

    gShadowIndex = gShadowHeapFlip;
    if (group == SHADOW_SCENERY) {
        gShadowIndex += FRAME_BUFFERS;
    }
    gCurrShadowTris = (Triangle *) gShadowHeapTris[gShadowIndex];
    gCurrShadowVerts = (Vertex *) gShadowHeapVerts[gShadowIndex];
    gCurrShadowHeapData = (ShadowHeapProperties *) gShadowHeapData[gShadowIndex];
    gShadowTail = 0;
    gNewShadowTriCount = 0;
    gNewShadowVtxCount = 0;
    numViewports = cam_get_viewport_layout();
    objects = objGetObjList(&objIndex, &objectCount);
#ifdef TARGET_PORT
    // v31 (DKR_SHADOW_QUICK): an object with neither a shadow nor a water effect is passed over before its flags and
    // header are read (nothing below touches it then: most objects in a race), instead of after.
    s32 portQuick = plat_switch("DKR_SHADOW_QUICK", 1) != 0;
    sPortClipOnce = plat_switch("DKR_SHADOW_CLIP_ONCE", 1) != 0;
    if (group == SHADOW_ACTORS) {
        sKartShadowAlt = port_kart_shadow_alt();
        sKartShadowFrame++;
    }
    sShadowStill = group == SHADOW_ACTORS && port_shadow_still(); // (The scenery's are cut once, at the level's start)
    sPortShc = group == SHADOW_ACTORS && port_shadow_count_begin(); // (The scenery's group: at a level's start only)
    unsigned long long portShcStart = sPortShc ? port_shadow_clock() : 0;
#endif
    while (objIndex < objectCount) {
        obj = objects[objIndex];
#ifdef TARGET_PORT
        // DKR_OBJ_LISTS: neither when the updates looked (port_obj_gather): passed over without reading the object.
        if (gPortObjUpd.count) {
            s32 next = port_obj_up(&gPortObjUpd, objIndex, objectCount, PORT_OBJ_GROUND);
            if (gPortObjClsCheck && objIndex < next && port_obj_skip_wrong(obj, PORT_OBJ_GROUND)) {
                next = objIndex;
            } else if (gPortObjClsCheck && objIndex < next) {
                next = objIndex + 1; // (One at a time, each one looked at)
            }
            if (next != objIndex) {
                objIndex = next;
                continue;
            }
            next = port_obj_up(&gPortObjUpd, objIndex + 1, objectCount, PORT_OBJ_GROUND);
            if (gPortObjPrefetch && next < objectCount) {
                PORT_PREFETCH_ONE(objects, next);
            }
        } else {
            PORT_PREFETCH_OBJS(objects, objIndex, objectCount);
        }
        if (portQuick && obj->shadow == NULL && obj->waterEffect == NULL) {
            objIndex += 1;
            continue;
        }
#endif
        objHeader = obj->header;
        waterEffect = obj->waterEffect;
        shadow = obj->shadow;
        objIndex += 1;
        if ((obj->trans.flags & OBJ_FLAGS_PARTICLE)) {
            continue;
        }
        if (shadow != NULL && shadow->scale > 0.0f && group == objHeader->shadowGroup) {
            shadow->meshStart = -1;
        }
        if (obj->trans.flags & OBJ_FLAGS_INVISIBLE) {
            shadow = NULL;
        }
        if ((shadow != NULL && objHeader->shadowGroup == SHADOW_ACTORS) ||
            (waterEffect != NULL && objHeader->waterEffectGroup == SHADOW_ACTORS)) {
            dist = get_distance_to_active_camera(obj->trans.x_position, obj->trans.y_position, obj->trans.z_position);
        } else {
            dist = 0;
        }
        if (shadow != NULL && shadow->scale > 0.0f && group == objHeader->shadowGroup) {
            gShadowOpacity = 1.0f;
            shadow->meshStart = -1;
            skipShading = FALSE;
            // Multiplayer
            if (objHeader->shadowGroup == SHADOW_ACTORS && numViewports >= TWO_PLAYERS &&
                numViewports <= FOUR_PLAYERS) {
                if (obj->behaviorId == BHV_RACER) {
                    playerIndex = obj->racer->playerIndex;
                    if (playerIndex != PLAYER_COMPUTER) {
                        shadow_generate(obj, FALSE);
                        skipShading = TRUE;
                    }
                } else if (obj->behaviorId == BHV_WEAPON) {
                    shadow_generate(obj, FALSE);
                    skipShading = TRUE;
                }
            } else { // Single Player
                radius = objHeader->shadowFadeMin;
                if (dist < radius) {
                    if (objHeader->shadowFadeMax < dist) {
                        gShadowOpacity = (radius - dist) / (radius - objHeader->shadowFadeMax);
                    }
                    shadow_generate(obj, FALSE);
                    skipShading = TRUE;
                }
            }
            if (skipShading == FALSE && obj->shading != NULL) {
#ifdef TARGET_PORT
                if (sPortShc) {
                    unsigned long long portT = port_shadow_clock();
                    func_8002DE30(obj);
                    port_shadow_add(PORT_SHC_PROBES, 1);
                    port_shadow_time(PORT_SHC_T_PROBES, port_shadow_clock() - portT);
                } else
#endif
                func_8002DE30(obj);
            }
        }
        if (waterEffect != NULL && waterEffect->scale > 0.0f && waterGroup == objHeader->waterEffectGroup) {
            waterEffect->meshStart = -1;
            gShadowOpacity = 1.0f;
            waterTex = waterEffect->texture;
            if (waterTex != NULL && updateRate && waterTex->numOfTextures != 0x100) {
#ifdef TARGET_PORT
                // Splash/wake animation: one step per 30 fps frame, split over the two 60 fps frames.
                waterEffect->textureFrame += gPortHalfStep ? (PORT_TICK() ? waterEffect->animationSpeed -
                                                                                waterEffect->animationSpeed / 2
                                                                          : waterEffect->animationSpeed / 2)
                                                           : waterEffect->animationSpeed;
#else
                waterEffect->textureFrame += waterEffect->animationSpeed;
#endif
                while (waterTex->numOfTextures < waterEffect->textureFrame) {
                    waterEffect->textureFrame -= waterTex->numOfTextures;
                }
            }

            // Multiplayer
            if (objHeader->shadowGroup == SHADOW_ACTORS && numViewports >= TWO_PLAYERS &&
                numViewports <= FOUR_PLAYERS) {
                if (obj->behaviorId == BHV_RACER) {
                    playerIndex = obj->racer->playerIndex;
                    if (playerIndex != PLAYER_COMPUTER) {
                        shadow_generate(obj, TRUE);
                    }
                } else if (obj->behaviorId == BHV_WEAPON) {
                    shadow_generate(obj, TRUE);
                }
            } else { // Single Player
                if (dist < objHeader->shadowFadeMin) {
                    if (objHeader->shadowFadeMax < dist) {
                        gShadowOpacity =
                            (objHeader->shadowFadeMin - dist) / (objHeader->shadowFadeMin - objHeader->shadowFadeMax);
                    }
                    shadow_generate(obj, TRUE);
                }
            }
        }
    }
    gCurrShadowHeapData[gShadowTail].triCount = gNewShadowTriCount;
    gCurrShadowHeapData[gShadowTail].vtxCount = gNewShadowVtxCount;
#ifdef TARGET_PORT
    if (sPortShc) {
        port_shadow_update_done(port_shadow_clock() - portShcStart);
        sPortShc = FALSE;
    }
#endif
}

void func_8002DE30(Object *obj) {
    s32 sp94;
    s32 sp90;
    s32 blockId;
    s32 var_t3;
    s32 k;
    u32 batchFlags;
    s32 foundResult;
    s32 i;
    LevelModelSegment *block;
    Triangle *triangle;
    Vertex *vertices;
    s32 minYPos;
    s32 maxYPos;
    s32 j;

    sp94 = (s32) obj->trans.y_position + obj->header->unk44;
    sp90 = (s32) obj->trans.y_position + obj->header->unk42;
    blockId = obj->segmentID;
    foundResult = FALSE;
    if (blockId != -1) {
        var_t3 = compute_grid_overlap_mask(&gCurrentLevelModel->segmentsBoundingBoxes[blockId],
                                           obj->trans.x_position - 16.0f, obj->trans.z_position - 16.0f,
                                           obj->trans.x_position + 16.0f, obj->trans.z_position + 16.0f);
        block = &gCurrentLevelModel->segments[blockId];
#ifdef TARGET_PORT
        const u64 *portCells = port_cells_segment_maps(gCurrentLevelModel, block);
        u64 portNeed = port_cells_any(var_t3);
#endif
        for (i = 0; i < block->numberOfBatches && !foundResult; i++) {
#ifdef TARGET_PORT
            if (PORT_CELLS_SKIP(portCells, i, portNeed)) {
                continue;
            }
#endif
            if (!(block->batches[i].flags & (RENDER_HIDDEN | RENDER_DECAL | RENDER_WATER | RENDER_NO_SHADOW))) {
                batchFlags = (block->batches[i].flags >> 19) & 7;
                vertices = &block->vertices[block->batches[i].verticesOffset];
                for (j = block->batches[i].facesOffset; j < block->batches[i + 1].facesOffset && !foundResult; j++) {
                    blockId = block->unk10[j] & var_t3;
                    if (blockId) {}
                    if (((block->unk10[j] & var_t3) & 0xFF) && ((block->unk10[j] & var_t3) & 0xFF00)) {
                        triangle = &block->triangles[j];
                        minYPos = vertices[triangle->verticesArray[1]].y;
                        maxYPos = minYPos;
                        for (k = 1; k < 3; k++) {
                            if (vertices[triangle->verticesArray[k + 1]].y < minYPos) {
                                minYPos = vertices[triangle->verticesArray[k + 1]].y;
                            } else if (maxYPos < vertices[triangle->verticesArray[k + 1]].y) {
                                maxYPos = vertices[triangle->verticesArray[k + 1]].y;
                            }
                        }
                        if (maxYPos >= sp90 && sp94 >= minYPos) {
                            if (tri2d_xz_contains_point(obj->trans.x_position, obj->trans.z_position,
                                                        (Vec3s *) &vertices[triangle->verticesArray[1]],
                                                        (Vec3s *) &vertices[triangle->verticesArray[2]],
                                                        (Vec3s *) &vertices[triangle->verticesArray[3]])) {
                                foundResult = TRUE;
                                obj->shading->unk0 += (((1.0f - D_800DC884[batchFlags]) - obj->shading->unk0) * PORT_LERP(0.2)); //!@Delta
                            }
                        }
                    }
                }
            }
        }
    }
}

/**
 * Generate shadow geometry for an object.
 * Handles water effects too, isWater is true.
 */
#ifdef TARGET_PORT
/* P74 DKR_SHADOW_COUNT: each shadow or water effect generated, counted and timed whole. */
void shadow_generate(Object *obj, s32 isWater) {
    unsigned long long portT;
    if (!sPortShc) {
        shadow_generate_kept(obj, isWater);
        return;
    }
    portT = port_shadow_clock();
    shadow_generate_kept(obj, isWater);
    port_shadow_add(isWater ? PORT_SHC_WATER : PORT_SHC_SHADOWS, 1);
    port_shadow_time(PORT_SHC_T_GENERATE, port_shadow_clock() - portT);
}
static void shadow_generate_inner(Object *obj, s32 isWater) {
#else
void shadow_generate(Object *obj, s32 isWater) {
#endif
    f32 dist;
    s32 yPos;
    f32 xPos;
    f32 zPos;
    UNUSED s32 *pad;
    s32 cheats;
    s32 inSegs[28];
    s32 i;
    s32 segs;
    f32 character_scale;
    s32 test;

    yPos = obj->trans.y_position;
    character_scale = 1.0f;
    if (obj->behaviorId == BHV_RACER) {
        cheats = get_filtered_cheats();
        if (cheats & CHEAT_BIG_CHARACTERS) {
            character_scale = 1.4f;
        } else if (cheats & CHEAT_SMALL_CHARACTERS) {
            character_scale = 0.714f;
        }
    }

    gNewShadowObj = obj;
    D_8011D0C8 = 2.0f;

    if (isWater) {
        D_8011D0B8 = 0;
        obj->waterEffect->meshStart = gShadowTail;
        gNewShadowTexture = set_animated_texture_header(obj->waterEffect->texture, obj->waterEffect->textureFrame << 8);
        gNewShadowY2 = obj->header->shadowTop + yPos;
        gNewShadowY1 = obj->header->shadowBottom + yPos;
        if (gWaveBlockCount == 0 || cam_get_viewport_layout() < VIEWPORT_LAYOUT_2_PLAYERS) {
            D_8011D0C8 = 0;
        }
        gNewShadowScale = (obj->waterEffect->scale * character_scale);
        gNewShadowWidth = gNewShadowScale * 10.0f;
        gNewShadowLength = gNewShadowScale * 10.0f;
        D_8011D0F0 = -1.0f;
    } else {
        obj->shadow->meshStart = gShadowTail;
        gNewShadowTexture = obj->shadow->texture;
        gNewShadowY2 = obj->header->unk44 + yPos;
        gNewShadowY1 = obj->header->unk42 + yPos;
        if (obj->behaviorId != BHV_RACER) {
            dist = obj->distanceToCamera;
            if (dist < 0.0) {
                dist = -dist;
            }
            dist -= 512.0;
            if (dist < 0.0) {
                dist = 0.0;
            }
            if (dist > 1024.0) {
                dist = 1024.0;
            }
            D_8011D0C8 += (dist * 0.005f);
        }
        gNewShadowScale = (obj->shadow->scale * character_scale);
        gNewShadowWidth = gNewShadowScale * 10.0f;
        gNewShadowLength = gNewShadowScale * 10.0f;
        D_8011D0E4 = 4.0f * gNewShadowWidth * gNewShadowLength;
#ifdef TARGET_PORT
        if (sShadowBox != NULL) {
            D_8011D0E4 = (sShadowBox[2] - sShadowBox[0]) * (sShadowBox[3] - sShadowBox[1]);
        }
#endif
        D_8011D0F0 = (obj->header->unk42 * 0.125f);
        if (D_8011D0F0 < 0.0f) {
            D_8011D0F0 = -D_8011D0F0;
        }
        D_8011D0F4 = (7.0f * D_8011D0F0);
        D_8011D0D0 = -0x8000;
    }
    gNewShadowScale = 144.0f / gNewShadowScale;
    xPos = gNewShadowObj->trans.x_position;
    zPos = gNewShadowObj->trans.z_position;
#ifdef TARGET_PORT
    if (sShadowBox != NULL) {
        segs = get_inside_segment_count_xyz(inSegs, sShadowBox[0], gNewShadowY1, sShadowBox[1], sShadowBox[2],
                                            gNewShadowY2, sShadowBox[3]);
    } else
#endif
        segs = get_inside_segment_count_xyz(inSegs, (xPos - gNewShadowWidth), gNewShadowY1, (zPos - gNewShadowLength),
                                            (xPos + gNewShadowWidth), gNewShadowY2, (zPos + gNewShadowLength));
    D_8011C230 = 0;
    D_8011B118 = 0;
    for (i = 0; i < ARRAY_COUNT(D_8011B320); i++) {
        D_8011B320[i] = 0;
    }
    D_8011D0E8 = -1;
    D_8011D0EC = -1;
    for (i = 0; i < segs; i++) {
        if (inSegs[i] >= 0) {
            if (isWater && (gCurrentLevelModel->segments[inSegs[i]].hasWaves != 0) && (gWaveBlockCount != 0)) {
#ifdef TARGET_PORT
                if (sPortShc) {
                    unsigned long long portT = port_shadow_clock();
                    func_8002EEEC(inSegs[i]);
                    port_shadow_add(PORT_SHC_WAVE_SEGS, 1);
                    port_shadow_time(PORT_SHC_T_WAVES, port_shadow_clock() - portT);
                } else
#endif
                func_8002EEEC(inSegs[i]);
            } else {
#ifdef TARGET_PORT
                if (sShadowBox != NULL) {
                    test = compute_grid_overlap_mask(&gCurrentLevelModel->segmentsBoundingBoxes[inSegs[i]],
                                                     sShadowBox[0], sShadowBox[1], sShadowBox[2], sShadowBox[3]);
                } else
#endif
                    test = compute_grid_overlap_mask(&gCurrentLevelModel->segmentsBoundingBoxes[inSegs[i]],
                                                     (obj->trans.x_position - gNewShadowWidth),  // x1
                                                     (obj->trans.z_position - gNewShadowLength), // z1
                                                     (obj->trans.x_position + gNewShadowWidth),  // x2
                                                     (obj->trans.z_position + gNewShadowLength)  // z2
                    );
#ifdef TARGET_PORT
                if (sPortShc) {
                    port_shadow_add(PORT_SHC_SEGS, 1);
                }
#endif
                func_8002E904(&gCurrentLevelModel->segments[inSegs[i]], test, isWater);
            }
        }
    }
    if (D_8011C230 > 0) {
#ifdef TARGET_PORT
        unsigned long long portT = sPortShc ? port_shadow_clock() : 0;
#endif
        if ((obj->shading != NULL) && isWater == FALSE) {
            obj->shading->unk0 = func_8002FA64();
        }
        func_8002F2AC();
        func_8002F440();
#ifdef TARGET_PORT
        if (sPortShc) {
            port_shadow_time(PORT_SHC_T_BUILD, port_shadow_clock() - portT);
        }
#endif
    }
    if (isWater == FALSE) {
        obj->shadow->meshEnd = gShadowTail;
    } else {
        obj->waterEffect->meshEnd = gShadowTail;
    }
}

void func_8002E904(LevelModelSegment *arg0, s32 arg1, s32 arg2) {
    unk8011C8B8 sp100[8];
    Vec2f spD0[4];
    s32 spAC;
    Triangle *triangles;
    s32 nextFacesOffset;
    Vertex *vertices;
    s32 yPos;
    s32 minY;
    s32 foundIndex;
    s32 maxY;
    s32 temp_t6;
    s32 sp88;
    s32 someCount;
    s32 i2;
    s32 i;
    s32 curFacesOffset;

    spD0[0].x = gNewShadowObj->trans.x_position + gNewShadowWidth;
    spD0[0].y = gNewShadowObj->trans.z_position + gNewShadowLength;
    spD0[1].x = gNewShadowObj->trans.x_position - gNewShadowWidth;
    spD0[1].y = gNewShadowObj->trans.z_position + gNewShadowLength;
    spD0[2].x = gNewShadowObj->trans.x_position - gNewShadowWidth;
    spD0[2].y = gNewShadowObj->trans.z_position - gNewShadowLength;
    spD0[3].x = gNewShadowObj->trans.x_position + gNewShadowWidth;
    spD0[3].y = gNewShadowObj->trans.z_position - gNewShadowLength;
#ifdef TARGET_PORT
    if (sShadowBox != NULL) {
        spD0[0].x = spD0[3].x = sShadowBox[2];
        spD0[0].y = spD0[1].y = sShadowBox[3];
        spD0[1].x = spD0[2].x = sShadowBox[0];
        spD0[2].y = spD0[3].y = sShadowBox[1];
    }
#endif

#ifdef TARGET_PORT
    const u64 *portCells = port_cells_segment_maps(gCurrentLevelModel, arg0);
    u64 portNeed = port_cells_any(arg1);
#endif
    for (spAC = 0; spAC < arg0->numberOfBatches; spAC++) {
#ifdef TARGET_PORT
        if (PORT_CELLS_SKIP(portCells, spAC, portNeed)) {
            continue;
        }
#endif
        if ((arg2 && (arg0->batches[spAC].flags & RENDER_WATER)) ||
            (!arg2 && !(arg0->batches[spAC].flags & FLAGS_8002E904))) {
            curFacesOffset = arg0->batches[spAC].facesOffset;
            nextFacesOffset = arg0->batches[spAC + 1].facesOffset;
            vertices = &arg0->vertices[arg0->batches[spAC].verticesOffset];
            sp88 = (arg0->batches[spAC].flags >> 0x13) & 7;
#ifdef TARGET_PORT
            if (sPortShc) {
                port_shadow_add(PORT_SHC_TRIS, nextFacesOffset - curFacesOffset);
            }
#endif
            for (; curFacesOffset < nextFacesOffset; curFacesOffset++) {
                if (((arg0->unk10[curFacesOffset] & arg1) & 0xFF) && ((arg0->unk10[curFacesOffset] & arg1) & 0xFF00)) {
#ifdef TARGET_PORT
                    if (sPortShc) {
                        port_shadow_add(PORT_SHC_TRIS_MASK, 1);
                    }
#endif
                    triangles = &arg0->triangles[curFacesOffset];
                    maxY = minY = vertices[triangles->verticesArray[1]].y;
                    for (i = 1; i < 3; i++) {
                        yPos = vertices[triangles->verticesArray[i + 1]].y;
                        if (yPos < minY) {
                            minY = yPos;
                        } else if (maxY < yPos) {
                            maxY = yPos;
                        }
                    }
                    if (gNewShadowY2 >= minY) {
                        if (maxY >= gNewShadowY1) {
#ifdef TARGET_PORT
                            if (sPortShc) {
                                port_shadow_add(PORT_SHC_TRIS_Y, 1);
                            }
#endif
                            for (i = 0; i < 3; i++) {
                                sp100[i].x = vertices[triangles->verticesArray[i + 1]].x;
                                sp100[i].z = vertices[triangles->verticesArray[i + 1]].z;
                                sp100[i].unkC_union.s.unkE = -1;
                            }
                            // @note while the cast to Vec4f is incorrect, func_8002FD74 x uses unk0 and z which
                            // are both floats so this is fine as the size is the same
                            if (func_8002FD74(spD0[2].x, spD0[2].y, spD0[0].x, spD0[0].y, 3, (Vec4f *) sp100) != 0) {
#ifdef TARGET_PORT
                                unsigned long long portT = 0;
                                if (sPortShc) {
                                    port_shadow_add(PORT_SHC_TRIS_BOX, 1);
                                    portT = port_shadow_clock();
                                }
#endif
                                temp_t6 = arg0->collisionFacets[curFacesOffset].basePlaneIndex * 4;
                                D_8011D0BC = (unk8011C8B8 *) &(arg0->collisionPlanes)[temp_t6];
                                if (arg0->collisionPlanes[temp_t6 + 1] != 0) {
#ifdef TARGET_PORT
                                    if (sPortShc) {
                                        port_shadow_add(PORT_SHC_TRIS_CLIPPED, 1);
                                    }
#endif
                                    if (D_8011D0F0 > 0.0f) {
                                        func_800304C8(sp100);
                                    }
#ifdef TARGET_PORT
                                    if (sShadowBox != NULL && shadow_lists_full()) {
                                        sShadowBoxFull = TRUE;
                                        return;
                                    }
#endif
                                    someCount = func_8002FF6C(3, sp100, 4, spD0);
                                    if (someCount >= 3) {
                                        D_8011C238[D_8011C230].unk1 = 0;
                                        for (i2 = 0; i2 < someCount; i2++) {
                                            if (sp100[i2].unkC_union.s.unkE < 0) {
                                                foundIndex = -1;
                                                i = 0;
                                                while ((i < D_8011B118) && (foundIndex == -1)) {
                                                    if ((D_8011B120[i].x == sp100[i2].x) &&
                                                        (D_8011B120[i].z == sp100[i2].z)) {
                                                        foundIndex = i;
                                                    }
                                                    i++;
                                                }
                                                if (foundIndex == -1) {
                                                    D_8011B120[D_8011B118].x = sp100[i2].x;
                                                    D_8011B120[D_8011B118].unkC = D_8011D0BC;
                                                    D_8011B120[D_8011B118].z = sp100[i2].z;
                                                    D_8011C238[D_8011C230].unk2[i2] = D_8011B118++;
                                                } else {
                                                    D_8011C238[D_8011C230].unk2[i2] = foundIndex;
                                                }
                                            } else {
                                                D_8011C238[D_8011C230].unk2[i2] = sp100[i2].unkC_union.s.unkE;
                                                D_8011C238[D_8011C230].unk1 |= 1 << i2;
                                            }
                                        }
                                        D_8011C238[D_8011C230].unk0 = someCount;
                                        D_8011C238[D_8011C230].unkA = sp88;
                                        D_8011C230 += 1;
                                        if ((D_8011D0E8 >= 0) && (sp88 != D_8011D0E8)) {
                                            D_8011D0EC = 0;
                                        }
                                        D_8011D0E8 = sp88;
#ifdef TARGET_PORT
                                        if (sPortShc) {
                                            port_shadow_add(PORT_SHC_TRIS_EMITTED, 1);
                                            port_shadow_add(PORT_SHC_CORNERS, someCount);
                                        }
#endif
                                    }
                                }
#ifdef TARGET_PORT
                                if (sPortShc) {
                                    port_shadow_time(PORT_SHC_T_CLIP, port_shadow_clock() - portT);
                                }
#endif
                            }
                        }
                    }
                }
            }
        }
    }
}

// Handles water shadow generation?
void func_8002EEEC(s32 arg0) {
    unk8011C8B8 spA8[8];
    Vec2f sp88[4];
    s32 var_v0;
    s32 var_a0;
    s32 var_a1;
    s32 temp_v0;
    s32 temp_v0_3;
    s32 var_s4;
    s32 var_t1;
    s32 var_v1;
    s32 tempIdx;

    sp88[0].x = gNewShadowObj->trans.x_position + gNewShadowWidth;
    sp88[0].y = gNewShadowObj->trans.z_position + gNewShadowLength;
    sp88[1].x = gNewShadowObj->trans.x_position - gNewShadowWidth;
    sp88[1].y = gNewShadowObj->trans.z_position + gNewShadowLength;
    sp88[2].x = gNewShadowObj->trans.x_position - gNewShadowWidth;
    sp88[2].y = gNewShadowObj->trans.z_position - gNewShadowLength;
    sp88[3].x = gNewShadowObj->trans.x_position + gNewShadowWidth;
    sp88[3].y = gNewShadowObj->trans.z_position - gNewShadowLength;
    // clang-format off
    temp_v0 = func_800BDC80(
        arg0, D_8011C3B8, &D_8011C8B8[D_8011D0B8],
        sp88[2].x, sp88[2].y,
        sp88[0].x, sp88[0].y
    );
    // clang-format on

    for (var_s4 = 0; var_s4 < temp_v0; var_s4++) {
        var_a0 = D_8011C3B8[var_s4].y1;
        var_a1 = D_8011C3B8[var_s4].y1;
        if (D_8011C3B8[var_s4].y2 < var_a0) {
            var_a0 = D_8011C3B8[var_s4].y2;
        } else if (var_a1 < D_8011C3B8[var_s4].y2) {
            var_a1 = D_8011C3B8[var_s4].y2;
        }
        if (D_8011C3B8[var_s4].y3 < var_a0) {
            var_a0 = D_8011C3B8[var_s4].y3;
        } else if (var_a1 < D_8011C3B8[var_s4].y3) {
            var_a1 = D_8011C3B8[var_s4].y3;
        }
        if (gNewShadowY2 >= var_a0) {
            if (var_a1 >= gNewShadowY1) {
                spA8[0].x = D_8011C3B8[var_s4].x1;
                spA8[0].z = D_8011C3B8[var_s4].z1;
                spA8[1].x = D_8011C3B8[var_s4].x2;
                spA8[1].z = D_8011C3B8[var_s4].z2;
                spA8[2].x = D_8011C3B8[var_s4].x3;
                spA8[2].z = D_8011C3B8[var_s4].z3;

                for (var_v0 = 0; var_v0 != 3; var_v0++) {
                    spA8[var_v0].unkC_union.s.unkE = -1;
                }

                D_8011D0BC = &D_8011C8B8[D_8011D0B8 + var_s4];
                temp_v0_3 = func_8002FF6C(3, spA8, 4, sp88);
                if (temp_v0_3 >= 3) {
                    tempIdx = D_8011C230;
                    D_8011C238[tempIdx].unk1 = 0;
                    for (var_t1 = 0; var_t1 < temp_v0_3; var_t1++) {
                        if (spA8[var_t1].unkC_union.s.unkE < 0) {
                            var_a1 = -1;
                            var_v1 = 0;
                            while (var_v1 < D_8011B118 && var_a1 == -1) {
                                if ((D_8011B120[var_v1].x == spA8[var_t1].x) &&
                                    (D_8011B120[var_v1].z == spA8[var_t1].z)) {
                                    var_a1 = var_v1;
                                }
                                var_v1++;
                            }
                            if (var_a1 == -1) {
                                D_8011B120[D_8011B118].x = spA8[var_t1].x;
                                D_8011B120[D_8011B118].unkC = D_8011D0BC;
                                D_8011B120[D_8011B118].z = spA8[var_t1].z;
                                D_8011C238[tempIdx].unk2[var_t1] = D_8011B118++;
                            } else {
                                D_8011C238[tempIdx].unk2[var_t1] = var_a1;
                            }
                        } else {
                            D_8011C238[tempIdx].unk2[var_t1] = spA8[var_t1].unkC_union.s.unkE;
                            D_8011C238[tempIdx].unk1 |= 1 << var_t1;
                        }
                    }
                    D_8011C230 = tempIdx + 1;
                    D_8011C238[tempIdx].unk0 = temp_v0_3;
                }
            }
        }
    }

    D_8011D0B8 += temp_v0;
}

void func_8002F2AC(void) {
    f32 temp_f12;
    f32 temp_f16;
    unk8011C8B8 *var_v0;
    s32 i, j, k;
    unk8011B330 *curr;

    for (i = 0; i < D_8011B118; i++) {
        var_v0 = D_8011B120[i].unkC;
        temp_f16 = D_8011B120[i].x * var_v0->x;
        temp_f12 = D_8011B120[i].z * var_v0->z;
        D_8011B120[i].y = (f32) (-(temp_f16 + temp_f12 + var_v0->unkC_union.w) / var_v0->y);
    }

    for (i = 0; i < ARRAY_COUNT(D_8011B320); i++) {
        for (j = 0, k = i * sizeof(unk8011B330); j < D_8011B320[i]; j++, k++) {
            var_v0 = D_8011B330[k].unkC;
            temp_f16 = D_8011B330[k].x * var_v0->x;
            temp_f12 = D_8011B330[k].z * var_v0->z;
            D_8011B330[k].y = (f32) (-(temp_f16 + temp_f12 + var_v0->unkC_union.w) / var_v0->y);
        }
    }
}

void func_8002F440(void) {
    s32 spAC;
    s32 var_t0;
    Triangle *tri;
    Vertex *vert;
    s32 alpha;
#ifdef AVOID_UB
    // A clipped polygon can have up to 8 vertices (unk8011C238.unk2).
    s16 sp90[8];
    s32 var_s2;
    s16 sp80[8];
#else
    s16 sp90[6];
    s32 var_s2;
    s16 sp80[6];
#endif
    f32 temp_f18;
    f32 yRotCos;
    f32 yRotSin;
    f32 zDiff;
    f32 someY;
    f32 scale;
    f32 xDiff;
    s32 i;
    UNUSED s32 pad;

    alpha = 255;
    yRotSin = sins_f(gNewShadowObj->trans.rotation.y_rotation);
    yRotCos = coss_f(gNewShadowObj->trans.rotation.y_rotation);
    temp_f18 = gNewShadowTexture->width * 16;
    scale = ((gNewShadowTexture->width * 16) / gNewShadowWidth);
    scale *= 1.4142f;
    if (D_8011D0F0 > 0.0f) {
        someY = gNewShadowObj->trans.y_position - D_8011D0D0;
        if (D_8011D0F0 < someY) {
            alpha = 255;
            alpha -= (s32) ((255 * (someY - D_8011D0F0)) / D_8011D0F4);
            if (alpha < 0) {
                alpha = 0;
            }
        }
        if (someY > 0.0f) {
            scale *= 1.0f + (0.005f * someY);
        }
    }
    alpha *= gShadowOpacity;
    var_s2 = 25;
    for (spAC = 0; spAC < D_8011C230; spAC++) {
        if ((D_8011C238[spAC].unk0 + var_s2) >= 24) {
            gCurrShadowHeapData[gShadowTail].texture = gNewShadowTexture;
            gCurrShadowHeapData[gShadowTail].triCount = gNewShadowTriCount;
            gCurrShadowHeapData[gShadowTail].vtxCount = gNewShadowVtxCount;
            gShadowTail++;
            var_s2 = 0;
        }
        var_t0 = D_8011C238[spAC].unk1;

        for (i = 0; i < D_8011C238[spAC].unk0; i++) {
            vert = &gCurrShadowVerts[gNewShadowVtxCount];
            gNewShadowVtxCount++;
            if (var_t0 & 1) {
                vert->x = D_8011B330[D_8011C238[spAC].unk2[i]].x;
                xDiff = D_8011B330[D_8011C238[spAC].unk2[i]].x - gNewShadowObj->trans.x_position;
                vert->y = (D_8011B330[D_8011C238[spAC].unk2[i]].y + D_8011D0C8);
                vert->z = D_8011B330[D_8011C238[spAC].unk2[i]].z;
                zDiff = D_8011B330[D_8011C238[spAC].unk2[i]].z - gNewShadowObj->trans.z_position;
            } else {
                vert->x = D_8011B120[D_8011C238[spAC].unk2[i]].x;
                xDiff = D_8011B120[D_8011C238[spAC].unk2[i]].x - gNewShadowObj->trans.x_position;
                vert->y = (D_8011B120[D_8011C238[spAC].unk2[i]].y + D_8011D0C8);
                vert->z = D_8011B120[D_8011C238[spAC].unk2[i]].z;
                zDiff = D_8011B120[D_8011C238[spAC].unk2[i]].z - gNewShadowObj->trans.z_position;
            }
            var_t0 >>= 1;
            vert->r = 255;
            vert->g = 255;
            vert->b = 255;
            vert->a = alpha;
            sp90[i] = F2S16((((xDiff * yRotCos) - (zDiff * yRotSin)) * scale) + temp_f18);
            sp80[i] = F2S16((((zDiff * yRotCos) + (xDiff * yRotSin)) * scale) + temp_f18);
        }

        for (i = 1; i < (D_8011C238[spAC].unk0 - 1); i++) {
            tri = &gCurrShadowTris[gNewShadowTriCount];
            gNewShadowTriCount++;
            tri->flags = 0x40;
            tri->vi0 = var_s2 + i;
            tri->vi1 = var_s2 + i + 1;
            tri->vi2 = var_s2;
            tri->uv0.u = sp90[i];
            tri->uv0.v = sp80[i];
            tri->uv1.u = sp90[i + 1];
            tri->uv1.v = sp80[i + 1];
            tri->uv2.u = sp90[0];
            tri->uv2.v = sp80[0];
        }
        var_s2 += D_8011C238[spAC].unk0;
    }
}

// Transition points between different lighting levels, used by certain objects
f32 func_8002FA64(void) {
    f32 var_f2;
    f32 x0, z0, x1, z1, x2, z2;
    s32 temp_t5;
    s32 var_s2;
    s32 i;

    var_f2 = 0.0f;
    if (D_8011C230 > 0) {
        if (D_8011D0EC != 0) {
            if (D_8011D0E8 > 0) {
                var_f2 = D_800DC884[D_8011D0E8] * D_8011D0E4;
            }
        } else {
            for (i = 0; i < D_8011C230; i++) {
                if (D_8011C238[i].unkA > 0) {
                    temp_t5 = D_8011C238[i].unk1;
                    if (temp_t5 & 1) {
                        x0 = D_8011B330[D_8011C238[i].unk2[0]].x;
                        z0 = D_8011B330[D_8011C238[i].unk2[0]].z;
                    } else {
                        x0 = D_8011B120[D_8011C238[i].unk2[0]].x;
                        z0 = D_8011B120[D_8011C238[i].unk2[0]].z;
                    }
                    temp_t5 >>= 1;
                    if (temp_t5 & 1) {
                        x1 = D_8011B330[D_8011C238[i].unk2[1]].x;
                        z1 = D_8011B330[D_8011C238[i].unk2[1]].z;
                    } else {
                        x1 = D_8011B120[D_8011C238[i].unk2[1]].x;
                        z1 = D_8011B120[D_8011C238[i].unk2[1]].z;
                    }
                    temp_t5 >>= 1;
                    for (var_s2 = 2; var_s2 < D_8011C238[i].unk0; var_s2++) {
                        if (temp_t5 & 1) {
                            x2 = D_8011B330[D_8011C238[i].unk2[var_s2]].x;
                            z2 = D_8011B330[D_8011C238[i].unk2[var_s2]].z;
                        } else {
                            x2 = D_8011B120[D_8011C238[i].unk2[var_s2]].x;
                            z2 = D_8011B120[D_8011C238[i].unk2[var_s2]].z;
                        }
                        temp_t5 >>= 1;
                        var_f2 += area_triangle_2d(x0, z0, x1, z1, x2, z2) * D_800DC884[D_8011C238[i].unkA];
                        x1 = x2;
                        z1 = z2;
                    }
                }
            }
        }

        if (D_8011D0E4 < var_f2) {
            var_f2 = D_8011D0E4 * 0.99f;
        }
    }
    return (D_8011D0E4 - var_f2) / D_8011D0E4;
}

s32 func_8002FD74(f32 x0, f32 z0, f32 x1, f32 x2, s32 count, Vec4f *arg5) {
    if (count > 0) {
        f32 minX = arg5[0].x;
        f32 maxX = arg5[0].x;
        f32 minZ = arg5[0].z;
        f32 maxZ = arg5[0].z;
        s32 i;

        for (i = 1; i < count; i++) {
            if (arg5[i].x < minX) {
                minX = arg5[i].x;
            } else if (maxX < arg5[i].x) {
                maxX = arg5[i].x;
            }
            if (arg5[i].z < minZ) {
                minZ = arg5[i].z;
            } else if (maxZ < arg5[i].z) {
                maxZ = arg5[i].z;
            }
        }

        if ((x0 <= maxX) && (z0 <= maxZ) && (minX <= x1) && (minZ <= x2)) {
            return -1;
        }
    }

    return 0;
}

// arg0 is always 3
// arg1 always has size 8 (that's why spE0 is also of size 8)
// arg2 is always 4
// arg3 always has size 4
s32 func_8002FF6C(s32 arg0, unk8011C8B8 *arg1, s32 arg2, Vec2f *arg3) {
    unk8011C8B8 spE0[8];
    f32 temp_f12;
    f32 temp_f14;
    f32 temp_f16;
    f32 temp_f22;
    f32 temp_f24;
    f32 var_f2;
    s32 var_a1;
    s32 var_v1_3;
    s32 var_a0;
    s32 var_t2;
    UNUSED s32 var_t5;
    s32 var_v0;
    s32 var_v1;
    s32 var_t1;
    s32 var_s2;
    unk8011C8B8 *var_s0;
    unk8011C8B8 *var_s3;
    unk8011C8B8 *swap; // swap var for var_s0 and var_s3

    var_s3 = arg1;
    var_s0 = spE0;
    var_s2 = arg0;
    var_v0 = 0;

    while (var_v0 < arg2 && var_s2 >= 3) {
        var_v1 = var_v0 + 1;
        if (var_v1 >= arg2) {
            var_v1 = 0;
        }

        temp_f12 = arg3[var_v1].y - arg3[var_v0].y;
        temp_f14 = -(arg3[var_v1].x - arg3[var_v0].x);
        if (arg3[var_v0].x < arg3[var_v1].x) {
            var_f2 = (temp_f12 * arg3[var_v0].x) + (arg3[var_v0].y * temp_f14);
            var_f2 = -var_f2;
        } else {
            var_f2 = (temp_f12 * arg3[var_v1].x) + (arg3[var_v1].y * temp_f14);
            var_f2 = -var_f2;
        }

#ifdef TARGET_PORT
        // v31 (DKR_SHADOW_CLIP_ONCE): each corner's side of the edge is worked out once, not as the end of one side
        // and again as the start of the next (the same sum of the same values: the same result).
        s32 portOnce = sPortClipOnce;
        f32 portFirst = 0.0f, portNext = 0.0f;
        if (portOnce && var_s2 > 0) {
            portFirst = portNext = (temp_f12 * var_s3[0].x) + (var_s3[0].z * temp_f14) + var_f2;
        }
#endif
        for (var_t1 = 0, var_t2 = 0; var_t1 < var_s2; var_t1++) {
            var_v1 = var_t1 + 1;
            if (var_v1 >= var_s2) {
                var_v1 = 0;
            }
#ifdef TARGET_PORT
            if (portOnce) {
                temp_f16 = portNext;
                temp_f22 = var_v1 == 0 ? portFirst
                                       : (temp_f12 * var_s3[var_v1].x) + (var_s3[var_v1].z * temp_f14) + var_f2;
                portNext = temp_f22;
            } else
#endif
            {
            temp_f16 = (temp_f12 * var_s3[var_t1].x) + (var_s3[var_t1].z * temp_f14) + var_f2;
            temp_f22 = (temp_f12 * var_s3[var_v1].x) + (var_s3[var_v1].z * temp_f14) + var_f2;
            }
            if ((temp_f16 >= 0.0f && temp_f22 < 0.0f) || (temp_f16 < 0.0f && temp_f22 >= 0.0f)) {
                var_a0 = D_8011B320[var_v0];
                var_a1 = -1;
                var_v1_3 = var_v0 << 5;
                while (var_a0 > 0 && var_a1 < 0) {
                    if ((D_8011B330[var_v1_3].unk10 == var_s3[var_t1].x) &&
                        (D_8011B330[var_v1_3].unk14 == var_s3[var_t1].z) &&
                        (D_8011B330[var_v1_3].unk18 == var_s3[var_v1].x) &&
                        (D_8011B330[var_v1_3].unk1C == var_s3[var_v1].z)) {
                        var_a1 = var_v1_3;
                    } else if ((D_8011B330[var_v1_3].unk10 == var_s3[var_v1].x) &&
                               (D_8011B330[var_v1_3].unk14 == var_s3[var_v1].z) &&
                               (D_8011B330[var_v1_3].unk18 == var_s3[var_t1].x) &&
                               (D_8011B330[var_v1_3].unk1C == var_s3[var_t1].z)) {
                        var_a1 = var_v1_3;
                    }
                    var_a0 -= 1;
                    var_v1_3++;
                }
                if (var_a1 >= 0) {
                    var_s0[var_t2].unkC_union.s.unkE = var_a1;
                    var_s0[var_t2].x = D_8011B330[var_a1].x;
                    var_s0[var_t2].z = D_8011B330[var_a1].z;
                    var_t2++;
                } else {
                    temp_f24 = temp_f16 / (temp_f16 - temp_f22);
                    var_s0[var_t2].x = var_s3[var_t1].x + ((var_s3[var_v1].x - var_s3[var_t1].x) * temp_f24);
                    var_s0[var_t2].z = var_s3[var_t1].z + ((var_s3[var_v1].z - var_s3[var_t1].z) * temp_f24);
                    if (D_8011B320[var_v0] > 0x1F) {
                        D_8011B320[var_v0] = 0x1F;
                    }
                    var_v1_3 = D_8011B320[var_v0] + (var_v0 << 5);
                    D_8011B330[var_v1_3].unk10 = var_s3[var_t1].x;
                    D_8011B330[var_v1_3].unk14 = var_s3[var_t1].z;
                    D_8011B330[var_v1_3].unk18 = var_s3[var_v1].x;
                    D_8011B330[var_v1_3].unk1C = var_s3[var_v1].z;
                    D_8011B330[var_v1_3].x = var_s0[var_t2].x;
                    D_8011B330[var_v1_3].z = var_s0[var_t2].z;
                    D_8011B330[var_v1_3].unkC = D_8011D0BC;
                    D_8011B320[var_v0]++;
                    var_s0[var_t2].unkC_union.s.unkE = var_v1_3;
                    var_t2++;
                }
            }
            if (temp_f22 <= 0.0f) {
                var_s0[var_t2].unkC_union.s.unkE = var_s3[var_v1].unkC_union.s.unkE;
                var_s0[var_t2].x = var_s3[var_v1].x;
                var_s0[var_t2].z = var_s3[var_v1].z;
                var_t2++;
            }
        }
        var_s2 = var_t2;
        var_v0++;

        swap = var_s3;
        var_s3 = var_s0;
        var_s0 = swap;
    }

    if (var_s2 >= 3) {
        if (var_s3 != arg1) {
            for (var_t1 = 0; var_t1 < var_s2; var_t1++) {
                arg1[var_t1].x = var_s3[var_t1].x;
                arg1[var_t1].z = var_s3[var_t1].z;
                arg1[var_t1].unkC_union.s.unkE = var_s3[var_t1].unkC_union.s.unkE;
            }
        }
    } else {
        var_s2 = 0;
    }
    return var_s2;
}

void func_800304C8(unk8011C8B8 arg0[3]) {
    f32 diff;
    f32 shadowX;
    f32 shadowZ;
    f32 var_f6;
    f32 var_f8;
    f32 var_f10;
    s32 found1;
    s32 found2;
    s32 found3;

    found1 = FALSE;
    found2 = FALSE;
    found3 = FALSE;

    shadowX = gNewShadowObj->trans.x_position;
    shadowZ = gNewShadowObj->trans.z_position;

    diff = (shadowX - arg0[0].x) * (arg0[1].z - arg0[0].z) - (arg0[1].x - arg0[0].x) * (shadowZ - arg0[0].z);
    if (diff >= 0.0f) {
        found1 = TRUE;
    }

    diff = (shadowX - arg0[1].x) * (arg0[2].z - arg0[1].z) - (arg0[2].x - arg0[1].x) * (shadowZ - arg0[1].z);
    if (diff >= 0.0f) {
        found2 = TRUE;
    }

    if (found1 != found2) {
        return;
    }

    diff = (shadowX - arg0[2].x) * (arg0[0].z - arg0[2].z) - (arg0[0].x - arg0[2].x) * (shadowZ - arg0[2].z);
    if (diff >= 0.0f) {
        found3 = TRUE;
    }
    if (found2 != found3) {
        return;
    }

    diff = -(D_8011D0BC->x * shadowX + D_8011D0BC->z * shadowZ + D_8011D0BC->unkC_union.w) / D_8011D0BC->y;
    if (D_8011D0D0 < diff) {
        D_8011D0D0 = diff;
    }
}

/**
 * Instantly update current fog properties.
 * Official Name: trackSetFog
 */
void set_fog(s32 fogIdx, s16 near, s16 far, u8 red, u8 green, u8 blue) {
    s32 tempNear;
    FogData *fogData;

    fogData = &gFogData[fogIdx];

    if (far < near) {
        tempNear = near;
        near = far;
        far = tempNear;
    }

    if (far > 1023) {
        far = 1023;
    }
    if (near >= far - 5) {
        near = far - 5;
    }

    fogData->addFog.near = 0;
    fogData->addFog.far = 0;
    fogData->addFog.r = 0;
    fogData->addFog.g = 0;
    fogData->addFog.b = 0;
    fogData->fog.r = red << 16;
    fogData->fog.g = green << 16;
    fogData->fog.b = blue << 16;
    fogData->fog.near = near << 16;
    fogData->fog.far = far << 16;
    fogData->intendedFog.r = red;
    fogData->intendedFog.g = green;
    fogData->intendedFog.b = blue;
    fogData->intendedFog.near = near;
    fogData->intendedFog.far = far;
    fogData->switchTimer = 0;
    fogData->fogChanger = NULL;
}

/**
 * Writes the current fog settings to the arguments.
 * Pre-shifts the data, so the raw values are correct.
 * Official Name: trackGetFog
 */
void get_fog_settings(s32 playerID, s16 *near, s16 *far, u8 *r, u8 *g, u8 *b) {
    *near = gFogData[playerID].fog.near >> 16;
    *far = gFogData[playerID].fog.far >> 16;
    *r = gFogData[playerID].fog.r >> 16;
    *g = gFogData[playerID].fog.g >> 16;
    *b = gFogData[playerID].fog.b >> 16;
}

/**
 * Sets the fog of the player ID to the default values.
 * Current fog attributes are rightshifted 16 bytes.
 * Official Name: trackSetFogOff
 */
void reset_fog(s32 playerID) {
    gFogData[playerID].addFog.near = 0;
    gFogData[playerID].addFog.far = 0;
    gFogData[playerID].addFog.r = 0;
    gFogData[playerID].addFog.g = 0;
    gFogData[playerID].addFog.b = 0;
    gFogData[playerID].fog.near = 1018 << 16;
    gFogData[playerID].fog.far = 1023 << 16;
    gFogData[playerID].intendedFog.r = gFogData[playerID].fog.r >> 16;
    gFogData[playerID].intendedFog.g = gFogData[playerID].fog.g >> 16;
    gFogData[playerID].intendedFog.b = gFogData[playerID].fog.b >> 16;
    gFogData[playerID].intendedFog.near = 1018;
    gFogData[playerID].intendedFog.far = 1023;
    gFogData[playerID].switchTimer = 0;
    gFogData[playerID].fogChanger = NULL;
}

/**
 * If the fog override timer is active, apply that and slowly degrade.
 * Otherwise, set the current fog to the intended fog settings.
 */
void update_fog(s32 viewportCount, s32 updateRate) {
    s32 i;
    for (i = 0; i < viewportCount; i++) {
        if (gFogData[i].switchTimer > 0) {
            if (updateRate < gFogData[i].switchTimer) {
                gFogData[i].fog.r += gFogData[i].addFog.r * updateRate;
                gFogData[i].fog.g += gFogData[i].addFog.g * updateRate;
                gFogData[i].fog.b += gFogData[i].addFog.b * updateRate;
                gFogData[i].fog.near += gFogData[i].addFog.near * updateRate;
                gFogData[i].fog.far += gFogData[i].addFog.far * updateRate;
                gFogData[i].switchTimer -= updateRate;
            } else {
                gFogData[i].fog.r = gFogData[i].intendedFog.r << 16;
                gFogData[i].fog.g = gFogData[i].intendedFog.g << 16;
                gFogData[i].fog.b = gFogData[i].intendedFog.b << 16;
                gFogData[i].fog.near = gFogData[i].intendedFog.near << 16;
                gFogData[i].fog.far = gFogData[i].intendedFog.far << 16;
                gFogData[i].switchTimer = 0;
            }
        }
    }
}

/**
 * Sets the fog settings for the active viewport based on the parameters of the environment data.
 */
void apply_fog(s32 playerID) {
    gDPSetFogColor(gTrackDL++, gFogData[playerID].fog.r >> 0x10, gFogData[playerID].fog.g >> 0x10,
                   gFogData[playerID].fog.b >> 0x10, 0xFF);
#ifdef TARGET_PORT
    // Graphics upgrades (G11b draw distance, plat/gx_settings.h): the fog pushed out; the same when the setting is off.
    gSPFogPosition(gTrackDL++, gx_fog_position(gFogData[playerID].fog.near >> 0x10),
                   gx_fog_position(gFogData[playerID].fog.far >> 0x10));
#else
    gSPFogPosition(gTrackDL++, (gFogData[playerID].fog.near >> 0x10), (gFogData[playerID].fog.far >> 0x10));
#endif
}

/**
 * Sets the active viewport's fog target when passed through.
 * Used in courses to make less, or more dense.
 * @bug: Timer doesn't account for PAL, meaning fog will scroll 20% slower on PAL systems.
 * Official Name: trackChangeFog
 */
void obj_loop_fogchanger(Object *obj) {
    s32 nearTemp;
    s32 fogNear;
    s32 views;
    s32 playerIndex;
    s32 index;
    UNUSED s32 pad;
    s32 fogFar;
    s32 i;
    s32 fogR;
    s32 fogG;
    s32 fogB;
    f32 x;
    f32 z;
    s32 switchTimer;
    LevelObjectEntry_FogChanger *fogChanger;
    Object **racers;
    Object_Racer *racer;
    UNUSED s32 pad2;
    FogData *fog;
    Camera *camera;

    racers = NULL;
    fogChanger = (LevelObjectEntry_FogChanger *) obj->level_entry;
    camera = NULL;

    if (check_if_showing_cutscene_camera()) {
        camera = cam_get_cameras();
        views = cam_get_viewport_layout() + 1;
    } else {
        racers = get_racer_objects(&views);
    }

    for (i = 0; i < views; i++) {
        index = PLAYER_COMPUTER;
        if (racers != NULL) {
            racer = racers[i]->racer;
            playerIndex = racer->playerIndex;
            if (playerIndex >= PLAYER_ONE && playerIndex <= PLAYER_FOUR && obj != gFogData[playerIndex].fogChanger) {
                index = playerIndex;
                x = racers[i]->trans.x_position;
                z = racers[i]->trans.z_position;
            }
        } else if (i <= PLAYER_FOUR && obj != gFogData[i].fogChanger) {
            index = i;
            x = camera[i].trans.x_position;
            z = camera[i].trans.z_position;
        }
        if (index != PLAYER_COMPUTER) {
            x -= obj->trans.x_position;
            z -= obj->trans.z_position;
            if (1) {} // Fakematch
            if ((x * x) + (z * z) < obj->properties.distance.radius) {
                fogNear = fogChanger->near;
                fogFar = fogChanger->far;
                fogR = fogChanger->r;
                fogG = fogChanger->g;
                fogB = fogChanger->b;
                switchTimer = fogChanger->switchTimer;
                // Swap near and far if they're the wrong way around.
                if (fogFar < fogNear) {
                    nearTemp = fogNear;
                    fogNear = fogFar;
                    fogFar = nearTemp;
                }
                if (fogFar > 1023) {
                    fogFar = 1023;
                }
                if (fogNear >= fogFar - 5) {
                    fogNear = fogFar - 5;
                }
                fog = &gFogData[index];
                fog->intendedFog.r = fogR;
                fog->intendedFog.g = fogG;
                fog->intendedFog.b = fogB;
                fog->intendedFog.near = fogNear;
                fog->intendedFog.far = fogFar;
                fog->addFog.r = ((fogR << 16) - fog->fog.r) / switchTimer;
                fog->addFog.g = ((fogG << 16) - fog->fog.g) / switchTimer;
                fog->addFog.b = ((fogB << 16) - fog->fog.b) / switchTimer;
                fog->addFog.near = ((fogNear << 16) - fog->fog.near) / switchTimer;
                fog->addFog.far = ((fogFar << 16) - fog->fog.far) / switchTimer;
                fog->switchTimer = switchTimer;
                fog->fogChanger = obj;
            }
        }
    }
}

/**
 * Set the fog properties from the current values to the target, over a time specified by switchTimer.
 * @bug: Timer doesn't account for PAL, meaning fog will scroll 20% slower on PAL systems.
 * Official Name: trackFadeFog
 */
void slowly_change_fog(s32 fogIdx, s32 red, s32 green, s32 blue, s32 near, s32 far, s32 switchTimer) {
    s32 temp;
    FogData *fogData;

    fogData = &gFogData[fogIdx];

    if (far < near) {
        temp = near;
        near = far;
        far = temp;
    }

    if (far > 1023) {
        far = 1023;
    }
    if (near >= far - 5) {
        near = far - 5;
    }

    fogData->intendedFog.r = red;
    fogData->intendedFog.g = green;
    fogData->intendedFog.b = blue;
    fogData->intendedFog.near = near;
    fogData->intendedFog.far = far;
    fogData->addFog.r = ((red << 16) - fogData->fog.r) / switchTimer;
    fogData->addFog.g = ((green << 16) - fogData->fog.g) / switchTimer;
    fogData->addFog.b = ((blue << 16) - fogData->fog.b) / switchTimer;
    fogData->addFog.near = ((near << 16) - fogData->fog.near) / switchTimer;
    fogData->addFog.far = ((far << 16) - fogData->fog.far) / switchTimer;
    fogData->switchTimer = switchTimer;
    fogData->fogChanger = NULL;
}

/**
 * Updates the stored perspective of the camera, as well as the envmap values derived from it.
 */
UNUSED void update_perspective_and_envmap(void) {
    gSceneActiveCamera = cam_get_active_camera();
    compute_scene_camera_transform_matrix();
    update_envmap_position((f32) gScenePerspectivePos.x / 65536.0f, (f32) gScenePerspectivePos.y / 65536.0f,
                           (f32) gScenePerspectivePos.z / 65536.0f);
}

/**
 * Take the current camera position and calculate the perspective position, for envmapping.
 */
void compute_scene_camera_transform_matrix(void) {
    MtxF mtx;
    ObjectTransform trans;

    f32 x = 0.0f;
    f32 y = 0.0f;
    f32 z = -65536.0f;

    trans.rotation.z_rotation = gSceneActiveCamera->trans.rotation.z_rotation;
    trans.rotation.x_rotation = gSceneActiveCamera->trans.rotation.x_rotation;
    trans.rotation.y_rotation = gSceneActiveCamera->trans.rotation.y_rotation;
    trans.x_position = 0.0f;
    trans.y_position = 0.0f;
    trans.z_position = 0.0f;
    trans.scale = 1.0f;

    mtxf_from_transform(&mtx, &trans);
    mtxf_transform_point(mtx, x, y, z, &x, &y, &z);

    // Store x/y/z as integers
    gScenePerspectivePos.x = x;
    gScenePerspectivePos.y = y;
    gScenePerspectivePos.z = z;
}
