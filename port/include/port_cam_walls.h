#ifndef PORT_CAM_WALLS_H
#define PORT_CAM_WALLS_H
/*
 * DKR_CAM_OFF_WALLS: where on its own path a cutscene camera is drawn from while it flies through level walls
 * (track_camera_off_wall in src/tracks.c). Plain C, so port/tools/cam_walls_test.c tests it as it is.
 *
 * Just in front of a one-sided wall the camera sees it as a strip down the screen for a frame; behind it the wall is
 * culled. DKR_CAM_OFF_WALL takes the camera on past a wall it is about to cross. Banjo's intro shot flies through two
 * walls 6 units apart: the step past the first one stopped in front of the second, whose strip was then wider than the
 * line it replaced. So the stretches in front of all the walls right beside the camera are joined, and when the camera
 * is in one, it is drawn from the nearer end of it: a little behind its real place or a little ahead of it. The
 * stretch is a length of path, not a frame's move, so it comes out the same at 20, 30 and 60 fps. Only walls the
 * camera nearly touches count: others only have their plane crossed far from the wall itself, and moving for those
 * too shook the camera in Wizpig's shot.
 */
#define CAM_WALLS_MAX 16
#define CAM_WALLS_NEAR 64.0f  /* How near a wall (its nearest point, not its plane) must be to count */
#define CAM_WALLS_FRONT 9.0f  /* The stretch in front of a wall to keep out of, in units along the path */
#define CAM_WALLS_BEHIND 0.5f /* How far past a wall is behind it */
#define CAM_WALLS_SHIFT 8.0f  /* The furthest the picture may be from the camera's real place */
/* In 3D each eye is up to 3 units to the side of the camera (separation 0.025 times the screen's depth, 130: gfx_c3d.c),
 * so an eye can still be in front of a wall the camera has cleared. This much is added to all three lengths above. */
#define CAM_WALLS_EYES 3.5f

/* How far along its path (negative: back) to draw the camera from. step is how far DKR_CAM_OFF_WALL takes it on, at[]
 * how far ahead of the camera each near wall's plane is, eyes CAM_WALLS_EYES in 3D and 0 in 2D. */
static inline float cam_walls_shift(const float *at, int count, float step, float eyes) {
    float back = 0.0f, ahead = step;
    int i, moved = 1, joined = 0;
    while (moved) {
        moved = 0;
        for (i = 0; i < count; i++) {
            float from = at[i] - CAM_WALLS_FRONT - eyes, to = at[i] + CAM_WALLS_BEHIND + eyes;
            if (from < ahead && to > back && (from < back || to > ahead)) {
                moved = joined = 1;
                back = from < back ? from : back;
                ahead = to > ahead ? to : ahead;
            }
        }
    }
    if (!joined) {
        return step;
    }
    if (ahead > -back) {
        ahead = back;
    }
    return ahead > CAM_WALLS_SHIFT + eyes || ahead < -CAM_WALLS_SHIFT - eyes ? step : ahead;
}
#endif
