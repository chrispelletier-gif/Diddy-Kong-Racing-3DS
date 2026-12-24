/*
 * Banner B (owner pick 2026-12-10): the HOME menu banner shows the player's racers, made on the console from their own
 * ROM, so nothing from the ROM ships in the .cia. HOME takes a title's extended banner from its extdata
 * (/ExBanner/COMMON.bin, 3dbrew "Extended Banner"): one texture that replaces the texture of the same name in the
 * title's own banner.cgfx, whose DKRRacers panel is transparent until then (port/tools/banner3d --slot).
 *
 * Step 1, the hardware probe (DKR_EXBANNER, default on; its Test run row went 2026-12-22): writes a test picture
 * (exbanner_tex.h) or removes it, so a look at the HOME menu shows whether HOME swaps the texture and which way up it
 * lands. Only the .cia has the banner and the extdata (dkr.rsf UseExtSaveData); a .3dsx says so.
 * Every result goes to log.txt. A test picture left there is taken away at the next start (exbanner_3ds_clear_test).
 */
#include <3ds.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "exbanner_3ds.h"
#include "exbanner_tex.h"
#include "plat/plat.h"

#define EXBANNER_PATH "/ExBanner/COMMON.bin"

static char sStatus[48];

const char *exbanner_3ds_status(void) {
    return sStatus;
}

static int available(void) {
    return plat_switch("DKR_EXBANNER", 1) && !envIsHomebrew();
}

/* The title's extdata id: its unique id (dkr.rsf ExtSaveDataId), from the program id. */
static FS_ExtSaveDataInfo extdata_info(void) {
    FS_ExtSaveDataInfo info;
    u64 programId = 0;
    memset(&info, 0, sizeof(info));
    APT_GetProgramID(&programId);
    info.mediaType = MEDIATYPE_SD;
    info.saveId = (programId >> 8) & 0xFFFFFull;
    return info;
}

/* Our own SMDH from the .cia's ExeFS (the icon HOME's data management shows for the extdata). */
static u32 own_smdh(u8 *smdh, u32 size) {
    static const u32 sFile[5] = { 0, 0, 2, 0x6E6F6369 /* "icon" */, 0 };
    u64 programId = 0;
    u32 arch[4], read = 0;
    Handle h;
    APT_GetProgramID(&programId);
    arch[0] = (u32) programId, arch[1] = (u32) (programId >> 32), arch[2] = MEDIATYPE_SD, arch[3] = 0;
    if (R_FAILED(FSUSER_OpenFileDirectly(&h, ARCHIVE_SAVEDATA_AND_CONTENT, (FS_Path){ PATH_BINARY, 0x10, arch },
                                         (FS_Path){ PATH_BINARY, 0x14, sFile }, FS_OPEN_READ, 0))) {
        return 0;
    }
    if (R_FAILED(FSFILE_Read(h, &read, 0, smdh, size))) {
        read = 0;
    }
    FSFILE_Close(h);
    return read == size ? size : 0;
}

/* Opens the title's extdata, making it the first time. */
static Result open_extdata(FS_Archive *arch) {
    FS_ExtSaveDataInfo info = extdata_info();
    u32 path[3] = { MEDIATYPE_SD, (u32) info.saveId, 0 };
    Result r = FSUSER_OpenArchive(arch, ARCHIVE_EXTDATA, (FS_Path){ PATH_BINARY, sizeof(path), path });
    if (R_FAILED(r)) {
        u8 *smdh = malloc(0x36C0);
        u32 smdhSize = smdh != NULL ? own_smdh(smdh, 0x36C0) : 0;
        Result c = FSUSER_CreateExtSaveData(info, 8, 8, (u64) -1, smdhSize, smdh);
        plat_log("exbanner: extdata %05lX open 0x%08lX, created 0x%08lX (icon %lu bytes)", (unsigned long) info.saveId,
                 (unsigned long) r, (unsigned long) c, (unsigned long) smdhSize);
        free(smdh);
        r = R_SUCCEEDED(c) ? FSUSER_OpenArchive(arch, ARCHIVE_EXTDATA, (FS_Path){ PATH_BINARY, sizeof(path), path }) : c;
    }
    return r;
}

int exbanner_3ds_present(void) {
    FS_Archive arch;
    Handle f;
    int present = 0;
    if (!available()) {
        return 0;
    }
    {
        FS_ExtSaveDataInfo info = extdata_info();
        u32 path[3] = { MEDIATYPE_SD, (u32) info.saveId, 0 };
        if (R_FAILED(FSUSER_OpenArchive(&arch, ARCHIVE_EXTDATA, (FS_Path){ PATH_BINARY, sizeof(path), path }))) {
            return 0; /* no extdata yet: nothing written */
        }
    }
    if (R_SUCCEEDED(FSUSER_OpenFile(&f, arch, fsMakePath(PATH_ASCII, EXBANNER_PATH), FS_OPEN_READ, 0))) {
        present = 1;
        FSFILE_Close(f);
    }
    FSUSER_CloseArchive(arch);
    return present;
}

/* Writes a picture (RGBA 8 bit, EXBANNER_W x EXBANNER_H, top row first) as the extended banner. */
int exbanner_3ds_write(const unsigned char *rgba) {
    FS_Archive arch;
    Handle f;
    Result r;
    u32 written = 0;
    u8 *file;
    if (!available()) {
        snprintf(sStatus, sizeof(sStatus), "%s", envIsHomebrew() ? "Only in the installed .cia" : "Switched off");
        return 0;
    }
    file = malloc(EXBANNER_FILE_BYTES);
    if (file == NULL) {
        snprintf(sStatus, sizeof(sStatus), "Out of memory");
        return 0;
    }
    exbanner_header(file);
    exbanner_tile(rgba, file + EXBANNER_HEADER);
    r = open_extdata(&arch);
    if (R_SUCCEEDED(r)) {
        FSUSER_CreateDirectory(arch, fsMakePath(PATH_ASCII, "/ExBanner"), 0); /* (already there: an error, ignored) */
        FSUSER_DeleteFile(arch, fsMakePath(PATH_ASCII, EXBANNER_PATH));       /* extdata files can't change size */
        r = FSUSER_CreateFile(arch, fsMakePath(PATH_ASCII, EXBANNER_PATH), 0, EXBANNER_FILE_BYTES);
        if (R_SUCCEEDED(r)) {
            r = FSUSER_OpenFile(&f, arch, fsMakePath(PATH_ASCII, EXBANNER_PATH), FS_OPEN_WRITE, 0);
        }
        if (R_SUCCEEDED(r)) {
            r = FSFILE_Write(f, &written, 0, file, EXBANNER_FILE_BYTES, FS_WRITE_FLUSH);
            FSFILE_Close(f);
        }
        FSUSER_CloseArchive(arch);
    }
    free(file);
    plat_log("exbanner: write %s 0x%08lX (%lu of %d bytes)", EXBANNER_PATH, (unsigned long) r, (unsigned long) written,
             EXBANNER_FILE_BYTES);
    if (R_SUCCEEDED(r) && written == EXBANNER_FILE_BYTES) {
        snprintf(sStatus, sizeof(sStatus), "Written: press HOME to look");
        return 1;
    }
    snprintf(sStatus, sizeof(sStatus), "Failed (0x%08lX), see log.txt", (unsigned long) r);
    return 0;
}

int exbanner_3ds_write_test(void) {
    unsigned char *rgba = malloc(EXBANNER_W * EXBANNER_H * 4);
    int ok;
    if (rgba == NULL) {
        snprintf(sStatus, sizeof(sStatus), "Out of memory");
        return 0;
    }
    exbanner_test_picture(rgba);
    ok = exbanner_3ds_write(rgba);
    free(rgba);
    return ok;
}

int exbanner_3ds_remove(void) {
    FS_Archive arch;
    FS_ExtSaveDataInfo info = extdata_info();
    u32 path[3] = { MEDIATYPE_SD, (u32) info.saveId, 0 };
    Result r;
    if (!available()) {
        return 0;
    }
    r = FSUSER_OpenArchive(&arch, ARCHIVE_EXTDATA, (FS_Path){ PATH_BINARY, sizeof(path), path });
    if (R_SUCCEEDED(r)) {
        r = FSUSER_DeleteFile(arch, fsMakePath(PATH_ASCII, EXBANNER_PATH));
        FSUSER_CloseArchive(arch);
    }
    plat_log("exbanner: remove 0x%08lX", (unsigned long) r);
    snprintf(sStatus, sizeof(sStatus), "%s", R_SUCCEEDED(r) ? "Removed: the logo banner is back" : "Nothing to remove");
    return R_SUCCEEDED(r);
}

/* At each start: the test picture has no button to remove it any more, so one left in the extdata goes. Nothing else
 * writes an extended banner yet; when banner B does, this call goes. */
void exbanner_3ds_clear_test(void) {
    if (exbanner_3ds_present()) {
        exbanner_3ds_remove();
    }
}
