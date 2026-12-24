/*
 * DKR_TEX_LATE_CHECK (test builds only; 2026-12-17, the FINAL LAP and "1st" text that sometimes shows corrupted on an
 * Old 3DS): a texture is read back from GPU memory some frames after its upload and compared with the texels it was
 * made from (the GfxTexture's decoded pixels, as the upload swizzled them). Nothing on the PC showed the fault: not the
 * host, nor the backend replay, whose GPU copies are made at once. This check runs on the console, where a texture
 * uploaded mid-race is moved to VRAM by a real, later GPU copy (promote_textures) and its linear memory is freed and
 * given out again.
 *
 * Each checked upload is read twice: LATE_FIRST frames after it (after promote_textures has moved it) and LATE_SECOND
 * frames after it (while it is drawn, as the lap text is). The read is a GPU copy of the texture's memory, VRAM or
 * linear, into a linear buffer, queued at a frame's start beside promote_textures' copies; it is compared once the GPU
 * has drawn that frame (process_pending_frees), so it reads what the frame's draws read. A texture freed or uploaded
 * again before its read is dropped from the list.
 *
 * The check's name in the results is "texture late GPU copy": wrong when a texture's memory no longer holds its upload.
 * The walk's own half (gfx_rdp.c, "texture late decode") compares a cache entry's pixels with the game's texels decoded
 * again. A wrong texture logs its size, address, where it lives (VRAM or linear), the frames since its upload and the
 * first texel that differs.
 *   DKR_TEX_LATE_CHECK=1      On (a test run's races on an Old 3DS turn it on themselves: gPortTexLateRun).
 *   DKR_TEX_LATE_CHECK=2      Broken on purpose (rule K6): the first read of a race is never copied (its buffer holds
 *                             a pattern), which the check must report as one texture wrong.
 *   DKR_TEX_LATE_EVERY=n      Checks one upload in n (default 1 with the switch set, 8 in a test run's races).
 */
#if PLAT_DEBUG_TOOLS
#define LATE_MAX 64
#define LATE_FIRST 2
#define LATE_SECOND 30

typedef struct LateTex {
    GfxTexture *tex;
    C3DTexture *t;
    void *copy;  // The read's linear buffer, while queued
    u32 bytes;   // Its size (the texture's level 0)
    int upFrame; // sFrameCount at the upload
    int due;     // The frame whose start queues the next read
    s8 slot;     // The frame slot the queued read waits for, or -1
    u8 reads;    // Reads compared so far
    u8 broken;   // DKR_TEX_LATE_CHECK=2: this read is the K6 break
} LateTex;

static LateTex sLate[LATE_MAX];
static int sLateCount;
static int sLateMode; // This frame's DKR_TEX_LATE_CHECK
static u32 sLateUploads, sLateChecked, sLateWrong, sLateLogged, sLateBroken, sLateLogFrame;

/* Nonzero while a test run races on an Old 3DS (port_autorun.c): the check's default there. */
extern volatile int gPortTexLateRun;

static void late_remove(int i) {
    if (sLate[i].broken) {
        sLateBroken = 0; // K6: the break was never compared (its texture freed or uploaded again): the next read breaks
    }
    linearFree(sLate[i].copy);
    sLate[i] = sLate[--sLateCount];
}

/* gfxb_texture_free / gfxb_texture_upload: the texture's memory is no longer what a queued read checks. */
static void late_forget(const GfxTexture *tex) {
    int i;
    for (i = sLateCount - 1; i >= 0; i--) {
        if (sLate[i].tex == tex) {
            if (sLate[i].slot >= 0) {
                sLate[i].tex = NULL; // Its read is queued: the buffer goes when the GPU has made it (late_slot_drawn)
            } else {
                late_remove(i);
            }
        }
    }
}

/* End of gfxb_texture_upload: one upload in DKR_TEX_LATE_EVERY is read back later. */
static void late_note_upload(GfxTexture *tex, C3DTexture *t) {
    int every;
    late_forget(tex);
    if (sLateMode == 0 || sLateCount == LATE_MAX) {
        return;
    }
    every = plat_switch("DKR_TEX_LATE_EVERY", gPortTexLateRun ? 8 : 1);
    if (every > 1 && (sLateUploads++ % (u32) every) != 0) {
        return;
    }
    sLate[sLateCount].tex = tex;
    sLate[sLateCount].t = t;
    sLate[sLateCount].copy = NULL;
    sLate[sLateCount].bytes = (u32) t->tex.size; // Level 0 (the levels follow it)
    sLate[sLateCount].upFrame = sFrameCount;
    sLate[sLateCount].due = sFrameCount + LATE_FIRST;
    sLate[sLateCount].slot = -1;
    sLate[sLateCount].broken = 0;
    sLate[sLateCount].reads = 0;
    sLateCount++;
}

/* Frame start, after promote_textures: queues the reads that are due, ahead of the frame's command list. */
#define LATE_QUEUE_ROOM 24 // GPU queue entries left for the frame's own jobs (its lists, both eyes' transfers)
static void late_frame_start(void) {
    int i, perFrame, queued = 0;
    sLateMode = plat_switch("DKR_TEX_LATE_CHECK", gPortTexLateRun ? 1 : 0);
    if (sLateMode == 0) {
        for (i = sLateCount - 1; i >= 0; i--) {
            if (sLate[i].slot >= 0) {
                sLate[i].tex = NULL; // Its buffer waits for its frame (late_slot_drawn)
            } else {
                late_remove(i);
            }
        }
        sLateBroken = 0;
        return;
    }
    // DKR_TEX_LATE_PER_FRAME (default 4; 0 = as build 16, no limit): Bench 38 froze an Old 3DS on build 16. Its reads
    // went into citro3d's GPU queue with no limit (up to 64 at once, beside promote_textures' copies and the frame's own
    // jobs), and libctru panics (svcBreak) when that queue of 64 entries is full. Now a few a frame, with room kept for
    // the frame, and none while the 60 Hz picture's second run is queued from the GSP's thread (as promote_textures).
    perFrame = plat_switch("DKR_TEX_LATE_PER_FRAME", 4);
    if (perFrame > 0 && (sInterpChain == 1 || sInterpChain == 2)) {
        return;
    }
    for (i = 0; i < sLateCount; i++) {
        LateTex *l = &sLate[i];
        if (l->slot >= 0 || l->tex == NULL || sFrameCount < l->due || l->tex->backendData != l->t) {
            continue;
        }
        if (perFrame > 0 && (queued >= perFrame || __C3D_Context.gxQueue.numEntries + LATE_QUEUE_ROOM >=
                                                        __C3D_Context.gxQueue.maxEntries)) {
            break; // The rest next frame (each one's due frame has passed, so it is read then)
        }
        l->copy = linearAlloc(l->bytes);
        if (l->copy == NULL) {
            continue; // Tried again next frame
        }
        gpu_flush(l->copy, l->bytes); // No dirty line written back over the copy later
        if (sLateMode == 2 && !sLateBroken) {
            sLateBroken = 1; // K6: this read never copied, its buffer a pattern (re-armed if it is never compared)
            l->broken = 1;
            memset(l->copy, 0xEF, l->bytes);
            gpu_flush(l->copy, l->bytes);
        } else {
            GX_TextureCopy((u32 *) l->t->tex.data, 0, (u32 *) l->copy, 0, l->bytes, GX_TRANSFER_RAW_COPY(1));
        }
        l->slot = (s8) sRec;
        queued++;
    }
}

/* process_pending_frees: the GPU has drawn the slot's frame, so its reads are done. Compares them. */
static void late_slot_drawn(int slot) {
    int i, compared = 0, wrong = 0;
    for (i = sLateCount - 1; i >= 0; i--) {
        LateTex *l = &sLate[i];
        unsigned int pw, ph, tx, ty, bad = 0, firstAt = 0;
        u32 firstGot = 0, firstWant = 0;
        int format, k;
        if (l->slot != slot) {
            continue;
        }
        if (l->tex == NULL || l->tex->backendData != l->t || l->tex->pixels == NULL) {
            late_remove(i); // Freed or uploaded again since its read was queued
            continue;
        }
        GSPGPU_InvalidateDataCache(l->copy, l->bytes);
        pw = l->t->tex.width;
        ph = l->t->tex.height;
        format = gpu_format(l->tex);
        for (ty = 0; ty < ph; ty += 8) {
            for (tx = 0; tx < pw; tx += 8) {
                const u8 *tile = &((const u8 *) l->copy)[((ty / 8) * (pw / 8) + tx / 8) * 64 * gfx_texel_bytes(format)];
                for (k = 0; k < 64; k++) {
                    u32 want = gpu_texel(l->tex, format, pw, ph, l->t->resample, tx + (k & 7), ty + (k >> 3));
                    u32 got = get_texel(tile, format, sTileOrder[k]);
                    if (got != want && bad++ == 0) {
                        firstAt = (ty + (k >> 3)) * pw + tx + (k & 7);
                        firstGot = got;
                        firstWant = want;
                    }
                }
            }
        }
        compared++;
        sLateChecked++;
        if (bad > 0) {
            wrong++;
            sLateWrong++;
            if (sLateLogged++ < 16) {
                plat_log("texture late GPU copy%s: %dx%d at %p (%s) %d frames after its upload: %u of %u texels "
                         "differ, first at %u: %08lX instead of %08lX",
                         sLateMode == 2 ? " (broken on purpose)" : "", l->tex->width, l->tex->height, l->t->tex.data,
                         in_vram(l->t->tex.data) ? "VRAM" : "linear", sFrameCount - l->upFrame, bad, pw * ph, firstAt,
                         (unsigned long) firstGot, (unsigned long) firstWant);
            }
        }
        linearFree(l->copy);
        l->copy = NULL;
        l->slot = -1;
        l->broken = 0; // (Compared: its second read is a real one)
        if (++l->reads >= 2) {
            sLate[i] = sLate[--sLateCount];
        } else {
            l->due = l->upFrame + LATE_SECOND;
        }
    }
    if (compared > 0) {
        plat_check_report("texture late GPU copy", wrong);
    }
    if (sLateChecked != 0 && sFrameCount - sLateLogFrame >= 600) {
        sLateLogFrame = sFrameCount;
        plat_log("texture late check%s: %lu reads compared, %lu wrong", sLateMode == 2 ? " (broken on purpose)" : "",
                 (unsigned long) sLateChecked, (unsigned long) sLateWrong);
    }
}
#endif
