#ifndef PORT_DRAWTAG_H
#define PORT_DRAWTAG_H
/*
 * Draw mix tags (port only): a no-op command in the display list that tells the renderer what the draws after it are
 * for, so the profiler can show per kind the draws, triangles, vertices, the renderer's and the game thread's time and
 * the geometry that is wasted (off the screen, facing away, smaller than a pixel) ("draw mix" log line, the bottom
 * screen's monitor, the test runs' autorun_drawmix.csv). The renderer skips the command as the RDP would. Up to 16
 * kinds (the tag's low 4 bits); port_profile.c and gfx_rdp.c name them.
 */
#ifdef TARGET_PORT
#include "ultra64.h"
#define PORT_DRAW_TAG 0x50440000 /* "PD" */
enum {
    PORT_DRAW_OTHER,   /* Menus, text and anything untagged */
    PORT_DRAW_TRACK,   /* The level's opaque geometry */
    PORT_DRAW_RACERS,  /* Karts and their drivers */
    PORT_DRAW_OBJECTS, /* Other objects (bananas, balloons, scenery objects...) */
    PORT_DRAW_SKY,     /* The sky dome or background */
    PORT_DRAW_SEE_THROUGH, /* The level's see-through geometry and the water waves */
    PORT_DRAW_EFFECTS, /* Particles, weather, lens flare, shields and magnets */
    PORT_DRAW_SHADOWS, /* Shadows and water ripples under objects */
    PORT_DRAW_HUD,     /* The race HUD */
    PORT_DRAW_KINDS
};
/* Graphics upgrades (port/src/gfx/gx_fx.h): with a kind tag, the draws that follow are a water surface (the level's
 * RENDER_WATER batches and the waves). The bit is above the object bits (4-11). */
#define PORT_DRAW_WATER 0x1000
#ifdef PORT_OBJ_VIEW_COUNT
/*
 * DKR_OBJ_VIEW_COUNT=1 (host only, P71 candidate 1's first experiment, port/src/game/obj_view_count.c): a tag before
 * each object's draws in tracks.c's object loops says what a conservative sphere test against the view would have
 * done with it; the walk passes it to the software renderer, which counts the object's pixels (the truth).
 */
#define PORT_OVC_TAG 0x4F560000 /* "OV" */
enum { OVC_RACER, OVC_OBJECT, OVC_EFFECT, OVC_SHADOW, OVC_RACER_PARTS, OVC_CLASSES };
int port_ovc_on(void);
/* Once per scene, before the objects: the view the spheres are tested against. */
void port_ovc_frame(const float *viewProj, int levelId, int cameraSegment);
/* The tag word for an object's draws of this class (racer parts: the racer's sphere x the parts margin). */
unsigned int port_ovc_object(const void *obj, int cls);
unsigned int port_ovc_frame_tag(void); /* The scene's first tag (level and camera segment) */
#define PORT_OVC_END (PORT_OVC_TAG | 0x4000) /* After an object's draws: what follows is no object's */
/* Renderer side (gfx_rdp.c's walk, in draw order): the tag, and the triangles the walk took since the last tag. */
void port_ovc_mark_call(void *payload);
void port_ovc_mark(unsigned int tag, unsigned int walkTris);
extern unsigned long long gPortOvcPixels; /* gfx_soft.c: pixels rasterized (before the depth test) */
#endif
/* The game thread's side: notes when each kind (and object kind, profile.h PROF_OBJ_*; -1 for none) starts, for the
 * time it spends building it (port_profile.c). */
void port_draw_kind_game(int kind, int object);
/* DKR_SKIP_GAME_KINDS (a bitmask of the kinds above, switch bench cost rows): the game doesn't build these at all, so
 * neither the game thread nor the renderer pays for them; the most a native renderer for that kind could save. */
int port_skip_game_kind(int kind);
/* v30: where the game thread's frame goes, for the profiler's "game core sections" line (port_profile.c). Each call
 * ends the section running and starts this one; only timed frames read the clock. */
enum {
    PORT_SEC_TOP,        /* The loop's start: display list set-up, input, the frame's load work */
    PORT_SEC_GAME,       /* mode_game before the object updates */
    PORT_SEC_LOGIC,      /* obj_update */
    PORT_SEC_POSTLOGIC,  /* After obj_update: state hash, native frame, cameras, AI nodes */
    PORT_SEC_WAVES,      /* waves_update */
    PORT_SEC_SHADOWS,    /* shadow_update */
    PORT_SEC_PRELUDE,    /* Colour cycles, fog, texture animations, display list state */
    PORT_SEC_SKY,        /* Camera, viewport and the sky */
    PORT_SEC_VIEW,       /* The camera matrix, environment map and wave visibility */
    PORT_SEC_SEGMENTS,   /* Finding the visible segments and their opaque geometry */
    PORT_SEC_SORT,       /* sort_objects_by_dist */
    PORT_SEC_OBJECTS,    /* The opaque and see-through object loops */
    PORT_SEC_LATE,       /* See-through geometry, the last object pass, particles */
    PORT_SEC_WEATHER,    /* Weather and lens flare */
    PORT_SEC_HUD,        /* hud_render_player */
    PORT_SEC_GAMETAIL,   /* The rest of mode_game (general HUD, race state, menus) */
    PORT_SEC_SOUND,      /* sound_update_queue */
    PORT_SEC_TAIL,       /* Dialogue, transitions, the display list's end */
    PORT_SEC_RWAIT,      /* v31: waiting for the renderer to take the frame (gfxtask_wait_ahead) */
    PORT_SEC_VSYNC,      /* v31: fb_update (the frame's swap and the wait for its retrace) */
    PORT_SEC_END_LOD,    /* v31, after the frame's end: the adaptive racer detail */
    PORT_SEC_END_NOTE,   /* port_game_note_frame */
    PORT_SEC_END_AUTORUN, /* port_autorun_frame (test runs and benches) */
    PORT_SEC_END_HUD,    /* port_race_hud_frame (the bottom screen's race HUD) */
    PORT_SEC_END_LOOP,   /* Menu sounds and the loop back to the next frame's start */
    PORT_SEC_PROFILER,   /* v32: the profiler's readout and log lines, after the frame is built (DKR_PROF_IDLE_LOG) */
    PORT_SEC_COUNT
};
void port_game_section(int section);
/*
 * P74 (DKR_LATE_PARTS, port_profile.c): the late section split into parts. port_late_begin (just after
 * port_game_section(PORT_SEC_LATE)) says whether they are timed this time; then each PORT_LATE_PART ends the running
 * part and starts the next, and port_late_done ends the last.
 */
enum {
    PORT_LATE_SEGMENTS,  /* render_level_segment's see-through pass */
    PORT_LATE_WAVES,     /* waves_render */
    PORT_LATE_SETUP,     /* The render mode and material set-up before the pass */
    PORT_LATE_LOOP,      /* The particle/see-through object pass itself: visibility tests, objects not drawn */
    PORT_LATE_PARTICLES, /* Particles drawn (render_object) */
    PORT_LATE_OBJECTS,   /* See-through (fading) objects drawn */
    PORT_LATE_SHADOWS,   /* Their shadows (shadow_render) */
    PORT_LATE_WATER,     /* Their water effects (watereffect_render) */
    PORT_LATE_SHIELDS,   /* Racers' shields and magnets */
    PORT_LATE_END,       /* The pass's end: the object view cull's end, void_check */
    PORT_LATE_PARTS
};
int port_late_begin(void);
void port_late_part(int part);
void port_late_done(void);
#define PORT_LATE_PART(on, part)                                                                                       \
    do {                                                                                                               \
        if (__builtin_expect((on), 0)) {                                                                               \
            port_late_part(part);                                                                                      \
        }                                                                                                              \
    } while (0)
/*
 * P74 (DKR_SHADOW_COUNT, port_profile.c): shadow_update's counts and times. port_shadow_count_begin (at
 * shadow_update's start) says whether they are counted this frame.
 */
enum {
    PORT_SHC_UPDATES,       /* shadow_update calls counted (frames) */
    PORT_SHC_SHADOWS,       /* shadow_generate, shadows */
    PORT_SHC_WATER,         /* shadow_generate, water effects */
    PORT_SHC_SEGS,          /* Segments searched (func_8002E904) */
    PORT_SHC_WAVE_SEGS,     /* Wave segments (func_8002EEEC) */
    PORT_SHC_TRIS,          /* Ground triangles in the batches looked at */
    PORT_SHC_TRIS_MASK,     /* past the grid mask */
    PORT_SHC_TRIS_Y,        /* past the height test */
    PORT_SHC_TRIS_BOX,      /* inside the shadow's square (func_8002FD74): collected, to the clipper */
    PORT_SHC_TRIS_CLIPPED,  /* clipped (func_8002FF6C called: a collision plane) */
    PORT_SHC_TRIS_EMITTED,  /* 3 corners or more left */
    PORT_SHC_CORNERS,       /* corners emitted */
    PORT_SHC_PROBES,        /* func_8002DE30: the shading probe of an object without its shadow drawn */
    PORT_SHC_COUNTS
};
enum { PORT_SHC_T_UPDATE, PORT_SHC_T_GENERATE, PORT_SHC_T_CLIP, PORT_SHC_T_BUILD, PORT_SHC_T_WAVES, PORT_SHC_T_PROBES,
       PORT_SHC_TIMES };
int port_shadow_count_begin(void);
void port_shadow_add(int what, int n);
void port_shadow_time(int what, unsigned long long ns);
void port_shadow_update_done(unsigned long long ns);
unsigned long long port_shadow_clock(void); /* plat_time_ns */
/*
 * v31 (DKR_OBJ_PREFETCH, Old 3DS by default): the game's loops over every object (updates, shadows, sorting, the draw
 * passes) start loading the object two places ahead (its first line, with the position and flags, and the line at
 * 0x40 with its header, behaviour and parts pointers) and the header of the next one, so the misses on objects spread
 * all over the heap overlap the work on this one. A hint only: what the loops do is unchanged.
 */
extern int gPortObjPrefetch;
#define PORT_PREFETCH_OBJS(list, i, end)                                                                              \
    do {                                                                                                              \
        if (gPortObjPrefetch) {                                                                                       \
            if ((i) + 2 < (end)) {                                                                                    \
                const char *pfObj_ = (const char *) (list)[(i) + 2];                                                  \
                __builtin_prefetch(pfObj_);                                                                           \
                __builtin_prefetch(pfObj_ + 0x40);                                                                    \
            }                                                                                                         \
            if ((i) + 1 < (end) && (list)[(i) + 1] != NULL) {                                                                                    \
                __builtin_prefetch((list)[(i) + 1]->header);                                                          \
            }                                                                                                         \
        }                                                                                                             \
    } while (0)
/* The same going down the list. */
#define PORT_PREFETCH_OBJS_DOWN(list, i, start)                                                                       \
    do {                                                                                                              \
        if (gPortObjPrefetch) {                                                                                       \
            if ((i) - 2 >= (start)) {                                                                                 \
                const char *pfObj_ = (const char *) (list)[(i) - 2];                                                  \
                __builtin_prefetch(pfObj_);                                                                           \
                __builtin_prefetch(pfObj_ + 0x40);                                                                    \
            }                                                                                                         \
            if ((i) - 1 >= (start) && (list)[(i) - 1] != NULL) {                                                                                 \
                __builtin_prefetch((list)[(i) - 1]->header);                                                          \
            }                                                                                                         \
        }                                                                                                             \
    } while (0)
/*
 * P93 (DKR_OBJ_LISTS, default 0; bit 0 the updates, bit 1 the draw passes): what each object is good for, one byte an
 * object, in the object list's order. The game's loops over every object read the bytes first and leave out, without
 * touching the object, those the loop's own tests would pass over anyway. The tests themselves stay as they were, so a
 * byte may say "maybe" too often but never too seldom (DKR_OBJ_LISTS_CHECK looks at every object left out). Objects
 * from count on (added since the bytes were written) are always looked at; count 0 = no bytes, every loop as before.
 * gPortObjUpd is written by port_obj_gather at each obj_update, gPortObjDraw by the draw's distance sort.
 */
#define PORT_OBJ_MAIN 0x01   /* updates: the main loop has something to do */
#define PORT_OBJ_WEAPON 0x02 /* a weapon or a fog changer */
#define PORT_OBJ_PARTICLE 0x04
#define PORT_OBJ_SHADING 0x08  /* has a shading block (light_update_shading) */
#define PORT_OBJ_GROUND 0x10   /* has a shadow or a water effect (shadow_update) */
#define PORT_OBJ_GATHER 0x20   /* port_obj_gather itself has to look at it again at the next update */
#define PORT_OBJ_MODELS 0x40   /* port_obj_gather did the main loop's work on its models */
#define PORT_OBJ_D_SHADOW 0x01 /* draw: the shadows-first pass */
#define PORT_OBJ_D_SOLID 0x02  /* the solid pass */
#define PORT_OBJ_D_FLAG100 0x04
#define PORT_OBJ_D_LATE 0x08   /* the last pass (see-through, particles, racers' shields) */
#define PORT_OBJ_D_TESTED 0x10 /* check_if_in_draw_range already ran in this scene, */
#define PORT_OBJ_D_INSIDE 0x20 /* and said yes */
typedef struct {
    int count;
    unsigned char cls[512]; /* OBJECT_SLOT_COUNT */
} PortObjBytes;
extern PortObjBytes gPortObjUpd, gPortObjDraw;
extern int gPortObjClsCheck; /* DKR_OBJ_LISTS_CHECK */
/* The first object from i up (before end) that a pass has to look at, or end. */
static inline int port_obj_up(const PortObjBytes *b, int i, int end, int bits) {
    int lim = b->count < end ? b->count : end;
    while (i < lim && !(b->cls[i] & bits)) {
        i++;
    }
    return i;
}
/* The first from i down (not below start), or start - 1. */
static inline int port_obj_down(const PortObjBytes *b, int i, int start, int bits) {
    while (i >= start && i < b->count && !(b->cls[i] & bits)) {
        i--;
    }
    return i;
}
/* Starts loading the next object of the pass: its first line and the one at 0x40, as PORT_PREFETCH_OBJS does. */
#define PORT_PREFETCH_ONE(list, n)                     \
    do {                                               \
        const char *pfObj_ = (const char *) (list)[n]; \
        __builtin_prefetch(pfObj_);                    \
        __builtin_prefetch(pfObj_ + 0x40);             \
    } while (0)
/*
 * Native model meshes (roadmap NR1, DKR_NATIVE_MESH, a bitmask: 1 the racers, 2 other objects' 3D models): render_mesh
 * puts this tag before each batch's vertex loads and triangles. The renderer then draws the batch from its own tables
 * (gfx_rdp.c native_mesh: each model's corners and indices worked out once, every vertex transformed once) instead of
 * replaying the N64 vertex slots; when it can't (billboards, flat matrices, the profiler's audit frames) it ignores the
 * tag and the commands after it draw the batch as before.
 */
#define PORT_NATIVE_TAG 0x504E0000 /* "PN" */
int port_native_mesh_for(int isRacer);
/*
 * Native track (roadmap NR4, DKR_NATIVE_TRACK): render_level_segment puts this tag before each batch's vertex load and
 * triangles. The renderer then draws the batch from a copy in GPU memory made the first time it is seen (the track
 * never changes during a level), transformed by the GPU's vertex shader with the camera's matrix, and draws the
 * level's opaque batches sorted by material, one draw for each material instead of one for each batch. Batches near
 * the camera, whose triangles the GPU can't draw that big, and anything unusual leave the tag unused, and the commands
 * after it draw the batch as before. gPortLevelLoads counts the levels loaded, so a level loaded at the same address
 * as the last one isn't drawn from the last one's copies.
 */
#define PORT_TRACK_TAG 0x50540000 /* "PT" */
int port_native_track(void);
/*
 * P79 L1 (DKR_TRACK_NMAT, default 0, needs the native track and native draws): render_level_segment keys each track
 * batch by its material (port_nmat_key) and puts PORT_NTRACK_TAG | material before the batch's vertex load and
 * triangles instead of the material's texture and settings lists (they go in only when the material is captured:
 * its commands in full, then PORT_NMAT_TAG | material). The renderer (gfx_rdp.c native_track) then draws the batch
 * with the material's state instead of rebuilding it from what the lists left; a batch it can't take from its GPU copy
 * is drawn the way a record is (native_record_slots), never by the walk with stale state.
 * port_track_nmat: 0 off, 1 on, 2 the self-check (DKR_TRACK_NMAT_CHECK, test builds): the lists go in as well, so the
 * renderer can compare the state they leave with the material's.
 */
#define PORT_NTRACK_TAG 0x50510000 /* "PQ" */
int port_track_nmat(void);
/*
 * P93 item 8, the track kit (DKR_TRACK_KIT, default 0: 1 the opaque track, 2 the see-through track, 3 both; needs
 * DKR_TRACK_NMAT; port/src/game/track_kit.c, port/src/gfx/gfx_track_kit.inc): a pass over the track is one record,
 * PORT_TRACK_KIT_TAG and a no-op with the address of a PortTrackRec, instead of a tag, a vertex load and a triangle
 * command a batch. What never changes in a level (each batch's box, material and GPU copy) is worked out once, in a
 * PortTrackKit; a frame's record only lists the segments in view and their materials' ids.
 */
#define PORT_TRACK_KIT_TAG 0x544B0000 /* "TK" */
#define PORT_TRACK_KIT_MATS 192       /* Materials a level may have (more: the old way) */
#define PORT_TRACK_KIT_ANIMS 96       /* Batches in view with an animated texture */
#define PORT_TRACK_KIT_SEGS 128       /* tracks.c LEVEL_SEGMENT_MAX */
/* PortTrackBatch.info */
#define PORT_TKB_TRIS(info) ((info) & 0x3FF)
#define PORT_TKB_VERTS(info) ((((info) >> 10) & 0x3F) + 1)
#define PORT_TKB_MAT(info) (((info) >> 16) & 0xFF)
#define PORT_TKB_TEXTURED (1u << 24)
#define PORT_TKB_WATER (1u << 25)
#define PORT_TKB_ANIM (1u << 26)    /* Its material's id is the record's next anims entry */
#define PORT_TKB_READY (1u << 27)   /* The renderer's: mesh is its GPU copy, all of it of one cull mode, */
#define PORT_TKB_DOUBLE (1u << 28)  /* double sided */
typedef struct PortTrackBatch {
    float c[3], e[3]; // Its box: centre and half sizes
    void *mesh;       // The renderer's
    unsigned int info;
} PortTrackBatch;
typedef struct PortTrackRun { // A segment's batches of one pass
    float c[3], e[3];
    unsigned short first, count, animFirst, anims;
} PortTrackRun;
struct LevelModelSegment;
typedef struct PortTrackKit {
    unsigned int level; // gPortLevelLoads
    unsigned int walkGen; // The renderer's: the mesh table's generation its mesh entries are of
    float maxAbs;         // The largest coordinate
    const struct LevelModelSegment *segments;
    PortTrackRun *runs;      // Two a segment: opaque, see-through
    PortTrackBatch *batches;
    unsigned short *place;   // Each batch's number in its segment
} PortTrackKit;
#define PORT_TKM_TEXTURED 0x2000
typedef struct PortTrackRec {
    PortTrackKit *kit;
    unsigned char through, numSegs;
    unsigned char segs[PORT_TRACK_KIT_SEGS];     // In drawing order; 0x80: its water batches are left out (waves)
    unsigned char env[8][4];                     // Environment colours (the level header's)
    unsigned short ids[PORT_TRACK_KIT_MATS];     // The materials in view: id | env << 10 | PORT_TKM_TEXTURED
    unsigned short anims[PORT_TRACK_KIT_ANIMS];  // The animated batches', in drawing order
} PortTrackRec;
struct LevelModel;
/* The pass as one record. 0: not this way, nothing written. */
int port_track_kit_draw(Gfx **dl, const unsigned char *segs, int numSegs, int through);
int port_track_kit_pulse(void); // render_level_segment draws only the pulsing lights (the record has the rest)
unsigned int port_nmat_keys_gen(void); // Moves when every material id given out before means nothing
/* P79 L2 (DKR_SNOW_PACK, default 0, needs native draws): snow_render draws 16 snowflakes a record instead of one (the
 * same vertices, triangles and order). */
int port_snow_pack(void);
/* P79 L3 (DKR_WAVE_PACK, default 0, needs native draws, not with DKR_WAVE_SHADER): waves_render draws as many rows of a
 * wave tile's strips as fit 64 vertices as one record (each shared row of vertices made once) instead of one a row. */
int port_wave_pack(void);
int port_shadows_first(void); // DKR_SHADOWS_FIRST: solid objects' shadows drawn together first (tracks.c)
/* DKR_OBJ_VIEW_CULL (P71, port/src/game/obj_view_cull.c): scenery objects wholly off the screen are not drawn. tracks.c
 * brackets its object loops with port_ovcull_scene / _scene_end; render_3d_model asks port_ovcull_skip after its state
 * block (gPortOvcullOn: the loops' scene, the switch on) and checks gPortOvcullVerify after its matrix push. */
extern int gPortOvcullOn;
extern const void *gPortOvcullVerify;
void port_ovcull_scene(const float *viewProj, int allowed);
void port_ovcull_scene_end(void);
struct Object;
struct ObjectModel;
struct ModelInstance;
int port_ovcull_skip(struct Object *obj, struct ObjectModel *model, struct ModelInstance *mi);
void port_ovcull_verify(struct Object *obj, struct ObjectModel *model);
void port_ovcull_forget_models(void);
extern unsigned int gPortLevelLoads;
/*
 * GPU vertex lighting (DKR_GPU_LIGHT): render_mesh puts PORT_LIGHT_TAG | 1 and then
 * four no-ops whose second words are the light's floats (x, y, z, ambient) before a batch whose vertex colours hold
 * normals (obj_asm.c), and PORT_LIGHT_TAG alone after it.
 */
#define PORT_LIGHT_TAG 0x504C0000 /* "PL" */
/*
 * Native draws (DKR_NATIVE_DRAW): render_mesh records a batch as PORT_NDRAW_TAG | material followed by two
 * data words (vertices and triangles; vertex count | split << 8 | textured << 16 and the triangle count) instead of its
 * N64 commands. A material's first use (or after gPortNMatBad) emits its commands in full, then PORT_NMAT_TAG |
 * material, for the renderer to keep their state.
 */
#define PORT_NDRAW_TAG 0x50420000 /* "PB" */
#define PORT_NMAT_TAG 0x504D0000  /* "PM" */
/* A matrix load as floats (native draws): PORT_MTXF_TAG | index, then a word whose w0 is the address of 16
 * floats (an MtxF written where the game's fixed point Mtx would have been). */
#define PORT_MTXF_TAG 0x50580000 /* "PX" */
/* A billboard's anchor (G3, DKR_NATIVE_CAMERA): PORT_ANCHOR_TAG, then a word whose w0 is the address of one Vertex. It
 * stands for the game's own one vertex load into slot 0 (the sprite's position, before the billboard matrix), which
 * the renderer makes at once instead of through the RSP's lazy loads. */
#define PORT_ANCHOR_TAG 0x50410000 /* "PA" */
int port_native_camera(void);
/*
 * A sprite particle (P54 2b-D, DKR_NATIVE_PARTICLES, particles.c and camera.c) as two records instead of about ten:
 *   PORT_PART_TAG, then two words: w0 the anchor (one Vertex), w1 the billboard's MtxF; w0 the environment colour,
 *   w1 the primitive colour (RGBA). The renderer sets the two colours (lod fraction 0), makes the anchor in slot 0
 *   (PORT_ANCHOR_TAG), loads the matrix into index 2 (PORT_MTXF_TAG) and turns billboard mode on, in that order.
 *   The sprite's own records (port_native_sprite) follow.
 *   PORT_PART_TAG | 1 | index << 1 | restorePrim << 3 | restoreEnv << 4, no words: selects matrix index (0 or 1),
 *   turns billboard mode off, then sets the primitive colour to white and the environment colour to (255, 255, 255,
 *   0) where asked: the game's own commands after a particle.
 * Same picture, same order of draws; only fewer records for the walk to read.
 */
#define PORT_PART_TAG 0x50500000 /* "PP" */
int port_native_particles(void);
int port_particle_thin(void); /* P93 (DKR_PARTICLE_THIN): bit 0 half the burst particles, bit 1 trails half as long */
/* A texture rectangle without its texture load (native draws): PORT_NRECT_TAG | material, then the game's
 * G_TEXRECT and its two G_RDPHALF words. */
#define PORT_NRECT_TAG 0x50520000 /* "PR" */
/* A sprite frame's tiles as one record (P80 S, DKR_SPRITE_RUN; obj_asm.c port_native_sprite_plan, gfx_rdp.c
 * native_sprite_run): PORT_SPRITE_TAG | n, then two words a tile: w0 its vertex address, w1 its triangles' address;
 * w0 its material | vertex count << 16 | textured << 24, w1 its triangle count. Written only when no tile captures
 * its material that frame; the renderer draws the tiles as one, or one by one as their PORT_NDRAW_TAG records. */
#define PORT_SPRITE_TAG 0x50530000 /* "PS" */
/*
 * A racer's wheel or propeller (P93, DKR_KART_WHEELS; camera.c render_sprite_billboard, obj_asm.c port_wheel_record,
 * gfx_rdp.c native_wheels): PORT_WHEEL_TAG, then three words in place of its matrix load, empty anchor, draw record,
 * matrix select and billboard off: w0 its MtxF, w1 the anchor (one Vertex); w0 its vertices, w1 its triangles; w0 its
 * material | vertex count << 16 | textured << 24 | the matrix index afterwards << 25, w1 its triangle count. Written
 * only for a frame of one tile whose material needs no capture. A racer's wheels follow one another in the list, and
 * the renderer draws them in one go.
 */
#define PORT_WHEEL_TAG 0x50560000 /* "PV" */
/*
 * A billboard or sprite particle of one tile (P93, DKR_PART_DIRECT; camera.c render_sprite_billboard, obj_asm.c
 * port_particle_record, gfx_rdp.c native_particle_direct): PORT_PARTD_TAG, then four words in place of its anchor,
 * matrix load and billboard mode (a particle's PORT_PART_TAG record), its sprite record and the matrix select and
 * billboard mode off after it (a particle's second PORT_PART_TAG record): the first three as a wheel's (w0 its MtxF,
 * w1 the anchor; w0 its vertices, w1 its triangles; w0 its material | vertex count << 16 | textured << 24 | the
 * matrix index afterwards << 25 | the primitive colour set back << 26 | the environment colour set back << 27 | the
 * fourth word's colours are set << 28 | the primitive colour set white first << 29, w1 its triangle count), then w0
 * the environment colour, w1 the primitive colour (a particle's). Written only for a frame of one tile whose material
 * needs no capture.
 */
#define PORT_PARTD_TAG 0x50450000 /* "PE" */
int port_particle_direct(void);
int port_particle_record(Gfx **dl, const Gfx *frame, int flags, const void *mtx, const void *anchor, unsigned env,
                         unsigned prim, int bits);
int port_wheel_kit(void);
void port_wheel_parts(int count);
/* P93 (DKR_KIT_IDS, obj_asm.c): a racer's batches' material ids kept from its last record (render_mesh_kit). begin
 * fills in the ids that still hold and PORT_KIT_ID_NONE for the rest, which the caller looks up and gives to keep. */
#define PORT_KIT_ID_NONE 0xFFFE
void port_kit_ids_begin(const void *model, int start, int n, unsigned short *ids);
void port_kit_ids_keep(int batch, int id);
/* A texture by handle (roadmap R3, DKR_NATIVE_TEXHANDLE): PORT_NTEX_TAG | its load list's command count,
 * then a word whose w1 is the load list (TextureHeader.cmd), in place of a list call to it. The renderer sets the
 * tiles and TMEM state the list would have left from its table of the textures decoded at load (gfx_rdp.c
 * TexHandle) and the material captured next takes the decoded texture straight from there: no texture load ops, no
 * hashing. A texture it doesn't know is learned then (or, failing that, its list runs as before). */
#define PORT_NTEX_TAG 0x50480000 /* "PH" */
/* The 60 Hz picture (DKR_INTERP60, S8 / P39; port/src/gfx/gfx_interp.inc), only while that switch is on: whose
 * matrices come next, so the renderer can find each thing's matrix of the last frame. PORT_IKEY_TAG | 1 | hash << 1
 * (a 15-bit hash of the object) before an object's draws (render_object); PORT_IKEY_TAG alone before the world matrix
 * (mtx_world_origin). One word, nothing after it. */
#define PORT_IKEY_TAG 0x504B0000 /* "PK" */
int port_interp_tags(void);
#define port_ikey_object(dl, object)                                                                                   \
    do {                                                                                                               \
        if (port_interp_tags()) {                                                                                      \
            unsigned int _h = (unsigned int) (unsigned long) (object);                                                 \
            _h = (_h >> 3) * 0x9E3779B1u;                                                                              \
            gDPNoOpTag((dl)++, PORT_IKEY_TAG | ((_h >> 17) << 1) | 1);                                                 \
        }                                                                                                              \
    } while (0)
#define port_ikey_world(dl)                                                                                            \
    do {                                                                                                               \
        if (port_interp_tags()) {                                                                                      \
            gDPNoOpTag((dl)++, PORT_IKEY_TAG);                                                                         \
        }                                                                                                              \
    } while (0)
/* The 60 Hz picture again: draws of world coordinates that move with an object (its shadow, a sprite's anchor), which
 * have no matrix of their own to follow. PORT_IMOVE_TAG | 1 | hash << 1, then two words: where it is, x (w0) and y (w1),
 * z (w0), floats' bits. The renderer moves what is drawn with the world's matrix from there on as far as it has moved
 * since the last frame, until PORT_IMOVE_TAG alone, or another object's or the world's PORT_IKEY_TAG. */
#define PORT_IMOVE_TAG 0x504A0000 /* "PJ" */
void port_imove_at(Gfx **dl, const void *thing, float x, float y, float z);
void port_imove_ground(Gfx **dl, const void *thing, float x, float z, const void *verts, int count);
#define port_imove_end(dl)                                                                                             \
    do {                                                                                                               \
        if (port_interp_tags()) {                                                                                      \
            gDPNoOpTag((dl)++, PORT_IMOVE_TAG);                                                                        \
        }                                                                                                              \
    } while (0)
/* A material's capture (after port_nmat_key said so): its settings in full and the PORT_NMAT_TAG, with its texture
 * by handle when DKR_NATIVE_TEXHANDLE is on. For game sites that capture by hand (tracks.c, objects.c). */
void port_nmat_capture(Gfx **dl, int id, void *texture, int flags, int texOffset);
int port_native_rect(Gfx **dl, const void *tex);
/*
 * DKR_NMAT_DROPPED (default 1; 0 = the old way; fix for pause menu letters missing or drawn from another texture,
 * 2026-12-01): a material is captured once, in the list being built, and the game then takes it as known to the
 * renderer. But not every list the game builds is run. A level load holds one back (gDrawFrameTimer: the list is thrown
 * away), a skipped buffer swap starts one again, and unloading a level or loading one from a menu starts the list
 * again from the top and ends it there, while the rest of that frame is still written after the end (through copies of
 * the old list pointer) and never run. A capture in any of those never reaches the renderer, which keeps the
 * material that id had before the keys were last emptied (a level load empties them): another texture, so the pause
 * menu's letters went missing. The game notes each frame's captures; those in a list the renderer won't run are marked
 * to be made again at their next use. port_nmat_frame_end: where the list is sent (1) or dropped (0);
 * port_nmat_list_restart: where the game ends its list at the top. DKR_NMAT_DROPPED_CHECK (test builds, obj_asm.c
 * nmat_check_frame): every capture sent must be run by the renderer; 2 also breaks the fix on purpose (rule K6).
 */
void port_nmat_frame_end(int sent);
void port_nmat_list_restart(void);
#define PORT_NMAT_LIST_RESTART() port_nmat_list_restart()
int port_native_draw(void);
/*
 * P72 A (DKR_KART_STAMP, default 0, needs native draws; proposals/3ds-racer-rdp-cost-p72.md): kart vertices stamped by
 * the writer. Each ModelInstance vertex buffer has a write count (portVertStamp), bumped right after the game writes the
 * buffer (objects.c render_3d_model: obj_animate and obj_shade_*; nothing else writes a racer's buffers). render_mesh
 * puts the buffer's count, as PORT_KART_STAMP_BITS bits (never 0), in bits 19 and up of a racer's draw records' second
 * word; 0 there means no stamp. The renderer (gfx_rdp.c kart_res_look) then knows a record whose buffer and stamp are
 * the ones it saw last time is unchanged without reading its vertices.
 */
#define PORT_KART_STAMP_SHIFT 19
#define PORT_KART_STAMP_BITS 13
struct ModelInstance;
struct Object;
void port_kart_stamp_init(struct ModelInstance *inst);
/* The buffer just written (inst->vertices[inst->animationTaskNum]) gets a new stamp */
void port_kart_stamp_bump(struct ModelInstance *inst, int racer); /* racer: the self-check lists its buffers */
/* The record bits for the object's current buffer (0: none, the switch off or not a racer) */
unsigned int port_kart_stamp_bits(const struct Object *obj);
/* DKR_KART_STAMP_CHECK (test builds): the latest stamp (bits, unshifted) the game gave the buffer holding vtx, 0 if
 * none */
unsigned int port_kart_stamp_latest(const void *vtx);
/*
 * P77 kart kit (DKR_KART_KIT, default 0, needs native draws; proposals/3ds-kart-kit-p77-plan.md). A racer's opaque pass
 * (render_mesh, flags without RENDER_SEMI_TRANSPARENT) is one record instead of a record a batch:
 *   PORT_KART_TAG | n, then n words (Gfx), n = 2 + (lit ? 2 : 0) + ceil(batches / 4):
 *     w0 the model (ObjectModel *), w1 the vertices drawn (obj->curVertData)
 *     w0 startIndex | batches << 8 | override << 16 | lit << 17 | stamp bits (PORT_KART_STAMP_SHIFT and up), w1 the
 *        ModelInstance
 *     when lit: the light's four floats (x and y, then z and ambient), as PORT_LIGHT_TAG would give them
 *     the batches' material ids (port_nmat_key) from startIndex on, four to a word (w0 low, w0 high, w1 low, w1 high),
 *        0xFFFF for a hidden batch; `batches` is how many render_mesh's loop would look at (up to the first see-through
 *        batch, at most PORT_KART_MAX_BATCHES)
 * Materials that still need their capture are captured just before the record, in batch order (their commands, then
 * PORT_NMAT_TAG). The renderer (gfx_rdp.c, gfx_kart_kit.inc) reads the batches' fixed data itself through
 * port_kart_kit_describe, and whether the buffer changed through port_kart_stamp_now (the record's stamp bits are the
 * ones DKR_KART_STAMP gives the batch records, 0 without it).
 * Bit 2 of the switch (DKR_KART_KIT=3, K5): a racer's shade is skipped when its buffer already holds that shade (same
 * buffer, not animated since, same light), and then the buffer's stamp isn't bumped (port_kit_shade_*).
 */
#define PORT_KART_TAG 0x50590000 /* "PY" */
#define PORT_KART_MAX_BATCHES 64
typedef struct PortKitBatch {
    const void *tris;  /* The batch's triangles */
    u16 vtxOffset;     /* Its first vertex in the buffer */
    u16 numVerts;      /* render_mesh's numVertices */
    u16 start;         /* offsetStartVertex: numVerts with one load, else where the second (matrix 2) load starts */
    u16 numTris;
    u8 hidden;         /* RENDER_HIDDEN */
    u8 textured;       /* texEnabled */
    u8 vtxCol;         /* miscData == BATCH_VTX_COL: never lit */
    u8 pad;
} PortKitBatch;
int port_kart_kit(void); /* The game's copy of DKR_KART_KIT (0 off, 1 the record, 3 also K5), read at each level */
/* The write count (P72 stamp) the game has given the instance's buffer vtx so far, plus one; 0 when vtx is neither of
 * its buffers (or a basic model, which draws the model's own). Read by the walk, which runs on the game's core between
 * the game's updates: the same count means the buffer holds what it held then. */
unsigned int port_kart_stamp_now(const void *instance, const void *vtx);
/* The fixed data of batches startIndex .. startIndex + count - 1 of the model (out holds count). FALSE if count runs
 * past the model's batches. */
int port_kart_kit_describe(const void *model, int startIndex, int count, int override, PortKitBatch *out);
/* K5 (DKR_KART_KIT bit 2), render_3d_model's animation update: _begin before the shade (animated: obj_animate wrote
 * the buffer; shadeRuns: a shade routine is called), _end after it; _end says whether the buffer's stamp is to be
 * bumped. */
void port_kit_shade_begin(const struct Object *obj, const struct ModelInstance *inst, int racer, int animated,
                          int shadeRuns);
int port_kit_shade_end(void);
/* DKR_KART_KIT_CHECK's game side (test builds, DKR_KIT_CHECK_LATE): the racer instance whose buffer an update is
 * shading in place right now (from port_kit_shade_begin until its stamp is bumped or the update wrote nothing), else
 * NULL. The renderer's check asks after a compare that differed; see kit_check. */
const void *port_kit_writing(void);
/* DKR_KART_KIT_CHECK 4 (rule K6), the renderer's thread: a game write of the buffer acted out. on: vertex's red
 * changed and the buffer's stamp bumped, as an update's shade would; off: the red put back (the stamp stays). */
void port_kit_write_act(const void *instance, const void *vtx, int vertex, int on);
/* DKR_NATIVE_LEFTOVERS (needs native draws): the menus' and HUD's sprite frames and the pulsing-light track batches are
 * draw records instead of display lists. */
int port_native_leftovers(void);

int port_native_batch(Gfx **dl, void *texture, int flags, int texOffset, const void *verts, int numVerts,
                      const void *tris, int numTris, int textured, int dynamic);
void port_native_end(void);
void port_nmat_texture_freed(const void *start, const void *end);
int port_native_sprite(Gfx **dl, const Gfx *frame, int flags, int whitePrim);
int port_wheel_record(Gfx **dl, const Gfx *frame, int flags, const void *mtx, const void *anchor, int index);
void port_native_record(Gfx **dl, int id, const void *verts, int numVerts, const void *tris, int numTris, int textured,
                        int dynamic);
int port_native_material_here(Gfx **dl, const void *key, int keyFlags);
int port_native_batch_xlu(Gfx **dl, int index, u32 prim, u32 env, void *texture, const void *verts, int numVerts,
                          const void *tris, int numTris);
int port_nmat_key(const void *texture, int flags, int texOffset, int *capture);

/*
 * Wave tiles on the GPU (custom shader plan P65 rank 3, DKR_WAVE_SHADER, off by default). waves_render puts
 * PORT_WAVE_TAG, then a no-op whose second word is a PortWaveTile, before each high detail wave tile's own commands (the
 * matrix is already pushed). The heights and colours of the tile's vertices are then not worked out when the list is
 * made: the renderer (gfx_rdp.c native_wave) either draws the tile from a mesh of its own with waves.v.pica doing those
 * sums on the GPU and skips the tile's commands (skip words after the tag), or has the game work them out now
 * (port_wave_tile_cpu: the tile near the camera, off screen tests, the reference renderer...) and walks the commands
 * as before. The renderer may walk a frame while the game makes the next one, so the record holds all the tile's own
 * values as waves_render had them (port_wave_tile_cpu works from them, not from the game's lists). The records live
 * for three frames.
 */
#define PORT_WAVE_TAG 0x50570000 /* "PW" */
typedef struct PortWaveTile {
    int skip;                  // Gfx words after the tag that the tile uses (this record's no-op and the strips)
    short block, k;            // The wave model, and its entry in the visible tiles list (D_8012A5E8)
    short viewport, quadrant;  // viewportID as waves_render has it; the quarter in double density (else 0)
    short sub, textured;       // Subdivisions; the strips are textured (TRIN_ENABLE_TEXTURE)
    unsigned int version;      // port_wave_tables' version when made: the meshes of an older one are gone
    unsigned int meshKey;      // The tile's place in the grids (its mesh is the same while this and version are)
    short gridX, gridZ;        // The tile's first column and row in the height index grid (D_8012A5E8 unk4, unk6)
    int colour;                // Its first colour table entry (unk8 as the tile started)
    short scaleRow, shade;     // Its scale table row (D_800E304C) and shade
    const void *verts;         // The game's vertices for the tile ((sub + 1)^2), filled by port_wave_tile_cpu
    float boxY;                // Heights lie within -boxY..boxY; x and z within 0..boxX / boxZ
    float boxX, boxZ;
    float unif[16];            // waves.v.pica's wavea, waveb, wavec, waved for the tile (gfx_waves.h)
} PortWaveTile;
int port_wave_shader(void);  // DKR_WAVE_SHADER this frame (read once a frame by waves_render)
/* The tile's vertices the CPU way, into out (NULL: the tile's own, t->verts). DKR_WAVE_SHADER_CHECK leaves the game's
 * own loop on (waves_render), so the renderer can compare. */
void port_wave_tile_cpu(const PortWaveTile *t, void *out);
/* The tile's mesh: (sub + 1)^2 vertices in gfx_waves.h's GfxWaveVertex layout (16 bytes each) and 2 sub^2
 * triangles' indices. Returns the vertex count, 0 if it can't. */
int port_wave_tile_mesh(const PortWaveTile *t, void *verts, unsigned short *indices);
/* The level's height table (count entries, at most 188) and scale table (12 entries), and its version. */
unsigned int port_wave_tables(const float **heights, int *count, const float **scales);

/*
 * The water kit (P93 item 6, DKR_WATER_KIT, default 0). waves_render writes PORT_WATER_TAG, then a no-op whose second
 * word is a PortWaterKit: the see-through water's tiles that share the matrix just pushed, all values as the frame had
 * them. The renderer (gfx_water_kit.inc) works out the vertices of the tiles on the screen and draws them together.
 */
#define PORT_WATER_TAG 0x505A0000 /* "PZ" */
#define PORT_WATER_TILES 26
#define PORT_WATER_MAX_SUB 8
typedef struct PortWaterTile {
    short x, y, z;       // The tile's corner in the matrix's units
    short gridX, gridZ;  // Its first column and row in the height index grid
    short shade;
    int colour;          // Its first colour table entry
    const float *scales; // Its row of the edges' scale table, an entry a vertex; NULL: a flat quarter, one square
    const void *check;   // DKR_WATER_KIT_CHECK: the game's own vertices for it, else NULL
} PortWaterTile;
typedef struct PortWaterKit {
    short mat, count;              // The native material; tiles
    short sub, tileCount;          // Squares along a tile's side; the height index grid's side
    short colourStride, boxY;      // Colour entries a row; heights lie within -boxY..boxY
    int u, v, stepU, stepV;        // Texture coordinates: the first corner's, a square's
    float stepX, stepZ;            // A square's size
    float magnitude, unk44, unk48; // gWaveController's
    const float *heights;          // The height table from this frame's step on
    const short *indices;          // The grid: two height table entries a point
    const unsigned char *colours;
    const void *checkTris;         // DKR_WATER_KIT_CHECK: the game's own triangles (texture coordinates), else NULL
    PortWaterTile tiles[PORT_WATER_TILES];
} PortWaterKit;

/* Host builds with the walk census (PORT_CENSUS_SITES): the records obj_asm.c writes are named by the line that
 * called its functions (port/host/census_sites.c). obj_asm.c undefines these before defining the functions. */
#ifdef PORT_CENSUS_SITES
void port_census_caller(const char *file, int line);
#define PORT_CENSUS_CALL(call) (port_census_caller(__FILE__, __LINE__), call)
#define port_native_batch(...) PORT_CENSUS_CALL(port_native_batch(__VA_ARGS__))
#define port_native_batch_xlu(...) PORT_CENSUS_CALL(port_native_batch_xlu(__VA_ARGS__))
#define port_native_sprite(...) PORT_CENSUS_CALL(port_native_sprite(__VA_ARGS__))
#define port_native_rect(...) PORT_CENSUS_CALL(port_native_rect(__VA_ARGS__))
#define port_native_record(...) PORT_CENSUS_CALL(port_native_record(__VA_ARGS__))
#endif
/* v29 (DKR_TRIS_SKIP): the level and model triangle lists that game code changed in place (texture scrollers,
 * animators, model UV maps) go in this ring after their changes, and the renderer compares those batches' triangles
 * with its copies only then (see native_tris_take). Written by the game thread alone. */
#define PORT_TRIS_RING 2048
extern const void *volatile gPortTrisRing[PORT_TRIS_RING];
extern volatile unsigned int gPortTrisHead;
extern volatile unsigned int gPortTrisEpoch; /* Moved on when a model's memory is freed */
static inline void port_tris_changed(const void *tris) {
    unsigned int head = gPortTrisHead;
    gPortTrisRing[head % PORT_TRIS_RING] = tris;
    __sync_synchronize(); // The triangles and the entry before the head
    gPortTrisHead = head + 1;
}
struct Vertex;
int port_gpu_light_get(const struct Vertex *verts, const void *model, float out[4]);
void port_gpu_light_clear(const struct Vertex *verts);
#define port_draw_tag(dl, kind)                                                                                        \
    do {                                                                                                               \
        gDPNoOpTag(dl, PORT_DRAW_TAG | (kind));                                                                        \
        port_draw_kind_game(kind, -1);                                                                                 \
    } while (0)
/* An object's draws: also its kind (its behaviour, or particles) in bits 4-11, plus one (0 is no object). */
#define port_draw_tag_object(dl, kind, object)                                                                         \
    do {                                                                                                               \
        gDPNoOpTag(dl, PORT_DRAW_TAG | (((object) + 1) << 4) | (kind));                                                \
        port_draw_kind_game(kind, object);                                                                             \
    } while (0)
#else
#define port_draw_tag(dl, kind)
#define port_draw_tag_object(dl, kind, object)
#define port_ikey_object(dl, object)
#define port_ikey_world(dl)
#define port_game_section(section) ((void) 0)
#define PORT_LATE_PART(on, part) ((void) 0)
#define PORT_PREFETCH_OBJS(list, i, end) ((void) 0)
#define PORT_PREFETCH_OBJS_DOWN(list, i, start) ((void) 0)
#define PORT_NMAT_LIST_RESTART() ((void) 0)
#endif

#ifdef PORT_KART_KIT_COUNT
/* P77 step 0 (host only, port/src/game/kart_kit_count.c, DKR_KART_KIT_COUNT): what the kart kit would do */
int port_kkc_on(void);
void port_kkc_update(const struct Object *obj, int racerPlayer, int animated);
void port_kkc_mesh_begin(const struct Object *obj, s32 flags);
void port_kkc_batch(s32 id, s32 want, s32 twoLoad, s32 capture, s32 numVerts);
void port_kkc_mesh_end(const struct Object *obj, const struct ObjectModel *model, s32 endIndex, s32 texAnim);
void port_kkc_walk_record(const float *mtx, int verdict, const void *mat, int groups, int tris);
void port_kkc_log(unsigned long frames);
#endif
#endif
