/*
 * 60 fps steps (port.h): the main loop (src/thread3_main.c) tells this file how many retraces each logic frame took,
 * once a frame, and the PORT_* macros (include/port_step.h) in the racer, object, HUD and menu code read the two flags
 * it sets.
 */
#include <stdlib.h>

#include "plat/plat.h"
#include "port.h"
#include "port_drawtag.h"
#include "structs.h"

s32 gPortHalfStep;
s32 gPortSkipTick;
s32 gPortLogicStep;

static s32 sRateFix = -1; // -1 until DKR_RATE_FIX is read.

void port_set_logic_rate(s32 updateRate) {
    gPortLogicStep = updateRate;
    if (sRateFix < 0) {
        const char *env = plat_getenv("DKR_RATE_FIX");
        sRateFix = env == NULL || atoi(env) != 0;
        port_log("60 fps physics fix: %s\n", sRateFix ? "on" : "off");
    }
    // Only with the 60 fps cap: at 30 fps the odd 1-retrace frame (after a load, say) runs as it always did.
    if (sRateFix && updateRate == 1 && plat_frame_retraces() == 1) {
        gPortHalfStep = TRUE;
        gPortSkipTick = !gPortSkipTick;
    } else {
        gPortHalfStep = FALSE;
        gPortSkipTick = FALSE;
    }
}

/*
 * The kart stuck on two wheels (0.2 alpha report): update_racer_collision tilts a kart only from wheels 0 and 1 (roll)
 * and 0 and 2 (pitch). When those are all in the air and the kart rests on the others, say reversing and turning up
 * a ramp's edge, nothing ever changes its tilt, so it drives on one or two wheels until it falls off something.
 * On (the default), a kart car on one or two wheels eases its roll and pitch toward level, as the game already does
 * for its other vehicles (racer.c, func_80046524), until enough wheels land to tilt it from the ground again.
 */
s32 port_car_settle(void) {
    return plat_switch("DKR_CAR_SETTLE", 1) != 0;
}

/*
 * The bosses at 60 fps (Bubbler ran about 20% faster at 60 than at 30, in both fights). A boss races on the
 * game's full four-sphere kart collision, which re-measures the boss's fall from how far it really moved each frame.
 * With half steps a boss tipped onto one side settles back at about half the speed, and while a front wheel is off
 * the water it gets no drag but full throttle, so Bubbler gained speed on every wave. Rather than chase each such step
 * size effect in the boss physics, a boss runs its logic in whole 30 fps steps (exactly as at 30 fps) on every other
 * frame, and on the frames between is drawn half a step further along (src/racer.c port_boss_step).
 */
s32 port_boss_step30(void) {
    return plat_switch("DKR_BOSS_STEP30", 1) != 0;
}

/*
 * P93 (DKR_KART_ANIM30, default 0): the karts' bodies at the rate the N64 made them, with 60 fps half steps. A
 * computer kart's vertices are animated and shaded every other logic frame (15 times a second on the N64, 30 at 60 fps
 * here), each time a new set of vertices for the renderer to write. Bit 0 gives a half step frame's karts twice the
 * wait, bit 1 the player's kart too (every other frame instead of every one). The karts take turns by their racer
 * number, so their writes spread over the frames instead of all landing in one. Position, turning and wheels still
 * move every frame.
 * timer: the wait render_3d_model is about to set (1 player, 2 computer); returns the one to set.
 */
static s32 sKartAnim30;
static u32 sAnimTick, sKartAnim30Level = ~0u;

void port_kart_anim_tick(void) {
    sAnimTick++;
    if (sKartAnim30Level != gPortLevelLoads) {
        sKartAnim30Level = gPortLevelLoads;
        sKartAnim30 = plat_switch("DKR_KART_ANIM30", 0);
    }
}

s32 port_kart_anim_timer(s32 timer, s32 racerIndex) {
    s32 period = timer * 2;
    if (!gPortHalfStep || !(sKartAnim30 & (timer == 2 ? 1 : 2))) {
        return timer;
    }
    return period - (s32) ((sAnimTick + (u32) racerIndex) & (u32) (period - 1));
}

/* For the host 60 fps step check: each object's address, behaviour and behaviour data, three words apiece. */
s32 port_list_objects(u32 *out, s32 max) {
    extern Object **gObjPtrList;
    extern s32 gObjectCount;
    s32 count = 0, i;
    for (i = 0; i < gObjectCount && count < max; i++) {
        Object *obj = gObjPtrList[i];
        if (obj == NULL) {
            continue;
        }
        out[count * 3] = (u32) (uintptr_t) obj;
        out[count * 3 + 1] = (u32) obj->behaviorId;
        out[count * 3 + 2] = (u32) (uintptr_t) obj->anyBehaviorData;
        count++;
    }
    return count;
}

/*
 * The hovercraft at 60 fps (0.4 TODO: "turns 1-3% faster than the N64 in long turns"). On the PC (2026-12-01, 108
 * scripted turns on Whale Bay and Darkwater Beach, 30 against 60 fps) its steady turns already match 30 fps within
 * 0.5% (turn rate -0.2%, speed within 0.5%) since the 2026-11-09 fix in func_80046524; longer runs swing 2-3% either
 * way because a wave can tip the craft between a fast wide circle and a slow tight one, at 30 fps as well. What 60 fps
 * still had wrong is how it floats:
 *
 * func_80046524 (src/racer.c) lifts a hovercraft in water by buoyancy * unkC4 straight into its position, and the end
 * of the function measures its vertical speed from how far it moved (distance / updateRate). At 30 fps one frame's lift
 * L becomes L / 2 of speed. At 60 fps each half step lifted L / 2 (PORT_STEP), which became L / 2 of speed in one
 * retrace: twice the push per 30th of a second, so it sat half as deep in the water (Darkwater Beach, full throttle
 * turn: depth 0.85 against 1.65 at 30 fps), with less of its hull in the waves. A quarter of the lift at a half step
 * gives the same speed per 30th as the N64's step, and the same depth (1.68). DKR_HOVER_LIFT=0 is the old half.
 * Nothing changes at 30 fps.
 */
f32 port_hover_lift(f32 lift) {
    if (!gPortHalfStep) {
        return lift;
    }
    return plat_switch("DKR_HOVER_LIFT", 1) ? lift * 0.25f : lift * 0.5f;
}

/*
 * DKR_HOVER_LIFT_CHECK (switch bench row): player 1's hovercraft's mean depth in the water over a race, logged at the
 * race's end, and wrong (plat_check_report) when it floats as high as the old 60 fps half lift made it. 30 fps and
 * the fixed 60 fps sit about 1.6 deep on the bench's Bumper (PC: Whale Bay 1.65 / 1.70, Darkwater Beach 1.63 / 1.68),
 * the old half lift about 0.85. A race without a hovercraft in water reports nothing.
 */
#define HOVER_FLOAT_MIN 1.5f    // Wrong below this (old half lift 0.85-1.2, fixed 1.6-2.4).
#define HOVER_FLOAT_FRAMES 120  // In water at least this many frames, or the race says nothing.
static f32 sFloatSum;
static s32 sFloatFrames;

void port_hover_float_sample(f32 depth) {
    sFloatSum += depth;
    sFloatFrames++;
}

void port_hover_float_start(void) {
    sFloatSum = 0.0f;
    sFloatFrames = 0;
}

void port_hover_float_report(void) {
    if (plat_switch("DKR_HOVER_LIFT_CHECK", 0) && sFloatFrames >= HOVER_FLOAT_FRAMES) {
        f32 depth = sFloatSum / sFloatFrames;
        s32 wrong = depth < HOVER_FLOAT_MIN;
        port_log("hover float (DKR_HOVER_LIFT_CHECK): mean depth %.2f over %d frames in water, lift %s: %s\n",
                 (double) depth, (int) sFloatFrames, plat_switch("DKR_HOVER_LIFT", 1) ? "on" : "off (old)",
                 wrong ? "WRONG, floats too high" : "ok");
        plat_check_report("hover float", wrong);
    }
    port_hover_float_start();
}

/*
 * P93 item 5 (proposals/3ds-60fps-05-plan.md): at 60 fps the seven computer karts ran their whole logic twice as often
 * as on the N64, for a picture nobody steers. DKR_KART_STEP30=1 (default 0) runs each in whole 30 fps steps, four on
 * one frame and three on the next, and draws it one retrace further along its last step in between (src/racer.c
 * port_racer_update). Only with the 60 fps cap; at 30 fps nothing changes.
 * The bosses go the same way while it is on, and =2 is the bosses alone. Their own switch above steps on every second
 * half step and starts its count over at each frame of two retraces, so a boss loses a retrace each time the rate dips:
 * with frames of one and two retraces taking turns, Bluey got 41 checkpoints far in 80 seconds instead of 60 (PC).
 *
 * DKR_KART_STEP30_CHECK=1: each kart starts its step exactly where the last one left it, and has stepped every retrace
 * that went by. =2 is broken on purpose (rule K6): once a race a kart is left where it was drawn.
 */
s32 port_kart_step30(s32 boss) {
    s32 mode = plat_switch("DKR_KART_STEP30", 0);
    return (mode == 1 || (mode == 2 && boss)) && sRateFix > 0 && plat_frame_retraces() == 1;
}

/*
 * DKR_KART_SHADOW_ALT=1 (default 0): a computer kart's shadow is cut from the ground every other frame at the 60 fps
 * cap, and its last polygons are drawn again with new texture coordinates in between (src/tracks.c kart_shadow_again).
 * DKR_KART_SHADOW_ALT_CHECK=1 cuts those too, and compares the ground's height and the picture's place at five points
 * under the kart. The two cuts are made for karts a frame apart, so where a ledge comes into the shadow's height range
 * between them one is right to have ground the other lacks: 4 of some 47,000 on eleven tracks on the PC. More than one
 * in a thousand is wrong. =2 is broken on purpose (rule K6): the shadows drawn again are left where they were cut.
 */
s32 port_kart_shadow_alt(void) {
    return plat_frame_retraces() == 1 && plat_switch("DKR_KART_SHADOW_ALT", 0) != 0;
}

/*
 * DKR_SHADOW_STILL=1 (default 0), at any frame rate: the shadow of an object that hasn't moved since the last frame is
 * copied from that frame instead of cut again (src/tracks.c shadow_generate_still). DKR_SHADOW_STILL_CHECK=1 cuts it as
 * well and compares every corner and triangle. =2 is broken on purpose (rule K6): each copy has one corner moved a
 * unit.
 */
s32 port_shadow_still(void) {
    return plat_switch("DKR_SHADOW_STILL", 0) != 0;
}

#ifndef PORT_RELEASE
typedef struct {
    s32 run, wrong, broken;
} KartCheck;
static KartCheck sStepCheck, sShadowCheck, sStillCheck;
#define KART_CHECK_BREAK_AT 200 // The K6 break comes after this many checks, with the race under way.

static void kart_check_note(KartCheck *check, s32 wrong) {
    check->run++;
    check->wrong += wrong != 0;
}

s32 port_kart_step30_check(void) {
    return plat_switch("DKR_KART_STEP30_CHECK", 0) != 0;
}

s32 port_kart_step30_skip_undo(void) {
    if (plat_switch("DKR_KART_STEP30_CHECK", 0) != 2 || sStepCheck.broken || sStepCheck.run < KART_CHECK_BREAK_AT) {
        return FALSE;
    }
    sStepCheck.broken = TRUE;
    return TRUE;
}

void port_kart_step30_checked(s32 wrong) {
    kart_check_note(&sStepCheck, wrong);
}

s32 port_kart_shadow_alt_check(void) {
    return plat_switch("DKR_KART_SHADOW_ALT_CHECK", 0) != 0;
}

s32 port_kart_shadow_alt_break(void) {
    return plat_switch("DKR_KART_SHADOW_ALT_CHECK", 0) == 2;
}

void port_kart_shadow_alt_checked(s32 wrong) {
    kart_check_note(&sShadowCheck, wrong);
}

s32 port_shadow_still_check(void) {
    return plat_switch("DKR_SHADOW_STILL_CHECK", 0) != 0;
}

s32 port_shadow_still_break(void) {
    return plat_switch("DKR_SHADOW_STILL_CHECK", 0) == 2;
}

void port_shadow_still_checked(s32 wrong) {
    kart_check_note(&sStillCheck, wrong);
}

void port_kart_checks_start(void) {
    static const KartCheck sNone;
    sStepCheck = sNone;
    sShadowCheck = sNone;
    sStillCheck = sNone;
}

/* A check that never ran is wrong too: its row would otherwise read as passed. */
static void kart_check_report(const char *name, const KartCheck *check, s32 allowed) {
    s32 wrong = check->run == 0 || check->wrong > allowed;
    port_log("%s check: %d compared, %d wrong%s\n", name, (int) check->run, (int) check->wrong, wrong ? ", WRONG" : "");
    plat_check_report(name, wrong);
}

void port_kart_checks_report(void) {
    if (port_kart_step30_check()) {
        kart_check_report("kart step 30", &sStepCheck, 0);
    }
    if (port_kart_shadow_alt_check()) {
        kart_check_report("kart shadow", &sShadowCheck, sShadowCheck.run / 1000);
    }
    if (port_shadow_still_check()) {
        kart_check_report("still shadow", &sStillCheck, 0);
    }
    port_kart_checks_start();
}
#else
s32 port_kart_step30_check(void) {
    return FALSE;
}
s32 port_kart_step30_skip_undo(void) {
    return FALSE;
}
void port_kart_step30_checked(s32 wrong) {
    (void) wrong;
}
s32 port_kart_shadow_alt_check(void) {
    return FALSE;
}
s32 port_kart_shadow_alt_break(void) {
    return FALSE;
}
void port_kart_shadow_alt_checked(s32 wrong) {
    (void) wrong;
}
s32 port_shadow_still_check(void) {
    return FALSE;
}
s32 port_shadow_still_break(void) {
    return FALSE;
}
void port_shadow_still_checked(s32 wrong) {
    (void) wrong;
}
void port_kart_checks_start(void) {
}
void port_kart_checks_report(void) {
}
#endif
