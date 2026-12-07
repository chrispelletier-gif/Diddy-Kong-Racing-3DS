/*
 * The slim shaders' hang markers (gfx_c3d.c ShaderTest: track_slim, wave_shader, kart_mtx2 files in the data
 * directory): what a marker says at a start, when the two-matrix one is armed, and when the two-matrix program may draw.
 * Kept free of the 3DS headers so that a PC test (port/tools/shader_marker_test.c) checks it.
 *
 * A marker says "testing V" from before the shader's first draw until 30 frames have been drawn with it ("passed V").
 * A start that finds "testing V" (or the "hung V" an earlier start wrote for it) leaves the shader off: the console
 * locked while it was being tried. V is the shader's test version; another version is tried again.
 *
 * DKR_MTX2_RACE_ARM (default 1, 2026-12-07; Confirm bench run 99): the old way armed the two-matrix marker at the first
 * frame of every start (the kart kit wants the program from start-up, menus included) and wrote "passed" only after 30
 * frames of kit karts, so a start closed before a race (the Long send test, a quit from the menus) left "testing", and
 * the next start read a hang and switched the kit off for good (kart_mtx2_m1.txt "hung 2", no GPU hang). With the
 * switch: the marker is armed only when the kit asks for the program (a race's karts), the program draws only once it
 * is armed (the kit draws those karts the old way until then, one frame), and a "passed V" from an earlier start is
 * kept (not tried again). A real hang still leaves "testing" and still switches it off.
 */
#ifndef SHADER_MARKER_H
#define SHADER_MARKER_H

#include <stdlib.h>
#include <string.h>

enum {
    SHM_TRY,    // No marker of this version: try the shader (armed before its first draw)
    SHM_HUNG,   // "testing V" or "hung V": the console locked with it, leave it off
    SHM_PASSED, // "passed V" and passes are kept: draw with it, no marker written
};

/* text: the marker (NUL-terminated), or NULL if there is none. keepPass: a pass from an earlier start is kept. */
static inline int shader_marker_action(const char *text, int version, int keepPass) {
    if (text == NULL) {
        return SHM_TRY;
    }
#ifdef SHADER_MARKER_BREAK
    if (keepPass && strncmp(text, "testing ", 8) == 0) { // K6: a hang kept as a pass
        return SHM_PASSED;
    }
#endif
    if ((strncmp(text, "testing ", 8) == 0 && atoi(text + 8) == version) ||
        (strncmp(text, "hung ", 5) == 0 && atoi(text + 5) == version)) {
        return SHM_HUNG;
    }
    if (keepPass && strncmp(text, "passed ", 7) == 0 && atoi(text + 7) == version) {
        return SHM_PASSED;
    }
    return SHM_TRY;
}

/* At a frame start: whether the marker should be armed ("testing" written) for this frame. switchOn: the program is
 * usable and wanted at all; raceArm: DKR_MTX2_RACE_ARM; asked: the kit asked for the program since the last frame start. */
static inline int shader_marker_arm_wanted(int switchOn, int raceArm, int asked) {
    return switchOn && (!raceArm || asked);
}

/* Whether the two-matrix program may draw now. testFrame: -1 before its first draw, the frame of it, -2 once passed. */
static inline int shader_marker_may_draw(int usable, int hung, int raceArm, int armed, int testFrame) {
    return usable && !hung && (!raceArm || armed || testFrame != -1);
}

#endif
