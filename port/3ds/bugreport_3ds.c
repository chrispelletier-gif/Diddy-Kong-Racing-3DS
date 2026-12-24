/*
 * Bug reports straight from the console, as GitHub issues (src/plat/bugreport.c does the sending).
 *
 * - Holding SELECT and touching the bottom screen, or "Send a bug report" in its Settings menu, takes a snapshot and sends it
 *   with the log.
 * - The unattended test run sends its results when it ends, and its crashes without asking at the next start.
 * - A crash writes sdmc:/3ds/dkr/crash.txt (registers, stack, recent log) and ends the program.
 * - If the last run did not end normally (a crash, a freeze that needed the power button), the next start offers to
 *   send its log and crash.txt.
 *
 * Sending needs sdmc:/3ds/dkr/bugreport.txt with a line "token=<GitHub token>" (see the README).
 *
 * A player's build (plat.h PLAT_DEBUG_TOOLS) has only the crash handler and keeps the last run's files: no reports.
 */
#include <3ds.h>
#include <malloc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#include "plat/plat.h"
#include "plat/recorder.h"
#include "plat/settings.h"
#include "audio/voices.h"
#if PLAT_DEBUG_TOOLS
void gfxb_3ds_home_check_text(char *out, int size); // gpu_home_check.inc
#include "plat/bugreport.h"
#include "net_3ds.h"
#include "panic_check.h"
#endif

#ifndef PORT_BUILD_VERSION
#define PORT_BUILD_VERSION "unknown"
#endif

#define DATA_DIR "sdmc:/3ds/dkr"
#define CONFIG_PATH DATA_DIR "/bugreport.txt"
#define RUNNING_PATH DATA_DIR "/running"
#define DEFAULT_REPO "chrispelletier-gif/Diddy-Kong-Racing-3DS"
#define REPORT_LABEL "3ds-bug-report"
/* Compressed size of all the files of one report; each 45 KB is one comment on the issue. */
#define MAX_ATTACHMENT_BYTES (900 * 1024)
#define MAX_FILES 20 /* 18, plus last_send_error.txt (DKR_SEND_REASON) and memtest_log.txt */
/* DKR_NET_RESEND_BOOT: the files a results send lost, which the next start sends (bugreport.c bugreport_send_pending). */
#define PENDING_PATH DATA_DIR "/send_pending.txt"

#include "plat/heap_probe.h"
extern u32 __ctru_heap_size;
int port_gfx_frame_count(void);

#if PLAT_DEBUG_TOOLS
enum ReportKind {
    REPORT_BUTTON,       /* SELECT + touch during the game. */
    REPORT_LAST_CRASHED, /* The last run crashed (crash.txt). */
    REPORT_LAST_UNENDED, /* The last run never reached its normal exit. */
    REPORT_TEST_RUN,     /* The results of the unattended test run (port_autorun.c). */
    REPORT_PICTURE,      /* A picture of the bottom screen (Tools page), for checking its layout. */
};

typedef struct ReportConfig {
    char token[256];
    char repo[128];
    char apiUrl[128];
} ReportConfig;

/* "name=value" lines; '#' starts a comment. Returns nonzero if there is a token. */
static int load_config(ReportConfig *config) {
    unsigned int size;
    char *text = plat_load_file(CONFIG_PATH, &size), *line, *next;

    memset(config, 0, sizeof(*config));
    snprintf(config->repo, sizeof(config->repo), "%s", DEFAULT_REPO);
    snprintf(config->apiUrl, sizeof(config->apiUrl), "%s", "https://api.github.com");
    if (text == NULL) {
        return 0;
    }
    for (line = text; line != NULL && *line; line = next) {
        char *value, *end;
        next = strpbrk(line, "\r\n");
        if (next != NULL) {
            *next++ = '\0';
        }
        while (*line == ' ' || *line == '\t') {
            line++;
        }
        value = strchr(line, '=');
        if (*line == '#' || value == NULL) {
            continue;
        }
        *value++ = '\0';
        while (*value == ' ' || *value == '\t') {
            value++;
        }
        end = value + strlen(value);
        while (end > value && (end[-1] == ' ' || end[-1] == '\t')) {
            *--end = '\0';
        }
        for (end = line + strlen(line); end > line && (end[-1] == ' ' || end[-1] == '\t');) {
            *--end = '\0';
        }
        if (strcmp(line, "token") == 0) {
            snprintf(config->token, sizeof(config->token), "%s", value);
        } else if (strcmp(line, "repo") == 0) {
            snprintf(config->repo, sizeof(config->repo), "%s", value);
        } else if (strcmp(line, "api") == 0) {
            snprintf(config->apiUrl, sizeof(config->apiUrl), "%s", value);
        }
    }
    free(text);
    return config->token[0] != '\0';
}

#endif

static int file_exists(const char *path) {
    struct stat st;
    return stat(path, &st) == 0;
}

static void move_file(const char *from, const char *to) {
    remove(to);
    rename(from, to);
}

/*
 * Crashes. The handler runs on the crashed thread with a stack of its own. It cannot trust the C library's locks or
 * the heap (the crash may have been inside malloc), so it formats into a static buffer and writes with the FS
 * service directly.
 */
static __thread const char *sThreadName;
/*
 * Each watched thread has its own handler stack: the kernel puts the exception's details on it, so two threads that
 * crash at once (the game's and the renderer on the other core) must not share one. A thread past the last one shares
 * the last. Only one handler formats and writes at a time (sCrashing); another waits for it, then exits with it.
 */
#define CRASH_STACKS 16
#define CRASH_STACK_SIZE 0x2000
static u8 sCrashStacks[CRASH_STACKS][CRASH_STACK_SIZE] __attribute__((aligned(8)));
static int sCrashStackCount;
static volatile int sCrashing;
static char sCrashText[24 * 1024];

static void crash_write_file(const char *path, const char *text, u32 length) {
    Handle file;
    u32 written;
    if (R_FAILED(FSUSER_OpenFileDirectly(&file, ARCHIVE_SDMC, fsMakePath(PATH_EMPTY, ""), fsMakePath(PATH_ASCII, path),
                                         FS_OPEN_WRITE | FS_OPEN_CREATE, 0))) {
        return;
    }
    FSFILE_SetSize(file, 0);
    FSFILE_Write(file, &written, 0, text, length, FS_WRITE_FLUSH);
    FSFILE_Close(file);
}

void plat_audio_crash_silence(void);

/* The end of a crash's report: the recent log after the text so far, both files written, the sound stopped, then back
 * to the Homebrew Launcher; the next start offers to send the report. */
static void crash_finish(int length) {
    if (length < (int) sizeof(sCrashText) - 1) {
        length += snprintf(sCrashText + length, sizeof(sCrashText) - length, "\nrecent log:\n");
    }
    if (length < (int) sizeof(sCrashText) - 1) {
        length += plat_log_recent(sCrashText + length, sizeof(sCrashText) - length);
    }
    if (length > (int) sizeof(sCrashText) - 1) {
        length = sizeof(sCrashText) - 1;
    }
    crash_write_file("/3ds/dkr/crash.txt", sCrashText, length);
#if PLAT_DEBUG_TOOLS
    // The flight recorder as it is, for the next start's report to turn into a timeline.
    crash_write_file("/3ds/dkr/crash_rec.bin", (const char *) rec_state(), sizeof(RecState));
#endif
    plat_audio_crash_silence(); // The DSP's voices (audio_ndsp.c)
    svcExitProcess();
}

static void crash_handler(ERRF_ExceptionInfo *info, CpuRegisters *regs) {
    static const char *const sTypes[] = { "prefetch abort", "data abort", "undefined instruction", "VFP exception" };
    int length = 0, i;
    const u32 *sp = (const u32 *) regs->sp;

    if (__atomic_exchange_n(&sCrashing, 1, __ATOMIC_ACQUIRE)) {
        // Another thread is writing its crash: that one is reported, and it ends the process.
        for (;;) {
            svcSleepThread(1000000000LL);
        }
    }
#define ADD(...) length += snprintf(sCrashText + length, sizeof(sCrashText) - length, __VA_ARGS__)
    ADD("%s in thread %s\n", (u32) info->type < 4 ? sTypes[info->type] : "exception",
        sThreadName != NULL ? sThreadName : "main");
    ADD("pc %08lx lr %08lx far %08lx fsr %08lx\n", regs->pc, regs->lr, info->far, info->fsr);
    ADD("build %s\n", PORT_BUILD_VERSION);
    ADD("renderer: %s, frame %d\n", gPlatGfxStage != NULL ? gPlatGfxStage : "-", port_gfx_frame_count());
    for (i = 0; i < 13; i++) {
        ADD("r%-2d %08lx%s", i, regs->r[i], (i % 4 == 3) ? "\n" : "  ");
    }
    ADD("sp  %08lx  cpsr %08lx\n\nstack:\n", regs->sp, regs->cpsr);
    // The stack is only read if the stack pointer looks like it points at memory (heap or a thread stack).
    if ((regs->sp & 3) == 0 && regs->sp >= 0x08000000 && regs->sp < 0x10000000) {
        for (i = 0; i < 128; i++) {
            ADD("%08lx%s", sp[i], (i % 8 == 7) ? "\n" : " ");
        }
    }
#undef ADD
    crash_finish(length);
}

/*
 * DKR_PANIC_REPORT (review A1, default 1). libctru stops on a "can't happen" (a full GPU queue in gxCmdQueueAdd, a
 * queue cleared while it runs, ndsp/DSP errors) with svcBreak(USERBREAK_PANIC). Under Luma3DS that break comes back as
 * an exception whose handler (crash_handler) wrote a 0-byte crash.txt and froze the console in its first file call
 * (#748-#751, likely). Linked with --wrap=svcBreak (Makefile): a panic is written up here first, in user mode, from the
 * thread that hit it, and the application closes as after any crash. 0: straight to svcBreak, as before.
 * Read once at start-up (bugreport_boot): the panics before main (__system_allocateHeaps, main_3ds.c, and libctru's own
 * start) come before the heap, the thread's variables and the SD card, so they go straight to svcBreak too.
 */
static volatile int sPanicReport;
void __real_svcBreak(UserBreakType breakReason);
__attribute__((used)) void __wrap_svcBreak(UserBreakType breakReason) {
    u32 caller = (u32) __builtin_return_address(0);
    int length = 0;
    if (breakReason != USERBREAK_PANIC || !sPanicReport) {
        __real_svcBreak(breakReason);
        return;
    }
    if (__atomic_exchange_n(&sCrashing, 1, __ATOMIC_ACQUIRE)) {
        for (;;) {
            svcSleepThread(1000000000LL);
        }
    }
#define ADD(...) length += snprintf(sCrashText + length, sizeof(sCrashText) - length, __VA_ARGS__)
    ADD("libctru panic (svcBreak) in thread %s\n", sThreadName != NULL ? sThreadName : "main");
    ADD("pc %08lx lr %08lx far 00000000 fsr 00000000\n", caller, caller); // the call to svcBreak (dkr.map names it)
    ADD("build %s\n", PORT_BUILD_VERSION);
    ADD("renderer: %s, frame %d\n", gPlatGfxStage != NULL ? gPlatGfxStage : "-", port_gfx_frame_count());
#undef ADD
    crash_finish(length);
}

/* P59 C: the watched threads, for gpu_hang.txt (bugreport_thread_list) */
static const char *sWatchedName[CRASH_STACKS];
static Handle sWatchedHandle[CRASH_STACKS];
static s32 sWatchedCore[CRASH_STACKS], sWatchedPrio[CRASH_STACKS];

/* Each watched thread: its name, the core it started on, its priority then and now (0x18 highest, 0x3F lowest). */
int bugreport_thread_list(char *out, int size) {
    int i, n = __atomic_load_n(&sCrashStackCount, __ATOMIC_RELAXED), length = 0;
    n = n > CRASH_STACKS ? CRASH_STACKS : n;
    for (i = 0; i < n && length < size; i++) {
        s32 now = -1;
        if (sWatchedName[i] == NULL) {
            continue;
        }
        if (sWatchedHandle[i] != 0 && R_FAILED(svcGetThreadPriority(&now, sWatchedHandle[i]))) {
            now = -1;
        }
        length += snprintf(out + length, size - length, "  thread %-22s core %ld priority 0x%02lX at start, now %s%02lX\n",
                           sWatchedName[i], (long) sWatchedCore[i], (unsigned long) sWatchedPrio[i],
                           now >= 0 ? "0x" : "?", (unsigned long) (now >= 0 ? now : 0));
    }
    return length < size ? length : size - 1;
}

void bugreport_watch_thread(const char *name) {
    int slot = __atomic_fetch_add(&sCrashStackCount, 1, __ATOMIC_RELAXED);
    if (slot >= CRASH_STACKS) {
        slot = CRASH_STACKS - 1;
    }
    {
        Thread self = threadGetCurrent();
        s32 prio = -1;
        svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
        sWatchedHandle[slot] = self != NULL ? threadGetHandle(self) : 0;
        sWatchedCore[slot] = svcGetProcessorID();
        sWatchedPrio[slot] = prio;
        sWatchedName[slot] = name;
    }
    sThreadName = name;
    threadOnException(crash_handler, sCrashStacks[slot] + CRASH_STACK_SIZE, WRITE_DATA_TO_HANDLER_STACK);
}

#if PLAT_DEBUG_TOOLS
/* Building the report. */

typedef struct Report {
    int kind;
    char title[160];
    char *body;
    const char *extra; /* REPORT_TEST_RUN: the run's summary. */
    char *recSummary;  /* The flight recorder's summary (rec_format_summary), or NULL. */
    char game[512];    /* What the game was doing, in words (REPORT_BUTTON). */
    char sendTrace[400]; /* REPORT_LAST_UNENDED: the step a send froze at (last_send_trace.txt), or "". */
    char homeTrace[1200]; /* REPORT_LAST_UNENDED: the HOME menu's steps when it froze (last_home_trace.txt), or "". */
    BugReportFile files[MAX_FILES];
    int fileCount;
    int keepPending; /* DKR_NET_RESEND_BOOT: a results send, whose lost files the next start sends (PENDING_PATH) */
    int bodyKept; /* DKR_SEND_BODY_KEEP: body came from bugreport_body_take (bugreport_body_give returns it) */
} Report;

/* Whether a saved recent frame (width, height, then BGR8) is more than one 400-row picture. */
static int recent_frame_is_large(const char *name) {
    char path[160];
    u32 header[2] = { 0, 0 };
    FILE *f;
    snprintf(path, sizeof(path), "%s/%s", DATA_DIR, name);
    f = fopen(path, "rb");
    if (f == NULL) {
        return 0;
    }
    if (fread(header, sizeof(header), 1, f) != 1) {
        header[1] = 0;
    }
    fclose(f);
    return header[1] > 400;
}

static void add_file_in(Report *report, const char *dir, const char *name) {
    char path[256];
    unsigned int size = 0;
    unsigned char *data;
    BugReportFile *file;

    if (report->fileCount >= MAX_FILES) {
        return;
    }
    snprintf(path, sizeof(path), "%s/%s", dir, name);
    if (strstr(name, "_gpu.bin") == NULL && plat_switch("DKR_NET_STREAM", 1) != 0) {
        // Read from the SD card a piece at a time as it is sent (bugreport.c post_file_streamed): a long test run's
        // results files no longer have to fit in the heap at once (Old 3DS runs 52 and 54 sent nothing).
        struct stat st;
        if (stat(path, &st) != 0 || st.st_size <= 0) {
            return;
        }
        file = &report->files[report->fileCount++];
        file->name = strdup(name);
        file->data = NULL;
        file->size = (unsigned int) st.st_size;
        file->path = strdup(path);
        return;
    }
    data = plat_load_file(path, &size);
    if (data == NULL) {
        return;
    }
    // GPU captures of an anti-aliased frame are twice the size of the screen in each direction. They are shrunk the
    // way the display does it, so the report stays small; diff_frames.py takes either size.
    if (strstr(name, "_gpu.bin") != NULL && size >= 8) {
        u32 w, h, x, y;
        memcpy(&w, data, 4);
        memcpy(&h, data + 4, 4);
        if (w > 240 && w % 2 == 0 && h % 2 == 0 && size >= 8 + w * h * 4) {
            const u8 *in = data + 8;
            u8 *out = data + 8;
            for (y = 0; y < h / 2; y++) {
                for (x = 0; x < w / 2; x++) {
                    int c;
                    for (c = 0; c < 4; c++) {
                        const u8 *p = in + ((y * 2) * w + x * 2) * 4 + c;
                        out[(y * (w / 2) + x) * 4 + c] = (p[0] + p[4] + p[w * 4] + p[w * 4 + 4] + 2) / 4;
                    }
                }
            }
            w /= 2;
            h /= 2;
            memcpy(data, &w, 4);
            memcpy(data + 4, &h, 4);
            size = 8 + w * h * 4;
        }
    }
    file = &report->files[report->fileCount++];
    file->name = strdup(name);
    file->data = data;
    file->size = size;
}

static void add_file(Report *report, const char *name) {
    add_file_in(report, DATA_DIR, name);
}

static void free_report(Report *report) {
    int i;
    for (i = 0; i < report->fileCount; i++) {
        free((void *) report->files[i].name);
        free((void *) report->files[i].data);
        free((void *) report->files[i].path);
        report->files[i].path = NULL;
    }
    if (report->bodyKept) {
        bugreport_body_give(report->body);
    } else {
        free(report->body);
    }
    report->bodyKept = 0;
    free(report->recSummary);
    report->body = NULL;
    report->recSummary = NULL;
    report->fileCount = 0;
}

/*
 * A flight recorder state (plat/recorder.h) as timeline.csv among the files, and its summary in the body. A state
 * saved by a crash or a hang is checked first: one from another build's layout is skipped.
 */
static void attach_recording(Report *report, const RecState *state, const char *fileName) {
    char path[160];
    char *csv;
    if (state == NULL || state->magic != REC_MAGIC || state->version != REC_VERSION || state->size != sizeof(RecState)) {
        return;
    }
    csv = rec_format_csv(state);
    if (csv != NULL) {
        snprintf(path, sizeof(path), "%s/%s", DATA_DIR, fileName);
        if (plat_save_file(path, csv, strlen(csv))) {
            add_file(report, fileName);
        }
        free(csv);
    }
    free(report->recSummary);
    report->recSummary = rec_format_summary(state);
}

/* A recorder state that a crash or a hang wrote to the SD card, as attach_recording takes it. */
static void attach_saved_recording(Report *report, const char *savedName, const char *fileName) {
    char path[160];
    unsigned int size = 0;
    RecState *state;
    snprintf(path, sizeof(path), "%s/%s", DATA_DIR, savedName);
    state = plat_load_file(path, &size);
    if (state != NULL && size == sizeof(RecState)) {
        attach_recording(report, state, fileName);
    }
    free(state);
}

/* The last lines of text, at most maxLength bytes, starting at a whole line. */
static const char *tail(const char *text, size_t maxLength) {
    size_t length = strlen(text);
    const char *start, *newline;
    if (length <= maxLength) {
        return text;
    }
    start = text + length - maxLength;
    newline = strchr(start, '\n');
    return newline != NULL ? newline + 1 : start;
}

static void build_body(Report *report, const char *crashText, const char *recentLog) {
    static const char *const sKinds[] = {
        "Sent from the game (SELECT + touch)",
        "The last run crashed; sent at the next start",
        "The last run did not end normally (a freeze, or the power button); sent at the next start",
        "Results of the unattended test run",
        "A picture of the bottom screen, sent from the Tools page (bottom.ppm: P6, 320x240, exact pixels)",
    };
    static const char *const sKindNames[] = { "button", "crash", "unended", "testrun", "picture" };
    size_t capacity = 60000, length = 0;
    // DKR_SEND_BODY_KEEP: the kept buffer, else the largest block that fits (bugreport.c); 0 = one malloc, as before
    int keep = plat_switch("DKR_SEND_BODY_KEEP", 1) != 0;
    char *body = keep ? bugreport_body_take(&capacity) : malloc(capacity);
    time_t now = time(NULL);
    struct tm *tm = gmtime(&now);
    int i;

    if (body == NULL) {
        return;
    }
    report->bodyKept = keep;
#define ADD(...)                                                                                                       \
    do {                                                                                                               \
        if (length < capacity) {                                                                                       \
            length += snprintf(body + length, capacity - length, __VA_ARGS__);                                         \
        }                                                                                                              \
    } while (0)
    ADD("<!-- dkr-bug-report v1 kind=%s -->\n", sKindNames[report->kind]);
    ADD("**What:** %s\n", sKinds[report->kind]);
    ADD("**Build:** `%s`\n", PORT_BUILD_VERSION);
    ADD("**Console:** %s\n", plat_old_3ds() ? "Old 3DS" : "New 3DS");
    if (tm != NULL) {
        ADD("**Console clock:** %04d-%02d-%02d %02d:%02d\n", tm->tm_year + 1900, tm->tm_mon + 1, tm->tm_mday,
            tm->tm_hour, tm->tm_min);
    }
    if (report->kind == REPORT_BUTTON) {
        struct mallinfo info = mallinfo();
        ADD("**Frame:** %d, renderer %s\n", port_gfx_frame_count(), gPlatGfxStage != NULL ? gPlatGfxStage : "-");
        ADD("**Counters:** vi %u, gfx %u/%u, audio %u, sys %u, sound gaps %u, drops %u, texture failures %u\n",
            gPlatCounters[PLAT_COUNTER_VI], gPlatCounters[PLAT_COUNTER_GFX_QUEUED],
            gPlatCounters[PLAT_COUNTER_GFX_DONE], gPlatCounters[PLAT_COUNTER_AUDIO], gPlatCounters[PLAT_COUNTER_MAIN],
            gPlatCounters[PLAT_COUNTER_AUDIO_UNDERRUN], gPlatCounters[PLAT_COUNTER_AUDIO_DROPPED],
            gPlatCounters[PLAT_COUNTER_TEXTURE_FAILED]);
        ADD("**Free memory:** gpu %lu KB, heap %lu KB\n", (unsigned long) (linearSpaceFree() / 1024),
            (unsigned long) ((info.fordblks + (__ctru_heap_size - info.arena)) / 1024));
        if (pv_active()) {
            ADD("**Voices:** %s\n", pv_status());
        }
        if (report->game[0] != '\0') {
            ADD("**Game:** %s\n", report->game);
        }
    }
    {
        static char settings[2048];
        settings_describe(settings, sizeof(settings));
        ADD("**Settings now:** %s\n", settings[0] != '\0' ? settings : "(none saved: all defaults)");
        ADD("**Up:** %llu s; debug build\n", plat_time_ns() / 1000000000ULL);
        {
            char home[900]; // DKR_HOME_VRAM_CHECK: this run's last trip to the HOME menu
            gfxb_3ds_home_check_text(home, sizeof(home));
            if (home[0] != '\0') {
                ADD("```\n%s\n```\n", home);
            }
        }
    }
    if (report->sendTrace[0] != '\0') {
        ADD("**Froze while sending:** %s\n", report->sendTrace);
    }
    if (report->homeTrace[0] != '\0') {
        // DKR_HOME_SAFE (plat_3ds.c): the last line is the step it never got past.
        ADD("**Froze going to or back from the HOME menu (or sleep), after these steps:**\n```\n%s```\n",
            report->homeTrace);
    }
    if (report->extra != NULL) {
        ADD("\n### Test run\n\n%s\n", report->extra);
    }
    if (report->recSummary != NULL) {
        ADD("\n### Before the report (flight recorder; every frame is in `timeline.csv`)\n\n%s",
            tail(report->recSummary, 6000));
    }
    if (crashText != NULL) {
        ADD("\n### Crash\n\n```\n%s\n```\n", tail(crashText, 12000));
    }
    if (recentLog != NULL && recentLog[0] != '\0') {
        size_t room = (length + 4000 < capacity) ? capacity - length - 4000 : 0;
        ADD("\n### Log (last lines)\n\n```\n%s\n```\n", tail(recentLog, room > 30000 ? 30000 : room));
    }
    if (report->fileCount > 0) {
        ADD("\n### Files\n\nAttached below as comments; `port/tools/bugreport_fetch.py <issue>` saves them.\n\n");
        for (i = 0; i < report->fileCount; i++) {
            ADD("- `%s` (%u bytes)\n", report->files[i].name, report->files[i].size);
        }
    }
#undef ADD
    if (length >= capacity) {
        body[capacity - 1] = '\0';
    }
    report->body = body;
}

/* Sending. */

static void (*sShow)(const char *text);

static void show_progress(const char *text) {
    char line[160];
    snprintf(line, sizeof(line), port_text("Bug report: %s"), port_text(text));
    sShow(line);
}

/* The heap's free memory, for a failed send's message (the network buffer and the attachments come from it). */
static unsigned long heap_free_kb(void) {
    struct mallinfo info = mallinfo();
    return (unsigned long) ((info.fordblks + (__ctru_heap_size - info.arena)) / 1024);
}

/* The largest block malloc can give now (KB), found by trying (heap_probe.h: the old probe here was compiled away and
   printed the free total). */
static unsigned long largest_block_kb(void) {
    return heap_probe_largest_kb(heap_free_kb());
}

/* P88: the heap census's short form under a send_errors.txt line (nothing when DKR_HEAP_CENSUS=0). */
static void census_line(FILE *file) {
    static char text[400];
    if (plat_heap_census_text(text, sizeof(text))) {
        fprintf(file, "  %s\n", text);
    }
}

/* The heap census into log.txt as well (nothing when DKR_HEAP_CENSUS=0). */
static void census_line_log(void) {
    plat_heap_census("broken heap send test");
}

/* bugreport.c's breadcrumb text (send_trace.txt, send_errors.txt). */
static void trace_extra(char *out, size_t size) {
    char curl[200];
    net_3ds_mem_text(curl, sizeof(curl)); // DKR_NET_MEMLOG: what libcurl holds, and any allocation of its that failed
    snprintf(out, size, "heap free %lu KB, largest block %lu KB, socket buffer %lu KB%s", heap_free_kb(),
             largest_block_kb(), net_3ds_buffer_kb(), curl);
}

/*
 * DKR_NET_PART_KB (default 16 on an Old 3DS, 56 on a New 3DS): the base64 text in each attachment comment, in
 * thousands of characters. Every Old 3DS results send since c92e9ab (2026-12-01) lost each file whose first comment
 * was the full 57 KB (Bench 20, 22, 26, 27, run 9, Bench 30: libcurl's "Out of memory" or "Failed sending HTTP POST
 * request" on every try), while every comment of 20 KB or less in the same sends arrived; up to 7ce7ebd the full size
 * went (#632-#637, #656, #665). 16 stays under what is known to go. bugreport.c spaces the comments 0.8 s apart then.
 */
static void send_setup(BugReportConfig *send, const ReportConfig *config, int keepPending) {
    int partKb = plat_switch("DKR_NET_PART_KB", plat_old_3ds() ? 16 : 56);
    memset(send, 0, sizeof(*send));
    send->token = config->token;
    send->repo = config->repo;
    send->apiUrl = config->apiUrl;
    send->label = REPORT_LABEL;
    send->caPem = net_3ds_ca_pem();
    send->caFile = net_3ds_ca_file();
    send->userAgent = "dkr-3ds/" PORT_BUILD_VERSION;
    // Always on (plan part E): the last step before a freeze, and every failure, kept on the SD card.
    send->tracePath = DATA_DIR "/send_trace.txt";
    send->errorLogPath = DATA_DIR "/send_errors.txt";
    send->traceExtra = trace_extra;
    send->partBytes = (unsigned int) (partKb < 4 ? 4 : partKb > 56 ? 56 : partKb) * 1000u;
    send->pendingPath = keepPending && plat_switch("DKR_NET_RESEND_BOOT", 1) != 0 ? PENDING_PATH : NULL;
}

/*
 * DKR_SEND_BODY_KEEP: a results send that stopped before bugreport_send_to (no text, no network) lists every file for
 * the next start (DKR_NET_RESEND_BOOT), which makes the issue then; before, nothing was kept and nothing went again.
 */
static void keep_pending(const ReportConfig *config, const Report *report) {
    BugReportConfig send;
    if (!report->keepPending || plat_switch("DKR_SEND_BODY_KEEP", 1) == 0) {
        return;
    }
    send_setup(&send, config, 1);
    // Its own title and text (the summary, if the text could not be made), kept with its files (DKR_NET_PENDING_QUEUE)
    bugreport_keep_pending(&send, report->title, report->body != NULL ? report->body : report->extra, report->files,
                           report->fileCount);
}

/*
 * DKR_SEND_REASON (default 1, 2026-12-11): a failed send's one-line reason stays on the bottom screen (it was
 * followed at once by "Saved as ...", so the reason was never seen) and is kept in last_send_error.txt, which the
 * next send attaches and a whole send removes. No SD card pull is needed to learn why a send failed. A 401 or 403
 * names the token in bugreport.txt (fine-grained tokens expire).
 */
#define LAST_ERROR_NAME "last_send_error.txt"
#define LAST_ERROR_MAX (8 * 1024)

static int send_reason_on(void) {
    return plat_switch("DKR_SEND_REASON", 1) != 0;
}

/* A short hint for the reason, or "". */
static const char *send_reason_hint(const char *reason) {
    if (strstr(reason, "GitHub said 401") != NULL) {
        return " (the token in bugreport.txt is wrong or expired)";
    }
    if (strstr(reason, "GitHub said 403") != NULL || strstr(reason, "GitHub said 404") != NULL) {
        return " (the token in bugreport.txt can't write issues)";
    }
    return "";
}

/* Adds one line to last_send_error.txt (started again once it passes LAST_ERROR_MAX). */
static void keep_last_error(const char *title, const char *reason, int status) {
    struct stat st;
    char when[32];
    time_t now = time(NULL);
    FILE *file;
    const char *mode = stat(DATA_DIR "/" LAST_ERROR_NAME, &st) == 0 && st.st_size > LAST_ERROR_MAX ? "w" : "a";

    strftime(when, sizeof(when), "%Y-%m-%d %H:%M:%S", localtime(&now));
    file = fopen(DATA_DIR "/" LAST_ERROR_NAME, mode);
    if (file != NULL) {
        fprintf(file, "%s %s %s: %s%s (heap free %lu KB, largest block %lu KB)\n", when,
                status > 0 ? "partly sent" : "not sent", title, reason[0] != '\0' ? reason : "no reason given",
                send_reason_hint(reason), heap_free_kb(), largest_block_kb());
        fclose(file);
    }
}

/* The earlier failures go with this send, once (the results report may already list the file). */
static void attach_last_error(Report *report) {
    int i;
    for (i = 0; i < report->fileCount; i++) {
        if (strcmp(report->files[i].name, LAST_ERROR_NAME) == 0) {
            return;
        }
    }
    add_file(report, LAST_ERROR_NAME);
}

/* Sets up the network, sends, and takes it down again. Returns 0 on success; result has the issue or the error. */
static int send_report_to(const ReportConfig *config, const char *issue, Report *report, char *result,
                          size_t resultSize) {
    BugReportConfig send;
    int status;

    plat_heap_census("before a send");
    if (net_3ds_begin(result, resultSize) != 0) {
        FILE *file = fopen(DATA_DIR "/send_errors.txt", "a");
        if (file != NULL) {
            fprintf(file, "not sent %s: %s (heap free %lu KB, largest block %lu KB)\n", report->title, result,
                    heap_free_kb(), largest_block_kb());
            census_line(file);
            fclose(file);
        }
        keep_pending(config, report);
        return -1;
    }
    send_setup(&send, config, report->keepPending);
    if (send_reason_on()) {
        attach_last_error(report);
    }
    status = bugreport_send_to(&send, issue, report->title, report->body, report->files, report->fileCount,
                               MAX_ATTACHMENT_BYTES, show_progress, result, resultSize);
    net_3ds_end();
    if (status == 0 && send_reason_on()) {
        remove(DATA_DIR "/" LAST_ERROR_NAME); // It went with this whole send
    }
    return status;
}

/* Keeps a report that could not be sent, so it is not lost, with why it failed (log.txt is quiet in a test run). */
static void save_unsent(const Report *report, const char *error) {
    FILE *file = fopen(DATA_DIR "/bugreport_unsent.txt", "w");
    if (file != NULL) {
        fprintf(file, "%s\n\n**Not sent:** %s (heap free %lu KB)\n\n%s\n", report->title, error, heap_free_kb(),
                report->body != NULL ? report->body : "");
        fclose(file);
    }
}

static int send_and_show_to(const ReportConfig *config, const char *issue, Report *report, char *result,
                            size_t resultSize) {
    int status, fix = plat_switch("DKR_SEND_ERROR_FIX", 1) != 0;

    if (fix) {
        result[0] = '\0';
    }
    if (report->body == NULL) {
        // 2026-12-07 (run 100): this return left result as it was, and send_test_results' result[] still held the
        // run before's issue address, so results_unsent.txt said the send "failed: <run 99's issue>", and nothing
        // went in send_errors.txt. Now the reason is said and kept (DKR_SEND_ERROR_FIX).
        if (fix) {
            FILE *file = fopen(DATA_DIR "/send_errors.txt", "a");
            snprintf(result, resultSize, "out of memory for the report's text");
            if (file != NULL) {
                fprintf(file, "not sent %s: %s (heap free %lu KB, largest block %lu KB)\n", report->title, result,
                        heap_free_kb(), largest_block_kb());
                census_line(file);
                fclose(file);
            }
        }
        keep_pending(config, report);
        if (send_reason_on()) {
            keep_last_error(report->title, result, -1);
            sShow("Bug report not sent: out of memory for the report's text. Kept on SD for the next send.");
        } else {
            sShow("Bug report: out of memory");
        }
        return -1;
    }
    status = send_report_to(config, issue, report, result, resultSize);
    if (status == 0) {
        char line[360];
        const char *number = strrchr(result, '/');
        snprintf(line, sizeof(line), port_text("Bug report sent: issue #%s"), number != NULL ? number + 1 : result);
        sShow(line);
        plat_log("bug report sent: %s", result);
    } else if (send_reason_on()) {
        // One line, shown last: the reason (and where the report is kept), never pushed off by a second line
        char line[360];
        if (status < 0) {
            save_unsent(report, result);
        }
        keep_last_error(report->title, result, status);
        snprintf(line, sizeof(line), "%s: %s%s. %s",
                 port_text(status > 0 ? "Bug report partly sent" : "Bug report not sent"),
                 result[0] != '\0' ? result : "no reason given", send_reason_hint(result),
                 status < 0 ? "Kept on SD for the next send." : "The rest goes with the next send.");
        sShow(line);
        plat_log("%s", line);
    } else {
        char line[360];
        snprintf(line, sizeof(line), port_text("Bug report %s: %s"), port_text(status > 0 ? "partly sent" : "not sent"),
                 result);
        sShow(line);
        plat_log("%s", line);
        if (status < 0) {
            save_unsent(report, result);
            sShow("Saved as sdmc:/3ds/dkr/bugreport_unsent.txt");
        }
    }
    return status;
}

static int send_and_show(const ReportConfig *config, Report *report) {
    char result[300];
    return send_and_show_to(config, NULL, report, result, sizeof(result));
}

/* The start of the program: the previous run's files, and the offer to report it. */

void plat_3ds_console_line(const char *text);
void plat_3ds_panel_text(const char *text);

/*
 * An unattended run is going (port_autorun.c: the test run, GPU bench, quick test, boss fights or switch bench, each
 * with its own state file): reports are sent without asking, as nobody is there to answer.
 */
static int test_run_active(void) {
    static const char *const sStateFiles[] = { "autorun_state.txt", "gpu_bench_state.txt", "quick_test_state.txt",
                                               "boss_test_state.txt", "switch_bench_state.txt",
                                               "wholegame_state.txt" };
    char text[200], path[96];
    unsigned int i;
    for (i = 0; i < sizeof(sStateFiles) / sizeof(sStateFiles[0]); i++) {
        int length;
        snprintf(path, sizeof(path), DATA_DIR "/%s", sStateFiles[i]);
        length = plat_load_file_start(path, text, sizeof(text) - 1);
        if (length > 0) {
            text[length] = '\0';
            if (strncmp(text, "active=1", 8) == 0) {
                return 1;
            }
        }
    }
    return 0;
}

#endif

#if PLAT_DEBUG_TOOLS
/* The offer to report a run that did not end normally (bugreport_boot). Returns nonzero if anything was shown. */
static int boot_last_run(int lastUnended) {
    int crashed, unattended;
    ReportConfig config;
    if (!lastUnended || !load_config(&config)) {
        return 0;
    }

    crashed = file_exists(DATA_DIR "/last_crash.txt");
    plat_3ds_console_line(crashed ? "The game crashed last time." : "The game did not exit normally last time.");
    unattended = test_run_active();
    if (unattended) {
        plat_3ds_console_line("The test run goes on: sending a report.");
    } else {
        plat_3ds_console_line("Send a bug report with its log?");
        plat_3ds_console_line("A: Send     B: Skip");
    }
    while (!unattended) {
        u32 down;
        if (!aptMainLoop()) {
            return 1;
        }
        hidScanInput();
        down = hidKeysDown();
        gfxFlushBuffers();
        gfxSwapBuffers();
        gspWaitForVBlank();
        if (down & KEY_B) {
            return 1;
        }
        if (down & KEY_A) {
            break;
        }
    }

    {
        Report report;
        char *crashText = NULL;
        unsigned int size;

        memset(&report, 0, sizeof(report));
        report.kind = crashed ? REPORT_LAST_CRASHED : REPORT_LAST_UNENDED;
        if (crashed) {
            crashText = plat_load_file(DATA_DIR "/last_crash.txt", &size);
        }
        {
            // A send that never ended (bugreport.c removes its trace when it does): where it froze.
            int length = plat_load_file_start(DATA_DIR "/last_send_trace.txt", report.sendTrace,
                                              sizeof(report.sendTrace) - 1);
            report.sendTrace[length > 0 ? length : 0] = '\0';
            report.sendTrace[strcspn(report.sendTrace, "\n")] = '\0';
        }
        {
            // The HOME menu's step trace of a trip that never ended (plat_3ds_home_trace).
            int length =
                plat_load_file_start(DATA_DIR "/last_home_trace.txt", report.homeTrace, sizeof(report.homeTrace) - 1);
            report.homeTrace[length > 0 ? length : 0] = '\0';
        }
        snprintf(report.title, sizeof(report.title), "[3DS bug report] %s",
                 crashed                                      ? "crash"
                 : file_exists(DATA_DIR "/last_gpu_hang.txt") ? "GPU hang"
                 : file_exists(DATA_DIR "/last_hang_log.txt") ? "the game hung"
                 : report.sendTrace[0] != '\0'                ? "froze while sending"
                 : report.homeTrace[0] != '\0'                ? "froze at the HOME menu"
                                                              : "the game did not exit normally");
        if (crashText != NULL) {
            // The first line says what crashed.
            char first[100];
            snprintf(first, sizeof(first), "%s", crashText);
            first[strcspn(first, "\n")] = '\0';
            snprintf(report.title, sizeof(report.title), "[3DS bug report] crash: %s", first);
        }
        // The flight recorder as the crash or the hang left it (the crash's is the later one).
        if (file_exists(DATA_DIR "/last_crash_rec.bin")) {
            attach_saved_recording(&report, "last_crash_rec.bin", "last_timeline.csv");
        } else {
            attach_saved_recording(&report, "last_hang_rec.bin", "last_timeline.csv");
        }
        add_file(&report, "last_log.txt");
        add_file(&report, "last_crash.txt");
        add_file(&report, "env.txt");
        add_file(&report, "last_hang_log.txt");
        add_file(&report, "last_gpu_hang.txt");
        add_file(&report, "last_gpu_hang_cmd.bin");
        add_file(&report, "last_send_trace.txt");
        add_file(&report, "last_home_trace.txt");
        add_file(&report, "last_log_tail.txt");
        add_file(&report, "send_errors.txt");
        {
            // The log file stops after the start-up lines, so its end is in the body too. After a hang, the
            // watchdog saved the latest lines, which are the ones that matter.
            unsigned int logSize;
            char *log = plat_load_file(DATA_DIR "/last_hang_log.txt", &logSize);
            if (log == NULL) {
                // DKR_LOG_TAIL (debug builds): the last lines before it stopped, when log.txt stopped long before.
                log = plat_load_file(DATA_DIR "/last_log_tail.txt", &logSize);
            }
            if (log == NULL) {
                log = plat_load_file(DATA_DIR "/last_log.txt", &logSize);
            }
            build_body(&report, crashText, log);
            free(log);
        }
        free(crashText);
        sShow = plat_3ds_console_line;
        plat_3ds_console_line("Sending...");
        if (send_and_show(&config, &report) >= 0) {
            remove(DATA_DIR "/last_crash.txt");
        }
        free_report(&report);
        plat_3ds_console_line("");
        if (!unattended) {
            plat_3ds_console_line("Press A to start the game.");
        }
        while (!unattended && aptMainLoop()) {
            hidScanInput();
            if (hidKeysDown() & (KEY_A | KEY_START)) {
                break;
            }
            gfxFlushBuffers();
            gfxSwapBuffers();
            gspWaitForVBlank();
        }
    }
    return 1;
}

/*
 * DKR_NET_RESEND_BOOT (default 1): the files the last results send could not attach (send_pending.txt, bugreport.c)
 * go now, before the game has used the heap, to the issue that send made (or, if it made none, to a new one with the
 * title and summary kept in results_unsent.txt). Without a button: an unattended night of benches ends with every
 * file on GitHub after the next start. Returns nonzero if anything was shown.
 */
#define BOOT_BODY_SIZE 4096
/* atBoot: at the start, on the bottom screen's console; else before a run's own results (sShow, the game held). */
static int resend_pending(int atBoot) {
    char title[160], *body;
    ReportConfig config;
    BugReportConfig send;
    char result[300], line[360];
    int status, queue = plat_switch("DKR_NET_PENDING_QUEUE", 1) != 0;
    void (*show)(const char *text) = atBoot ? plat_3ds_console_line : sShow;
    FILE *file;

    if (!file_exists(PENDING_PATH) || plat_switch("DKR_NET_RESEND_BOOT", 1) == 0 || !load_config(&config)) {
        return 0;
    }
    body = malloc(BOOT_BODY_SIZE); // At start-up the heap is nearly empty; not kept in .bss
    if (body == NULL) {
        return 0;
    }
    snprintf(title, sizeof(title), "[3DS test run] results %ssent %s", queue ? "of an earlier run, " : "",
             atBoot ? "at the next start" : "before a later run's");
    snprintf(body, BOOT_BODY_SIZE, "Sent %s (DKR_NET_RESEND_BOOT): the files an earlier results send could not "
                                   "attach.\n", atBoot ? "at the next start" : "at the end of a later run");
    file = NULL;
    if (!queue) {
        // The issue the lost files go to ("issue=" with nothing after it: the send made none). The old way: the title
        // and summary of the last failed send, which may be a later run's than the list's (issue #700).
        char first[48] = "";
        int length = plat_load_file_start(PENDING_PATH, first, sizeof(first) - 1);
        first[length > 0 ? length : 0] = '\0';
        file = strncmp(first, "issue=\n", 7) == 0 ? fopen(DATA_DIR "/results_unsent.txt", "r") : NULL;
    }
    if (file != NULL) {
        // A send that made no issue: its title, then its summary.
        size_t n, used;
        if (fgets(title, sizeof(title), file) != NULL) {
            title[strcspn(title, "\n")] = '\0';
        }
        used = strlen(body);
        n = fread(body + used, 1, BOOT_BODY_SIZE - used - 1, file);
        body[used + n] = '\0';
        fclose(file);
    }
    show(atBoot ? "Sending the last test run's missing files..." : "Sending earlier runs' missing files first...");
    if (net_3ds_begin(result, sizeof(result)) != 0) {
        snprintf(line, sizeof(line), "Not sent: %s (the next start tries again)", result);
        show(line);
        free(body);
        return 1;
    }
    send_setup(&send, &config, 1);
    if (atBoot) {
        sShow = plat_3ds_console_line;
    }
    status = bugreport_send_pending(&send, title, body, MAX_ATTACHMENT_BYTES, show_progress, result, sizeof(result));
    net_3ds_end();
    free(body);
    if (atBoot) {
        (void) plat_take_game_pause(); // The hold's pause request is not for the game about to start
    }
    if (status == 0) {
        const char *number = strrchr(result, '/');
        snprintf(line, sizeof(line), "Missing files sent: issue #%s", number != NULL ? number + 1 : result);
        if (!queue) {
            remove(DATA_DIR "/results_unsent.txt");
        }
    } else if (status == 2) {
        snprintf(line, sizeof(line), "Missing files: none left to send (written again since)");
    } else {
        snprintf(line, sizeof(line), "Missing files %s: %s", status > 0 ? "partly sent" : "not sent", result);
    }
    show(line);
    plat_log("results send %s (DKR_NET_RESEND_BOOT): %s", atBoot ? "at start" : "before a run's own", line);
    return 1;
}

static int boot_resend_pending(void) {
    return resend_pending(1);
}
#endif

#if PLAT_DEBUG_TOOLS
/*
 * Test run > Crash report check (panic_check.h). The button writes panic_check.txt (this build, the frame), then has the
 * renderer overfill the GPU queue. The next start judges crash.txt, keeps it as panic_check_crash.txt (its log as
 * panic_check_log.txt) and shows the verdict. It is not a crash to report: the start then goes on as after a normal
 * exit, so nothing is offered or sent and an earlier crash's last_crash.txt stays as it was.
 */
#define PANIC_CHECK_PATH DATA_DIR "/panic_check.txt"
#define PANIC_CHECK_CRASH DATA_DIR "/panic_check_crash.txt"

void gfxb_panic_check(void);
void bugreport_panic_check(void) {
    FILE *file;
    int ok;
    remove(DATA_DIR "/crash.txt"); // Only the check's own may be judged
    remove(DATA_DIR "/crash_rec.bin");
    if ((file = fopen(PANIC_CHECK_PATH, "w")) == NULL) {
        plat_status("Crash report check: cannot write to the SD card");
        return;
    }
    ok = fprintf(file, "%d %s\n", port_gfx_frame_count(), PORT_BUILD_VERSION) > 0;
    if (fclose(file) != 0 || !ok) {
        remove(PANIC_CHECK_PATH);
        plat_status("Crash report check: cannot write to the SD card");
        return;
    }
    gfxb_panic_check();
}

/* Returns nonzero if the last run was the check: judged and shown. */
static int boot_panic_check(void) {
    PanicCheck check;
    char armed[160], stage[40], line[100];
    const char *wrong;
    char *text;
    unsigned int size;
    unsigned long caller;
    int frame, length = plat_load_file_start(PANIC_CHECK_PATH, armed, sizeof(armed) - 1);
    struct stat rec;
    if (length < 0) {
        return 0;
    }
    remove(PANIC_CHECK_PATH); // Once
    armed[length] = '\0';
    armed[strcspn(armed, "\n")] = '\0';
    check.armedFrame = atoi(armed);
    check.armedBuild = strchr(armed, ' ') != NULL ? strchr(armed, ' ') + 1 : "";
    check.build = PORT_BUILD_VERSION;
    check.addLo = (unsigned long) &gxCmdQueueAdd;
    check.addHi = check.addLo + 0x100;
    check.recSize = stat(DATA_DIR "/crash_rec.bin", &rec) == 0 ? (long) rec.st_size : -1;
    check.recWanted = sizeof(RecState);
    text = plat_load_file(DATA_DIR "/crash.txt", &size);
    if (text == NULL && file_exists(DATA_DIR "/crash.txt")) {
        text = calloc(1, 1); // There, but empty: the fault the check is for
    }
    wrong = panic_check_judge(&check, text, &caller, stage, &frame);
    free(text);
    move_file(DATA_DIR "/crash.txt", PANIC_CHECK_CRASH);
    move_file(DATA_DIR "/log.txt", DATA_DIR "/panic_check_log.txt");

    snprintf(line, sizeof(line), "Crash report check: %s", wrong == NULL ? "PASS" : "FAIL");
    plat_3ds_console_line(line);
    if (wrong != NULL) {
        snprintf(line, sizeof(line), "Reason: %s", wrong);
        plat_3ds_console_line(line);
    }
    if (frame >= 0) {
        snprintf(line, sizeof(line), "Caller %08lx, %s, frame %d", caller, stage, frame);
        plat_3ds_console_line(line);
    }
    if (wrong == NULL) {
        plat_3ds_console_line("Only a pass if the game closed by itself.");
    }
    plat_3ds_panel_text("Press A to start the game."); // In the bar under the messages, empty otherwise
    while (aptMainLoop()) {
        hidScanInput();
        if (hidKeysDown() & (KEY_A | KEY_START)) {
            break;
        }
        gfxFlushBuffers();
        gfxSwapBuffers();
        gspWaitForVBlank();
    }
    plat_3ds_panel_text("");
    return 1;
}
#endif

/* Returns nonzero if anything was shown on the bottom screen. */
int bugreport_boot(void) {
    int lastUnended = file_exists(RUNNING_PATH);
    FILE *marker;
#if PLAT_DEBUG_TOOLS
    int checked = boot_panic_check();
    if (checked) {
        lastUnended = 0; // Meant to stop: no report
    }
#endif

    // Nothing has been logged yet, so log.txt is still the last run's.
    // So are the files a hang leaves (gfx_c3d.c and the watchdog in plat_3ds.c).
    if (lastUnended) {
        move_file(DATA_DIR "/log.txt", DATA_DIR "/last_log.txt");
        move_file(DATA_DIR "/crash.txt", DATA_DIR "/last_crash.txt");
        move_file(DATA_DIR "/hang_log.txt", DATA_DIR "/last_hang_log.txt");
        move_file(DATA_DIR "/gpu_hang.txt", DATA_DIR "/last_gpu_hang.txt");
        move_file(DATA_DIR "/gpu_hang_cmd.bin", DATA_DIR "/last_gpu_hang_cmd.bin");
        move_file(DATA_DIR "/crash_rec.bin", DATA_DIR "/last_crash_rec.bin");
        move_file(DATA_DIR "/hang_rec.bin", DATA_DIR "/last_hang_rec.bin");
        move_file(DATA_DIR "/send_trace.txt", DATA_DIR "/last_send_trace.txt");
        move_file(DATA_DIR "/home_trace.txt", DATA_DIR "/last_home_trace.txt");
        move_file(DATA_DIR "/log_tail.txt", DATA_DIR "/last_log_tail.txt");
    } else {
        remove(DATA_DIR "/last_log_tail.txt");
        remove(DATA_DIR "/last_send_trace.txt");
        remove(DATA_DIR "/last_home_trace.txt");
        remove(DATA_DIR "/crash.txt");
        remove(DATA_DIR "/last_hang_log.txt");
        remove(DATA_DIR "/last_gpu_hang.txt");
        remove(DATA_DIR "/last_gpu_hang_cmd.bin");
        remove(DATA_DIR "/last_crash_rec.bin");
        remove(DATA_DIR "/last_hang_rec.bin");
    }
    remove(DATA_DIR "/crash_rec.bin");
    remove(DATA_DIR "/hang_rec.bin");
    remove(DATA_DIR "/send_trace.txt");
    remove(DATA_DIR "/hang_log.txt");
    remove(DATA_DIR "/gpu_hang.txt");
    remove(DATA_DIR "/gpu_hang_cmd.bin");
    marker = fopen(RUNNING_PATH, "w");
    if (marker != NULL) {
        fclose(marker);
    }
    sPanicReport = plat_switch("DKR_PANIC_REPORT", 1) != 0; // From here a libctru panic writes crash.txt
#if !PLAT_DEBUG_TOOLS
    // A player's build keeps the last run's files, but has no bug reports to send them with.
    return 0;
#else
    {
        int shown = boot_last_run(lastUnended);
        return boot_resend_pending() | shown | checked;
    }
#endif
}

/* Called when the program ends normally. */
void bugreport_clean_exit(void) {
    remove(RUNNING_PATH);
}

#if PLAT_DEBUG_TOOLS
/*
 * During the game. A thread of the highest application priority watches the buttons by reading the HID shared
 * memory, so a report can be sent even when the game itself has stopped reading the controls.
 */
static volatile int sBusy;

static void show_status(const char *text) {
    plat_status("%s", text);
}

static u32 peek_keys(void) {
    u32 keys = 0, id;
    id = hidSharedMem[4];
    if (id > 7) {
        id = 7;
    }
    keys = hidSharedMem[10 + id * 4];
    id = hidSharedMem[42 + 4];
    if (id > 7) {
        id = 7;
    }
    if (hidSharedMem[42 + 8 + id * 2 + 1]) {
        keys |= KEY_TOUCH;
    }
    return keys;
}

void plat_log_drain(void);

static void report_now(void) {
    ReportConfig config;
    Report report;
    int haveToken = load_config(&config);
    int before = gPlatSnapshotSaved, waited, quiet = 0;
    unsigned int logged;
    static char recent[32 * 1024];

    static RecState sRecording;
    char game[512];

    rec_press("bug report requested");
    show_status(haveToken ? "Bug report: taking a snapshot"
                          : "Bug report: no token in sdmc:/3ds/dkr/bugreport.txt; saving a snapshot only");
    plat_log("bug report requested");
    // The log as it was before the snapshot, which fills it with the frame's draws (those are in its own file).
    plat_log_recent(recent, sizeof(recent));
    gPlatSnapshotRequested = 1;
    // What the game is doing, and the flight recorder half a second on (a few frames past the press, before the
    // snapshot's slow frames push the time before it out).
    rec_describe_game(game, sizeof(game), 500);
    svcSleepThread(500 * 1000 * 1000);
    rec_copy(&sRecording);
    // A snapshot writes a line for every display list command and draw, which takes the SD card some 20 seconds. So
    // the report waits as long as the log keeps growing (up to two minutes), and gives up after 5 quiet seconds: then
    // the renderer is stuck and the report goes without a snapshot.
    logged = plat_log_total();
    for (waited = 0; waited < 1200 && quiet < 50 && gPlatSnapshotSaved == before; waited++) {
        svcSleepThread(100 * 1000 * 1000);
        if (plat_log_total() != logged) {
            logged = plat_log_total();
            quiet = 0;
        } else {
            quiet++;
        }
        if (waited % 50 == 49) {
            plat_status("Bug report: saving the snapshot (%d s)", (waited + 1) / 10);
            logged = plat_log_total(); // The line above is not progress.
        }
    }
    if (!haveToken) {
        return;
    }

    memset(&report, 0, sizeof(report));
    report.kind = REPORT_BUTTON;
    plat_log_drain(); // The snapshot's files are written behind the renderer's back.
    snprintf(report.game, sizeof(report.game), "%s", game);
    // First, as it is small and usually tells the most.
    attach_recording(&report, &sRecording, "timeline.csv");
    if (gPlatSnapshotSaved != before) {
        char name[64];
        int frame = gPlatSnapshotSaved, largeRecent;
        snprintf(report.title, sizeof(report.title), "[3DS bug report] frame %d", frame);
        snprintf(name, sizeof(name), "diff_%05d_log.txt", frame);
        add_file(&report, name);
        // The recent frame most likely to show the glitch, before the larger files (see save_recent_frames). In 3D (both
        // eyes) or at 800 pixels it is twice the size, so it goes after them instead of using up the attachment budget.
        snprintf(name, sizeof(name), "diff_%05d_recent1.bin", frame);
        largeRecent = recent_frame_is_large(name);
        if (!largeRecent) {
            add_file(&report, name);
        }
        snprintf(name, sizeof(name), "diff_%05d_ref.png", frame);
        add_file(&report, name);
        snprintf(name, sizeof(name), "diff_%05d_gpu.bin", frame);
        add_file(&report, name);
        snprintf(name, sizeof(name), "diff_%05d_cmd.bin", frame);
        add_file(&report, name);
        // The frames of the last few seconds most like a flash (gfx_c3d.c, history_save): a glitch seen for a moment
        // is over before the snapshot. After the snapshot's own files, so it can't push them out of the budget.
        snprintf(name, sizeof(name), "diff_%05d_flash.bin", frame);
        add_file(&report, name);
        if (largeRecent) {
            snprintf(name, sizeof(name), "diff_%05d_recent1.bin", frame);
            add_file(&report, name);
        }
    } else {
        snprintf(report.title, sizeof(report.title), "[3DS bug report] no snapshot (renderer: %s)",
                 gPlatGfxStage != NULL ? gPlatGfxStage : "-");
    }
    add_file(&report, "log.txt");
    if (gPlatSnapshotSaved != before) {
        char name[64];
        snprintf(name, sizeof(name), "diff_%05d_recent2.bin", gPlatSnapshotSaved);
        add_file(&report, name);
    }
    add_file(&report, "env.txt");
    add_file(&report, "settings.txt");
    add_file(&report, "gpu_hang.txt");
    add_file(&report, "gpu_hang_cmd.bin");
    build_body(&report, NULL, recent);
    sShow = show_status;
    send_and_show(&config, &report);
    free_report(&report);
}

static volatile int sReportRequested;
static volatile u64 sPictureAt; /* plat_time_ns() when the screen picture is due; 0: none. */

void plat_3ds_bottom_picture(u16 *out);

/* "Send bottom screen picture" on the Tools page: in seconds, so the menu can be closed and a page reopened. */
void bugreport_request_picture(int seconds) {
    sPictureAt = plat_time_ns() + (u64) seconds * 1000000000ULL;
}

/* The bottom screen exactly as drawn, as a PPM (RGB565 widened the usual way), sent as an issue. */
static void picture_now(void) {
    static u16 shot[320 * 240];
    static const char header[] = "P6\n320 240\n255\n";
    ReportConfig config;
    Report report;
    int haveToken = load_config(&config), i;
    unsigned int size = sizeof(header) - 1 + 320 * 240 * 3;
    u8 *ppm = malloc(size);
    FILE *f;
    BugReportFile *file;

    plat_3ds_bottom_picture(shot);
    if (ppm == NULL) {
        show_status("Picture: out of memory");
        return;
    }
    memcpy(ppm, header, sizeof(header) - 1);
    for (i = 0; i < 320 * 240; i++) {
        u8 *out = ppm + sizeof(header) - 1 + i * 3;
        out[0] = (shot[i] >> 11) * 255 / 31;
        out[1] = ((shot[i] >> 5) & 63) * 255 / 63;
        out[2] = (shot[i] & 31) * 255 / 31;
    }
    f = fopen(DATA_DIR "/bottom.ppm", "wb");
    if (f != NULL) {
        fwrite(ppm, 1, size, f);
        fclose(f);
    }
    if (!haveToken) {
        show_status("Picture: no token in sdmc:/3ds/dkr/bugreport.txt; saved as sdmc:/3ds/dkr/bottom.ppm");
        free(ppm);
        return;
    }
    memset(&report, 0, sizeof(report));
    report.kind = REPORT_PICTURE;
    snprintf(report.title, sizeof(report.title), "[3DS screen picture] %s", PORT_BUILD_VERSION);
    file = &report.files[report.fileCount++];
    file->name = strdup("bottom.ppm");
    file->data = ppm;
    file->size = size;
    add_file(&report, "settings.txt");
    build_body(&report, NULL, NULL);
    sShow = show_status;
    send_and_show(&config, &report);
    free_report(&report);
}
static volatile int sResultsRequested;
static volatile int sResultsSending;
static int sResultsKind; // PLAT_RESULTS_*
static char sResultsTitle[160];
static char sResultsSummary[8192];

/* "Send a bug report" in the Settings menu (menu_3ds.c, via update_3ds.c): the same as SELECT + touch. */
void bugreport_request(void) {
    sReportRequested = 1;
}

/* Called by the test run when it ends; the report is sent from the button thread. */
void plat_send_test_results(const char *title, const char *summary) {
    plat_send_test_update(title, summary, PLAT_RESULTS_NEW);
}

/* Whether test results are waiting to go or going. */
int plat_test_results_busy(void) {
    return sResultsRequested || sResultsSending;
}

void plat_send_test_update(const char *title, const char *summary, int kind) {
    if (sResultsRequested) {
        // An earlier one hasn't started sending yet: this one replaces it.
        plat_log("bug report: test results replaced before they were sent: %s", sResultsTitle);
    }
    sResultsRequested = 0;
    __sync_synchronize();
    snprintf(sResultsTitle, sizeof(sResultsTitle), "%s", title);
    snprintf(sResultsSummary, sizeof(sResultsSummary), "%s", summary);
    sResultsKind = kind;
    __sync_synchronize();
    sResultsRequested = 1;
}

/* The issue a long test run reports to as it goes (PLAT_RESULTS_PROGRESS / _FINAL): its number, or "" for none yet.
 * The test run empties the file as a new run starts. */
#define RUN_ISSUE_PATH DATA_DIR "/test_run_issue.txt"

static void load_run_issue(char *number, size_t size) {
    int length = plat_load_file_start(RUN_ISSUE_PATH, number, size - 1);
    int i;
    number[length > 0 ? length : 0] = '\0';
    for (i = 0; number[i] >= '0' && number[i] <= '9'; i++) {}
    number[i] = '\0';
}

static void save_run_issue(const char *url) {
    const char *number = strrchr(url, '/');
    FILE *file;
    if (number == NULL || number[1] < '0' || number[1] > '9') {
        return;
    }
    file = fopen(RUN_ISSUE_PATH, "w");
    if (file != NULL) {
        fputs(number + 1, file);
        fclose(file);
    }
}

/* The full results report (every results file, the flight recorder, the recent log), sent to issue (or a new one if
 * ""), held as a results send (DKR_NET_HOLD_RUN). Returns as send_and_show_to, with result saying where or why. */
static int send_results_report(const ReportConfig *config, const char *issue, const char *title, const char *summary,
                               int keepPending, char *result, size_t resultSize) {
    static char recent[16 * 1024];
    static Report report;
    int status, early;

    memset(&report, 0, sizeof(report));
    report.kind = REPORT_TEST_RUN;
    report.keepPending = keepPending;
    report.extra = summary;
    snprintf(report.title, sizeof(report.title), "%s", title);
    add_file(&report, "autorun_results.csv");
    add_file(&report, "gpu_bench_results.csv");
    add_file(&report, "quick_test_results.csv");
    add_file(&report, "boss_test_results.csv");
    add_file(&report, "switch_bench_results.csv");
    add_file(&report, "wholegame_results.csv");
    add_file(&report, "autorun_problems.txt");
    add_file(&report, "send_errors.txt"); // Every failed send so far, with where it stopped (bugreport.c)
    add_file(&report, "env.txt");
    add_file(&report, "settings.txt");
    add_file(&report, "memtest_log.txt"); // The Memory saver test's settings at each start (main_3ds.c memtest_note)
    {
        // The flight recorder's last half minute (the end of the last race), and its hitch counts since start-up.
        static RecState sRecording;
        rec_copy(&sRecording);
        attach_recording(&report, &sRecording, "timeline.csv");
    }
    add_file(&report, "autorun_drawmix.csv");
    add_file(&report, "autorun_cores.txt"); // Each race's core times and uncapped ceiling (port_autorun.c CORES_FILE)
    add_file(&report, "autorun_gpudraws.txt"); // P62 M1: each race's GPU timeline, kinds and costliest draws (New 3DS)
#ifdef PORT_PGO_GEN
    add_file(&report, "pgo_counts.bin"); // The profile-guided build's training counts (make PGO=gen, src/plat/pgo.c)
#endif
    add_file(&report, "autorun_hitches.txt"); // Last: the largest after a long run.
    plat_log_recent(recent, sizeof(recent));
    sShow = show_status;
    plat_3ds_net_results_send(1);
    // DKR_SEND_BODY_KEEP: the game held before the text is made (not only once the network starts), so nothing it
    // does after a run (the title's load) holds memory while the text and the request are made. Calls nest.
    early = plat_switch("DKR_SEND_BODY_KEEP", 1) != 0;
    if (early) {
        plat_3ds_hold_game_for_net(1);
    }
    build_body(&report, NULL, recent);
    status = send_and_show_to(config, issue, &report, result, resultSize);
    if (early) {
        plat_3ds_hold_game_for_net(0);
    }
    plat_3ds_net_results_send(0);
    free_report(&report);
    return status;
}

/* Sends the requested results. They are copied first, so a run that ends while they are sent asks for its own. */
static void send_test_results(void) {
    ReportConfig config;
    Report report;
    static char sTitle[sizeof(sResultsTitle)], sSummary[sizeof(sResultsSummary)];

    char issue[24], result[300];
    int kind = sResultsKind;
    int fix = plat_switch("DKR_SEND_ERROR_FIX", 1) != 0;

    sResultsSending = 1;
    memcpy(sTitle, sResultsTitle, sizeof(sTitle));
    memcpy(sSummary, sResultsSummary, sizeof(sSummary));
    __sync_synchronize();
    sResultsRequested = 0;
    issue[0] = '\0';
    if (fix) {
        result[0] = '\0'; // DKR_SEND_ERROR_FIX: never an earlier send's issue address
    }
    if (kind != PLAT_RESULTS_NEW) {
        load_run_issue(issue, sizeof(issue));
    }

    if (!load_config(&config)) {
        show_status("Test run results: no token in bugreport.txt, so they stay on the SD card");
        sResultsSending = 0;
        return;
    }
    if (kind == PLAT_RESULTS_PROGRESS) {
        // A progress report: the summary alone (the files go with the last one), as a comment once the issue exists.
        memset(&report, 0, sizeof(report));
        report.kind = REPORT_TEST_RUN;
        report.extra = sSummary;
        snprintf(report.title, sizeof(report.title), "%s", sTitle);
        build_body(&report, NULL, NULL);
        sShow = show_status;
        if (send_and_show_to(&config, issue, &report, result, sizeof(result)) == 0 && issue[0] == '\0') {
            save_run_issue(result);
        }
        free_report(&report);
        sResultsSending = 0;
        return;
    }
    if (plat_switch("DKR_NET_PENDING_QUEUE", 1) != 0) {
        // DKR_NET_PENDING_QUEUE: earlier runs' lost results go first, oldest first, each to its own issue; this run's
        // own report follows (and, if it fails, becomes the newest entry)
        sShow = show_status;
        plat_3ds_net_results_send(1);
        resend_pending(0);
        plat_3ds_net_results_send(0);
    }
    if (send_results_report(&config, issue, sTitle, sSummary, 1, result, sizeof(result)) != 0) {
        // Kept for "Send test results again" (bugreport_resend_results): the title, then the summary. Also when only
        // part of the report went out (its attachments missing). Why it failed is also kept in send_errors.txt,
        // which a later good send does not remove.
        FILE *file = fopen(DATA_DIR "/results_unsent.txt", "w");
        if (file != NULL) {
            // The error last, so "Send test results again" carries it too.
            fprintf(file, "%s\n%s\nThe first send failed: %s (heap free %lu KB).\n", sTitle, sSummary,
                    fix && result[0] == '\0' ? "no reason given" : result, heap_free_kb());
            fclose(file);
        }
        if (fix) {
            // Every failed results send has its line, whichever step it stopped at (bugreport.c logs its own too).
            file = fopen(DATA_DIR "/send_errors.txt", "a");
            if (file != NULL) {
                fprintf(file, "results not sent %s (issue %s): %s (heap free %lu KB, largest block %lu KB)\n", sTitle,
                        issue[0] != '\0' ? issue : "new", result[0] != '\0' ? result : "no reason given",
                        heap_free_kb(), largest_block_kb());
                census_line(file);
                fclose(file);
            }
        }
    } else {
        remove(DATA_DIR "/results_unsent.txt");
    }
    sResultsSending = 0;
}

/*
 * Test run > Send test 6x (owner rule: every test is a button): the last results, with every file, sent 6 times in a
 * row in one session, as a night of bench batches does. Each is a new issue whose summary says which send it is and
 * how the ones before it went. The bottom screen then says "Send test: 6 of 6 sent, files complete in n" (and log.txt
 * and send_errors.txt keep each failure). Before the fix, sends 3 to 6 of a session lost their files or froze the
 * console (Old 3DS, 2026-11-28); with it all 6 must arrive whole.
 */
#define SEND_TEST_MAX 6
static volatile int sSendTestCount;

void bugreport_send_test(int count) {
    if (!sBusy && sSendTestCount == 0) {
        sSendTestCount = count < 1 ? 1 : count > SEND_TEST_MAX ? SEND_TEST_MAX : count;
    }
}

static void send_test_now(void) {
    static char sSummary[sizeof(sResultsSummary)];
    ReportConfig config;
    char result[300], line[200], outcomes[SEND_TEST_MAX + 1];
    int count = sSendTestCount, i, sent = 0, whole = 0;
    unsigned long long start = plat_time_ns();

    if (!load_config(&config)) {
        show_status("Send test: no token in bugreport.txt");
        sSendTestCount = 0;
        return;
    }
    memset(outcomes, 0, sizeof(outcomes));
    for (i = 0; i < count; i++) {
        char title[160];
        int status, length;
        snprintf(title, sizeof(title), "[3DS test run] send test %d of %d (%s)", i + 1, count, PORT_BUILD_VERSION);
        length = snprintf(sSummary, sizeof(sSummary),
                          "Send test (Test run > Send test 6x): send %d of %d in one session, with every results "
                          "file. Before this one: %s (o = all files, p = issue without all files, x = not sent). "
                          "Up %llu s, heap free %lu KB, largest block %lu KB, socket buffer %lu KB.\n",
                          i + 1, count, i > 0 ? outcomes : "none", plat_time_ns() / 1000000000ULL, heap_free_kb(),
                          largest_block_kb(), net_3ds_buffer_kb());
        (void) length;
        snprintf(line, sizeof(line), port_text("Send test: %d of %d"), i + 1, count);
        show_status(line);
        status = send_results_report(&config, "", title, sSummary, 0, result, sizeof(result));
        outcomes[i] = status == 0 ? 'o' : status > 0 ? 'p' : 'x';
        sent += status >= 0;
        whole += status == 0;
        plat_log("send test %d of %d: %s", i + 1, count, result);
    }
    snprintf(line, sizeof(line), port_text("Send test: %d of %d sent, files complete in %d (%s), %llu s"), sent, count,
             whole, outcomes, (plat_time_ns() - start) / 1000000000ULL);
    show_status(line);
    plat_log("%s", line);
    sSendTestCount = 0;
}

/*
 * Test run > Long send test (owner rule: every test is a button): a results set the size of a 200-race run's (run 9,
 * 4.5 MB in five files, made once in sdmc:/3ds/dkr/sendtest/, so the real results are not touched) sent 3 times in a
 * row, each as a new issue, as the end of a long run sends it. Every Old 3DS results send since c92e9ab lost its big
 * files (Bench 30 after only 35 races); with DKR_NET_FIXED and DKR_NET_PART_KB every file must arrive each time. The
 * bottom screen ends with "Long send test: 3 of 3 sent, files complete in n (ooo)"; send_errors.txt keeps each failure
 * with what libcurl or the sender could not get (DKR_NET_MEMLOG).
 */
#define LONG_TEST_DIR DATA_DIR "/sendtest"
#define LONG_TEST_FILES 5
#define LONG_TEST_SENDS 3
static const char *const sLongNames[LONG_TEST_FILES] = { "autorun_results.csv", "switch_bench_results.csv",
                                                         "autorun_drawmix.csv", "autorun_cores.txt",
                                                         "autorun_hitches.txt" };
static const unsigned int sLongSizes[LONG_TEST_FILES] = { 469272, 665852, 596990, 2424258, 382740 };
static volatile int sLongTestCount, sLongBroken;

void bugreport_send_long_test(void) {
    if (!sBusy && sLongTestCount == 0 && sSendTestCount == 0) {
        sLongBroken = 0;
        sLongTestCount = LONG_TEST_SENDS;
    }
}

/*
 * Test run > Broken heap send test (2026-12-11): the Long send test with the C heap first cut up the way a bench
 * leaves it: filled with 40 KB blocks, then every other one freed, so megabytes are free but no piece is bigger than
 * 40 KB (every failed Old 3DS send since 2026-12-01 failed on a 60-64 KB request with that much free). Three sends
 * with the network arena (DKR_NET_ARENA_KB) must all arrive whole; a fourth, the control, runs with the arena unused
 * and is expected to fail as the bench sends did (it makes no issue; its line is in send_errors.txt). The blocks are
 * freed at the end. The bottom screen ends with "Broken heap send test: 3 of 3 whole (ooo), control x".
 */
void bugreport_send_broken_heap_test(void) {
    if (!sBusy && sLongTestCount == 0 && sSendTestCount == 0) {
        sLongBroken = 1;
        sLongTestCount = LONG_TEST_SENDS;
    }
}

#define BREAK_PIECE (40 * 1024)
#define BREAK_MAX 1024 /* 40 MB: more than an Old 3DS heap holds */
static void *sBreakPieces[BREAK_MAX];
static int sBreakCount;

/* Returns the free KB left in pieces; the held ones stay in sBreakPieces until heap_unbreak. */
static unsigned long heap_break(void) {
    int i;
    sBreakCount = 0;
    while (sBreakCount < BREAK_MAX && (sBreakPieces[sBreakCount] = malloc(BREAK_PIECE)) != NULL) {
        sBreakCount++;
    }
    for (i = 1; i < sBreakCount; i += 2) {
        free(sBreakPieces[i]);
        sBreakPieces[i] = NULL;
    }
    return heap_free_kb();
}

static void heap_unbreak(void) {
    int i;
    for (i = 0; i < sBreakCount; i++) {
        free(sBreakPieces[i]);
        sBreakPieces[i] = NULL;
    }
    sBreakCount = 0;
}

/* Results-like rows (a race number, words, then numbers that change a little from row to row), compressing about as
 * the real files do. Returns 0 if every file is there at its size. */
static int long_test_files(void) {
    char *chunk = malloc(16384);
    unsigned int k, seed = 12345;
    int failed = 0;
    if (chunk == NULL) {
        return -1;
    }
    mkdir(LONG_TEST_DIR, 0777);
    for (k = 0; k < LONG_TEST_FILES; k++) {
        char path[160];
        struct stat st;
        unsigned int written = 0, row = 0;
        FILE *f;
        snprintf(path, sizeof(path), "%s/%s", LONG_TEST_DIR, sLongNames[k]);
        if (stat(path, &st) == 0 && (unsigned int) st.st_size == sLongSizes[k]) {
            continue;
        }
        f = fopen(path, "wb");
        if (f == NULL) {
            failed = 1;
            break;
        }
        while (written < sLongSizes[k] && !failed) {
            unsigned int n = 0;
            while (n < 16384 - 200) {
                int i;
                n += (unsigned int) snprintf(chunk + n, 16384 - n, "%u,Whale Bay,Krunch,car,", row++);
                for (i = 0; i < 10; i++) {
                    seed = seed * 1103515245u + 12345u;
                    n += (unsigned int) snprintf(chunk + n, 16384 - n, "%u.%02u,", 10 + i * 3 + (seed >> 29),
                                                 (seed >> 16) % 100);
                }
                chunk[n++] = '\n';
            }
            if (n > sLongSizes[k] - written) {
                n = sLongSizes[k] - written;
            }
            failed = fwrite(chunk, 1, n, f) != n;
            written += n;
        }
        fclose(f);
        if (failed) {
            remove(path); // Not left at a wrong size
            break;
        }
    }
    free(chunk);
    return failed ? -1 : 0;
}

static void send_long_test_now(void) {
    static Report report;
    static char sSummary[600];
    ReportConfig config;
    char result[300], line[200], outcomes[LONG_TEST_SENDS + 2];
    const char *name = sLongBroken ? "Broken heap send test" : "Long send test";
    int count = sLongTestCount, i, k, sent = 0, whole = 0, control = 0;
    unsigned long brokenFree = 0, brokenLargest = 0;
    unsigned long long start = plat_time_ns();

    if (!load_config(&config)) {
        snprintf(line, sizeof(line), port_text("%s: no token in bugreport.txt"), name);
        show_status(line);
        sLongTestCount = 0;
        return;
    }
    snprintf(line, sizeof(line), port_text("%s: making the files"), name);
    show_status(line);
    if (long_test_files() != 0) {
        snprintf(line, sizeof(line), port_text("%s: could not write sdmc:/3ds/dkr/sendtest/"), name);
        show_status(line);
        sLongTestCount = 0;
        return;
    }
    memset(outcomes, 0, sizeof(outcomes));
    if (sLongBroken) {
        // The game waits for the whole test (the holds nest with each send's own): nothing of it allocates while the
        // heap is full for a moment, or cut up after.
        plat_3ds_net_results_send(1);
        plat_3ds_hold_game_for_net(1);
        brokenFree = heap_break();
        brokenLargest = largest_block_kb();
        plat_log("broken heap send test: %d blocks of 40 KB held, heap free %lu KB, largest block %lu KB",
                 (sBreakCount + 1) / 2, brokenFree, brokenLargest);
        census_line_log();
        control = plat_switch("DKR_NET_ARENA_KB", plat_old_3ds() ? 320 : 0) > 0; // A control only with an arena
    }
    for (i = 0; i < count + control; i++) {
        int status, isControl = i == count;
        memset(&report, 0, sizeof(report));
        report.kind = REPORT_TEST_RUN;
        if (isControl) {
            snprintf(report.title, sizeof(report.title), "[3DS test run] broken heap send test control (%s)",
                     PORT_BUILD_VERSION);
        } else {
            snprintf(report.title, sizeof(report.title), "[3DS test run] %s %d of %d (%s)",
                     sLongBroken ? "broken heap send test" : "long send test", i + 1, count, PORT_BUILD_VERSION);
        }
        snprintf(sSummary, sizeof(sSummary),
                 "%s (Test run > %s): send %d of %d of a results set the size of a 200-race "
                 "run's (4.5 MB in five files, made up), as the end of a long run sends it.%s Before this one: %s "
                 "(o = all files, p = issue without all files, x = not sent). Up %llu s, heap free %lu KB, largest "
                 "block %lu KB, socket buffer %lu KB, DKR_NET_FIXED %d, DKR_NET_PART_KB %d.\n",
                 name, name, i + 1, count, !sLongBroken ? "" : isControl ?
                 " Heap cut into 40 KB pieces; CONTROL: the network arena unused (expected to fail)." :
                 " Heap cut into 40 KB pieces, as after a bench; the network arena in use.",
                 i > 0 ? outcomes : "none", plat_time_ns() / 1000000000ULL, heap_free_kb(),
                 largest_block_kb(), net_3ds_buffer_kb(), plat_switch("DKR_NET_FIXED", 1),
                 plat_switch("DKR_NET_PART_KB", plat_old_3ds() ? 16 : 56));
        report.extra = sSummary;
        for (k = 0; k < LONG_TEST_FILES; k++) {
            add_file_in(&report, LONG_TEST_DIR, sLongNames[k]);
        }
        build_body(&report, NULL, NULL);
        if (isControl) {
            snprintf(line, sizeof(line), port_text("%s: control send"), name);
        } else {
            snprintf(line, sizeof(line), port_text("%s: %d of %d"), name, i + 1, count);
        }
        show_status(line);
        sShow = show_status;
        net_3ds_arena_off(isControl);
        plat_3ds_net_results_send(1);
        status = send_and_show_to(&config, "", &report, result, sizeof(result));
        plat_3ds_net_results_send(0);
        net_3ds_arena_off(0);
        free_report(&report);
        outcomes[i] = status == 0 ? 'o' : status > 0 ? 'p' : 'x';
        if (!isControl) {
            sent += status >= 0;
            whole += status == 0;
        }
        plat_log("%s %d of %d%s: %s", name, i + 1, count, isControl ? " (control, arena unused)" : "", result);
    }
    if (sLongBroken) {
        heap_unbreak();
        plat_3ds_hold_game_for_net(0);
        plat_3ds_net_results_send(0);
        outcomes[count + control] = '\0';
        snprintf(line, sizeof(line),
                 port_text("Broken heap send test: %d of %d whole (%.*s), control %s; heap was %lu KB free, %lu KB "
                           "largest"),
                 whole, count, count, outcomes, control ? (outcomes[count] == 'o' ? "o (not expected)" : "x") : "-",
                 brokenFree, brokenLargest);
        show_status(line);
        plat_log("%s", line);
        sLongTestCount = 0;
        return;
    }
    snprintf(line, sizeof(line), port_text("Long send test: %d of %d sent, files complete in %d (%s), %llu s"), sent,
             count, whole, outcomes, (plat_time_ns() - start) / 1000000000ULL);
    show_status(line);
    plat_log("%s", line);
    sLongTestCount = 0;
}

/*
 * "Send test results again" in the Tools page: the results files on the SD card, with the title and summary of a run
 * whose results didn't go out (results_unsent.txt), else a plain title (the files hold every race either way).
 */
void bugreport_resend_results(void) {
    static char sTitle[sizeof(sResultsTitle)], sSummary[sizeof(sResultsSummary)];
    FILE *file = fopen(DATA_DIR "/results_unsent.txt", "r");
    sTitle[0] = sSummary[0] = '\0';
    if (file != NULL) {
        size_t n;
        if (fgets(sTitle, sizeof(sTitle), file) != NULL) {
            sTitle[strcspn(sTitle, "\n")] = '\0';
        }
        n = fread(sSummary, 1, sizeof(sSummary) - 1, file);
        sSummary[n] = '\0';
        fclose(file);
    }
    if (sTitle[0] == '\0') {
        snprintf(sTitle, sizeof(sTitle), "[3DS test run] results sent again from the menu");
        snprintf(sSummary, sizeof(sSummary), "%s.\n", port_text("Test results sent again from the menu"));
    }
    plat_send_test_results(sTitle, sSummary);
}

static void button_thread(void *arg) {
    u32 last = 0;
    (void) arg;
    bugreport_watch_thread("bug report");
    for (;;) {
        u32 keys = peek_keys();
        // SELECT held and the touch just started (not in a player's build, plat.h), or the Settings menu's row.
        if (((PLAT_DEBUG_TOOLS && (keys & KEY_SELECT) && (keys & KEY_TOUCH) && !(last & KEY_TOUCH)) ||
             sReportRequested) &&
            !sBusy) {
            sBusy = 1;
            net_3ds_background(1);
            report_now();
            net_3ds_background(0);
            sReportRequested = 0;
            sBusy = 0;
        }
        if (sPictureAt != 0 && plat_time_ns() >= sPictureAt && !sBusy) {
            sPictureAt = 0;
            sBusy = 1;
            net_3ds_background(1);
            picture_now();
            net_3ds_background(0);
            sBusy = 0;
        }
        if (sResultsRequested && !sBusy) {
            sBusy = 1;
            net_3ds_background(1);
            send_test_results();
            net_3ds_background(0);
            sBusy = 0;
        }
        if (sLongTestCount > 0 && !sBusy) {
            sBusy = 1;
            net_3ds_background(1);
            send_long_test_now();
            net_3ds_background(0);
            sBusy = 0;
        }
        if (sSendTestCount > 0 && !sBusy) {
            sBusy = 1;
            net_3ds_background(1);
            send_test_now();
            net_3ds_background(0);
            sBusy = 0;
        }
        last = keys;
        svcSleepThread(50 * 1000 * 1000);
    }
}

/* Before the game starts (main_3ds.c): the network's buffer, kept for every send (net_3ds.c DKR_NET_SOC_KEEP). */
void bugreport_reserve_network(void) {
    net_3ds_reserve();
    bugreport_set_list_memory(net_3ds_list_alloc, net_3ds_list_free); // DKR_NET_ARENA_KB (none: malloc, as before)
    if (plat_old_3ds() && plat_switch("DKR_NET_FIXED", 1) != 0) {
        // DKR_NET_FIXED: the send's buffers, kept from here, before the game fills the heap (bugreport.c).
        int kb = bugreport_reserve_buffers();
        plat_log("bug report: send buffers %d KB kept from start-up%s", kb, kb > 0 ? "" : " (did not fit)");
    }
    if (plat_old_3ds() && plat_switch("DKR_SEND_BODY_KEEP", 1) != 0) {
        // DKR_SEND_BODY_KEEP: the report's text buffer too (bugreport.c); run 100 and build 4 lost theirs after a run
        int kb = bugreport_reserve_body();
        plat_log("bug report: text buffer %d KB kept from start-up%s", kb, kb > 0 ? "" : " (did not fit)");
    }
}

void bugreport_start(void) {
    // 64 KB: the TLS handshake needs a deep stack.
    if (threadCreate(button_thread, NULL, 64 * 1024, 0x18, 0, true) == NULL) {
        plat_log("bug report: could not create its thread");
    }
}
#else
void bugreport_request(void) {
}

void bugreport_send_long_test(void) {
}

void bugreport_send_broken_heap_test(void) {
}

void bugreport_send_test(int count) {
    (void) count;
}

void bugreport_reserve_network(void) {
}

void bugreport_request_picture(int seconds) {
    (void) seconds;
}

void bugreport_resend_results(void) {
}

void plat_send_test_results(const char *title, const char *summary) {
    (void) title;
    (void) summary;
}

void plat_send_test_update(const char *title, const char *summary, int kind) {
    (void) title;
    (void) summary;
    (void) kind;
}

int plat_test_results_busy(void) {
    return 0;
}

void bugreport_start(void) {
}
#endif
