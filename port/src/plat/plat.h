#ifndef PORT_PLAT_H
#define PORT_PLAT_H
/* Everything on the PICA200 (the native renderer's switches and code). Always on. */
#define PICA_ALL 1

/*
 * Platform abstraction used by the N64 OS emulation layer.
 * This header deliberately uses only builtin C types so it can be included both from files that
 * use the libultra headers and from files that use the platform's own SDK headers.
 */

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Whether the build has the debug tools (profiler, test runs, bug reports, updates, the reference renderer) and its
 * Settings menus the performance switches. A player's build (make RELEASE=1) leaves the tools out altogether (see the
 * Makefile and src/release/) and the switches keep their defaults.
 */
#ifdef PORT_RELEASE
#define PLAT_DEBUG_TOOLS 0
#else
#define PLAT_DEBUG_TOOLS 1
#endif

/*
 * Code layout for the Old 3DS's 16 KB instruction cache. The renderer's per-draw functions are PLAT_HOT:
 * on ARM they are put in the .text.hot section, which the 3DS link places together, after the rest of the code, so
 * that a draw runs through one compact stretch of code rather than functions spread among cold ones. (A section
 * rather than GCC's hot attribute, which would also have the compiler optimise them harder and inline more into
 * them. On other targets the macro is empty: a section attribute would keep GCC from splitting those functions' own
 * cold blocks off, which it does there.) What never runs in a race frame but sits in the same functions (logging,
 * snapshots, diagnostics, settings read once) is PLAT_COLD, in a function of its own: optimised for size, put in
 * .text.unlikely, and its call taken as the branch not taken. Rare code that still has to be fast, such as decoding a
 * texture at load time, is only kept out of line (PLAT_NOINLINE).
 */
#ifdef __arm__
#define PLAT_HOT __attribute__((section(".text.hot")))
#else
#define PLAT_HOT
#endif
/*
 * P57 D: the two renderer cores have an instruction cache each, so the game core's per-draw code (the walk, the
 * native records and the queue to the backend: PLAT_HOT_GAME) is laid out apart from the backend's (PLAT_HOT), each
 * as one stretch, instead of the two interleaved in one section where every cache line holds code of both.
 * PLAT_HOT_WALK is the walk's own per-command code (run_command_list and the draws only it makes), which the Old 3DS's
 * native frame (DKR_NATIVE_FRAME) doesn't run: kept next to the game core's set, but out of it. The layout changes no
 * behaviour; HOT_LAYOUT=0 (Makefile, DKR_HOT_LAYOUT 0) builds the old one, for a bench against it.
 *
 * P93 (make HOT_ORDER=1, DKR_HOT_ORDER): every function gets a section of its own and the link lays the game core's
 * out in the order of 3ds/hot_order.ld, so its two marks name no section (a mark would keep its functions in one
 * piece). The backend's stretch, on the other core, stays as it is.
 */
#ifndef DKR_HOT_LAYOUT
#define DKR_HOT_LAYOUT 1
#endif
#if defined(__arm__) && defined(DKR_HOT_ORDER)
#define PLAT_HOT_GAME
#define PLAT_HOT_WALK
#elif defined(__arm__) && DKR_HOT_LAYOUT
#define PLAT_HOT_GAME __attribute__((section(".text.hot.game")))
#define PLAT_HOT_WALK __attribute__((section(".text.hot.walk")))
#else
#define PLAT_HOT_GAME PLAT_HOT
#define PLAT_HOT_WALK PLAT_HOT
#endif
#define PLAT_COLD __attribute__((cold, noinline))
#define PLAT_NOINLINE __attribute__((noinline))

typedef struct PlatThread PlatThread;
typedef void (*PlatThreadFunc)(void *arg);

/* Which kind of thread is being created. Used to pick a CPU core and priority band. */
enum PlatThreadKind {
    PLAT_THREAD_GAME,     /* An emulated N64 thread. Priority follows the N64 priority. */
    PLAT_THREAD_HARDWARE, /* Emulated hardware (VI retrace, PI). Always above every game thread. */
    PLAT_THREAD_RCP,      /* Emulated RDP (graphics). May run on a different core. */
    PLAT_THREAD_AUDIO,    /* Emulated RSP audio. May run on a different core. */
    PLAT_THREAD_RCP2,     /* The renderer's second half (two-core renderer, gfx_split.c): on a core the RDP's isn't. */
    PLAT_THREAD_RCP2_SYS, /* The same on a New 3DS's system core (DKR_SPLIT_SYSCORE), below its services. */
    PLAT_THREAD_RCP_SOLO, /* R5 (DKR_FRAME_DIRECT 2): the whole renderer on one thread, on the system core. */
};

void plat_init(void);
void plat_shutdown(void);

PlatThread *plat_thread_create(PlatThreadFunc func, void *arg, int n64Priority, int kind, const char *name);
void plat_thread_set_priority(PlatThread *thread, int n64Priority);
/* Blocks the calling thread forever. Used for N64 threads that end in an idle loop. */
void plat_thread_park(void) __attribute__((noreturn));

/* Thread local "current OSThread" pointer. */
void plat_set_current_os_thread(void *thread);
void *plat_get_current_os_thread(void);

/*
 * Time the application core (the game's own threads) has spent idle, and the same for the renderer's core (core 2 on
 * a New 3DS, where the renderer and the sound run; the application core again elsewhere). Only measured on the 3DS;
 * 0 elsewhere.
 */
unsigned long long plat_idle_ns(void);
unsigned long long plat_render_idle_ns(void);
/* The time the bottom screen's own thread has spent drawing (ns), and how many areas it has drawn (on an Old 3DS
 * it shares the game's core). 0 where there is no such thread. */
unsigned long long plat_screen_busy_ns(void);
/* Nonzero on an Old 3DS: some switches default differently there. */
int plat_old_3ds(void);
/* DKR_KART_KIT's default (P77 kart kit + K5: 3 on an Old 3DS since Bench 24 run 93). The game (obj_asm.c), the renderer
 * (gfx_rdp.c) and the backend's two-matrix hang test (gfx_c3d.c) all read the switch: one default for all of them, so
 * the game's side can't be on while the renderer's is off (c34973f: kit records all drawn the old way). */
#define PLAT_KART_KIT_DEFAULT() (plat_old_3ds() ? 3 : 0)
/* DKR_KART_PAGE's default (P86 kart page: 2 on an Old 3DS since Bench 33 run 113, owner OK 2026-12-13). Read by the
 * renderer (gfx_rdp.c) and by the bench's "kart page drew no karts" problem (port_autorun.c). */
#define PLAT_KART_PAGE_DEFAULT() (plat_old_3ds() ? 2 : 0)
/* fn run on the system core as N64 thread osThread, the caller waiting; 0 if it can't be (Old 3DS only). */
int plat_syscore_call(void (*fn)(void), void *osThread);
int plat_core_id(void); /* The core the calling thread runs on (-1 if unknown) */
unsigned long plat_screen_draws(void);
/*
 * P59 B: the longest the game waited for the bottom screen's console lock (plat_overlay_show, plat_overlay_graph,
 * plat_3ds_set_buttons) since this reader last asked, in microseconds; each reader (0: the profiler's log line,
 * 1: the test run's results) has its own. The total is PLAT_COUNTER_SCREEN_LOCK_WAIT_US. 0 where there is no lock.
 */
unsigned plat_screen_lock_wait_max_us(int reader);
/*
 * P59 C: for gpu_hang.txt, what the bottom screen was doing (drawing which area and since when, its last draw and
 * cache flush, its locks held, the profiler's page and last tap) and each watched thread's core and priority, as
 * indented lines. "n/a" where there is no such screen.
 */
void plat_screen_hang_info(char *out, int size);
/*
 * P59 E: the self-checks' (*_CHECK switches) results for the test run's CSV: each check made reports itself, wrong or
 * not (any thread). plat_checks_take returns the totals since the last call and starts them again, and the name of the
 * first check that went wrong in that time (or "").
 */
void plat_check_report(const char *name, int wrong);
void plat_checks_take(unsigned *run, unsigned *wrong, const char **firstWrong);
/* The same totals so far, without starting them again (the profiler's page 1). */
void plat_checks_peek(unsigned *run, unsigned *wrong, const char **firstWrong);
/* How many times plat_checks_take has started the totals again (each race's start and end): a check broken on purpose
 * once (rule K6) fires again when this changes, so a race always counts its break, wherever an earlier one fired. */
unsigned plat_checks_epoch(void);

/* Monotonic time. */
unsigned long long plat_time_ns(void);
/* The raw clock behind plat_time_ns, without its conversion: for timing many short spans (the profiler's parts). */
unsigned long long plat_ticks(void);
unsigned long long plat_ticks_per_second(void);
void plat_sleep_ns(unsigned long long ns);
/* A lock between threads that sleeps while it waits rather than spinning (the holder may be a lower priority thread on
 * this core). */
static inline void plat_sleep_lock(volatile int *lock, unsigned long long ns) {
    while (__atomic_exchange_n(lock, 1, __ATOMIC_ACQUIRE)) {
        plat_sleep_ns(ns);
    }
}
static inline void plat_sleep_unlock(volatile int *lock) {
    __atomic_store_n(lock, 0, __ATOMIC_RELEASE);
}

/* The global "kernel" lock and condition variable that protect every emulated message queue. */
void plat_klock(void);
void plat_kunlock(void);
void plat_kwait(void);
/* Waits with a timeout. Returns 0 if woken, 1 on timeout. */
int plat_kwait_timeout(unsigned long long ns);
void plat_kbroadcast(void);
/* The same, on one of a few condition variables picked by key (a message queue), so a message wakes only
 * the threads waiting on its queue (and any that share its variable). Kernel lock held. */
int plat_kwait_on_timeout(const void *key, unsigned long long ns);
void plat_kbroadcast_on(const void *key);
#define PLAT_KEYED_CONDS 32
#define PLAT_KEY_SLOT(key) ((unsigned) (((unsigned long) (key) >> 3) ^ ((unsigned long) (key) >> 9)) % PLAT_KEYED_CONDS)

/* A non recursive mutex that emulates "interrupts disabled". Ownership is tracked by the OS layer. */
void plat_intlock_lock(void);
void plat_intlock_unlock(void);

/* Simple counting semaphore used to hand work to the RCP thread. */
typedef struct PlatSem PlatSem;
PlatSem *plat_sem_create(int initial);
void plat_sem_post(PlatSem *sem);
void plat_sem_wait(PlatSem *sem);
/* Takes the semaphore if it can without waiting: nonzero if it did. */
int plat_sem_try_wait(PlatSem *sem);

/* Waits for the next display refresh (60Hz). */
void plat_wait_vblank(void);

/* Returns nonzero while the application should keep running. Called from the main thread. */
int plat_main_loop_iteration(void);

/* Whole file helpers. plat_load_file returns a malloc'd buffer (or NULL) and writes the size to *size. The buffer has a
 * NUL after the last byte (not counted in *size), so a text file can be used as a string. */
void *plat_load_file(const char *path, unsigned int *size);
int plat_save_file(const char *path, const void *data, unsigned int size);
/* Saves on a background writer (in order with the other queued writes) and frees data there. */
void plat_save_file_later(const char *path, void *data, unsigned int size);
/* Waits for every queued background write. */
void plat_saves_drain(void);
/* P57 A1: the calling thread's waits for the log (its lock, or room in the SD writer's queue) of 2 ms or more so far:
 * how many and their total ns. Zero where logging never waits (the PC). */
void plat_log_waits(unsigned int *count, unsigned long long *ns);
/* How many plat_save_file_later writes have failed since start-up, so the caller can write those saves again. */
unsigned int plat_saves_failed(void);
/* Adds data to the end of a file, making it if there is none. Returns 0 if anything failed. */
/* A small text replaced often (bench state files): fixed size, written in place after the first save
   (DKR_STATE_IN_PLACE, file_in_place.h). Returns as plat_save_file. */
int plat_save_small_file(const char *path, const char *text, unsigned int length);
int plat_append_file(const char *path, const void *data, unsigned int size);
/* Reads up to size bytes from the start of a file. Returns the number read, or -1 if it cannot be opened. */
int plat_load_file_start(const char *path, void *data, unsigned int size);
/* P88: size bytes from offset on (the ROM trim's dropped bytes); returns the bytes read or -1. */
int plat_load_file_part(const char *path, unsigned long offset, void *data, unsigned int size);
/* A file kept open for reads at any offset (the ROM trim's check and dropped bytes): one open, not one per read, which
 * on a 3DS SD card made each 512-byte read cost an open (the Memory saver test's freeze, build 10). Not thread-safe:
 * the caller serialises. NULL when it cannot be opened; plat_file_read_at returns the bytes read or -1. */
void *plat_file_open_read(const char *path);
int plat_file_read_at(void *file, unsigned long offset, void *data, unsigned int size);
void plat_file_close(void *file);
void *plat_malloc(size_t size);
void *plat_realloc(void *ptr, size_t size);
void plat_free(void *ptr);
int plat_snprintf(char *buf, size_t size, const char *fmt, ...) __attribute__((format(printf, 3, 4)));

/* Returns an environment variable / configuration value, or NULL. */
const char *plat_getenv(const char *name);

/*
 * Experimental switches: a number from the environment / env.txt, or fallback when it isn't set, unless
 * the switch bench has overridden it for a race with plat_override_switch (value -1 drops the override, and
 * plat_clear_switch_overrides drops them all). gPlatSwitchEpoch counts the changes, so code that keeps a switch's
 * value reads it again when the epoch moves on (the renderer does at the start of each frame).
 */
/* Out of line: a switch's name comparisons are not to be inlined into the renderer's code (plat_fov_tan_scale reads
 * one, from the vertex load's billboard placing). */
int plat_switch(const char *name, int fallback) PLAT_NOINLINE;
void plat_trace(const char *name, const char *fmt, ...);
void plat_override_switch(const char *name, int value);
/* Overrides plat_override_switch turned away because its table was full (each is also logged). CI's switch bench check
 * (port_autorun.c port_autorun_override_check) needs it to stay 0 for every race of both consoles' lists. */
extern volatile unsigned int gPlatOverridesDropped;
void plat_clear_switch_overrides(void);
extern volatile int gPlatSwitchEpoch;

/* Scripted input (DKR_INPUT) for automated tests. Returns nonzero when a script is set. */
int plat_input_script(int poll, unsigned short *buttons, signed char *stickX, signed char *stickY);
/* The same for a script given as text (DKR_INPUT syntax). */
int plat_input_script_text(const char *script, int poll, unsigned short *buttons, signed char *stickX,
                           signed char *stickY);

/* Lists the entries of a directory into names (maxNames entries of nameSize bytes). Returns the count. */
int plat_list_dir(const char *dir, char *names, int nameSize, int maxNames);
/* The same, only the entries whose names start with prefix. */
int plat_list_dir_prefix(const char *dir, const char *prefix, char *names, int nameSize, int maxNames);
/* Like plat_list_dir, but when there are more than maxNames entries it keeps the ones that sort last (unordered). */
int plat_list_dir_last(const char *dir, char *names, int nameSize, int maxNames);

/* NULL terminated list of directories to search for a ROM with any name. */
const char *const *plat_rom_search_dirs(void);

/* Directory where the ROM and save files live. */
const char *plat_data_dir(void);

/* Logging is cold: the code around a log call is laid out as the branch not taken (PLAT_HOT says why). */
void plat_log(const char *fmt, ...) __attribute__((format(printf, 1, 2), cold));
/* A start-up progress line: shown on the bottom screen on the 3DS, and logged. */
void plat_status(const char *fmt, ...) __attribute__((format(printf, 1, 2), cold));
void plat_fatal(const char *fmt, ...) __attribute__((format(printf, 1, 2), noreturn, cold));
/* Keeps logging after the start-up lines, which the 3DS otherwise stops at to spare the SD card. */
void plat_log_keep(void) __attribute__((cold));
/* Also writes log lines to this file until called with NULL, which closes it (3DS only). */
void plat_log_copy_to(const char *path) __attribute__((cold));
/* Logs free memory (3DS: GPU-readable and heap) or memory in use (PC), so a leak shows from load to load. */
void plat_log_memory(const char *when) __attribute__((cold));
/*
 * P88 heap census (DKR_HEAP_CENSUS, default 1; 3DS only, the PC logs nothing): one walk over the C heap's blocks,
 * logged as "heap census <when>: ..." with what is in use and free, in how many pieces, the largest free piece, use by
 * size class and the biggest blocks (named when plat_heap_name knows them). DKR_HEAP_CENSUS_CHECK (default 1) compares
 * the walk with malloc's own totals; 2 is rule K6's break (the walk leaves a block out) and must say WRONG.
 * plat_heap_census_text gives a short form for send_errors.txt; it returns 0 (and leaves out empty) when off.
 */
void plat_heap_census(const char *when) __attribute__((cold));
int plat_heap_census_text(char *out, unsigned int size) __attribute__((cold));
/* Names a heap block for the census's biggest-blocks list (up to 16 names; NULL block forgets the name). */
void plat_heap_name(const void *block, const char *name) __attribute__((cold));
/* The heap memory left, in KB (a PC says plenty). */
unsigned int plat_heap_free_kb(void);

/*
 * 3DS only: closing the application. The game's threads keep running until the process ends, so the renderer stops
 * at a quit point first (saying whether the GPU was idle), and the process ends without freeing their memory.
 */
enum { PLAT_3DS_PARKED_GPU_IDLE = 1, PLAT_3DS_PARKED_GPU_BUSY = 2 };
void plat_3ds_quit_point(int parkedState);
/* Whether the renderer is to stop at its next quit point (closing or suspending): see gfxb_end_frame. */
int plat_3ds_renderer_should_park(void);
/* Whether it is stopped there now, waiting for the application to come back. */
int plat_3ds_renderer_paused(void);
void plat_3ds_pause_renderer(int pause);
/* DKR_HOME_SAFE (default 1; plat_3ds.c): the HOME menu's or sleep's pause as the renderer sees it, for the load's GPU
 * copies and a frame's very start (plat_3ds_away_point waits it out there); a line in the log, written to the SD card
 * (its own file, home_trace.txt) before going on (plat_3ds_home_trace), at each step of the way to the HOME menu and
 * back. */
int plat_3ds_home_safe(void);
int plat_3ds_away_requested(void);
void plat_3ds_away_point(void);
void plat_3ds_home_trace(const char *what);
void plat_3ds_home_trace_back(void); /* DKR_HOME_TRACE_BACK: the way back from HOME has begun */
/* DKR_LOG_TAIL: the last log lines to log_tail.txt, if any were logged since the last write (debug builds). */
void plat_3ds_log_tail_write(const char *why);
void plat_3ds_home_trace_end(void);
/* Holds the game (as the HOME menu does) while a network transfer runs, on an Old 3DS (DKR_NET_HOLD). Counted.
 * Returns nonzero if this call holds (or still holds) the game. */
int plat_3ds_hold_game_for_net(int hold);
/* A test-results send is about to run (1) or has ended (0): DKR_NET_HOLD_RUN holds the game for it in a test run too. */
void plat_3ds_net_results_send(int on);
/* Keeps the console awake when the lid closes while held (counted: each hold needs a release). */
void plat_3ds_hold_sleep(int hold);
void plat_3ds_exit(void) __attribute__((noreturn));

/*
 * Pauses the game as if START was pressed (3DS: when the HOME menu opens or the lid closes). The request is set from
 * the system's thread and taken once by the game thread at the start of its next frame.
 */
void plat_request_game_pause(void);
/* Ends the game the normal way, from any thread (after a save restore, or the update's Quit). */
void plat_request_quit(void);
int plat_take_game_pause(void);

/*
 * The game's own menu sounds for taps on the 3DS bottom screen's menu: requested from that screen's thread, played by
 * the game thread at the start of its next frame (thread3_main.c).
 */
enum { PLAT_UI_SOUND_NONE, PLAT_UI_SOUND_SELECT, PLAT_UI_SOUND_MOVE, PLAT_UI_SOUND_BACK };
void plat_request_ui_sound(int sound);
int plat_take_ui_sound(void);

/* Called once the ROM is loaded, before the game starts (the 3DS bottom screen reads its fonts and pictures). */
void plat_rom_loaded(void);

/* Set when the player asks for a snapshot of the next frame (3DS: by touching the bottom screen). */
extern volatile int gPlatSnapshotRequested;
/* The frame number of the last snapshot saved (its files are diff_NNNNN_*), or 0 before the first one. */
extern volatile int gPlatSnapshotSaved;
/* What the player's kart is doing (lap, boost, item, ...), set by the game thread each frame (port_autorun.c) for bug
 * reports to show next to the renderer's frame timing. Kept as raw numbers; only a bug report formats them. */
typedef struct PlatGameNote {
    short racing, lap, checkpoint, bananas, boost, itemType, itemCount, shield, magnet, hit, paused;
    /* 1 while the buttons are steering a menu, not the kart: no race, paused, or the race finished. */
    short menu;
} PlatGameNote;
void plat_set_game_note(const PlatGameNote *note);
/* Copies the latest note from another thread. Returns 0 (and leaves out alone) if the game thread was halfway through
 * setting it each time it looked, so a note is never half of one frame and half of the next. */
int plat_get_game_note(PlatGameNote *out);
/* "lap 2 cp 5 bananas 3 boost 0 item 1/3 shield 0 magnet 0 hit 0", or "not racing". */
void plat_format_game_note(const PlatGameNote *note, char *out, int size);

/* Copies the most recent log lines, oldest first, into out (3DS only; empty elsewhere). Returns the length. */
int plat_log_recent(char *out, int size);
/* How many bytes have been logged so far (3DS only; 0 elsewhere). Shows whether logging is still going on. */
unsigned int plat_log_total(void);

/*
 * Shows a block of text lines (separated by '\n') above the watchdog on the bottom screen of the 3DS, replacing the
 * previous block; ignored elsewhere. Used by the profiler.
 */
void plat_overlay_show(const char *text);
/* The profiler's frame graph over the readout (bottom_screen.h bs_set_frame_graph); count 0 removes it. */
void plat_overlay_graph(const unsigned char *halfMs, const unsigned char *kinds, int count);
/* A tap on the bottom screen's top area while the profiler's readout shows (3DS input thread): the profiler's
 * (port_profile.c prof_monitor_tap). Nonzero if it took it. */
int plat_overlay_tap(int x, int y);
/* Sends the unattended test run's results as a GitHub issue, in the background, if bug reports are set up (3DS). */
void plat_send_test_results(const char *title, const char *summary);
/* A long test run's reports as it goes (the whole game run): PLAT_RESULTS_NEW is plat_send_test_results (a new
 * issue with the result files); PLAT_RESULTS_PROGRESS adds the summary to the run's issue (the first one makes it,
 * without files); PLAT_RESULTS_FINAL does the same with the result files. */
enum { PLAT_RESULTS_NEW, PLAT_RESULTS_PROGRESS, PLAT_RESULTS_FINAL };
void plat_send_test_update(const char *title, const char *summary, int kind);
/* Nonzero while test results wait to be sent or are being sent (the run holds its next race until they are out). */
int plat_test_results_busy(void);
/*
 * The 3DS render target: anti-aliasing (the GPU draws more pixels than the screen has and the display transfer averages
 * them; PLAT_AA_4X twice the resolution both ways, PLAT_AA_2X twice the height only). -1 is the player's setting
 * (the Settings menu, else DKR_AA). Colour and depth are always 32-bit: a 16-bit buffers setting changed the picture,
 * fog among it. The renderer switches between two frames.
 * plat_antialias says what the frames drawn now use (the host build only remembers the setting).
 */
enum { PLAT_AA_OFF, PLAT_AA_4X, PLAT_AA_2X };
void plat_set_gpu_config(int aa);
int plat_antialias(void);
/* Nonzero while the screen shows 800 pixels across (the results' graphics column). */
int plat_wide800_active(void);
/*
 * Widescreen: how much wider than 4:3 the game's camera is to be, 1 for 4:3 or 1.25 to fill the
 * 3DS's 400x240 top screen. Read by the game thread each frame (src/camera.c); the 3DS Settings menu sets it, the host
 * build takes DKR_WIDESCREEN=1.
 */
float plat_aspect_scale(void);
/*
 * The game's vertical field of view (degrees) for the widescreen style: "Wide" keeps it, so the wider picture shows
 * more at the sides and stretches things there more; "Zoomed" narrows it so the sides show what 4:3 did (less at the
 * top and bottom) and nothing is stretched more than on the N64; "Balanced" is half way (in tan terms).
 */
float plat_camera_fov(float fovy);
/* What the style multiplies tan(fovy / 2) by: 1 for Wide, below 1 for the narrower ones (plat_camera_fov). */
float plat_fov_tan_scale(void);
/*
 * The camera's near plane (src/camera.h CAMERA_NEAR): the N64's 10, or 2.5 in widescreen, whose wider picture shows
 * rock faces right beside the camera that 4:3 never reached. Decal pulls and billboards' depth offsets scale with it.
 */
float plat_camera_near(void);
/*
 * Widescreen HUD placement (Settings > Screen > HUD, settings.txt "hudedges", else DKR_HUD_EDGES, on by default): 1
 * moves the race HUD's left and right pieces out to the wide screen's edges (src/game_ui.c), 0 keeps it in the 4:3
 * middle.
 */
int plat_hud_edges(void);
void plat_set_hud_edges(int on);
/*
 * The frame rate cap: the scheduler hands the game each finished frame after 2 retraces (30 fps, the
 * N64 game's own) or, at 60 fps, after 1. The game's logic already steps by however many retraces a frame took, and
 * falls back to 30 fps by itself when frames don't fit in one. plat_set_60fps is for the GPU benchmark (1 on, 0 off,
 * -1 the player's setting: settings.txt "fps60", else DKR_60FPS); the setting is saved by plat_set_60fps_setting.
 */
int plat_frame_retraces(void);
/* Host 60 fps step check (port/host/host_stepdiff.c, DKR_STEPDIFF): runs step() as one 30 fps step and as two 60 fps
 * half steps in forked copies of the game and records what ends up different. Does nothing on the 3DS. */
void plat_step_diff(int updateRate, void (*step)(long), void (*reinput)(long), int context);
void plat_set_60fps(int on);
int plat_60fps_setting(void);
void plat_set_60fps_setting(int on);
/*
 * The Old 3DS 60 fps mode (P55, proposals/3ds-old3ds-60-mode-integration.md): switch DKR_O3DS_60, its default the
 * Test run row's saved choice (settings.txt "o3ds60"). While on (an Old 3DS only): 60 fps cap, anti-aliasing and 800
 * pixels off (unless DKR_O3DS_60_AA), back to 30 with the 3D slider up or more than one player, and the 60-mode
 * defaults table (plat_common.c s60Defaults) gives the speed pieces' switches their 60 fps defaults.
 * DKR_O3DS_60_LOD (env.txt or the 60 fps bench only, default off): the other karts at 4-player model distances in the
 * 60 mode (brings back the swap #548 fixed). Its Test run row went 2026-12-23; a saved "o3ds60lod" is not read.
 * plat_o3ds_60_live: the mode is on and this frame may run at 60 (not 3D, one player).
 */
int plat_o3ds_60_mode(void);
int plat_o3ds_60_live(void);
int plat_o3ds_60_setting(void);
void plat_set_o3ds_60_setting(int on);
/* Set by the renderer (gfx_c3d.c apply_screen_mode) to whether the frames now drawn are in 3D. */
extern volatile int gPlatStereoFrames;
/* The Frame rate row: 30, 60 or the steady 20 (an Old 3DS's choice; three retraces a frame). */
int plat_frame_rate_setting(void);
void plat_set_frame_rate_setting(int fps);
/* The build's version (git describe), as bug reports show it; "host" for a host build without one. */
const char *plat_build_version(void);
/* The version players see, from the newest version tag (port/Makefile): "0.1.0-beta", "0.1.0-beta+3" or "dev". */
const char *plat_version(void);
/* How the sound is being made, for the test runs' results (e.g. "sys/22k/smooth"; "host" on the host). */
const char *plat_audio_setup(void);
/* The share of the system core an Old 3DS lends the renderer (30, 50 or 80 percent), or 0 when it isn't there. */
int plat_renderer_syscore_share(void);
/* P73 (DKR_NDSP_CORE): the sound callback's per-race line (which core ran it, the hand-overs to the system core, the
 * DSP's dropped frames) since the last call with reset 1; "" (0) where there is none (host, no callback). */
int plat_audio_callback_line(int reset, char *out, int size);
/* The sound core checks (DKR_NDSP_CORE_CHECK, DKR_NDSP_CORE_3D_CHECK) into the race's checks (plat_check_report), once
 * a window; called before the race's checks are taken. The host: DKR_HOST_AUDIO_CHECK=1 reports one right, 2 one wrong
 * (the test that the bench's "chk" cells get it). */
void plat_audio_checks_report(void);
/* The renderer's own (P93, DKR_O3DS_60_TRIPLE_CHECK: a race with no frame on the three screen buffers is wrong). */
void plat_gfx_checks_report(void);
/* The GPU's linear memory free now, in KB (textures come from it); 0 where there is none (the host). */
unsigned int plat_gfx_linear_free_kb(void);
/* P75 U3 (DKR_NDSP_CORE 2, DKR_REMOTE_AUTO; proposals/3ds-old3ds-core-balance-u3-plan.md): the four sound callback
 * reasons' counts (core 1 idle, core 0 idle, both busy to core 1, both busy to core 0) and the helper-off fallbacks
 * since the per-race window's start (plat_audio_callback_line with reset 1); zeros where there is none (host). */
void plat_audio_callback_reasons(unsigned int out[5]);
/* DKR_HOME_SOUND (audio_ndsp.c, audio/sound_home.h): holds the sound callback off the helper on core 1 (bit 1: the
 * system core's share goes away; bit 2: the DSP sleeps) and waits until none is in flight: ms waited, -1 after maxMs. */
int plat_audio_home_settle(int bit, int maxMs);
void plat_audio_home_release(int bit);
/* DKR_HOME_SOUND, as 0.3: 1 at the start of the way to the HOME menu or sleep (every callback inline on the ndsp thread
 * from then), 0 when the game is back (the helper again once the DSP is awake too). */
void plat_audio_home_inline(int on);

/*
 * P75 U3: core 0's state, for the sound callback's core (DKR_NDSP_CORE 2) and the frame governor (gfx_rdp.c). One word,
 * changed only with atomic ops (plat_core0_set): PLAT_C0_GAME_WAITING while the game thread is blocked in its two
 * waits (frames.c: the frame slot and the retrace), PLAT_C0_WALK_WORKING while the walk runs a frame (port_gfx_run_frame).
 * Core 0 is idle when the game waits and the walk doesn't (plat_core0_idle: one volatile load, so the ndsp thread,
 * which preempts both, reads the state it interrupted). gPlatCore0IdleNs adds up that idle time: the thread whose
 * change starts an idle spell takes the clock off it, the one whose change ends it adds the clock back, so it is the
 * total only while core 0 is not idle (the walk reads it mid-frame, with its own bit set). Real in release builds.
 * gPlatSoundBias8: the governor's share (0..8 of 8) of the sound callbacks that find both cores busy which go to core 0.
 */
#define PLAT_C0_GAME_WAITING 1
#define PLAT_C0_WALK_WORKING 2
extern volatile int gPlatCore0State;
extern volatile long long gPlatCore0IdleNs;
extern volatile int gPlatSoundBias8;
void plat_core0_set(int bit, int on);
static inline int plat_core0_idle(void) {
    return gPlatCore0State == PLAT_C0_GAME_WAITING;
}

/*
 * Progress counters, for diagnosing hangs: on the 3DS a watchdog shows them on the bottom screen, so the one that
 * stops counting says which part of the game stopped.
 */
enum PlatCounter {
    PLAT_COUNTER_VI,         /* Retraces seen by the VI thread. */
    PLAT_COUNTER_GFX_QUEUED, /* Display lists handed to the RCP by the game. */
    PLAT_COUNTER_GFX_DONE,   /* Display lists the renderer has finished. */
    PLAT_COUNTER_AUDIO,      /* Audio tasks run. */
    PLAT_COUNTER_MAIN,       /* Main (system) loop iterations. */
    PLAT_COUNTER_AUDIO_UNDERRUN, /* Sound buffers queued after the output had run dry (a gap in the sound). */
    PLAT_COUNTER_AUDIO_DROPPED,  /* Sound buffers dropped because the output was full. */
    PLAT_COUNTER_TEXTURE_FAILED, /* Textures the GPU had no memory for (drawn white instead). */
    PLAT_COUNTER_FLASHES,        /* Picture flashes seen in the frame history (a few frames unlike those around). */
    PLAT_COUNTER_AA_FRAMES,      /* Frames drawn while adaptive anti-aliasing was in use (anti-aliased or not). */
    PLAT_COUNTER_AA_LOW_FRAMES,  /* Of those, frames adaptive anti-aliasing drew at the low resolution. */
    PLAT_COUNTER_LATE_RETRACES,  /* Retraces that reached the VI thread more than 3 ms late (3DS, plat_wait_vblank). */
    PLAT_COUNTER_LATE_WAKES,     /* Game threads that ran more than 3 ms after the retrace they waited for (frames.c). */
    PLAT_COUNTER_PANEL_CACHE_WRONG, /* P59 A: pixels the profiler's cached panels drew unlike the old way (_CHECK). */
    PLAT_COUNTER_SCREEN_LOCK_WAIT_US, /* P59 B: microseconds the game waited for the bottom screen's console lock. */
    PLAT_COUNTER_KIT_KARTS,      /* Karts the kart kit drew (gfx_kart_kit.inc); a kit bench race with none is a problem. */
    /* GPU freeze ladder 2 (never cleared; port_autorun.c takes a race's difference: a row whose shader or switch
     * never ran is a problem, not a pass): */
    PLAT_COUNTER_PROG_FULL,      /* Program switches written whole in citro3d's order (DKR_PROG_SWITCH=3 or 4). */
    PLAT_COUNTER_PROG_SLIM,      /* Switches to the slim track program (DKR_TRACK_SLIM), */
    PLAT_COUNTER_PROG_WAVES,     /* to the wave program (DKR_WAVE_SHADER), */
    PLAT_COUNTER_PROG_MTX2,      /* and to the two-matrix program (the kart kit's). */
    PLAT_COUNTER_TABLE_DRAWS,    /* Draws by the sprite table program (DKR_SPRITE_TABLE). */
    PLAT_COUNTER_GS_BATCHES,     /* Sprite point batches the geometry shader drew (DKR_SPRITE_GS=2), */
    PLAT_COUNTER_POINT_BATCHES_CPU, /* and those the backend's CPU made the corners of. */
    /* P86 (never cleared; port_autorun.c takes a race's difference: a kart page race with no paged kart is a
     * problem): */
    PLAT_COUNTER_KIT_PAGED,      /* Karts drawn with their texture page (DKR_KART_PAGE), */
    PLAT_COUNTER_KIT_PAGE_NOMEM, /* pages not made for want of memory, */
    PLAT_COUNTER_KIT_PAGE_EMPTY, /* and karts with no batch a page can hold. */
    PLAT_COUNTER_SPRITE_KIT,     /* P90: sprite tiles the sprite kit wrote (DKR_SPRITE_KIT); Bench 36's proof. */
    PLAT_COUNTER_WATER2,         /* Shader water draws (DKR_GX_WATER2, never cleared): its test rows drew. */
    PLAT_COUNTER_TEXTURE_NO_HEAP, /* Of TEXTURE_FAILED, those the heap had no memory to decode (the rest: the GPU's). */
    PLAT_COUNTER_COUNT
};
extern volatile unsigned int gPlatCounters[PLAT_COUNTER_COUNT];

/*
 * P56 K2: the ARM11's performance counters (DKR_PMU, debug builds, default 0; port/3ds/pmu_3ds.c, stubs elsewhere).
 * plat_pmu_on: 0 off (or not available), 1 PMN1 counts instruction cache misses, 2 data cache read misses (PMN0 the
 * cycles the core waited for instructions in both); P60 A1: 3 PMN0 the cycles stalled on a data hazard, PMN1 the
 * instructions executed; 4 PMN0 the cycles the load/store unit was full, PMN1 data cache write misses; P64: 5 PMN0 data
 * micro TLB misses, 6 PMN0 instruction micro TLB misses, PMN1 main TLB misses in both (events, not cycles; the first
 * frame of each also logs a TLB probe of the heap and linear memory). The counters are per core, not per thread.
 * plat_pmu_frame samples the calling core once a frame for a slot (PLAT_PMU_GAME on the game thread, PLAT_PMU_RENDER on
 * the renderer's core) and adds what it counted since the slot's last sample to the slot's totals.
 */
typedef struct PlatPmuSample {
    unsigned long long cycles, pmn0, pmn1;
    int kind; /* plat_pmu_totals: the DKR_PMU kind of the last frame added (0 none yet) */
} PlatPmuSample;
enum { PLAT_PMU_GAME, PLAT_PMU_RENDER, PLAT_PMU_SLOTS };
int plat_pmu_on(void);
void plat_pmu_thread_start(void); /* Sets the calling core's events (plat_pmu_frame does on a thread's first use). */
/*
 * P93 (DKR_PMU_SECTIONS, port_profile.c): sets the calling core's counters to a kind (1 to 6) for one frame, whatever
 * DKR_PMU says; 0 when they are not available or DKR_PMU is counting. On a PC: made-up counters, for the PC's test.
 */
int plat_pmu_turn(int kind);
void plat_pmu_sample(PlatPmuSample *s);
void plat_pmu_frame(int slot);
void plat_pmu_totals(int slot, PlatPmuSample *sum, unsigned int *frames);
void plat_pmu_exit(void);
/*
 * P60 A2: the VFP's RunFast mode (3DS; nothing elsewhere). Once a frame on the game thread, the walk and the backend:
 * the first call on a thread logs its FPSCR (flush-to-zero, default NaN, traps); DKR_VFP_RUNFAST=1 (default 0) sets
 * flush-to-zero and default NaN with the traps off, re-read when the switches change. thread: a name for the log.
 */
void plat_vfp_frame(const char *thread);
/*
 * P56 K7: the top screen's pictures (3DS; 0 elsewhere, not measured): how many were replaced before they reached the
 * screen (a swap while the one before was still waiting to be shown) and the longest time between two that reached
 * it, since window (0 or 1, the profiler's windows) was restarted. restart: start that window afresh. Returns 1 where
 * measured.
 */
int plat_shown_stats(int window, int restart, unsigned int *replaced, unsigned int *longestGapUs);
/*
 * P56 K9: plat_time_ns calls so far (debug builds). Each thread counts in its own slot, a cache line of its own, so the
 * Old 3DS's two cores don't pass one line back and forth on every clock read; plat_clock_reads sums the slots.
 */
#define PLAT_CLOCK_READ_SLOTS 16
extern __thread volatile unsigned int *gPlatClockReadSlot;
volatile unsigned int *plat_clock_read_slot_new(void);
unsigned int plat_clock_reads(void);
static inline void plat_count_clock_read(void) {
    volatile unsigned int *slot = gPlatClockReadSlot;
    if (__builtin_expect(slot == 0, 0)) {
        slot = plat_clock_read_slot_new();
    }
    (*slot)++;
}

/*
 * Frames the game may run ahead of the renderer: 1 (the N64's: the game builds a frame while the renderer draws the
 * one before, and waits for it) or 2 (one more, so a slow frame in the renderer is absorbed instead of missed, at the
 * cost of one frame of input lag). Saved as renderahead= in settings.txt; DKR_RENDER_AHEAD in env.txt for a test.
 */
int plat_render_ahead(void);
void plat_set_render_ahead(int frames);
/*
 * The game time the frame the renderer is drawing now covers, in retraces (its logic step), set by the renderer thread
 * before each display list. The Old 3DS frame pacer (gfx_c3d.c) shows each frame that long after the one before.
 */
void plat_set_frame_step(int retraces);
int plat_frame_step(void);
/* The two-core renderer (gfx_split.c) going on or off: the system core's share it needs is held only while on. */
void plat_split_render_cores(int on);
/* R5 (DKR_FRAME_DIRECT 2): whether running the whole frame off the game's core needs a thread of its own
 * (PLAT_THREAD_RCP_SOLO), because the renderer's usual thread shares the game's core (an Old 3DS). */
int plat_frame_solo_thread(void);
/* Applies DKR_SPLIT_BELOW_GAME to the two-core renderer's second thread when it shares the game's core. */
void plat_split_backend_priority(void);
/* Whether the renderer's second half can go on the system core instead (a New 3DS); raising/restoring its share
 * there (TRUE when that worked). */
int plat_split_syscore_possible(void);
int plat_split_syscore_share(int on);

/* The usual setting of the switches from the other ports survey (DKR_GPU_TRANSFORM, DKR_TRACK_MESH, DKR_MODEL_MESH,
 * DKR_STEREO_ONCE) while settings.txt has none: off, until hardware says otherwise; a test build can be made with
 * them all on. Settings > Picture changes them mid-race (debug builds): GPU vertex maths 0 off, 1 on, 2 also
 * the track recorded, 3 also models; 3D made once 0 or 1. A DKR_* variable wins over both. */
#ifndef GFX_SURVEY_DEFAULT
#define GFX_SURVEY_DEFAULT 0
#endif
int plat_gpu_maths_setting(void);
void plat_set_gpu_maths_setting(int level);
int plat_stereo_once_setting(void);
void plat_set_stereo_once_setting(int on);

/*
 * The first-run setup (port/src/game/port_setup.c). Whether this platform shows it (the 3DS; the PC build only for
 * DKR_SETUP=1); whether the console's own language is French; whether 60 fps can be had (not on an Old 3DS).
 */
int plat_first_run_setup(void);
int plat_system_french(void);
int plat_can_60fps(void);
/* The picture: 0 sharp (30 fps, 4x anti-aliasing), 1 smooth (60 fps, no anti-aliasing). Saved, used from the next
 * frame. */
int plat_picture_style(void);
void plat_set_picture_style(int smooth);
/* The widescreen setting: 0 off (4:3), 1 Wide, 2 Balanced, 3 Zoomed. Saved, used from the next frame. */
int plat_widescreen_style(void);
void plat_set_widescreen_style(int style);
/* What the renderer thread is doing right now. */
extern const char *volatile gPlatGfxStage;

/*
 * The port's own text in the game's language (port/src/game/port_text.c): english as the game writes it now (French
 * when it is set to FRANCAIS), or english itself when there is no translation; and whether it is French now. The
 * game's menus and the 3DS bottom screen use it; a new label, value or hint needs a line in port_text.c.
 */
const char *port_text(const char *english);
int port_text_french(void);

#ifdef __cplusplus
}
#endif

#endif
