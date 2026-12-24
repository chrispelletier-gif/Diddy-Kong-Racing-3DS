/*
 * DKR_HOME_VRAM_CHECK (test builds only; default 1, 0 = off): what the PC can't tell about a trip to the HOME menu,
 * for the log and the next bug report. Included by gfx_c3d.c.
 *  - Whether the system keeps the application's VRAM: a marker in each of its two banks, written by the GPU on the way
 *    out and read back by the GPU on the way back. 3dbrew only says that it "requires bit0 of process flags". The
 *    markers are allocated for the trip alone, so render targets and textures lie where they do in a player's build.
 *  - The buffer on each screen (its addresses, stride and format, from the call the system's own capture uses) on the
 *    way out and on the way back, and the first new picture shown on the top screen after that.
 * On the way out it is only kept in memory: nothing is logged or written there. The GPU waits have a limit.
 * Rule K6: =2 spoils one word of each marker on purpose, which must be reported as lost.
 */
#if PLAT_DEBUG_TOOLS
#define HOME_MARK_WORDS 128
static u32 *sHomeMark; // Main memory: the markers as written, then as read back (one bank's after the other's)
static u32 *sHomeMarkVram[2];
static gxCmdEntry_s sHomeMarkEntries[2];
static gxCmdQueue_s sHomeMarkQueue = { .entries = sHomeMarkEntries, .maxEntries = 2 };
static const char *sHomeMarkSkipped = "no trip yet"; // Why there is no marker, or NULL
static unsigned int sHomeTrips, sHomeMarksRead, sHomeMarksLost;
static int sHomeMarkStuck; // The GPU did not answer once: not asked again
static int sHomeMarkWrong[2]; // Words wrong at the last trip
static GSPGPU_CaptureInfo sHomeOut, sHomeBack;
static u64 sHomeBackTick;
static volatile int sHomeFirst; // 1: the first new picture is still to come, 2: it was shown, 3: logged
static struct {
    const void *a, *b;
    u32 mode, ms;
} sHomeShown;

static int home_mark_copy(int back) {
    int i;
    gxCmdQueueClear(&sHomeMarkQueue);
    for (i = 0; i < 2; i++) {
        u32 *here = sHomeMark + (back ? 2 + i : i) * HOME_MARK_WORDS;
        if (sHomeMarkVram[i] != NULL) {
            home_picture_copy(&sHomeMarkQueue, (const u8 *) (back ? sHomeMarkVram[i] : here),
                              (u8 *) (back ? here : sHomeMarkVram[i]), HOME_MARK_WORDS * 4);
        }
    }
    __real_gxCmdQueueRun(&sHomeMarkQueue);
    if (!gxCmdQueueWait(&sHomeMarkQueue, SYSCLOCK_ARM11 / 5)) {
        return 0; // Left running: a queue may not be cleared then
    }
    gxCmdQueueStop(&sHomeMarkQueue);
    return 1;
}

/* Main thread, on the way out, after gfxb_3ds_home_picture. */
PLAT_COLD void gfxb_3ds_home_check_out(void) {
    int i, check = plat_switch("DKR_HOME_VRAM_CHECK", 1);
    sHomeFirst = 0;
    sHomeMarkSkipped = "off";
    if (check == 0) {
        return;
    }
    sHomeTrips++;
    memset(&sHomeOut, 0, sizeof(sHomeOut));
    GSPGPU_ImportDisplayCaptureInfo(&sHomeOut);
    if (sHomeMarkStuck || !plat_3ds_renderer_paused()) {
        sHomeMarkSkipped = sHomeMarkStuck ? "the GPU didn't answer" : "the renderer had not stopped";
        return;
    }
    if (sHomeMark == NULL && (sHomeMark = linearAlloc(4 * HOME_MARK_WORDS * 4)) == NULL) {
        sHomeMarkSkipped = "no main memory for it";
        return;
    }
    sHomeMarkVram[0] = vramAllocAt(HOME_MARK_WORDS * 4, VRAM_ALLOC_A);
    sHomeMarkVram[1] = vramAllocAt(HOME_MARK_WORDS * 4, VRAM_ALLOC_B);
    if (sHomeMarkVram[0] == NULL && sHomeMarkVram[1] == NULL) {
        sHomeMarkSkipped = "no video memory free for it";
        return;
    }
    for (i = 0; i < 2 * HOME_MARK_WORDS; i++) {
        sHomeMark[i] = 0x5AC30000u ^ (sHomeTrips * 0x01000193u) ^ (u32) i;
        sHomeMark[2 * HOME_MARK_WORDS + i] = 0;
    }
    if (check == 2) {
        sHomeMark[5] ^= 1;
        sHomeMark[HOME_MARK_WORDS + 5] ^= 1;
    }
    GSPGPU_FlushDataCache(sHomeMark, 4 * HOME_MARK_WORDS * 4);
    sHomeMarkStuck = !home_mark_copy(0);
    sHomeMarkSkipped = sHomeMarkStuck ? "the GPU didn't answer" : NULL;
}

/* Main thread, on the way back, after citro3d's own hook, the renderer still stopped. */
PLAT_COLD void gfxb_3ds_home_check_back(void) {
    int i, bank;
    if (plat_switch("DKR_HOME_VRAM_CHECK", 1) == 0 || sHomeTrips == 0) {
        return;
    }
    memset(&sHomeBack, 0, sizeof(sHomeBack));
    GSPGPU_ImportDisplayCaptureInfo(&sHomeBack);
    if (sHomeMarkSkipped == NULL) {
        if (!home_mark_copy(1)) {
            sHomeMarkStuck = 1;
            sHomeMarkSkipped = "the GPU didn't answer on the way back";
        } else {
            int lost = 0;
            GSPGPU_InvalidateDataCache(sHomeMark + 2 * HOME_MARK_WORDS, 2 * HOME_MARK_WORDS * 4);
            for (bank = 0; bank < 2; bank++) {
                sHomeMarkWrong[bank] = 0;
                for (i = bank * HOME_MARK_WORDS; sHomeMarkVram[bank] != NULL && i < (bank + 1) * HOME_MARK_WORDS; i++) {
                    u32 want = 0x5AC30000u ^ (sHomeTrips * 0x01000193u) ^ (u32) i;
                    sHomeMarkWrong[bank] += sHomeMark[2 * HOME_MARK_WORDS + i] != want;
                }
                lost |= sHomeMarkWrong[bank] != 0;
            }
            sHomeMarksRead++;
            sHomeMarksLost += lost;
        }
    }
    // (With the GPU stuck they are kept: it may still write them)
    for (bank = 0; bank < 2 && sHomeMarkSkipped == NULL; bank++) {
        vramFree(sHomeMarkVram[bank]);
    }
    sHomeBackTick = svcGetSystemTick();
    __sync_synchronize();
    sHomeFirst = 1;
}

/* The top screen's swaps (GSP thread or the renderer's): the first after the way back. */
static PLAT_COLD void home_check_shown(const void *a, const void *b, u32 mode) {
    sHomeShown.a = a;
    sHomeShown.b = b;
    sHomeShown.mode = mode;
    sHomeShown.ms = (u32) ((svcGetSystemTick() - sHomeBackTick) / (SYSCLOCK_ARM11 / 1000));
    __sync_synchronize();
    sHomeFirst = 2;
}

/* The same as text, for a bug report: "" before the first trip. */
PLAT_COLD void gfxb_3ds_home_check_text(char *out, int size) {
    static const char *const sWhen[2] = { "going out", "back" };
    int n, i, s;
    out[0] = '\0';
    if (sHomeTrips == 0) {
        return;
    }
    n = snprintf(out, size, "HOME check, trip %u: video memory ", sHomeTrips);
    if (sHomeMarkSkipped != NULL) {
        n += snprintf(out + n, size - n, "NOT CHECKED (%s)", sHomeMarkSkipped);
    } else if (sHomeFirst == 0) {
        n += snprintf(out + n, size - n, "marked, not back yet");
    } else {
        n += snprintf(out + n, size - n, "%s (marker words wrong: %d of %d at %p, %d of %d at %p)",
                      sHomeMarkWrong[0] + sHomeMarkWrong[1] != 0 ? "LOST" : "kept", sHomeMarkWrong[0],
                      sHomeMarkVram[0] != NULL ? HOME_MARK_WORDS : 0, (void *) sHomeMarkVram[0], sHomeMarkWrong[1],
                      sHomeMarkVram[1] != NULL ? HOME_MARK_WORDS : 0, (void *) sHomeMarkVram[1]);
    }
    if (n < size) {
        n += snprintf(out + n, size - n, "; lost in %u of %u trips checked", sHomeMarksLost, sHomeMarksRead);
    }
    for (i = 0; i < (sHomeFirst != 0 ? 2 : 1); i++) {
        const GSPGPU_CaptureInfo *info = i ? &sHomeBack : &sHomeOut;
        for (s = 0; s < 2 && n < size; s++) {
            const GSPGPU_CaptureInfoEntry *e = &info->screencapture[s];
            n += snprintf(out + n, size - n, "\n%s, %s screen: %p / %p, stride %lu, format 0x%lX", sWhen[i],
                          s ? "bottom" : "top", (void *) e->framebuf0_vaddr, (void *) e->framebuf1_vaddr,
                          (unsigned long) e->framebuf_widthbytesize, (unsigned long) e->format);
        }
    }
    if (sHomeFirst >= 2 && n < size) {
        snprintf(out + n, size - n, "\nfirst new top picture %lu ms after: %p / %p, format 0x%lX",
                 (unsigned long) sHomeShown.ms, sHomeShown.a, sHomeShown.b, (unsigned long) sHomeShown.mode);
    }
}

/* Main thread, its loop: logs a trip once its first new picture was shown. */
void gfxb_3ds_home_check_tick(void) {
    if (__builtin_expect(sHomeFirst == 2, 0)) {
        char text[900], *line = text, *end;
        sHomeFirst = 3;
        gfxb_3ds_home_check_text(text, sizeof(text));
        for (; line != NULL; line = end) {
            end = strchr(line, '\n');
            if (end != NULL) {
                *end++ = '\0';
            }
            plat_log("home menu: %s", line);
        }
    }
}
#endif
