/*
 * Unattended test run: races every track with every character, one after another, with the game's AI driving the
 * player's kart, and records a performance profile and the outcome of each race.
 *
 * It is started and stopped with the "Test run" button on the bottom screen of the 3DS, or always runs with:
 *   DKR_AUTORUN=1                   Turns it on (and the profiler with it).
 *   DKR_AUTORUN_TRACKS=all|id,...   Tracks to race (ASSET_LEVEL_* ids). Default: the 20 tracks of the tracks menu.
 *   DKR_AUTORUN_CHARACTERS=all|n,... Characters (Krunch 0, Bumper 1, Tiptup 2, Conker 3, Timber 4, Banjo 5,
 *                                   Drumstick 6, Pipsy 7, T.T. 8, Diddy 9). Default: all ten.
 *   DKR_AUTORUN_VEHICLES=all        Also every other vehicle a track allows (default: only its usual vehicle).
 *   DKR_AUTORUN_TIMEOUT=seconds     A race that hasn't finished by then is stopped and counted as a timeout (300).
 *   DKR_AUTORUN_LOOP=1              Start over after the last race, forever.
 *   DKR_AUTORUN_RESTART=1           Start from the first race instead of resuming.
 *   DKR_AUTORUN_SNAPSHOT=1          Also save a snapshot (GPU and reference images) after each race finishes.
 *   DKR_AUTORUN_TIME_TRIAL=1        Race in time trial (alone, with the ghosts) instead of against the field.
 *   DKR_AUTORUN_LINGER=seconds      Stay this long after the finish line (8), pressing A three times from 2 seconds on
 *                                   (2.5 seconds apart) to bring up the post-race screen and its framed replay, as a
 *                                   player would. For checking that screen on the PC build.
 *
 * The GPU benchmark is a short run instead: the heaviest races of the hardware test runs, each raced once with every
 * render setting of sBenchConfigs (anti-aliasing 4x, 2x or off, 30 or 60 fps), with the
 * profiler's numbers for each set side by side in the results. About 30 minutes. It replaced the anti-aliasing
 * benchmark of roadmap item G0 (AA off and on only). It is started with the "GPU bench" button in the Test run
 * confirmation, or always runs with:
 *   DKR_AUTORUN_BENCH=1               Turns it on (instead of the full run).
 *   DKR_AUTORUN_BENCH_TRACKS=id,...   Tracks (default: Jungle Falls, Crescent Island and Haunted Woods, the slowest
 *                                     tracks of the quick tests after P5, all GPU-bound with 4x anti-aliasing).
 *   DKR_AUTORUN_BENCH_CHARACTER=n     Character (default Bumper, whose races were the heaviest there).
 *   DKR_AUTORUN_BENCH_CONFIGS=n,...   The settings to race (indexes into sBenchConfigs; default all).
 * It keeps its own files (gpu_bench_state.txt, gpu_bench_results.csv with "config" and "pct_60fps" columns), so a
 * full run it interrupts carries on afterwards. DKR_AUTORUN_TIMEOUT, _LOOP and _RESTART apply to it too.
 *
 * The switch bench (roadmap P29) is the GPU benchmark's twin for the renderer's experimental switches (sSwitches): the
 * same heavy races, once with every switch at its usual setting and once with each switch flipped by itself, set in
 * the program at the start of each race (plat_override_switch), so env.txt needs no editing. The races keep the
 * player's render settings, which the results name. About 6 minutes a switch plus 6 for the usual settings. New
 * experiments add a line to sSwitches. It is started with the "Switch bench" button in the Test run confirmation,
 * or always runs with:
 *   DKR_AUTORUN_SWITCH=1              Turns it on (instead of the full run).
 *   DKR_AUTORUN_SWITCH_TRACKS=id,...  Tracks (default: the GPU benchmark's three).
 *   DKR_AUTORUN_SWITCH_CHARACTER=n    Character (default Bumper).
 *   DKR_AUTORUN_SWITCH_CONFIGS=n,...  The races' switch sets: 0 every switch at its usual setting, n switch n-1 of
 *                                     sSwitches flipped, and with two switches or more a last one with all of
 *                                     them flipped together (default all).
 *   DKR_AUTORUN_SWITCH_BATCH=n        Old 3DS: only bench batch n (enum BenchBatch: 1 Bench 20, 2 Bench 22, 3 Bench
 *                                     23 (stamp, rdp sound and material send checks), 4 Bench 24 (kart kit), 5 Bench
 *                                     25 (cost finder), 6 Bench 26 (leftover draws), 7 Bench 27 (sprites and HUD),
 *                                     8 Bench 31 (load time, race start and hub entry; was Bench 28), 9 Bench 29
 *                                     (draw cost), 10 Bench 32 (kart detail, lean), 11 the Confirm bench, 12 Bench
 *                                     33 (kart page, lean), 13 Bench 34 (audit frame, lean), 14 Bench 35 (Old
 *                                     3DS 3D, lean), 15 Bench 36 (shaders, lean), 16 Bench 37 (the sound core 3D
 *                                     check, lean), 17 3D: every track (lean), 18 Bench 38 (text check, lean),
 *                                     19 Bench 39 (core 1 check, lean), 20 GPU freeze ladder 2); New
 *                                     3DS: 21 the 3D bench, 22 the Texture pack test, 23 the Graphics upgrades;
 *                                     the
 *                                     Test run menu's buttons start them on the console, no env.txt needed).
 * Its files are switch_bench_state.txt and switch_bench_results.csv (with "config" and "pct_60fps" columns, as the
 * GPU benchmark's).
 *
 * The quick test is the other short run: the slowest tracks of the full run, twice each with one character and the
 * player's own anti-aliasing setting, about 20 minutes. It is for telling whether a change made the slow spots
 * faster: its results compare each track with the quick test before it (usually the previous build). It is started
 * with the "Quick test" button in the Test run confirmation, or always runs with:
 *   DKR_AUTORUN_QUICK=1               Turns it on (instead of the full run).
 *   DKR_AUTORUN_QUICK_TRACKS=id,...   Tracks (default: Haunted Woods, Jungle Falls, Crescent Island, Whale Bay and
 *                                     EverFrost Peak, the slowest of hardware test run issue #12: three GPU-bound car
 *                                     tracks, one renderer-bound hover and one plane track).
 *   DKR_AUTORUN_QUICK_CHARACTER=n     Character (default Bumper, as the anti-aliasing benchmark).
 *   DKR_AUTORUN_QUICK_PASSES=n        Races per track (2).
 * Its files are quick_test_state.txt and quick_test_results.csv (with a "build" column).
 * For reproducing a driving bug by hand on the host build (any mode):
 *   DKR_AUTORUN_MANUAL=s              After s seconds of each race the AI lets go of the player's kart (and nothing
 *                                     puts it back at a checkpoint), and DKR_MANUAL_INPUT drives it instead: a
 *                                     DKR_INPUT style script whose step times are 60ths of a second from that moment.
 *                                     Each frame logs a "man" line with the kart's speed, tilt and grounded wheels.
 *
 * The boss fights test races every boss once (Tricky, Bluey, Bubbler, Smokey and Wizpig, the first and the second
 * fight of each), with one character, about half an hour. Boss levels aren't on the tracks menu, so the full run
 * never races them. It is started with the "Boss fights" button in the Test run confirmation, or always runs with:
 *   DKR_AUTORUN_BOSS=1                Turns it on (instead of the full run).
 *   DKR_AUTORUN_BOSS_TRACKS=id,...    Levels (default: the ten boss fights).
 *   DKR_AUTORUN_BOSS_CHARACTER=n      Character (default Bumper, as the other short runs).
 *   DKR_AUTORUN_BOSS_PASSES=n         Races per boss (1).
 * Its files are boss_test_state.txt and boss_test_results.csv (with a "build" column).
 *
 * The whole game run covers as much of the game as can be played without a person: a pass through the menus (title,
 * options, character select, the adventure and tracks menus), every race track with every vehicle it allows (the
 * characters taking turns), each race again in its adventure form with its silver coins, the four battle arenas, the ten
 * boss fights, and a tour of every hub of the overworld, where the kart is put in each part (segment) of the map in turn
 * and turned all the way round, as no AI course runs there. The adventure levels play with an everything-unlocked
 * progress in memory (the save files are never written, and the progress is put back when the run ends). Each part ends
 * with a progress report: the run's issue is made after the first part and each later part adds a comment with its
 * table (fps, 1% low, what limits it, hitches), so a run of several hours can be followed as it goes; no race starts
 * while a report is going out. The short variant (about an hour, for gathering profile-guided compiling data) races one
 * lap of each track with its usual vehicle, two silver coin races, one boss and one hub. It is started with the "Whole
 * game" or "Whole game (short)" row of the Test run menu, or always runs with:
 *   DKR_AUTORUN_WHOLE=1|2             Turns it on (2: the short variant).
 *   DKR_AUTORUN_WHOLE_PARTS=mrcabh    Only these parts: menus, races, coins, arenas, bosses, hubs (default all).
 *   DKR_AUTORUN_WHOLE_LEVELS=id,...   Only the stops in these levels (the menus are level 21, the front end).
 *   DKR_AUTORUN_REPORT_MINUTES=n      A progress report at least this often too (default 30; 0 only after each part).
 * Its files are wholegame_state.txt and wholegame_results.csv (with "stop", "part" and "build" columns); the issue's
 * number is kept in test_run_issue.txt. port_autorun_section_done (weak, empty) is called as each part ends.
 *
 * The order is character by character, each over every track, so stopping early still covers every track.
 * Progress is saved before each race (autorun_state.txt), so after a crash or a hang the next launch resumes with the
 * race after the one that failed, and records that race's failure. Each race adds a line to autorun_results.csv,
 * and problems also go to autorun_problems.txt (both in the data directory, sdmc:/3ds/dkr/ on the 3DS).
 * port/tools/autorun_report.py turns the results into a report. The game's own save is never written meanwhile.
 * When the run ends (or is stopped), the results are sent as a GitHub issue if bug reports are set up.
 */
#include <ultra64.h>
#include "types.h"
#include "structs.h"
#include "asset_enums.h"
#include "game.h"
#include "menu.h"
#include "objects.h"
#include "thread3_main.h"
#include "camera.h"
#include "math_util.h"
#include "tracks.h"
#include "port.h"
#include "plat/plat.h"
#include "port_drawtag.h"
#include "plat/profile.h"
#include "plat/recorder.h"
#include "gfx/gfx_split.h"
#include "gfx/gfx_backend.h" // gfxb_mtx2_left_off
#include "plat/texpack.h" // texpack_check_take
#include <string.h>

#define MAX_RACES 1024
#define MAX_TRACKS 64
#define FINISH_LINGER_SECONDS 8 // After the finish line: the post-race camera and results, then on to the next.
#define UNSTICK_SECONDS 10      // No new checkpoint passed for this long: the kart is put at the next checkpoint.
#define STUCK_SECONDS 60        // No new checkpoint passed for this long (even so) counts as stuck.
#define STATE_FILE "autorun_state.txt"
#define RESULTS_FILE "autorun_results.csv"
#define PROBLEMS_FILE "autorun_problems.txt"
#define HITCH_FILE "autorun_hitches.txt" // Every hitch of the run, with its cause (the flight recorder, plat/recorder.h)
#define DRAWMIX_FILE "autorun_drawmix.csv" // Each race's cost per kind of thing drawn and per object kind (profile.h)
#define CORES_FILE "autorun_cores.txt" // Each race's core times, uncapped ceiling and game core breakdown (profile.h)
#define GPUDRAWS_FILE "autorun_gpudraws.txt" // P62 M1: each race's GPU timeline, kinds and costliest draws (New 3DS)
#define HANG_FILE "autorun_hang.txt"
#define BENCH_STATE_FILE "gpu_bench_state.txt"
#define BENCH_RESULTS_FILE "gpu_bench_results.csv"
#define QUICK_STATE_FILE "quick_test_state.txt"
#define QUICK_RESULTS_FILE "quick_test_results.csv"
#define QUICK_PASSES 2
#define BOSS_STATE_FILE "boss_test_state.txt"
#define BOSS_RESULTS_FILE "boss_test_results.csv"
#define BOSS_PASSES 1
#define SWITCH_STATE_FILE "switch_bench_state.txt"
#define SWITCH_RESULTS_FILE "switch_bench_results.csv"
#define WHOLE_STATE_FILE "wholegame_state.txt"
#define WHOLE_RESULTS_FILE "wholegame_results.csv"
#define RUN_ISSUE_FILE "test_run_issue.txt" // The whole game run's issue number (written by the bug report sender)
#define TOUR_SECONDS 4      // A hub tour's time in each segment, turning the kart once round (short run: 2)
#define ARENA_SECONDS 150   // A battle arena is played this long unless it ends first (short run: 60)
#define MENU_STEP_TIMEOUT 20 // Seconds the menu pass waits for a menu before giving up on that step
#define MENU_PASS_SECONDS 300 // The whole menu pass, after which it goes back to the title screen however it can
#define REPORT_WAIT_SECONDS 300 // The longest the run waits for a progress report to go out before going on

/* Which run: the full test run, the GPU benchmark, the quick test, the boss fights or the switch bench. */
enum Mode { MODE_FULL, MODE_BENCH, MODE_QUICK, MODE_BOSS, MODE_SWITCH, MODE_WHOLE, MODE_COUNT };

/* What a stop of the whole game run is; each kind is one part of the run, in this order. Every other run's races are
 * STOP_RACE. */
enum StopKind { STOP_MENUS, STOP_RACE, STOP_COINS, STOP_ARENA, STOP_BOSS, STOP_HUB, STOP_KINDS };
static const char *const sStopKindNames[STOP_KINDS] = { "menus", "race", "coins", "arena", "boss", "hub" };
static const char *const sPartNames[STOP_KINDS] = { "Menus", "Races", "Silver coin races", "Battle arenas",
                                                    "Boss fights", "Hub tours" };
static const char sPartLetters[STOP_KINDS] = { 'm', 'r', 'c', 'a', 'b', 'h' };

typedef struct Race {
    s8 track;
    s8 character;
    s8 vehicle;
    s8 config; // The settings for the race (an index into sBenchConfigs, or the switch bench's set), or -1 to leave them.
    s8 kind;   // enum StopKind
    s8 laps;   // Laps to race instead of the track's own, or 0
} Race;

/* The GPU benchmark's render settings. The first is the default ones, which the others are compared with. */
typedef struct BenchConfig {
    s8 aa;    // PLAT_AA_*
    s8 fps60; // The 60 fps cap
    const char *name;
} BenchConfig;

static const BenchConfig sBenchConfigs[] = {
    { PLAT_AA_4X, 0, "AA 4x" },
    { PLAT_AA_2X, 0, "AA 2x" },
    { PLAT_AA_OFF, 0, "AA off" },
    { PLAT_AA_OFF, 1, "60 fps, AA off" },
    { PLAT_AA_2X, 1, "60 fps, AA 2x" },
};
#define BENCH_CONFIGS ((s32) ARRAY_COUNT(sBenchConfigs))

/*
 * The switch bench's experimental switches (plat_switch names, read by the renderer at the start of a frame). Each
 * is raced at its usual setting and, by itself, at its test setting; a switch can set up to five variables together,
 * and several switches can share a variable (one that the others need).
 */
#define BENCH_SWITCH_VARS 8 // (6 until Bench 36's 3D shader row)
typedef struct BenchSwitch {
    const char *name; // For the results: what the test setting does.
    const char *env[BENCH_SWITCH_VARS];
    short usual, test; // usual -1: the switch's own default on each console (no override)
    s8 alone; // A measurement, not a setting: left out of the race with every switch flipped together.
    s8 check; // Checks a bug fix, not performance: raced for one lap (user rule 2026-11-01). When every row is one,
              // the usual races are one lap too.
    s8 batch; // The Old 3DS bench batch (enum BenchBatch) the row is raced in; 0 in the other lists.
    s8 twice; // Bench 22 (P75 U3): 1 raced in the first two of the batch's three rounds of tracks only; 2 (Confirm
              // bench) in the first round only, once a track.
} BenchSwitch;

/*
 * The Old 3DS switch bench in small batches (owner, 2026-11-26: the long bench froze in a shader race again, so features
 * are tested a few at a time). Each batch is its own Test run button: its rows on Whale Bay and Jungle Falls against the
 * usual settings there, its 1-lap check rows on Whale Bay only, and no all-together race; a freeze loses only that
 * batch. Safest and most proven first; the shader batches last, and the two that froze (slim track: race 19 on
 * 2faee86; sprite GS: run 50) each alone. The Switch bench button still races every row (the batches' union).
 * After all 15 ran (2026-11-29, 3ds/3ds-switch-bench-786959b-o3ds-results.md) the losing and settled batches went
 * (sprite table, water waves, sprite GS: passed twice) and the others were numbered again; the Confirm bench came first:
 * the winners raced three times on each track, to decide the next Old 3DS defaults.
 * 2026-12-01 (owner: "a lot of already completed tests"): every batch that had run and been read went with its button;
 * Bench 20 is left for the core balance work (see sSwitchesOld3ds).
 */
enum BenchBatch {
    BATCH_NONE,
    BATCH_UNISON, // P75 U0 + U1 (2026-11-30): every Old 3DS winner together with the idle map, the button run next
    BATCH_BALANCE, // P75 U3 + U4 (2026-12-01): Bench 22, core balance (the frame governor's two levers)
    BATCH_K6_RECHECK, // 2026-12-01, Bench 23: the kart stamp and rdp sound checks again, their K6 breaks re-armed each race;
                      // and the material send check (pause menu letters fix, DKR_NMAT_DROPPED)
    BATCH_KART_KIT, // P77 (2026-12-01): Bench 24, the kart kit (DKR_KART_KIT) and K5's skipped shades
    BATCH_COST, // 2026-12-01, Bench 25: Whale Bay cost finder (walk steps by kind, four kinds skipped; Bench 24 is P77's)
    BATCH_LEFTOVER, // 2026-12-01, Bench 26: P79 leftover records (track materials, snow, waves, GPU leftovers)
    BATCH_SPRITE_HUD, // 2026-12-01, Bench 27: P80 HUD and sprite batching (DKR_HUD_BATCH, DKR_SPRITE_BATCH, _RUN)
    BATCH_RACE_START, // 2026-12-02, Bench 28: P53 round 3, the race start's and hub entry's VRAM copies (DKR_LOAD_VRAM);
                      // 2026-12-03 Bench 31 (P85): the same with the black load's rows (DKR_LOAD_VRAM_BATCH, _EARLY, SD)
    BATCH_DRAW_COST, // 2026-12-02, Bench 29: P84 core 1 draw cost (DKR_RAW_GROUPS, DKR_MTX2_MEMO)
    BATCH_KART_DETAIL, // 2026-12-03, Bench 32 (board L24): kart detail on the plane tracks, lean; its own row list
                       // (sSwitchesKartDetail), not in the Switch bench's
    BATCH_CONFIRM,     // 2026-12-05, Confirm bench (combine build 3): build 3's Old 3DS defaults 3x on each of Whale Bay,
                       // Jungle Falls and Windmill Plains, lean, and the old kart draws once a track; its own row list
                       // (sSwitchesConfirm)
    BATCH_KART_PAGE,   // 2026-12-10, Bench 33 (P86): the kart page (DKR_KART_PAGE) on the plane tracks, lean; its own
                       // row list (sSwitchesKartPage)
    BATCH_AUDIT,       // 2026-12-10, Bench 34 (P87): the profiler's audited frame (DKR_WALK_AUDIT) on Whale Bay and
                       // Windmill Plains, lean; its own row list (sSwitchesAudit)
    BATCH_STEREO3D,    // 2026-12-10, Bench 35 (G5g; 34 is P87's): the Old 3DS in 3D, lean; since build 12 Windmill
                       // Plains only: 2D against the 3D default, four lists, and the kart page (sSwitchesStereo3d)
    BATCH_SHADERS,     // 2026-12-13, Bench 36 (P90): the sprite kit (DKR_SPRITE_KIT) and the shelved shaders with the
                       // full program switch that passed the freeze ladder, 2D and 3D, lean; its own row list
                       // (sSwitchesShaders)
    BATCH_SQUEEZE,     // 2026-12-13, Bench 37 (P91): since build 15 only the sound core 3D check pair
                       // (DKR_NDSP_CORE_3D_CHECK), one lap of Windmill Plains each, lean; its own row list
                       // (sSwitchesSqueeze)
    BATCH_3D_ALL,      // 2026-12-16, 3D: every track (P91): each of the 20 race tracks once in 3D on the Old 3DS's
                       // defaults, lean, no 2D race beside it (batch_skips); its own row list (sSwitches3dAll)
    BATCH_TEXT_CHECK,  // 2026-12-17, Bench 38: the FINAL LAP and "1st" text the owner saw corrupted (build 15, Old 3DS):
                       // the late texture check (DKR_TEX_LATE_CHECK) on the defaults and with each suspect off, and its
                       // K6 row, three laps of Whale Bay each, lean; its own row list (sSwitchesTextCheck)
    BATCH_CORE1,       // 2026-12-20, Bench 39: core 1 check, build 18's +3 ms on core 1 (DKR_DIM_SESSION, DKR_HOME_WATCH
                       // each off and both), Whale Bay and Greenwood Village, lean; its own row list (sSwitchesCore1)
    BATCH_FREEZE_LADDER, // 2026-12-10, GPU freeze ladder 2: the fixed full program switch (DKR_PROG_SWITCH 4 and 3),
                         // then each shelved shader on top of it, one lap each, safest first; its own row list
                         // (sSwitchesFreezeLadder). The last batch: its last row may lock the console
    BATCH_O3DS_END,    // The New 3DS's batches from here (sSwitchesNew3dsBatches)
    BATCH_N3DS_3D = BATCH_O3DS_END, // P76 (2026-11-30): 3D at 60 fps, the third screen buffer and raw words in 3D
    BATCH_N3DS_TEX_PACK,   // 2026-12-10 (G8): a texture pack from the SD card on against off, and its cache check
    BATCH_N3DS_GX,         // 2026-12-10: the graphics upgrades (plat/gx_settings.h), each alone for a lap of Whale Bay
    BATCH_COUNT
};
/* The Test run buttons' labels (at most 24 characters: the menu's row) and whether the batch has a shader that can
 * freeze the console (the hint says so). */
static const struct {
    const char *label;
    s8 shader;
} sBatchInfo[BATCH_COUNT] = {
    { "", 0 },
    { "Bench 20: all winners", 0 },
    { "Bench 22: core balance", 0 },
    { "Bench 23: checks", 0 }, // (kart stamp, rdp sound and material sends)
    { "Bench 24: kart kit", 1 }, // (the two-matrix shader draws the kit's heads)
    { "Bench 25: cost finder", 0 },
    { "Bench 26: leftover draws", 0 },
    { "Bench 27: sprites + HUD", 0 },
    { "Bench 31: load + start", 0 }, // (P85: Bench 28's rows and the black load's)
    { "Bench 29: draw cost", 1 }, // (its memo check rows draw with the sprite table shader)
    { "Bench 32: kart detail", 1 }, // (its chunk rows: the two-matrix shader, as Bench 30's)
    { "Confirm bench", 1 }, // (the usual races draw karts with the two-matrix shader: C + P are the defaults)
    { "Bench 33: kart page", 1 }, // (karts are drawn with the two-matrix shader, as the usual races)
    { "Bench 34: audit frame", 1 }, // (the same)
    { "Bench 35: Old 3DS 3D", 1 }, // (the same)
    { "Bench 36: shaders", 1 }, // (the wave, slim track and sprite table shaders, each with the full switch)
    { "Bench 37: sound check", 1 }, // (karts are drawn with the two-matrix shader, as the usual races)
    { "3D: every track", 1 }, // (the same)
    { "Bench 38: text check", 1 }, // (karts are drawn with the two-matrix shader, as the usual races)
    { "Bench 39: core 1 check", 1 }, // (the same)
    { "GPU freeze ladder 2", 1 }, // (every row is a shader that locked the console before, or its fix)
    { "3D bench", 0 }, // New 3DS
    { "Texture pack test", 0 }, // New 3DS (needs a pack in sdmc:/3ds/dkr/textures/)
    { "Graphics upgrades", 0 }, // New 3DS (no shader of their own; the hint is the plain one)
};

/* Command list splits (P19) are off by default (#153), early depth (P20) was dropped (#155), the white-line
 * diagnostics (P28) are off for good, and switch bench #176 settled the Phase 7b switches on the New 3DS: the depth
 * clear as a memory fill (P18), the cheaper per-draw settings (P23) and edge trimming dropping what lies wholly
 * outside (P22) are on by default, while textures in VRAM (P17), cache flushes as a system call (P24) and VFP vector
 * transforms (P27) gained nothing and stay off. The Old 3DS (roadmap O8) is another matter: its renderer is CPU-bound
 * on a slower core without a second level cache. There VFP vectors won (#238), and the texture hash kept for 8 frames
 * and cache flushes by system call won together (#241), so all three are on by default on an Old 3DS; redrawing the
 * bottom screen's race HUD less often gained nothing (#241). Rendering ahead by 2 frames won on both of its renderer
 * cores (#244, #245), so it is the Old 3DS default and the bench pins it there. In #251 a steady 20 fps cap matched
 * or beat 30 with far fewer slower frames, so it is the Old 3DS default and the bench races at 20 there. The New
 * 3DS's third top screen buffer (P35) was at most 1 fps ahead but took memory textures needed (#252), so it stays
 * off there. The frame pacer (gfx_c3d.c) still cost frames on two tracks of three, so it is raced off against on.
 * The Old 3DS renderer cuts (P38) each won in #255 (Jungle Falls 24.7 fps with all of them, 20.4 to 22.4 with one
 * off) and the walk and draw breakdowns cost 2.5 to 4 fps there, so those rows are gone. The 20 fps cap now holds
 * (src/video.c; #255 ran 60% of its frames at 30 under it), so 30 is raced against it. This list is the Old 3DS's:
 * its usual 20 fps would pin a New 3DS to 20 too. The GPU route (ideas from other 3DS ports, shelved on the New 3DS
 * after #237 where it gained nothing on a GPU-bound frame): GPU vertex maths (P30) by itself, then with the track's
 * geometry kept on the GPU (P31), then with models recorded the first time they are drawn too (P34); off by default
 * until this bench says otherwise on an Old 3DS.
 * Bench #258/#259 (v21/v22, Old 3DS) settled the rest: the frame pacer stays on (off had more frames slower than 20 fps;
 * still raced, as the bench needs one row),
 * the 20 fps cap stays (30 reached 30 on only 11% of frames), and the GPU route gained nothing there either (P31 equal,
 * P34 6.7 ms more renderer time, P30 tunnel walls missing as on the New 3DS, #234), so it is off and out of the bench.
 * Bench #263 (v24, System 80%): the two-core renderer (P21) ran 29 fps against 20-21, with 93% of frames at 30, and
 * showed the 20 fps cap had never held on the port (its code sat in the N64 branch of src/video.c). So 30 is the Old
 * 3DS's cap and the bench races at 30 there; P21 is still raced while its best renderer core is found.
 * The two-core renderer is now the Old 3DS default, raced off; with the GPU mostly idle (7-9 ms of a 33 ms frame) the
 * looks an Old 3DS has off for speed are raced on one at a time (anti-aliasing 2x, Balanced widescreen, colour boost),
 * and render ahead 1, as the split already keeps two frames in flight.
 * Bench #266 (v27, Jungle Falls): the two-core renderer off fell to 21 fps, so it is out of the bench; anti-aliasing 2x,
 * Balanced widescreen and render ahead 1 each kept 97-98% of frames at 30, so an Old 3DS now races with them as the
 * New 3DS does, and each is raced back to the old setting on the heavier tracks. Colour boost cost nothing (a look,
 * left to the player).
 * The two-core renderer's backend is woken once 16 KB of draws are queued rather than for every draw (each wake-up is
 * a system call on both cores); raced against waking it every time.
 * Back faces culled in the walk (P40, DKR_CPU_CULL, on by default on an Old 3DS) is raced off against on: it stops
 * a command's double sided triangles splitting its draw from the one sided ones (about one draw in eight).
 * Bench #274 (v30, Old 3DS, all three tracks at 28.5-29.7 fps): render ahead 2, anti-aliasing off, 4:3, P40 off and
 * waking the backend for every draw gained nothing over the defaults, so those rows are gone. The two-core renderer's
 * backend was busy 20-28 ms of its 80% share in crowded moments, so the system core's largest share is raced.
 * The Jungle Falls tunnel cuts out on an Old 3DS in 4:3 and Wide, not in Balanced or 3D, and not on a PC (v32 raced
 * 4:3 with edge trimming and the lean draw path each off, to find it).
 * GPU vertex maths (P30) and the track and model meshes (P31, P34) now work with the two-core renderer: shelved on a
 * New 3DS, whose renderer had time to spare, they are raced on an Old 3DS, whose walk is full: alone, then with the
 * meshes.
 * The texture atlas (DKR_TEX_ATLAS) batches commands with different small textures: alone it catches only a few
 * commands a frame (most small textures in a race have mipmaps), so it is also raced with mipmapped textures put in
 * (2, which loses their mipmaps in that race), to see what it could gain.
 * Bench run 15 (v35, Jungle Falls): GPU vertex maths cost the GPU 5 ms and the renderer 3 ms (29.0 and 28.7 fps
 * against 29.6), and the atlas 2 ms of each (29.3 and 29.4) whichever textures it took, so all four are off and out.
 * Quick test run 4 (v36): every race is game-core bound, the worst in crowded moments (Whale Bay 84-89% of frames at
 * 30, EverFrost Peak 90%), where the walk carries every kart. The game already swaps other karts to lower detail
 * models by distance, sooner with more players on screen (objects.c); DKR_RACER_LOD=n uses the distances of n + 1
 * players for the other karts (PC, Whale Bay start: their draws 106 to 56 a frame with 4-player distances).
 * The list ends with an empty entry, so it may be otherwise empty. */
/* The switch bench's rows (2026-11-15, owner: "only the newer native renderer switches"): each native renderer switch
 * of the 0.4 build, raced against the usual settings, then all of them together. A bug-check row (check = 1) races
 * one lap; a performance row races the track's own laps. The earlier experiments' rows (the other karts' detail,
 * shadows first, flicker, batched pieces, 3D, back face culling, ...) are out of the list, their switches untouched;
 * their last results are in port/docs/bench-history.md. DKR_NATIVE_HEAP has no row: it is read once at boot, because
 * the game's pool is sized by it, so a race can't flip it (test it by starting the game with the switch on).
 * The New 3DS's list (the Old 3DS has its own below since P53). */
static const BenchSwitch sSwitchesNative[] = {
    // Bench clean-up (2026-12-01, owner: "a lot of already completed tests"). Every row below had raced twice, in #570
    // (02b948b, proposals/3ds-switch-bench-02b948b-results.md) and run 33 (#607, 41de820,
    // proposals/3ds-n3ds-gpu-census-607-results.md), and went: R2 native records (-0.13 ms renderer) and G2 HUD/menu
    // sprites and lights (-0.23) are small CPU wins that wait on the owner's look at the sprites, HUD, minimap and
    // lights in play, not on more races; N1 animation (slight loss), textures by handle (+30 ms race start), the native
    // frame stream and its walked twin, the native track, the fill wait (default on both consoles since 2026-12-01; its
    // Intro line check button went in build 13) and the karts/objects on the GPU (renderer
    // +0.5..+3 ms, no GPU change), the page flip stress (clean), raw words off (raw words are the New 3DS default since
    // 7ce7ebd, renderer -2.2 ms) and the 400 px floor (GPU 4.4-6.2 ms) are settled or measured; the switches stay.
    // Raw register words' self-check stays one more build: the New 3DS default since 7ce7ebd, not yet self-checked in
    // 2D there (Test run > 3D bench checks it in 3D). Usual -1 (each console's own default), not 1: run 52 raced the
    // other rows with raw words off when a usual 0 put the switch back for every race.
    { "raw register words, self-check (1 lap, chk: 0 wrong)", { "DKR_RAW_REGS", "DKR_RAW_REGS_CHECK", NULL }, -1, 1, 1,
      1 },
    // Hovercraft at 60 fps (2026-12-01, 0.4 TODO "turns faster than the N64"): it floated twice as high in water as at
    // 30 fps, fixed by DKR_HOVER_LIFT (default on, port_rate.c). Only Whale Bay races a hovercraft, so only its races
    // count: the self-check must say 0 wrong there (log "hover float ... ok", depth about 1.6), and the break (the old
    // half lift, rule K6) 1 wrong (depth about 0.85). The other tracks' races of these rows report nothing (chk 0 0).
    { "hovercraft float depth, self-check (1 lap, Whale Bay chk: 0 wrong)", { "DKR_HOVER_LIFT_CHECK", NULL, NULL }, 0,
      1, 1, 1 },
    { "hovercraft float check broken on purpose (K6, 1 lap, Whale Bay chk: 1 wrong)",
      { "DKR_HOVER_LIFT_CHECK", "DKR_HOVER_LIFT=0", NULL }, 0, 1, 1, 1 },
    // Kart pop-in (0.4 TODO, 2026-12-10): the other karts now keep their best model at any distance on the New 3DS
    // too (DKR_RACER_LOD_FAR 255, objects.c), as on the Old 3DS since #553. Raced against the old N64 swaps to see
    // what the extra triangles cost the GPU (performance row: full laps).
    { "LOD_FAR 0: the old model swap (pop-in)", { "DKR_RACER_LOD_FAR=0", NULL, NULL }, -1, 1, 1, 0 },
    { NULL, { NULL, NULL, NULL, NULL, NULL }, 0, 0 },
};
#define sSwitchesNew3ds sSwitchesNative
/*
 * The New 3DS's bench batches (Test run buttons, owner rule 2026-11-22: tests are buttons), raced only by their own
 * button, not by the Switch bench. Each row against the usual settings (2D, 800 pixels, 4x) on the four New 3DS bench
 * tracks; the 1-lap checks race Haunted Woods only.
 * 3D bench (P76, proposals/3ds-n3ds-next-candidates.md section 3; New 3DS run 33, #607: in 3D at 60 fps the renderer
 * core waited 6.1 ms a frame for the screen, 2% of frames fell to 30, 168 pace changes in one Haunted Woods race).
 * DKR_STEREO3D=2 draws in 3D whatever the slider says (no anti-aliasing in 3D: two 400x240 eyes). Every row pins the
 * stereo frame mode (made for each eye, no walk culling) unless it tests it, so the player's Settings don't decide it.
 * Judge on 1% low, frames at 30 and pace changes; GPU and renderer work should not move with the third buffer alone.
 * Raw words in 3D (P62 R3D, DKR_RAW_STEREO, proposals/3ds-n3ds-raw-stereo-r3d-plan.md): the renderer core against
 * the third buffer row. Both became New 3DS defaults after run 34 (#666); see the rows' note.
 */
static const BenchSwitch sSwitchesNew3dsBatches[] = {
    // Since run 34 (#666, 2026-12-10) the third buffer and raw words in 3D are the New 3DS defaults: the old way is
    // the baseline row, the defaults row is what a player gets; the three variants and the two self-checks race on
    // the defaults. The T3D-only row and both K6 rows were dropped (K6 caught 1,705 and 212,404 in run 34).
    { "3D at 60, old way (two buffers, no raw words)",
      { "DKR_STEREO3D", "DKR_TRIPLE_STEREO=0", "DKR_RAW_STEREO=0", "DKR_STEREO_ONCE=0", "DKR_STEREO_CULL=0" }, 0, 2, 1,
      0, BATCH_N3DS_3D },
    { "3D at 60, defaults (third buffer + raw words)",
      { "DKR_STEREO3D", "DKR_TRIPLE_STEREO=1", "DKR_RAW_STEREO=1", "DKR_STEREO_ONCE=0", "DKR_STEREO_CULL=0" }, 0, 2, 1,
      0, BATCH_N3DS_3D },
    { "3D, defaults, made once (+ SO)",
      { "DKR_STEREO3D", "DKR_TRIPLE_STEREO=1", "DKR_STEREO_ONCE=1", "DKR_STEREO_CULL=0" }, 0, 2, 1, 0, BATCH_N3DS_3D },
    { "3D, defaults, made once, walk culls (+ SO + SC)",
      { "DKR_STEREO3D", "DKR_TRIPLE_STEREO=1", "DKR_STEREO_ONCE=1", "DKR_STEREO_CULL=1" }, 0, 2, 1, 0, BATCH_N3DS_3D },
    { "3D, defaults, queue helper (+ QH)",
      { "DKR_STEREO3D", "DKR_TRIPLE_STEREO=1", "DKR_RAW_STEREO=1", "DKR_STEREO_ONCE=0", "DKR_STEREO_CULL=0",
        "DKR_FE_QUEUE_HELPER=1" }, 0, 2, 1, 0, BATCH_N3DS_3D },
    { "third buffer in 3D, self-check (1 lap, chk: 0 wrong)",
      { "DKR_STEREO3D", "DKR_TRIPLE_STEREO=1", "DKR_TRIPLE_STEREO_CHECK=1", "DKR_STEREO_ONCE=0", "DKR_STEREO_CULL=0" },
      0, 2, 1, 1, BATCH_N3DS_3D },
    { "raw words in 3D, self-check (1 lap, chk: 0 wrong)",
      { "DKR_STEREO3D", "DKR_TRIPLE_STEREO=1", "DKR_RAW_STEREO=1", "DKR_RAW_REGS_CHECK=1", "DKR_STEREO_ONCE=0",
        "DKR_STEREO_CULL=0" },
      0, 2, 1, 1, BATCH_N3DS_3D },
    // The Intro line check (DKR_FILL_WAIT's fill race rows on Jungle Falls, 2026-12-01) went in build 13: the fill
    // wait is the default on both consoles, and the intro's last line was a cutscene camera in a wall
    // (DKR_CAM_OFF_WALL).
    // Texture pack test (G8, 2026-12-10, thread "Load texture packs from the SD card", plat/texpack.h): the four tracks
    // with the pack picked in Settings > Picture (or the first pack on the card) against the same races without it.
    // Read GPU ms, fps and 1% low (bigger textures cost the GPU's texture cache), load_ms, and in log.txt the
    // "texture pack:" lines (textures replaced, KB against the budget, pictures refused for GPU memory). With no pack
    // on the card both races are the same. The check pair races the first track once, one lap: every picture read
    // from the pack's cache file is made again from its PNG (chk 0 wrong); its K6 break changes one texel of one
    // cached picture a race and must say wrong.
    { "texture pack on (the pack picked, or the first)", { "DKR_TEX_PACK", NULL }, 0, 1, 1, 0, BATCH_N3DS_TEX_PACK },
    { "pack cache self-check (1 lap, chk: 0 wrong)", { "DKR_TEX_PACK_CHECK", NULL }, 0, 1, 1, 1,
      BATCH_N3DS_TEX_PACK },
    { "cache check broken on purpose (1 lap, K6)", { "DKR_TEX_PACK_CHECK", NULL }, 0, 2, 1, 1,
      BATCH_N3DS_TEX_PACK },
    // Graphics upgrades (2026-12-10, roadmap Phase 8b, plat/gx_settings.h): each upgrade alone for one lap of Whale Bay
    // (water, sky, shadows, zippers), against a lap with all of them off, then all together, then the texture
    // upgrades' self-check and its K6 break. Also the freeze ladder for the first version's freeze (2026-11-07): the
    // rows go from what asks least of the renderer (textures made larger when decoded; the game's own settings) to
    // what asks most (extra draws; the two new blends; the last picture read back by the CPU and uploaded as a
    // texture every frame), so a console that stops says which step did it by the row it stopped in. Judge the looks
    // by eye and the cost by each row's GPU time and frames at 60 against the usual lap.
    { "sharpness: sharper", { "GX_SHARPNESS" }, 0, 2, 1, 1, BATCH_N3DS_GX },
    // Shader water (DKR_GX_WATER2, 2026-12-14): the water lit per pixel by the GPU (a program switch and fragment
    // lighting). Its cost: the row's GPU time against the usual lap; then the same in 3D (each eye drawn). (The
    // sparkle and ripple rows went with those layers, 2026-12-14.)
    { "shader water (lit waves, sun glints)", { "GX_WATER2" }, 0, 1, 1, 1, BATCH_N3DS_GX },
    { "shader water in 3D", { "GX_WATER2", "DKR_STEREO3D" }, 0, 2, 1, 1, BATCH_N3DS_GX },
    // The two big ones (P92, 2026-12-14, gfx/gx_big.inc): sun shadows (the level's own shadows from a picture worked
    // out at the load, the karts' and trees' from their outlines) and mirror water (the scene drawn a second time,
    // upside down, where the water is: two blends that read the picture's own alpha). Each alone for a lap, in 3D,
    // mirror water with shader water under it, both together; then a full race each for its cost (GPU time and
    // frames at 60 against the usual race, which is a full one because of these two); then both self-checks and
    // each one's K6 break. A stop's marker on the SD card (sunshadow.txt, mirror.txt) names which of the two it was.
    // 0.4 (2026-12-17, owner: graphics move to 0.5): the Picture page shows only the upgrades proven on a console
    // (Sharpness, Shader water, Sun shadows; DKR_GX_MENU_TRIM, gx_settings.c), and this batch races only those. The
    // other upgrades' rows (textures, sky, clouds, kart detail, draw distance, cinematic, bloom, boost blur,
    // reflections, mirror water, every upgrade at once and their checks) left with their rows; CI's "Graphics
    // upgrades self-checks" still runs their checks on the PC. Bring the rows back with the upgrades in 0.5.
    { "sun shadows", { "GX_SUN_SHADOWS" }, 0, 1, 1, 1, BATCH_N3DS_GX },
    { "sun shadows in 3D", { "GX_SUN_SHADOWS", "DKR_STEREO3D" }, 0, 2, 1, 1, BATCH_N3DS_GX },
    { "sun shadows, full race (speed)", { "GX_SUN_SHADOWS" }, 0, 1, 1, 0, BATCH_N3DS_GX },
    { "sun shadows self-check (chk: 0 wrong)", { "GX_SUN_SHADOWS", "DKR_GX_SUN_SHADOWS_CHECK=1" }, 0, 1, 1, 1,
      BATCH_N3DS_GX },
    { "sun shadow check broken on purpose (K6)", { "GX_SUN_SHADOWS", "DKR_GX_SUN_SHADOWS_CHECK=2" }, 0, 1, 1, 1,
      BATCH_N3DS_GX },
    { "shader water self-check (chk: 0 wrong)", { "GX_WATER2", "DKR_GX_WATER2_CHECK=1" }, 0, 1, 1, 1, BATCH_N3DS_GX },
    { "shader water check broken on purpose (K6)", { "GX_WATER2", "DKR_GX_WATER2_CHECK=2" }, 0, 1, 1, 1,
      BATCH_N3DS_GX },
    { NULL, { NULL, NULL, NULL, NULL, NULL }, 0, 0 },
};
/*
 * Old 3DS (P53, 2026-11-17): the native frame stream (R4 and the four switches it needs) is the Old 3DS default, so
 * its rows went. Every earlier row's results are in port/docs/bench-history.md and the results files named there.
 * Bench clean-up (2026-12-01, owner: "a lot of already completed tests"): every batch that had run and been read went
 * with its rows and button (Bench 1-12, 16-19 and 21; the switches stay, at their defaults):
 *  - Bench 1-12 (runs 57-73, 3ds/3ds-switch-bench-786959b-o3ds-results.md) and the Confirm benches (runs 77 and 81):
 *    walk steps / PMU, kart batch counts, AA off, uncapped, 3D at 30, track at load, flat dispatcher, frame end cuts,
 *    kart batching, kart pieces on the GPU, two-matrix karts, 60 Hz picture and slim track all settled (the winners are
 *    defaults: native track, split ring mask, raw words, queue helper; the rest stay off); their checks said 0 wrong.
 *  - Bench 16 (run 75): the object view cull is the Old 3DS default, its check 0 wrong and its K6 break WRONG.
 *  - Bench 17 (run 80): kart stamps lose, the track bake doesn't cut track us/tri; stamp and rdp sound checks 0 wrong,
 *    model parts K6 WRONG. Note: the kart stamp and rdp sound K6 breaks said 0 wrong (they never fired; see
 *    3ds-bench17-19 results) and need a fix before those checks are raced again.
 *  - Bench 18 (run 78) and Bench 20's sound-on-core-0 rows (run 84): the sound callback on core 1 (DKR_NDSP_CORE 1) is
 *    the Old 3DS default in the 30 fps mode.
 *  - Bench 19 (run 79): the late parts and shadow counts measured; late K6 WRONG.
 *  - Bench 21 (run 83, 3ds/3ds-switch-bench-7ce7ebd-bench20-21-o3ds-results.md): the reverb rewrite (DKR_FX_FAST 1) is
 *    the Old 3DS default: bit-exact (203 compares, 0 differ; K6 180 WRONG), sound callback -1.9 ms on core 0, -2.4 on
 *    core 1.
 *  - Bench 20's idle map K6 row reported WRONG (run 84); the idle map's own check still rides in every Bench 20 race.
 * Bench 20 (P75 U0 + U1, proposals/3ds-old3ds-unified-pipeline-plan.md section 8) stays for the core balance work (U3):
 * every Old 3DS default together, with the idle map pinned (sUnisonBase: DKR_UNISON_MAP, the results' umap columns),
 * three races on each of Whale Bay, Jungle Falls, Windmill Plains and EverFrost Peak (sUnisonTracks). Since run 84
 * the remote vertex maths are off by default (NR 0: the shorter longest core on all four tracks with the sound on core
 * 1), so its rows race NR 3 against them, capped and uncapped. Read each row's mean of 3 against the usual races' on
 * the same track: game core and core 1 ms, the idle map's busy/idle for both cores and the GPU, the ceiling and its 1%
 * low, hitches, and the sound line (DSP dropped frames must stay 0).
 */
static const BenchSwitch sSwitchesOld3ds[] = {
    { "all defaults, uncapped (60 cap)", { "DKR_FPS_PIN", NULL }, -1, 60, 1, 0, BATCH_UNISON },
    { "remote vertex maths on (NR 3)", { "DKR_NATIVE_REMOTE=3", NULL }, -1, 1, 1, 0, BATCH_UNISON },
    { "NR 3, uncapped", { "DKR_NATIVE_REMOTE=3", "DKR_FPS_PIN", NULL }, -1, 60, 1, 0, BATCH_UNISON },
    // Bench 22 (P75 U3 + U4, 2026-12-01, proposals/3ds-old3ds-core-balance-u3-plan.md section 4): the frame governor's
    // two levers (gfx/gfx_governor.inc): the remote vertex maths' share per record (DKR_REMOTE_SHARE fixed, or
    // DKR_REMOTE_AUTO chosen each frame; both need NR 3, the buckets on the backend) and the sound callback's core per
    // DSP frame (DKR_NDSP_CORE 2). Bench 20's tracks (sUnisonTracks, three rounds) and pins (sUnisonBase); the "twice"
    // rows race the first two rounds only (92 races) and the checks Whale Bay once, one lap. Usual = today's defaults
    // (NR 0, sound on core 1, reverb rewrite). Read per track the longer of game core and core 1 (draw-adjusted, as
    // Bench 20), then hitches, 1% low, uncapped fps; DSP dropped frames and audio gaps must stay 0 (listen for clicks).
    // The governor's per-race line ("governor: ..." in autorun_cores.txt) and the results' gov columns say what it
    // chose. Decision rules: plan section 4 (with NR 0 now the default, "row 2" there is the usual races here). Checks:
    // chk 0 wrong; each break (rule K6) chk 1 wrong, with "WRONG" / "first wrong" in the log.
    // Bench 22 run 95 (2026-12-02, 91055e8, 96 races; 3ds/3ds-switch-bench-c92e9ab-bench26-22-o3ds-results.md): no lever
    // shortens the longer core. NR 3, the auto share and the full governor move 0.3-0.8 ms off the game core but put
    // 1-4 ms on core 1 (longer core +1 ms on Windmill Plains and EverFrost); share 0 and the sound core per callback
    // ~+0.1..+0.7; uncapped, no row beats the usual (Jungle Falls 48.6-49.0 fps usual, 44.9-46.1 full governor). NR 0
    // stays, the governor stays off; the remote share check passed (919 checks, 0 wrong; K6 684 wrong). Left: the sound
    // core check pair, whose log line works ("6185 chosen, 0 misplaced, ok" / "WRONG") but whose chk cell stays 1/0
    // (it never calls plat_check_report), so its K6 is unproven in the results.
    { "sound core self-check (1 lap, chk: 0 wrong)", { "DKR_NDSP_CORE=2", "DKR_NDSP_CORE_CHECK", NULL }, 0, 1, 1, 1,
      BATCH_BALANCE },
    { "sound core check broken on purpose (K6, 1 lap, chk: 1 wrong)", { "DKR_NDSP_CORE=2", "DKR_NDSP_CORE_CHECK", NULL },
      0, 2, 1, 1, BATCH_BALANCE },
    // Check re-run (2026-12-01): in Bench 17 (run 80) the kart stamp and rdp sound checks' K6 breaks said 0 wrong. Each
    // break fired once from start-up, in the countdown's frames before the race's check totals start
    // (plat_checks_take), so the race never counted it. They now fire once in each race's counted part
    // (plat_checks_epoch). One lap each on Whale Bay: the checks must say 0 wrong (chk), the K6 rows 1 wrong or more and
    // the log's "(broken on purpose)" line. DKR_KART_STAMP_CHECK 3 is the check with DKR_KART_STAMP 2; 2 is its break.
    { "kart stamps, self-check (1 lap, chk: 0 wrong)", { "DKR_KART_STAMP_CHECK", NULL, NULL }, 0, 3, 1, 1, BATCH_K6_RECHECK },
    { "kart stamp check broken on purpose (1 lap, K6)", { "DKR_KART_STAMP_CHECK", NULL, NULL }, 0, 2, 1, 1, BATCH_K6_RECHECK },
    { "rdp sound self-check (1 lap, chk: 0 wrong)", { "DKR_RDP_SOUND_CHECK", NULL, NULL }, 0, 1, 1, 1, BATCH_K6_RECHECK },
    { "rdp sound check broken on purpose (1 lap, K6)", { "DKR_RDP_SOUND_CHECK", NULL, NULL }, 0, 2, 1, 1, BATCH_K6_RECHECK },
    // Pause menu letters (2026-12-01, DKR_NMAT_DROPPED, port_drawtag.h): material captures in a display list the
    // renderer never runs (around a level load) are made again. Its check: every capture the game sent was run by the
    // renderer (chk 0 wrong); the break (K6) leaves one capture unrun each race and the fix off: chk 1 wrong or more,
    // "left unrun on purpose" in the log. The fix itself is on in every race (default 1).
    { "material sends, self-check (1 lap, chk: 0 wrong)", { "DKR_NMAT_DROPPED_CHECK", NULL, NULL }, 0, 1, 1, 1,
      BATCH_K6_RECHECK },
    { "material send check broken on purpose (1 lap, K6)", { "DKR_NMAT_DROPPED_CHECK", NULL, NULL }, 0, 2, 1, 1,
      BATCH_K6_RECHECK },
    // Bench 24 (P77, proposals/3ds-kart-kit-p77-plan.md section 4 step 5): the kart kit, one record a racer drawn from
    // kept GPU slots rewritten only when the racer's vertices changed (DKR_KART_KIT 1), and with K5 (3: a racer's shade
    // skipped when its light and animation didn't change). The kit draws heads with the two-matrix shader, so the
    // two-matrix row alone tells the kit's own gain from that one's. Whale Bay and Jungle Falls twice each
    // (sKitTracks); the checks Whale Bay once, one lap. Verdict: racer rdp us a racer triangle and racer rdp ms (P72's
    // steady measure), then core 1 model/mesh ms and game core ms; the log's "kart kit (...)" line says how many karts
    // went the old way and why, and "kart kit K5" how many shades were skipped. Checks: chk 0 wrong; each break (rule
    // K6) chk 1 wrong or more, with "(broken on purpose)" in the log.
    // Bench 24 run 93 (2026-12-02, 91055e8): the kit + K5 won (game core -1.3..-1.4 ms WB, -0.6 JF; core 1 +1.1 / -0.5
    // WB, 0 JF) and DKR_KART_KIT 3 is the Old 3DS default; two-matrix heads alone saved nothing and cost core 1 +1.5;
    // the kit and K5 checks said 0 wrong (3,584 / 3,021) and both K6 breaks WRONG, so those rows went. Left: one
    // confirming row, the old kart path against the new usual.
    { "kart kit off (old kart path)", { "DKR_KART_KIT=0", NULL }, -1, 1, 1, 0, BATCH_KART_KIT },
    // Bench 25 (2026-12-01, proposals/3ds-whale-bay-cost-finder-plan.md): where Whale Bay's see-through, effects,
    // objects and track time goes on the game core. Whale Bay twice, Jungle Falls once (the control: almost no see-through
    // and no effects; sCostTracks), full laps, today's defaults. Row 1 times the walk's steps by kind (autorun_cores.txt
    // "walk steps" line: which step holds each kind's ms) and the walk's waits for core 1 by kind ("walk waits by kind",
    // drains and ring waits; its sum check is the chk cell "wait kinds", 0 wrong). Rows 2-5 leave one kind out of the
    // scene altogether (DKR_SKIP_GAME_KINDS, port_drawtag.h bit = kind; logic still runs): game core and core 1 ms
    // against the usual races = that kind's whole cost on both cores (build + walk + backend). The HUD is the exception:
    // it starts the race (race_starting), so it still runs and only its draws are dropped (walk + core 1; its build is
    // the "hud" game core section). They look wrong on purpose.
    // Decision rules: plan section 4.
    { "walk steps timed (by kind)", { "DKR_WALK_STEPS=1", NULL }, -1, 1, 1, 0, BATCH_COST },
    { "see-through + waves skipped (measurement, looks wrong)", { "DKR_SKIP_GAME_KINDS=32", NULL }, -1, 1, 1, 0,
      BATCH_COST },
    { "effects skipped (measurement, looks wrong)", { "DKR_SKIP_GAME_KINDS=64", NULL }, -1, 1, 1, 0, BATCH_COST },
    { "objects skipped (measurement, looks wrong)", { "DKR_SKIP_GAME_KINDS=8", NULL }, -1, 1, 1, 0, BATCH_COST },
    { "HUD draws dropped (logic runs; measurement, looks wrong)", { "DKR_SKIP_GAME_KINDS=256", NULL }, -1, 1, 1, 0, BATCH_COST },
    // Bench 26 (P79, 2026-12-01, proposals/3ds-leftover-records-p79-plan.md section 4): the last N64-shaped records on
    // the game core. Whale Bay twice, Jungle Falls, EverFrost Peak (snow; sLeftoverTracks), full laps, today's defaults.
    // L1 track batches by material id (DKR_TRACK_NMAT; no texture or settings lists a batch, no state rebuilt), the
    // material key hash fix alone (DKR_NMAT_HASH: today the key table empties itself every ~60 frames on Whale Bay and
    // every material is captured again; L1 turns it on with itself), L2 snowflakes 16 to a record (DKR_SNOW_PACK:
    // EverFrost only, 0 elsewhere), L3 wave rows packed per tile (DKR_WAVE_PACK), and L4 the sky and the packed leftovers
    // on the GPU's vertex maths (DKR_GPU_LEFTOVERS bits: 1 sky, 2 waves, 4 snow and line particles, 8 shadows; the
    // karts' transform program, no new one). Read game core and core 1 ms against the usual races on each track, the
    // log's "track nmat", "gpu leftovers" and the backend's program switch lines. Gates: a step becomes the Old 3DS
    // default when it saves >= 0.3 ms game core on its tracks (all samples agree) and core 1 rises <= 1 ms; L4 bits only
    // while core 1 stays under its frame. Checks race Whale Bay once, one lap: chk 0 wrong; each break (rule K6) chk 1
    // wrong or more, with "WRONG" in the log.
    // Bench 26 run 89 (2026-12-02, 3ds/3ds-switch-bench-c92e9ab-bench26-22-o3ds-results.md): L1+L2+L3 (with the hash
    // fix) passed the gates and are the Old 3DS defaults; the sky on the GPU's maths (L4 1) lost 0.2-0.5 ms game core
    // and stays off; the L1 and L4 checks said 0 wrong (90,940 and 34,390 checks) and their K6 breaks WRONG, so those
    // rows went. Left: L4 with and without the sky bit against the new usual (L1+L2+L3 on), as L4 15 saved a further
    // 0.4-0.6 ms game core on both Whale Bay races but 0 on Jungle Falls and +0.2 on EverFrost (one race each), with
    // core 1 +2.1 / -0.6 on Whale Bay (noise). Same gates.
    { "L4 waves, snow, shadows on GPU maths (14, no sky)", { "DKR_GPU_LEFTOVERS=14", NULL }, -1, 1, 1, 0,
      BATCH_LEFTOVER },
    { "L4 all leftovers on GPU maths (15)", { "DKR_GPU_LEFTOVERS=15", NULL }, -1, 1, 1, 0, BATCH_LEFTOVER },
    // Bench 27 (P80, 2026-12-01, proposals/3ds-sprite-hud-waves-cuts-p80-plan.md section 9): the HUD's rectangles and the
    // objects' and effects' sprite tiles batched. Whale Bay twice and Jungle Falls (sSpriteHudTracks), full laps, today's
    // defaults. H (DKR_HUD_BATCH): the HUD's textures in pinned atlas pages and its colours in the corners, ~19 HUD draws
    // to a few. The old atlas for effects and objects alone (a measurement: their sprite textures are mostly not powers
    // of two, which it never takes). E (DKR_SPRITE_BATCH): sprite tiles from pinned pages, a particle's primitive colour
    // in its corners. S (DKR_SPRITE_RUN, with E): one record and one draw a sprite. Read game core and core 1 ms against
    // the usual races (racer-draws fit, as Bench 25), the drawmix HUD/effects/objects draws and rdp, and the log's "hud
    // batch", "sprite batch" and "sprite run" lines. Gates (each): >= 0.3 ms game core or >= 0.5 ms core 1 saved on the
    // Whale Bay samples (all agree in sign), neither core up by more than 0.3 ms, checks 0 wrong, the K6 rows WRONG, and
    // no visible change (the owner's eye on the HUD and sprites: no blur or seams). Checks race Whale Bay once, one lap.
    { "H HUD batched", { "DKR_HUD_BATCH=1", NULL }, -1, 1, 1, 0, BATCH_SPRITE_HUD },
    // Bench 27 run 94 (2026-12-01, 91055e8, unsent; files from the SD card): H saved core 1 0.7-1.0 ms on Whale Bay
    // (0.3 Jungle Falls) with the game core flat; E, S and H+E+S put 0.2-0.8 ms on the game core (the limit) and lose;
    // the old atlas measurement ~0; all six checks passed (H 14,315 / E 15,283 / S 594 checks 0 wrong, each K6 1 wrong);
    // texture hitches 0, texture failures 0. Left: H again, for its default once the owner has looked at the HUD.
    // Bench 28 (P53 round 3, 2026-12-02, proposals/3ds-race-start-hub-hitch-plan.md): the race start's ~12 frames of
    // 75-84 ms (runs 88-90, #678) were the level's textures copied to VRAM 16 a frame; DKR_LOAD_VRAM (default on an Old
    // 3DS) copies them all at the load's end, behind the black screen. Whale Bay, Jungle Falls and the story mode's hub
    // entry (Central Area: loaded as story mode does, the kart left at its start spot for HUB_ENTRY_SECONDS;
    // sRaceStartTracks). Bug-check races: one lap each (rule 2026-11-01), every row on every track. Read start_worst /
    // start_excess per race and the hitch lines of the first 30 frames (autorun_hitches.txt: "VRAM copies N, raw blocks
    // remade M" in a frame's "during" shows the old way), and the log's "textures to VRAM at the load" line (its ms is
    // load time behind black). Aims: usual start_worst < 50 ms, start_excess < 100 ms, no "VRAM copies" in a racing frame;
    // the old way must hitch again (or the bench can't tell, rule K6's spirit); with no VRAM copies at all (control) a
    // start that still hitches has another cause, which the hitch lines then name.
    // Bench 31 run 98 (2026-12-05, 6231c37, #689, results 3ds/3ds-bench31-run98-o3ds-results.md): B+E cut the black
    // load by ~0.5 s (WB 1576 -> 1054 ms) with the end's copy step 0.1-1.7 ms and starts as usual; S cut the bench's SD
    // wait (~440 -> 0-183 ms); the old way hitched again (22 "VRAM copies 16" frames, 84 ms worst); the check passed (0
    // wrong). Now defaults on an Old 3DS: BATCH, EARLY, SD_OVERLAP (bench only). Left: ST (DKR_LOAD_VRAM_STAGE), as B
    // took 286 jobs for 298 textures (~2 ms a job, their linear copies never next to each other): VRAM neighbours are
    // first copied by the CPU into a staging buffer, one job each; and the K6 row now fills its job's VRAM with a
    // pattern (run 98's left-out copy found the same texture already in VRAM and reported in the next race instead).
    // Aims: ST cuts load_vram_jobs to under 40 and load_ms by 300+ ms on Whale Bay against the usual; start_worst and
    // start_excess as usual. Bug-check rows end after 1 lap (all rows here do).
    // Bench 31 run 117 (2026-12-16, build 13, #735): ST (staged copies) Whale Bay 1.6 -> 1.2 s, hub 1.6 -> 1.3, Jungle
    // Falls 1.6 = 1.6, 0 start hitches; now the Old 3DS default (owner OK 2026-12-16), and the settled rows (control,
    // BATCH 0, ST, ST check) removed. Left: the copy check and its K6 break with the defaults (staged), 1 lap, every
    // track; the usual races time the load (ld cells) and the start (start_worst / start_excess).
    // 2026-12-17: ST as the default lost textures in build 14 (#742: its 256 KB buffers, all kept to the load's end, took
    // the linear memory). Fixed (buffers sized to fit, at most 2 kept, none under a 1.5 MB reserve); its row is the
    // batch's first race (build_short_list), loaded cold after the title as a lean run's first race is. Read its ld
    // cells: load_linear_low_kb (the least linear memory free during the copies), load_stage_peak_kb (<= 512),
    // load_stage_refused; and the log for "allocation failed". Aims: no texture allocation failure, load_ms as run 117's
    // ST (Whale Bay ~1.2 s).
    { "ST staged copies, fixed (LOAD_VRAM_STAGE; first race cold)", { "DKR_LOAD_VRAM_STAGE=1", NULL }, -1, 1, 1, 0,
      BATCH_RACE_START },
    { "C copy check (1 lap, chk: 0 wrong)", { "DKR_LOAD_VRAM_CHECK", NULL }, 0, 1, 1, 1, BATCH_RACE_START },
    { "C copy check broken on purpose (K6, 1 lap, chk: 1+ wrong)", { "DKR_LOAD_VRAM_CHECK", NULL }, 0, 2, 1, 1,
      BATCH_RACE_START },
    // 2026-12-18 (lean run 10, #745, build 15: loads 1.3-1.7 s against 0.3's 0.6-0.7; 2-3 race-start frames of 50-100
    // ms, "STALL in frame start"). R (DKR_TEX_REUSE): a texture the load would decode whose texels a freed texture of
    // the last level already holds takes that one over (no decode, upload, VRAM copy or free; PC: 77-151 of ~440 a
    // race load). K (DKR_KIT_PAGE_ASYNC): a kart page's linear memory taken and given back on the backend's thread,
    // not after a drain (the race start's stalls, one a kart; PC: all gone). Read load_ms / load_textures_ms (R, from
    // the second race on: the first load after the title has nothing to take over), the log's "textures reused at the
    // load" line, start_worst / start_excess and the hitch lines (K: no "STALL in frame start"). Aims: R -200 ms
    // load_ms on Whale Bay against the usual, K start_worst < 50 ms; both: no texture allocation failure, checks 0
    // wrong.
    { "R texture reuse (TEX_REUSE)", { "DKR_TEX_REUSE=1", NULL }, -1, 1, 1, 0, BATCH_RACE_START },
    { "K kart pages off the walk (KIT_PAGE_ASYNC)", { "DKR_KIT_PAGE_ASYNC=1", NULL }, -1, 1, 1, 0, BATCH_RACE_START },
    { "R + K + ST staged copies", { "DKR_TEX_REUSE=1", "DKR_KIT_PAGE_ASYNC=1", "DKR_LOAD_VRAM_STAGE=1", NULL }, -1, 1,
      1, 0, BATCH_RACE_START },
    { "R reuse check (1 lap, chk: 0 wrong)", { "DKR_TEX_REUSE_CHECK", "DKR_TEX_REUSE=1", NULL }, 0, 1, 1, 1,
      BATCH_RACE_START },
    { "R reuse check broken on purpose (K6, 1 lap, chk: 1+ wrong)", { "DKR_TEX_REUSE_CHECK", "DKR_TEX_REUSE=1", NULL },
      0, 2, 1, 1, BATCH_RACE_START },
    // 0.4 loading (2026-12-10, brief F): the three DKR_LOAD_VRAM_CPU rows (the CPU writing textures into VRAM) were
    // removed 2026-12-14: run 115 (build 11) crashed at the first one (#730, a write permission fault in memcpy to
    // 0x1F0C6F00): the CPU can't write VRAM on a 3DS, and the switch is now refused there (gfx_c3d.c).
    // Bench 29 (P84, 2026-12-02, proposals/3ds-core1-draw-cost-p84-plan.md): core 1's per-draw cost. A (DKR_RAW_GROUPS):
    // a draw whose settings differ from the last draw's gets only the settings groups that changed, not the whole
    // ~102-word block (backend replay: 168 -> 136 command words a draw). B (DKR_MTX2_MEMO, default on): the kart kit's
    // second matrix written only when it changed; its row races the old way. Whale Bay twice and Jungle Falls
    // (sDrawCostTracks), full laps. Read core 1 ms (the idle map's backend own), the backend records line (model/mesh
    // state and uniforms, and its new "sound callback inside them"), the log's "raw settings groups" and "second matrix
    // memo" lines, and GPU ms. Gates: A >= 0.4 ms core 1 saved on both Whale Bay samples, game core and GPU not up by
    // more than 0.3 ms, no visible change; B's old-way row must cost core 1 (else the memo is moot but harmless). The NR 3
    // rows say whether cheaper records make moving vertex maths to core 1 pay (runs 81/84: game -0.8, core 1 +3.1..3.7).
    // Uncapped rows: the ceiling. Checks (Whale Bay, one lap): 0 wrong; K6 rows WRONG. The memo's check rows turn the
    // sprite table on (its draws are what overwrite the second matrix's rows).
    { "A settings by changed groups", { "DKR_RAW_GROUPS=1", NULL }, -1, 1, 1, 0, BATCH_DRAW_COST },
    { "B second matrix memo off (old way)", { "DKR_MTX2_MEMO", NULL }, -1, 0, 1, 0, BATCH_DRAW_COST },
    { "A + NR 3 (remote vertex maths)", { "DKR_RAW_GROUPS=1", "DKR_NATIVE_REMOTE=3", NULL }, -1, 1, 1, 0,
      BATCH_DRAW_COST },
    { "NR 3 alone", { "DKR_NATIVE_REMOTE=3", NULL }, -1, 1, 1, 0, BATCH_DRAW_COST },
    { "usual, uncapped (60 cap)", { "DKR_FPS_PIN", NULL }, -1, 60, 1, 0, BATCH_DRAW_COST },
    { "A, uncapped (60 cap)", { "DKR_FPS_PIN", "DKR_RAW_GROUPS=1", NULL }, -1, 60, 1, 0, BATCH_DRAW_COST },
    { "A groups self-check (1 lap, chk: 0 wrong)", { "DKR_RAW_GROUPS_CHECK", NULL }, 0, 1, 1, 1, BATCH_DRAW_COST },
    { "A groups check broken on purpose (1 lap, K6)", { "DKR_RAW_GROUPS_CHECK", NULL }, 0, 2, 1, 1, BATCH_DRAW_COST },
    { "B memo self-check (1 lap, chk: 0 wrong)", { "DKR_MTX2_MEMO_CHECK", "DKR_SPRITE_TABLE=1", NULL }, 0, 1, 1, 1,
      BATCH_DRAW_COST },
    { "B memo check broken on purpose (1 lap, K6)", { "DKR_MTX2_MEMO_CHECK", "DKR_SPRITE_TABLE=1", NULL }, 0, 2, 1, 1,
      BATCH_DRAW_COST },
    // Bench 30 (P84 s7 #2, board L6 + L7, 2026-12-03, proposals/3ds-kart-chunk-step0-results.md): racers are ~75% of
    // core 1's command words. C (DKR_KART_CHUNK=1): a kit kart's draws come to the backend as one call, and the command
    // words they wrote are kept and copied the next time, only the matrix rows, camera offset, light, second matrix and
    // index list addresses written again (gpu_kart_chunk.inc). P (DKR_KART_ONE_PROG=1): a two-matrix kart's one-load
    // batches by the two-matrix program too, one program switch a kart instead of ~10 (bit-identical: pica_sim.py).
    // Backend replay (bench tracks, Old 3DS, kit on): P cuts racer words 260 -> 172 a draw and kart backend
    // instructions ~30%; C + P halves a copied kart's instructions again, 75% of karts copied. L7: settings written
    // once on a blend/depth change (REWRITE 0) and uniforms once (UNIF_TWICE 0), against the usual races: what the
    // double writes cost core 1 and the GPU (picture: no missing walls or heads; the Jungle Falls tunnel). Whale Bay
    // twice and Jungle Falls (sDrawCostTracks), full laps. Read core 1 ms (the idle map's backend own), the backend
    // records line, the log's "kart chunks:" line (copied / kept / one by one) and GPU ms. Gates: C+P >= 0.5 ms core 1
    // saved on both Whale Bay samples, game core and GPU not up by more than 0.3 ms, no visible change. Uncapped rows:
    // the ceiling. Checks (Whale Bay, one lap): the chunk check draws every hit live and compares ("kart chunk check:
    // N compared, 0 wrong"); its K6 row leaves the camera offset unpatched and must report wrong.
    // Bench 30 run 97 (2026-12-05, 6231c37; 3ds/3ds-bench30-run97-o3ds-results.md): C + P won (core 1 -1.5 ms Whale
    // Bay, -0.7 Jungle Falls with racer triangles fitted; game core -0.15/-0.04, GPU within noise), so DKR_KART_CHUNK
    // and DKR_KART_ONE_PROG are the Old 3DS defaults and their rows went; REWRITE 0 and UNIF_TWICE 0 gained nothing
    // past the noise and went too. The old kart draws row and the chunk check pair moved to the Confirm bench
    // (sSwitchesConfirm, 2026-12-05) with Bench 30's button.
    { NULL, { NULL, NULL, NULL, NULL, NULL }, 0, 0 },
};
/*
 * New 3DS: the shelved switches bench ("Shelved switches" in the Test run menu, 2026-11-01; the user asked whether
 * anything shelved earlier is worth another look now that the profiler times every part, the renderer runs on two
 * cores and adaptive anti-aliasing is the default). Every switch shelved for no gain on a New 3DS, at the bench's
 * usual settings. Left out: those shelved for graphics problems (P20 early depth, P30/P31/P34 GPU vertex maths and
 * meshes), those just re-tested at these settings (P17, P37, P41, P42), P40 (a row of the switch bench) and P33
 * (3D only). It is the switch bench with this list (sShort set), so its results go to the same file as a new run.
 */
static const BenchSwitch sSwitchesShelved[] = {
    { "cache flush as a system call (P24)", { "DKR_SVC_FLUSH", NULL }, 0, 1, 0 },
    { "VFP vector maths (P27)", { "DKR_VFP_VECTORS", NULL }, 0, 1, 0 },
    { "texture lookup memo (P38)", { "DKR_TEX_MEMO", NULL }, 0, 1, 0 },
    { "lean walk (P38)", { "DKR_WALK_LEAN", NULL }, 0, 1, 0 },
    { "lean draws (P38)", { "DKR_DRAW_LEAN", NULL }, 0, 1, 0 },
    { "texture hashes checked every 8 frames", { "DKR_TEX_REHASH", NULL }, 1, 8, 0 },
    { NULL, { NULL, NULL, NULL }, 0, 0 },
};
/*
 * Old 3DS: the 60 fps bench ("60 fps bench" in the Test run menu, the row that is "Shelved switches" on a New 3DS; P55,
 * proposals/3ds-old3ds-60-mode-integration.md section 2). The switch bench with the Old 3DS 60 fps mode (DKR_O3DS_60)
 * on in every race and no frame rate pin, so the mode decides (60, or 30 with the 3D slider up). Every race records
 * each core's ms and the no-vsync ceiling (autorun_cores.txt and the issue's ceiling columns): the usual races are the
 * route plan's go / no-go gates. Each speed piece merged into the mode (plat_common.c s60Defaults) adds a "piece off"
 * row here. Performance rows race full laps, checks one.
 */
static const BenchSwitch sSwitches60[] = {
    // The same build at the Old 3DS's 30 fps, mode defaults kept: what 60 costs, frame for frame.
    { "30 fps cap, same defaults", { "DKR_FPS_PIN", NULL }, -1, 30, 1, 0 },
    // What anti-aliasing (the bench's 2x) costs at 60: gate 0 needs the GPU with it off at 8 ms or less.
    { "anti-aliasing 2x kept at 60", { "DKR_O3DS_60_AA", NULL }, 0, 1, 1, 0 },
    // The other karts at 4-player model distances in the 60 mode (brings back the swap #548 fixed: owner's call).
    { "far karts simpler (owner's OK)", { "DKR_O3DS_60_LOD", NULL }, 0, 1, 1, 0 },
    // Where each core's time goes at 60 (the parts' timing costs fps, so one lap and left out of nothing else).
    { "walk/draw parts timed (1 lap)", { "DKR_WALK_PARTS", "DKR_DRAW_PARTS", NULL }, -1, 1, 1, 1 },
    // Rows dropped as "the renderer core is not the limit", which holds at 30 only
    // (proposals/3ds-perf-audit-2026-11-23.md).
    { "settings written once (REWRITE 0)", { "DKR_REWRITE", NULL }, -1, 0, 1, 0 },
    { "state cache 2", { "DKR_STATE_CACHE", NULL }, -1, 2, 1, 0 },
    { "depth clear as a memory fill", { "DKR_DEPTH_FILL", NULL }, -1, 1, 1, 0 },
    // Mega build (2026-11-23): the sprite table shader (P65 rank 1) has not run on hardware yet, so it is a row here
    // and not in the 60 mode's defaults (plat_common.c s60Defaults) until the Old 3DS bench passes its self-check.
    { "sprite table 1 at 60 (P65 rank 1)", { "DKR_SPRITE_TABLE", NULL }, -1, 1, 1, 0 },
    // S8 / P39 (proposals/3ds-interp60-plan.md): the 60 Hz picture by interpolation, the route plan's fallback if the
    // mode can't hold 60: the game at the 30 cap, each frame's GPU commands run twice (a picture every retrace). It
    // only works at the 30 cap, so the row pins it. Read the GPU ms (about twice), both cores (should not move) and the
    // log's "60 Hz picture" lines. A row, not a mode default, until the Old 3DS has run it.
    { "60 Hz picture at the 30 cap (S8 / P39)", { "DKR_FPS_PIN", "DKR_INTERP60=1", NULL }, -1, 30, 1, 0 },
    // The 3D slider up drops the mode to 30 (DKR_STEREO3D=2: 3D whatever the slider says). Check: 30 fps, clean 3D.
    { "3D forced on: must run at 30 (1 lap)", { "DKR_STEREO3D", NULL }, 0, 2, 1, 1 },
    { NULL, { NULL, NULL, NULL, NULL, NULL }, 0, 0 },
};
static s32 sShort; // (Defined again below: the whole game run's short variant, the shelved switches bench (New 3DS)
                   // or the 60 fps bench (Old 3DS))
/* The bench batch being raced (enum BenchBatch; 0: the whole switch bench), and its rows: this console's batch list's
 * (sSwitchesOld3ds, or sSwitchesNew3dsBatches) with that batch, in their order, then the empty entry. */
static s32 sBatch;
#define BATCH_ROWS_MAX                                                                                                 \
    (ARRAY_COUNT(sSwitchesOld3ds) > ARRAY_COUNT(sSwitchesNew3dsBatches) ? ARRAY_COUNT(sSwitchesOld3ds)                 \
                                                                         : ARRAY_COUNT(sSwitchesNew3dsBatches))
static BenchSwitch sBatchRows[BATCH_ROWS_MAX];
static s32 sBatchCount; // Rows, not counting the empty entry
#define BENCH_BATCH (!sShort && sBatch > 0)
/* The list a console's batches take their rows from, and the batches it has (BATCH_FIRST to BATCH_END - 1). */
#define BATCH_SOURCE (plat_old_3ds() ? sSwitchesOld3ds : sSwitchesNew3dsBatches)
/*
 * Bench 32 (board L24, 2026-12-03; measurement only, no default changes): kart detail on the two plane tracks that
 * hitch most in run 9 (Windmill Plains 59.6 hitches a race, Spaceport Alpha 31.2), one full race each, profiler lean
 * (as the lean Switch bench). Run 9's L23 reading: the top suspect for 0.3 -> now is DKR_RACER_LOD_FAR 255
 * (full-detail karts at every distance, the Old 3DS default since 50b4705), est. +2..3 ms on core 1. Rows: the usual
 * (255), the old model swap (0), and both without kart chunks + one program a kart (C + P, the usual since Bench 30
 * run 97). Read core 1 ms, hitches a race and 1% low per row. Its own list, so it doesn't count against the
 * Switch bench's MAX_CONFIGS (the Old 3DS list is at 62 of 96).
 */
static const BenchSwitch sSwitchesKartDetail[] = {
    { "LOD_FAR 0: the old model swap", { "DKR_RACER_LOD_FAR=0", NULL }, -1, 1, 1, 0, BATCH_KART_DETAIL },
    // (Since Bench 30 run 97 the usual has C + P, so the grid's other half is now the old kart draws.)
    { "old kart draws (C + P off) at 255", { "DKR_KART_CHUNK=0", "DKR_KART_ONE_PROG=0", NULL }, -1, 1, 1, 0,
      BATCH_KART_DETAIL },
    { "old kart draws (C + P off) at LOD_FAR 0",
      { "DKR_KART_CHUNK=0", "DKR_KART_ONE_PROG=0", "DKR_RACER_LOD_FAR=0", NULL }, -1, 1, 1, 0, BATCH_KART_DETAIL },
    { NULL, { NULL }, 0, 0, 0, 0, 0 },
};
/*
 * Confirm bench (2026-12-05, owner: "next version we test those and do a confirmation bench"; combine build 3): build 3's
 * Old 3DS defaults (kart chunks + one program a kart, DKR_KART_CHUNK 1 + DKR_KART_ONE_PROG 1, since Bench 30 run 97)
 * raced three times on each of Whale Bay, Jungle Falls and Windmill Plains (sConfirmTracks, taking turns), profiler
 * lean, against one race a track of the old kart draws (C + P off; twice 2: the first round only). Read per track the
 * mean of the three usual races (game core and core 1 ms, GPU ms, hitches a race, 1% low) against the old-draws race:
 * Bench 30 run 97 said core 1 -1.5 ms Whale Bay, -0.7 Jungle Falls. The chunk check pair races the first Whale Bay
 * once, one lap: chk 0 wrong; its K6 break (camera offset unpatched) 1 wrong or more. The earlier Confirm benches
 * (runs 77 and 81) were for other switches and went with the 2026-12-01 clean-up. Its own list, as Bench 32's.
 */
static const BenchSwitch sSwitchesConfirm[] = {
    { "old kart draws (C + P off), once a track", { "DKR_KART_CHUNK=0", "DKR_KART_ONE_PROG=0", NULL }, -1, 1, 1, 0,
      BATCH_CONFIRM, 2 },
    { "C + P chunk self-check (1 lap, chk: 0 wrong)", { "DKR_KART_CHUNK_CHECK", "DKR_KART_ONE_PROG=1", NULL }, 0, 1, 1,
      1, BATCH_CONFIRM },
    { "chunk check broken on purpose (1 lap, K6)", { "DKR_KART_CHUNK_CHECK", "DKR_KART_ONE_PROG=1", NULL }, 0, 2, 1, 1,
      BATCH_CONFIRM },
    { NULL, { NULL }, 0, 0, 0, 0, 0 },
};
/*
 * Bench 33 (P86, proposals/3ds-full-detail-karts-p86-plan.md): the kart page on the two plane tracks, one full race
 * each, profiler lean. A kit kart's textured batches of the usual material are drawn from one texture page made at
 * its first draw: a kart is ~6 draws, not ~23.
 * Run 108 (build 10, #713) was void (no page could be made from the game's heap). Run 113 (build 11, #724) decided it:
 * page 2 against the kit's own draws, Spaceport Alpha core 1 -4.6 ms, game core -1.5 ms, hitches 22 -> 0; Windmill
 * Plains core 1 -1.4 ms, hitches 7 -> 5; check 3,724 karts, 0 wrong, K6 reported. DKR_KART_PAGE 2 is the Old 3DS
 * default since (owner OK 2026-12-13), and the page 1 and old model swap rows went (port/docs/bench-history.md).
 * Left: the page off once a track (the usual races now have it: read core 1 ms, game core ms and hitches a race
 * against them, as a confirmation), and the check pair on the first track, one lap: chk 0 wrong; its K6 break (a paged
 * batch's coordinates one texel off, once a race) 1 wrong or more. A page race that draws no paged kart is a problem
 * (page_race_problem). Its own list, as Bench 32's.
 */
static const BenchSwitch sSwitchesKartPage[] = {
    { "kart page off: the kit's own draws", { "DKR_KART_PAGE=0", NULL }, -1, 1, 1, 0, BATCH_KART_PAGE },
    { "kart page self-check (1 lap, chk: 0 wrong)", { "DKR_KART_PAGE_CHECK", "DKR_KART_PAGE=2", NULL }, 0, 1, 1, 1,
      BATCH_KART_PAGE },
    { "page check broken on purpose (1 lap, K6)", { "DKR_KART_PAGE_CHECK", "DKR_KART_PAGE=2", NULL }, 0, 2, 1, 1,
      BATCH_KART_PAGE },
    { NULL, { NULL }, 0, 0, 0, 0, 0 },
};
/*
 * Bench 34 (P87, 2026-12-10, proposals/3ds-wb-game-core-p87-plan.md): the profiler's audited frame. In every test run
 * one frame in 8 is drawn the old way (no native track, models, kit maths) so its triangles can be classified for the
 * draw mix's waste columns; on the Old 3DS that frame's walk is about twice the others', and runs 97-100's in-race
 * hitches all fall on one frame number modulo 8. A player's build never audits. Whale Bay, Windmill Plains, Whale Bay,
 * lean, one full race a row and track. Every row times the walk by frame of 8 ("walk by frame of 8" in
 * autorun_cores.txt: the audited frame against the other six). Read per row: hitches a race, 1% low, game core ms.
 * Run on 04fc361: Windmill Plains 21-28 in-race hitches a race with the audited frame, 0-3 without, so an Old 3DS
 * console's test runs draw no audited frame since build 11 (owner's OK 2026-12-13; gfx_rdp.c walk_audit_default).
 * Row 1 is the usual settings, row 2 turns the audited frame back on (what every bench before build 11 raced, and the
 * way to walk the old paths one frame in 8 on the console). The check pair races Whale Bay once, one lap: chk
 * "walk audit" 0 wrong (no frame audited with the switch off); its K6 break audits one frame a race all the same,
 * 1 wrong or more.
 */
static const BenchSwitch sSwitchesAudit[] = {
    { "walk timed by frame of 8 (usual settings, no audited frame)", { "DKR_WALK_BY8", NULL }, 0, 1, 1, 0, BATCH_AUDIT },
    { "audited frame back on (the walk's check frame, as before build 11)", { "DKR_WALK_AUDIT", "DKR_WALK_BY8=1", NULL },
      0, 1, 1, 0, BATCH_AUDIT },
    { "audit switch self-check (1 lap, chk: 0 wrong)", { "DKR_WALK_BY8", "DKR_WALK_AUDIT=0", NULL }, 0, 1, 1, 1,
      BATCH_AUDIT },
    { "audit check broken on purpose (1 lap, K6)", { "DKR_WALK_BY8", "DKR_WALK_AUDIT=0", NULL }, 0, 2, 1, 1,
      BATCH_AUDIT },
    { NULL, { NULL }, 0, 0, 0, 0, 0 },
};
/*
 * Bench 35 (G5g, 2026-12-10, thread "Get Old 3DS stereo 3D to 30 fps"): the Old 3DS in stereo 3D on Whale Bay, Jungle
 * Falls and Windmill Plains, one full race each, profiler lean; the usual race is 2D. DKR_STEREO3D=2 draws in 3D
 * whatever the slider says, and every row pins how the stereo frame is made, so the player's Settings don't decide it.
 * 3D today draws everything once for each eye through citro3d with none of the 2D frame's fast paths (Bench 3, before
 * the kart kit: Whale Bay 26.5 fps); on the backend replay of the bench tracks that is 4.4x a 2D frame's renderer work,
 * the frame made once 3.2x, and the fast frame 1.3x (DKR_STEREO_FAST: made once with raw words DKR_RAW_ONCE, kart
 * chunks DKR_KC_ONCE, the lean draw DKR_STEREO_LEAN, and auto convergence noting only vertices that can change its
 * answer DKR_STEREO_NEAR). The GPU draws both eyes in every row, so read the GPU ms beside core 1: run 9's 2D frames
 * took it 10-13 ms. Walk culls (DKR_STEREO_CULL) is the game core's part. Stop line for 0.4: the best row holds 30 fps
 * (1% low 27 or more, hitches no more than twice the 2D race's) on Whale Bay and Jungle Falls; else 3D stays a 0.5
 * item.
 * Raced 2026-12-12 (run 110, 3ds/3ds-benches-04fc361-o3ds-results.md): fast 3D + walk culls met the stop line on Whale
 * Bay (1% low 29.6) and Jungle Falls (29.6), not on Windmill Plains (20.7, 44 hitches against 26 in 2D). The settled
 * rows went (each eye, made once, made once + culls, fast without culls, fast without raw words).
 * Raced again 2026-12-13 (run 112, #723, build 11, 3ds/3ds-benches-d12f034-results.md): Whale Bay and Jungle Falls
 * held a 1% low of 29.6 in all eight 3D races, four lists or one; one list (DKR_ONCE_JOIN) took 6-8 ms off the GPU on
 * Whale Bay for 1-4 ms more on core 1 and is the Old 3DS default since build 12. The raw and chunk check pairs passed
 * with their K6 rows reported (chunks: 2,701 compared, 0 wrong) and went with the two settled tracks.
 * What is left, build 12's list: Windmill Plains, where 3D held 30 in 1 race of 4, the one with the fewest racer
 * triangles (525 a frame; 19.9 at 1,100-1,200). The default twice, four lists twice (one list's two races there were
 * the worst, but with other racer triangle counts: not settled), and the default with the kart page (DKR_KART_PAGE=2,
 * Bench 33 run 113: core 1 -1.4 ms on this track in 2D) twice. Read every race beside its racer triangles
 * (autorun_drawmix.csv): the pack in view decides a single race more than the row does.
 * Build 12, second part: the kart's colour patched (DKR_KC_PRIM, gpu_raw.inc). Run 112's own files had 22-24% of
 * karts missing their chunk in the heavy Windmill Plains 3D races; a PC count found the cause in the racer's primitive
 * colour, a grey that follows the track's shade and is new almost every frame there (replay of a 60 s race: 608 of
 * 3,027 karts missed, 193 with the colour patched; a larger chunk pool took off only 34). Twice in 3D and twice in 2D
 * (the same misses cost 2D too), then the chunk check with it and the patch left out on purpose (rule K6). Read the
 * "kart chunks:" line of each race in autorun_cores.txt first: "copied" against "karts".
 * Raced 2026-12-14 (run 116, #732, build 12, 3ds/3ds-benches-ccbb2ff-results.md): Windmill Plains held a 1% low of
 * 29.6 in all eight full 3D races. The colour patch took karts copied from 82-85% to 95-97% (check 7,104 compared, 0
 * wrong; K6 651 wrong) and is the Old 3DS default since build 13; four lists cost the GPU 4 ms for 1-1.5 ms of core 1
 * and no fewer hitches, so one list stays. Those rows went.
 * What is left, build 13's list: the 3D hitches, 9-35 a race against 3 in 2D. And the kart page in 3D, which run 116
 * did NOT test: the page was already the Old 3DS default on build 12, so its "3D default + kart page 2" rows were the
 * default rows again (113 and 122 draws a frame against 113 and 109), and no 3D race had the page off. So: the
 * default twice, and the page off twice. Read hitches beside racer triangles.
 * Its own list, as Bench 32's.
 */
#define S3D_FAST "DKR_STEREO3D", "DKR_STEREO_ONCE=1", "DKR_STEREO_CULL=1", "DKR_STEREO_FAST=1"
static const BenchSwitch sSwitchesStereo3d[] = {
    { "3D default: fast + culls + one list", { S3D_FAST, "DKR_ONCE_JOIN=1" }, 0, 2, 1, 0, BATCH_STEREO3D },
    { "3D default (2nd race)", { S3D_FAST, "DKR_ONCE_JOIN=1" }, 0, 2, 1, 0, BATCH_STEREO3D },
    { "3D, kart page off (DKR_KART_PAGE 0)", { S3D_FAST, "DKR_ONCE_JOIN=1", "DKR_KART_PAGE=0" }, 0, 2, 1, 0,
      BATCH_STEREO3D },
    { "3D, kart page off (2nd race)", { S3D_FAST, "DKR_ONCE_JOIN=1", "DKR_KART_PAGE=0" }, 0, 2, 1, 0, BATCH_STEREO3D },
    { NULL, { NULL }, 0, 0, 0, 0, 0 },
};
/*
 * Bench 36 (P90, 2026-12-13, proposals/3ds-o3ds-shaders-p90-plan.md): what the Old 3DS game core still gains from
 * work moved off it, on Whale Bay, Jungle Falls and Windmill Plains, one full race a row and track, profiler lean.
 * The PC count behind it: no vertex maths worth a shader is left on the game core (the walk's transform is 3% of it);
 * what is left is a cost a record. So the rows are:
 * (in the list's order, the check pair between 4 and 5)
 *   1     the line to compare with: no audited frame (Bench 34: the profiler's audited frame is the Windmill Plains
 *         hitch, and it costs the game core 1.3-1.6 ms there). Every row below turns it off too;
 *   2     the sprite kit (DKR_SPRITE_KIT, gfx_rdp.c sprite_kit_tile): a sprite tile's two triangles written straight
 *         into the batch. PC: the walk 2% shorter on Whale Bay, so about 0.15 ms: read its "sprite kit" log line and
 *         the game core ms, and expect it inside a race's noise;
 *   3, 4  the Old 3DS in 3D (Bench 35's best: the fast frame with walk culls), and the sprite kit in it;
 *   5-7   the shelved shaders, raced for speed for the first time with the full program switch that passed the freeze
 *         ladder (DKR_PROG_SWITCH=3; run 107 rows 5-7, one lap of Whale Bay each): the wave shader (the game no longer
 *         works out wave heights: Whale Bay's game core is the row to read), the slim track shader (26 instructions
 *         a vertex for 39: the GPU ms is the row to read) and the sprite table shader;
 *   8     the wave shader in 3D. Last: no shader but the two-matrix one has drawn a 3D frame on the console.
 * A shader row counts only when its shader drew and full switches were written (shaders_race_problem; the wave rows on
 * Whale Bay only, the other tracks have no waves): "not tested: ..." otherwise.
 * The check pair races Whale Bay once, one lap: chk "sprite kit" 0 wrong (every tile's corners, indices and state
 * against the usual way's); its K6 break (one corner's u a 32nd off, once a race) 1 wrong or more.
 * Its own list, as Bench 32's. No row changes a default.
 */
static const BenchSwitch sSwitchesShaders[] = {
    { "no audited frame (the line to compare with)", { "DKR_WALK_AUDIT=0", NULL }, -1, 1, 1, 0, BATCH_SHADERS },
    { "sprite kit: tiles written straight into the batch", { "DKR_SPRITE_KIT=1", "DKR_WALK_AUDIT=0", NULL }, -1, 1, 1,
      0, BATCH_SHADERS },
    { "3D: fast frame, walk culls (Bench 35's best)",
      { "DKR_STEREO3D", "DKR_STEREO_ONCE=1", "DKR_STEREO_CULL=1", "DKR_STEREO_FAST=1", "DKR_WALK_AUDIT=0", NULL }, 0,
      2, 1, 0, BATCH_SHADERS },
    { "3D + sprite kit",
      { "DKR_STEREO3D", "DKR_STEREO_ONCE=1", "DKR_STEREO_CULL=1", "DKR_STEREO_FAST=1", "DKR_WALK_AUDIT=0",
        "DKR_SPRITE_KIT=1", NULL },
      0, 2, 1, 0, BATCH_SHADERS },
    { "sprite kit self-check (1 lap, chk: 0 wrong)", { "DKR_SPRITE_KIT_CHECK", "DKR_WALK_AUDIT=0", NULL }, 0, 1, 1, 1,
      BATCH_SHADERS },
    { "kit check broken on purpose (1 lap, K6)", { "DKR_SPRITE_KIT_CHECK", "DKR_WALK_AUDIT=0", NULL }, 0, 2, 1, 1,
      BATCH_SHADERS },
    { "wave shader, full switch", { "DKR_WAVE_SHADER=1", "DKR_PROG_SWITCH=3", "DKR_WALK_AUDIT=0", NULL }, -1, 1, 1, 0,
      BATCH_SHADERS },
    { "slim track shader, full switch",
      { "DKR_TRACK_SLIM=1", "DKR_NATIVE_TRACK=1", "DKR_PROG_SWITCH=3", "DKR_WALK_AUDIT=0", NULL }, -1, 1, 1, 0,
      BATCH_SHADERS },
    { "sprite table shader, full switch", { "DKR_SPRITE_TABLE=2", "DKR_PROG_SWITCH=3", "DKR_WALK_AUDIT=0", NULL }, -1,
      1, 1, 0, BATCH_SHADERS },
    { "3D + wave shader, full switch",
      { "DKR_STEREO3D", "DKR_STEREO_ONCE=1", "DKR_STEREO_CULL=1", "DKR_STEREO_FAST=1", "DKR_WALK_AUDIT=0",
        "DKR_WAVE_SHADER=1", "DKR_PROG_SWITCH=3", NULL },
      0, 2, 1, 0, BATCH_SHADERS },
    { NULL, { NULL }, 0, 0, 0, 0, 0 },
};
/*
 * Bench 37 (P91, 2026-12-13, proposals/3ds-o3ds-next-squeeze-p91.md): tried the sound callback on core 0 while frames
 * are 3D (DKR_NDSP_CORE_3D 0) and the kart kit's fast path (DKR_KIT_FAST 3) on Windmill Plains and Whale Bay.
 * Run 119 (#738, build 13): no row won. The sound callback on core 0 in 3D moved its cost (game core +1.3..+1.9 ms,
 * core 1 -0.4..-0.7, 1% low 29.2); the kit's fast path showed nothing at equal racer triangles (Whale Bay 2D: game
 * -0.26, core 1 +0.45), its check 13171 compared, 0 wrong, and 2063 wrong broken on purpose; the callback's core
 * chosen each time and core 1's share at 89% were flat. Both switches stay off and their speed rows and the kit's
 * check pair went in build 15.
 * What is left is the pair that has not passed on a console: the sound core 3D pair read "chk 1 / 0" although the
 * race's sound line said 12798 compared, 0 wrong, and 1 wrong broken on purpose: the report was made after the row
 * had taken the race's checks. plat_audio_checks_report makes it before since build 15. The pair races Windmill
 * Plains, one lap each, profiler lean: chk "sound core 3D" 0 wrong (every 3D frame's callback ran on core 0) and its
 * K6 break (one callback a race placed as in 2D) 1 wrong. Drop the batch when the pair reads so.
 * Its own list, as Bench 32's. No row changes a default.
 */
#define SQ_3D "DKR_STEREO3D", "DKR_STEREO_ONCE=1", "DKR_STEREO_CULL=1", "DKR_STEREO_FAST=1", "DKR_WALK_AUDIT=0"
static const BenchSwitch sSwitchesSqueeze[] = {
    { "sound core 3D self-check (1 lap, chk: 0 wrong)",
      { SQ_3D, "DKR_NDSP_CORE_3D=0", "DKR_NDSP_CORE_3D_CHECK=1", NULL }, 0, 2, 1, 1, BATCH_SQUEEZE },
    { "sound core 3D check broken on purpose (1 lap, K6)",
      { SQ_3D, "DKR_NDSP_CORE_3D=0", "DKR_NDSP_CORE_3D_CHECK=2", NULL }, 0, 2, 1, 1, BATCH_SQUEEZE },
    { NULL, { NULL }, 0, 0, 0, 0, 0 },
};
/*
 * Bench 38 (2026-12-17): the owner saw the FINAL LAP text corrupted at times (one word or the other) and once the "1st"
 * at the finish, on an Old 3DS. Both are large sprites loaded in the middle of a race. Nothing on the PC shows it (host
 * runs with every frame saved, its checks, and the backend replay), so the console checks itself: DKR_TEX_LATE_CHECK
 * reads textures back from GPU memory 2 and 30 frames after their upload ("texture late GPU copy") and decodes cache
 * entries again from the game's texels ("texture late decode"), every upload in these rows. The first row is the
 * Old 3DS defaults; each next row turns one suspect off: the move of new textures to VRAM by a later GPU copy
 * (DKR_TEX_VRAM), sprites as native materials (DKR_NATIVE_LEFTOVERS), textures by handle (DKR_NATIVE_TEXHANDLE), the
 * kart page (DKR_KART_PAGE) and the hash checked every 8 frames (DKR_TEX_REHASH). The last row is the check's K6 break
 * (one texture of the race read wrong on purpose: chk 1 wrong). Read chk and the log's "texture late" lines: a wrong
 * on the defaults and none with one suspect off names it. (The sprite batch and the sprite kit are already off on an
 * Old 3DS, so they have no row.) Three laps each: FINAL LAP shows at the third, 1st at the finish.
 * Its own list, as Bench 32's. No row changes a default.
 */
#define TC_ON "DKR_TEX_LATE_CHECK=1", "DKR_TEX_LATE_EVERY=1"
static const BenchSwitch sSwitchesTextCheck[] = {
    { "late texture check, defaults", { TC_ON, NULL }, 0, 1, 1, 0, BATCH_TEXT_CHECK },
    { "late check, no VRAM move", { TC_ON, "DKR_TEX_VRAM=0", NULL }, 0, 1, 1, 0, BATCH_TEXT_CHECK },
    { "late check, sprites by the walk", { TC_ON, "DKR_NATIVE_LEFTOVERS=0", NULL }, 0, 1, 1, 0, BATCH_TEXT_CHECK },
    { "late check, no texture handles", { TC_ON, "DKR_NATIVE_TEXHANDLE=0", NULL }, 0, 1, 1, 0, BATCH_TEXT_CHECK },
    { "late check, kart page off", { TC_ON, "DKR_KART_PAGE=0", NULL }, 0, 1, 1, 0, BATCH_TEXT_CHECK },
    { "late check, hash every frame", { TC_ON, "DKR_TEX_REHASH=1", NULL }, 0, 1, 1, 0, BATCH_TEXT_CHECK },
    { "late check broken on purpose (K6)", { "DKR_TEX_LATE_CHECK=2", "DKR_TEX_LATE_EVERY=1", NULL }, 0, 1, 1, 0,
      BATCH_TEXT_CHECK },
    { NULL, { NULL }, 0, 0, 0, 0, 0 },
};
/*
 * Bench 39 (2026-12-20): core 1 check. Build 18 (b68ed6a1) raced core 1 about 3 ms busier than build 17 (b335f0bc) on
 * every track of the Lean full test and Bench 38 (proposals of the bench analysis, 3ds-benches-b68ed6a-results.md),
 * though build 18 added nothing to core 1's frames: dim mode's gsp::Lcd opened for each change (DKR_DIM_SESSION 2)
 * and the watchdog's HOME lines (DKR_HOME_WATCH 1) return at once outside the HOME menu. The suspect is the hot code's
 * place in memory (it moved 852 B). Row 1 is the usual settings (as build 18 and later), then each switch at build
 * 17's setting, then both. Both switches read again when a row changes them (dim_3ds_tick, home_watch). If no row
 * moves core 1 back by about 3 ms, the cost is the code's layout, not the switches. Normal laps (performance rows).
 * Its own list, as Bench 32's. No row changes a default.
 */
static const BenchSwitch sSwitchesCore1[] = {
    { "dim mode holds gsp::Lcd (DKR_DIM_SESSION 0, build 17)", { "DKR_DIM_SESSION=0", NULL }, 0, 1, 1, 0, BATCH_CORE1 },
    { "no HOME watch lines (DKR_HOME_WATCH 0, build 17)", { "DKR_HOME_WATCH=0", NULL }, 0, 1, 1, 0, BATCH_CORE1 },
    { "both as build 17", { "DKR_DIM_SESSION=0", "DKR_HOME_WATCH=0", NULL }, 0, 1, 1, 0, BATCH_CORE1 },
    { NULL, { NULL }, 0, 0, 0, 0, 0 },
};
/*
 * 3D: every track (2026-12-16, P91; Test run > 3D: every track, Old 3DS, lean): run 119 held 30 fps in 3D on Windmill
 * Plains, the heaviest of the three tracks the 3D benches race. This button races each of the 20 race tracks once, a
 * full race in 3D with the Old 3DS's defaults (frames made once is pinned on: it is a saved setting, on in a new
 * settings.txt), to find the tracks that do not hold it. No 2D race beside it (batch_skips leaves config 0 out):
 * read each race's 1% low and hitches against 29.6 and the track's own 2D numbers from earlier benches.
 * Its own list, as Bench 32's. It changes no default.
 */
static const BenchSwitch sSwitches3dAll[] = {
    { "3D on the defaults", { "DKR_STEREO3D", "DKR_STEREO_ONCE=1", NULL }, 0, 2, 1, 0, BATCH_3D_ALL },
    { NULL, { NULL }, 0, 0, 0, 0, 0 },
};
/*
 * GPU freeze ladder 2 (2026-12-10, proposals/3ds-o3ds-gpu-freeze-root.md; Test run > GPU freeze ladder 2, Old 3DS):
 * does the Old 3DS still lock when shader programs change in the middle of a frame, now that the cause of the slim
 * track's and the two-matrix shader's locks is known? Every lock of a full program switch (race 19 on 2faee86, run 57
 * race 54, Bench 14 race 4, Bench 24 race 2: 4 of 4) drew with the program set-up written once more with no attribute
 * set-up after it, which leaves the fourth shader unit expecting one input attribute (gfx_c3d.c DKR_PROG_SWITCH).
 * DKR_PROG_SWITCH=3 is the same full switch in citro3d's order (4: written once instead of twice). One lap of Whale
 * Bay a row after the usual settings' lap, safest first, each row one step further than the rows before it:
 *   1     the full switch written once, word for word as citro3d writes a program change before a draw (and as the
 *         GS ladder's switches, which passed on the console): the usual kart draws, each switch to and from the
 *         two-matrix program;
 *   2     the fix as it is meant to stay: the same written twice, as every other setting behind a draw is. If 1
 *         passes and 2 locks, the second writing is at fault, not the order;
 *   3, 4  two programs a kart (about ten switches a kart instead of two): the light switch as the control, then
 *         Bench 24's locked row fixed;
 *   5     race 19's locked row fixed: the slim track shader;
 *   6, 7  the wave shader and the sprite table shader with the full switch (they have only run the light way);
 *   8     the control for the sprite geometry shader's rows: sprite points made by the CPU with GPU vertex maths off
 *         (the geometry shader's vertex format has no GPU maths; run 50's settings);
 *   9-11  the sprite geometry shader with DKR_GS_GUARD (the GPU finishes its draws before the fourth unit changes its
 *         job): 1 batch a frame, 4, every batch. Run 50 locked with every batch and no guard; why is NOT known, so
 *         these rows are an experiment, not a fix on trial;
 *   12    run 50's way, no guard. It may lock: it is last, so a lock loses nothing (start the game again; the result
 *         goes out as the run ends).
 * A row counts only when its shader drew (ladder_race_problem: Bench 15's sprite GS rows "passed" with every batch left
 * to the CPU): the outcome says "not tested" otherwise, with the hang marker that left the shader off when there is
 * one. A lock is on the SD card before it happens: the run's state file names the race being run (save_state, written
 * as the race loads), and each shader's own marker says "testing" until it has drawn its frames; the next start records
 * the row as locked, sends the report it was working on and goes on with the next row. The report's first table is the
 * ladder's answer (ladder_summary). Every row is a 1-lap check; no row changes a default.
 * A lock costs the owner a power-off, so the rows that would lock for the same reason are not raced after one
 * (ladder_skip_locked): each row has the risks it takes (sLadderProof's risk: the full switch, two programs a kart, GPU
 * vertex maths off with sprite points), and a row that shares a risk with a row that locked the console in this run,
 * or that an earlier lock's hang marker left off, is recorded as "not raced". At most one lock a risk: three at worst.
 */
static const BenchSwitch sSwitchesFreezeLadder[] = {
    { "1 full switch once, as citro3d writes it", { "DKR_PROG_SWITCH=4", NULL }, -1, 1, 1, 1, BATCH_FREEZE_LADDER },
    { "2 full switch twice in citro3d's order (the fix)", { "DKR_PROG_SWITCH=3", NULL }, -1, 1, 1, 1,
      BATCH_FREEZE_LADDER },
    { "3 control: two programs a kart, light switch", { "DKR_KART_ONE_PROG=0", "DKR_KART_CHUNK=0", NULL }, -1, 1, 1, 1,
      BATCH_FREEZE_LADDER },
    { "4 Bench 24's locked row, fixed: two programs a kart",
      { "DKR_KART_ONE_PROG=0", "DKR_KART_CHUNK=0", "DKR_PROG_SWITCH=3", NULL }, -1, 1, 1, 1, BATCH_FREEZE_LADDER },
    { "5 race 19's locked row, fixed: slim track shader",
      { "DKR_TRACK_SLIM=1", "DKR_NATIVE_TRACK=1", "DKR_PROG_SWITCH=3", NULL }, -1, 1, 1, 1, BATCH_FREEZE_LADDER },
    { "6 wave shader, full switch", { "DKR_WAVE_SHADER=1", "DKR_PROG_SWITCH=3", NULL }, -1, 1, 1, 1,
      BATCH_FREEZE_LADDER },
    { "7 sprite table shader, full switch", { "DKR_SPRITE_TABLE=2", "DKR_PROG_SWITCH=3", NULL }, -1, 1, 1, 1,
      BATCH_FREEZE_LADDER },
    { "8 control: sprite points by the CPU, GPU maths off",
      { "DKR_SPRITE_GS=1", "DKR_NATIVE_GPU=0", "DKR_NATIVE_TRACK=0", NULL }, -1, 1, 1, 1, BATCH_FREEZE_LADDER },
    { "9 sprite GS with the guard, 1 batch a frame",
      { "DKR_SPRITE_GS=2", "DKR_SPRITE_GS_CAP=1", "DKR_GS_GUARD=1", "DKR_NATIVE_GPU=0", "DKR_NATIVE_TRACK=0", NULL },
      -1, 1, 1, 1, BATCH_FREEZE_LADDER },
    { "10 sprite GS with the guard, 4 batches a frame",
      { "DKR_SPRITE_GS=2", "DKR_SPRITE_GS_CAP=4", "DKR_GS_GUARD=1", "DKR_NATIVE_GPU=0", "DKR_NATIVE_TRACK=0", NULL },
      -1, 1, 1, 1, BATCH_FREEZE_LADDER },
    { "11 sprite GS with the guard, every batch",
      { "DKR_SPRITE_GS=2", "DKR_SPRITE_GS_CAP=0", "DKR_GS_GUARD=1", "DKR_NATIVE_GPU=0", "DKR_NATIVE_TRACK=0", NULL },
      -1, 1, 1, 1, BATCH_FREEZE_LADDER },
    { "12 sprite GS as run 50, no guard (may lock)",
      { "DKR_SPRITE_GS=2", "DKR_SPRITE_GS_CAP=0", "DKR_GS_GUARD=0", "DKR_NATIVE_GPU=0", "DKR_NATIVE_TRACK=0", NULL },
      -1, 1, 1, 1, BATCH_FREEZE_LADDER },
    { NULL, { NULL }, 0, 0, 0, 0, 0 },
};
/* What each ladder row must have drawn for its lap to count (ladder_race_problem): the proof counter that must have
 * moved in the race, the shader whose hang marker is named when it did not (GFX_SHADER_*, -1 none), whether full
 * program switches must have been written too (the DKR_PROG_SWITCH 3 and 4 rows), and the risks the row takes
 * (LADDER_RISK_*: a later row that shares one with a locked row is not raced, ladder_skip_locked). In the rows'
 * order. */
enum { LADDER_FULL, LADDER_SLIM, LADDER_WAVES, LADDER_MTX2, LADDER_TABLE, LADDER_GS, LADDER_POINTS, LADDER_KIT,
       LADDER_COUNTS }; // (LADDER_KIT: Bench 36's sprite kit tiles)
static const u8 sLadderCounters[LADDER_COUNTS] = {
    PLAT_COUNTER_PROG_FULL,   PLAT_COUNTER_PROG_SLIM,  PLAT_COUNTER_PROG_WAVES,       PLAT_COUNTER_PROG_MTX2,
    PLAT_COUNTER_TABLE_DRAWS, PLAT_COUNTER_GS_BATCHES, PLAT_COUNTER_POINT_BATCHES_CPU, PLAT_COUNTER_SPRITE_KIT,
};
enum { LADDER_RISK_FULL = 1, LADDER_RISK_TWO_PROGS = 2, LADDER_RISK_POINTS = 4 };
static const struct {
    s8 count, shader, full;
    u8 risk;
    const char *what;
} sLadderProof[] = {
    { LADDER_MTX2, GFX_SHADER_MTX2, 1, LADDER_RISK_FULL, "two-matrix shader" },                         // 1
    { LADDER_MTX2, GFX_SHADER_MTX2, 1, LADDER_RISK_FULL, "two-matrix shader" },                         // 2
    { LADDER_MTX2, GFX_SHADER_MTX2, 0, LADDER_RISK_TWO_PROGS, "two-matrix shader" },                    // 3
    { LADDER_MTX2, GFX_SHADER_MTX2, 1, LADDER_RISK_FULL | LADDER_RISK_TWO_PROGS, "two-matrix shader" }, // 4
    { LADDER_SLIM, GFX_SHADER_SLIM, 1, LADDER_RISK_FULL, "slim track shader" },                         // 5
    { LADDER_WAVES, GFX_SHADER_WAVES, 1, LADDER_RISK_FULL, "wave shader" },                             // 6
    { LADDER_TABLE, GFX_SHADER_TABLE, 1, LADDER_RISK_FULL, "sprite table shader" },                     // 7
    { LADDER_POINTS, -1, 0, LADDER_RISK_POINTS, "sprite point path" },                                  // 8
    { LADDER_GS, GFX_SHADER_GS, 0, LADDER_RISK_POINTS, "sprite geometry shader" },                      // 9
    { LADDER_GS, GFX_SHADER_GS, 0, LADDER_RISK_POINTS, "sprite geometry shader" },                      // 10
    { LADDER_GS, GFX_SHADER_GS, 0, LADDER_RISK_POINTS, "sprite geometry shader" },                      // 11
    { LADDER_GS, GFX_SHADER_GS, 0, LADDER_RISK_POINTS, "sprite geometry shader" },                      // 12
};
_Static_assert(ARRAY_COUNT(sLadderProof) + 1 == ARRAY_COUNT(sSwitchesFreezeLadder), "a proof for each ladder row");
/* What each Bench 36 row must have drawn for its race to count (shaders_race_problem), in the rows' order: the proof
 * counter (-1 none), the shader whose hang marker is named, whether full program switches must have been written, and
 * the only track the proof is asked on (0 any: the wave rows on Whale Bay). */
static const struct {
    s8 count, shader, full, track;
    const char *what;
} sShadersProof[] = {
    { -1, -1, 0, 0, "" },                                        // 1 no audited frame
    { LADDER_KIT, -1, 0, 0, "sprite kit" },                      // 2
    { -1, -1, 0, 0, "" },                                        // 3 3D
    { LADDER_KIT, -1, 0, 0, "sprite kit" },                      // 4
    { LADDER_KIT, -1, 0, 0, "sprite kit" },                      // its check
    { LADDER_KIT, -1, 0, 0, "sprite kit" },                      // its K6 break
    { LADDER_WAVES, GFX_SHADER_WAVES, 1, 8, "wave shader" },     // 5
    { LADDER_SLIM, GFX_SHADER_SLIM, 1, 0, "slim track shader" }, // 6
    { LADDER_TABLE, GFX_SHADER_TABLE, 1, 0, "sprite table shader" }, // 7
    { LADDER_WAVES, GFX_SHADER_WAVES, 1, 8, "wave shader" },     // 8
};
_Static_assert(ARRAY_COUNT(sShadersProof) + 1 == ARRAY_COUNT(sSwitchesShaders), "a proof for each Bench 36 row");
/* A batch's row list: Bench 32's, Bench 33's, Bench 34's, Bench 35's, the Confirm bench's and the freeze ladder's
 * own, else the console's batch list. */
static const BenchSwitch *batch_source(s32 batch) {
    return batch == BATCH_KART_DETAIL && plat_old_3ds() ? sSwitchesKartDetail
           : batch == BATCH_CONFIRM && plat_old_3ds()   ? sSwitchesConfirm
           : batch == BATCH_KART_PAGE && plat_old_3ds() ? sSwitchesKartPage
           : batch == BATCH_AUDIT && plat_old_3ds()     ? sSwitchesAudit
           : batch == BATCH_STEREO3D && plat_old_3ds()  ? sSwitchesStereo3d
           : batch == BATCH_SHADERS && plat_old_3ds()   ? sSwitchesShaders
           : batch == BATCH_SQUEEZE && plat_old_3ds()   ? sSwitchesSqueeze
           : batch == BATCH_3D_ALL && plat_old_3ds()    ? sSwitches3dAll
           : batch == BATCH_TEXT_CHECK && plat_old_3ds() ? sSwitchesTextCheck
           : batch == BATCH_CORE1 && plat_old_3ds()     ? sSwitchesCore1
           : batch == BATCH_FREEZE_LADDER && plat_old_3ds() ? sSwitchesFreezeLadder
                                                        : BATCH_SOURCE;
}
/* Whether a batch's races are lean (the profiler's timing parts off): Bench 32 and the Confirm bench. */
#define BATCH_LEAN(batch)                                                                                              \
    ((batch) == BATCH_KART_DETAIL || (batch) == BATCH_CONFIRM || (batch) == BATCH_KART_PAGE ||                         \
     (batch) == BATCH_STEREO3D || (batch) == BATCH_AUDIT || (batch) == BATCH_SHADERS || (batch) == BATCH_SQUEEZE ||   \
     (batch) == BATCH_3D_ALL || (batch) == BATCH_TEXT_CHECK || (batch) == BATCH_CORE1)
#define BATCH_FIRST (plat_old_3ds() ? 1 : BATCH_O3DS_END)
#define BATCH_END (plat_old_3ds() ? BATCH_O3DS_END : BATCH_COUNT)
/* The switch bench's list, and its races a track: the usual settings, then each switch flipped. */
#define sSwitches                                                                                                      \
    (sShort ? (plat_old_3ds() ? sSwitches60 : sSwitchesShelved)                                                        \
     : sBatch > 0 ? sBatchRows                                                                                         \
     : plat_old_3ds() ? sSwitchesOld3ds                                                                                \
                      : sSwitchesNew3ds)
#define SWITCH_CONFIGS                                                                                                 \
    (sShort ? (plat_old_3ds() ? (s32) ARRAY_COUNT(sSwitches60) : (s32) ARRAY_COUNT(sSwitchesShelved))                  \
     : sBatch > 0 ? sBatchCount + 1                                                                                    \
     : plat_old_3ds() ? (s32) ARRAY_COUNT(sSwitchesOld3ds)                                                             \
                      : (s32) ARRAY_COUNT(sSwitchesNew3ds))

/* Picks the bench batch to race (0 or not one of this console's: the whole switch bench) and gathers its rows. */
static void batch_select(s32 batch) {
    static const BenchSwitch sEnd = { NULL, { NULL }, 0, 0, 0, 0, 0 };
    const BenchSwitch *list;
    s32 i;
    sBatch = batch >= BATCH_FIRST && batch < BATCH_END ? batch : 0;
    list = batch_source(sBatch);
    sBatchCount = 0;
    for (i = 0; sBatch > 0 && list[i].name != NULL; i++) {
        if (list[i].batch == sBatch) {
            sBatchRows[sBatchCount++] = list[i];
        }
    }
    sBatchRows[sBatchCount] = sEnd;
}

/* A batch's rows, and how many of them are 1-lap checks. */
static void batch_rows(s32 batch, s32 *rows, s32 *checks) {
    const BenchSwitch *list = batch_source(batch);
    s32 i;
    *rows = *checks = 0;
    for (i = 0; list[i].name != NULL; i++) {
        if (list[i].batch == batch) {
            (*rows)++;
            *checks += list[i].check != 0;
        }
    }
}

/* The tracks a batch races (Whale Bay, then Jungle Falls for its tunnel; the 1-lap checks race the first only), and
 * how many: one when every row is a check. */
static const s8 sBatchTracks[] = { 8, 29 };
/* Bench 20 (P75 U0): three times on each of the plan's four track classes, Whale Bay, Jungle Falls, Windmill Plains and
 * EverFrost Peak, taking turns; its 1-lap check races the first Whale Bay only. */
static const s8 sUnisonTracks[] = { 8, 29, 20, 13, 8, 29, 20, 13, 8, 29, 20, 13 };
/* Bench 24 (P77): Whale Bay and Jungle Falls twice each, the kit's gain being about 1 ms. */
static const s8 sKitTracks[] = { 8, 29, 8, 29 };
/* The New 3DS's batches: the New 3DS switch bench's four tracks (build_short_list's sSwitchTracksNew3ds). */
static const s8 sN3dsBatchTracks[] = { ASSET_LEVEL_HAUNTEDWOODS, ASSET_LEVEL_CRESCENTISLAND, ASSET_LEVEL_JUNGLEFALLS, 8 };
/* Bench 25 (cost finder): Whale Bay, Jungle Falls (the control), Whale Bay again. */
static const s8 sCostTracks[] = { 8, 29, 8 };
/* Graphics upgrades: Whale Bay only (1-lap rows, and a full race each for the two big ones' cost): water, an open
 * sky, shadows and zippers. */
static const s8 sGxTracks[] = { 8 };
/* Bench 26 (P79 leftover records): Whale Bay twice, Jungle Falls, EverFrost Peak (the snow). */
static const s8 sLeftoverTracks[] = { 8, 29, 13, 8 };
/* Bench 27 (P80 sprites and HUD): Whale Bay, Jungle Falls, Whale Bay again. */
static const s8 sSpriteHudTracks[] = { 8, 29, 8 };
/* Bench 29 (P84 draw cost): Whale Bay, Jungle Falls, Whale Bay again. */
static const s8 sDrawCostTracks[] = { 8, 29, 8 };
/* Bench 28 (P53 round 3): Whale Bay (the worst start), Jungle Falls (the lightest) and the story mode's hub entry. */
static const s8 sRaceStartTracks[] = { 8, 29, ASSET_LEVEL_CENTRALAREAHUB };
/* Bench 32 (board L24): the plane tracks, one full race each. */
static const s8 sKartDetailTracks[] = { ASSET_LEVEL_WINDMILLPLAINS, ASSET_LEVEL_SPACEPORTALPHA };
/* The Confirm bench: Whale Bay, Jungle Falls and Windmill Plains three times each, taking turns. */
static const s8 sConfirmTracks[] = { 8, 29, ASSET_LEVEL_WINDMILLPLAINS, 8, 29, ASSET_LEVEL_WINDMILLPLAINS,
                                     8, 29, ASSET_LEVEL_WINDMILLPLAINS };
/* Bench 34 (P87): Whale Bay twice and Windmill Plains (the track with the most hitches). */
static const s8 sAuditTracks[] = { 8, ASSET_LEVEL_WINDMILLPLAINS, 8 };
/* Bench 35 (Old 3DS 3D): Whale Bay, Jungle Falls and Windmill Plains, one full race each. */
static const s8 sStereo3dTracks[] = { 8, 29, ASSET_LEVEL_WINDMILLPLAINS };
static const s8 sStereo3dWpTracks[] = { ASSET_LEVEL_WINDMILLPLAINS }; // Bench 35 since build 12
static const s8 sSqueezeTracks[] = { ASSET_LEVEL_WINDMILLPLAINS }; // Bench 37 (its checks, one lap)
static const s8 sTextCheckTracks[] = { ASSET_LEVEL_WHALEBAY }; // Bench 38 (three laps a row)
static const s8 sCore1Tracks[] = { ASSET_LEVEL_WHALEBAY, ASSET_LEVEL_GREENWOODVILLAGE }; // Bench 39
/* 3D: every track: the 20 race tracks, world by world (no boss, challenge arena or hub). */
static const s8 s3dAllTracks[] = {
    ASSET_LEVEL_ANCIENTLAKE,    ASSET_LEVEL_FOSSILCANYON,     ASSET_LEVEL_JUNGLEFALLS,    ASSET_LEVEL_HOTTOPVOLCANO,
    ASSET_LEVEL_WHALEBAY,       ASSET_LEVEL_CRESCENTISLAND,   ASSET_LEVEL_PIRATELAGOON,   ASSET_LEVEL_TREASURECAVES,
    ASSET_LEVEL_EVERFROSTPEAK,  ASSET_LEVEL_WALRUSCOVE,       ASSET_LEVEL_SNOWBALLVALLEY, ASSET_LEVEL_FROSTYVILLAGE,
    ASSET_LEVEL_BOULDERCANYON,  ASSET_LEVEL_GREENWOODVILLAGE, ASSET_LEVEL_WINDMILLPLAINS, ASSET_LEVEL_HAUNTEDWOODS,
    ASSET_LEVEL_SPACEDUSTALLEY, ASSET_LEVEL_DARKMOONCAVERNS,  ASSET_LEVEL_SPACEPORTALPHA, ASSET_LEVEL_STARCITY,
};
static const s8 *batch_tracks(s32 batch) {
    return batch == BATCH_AUDIT ? sAuditTracks
           : batch == BATCH_N3DS_GX ? sGxTracks
           : batch >= BATCH_O3DS_END ? sN3dsBatchTracks
           : batch == BATCH_UNISON || batch == BATCH_BALANCE ? sUnisonTracks
           : batch == BATCH_KART_KIT                         ? sKitTracks
           : batch == BATCH_COST                             ? sCostTracks
           : batch == BATCH_LEFTOVER                         ? sLeftoverTracks
           : batch == BATCH_SPRITE_HUD                       ? sSpriteHudTracks
           : batch == BATCH_RACE_START                       ? sRaceStartTracks
           : batch == BATCH_KART_DETAIL || batch == BATCH_KART_PAGE ? sKartDetailTracks
           : batch == BATCH_CONFIRM                          ? sConfirmTracks
           : batch == BATCH_STEREO3D                         ? sStereo3dWpTracks
           : batch == BATCH_SHADERS                          ? sStereo3dTracks
           : batch == BATCH_SQUEEZE                          ? sSqueezeTracks
           : batch == BATCH_3D_ALL                           ? s3dAllTracks
           : batch == BATCH_TEXT_CHECK                       ? sTextCheckTracks
           : batch == BATCH_CORE1                            ? sCore1Tracks
           : batch == BATCH_DRAW_COST                        ? sDrawCostTracks
                                                             : sBatchTracks;
}
static s32 batch_track_count(s32 batch) {
    s32 rows, checks;
    batch_rows(batch, &rows, &checks);
    return rows > checks ? (batch == BATCH_N3DS_GX ? (s32) ARRAY_COUNT(sGxTracks) // (its two full-race rows, P92)
                            : batch >= BATCH_O3DS_END ? (s32) ARRAY_COUNT(sN3dsBatchTracks)
                            : batch == BATCH_AUDIT ? (s32) ARRAY_COUNT(sAuditTracks)
                            : batch == BATCH_UNISON || batch == BATCH_BALANCE ? (s32) ARRAY_COUNT(sUnisonTracks)
                            : batch == BATCH_KART_KIT                         ? (s32) ARRAY_COUNT(sKitTracks)
                            : batch == BATCH_COST                             ? (s32) ARRAY_COUNT(sCostTracks)
                            : batch == BATCH_LEFTOVER                         ? (s32) ARRAY_COUNT(sLeftoverTracks)
                            : batch == BATCH_SPRITE_HUD                       ? (s32) ARRAY_COUNT(sSpriteHudTracks)
                            : batch == BATCH_RACE_START                       ? (s32) ARRAY_COUNT(sRaceStartTracks)
                            : batch == BATCH_KART_DETAIL || batch == BATCH_KART_PAGE
                                ? (s32) ARRAY_COUNT(sKartDetailTracks)
                            : batch == BATCH_CONFIRM                          ? (s32) ARRAY_COUNT(sConfirmTracks)
                            : batch == BATCH_STEREO3D                         ? (s32) ARRAY_COUNT(sStereo3dWpTracks)
                            : batch == BATCH_SHADERS                          ? (s32) ARRAY_COUNT(sStereo3dTracks)
                            : batch == BATCH_SQUEEZE                          ? (s32) ARRAY_COUNT(sSqueezeTracks)
                            : batch == BATCH_3D_ALL                           ? (s32) ARRAY_COUNT(s3dAllTracks)
                            : batch == BATCH_TEXT_CHECK                       ? (s32) ARRAY_COUNT(sTextCheckTracks)
                            : batch == BATCH_CORE1                            ? (s32) ARRAY_COUNT(sCore1Tracks)
                            : batch == BATCH_DRAW_COST                        ? (s32) ARRAY_COUNT(sDrawCostTracks)
                                                                              : (s32) ARRAY_COUNT(sBatchTracks))
                         : 1;
}

/* Whether a bench batch leaves out config (a race's settings) on its track t: its 1-lap checks race the first only. */
static s32 batch_skips(s32 t, s32 config) {
    if (BENCH_BATCH && (sBatch == BATCH_3D_ALL || sBatch == BATCH_TEXT_CHECK) && config == 0) {
        return TRUE; // 3D: every track and Bench 38 have no race at the usual settings (Bench 38's first row is it)
    }
    return BENCH_BATCH && t > 0 && config >= 1 && config < SWITCH_CONFIGS &&
           (sSwitches[config - 1].check ||
            (sSwitches[config - 1].twice &&
             t >= batch_track_count(sBatch) * (3 - sSwitches[config - 1].twice) / 3)); // (Bench 22's "twice" rows,
                                                                                        // the Confirm bench's once)
}

/* The races of the batch picked (batch_select) as build_short_list lays them out with the default tracks. */
static s32 batch_race_count(void) {
    s32 t, config, races = 0;
    for (t = 0; t < batch_track_count(sBatch); t++) {
        for (config = 0; config < SWITCH_CONFIGS; config++) {
            races += !batch_skips(t, config);
        }
    }
    return races;
}

/* Test run menu: this console's bench batches (the Old 3DS's Bench 1-21; the New 3DS's 3D bench, Texture pack test
 * and Graphics upgrades),
 * each one's button label, and its races and minutes (a full race about 2.5 minutes with the load and results, a 1-lap
 * race about 1.2). index counts from the console's first batch. */
s32 port_autorun_batch_count(void) {
    return BATCH_END - BATCH_FIRST;
}

const char *port_autorun_batch_label(s32 index) {
    return index >= 0 && index < BATCH_END - BATCH_FIRST ? sBatchInfo[BATCH_FIRST + index].label : "";
}

s32 port_autorun_batch_info(s32 index, s32 *races, s32 *minutes, s32 *shader) {
    s32 batch = BATCH_FIRST + index, rows, checks, tracks, full, ones;
    *races = *minutes = *shader = 0;
    if (index < 0 || batch >= BATCH_END) {
        return FALSE;
    }
    batch_rows(batch, &rows, &checks);
    tracks = batch_track_count(batch);
    full = rows > checks ? (rows - checks + 1) * tracks : 0; // Performance rows and the usual races
    {
        const BenchSwitch *list = batch_source(batch);
        s32 i;
        for (i = 0; list[i].name != NULL; i++) {
            full -= list[i].batch == batch && list[i].twice && !list[i].check
                        ? tracks - tracks * (3 - list[i].twice) / 3
                        : 0;
        }
    }
    full -= batch == BATCH_3D_ALL || batch == BATCH_TEXT_CHECK ? tracks : 0; // (no usual races: batch_skips)
    ones = checks + (rows > checks ? 0 : 1);                  // Checks (and an all-check batch's usual race)
    *races = full + ones;
    *minutes = (full * 25 + ones * 12 + 9) / 10;
    if (batch == BATCH_RACE_START) {
        *minutes = (*races * 12 + 9) / 10; // Every race one lap (the hub entry about as long)
    }
    *shader = sBatchInfo[batch].shader;
    return TRUE;
}
/* Whether this switch bench run is the Old 3DS 60 fps bench. */
#define BENCH_60 (plat_old_3ds() && sShort)
/* With two switches or more (not counting the cost rows), a last race flips them all together: gains don't always add
 * up. */
static s32 switch_all_config(void) {
    s32 i, settings = 0;
    for (i = 0; i < SWITCH_CONFIGS - 1; i++) {
        settings += !sSwitches[i].alone;
    }
    return settings >= 2 && !BENCH_BATCH ? SWITCH_CONFIGS : -1; // (A batch has no all-together race)
}
#define SWITCH_ALL switch_all_config()

/*
 * A row's variable: "NAME" takes the row's usual and test settings; "NAME=value" (P59 D) is left to the console's
 * default in every other race and set to value in the row's own (a row whose variables need different settings).
 * Returns the name (its own copy, kept for the override table, which holds the pointer), and *fixed the value or
 * BENCH_VAR_PLAIN.
 */
#define BENCH_VAR_PLAIN (-32768)
static const char *bench_var(const char *entry, s32 *fixed) {
    static char sNames[48][40]; // (24 names in the Old 3DS's lists, 2026-12-10: room for the lists to grow)
    const char *eq = strchr(entry, '=');
    s32 i, n;
    *fixed = BENCH_VAR_PLAIN;
    if (eq == NULL) {
        return entry;
    }
    {
        const char *v = eq + 1;
        s32 sign = *v == '-' ? -1 : 1, value = 0;
        v += *v == '-';
        while (*v >= '0' && *v <= '9') {
            value = value * 10 + (*v++ - '0');
        }
        *fixed = sign * value;
    }
    n = (s32) (eq - entry);
    for (i = 0; i < (s32) ARRAY_COUNT(sNames); i++) {
        if (sNames[i][0] == '\0') {
            plat_snprintf(sNames[i], sizeof(sNames[i]), "%.*s", (int) n, entry);
            return sNames[i];
        }
        {
            s32 c = 0;
            while (c < n && sNames[i][c] == entry[c]) {
                c++;
            }
            if (c == n && sNames[i][n] == '\0') {
                return sNames[i];
            }
        }
    }
    return entry; /* (more than 48 names: a list to fix; the override check reports it) */
}

/* Laps for a switch bench race in config (0 = the usual settings): one for a bug check row, and for the usual races
 * when every row is one; else the track's own. */
static s32 switch_race_laps(s32 config) {
    s32 i, all = SWITCH_CONFIGS > 1;
    for (i = 0; i < SWITCH_CONFIGS - 1; i++) {
        all &= sSwitches[i].check != 0;
    }
    if (config >= 1 && config < SWITCH_CONFIGS) {
        return sSwitches[config - 1].check ? 1 : 0;
    }
    return all ? 1 : 0;
}
#define SWITCH_RACES (SWITCH_CONFIGS + (SWITCH_ALL >= 0))
/* The switch bench's usual races, its rows and the all-together race (68 on the Old 3DS full list, 2026-12-03; it was
 * 64, which the full Old 3DS list outgrew: build_short_list's configs[] and bench_summary's groups overflowed). A race's
 * config is kept in an s8, so it stays under 128. Every list is checked against it at compile time below, and
 * build_short_list and bench_summary clamp to it too. */
#define MAX_CONFIGS 96
_Static_assert(MAX_CONFIGS <= 127, "a race's config is an s8");
_Static_assert(ARRAY_COUNT(sSwitchesOld3ds) + 1 <= MAX_CONFIGS, "Old 3DS switch bench: raise MAX_CONFIGS");
_Static_assert(ARRAY_COUNT(sSwitchesNative) + 1 <= MAX_CONFIGS, "New 3DS switch bench: raise MAX_CONFIGS");
_Static_assert(ARRAY_COUNT(sSwitchesNew3dsBatches) + 1 <= MAX_CONFIGS, "New 3DS batches: raise MAX_CONFIGS");
_Static_assert(ARRAY_COUNT(sSwitchesShelved) + 1 <= MAX_CONFIGS, "shelved switch bench: raise MAX_CONFIGS");
_Static_assert(ARRAY_COUNT(sSwitches60) + 1 <= MAX_CONFIGS, "60 fps bench: raise MAX_CONFIGS");
_Static_assert(ARRAY_COUNT(sBenchConfigs) <= MAX_CONFIGS, "GPU benchmark: raise MAX_CONFIGS");

static s32 sMode; // enum Mode

/* The bench's own render settings (apply_config), set in every switch bench race before the rows' usual settings, so
 * a row's usual setting of one of these variables replaces it (the conflict check below reports that). */
typedef struct BenchPin {
    const char *name;
    s8 value;
} BenchPin;
static const BenchPin sBenchRender[] = {
    { "BENCH_WIDE800", 0 },     { "BENCH_MIPMAPS", 1 },  { "BENCH_COLOUR", 0 },    { "BENCH_GUARD_BAND", 1 },
    { "DKR_STEREO3D", 0 },      { "DKR_GPU_TRANSFORM", 0 }, { "DKR_TRACK_MESH", 0 }, { "DKR_MODEL_MESH", 0 },
    { "DKR_TEX_PACK", 0 }, // (G8: the Texture pack setting has no say; the Texture pack test's row turns it on)
    { "BENCH_GX", 0 }, // The graphics upgrades (plat/gx_settings.h) all off, whatever the player's settings say
};
static const BenchPin sBenchRenderBoth[] = {
    { "BENCH_RENDER_AHEAD", 1 }, { "BENCH_WIDESCREEN", 2 }, { "BENCH_AA", PLAT_AA_2X },
};
// A New 3DS races at the player's GPU-bound settings (2026-10-31): 800 pixels, 4x anti-aliasing, colour boost.
static const BenchPin sBenchRenderNew3ds[] = {
    { "BENCH_WIDE800", 1 }, { "BENCH_COLOUR", 1 }, { "BENCH_AA", PLAT_AA_4X },
};
// Bench 20 (P75 U0): every race of the batch, the usual ones too, with the winners not yet the default everywhere and
// the idle map; set after the rows' usual settings, before their test settings (a row may put one back).
static const BenchPin sUnisonBase[] = {
    { "DKR_OBJ_VIEW_CULL", 1 }, { "DKR_NDSP_CORE", 1 }, { "DKR_UNISON_MAP", 1 },
};  // (Bench 22, P75 U3, pins these too)

static s32 config_count(void);
static const char *config_name(s32 config);

static void lean_apply(void);

/* Sets the race's settings: config -1 puts back the player's render settings and every switch's own value. */
static void apply_config(s32 config) {
    s32 i, k;
    if (config < 0 || config >= config_count()) {
        plat_set_gpu_config(-1);
        plat_set_60fps(-1);
        plat_clear_switch_overrides();
        return;
    }
    if (sMode == MODE_SWITCH) {
        // The menus' settings have no say in the bench's races (user rule, 2026-10-29): every race draws with the
        // bench's own render settings: anti-aliasing 2x, 60 fps, Balanced widescreen and render ahead 1 on a New 3DS;
        // anti-aliasing 2x, 30 fps, Balanced widescreen and render ahead 1 on an Old 3DS;
        // 400 pixels, no 3D, mipmaps on, no colour boost, edge trimming on, GPU vertex maths off. Only
        // where the renderer runs (an Old 3DS's Renderer row) needs a restart, so that one is the player's, and the
        // results' graphics column says which. Then every variable at its usual setting, then the race's switches: a
        // variable several switches share (the GPU route's rows) keeps the race's test setting.
        plat_set_60fps(!plat_old_3ds());
        for (i = 0; i < (s32) ARRAY_COUNT(sBenchRender); i++) {
            plat_override_switch(sBenchRender[i].name, sBenchRender[i].value);
        }
        lean_apply(); // The lean bench only (v34; DKR_BENCH_FULL_PROFILE=1 keeps the profiler's lines and frame history)
        for (i = 0; i < (s32) ARRAY_COUNT(sBenchRenderBoth); i++) {
            plat_override_switch(sBenchRenderBoth[i].name, sBenchRenderBoth[i].value);
        }
        if (!plat_old_3ds()) {
            for (i = 0; i < (s32) ARRAY_COUNT(sBenchRenderNew3ds); i++) {
                plat_override_switch(sBenchRenderNew3ds[i].name, sBenchRenderNew3ds[i].value);
            }
        }
        for (i = 0; i < SWITCH_CONFIGS - 1; i++) {
            for (k = 0; k < BENCH_SWITCH_VARS && sSwitches[i].env[k] != NULL; k++) {
                s32 fixed;
                const char *name = bench_var(sSwitches[i].env[k], &fixed);
                plat_override_switch(name, fixed != BENCH_VAR_PLAIN ? -1 : sSwitches[i].usual);
            }
        }
        if (BENCH_BATCH && (sBatch == BATCH_UNISON || sBatch == BATCH_BALANCE)) {
            for (i = 0; i < (s32) ARRAY_COUNT(sUnisonBase); i++) {
                plat_override_switch(sUnisonBase[i].name, sUnisonBase[i].value);
            }
        }
        // The bench's own frame rate cap, after the usual settings (the uncapped rows share its variable), so that only
        // those rows' test setting changes it.
        // The 60 fps bench: the Old 3DS 60 fps mode on and no pin (0), so the mode sets the rate (60, or 30 in 3D).
        plat_override_switch("DKR_FPS_PIN", BENCH_60 ? 0 : plat_old_3ds() ? 30 : 60);
        plat_override_switch("DKR_O3DS_60", BENCH_60 ? 1 : 0);
        for (i = 0; i < SWITCH_CONFIGS - 1; i++) {
            if (config == i + 1 || (config == SWITCH_ALL && !sSwitches[i].alone)) {
                for (k = 0; k < BENCH_SWITCH_VARS && sSwitches[i].env[k] != NULL; k++) {
                    s32 fixed;
                    const char *name = bench_var(sSwitches[i].env[k], &fixed);
                    plat_override_switch(name, fixed != BENCH_VAR_PLAIN ? fixed : sSwitches[i].test);
                }
            }
        }
        if (plat_switch("BENCH_AA_OFF", 0)) {
            plat_override_switch("BENCH_AA", PLAT_AA_OFF); // A row's own anti-aliasing off (P65 5b's measurement)
        }
        if (plat_switch("BENCH_400", 0)) {
            plat_override_switch("BENCH_WIDE800", 0);
            plat_override_switch("BENCH_AA", PLAT_AA_2X);
        }
        plat_set_gpu_config(plat_switch("BENCH_AA", PLAT_AA_OFF)); // The bench's anti-aliasing, or a row's
        return;
    }
    plat_set_gpu_config(sBenchConfigs[config].aa);
    plat_set_60fps(sBenchConfigs[config].fps60);
}

/*
 * Switch bench conflicts (run 52 on 36913ec, proposals/3ds-switch-bench-36913ec-o3ds-results.md): apply_config sets
 * every row's variables to the row's usual setting, rows in order, so when two rows give one variable different usual
 * settings the later row's silently wins in every race but their own (the raw self-check's DKR_RAW_REGS usual 0 turned
 * raw words off in all of run 52's usual races). Reports, for one list:
 *   - two rows giving one variable different usual settings ("NAME=value" variables count as usual -1);
 *   - a row's usual setting replacing one of the bench's own render settings (sBenchRender..., set before the rows;
 *     DKR_FPS_PIN is set after them on purpose, so the uncapped rows' usual -1 is not a conflict);
 *   - two rows in the all-together race giving one variable different test settings (the later row's wins).
 * Diagnostic only: nothing about the races changes. Logged at the start of each switch bench run ("switch bench
 * conflict" lines) and checked in CI by port_autorun_override_check. Returns the number of conflicts.
 */
static s32 bench_same_name(const char *a, const char *b) { // (the game's string.h has no strcmp)
    while (*a != '\0' && *a == *b) {
        a++;
        b++;
    }
    return *a == *b;
}

static s32 bench_pin_conflicts(const BenchSwitch *row, const char *name, s32 usual, const BenchPin *pins, s32 count,
                               char *report, s32 size, s32 *at) {
    s32 p, conflicts = 0;
    for (p = 0; p < count; p++) {
        if (bench_same_name(name, pins[p].name) && usual != pins[p].value) {
            conflicts++;
            *at += plat_snprintf(report + *at, size - *at,
                                 "switch bench conflict: %s: row \"%s\" usual %d replaces the bench's own %d\n", name,
                                 row->name, (int) usual, (int) pins[p].value);
            if (*at >= size - 1) {
                *at = size - 1;
            }
        }
    }
    return conflicts;
}

static s32 sClampBreak; // The host check's break of the clamp below (rule K6)
static s32 bench_conflicts(const BenchSwitch *list, s32 old3ds, char *report, s32 size) {
    s32 i, j, k, m, at = 0, conflicts = 0;
    report[0] = '\0';
    for (i = 0; list[i].name != NULL; i++) {
        for (k = 0; k < BENCH_SWITCH_VARS && list[i].env[k] != NULL; k++) {
            s32 fixedA, usualA, testA;
            const char *nameA = bench_var(list[i].env[k], &fixedA);
            usualA = fixedA != BENCH_VAR_PLAIN ? -1 : list[i].usual;
            testA = fixedA != BENCH_VAR_PLAIN ? fixedA : list[i].test;
            conflicts += bench_pin_conflicts(&list[i], nameA, usualA, sBenchRender, ARRAY_COUNT(sBenchRender), report,
                                             size, &at);
            conflicts += bench_pin_conflicts(&list[i], nameA, usualA, sBenchRenderBoth, ARRAY_COUNT(sBenchRenderBoth),
                                             report, size, &at);
            if (!old3ds) {
                conflicts += bench_pin_conflicts(&list[i], nameA, usualA, sBenchRenderNew3ds,
                                                 ARRAY_COUNT(sBenchRenderNew3ds), report, size, &at);
            }
            for (j = i + 1; list[j].name != NULL; j++) {
                for (m = 0; m < BENCH_SWITCH_VARS && list[j].env[m] != NULL; m++) {
                    s32 fixedB, usualB, testB;
                    const char *nameB = bench_var(list[j].env[m], &fixedB);
                    if (!bench_same_name(nameA, nameB)) {
                        continue;
                    }
                    usualB = fixedB != BENCH_VAR_PLAIN ? -1 : list[j].usual;
                    testB = fixedB != BENCH_VAR_PLAIN ? fixedB : list[j].test;
                    if (usualA != usualB) {
                        conflicts++;
                        at += plat_snprintf(report + at, size - at,
                                            "switch bench conflict: %s: row \"%s\" usual %d, row \"%s\" usual %d (the "
                                            "second wins in every race but their own)\n",
                                            nameA, list[i].name, (int) usualA, list[j].name, (int) usualB);
                        if (at >= size - 1 && !sClampBreak) { // (after each line: two in a row could pass a negative size; review F)
                            at = size - 1;
                        }
                    }
                    if (!list[i].alone && !list[j].alone && testA != testB) {
                        conflicts++;
                        at += plat_snprintf(report + at, size - at,
                                            "switch bench conflict: %s: rows \"%s\" test %d and \"%s\" test %d in the "
                                            "all-together race (the second wins)\n",
                                            nameA, list[i].name, (int) testA, list[j].name, (int) testB);
                    }
                    if (at >= size - 1) {
                        at = size - 1;
                    }
                }
            }
        }
    }
    return conflicts;
}

/* At the start of a switch bench run: one log line per conflict, then the count (0 when the list is clean). */
static void log_bench_conflicts(void) {
    static char report[2048];
    s32 conflicts = bench_conflicts(sSwitches, plat_old_3ds(), report, (s32) sizeof(report));
    char *line = report;
    while (*line != '\0') {
        char *end = strchr(line, '\n');
        if (end != NULL) {
            *end = '\0';
        }
        port_log("autorun: %s", line);
        if (end == NULL) {
            break;
        }
        line = end + 1;
    }
    port_log("autorun: switch bench settings: %d conflicts", (int) conflicts);
}

static void set_phase(s32 phase);
static void turn_off(const char *why);
static void census_start(void);

enum Phase {
    PHASE_OFF,
    PHASE_TITLE,    // Waiting for the title screen to start the next race from.
    PHASE_LOADING,  // Race requested, waiting for it to load.
    PHASE_COUNTDOWN,
    PHASE_RACING,
    PHASE_FINISHED, // The kart crossed the line (or the race was stopped); lingering before leaving.
    PHASE_LEAVING   // Asked the game to go back to the title screen.
};

static const char *const sCharacterNames[NUMBER_OF_CHARACTERS] = {
    "Krunch", "Bumper", "Tiptup", "Conker", "Timber", "Banjo", "Drumstick", "Pipsy", "T.T.", "Diddy",
};
static const char *const sVehicleNames[3] = { "car", "hover", "plane" };

enum Request {
    REQUEST_NONE, REQUEST_START, REQUEST_STOP, REQUEST_BENCH, REQUEST_QUICK, REQUEST_BOSS, REQUEST_SWITCH,
    REQUEST_WHOLE, REQUEST_WHOLE_SHORT, REQUEST_SWITCH_SHELVED, REQUEST_SWITCH_LEAN, REQUEST_QUICK_LEAN,
    REQUEST_FULL_LEAN, REQUEST_SWITCH_BATCH
};

typedef struct ModeInfo {
    const char *name;        // For the bottom screen and the results.
    const char *stateFile;
    const char *resultsFile;
    const char *extraColumn; // The results file's column after the full run's ones, or NULL.
    const char *env;         // Turns it on at every start.
} ModeInfo;

static const ModeInfo sModes[MODE_COUNT] = {
    { "Test run", STATE_FILE, RESULTS_FILE, NULL, "DKR_AUTORUN" },
    { "GPU benchmark", BENCH_STATE_FILE, BENCH_RESULTS_FILE, "config,pct_60fps", "DKR_AUTORUN_BENCH" },
    { "Quick test", QUICK_STATE_FILE, QUICK_RESULTS_FILE, "build", "DKR_AUTORUN_QUICK" },
    { "Boss fights", BOSS_STATE_FILE, BOSS_RESULTS_FILE, "build", "DKR_AUTORUN_BOSS" },
    { "Switch bench", SWITCH_STATE_FILE, SWITCH_RESULTS_FILE, "config,pct_60fps", "DKR_AUTORUN_SWITCH" },
    { "Whole game", WHOLE_STATE_FILE, WHOLE_RESULTS_FILE, "stop,part,build", "DKR_AUTORUN_WHOLE" },
};

/* The benchmarks: their races each have a config (an index into sBenchConfigs, or a switch set). */
static s32 is_bench(void) {
    return sMode == MODE_BENCH || sMode == MODE_SWITCH;
}

static s32 config_count(void) {
    return sMode == MODE_SWITCH ? SWITCH_RACES : BENCH_CONFIGS;
}

static const char *config_name(s32 config) {
    if (config < 0 || config >= config_count()) {
        return "?";
    }
    if (sMode == MODE_SWITCH) {
        return config == 0 ? "usual settings" : config == SWITCH_ALL ? "all switches together (not the cost rows)" : sSwitches[config - 1].name;
    }
    return sBenchConfigs[config].name;
}

static s32 sEnabled = -1;
/* gpu_late_check.inc (DKR_TEX_LATE_CHECK): with DKR_TEX_LATE_RUN 1, a test run racing on an Old 3DS reads back one
 * texture upload in 8. */
volatile int gPortTexLateRun;
static s32 sShort;          // The whole game run's short variant, or the switch bench's shelved switches
/* v34 (user 2026-11-07: a separate option from the normal switch bench): the lean switch bench and quick test profile
 * only what the results need, as close to a player's build as can be (port_profile.c DKR_PROF_LEAN). */
static s32 sLeanRun;
static void lean_apply(void) {
    plat_override_switch("DKR_PROF_LEAN", sLeanRun && plat_getenv("DKR_BENCH_FULL_PROFILE") == NULL);
}
static s32 sReportedAt = -1; // The whole game run: the stop before which the last progress report went out
static unsigned long long sLastReportNs;
static unsigned long long sReportWaitNs; // When the run started waiting for a report to go out, or 0
static s32 sTourSegment;    // A hub tour's segment
static s32 sTourRetraces;   // Game time in it
static s32 sTourSegments;   // Segments toured so far
static s32 sInitialised;
static volatile s32 sRequest;
static s32 sQuitPending;
static double sFpsSum;
static s32 sFpsCount;
// Since the game started, for the issue's summary: adaptive anti-aliasing's frames and those at the low resolution,
// the frame to frame period changes summed (ms) with the frames they cover, and the pace changes.
static unsigned long long sSumAaFrames, sSumAaLow, sSumFrames, sSumPaceChanges;
static double sSumJitterMs;
static s32 sPhase;
static Race sRaces[MAX_RACES];
static s32 sNumRaces;
static s32 sNext;  // Index of the race being run, or the next one.
static s32 sRun;   // Run number, counted up each time the list starts over.
static u32 sConfigHash;
static s32 sTimeoutSeconds;
static s32 sTitleFrames;
static unsigned long long sPhaseStartNs;
static unsigned long long sLoadNs;
static s32 sRaceRetraces;  // Game time while racing, in 60ths of a second.
static s32 sStuckRetraces; // Game time since the kart last got further than ever along the course.
// The most checkpoints passed this race. A kart that goes back past a checkpoint loses one, so a kart circling over
// a checkpoint passes it again and again without getting anywhere: only a new best counts as progress.
static s32 sBestProgress;
static f32 sLastPosition[3]; // The kart's position last frame, for saying where it left the race.
static s32 sDriving;         // The kart has got going (a boss first talks to the player for a while).
static s32 sRaceLevel;       // The level the kart got going in.
static s32 sUnsticks;        // Times this race the kart was put at the next checkpoint.
static s32 sLastUnstick;     // Lap * 1000 + the checkpoint the kart was last put at.
static char sUnstuckAt[64]; // Where, as "lap:checkpoint" pairs.
static s32 sLingerRetraces;
static const char *sOutcome;
static s32 sFinished, sProblems;
static ProfStats sRaceStats;
/* The sound's gap and drop counters when the race started (roadmap P9 is judged by them). */
static unsigned int sWalkStart[4]; // gfxb_walk_coverage at the race start (pmu_cells)
static u32 sAudioGapsStart, sAudioDropsStart, sFlashesStart, sAaFramesStart, sAaLowStart, sLateStart, sWakesStart;
static u32 sKitKartsStart; // PLAT_COUNTER_KIT_KARTS at the race's start (kit_race_problem)
static u32 sKitPageStart[3]; // PLAT_COUNTER_KIT_PAGED, _NOMEM and _EMPTY then (page_race_problem)
extern u32 gPortKitPageLoad[2]; // ... _NOMEM and _EMPTY when the renderer last read its switches (gfx_rdp.c)
static s32 sKitZeroRaces;  // This run's kit bench races that drew no kit karts
static u32 sLadderStart[LADDER_COUNTS]; // GPU freeze ladder 2: the proof counters at the race's start
// The risks (LADDER_RISK_*) of the rows that locked the console in this run, or that a hang marker left off: rows that
// share one are not raced (ladder_skip_locked). In the state file ("ladder"), so it outlives the power-off.
static s32 sLadderLocked;

static s32 ladder_risk(s32 config) {
    return config >= 1 && config <= (s32) ARRAY_COUNT(sLadderProof) ? sLadderProof[config - 1].risk : 0;
}
static u32 sLockWaitStart; /* P59 B: PLAT_COUNTER_SCREEN_LOCK_WAIT_US at the race's start */
static unsigned long long sScreenNsStart; /* P59 D: the bottom screen's busy time and areas drawn at the race's start */
static unsigned long sScreenDrawsStart;

static s32 str_equal(const char *a, const char *b) {
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return *a == *b;
}

static s32 str_starts(const char *text, const char *start) {
    while (*start && *text == *start) {
        text++;
        start++;
    }
    return *start == '\0';
}

static void make_path(char *out, s32 size, const char *name) {
    plat_snprintf(out, size, "%s/%s", plat_data_dir(), name);
}

static const char *state_file(void) {
    return sModes[sMode].stateFile;
}

static const char *results_file(void) {
    return sModes[sMode].resultsFile;
}

/*
 * The results and state files are written by a thread of their own. On the 3DS every file opened, replaced or renamed
 * on the SD card can take 100 ms and more (looking up a name reads the whole data directory, which keeps every bug
 * report snapshot), and the results file used to be read and written whole: writing them as a race ended held the
 * game for most of a second at the finish line (test runs #250 and #254: "long game frame: 773 / 829 ms" right after
 * each race's results line). The writes keep their order; whatever reads the files back first waits for them
 * (io_flush).
 */
#define IO_JOBS 16

typedef struct IoJob {
    char path[256];
    char *text;
    char *header;       // Appends: written first if the file doesn't exist yet or is empty (or NULL).
    s32 append;         // Added to the end of the file, else it replaces the file.
    s32 small;          // DKR_STATE_IN_PLACE: a replace kept at a fixed size and written over in place
    unsigned long long queuedNs; // P57 A1: when it was handed over (on the timeline with when it ran)
} IoJob;

static IoJob sIoJobs[IO_JOBS];
static volatile u32 sIoQueued, sIoDone; // Jobs queued by the game thread, jobs the writer has finished.
static PlatSem *sIoWake;
/*
 * P57 A2 (DKR_AUTORUN_QUIET, default 1; 2026-11-20): the run keeps off the SD card around a race start. The Old 3DS's
 * race-start stall (250-294 ms in the first racing frame's set-up, run 45) overlapped this writer's save of the state
 * file (115 bytes, 569 ms: the writer is below every game thread on the game's core, so it ran during the load and
 * the first frames). So the title waits for the writer to finish before the load starts (port_autorun_title), and
 * jobs queued from the load until QUIET_SECONDS after it are held here (sIoHeld, after the queued ones in sIoJobs) and
 * handed to the writer then. 0 = the old way, for the bench's row that races it.
 */
#define QUIET_SECONDS 5
static u32 sIoHeld;
static s32 sQuiet;
static unsigned long long sQuietUntilNs;
/*
 * P85 (DKR_LOAD_SD_OVERLAP, default 1 since Bench 31 run 98, 2026-12-05; 2026-12-03, black load): with the quiet window on, the title no longer waits for
 * the writer before the load (run 9: the state file's write took 420-983 ms there, "SD writes finished before the
 * load" 467 ms, all of it black screen); the writer runs during the load, and the load's end (port_autorun_load_end,
 * still behind black) waits for what is left, so the race still starts with the state on the card. Only a freeze in
 * the load itself, before the write lands, would restart that race instead of the next. sSdWaitMs: the game's wait
 * for the bench's SD writes at this race's load, either way (the results' ld cells).
 */
static s32 sSdOverlapPending;
static u32 sSdTarget;
static u32 sSdWaitMs;

/*
 * P58 S2 (DKR_AUTORUN_PROBE_ONCE, default 1; 2026-11-23, proposals/3ds-sd-access-vs-kohjoh-pak.md): an append with a
 * header first read one byte of its file to see whether the header was needed, and on the SD card that read costs the
 * open (74-99 ms each in run 45's recorder, several per race and 8 on one menu frame). The writer now remembers the
 * files it has seen with something in them, or written something to, and probes each only once per launch of a run
 * (init forgets them: sIoKnownEpoch). A replace job writes the file whole, so after it the file is known when it is
 * not empty. 0 = probe every time (the old way).
 */
#define IO_KNOWN 32
static u32 sIoKnown[IO_KNOWN]; // The writer's: hashes of the paths known to hold something
static s32 sIoKnownCount, sIoKnownSeen;
static volatile s32 sIoKnownEpoch; // Moved on by init: the writer forgets what it knew
static s32 sIoProbeOnce = 1;

static u32 io_path_hash(const char *path) {
    u32 hash = 2166136261u;
    for (; *path; path++) {
        hash = (hash ^ (u8) *path) * 16777619u;
    }
    return hash;
}

static s32 io_known(u32 hash) {
    s32 i;
    if (sIoKnownSeen != sIoKnownEpoch) {
        sIoKnownSeen = sIoKnownEpoch;
        sIoKnownCount = 0;
    }
    for (i = 0; i < sIoKnownCount; i++) {
        if (sIoKnown[i] == hash) {
            return TRUE;
        }
    }
    return FALSE;
}

static void io_set_known(u32 hash, s32 known) {
    s32 i;
    if (io_known(hash) == known) {
        return;
    }
    if (known) {
        if (sIoKnownCount < IO_KNOWN) {
            sIoKnown[sIoKnownCount++] = hash;
        }
        return;
    }
    for (i = 0; i < sIoKnownCount; i++) {
        if (sIoKnown[i] == hash) {
            sIoKnown[i] = sIoKnown[--sIoKnownCount];
            return;
        }
    }
}

static void io_thread(UNUSED void *arg) {
    for (;;) {
        IoJob *job;
        unsigned long long start;
        u32 hash;
        plat_sem_wait(sIoWake);
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        job = &sIoJobs[sIoDone % IO_JOBS];
        start = plat_time_ns();
        hash = io_path_hash(job->path);
        if (job->append) {
            if (job->header != NULL && !(sIoProbeOnce && io_known(hash))) {
                char probe[1];
                if (plat_load_file_start(job->path, probe, sizeof(probe)) <= 0) { // Missing, or emptied for a new run
                    plat_append_file(job->path, job->header, strlen(job->header));
                }
            }
            plat_append_file(job->path, job->text, strlen(job->text));
            io_set_known(hash, TRUE);
        } else if (job->small) {
            // DKR_STATE_IN_PLACE: the state file written over in place (run 108: 774-970 ms the safe way)
            plat_save_small_file(job->path, job->text, strlen(job->text));
            io_set_known(hash, job->text[0] != '\0');
        } else {
            plat_save_file(job->path, job->text, strlen(job->text));
            io_set_known(hash, job->text[0] != '\0');
        }
        rec_event("autorun SD job %s: queued at %llu, ran %llu..%llu", job->path, job->queuedNs / 1000000ULL,
                  start / 1000000ULL, plat_time_ns() / 1000000ULL);
        if (plat_time_ns() - start > 50000000ULL) {
            port_log("autorun: writing %s took %d ms", job->path, (int) ((plat_time_ns() - start) / 1000000ULL));
        }
        plat_free(job->text);
        plat_free(job->header);
        __atomic_thread_fence(__ATOMIC_RELEASE);
        sIoDone++;
    }
}

/* Hands the held jobs to the writer, in order. */
static void io_release(void) {
    while (sIoHeld > 0) {
        sIoHeld--;
        __atomic_thread_fence(__ATOMIC_RELEASE);
        sIoQueued++;
        plat_sem_post(sIoWake);
    }
}

/* Whether a job queued now is held (the load and the first QUIET_SECONDS of the race). */
static s32 io_quiet(void) {
    return sQuiet && (sPhase == PHASE_LOADING ||
                      ((sPhase == PHASE_COUNTDOWN || sPhase == PHASE_RACING) && plat_time_ns() < sQuietUntilNs));
}

/* Waits until the writer has written everything queued (and held). */
static void io_flush(void) {
    io_release();
    while (sIoDone != sIoQueued) {
        plat_sleep_ns(1000000);
    }
}

/* Hands a file write to the writer thread (text is copied). */
static void io_queue_job(const char *name, const char *text, const char *header, s32 append, s32 small) {
    IoJob *job;
    char *copy, *headerCopy = NULL;
    u32 length = strlen(text);
    if (sIoWake == NULL) {
        sIoWake = plat_sem_create(0);
        // Below every game thread, on the game's core, which is idle most of each frame.
        plat_thread_create(io_thread, NULL, 2, PLAT_THREAD_GAME, "autorun files");
    }
    if (sIoQueued + sIoHeld - sIoDone >= IO_JOBS) {
        io_release(); // Full of held jobs: they go now rather than wait for ever
    }
    while (sIoQueued - sIoDone >= IO_JOBS) {
        plat_sleep_ns(1000000);
    }
    copy = plat_malloc(length + 1);
    if (copy == NULL) {
        return;
    }
    bcopy(text, copy, length + 1);
    if (header != NULL) {
        headerCopy = plat_malloc(strlen(header) + 1);
        if (headerCopy != NULL) {
            bcopy(header, headerCopy, strlen(header) + 1);
        }
    }
    job = &sIoJobs[(sIoQueued + sIoHeld) % IO_JOBS];
    make_path(job->path, sizeof(job->path), name);
    job->text = copy;
    job->header = headerCopy;
    job->append = append;
    job->small = small && !append;
    job->queuedNs = plat_time_ns();
    if (io_quiet()) {
        sIoHeld++;
        return;
    }
    io_release();
    __atomic_thread_fence(__ATOMIC_RELEASE);
    sIoQueued++;
    plat_sem_post(sIoWake);
}

static void io_queue(const char *name, const char *text, const char *header, s32 append) {
    io_queue_job(name, text, header, append, FALSE);
}

/* Appends text to a file in the data directory, first writing header (if not NULL) when the file is new. */
static void append_file(const char *name, const char *text, const char *header) {
    io_queue(name, text, header, TRUE);
}

static void hash_text(const char *text) {
    if (text == NULL) {
        text = "-";
    }
    for (; *text; text++) {
        sConfigHash = sConfigHash * 31 + (u8) *text;
    }
    sConfigHash = sConfigHash * 31 + ';';
}

/* Parses "all" or a comma separated list into ids. Returns the count, or -1 for "all" / not set. */
static s32 parse_list(const char *list, s8 *ids, s32 maxIds) {
    s32 count = 0;
    if (list == NULL || list[0] == 'a') {
        return -1;
    }
    while (*list && count < maxIds) {
        ids[count++] = port_atoi(list);
        while (*list && *list != ',') {
            list++;
        }
        if (*list == ',') {
            list++;
        }
    }
    return count;
}

/* The configs a short run races on each track: the list in the environment variable (when set), else every one of the
 * mode's configs in order. Never more than MAX_CONFIGS (review A; configs holds MAX_CONFIGS). Returns the count. */
static s32 short_configs(const char *list, s8 *configs) {
    s32 numBenchConfigs = config_count(), numConfigs;
    if (numBenchConfigs > MAX_CONFIGS) { // (the compile-time checks above keep this from happening)
        numBenchConfigs = MAX_CONFIGS;
    }
    numConfigs = parse_list(list, configs, numBenchConfigs);
    if (numConfigs < 0) {
        for (numConfigs = 0; numConfigs < numBenchConfigs; numConfigs++) {
            configs[numConfigs] = numConfigs;
        }
    }
    return numConfigs;
}

/*
 * The short runs: each track a number of times with one character. The benchmark races each track once with each of
 * its render settings; the quick test and the boss fights leave the settings as they are.
 */
static void build_short_list(void) {
    static const s8 sBenchTracks[] = { 29, 10, 31 };        // Jungle Falls, Crescent Island, Haunted Woods
    // The New 3DS switch bench: the tracks where 800 pixels and 4x anti-aliasing fall below 60 most (#289, #291).
    // Haunted Woods and Crescent Island for the head flicker, Jungle Falls for its tunnel with the native track (NR4).
    // Whale Bay added for the native track's bench (T1, 2026-11-14).
    static const s8 sSwitchTracksNew3ds[] = { ASSET_LEVEL_HAUNTEDWOODS, ASSET_LEVEL_CRESCENTISLAND,
                                              ASSET_LEVEL_JUNGLEFALLS, 8 };
    // Whale Bay, Windmill Plains, EverFrost Peak (#326's worst); Jungle Falls for its tunnel (T1, 2026-11-14).
    static const s8 sSwitchTracksOld3ds[] = { 8, 20, 13, 29 };
    static const s8 sQuickTracks[] = { 31, 29, 10, 8, 13 }; // Haunted Woods, Jungle Falls, Crescent Island,
                                                            // Whale Bay, EverFrost Peak
    static const s8 sBossTracks[] = {
        ASSET_LEVEL_TRICKYTOPS1, ASSET_LEVEL_BLUEY1, ASSET_LEVEL_BUBBLER1, ASSET_LEVEL_SMOKEY1, ASSET_LEVEL_WIZPIG1,
        ASSET_LEVEL_TRICKYTOPS2, ASSET_LEVEL_BLUEY2, ASSET_LEVEL_BUBBLER2, ASSET_LEVEL_SMOKEY2, ASSET_LEVEL_WIZPIG2,
    };
    s32 quick = sMode == MODE_QUICK, boss = sMode == MODE_BOSS;
    s32 newSwitch = sMode == MODE_SWITCH && !plat_old_3ds();
    s32 oldSwitch = sMode == MODE_SWITCH && plat_old_3ds();
    s32 batch = sMode == MODE_SWITCH && BENCH_BATCH;
    const s8 *defaultTracks = boss        ? sBossTracks
                              : quick     ? sQuickTracks
                              : batch     ? batch_tracks(sBatch)
                              : newSwitch ? sSwitchTracksNew3ds
                              : oldSwitch ? sSwitchTracksOld3ds
                                          : sBenchTracks;
    s32 numDefault = boss        ? (s32) ARRAY_COUNT(sBossTracks)
                     : quick     ? (s32) ARRAY_COUNT(sQuickTracks)
                     : batch     ? batch_track_count(sBatch)
                     : newSwitch ? (s32) ARRAY_COUNT(sSwitchTracksNew3ds)
                     : oldSwitch ? (s32) ARRAY_COUNT(sSwitchTracksOld3ds)
                                 : (s32) ARRAY_COUNT(sBenchTracks);
    const char *prefix = boss                    ? "DKR_AUTORUN_BOSS"
                         : quick                 ? "DKR_AUTORUN_QUICK"
                         : sMode == MODE_SWITCH ? "DKR_AUTORUN_SWITCH"
                                                 : "DKR_AUTORUN_BENCH";
    char name[48];
    s8 tracks[MAX_TRACKS], character[1], configs[MAX_CONFIGS];
    s32 numTracks, numLevels, numWorlds, t, pass, passes, numConfigs;

    plat_snprintf(name, sizeof(name), "%s_TRACKS", prefix);
    numTracks = parse_list(plat_getenv(name), tracks, MAX_TRACKS);
    if (numTracks < 0) {
        for (numTracks = 0; numTracks < numDefault; numTracks++) {
            tracks[numTracks] = defaultTracks[numTracks];
        }
    }
    plat_snprintf(name, sizeof(name), "%s_CHARACTER", prefix);
    if (parse_list(plat_getenv(name), character, 1) != 1 || character[0] < 0 ||
        character[0] >= NUMBER_OF_CHARACTERS) {
        character[0] = 1; // Bumper
    }
    plat_snprintf(name, sizeof(name), "%s_CONFIGS", prefix);
    numConfigs = short_configs(plat_getenv(name), configs);
    passes = numConfigs;
    if (quick || boss) {
        plat_snprintf(name, sizeof(name), "%s_PASSES", prefix);
        passes = plat_getenv(name) ? port_atoi(plat_getenv(name)) : boss ? BOSS_PASSES : QUICK_PASSES;
    }
    level_count(&numLevels, &numWorlds);
    sNumRaces = 0;
    for (t = 0; t < numTracks; t++) {
        if (tracks[t] < 0 || tracks[t] >= numLevels) {
            continue;
        }
        for (pass = 0; pass < passes && sNumRaces < MAX_RACES; pass++) {
            if (batch && batch_skips(t, configs[pass])) {
                continue;
            }
            sRaces[sNumRaces].track = tracks[t];
            sRaces[sNumRaces].character = character[0];
            sRaces[sNumRaces].vehicle = leveltable_vehicle_default(tracks[t]);
            sRaces[sNumRaces].config = (quick || boss) ? -1 : configs[pass];
            sRaces[sNumRaces].kind = STOP_RACE;
            sRaces[sNumRaces].laps = sMode == MODE_SWITCH ? switch_race_laps(configs[pass]) : 0;
            if (batch && sBatch == BATCH_RACE_START) {
                // Bench 28: bug-check races, one lap; the hub is entered as story mode does (hub_entry_frame).
                sRaces[sNumRaces].laps = 1;
                if (tracks[t] == ASSET_LEVEL_CENTRALAREAHUB) {
                    sRaces[sNumRaces].kind = STOP_HUB;
                    sRaces[sNumRaces].vehicle = VEHICLE_CAR;
                }
            }
            sNumRaces++;
        }
    }
    if (batch && sBatch == BATCH_RACE_START) {
        // 2026-12-17 (#742): the fixed ST row's first race goes first, so it loads cold after the title as a lean run's
        // first race does (the build 14 failure was in that load).
        s32 i;
        for (i = 1; i < sNumRaces; i++) {
            s32 config = sRaces[i].config;
            if (config >= 1 && config < SWITCH_CONFIGS && sSwitches[config - 1].name[0] == 'S' &&
                sSwitches[config - 1].name[1] == 'T' && sSwitches[config - 1].name[2] == ' ') {
                Race first = sRaces[i];
                for (; i > 0; i--) {
                    sRaces[i] = sRaces[i - 1];
                }
                sRaces[0] = first;
                break;
            }
        }
    }
}

/* Adds a stop to the whole game run, if DKR_AUTORUN_WHOLE_PARTS and _LEVELS let it. */
static void add_stop(s32 kind, s32 level, s32 character, s32 vehicle, s32 laps) {
    const char *parts = plat_getenv("DKR_AUTORUN_WHOLE_PARTS");
    s8 levels[MAX_TRACKS];
    s32 numLevels = parse_list(plat_getenv("DKR_AUTORUN_WHOLE_LEVELS"), levels, MAX_TRACKS), i;
    if (sNumRaces >= MAX_RACES || (parts != NULL && strchr(parts, sPartLetters[kind]) == NULL)) {
        return;
    }
    for (i = 0; i < numLevels && levels[i] != level; i++) {}
    if (numLevels >= 0 && i == numLevels) {
        return;
    }
    sRaces[sNumRaces].track = level;
    sRaces[sNumRaces].character = character;
    sRaces[sNumRaces].vehicle = vehicle;
    sRaces[sNumRaces].config = -1;
    sRaces[sNumRaces].kind = kind;
    sRaces[sNumRaces].laps = laps;
    sNumRaces++;
}

/*
 * The whole game run: the menus, every race track with every vehicle it allows, the races again with their silver
 * coins (adventure), the battle arenas, the boss fights and the hub tours. The characters take turns (not Drumstick or
 * T.T., who need unlocking), so each is raced and drawn somewhere. The short variant keeps every part but plays less of
 * each: one lap of each track with its usual vehicle, two silver coin races, one boss and one hub.
 */
static void build_whole_list(void) {
    static const s8 sBosses[] = {
        ASSET_LEVEL_TRICKYTOPS1, ASSET_LEVEL_BLUEY1, ASSET_LEVEL_BUBBLER1, ASSET_LEVEL_SMOKEY1, ASSET_LEVEL_WIZPIG1,
        ASSET_LEVEL_TRICKYTOPS2, ASSET_LEVEL_BLUEY2, ASSET_LEVEL_BUBBLER2, ASSET_LEVEL_SMOKEY2, ASSET_LEVEL_WIZPIG2,
    };
    static const s8 sArenas[] = { ASSET_LEVEL_FIREMOUNTAIN, ASSET_LEVEL_ICICLEPYRAMID, ASSET_LEVEL_DARKWATERBEACH,
                                  ASSET_LEVEL_SMOKEYCASTLE };
    static const s8 sHubs[] = { ASSET_LEVEL_CENTRALAREAHUB,       ASSET_LEVEL_DINODOMAINHUB,
                                ASSET_LEVEL_SHERBETISLANDHUB,     ASSET_LEVEL_SNOWFLAKEMOUNTAINHUB,
                                ASSET_LEVEL_DRAGONFORESTHUB,      ASSET_LEVEL_FUTUREFUNLANDHUB };
    static const s8 sCast[] = { 1, 0, 2, 3, 4, 5, 7, 9 }; // Bumper first, then the rest without Drumstick and T.T.
    s8 *ids = (s8 *) get_misc_asset(ASSET_MISC_MAIN_TRACKS_IDS);
    s32 numTracks, t, i, v, usable, turn = 0;

    for (numTracks = 0; ids[numTracks] != -1 && numTracks < MAX_TRACKS; numTracks++) {}
    sNumRaces = 0;
    add_stop(STOP_MENUS, ASSET_LEVEL_FRONTEND, 1, 0, 0);
    for (t = 0; t < numTracks; t++) {
        usable = leveltable_vehicle_usable(ids[t]);
        for (i = 0; i < 3; i++) {
            v = (i == 0) ? leveltable_vehicle_default(ids[t]) : i - (i <= leveltable_vehicle_default(ids[t]));
            if (i > 0 && (sShort || !(usable & (1 << v)))) {
                continue;
            }
            add_stop(STOP_RACE, ids[t], sCast[turn++ % ARRAY_COUNT(sCast)], v, sShort ? 1 : 0);
        }
    }
    // The four worlds' tracks have silver coins (Future Fun Land's are last in the list).
    for (t = 0; t < numTracks && t < 16; t += sShort ? 9 : 1) {
        add_stop(STOP_COINS, ids[t], sCast[turn++ % ARRAY_COUNT(sCast)], leveltable_vehicle_default(ids[t]), 0);
    }
    for (t = 0; t < (s32) ARRAY_COUNT(sArenas); t++) {
        add_stop(STOP_ARENA, sArenas[t], sCast[turn++ % ARRAY_COUNT(sCast)], leveltable_vehicle_default(sArenas[t]), 0);
    }
    for (t = 0; t < (sShort ? 1 : (s32) ARRAY_COUNT(sBosses)); t++) {
        add_stop(STOP_BOSS, sBosses[t], 1, leveltable_vehicle_default(sBosses[t]), 0); // Bumper, as the boss test
    }
    for (t = 0; t < (sShort ? 1 : (s32) ARRAY_COUNT(sHubs)); t++) {
        add_stop(STOP_HUB, sHubs[t], sCast[turn++ % ARRAY_COUNT(sCast)], VEHICLE_CAR, 0);
    }
}

static void build_race_list(void) {
    s8 tracks[MAX_TRACKS], characters[NUMBER_OF_CHARACTERS];
    s32 numTracks, numCharacters, c, t, v, usable, i;
    s32 numLevels, numWorlds;
    s32 allVehicles = plat_getenv("DKR_AUTORUN_VEHICLES") != NULL && plat_getenv("DKR_AUTORUN_VEHICLES")[0] == 'a';

    if (sMode == MODE_WHOLE) {
        build_whole_list();
        return;
    }
    if (sMode != MODE_FULL) {
        build_short_list();
        return;
    }
    numTracks = parse_list(plat_getenv("DKR_AUTORUN_TRACKS"), tracks, MAX_TRACKS);
    if (numTracks < 0) {
        // The tracks menu's own list (every world's four tracks, Future Fun Land included).
        s8 *ids = (s8 *) get_misc_asset(ASSET_MISC_MAIN_TRACKS_IDS);
        for (numTracks = 0; ids[numTracks] != -1 && numTracks < MAX_TRACKS; numTracks++) {
            tracks[numTracks] = ids[numTracks];
        }
    }
    numCharacters = parse_list(plat_getenv("DKR_AUTORUN_CHARACTERS"), characters, NUMBER_OF_CHARACTERS);
    if (numCharacters < 0) {
        for (numCharacters = 0; numCharacters < NUMBER_OF_CHARACTERS; numCharacters++) {
            characters[numCharacters] = numCharacters;
        }
    }
    level_count(&numLevels, &numWorlds);
    sNumRaces = 0;
    for (c = 0; c < numCharacters; c++) {
        if (characters[c] < 0 || characters[c] >= NUMBER_OF_CHARACTERS) {
            continue;
        }
        for (t = 0; t < numTracks; t++) {
            if (tracks[t] < 0 || tracks[t] >= numLevels) {
                continue;
            }
            usable = leveltable_vehicle_usable(tracks[t]);
            for (i = 0; i < 3; i++) {
                // The usual vehicle first, then the others the track allows.
                v = (i == 0) ? leveltable_vehicle_default(tracks[t]) : i - (i <= leveltable_vehicle_default(tracks[t]));
                if (i > 0 && (!allVehicles || !(usable & (1 << v)))) {
                    continue;
                }
                if (sNumRaces < MAX_RACES) {
                    sRaces[sNumRaces].track = tracks[t];
                    sRaces[sNumRaces].character = characters[c];
                    sRaces[sNumRaces].vehicle = v;
                    sRaces[sNumRaces].config = -1;
                    sRaces[sNumRaces].kind = STOP_RACE;
                    sRaces[sNumRaces].laps = 0;
                    sNumRaces++;
                }
            }
        }
    }
}

/* running: the race under way (-1: none). recorded: its result is already in the results file. */
static void save_state_recorded(s32 running, s32 recorded) {
    char text[200];
    plat_snprintf(text, sizeof(text),
                  "active=%d\nconfig=%08x\nrun=%d\nnext=%d\nrunning=%d\nrecorded=%d\nfinished=%d\nproblems=%d\n"
                  "short=%d\nreported=%d\nlean=%d\nbatch=%d\nladder=%d\n",
                  (int) (sEnabled > 0), (unsigned int) sConfigHash, (int) sRun, (int) sNext, (int) running,
                  (int) recorded, (int) sFinished, (int) sProblems, (int) sShort, (int) sReportedAt, (int) sLeanRun,
                  (int) sBatch, (int) sLadderLocked);
    // DKR_STATE_IN_PLACE: written over in place (file_in_place.h)
    io_queue_job(state_file(), text, NULL, FALSE, plat_switch("DKR_STATE_IN_PLACE", 1) != 0);
}

static void save_state(s32 running) {
    save_state_recorded(running, FALSE);
}

static s32 state_value(const char *text, const char *key, s32 fallback) {
    s32 keyLength = strlen(key);
    const char *line = text;
    while (line != NULL && *line) {
        s32 i;
        for (i = 0; i < keyLength && line[i] == key[i]; i++) {}
        if (i == keyLength && line[keyLength] == '=') {
            line += keyLength + 1;
            if (str_equal(key, "config")) {
                u32 v = 0;
                for (; (*line >= '0' && *line <= '9') || (*line >= 'a' && *line <= 'f'); line++) {
                    v = v * 16 + ((*line <= '9') ? *line - '0' : *line - 'a' + 10);
                }
                return (s32) v;
            }
            return port_atoi(line);
        }
        line = strchr(line, '\n');
        if (line != NULL) {
            line++;
        }
    }
    return fallback;
}

static const char *track_name(s32 track) {
    const char *name = level_name(track);
    return (name != NULL) ? name : "?";
}

/* The stop's name for the results: the level's, or what is done there. */
static const char *stop_name(const Race *race) {
    static char text[2][48];
    static s32 which;
    if (race->kind == STOP_MENUS) {
        return "Menus";
    }
    if (race->kind == STOP_HUB || race->kind == STOP_COINS) {
        which ^= 1;
        plat_snprintf(text[which], sizeof(text[which]), "%s %s", track_name(race->track),
                      race->kind == STOP_HUB ? (sMode == MODE_SWITCH ? "entry" : "tour") : "coins");
        return text[which];
    }
    return track_name(race->track);
}

static void record_problem(const char *what) {
    char text[256];
    Race *race = &sRaces[sNext];
    plat_snprintf(text, sizeof(text), "run %d race %d/%d: %s, %s, %s: %s\n", (int) sRun, (int) sNext + 1,
                  (int) sNumRaces, stop_name(race), sCharacterNames[(s32) race->character],
                  sVehicleNames[(s32) race->vehicle], what);
    append_file(PROBLEMS_FILE, text, NULL);
    port_log("autorun: %s", text);
}

static double ms(const ProfStats *s, s32 stage, u32 frames) {
    return frames ? s->stageNs[stage] / 1e6 / frames : 0.0;
}

static s32 pct(u32 part, u32 whole) {
    return whole ? (s32) (((unsigned long long) part * 100 + whole / 2) / whole) : 0;
}

/* The race's share of adaptive anti-aliasing frames drawn at the low resolution; -1 if it wasn't in use. */
static s32 aa_low_pct(s32 none) {
    u32 frames = gPlatCounters[PLAT_COUNTER_AA_FRAMES] - sAaFramesStart;
    u32 low = gPlatCounters[PLAT_COUNTER_AA_LOW_FRAMES] - sAaLowStart;
    if (none || frames == 0) {
        return -1;
    }
    return (s32) (low * 100ull / frames);
}

static const char *aa_label(void) {
    s32 aa = plat_antialias();
    return aa == PLAT_AA_4X ? "4x" : aa == PLAT_AA_2X ? "2x" : "off";
}

/* The graphics settings the frames are drawn with now, for the results (e.g. "aa4x/60fps/ahead2"; an Old 3DS
 * renderer on the system core adds its share, e.g. "/sys50"). */
static const char *graphics_setup(void) {
    static char text[48];
    s32 share = plat_renderer_syscore_share();
    plat_snprintf(text, sizeof(text), "aa%s/%dfps/ahead%d", aa_label(), 60 / plat_frame_retraces(),
                  plat_render_ahead());
    if (share > 0) {
        s32 len = (s32) strlen(text);
        plat_snprintf(text + len, sizeof(text) - len, "/sys%d", (int) share);
    }
    if (gfx_split_active()) {
        s32 len = (s32) strlen(text);
        plat_snprintf(text + len, sizeof(text) - len, "/split");
    }
    if (plat_switch("DKR_PROF_LEAN", 0)) {
        s32 len = (s32) strlen(text);
        plat_snprintf(text + len, sizeof(text) - len, "/lean"); // v34: profiled lean (port_profile.c)
    }
    if (plat_wide800_active()) {
        // At 800 pixels across, 4x and 2x both draw twice the height (aa_label says 2x for either).
        s32 len = (s32) strlen(text);
        plat_snprintf(text + len, sizeof(text) - len, "/800px");
    }
    return text;
}

/*
 * The flight recorder's hitches (plat/recorder.h) since the race before ended, so the results screen, the menus and the
 * load before this race count too, each with what took the time and what happened then: written to HITCH_FILE, and
 * counted by cause for the run's issue, which also lists the run's worst.
 */
#define WORST_HITCHES 8
static unsigned int sHitchSince;
static unsigned int sRunHitches, sRunCauses[REC_CAUSE_COUNT];
static struct {
    unsigned int periodUs;
    char text[200];
} sWorstHitches[WORST_HITCHES];
static s32 sWorstHitchCount;

static void reset_hitches(void) {
    sHitchSince = rec_frame_now();
    {
        char none[8];
        rec_slow_take(none, sizeof(none)); // Forgets the slow frames before the run.
    }
    sRunHitches = 0;
    bzero(sRunCauses, sizeof(sRunCauses));
    sWorstHitchCount = 0;
}

static void record_hitches(const char *outcome) {
    static char text[6 * 1024];
    const RecState *rec = rec_state();
    Race *race = &sRaces[sNext];
    unsigned int counts[REC_CAUSE_COUNT], found, n;
    s32 length, c, i;

    bzero(counts, sizeof(counts));
    length = plat_snprintf(text, sizeof(text), "\n## run %d race %d/%d: %s, %s, %s, %s", (int) sRun, (int) sNext + 1,
                           (int) sNumRaces, stop_name(race), sCharacterNames[(s32) race->character],
                           sVehicleNames[(s32) race->vehicle], graphics_setup());
    if (is_bench()) {
        length += plat_snprintf(text + length, sizeof(text) - length, ", config %d", (int) race->config);
    }
    length += plat_snprintf(text + length, sizeof(text) - length, ": %s\n\n", outcome);
    // At most 4 KB of them a race (about 15 lines), so 200 races stay within the issue's attachment budget.
    found = rec_hitches_since(sHitchSince, text + length, 4096, counts);
    length = strlen(text);
    length += plat_snprintf(text + length, sizeof(text) - length, "%u hitches since the race before ended:", found);
    for (c = 0; c < REC_CAUSE_COUNT; c++) {
        length += plat_snprintf(text + length, sizeof(text) - length, "%s %s %u", c > 0 ? "," : "",
                                rec_cause_name(c), counts[c]);
        sRunCauses[c] += counts[c];
    }
    length += plat_snprintf(text + length, sizeof(text) - length, "\n");
    // v35: then the race's slowest frames short of a hitch (what its worst_frame_ms was), with what took the time.
    if (length < (s32) sizeof(text)) {
        rec_slow_take(text + length, sizeof(text) - length);
    }
    sRunHitches += found;
    append_file(HITCH_FILE, text, "# Hitches in each race of the test runs: frames half as long again as usual, with what "
                                  "took the time and what happened then (port/src/plat/recorder.c).\n");

    // The run's worst, longest first.
    for (n = rec->hitchCount > REC_HITCHES ? rec->hitchCount - REC_HITCHES : 0; n < rec->hitchCount; n++) {
        const RecHitch *h = &rec->hitches[n % REC_HITCHES];
        if (h->frame < sHitchSince) {
            continue;
        }
        for (i = sWorstHitchCount; i > 0 && sWorstHitches[i - 1].periodUs < h->periodUs; i--) {
            if (i < WORST_HITCHES) {
                sWorstHitches[i] = sWorstHitches[i - 1];
            }
        }
        if (i < WORST_HITCHES) {
            sWorstHitches[i].periodUs = h->periodUs;
            plat_snprintf(sWorstHitches[i].text, sizeof(sWorstHitches[i].text), "race %d (%s): %.150s", (int) sNext + 1,
                          stop_name(race), h->text);
            if (sWorstHitchCount < WORST_HITCHES) {
                sWorstHitchCount++;
            }
        }
    }
    sHitchSince = rec_frame_now();
}

/*
 * Each race's draw mix and object mix (profile.h): one row per kind drawn, per object kind that cost anything, and one
 * for the scene, into DRAWMIX_FILE; and the run's totals for its issue. The window restarts as each race starts.
 */
#define DRAWMIX_TOP_OBJECTS 12
static ProfDrawMix sRunMix;
static ProfSceneCounts sRunScene;
static ProfObjMix sRunObj;

static void reset_draw_mix(void) {
    bzero(&sRunMix, sizeof(sRunMix));
    bzero(&sRunScene, sizeof(sRunScene));
    bzero(&sRunObj, sizeof(sRunObj));
}

static void record_draw_mix(const char *outcome) {
    static char text[8 * 1024];
    static ProfDrawMix mix;
    static ProfSceneCounts scene;
    const ProfObjMix *obj = prof_object_mix_window();
    Race *race = &sRaces[sNext];
    char prefix[160];
    double frames, timed, gameTimed, audited, objFrames, objTimed, objRenderTimed;
    unsigned long long sound = 0;
    u8 picked[PROF_OBJ_BUCKETS];
    s32 length = 0, k, n;

    prof_draw_mix_window(&mix, &scene, FALSE);
    if (mix.frames == 0) {
        return;
    }
    frames = (double) mix.frames;
    timed = mix.timedFrames ? (double) mix.timedFrames : 1.0;
    gameTimed = mix.gameTimedFrames ? (double) mix.gameTimedFrames : 1.0;
    audited = mix.auditedFrames ? (double) mix.auditedFrames : 1.0;
    plat_snprintf(prefix, sizeof(prefix), "%d,%d,%s,%s,%s,%s,%d,%s", (int) sRun, (int) sNext + 1,
                  stop_name(race), sCharacterNames[(s32) race->character], sVehicleNames[(s32) race->vehicle],
                  graphics_setup(), is_bench() ? (int) race->config : -1, outcome);
    for (k = 0; k < PORT_DRAW_KINDS; k++) {
        const ProfKindStats *st = &mix.kinds[k];
        double a = st->audited ? (double) st->audited : 1.0;
        double rdpMs = st->renderNs / 1e6 / timed, tris = st->tris / frames;
        if (st->draws == 0) {
            continue;
        }
        sound += st->soundNs;
        // P72 B: rdp_ms has the sound callbacks taken out (rdp_sound_ms, DKR_RDP_NO_SOUND); rdp_us_per_tri is the
        // verdict for racer work (proposals/3ds-racer-rdp-cost-p72.md section 5)
        length += plat_snprintf(text + length, sizeof(text) - length,
                                "%s,kind,%s,%.1f,%.1f,%.1f,%.3f,%.3f,,,,%.1f,%.1f,%.1f,%.3f,,,,,,,%.2f,%.3f\n", prefix,
                                prof_kind_name(k), tris, st->draws / frames, st->verts / frames, rdpMs,
                                st->buildNs / 1e6 / gameTimed, st->offscreen * 100.0 / a, st->backface * 100.0 / a,
                                st->tiny * 100.0 / a, st->areaPx / audited / (400.0 * 240.0),
                                tris > 0.0 ? rdpMs * 1000.0 / tris : 0.0, st->soundNs / 1e6 / timed);
    }
    if (scene.frames > 0) {
        length += plat_snprintf(text + length, sizeof(text) - length,
                                "%s,scene,level,,,,,,,,,,,,,%.1f,%.1f,%.1f,%.1f,%.1f,%.3f,,%.3f\n", prefix,
                                (double) scene.segments / scene.frames, (double) scene.segmentsAllowed / scene.frames,
                                (double) scene.segmentsDrawn / scene.frames, (double) scene.objects / scene.frames,
                                (double) scene.objectsDrawn / scene.frames, mix.walkNs / 1e6 / gameTimed,
                                sound / 1e6 / timed); // P72 B: the sound inside the walk, all kinds
    }
    objFrames = obj->frames ? (double) obj->frames : 1.0;
    objTimed = obj->timedFrames ? (double) obj->timedFrames : 1.0;
    objRenderTimed = obj->renderTimedFrames ? (double) obj->renderTimedFrames : 1.0;
    for (k = 0; k < PROF_OBJ_BUCKETS; k++) {
        const ProfObjStats *o = &obj->objs[k];
        picked[k] = o->updates == 0 && o->drawn == 0 && o->tris == 0;
    }
    // The costliest object kinds (game logic + building + renderer), the rest of the race's in the run's totals.
    for (n = 0; n < DRAWMIX_TOP_OBJECTS && length < (s32) sizeof(text) - 256; n++) {
        s32 best = -1;
        double bestCost = -1.0;
        for (k = 0; k < PROF_OBJ_BUCKETS; k++) {
            const ProfObjStats *o = &obj->objs[k];
            double cost = (o->logicNs + o->buildNs) / objTimed + o->renderNs / objRenderTimed + o->tris * 1e-3;
            if (!picked[k] && cost > bestCost) {
                best = k;
                bestCost = cost;
            }
        }
        if (best < 0) {
            break;
        }
        picked[best] = TRUE;
        {
            const ProfObjStats *o = &obj->objs[best];
            length += plat_snprintf(text + length, sizeof(text) - length,
                                    "%s,object,%s,%.1f,,,%.3f,%.3f,%.3f,%.1f,%.1f,,,,,,,,,,\n", prefix,
                                    prof_object_name(best), o->tris / objFrames, o->renderNs / 1e6 / objRenderTimed,
                                    o->buildNs / 1e6 / objTimed, o->logicNs / 1e6 / objTimed, o->updates / objFrames,
                                    o->drawn / objFrames);
        }
    }
    append_file(DRAWMIX_FILE, text,
                "run,race,track,character,vehicle,graphics,config,outcome,what,name,tris,draws,verts,rdp_ms,build_ms,"
                "logic_ms,updated,drawn,off_pct,back_pct,tiny_pct,overdraw,segments,segments_allowed,segments_drawn,"
                "objects,objects_drawn,walk_ms,rdp_us_per_tri,rdp_sound_ms\n");

    // The run's totals.
    for (k = 0; k < PROF_KINDS; k++) {
        ProfKindStats *t = &sRunMix.kinds[k];
        const ProfKindStats *f = &mix.kinds[k];
        t->draws += f->draws;
        t->tris += f->tris;
        t->verts += f->verts;
        t->renderNs += f->renderNs;
        t->soundNs += f->soundNs;
        t->buildNs += f->buildNs;
        t->audited += f->audited;
        t->offscreen += f->offscreen;
        t->backface += f->backface;
        t->tiny += f->tiny;
        t->areaPx += f->areaPx;
    }
    sRunMix.frames += mix.frames;
    sRunMix.timedFrames += mix.timedFrames;
    sRunMix.gameTimedFrames += mix.gameTimedFrames;
    sRunMix.walkNs += mix.walkNs;
    sRunMix.auditedFrames += mix.auditedFrames;
    sRunScene.frames += scene.frames;
    sRunScene.segments += scene.segments;
    sRunScene.segmentsAllowed += scene.segmentsAllowed;
    sRunScene.segmentsDrawn += scene.segmentsDrawn;
    sRunScene.objects += scene.objects;
    sRunScene.objectsDrawn += scene.objectsDrawn;
    for (k = 0; k < PROF_OBJ_BUCKETS; k++) {
        ProfObjStats *t = &sRunObj.objs[k];
        const ProfObjStats *f = &obj->objs[k];
        t->updates += f->updates;
        t->drawn += f->drawn;
        t->tris += f->tris;
        t->logicNs += f->logicNs;
        t->buildNs += f->buildNs;
        t->renderNs += f->renderNs;
    }
    sRunObj.frames += obj->frames;
    sRunObj.timedFrames += obj->timedFrames;
    sRunObj.renderTimedFrames += obj->renderTimedFrames;
}

/* The run's draw mix for its issue: per kind and the costliest object kinds, a frame. Returns the length written. */
static s32 draw_mix_summary(char *out, s32 size) {
    static char line[1024];
    s32 length;
    if (sRunMix.frames == 0) {
        return 0;
    }
    prof_format_draw_mix(&sRunMix, &sRunScene, line, sizeof(line));
    length = plat_snprintf(out, size,
                           "\n### Where the time goes\n\nThe races' frames on average (each race's are in `" DRAWMIX_FILE
                           "`). Per kind drawn: triangles/draws, renderer/game thread ms, wasted triangles "
                           "off screen/facing away/under a pixel, overdraw:\n\n%s\n\n",
                           line);
    if (length < size) {
        prof_format_object_mix(&sRunObj, 8, line, sizeof(line));
        length += plat_snprintf(out + length, size - length,
                                "Costliest object kinds (updated/drawn/triangles, logic/build/renderer ms):\n\n%s\n",
                                line);
    }
    return length;
}

/* The run's hitches for its issue: how many, by cause, and the worst. Returns the length written. */
static s32 hitch_summary(char *out, s32 size) {
    s32 length, c, i;
    length = plat_snprintf(out, size, "\n### Hitches\n\n%u since this launch's first race (all of them, race by race, "
                                      "are in `" HITCH_FILE "`):", sRunHitches);
    for (c = 0; c < REC_CAUSE_COUNT && length < size; c++) {
        length += plat_snprintf(out + length, size - length, "%s %s %u", c > 0 ? "," : "", rec_cause_name(c),
                                sRunCauses[c]);
    }
    if (length < size) {
        length += plat_snprintf(out + length, size - length, ".\n\n");
    }
    for (i = 0; i < sWorstHitchCount && length < size; i++) {
        length += plat_snprintf(out + length, size - length, "- **%u ms** %s\n", sWorstHitches[i].periodUs / 1000,
                                sWorstHitches[i].text);
    }
    return length < size ? length : size - 1;
}

/* Whether a stop ended as it should: a race finished, a battle arena played for its time, a hub toured. */
static s32 outcome_ok(const char *outcome) {
    // "held": Bench 31's hub entry ends by design after HUB_ENTRY_SECONDS (hub_entry_frame), not a problem (2026-12-16)
    return str_equal(outcome, "finished") || str_equal(outcome, "played") || str_equal(outcome, "toured") ||
           str_equal(outcome, "held");
}

/* The core that was the longest on most of a race's frames, for its ceiling. */
static const char *core_limit_name(const ProfCoreStats *c) {
    static const char *const sNames[PROF_CORE_COUNT] = { "game core", "renderer core", "GPU" };
    s32 i, best = 0;
    for (i = 1; i < PROF_CORE_COUNT; i++) {
        if (c->limitPct[i] > c->limitPct[best]) {
            best = i;
        }
    }
    return sNames[best];
}

/* Whether a switch bench row lifts the frame rate cap (the uncapped rows). */
static s32 config_uncapped(s32 config) {
    s32 k;
    if (sMode != MODE_SWITCH || config < 1 || config >= SWITCH_CONFIGS) {
        return FALSE;
    }
    for (k = 0; k < BENCH_SWITCH_VARS && sSwitches[config - 1].env[k] != NULL; k++) {
        if (str_equal(sSwitches[config - 1].env[k], "DKR_FPS_PIN")) {
            return TRUE;
        }
    }
    return FALSE;
}

/* The uncapped section of the switch bench's issue: the usual and uncapped rows' races of this launch, with what
 * each core took and where the game core's time went (the parts-timed row's breakdown in full). */
#define CORE_LINES 16
static char sCoreLines[CORE_LINES][256];
static char sCoreBreakdowns[CORE_LINES][1024]; // The parts-timed row's, else empty
static s32 sCoreLineCount;

/* Each race's core times and game core breakdown, into CORES_FILE (and, for the usual and uncapped rows, the issue). */
static void record_cores(const char *outcome, const ProfCoreStats *c, const ProfStats *stats) {
    static char breakdown[4096];
    static char text[4608];
    Race *race = &sRaces[sNext];
    s32 config = is_bench() ? race->config : -1;
    prof_core_breakdown(breakdown, sizeof(breakdown));
    plat_snprintf(text, sizeof(text),
                  "run %d race %d, %s, %s, %s: %u frames, %d fps cap; game core %.2f ms, renderer core %.2f ms, GPU "
                  "%.2f ms a frame (longest on %d%%/%d%%/%d%% of frames); ceiling %.1f fps, 1%% low %.1f, %d%% of "
                  "frames within 16.7 ms; %s\n",
                  (int) sRun, (int) sNext + 1, stop_name(race), outcome, config >= 0 ? config_name(config) : "-",
                  c->frames, 60 / plat_frame_retraces(), c->ms[PROF_CORE_GAME], c->ms[PROF_CORE_RENDER],
                  c->ms[PROF_CORE_GPU], c->limitPct[PROF_CORE_GAME], c->limitPct[PROF_CORE_RENDER],
                  c->limitPct[PROF_CORE_GPU], c->ceilingFps, c->ceilingLow1Fps, c->ceilingPct60, breakdown);
    append_file(CORES_FILE, text, NULL);
    if ((config == 0 || config_uncapped(config)) && sCoreLineCount < CORE_LINES) {
        s32 parts = config_uncapped(config) && sSwitches[config - 1].env[1] != NULL &&
                    str_equal(sSwitches[config - 1].env[1], "DKR_WALK_PARTS");
        sCoreBreakdowns[sCoreLineCount][0] = '\0';
        if (parts) {
            plat_snprintf(sCoreBreakdowns[sCoreLineCount], sizeof(sCoreBreakdowns[0]), "%s, ceiling %.1f fps): %s",
                          stop_name(race), c->ceilingFps, breakdown);
        }
        plat_snprintf(sCoreLines[sCoreLineCount++], sizeof(sCoreLines[0]),
                      "| %s | %s | %.1f | %.1f | %d%% | %.1f / %.1f / %.1f | %.1f | %.1f | %d%% | %s |\n",
                      stop_name(race), config_name(config),
                      stats->elapsedNs ? stats->gameFrames * 1e9 / stats->elapsedNs : 0.0,
                      stats->low1FrameUs ? 1e6 / stats->low1FrameUs : 0.0,
                      (int) pct(stats->pacedFrames[0], stats->gameFrames), c->ms[PROF_CORE_GAME],
                      c->ms[PROF_CORE_RENDER], c->ms[PROF_CORE_GPU], c->ceilingFps, c->ceilingLow1Fps,
                      c->ceilingPct60, core_limit_name(c));
    }
}

/* The issue's uncapped section (switch bench): its table, then the parts-timed races' breakdowns. */
static s32 core_summary(char *out, s32 size) {
    s32 length, i;
    if (sCoreLineCount == 0) {
        return 0;
    }
    length = plat_snprintf(out, size,
                           "\n### Uncapped (the 60 fps cap) against the usual cap\n\n"
                           "fps, 1%% low and at 60 are what the screen showed. Core ms: the game's core (logic, scene "
                           "and, on an Old 3DS, the walk) / the renderer's core (an Old 3DS's backend) / the GPU, a "
                           "frame. Ceiling: the frame rate the longest of the three allows each frame, with no cap and "
                           "no vsync; within 16.7 ms is its share of frames that would make 60. Every race's line is in `"
                           CORES_FILE "`.\n\n"
                           "| track | row | fps | 1%% low | at 60 | core ms game / renderer / GPU | ceiling fps | "
                           "ceiling 1%% low | within 16.7 ms | longest |\n|---|---|--:|--:|--:|--:|--:|--:|--:|---|\n");
    for (i = 0; i < sCoreLineCount && length < size; i++) {
        length += plat_snprintf(out + length, size - length, "%s", sCoreLines[i]);
    }
    for (i = 0; i < sCoreLineCount && length < size; i++) {
        if (sCoreBreakdowns[i][0] != '\0') {
            length += plat_snprintf(out + length, size - length, "\nWhere the time goes, parts timed (%s\n",
                                    sCoreBreakdowns[i]);
        }
    }
    return length < size ? length : size - 1;
}

/*
 * P56 (proposals/3ds-kohjoh-lessons-plan.md package B), a game frame each over the race (stats NULL: not measured):
 * ,pmu,<game core Mcycles>,<its fetch stall %>,<its PMN1 thousands>,<renderer core the same three>,<PMN1 kind>
 * (DKR_PMU, profile.h ProfCpuStats; the renderer's "-" when it shares the game's core, kind icache or dcache);
 * P60 A1: kind datastall (DKR_PMU=3: the stall % column is the data hazard stall, PMN1 the instructions executed, in
 * thousands) or lsufull (DKR_PMU=4: the load/store unit full stall, PMN1 the data cache write misses);
 * P64: kind dtlb (DKR_PMU=5) or itlb (6): the stall % column holds the data / instruction micro TLB misses a frame in
 * thousands (events, not a share of cycles) and PMN1 the main TLB misses a frame in thousands;
 * ,shown,<pictures replaced before they reached the screen in the race>,<longest gap between two shown, ms>;
 * ,sndcb,<the DSP frame callback, ms a game frame>; ,clk,<plat_time_ns calls a game frame>. "-" where not measured.
 * Then (2026-11-20, DKR_WALK_VERTS coverage) ,wv,<draws the walk made>,<draws it left to the backend>,<left out for
 * room>, each a walked frame over the race ("-" when the walk made no frames: the switch off, or not a 3DS).
 */
static const char *const sPmuKindNames[7] = { "-", "icache", "dcache", "datastall", "lsufull", "dtlb", "itlb" };

static void pmu_cells(char *out, s32 size, const ProfStats *stats) {
    const ProfCpuStats *c = stats != NULL ? &stats->cpu : NULL;
    u32 frames = stats != NULL ? stats->gameFrames : 0;
    s32 at = 0, k;
    at += plat_snprintf(out + at, size - at, ",pmu");
    for (k = 0; k < 2; k++) {
        u32 n = c != NULL ? c->pmuFrames[k] : 0;
        if (c != NULL && c->pmuKind && n > 0) {
            // (Zeros are written as zeros: counters that read 0 on the hardware are the finding, not "not measured")
            // (P64: kinds 5 and 6 put PMN0's misses, thousands a frame, where the stall share goes)
            at += plat_snprintf(out + at, size - at, ",%.2f,%.1f,%.1f", c->cycles[k] / 1e6 / n,
                                c->pmuKind >= 5 ? c->fetchStall[k] / 1e3 / n
                                : c->cycles[k] ? c->fetchStall[k] * 100.0 / c->cycles[k] : 0.0,
                                c->pmn1[k] / 1e3 / n);
        } else {
            at += plat_snprintf(out + at, size - at, ",-,-,-");
        }
    }
    at += plat_snprintf(out + at, size - at, ",%s", c == NULL || c->pmuKind < 1 || c->pmuKind > 6 ? "-"
                                                    : sPmuKindNames[c->pmuKind]);
    if (c != NULL && c->shownMeasured) {
        at += plat_snprintf(out + at, size - at, ",shown,%u,%.1f", c->replaced, c->longestShownGapUs / 1000.0);
    } else {
        at += plat_snprintf(out + at, size - at, ",shown,-,-");
    }
    if (stats != NULL && stats->counters[PROF_SOUND_CALLBACKS] > 0 && frames > 0) {
        at += plat_snprintf(out + at, size - at, ",sndcb,%.3f", stats->stageNs[PROF_SOUND_CALLBACK] / 1e6 / frames);
    } else {
        at += plat_snprintf(out + at, size - at, ",sndcb,-");
    }
    if (c != NULL && frames > 0) {
        at += plat_snprintf(out + at, size - at, ",clk,%.0f", (double) c->clockReads / frames);
    } else {
        at += plat_snprintf(out + at, size - at, ",clk,-");
    }
    {
        unsigned int now[4], walked;
        gfxb_walk_coverage(now);
        walked = now[0] - sWalkStart[0];
        if (stats != NULL && walked > 0) {
            plat_snprintf(out + at, size - at, ",wv,%.1f,%.1f,%.2f\n", (double) (now[1] - sWalkStart[1]) / walked,
                          (double) (now[2] - sWalkStart[2]) / walked, (double) (now[3] - sWalkStart[3]) / walked);
        } else {
            plat_snprintf(out + at, size - at, ",wv,-,-,-\n");
        }
    }
}

/*
 * The results line's last cells (2026-11-22, P59): the "scr" mark, the game's waits for the bottom screen's lock on
 * the profiler's path (a game frame's mean and the longest, P59 B), the bottom screen thread's ms per area drawn (its
 * wall time, other threads' turns included: the page flip stress rows' lag measure, P59 D); then the "chk" mark, the
 * self-checks (*_CHECK switches, plat_check_report) made since the race began, how many went wrong and the first such
 * check's name (P59 E: log.txt keeps only its first 200 lines, so their "N differ" lines can be lost). Ends the line.
 * stats NULL: the race never got going.
 */
static void screen_check_cells(char *out, s32 size, const ProfStats *stats) {
    unsigned long draws = plat_screen_draws() - sScreenDrawsStart;
    const char *firstWrong;
    unsigned run, wrong;
    plat_checks_take(&run, &wrong, &firstWrong);
    plat_snprintf(out, size, ",scr,%.3f,%.2f,%.2f,chk,%u,%u,%s\n",
                  stats == NULL || stats->gameFrames == 0
                      ? 0.0
                      : (gPlatCounters[PLAT_COUNTER_SCREEN_LOCK_WAIT_US] - sLockWaitStart) / 1e3 / stats->gameFrames,
                  plat_screen_lock_wait_max_us(1) / 1e3,
                  stats == NULL || draws == 0 ? 0.0 : (plat_screen_busy_ns() - sScreenNsStart) / 1e6 / draws, run, wrong,
                  firstWrong[0] != '\0' ? firstWrong : "-");
}

/* P59 E, rule K6 (CI: host_main.c, DKR_CHECKS_CSV_TEST=1): the results line's last cells as a race's end writes them. */
void port_autorun_result_cells(char *out, int size) {
    screen_check_cells(out, size, NULL);
}

/* Writes the results line of the race that just ended. stats may be NULL (the race never got going). */
/* DKR_PROF_VERDICT's "vs usual" (the profiler's page 1): the usual race's core means on each track of this run (game
 * core, the renderer's core with core 1's sound callback, GPU: busy ms a frame), for the switch bench's other rows on
 * the same track. Cleared when a run starts. */
#define USUAL_TRACKS 128
static float sUsualMs[USUAL_TRACKS][3];
static u8 sUsualSet[USUAL_TRACKS];

int port_autorun_usual_delta(double delta[3]) {
    ProfCoreStats cores;
    const Race *race = &sRaces[sNext];
    s32 slot = race->track & (USUAL_TRACKS - 1);
    delta[0] = delta[1] = delta[2] = 0.0;
    if (sEnabled <= 0 || sMode != MODE_SWITCH || sPhase != PHASE_RACING || sNext >= sNumRaces || race->config <= 0 ||
        !sUsualSet[slot]) {
        return 0;
    }
    prof_core_window_read(&cores); /* (this race so far, counted as the usual race was) */
    if (cores.frames == 0) {
        return 0;
    }
    delta[0] = cores.ms[PROF_CORE_GAME] - sUsualMs[slot][0];
    delta[1] = (cores.core1Ms > 0.0 ? cores.core1Ms : cores.ms[PROF_CORE_RENDER]) - sUsualMs[slot][1];
    delta[2] = cores.ms[PROF_CORE_GPU] - sUsualMs[slot][2];
    return 1;
}

static void record_result(const char *outcome, s32 position, const ProfStats *stats) {
    static char header[1536];
    static char line[1536];
    static char umap[160];
    ProfCoreStats cores;
    Race *race = &sRaces[sNext];
    ProfStats empty;
    u32 slow, i;
    s32 length;

    plat_snprintf(header, sizeof(header),
                  "run,race,track_id,track,character,vehicle,outcome,race_s,position,load_s,frames,fps,"
                  "pct_30fps,pct_20fps,pct_slower,worst_frame_ms,hitches,logic_ms,scene_ms,frame_wait_ms,"
                  "rdp_ms,texture_ms,gpu_wait_ms,gpu_draw_ms,audio_ms,worst_build_ms,worst_render_ms,"
                  "worst_gpu_ms,triangles,draws,texture_uploads,idle_pct,limit,unsticks,unstuck_at%s%s,"
                  "audio_gaps,audio_drops,sound,graphics,low1pct_fps,paced_60fps_pct,paced_30fps_pct,"
                  "paced_20fps_pct,paced_slower_pct,flashes,aa_low_pct,jitter_ms,pace_changes,gpu_fill_ms,"
                  "gpu_lists_ms,gpu_copy_ms,late_retraces,late_wakes,shared_core_ms,game_core_ms,renderer_core_ms,"
                  "ceiling_fps,ceiling_low1pct_fps,ceiling_60fps_pct,ceiling_limit,start_mark,start_excess_ms,"
                  "start_worst_ms,pmu_mark,game_mcycles,game_ifstall_pct,game_pmn1_k,render_mcycles,render_ifstall_pct,"
                  "render_pmn1_k,pmn1_kind,shown_mark,replaced,longest_shown_gap_ms,sndcb_mark,sound_callback_ms,"
                  "clk_mark,clock_reads,wv_mark,walk_draws,walk_left,walk_noroom,scr_mark,screen_lock_wait_ms,"
                  "screen_lock_wait_max_ms,screen_ms_area,chk_mark,checks_run,checks_wrong,first_wrong_check,"
                  "umap_mark,frame_ms,core0_busy_ms,core0_idle_ms,core1_busy_ms,core1_idle_ms,core1_record_wait_ms,"
                  "gpu_busy_ms,gpu_idle_ms,gov_mark,remote_share_pct,sound_bias8,cb_core1_idle,cb_core0_idle,"
                  "cb_busy_core1,cb_busy_core0,ld_mark,load_ms,load_textures_ms,load_vram_ms,load_vram_copies,"
                  "load_vram_early,load_vram_jobs,load_sd_wait_ms,load_linear_low_kb,load_stage_peak_kb,load_stage_refused\n",
                  sModes[sMode].extraColumn ? "," : "", sModes[sMode].extraColumn ? sModes[sMode].extraColumn : "");
    if (stats == NULL) {
        bzero(&empty, sizeof(empty));
        stats = &empty;
    }
    for (slow = 0, i = 4; i < PROF_RATE_BUCKETS; i++) {
        slow += stats->rateFrames[i];
    }
    plat_snprintf(
        line, sizeof(line),
        "%d,%d,%d,%s,%s,%s,%s,%.1f,%d,%.1f,%u,%.2f,%d,%d,%d,%u,%u,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%u,%u,%u,%u,"
        "%u,%u,%d,%s,%d,%s",
        (int) sRun, (int) sNext + 1, (int) race->track, stop_name(race),
        sCharacterNames[(s32) race->character], sVehicleNames[(s32) race->vehicle], outcome, sRaceRetraces / 60.0,
        (int) position, sLoadNs / 1e9, stats->gameFrames,
        stats->elapsedNs ? stats->gameFrames * 1e9 / stats->elapsedNs : 0.0,
        (int) pct(stats->rateFrames[1] + stats->rateFrames[2], stats->gameFrames),
        (int) pct(stats->rateFrames[3], stats->gameFrames), (int) pct(slow, stats->gameFrames), stats->worstFrameUs / 1000, stats->hitches,
        ms(stats, PROF_LOGIC, stats->gameFrames), ms(stats, PROF_SCENE, stats->gameFrames),
        ms(stats, PROF_FRAME_WAIT, stats->gameFrames), ms(stats, PROF_RDP, stats->renderedFrames),
        ms(stats, PROF_TEXTURE, stats->renderedFrames), ms(stats, PROF_GPU_WAIT, stats->renderedFrames),
        ms(stats, PROF_GPU_DRAW, stats->renderedFrames), ms(stats, PROF_AUDIO, stats->gameFrames),
        stats->worstBuildUs / 1000, stats->worstRenderUs / 1000, stats->worstGpuUs / 1000,
        stats->renderedFrames ? stats->counters[PROF_TRIANGLES] / stats->renderedFrames : 0,
        stats->renderedFrames ? stats->counters[PROF_DRAWS] / stats->renderedFrames : 0,
        stats->counters[PROF_TEXTURE_UPLOADS], (int) pct((u32) (stats->idleNs / 1000), (u32) (stats->elapsedNs / 1000)),
        stats->gameFrames ? prof_limit(stats) : "-", (int) sUnsticks, sUnstuckAt);
    length = strlen(line);
    if (is_bench()) {
        // The settings the race was meant to have (the log says what the renderer made of them), and the frames at 60.
        plat_snprintf(line + length, sizeof(line) - length, ",%d,%d", (int) race->config,
                      (int) pct(stats->rateFrames[1], stats->gameFrames));
    } else if (sMode == MODE_QUICK || sMode == MODE_BOSS) {
        plat_snprintf(line + length, sizeof(line) - length, ",%s", plat_build_version());
    } else if (sMode == MODE_WHOLE) {
        plat_snprintf(line + length, sizeof(line) - length, ",%s,%s,%s", sStopKindNames[(s32) race->kind],
                      sPartNames[(s32) race->kind], plat_build_version());
    }
    length = strlen(line);
    // After the mode's own column, so the columns before keep their places in older results files.
    // Then the frame pacing: the 1% low, and the share of game frames that took one retrace, two, three or more (measured
    // between frames, so unlike pct_30fps it counts the frames the game meant to show at 60 but couldn't).
    // Then (2026-11-06) what adaptive anti-aliasing did (the share of its frames at the low resolution, -1 when it
    // was not in use), the average change in period between consecutive frames, and how often the pace changed.
    // Then (2026-11-07) the GPU timeline's parts of gpu_draw_ms: the memory fills, the command lists and the copies,
    // and (v35) the retraces that reached the VI thread more than 3 ms late (plat_wait_vblank), (v36) the game's waits
    // for a retrace it ran more than 3 ms after (frames.c). Then (2026-11-15, DKR_PROF_SHARED_CORE) the renderer's time
    // on the game's core while the game built its frames (Old 3DS), now out of logic_ms and scene_ms: Old 3DS
    // scene_ms from before this column is about scene_ms + shared_core_ms now.
    plat_snprintf(line + length, sizeof(line) - length,
                  ",%u,%u,%s,%s,%.1f,%d,%d,%d,%d,%u,%d,%.2f,%u,%.2f,%.2f,%.2f,%u,%u,%.2f",
                  stats == &empty ? 0 : (unsigned) (gPlatCounters[PLAT_COUNTER_AUDIO_UNDERRUN] - sAudioGapsStart),
                  stats == &empty ? 0 : (unsigned) (gPlatCounters[PLAT_COUNTER_AUDIO_DROPPED] - sAudioDropsStart),
                  plat_audio_setup(), graphics_setup(), stats->low1FrameUs ? 1e6 / stats->low1FrameUs : 0.0,
                  (int) pct(stats->pacedFrames[0], stats->gameFrames), (int) pct(stats->pacedFrames[1], stats->gameFrames),
                  (int) pct(stats->pacedFrames[2], stats->gameFrames), (int) pct(stats->pacedFrames[3], stats->gameFrames),
                  stats == &empty ? 0 : (unsigned) (gPlatCounters[PLAT_COUNTER_FLASHES] - sFlashesStart),
                  (int) aa_low_pct(stats == &empty), stats->jitterUs / 1000.0, stats->paceChanges,
                  ms(stats, PROF_GPU_FILL, stats->renderedFrames), ms(stats, PROF_GPU_LISTS, stats->renderedFrames),
                  ms(stats, PROF_GPU_COPY, stats->renderedFrames),
                  stats == &empty ? 0 : (unsigned) (gPlatCounters[PLAT_COUNTER_LATE_RETRACES] - sLateStart),
                  stats == &empty ? 0 : (unsigned) (gPlatCounters[PLAT_COUNTER_LATE_WAKES] - sWakesStart),
                  ms(stats, PROF_SHARED_CORE, stats->gameFrames));
    length = strlen(line);
    // Then (2026-11-17, the uncapped rows) each core's busy time a frame and the ceiling they allow with no cap or
    // vsync (profile.h ProfCoreStats): game_core_ms is the game's core whole (logic, scene and an Old 3DS's walk),
    // renderer_core_ms the other core's (an Old 3DS's backend), the GPU is gpu_draw_ms; ceiling_limit says which was
    // the longest on most frames.
    if (stats == &empty) {
        bzero(&cores, sizeof(cores));
    } else {
        prof_core_window_read(&cores);
        if (sMode == MODE_SWITCH && race->config == 0 && cores.frames > 0 && str_equal(outcome, "finished")) {
            s32 slot = race->track & (USUAL_TRACKS - 1);
            sUsualMs[slot][0] = (float) cores.ms[PROF_CORE_GAME];
            sUsualMs[slot][1] = (float) (cores.core1Ms > 0.0 ? cores.core1Ms : cores.ms[PROF_CORE_RENDER]);
            sUsualMs[slot][2] = (float) cores.ms[PROF_CORE_GPU];
            sUsualSet[slot] = 1;
        }
    }
    plat_snprintf(line + length, sizeof(line) - length, ",%.2f,%.2f,%.1f,%.1f,%d,%s", cores.ms[PROF_CORE_GAME],
                  cores.ms[PROF_CORE_RENDER], cores.ceilingFps, cores.ceilingLow1Fps, cores.ceilingPct60,
                  cores.frames ? core_limit_name(&cores) : "-");
    length = strlen(line);
    // Then (2026-11-17, P53) the race start: the "start" mark (the summaries find these columns by it, wherever
    // later columns put them), the time the first 90 frames after the load ran over the frame cap's period (frames
    // that missed a retrace), and the longest of them (port_loadtime.c).
    {
        float excess = 0.0f, worst = 0.0f;
        if (stats != &empty) {
            port_race_start_stats(&excess, &worst);
        }
        plat_snprintf(line + length, sizeof(line) - length, ",start,%.1f,%.1f", excess, worst);
    }
    length = strlen(line);
    // Then (2026-11-19, P56) the CPU's own counters, the pictures shown, the sound callback and the clock reads, each
    // group led by its mark word as the race start's: pmu_cells says what they hold.
    pmu_cells(line + length, sizeof(line) - length, stats == &empty ? NULL : stats);
    length = strlen(line);
    if (length > 0 && line[length - 1] == '\n') {
        length--;
    }
    // Then (2026-11-22, P59 B) the game's waits for the bottom screen's lock on the profiler's path: a game frame's
    // mean and the longest, after the "scr" mark; (P59 D) the bottom screen's thread's ms per area it drew (its wall
    // time, other threads' turns included), the page flip stress rows' lag measure. Then (P59 E) the self-checks
    // (*_CHECK switches, plat_check_report) made in the race and how many went wrong, with the first one's name,
    // after the "chk" mark: log.txt keeps only its first 200 lines, so their "N differ" lines can be lost.
    // (P75 U1: the idle map first, as its self-check goes into these cells; its own cells come after them)
    if (stats != &empty) {
        prof_unison_map(umap, (s32) sizeof(umap));
    } else {
        plat_snprintf(umap, sizeof(umap), ",umap,-,-,-,-,-,-,-,-");
    }
    if (stats != &empty) {
        plat_audio_checks_report(); // (before the checks are taken: record_cores' sound line comes after this row)
    }
    screen_check_cells(line + length, sizeof(line) - length, stats == &empty ? NULL : stats);
    // Then (2026-11-30, P75 U1) the idle map, after the "umap" mark: the game's frame period, core 0 busy and idle,
    // core 1 busy and idle, core 1's waits for records, the GPU busy and idle, ms a frame ("-": DKR_UNISON_MAP off).
    length = strlen(line);
    if (length > 0 && line[length - 1] == '\n') {
        length--;
    }
    plat_snprintf(line + length, sizeof(line) - length, "%s", umap);
    // Then (2026-12-01, P75 U3) the frame governor, after the "gov" mark: the remote share's mean (%), the sound bias's
    // mean (of 8) and the sound callbacks by reason (DKR_NDSP_CORE 2: core 1 idle, core 0 idle, both busy to core 1, to
    // core 0); "-" for a race with the governor off.
    length = strlen(line);
    gfx_governor_cells(line + length, (s32) sizeof(line) - length);
    // Then (2026-12-03, P85) the race's level load, after the "ld" mark: its ms (the black screen, from the load's
    // start to its end), its textures step's, the VRAM copies at its end (ms, textures, of them started during the
    // load, GPU jobs; DKR_LOAD_VRAM_BATCH / _EARLY) and the game's wait for the bench's own SD writes (before the load,
    // or at its end with DKR_LOAD_SD_OVERLAP).
    {
        u32 loadMs, texturesMs;
        port_load_last(&loadMs, &texturesMs);
        length = strlen(line);
        plat_snprintf(line + length, sizeof(line) - length, ",ld,%u,%u", (unsigned) loadMs, (unsigned) texturesMs);
        length = strlen(line);
        gfx_load_vram_cells(line + length, (s32) sizeof(line) - length);
        length = strlen(line);
        plat_snprintf(line + length, sizeof(line) - length, ",%u", (unsigned) sSdWaitMs);
        length = strlen(line);
        gfx_load_linear_cells(line + length, (s32) sizeof(line) - length); // (#742: linear memory at the load)
    }
    length = strlen(line);
    plat_snprintf(line + length, sizeof(line) - length, "\n");
    append_file(results_file(), line, header);
    if (stats != &empty && cores.frames > 0) {
        record_cores(outcome, &cores, stats);
    }
    port_log("autorun: %s", line);
    if (outcome_ok(outcome)) {
        sFinished++;
    } else {
        sProblems++;
    }
}

/*
 * Whether the test run is on: DKR_AUTORUN is set, or the bottom screen's button started a run that hasn't ended
 * (autorun_state.txt says active=1, so it survives a crash). Safe to call at any time, before the game is up.
 */
s32 port_autorun_enabled(void) {
    if (sEnabled < 0) {
        const char *value = plat_getenv("DKR_AUTORUN");
        char path[256];
        char text[200];
        s32 length;

        s32 mode;

        // A short run first (asked for, or one that hasn't ended), then the full run.
        sMode = MODE_FULL;
        for (mode = MODE_FULL + 1; mode < MODE_COUNT && sMode == MODE_FULL; mode++) {
            const char *env = plat_getenv(sModes[mode].env);
            if (env != NULL && env[0] != '0') {
                sMode = mode;
                sShort = (mode == MODE_WHOLE || mode == MODE_SWITCH) && env[0] == '2';
                // (A host or test start of one Old 3DS bench batch; on the console the batches are buttons.)
                batch_select(mode == MODE_SWITCH && !sShort && plat_getenv("DKR_AUTORUN_SWITCH_BATCH") != NULL
                                 ? port_atoi(plat_getenv("DKR_AUTORUN_SWITCH_BATCH"))
                                 : 0);
                sLeanRun |= BATCH_LEAN(sBatch); // Bench 32 and the Confirm bench are lean
            }
        }
        for (mode = MODE_FULL + 1; mode < MODE_COUNT && sMode == MODE_FULL; mode++) {
            make_path(path, sizeof(path), sModes[mode].stateFile);
            length = plat_load_file_start(path, text, sizeof(text) - 1);
            if (length > 0) {
                text[length] = '\0';
                if (state_value(text, "active", 0) != 0) {
                    sMode = mode;
                    sShort = state_value(text, "short", 0);
                    sLeanRun = state_value(text, "lean", 0);
                    batch_select(mode == MODE_SWITCH && !sShort ? state_value(text, "batch", 0) : 0);
                }
            }
        }
        sEnabled = sMode != MODE_FULL || (value != NULL && value[0] != '0');
        make_path(path, sizeof(path), STATE_FILE);
        length = plat_load_file_start(path, text, sizeof(text) - 1);
        if (!sEnabled && length > 0) {
            text[length] = '\0';
            sEnabled = state_value(text, "active", 0) != 0;
            // DKR_AUTORUN_LEAN_RESUME (default 1; 0 = as before): a lean full run goes on lean after a restart. Only the
            // loop above read it back, so #758's races after its restart ran with the full profiler.
            if (sEnabled && plat_switch("DKR_AUTORUN_LEAN_RESUME", 1)) {
                sLeanRun = state_value(text, "lean", 0);
            }
        }
    }
    return sEnabled;
}

static void init(void) {
    char path[256];
    unsigned int size;
    char *state, *hang;
    const char *names[] = { "DKR_AUTORUN_TRACKS", "DKR_AUTORUN_CHARACTERS", "DKR_AUTORUN_VEHICLES" };
    const char *benchNames[] = { "DKR_AUTORUN_BENCH_TRACKS", "DKR_AUTORUN_BENCH_CHARACTER",
                                 "DKR_AUTORUN_BENCH_CONFIGS" };
    const char *quickNames[] = { "DKR_AUTORUN_QUICK_TRACKS", "DKR_AUTORUN_QUICK_CHARACTER",
                                 "DKR_AUTORUN_QUICK_PASSES" };
    const char *bossNames[] = { "DKR_AUTORUN_BOSS_TRACKS", "DKR_AUTORUN_BOSS_CHARACTER", "DKR_AUTORUN_BOSS_PASSES" };
    const char *switchNames[] = { "DKR_AUTORUN_SWITCH_TRACKS", "DKR_AUTORUN_SWITCH_CHARACTER",
                                  "DKR_AUTORUN_SWITCH_CONFIGS" };
    s32 i;

    sInitialised = TRUE;
    sConfigHash = 0;
    if (sMode == MODE_BENCH) {
        hash_text("gpu bench");
        for (i = 0; i < (s32) ARRAY_COUNT(benchNames); i++) {
            hash_text(plat_getenv(benchNames[i]));
        }
    } else if (sMode == MODE_SWITCH) {
        hash_text(BENCH_60 ? "60 fps bench" : sShort ? "shelved switches" : "switch bench");
        if (BENCH_BATCH) {
            hash_text(sBatchInfo[sBatch].label); // Each batch is its own run.
        }
        for (i = 0; i < (s32) ARRAY_COUNT(switchNames); i++) {
            hash_text(plat_getenv(switchNames[i]));
        }
        for (i = 1; i < SWITCH_RACES; i++) {
            hash_text(config_name(i)); // A new switch starts a new run.
        }
        hash_text(plat_build_version()); // So does a new build: its numbers aren't comparable with the last one's.
    } else if (sMode == MODE_QUICK) {
        hash_text("quick test");
        for (i = 0; i < (s32) ARRAY_COUNT(quickNames); i++) {
            hash_text(plat_getenv(quickNames[i]));
        }
    } else if (sMode == MODE_BOSS) {
        hash_text("boss fights");
        for (i = 0; i < (s32) ARRAY_COUNT(bossNames); i++) {
            hash_text(plat_getenv(bossNames[i]));
        }
    } else if (sMode == MODE_WHOLE) {
        hash_text(sShort ? "whole game short" : "whole game");
        hash_text(plat_getenv("DKR_AUTORUN_WHOLE_PARTS"));
        hash_text(plat_getenv("DKR_AUTORUN_WHOLE_LEVELS"));
    } else {
        for (i = 0; i < (s32) ARRAY_COUNT(names); i++) {
            hash_text(plat_getenv(names[i]));
        }
    }
    build_race_list();
    sTimeoutSeconds = plat_getenv("DKR_AUTORUN_TIMEOUT") ? port_atoi(plat_getenv("DKR_AUTORUN_TIMEOUT")) : 300;
    bzero(sUsualSet, sizeof(sUsualSet));
    sRun = 1;
    sNext = 0;
    sFinished = 0;
    sProblems = 0;
    sLadderLocked = 0;
    sFpsSum = 0.0;
    sFpsCount = 0;
    sSumAaFrames = sSumAaLow = sSumFrames = sSumPaceChanges = 0;
    sSumJitterMs = 0.0;
    sReportedAt = -1;
    sReportWaitNs = 0;
    sLastReportNs = plat_time_ns();

    io_flush(); // A run that just ended may still be writing its state.
    sIoProbeOnce = plat_switch("DKR_AUTORUN_PROBE_ONCE", 1) != 0; // P58 S2 (the writer is idle: just flushed)
    sIoKnownEpoch++;
    make_path(path, sizeof(path), state_file());
    state = plat_load_file(path, &size);
    if (state != NULL && plat_getenv("DKR_AUTORUN_RESTART") == NULL) {
        char *text = plat_malloc(size + 1);
        s32 running;
        bcopy(state, text, size);
        text[size] = '\0';
        running = state_value(text, "running", -1);
        if ((u32) state_value(text, "config", 0) == sConfigHash) {
            sRun = state_value(text, "run", 1);
            sNext = state_value(text, "next", 0);
            sFinished = state_value(text, "finished", 0);
            sProblems = state_value(text, "problems", 0);
            sReportedAt = state_value(text, "reported", -1);
            sLadderLocked = state_value(text, "ladder", 0);
            if (running >= 0 && running < sNumRaces && state_value(text, "recorded", 0)) {
                // The last launch stopped after the race's result was written (the results screen): carry on after it.
                make_path(path, sizeof(path), HANG_FILE);
                plat_save_file(path, "", 0);
                sNext = running + 1;
                if (sNext >= sNumRaces) {
                    plat_free(text);
                    plat_free(state);
                    turn_off("finished");
                    return;
                }
            } else if (running >= 0 && running < sNumRaces) {
                // The last launch never got to the end of this race: it crashed, hung or was closed.
                const char *outcome = "crash_or_closed";
                sNext = running;
                make_path(path, sizeof(path), HANG_FILE);
                hang = plat_load_file(path, &size);
                if (hang != NULL) {
                    char what[200];
                    outcome = "hang";
                    plat_snprintf(what, sizeof(what), "hang: %.*s", (int) (size < 150 ? size : 150), hang);
                    for (i = 0; what[i]; i++) {
                        if (what[i] == '\n' || what[i] == '\r') {
                            what[i] = ' ';
                        }
                    }
                    record_problem(what);
                    plat_free(hang);
                    plat_save_file(path, "", 0);
                } else if (sMode == MODE_SWITCH && BENCH_BATCH && sBatch == BATCH_FREEZE_LADDER) {
                    // GPU freeze ladder 2: the race the state file named never ended, which is what a lock leaves
                    char what[160];
                    plat_snprintf(what, sizeof(what), "the console LOCKED or was closed in this ladder row: %s",
                                  config_name(sRaces[sNext].config));
                    record_problem(what);
                } else {
                    record_problem("the game crashed or was closed during this race");
                }
                if (sMode == MODE_SWITCH && BENCH_BATCH && sBatch == BATCH_FREEZE_LADDER) {
                    // GPU freeze ladder 2: the rows that share a risk with this one are not raced (ladder_skip_locked),
                    // whether the console locked or the GPU stopped and the watchdog wrote its file
                    sLadderLocked |= ladder_risk(sRaces[sNext].config);
                }
                record_result(outcome, 0, NULL);
                sNext = running + 1;
                if (sNext >= sNumRaces) {
                    // That was the last race: the run is over.
                    plat_free(text);
                    plat_free(state);
                    turn_off("finished");
                    return;
                }
            }
            if (sNext >= sNumRaces) {
                // The previous run had finished: start a new one.
                sNext = 0;
                sRun++;
                sFinished = 0;
                sProblems = 0;
                sLadderLocked = 0;
            }
        } else {
            sRun = state_value(text, "run", 0) + 1;
        }
        plat_free(text);
    }
    plat_free(state);
    port_log("autorun: run %d, %d races, starting at %d", (int) sRun, (int) sNumRaces, (int) sNext + 1);
    if (sMode == MODE_SWITCH) {
        log_bench_conflicts(); // (Diagnostic: a row silently replacing another's usual setting, run 52)
    }
    reset_hitches();
    reset_draw_mix();
    sCoreLineCount = 0;
    if (sNext == 0) {
        io_queue(HITCH_FILE, "", NULL, FALSE); // A new run: the last one's hitches went with its issue.
        io_queue(DRAWMIX_FILE, "", NULL, FALSE);
        io_queue(GPUDRAWS_FILE, "", NULL, FALSE);
        io_queue(RUN_ISSUE_FILE, "", NULL, FALSE); // Its progress reports make a new issue.
    }
    set_phase(PHASE_TITLE);
    if (sNumRaces == 0) {
        sPhase = PHASE_OFF;
        sEnabled = 0;
    }
    save_state(-1);
}

/* Nonzero while a test run is going (or about to start). */
s32 port_autorun_active(void) {
    if (!port_autorun_enabled()) {
        return FALSE;
    }
    if (!sInitialised) {
        init();
    }
    return sEnabled && sPhase != PHASE_OFF;
}

/* The switch bench's switches: 0 when it has nothing to test (the Test run menu says so). */
s32 port_autorun_switch_count(void) {
    return SWITCH_CONFIGS - 1;
}

/* The shelved switches bench's switches on a New 3DS; on an Old 3DS, the same button's 60 fps bench's rows. */
s32 port_autorun_shelved_count(void) {
    return plat_old_3ds() ? (s32) ARRAY_COUNT(sSwitches60) - 1 : (s32) ARRAY_COUNT(sSwitchesShelved) - 1;
}

/*
 * From any thread (the bottom screen's buttons): start the test run (1), the GPU benchmark (2), the quick test (3), the
 * boss fights (4), the switch bench (5), the whole game run (6, or 7 for its short variant) or the shelved switches
 * bench (8), the lean switch bench (9), lean quick test (10) or lean full test (11), an Old 3DS bench batch
 * (PORT_AUTORUN_BATCH_REQUEST + its index), or stop whichever is going (0), at the next game frame.
 */
static s32 sRequestBatch; // The batch REQUEST_SWITCH_BATCH asks for

void port_autorun_request(s32 start) {
    if (start >= PORT_AUTORUN_BATCH_REQUEST && start < PORT_AUTORUN_BATCH_REQUEST + port_autorun_batch_count()) {
        // (Before the request, which another thread reads)
        sRequestBatch = BATCH_FIRST + start - PORT_AUTORUN_BATCH_REQUEST;
        sRequest = REQUEST_SWITCH_BATCH;
        return;
    }
    sRequest = start == 11  ? REQUEST_FULL_LEAN
               : start == 10 ? REQUEST_QUICK_LEAN
               : start == 9 ? REQUEST_SWITCH_LEAN
               : start == 8 ? REQUEST_SWITCH_SHELVED
               : start == 7 ? REQUEST_WHOLE_SHORT
               : start == 6 ? REQUEST_WHOLE
               : start == 5 ? REQUEST_SWITCH
               : start == 4 ? REQUEST_BOSS
               : start == 3 ? REQUEST_QUICK
               : start == 2 ? REQUEST_BENCH
               : start      ? REQUEST_START
                            : REQUEST_STOP;
}

static void set_phase(s32 phase) {
    sPhase = phase;
    sPhaseStartNs = plat_time_ns();
}

/*
 * The whole game run's adventure levels need progress: the hub doors open, the bosses beaten (a race has its silver
 * coins once its world's boss is beaten and the race won, objects.c), the story's cutscenes seen. It is given in memory
 * only (a test run never writes the save files) and put back before any other stop and when the run ends.
 */
#define PROGRESS_LEVELS 128
#define PROGRESS_WORLDS 16
static s32 sProgressSaved;
static Settings sSavedSettings;
static s16 sSavedBalloons[PROGRESS_WORLDS];
static s32 sSavedCourseFlags[PROGRESS_LEVELS];

static void give_progress(void) {
    Settings *settings = get_settings();
    s32 numLevels, numWorlds, i;
    level_count(&numLevels, &numWorlds);
    numLevels = numLevels < PROGRESS_LEVELS ? numLevels : PROGRESS_LEVELS;
    numWorlds = numWorlds < PROGRESS_WORLDS ? numWorlds : PROGRESS_WORLDS;
    if (!sProgressSaved) {
        sSavedSettings = *settings;
        bcopy(settings->balloonsPtr, sSavedBalloons, numWorlds * sizeof(s16));
        bcopy(settings->courseFlagsPtr, sSavedCourseFlags, numLevels * sizeof(s32));
        sProgressSaved = TRUE;
    }
    settings->balloonsPtr[0] = 47;
    for (i = 1; i < numWorlds; i++) {
        settings->balloonsPtr[i] = 8;
    }
    for (i = 0; i < numLevels; i++) {
        // Visited and won, every hub door open, the silver coins still to collect.
        settings->courseFlagsPtr[i] = (settings->courseFlagsPtr[i] | 0xFFFF0003) & ~RACE_CLEARED_SILVER_COINS;
    }
    settings->keys = 0x1E;
    settings->bosses = 0x07BF;
    settings->trophies = 0x03FF;
    settings->cutsceneFlags |= 0x3FFFB; // Every cutscene seen but 0x4 (Adventure Two).
    settings->tajFlags = 0x3F;
    settings->ttAmulet = 4;
    settings->wizpigAmulet = 4;
    settings->newGame = FALSE;
}

static void put_back_progress(void) {
    Settings *settings = get_settings();
    s32 numLevels, numWorlds;
    if (!sProgressSaved) {
        return;
    }
    level_count(&numLevels, &numWorlds);
    numLevels = numLevels < PROGRESS_LEVELS ? numLevels : PROGRESS_LEVELS;
    numWorlds = numWorlds < PROGRESS_WORLDS ? numWorlds : PROGRESS_WORLDS;
    bcopy(sSavedBalloons, sSavedSettings.balloonsPtr, numWorlds * sizeof(s16));
    bcopy(sSavedCourseFlags, sSavedSettings.courseFlagsPtr, numLevels * sizeof(s32));
    *settings = sSavedSettings;
    sProgressSaved = FALSE;
}

/*
 * The hub tour: no AI course runs through a hub, so the kart is put in each segment of the level's model in turn (on
 * the vertex nearest the middle of the segment's bounds, where the floor usually is, and left to fall onto it) and
 * turned once all the way round there, so the camera behind it looks every way. The kart doesn't drive meanwhile.
 */
extern LevelModel *gCurrentLevelModel;
static f32 sTourX, sTourZ;
static s32 sTourYaw;

static void place_kart(Object *obj, Object_Racer *racer, f32 x, f32 y, f32 z, s32 yaw) {
    Camera *camera;
    s32 i;
    obj->trans.x_position = x;
    obj->trans.y_position = y;
    obj->trans.z_position = z;
    obj->segmentID = get_level_segment_index_from_position(x, y, z);
    racer->prev_x_position = x;
    racer->prev_y_position = y;
    racer->prev_z_position = z;
    racer->steerVisualRotation = yaw;
    obj->trans.rotation.y_rotation = yaw;
    obj->trans.rotation.x_rotation = 0;
    obj->trans.rotation.z_rotation = 0;
    for (i = 0; i < 4; i++) {
        racer->unkD8[i * 3 + 0] = x;
        racer->unkD8[i * 3 + 1] = y;
        racer->unkD8[i * 3 + 2] = z;
    }
    if (obj->interactObj != NULL) {
        obj->interactObj->x_position = x;
        obj->interactObj->y_position = y;
        obj->interactObj->z_position = z;
    }
    racer->velocity = 0.0f;
    racer->lateral_velocity = 0.0f;
    racer->y_rotation_vel = 0;
    racer->x_rotation_vel = 0;
    racer->z_rotation_vel = 0;
    obj->x_velocity = 0.0f;
    obj->y_velocity = 0.0f;
    obj->z_velocity = 0.0f;
    set_active_camera(racer->playerIndex);
    camera = cam_get_active_camera_no_cutscenes();
    camera->trans.x_position = x;
    camera->trans.y_position = y;
    camera->trans.z_position = z;
}

/* Moves the tour on to the next segment with something in it. Returns FALSE when every segment has been seen. */
static s32 tour_next_segment(Object *obj, Object_Racer *racer) {
    LevelModel *model = gCurrentLevelModel;
    while (model != NULL && ++sTourSegment < model->numberOfSegments) {
        LevelModelSegment *segment = &model->segments[sTourSegment];
        LevelModelSegmentBoundingBox *box = &model->segmentsBoundingBoxes[sTourSegment];
        f32 midX = (box->x1 + box->x2) * 0.5f, midZ = (box->z1 + box->z2) * 0.5f;
        f32 best = 1e30f;
        s32 i, pick = -1;
        for (i = 0; i < segment->numberOfVertices; i++) {
            f32 dx = segment->vertices[i].x - midX, dz = segment->vertices[i].z - midZ;
            if (dx * dx + dz * dz < best) {
                best = dx * dx + dz * dz;
                pick = i;
            }
        }
        if (pick < 0) {
            continue;
        }
        sTourX = segment->vertices[pick].x;
        sTourZ = segment->vertices[pick].z;
        sTourYaw = obj->trans.rotation.y_rotation;
        place_kart(obj, racer, sTourX, segment->vertices[pick].y + 20.0f, sTourZ, sTourYaw);
        sTourSegments++;
        return TRUE;
    }
    return FALSE;
}

/*
 * Bench 28 (P53 round 3): the hub entered as story mode does, measured from its start: no teleports, the kart left at
 * its start spot (the AI doesn't drive on a hub) for HUB_ENTRY_SECONDS. Returns the outcome when the time is up.
 */
#define HUB_ENTRY_SECONDS 10
static const char *hub_entry_frame(void) {
    if (!sDriving) {
        sDriving = TRUE;
        sRaceLevel = level_id();
        sTourSegment = -1;
    }
    return sRaceRetraces >= HUB_ENTRY_SECONDS * 60 ? "held" : NULL;
}

/* Returns the outcome when the tour is over, else NULL. */
static const char *hub_tour_frame(Object *obj, Object_Racer *racer, s32 updateRate) {
    s32 stopRetraces = (sShort ? TOUR_SECONDS / 2 : TOUR_SECONDS) * 60;
    s32 yaw;
    if (!sDriving) {
        sDriving = TRUE;
        sRaceLevel = level_id();
        sTourSegment = -1;
        sTourSegments = 0;
        sTourRetraces = stopRetraces;
    }
    sTourRetraces += updateRate;
    if (sTourRetraces >= stopRetraces) {
        sTourRetraces = 0;
        if (!tour_next_segment(obj, racer)) {
            return "toured";
        }
    }
    // Held where it was put (it may still fall), turning once round in the time.
    yaw = sTourYaw + (s32) ((sTourRetraces * 0x10000LL) / stopRetraces);
    obj->trans.x_position = sTourX;
    obj->trans.z_position = sTourZ;
    obj->x_velocity = 0.0f;
    obj->z_velocity = 0.0f;
    racer->velocity = 0.0f;
    racer->lateral_velocity = 0.0f;
    racer->steerVisualRotation = (s16) yaw;
    obj->trans.rotation.y_rotation = (s16) yaw;
    return NULL;
}

/*
 * The menu pass: the buttons a player would press through the title screen, the options and their pages, character
 * select (every character), the adventure's file select and the tracks menu (every world and track), pressed when the
 * menu they are for is up, then B until the title screen is back. The menus' input comes from here meanwhile
 * (port_autorun_input). A step whose menu doesn't come up within MENU_STEP_TIMEOUT is skipped (and noted).
 */
enum { MENU_KEY_NONE, MENU_KEY_A, MENU_KEY_B, MENU_KEY_START, MENU_KEY_UP, MENU_KEY_DOWN, MENU_KEY_LEFT,
       MENU_KEY_RIGHT, MENU_KEY_REVEAL /* A, only while the title screen's intro scenes play (it shows the menu) */ };

typedef struct MenuStep {
    s8 menu;   // MENU_* the step is for
    s8 key;    // MENU_KEY_*
    u8 count;  // Presses
    u8 gap;    // Tenths of a second after each press
} MenuStep;

static const MenuStep sMenuSteps[] = {
    { MENU_TITLE, MENU_KEY_NONE, 1, 50 },     // The title screen's intro scenes, a moment
    { MENU_TITLE, MENU_KEY_REVEAL, 1, 40 },   // Then its menu
    { MENU_TITLE, MENU_KEY_DOWN, 1, 6 },      // OPTIONS
    { MENU_TITLE, MENU_KEY_A, 1, 25 },
    { MENU_OPTIONS, MENU_KEY_DOWN, 8, 6 },    // Down every row
    { MENU_OPTIONS, MENU_KEY_UP, 8, 4 },
    { MENU_OPTIONS, MENU_KEY_B, 1, 25 },      // Back to the title screen
    { MENU_TITLE, MENU_KEY_UP, 1, 6 },        // START
    { MENU_TITLE, MENU_KEY_A, 1, 30 },
    { MENU_CHARACTER_SELECT, MENU_KEY_RIGHT, 9, 12 }, // Every character
    { MENU_CHARACTER_SELECT, MENU_KEY_A, 1, 15 },
    { MENU_CHARACTER_SELECT, MENU_KEY_A, 1, 30 },     // OK
    { MENU_GAME_SELECT, MENU_KEY_A, 1, 30 },          // Adventure
    { MENU_FILE_SELECT, MENU_KEY_RIGHT, 2, 10 },      // The three files
    { MENU_FILE_SELECT, MENU_KEY_B, 1, 30 },
    { MENU_GAME_SELECT, MENU_KEY_DOWN, 1, 6 },        // Tracks
    { MENU_GAME_SELECT, MENU_KEY_A, 1, 40 },
    { MENU_TRACK_SELECT, MENU_KEY_DOWN, 3, 20 },      // The tracks of the first world
    { MENU_TRACK_SELECT, MENU_KEY_RIGHT, 4, 25 },     // The other worlds
    { MENU_TRACK_SELECT, MENU_KEY_UP, 3, 20 },
    { MENU_TRACK_SELECT, MENU_KEY_LEFT, 4, 15 },
};
#define MENU_STEPS ((s32) ARRAY_COUNT(sMenuSteps))
#define MENU_HOLD_RETRACES 5

extern s32 gCurrentMenuId;
extern s32 gTitleRevealTimer;
static s32 sMenuStep, sMenuPresses, sMenuTimer, sMenuHold, sMenuWait;
static volatile u16 sMenuButtons;
static volatile s8 sMenuStickX, sMenuStickY;

static void menu_press(s32 key) {
    static const u16 sButtons[] = { 0, 0x8000, 0x4000, 0x1000, 0, 0, 0, 0, 0x8000 };
    sMenuButtons = sButtons[key];
    sMenuStickX = key == MENU_KEY_LEFT ? -80 : key == MENU_KEY_RIGHT ? 80 : 0;
    sMenuStickY = key == MENU_KEY_DOWN ? -80 : key == MENU_KEY_UP ? 80 : 0;
    sMenuHold = MENU_HOLD_RETRACES;
}

static void menu_release(void) {
    sMenuButtons = 0;
    sMenuStickX = 0;
    sMenuStickY = 0;
}

static void start_menu_pass(void) {
    sMenuStep = 0;
    sMenuPresses = 0;
    sMenuTimer = 0;
    sMenuHold = 0;
    sMenuWait = 0;
    menu_release();
    sDriving = TRUE;
    sRaceLevel = level_id();
    prof_window_start(PROF_WINDOW_SESSION);
    census_start();
    prof_core_window_start();
    prof_draw_mix_window(NULL, NULL, TRUE);
    sAudioGapsStart = gPlatCounters[PLAT_COUNTER_AUDIO_UNDERRUN];
    sAudioDropsStart = gPlatCounters[PLAT_COUNTER_AUDIO_DROPPED];
    set_phase(PHASE_RACING);
}

/* Returns the outcome when the pass is over, else NULL. */
static const char *menu_pass_frame(s32 updateRate) {
    const MenuStep *step;
    if (sMenuHold > 0) {
        sMenuHold -= updateRate;
        if (sMenuHold <= 0) {
            menu_release();
        }
    }
    if (sMenuTimer > 0) {
        sMenuTimer -= updateRate;
        return NULL;
    }
    if (sMenuStep >= MENU_STEPS || sRaceRetraces >= MENU_PASS_SECONDS * 60) {
        // Back to the title screen: B once a second until it is up.
        if (gCurrentMenuId == MENU_TITLE && get_game_mode() == GAMEMODE_MENU) {
            return sRaceRetraces >= MENU_PASS_SECONDS * 60 ? "menus_timeout" : "finished";
        }
        if (sRaceRetraces >= (MENU_PASS_SECONDS + 60) * 60) {
            return "menus_stuck";
        }
        menu_press(MENU_KEY_B);
        sMenuTimer = 60;
        return NULL;
    }
    step = &sMenuSteps[sMenuStep];
    if (gCurrentMenuId != step->menu || get_game_mode() != GAMEMODE_MENU) {
        sMenuWait += updateRate;
        if (sMenuWait >= MENU_STEP_TIMEOUT * 60) {
            char what[96];
            plat_snprintf(what, sizeof(what), "note: menu pass step %d waited for menu %d, menu %d is up",
                          (int) sMenuStep + 1, (int) step->menu, (int) gCurrentMenuId);
            record_problem(what);
            sMenuStep++;
            sMenuPresses = 0;
            sMenuWait = 0;
        }
        return NULL;
    }
    sMenuWait = 0;
    if (step->key != MENU_KEY_REVEAL || gTitleRevealTimer == 0) {
        menu_press(step->key);
    }
    sMenuTimer = step->gap * 6;
    if (++sMenuPresses >= step->count) {
        sMenuStep++;
        sMenuPresses = 0;
    }
    return NULL;
}

/* How long a test run stays after the finish line (DKR_AUTORUN_LINGER, in seconds). */
static s32 linger_seconds(void) {
    const char *env = plat_getenv("DKR_AUTORUN_LINGER");
    return env != NULL ? port_atoi(env) : FINISH_LINGER_SECONDS;
}

/* DKR_AUTORUN_MANUAL: when the script takes over the player's kart, in 60ths of a second into the race (-1 never). */
static s32 manual_start(void) {
    const char *env = plat_getenv("DKR_AUTORUN_MANUAL");
    return env != NULL ? port_atoi(env) * 60 : -1;
}
static s32 manual_now(void) {
    s32 start = manual_start();
    return start >= 0 && sEnabled > 0 && sPhase == PHASE_RACING && sRaceRetraces >= start;
}
/* plat_input_script: the menu pass's buttons replace the player's while it runs, and DKR_MANUAL_INPUT's once
   DKR_AUTORUN_MANUAL lets go of the kart. */
int port_autorun_input(unsigned short *buttons, signed char *stickX, signed char *stickY) {
    if (manual_now()) {
        *buttons = 0;
        *stickX = 0;
        *stickY = 0;
        return plat_input_script_text(plat_getenv("DKR_MANUAL_INPUT"), sRaceRetraces - manual_start(), buttons,
                                      stickX, stickY);
    }
    if (sEnabled > 0 && sPhase == PHASE_FINISHED && plat_getenv("DKR_AUTORUN_LINGER") != NULL) {
        // DKR_AUTORUN_LINGER: A shrinks the replay into its frame, then on through the results to the options (a
        // fourth press would pick TRY AGAIN).
        s32 t = sLingerRetraces - 120;
        *buttons = (t >= 0 && t < 3 * 150 && t % 150 < 12) ? A_BUTTON : 0;
        *stickX = 0;
        *stickY = 0;
        return 1;
    }
    if (sEnabled <= 0 || sMode != MODE_WHOLE || sPhase != PHASE_RACING || sNext >= sNumRaces ||
        sRaces[sNext].kind != STOP_MENUS) {
        return 0;
    }
    *buttons = sMenuButtons;
    *stickX = sMenuStickX;
    *stickY = sMenuStickY;
    return 1;
}

/* An instrumented build (profile-guided compiling) saves its counters here; nothing otherwise. */
__attribute__((weak)) void port_autorun_section_done(const char *section) {
    (void) section;
}

/*
 * P62 M1 (DKR_GPU_CENSUS; 2026-11-22, proposals/3ds-n3ds-gpu-headroom-plan.md): each race's GPU picture into
 * GPUDRAWS_FILE, attached to the run's issue: the GPU timeline (memory fills, command lists, copies), the command
 * lists by kind, the costliest draws and the detail of the 3 costliest and of the frame's first 3 (the New 3DS
 * renderer's gpu_cuts.inc section 8 keeps them, from the frames it already times by draw). A measurement only: on by
 * default in the New 3DS's switch bench and boss fights, off everywhere else (DKR_GPU_CENSUS=1 turns it on in any
 * test run, 0 off). The renderer answers port_gpu_census: 1 starts counting (TRUE when the platform has a census),
 * 2 stops, 3 writes the stopped race's lines into out (their length, or -1 while the renderer hasn't stopped yet).
 * None on other platforms (this weak one).
 */
__attribute__((weak)) int port_gpu_census(int request, char *out, int size) {
    (void) request;
    (void) out;
    (void) size;
    return 0;
}

static s32 sCensusOn;        // Counting this race
static s32 sCensusWaiting;   // Frames waited for the stopped race's lines (0: none pending)
static char sCensusHead[256]; // The race's heading in GPUDRAWS_FILE

static void census_start(void) {
    sCensusOn = plat_switch("DKR_GPU_CENSUS", (sMode == MODE_SWITCH || sMode == MODE_BOSS) && !plat_old_3ds()) != 0 &&
                port_gpu_census(1, NULL, 0);
    sCensusWaiting = 0;
}

static void census_stop(const char *heading) {
    if (!sCensusOn) {
        return;
    }
    sCensusOn = FALSE;
    port_gpu_census(2, NULL, 0);
    plat_snprintf(sCensusHead, sizeof(sCensusHead), "%s", heading);
    sCensusWaiting = 1;
}

/* Every frame: the stopped race's lines, once the renderer has stopped counting (it does at its next frame). */
static void census_poll(void) {
    static char text[8 * 1024];
    s32 length, at;
    if (sCensusWaiting == 0) {
        return;
    }
    at = plat_snprintf(text, sizeof(text), "\n## %s\n\n", sCensusHead);
    length = port_gpu_census(3, text + at, (int) sizeof(text) - at);
    if (length < 0) {
        if (++sCensusWaiting < 180) {
            return;
        }
        length = plat_snprintf(text + at, sizeof(text) - at, "(none: the renderer never stopped counting)\n");
    }
    sCensusWaiting = 0;
    append_file(GPUDRAWS_FILE, text,
                "# The GPU in each race of the test runs (New 3DS, DKR_GPU_CENSUS; port/3ds/gpu_cuts.inc sections 1, 6 "
                "and 8): the GPU timeline (ms a frame), the command lists cut at each kind (one frame in 60), the "
                "costliest draws (one frame in 60 is cut before each of a window of draws) and the detail of the 3 "
                "costliest single draws and of the frame's first 3.\n");
}

static s32 whole_ready(void);

/*
 * A test run's status as the profiler shows it: in the terminal font (DKR_PROF_TERM, port_profile.c term_fit) the
 * mode line (race 12/40 is the progress: no bar), then the stop, the bench row's whole name and what is happening,
 * wrapped to the page; in the readout's own font the three lines cut at 39 characters, with the progress bar.
 */
static void status_text(char *text, s32 size, const char *mode, s32 next, s32 count, s32 ok, s32 bad,
                        const char *line1, const char *bar) {
    char line0[96], cut[2][40];
    s32 pct = count > 0 ? next * 100 / count : 0;
    if (plat_switch("DKR_PROF_TERM", 1)) {
        plat_snprintf(line0, sizeof(line0), "%s %d  race %d/%d  ok %d bad %d", mode, (int) sRun, (int) next + 1,
                      (int) count, (int) ok, (int) bad);
        plat_snprintf(text, size, "%s\n%s", line0, line1);
        return;
    }
    plat_snprintf(line0, sizeof(line0), "%s %d  race %d/%d  ok %d bad %d", mode, (int) sRun, (int) next + 1,
                  (int) count, (int) ok, (int) bad);
    plat_snprintf(cut[0], sizeof(cut[0]), "%s", line0);
    plat_snprintf(cut[1], sizeof(cut[1]), "%s", line1);
    plat_snprintf(text, size, "%s\n%s\n%s\x1b[0m %3d%%", cut[0], cut[1], bar, (int) pct);
}

static const char *mode_name(void) {
    if (sMode == MODE_SWITCH && BENCH_BATCH) {
        static char sName[32];
        s32 i;
        for (i = 0; sBatchInfo[sBatch].label[i] != '\0' && i < (s32) sizeof(sName) - 1; i++) {
            char c = sBatchInfo[sBatch].label[i];
            sName[i] = c >= 'a' && c <= 'z' ? c - 'a' + 'A' : c;
        }
        sName[i] = '\0';
        return sName;
    }
    return sMode == MODE_BENCH    ? "GPU BENCH"
           : sMode == MODE_SWITCH ? (BENCH_60 ? "60 FPS BENCH" : sShort ? "SHELVED SWITCHES" : "SWITCH BENCH")
           : sMode == MODE_QUICK  ? "QUICK TEST"
           : sMode == MODE_BOSS   ? "BOSS FIGHTS"
           : sMode == MODE_WHOLE  ? (sShort ? "WHOLE GAME (SHORT)" : "WHOLE GAME")
                                  : "TEST RUN";
}

static void show_status(void) {
    char text[320];
    char line1[192];
    char bar[160];
    Race *race = &sRaces[sNext < sNumRaces ? sNext : sNumRaces - 1];
    Object *obj = get_racer_object_by_port(PLAYER_ONE);
    LevelHeader *header = level_header();
    const char *what;
    char lap[24];
    s32 i, filled, length;

    if (sNumRaces == 0) {
        return;
    }
    lap[0] = '\0';
    switch (sPhase) {
        case PHASE_LOADING:
            what = "loading";
            break;
        case PHASE_COUNTDOWN:
            what = "countdown";
            break;
        case PHASE_RACING:
            what = lap;
            if (race->kind == STOP_MENUS) {
                plat_snprintf(lap, sizeof(lap), "step %d/%d", (int) sMenuStep + 1, (int) MENU_STEPS);
            } else if (race->kind == STOP_HUB) {
                if (sMode == MODE_SWITCH) {
                    plat_snprintf(lap, sizeof(lap), "held %ds", (int) (sRaceRetraces / 60)); // Bench 28's hub entry
                } else {
                    plat_snprintf(lap, sizeof(lap), "segment %d", (int) sTourSegment + 1);
                }
            } else if (obj != NULL && header != NULL) {
                plat_snprintf(lap, sizeof(lap), "lap %d/%d %d:%02d", obj->racer->lap + 1, header->laps,
                              (int) (sRaceRetraces / 3600), (int) (sRaceRetraces / 60 % 60));
            }
            break;
        case PHASE_FINISHED:
            what = sOutcome;
            break;
        default:
            what = (plat_time_ns() - sPhaseStartNs > 3000000000ULL) ? "(go to the title screen)" : "next";
            break;
    }
    if (is_bench()) {
        plat_snprintf(line1, sizeof(line1), "%s, %s %s", stop_name(race), config_name(race->config), what);
    } else {
        plat_snprintf(line1, sizeof(line1), "%s %s %s %s", sCharacterNames[(s32) race->character], stop_name(race),
                      sVehicleNames[(s32) race->vehicle], what);
    }
    // The progress bar: green for the races done, grey for the rest, with the percentage after it.
    filled = sNext * 32 / sNumRaces;
    length = plat_snprintf(bar, sizeof(bar), "\x1b[42m");
    for (i = 0; i < 32; i++) {
        if (i == filled) {
            length += plat_snprintf(bar + length, sizeof(bar) - length, "\x1b[47m");
        }
        bar[length++] = ' ';
    }
    bar[length] = '\0';
    status_text(text, (s32) sizeof(text), mode_name(), sNext, sNumRaces, sFinished, sProblems, line1, bar);
    prof_set_status(text);
}

/*
 * The longest statuses a run can show (prof_term_check, on the PC), one for each kind of run (which = 0, 1, ...; returns
 * 0 past the last): a bench with the longest row of its list, or a race run with the longest character, stop and
 * vehicle, each with three-digit counts (or a run's usual ones with sample set), the longest stop name ("Snowflake Mountain coins") and the longest "what".
 */
static const char *longest_name(const char *a, const char *b) {
    return strlen(b) > strlen(a) ? b : a;
}

int port_autorun_longest_status(int which, int sample, char *text, int size) {
    static const char *const sWhat = "(go to the title screen)", *const sStop = "Snowflake Mountain coins";
    const char *name = "", *mode;
    char line1[192];
    s32 savedRun = sRun, k;
    switch (which) {
        case 0:
            mode = "SWITCH BENCH";
            name = "all switches together (not the cost rows)";
            for (k = 0; sSwitchesOld3ds[k].name != NULL; k++) {
                name = longest_name(name, sSwitchesOld3ds[k].name);
            }
            for (k = 0; sSwitchesNew3ds[k].name != NULL; k++) {
                name = longest_name(name, sSwitchesNew3ds[k].name);
            }
            break;
        case 1:
            mode = "SHELVED SWITCHES";
            name = "all switches together (not the cost rows)";
            for (k = 0; sSwitchesShelved[k].name != NULL; k++) {
                name = longest_name(name, sSwitchesShelved[k].name);
            }
            for (k = 0; sSwitches60[k].name != NULL; k++) { // (The Old 3DS 60 fps bench: same button, same mode name width)
                name = longest_name(name, sSwitches60[k].name);
            }
            break;
        case 2:
            mode = "GPU BENCH";
            for (k = 0; k < BENCH_CONFIGS; k++) {
                name = longest_name(name, sBenchConfigs[k].name);
            }
            break;
        case 3:
            mode = "WHOLE GAME (SHORT)";
            break;
        default:
            return 0;
    }
    if (which < 3) {
        plat_snprintf(line1, sizeof(line1), "%s, %s %s", sStop, name, sWhat);
    } else {
        const char *character = "", *vehicle = "";
        for (k = 0; k < NUMBER_OF_CHARACTERS; k++) {
            character = longest_name(character, sCharacterNames[k]);
        }
        for (k = 0; k < 3; k++) {
            vehicle = longest_name(vehicle, sVehicleNames[k]);
        }
        plat_snprintf(line1, sizeof(line1), "%s %s %s %s", character, sStop, vehicle, sWhat);
    }
    /* sample: the counts of a run under way, for the PC's preview of the page (bottom_preview.c) */
    sRun = sample ? 1 : 999;
    status_text(text, (s32) size, mode, sample ? 11 : 998, sample ? 42 : 999, sample ? 11 : 999, sample ? 0 : 999,
                line1, "\x1b[42m \x1b[47m ");
    sRun = savedRun;
    return 1;
}

/* P85 (DKR_LOAD_SD_OVERLAP): a level load's end (port_load_end, game thread, the screen still black). */
s32 port_autorun_load_end(void) {
    unsigned long long mark;
    if (!sSdOverlapPending) {
        return FALSE;
    }
    sSdOverlapPending = FALSE;
    mark = plat_time_ns();
    while ((s32) (sSdTarget - sIoDone) > 0) {
        plat_sleep_ns(1000000);
    }
    plat_saves_drain();
    sSdWaitMs = (u32) ((plat_time_ns() - mark) / 1000000ULL);
    port_log("autorun: SD writes ran during the load, %d ms left to wait at its end", (int) sSdWaitMs);
    return TRUE;
}

/*
 * GPU freeze ladder 2, before a race starts: a row that shares a risk (sLadderProof's risk) with a row that locked the
 * console in this run, or that a hang marker of an earlier lock left off, would lock it for the same reason, and each
 * lock is a power-off for the owner. Such rows are recorded as "not raced" (a problem each, so the report shows them)
 * and the run goes on with the next row. Returns nonzero when that ended the run.
 */
static s32 ladder_skip_locked(void) {
    static const char sWhy[] = "not raced: an earlier row with the same risk locked the console";
    if (sMode != MODE_SWITCH || !BENCH_BATCH || sBatch != BATCH_FREEZE_LADDER) {
        return FALSE;
    }
    while (sNext < sNumRaces && (ladder_risk(sRaces[sNext].config) & sLadderLocked) != 0) {
        sRaceRetraces = 0; // (No lap: the results line has no time of the race before)
        sLoadNs = 0;
        record_problem(sWhy);
        record_result(sWhy, 0, NULL);
        sNext++;
    }
    if (sNext >= sNumRaces) {
        port_log("autorun: all %d races done, %d finished, %d problems", (int) sNumRaces, (int) sFinished,
                 (int) sProblems);
        turn_off("finished");
        return TRUE;
    }
    return FALSE;
}

/*
 * Title screen: returns the menu result that starts the next race (as the tracks menu would), or 0. Waits a moment
 * first, so the title screen's own loading is over.
 */
s32 port_autorun_title(void) {
    Race *race;
    if (!port_autorun_active()) {
        return 0;
    }
    if (sPhase == PHASE_LEAVING) {
        set_phase(PHASE_TITLE);
    }
    if (sPhase != PHASE_TITLE) {
        return 0;
    }
    if (++sTitleFrames < 30) {
        return 0;
    }
    if (sMode == MODE_WHOLE && !whole_ready()) {
        sTitleFrames = 30; // A progress report is going out: no race until it is.
        return 0;
    }
    sTitleFrames = 0;
    if (ladder_skip_locked()) {
        return 0; // (No row was left to race: the run is over)
    }
    race = &sRaces[sNext];
    port_log("autorun: race %d/%d: %s, %s, %s", (int) sNext + 1, (int) sNumRaces, stop_name(race),
             sCharacterNames[(s32) race->character], sVehicleNames[(s32) race->vehicle]);
    save_state(sNext);
    if (race->config >= 0) {
        apply_config(race->config); // The renderer switches while the race loads.
    } else {
        lean_apply(); // The lean quick test's and full test's (v34)
    }
    if (plat_switch("DKR_PROF_LEAN", 0)) {
        port_log("autorun: race %d is lean", (int) sNext + 1); // (port/tools/lean_resume_test.py reads this)
    }
    sQuiet = plat_switch("DKR_AUTORUN_QUIET", 1) != 0; // After the row's switches: its old-way row turns it off
    sSdWaitMs = 0;
    sSdOverlapPending = FALSE;
    if (sQuiet && plat_switch("DKR_LOAD_SD_OVERLAP", 1)) {
        // P85: the writes run during the load; its end waits for them (port_autorun_load_end)
        io_release();
        sSdTarget = sIoQueued;
        sSdOverlapPending = TRUE;
    } else if (sQuiet) {
        // P57 A2: the state file (just queued) and anything before it are on the card before the load starts.
        unsigned long long mark = plat_time_ns();
        io_flush();
        plat_saves_drain();
        sSdWaitMs = (u32) ((plat_time_ns() - mark) / 1000000ULL);
        if (plat_time_ns() - mark > 20000000ULL) {
            port_log("autorun: SD writes finished before the load, %d ms", (int) ((plat_time_ns() - mark) / 1000000ULL));
        }
    }
    set_phase(PHASE_LOADING);
    sRaceRetraces = 0;
    sStuckRetraces = 0;
    sBestProgress = -0x10000;
    sDriving = FALSE;
    sUnsticks = 0;
    sUnstuckAt[0] = '\0';
    sLingerRetraces = 0;
    show_status();
    if (race->kind == STOP_MENUS) {
        give_progress(); // So the tracks menu shows every track's preview.
        start_menu_pass();
        return 0; // The title screen stays; the menu pass presses its buttons.
    }
    if (race->kind == STOP_COINS || race->kind == STOP_ARENA || race->kind == STOP_HUB) {
        give_progress();
        return port_autorun_setup_adventure(race->track, race->character, race->vehicle);
    }
    put_back_progress();
    return port_autorun_setup_race(race->track, race->character, race->vehicle);
}

/* DKR_AUTORUN_TIME_TRIAL: the races are time trials (src/menu.c, port_autorun_setup_race). */
s32 port_autorun_time_trial(void) {
    const char *env = plat_getenv("DKR_AUTORUN_TIME_TRIAL");
    return env != NULL && port_atoi(env) != 0;
}

/* Nonzero while the player's kart is driven by the AI. */
static s32 manual_now(void);
s32 port_autorun_drives(void) {
    if (manual_now()) {
        return FALSE;
    }
    // Not in the menus, nor on a hub tour, where the kart is put in each place and turned round instead.
    return sEnabled > 0 && sPhase >= PHASE_LOADING && sPhase <= PHASE_FINISHED &&
           (sNext >= sNumRaces || (sRaces[sNext].kind != STOP_HUB && sRaces[sNext].kind != STOP_MENUS));
}

/* A plain decimal number ("27.86"), as the results file has them. */
static double parse_decimal(const char *text) {
    double value = 0.0, scale = 1.0;
    s32 negative = *text == '-';
    if (negative) {
        text++;
    }
    for (; *text >= '0' && *text <= '9'; text++) {
        value = value * 10 + (*text - '0');
    }
    if (*text == '.') {
        for (text++; *text >= '0' && *text <= '9'; text++) {
            scale /= 10;
            value += (*text - '0') * scale;
        }
    }
    return negative ? -value : value;
}

/* Columns of the short runs' results files that their summaries use. */
enum BenchColumn {
    COL_RUN = 0,
    COL_TRACK = 3,
    COL_CHARACTER = 4,
    COL_OUTCOME = 6,
    COL_RACE_S = 7,
    COL_POSITION = 8,
    COL_FPS = 11,
    COL_PCT_30FPS = 12,
    COL_WORST_FRAME = 15, // ms
    COL_RDP = 20,
    COL_GPU_DRAW = 23,
    COL_AUDIO = 24,
    COL_WORST_GPU = 27,
    COL_LIMIT = 32,
    COL_UNSTICKS = 33,
    COL_EXTRA = 35, // After the test run's unsticks and unstuck_at: "config" (benchmark) or "build" (quick test)
    COL_COUNT,
    COL_AUDIO_GAPS = COL_COUNT, // Only in results written since the sound columns were added (the benchmark: one on).
    COL_PCT_60FPS = COL_COUNT,  // The benchmark's second column of its own.
};
/* The most columns a line has: the benchmark's two, the sound's three, the graphics settings and the frame pacing's
 * four. */
#define MAX_FIELDS (COL_COUNT + 60) // The whole game run has three columns of its own; then the flashes

#define BENCH_MAX_TRACKS 8
#define BENCH_LIMITS 6

typedef struct BenchGroup {
    char track[32];
    char build[40]; // Quick test: the run and its build.
    s32 races;
    double fps, pct30, pct60, rdp, gpu, audio, gaps;
    s32 worstFrame, worstGpu;
    s32 pacedRaces; // Races with the frame pacing columns (results written before they were added have none).
    double low1, paced[4];
    s32 flashes, flashRaces; // Picture flashes (the frame history's watch), in races whose results have the column
    s32 steadyRaces; // Races with the steadiness columns (jitter_ms, pace_changes; 2026-11-06)
    double jitter, paceChanges;
    s32 timelineRaces; // Races with the GPU timeline's columns (gpu_fill_ms, gpu_lists_ms, gpu_copy_ms; 2026-11-07)
    double gpuFill, gpuLists, gpuCopy;
    s32 limits[BENCH_LIMITS]; // races per prof_limit answer (sLimitNames)
    s32 startRaces; // Races with the race start's columns (after the "start" mark; P53, 2026-11-17)
    double startExcess, startWorst;
    // P56: races with the CPU counters measured (after the "pmu" mark; the renderer's core apart, it may be "-"), and
    // with the pictures replaced (after "shown")
    s32 stallRaces[2], shownRaces;
    double stall[2], replaced;
    // P60 A1: races whose counters counted another stall (DKR_PMU 3 data hazard, 4 load/store unit full), apart from
    // the fetch stall above; otherKind 'D' or 'L' (the last race's)
    s32 otherRaces[2];
    double other[2];
    char otherKind;
} BenchGroup;

/* prof_limit's answers: DKR_PROF_CORES=0 (and results written before P54) gives the first three, =1 the GPU and the last
 * three. */
static const char *const sLimitNames[BENCH_LIMITS] = { "GPU",       "renderer CPU",  "game CPU",
                                                       "game core", "renderer core", "retrace" };

/* The switch bench's steadiness cells: the frame to frame change (ms) and the pace changes a race ("-" without). */
static const char *steady_cells(const BenchGroup *g) {
    static char cell[48];
    if (g->steadyRaces == 0) {
        return "- | -";
    }
    plat_snprintf(cell, sizeof(cell), "%.2f | %.0f", g->jitter / g->steadyRaces, g->paceChanges / g->steadyRaces);
    return cell;
}

/* The switch bench's GPU timeline cell: fills / draws / copies, ms a frame ("-" without the columns). */
static const char *timeline_cell(const BenchGroup *g) {
    static char cell[48];
    if (g->timelineRaces == 0) {
        return "-";
    }
    plat_snprintf(cell, sizeof(cell), "%.2f / %.2f / %.2f", g->gpuFill / g->timelineRaces,
                  g->gpuLists / g->timelineRaces, g->gpuCopy / g->timelineRaces);
    return cell;
}

/* P56: the switch bench's CPU cell: the fetch stall % of the game's core / the renderer's (DKR_PMU, "-" without), and the
 * pictures replaced before they reached the screen a race. P60 A1: a row that counted only another stall (DKR_PMU 3 or
 * 4) shows that one instead, marked D (data hazard) or L (load/store unit full), e.g. "D 12.3 / D 4.0". P64: DKR_PMU 5
 * and 6 show the data (T) or instruction (I) micro TLB misses a frame in thousands, e.g. "T 4.1 / T 2.0". */
static const char *cpu_cells(const BenchGroup *g) {
    static char cell[48];
    char a[16], b[16], r[12];
    char *outs[2] = { a, b };
    s32 core;
    for (core = 0; core < 2; core++) {
        if (g->stallRaces[core]) {
            plat_snprintf(outs[core], 16, "%.1f", g->stall[core] / g->stallRaces[core]);
        } else if (g->otherRaces[core]) {
            plat_snprintf(outs[core], 16, "%c %.1f", g->otherKind, g->other[core] / g->otherRaces[core]);
        } else {
            plat_snprintf(outs[core], 16, "-");
        }
    }
    plat_snprintf(r, sizeof(r), g->shownRaces ? "%.0f" : "-", g->shownRaces ? g->replaced / g->shownRaces : 0.0);
    plat_snprintf(cell, sizeof(cell), "%s / %s | %s", a, b, r);
    return cell;
}

/* The switch bench's race start cells: ms the first 90 frames ran over the cap, and the longest ("-" without). */
static const char *start_cells(const BenchGroup *g) {
    static char cell[48];
    if (g->startRaces == 0) {
        return "- | -";
    }
    plat_snprintf(cell, sizeof(cell), "%.0f | %.0f", g->startExcess / g->startRaces, g->startWorst / g->startRaces);
    return cell;
}

/* The switch bench's flashes cell: picture flashes in how many races ("-" for results without the column). */
static const char *flash_cell(const BenchGroup *g) {
    static char cell[32];
    if (g->flashRaces == 0) {
        return "-";
    }
    plat_snprintf(cell, sizeof(cell), "%d in %d", (int) g->flashes, (int) g->flashRaces);
    return cell;
}

static double bench_avg(double sum, s32 count) {
    return count ? sum / count : 0.0;
}

/* A group's frame pacing cells: the 1% low and the share of frames that took one retrace, two, three or more. */
static const char *pacing_cells(const BenchGroup *g) {
    static char text[48];
    if (g->pacedRaces == 0) {
        return "- | -";
    }
    plat_snprintf(text, sizeof(text), "%.1f | %.0f/%.0f/%.0f/%.0f", bench_avg(g->low1, g->pacedRaces),
                  bench_avg(g->paced[0], g->pacedRaces), bench_avg(g->paced[1], g->pacedRaces),
                  bench_avg(g->paced[2], g->pacedRaces), bench_avg(g->paced[3], g->pacedRaces));
    return text;
}

/* Splits a results line into fields in place. Returns the number of fields. */
static s32 split_fields(char *line, const char **fields) {
    s32 numFields = 0;
    char *c;
    fields[numFields++] = line;
    for (c = line; *c && numFields < MAX_FIELDS; c++) {
        if (*c == ',') {
            *c = '\0';
            fields[numFields++] = c + 1;
        }
    }
    return numFields;
}

/*
 * A short run's summary, from the finished races in its results file (so races from before a crash count too), as
 * Markdown. The benchmark: one line per track and render setting, with the GPU time it saves. The quick
 * test: one line per track for the quick test before this one and one for this one, then the difference.
 */
static void bench_summary(char *out, s32 size) {
    static BenchGroup groups[BENCH_MAX_TRACKS][MAX_CONFIGS];
    char path[256];
    char *data, *copy, *line, *next;
    const char *fields[MAX_FIELDS];
    unsigned int dataSize;
    s32 numTracks = 0, length, t, k, i, run, previousRun = 0;
    s32 quick = sMode == MODE_QUICK;

    bzero(groups, sizeof(groups));
    make_path(path, sizeof(path), results_file());
    data = plat_load_file(path, &dataSize);
    if (data == NULL) {
        return;
    }
    // Made into one string, then split into lines and fields in place (twice for the quick test: first to find the
    // run before this one).
    line = plat_malloc(dataSize + 1);
    copy = plat_malloc(dataSize + 1);
    if (line == NULL || copy == NULL) {
        plat_free(line);
        plat_free(copy);
        plat_free(data);
        return;
    }
    bcopy(data, line, dataSize);
    line[dataSize] = '\0';
    bcopy(data, copy, dataSize);
    copy[dataSize] = '\0';
    plat_free(data);
    data = line;
    if (quick) {
        for (line = copy; line != NULL && *line; line = next) {
            next = strchr(line, '\n');
            if (next != NULL) {
                *next++ = '\0';
            }
            if (split_fields(line, fields) < COL_COUNT || !str_equal(fields[COL_OUTCOME], "finished")) {
                continue;
            }
            run = port_atoi(fields[COL_RUN]);
            if (run < sRun && run > previousRun) {
                previousRun = run;
            }
        }
    }
    plat_free(copy);
    for (line = data; line != NULL && *line; line = next) {
        BenchGroup *g;
        s32 numFields, gapsColumn;
        next = strchr(line, '\n');
        if (next != NULL) {
            *next++ = '\0';
        }
        numFields = split_fields(line, fields);
        if (numFields < COL_COUNT || !str_equal(fields[COL_OUTCOME], "finished")) {
            continue; // The header, or a race that didn't finish.
        }
        run = port_atoi(fields[COL_RUN]);
        if (quick) {
            if (run != sRun && (run != previousRun || previousRun == 0)) {
                continue;
            }
            k = run == sRun;
        } else {
            if (run != sRun) {
                continue;
            }
            k = port_atoi(fields[COL_EXTRA]);
            if (k < 0 || k >= config_count() || k >= MAX_CONFIGS) {
                continue;
            }
        }
        for (t = 0; t < numTracks && !str_equal(groups[t][0].track, fields[COL_TRACK]); t++) {}
        if (t == numTracks) {
            if (numTracks == BENCH_MAX_TRACKS) {
                continue;
            }
            numTracks++;
            plat_snprintf(groups[t][0].track, sizeof(groups[t][0].track), "%s", fields[COL_TRACK]);
        }
        g = &groups[t][k];
        if (quick) {
            for (i = 0; fields[COL_EXTRA][i] != '\0' && fields[COL_EXTRA][i] != '\r' && i < 24; i++) {}
            plat_snprintf(g->build, sizeof(g->build), "run %d, %.*s", (int) run, (int) i, fields[COL_EXTRA]);
        }
        g->races++;
        g->fps += parse_decimal(fields[COL_FPS]);
        g->pct30 += parse_decimal(fields[COL_PCT_30FPS]);
        if (!quick && numFields > COL_PCT_60FPS) {
            g->pct60 += parse_decimal(fields[COL_PCT_60FPS]);
        }
        g->rdp += parse_decimal(fields[COL_RDP]);
        g->gpu += parse_decimal(fields[COL_GPU_DRAW]);
        g->audio += parse_decimal(fields[COL_AUDIO]);
        gapsColumn = quick ? COL_AUDIO_GAPS : COL_AUDIO_GAPS + 1;
        g->gaps += numFields > gapsColumn ? port_atoi(fields[gapsColumn]) : 0;
        // The frame pacing, after the sound's columns and the graphics settings.
        if (numFields > gapsColumn + 8) {
            g->pacedRaces++;
            g->low1 += parse_decimal(fields[gapsColumn + 4]);
            for (i = 0; i < 4; i++) {
                g->paced[i] += parse_decimal(fields[gapsColumn + 5 + i]);
            }
        }
        if (numFields > gapsColumn + 9) {
            g->flashRaces++;
            g->flashes += port_atoi(fields[gapsColumn + 9]);
        }
        if (numFields > gapsColumn + 12) {
            g->steadyRaces++;
            g->jitter += parse_decimal(fields[gapsColumn + 11]);
            g->paceChanges += parse_decimal(fields[gapsColumn + 12]);
        }
        if (numFields > gapsColumn + 15) {
            g->timelineRaces++;
            g->gpuFill += parse_decimal(fields[gapsColumn + 13]);
            g->gpuLists += parse_decimal(fields[gapsColumn + 14]);
            g->gpuCopy += parse_decimal(fields[gapsColumn + 15]);
        }
        for (i = COL_COUNT; i + 2 < numFields; i++) {
            if (str_equal(fields[i], "start")) {
                g->startRaces++;
                g->startExcess += parse_decimal(fields[i + 1]);
                g->startWorst += parse_decimal(fields[i + 2]);
                break;
            }
        }
        for (i = COL_COUNT; i + 7 < numFields; i++) {
            if (str_equal(fields[i], "pmu")) {
                // ,pmu,game mcycles,stall %,pmn1 k,render mcycles,stall %,pmn1 k,kind (pmu_cells)
                s32 core;
                // P60 A1: DKR_PMU 3 and 4 count another stall in the same column; kept apart from the fetch stall
                // P64: DKR_PMU 5 and 6 put micro TLB misses (thousands a frame) there, marked T (data) and I
                s32 other = str_equal(fields[i + 7], "datastall") ? 'D'
                            : str_equal(fields[i + 7], "lsufull") ? 'L'
                            : str_equal(fields[i + 7], "dtlb")    ? 'T'
                            : str_equal(fields[i + 7], "itlb")    ? 'I'
                                                                  : 0;
                for (core = 0; core < 2; core++) {
                    if (fields[i + 2 + 3 * core][0] == '-') {
                        continue;
                    }
                    if (other != 0) {
                        g->otherRaces[core]++;
                        g->other[core] += parse_decimal(fields[i + 2 + 3 * core]);
                        g->otherKind = (char) other;
                    } else {
                        g->stallRaces[core]++;
                        g->stall[core] += parse_decimal(fields[i + 2 + 3 * core]);
                    }
                }
                if (i + 9 < numFields && str_equal(fields[i + 8], "shown") && fields[i + 9][0] != '-') {
                    g->shownRaces++;
                    g->replaced += parse_decimal(fields[i + 9]);
                }
                break;
            }
        }
        if (port_atoi(fields[COL_WORST_FRAME]) > g->worstFrame) {
            g->worstFrame = port_atoi(fields[COL_WORST_FRAME]);
        }
        if (port_atoi(fields[COL_WORST_GPU]) > g->worstGpu) {
            g->worstGpu = port_atoi(fields[COL_WORST_GPU]);
        }
        for (i = 0; i < BENCH_LIMITS; i++) {
            if (str_equal(fields[COL_LIMIT], sLimitNames[i])) {
                g->limits[i]++;
            }
        }
    }
    plat_free(data);

    if (quick) {
        if (previousRun == 0) {
            length = plat_snprintf(out, size,
                                   "\n### Quick test (averages of the finished races)\n\n"
                                   "No earlier quick test on this console to compare with; the next one will be.\n\n"
                                   "| track | run, build | races | fps | 1%% low | frames 60/30/20/slower %% | 30 fps | GPU ms "
                                   "| worst GPU | rdp ms | worst frame | limit | audio ms | sound gaps |\n"
                                   "|---|---|--:|--:|--:|--:|--:|--:|--:|--:|--:|---|--:|--:|\n");
        } else {
            length = plat_snprintf(out, size,
                                   "\n### Quick test: run %d against run %d (averages of the finished races)\n\n"
                                   "| track | run, build | races | fps | 1%% low | frames 60/30/20/slower %% | 30 fps | GPU ms "
                                   "| worst GPU | rdp ms | worst frame | limit | audio ms | sound gaps |\n"
                                   "|---|---|--:|--:|--:|--:|--:|--:|--:|--:|--:|---|--:|--:|\n",
                                   (int) sRun, (int) previousRun);
        }
    } else if (sMode == MODE_SWITCH) {
        static const char *const sAaNames[3] = { "off", "4x", "2x" };
        s32 aa = plat_antialias();
        length = plat_snprintf(out, size,
                               "\n### Switches (averages of the finished races)\n\n"
                               "Each switch is flipped by itself; saved is against the usual settings' races. "
                               "Start ms over: how long the first 90 frames after the load ran past the cap (frames "
                               "that missed a retrace); start worst: the longest of them, ms. "
                               "Render settings, the bench's own in every race (see apply_config): %d fps cap, "
                               "anti-aliasing %s, %s, 3D off.\n\n"
                               "| track | switch | races | fps | 1%% low | frames 60/30/20/slower %% | 30 fps | 60 fps | GPU ms "
                               "| GPU saved | rdp ms | rdp saved | worst GPU | worst frame | frame to frame ms "
                               "| pace changes | limit | flashes | GPU fills / draws / copies ms | start ms over | start worst "
                               "| fetch stall %% game / renderer | pictures replaced |\n"
                               "|---|---|--:|--:|--:|--:|--:|--:|--:|--:|--:|--:|--:|--:|--:|--:|---|--:|--:|--:|--:|--:|--:|\n",
                               60 / plat_frame_retraces(), aa >= 0 && aa < 3 ? sAaNames[aa] : "?",
                               plat_old_3ds() ? "the N64's 4:3, 400 pixels"
                                              : "Balanced widescreen, 800 pixels (the 4x setting, drawn as 2x there), "
                                                "colour boost");
    } else {
        length = plat_snprintf(out, size,
                               "\n### Render settings (averages of the finished races)\n\n"
                               "GPU saved is against the first setting, %s.\n\n"
                               "| track | settings | races | fps | 1%% low | frames 60/30/20/slower %% | 30 fps | 60 fps | GPU ms "
                               "| GPU saved | worst GPU | rdp ms | worst frame | limit | audio ms | sound gaps |\n"
                               "|---|---|--:|--:|--:|--:|--:|--:|--:|--:|--:|--:|--:|---|--:|--:|\n",
                               sBenchConfigs[0].name);
    }
    if (!quick) {
        for (t = 0; t < numTracks; t++) {
            for (k = 0; k < config_count() && k < MAX_CONFIGS; k++) {
                BenchGroup *g = &groups[t][k], *base = &groups[t][0];
                s32 limit = 0;
                if (g->races == 0) {
                    continue;
                }
                for (i = 1; i < BENCH_LIMITS; i++) {
                    if (g->limits[i] > g->limits[limit]) {
                        limit = i;
                    }
                }
                if (length >= size) {
                    return;
                }
                if (sMode == MODE_SWITCH) {
                    length += plat_snprintf(
                        out + length, size - length,
                        "| %s | %s | %d | %.1f | %s | %.0f%% | %.0f%% | %.1f | %s%.1f | %.1f | %s%.1f | %d | %d | %s | %s | %s | %s | %s | %s |\n",
                        groups[t][0].track, config_name(k), (int) g->races, bench_avg(g->fps, g->races),
                        pacing_cells(g), bench_avg(g->pct30, g->races), bench_avg(g->pct60, g->races), bench_avg(g->gpu, g->races),
                        base->races ? "" : "?",
                        base->races ? bench_avg(base->gpu, base->races) - bench_avg(g->gpu, g->races) : 0.0,
                        bench_avg(g->rdp, g->races), base->races ? "" : "?",
                        base->races ? bench_avg(base->rdp, base->races) - bench_avg(g->rdp, g->races) : 0.0,
                        (int) g->worstGpu, (int) g->worstFrame, steady_cells(g), sLimitNames[limit], flash_cell(g),
                        timeline_cell(g), start_cells(g), cpu_cells(g));
                    continue;
                }
                length += plat_snprintf(
                    out + length, size - length,
                    "| %s | %s | %d | %.1f | %s | %.0f%% | %.0f%% | %.1f | %s%.1f | %d | %.1f | %d | %s | %.2f | %.0f |\n",
                    groups[t][0].track, config_name(k), (int) g->races, bench_avg(g->fps, g->races),
                    pacing_cells(g), bench_avg(g->pct30, g->races), bench_avg(g->pct60, g->races), bench_avg(g->gpu, g->races),
                    base->races ? "" : "?",
                    base->races ? bench_avg(base->gpu, base->races) - bench_avg(g->gpu, g->races) : 0.0,
                    (int) g->worstGpu, bench_avg(g->rdp, g->races), (int) g->worstFrame, sLimitNames[limit],
                    bench_avg(g->audio, g->races), g->gaps);
            }
        }
        return;
    }
    for (t = 0; t < numTracks; t++) {
        for (k = 0; k < 2; k++) {
            BenchGroup *g = &groups[t][k];
            s32 limit = 0;
            if (g->races == 0) {
                continue;
            }
            for (i = 1; i < BENCH_LIMITS; i++) {
                if (g->limits[i] > g->limits[limit]) {
                    limit = i;
                }
            }
            if (length >= size) {
                return;
            }
            length += plat_snprintf(out + length, size - length,
                                    "| %s | %s | %d | %.1f | %s | %.0f%% | %.1f | %d | %.1f | %d | %s | %.2f | %.0f |\n",
                                    groups[t][0].track, g->build, (int) g->races,
                                    bench_avg(g->fps, g->races), pacing_cells(g), bench_avg(g->pct30, g->races),
                                    bench_avg(g->gpu, g->races), (int) g->worstGpu, bench_avg(g->rdp, g->races),
                                    (int) g->worstFrame, sLimitNames[limit], bench_avg(g->audio, g->races),
                                    g->gaps);
        }
    }
    for (t = 0; t < numTracks && length < size; t++) {
        BenchGroup *off = &groups[t][0], *on = &groups[t][1];
        if (off->races == 0 || on->races == 0) {
            continue;
        }
        length += plat_snprintf(out + length, size - length,
                                "%s%s: %+.1f fps, 30 fps on %+.0f%% of frames, GPU %+.1f ms, rdp %+.1f ms, worst "
                                "frame %+d ms, audio %+.2f ms",
                                t == 0 ? "\n" : "", groups[t][0].track,
                                bench_avg(on->fps, on->races) - bench_avg(off->fps, off->races),
                                bench_avg(on->pct30, on->races) - bench_avg(off->pct30, off->races),
                                bench_avg(on->gpu, on->races) - bench_avg(off->gpu, off->races),
                                bench_avg(on->rdp, on->races) - bench_avg(off->rdp, off->races),
                                (int) (on->worstFrame - off->worstFrame),
                                bench_avg(on->audio, on->races) - bench_avg(off->audio, off->races));
        if (length < size && off->pacedRaces > 0 && on->pacedRaces > 0) {
            length += plat_snprintf(out + length, size - length, ", 1%% low %+.1f fps, frames slower than 30 fps %+.0f%%",
                                    bench_avg(on->low1, on->pacedRaces) - bench_avg(off->low1, off->pacedRaces),
                                    bench_avg(on->paced[2] + on->paced[3], on->pacedRaces) -
                                        bench_avg(off->paced[2] + off->paced[3], off->pacedRaces));
        }
        if (length < size) {
            length += plat_snprintf(out + length, size - length, ".\n");
        }
    }
}

/* The boss fights' summary: one line per race of this run, from its results file, as Markdown. */
static void boss_summary(char *out, s32 size) {
    char path[256];
    char *data, *text, *line, *next;
    const char *fields[MAX_FIELDS];
    unsigned int dataSize;
    s32 length;

    make_path(path, sizeof(path), results_file());
    data = plat_load_file(path, &dataSize);
    if (data == NULL) {
        return;
    }
    text = plat_malloc(dataSize + 1);
    if (text == NULL) {
        plat_free(data);
        return;
    }
    bcopy(data, text, dataSize);
    text[dataSize] = '\0';
    plat_free(data);
    length = plat_snprintf(out, size,
                           "\n### Boss fights\n\n| boss | character | outcome | time s | place | fps | 30 fps | worst frame "
                           "| unsticks |\n|---|---|---|--:|--:|--:|--:|--:|--:|\n");
    for (line = text; line != NULL && *line && length < size; line = next) {
        next = strchr(line, '\n');
        if (next != NULL) {
            *next++ = '\0';
        }
        if (split_fields(line, fields) < COL_COUNT || port_atoi(fields[COL_RUN]) != sRun) {
            continue; // The header, or an earlier run.
        }
        length += plat_snprintf(out + length, size - length, "| %s | %s | %s | %s | %s | %s | %s%% | %s | %s |\n",
                                fields[COL_TRACK], fields[COL_CHARACTER], fields[COL_OUTCOME], fields[COL_RACE_S],
                                fields[COL_POSITION], fields[COL_FPS], fields[COL_PCT_30FPS],
                                fields[COL_WORST_FRAME], fields[COL_UNSTICKS]);
    }
    plat_free(text);
}

/* The whole game run's own columns, after the common ones, then the sound's, the graphics and the frame pacing's. */
enum WholeColumn {
    WCOL_STOP = COL_EXTRA,
    WCOL_PART,
    WCOL_BUILD,
    WCOL_GAPS,
    WCOL_DROPS,
    WCOL_SOUND,
    WCOL_GRAPHICS,
    WCOL_LOW1,
    WCOL_PACED60,
    WCOL_PACED30,
    WCOL_PACED20,
    WCOL_PACED_SLOWER,
    WCOL_COUNT
};

/* This run's results file, as text to split (plat_free it), or NULL. */
static char *load_results(void) {
    char path[256];
    char *data, *text;
    unsigned int dataSize;
    io_flush();
    make_path(path, sizeof(path), results_file());
    data = plat_load_file(path, &dataSize);
    if (data == NULL) {
        return NULL;
    }
    text = plat_malloc(dataSize + 1);
    if (text != NULL) {
        bcopy(data, text, dataSize);
        text[dataSize] = '\0';
    }
    plat_free(data);
    return text;
}

/* The next line of this run with its fields, or FALSE at the end. *cursor walks the text. */
static s32 next_run_line(char **cursor, const char **fields) {
    while (*cursor != NULL && **cursor) {
        char *line = *cursor;
        char *next = strchr(line, '\n');
        if (next != NULL) {
            *next++ = '\0';
        }
        *cursor = next;
        if (split_fields(line, fields) >= WCOL_COUNT && port_atoi(fields[COL_RUN]) == sRun) {
            return TRUE;
        }
    }
    return FALSE;
}

/* The stops from..to-1 of this run, one row each, as Markdown. Returns the length written. */
static s32 whole_table(char *out, s32 size, s32 from, s32 to) {
    const char *fields[MAX_FIELDS];
    char *text = load_results(), *cursor = text;
    s32 length, number;
    if (text == NULL) {
        return 0;
    }
    length = plat_snprintf(out, size,
                           "| # | stop | character, vehicle | outcome | s | fps | 1%% low | frames 60/30/20/slower %% "
                           "| limit | worst ms | hitches |\n|--:|---|---|---|--:|--:|--:|---|---|--:|--:|\n");
    while (length < size && next_run_line(&cursor, fields)) {
        number = port_atoi(fields[1]);
        if (number <= from || number > to) {
            continue;
        }
        length += plat_snprintf(out + length, size - length,
                                "| %d | %s | %s, %s | %s | %s | %s | %s | %s/%s/%s/%s | %s | %s | %s |\n", (int) number,
                                fields[COL_TRACK], fields[COL_CHARACTER], fields[5], fields[COL_OUTCOME],
                                fields[COL_RACE_S], fields[COL_FPS], fields[WCOL_LOW1], fields[WCOL_PACED60],
                                fields[WCOL_PACED30], fields[WCOL_PACED20], fields[WCOL_PACED_SLOWER], fields[COL_LIMIT],
                                fields[COL_WORST_FRAME], fields[16]);
    }
    plat_free(text);
    return length < size ? length : size - 1;
}

/* Every part of this run so far: stops, how many went wrong, the average fps, the lowest 1% low and where, and the
 * stops with the lowest 1% lows. Returns the length written. */
#define WHOLE_WORST 10
static s32 whole_parts(char *out, s32 size) {
    const char *fields[MAX_FIELDS];
    char *text = load_results(), *cursor = text;
    struct {
        s32 stops, bad, timed;
        double fps, low;
        char lowStop[48];
    } parts[STOP_KINDS];
    struct {
        double low;
        char text[96];
    } worst[WHOLE_WORST];
    s32 numWorst = 0, length, k, i;
    if (text == NULL) {
        return 0;
    }
    bzero(parts, sizeof(parts));
    while (next_run_line(&cursor, fields)) {
        double fps = parse_decimal(fields[COL_FPS]), low = parse_decimal(fields[WCOL_LOW1]);
        for (k = 0; k < STOP_KINDS && !str_equal(fields[WCOL_STOP], sStopKindNames[k]); k++) {}
        if (k == STOP_KINDS) {
            continue;
        }
        parts[k].stops++;
        parts[k].bad += !outcome_ok(fields[COL_OUTCOME]);
        if (fps <= 0.0) {
            continue;
        }
        parts[k].timed++;
        parts[k].fps += fps;
        if (low > 0.0 && (parts[k].low == 0.0 || low < parts[k].low)) {
            parts[k].low = low;
            plat_snprintf(parts[k].lowStop, sizeof(parts[k].lowStop), "%s", fields[COL_TRACK]);
        }
        if (low > 0.0) {
            for (i = numWorst; i > 0 && worst[i - 1].low > low; i--) {
                if (i < WHOLE_WORST) {
                    worst[i] = worst[i - 1];
                }
            }
            if (i < WHOLE_WORST) {
                worst[i].low = low;
                plat_snprintf(worst[i].text, sizeof(worst[i].text), "%s (%s, %s): %.1f fps, limit %s", fields[COL_TRACK],
                              fields[COL_CHARACTER], fields[5], fps, fields[COL_LIMIT]);
                if (numWorst < WHOLE_WORST) {
                    numWorst++;
                }
            }
        }
    }
    plat_free(text);
    length = plat_snprintf(out, size, "| part | stops | problems | average fps | lowest 1%% low |\n|---|--:|--:|--:|---|\n");
    for (k = 0; k < STOP_KINDS && length < size; k++) {
        if (parts[k].stops == 0) {
            continue;
        }
        length += plat_snprintf(out + length, size - length, "| %s | %d | %d | %.1f | %.1f %s |\n", sPartNames[k],
                                (int) parts[k].stops, (int) parts[k].bad,
                                parts[k].timed ? parts[k].fps / parts[k].timed : 0.0, parts[k].low, parts[k].lowStop);
    }
    if (numWorst > 0 && length < size) {
        length += plat_snprintf(out + length, size - length, "\nLowest 1%% lows so far:\n\n");
        for (i = 0; i < numWorst && length < size; i++) {
            length += plat_snprintf(out + length, size - length, "%d. **%.1f** %s\n", (int) i + 1, worst[i].low,
                                    worst[i].text);
        }
    }
    return length < size ? length : size - 1;
}

static const char *whole_title(void) {
    return sShort ? "whole game (short)" : "whole game";
}

/*
 * GPU freeze ladder 2's answer, first in its report: every row with what became of its lap in this run, from the
 * results file (so a row whose lap locked the console in an earlier start is there too). Returns the length written.
 */
static s32 ladder_summary(char *out, s32 size) {
    static char outcomes[ARRAY_COUNT(sSwitchesFreezeLadder)][128]; // (the usual lap, then the rows)
    const char *fields[MAX_FIELDS];
    char *text = load_results(), *line, *next;
    s32 length, k, bad = 0, done = 0;
    bzero(outcomes, sizeof(outcomes));
    for (line = text; line != NULL && *line; line = next) {
        next = strchr(line, '\n');
        if (next != NULL) {
            *next++ = '\0';
        }
        if (split_fields(line, fields) < COL_COUNT || port_atoi(fields[COL_RUN]) != sRun) {
            continue; // The header, or another run
        }
        k = port_atoi(fields[COL_EXTRA]);
        if (k >= 0 && k <= sBatchCount && k < (s32) ARRAY_COUNT(outcomes)) {
            plat_snprintf(outcomes[k], sizeof(outcomes[k]), "%s", fields[COL_OUTCOME]);
        }
    }
    plat_free(text);
    length = plat_snprintf(out, size, "\n### GPU freeze ladder 2\n\n| row | lap |\n|---|---|\n");
    for (k = 0; k <= sBatchCount && k < (s32) ARRAY_COUNT(outcomes) && length < size; k++) {
        const char *o = outcomes[k];
        char cell[160];
        if (o[0] == '\0') {
            plat_snprintf(cell, sizeof(cell), "not raced yet");
        } else if (str_equal(o, "finished")) {
            plat_snprintf(cell, sizeof(cell), "%s",
                          k == 0 ? "finished" : "passed: its shader drew and the lap finished");
        } else if (str_equal(o, "crash_or_closed") || str_equal(o, "hang")) {
            plat_snprintf(cell, sizeof(cell), "**LOCKED** (or the console was closed)");
        } else {
            plat_snprintf(cell, sizeof(cell), "**%s**", o);
        }
        done += o[0] != '\0' && !str_starts(o, "not raced");
        bad += o[0] != '\0' && !str_equal(o, "finished");
        length += plat_snprintf(out + length, size - length, "| %s | %s |\n", config_name(k), cell);
    }
    if (length < size) {
        length += plat_snprintf(out + length, size - length,
                                "\n%d of %d laps raced, %d rows not passed (locked, not tested or not raced). Rows 1, "
                                "2 and 4 to 7 passing: the full switch in citro3d's order is safe on this console "
                                "(row 1 written once, the others twice). Rows 9 to 11: the sprite geometry shader "
                                "with the guard. Row 12 is run 50's way and may lock. After a lock the rows that "
                                "share its risk are not raced.\n",
                                (int) done, (int) sBatchCount + 1, (int) bad);
    }
    return length < size ? length : size - 1;
}

/* A progress report of the whole game run: the stops from..to-1, under heading, and the run so far. */
static void send_progress(s32 from, s32 to, const char *heading) {
    char title[128];
    static char summary[8192];
    s32 length;
    plat_snprintf(title, sizeof(title), "[3DS test run] %s run %d: %d of %d stops, %d problems (in progress)",
                  whole_title(), (int) sRun, (int) (sFinished + sProblems), (int) sNumRaces, (int) sProblems);
    length = plat_snprintf(summary, sizeof(summary),
                           "Whole game run %d%s in progress: %d of %d stops done, %d fine, %d with problems. "
                           "Next: %s.\n\n### %s (stops %d to %d)\n\n",
                           (int) sRun, sShort ? " (short)" : "", (int) (sFinished + sProblems), (int) sNumRaces,
                           (int) sFinished, (int) sProblems, to < sNumRaces ? sPartNames[(s32) sRaces[to].kind] : "the end",
                           heading, (int) from + 1, (int) to);
    length += whole_table(summary + length, 4096, from, to);
    if (length < (s32) sizeof(summary) - 1500) {
        length += plat_snprintf(summary + length, sizeof(summary) - length, "\n### The run so far\n\n");
        length += whole_parts(summary + length, 1400);
    }
    if (length < (s32) sizeof(summary) - 1200) {
        length += hitch_summary(summary + length, 1200);
    }
    if (length < (s32) sizeof(summary) - 512) {
        draw_mix_summary(summary + length, sizeof(summary) - length);
    }
    port_log("autorun: progress report after stop %d", (int) to);
    plat_status("%s: report after %d of %d stops", port_text(sModes[sMode].name), (int) to, (int) sNumRaces);
    plat_send_test_update(title, summary, PLAT_RESULTS_PROGRESS);
}

/*
 * The whole game run, at the title screen before each stop: as a part ends (and at least every
 * DKR_AUTORUN_REPORT_MINUTES), the part's hook runs and its progress report goes out; the next stop waits until the
 * report is out (or REPORT_WAIT_SECONDS), so no race is measured while the network is busy. Returns TRUE when the next
 * stop may start.
 */
static s32 whole_ready(void) {
    unsigned long long now = plat_time_ns();
    const char *env;
    s32 minutes, partEnd, timed, from, start;
    if (sReportWaitNs != 0) {
        if (plat_test_results_busy() && now - sReportWaitNs < REPORT_WAIT_SECONDS * 1000000000ULL) {
            return FALSE;
        }
        sReportWaitNs = 0;
        return TRUE;
    }
    if (sNext == 0 || sNext >= sNumRaces || sReportedAt == sNext) {
        return TRUE;
    }
    env = plat_getenv("DKR_AUTORUN_REPORT_MINUTES");
    minutes = env != NULL ? port_atoi(env) : 30;
    partEnd = sRaces[sNext].kind != sRaces[sNext - 1].kind;
    timed = minutes > 0 && now - sLastReportNs >= (unsigned long long) minutes * 60 * 1000000000ULL;
    if (!partEnd && !timed) {
        return TRUE;
    }
    for (start = sNext - 1; start > 0 && sRaces[start - 1].kind == sRaces[sNext - 1].kind; start--) {}
    from = (!partEnd && sReportedAt > start) ? sReportedAt : start;
    if (partEnd) {
        port_autorun_section_done(sPartNames[(s32) sRaces[sNext - 1].kind]);
    }
    {
        char heading[64];
        plat_snprintf(heading, sizeof(heading), "%s%s", sPartNames[(s32) sRaces[sNext - 1].kind],
                      partEnd ? "" : " so far");
        send_progress(from, sNext, heading);
    }
    sReportedAt = sNext;
    sLastReportNs = now;
    sReportWaitNs = now;
    save_state(-1);
    return FALSE;
}

/* Sends the results so far as a GitHub issue (when bug reports are set up), and says so on the bottom screen. */
static void send_results(const char *why) {
    char title[128];
    static char summary[8192];
    s32 length;
    io_flush(); // The summaries and the attached files read the results back.
    plat_snprintf(title, sizeof(title), "[3DS test run] %s%s%s%srun %d: %d of %d races, %d problems (%s)",
                  sLeanRun ? "lean " : "", BENCH_BATCH ? sBatchInfo[sBatch].label : "", BENCH_BATCH ? " " : "",
                  sMode == MODE_BENCH    ? "GPU benchmark "
                  : sMode == MODE_SWITCH ? (BENCH_60 ? "60 fps bench " : sShort ? "shelved switches " : "switch bench ")
                  : sMode == MODE_QUICK  ? "quick test "
                  : sMode == MODE_BOSS  ? "boss fights "
                  : sMode == MODE_WHOLE ? (sShort ? "whole game (short) " : "whole game ")
                                        : "",
                  (int) sRun, (int) (sFinished + sProblems), (int) sNumRaces,
                  (int) sProblems, why);
    length = plat_snprintf(summary, sizeof(summary),
                           "%s %d %s after %d of %d races: %d finished, %d with problems.\n"
                           "Average frame rate of the races finished since the game started: %.1f fps (%d races).\n",
                           sMode == MODE_BENCH    ? "GPU benchmark run"
                           : sMode == MODE_SWITCH ? (BENCH_60 ? "Old 3DS 60 fps bench run" : sShort ? "Shelved switches bench run" : "Switch bench run")
                           : sMode == MODE_QUICK  ? "Quick test run"
                           : sMode == MODE_BOSS  ? "Boss fights run"
                           : sMode == MODE_WHOLE ? "Whole game run"
                                                 : "Run",
                           (int) sRun, why,
                           (int) (sFinished + sProblems), (int) sNumRaces, (int) sFinished, (int) sProblems,
                           sFpsCount ? sFpsSum / sFpsCount : 0.0, (int) sFpsCount);
    if (length > 0 && length < (s32) sizeof(summary)) {
        length += plat_snprintf(summary + length, sizeof(summary) - length,
                                "Graphics when sent: anti-aliasing %s, %d fps cap, render ahead %d "
                                "(each race's are in the results file's graphics column).\n",
                                aa_label(), 60 / plat_frame_retraces(),
                                plat_render_ahead());
    }
    if (length > 0 && length < (s32) sizeof(summary) && (gfxb_mtx2_left_off() != NULL || sKitZeroRaces > 0)) {
        // 2026-12-07 (Confirm bench run 99): said at the top, not found later in log.txt
        const char *file = gfxb_mtx2_left_off();
        length += plat_snprintf(summary + length, sizeof(summary) - length,
                                "**Two-matrix shader left off (%s)**: %d kart kit races since the game started drew no "
                                "kit karts.\n",
                                file != NULL ? file : "no hang marker", (int) sKitZeroRaces);
    }
    if (length > 0 && length < (s32) sizeof(summary) - 2048 && sMode == MODE_SWITCH && BENCH_BATCH &&
        sBatch == BATCH_FREEZE_LADDER) {
        length += ladder_summary(summary + length, 2048); // First: the tables below are often cut short
    }
    if (length > 0 && length < (s32) sizeof(summary) && sSumFrames > 0) {
        // Steadiness and what adaptive anti-aliasing did, which the frame rate alone hides (2026-11-06: #430 drew
        // most of its frames without anti-aliasing at a steady 60).
        length += plat_snprintf(summary + length, sizeof(summary) - length,
                                "Frame steadiness: frame to frame change %.2f ms on average, pace changes (60/30/20 fps) "
                                "%.1f a minute.\n",
                                sSumJitterMs / (double) sSumFrames,
                                sSumPaceChanges * 60.0 / ((double) sSumFrames / (60.0 / plat_frame_retraces())));
    }
    if (length > 0 && length < (s32) sizeof(summary)) {
        if (sSumAaFrames > 0) {
            length += plat_snprintf(summary + length, sizeof(summary) - length,
                                    "Adaptive anti-aliasing: **%d%% of its frames at the low resolution** "
                                    "(aa_low_pct column per race).\n",
                                    (int) (sSumAaLow * 100 / sSumAaFrames));
        } else {
            length += plat_snprintf(summary + length, sizeof(summary) - length,
                                    "Adaptive anti-aliasing: not in use.\n");
        }
    }
    if (length > 0 && length < (s32) sizeof(summary) - 2048) {
        // Kept to 2 KB, so the mode's own tables below still fit.
        length += hitch_summary(summary + length, 2048);
    }
    if (sMode == MODE_WHOLE && length > 0 && length < (s32) sizeof(summary)) {
        length += plat_snprintf(summary + length, sizeof(summary) - length, "\n### Every part\n\n");
        if (sReportedAt < sNext && sNext > 0 && length < (s32) sizeof(summary) - 3000) {
            // The stops since the last progress report, which no report has listed yet.
            s32 from = sReportedAt > 0 ? sReportedAt : 0, to = sNext < sNumRaces ? sNext + 1 : sNumRaces;
            length += whole_parts(summary + length, 1600);
            length += plat_snprintf(summary + length, sizeof(summary) - length,
                                    "\n### Since the last report (stops %d to %d)\n\n", (int) from + 1, (int) to);
            whole_table(summary + length, sizeof(summary) - length - 512, from, to);
        } else {
            whole_parts(summary + length, sizeof(summary) - length);
        }
    } else if (sMode == MODE_BOSS && length > 0 && length < (s32) sizeof(summary)) {
        boss_summary(summary + length, sizeof(summary) - length);
    } else if (sMode != MODE_FULL && length > 0 && length < (s32) sizeof(summary)) {
        if (sMode == MODE_SWITCH && length < (s32) sizeof(summary) - 4096) {
            // Before the switch table, which is often cut short (2026-11-17: the uncapped rows' answer first).
            length += core_summary(summary + length, 3072);
        }
        bench_summary(summary + length, sizeof(summary) - length);
    }
    length = (s32) strlen(summary);
    if (length < (s32) sizeof(summary) - 512) {
        draw_mix_summary(summary + length, sizeof(summary) - length);
    }
    plat_status("%s %s: %d races, %d problems", port_text(sModes[sMode].name), port_text(why), (int) (sFinished + sProblems), (int) sProblems);
    plat_send_test_update(title, summary, sMode == MODE_WHOLE ? PLAT_RESULTS_FINAL : PLAT_RESULTS_NEW);
}

/* Ends the test run: saves are written again and the profiler goes away (unless DKR_PROFILE or its button is on). */
static void turn_off(const char *why) {
    if (sMode == MODE_WHOLE) {
        put_back_progress();
        menu_release();
        if (sNext > 0 && sNext <= sNumRaces) {
            port_autorun_section_done(sPartNames[(s32) sRaces[sNext - 1].kind]);
        }
    }
    send_results(why);
    sEnabled = 0;
    sInitialised = FALSE;
    set_phase(PHASE_OFF);
    save_state(-1);
    if (is_bench()) {
        apply_config(-1); // Back to the player's settings.
    }
    sLeanRun = 0;
    batch_select(0);
    plat_override_switch("DKR_PROF_LEAN", 0); // Frame history back for bug reports
    sMode = MODE_FULL;
    prof_set_status(NULL);
}

/* Called in races: nonzero asks the game to quit to the title screen. */
s32 port_autorun_quit_race(void) {
    if (sQuitPending) {
        sQuitPending = FALSE;
        return TRUE;
    }
    if (sEnabled > 0 && sPhase == PHASE_FINISHED &&
        sLingerRetraces >= linger_seconds() * 60) {
        set_phase(PHASE_LEAVING);
        sNext++;
        if (sNext >= sNumRaces) {
            if (plat_getenv("DKR_AUTORUN_LOOP") != NULL) {
                send_results("finished");
                sNext = 0;
                sRun++;
                sFinished = 0;
                sProblems = 0;
            } else {
                port_log("autorun: all %d races done, %d finished, %d problems", (int) sNumRaces, (int) sFinished,
                         (int) sProblems);
                turn_off("finished");
                return TRUE;
            }
        }
        save_state(-1);
        show_status();
        return TRUE;
    }
    return FALSE;
}

/*
 * 2026-12-07 (Confirm bench run 99): a kart kit bench race (Bench 24, Bench 32, the Confirm bench) that finished with
 * the kit on but drew no kit karts measured the old kart draws, not the kit; a problem, not a result. Most likely a
 * hang marker left the two-matrix shader off (gfxb_mtx2_left_off names its file). Returns the outcome to record.
 */
static const char *kit_race_problem(const char *outcome);

/*
 * 2026-12-13 (Bench 33 run 108): a bench race with the kart page on (DKR_KART_PAGE or its check) that finished
 * without one kart drawn from a page measured the usual draws, and its check compared nothing: a problem, not a
 * result. Says why: pages that found no memory, karts with nothing a page can hold.
 */
static const char *page_race_problem(const char *outcome) {
    static char text[160];
    if (!str_equal(outcome, "finished") || sMode != MODE_SWITCH ||
        // (the batches whose races draw kit karts with the usual settings, as kit_race_problem's: the page is the Old
        // 3DS's usual since Bench 33 run 113)
        (sBatch != BATCH_KART_KIT && sBatch != BATCH_KART_DETAIL && sBatch != BATCH_CONFIRM &&
         sBatch != BATCH_KART_PAGE && sBatch != BATCH_STEREO3D && sBatch != BATCH_AUDIT && sBatch != BATCH_SHADERS &&
         sBatch != BATCH_SQUEEZE && sBatch != BATCH_3D_ALL && sBatch != BATCH_TEXT_CHECK &&
         sBatch != BATCH_CORE1) ||
        (plat_switch("DKR_KART_PAGE", PLAT_KART_PAGE_DEFAULT()) == 0 &&
         (!PLAT_DEBUG_TOOLS || plat_switch("DKR_KART_PAGE_CHECK", 0) == 0)) ||
        plat_switch("DKR_KART_KIT", PLAT_KART_KIT_DEFAULT()) == 0 ||
        gPlatCounters[PLAT_COUNTER_KIT_KARTS] == sKitKartsStart ||
        gPlatCounters[PLAT_COUNTER_KIT_PAGED] != sKitPageStart[0]) {
        return outcome;
    }
    // (since the race's load: its pages are tried at the karts' first draws, before the race starts)
    plat_snprintf(text, sizeof(text), "kart page drew no karts: %u pages had no memory, %u karts nothing to page",
                  (unsigned) (gPlatCounters[PLAT_COUNTER_KIT_PAGE_NOMEM] - gPortKitPageLoad[0]),
                  (unsigned) (gPlatCounters[PLAT_COUNTER_KIT_PAGE_EMPTY] - gPortKitPageLoad[1]));
    return text;
}

static const char *kit_race_problem(const char *outcome) {
    static char text[160];
    const char *file;
    if (!str_equal(outcome, "finished") || sMode != MODE_SWITCH ||
        (sBatch != BATCH_KART_KIT && sBatch != BATCH_KART_DETAIL && sBatch != BATCH_CONFIRM &&
         sBatch != BATCH_KART_PAGE && sBatch != BATCH_STEREO3D && sBatch != BATCH_AUDIT && sBatch != BATCH_SHADERS &&
         sBatch != BATCH_SQUEEZE && sBatch != BATCH_3D_ALL && sBatch != BATCH_TEXT_CHECK &&
         sBatch != BATCH_CORE1) ||
        plat_switch("DKR_KART_KIT", PLAT_KART_KIT_DEFAULT()) == 0 ||
        gPlatCounters[PLAT_COUNTER_KIT_KARTS] != sKitKartsStart) {
        return outcome;
    }
    sKitZeroRaces++;
    file = gfxb_mtx2_left_off();
    if (file != NULL) {
        plat_snprintf(text, sizeof(text), "kit drew no karts: two-matrix shader left off (%s)", file);
    } else {
        plat_snprintf(text, sizeof(text), "kit drew no karts");
    }
    return text;
}

/*
 * GPU freeze ladder 2: a row's lap counts only when its shader drew (Bench 15's sprite GS rows "passed" with every
 * batch left to the CPU). Returns the outcome to record: a finished ladder race whose settings did not read back at the
 * row's values, or whose proof counter (sLadderProof) did not move in the race, is "not tested: ...", a problem, with
 * the hang marker that left the shader off when there is one (gfxb_shader_left_off). The counts go to the log.
 * No commas in the text: it is a cell of the results file.
 */
static const char *ladder_race_problem(const char *outcome) {
    static char text[160];
    u32 d[LADDER_COUNTS];
    s32 c, k, config = sRaces[sNext].config;
    if (sMode != MODE_SWITCH || !BENCH_BATCH || sBatch != BATCH_FREEZE_LADDER) {
        return outcome;
    }
    for (c = 0; c < LADDER_COUNTS; c++) {
        d[c] = gPlatCounters[sLadderCounters[c]] - sLadderStart[c];
    }
    port_log("freeze ladder: %s (%s): %u full program switches; switches to the slim track program %u, wave %u, "
             "two-matrix %u; %u sprite table draws, %u sprite GS batches, %u sprite point batches by the CPU",
             config_name(config), outcome, (unsigned) d[LADDER_FULL], (unsigned) d[LADDER_SLIM],
             (unsigned) d[LADDER_WAVES], (unsigned) d[LADDER_MTX2], (unsigned) d[LADDER_TABLE], (unsigned) d[LADDER_GS],
             (unsigned) d[LADDER_POINTS]);
    if (!str_equal(outcome, "finished") || config < 1) {
        return outcome; // (the usual settings' lap needs no proof; a race that did not finish has its own outcome)
    }
    if (config > sBatchCount || sBatchCount != (s32) ARRAY_COUNT(sLadderProof)) {
        plat_snprintf(text, sizeof(text), "not tested: the ladder has %d rows and %d proofs", (int) sBatchCount,
                      (int) ARRAY_COUNT(sLadderProof));
        return text;
    }
    for (k = 0; k < BENCH_SWITCH_VARS && sSwitches[config - 1].env[k] != NULL; k++) {
        s32 fixed, value;
        const char *name = bench_var(sSwitches[config - 1].env[k], &fixed);
        value = plat_switch(name, -12345);
        if (fixed != BENCH_VAR_PLAIN && value != fixed) {
            plat_snprintf(text, sizeof(text), "not tested: %s read %d in the race not the row's %d", name, (int) value,
                          (int) fixed);
            return text;
        }
    }
    c = sLadderProof[config - 1].count;
    if (d[c] == 0) {
        const char *file = sLadderProof[config - 1].shader >= 0 ? gfxb_shader_left_off(sLadderProof[config - 1].shader)
                                                               : NULL;
        if (file != NULL) {
            plat_snprintf(text, sizeof(text), "not tested: %s left off by %s (the console locked with it before)",
                          sLadderProof[config - 1].what, file);
            sLadderLocked |= ladder_risk(config); // (the rows that share its risk would lock too: not raced)
        } else {
            plat_snprintf(text, sizeof(text), "not tested: the %s drew nothing", sLadderProof[config - 1].what);
        }
        return text;
    }
    if (sLadderProof[config - 1].full && d[LADDER_FULL] == 0) {
        plat_snprintf(text, sizeof(text), "not tested: no full program switch was written");
        return text;
    }
    return outcome;
}

/*
 * Bench 36 (P90): a row's race counts only when what it tests drew (as the freeze ladder's rows): a finished race whose
 * proof counter (sShadersProof) did not move, or with no full program switch written where the row asks for them, is
 * "not tested: ...", a problem, with the hang marker that left the shader off when there is one. The counts go to the
 * log. No commas in the text: it is a cell of the results file.
 */
static const char *shaders_race_problem(const char *outcome) {
    static char text[160];
    u32 d[LADDER_COUNTS];
    s32 c, config = sRaces[sNext].config;
    if (sMode != MODE_SWITCH || !BENCH_BATCH || sBatch != BATCH_SHADERS) {
        return outcome;
    }
    for (c = 0; c < LADDER_COUNTS; c++) {
        d[c] = gPlatCounters[sLadderCounters[c]] - sLadderStart[c];
    }
    port_log("Bench 36: %s (%s): %u sprite kit tiles; %u full program switches; switches to the wave program %u, slim "
             "track %u, two-matrix %u; %u sprite table draws",
             config_name(config), outcome, (unsigned) d[LADDER_KIT], (unsigned) d[LADDER_FULL],
             (unsigned) d[LADDER_WAVES], (unsigned) d[LADDER_SLIM], (unsigned) d[LADDER_MTX2],
             (unsigned) d[LADDER_TABLE]);
    if (!str_equal(outcome, "finished") || config < 1 || config > (s32) ARRAY_COUNT(sShadersProof) ||
        sShadersProof[config - 1].count < 0 ||
        (sShadersProof[config - 1].track != 0 && sShadersProof[config - 1].track != sRaces[sNext].track)) {
        return outcome;
    }
    if (d[sShadersProof[config - 1].count] == 0) {
        const char *file =
            sShadersProof[config - 1].shader >= 0 ? gfxb_shader_left_off(sShadersProof[config - 1].shader) : NULL;
        if (file != NULL) {
            plat_snprintf(text, sizeof(text), "not tested: %s left off by %s (the console locked with it before)",
                          sShadersProof[config - 1].what, file);
        } else {
            plat_snprintf(text, sizeof(text), "not tested: the %s drew nothing", sShadersProof[config - 1].what);
        }
        return text;
    }
    if (sShadersProof[config - 1].full && d[LADDER_FULL] == 0) {
        plat_snprintf(text, sizeof(text), "not tested: no full program switch was written");
        return text;
    }
    return outcome;
}

static void end_race(const char *outcome, s32 position) {
    prof_window_read(PROF_WINDOW_SESSION, &sRaceStats);
    outcome = kit_race_problem(outcome);
    outcome = page_race_problem(outcome);
    outcome = ladder_race_problem(outcome);
    outcome = shaders_race_problem(outcome);
    port_hover_float_report(); /* (its check goes in this race's chk cells) */
    sOutcome = outcome;
    record_result(outcome, position, sPhase == PHASE_RACING ? &sRaceStats : NULL);
    record_hitches(outcome);
    record_draw_mix(outcome);
    {
        Race *race = &sRaces[sNext];
        char heading[256];
        plat_snprintf(heading, sizeof(heading), "run %d race %d/%d: %s, %s, %s, %s, config %d (%s): %s", (int) sRun,
                      (int) sNext + 1, (int) sNumRaces, stop_name(race), sCharacterNames[(s32) race->character],
                      sVehicleNames[(s32) race->vehicle], graphics_setup(), is_bench() ? (int) race->config : -1,
                      is_bench() ? config_name(race->config) : "-", outcome);
        census_stop(heading);
    }
    if (outcome_ok(outcome)) {
        if (sRaceStats.elapsedNs > 0) {
            sFpsSum += sRaceStats.gameFrames * 1e9 / sRaceStats.elapsedNs;
            sFpsCount++;
        }
        sSumAaFrames += gPlatCounters[PLAT_COUNTER_AA_FRAMES] - sAaFramesStart;
        sSumAaLow += gPlatCounters[PLAT_COUNTER_AA_LOW_FRAMES] - sAaLowStart;
        sSumFrames += sRaceStats.gameFrames;
        sSumJitterMs += sRaceStats.jitterUs / 1000.0 * sRaceStats.gameFrames;
        sSumPaceChanges += sRaceStats.paceChanges;
    } else {
        char what[192]; // (64 cut "kit drew no karts: two-matrix shader left off (file)")
        plat_snprintf(what, sizeof(what), "%s after %d s", outcome, (int) (sRaceRetraces / 60));
        record_problem(what);
    }
    set_phase(PHASE_FINISHED);
    // So that a crash or hang in the results screen isn't recorded as a second result for this race.
    save_state_recorded(sNext, TRUE);
    if (plat_getenv("DKR_AUTORUN_SNAPSHOT") != NULL) {
        gPlatSnapshotRequested = 1;
    }
}

static void handle_request(void) {
    s32 request = sRequest;
    sRequest = REQUEST_NONE;
    if ((request == REQUEST_START || request == REQUEST_BENCH || request == REQUEST_QUICK || request == REQUEST_BOSS ||
         request == REQUEST_SWITCH || request == REQUEST_SWITCH_SHELVED || request == REQUEST_WHOLE ||
         request == REQUEST_WHOLE_SHORT || request == REQUEST_SWITCH_LEAN || request == REQUEST_QUICK_LEAN ||
         request == REQUEST_FULL_LEAN || request == REQUEST_SWITCH_BATCH) &&
        !port_autorun_active()) {
        batch_select(request == REQUEST_SWITCH_BATCH ? sRequestBatch : 0);
        if (request == REQUEST_SWITCH_BATCH) {
            request = REQUEST_SWITCH;
        }
        sLeanRun = request == REQUEST_SWITCH_LEAN || request == REQUEST_QUICK_LEAN || request == REQUEST_FULL_LEAN ||
                   BATCH_LEAN(sBatch); // Bench 32 (board L24) and the Confirm bench are lean
        request = request == REQUEST_SWITCH_LEAN  ? REQUEST_SWITCH
                  : request == REQUEST_QUICK_LEAN ? REQUEST_QUICK
                  : request == REQUEST_FULL_LEAN  ? REQUEST_START
                                                  : request;
        // On an Old 3DS the shelved switches button is the 60 fps bench (sSwitches60).
        sShort = request == REQUEST_WHOLE_SHORT || request == REQUEST_SWITCH_SHELVED;
        if (request == REQUEST_SWITCH_SHELVED) {
            request = REQUEST_SWITCH;
        }
        if (request == REQUEST_SWITCH && SWITCH_CONFIGS == 1 && !sLeanRun) { // (The lean one races the usual settings)
            plat_status("Switch bench: no switches to test right now");
            return;
        }
        sMode = (request == REQUEST_WHOLE || request == REQUEST_WHOLE_SHORT) ? MODE_WHOLE
                : request == REQUEST_SWITCH  ? MODE_SWITCH
                : request == REQUEST_BENCH ? MODE_BENCH
                : request == REQUEST_QUICK ? MODE_QUICK
                : request == REQUEST_BOSS  ? MODE_BOSS
                                           : MODE_FULL;
        sEnabled = 1;
        sInitialised = FALSE;
        if (!port_autorun_active()) {
            return; // Nothing to race.
        }
        prof_window_start(PROF_WINDOW_OVERLAY);
        plat_status("%s started: race %d of %d", port_text(sModes[sMode].name), (int) sNext + 1,
                    (int) sNumRaces);
        if (get_game_mode() == GAMEMODE_INGAME) {
            sQuitPending = TRUE; // Out of the game, to the title screen where the races start.
        }
    } else if (request == REQUEST_STOP && port_autorun_active()) {
        if (sPhase >= PHASE_LOADING && sPhase <= PHASE_FINISHED && get_game_mode() == GAMEMODE_INGAME) {
            sQuitPending = TRUE;
        }
        port_log("autorun: stopped from the bottom screen at race %d", (int) sNext + 1);
        turn_off("stopped");
    }
}

/*
 * The AI that drives the player's kart sometimes wedges it somewhere a CPU racer never goes (CPU racers use simpler
 * physics, and the AI's own reverse-out only works on the ground). After UNSTICK_SECONDS without a new checkpoint
 * the kart is put just before the next checkpoint, facing along the course, the way the game resets a racer to the
 * start line (func_800230D0). If it gets stuck again before that checkpoint, the checkpoint is counted as passed and
 * the kart is put before the one after it. Each time is noted in the results and in autorun_problems.txt, so the spot
 * is known.
 */
static void unstick(Object *obj, Object_Racer *racer, const char *why) {
    s32 checkpoint = racer->nextCheckpoint;
    CheckpointNode *node;
    Camera *camera;
    char what[128];
    s32 i, length;

    // Put there before and it didn't help (the AI drives back into the same wall): count that checkpoint as passed
    // and put the kart before the one after it instead.
    if (sUnsticks > 0 && sLastUnstick == racer->lap * 1000 + checkpoint && get_checkpoint_count() > 0) {
        // Passed, the way the game counts it (racer.c, after checkpoint_is_passed).
        checkpoint = (checkpoint + 1) % get_checkpoint_count();
        racer->nextCheckpoint = checkpoint;
        if (checkpoint == 0 && racer->courseCheckpoint > 0 && racer->lap < 120) {
            racer->lap++;
        }
        racer->courseCheckpoint++;
    }
    sLastUnstick = racer->lap * 1000 + racer->nextCheckpoint;
    node = find_next_checkpoint_node(checkpoint, racer->isOnAlternateRoute);
    if (node == NULL) {
        return;
    }
    plat_snprintf(what, sizeof(what), "note: put at checkpoint %d of lap %d %s, from %.0f,%.0f,%.0f", (int) checkpoint,
                  (int) racer->lap + 1, why, obj->trans.x_position, obj->trans.y_position, obj->trans.z_position);
    record_problem(what);
    length = strlen(sUnstuckAt);
    plat_snprintf(sUnstuckAt + length, sizeof(sUnstuckAt) - length, "%s%d:%d", length ? " " : "", (int) racer->lap + 1,
                  (int) checkpoint);
    sUnsticks++;
    obj->trans.x_position = node->x - node->rotationXFrac * 20.0f;
    obj->trans.y_position = node->y;
    obj->trans.z_position = node->z - node->rotationZFrac * 20.0f;
    obj->segmentID = get_level_segment_index_from_position(obj->trans.x_position, obj->trans.y_position,
                                                           obj->trans.z_position);
    racer->prev_x_position = obj->trans.x_position;
    racer->prev_y_position = obj->trans.y_position;
    racer->prev_z_position = obj->trans.z_position;
    racer->steerVisualRotation = arctan2_f(node->rotationXFrac, node->rotationZFrac);
    obj->trans.rotation.y_rotation = racer->steerVisualRotation;
    obj->trans.rotation.x_rotation = 0;
    obj->trans.rotation.z_rotation = 0;
    for (i = 0; i < 4; i++) {
        racer->unkD8[i * 3 + 0] = obj->trans.x_position;
        racer->unkD8[i * 3 + 1] = obj->trans.y_position;
        racer->unkD8[i * 3 + 2] = obj->trans.z_position;
    }
    obj->interactObj->x_position = obj->trans.x_position;
    obj->interactObj->y_position = obj->trans.y_position;
    obj->interactObj->z_position = obj->trans.z_position;
    racer->velocity = 0.0f;
    racer->lateral_velocity = 0.0f;
    racer->y_rotation_vel = 0;
    racer->x_rotation_vel = 0;
    racer->z_rotation_vel = 0;
    obj->x_velocity = 0.0f;
    obj->y_velocity = 0.0f;
    obj->z_velocity = 0.0f;
    racer->vehicleID = racer->vehicleIDPrev;
    set_active_camera(racer->playerIndex);
    camera = cam_get_active_camera_no_cutscenes();
    camera->trans.x_position = obj->trans.x_position;
    camera->trans.y_position = obj->trans.y_position;
    camera->trans.z_position = obj->trans.z_position;
}

/*
 * Tricky's race sends the player back to the hub once they fall 400 units below the highest point they reached
 * (vehicle_tricky.c). The AI driving the kart, made for Tricky's own path, sometimes takes it off the side near the
 * summit, so a kart falling well below its best height is put back on the course before the game gives up on it.
 */
extern f32 gTrickyRacerPeakHeight;
static s32 falling_off_tricky(Object *obj) {
    s32 i, count;
    Object **racers;
    if (obj->y_velocity >= 0.0f || obj->trans.y_position + 250.0f >= gTrickyRacerPeakHeight) {
        return FALSE;
    }
    racers = get_racer_objects(&count);
    for (i = 0; i < count; i++) {
        if (racers[i]->racer->vehicleID == VEHICLE_TRICKY) {
            return TRUE;
        }
    }
    return FALSE;
}

/* Called once per game frame, with the number of retraces it took. */
void port_autorun_frame(s32 updateRate) {
    Object *obj;
    Object_Racer *racer;
    s32 progress;
    static s32 sStatusCounter;

    if (sRequest != REQUEST_NONE) {
        handle_request();
    }
    obj = (get_game_mode() == GAMEMODE_INGAME) ? get_racer_object_by_port(PLAYER_ONE) : NULL;
    racer = (obj != NULL) ? obj->racer : NULL;
    // DKR_TEX_LATE_RUN (default 0 since build 17: Bench 38 froze an Old 3DS on build 16, cause not known yet): the
    // 1-in-8 late check in every test-run race only when asked; Bench 38 turns the check on in its own rows.
    gPortTexLateRun = PLAT_DEBUG_TOOLS && plat_old_3ds() && port_autorun_active() && plat_switch("DKR_TEX_LATE_RUN", 0);
    if (!port_autorun_active()) {
        return;
    }
    if (sIoHeld > 0 && !io_quiet()) {
        io_release(); // P57 A2: the quiet window after the race start is over
    }
    census_poll();
    if (sPhase == PHASE_RACING && sNext < sNumRaces && sRaces[sNext].kind == STOP_MENUS) {
        const char *outcome;
        sRaceRetraces += updateRate;
        outcome = menu_pass_frame(updateRate);
        if (outcome != NULL) {
            menu_release();
            end_race(outcome, 0);
        }
        if (sStatusCounter++ % 30 == 0) {
            show_status();
        }
        return;
    }
    switch (sPhase) {
        case PHASE_LOADING:
            if (racer != NULL) {
                sLoadNs = plat_time_ns() - sPhaseStartNs;
                sQuietUntilNs = plat_time_ns() + QUIET_SECONDS * 1000000000ULL;
                set_phase(PHASE_COUNTDOWN);
            } else if (plat_time_ns() - sPhaseStartNs > 120000000000ULL) {
                end_race("load_timeout", 0);
            }
            break;
        case PHASE_COUNTDOWN:
            if (racer != NULL && get_race_countdown() == 0) {
                if (sRaces[sNext].laps > 0 && level_header() != NULL) {
                    level_header()->laps = sRaces[sNext].laps; // The short whole game run: one lap
                }
                prof_window_start(PROF_WINDOW_SESSION);
                census_start();
                prof_core_window_start();
                prof_draw_mix_window(NULL, NULL, TRUE);
                sAudioGapsStart = gPlatCounters[PLAT_COUNTER_AUDIO_UNDERRUN];
                sAudioDropsStart = gPlatCounters[PLAT_COUNTER_AUDIO_DROPPED];
                sFlashesStart = gPlatCounters[PLAT_COUNTER_FLASHES];
                gfxb_walk_coverage(sWalkStart);
                sLateStart = gPlatCounters[PLAT_COUNTER_LATE_RETRACES];
                sWakesStart = gPlatCounters[PLAT_COUNTER_LATE_WAKES];
                sLockWaitStart = gPlatCounters[PLAT_COUNTER_SCREEN_LOCK_WAIT_US];
                plat_screen_lock_wait_max_us(1); /* the longest wait from here on */
                sScreenNsStart = plat_screen_busy_ns();
                sScreenDrawsStart = plat_screen_draws();
                {
                    unsigned run, wrong;
                    const char *first;
                    int vramWrong;
                    plat_checks_take(&run, &wrong, &first); /* the race's checks from here on */
                    if (gfx_load_vram_check_take(&vramWrong)) {
                        // P85: the load's VRAM copy check ran before the race's checks start; counted in its race
                        plat_check_report("load VRAM copies", vramWrong != 0);
                    }
                    {
                        // DKR_TEX_REUSE_CHECK: the load's reused textures against their decodes, counted in its race
                        int reuseChecked, reuseWrong;
                        if (gfx_tex_reuse_check_take(&reuseChecked, &reuseWrong)) {
                            plat_check_report("texture reuse", reuseWrong != 0);
                        }
                    }
                    {
                        // G8: the texture pack's cache check ran at the load's end, before the race's checks start
                        int packWrong, packRan = texpack_check_take(&packWrong);
                        if (packRan > 0) {
                            plat_check_report("texture pack cache", packWrong != 0);
                        }
                    }
                }
                port_hover_float_start();
                {
                    char none[8];
                    rec_slow_take(none, sizeof(none)); // The slowest frames are listed from here, as worst_frame_ms
                }
                sAaFramesStart = gPlatCounters[PLAT_COUNTER_AA_FRAMES];
                sKitKartsStart = gPlatCounters[PLAT_COUNTER_KIT_KARTS];
                sKitPageStart[0] = gPlatCounters[PLAT_COUNTER_KIT_PAGED];
                sKitPageStart[1] = gPlatCounters[PLAT_COUNTER_KIT_PAGE_NOMEM];
                sKitPageStart[2] = gPlatCounters[PLAT_COUNTER_KIT_PAGE_EMPTY];
                {
                    s32 c;
                    for (c = 0; c < LADDER_COUNTS; c++) {
                        sLadderStart[c] = gPlatCounters[sLadderCounters[c]];
                    }
                }
                sAaLowStart = gPlatCounters[PLAT_COUNTER_AA_LOW_FRAMES];
                set_phase(PHASE_RACING);
            } else if (plat_time_ns() - sPhaseStartNs > 120000000000ULL) {
                // The game left the level, or never started the race (a boss's speech is far shorter than this).
                end_race(racer == NULL ? "left_before_start" : "countdown_timeout", 0);
            }
            break;
        case PHASE_RACING:
            if (racer == NULL) {
                end_race("left_race", 0);
                break;
            }
            sRaceRetraces += updateRate;
            if (sRaces[sNext].kind == STOP_HUB) {
                const char *outcome;
                if (sDriving && level_id() != sRaceLevel) {
                    char what[96];
                    plat_snprintf(what, sizeof(what), "note: the hub tour left for level %d at segment %d",
                                  (int) level_id(), (int) sTourSegment);
                    record_problem(what);
                    end_race("left_level", 0);
                    break;
                }
                outcome = sMode == MODE_SWITCH ? hub_entry_frame() : hub_tour_frame(obj, racer, updateRate);
                if (outcome != NULL) {
                    end_race(outcome, 0);
                }
                break;
            }
            if (sRaces[sNext].kind == STOP_ARENA) {
                // No course to make progress along: played until it ends (it may go back to the hub) or time is up.
                if (!sDriving) {
                    sDriving = TRUE;
                    sRaceLevel = level_id();
                }
                if (racer->raceFinished) {
                    end_race("finished", racer->finishPosition);
                } else if (level_id() != sRaceLevel ||
                           sRaceRetraces >= (sShort ? ARENA_SECONDS * 2 / 5 : ARENA_SECONDS) * 60) {
                    end_race("played", racer->racePosition);
                }
                break;
            }
            if (sDriving && level_id() != sRaceLevel) {
                // The game took the player out of the race without finishing it (falling off a boss's course sends
                // them to the hub). Boss races start in another level, for the boss's speech, so the race's level is
                // the one the kart got going in.
                char what[96];
                plat_snprintf(what, sizeof(what), "note: the game left the race for level %d, last at %.0f,%.0f,%.0f",
                              (int) level_id(), sLastPosition[0], sLastPosition[1], sLastPosition[2]);
                record_problem(what);
                end_race("left_level", racer->racePosition);
                break;
            }
            sLastPosition[0] = obj->trans.x_position;
            sLastPosition[1] = obj->trans.y_position;
            sLastPosition[2] = obj->trans.z_position;
            progress = racer->courseCheckpoint;
            if (manual_now()) {
                port_log("man t=%d v=%.2f roll=%d xrv=%d zrv=%d pitch=%d yaw=%d wheels=%d mask=%x yv=%.2f "
                         "pos=%.1f,%.1f,%.1f buoy=%.2f svr=%d yrv=%d lat=%.3f steer=%d",
                         (int) (sRaceRetraces - manual_start()), racer->velocity, (int) obj->trans.rotation.z_rotation,
                         (int) racer->x_rotation_vel, (int) racer->z_rotation_vel, (int) obj->trans.rotation.x_rotation,
                         (int) (u16) obj->trans.rotation.y_rotation, (int) racer->groundedWheels, (int) racer->unk1E3,
                         obj->y_velocity, obj->trans.x_position, obj->trans.y_position, obj->trans.z_position,
                         racer->buoyancy, (int) (u16) racer->steerVisualRotation, (int) racer->y_rotation_vel,
                         racer->lateral_velocity, (int) racer->steerAngle);
            }
            {
                // DKR_LOG_RACER: logs the kart's checkpoint, speed and place at each checkpoint and every half second,
                // to compare two runs (30 and 60 fps physics, say).
                static s32 sLogRacer = -1, sLastCp = -999, sLastHalf = -1;
                if (sLogRacer < 0) {
                    sLogRacer = plat_getenv("DKR_LOG_RACER") != NULL;
                }
                if (sLogRacer && (progress != sLastCp || sRaceRetraces / 30 != sLastHalf)) {
                    port_log("racer t=%.3f cp=%d v=%.3f lv=%.3f yv=%.3f pos=%.1f,%.1f,%.1f boost=%d bananas=%d",
                             sRaceRetraces / 60.0,
                             (int) progress, racer->velocity, racer->lateral_velocity, obj->y_velocity,
                             obj->trans.x_position, obj->trans.y_position, obj->trans.z_position,
                             (int) racer->boostTimer, (int) racer->bananas);
                    sLastCp = progress;
                    sLastHalf = sRaceRetraces / 30;
                }
            }
            if (!sDriving && (racer->velocity > 1.0f || racer->velocity < -1.0f)) {
                sDriving = TRUE;
                sRaceLevel = level_id();
            }
            if (manual_now()) {
                sStuckRetraces = 0;
            } else if (!sDriving) {
                // Not going yet: no time without progress.
            } else if (progress > sBestProgress) {
                sBestProgress = progress;
                sStuckRetraces = 0;
            } else {
                sStuckRetraces += updateRate;
            }
            if (racer->raceFinished) {
                end_race("finished", racer->finishPosition);
            } else if (sStuckRetraces >= STUCK_SECONDS * 60) {
                end_race("stuck", racer->racePosition);
            } else if (sStuckRetraces >= UNSTICK_SECONDS * 60 &&
                       (sStuckRetraces - updateRate) / (UNSTICK_SECONDS * 60) < sStuckRetraces / (UNSTICK_SECONDS * 60)) {
                char why[48];
                plat_snprintf(why, sizeof(why), "after %d s without progress", UNSTICK_SECONDS);
                unstick(obj, racer, why);
            } else if (falling_off_tricky(obj)) {
                unstick(obj, racer, "as it fell off Tricky's mountain");
            } else if (sRaceRetraces >= sTimeoutSeconds * 60) {
                end_race("timeout", racer->racePosition);
            }
            break;
        case PHASE_FINISHED:
            sLingerRetraces += updateRate;
            if (get_game_mode() != GAMEMODE_INGAME) {
                // Not in a race (a load that never started): straight on to the next one.
                sLingerRetraces = FINISH_LINGER_SECONDS * 60;
                port_autorun_quit_race();
                if (sPhase == PHASE_LEAVING) {
                    set_phase(PHASE_TITLE);
                }
            }
            break;
    }
    if (sStatusCounter++ % 30 == 0) {
        show_status();
    }
}

/* The level and the active camera, for the host renderer's clipping sweep (DKR_CLIP_SWEEP, host/gfx_soft.c). */
void port_sweep_camera(int *level, float pos[3], int *segment) {
    Camera *camera = cam_get_active_camera();
    *level = level_id();
    pos[0] = camera->trans.x_position;
    pos[1] = camera->trans.y_position;
    pos[2] = camera->trans.z_position;
    *segment = camera->cameraSegmentID;
}

/* Whether the vertices are the level model's (track and scenery) rather than an object's, for the clipping sweep. */
s32 port_sweep_level_vertex(const void *vertices) {
    extern LevelModel *gCurrentLevelModel;
    s32 i;
    if (gCurrentLevelModel == NULL) {
        return FALSE;
    }
    for (i = 0; i < gCurrentLevelModel->numberOfSegments; i++) {
        LevelModelSegment *segment = &gCurrentLevelModel->segments[i];
        if ((const Vertex *) vertices >= segment->vertices &&
            (const Vertex *) vertices < segment->vertices + segment->numberOfVertices) {
            return TRUE;
        }
    }
    return FALSE;
}

/*
 * CI (host_main.c, DKR_BENCH_OVERRIDE_CHECK=1; DKR_HOST_OLD3DS=1 for the Old 3DS list): sets every switch bench race's
 * switches as the bench does (apply_config) and checks that none was turned away by a full override table
 * (gPlatOverridesDropped), and that each row's own race reads each of its variables back at the row's test setting.
 * Until 2026-11-19 the table held 16 and silently dropped the rest, so most rows of both consoles raced the usual
 * settings. Also fails on any switch bench conflict (bench_conflicts: rows silently replacing each other's settings, as
 * in run 52) and on a planted list whose three conflicts aren't all found. Returns the number of failures.
 */
int port_autorun_override_check(char *report, int size) {
    s32 config, k, at = 0, failures = 0, configs;
    s32 savedMode = sMode, pass, rows = 0, races = 0;
    sMode = MODE_SWITCH;
    // An Old 3DS's lists: the switch bench's, then the 60 fps bench's (sShort; the Shelved switches button), then GPU
    // freeze ladder 2's own (each row's switches must reach its lap, or the lap proves nothing). A New 3DS's: the
    // switch bench's, then its 3D bench, its Texture pack test and its Graphics upgrades (the
    // batches' rows, which the Switch bench doesn't race).
    for (pass = 0; pass < (plat_old_3ds() ? 3 : 4); pass++) {
        sShort = plat_old_3ds() ? pass == 1 : 0;
        batch_select(plat_old_3ds() ? (pass == 2 ? BATCH_FREEZE_LADDER : 0)
                     : pass == 0    ? 0
                     : pass == 1    ? BATCH_N3DS_3D
                     : pass == 2    ? BATCH_N3DS_TEX_PACK
                                    : BATCH_N3DS_GX);
        configs = config_count();
        rows += SWITCH_CONFIGS - 1;
        races += configs;
        {
            // Review A: the races a track gets (short_configs) fit build_short_list's configs[MAX_CONFIGS]: every config in
            // order, nothing written past the array (a canary after it), and a long list from the environment cut at
            // MAX_CONFIGS rather than overflowing.
            static s8 buf[MAX_CONFIGS + 8];
            static char longList[MAX_CONFIGS * 4 + 64];
            s32 n, i, bad = 0, len = 0;
            for (i = 0; i < (s32) sizeof(buf); i++) {
                buf[i] = 0x5A;
            }
            n = short_configs(NULL, buf);
            for (i = 0; i < n; i++) {
                bad += buf[i] != i;
            }
            for (i = MAX_CONFIGS; i < (s32) sizeof(buf); i++) {
                bad += buf[i] != 0x5A;
            }
            for (i = 0; i < MAX_CONFIGS + 10; i++) {
                len += plat_snprintf(longList + len, (s32) sizeof(longList) - len, "%s%d", i ? "," : "", (int) (i % 64));
            }
            for (i = 0; i < (s32) sizeof(buf); i++) {
                buf[i] = 0x5A;
            }
            i = short_configs(longList, buf);
            if (n != configs || bad != 0 || i > MAX_CONFIGS || buf[MAX_CONFIGS] != 0x5A) {
                failures++;
                at += plat_snprintf(report + at, size - at,
                                    "switch bench list %d: %d races a track of %d, %d wrong or past the end, long list "
                                    "%d (MAX_CONFIGS %d): FAILED\n",
                                    (int) pass, (int) n, (int) configs, (int) bad, (int) i, MAX_CONFIGS);
            } else {
                at += plat_snprintf(report + at, size - at,
                                    "switch bench list %d: %d races a track, fits MAX_CONFIGS %d, ok\n", (int) pass,
                                    (int) n, MAX_CONFIGS);
            }
        }
        for (config = 0; config < configs; config++) {
            unsigned int dropped = gPlatOverridesDropped;
            apply_config(config);
            if (gPlatOverridesDropped != dropped) {
                failures++;
                at += plat_snprintf(report + at, size - at, "race %d (%s): %u switch overrides NOT applied (table full)\n",
                                    (int) config, config_name(config), gPlatOverridesDropped - dropped);
            }
            if (BENCH_60) {
                // The 60 fps bench: the mode's own settings reach the game (plat_common.c s60Defaults and
                // s60LodDefaults): 60 fps unless a row pins 30 or forces 3D (the renderer's flag stands in for the
                // slider), and the other karts' far-model scale 0 (4-player distances) only in the LOD row.
                s32 lod = config >= 1 && config < SWITCH_CONFIGS &&
                          bench_same_name(sSwitches[config - 1].env[0], "DKR_O3DS_60_LOD");
                s32 pinned30 = config >= 1 && config < SWITCH_CONFIGS &&
                               bench_same_name(sSwitches[config - 1].env[0], "DKR_FPS_PIN");
                s32 stereo = config >= 1 && config < SWITCH_CONFIGS &&
                             bench_same_name(sSwitches[config - 1].env[0], "DKR_STEREO3D");
                s32 lodFar = plat_switch("DKR_RACER_LOD_FAR", 255), retraces;
                gPlatStereoFrames = stereo;
                retraces = plat_frame_retraces();
                gPlatStereoFrames = 0;
                if (!plat_o3ds_60_mode() || lodFar != (lod ? 0 : 255) || retraces != (pinned30 || stereo ? 2 : 1)) {
                    failures++;
                    at += plat_snprintf(report + at, size - at,
                                        "60 fps bench race %d (%s): mode %d, DKR_RACER_LOD_FAR %d (want %d), %d "
                                        "retraces a frame (want %d)\n",
                                        (int) config, config_name(config), plat_o3ds_60_mode(), (int) lodFar,
                                        lod ? 0 : 255, (int) retraces, pinned30 || stereo ? 2 : 1);
                }
            }
            if (config >= 1 && config < SWITCH_CONFIGS) {
                const BenchSwitch *row = &sSwitches[config - 1];
                for (k = 0; k < BENCH_SWITCH_VARS && row->env[k] != NULL; k++) {
                    s32 fixed, want, value;
                    const char *name = bench_var(row->env[k], &fixed);
                    want = fixed != BENCH_VAR_PLAIN ? fixed : row->test;
                    value = plat_switch(name, -12345);
                    if (value != want) {
                        failures++;
                        at += plat_snprintf(report + at, size - at, "race %d (%s): %s reads %d, not its test setting %d\n",
                                            (int) config, row->name, name, (int) value, (int) want);
                    }
                }
            }
            if (at >= size - 1) {
                at = size - 1;
            }
        }
        apply_config(-1);
    }
    sShort = 0;
    batch_select(0);
    {
        // Rows silently replacing each other's settings (bench_conflicts): this console's lists, then a planted list
        // that must report its three conflicts (rule K6: the check is shown to catch them in every CI run).
        static const BenchSwitch sPlanted[] = {
            { "planted A", { "DKR_PLANTED_ONE", "DKR_PLANTED_TWO", NULL }, -1, 1, 0, 0 },
            { "planted B (usual 0 replaces A's -1)", { "DKR_PLANTED_ONE", NULL }, 0, 1, 1, 0 },
            { "planted C (test 2 against A's 1, all together)", { "DKR_PLANTED_TWO=2", NULL }, -1, 0, 0, 0 },
            { "planted D (usual 1 replaces the bench's own DKR_STEREO3D 0)", { "DKR_STEREO3D", NULL }, 1, 0, 1, 0 },
            { NULL, { NULL }, 0, 0 },
        };
        static char lines[4096];
        s32 n, l;
        const BenchSwitch *lists[3];
        s32 count = 0;
        lists[count++] = plat_old_3ds() ? sSwitchesOld3ds : sSwitchesNew3ds;
        lists[count++] = plat_old_3ds() ? sSwitches60 : sSwitchesShelved;
        lists[count++] = plat_old_3ds() ? sSwitchesFreezeLadder : sSwitchesNew3dsBatches;
        for (l = 0; l < count; l++) {
            n = bench_conflicts(lists[l], plat_old_3ds(), lines, (s32) sizeof(lines));
            at += plat_snprintf(report + at, size - at, "%s", lines);
            failures += n;
        }
        {
            // Review F (finding 8): two conflict lines in a row into a report too small for one stay inside it (a
            // canary after the 40 bytes). sClampBreak is the break (rule K6, DKR_BENCH_CLAMP_BREAK=1).
            static const BenchSwitch sPair[] = {
                { "pair X", { "DKR_PLANTED_THREE", NULL }, 0, 1, 0, 0 },
                { "pair Y (usual and test both differ: two lines at once)", { "DKR_PLANTED_THREE", NULL }, 1, 2, 0, 0 },
                { NULL, { NULL }, 0, 0 },
            };
            static char small[40 + 512]; // (room for an unclamped second line to land in the canary)
            s32 c, spoiled = 0;
            for (c = 0; c < (s32) sizeof(small); c++) {
                small[c] = 0x5A;
            }
            sClampBreak = plat_getenv("DKR_BENCH_CLAMP_BREAK") != NULL;
            n = bench_conflicts(sPair, plat_old_3ds(), small, 40);
            sClampBreak = 0;
            for (c = 40; c < (s32) sizeof(small); c++) {
                spoiled += small[c] != 0x5A;
            }
            at += plat_snprintf(report + at, size - at,
                                "switch bench conflict report clamp (2 lines into 40 bytes): %d found, %d bytes written "
                                "past the end%s\n",
                                (int) n, (int) spoiled, n == 2 && spoiled == 0 ? ", ok" : ", FAILED");
            failures += n != 2 || spoiled != 0;
        }
        n = bench_conflicts(sPlanted, plat_old_3ds(), lines, (s32) sizeof(lines));
        at += plat_snprintf(report + at, size - at, "switch bench conflict self-test (planted list, want 3): %d found%s\n",
                            (int) n, n == 3 ? ", ok" : ", FAILED");
        if (n != 3) {
            failures++;
            at += plat_snprintf(report + at, size - at, "%s", lines);
        }
        if (at >= size - 1) {
            at = size - 1;
        }
    }
    {
        // The bench batches (Test run > Bench 1 to 21 on an Old 3DS; 3D bench, Texture pack test and Graphics upgrades
        // on a New 3DS): every row
        // of the batch list in one of this console's batches, no batch empty, each batch's races as its button says,
        // and a planted row with no batch reported (rule K6).
        static const BenchSwitch sPlanted[] = {
            { "planted, in no batch", { "DKR_PLANTED_ONE", NULL }, 0, 1, 0, 0, BATCH_NONE },
            { NULL, { NULL }, 0, 0, 0, 0, 0 },
        };
        const BenchSwitch *source = BATCH_SOURCE;
        s32 b, unbatched = 0, planted = 0, total = 0;
        for (k = 0; source[k].name != NULL; k++) {
            if (source[k].batch < BATCH_FIRST || source[k].batch >= BATCH_END) {
                unbatched++;
                at += plat_snprintf(report + at, size - at, "bench batches: row \"%s\" is in no batch\n",
                                    source[k].name);
            }
        }
        for (k = 0; sPlanted[k].name != NULL; k++) {
            planted += sPlanted[k].batch < BATCH_FIRST || sPlanted[k].batch >= BATCH_END;
        }
        failures += unbatched + (planted != 1);
        for (b = BATCH_FIRST; b < BATCH_END; b++) {
            s32 want, minutes, shader;
            port_autorun_batch_info(b - BATCH_FIRST, &want, &minutes, &shader);
            s32 races;
            batch_select(b);
            races = batch_race_count();
            total += races;
            if (sBatchCount == 0 || races != want || SWITCH_ALL >= 0) {
                failures++;
                at += plat_snprintf(report + at, size - at,
                                    "bench batch %d (%s): %d rows, %d races, button says %d, all-together race %d\n",
                                    (int) b, sBatchInfo[b].label, (int) sBatchCount, (int) races, (int) want,
                                    (int) SWITCH_ALL);
            }
            if (at >= size - 1) {
                at = size - 1;
            }
        }
        batch_select(0);
        at += plat_snprintf(report + at, size - at,
                            "bench batches: %d batches, %d races, %d rows in no batch; planted row %s\n",
                            (int) (BATCH_END - BATCH_FIRST), (int) total, (int) unbatched,
                            planted == 1 ? "reported, ok" : "NOT reported, FAILED");
    }
    at += plat_snprintf(report + at, size - at, "switch bench override check (%s list): %d races, %d rows, %d failures\n",
                        plat_old_3ds() ? "Old 3DS" : "New 3DS", (int) races, (int) rows, (int) failures);
    sMode = savedMode;
    return failures;
}
