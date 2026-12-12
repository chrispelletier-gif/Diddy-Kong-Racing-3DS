/*
 * Host test of port/3ds/shader_marker.h (DKR_MTX2_RACE_ARM, 2026-12-07): what a slim shader's hang marker says at a
 * start, when the two-matrix marker is armed, and when the two-matrix program may draw. Also replays the start-up
 * sequence that switched the kart kit off in Confirm bench run 99 (a start closed in the menus left "testing").
 *
 *   gcc -Wall -Werror -std=gnu99 -Iport/3ds -o /tmp/t port/tools/shader_marker_test.c && /tmp/t
 *   gcc -Wall -Werror -std=gnu99 -Iport/3ds -DSHADER_MARKER_BREAK -o /tmp/tb port/tools/shader_marker_test.c && ! /tmp/tb
 * The second (rule K6) keeps a "testing" marker as a pass, so a real hang would draw again: it must fail.
 */
#include <stdio.h>
#include "shader_marker.h"

static int sFailed;

static void expect(int got, int want, const char *what) {
    if (got != want) {
        printf("FAIL %s: got %d, want %d\n", what, got, want);
        sFailed++;
    }
}

/* One start of the game, as gfx_c3d.c runs the two-matrix marker; marker: what is on the SD card (updated).
 * menuFrames: frames before the race (the kit asks from the race on); raceFrames: frames of the race, 0 for a start
 * closed in the menus; hangAt: the frame of the race the GPU locks at, or -1. Returns how many frames it drew with. */
static int one_start(char *marker, int version, int raceArm, int menuFrames, int raceFrames, int hangAt) {
    int hung = 0, armed = 0, testFrame = -1, asked = 0, drawn = 0, frame, action;
    action = shader_marker_action(marker[0] != '\0' ? marker : NULL, version, raceArm);
    if (action == SHM_HUNG) {
        hung = 1;
        snprintf(marker, 32, "hung %d", version);
    } else if (action == SHM_PASSED) {
        testFrame = -2;
    }
    for (frame = 0; frame < menuFrames + raceFrames; frame++) {
        int racing = frame >= menuFrames;
        // Frame start: arm (as model_programs_frame_start)
        if (shader_marker_arm_wanted(1, raceArm, asked || armed) && !armed && !hung && testFrame == -1) {
            snprintf(marker, 32, "testing %d", version);
            armed = 1;
        }
        asked = 0;
        if (racing) {
            asked = 1; // The kit asks for the program (gfxb_model_mtx2_ok)
            if (shader_marker_may_draw(1, hung, raceArm, armed, testFrame)) {
                if (racing && frame - menuFrames == hangAt) {
                    return -1; // The console locked: the marker stays as it is
                }
                if (testFrame == -1) {
                    testFrame = frame;
                }
                drawn++;
            }
        }
        if (testFrame >= 0 && frame >= testFrame + 30) {
            testFrame = -2;
            snprintf(marker, 32, "passed %d", version);
        }
    }
    return drawn;
}

int main(void) {
    char marker[32];

    expect(shader_marker_action(NULL, 3, 1), SHM_TRY, "no marker");
    expect(shader_marker_action("testing 3\n", 3, 1), SHM_HUNG, "testing 3");
    expect(shader_marker_action("hung 3\n", 3, 1), SHM_HUNG, "hung 3");
    expect(shader_marker_action("hung 2\n", 3, 1), SHM_TRY, "hung 2 is stale for version 3");
    expect(shader_marker_action("testing 2\n", 3, 1), SHM_TRY, "testing 2 is stale for version 3");
    expect(shader_marker_action("passed 3\n", 3, 1), SHM_PASSED, "passed 3 kept");
    expect(shader_marker_action("passed 3\n", 3, 0), SHM_TRY, "passed 3, old way: tried again");
    expect(shader_marker_action("passed 2\n", 3, 1), SHM_TRY, "passed 2 is another version");
    expect(shader_marker_action("unused 3\n", 3, 1), SHM_TRY, "unused 3");

    expect(shader_marker_arm_wanted(1, 0, 0), 1, "old way arms from start-up");
    expect(shader_marker_arm_wanted(1, 1, 0), 0, "race arm: not before the kit asks");
    expect(shader_marker_arm_wanted(1, 1, 1), 1, "race arm: once asked");
    expect(shader_marker_arm_wanted(0, 1, 1), 0, "switched off");

    expect(shader_marker_may_draw(1, 0, 1, 0, -1), 0, "race arm: not before armed");
    expect(shader_marker_may_draw(1, 0, 1, 1, -1), 1, "race arm: armed");
    expect(shader_marker_may_draw(1, 0, 1, 0, -2), 1, "race arm: passed earlier");
    expect(shader_marker_may_draw(1, 1, 1, 1, -2), 0, "hung");
    expect(shader_marker_may_draw(0, 0, 1, 1, -2), 0, "not usable");
    expect(shader_marker_may_draw(1, 0, 0, 0, -1), 1, "old way draws before armed");

    // Run 99's sequence, the old way: a start closed in the menus leaves "testing", the next start leaves it off.
    marker[0] = '\0';
    one_start(marker, 3, 0, 300, 0, -1);
    expect(marker[0] == 't', 1, "old way: menus-only start leaves testing");
    expect(one_start(marker, 3, 0, 300, 600, -1), 0, "old way: next start draws nothing (left off)");

    // The same with DKR_MTX2_RACE_ARM: no marker from the menus, and the race draws and passes.
    marker[0] = '\0';
    one_start(marker, 3, 1, 300, 0, -1);
    expect(marker[0] == '\0', 1, "race arm: menus-only start writes no marker");
    expect(one_start(marker, 3, 1, 300, 600, -1), 599, "race arm: the race draws (one frame the old way)");
    expect(marker[0] == 'p', 1, "race arm: passed");
    // A pass is kept: the next start draws from its first race frame and writes nothing.
    expect(one_start(marker, 3, 1, 300, 600, -1), 600, "race arm: a pass is kept");
    expect(marker[0] == 'p', 1, "race arm: still passed");
    one_start(marker, 3, 1, 300, 0, -1);
    expect(marker[0] == 'p', 1, "race arm: a menus-only start keeps the pass");

    // A real hang still switches it off, and stays off.
    marker[0] = '\0';
    expect(one_start(marker, 3, 1, 300, 600, 5), -1, "race arm: hang at race frame 5");
    expect(marker[0] == 't', 1, "race arm: the hang leaves testing");
    expect(one_start(marker, 3, 1, 300, 600, -1), 0, "race arm: after a hang, left off");
    expect(marker[0] == 'h', 1, "race arm: hung written");
    expect(one_start(marker, 3, 1, 300, 600, -1), 0, "race arm: hung stays off");

    if (sFailed) {
        printf("shader_marker_test: %d FAILED\n", sFailed);
        return 1;
    }
    printf("shader_marker_test: all passed\n");
    return 0;
}
