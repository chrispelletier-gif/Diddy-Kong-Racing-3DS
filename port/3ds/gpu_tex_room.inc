/*
 * Room for a render target, and textures that found no memory (included by gfx_c3d.c; #761, 2026-12-23: an Old 3DS's
 * title screen without its sky and Diddy's textures after a stopped bench put anti-aliasing back from off to 2x).
 *
 * An Old 3DS's textures live in VRAM (P17), packed wherever they fit. The 2x target's two buffers need 750 KB each in
 * one piece, and a VRAM bank is 3 MB, so with ~2 MB free in small pieces there may be no such hole. The old answer
 * (evict_vram_textures) moved EVERY texture to main memory until that was full, not just those in the way: the next
 * level load found no memory, its textures failed to allocate, and nothing ever tried them again, while VRAM had
 * megabytes free. The same happens when a player turns anti-aliasing on in Settings, in 2D or while 3D is up (3D has it
 * off: the target is made when the slider goes down). The slider alone never lost a texture in the replay.
 *
 * DKR_TEX_ROOM=1 (default; 0 = the old way): the stretch of each bank that costs the least to clear is found, and only
 * the textures in it move, to VRAM elsewhere. One that fits nowhere waits in main memory (never the last
 * ROOM_LINEAR_LAST of it) while the target is made and goes back to VRAM after. =2 is rule K6's break: the first
 * texture moved is not copied, which the backend replay's "room" check must report.
 *
 * DKR_TEX_RETRY=1 (default; 0 = the old way): a texture that found no memory is kept in a list and tried again: at
 * once when the load's copies to VRAM can be waited for and their memory freed, at the load's end, then at each
 * frame's start, while textures in main memory go to VRAM if that has room (all of it then: vram_reserve).
 */
#define ROOM_LINEAR_LAST (64 * 1024)
#define ROOM_OBSTACLES 64
#define ROOM_NONE 0xFFFFFFFFu

typedef struct RoomTexture {
    C3DTexture *t;
    void *from; // Where it was, freed once every texture has moved
    u32 at, total;
} RoomTexture;
typedef struct RoomSpan {
    u32 at, end;
} RoomSpan;

static int tex_room_setting(void) {
    static int sSetting = -1;
    if (sSetting < 0) {
        sSetting = plat_switch("DKR_TEX_ROOM", 1);
    }
    return sSetting;
}

static int room_overlaps(const RoomSpan *s, int n, u32 at, u32 end) {
    int i;
    for (i = 0; i < n; i++) {
        if (at < s[i].end && end > s[i].at) {
            return 1;
        }
    }
    return 0;
}

static void room_obstacle(RoomSpan *s, int *n, const void *data, u32 bytes) {
    if (data != NULL && in_vram(data) && *n < ROOM_OBSTACLES) {
        s[*n].at = (u32) data;
        s[(*n)++].end = (u32) data + bytes;
    }
}

static void room_target(RoomSpan *s, int *n, const C3D_RenderTarget *target) {
    if (target != NULL) {
        u32 bytes = (u32) target->frameBuf.width * target->frameBuf.height * 4;
        room_obstacle(s, n, target->frameBuf.colorBuf, bytes);
        room_obstacle(s, n, target->frameBuf.depthBuf, bytes);
    }
}

/* The start of the size bytes of the bank whose textures are the fewest bytes to move, or ROOM_NONE. */
PLAT_COLD static u32 room_window(const RoomTexture *list, int count, const RoomSpan *obstacles, int numObstacles,
                                 int bank, u32 size, u32 *cost) {
    u32 lo = OS_VRAM_VADDR + (bank ? OS_VRAM_SIZE / 2 : 0), hi = lo + OS_VRAM_SIZE / 2, best = ROOM_NONE;
    int i, k;
    *cost = ROOM_NONE;
    // The cheapest stretch can always be slid down until it starts at the bank's start or something's end
    for (i = -1; i < count + numObstacles; i++) {
        u32 at = i < 0 ? lo : i < count ? list[i].at + list[i].total : obstacles[i - count].end, sum = 0;
        at = (at + 0x7F) & ~0x7Fu;
        if (at < lo || at + size > hi || room_overlaps(obstacles, numObstacles, at, at + size)) {
            continue;
        }
        for (k = 0; k < count && sum < *cost; k++) {
            if (list[k].at < at + size && list[k].at + list[k].total > at) {
                sum += list[k].total;
            }
        }
        if (sum < *cost) {
            *cost = sum;
            best = at;
        }
    }
    return best;
}

static RoomTexture *sRoomMoved; // Textures moved for the target being made: those in main memory go back after it
static int sRoomMovedCount;

/*
 * With the GPU idle and outside a citro3d frame: clears room in VRAM for a render target's two buffers of size bytes
 * each. Returns 0 when nothing moved (no such room can be made). target_room_done follows once the target is made.
 */
PLAT_COLD static int make_target_room(u32 size) {
    RoomSpan obstacles[ROOM_OBSTACLES], window[2];
    RoomTexture *list;
    void **blockers;
    C3DTexture *t;
    int count = 0, numObstacles = 0, numWindows = 0, numBlockers = 0, moved = 0, waiting = 0, i, k;
    u32 costA, costB, costA2, costB2, a, b, a2, b2, bytes = 0;
    for (t = sTextures; t != NULL; t = t->next) {
        count += !t->shared && in_vram(t->tex.data);
    }
    list = calloc(count + 1, sizeof(*list));
    blockers = calloc(count + 257, sizeof(*blockers));
    if (count == 0 || list == NULL || blockers == NULL) {
        free(list);
        free(blockers);
        return 0;
    }
    count = 0;
    for (t = sTextures; t != NULL; t = t->next) {
        if (!t->shared && in_vram(t->tex.data)) {
            list[count].t = t;
            list[count].at = (u32) t->tex.data;
            list[count++].total = C3D_TexCalcTotalSize(t->tex.size, t->levels);
        }
    }
    room_target(obstacles, &numObstacles, sTarget);
    room_target(obstacles, &numObstacles, sTargetRight);
    room_target(obstacles, &numObstacles, sLowTarget);
    for (i = 0; i < 3; i++) {
        room_obstacle(obstacles, &numObstacles, sTripleSets[1][i], TRIPLE_BYTES);
    }
    for (i = 0; i < sNumSlots; i++) {
        for (k = 0; k < sSlots[i].numFrees; k++) {
            t = sSlots[i].frees[k];
            if (t->prev == NULL && t != sTextures) { // Not in the list: the old memory of one uploaded again
                room_obstacle(obstacles, &numObstacles, t->tex.data, C3D_TexCalcTotalSize(t->tex.size, t->levels));
            }
        }
    }
    // One buffer in each bank (as citro3d likes them), or both in one
    a = room_window(list, count, obstacles, numObstacles, 0, size, &costA);
    b = room_window(list, count, obstacles, numObstacles, 1, size, &costB);
    a2 = room_window(list, count, obstacles, numObstacles, 0, 2 * size, &costA2);
    b2 = room_window(list, count, obstacles, numObstacles, 1, 2 * size, &costB2);
    if (a != ROOM_NONE && b != ROOM_NONE && costA + costB <= costA2 && costA + costB <= costB2) {
        window[0] = (RoomSpan) { a, a + size };
        window[1] = (RoomSpan) { b, b + size };
        numWindows = 2;
    } else if (a2 != ROOM_NONE || b2 != ROOM_NONE) {
        a = costA2 <= costB2 ? a2 : b2;
        window[0] = (RoomSpan) { a, a + 2 * size };
        numWindows = 1;
    }
    for (i = 0; i < count && numWindows > 0; i++) {
        void *to = NULL;
        if (!room_overlaps(window, numWindows, list[i].at, list[i].at + list[i].total)) {
            continue;
        }
        // VRAM outside the stretch being cleared: what the allocator gives inside it is held until all have moved
        while (numBlockers < count + 256 && (to = vramAlloc(list[i].total)) != NULL &&
               room_overlaps(window, numWindows, (u32) to, (u32) to + list[i].total)) {
            blockers[numBlockers++] = to;
            to = NULL;
        }
        if (to == NULL) {
            if (linearSpaceFree() < list[i].total + ROOM_LINEAR_LAST || (to = linearAlloc(list[i].total)) == NULL) {
                break; // The target may still fit; else its smaller fallback does
            }
            gpu_flush(to, list[i].total); // No dirty cache lines left to land on the copy later.
            waiting++;
        }
        if (tex_room_setting() != 2 || moved > 0) {
            C3D_SyncTextureCopy((u32 *) list[i].at, 0, (u32 *) to, 0, list[i].total, GX_TRANSFER_RAW_COPY(1));
        }
        t = list[i].t;
        move_shares(t->tex.data, to);
        list[i].from = t->tex.data;
        t->tex.data = to;
        sVramTextureBytes -= in_vram(to) ? 0 : list[i].total;
        bytes += list[i].total;
        moved++;
    }
    for (i = 0; i < numBlockers; i++) {
        vramFree(blockers[i]);
    }
    for (i = k = 0; i < count; i++) {
        if (list[i].from != NULL) {
            vramFree(list[i].from);
            list[k++] = list[i];
        }
    }
    free(blockers);
    sRoomMoved = list;
    sRoomMovedCount = k;
    plat_log("textures: %d of %d (%lu KB) moved out of a render target's way, %d of them through main memory", moved,
             count, (unsigned long) (bytes / 1024), waiting);
    forget_gpu_state();
    return moved;
}

/* The target is made (or can't be): textures waiting in main memory go back to VRAM. */
PLAT_COLD static void target_room_done(void) {
    int i, left = 0;
    if (sRoomMoved == NULL) {
        return;
    }
    for (i = 0; i < sRoomMovedCount; i++) {
        C3DTexture *t = sRoomMoved[i].t;
        void *linear = t->tex.data, *vram;
        if (in_vram(linear)) {
            continue;
        }
        if ((vram = vramAlloc(sRoomMoved[i].total)) == NULL) {
            left++;
            if (!t->toVram) {
                t->toVram = 1; // promote_textures, or the next load's end
                sToVram++;
            }
            continue;
        }
        C3D_SyncTextureCopy((u32 *) linear, 0, (u32 *) vram, 0, sRoomMoved[i].total, GX_TRANSFER_RAW_COPY(1));
        move_shares(linear, vram);
        t->tex.data = vram;
        linearFree(linear);
        sVramTextureBytes += sRoomMoved[i].total;
    }
    free(sRoomMoved);
    sRoomMoved = NULL;
    plat_log("textures: after the render target %lu KB in VRAM, %lu KB of it free, %d left in main memory (%lu KB free)",
             (unsigned long) (sVramTextureBytes / 1024), (unsigned long) (vramSpaceFree() / 1024), left,
             (unsigned long) (linearSpaceFree() / 1024));
    forget_gpu_state();
}

/******************************** Textures that found no memory ********************************/

typedef struct MissingTexture {
    GfxTexture *tex;
    const GfxTexture *src; // gfxb_texture_share's, NULL for an upload
} MissingTexture;
static MissingTexture *sMissing;
static int sMissingCount, sMissingCap;
static int sMissingRetrying;               // An upload made again: counted once, when it first failed
static unsigned int sMissingMended;        // Uploaded in the end
static unsigned int sMissingLogged;

static int tex_retry_setting(void) {
    static int sSetting = -1;
    if (sSetting < 0) {
        sSetting = plat_switch("DKR_TEX_RETRY", 1);
    }
    return sSetting;
}

PLAT_COLD static void missing_note(GfxTexture *tex, const GfxTexture *src) {
    int i;
    if (tex_retry_setting() == 0) {
        return;
    }
    for (i = 0; i < sMissingCount; i++) {
        if (sMissing[i].tex == tex) {
            sMissing[i].src = src;
            return;
        }
    }
    if (sMissingCount == sMissingCap) {
        int capacity = sMissingCap ? sMissingCap * 2 : 64;
        MissingTexture *list = realloc(sMissing, capacity * sizeof(*list));
        if (list == NULL) {
            return; // Drawn white until it is loaded again, as before
        }
        sMissing = list;
        sMissingCap = capacity;
    }
    sMissing[sMissingCount].tex = tex;
    sMissing[sMissingCount++].src = src;
    sMissingNew++;
}

/* The game's texture is gone (or has its GPU copy): not tried again. Nor is one that shares it. */
PLAT_COLD static void missing_forget(const GfxTexture *tex) {
    int i, k;
    for (i = k = 0; i < sMissingCount; i++) {
        if (sMissing[i].tex != tex && sMissing[i].src != tex) {
            sMissing[k++] = sMissing[i];
        }
    }
    sMissingCount = k;
}

/* Tries every missing texture again; returns how many now have their GPU copy. */
PLAT_COLD static int missing_try(void) {
    int i, k, mended = 0;
    sMissingRetrying = 1;
    for (i = 0; i < sMissingCount; i++) {
        GfxTexture *tex = sMissing[i].tex;
        if (tex->backendData == NULL && sMissing[i].src != NULL) {
            if (sMissing[i].src->backendData != NULL) {
                gfxb_texture_share(tex, sMissing[i].src);
            }
        } else if (tex->backendData == NULL && tex->pixels != NULL) {
            gfxb_texture_upload(tex);
        }
        mended += tex->backendData != NULL;
    }
    sMissingRetrying = 0;
    for (i = k = 0; i < sMissingCount; i++) {
        if (sMissing[i].tex->backendData == NULL) {
            sMissing[k++] = sMissing[i];
        }
    }
    sMissingCount = k;
    sMissingMended += (unsigned) mended;
    return mended;
}

/* Main memory is short: its textures are asked for in VRAM (promote_textures' rule on room, vram_reserve, holds). */
PLAT_COLD static void missing_ask_vram(void) {
    C3DTexture *t;
    if (!plat_switch("DKR_TEX_VRAM", tex_vram_default()) || vramSpaceFree() < vram_reserve() + 128 * 1024) {
        return;
    }
    for (t = sTextures; t != NULL; t = t->next) {
        if (!t->shared && !t->toVram && !in_vram(t->tex.data)) {
            t->toVram = 1;
            sToVram++;
        }
    }
}

/* Between two frames, after one in which a texture found no memory: main memory's textures go to VRAM at once if that
 * has room, and it is tried again, so it is white for that one frame (missing_frame would take about eight). */
PLAT_COLD static void missing_between_frames(void) {
    int mended;
    sMissingNew = 0;
    if (sMissingCount == 0) {
        return;
    }
    missing_ask_vram();
    if (sToVram > 0) {
        textures_to_vram_now();
    }
    mended = missing_try();
    plat_log("textures that found no memory: %d uploaded before the next frame, %d still missing", mended,
             sMissingCount);
}

/* A frame's start: a few tries a second, each after memory may have come free. */
PLAT_COLD static void missing_frame(void) {
    if (sFrameCount % 4 == 0) {
        int mended = missing_try();
        if (sMissingCount > 0) {
            missing_ask_vram();
        }
        if (mended > 0 || sMissingLogged != (unsigned) sMissingCount) {
            plat_log("textures that found no memory: %d uploaded now, %d still missing (linear free %lu KB, VRAM free "
                     "%lu KB)", mended, sMissingCount, (unsigned long) (linearSpaceFree() / 1024),
                     (unsigned long) (vramSpaceFree() / 1024));
            sMissingLogged = (unsigned) sMissingCount;
        }
    }
}

/* The load's end, the GPU idle and its copies done: missing textures and the VRAM copies in turns, while it helps. */
PLAT_COLD static void missing_load_end(void) {
    int round;
    for (round = 0; round < 8 && sMissingCount > 0; round++) {
        int mended;
        missing_ask_vram();
        if (sToVram > 0) {
            textures_to_vram_now();
        }
        mended = missing_try();
        plat_log("textures that found no memory: %d uploaded at the load's end, %d still missing", mended,
                 sMissingCount);
        if (mended == 0) {
            break;
        }
    }
    if (sToVram > 0) {
        textures_to_vram_now();
    }
    sMissingNew = 0;
}

#if PLAT_DEBUG_TOOLS || defined(DKR_BACKEND_REPLAY)
/* The "room" check and DKR_KIT_PAGE_GIVE_CHECK: whether a texture's GPU copy holds its picture's first level (1 yes,
 * 0 no, -1 has none, or on the console one in VRAM). */
int gfxb_texture_right(const GfxTexture *tex) {
    const C3DTexture *t = (const C3DTexture *) tex->backendData;
    unsigned int bytes, x, y;
    int format = gpu_format(tex), i;
    if (t == NULL) {
        return -1;
    }
#ifndef DKR_BACKEND_REPLAY
    if (in_vram(t->tex.data)) {
        return -1;
    }
#endif
    bytes = gfx_texel_bytes(format);
    for (y = 0; y < t->tex.height; y += 8) {
        for (x = 0; x < t->tex.width; x += 8) {
            const u8 *tile = (const u8 *) t->tex.data + ((y / 8) * (t->tex.width / 8) + x / 8) * 64 * bytes;
            for (i = 0; i < 64; i++) {
                if (get_texel(tile, format, sTileOrder[i]) !=
                    gpu_texel(tex, format, t->tex.width, t->tex.height, t->resample, x + (i & 7), y + (i >> 3))) {
                    return 0;
                }
            }
        }
    }
    return 1;
}
#endif
