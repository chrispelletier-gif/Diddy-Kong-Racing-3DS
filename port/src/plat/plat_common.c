/* Platform helpers shared by every target (plain C library). */
#include "plat.h"
#include "recorder.h"
#include "settings.h"
#include "file_in_place.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>

volatile unsigned int gPlatCounters[PLAT_COUNTER_COUNT];
/* P56 K9 (plat.h): a slot per thread, 32 bytes apart (the ARM11's cache line); threads past the last share it. */
static volatile unsigned int sClockReadSlots[PLAT_CLOCK_READ_SLOTS][8] __attribute__((aligned(32)));
static volatile int sClockReadSlotsUsed;
__thread volatile unsigned int *gPlatClockReadSlot;

volatile unsigned int *plat_clock_read_slot_new(void) {
    int i = __sync_fetch_and_add(&sClockReadSlotsUsed, 1);
    gPlatClockReadSlot = sClockReadSlots[i < PLAT_CLOCK_READ_SLOTS ? i : PLAT_CLOCK_READ_SLOTS - 1];
    return gPlatClockReadSlot;
}

unsigned int plat_clock_reads(void) {
    unsigned int sum = 0;
    int i;
    for (i = 0; i < PLAT_CLOCK_READ_SLOTS; i++) {
        sum += sClockReadSlots[i][0];
    }
    return sum;
}
volatile unsigned int gPlatOverridesDropped; // Switch overrides the full table turned away (plat.h)
const char *volatile gPlatGfxStage = "not started";
volatile int gPlatSnapshotRequested;
volatile int gPlatSnapshotSaved;
static volatile int sGamePauseRequested;

/* The game note, with a sequence number that is odd while it is being set: a reader that sees the same even number
 * before and after copying it has a whole note. */
static struct {
    volatile unsigned int seq;
    volatile short fields[sizeof(PlatGameNote) / sizeof(short)];
} sGameNote;

void plat_set_game_note(const PlatGameNote *note) {
    const short *in = (const short *) note;
    unsigned int i;
    sGameNote.seq++;
    __sync_synchronize();
    for (i = 0; i < sizeof(PlatGameNote) / sizeof(short); i++) {
        sGameNote.fields[i] = in[i];
    }
    __sync_synchronize();
    sGameNote.seq++;
}

int plat_get_game_note(PlatGameNote *out) {
    PlatGameNote copy;
    short *to = (short *) &copy;
    int tries;
    // Only a few tries: the game thread may be stopped halfway (on the same core, below the reader's priority).
    for (tries = 0; tries < 4; tries++) {
        unsigned int seq = sGameNote.seq, i;
        if (seq & 1) {
            continue;
        }
        __sync_synchronize();
        for (i = 0; i < sizeof(PlatGameNote) / sizeof(short); i++) {
            to[i] = sGameNote.fields[i];
        }
        __sync_synchronize();
        if (sGameNote.seq == seq) {
            *out = copy;
            return 1;
        }
    }
    return 0;
}

void plat_format_game_note(const PlatGameNote *note, char *out, int size) {
    if (!note->racing) {
        plat_snprintf(out, size, "not racing");
        return;
    }
    plat_snprintf(out, size, "lap %d cp %d bananas %d boost %d item %d/%d shield %d magnet %d hit %d", note->lap,
                  note->checkpoint, note->bananas, note->boost, note->itemType, note->itemCount, note->shield,
                  note->magnet, note->hit);
}

void plat_request_game_pause(void) {
    sGamePauseRequested = 1;
}

int plat_take_game_pause(void) {
    if (!sGamePauseRequested) {
        return 0;
    }
    sGamePauseRequested = 0;
    return 1;
}

static volatile int sUiSound;

void plat_request_ui_sound(int sound) {
    sUiSound = sound;
}

int plat_take_ui_sound(void) {
    return __atomic_exchange_n(&sUiSound, PLAT_UI_SOUND_NONE, __ATOMIC_ACQ_REL);
}

/* plat_save_file's temporary copy of a file. */
static void temp_path(char *out, size_t size, const char *path) {
    snprintf(out, size, "%s.tmp", path);
}

/*
 * Moves the finished temporary copy over the file. The 3DS's SD card driver won't rename over a file that exists.
 * Returns 1 when done, 0 when it failed with the old file still there, and -1 when it failed after the old file was
 * removed: the temporary copy is then the only one, and open_for_reading renames it in later.
 */
static int replace_with_temp(const char *temp, const char *path) {
    if (rename(temp, path) == 0) {
        return 1;
    }
    if (remove(path) != 0) {
        // Nothing to remove (a first save), or the old file can't be removed and stays.
        return rename(temp, path) == 0;
    }
    return rename(temp, path) == 0 ? 1 : -1;
}

/* Opens a file, first finishing a save that stopped between removing the old file and renaming the new one in. */
static FILE *open_for_reading(const char *path) {
    FILE *f = fopen(path, "rb");
    char temp[300];

    if (f == NULL) {
        temp_path(temp, sizeof(temp), path);
        if (rename(temp, path) == 0) {
            f = fopen(path, "rb");
        }
    }
    return f;
}

/* SD card use goes on the flight recorder's timeline with how long it took, as it is a usual cause of hitches. */
static const char *base_name(const char *path) {
    const char *slash = strrchr(path, '/');
    return slash != NULL ? slash + 1 : path;
}

static void record_file_use(const char *what, const char *path, long bytes, unsigned long long startNs) {
    rec_event("SD %s %s: %ld bytes, %.1f ms", what, base_name(path), bytes, (plat_time_ns() - startNs) / 1e6);
}

static void *load_file(const char *path, unsigned int *size);

void *plat_load_file(const char *path, unsigned int *size) {
    unsigned long long start = plat_time_ns();
    void *data = load_file(path, size);
    record_file_use(data != NULL ? "read" : "read (none)", path, data != NULL ? (long) *size : 0, start);
    return data;
}

static void *load_file(const char *path, unsigned int *size) {
    FILE *f = open_for_reading(path);
    long len;
    void *data;

    if (f == NULL) {
        return NULL;
    }
    fseek(f, 0, SEEK_END);
    len = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (len <= 0) {
        fclose(f);
        return NULL;
    }
    data = malloc((size_t) len + 1);
    if (data == NULL || fread(data, 1, (size_t) len, f) != (size_t) len) {
        free(data);
        fclose(f);
        return NULL;
    }
    fclose(f);
    ((char *) data)[len] = '\0'; // So a text file can be used as a string (not counted in *size).
    *size = (unsigned int) len;
    return data;
}

int plat_load_file_start(const char *path, void *data, unsigned int size) {
    unsigned long long start = plat_time_ns();
    FILE *f = open_for_reading(path);
    size_t got;

    if (f == NULL) {
        record_file_use("read (none)", path, 0, start);
        return -1;
    }
    got = fread(data, 1, size, f);
    fclose(f);
    record_file_use("read", path, (long) got, start);
    return (int) got;
}

void *plat_file_open_read(const char *path) {
    return fopen(path, "rb");
}

int plat_file_read_at(void *file, unsigned long offset, void *data, unsigned int size) {
    if (file == NULL || fseek((FILE *) file, (long) offset, SEEK_SET) != 0) {
        return -1;
    }
    return (int) fread(data, 1, size, (FILE *) file);
}

void plat_file_close(void *file) {
    if (file != NULL) {
        fclose((FILE *) file);
    }
}

int plat_load_file_part(const char *path, unsigned long offset, void *data, unsigned int size) {
    FILE *f = fopen(path, "rb");
    size_t got = 0;
    if (f == NULL) {
        return -1;
    }
    if (fseek(f, (long) offset, SEEK_SET) == 0) {
        got = fread(data, 1, size, f);
    }
    fclose(f);
    return (int) got;
}

/*
 * Written to a temporary file which then replaces the old one, so that losing power or crashing part way leaves either
 * the old file or the new one, never a cut-off one. Returns 0 if anything failed: the old file is then kept, or if it
 * was already removed, the new one is kept as the temporary copy that the next read renames in.
 */
static int save_file(const char *path, const void *data, unsigned int size);

int plat_save_file(const char *path, const void *data, unsigned int size) {
    unsigned long long start = plat_time_ns();
    int ok = save_file(path, data, size);
    record_file_use(ok ? "write" : "write FAILED", path, (long) size, start);
    return ok;
}

static int save_file(const char *path, const void *data, unsigned int size) {
    char temp[300];
    FILE *f;
    int ok;

    temp_path(temp, sizeof(temp), path);
    f = fopen(temp, "wb");
    if (f == NULL) {
        return 0;
    }
    ok = fwrite(data, 1, size, f) == size;
    ok = fflush(f) == 0 && ok;
    ok = fclose(f) == 0 && ok;
    if (!ok) {
        remove(temp);
        return 0;
    }
    switch (replace_with_temp(temp, path)) {
        case 1:
            return 1;
        case 0:
            remove(temp);
            return 0;
        default:
            // The old file is gone: keep the new copy, the only one left, for open_for_reading to rename in.
            return 0;
    }
}

int plat_save_small_file(const char *path, const char *text, unsigned int length) {
    char padded[FILE_IN_PLACE_SIZE];
    unsigned long long start;
    int done;

    if (!file_in_place_fits(length)) {
        return plat_save_file(path, text, length);
    }
    file_in_place_pad(padded, text, length);
    start = plat_time_ns();
    done = file_overwrite_in_place(path, padded, FILE_IN_PLACE_SIZE);
    if (done == 0) {
        return plat_save_file(path, padded, FILE_IN_PLACE_SIZE); // First write, or a file of another size
    }
    record_file_use(done > 0 ? "write in place" : "write in place FAILED", path, (long) length, start);
    return done > 0;
}

int plat_append_file(const char *path, const void *data, unsigned int size) {
    unsigned long long start = plat_time_ns();
    FILE *f = fopen(path, "ab");
    int ok;

    if (f == NULL) {
        return 0;
    }
    ok = fwrite(data, 1, size, f) == size;
    ok = fclose(f) == 0 && ok;
    record_file_use(ok ? "append" : "append FAILED", path, (long) size, start);
    return ok;
}

void *plat_malloc(size_t size) {
    return malloc(size);
}

void *plat_realloc(void *ptr, size_t size) {
    return realloc(ptr, size);
}

void plat_free(void *ptr) {
    free(ptr);
}

int plat_snprintf(char *buf, size_t size, const char *fmt, ...) {
    va_list args;
    int ret;
    va_start(args, fmt);
    ret = vsnprintf(buf, size, fmt, args);
    va_end(args);
    return ret;
}

void port_log(const char *fmt, ...) {
    char buffer[512];
    va_list args;
    va_start(args, fmt);
    vsnprintf(buffer, sizeof(buffer), fmt, args);
    va_end(args);
    plat_log("%s", buffer);
}

void port_fatal(const char *fmt, ...) {
    char buffer[512];
    va_list args;
    va_start(args, fmt);
    vsnprintf(buffer, sizeof(buffer), fmt, args);
    va_end(args);
    plat_fatal("%s", buffer);
}

#ifdef __3DS__
/* There is no environment on the 3DS, so the same settings can be given as NAME=VALUE lines in env.txt. */
const char *plat_getenv(const char *name) {
    static char *sEnvFile;
    static int sLoaded;
    size_t nameLen = strlen(name);
    char *line;

    if (!sLoaded) {
        char path[256];
        unsigned int size;
        sLoaded = 1;
        snprintf(path, sizeof(path), "%s/env.txt", plat_data_dir());
        sEnvFile = plat_load_file(path, &size);
        if (sEnvFile != NULL) {
            sEnvFile = realloc(sEnvFile, size + 2);
            sEnvFile[size] = 0;
            sEnvFile[size + 1] = 1; // Marks the end; lines are separated by NULs.
            for (line = sEnvFile; *line; line++) {
                if (*line == '\r' || *line == '\n') {
                    *line = 0;
                }
            }
        }
    }
    if (sEnvFile == NULL) {
        return NULL;
    }
    for (line = sEnvFile; *line != 1;) {
        if (strncmp(line, name, nameLen) == 0 && line[nameLen] == '=') {
            return line + nameLen + 1;
        }
        line += strlen(line) + 1;
    }
    return NULL;
}
#else
const char *plat_getenv(const char *name) {
    return getenv(name);
}
#endif

/* The switch bench sets every row's variables at their usual values before a race's own (port_autorun.c apply_config):
 * over 16 names on an Old 3DS on 2026-11-19, when this was 16 and every one past the 16th was dropped without a word, so
 * the later rows raced the usual settings (found by P56's check rows). A full table now says so in the log. */
#define MAX_SWITCH_OVERRIDES 64

static volatile struct {
    const char *volatile name; // NULL: a free entry
    int value;
} sSwitchOverrides[MAX_SWITCH_OVERRIDES];
volatile int gPlatSwitchEpoch;

/* P75 U3: core 0's state and idle time (plat.h plat_core0_set). */
volatile int gPlatCore0State;
volatile long long gPlatCore0IdleNs;
volatile int gPlatSoundBias8;

void plat_core0_set(int bit, int on) {
    int old = on ? __sync_fetch_and_or(&gPlatCore0State, bit) : __sync_fetch_and_and(&gPlatCore0State, ~bit);
    int now = on ? (old | bit) : (old & ~bit);
    int wasIdle = old == PLAT_C0_GAME_WAITING, isIdle = now == PLAT_C0_GAME_WAITING;
    if (wasIdle != isIdle) {
        long long t = (long long) plat_time_ns();
        __sync_fetch_and_add(&gPlatCore0IdleNs, isIdle ? -t : t);
    }
}

/*
 * The Old 3DS 60 fps mode's defaults (P55, proposals/3ds-old3ds-60-mode-integration.md section 1): while DKR_O3DS_60
 * is on, a switch with no bench override and no env.txt line takes its value here instead of its code's fallback, so
 * one line turns a speed piece on for the 60 mode only (30 fps keeps the piece's own default). The mega test branch
 * adds each piece's line as it merges (S1 track baked, S2 kart batches, S4 no walk, S6 sprite shader, ...), and a
 * "piece off" row to the 60 fps bench (port_autorun.c sSwitches60). Rows of the 60 fps bench still win over these.
 */
typedef struct {
    const char *name;
    int value;
} SwitchDefault;
static const SwitchDefault s60Defaults[] = {
    // (Speed pieces go here: { "DKR_...", 1 },)
    // The sound callback stays on the game core at 60: core 1's 80% share is ~13 ms a 60 fps frame and the callback
    // alone takes ~2 ms of it (Bench 18 run 78: DKR_NDSP_CORE 1 is the Old 3DS default for the 30 fps mode only).
    { "DKR_NDSP_CORE", 0 },
    { NULL, 0 },
};
/* DKR_O3DS_60_LOD (needs the owner's OK to ship): the other karts at 4-player model distances, not "always the best
 * model" (objects.c: DKR_RACER_LOD_FAR 0 brings back the DKR_RACER_LOD row, 3 = the 4-player distances). */
static const SwitchDefault s60LodDefaults[] = {
    { "DKR_RACER_LOD_FAR", 0 },
    { "DKR_RACER_LOD", 3 },
    { NULL, 0 },
};

static int switch_read(const char *name, int fallback);
static volatile int sO3ds60Setting = -1, sO3ds60LodSetting = -1;

static void read_o3ds_60_settings(void) {
    if (sO3ds60Setting < 0) {
        sO3ds60LodSetting = settings_get("o3ds60lod", 0) != 0;
        sO3ds60Setting = settings_get("o3ds60", 0) != 0;
    }
}

/* Whether the 60 mode is on (switch_read: no cache, as it runs inside plat_switch's). */
static int o3ds_60_on(void) {
    read_o3ds_60_settings();
    return plat_old_3ds() && switch_read("DKR_O3DS_60", sO3ds60Setting) != 0;
}

/* switch_read, for a switch nothing has set: its 60-mode default in *value, if the mode gives it one. */
static int o3ds_60_default(const char *name, int *value) {
    const SwitchDefault *table;
    int t;
    if (name[0] != 'D' || strncmp(name, "DKR_O3DS_60", 11) == 0 || !o3ds_60_on()) {
        return 0;
    }
    for (t = 0; t < 2; t++) {
        table = t == 0 ? s60Defaults : s60LodDefaults;
        if (t == 1 && switch_read("DKR_O3DS_60_LOD", sO3ds60LodSetting) == 0) {
            break;
        }
        for (; table->name != NULL; table++) {
            if (strcmp(table->name, name) == 0) {
                *value = table->value;
                return 1;
            }
        }
    }
    return 0;
}

#ifndef __3DS__
/*
 * DKR_SWITCH_LIST=file (PC builds only): every switch read that misses plat_switch's cache is written there as
 * "name fallback value". port/tools/release_switch_check.py runs a debug build and a player's build (RELEASE=1) with
 * it and compares the two lists, so that a default can't be compiled out of the player's build unnoticed (as the
 * Old 3DS's kart chunks were, 985af9a to b0bfa08).
 */
static void switch_list_note(const char *name, int fallback, int value) {
    static FILE *volatile sFile;
    static volatile int sState; // 0 not looked at, 1 off, 2 on
    if (sState == 1) {
        return;
    }
    if (sState == 0) {
        const char *path = getenv("DKR_SWITCH_LIST");
        FILE *f = path != NULL && path[0] != '\0' ? fopen(path, "a") : NULL;
        if (f == NULL) {
            sState = 1;
            return;
        }
        if (!__sync_bool_compare_and_swap(&sFile, NULL, f)) {
            fclose(f); // Another thread opened it first
        }
        sState = 2;
    }
    fprintf(sFile, "%s %d %d\n", name, fallback, value);
    fflush(sFile);
}
#else
#define switch_list_note(name, fallback, value) ((void) 0)
#endif

static int switch_read_now(const char *name, int fallback);
static int switch_read(const char *name, int fallback) {
    int value = switch_read_now(name, fallback);
    switch_list_note(name, fallback, value);
    return value;
}

static int switch_read_now(const char *name, int fallback) {
    const char *env;
    int i;
    for (i = 0; i < MAX_SWITCH_OVERRIDES; i++) {
        const char *entry = sSwitchOverrides[i].name;
        if (entry != NULL && strcmp(entry, name) == 0) {
            __sync_synchronize(); // Pairs with plat_override_switch's: the value is read after the name.
            return sSwitchOverrides[i].value;
        }
    }
    env = plat_getenv(name);
    // The GPU route's switches default on unless env.txt or the switch bench says otherwise.
    if (env == NULL) {
        // GPU vertex maths (DKR_GPU_TRANSFORM, GPU_LIGHT) off: it lost on the Old 3DS (issue #406), and
        // the user wants it off by default with one bench row turning it on (2026-11-05).
        // DKR_TEX_VRAM is not here: its default is the backend's own (tex_vram_default in port/3ds/gfx_c3d.c: on for
        // the Old 3DS since v28, benches #432/#436, after the race-start stalls of issues #406/#407; off elsewhere).
        static const char *const sOn[] = { "DKR_MODEL_MESH", "DKR_NATIVE_DRAW" };
        for (i = 0; i < (int) (sizeof(sOn) / sizeof(sOn[0])); i++) {
            if (strcmp(sOn[i], name) == 0) {
                return 1;
            }
        }
        if (o3ds_60_default(name, &fallback)) {
            return fallback;
        }
    }
    return env != NULL ? atoi(env) : fallback;
}

/* v27: a switch's answer kept per thread, by the name's address and the fallback, until the bench changes the
 * overrides (gPlatSwitchEpoch). env.txt is read once, so nothing else can change an answer. The game thread asked
 * ~3,500 times a frame (set_temp_model_transforms, plat_render_ahead), each a scan of the overrides and env.txt:
 * 3.6% of its time on PC. DKR_SWITCH_CACHE=0 (env.txt only) reads every time, as before. */
/* v29: 256 slots in pairs, the name's address hashed (64 direct slots by the address had busy names share one: the
 * renderer read DKR_SPLIT_RENDER from env.txt every frame). */
#define SWITCH_CACHE_SLOTS 256
typedef struct {
    const char *name;
    int fallback, value, epoch;
} SwitchCacheEntry;
static __thread SwitchCacheEntry sSwitchCache[SWITCH_CACHE_SLOTS];
static volatile int sSwitchCacheOn = -1;

int plat_switch(const char *name, int fallback) {
    SwitchCacheEntry *e;
    int epoch;
    if (sSwitchCacheOn <= 0) {
        if (sSwitchCacheOn == 0) {
            return switch_read(name, fallback);
        }
        {
            const char *env = plat_getenv("DKR_SWITCH_CACHE");
            sSwitchCacheOn = env == NULL || atoi(env) != 0;
        }
        if (!sSwitchCacheOn) {
            return switch_read(name, fallback);
        }
    }
    epoch = gPlatSwitchEpoch + 1; // + 1: an empty slot (epoch 0) never matches
    {
        unsigned h = (unsigned) (((unsigned long) name >> 2) * 2654435761u) >> 24; // 8 bits: SWITCH_CACHE_SLOTS
        SwitchCacheEntry *a = &sSwitchCache[h & ~1u], *b = a + 1;
        if (a->name == name && a->fallback == fallback && a->epoch == epoch) {
            return a->value;
        }
        if (b->name == name && b->fallback == fallback && b->epoch == epoch) {
            return b->value;
        }
        // A miss replaces the older answer of the pair (b): the newer one moves up to a.
        *b = *a;
        e = a;
    }
    {
        e->value = switch_read(name, fallback);
        e->name = name;
        e->fallback = fallback;
        e->epoch = epoch;
    }
    return e->value;
}

static PLAT_COLD void override_table_full(const char *name, int value) {
    gPlatOverridesDropped++;
    plat_log("switch override table full (%d): %s=%d NOT applied", MAX_SWITCH_OVERRIDES, name, value);
}

void plat_override_switch(const char *name, int value) {
    int i, free = -1;
    for (i = 0; i < MAX_SWITCH_OVERRIDES; i++) {
        const char *entry = sSwitchOverrides[i].name;
        if (entry != NULL && strcmp(entry, name) == 0) {
            break;
        }
        if (sSwitchOverrides[i].name == NULL && free < 0) {
            free = i;
        }
    }
    if (i == MAX_SWITCH_OVERRIDES) {
        i = free;
    }
    if (i < 0) {
        if (value >= 0) {
            override_table_full(name, value);
        }
        return;
    }
    if (value < 0) {
        // Removing: only the name is cleared, so a reader on the other core sees the old value or no entry, never -1
        // (which "!= 0" tests take for on) under the switch's name (review F, finding 9).
        sSwitchOverrides[i].name = NULL;
    } else {
        // The value before the name, as the renderer may be reading the table on the other core.
        sSwitchOverrides[i].value = value;
        __sync_synchronize();
        sSwitchOverrides[i].name = name;
    }
    gPlatSwitchEpoch++;
}

void plat_clear_switch_overrides(void) {
    int i;
    for (i = 0; i < MAX_SWITCH_OVERRIDES; i++) {
        sSwitchOverrides[i].name = NULL;
    }
    gPlatSwitchEpoch++;
}

int plat_list_dir(const char *dir, char *names, int nameSize, int maxNames) {
    return plat_list_dir_prefix(dir, "", names, nameSize, maxNames);
}

int plat_list_dir_prefix(const char *dir, const char *prefix, char *names, int nameSize, int maxNames) {
    DIR *d = opendir(dir);
    struct dirent *entry;
    size_t prefixLength = strlen(prefix);
    int count = 0;

    if (d == NULL) {
        return 0;
    }
    while (count < maxNames && (entry = readdir(d)) != NULL) {
        if (entry->d_name[0] == '.' || (int) strlen(entry->d_name) >= nameSize ||
            strncmp(entry->d_name, prefix, prefixLength) != 0) {
            continue;
        }
        strcpy(names + count * nameSize, entry->d_name);
        count++;
    }
    closedir(d);
    return count;
}

int plat_list_dir_last(const char *dir, char *names, int nameSize, int maxNames) {
    DIR *d = opendir(dir);
    struct dirent *entry;
    int count = 0, i, lowest;

    if (d == NULL) {
        return 0;
    }
    while ((entry = readdir(d)) != NULL) {
        if (entry->d_name[0] == '.' || (int) strlen(entry->d_name) >= nameSize) {
            continue;
        }
        if (count < maxNames) {
            strcpy(names + count * nameSize, entry->d_name);
            count++;
            continue;
        }
        // Full: the new name takes the place of the one that sorts first, if it sorts after it.
        lowest = 0;
        for (i = 1; i < count; i++) {
            if (strcmp(names + i * nameSize, names + lowest * nameSize) < 0) {
                lowest = i;
            }
        }
        if (count > 0 && strcmp(entry->d_name, names + lowest * nameSize) > 0) {
            strcpy(names + lowest * nameSize, entry->d_name);
        }
    }
    closedir(d);
    return count;
}

const char *plat_build_version(void) {
#ifdef PORT_BUILD_VERSION
    return PORT_BUILD_VERSION;
#else
    /* the host preview names a build as a device shows it (git describe), not "host" */
    const char *e = getenv("DKR_BUILD_VERSION");
    return e != NULL && e[0] != '\0' ? e : "host";
#endif
}

const char *plat_version(void) {
#ifdef PORT_VERSION
    return PORT_VERSION;
#else
    return "host";
#endif
}

/* The render ahead setting (see plat.h): -1 until first read. */
static volatile int sRenderAhead = -1;

int plat_render_ahead(void) {
    if (sRenderAhead < 0) {
        const char *env = plat_getenv("DKR_RENDER_AHEAD");
        // 1 everywhere. An Old 3DS rendered ahead by 2 while its renderer and game took turns on one core (switch
        // benches #244, #245); with the two-core renderer, 1 kept 97% of frames at 30 like 2 did (#266), a frame
        // sooner.
        int frames = settings_get("renderahead", env != NULL ? atoi(env) : 1);
        sRenderAhead = frames == 2 ? 2 : 1;
        plat_log("render ahead: %d frame%s", sRenderAhead, sRenderAhead == 1 ? "" : "s");
    }
    return plat_switch("BENCH_RENDER_AHEAD", sRenderAhead); // The switch bench may set its own
}

// Per thread: the walk sets it for the frame it walks, the two-core renderer's second thread for the frame it ends.
static __thread int sFrameStep;

void plat_set_frame_step(int retraces) {
    sFrameStep = retraces;
}

int plat_frame_step(void) {
    return sFrameStep;
}

void plat_set_render_ahead(int frames) {
    sRenderAhead = frames == 2 ? 2 : 1;
    settings_set("renderahead", sRenderAhead);
}

/* The other ports survey's switches (see plat.h): -1 until first read. */
static volatile int sGpuMaths = -1, sStereoOnce = -1;

int plat_gpu_maths_setting(void) {
    if (sGpuMaths < 0) {
        sGpuMaths = settings_get("gpumaths", GFX_SURVEY_DEFAULT ? 3 : 0) & 3;
    }
    return sGpuMaths;
}

void plat_set_gpu_maths_setting(int level) {
    sGpuMaths = level & 3;
    settings_set("gpumaths", sGpuMaths);
}

int plat_stereo_once_setting(void) {
    if (sStereoOnce < 0) {
        // On by default on an Old 3DS since build 11 (owner's OK 2026-12-13 through the task board's card "3D uses the
        // fast path"; Bench 35 run 110: with DKR_STEREO_FAST and DKR_STEREO_CULL, Whale Bay and Jungle Falls hold a
        // 1% low of 29.6 fps in 3D where each eye drawn gave 19.3). A value the player saved still wins.
        sStereoOnce = settings_get("stereoonce", GFX_SURVEY_DEFAULT || plat_old_3ds()) != 0;
    }
    return sStereoOnce;
}

void plat_set_stereo_once_setting(int on) {
    sStereoOnce = on != 0;
    settings_set("stereoonce", sStereoOnce);
}

/* The 60 fps setting (see plat_frame_retraces): -1 until first read. sFps60 is what frames use now. sFps20 is the
 * steady 20 fps cap (settings.txt "fps20", else DKR_20FPS) for an Old 3DS that can't keep 30: every frame then takes
 * three retraces instead of jumping between two and three; 60 fps wins over it. It was an Old 3DS's default until the
 * two-core renderer (P21, switch bench #263: 29 fps, 93% of frames at 30) made 30 the Old 3DS's target. */
static volatile int sFps60Setting = -1, sFps60, sFps20;

static void read_60fps_setting(void) {
    if (sFps60Setting < 0) {
        const char *env = plat_getenv("DKR_60FPS");
        const char *env20 = plat_getenv("DKR_20FPS");
        sFps60Setting = settings_get("fps60", env != NULL && atoi(env) != 0) != 0;
        sFps60 = sFps60Setting;
        sFps20 = settings_get("fps20", env20 != NULL && atoi(env20) != 0) != 0;
        plat_log("frame rate cap: %d fps", sFps60 ? 60 : sFps20 ? 20 : 30);
    }
}

int plat_frame_retraces(void) {
    int pinned = plat_switch("DKR_FPS_PIN", 0); // The switch bench's own frame rate (20, 30 or 60).
    read_60fps_setting();
    if (pinned == 20 || pinned == 30 || pinned == 60) {
        return 60 / pinned;
    }
    if (plat_o3ds_60_mode()) {
        return plat_o3ds_60_live() ? 1 : 2;
    }
    return sFps60 ? 1 : sFps20 ? 3 : 2;
}

/* The Old 3DS 60 fps mode (plat.h). */
volatile int gPlatStereoFrames;
extern int get_number_of_active_players(void) __attribute__((weak)); // The game's (src/menu.c); absent in tools

int plat_o3ds_60_mode(void) {
    read_o3ds_60_settings();
    return plat_old_3ds() && plat_switch("DKR_O3DS_60", sO3ds60Setting) != 0;
}

/* 60 only in 2D with one player (route plan section 5: 3D and multiplayer stay 30). */
int plat_o3ds_60_live(void) {
    if (!plat_o3ds_60_mode() || gPlatStereoFrames) {
        return 0;
    }
    return get_number_of_active_players == NULL || get_number_of_active_players() <= 1;
}

int plat_o3ds_60_setting(void) {
    read_o3ds_60_settings();
    return sO3ds60Setting;
}

void plat_set_o3ds_60_setting(int on) {
    read_o3ds_60_settings();
    sO3ds60Setting = on != 0;
    settings_set("o3ds60", sO3ds60Setting);
    gPlatSwitchEpoch++; // The 60-mode defaults change every switch's answer
    plat_log("Old 3DS 60 fps mode: %s", on ? "on" : "off");
}

int plat_o3ds_60_lod_setting(void) {
    read_o3ds_60_settings();
    return sO3ds60LodSetting;
}

void plat_set_o3ds_60_lod_setting(int on) {
    read_o3ds_60_settings();
    sO3ds60LodSetting = on != 0;
    settings_set("o3ds60lod", sO3ds60LodSetting);
    gPlatSwitchEpoch++;
    plat_log("Old 3DS 60 fps mode, far karts simpler: %s", on ? "on" : "off");
}

int plat_frame_rate_setting(void) {
    read_60fps_setting();
    return sFps60Setting ? 60 : sFps20 ? 20 : 30;
}

void plat_set_frame_rate_setting(int fps) {
    read_60fps_setting();
    sFps20 = fps == 20;
    settings_set("fps20", sFps20);
    plat_set_60fps_setting(fps == 60);
}

void plat_set_60fps(int on) {
    read_60fps_setting();
    sFps60 = on < 0 ? sFps60Setting : on != 0;
}

int plat_60fps_setting(void) {
    read_60fps_setting();
    return sFps60Setting;
}

static int sHudEdges = -1;

int plat_hud_edges(void) {
    if (sHudEdges < 0) {
        const char *env = plat_getenv("DKR_HUD_EDGES");
        sHudEdges = settings_get("hudedges", env != NULL ? atoi(env) != 0 : 1) != 0;
    }
    return sHudEdges;
}

void plat_set_hud_edges(int on) {
    sHudEdges = on != 0;
    settings_set("hudedges", sHudEdges);
}

void plat_set_60fps_setting(int on) {
    read_60fps_setting();
    sFps60Setting = sFps60 = on != 0;
    settings_set("fps60", sFps60Setting);
}

float plat_camera_near(void) {
    return plat_aspect_scale() > 1.0f ? 2.5f : 10.0f;
}

/* A line to the file named by environment variable `name` (one trace file per run, opened on the first call; nothing
 * when the variable is unset). Used by DKR_SYNTH_TRACE (voices.c). */
void plat_trace(const char *name, const char *fmt, ...) {
    static int sInit;
    static FILE *sFile;
    va_list ap;

    if (!sInit) {
        const char *path = plat_getenv(name);
        sInit = 1;
        sFile = (path != NULL && path[0] != '\0') ? fopen(path, "w") : NULL;
    }
    if (sFile == NULL) {
        return;
    }
    va_start(ap, fmt);
    vfprintf(sFile, fmt, ap);
    va_end(ap);
}

/* P59 E: the self-checks' totals (plat.h plat_check_report) */
static unsigned sChecksRun, sChecksWrong;
static const char *volatile sFirstWrong;
static volatile unsigned sChecksEpoch;

/* The profiler's page 1 (DKR_PROF_VERDICT): the totals so far, read without starting them again. */
void plat_checks_peek(unsigned *run, unsigned *wrong, const char **firstWrong) {
    const char *first = sFirstWrong;
    *run = __atomic_load_n(&sChecksRun, __ATOMIC_RELAXED);
    *wrong = __atomic_load_n(&sChecksWrong, __ATOMIC_RELAXED);
    *firstWrong = first != NULL ? first : "";
}

unsigned plat_checks_epoch(void) {
    return sChecksEpoch;
}

void plat_check_report(const char *name, int wrong) {
    __atomic_fetch_add(&sChecksRun, 1, __ATOMIC_RELAXED);
    if (wrong) {
        __atomic_fetch_add(&sChecksWrong, 1, __ATOMIC_RELAXED);
        if (sFirstWrong == NULL) {
            sFirstWrong = name;
        }
    }
}

void plat_checks_take(unsigned *run, unsigned *wrong, const char **firstWrong) {
    *run = __atomic_exchange_n(&sChecksRun, 0, __ATOMIC_RELAXED);
    *wrong = __atomic_exchange_n(&sChecksWrong, 0, __ATOMIC_RELAXED);
    *firstWrong = sFirstWrong != NULL ? sFirstWrong : "";
    sFirstWrong = NULL;
    sChecksEpoch++;
}
