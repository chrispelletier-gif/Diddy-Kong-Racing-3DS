#ifndef PORT_GFX_GX_WATER2_H
#define PORT_GFX_GX_WATER2_H
/*
 * Shader water (graphics upgrade G22b, DKR_GX_WATER2 / Settings > Picture > Shader water; New 3DS only).
 *
 * The water's own triangles drawn once more, lit by the PICA200's fragment lighting, the one per-pixel maths the
 * 3DS GPU has: a normal map (bump mapping, a tiling field of small waves) gives every pixel its own surface normal;
 * the sun's highlight on it (a specular lookup table of N.H) makes the glints, so they sit where the sun's
 * reflection really falls for that pixel and that camera, crowd into a glittering path towards the sun and move as
 * the waves scroll and the camera turns; a fresnel lookup table of N.V adds the sky's sheen, stronger at a grazing
 * angle (far water) than looking down (near water), and rippled by the same normals. A second, larger texture
 * scrolling the other way (the glint mask) breaks the waves' repeat. The pass is added on top of the water the game
 * drew (as the earlier sparkle and ripple layers were) and fades into the fog with it.
 *
 * The lighting is worked out in world space: the walk gives each corner the vector from it to the camera (world
 * units, not normalised, so it stays right when the backend cuts a triangle: it is linear in clip space), the normal
 * map's tangent space is turned onto the water's up axis by one fixed quaternion, and the sun is one world-space
 * direction. What is here is shared by both renderers, so the PC's pictures follow the same maths as the 3DS GPU:
 * gfx_soft.c works each pixel out as the PICA's lighting does (same tables, same inputs), gfx_c3d.c hands the same
 * tables to citro3d's light environment.
 */

/* The tables' functions of x in 0..1 (the PICA's lookup tables take |N.H| and |N.V|, 256 entries, linear between). */
#define GX_WATER2_SHINE_TIGHT 160.0f /* The glints: a tight Blinn lobe, each wave's crest catching the sun */
#define GX_WATER2_SHINE_WIDE 16.0f   /* The sun's broad gleam on the water around them */
#define GX_WATER2_WIDE_PART 0.10f

static inline float gx_water2_powf(float x, float e) {
    // x^e for x in 0..1 with no libm (the 3DS game files have none declared): exp2(e * log2(x)) by squaring.
    float r = 1.0f;
    int n = (int) e;
    while (n > 0) {
        if (n & 1) {
            r *= x;
        }
        x *= x;
        n >>= 1;
    }
    return r;
}

/* D0: specular of N.H. */
static inline float gx_water2_d0(float nh) {
    float v = gx_water2_powf(nh, (float) GX_WATER2_SHINE_TIGHT) +
              GX_WATER2_WIDE_PART * gx_water2_powf(nh, GX_WATER2_SHINE_WIDE);
    return v > 1.0f ? 1.0f : v;
}

/* FR: the sky's share in the water's colour against N.V, after Schlick: 0.02 head-on, rising as the view grazes the
 * water, as the game's water is already coloured: what this adds is only the extra brightness of a grazing angle. A
 * fourth power, not the fifth, and flat at 0.57 for the last 0.15 of N.V: right at the grazing angle the smallest
 * ripple moved the steep Schlick curve from dark to bright, and the far water streaked (PC pictures). */
static inline float gx_water2_fresnel(float nv) {
    float k = (1.0f - nv) * 1.18f, k4;
    k = k > 1.0f ? 1.0f : k;
    k4 = k * k * k * k;
    return 0.02f + 0.55f * k4;
}

/* The sun (unit vector towards it, world: y up) and the colours, 0..255. One sun for every track: about 35 degrees
 * up. */
#define GX_WATER2_SUN_X 0.42f
#define GX_WATER2_SUN_Y 0.57f
#define GX_WATER2_SUN_Z 0.71f
#define GX_WATER2_SUN_RGB 0xE8F6FFu   /* 0xBBGGRR: the glints, a little warm */
#define GX_WATER2_SKY_RGB 0x6E5A46u   /* 0xBBGGRR: the sheen added at a grazing angle (scaled by FR) */

/* The textures: the normal map (RGBA8, x y z as 0..255) and the glint mask (LA8), both tiling. */
#define GX_WATER2_BUMP_SIZE 128
#define GX_WATER2_MASK_SIZE 64
#define GX_WATER2_SLOPE 0.35f /* The normal map's waves: how steep (0.55 caught the sun on every ripple) */

#endif
