#ifndef GFX_MODEL_PARTS_H
#define GFX_MODEL_PARTS_H

/*
 * DKR_MSPLIT_CHECK: the self-check of the backend's model/mesh draw parts (gfx_backend.h GFXB_MSPLIT_*, P61 M3). The
 * parts are timed by marks inside gfxb_draw_model and gfxb_draw_meshes; gfx_split.c times the same records as one
 * bucket of its own ("model/mesh"). Both include the clock reads, so they are compared raw, on the same frames. The
 * parts lie inside the bucket's records (DKR_MSPLIT_SCOPE), so they can never be larger than it; what lies outside
 * them is each record's lines before the draw's marks (skip_invisible, dp_draw, the hang report). Parts larger than
 * the bucket mean draws counted that the bucket never timed (the 2026-11-29 bug: menus and loads before the race,
 * 1.4-8.1x the bucket on Whale Bay); parts far smaller mean a path the marks miss.
 * Agrees when the parts are 60-105% of the bucket; a bucket of 0 (no model records timed) needs parts of at most
 * 0.01 ms a frame. ticksMs: clock ticks a millisecond.
 */
static inline int gfx_model_parts_agree(unsigned long long bucket, unsigned long long parts, unsigned int frames,
                                        unsigned long long ticksMs) {
    if (bucket == 0) {
        return parts <= (unsigned long long) frames * ticksMs / 100;
    }
    return parts * 100 <= bucket * 105 && parts * 100 >= bucket * 60;
}

#endif
