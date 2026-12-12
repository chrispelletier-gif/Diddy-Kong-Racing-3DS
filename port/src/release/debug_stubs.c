/*
 * A player's build (make RELEASE=1) leaves the unattended test runs (port/src/game/port_autorun.c) out; these stand in
 * for what the game and the rest of the port call. No test run is ever on.
 */
#include <ultra64.h>
#include "types.h"
#include "port.h"
#include "plat/plat.h"

s32 port_autorun_enabled(void) {
    return FALSE;
}

s32 port_autorun_active(void) {
    return FALSE;
}

s32 port_autorun_title(void) {
    return FALSE;
}

s32 port_autorun_drives(void) {
    return FALSE;
}

s32 port_autorun_time_trial(void) {
    return FALSE;
}

s32 port_autorun_quit_race(void) {
    return FALSE;
}

s32 port_autorun_load_end(void) { // P85: no bench SD writes to wait for in a player's build
    return FALSE;
}

void port_autorun_request(s32 start) {
    (void) start;
}

s32 port_autorun_switch_count(void) {
    return 0;
}

s32 port_autorun_shelved_count(void) {
    return 0;
}

s32 port_autorun_batch_count(void) {
    return 0;
}

const char *port_autorun_batch_label(s32 index) {
    (void) index;
    return "";
}

s32 port_autorun_batch_info(s32 index, s32 *races, s32 *minutes, s32 *shader) {
    (void) index;
    *races = *minutes = *shader = 0;
    return 0;
}

void port_autorun_frame(s32 updateRate) {
    (void) updateRate;
}

int port_autorun_input(unsigned short *buttons, signed char *stickX, signed char *stickY) {
    (void) buttons;
    (void) stickX;
    (void) stickY;
    return 0;
}

/* The host renderer's clipping sweep. */
s32 port_sweep_level_vertex(const void *vertices) {
    (void) vertices;
    return FALSE;
}

/* The profiler's draw kinds (port_drawtag.h): nothing is timed. */
void port_game_section(int section) {
    (void) section;
}

int port_late_begin(void) {
    return 0;
}

void port_late_part(int part) {
    (void) part;
}

void port_late_done(void) {
}

int port_shadow_count_begin(void) {
    return 0;
}

void port_shadow_add(int what, int n) {
    (void) what;
    (void) n;
}

void port_shadow_time(int what, unsigned long long ns) {
    (void) what;
    (void) ns;
}

unsigned long long port_shadow_clock(void) {
    return 0;
}

void port_shadow_update_done(unsigned long long ns) {
    (void) ns;
}

void port_draw_kind_game(int kind, int object) {
    (void) kind;
    (void) object;
}

/* The switch bench's cost rows and native meshes (DKR_SKIP_GAME_KINDS, DKR_NATIVE_MESH): both off in a player's build. */
int port_skip_game_kind(int kind) {
    (void) kind;
    return 0;
}

int port_native_mesh_for(int isRacer) {
    (void) isRacer;
    return 0;
}

unsigned int gPortLevelLoads;

int port_shadows_first(void) {
    return plat_old_3ds(); // As the switch's default (port_profile.c)
}

/* As port_profile.c's: the Old 3DS default since run 54 (PR #606). This returned 0 until b0bfa08, so a player's build
 * drew the Old 3DS's track the old way while the renderer's side (gfx_rdp.c sNativeTrackSwitch) had it on; found
 * 2026-12-10 by port/tools/release_switch_check.py's record compare. */
int port_native_track(void) {
    static int epoch = -1, on;
    if (epoch != gPlatSwitchEpoch) {
        epoch = gPlatSwitchEpoch;
        on = plat_switch("DKR_NATIVE_TRACK", plat_old_3ds()) != 0;
    }
    return on;
}

/* P72 B (profile.h): the sound callback's time inside the timed walk; a player's build times nothing */
#include "plat/profile.h"
volatile int gProfWalkCore = PROF_WALK_IDLE;
volatile unsigned long long gProfSoundInWalkNs;

void prof_sound_in_walk(unsigned long long ns) {
    (void) ns;
}

#ifndef __3DS__
/*
 * The PC build's own checks and previews of the debug tools (port/host/host_main.c, bottom_preview.c, gfx_soft.c), so
 * that `make TARGET=host RELEASE=1` links: port/tools/release_switch_check.py runs that build to list the switches a
 * player's build reads. None of them does anything here.
 */
int port_autorun_override_check(char *report, int size) {
    if (size > 0) {
        report[0] = '\0';
    }
    return 0;
}
void port_autorun_result_cells(char *out, int size) {
    if (size > 0) {
        out[0] = '\0';
    }
}
void port_sweep_camera(int *level, float pos[3], int *segment) {
    (void) level;
    (void) pos;
    (void) segment;
}
int prof_core1_test(int broken, char *report, int size) {
    (void) broken;
    if (size > 0) {
        report[0] = '\0';
    }
    return 0;
}
int prof_term_check(char *report, int size, int term_break) {
    (void) term_break;
    if (size > 0) {
        report[0] = '\0';
    }
    return 0;
}
void prof_term_preview(int oldLayout, char *out, int size) {
    (void) oldLayout;
    if (size > 0) {
        out[0] = '\0';
    }
}
int prof_verdict_preview(int which, char *out, int size) {
    (void) which;
    if (size > 0) {
        out[0] = '\0';
    }
    return 0;
}
int prof_verdict_test(int broken, char *report, int size) {
    (void) broken;
    if (size > 0) {
        report[0] = '\0';
    }
    return 0;
}
#endif
