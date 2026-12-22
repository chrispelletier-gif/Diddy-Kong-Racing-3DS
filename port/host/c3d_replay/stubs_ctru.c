/*
 * The pieces of libctru that citro3d and the 3DS backend (port/3ds/gfx_c3d.c) call, faked for the replay on the PC.
 * The GPU command list code (gpu.c, shaderProgram.c, shbin.c) is libctru's own, compiled from its source; everything
 * that talks to the system is here:
 *  - linear memory and VRAM come from static arenas with a simple first-fit allocator, so every address (and so every
 *    command word that holds one) is the same from run to run. Physical addresses are the arena offset plus where the
 *    3DS has that memory (FCRAM 0x20000000, VRAM 0x18000000).
 *  - command lists handed to the GPU (GX_ProcessCommandList) go to the replay's decoder (replay.c); the other GX
 *    jobs (fills, transfers, copies) are written to the log only. The GPU is always done: queues never wait.
 *  - the clock is a counter that moves on each read; sleeps, locks and events return at once; no thread is started.
 */
#include <3ds.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

#include "replay.h"

/*
 * REPLAY_SCREENS=1 (backend_replay.py picture; DKR_HOME_PICTURE, gfx_c3d.c): the GPU queue, the VRAM allocator and the
 * screens as on the 3DS, instead of a GPU that is always done:
 *  - jobs run when something waits for them (one a wait), in libctru's gxqueue.c order, and the queue's callback
 *    (citro3d's screen swap) runs after its last job; a job cleared before it ran is lost;
 *  - a display transfer writes its number all over its screen buffer when it is done;
 *  - each picture presented must be the last transfer made, whole (screens_new: presented, screens_unfinished: not so);
 *  - a trip to the HOME menu does what the system does with the pictures (replay_screens_home).
 */
int replay_screen_model(void) {
    static int sOn = -1;
    if (sOn < 0) {
        const char *env = getenv("REPLAY_SCREENS");
        sOn = env != NULL && atoi(env) != 0;
    }
    return sOn;
}

/******** Memory ********/

typedef struct Arena {
    u8 *base;
    u32 size, phys;
    // Blocks in address order: [start, start + size), used or free.
    struct Block {
        u32 start, size;
        int used;
    } *blocks;
    int numBlocks, maxBlocks;
} Arena;

#define LINEAR_BYTES (96u << 20)
#define VRAM_BYTES (6u << 20)
static u8 sLinear[LINEAR_BYTES] __attribute__((aligned(4096)));
static Arena sLinearArena = { sLinear, LINEAR_BYTES, 0x20000000u }, sVramArena = { NULL, VRAM_BYTES, 0x18000000u };

u32 __ctru_linear_heap = 0, __ctru_linear_heap_size = LINEAR_BYTES;

static void arena_init(Arena *a) {
    if (a->base == NULL) {
        // VRAM at the address it has on the console: libctru and citro3d tell a VRAM address by its range (until
        // 2026-12-23 it was an ordinary array, so C3D_TexDelete never freed a VRAM texture and both of a render
        // target's buffers went to one bank).
        a->base = mmap((void *) OS_VRAM_VADDR, VRAM_BYTES, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
        if (a->base != (u8 *) OS_VRAM_VADDR) {
            fprintf(stderr, "c3d_replay: can't map VRAM at 0x%08X\n", (unsigned) OS_VRAM_VADDR);
            exit(2);
        }
    }
    if (a->blocks == NULL) {
        a->maxBlocks = 1 << 16;
        a->blocks = calloc(a->maxBlocks, sizeof(*a->blocks));
        a->blocks[0].start = 0;
        a->blocks[0].size = a->size;
        a->numBlocks = 1;
        __ctru_linear_heap = (u32) (unsigned long) sLinear;
    }
}

/* First fit in [lo, hi) of the arena, aligned. */
static void *arena_alloc(Arena *a, u32 size, u32 align, u32 lo, u32 hi) {
    int i;
    arena_init(a);
    size = (size + 127u) & ~127u;
    align = align < 128 ? 128 : align;
    for (i = 0; i < a->numBlocks; i++) {
        struct Block *b = &a->blocks[i];
        u32 from = b->start < lo ? lo : b->start; // (a free block may begin before lo: bank B in untouched VRAM)
        u32 start = (from + align - 1) & ~(align - 1), end = b->start + b->size;
        if (b->used || start + size > end || start + size > hi) {
            continue;
        }
        if (a->numBlocks + 2 > a->maxBlocks) {
            break;
        }
        // Split into [b->start, start) free, [start, start + size) used, [start + size, end) free.
        if (start > b->start) {
            memmove(&a->blocks[i + 1], &a->blocks[i], (a->numBlocks - i) * sizeof(*b));
            a->numBlocks++;
            a->blocks[i].size = start - a->blocks[i].start;
            i++;
            b = &a->blocks[i];
            b->start = start;
            b->size = end - start;
        }
        if (start + size < end) {
            memmove(&a->blocks[i + 1], &a->blocks[i], (a->numBlocks - i) * sizeof(*b));
            a->numBlocks++;
            a->blocks[i + 1].start = start + size;
            a->blocks[i + 1].size = end - start - size;
            a->blocks[i + 1].used = 0;
            b = &a->blocks[i];
            b->size = size;
        }
        b->used = 1;
        return a->base + start;
    }
    return NULL;
}

/* REPLAY_LINEAR_KB=n: only the first n KB of the linear heap can be had, as on a console (the "room" check: an Old
 * 3DS with a level loaded has ~1.4 MB left; the PC's 96 MB never ran out, so #761's missing textures never showed). */
static u32 sLinearLimit = LINEAR_BYTES, sLinearLow = LINEAR_BYTES;
void replay_memory_init(void) {
    const char *kb = getenv("REPLAY_LINEAR_KB");
    if (kb != NULL && atoi(kb) > 0 && (u32) atoi(kb) * 1024u < LINEAR_BYTES) {
        sLinearLimit = (u32) atoi(kb) * 1024u;
    }
}
u32 replay_linear_low(void) {
    return sLinearLow;
}

static int arena_has(const Arena *a, const void *p) {
    return (const u8 *) p >= a->base && (const u8 *) p < a->base + a->size;
}

static void arena_free(Arena *a, void *p) {
    u32 off;
    int i;
    if (p == NULL || !arena_has(a, p)) {
        return;
    }
    off = (u32) ((u8 *) p - a->base);
    for (i = 0; i < a->numBlocks; i++) {
        if (a->blocks[i].start == off && a->blocks[i].used) {
            a->blocks[i].used = 0;
            if (i + 1 < a->numBlocks && !a->blocks[i + 1].used) {
                a->blocks[i].size += a->blocks[i + 1].size;
                memmove(&a->blocks[i + 1], &a->blocks[i + 2], (a->numBlocks - i - 2) * sizeof(a->blocks[0]));
                a->numBlocks--;
            }
            if (i > 0 && !a->blocks[i - 1].used) {
                a->blocks[i - 1].size += a->blocks[i].size;
                memmove(&a->blocks[i], &a->blocks[i + 1], (a->numBlocks - i - 1) * sizeof(a->blocks[0]));
                a->numBlocks--;
            }
            return;
        }
    }
    replay_log("free of %p, not an allocation", p);
}

static u32 arena_space(Arena *a) {
    u32 total = 0;
    int i;
    arena_init(a);
    for (i = 0; i < a->numBlocks; i++) {
        if (!a->blocks[i].used) {
            total += a->blocks[i].size;
        }
    }
    return total;
}

void *linearMemAlign(size_t size, size_t alignment) {
    void *p = arena_alloc(&sLinearArena, size, alignment, 0, sLinearLimit);
    if (linearSpaceFree() < sLinearLow) {
        sLinearLow = linearSpaceFree();
    }
    return p;
}
void *linearAlloc(size_t size) {
    return linearMemAlign(size, 0x80);
}
void linearFree(void *mem) {
    arena_free(&sLinearArena, mem);
}
/* (P93, triple_borrow: libctru's top screen buffers hold two pictures; nothing here asks about another block) */
u32 linearGetSize(void *mem) {
    (void) mem;
    return 800 * 240 * 3;
}

u32 linearSpaceFree(void) {
    return arena_space(&sLinearArena) - (LINEAR_BYTES - sLinearLimit); // (what lies over the limit is never used)
}
/* As libctru 2.7.0's vram.cpp: two banks of 3 MB, no allocation across them, and with no bank asked for the one with
 * more free space first. */
static u32 bank_space(int bank) {
    u32 total = 0, half = VRAM_BYTES / 2;
    int i;
    arena_init(&sVramArena);
    for (i = 0; i < sVramArena.numBlocks; i++) {
        const struct Block *b = &sVramArena.blocks[i];
        u32 lo = bank ? half : 0, start = b->start > lo ? b->start : lo, end = b->start + b->size;
        end = end < lo + half ? end : lo + half;
        total += !b->used && end > start ? end - start : 0;
    }
    return total;
}
static void *bank_alloc(int bank, u32 size) {
    u32 half = VRAM_BYTES / 2;
    return arena_alloc(&sVramArena, size, 0x80, bank ? half : 0, bank ? VRAM_BYTES : half);
}
void *vramAllocAt(size_t size, vramAllocPos pos) {
    // REPLAY_VRAM_PACK=1 (the staging peak check): bank A first while it has room, so a load's textures lie next to
    // each other and its staging buffers are as big as they get; in turns between equal banks they hardly ever do.
    // REPLAY_VRAM_LARGEST_KB (the "room" check): nothing larger is given, as if VRAM had no such hole: whether a 4x
    // target finds one hangs on the record.
    static int sPack = -1, sLargestKb;
    int first;
    if (sPack < 0) {
        sPack = getenv("REPLAY_VRAM_PACK") != NULL && atoi(getenv("REPLAY_VRAM_PACK")) != 0;
        sLargestKb = getenv("REPLAY_VRAM_LARGEST_KB") != NULL ? atoi(getenv("REPLAY_VRAM_LARGEST_KB")) : 0;
    }
    if (sLargestKb > 0 && size > (size_t) sLargestKb * 1024) {
        return NULL;
    }
    first = pos == VRAM_ALLOC_A ? 0 : pos == VRAM_ALLOC_B ? 1 : sPack || bank_space(0) >= bank_space(1) ? 0 : 1;
    void *p = bank_alloc(first, size);
    if (p == NULL && pos != VRAM_ALLOC_A && pos != VRAM_ALLOC_B) {
        p = bank_alloc(!first, size);
    }
    return p;
}
void *vramAlloc(size_t size) {
    return vramAllocAt(size, VRAM_ALLOC_ANY);
}
void vramFree(void *mem) {
    arena_free(&sVramArena, mem);
}
u32 vramSpaceFree(void) {
    return arena_space(&sVramArena);
}

u32 osConvertVirtToPhys(const void *vaddr) {
    if (arena_has(&sLinearArena, vaddr)) {
        return sLinearArena.phys + (u32) ((const u8 *) vaddr - sLinearArena.base);
    }
    if (arena_has(&sVramArena, vaddr)) {
        return sVramArena.phys + (u32) ((const u8 *) vaddr - sVramArena.base);
    }
    return 0; // As on the 3DS for memory the GPU can't see
}

void *replay_phys_to_virt(u32 phys, u32 bytes) {
    const Arena *a[2] = { &sLinearArena, &sVramArena };
    int i;
    for (i = 0; i < 2; i++) {
        if (phys >= a[i]->phys && phys - a[i]->phys + (unsigned long long) bytes <= a[i]->size) {
            return a[i]->base + (phys - a[i]->phys);
        }
    }
    return NULL;
}


/******** The GPU queue and the screens as they are (REPLAY_SCREENS) ********/

typedef struct ModelJob {
    int kind; // 0 anything else, 1 a display transfer, 2 a texture copy
    void *in, *out;
    u32 dim, bytes;
} ModelJob;
#define MODEL_JOBS 1024
static ModelJob sModelJobs[MODEL_JOBS], sModelOwnJobs[4]; // citro3d's queue's; gfxb_3ds_home_picture's own
static gxCmdQueue_s *sModelBound, *sModelCur;
static int sModelActive, sModelRunning;
static unsigned int sModelLost;     // Jobs cleared before they ran
static u32 sModelTransfers;         // Display transfers done
static u32 sModelLeft, sModelRight; // The last frame's: its number in each eye's buffer
static struct {
    const u8 *fb[2];
    u32 stride, mode;
    int pending;
} sModelTop, sModelBottom;
static unsigned int sModelPresented, sModelUnfinished, sModelHomes, sModelHomeWrong, sModelModeWrong, sModelBackWrong;
static unsigned int sModelInVram;
static int sModelFresh; // The first new picture after a trip is still to come
static u32 sModelTripTransfers;
static const void *sModelFirst[2]; // That picture's buffers
static unsigned int sModelChecked, sModelCheckLost, sModelCheckWrong; // DKR_HOME_VRAM_CHECK's reports

#define EYE_BYTES (400u * 240 * 3)

/* Whether all of bytes at p is the transfer number n. */
static int model_holds(const u8 *p, u32 bytes, u32 n) {
    u32 i;
    for (i = 0; i < bytes / 4; i++) {
        if (((const u32 *) p)[i] != n) {
            return 0;
        }
    }
    return 1;
}

static u32 model_first(const u8 *p) {
    return *(const u32 *) p;
}

/* REPLAY_SCREENS_BREAK, on purpose (rule K6): 1 a swap on the way back with no transfer behind it, 2 the queue stopped
 * and cleared without waiting for it, as citro3d's HOME hook would without its wait; 3 VRAM comes back as the HOME menu
 * left it (DKR_HOME_VRAM_CHECK must say so). */
static int screens_break(void) {
    const char *env = getenv("REPLAY_SCREENS_BREAK");
    return env != NULL ? atoi(env) : 0;
}

/* The queue's next job done. */
static void model_step(void) {
    ModelJob *j;
    gxCmdQueue_s *queue = sModelCur;
    if (!sModelRunning) {
        return;
    }
    j = &(queue == sModelBound ? sModelJobs : sModelOwnJobs)[queue->lastEntry];
    if (j->kind == 1) {
        u32 i, n = ++sModelTransfers, words = j->bytes / 4;
        for (i = 0; i < words; i++) {
            ((u32 *) j->out)[i] = n;
        }
    } else if (j->kind == 2) {
        memmove(j->out, j->in, j->bytes);
    }
    if (++queue->lastEntry >= queue->numEntries) {
        sModelRunning = 0;
        if (queue->callback != NULL) {
            queue->callback(queue);
        }
    }
}

/* Time passes: a job is done, and the next refresh takes the pictures waiting for it. */
static void model_time(void) {
    if (replay_screen_model()) {
        model_step();
        sModelTop.pending = sModelBottom.pending = 0;
    }
}

static void model_add(int kind, void *in, void *out, u32 bytes) {
    ModelJob *j;
    if (!replay_screen_model() || sModelBound == NULL) {
        return;
    }
    if (sModelBound->numEntries >= sModelBound->maxEntries || sModelBound->numEntries >= MODEL_JOBS) {
        replay_log("the GPU queue is full: libctru would stop here");
        abort();
    }
    j = &sModelJobs[sModelBound->numEntries++];
    j->kind = kind;
    j->in = in;
    j->out = out;
    j->bytes = bytes;
    if (sModelBound == sModelCur && sModelActive) {
        sModelRunning = 1;
    }
}

/* A texture copy put in a queue of its own, not citro3d's (gfxb_3ds_home_picture). */
void gxCmdQueueAdd(gxCmdQueue_s *queue, const gxCmdEntry_s *entry) {
    ModelJob *j = &sModelOwnJobs[queue->numEntries];
    if (queue->numEntries >= queue->maxEntries || queue->numEntries >= 4 || queue == sModelBound ||
        (entry->data[0] & 0xFF) != 4) {
        replay_log("gxCmdQueueAdd: not expected here");
        abort();
    }
    queue->numEntries++;
    j->kind = 2;
    j->in = (void *) entry->data[1];
    j->out = (void *) entry->data[2];
    j->bytes = entry->data[3];
}

/* A picture handed to the top screen: both eyes' buffers must hold the last frame's transfers, whole. */
static void model_present(const u8 *left, const u8 *right, u32 stride, u32 mode) {
    int stereo = (mode & BIT(5)) != 0, good;
    u32 bytes = stride * ((mode & (BIT(5) | BIT(6))) == 0 ? 800 : 400); // 800 pixels: neither bit
    u32 l = model_first(left), r = model_first(right);
    int inVram = arena_has(&sVramArena, left);
    good = l != 0 && model_holds(left, bytes, l) && (left == right || model_holds(right, bytes, r)) &&
           (l > r ? l : r) == sModelTransfers;
    if (stereo && left != right) {
        good = good && (l > r ? l - r : r - l) == 1; // One frame's two transfers
    }
    if (sModelFresh) {
        sModelFresh = 0;
        sModelFirst[0] = left;
        sModelFirst[1] = right;
        sModelBackWrong += !good || (l < r ? l : r) <= sModelTripTransfers;
    }
    sModelModeWrong += ((mode >> 8) & 3) != (inVram ? 3u : 1u);
    sModelPresented++;
    sModelUnfinished += !good;
    sModelLeft = l;
    sModelRight = r;
    sModelTop.fb[0] = left;
    sModelTop.fb[1] = right;
    sModelTop.stride = stride;
    sModelTop.mode = mode;
    sModelTop.pending = 1;
}

/*
 * The HOME menu and back, once every hook of the way there has run. GSPGPU_SaveVramSysArea keeps VRAM, then copies the
 * pictures on screen into it, the left eye's, the right eye's and the bottom screen's, at the places Citra's
 * gsp_gpu.h gives. The HOME menu's picture of the game must be the last finished one, read from where it was on screen
 * (ImportDisplayCaptureInfo's addresses) and in the copies. Then VRAM is the HOME menu's (written over), comes back,
 * and the screen shows the same picture until a new frame's transfer is done.
 */
void replay_screens_home(void) {
    static const u32 sSaveAt[3] = { 0x273000, 0x2B9800, 0x4C7800 };
    static u8 sKept[VRAM_BYTES];
    const u8 *shown[2] = { sModelTop.fb[0], sModelTop.fb[1] };
    const u8 *bottom = gfxGetFramebuffer(GFX_BOTTOM, GFX_LEFT, NULL, NULL);
    u32 want[2] = { sModelLeft, sModelRight };
    int i, wrong = 0;
    if (!replay_screen_model() || shown[0] == NULL) {
        return;
    }
    sModelHomes++;
    sModelInVram += arena_has(&sVramArena, shown[0]);
    wrong |= sModelRunning || (want[0] > want[1] ? want[0] : want[1]) != sModelTransfers;
    memcpy(sKept, sVramArena.base, VRAM_BYTES);
    for (i = 0; i < 2; i++) {
        memmove(sVramArena.base + sSaveAt[i], shown[i], EYE_BYTES);
    }
    memmove(sVramArena.base + sSaveAt[2], bottom, 320 * 240 * 2); // RGB565
    for (i = 0; i < 2; i++) {
        wrong |= !model_holds(shown[i], EYE_BYTES, want[i]) ||
                 !model_holds(sVramArena.base + sSaveAt[i], EYE_BYTES, want[i]);
    }
    sModelHomeWrong += wrong;
    memset(sVramArena.base, 0xA5, VRAM_BYTES);
    if (screens_break() != 3) {
        memcpy(sVramArena.base, sKept, VRAM_BYTES);
    }
    for (i = 0; i < 2; i++) {
        sModelBackWrong += !model_holds(shown[i], EYE_BYTES, want[i]);
    }
    sModelFresh = 1;
    sModelTripTransfers = sModelTransfers;
    if (screens_break() == 1) {
        gfxScreenSwapBuffers(GFX_TOP, (sModelTop.mode & BIT(5)) != 0);
    }
}

/* As GSP keeps it: the buffers on screen. */
Result GSPGPU_ImportDisplayCaptureInfo(GSPGPU_CaptureInfo *info) {
    info->screencapture[0].framebuf0_vaddr = (u32 *) sModelTop.fb[0];
    info->screencapture[0].framebuf1_vaddr = (u32 *) sModelTop.fb[1];
    info->screencapture[1].framebuf0_vaddr = info->screencapture[1].framebuf1_vaddr =
        (u32 *) gfxGetFramebuffer(GFX_BOTTOM, GFX_LEFT, NULL, NULL);
    info->screencapture[0].framebuf_widthbytesize = sModelTop.stride;
    info->screencapture[0].format = sModelTop.mode;
    return 0;
}

/* gpu_home_check.inc's report of a trip, once its first new picture was shown (REPLAY_SCREENS): the picture it names
 * must be the one shown first. */
void gfxb_3ds_home_check_text(char *out, int size) __attribute__((weak));
void replay_screens_report(void) {
    static unsigned int sSeen;
    char text[900], first[64];
    if (!replay_screen_model() || gfxb_3ds_home_check_text == NULL || sModelFresh || sSeen == sModelHomes) {
        return;
    }
    sSeen = sModelHomes;
    gfxb_3ds_home_check_text(text, sizeof(text));
    snprintf(first, sizeof(first), "after: %p / %p", sModelFirst[0], sModelFirst[1]);
    sModelChecked += strstr(text, "kept (") != NULL || strstr(text, "LOST (") != NULL;
    sModelCheckLost += strstr(text, "LOST (") != NULL;
    sModelCheckWrong += strstr(text, first) == NULL;
    if (getenv("REPLAY_SCREENS_TEXT") != NULL) {
        fprintf(stderr, "%s\n", text);
    }
}

void replay_screens_line(void) {
    if (replay_screen_model()) {
        printf("check_read %u check_lost %u check_first_wrong %u ", sModelChecked, sModelCheckLost, sModelCheckWrong);
        printf("screens_new %u screens_unfinished %u screens_lost_jobs %u screens_homes %u screens_in_vram %u "
               "screens_home_wrong %u screens_mode_wrong %u screens_back_wrong %u ", sModelPresented, sModelUnfinished,
               sModelLost, sModelHomes, sModelInVram, sModelHomeWrong, sModelModeWrong, sModelBackWrong);
    }
}

/******** GPU jobs ********/

Result GX_ProcessCommandList(u32 *buf0a, u32 buf0s, u8 flags) {
    (void) flags;
    replay_command_list(buf0a, buf0s / 4);
    model_add(0, NULL, NULL, 0);
    return 0;
}
/* The fill is made (P85's K6 break fills a texture's VRAM and the copy check must see it): 16, 24 or 32-bit values. */
static void replay_fill(u32 *start, u32 value, u32 *end, u16 control) {
    u8 *p = (u8 *) start;
    int width = (control & 0x200) ? 4 : (control & 0x100) ? 3 : 2;
    if (start == NULL || end == NULL || !(control & 1)) {
        return;
    }
    while (p + width <= (u8 *) end) {
        memcpy(p, &value, width);
        p += width;
    }
}
void replay_away_job(int copy); // stubs_plat.c: the "home" check

Result GX_MemoryFill(u32 *buf0a, u32 buf0v, u32 *buf0e, u16 control0, u32 *buf1a, u32 buf1v, u32 *buf1e,
                     u16 control1) {
    replay_away_job(0);
    replay_fill(buf0a, buf0v, buf0e, control0);
    replay_fill(buf1a, buf1v, buf1e, control1);
    replay_gx_job("fill", osConvertVirtToPhys(buf0a), buf0v, osConvertVirtToPhys(buf0e), control0,
                  osConvertVirtToPhys(buf1a), buf1v, osConvertVirtToPhys(buf1e), control1);
    model_add(0, NULL, NULL, 0);
    return 0;
}
Result GX_DisplayTransfer(u32 *inadr, u32 indim, u32 *outadr, u32 outdim, u32 flags) {
    replay_away_job(0);
    replay_gx_job("transfer", osConvertVirtToPhys(inadr), indim, osConvertVirtToPhys(outadr), outdim, flags, 0, 0, 0);
    { // The target's size, halved across the screen's lines, or both ways, as the flags say (link_target)
        u32 scale = (flags >> 24) & 3;
        model_add(1, inadr, outadr, ((outdim & 0xFFFF) >> (scale != 0)) * ((outdim >> 16) >> (scale == 2)) * 3);
    }
    return 0;
}
/*
 * The GPU queue's state, as libctru's gxqueue.c keeps it (A3, DKR_HOME_QUEUE): a job added while the queue is stopped
 * (gxCmdQueueStop: citro3d's C3D_FrameBegin, and its HOME hook) waits for the next gxCmdQueueRun (C3D_FrameEnd); a
 * gxCmdQueueClear before that drops it. The replay still makes each copy at once (later frames read the same texels);
 * the texture copies dropped are counted (replay_queue_dropped, the "home" check).
 */
static int sQueueActive;
static unsigned int sQueueWaitingCopies, sQueueDroppedCopies;
unsigned int replay_queue_dropped(void) {
    return sQueueDroppedCopies;
}
void replay_queue_suspend(void) { // citro3d's HOME hook: C3Di_WaitAndClearQueue(-1)
    gxCmdQueueStop(NULL);
    gxCmdQueueClear(NULL);
}

Result GX_TextureCopy(u32 *inadr, u32 indim, u32 *outadr, u32 outdim, u32 size, u32 flags) {
    replay_away_job(1);
    if (!sQueueActive) {
        sQueueWaitingCopies++;
    }
    // Textures moved to VRAM (promote_textures): the copy is made, so later frames read the same texels.
    void *out = outadr;
    model_add(2, inadr, outadr, size);
    if (!(replay_screen_model() && sModelBound != NULL) && inadr != NULL && out != NULL && size > 0) {
        memmove(out, inadr, size);
    }
    replay_gx_job("copy", osConvertVirtToPhys(inadr), indim, osConvertVirtToPhys(outadr), outdim, size, flags, 0, 0);
    return 0;
}
void GX_BindQueue(gxCmdQueue_s *queue) {
    sModelBound = queue;
}
void gxCmdQueueRun(gxCmdQueue_s *queue) {
    sQueueActive = 1;
    sQueueWaitingCopies = 0; // Started: they run
    if (!sModelRunning) {
        sModelCur = queue;
        sModelActive = 1;
        sModelRunning = replay_screen_model() && queue->lastEntry < queue->numEntries;
    }
}
void gxCmdQueueStop(gxCmdQueue_s *queue) {
    sQueueActive = 0;
    if (replay_screen_model()) {
        while (sModelRunning) {
            model_step(); // (Never expected: citro3d and the backend wait before they stop it)
        }
        sModelActive = 0;
        sModelCur = NULL;
    }
}
void gxCmdQueueClear(gxCmdQueue_s *queue) {
    sQueueDroppedCopies += sQueueWaitingCopies;
    sQueueWaitingCopies = 0;
    if (queue != NULL) {
        sModelLost += replay_screen_model() ? queue->numEntries - queue->lastEntry : 0;
        queue->numEntries = 0;
        queue->curEntry = 0;
        queue->lastEntry = 0;
    }
}
bool gxCmdQueueWait(gxCmdQueue_s *queue, s64 timeout) {
    if (timeout == 0) {
        bool done = !sModelRunning;
        model_step(); // Asked again and again: the GPU goes on
        return done;
    }
    if (screens_break() == 2) {
        sModelRunning = 0;
    }
    while (sModelRunning) {
        model_step();
    }
    return true;
}
Result GSPGPU_FlushDataCache(const void *adr, u32 size) {
    (void) adr;
    (void) size;
    return 0;
}
Result GSPGPU_InvalidateDataCache(const void *adr, u32 size) {
    (void) adr;
    (void) size;
    return 0;
}
Result svcFlushProcessDataCache(Handle process, u32 addr, u32 size) {
    (void) process;
    (void) addr;
    (void) size;
    return 0;
}
Result svcStoreProcessDataCache(Handle process, u32 addr, u32 size) { // P57 E step 2 (DKR_FE_FLUSH=2)
    (void) process;
    (void) addr;
    (void) size;
    return 0;
}
Result svcInvalidateProcessDataCache(Handle process, u32 addr, u32 size) {
    (void) process;
    (void) addr;
    (void) size;
    return 0;
}

/******** Screens ********/

static u8 *sFramebuffer[2][2];
static u8 sCurBuf; // The top screen's (libctru's gfxCurBuf); the bottom one is not double buffered (plat_3ds.c)
static bool sWide, s3d;

static u8 *framebuffer(int s, int buf) {
    if (sFramebuffer[s][buf] == NULL) {
        sFramebuffer[s][buf] = linearAlloc(800 * 240 * 4);
    }
    return sFramebuffer[s][buf];
}
u8 *gfxGetFramebuffer(gfxScreen_t screen, gfx3dSide_t side, u16 *width, u16 *height) {
    int s = screen == GFX_TOP ? 0 : 1;
    int model = replay_screen_model() && s == 0;
    if (width != NULL) {
        *width = 240;
    }
    if (height != NULL) {
        *height = s == 0 ? (sWide ? 800 : 400) : 320;
    }
    return framebuffer(s, model ? sCurBuf ^ 1 : 0) + (model && s3d && side != GFX_LEFT ? EYE_BYTES : 0);
}
GSPGPU_FramebufferFormat gfxGetScreenFormat(gfxScreen_t screen) {
    (void) screen;
    return GSP_BGR8_OES;
}
void gfxScreenSwapBuffers(gfxScreen_t scr, bool hasStereo) {
    if (replay_screen_model() && scr == GFX_TOP) { // libctru's gfxPresentFramebuffer
        const u8 *fb;
        sCurBuf ^= 1;
        fb = framebuffer(0, sCurBuf);
        model_present(fb, s3d && hasStereo ? fb + EYE_BYTES : fb, 240 * 3,
                      GSP_BGR8_OES | (1 << 8) | (s3d ? BIT(5) : sWide ? 0 : BIT(6)));
    }
}
bool gfxIsWide(void) {
    return sWide;
}
void gfxSetWide(bool enable) { // (One mode in libctru: 3D, 800 pixels or neither)
    sWide = enable;
    s3d = false;
}
bool gfxIs3D(void) {
    return s3d;
}
void gfxSet3D(bool enable) {
    s3d = enable;
    sWide = false;
}
bool gspIsPresentPending(unsigned screen) {
    bool pending = replay_screen_model() && screen == GSP_SCREEN_TOP && sModelTop.pending;
    sModelTop.pending = 0; // (The next refresh, by the time it is asked again)
    return pending;
}
bool gspPresentBuffer(unsigned screen, unsigned swap, const void *fb_a, const void *fb_b, u32 stride, u32 mode) {
    (void) swap;
    if (replay_screen_model() && screen == GSP_SCREEN_TOP) {
        model_present(fb_a, fb_b, stride, mode);
    }
    return true;
}
void gspSetEventCallback(GSPGPU_Event id, ThreadFunc cb, void *data, bool oneShot) {
    (void) id;
    (void) cb;
    (void) data;
    (void) oneShot;
}
GSPGPU_Event gspWaitForAnyEvent(void) {
    return GSPGPU_EVENT_VBlank0;
}
void gspWaitForEvent(GSPGPU_Event id, bool nextEvent) {
    (void) id;
    (void) nextEvent;
}

/******** System ********/

static u64 sTicks;
u64 svcGetSystemTick(void) {
    sTicks += 1000; // About 3.6 us of the 3DS's 268 MHz clock a read
    return sTicks;
}
double osTickCounterRead(const TickCounter *cnt) {
    return cnt->elapsed * (1000.0 / SYSCLOCK_ARM11);
}
s32 svcGetProcessorID(void) {
    return 1; // The backend's core
}
void svcSleepThread(s64 ns) {
    (void) ns;
    model_time();
}
void svcBreak(UserBreakType breakReason) {
    replay_log("svcBreak(%d)", (int) breakReason);
    abort();
}
Result APT_CheckNew3DS(bool *out) {
    *out = !replay_old_3ds();
    return 0;
}
Result CFGU_GetSystemModel(u8 *model) {
    *model = replay_old_3ds() ? 0 : 2; // CFG_MODEL_3DS, CFG_MODEL_N3DS
    return 0;
}
Result cfguInit(void) {
    return 0;
}
void cfguExit(void) {
}
/* The hooks, called newest first as libctru's apt.c does (replay_apt_hooks, the "home" check's return from HOME). */
static aptHookCookie sFirstHook;
void aptHook(aptHookCookie *cookie, aptHookFn callback, void *param) {
    *cookie = sFirstHook;
    sFirstHook.next = cookie;
    sFirstHook.callback = callback;
    sFirstHook.param = param;
}
void replay_apt_hooks(APT_HookType type) {
    aptHookCookie *c;
    for (c = &sFirstHook; c != NULL && c->callback != NULL; c = c->next) {
        c->callback(type, c->param);
    }
}
void aptUnhook(aptHookCookie *cookie) {
    (void) cookie;
}
Thread threadCreate(ThreadFunc entrypoint, void *arg, size_t stack_size, int prio, int core_id, bool detached) {
    (void) entrypoint;
    (void) arg;
    (void) stack_size;
    (void) prio;
    (void) core_id;
    (void) detached;
    if (replay_screen_model() && getenv("REPLAY_HELPER") != NULL) {
        return (Thread) 1; // A helper that never gets to run: DKR_FE_QUEUE_HELPER's work is then the waiting thread's
    }
    return NULL; // The backend's own workers (frame history) are test build extras: it carries on without them
}
void LightLock_Init(LightLock *lock) {
    *lock = 0;
}
void LightLock_Lock(LightLock *lock) {
    (void) lock;
}
void LightLock_Unlock(LightLock *lock) {
    (void) lock;
}
void LightEvent_Init(LightEvent *event, ResetType reset_type) {
    memset(event, 0, sizeof(*event));
    (void) reset_type;
}
void LightEvent_Signal(LightEvent *event) {
    (void) event;
}
void LightEvent_Wait(LightEvent *event) {
    (void) event;
}

int LightEvent_WaitTimeout(LightEvent *event, s64 timeout_ns) { // (DKR_FE_QUEUE_WRAPS's helper, REPLAY_HELPER)
    (void) event;
    (void) timeout_ns;
    return 1; // Timed out
}
Handle threadGetHandle(Thread thread) {
    (void) thread;
    return 0;
}
Result svcSetThreadPriority(Handle thread, s32 prio) {
    (void) thread;
    (void) prio;
    return 0;
}

/* citro3d's Tex3DS loader (tex3ds.c) is linked but never used by the backend. */
bool decompressV(const decompressIOVec *iov, size_t iovcnt, decompressCallback callback, void *userdata,
                 size_t insize) {
    (void) iov;
    (void) iovcnt;
    (void) callback;
    (void) userdata;
    (void) insize;
    return false;
}
ssize_t decompressCallback_FD(void *userdata, void *buffer, size_t size) {
    (void) userdata;
    (void) buffer;
    (void) size;
    return -1;
}
ssize_t decompressCallback_Stdio(void *userdata, void *buffer, size_t size) {
    (void) userdata;
    (void) buffer;
    (void) size;
    return -1;
}

/* P59 C (gpu_hang.txt's state section): no GPU registers on the PC, so they print as n/a */
Result GSPGPU_ReadHWRegs(u32 regAddr, u32 *data, u8 size) {
    (void) regAddr;
    (void) data;
    (void) size;
    return -1;
}
