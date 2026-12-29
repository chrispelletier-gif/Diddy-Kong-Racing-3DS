/*
 * The software renderer (host/gfx_soft.c) built into the 3DS port under other names, as a reference for comparing
 * the GPU renderer against on identical frames (DKR_DIFF_EVERY, see gfx_rdp.c).
 */
#define gfxb_init refb_init
#define gfxb_start_frame refb_start_frame
#define gfxb_texture_room_kb refb_texture_room_kb
#define gfxb_end_frame refb_end_frame
#define gfxb_clear_color refb_clear_color
#define gfxb_clear_depth refb_clear_depth
#define gfxb_draw_triangles refb_draw_triangles
#define gfxb_draw_indexed refb_draw_indexed
#define gfxb_texture_upload refb_texture_upload
#define gfxb_texture_free refb_texture_free
#define gfxb_texture_share refb_texture_share
#define gfxb_gpu_transform refb_gpu_transform
#define gfxb_cpu_cull_ok refb_cpu_cull_ok
#define gfxb_cpu_cull_margin refb_cpu_cull_margin
#define gfxb_model_check refb_model_check
#define gfxb_model_band refb_model_band
#define gfxb_box_test_band refb_box_test_band
#define gfxb_draw_model refb_draw_model
#define gfxb_mesh_create refb_mesh_create
#define gfxb_mesh_free refb_mesh_free
#define gfxb_draw_meshes refb_draw_meshes
#define gfxb_mesh_vertices refb_mesh_vertices
#define gfxb_mesh_written refb_mesh_written
#define gfxb_kit_fence_call refb_kit_fence_call
#define gfxb_kit_done refb_kit_done
#define gfxb_scratch_alloc refb_scratch_alloc
#define gfxb_scratch_free refb_scratch_free
#define gfxb_kit_flush refb_kit_flush
#define gfxb_soft_save_png refb_save_png
#define gfxb_gpu_kinds_frame refb_gpu_kinds_frame
#define gfxb_gpu_kind refb_gpu_kind
#define gfxb_gpu_kind_call refb_gpu_kind_call
#define gfxb_wave_table refb_wave_table
#define gfxb_wave_table_call refb_wave_table_call
#define gfxb_wave_tile refb_wave_tile
#define gfxb_wave_tile_call refb_wave_tile_call
#define gfxb_wave_shader_ok refb_wave_shader_ok
#define gfxb_draw_water2_call refb_draw_water2_call
#define gfxb_water2_ok refb_water2_ok
#define gfxb_gx_big_ok refb_gx_big_ok
#define gfxb_gx_big_call refb_gx_big_call
#define gfxb_model_mtx2 refb_model_mtx2
#define gfxb_model_mtx2_call refb_model_mtx2_call
#define gfxb_model_mtx2_ok refb_model_mtx2_ok
#define gfxb_mtx2_left_off refb_mtx2_left_off
#define gfxb_shader_left_off refb_shader_left_off
#define gfxb_draw_kart refb_draw_kart
#define gfxb_draw_kart_call refb_draw_kart_call
#define gfxb_interp_frame refb_interp_frame
#define gfxb_interp_rows refb_interp_rows
#define gfxb_interp_stats refb_interp_stats
#define gfxb_interp_call refb_interp_call
#define gfxb_interp_check_counts refb_interp_check_counts
#define gfxb_walk_frame_start refb_walk_frame_start
#define gfxb_walk_draw_indexed refb_walk_draw_indexed
#define gfxb_walk_coverage refb_walk_coverage
#define gfxb_model_split_totals refb_model_split_totals
#define gfxb_textures_to_vram_now refb_textures_to_vram_now
#define gfxb_textures_to_vram_early refb_textures_to_vram_early
#define gGfxLoadVram gRefbLoadVram
#define gGfxbModelSplitOn gRefbModelSplitOn
#define gfxb_frame_parts_totals refb_frame_parts_totals
#define gfxb_frame_cuts_line refb_frame_cuts_line
#define gGfxbFramePartsOn gRefbFramePartsOn
#define gfxb_sprite_points refb_sprite_points
#define gfxb_draw_sprites refb_draw_sprites
#define gfxb_sprite_table refb_sprite_table
#define gfxb_draw_sprite_table refb_draw_sprite_table
#define host_frames_rendered ref_frames_rendered
#define gfxb_soft_ready refb_ready
// The whole-screen buffers from the heap, only once a snapshot or DKR_DIFF_EVERY starts it (refb_init)
#define GFX_SOFT_HEAP_BUFFERS 1
#include <stdlib.h>
// None of the host renderer's own debug settings apply here.
#define getenv(name) ((char *) 0)
#include "../host/gfx_soft.c"
