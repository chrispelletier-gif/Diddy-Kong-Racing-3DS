#ifndef PORT_GFX_SPLIT_H
#define PORT_GFX_SPLIT_H

#include "gfx_backend.h"

/*
 * The two-core renderer (roadmap P21, gfx_split.c): the display list walk's backend calls, queued for a second
 * renderer thread while DKR_SPLIT_RENDER is on, else made at once. gfx_split_frame_start starts the frame either
 * way (direct: this frame is made at once whatever the switch says) and says whether its calls are queued.
 */
/* holdCores (R5's DKR_FRAME_DIRECT 2): a direct frame made on the system core keeps the share of it the two-core
 * renderer raised, instead of giving it back. */
int gfx_split_frame_start(int direct, int holdCores);
void gfx_split_frame_end(void);
int gfx_split_active(void);
void gfx_split_drain(void);
/* Drains so far and their total wait (P57 A1, the stall finder). */
void gfx_split_drain_counts(unsigned int *drains, unsigned long long *ns);
void gfx_split_kick(void);
void gfx_split_clear_color(const short rect[4], unsigned char r, unsigned char g, unsigned char b, unsigned char a);
void gfx_split_clear_depth(const short rect[4]);
void gfx_split_draw_triangles(const GfxDrawState *state, const GfxVertex *verts, int numTriangles);
void gfx_split_draw_indexed(const GfxDrawState *state, const GfxVertex *verts, int numVerts,
                            const unsigned short *indices, int numTriangles);
/* Sprite points (P60 D, gfx_backend.h GfxSpritePoint): to the backend's gfxb_draw_sprites, or expanded into an indexed
 * draw where the backend doesn't take them. */
void gfx_split_draw_sprites(const GfxDrawState *state, const GfxSpritePoint *pts, int numPoints);
/* Sprite tables (P65 rank 1, gfx_backend.h GfxTabVertex): to the backend's gfxb_draw_sprite_table, or expanded into an
 * indexed draw where the backend doesn't take them. */
void gfx_split_draw_sprite_table(const GfxDrawState *state, const GfxTabGroup *groups, int numGroups, float fogMul,
                                 float fogOffset, const GfxTabVertex *verts, int numVerts);
/*
 * P63 DKR_SPLIT_REF: an indexed draw handed over by pointer instead of copied into the queue. The caller keeps verts and
 * indices unchanged until gfx_split_ref_done says the ticket (*ticket) is done: the backend has drawn them. check
 * (DKR_SPLIT_REF_CHECK) also queues a copy of the bytes, which the backend compares with the arrays before it draws.
 * Returns SPLIT_REF_QUEUED, SPLIT_REF_DRAWN (DKR_WALK_VERTS drew it now: nothing to wait for) or SPLIT_REF_NOT_QUEUED
 * (this frame's calls aren't queued: nothing was done, the caller draws it as before).
 */
enum { SPLIT_REF_NOT_QUEUED, SPLIT_REF_DRAWN, SPLIT_REF_QUEUED };
int gfx_split_draw_indexed_ref(const GfxDrawState *state, const GfxVertex *verts, int numVerts,
                               const unsigned short *indices, int numTriangles, int check, unsigned int *ticket);
int gfx_split_ref_done(unsigned int ticket);
/* The self-check's totals since start-up: draws compared and draws whose arrays differed from the queued copy. */
void gfx_split_ref_counts(unsigned int *compared, unsigned int *differ);
void gfx_split_texture_upload(GfxTexture *tex);
void gfx_split_texture_share(GfxTexture *dst, const GfxTexture *src);
void gfx_split_texture_free(GfxTexture *tex);
unsigned int gfx_split_texture_free_later(GfxTexture *tex);
int gfx_split_free_done(unsigned int ticket);
void gfx_split_draw_model(const GfxDrawState *state, const GfxModelParams *params, const GfxModelVertex *verts,
                          int numVerts, const unsigned short *indices, int numTriangles);
/* P68 (DKR_KART_BATCH bit 2): a model draw written in place in the queue (see gfx_split.c): returns where its numVerts
 * vertices go, and in *indices where the 3 * (n0 + n1) indices go (n0 triangles with no culling, then n1 with cull1),
 * or NULL (nothing reserved: draw with gfx_split_draw_model). gfx_split_model2_end hands it over. */
GfxModelVertex *gfx_split_model2_begin(const GfxDrawState *state, const GfxModelParams *params, int numVerts, int n0,
                                       int n1, unsigned char cull1, int check, unsigned short **indices);
void gfx_split_model2_end(void);
/* Since start-up: OP_MODEL2 records, those queued with the texture factors only, and the backend's params compares
 * (DKR_KART_BATCH_CHECK) and those that differed. */
void gfx_split_model2_counts(unsigned int *records, unsigned int *slim, unsigned int *compared, unsigned int *wrong);
void gfx_split_draw_meshes(const GfxDrawState *state, const GfxModelParams *params, const GfxMeshPart *parts,
                           int numParts);
void gfx_split_mesh_free(void *mesh);
void *gfx_split_call_reserve(void (*fn)(void *), unsigned int bytes);
void gfx_split_call_commit(void *payload);
void gfx_split_call_commit_shrink(void *payload, unsigned int bytes);
/* closeFn is run on the backend thread before any record but a call of keepFn (see gfx_split.c). */
void gfx_split_set_hooks(void (*closeFn)(void), void (*keepFn)(void *));

/* Since the last call: the walk's time waiting for the backend, the backend's busy time and frames, and how often the
 * backend was woken (the profiler's "two-core renderer" line). */
/* The walk's waits for the other core since start-up, in ns (the draw mix leaves them out of each kind's time). */
unsigned long long gfx_split_walk_waited_ns(void);
/* The backend's busy time since start-up, in ns (never reset; the profiler's per-frame core times read its changes). */
unsigned long long gfx_split_backend_busy_ns(void);
unsigned int gfx_split_backend_frames(void);
/* P75 U1 (the idle map): the backend's frame period in parts, totals never reset (ns into ns[GFX_SPLIT_UNI_COUNT]);
 * returns the frames they cover. Own: its work (the GPU and screen waits at its frame end inside it); sound: the sound
 * callback's time preempting it on core 1; record wait: waiting for the walk inside a frame; between: from a frame's
 * end to the next frame's start. own + sound + record wait + between = period. */
enum { GFX_SPLIT_UNI_PERIOD, GFX_SPLIT_UNI_OWN, GFX_SPLIT_UNI_SOUND, GFX_SPLIT_UNI_RECORD_WAIT, GFX_SPLIT_UNI_BETWEEN,
       GFX_SPLIT_UNI_COUNT };
unsigned int gfx_split_unison(unsigned long long *ns);
/* P54 DKR_BACKEND_MIX: the backend's ms a timed frame by record type since this reader (0 the log, 1 the core window)
 * last asked, as one line; returns its length (0: no frame timed). */
int gfx_split_backend_mix(int reader, char *out, int size);
/* DKR_PROF_VERDICT: the same by record type for the profiler's page 1 (its own marks), each type's short name ("draws",
 * "models", ...); returns the frames timed since the last call. */
#define GFX_SPLIT_PARTS 7
int gfx_split_backend_parts(double ms[GFX_SPLIT_PARTS], const char **names);
/* P57 E DKR_FRAME_PARTS: the backend's frame start/end split into parts (ms a timed frame since this reader last asked)
 * and their self-check (DKR_FRAME_PARTS_CHECK), as one line; returns its length (0: no frame timed). */
int gfx_split_frame_parts(int reader, char *out, int size);
int gfx_split_frame_cuts(int reader, char *out, int size); // P57 E step 2 (DKR_FE_*), 0 when no cut is on
/* P61 M2 DKR_WALK_STEPS (gfx_rdp.c): the walk's ms a timed frame by step since this reader (0 the log: racers / track /
 * objects / all kinds; 1 the core window: all kinds) last asked, as one line; returns its length (0: none timed). */
int gfx_walk_steps(int reader, char *out, int size);
int gfx_walk_by8(int reader, char *out, int size); // P87 (DKR_WALK_BY8): the walk's ms by frame number modulo 8
/* The draw kind the walk is in (port_drawtag.h PORT_DRAW_*), for the walk's waits by kind. */
unsigned int gfx_walk_kind(void);
/* Whale Bay cost finder step B: the walk's drains and ring waits by kind since this reader last asked, appended to the
 * walk steps line (size 0: only starts the reader's window); returns its length. */
int gfx_split_wait_kinds(int reader, char *out, int size);
/* P75 U3 (gfx_governor.inc): the frame governor's per-race line (reset 1 starts the window; "" when off) and the
 * results' gov cells. */
int gfx_governor_line(int reset, char *out, int size);
int gfx_governor_cells(char *out, int size);
/* P85: the last level load's VRAM copies (gGfxLoadVram, gfx_rdp.c): ms at the load's end, textures copied, of them
 * started during the load, GPU jobs, written as ",<ms>,<copies>,<early>,<jobs>"; returns its length. */
int gfx_load_vram_cells(char *out, int size);
/* P85 (DKR_LOAD_VRAM_CHECK): TRUE once after a load's copies were checked, with *wrong how many differed. */
int gfx_load_vram_check_take(int *wrong);
int gfx_load_linear_cells(char *out, int size);
void gfx_load_vram_check_clear(void);
/* DKR_TEX_REUSE_CHECK: TRUE once after a load's reused textures were checked, with how many and how many differed. */
int gfx_tex_reuse_check_take(int *checked, int *wrong);
void gfx_split_take_times(unsigned long long *walkWaitNs, unsigned long long *backendBusyNs,
                          unsigned int *backendFrames, unsigned int *backendWakes);

#endif
