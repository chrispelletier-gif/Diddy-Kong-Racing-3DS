/*
 * DKR_CAM_OFF_WALLS: host test that a cutscene camera flying through two walls close together (the intro's Banjo shot:
 * planes 5.76 units apart along its path) is never drawn from just in front of either one, whatever the frame rate and
 * wherever its frames fall. The camera's start is moved in small steps, at Banjo's speed at 20, 30 and 60 fps. It must
 * also stay within CAM_WALLS_SHIFT of its real place, and never be drawn further back than on the frame before.
 * All of it in 2D and in 3D, where each eye, up to 3 units either side along the path, must be clear too.
 * Rule K6: --break (each wall stepped past on its own, as DKR_CAM_OFF_WALL does alone) must report.
 * Exit status 0 when it comes out as it should.
 *   gcc -Wall -Werror -std=gnu99 -Iport/include -o /tmp/t port/tools/cam_walls_test.c && /tmp/t && /tmp/t --break
 */
#include <stdio.h>
#include <string.h>
#include "port_cam_walls.h"

#define FACING 0.93f /* How squarely the camera flies at the walls: a wall's distance over its distance along the path */

/* DKR_CAM_OFF_WALL's own step (track_camera_off_wall): past every wall within 8 units that the next frame crosses. */
static float one_wall_step(const float *at, int count, float move) {
    float step = 0.0f;
    int i;
    for (i = 0; i < count; i++) {
        float past = at[i] + 0.5f / FACING;
        if (at[i] > 0.0f && at[i] * FACING < 8.0f && at[i] < move && past > step) {
            step = past;
        }
    }
    return step > move ? move : step;
}

int main(int argc, char **argv) {
    static const float walls[2] = { 0.0f, 5.76f }, moves[3] = { 18.3f, 12.2f, 6.1f };
    int broken = argc > 1 && strcmp(argv[1], "--break") == 0;
    int m, start, i, frames = 0, inFront = 0, far = 0, backwards = 0;
    for (m = 0; m < 6; m++) {
        float move = moves[m % 3], eyes = m < 3 ? 0.0f : CAM_WALLS_EYES;
        for (start = 0; start < 2000; start++) {
            float x = -60.0f - move * start / 2000.0f, last = -1000.0f;
            for (; x < 60.0f; x += move) {
                float at[2], shift, view, eye;
                int count = 0;
                for (i = 0; i < 2; i++) {
                    float ahead = walls[i] - x;
                    if (ahead < 3.0f * CAM_WALLS_FRONT && ahead > -3.0f * CAM_WALLS_FRONT) {
                        at[count++] = ahead;
                    }
                }
                shift = one_wall_step(at, count, move);
                if (!broken) {
                    shift = cam_walls_shift(at, count, shift, eyes);
                }
                view = x + shift;
                frames++;
                for (i = 0; i < 2; i++) {
                    for (eye = eyes > 0.0f ? -3.0f : 0.0f; eye <= 3.0f; eye += 6.0f) {
                        inFront += view + eye < walls[i] - 0.01f && view + eye > walls[i] - CAM_WALLS_FRONT + 0.01f;
                    }
                }
                far += shift > CAM_WALLS_SHIFT + eyes || shift < -CAM_WALLS_SHIFT - eyes;
                backwards += view < last - 0.01f;
                last = view;
            }
        }
    }
    printf("%d frames: %d drawn from just in front of a wall, %d too far from the camera's place, %d moving back%s\n",
           frames, inFront, far, backwards, broken ? " (--break)" : "");
    return broken ? inFront == 0 : (inFront || far || backwards);
}
