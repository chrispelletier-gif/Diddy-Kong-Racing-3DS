/*
 * Peripheral interface emulation: the cartridge ROM is read from a file supplied by the user and every PI DMA
 * becomes a memcpy out of it.
 */
#include <ultra64.h>
#include "common.h"
#include "types.h"
#include "port.h"
#include "plat/plat.h"
#include "plat/heap_room.h"
#include "asset_enums.h"

static u8 *sRomData;
static s32 sRomOrder; /* The file's byte order: 0 .z64, 1 .v64 (16-bit swapped), 2 .n64 (32-bit swapped) */
static u32 sRomSize;
static u32 sAssetsLutStart;
static u32 sAssetsLutEnd;

/* P88 ROM trim state (see port_rom_read). */
#define ROM_PIECES 4
typedef struct {
    u32 start, end; // ROM offsets
    u8 *data;       // Byte start of the piece
} RomPiece;
static RomPiece sPieces[ROM_PIECES];
static s32 sPieceCount;
static u32 sDataEnd;      // After the last byte that is not padding
static s32 sTrimLevel;    // What was done: 0 none, 1 padding, 2 padding and wave data
static s32 sTrimLocking;  // Reads take the lock (DKR_ROM_TRIM on): set at the load, before any other thread reads
static s32 sTrimCheck;
static PlatSem *sRomLock;
static __thread s32 sRomHeld;
static char sRomPath[256];
/* Build 11: the ROM file kept open for the check and the dropped bytes, read in 16 KB pieces under its own lock
 * (DKR_ROM_FILE_KEEP, default 1; 0 = the old way, a file open per 512 bytes, which froze the Memory saver test on an
 * Old 3DS: after the trim each load's ~1 MB of ROM reads became ~2,000 SD card opens behind the test run's writes). */
static PlatSem *sFileLock;
static void *sRomFile;
static s32 sFileKeep;
#define ROM_FILE_CHUNK 16384
static u8 *sFileBuffer; // Taken with the lock (only with DKR_ROM_TRIM on), not in .bss
static u32 sSdReads, sSdBytes, sCheckWrong, sCheckBytes;
/* Build 11 #720 (DKR_ROM_FILE_WINDOW, default 4; 0 = one file read per ROM read, as build 11): with the check on,
 * every ROM read the game makes was read again from the SD card, one seek and read each however small. A load makes
 * thousands of small reads (tables, headers, a few bytes each), so EverFrost Peak's load took 13.7 s instead of 0.6 s
 * and the menu loads stalled 5-12 s. 16 KB-aligned windows of the file are now kept, and a read inside one
 * is copied from there: the next small read of the same area costs no card access. DKR_ROM_FILE_WINDOW is how many
 * windows are kept (default 4, 64 KB; the least recently used one is read over), as a load reads from a few areas in
 * turn (a host quick test: 1,111 card reads a load the old way, 337 with one window). The file never changes while
 * the game runs, so a window can't go stale; its start and length are what make it right. sFileReads counts the
 * card reads (the load line), so the next report shows how many a load made. */
/* DKR_ROM_CHECK_MEM (default 1; 0 = against the file, through the windows): the check needs no card reads at all.
 * At the trim, while the whole ROM is still in memory, each 4 KB block's hash is kept (12 KB for the 12 MB ROM). A
 * read is then compared with its blocks made again from the pieces (rom_copy, as the read was), and each block so
 * made is compared with its hash the first time it is used: what the game was served is checked against the ROM as
 * it was before the trim, byte for byte, with no SD card access. DKR_ROM_TRIM_CHECK=2 (one piece 16 bytes off)
 * still must report WRONG. */
#define ROM_BLOCK 4096
static u32 *sBlockHash;    // One per ROM_BLOCK of the untrimmed ROM, or NULL
static u8 *sBlockSeen;     // A bit per block: its copy matched its hash once
static u8 *sBlockBuffer;   // One block made from the pieces
static u32 sBlockCount, sBlocksHashed;

static u32 block_hash(const u8 *data, u32 size) {
    u32 hash = 2166136261u, i;
    for (i = 0; i < size; i++) {
        hash = (hash ^ data[i]) * 16777619u;
    }
    return hash;
}

#define ROM_WINDOWS_MAX 8
static s32 sFileWindow; // How many windows (DKR_ROM_FILE_WINDOW, 0 = none)
static u8 *sWinData;    // sFileWindow windows of ROM_FILE_CHUNK bytes, taken with the lock
static u32 sWinStart[ROM_WINDOWS_MAX], sWinLength[ROM_WINDOWS_MAX], sWinUsed[ROM_WINDOWS_MAX]; // Length 0: empty
static u32 sWinClock, sFileReads;


/* ROM offset of the asset lookup table for each version (see tools/dkr_assets_tool_extract.json). */
#if defined(VERSION_us_v77)
#define ASSETS_LUT_ROM_OFFSET 969568
#elif defined(VERSION_us_v80)
#define ASSETS_LUT_ROM_OFFSET 970976
#elif defined(VERSION_pal_v77)
#define ASSETS_LUT_ROM_OFFSET 969712
#elif defined(VERSION_pal_v80)
#define ASSETS_LUT_ROM_OFFSET 971120
#elif defined(VERSION_jpn_v79)
#define ASSETS_LUT_ROM_OFFSET 976336
#else
#error "Unknown game version"
#endif

/* Converts .v64 (byte swapped) and .n64 (little endian) dumps to the native .z64 byte order. */
static s32 normalise_rom_byte_order(u8 *rom, u32 size) {
    u32 i;
    u8 tmp;

    if (size < 0x1000) {
        return FALSE;
    }
    if (rom[0] == 0x80 && rom[1] == 0x37) {
        return TRUE; // .z64
    }
    if (rom[0] == 0x37 && rom[1] == 0x80) {
        for (i = 0; i + 1 < size; i += 2) {
            tmp = rom[i];
            rom[i] = rom[i + 1];
            rom[i + 1] = tmp;
        }
        return TRUE;
    }
    if (rom[0] == 0x40 && rom[1] == 0x12) {
        for (i = 0; i + 3 < size; i += 4) {
            tmp = rom[i];
            rom[i] = rom[i + 3];
            rom[i + 3] = tmp;
            tmp = rom[i + 1];
            rom[i + 1] = rom[i + 2];
            rom[i + 2] = tmp;
        }
        return TRUE;
    }
    return FALSE;
}

/* The releases of the game, told apart by the checksums in the ROM header (see src/hasm/header.s). */
static const struct {
    u32 crc1, crc2;
    const char *name;
} sReleases[] = {
    { 0x53D440E7, 0x7519B011, "US 1.0" },  { 0xE402430D, 0xD2FCFC9D, "US 1.1" },
    { 0xFD73F775, 0x9724755A, "PAL 1.0" }, { 0x596E145B, 0xF7D9879F, "PAL 1.1" },
    { 0x7435C9BB, 0x39763CF4, "Japanese" },
};

/* The release this build is for, as its index in sReleases and its country code and revision in the header. */
#if defined(VERSION_us_v77)
#define ROM_RELEASE 0
#define ROM_COUNTRY 'E'
#define ROM_REVISION 0
#elif defined(VERSION_us_v80)
#define ROM_RELEASE 1
#define ROM_COUNTRY 'E'
#define ROM_REVISION 1
#elif defined(VERSION_pal_v77)
#define ROM_RELEASE 2
#define ROM_COUNTRY 'P'
#define ROM_REVISION 0
#elif defined(VERSION_pal_v80)
#define ROM_RELEASE 3
#define ROM_COUNTRY 'P'
#define ROM_REVISION 1
#else
#define ROM_RELEASE 4
#define ROM_COUNTRY 'J'
#define ROM_REVISION 0
#endif

/* Why the last ROM that port_rom_load turned down was not used, for the message on screen. */
static char sRomProblem[320];

const char *port_rom_supported_release(void) {
    return sReleases[ROM_RELEASE].name;
}

const char *port_rom_problem(void) {
    return sRomProblem;
}

/* The release a header belongs to (an index in sReleases), or -1 if its checksums match none of them. */
static s32 find_release(const u8 *header) {
    u32 crc1 = port_read_be32(header + 0x10), crc2 = port_read_be32(header + 0x14);
    s32 i;
    for (i = 0; i < (s32) (sizeof(sReleases) / sizeof(sReleases[0])); i++) {
        if (sReleases[i].crc1 == crc1 && sReleases[i].crc2 == crc2) {
            return i;
        }
    }
    return -1;
}

/*
 * Checks the header first, so that other ROMs on the SD card are not read in full: the internal name, then which
 * release it is. A header whose checksums match no release (a ROM hack, a translation or a bad dump) is let through if
 * its country code and revision are right; the asset table check in port_rom_load then decides.
 */
static s32 check_header(const char *path) {
    static u8 header[0x1000];
    char name[21];
    s32 got = plat_load_file_start(path, header, sizeof(header));
    s32 release, i;

    if (got < 0) {
        return PORT_ROM_NOT_FOUND;
    }
    if (got != (s32) sizeof(header) || !normalise_rom_byte_order(header, sizeof(header))) {
        plat_snprintf(sRomProblem, sizeof(sRomProblem), "%s is not an N64 ROM.", path);
        return PORT_ROM_NOT_N64;
    }
    if (bcmp(header + 0x20, "Diddy Kong Racing", 17) != 0) {
        for (i = 0; i < 20; i++) {
            u8 c = header[0x20 + i];
            name[i] = (c >= 0x20 && c < 0x7F) ? c : ' ';
        }
        for (name[20] = '\0'; i > 0 && name[i - 1] == ' '; i--) {
            name[i - 1] = '\0';
        }
        plat_snprintf(sRomProblem, sizeof(sRomProblem), "%s is %s%s%s, not Diddy Kong Racing.", path,
                      name[0] != '\0' ? "\"" : "another game", name, name[0] != '\0' ? "\"" : "");
        return PORT_ROM_NOT_DKR;
    }
    release = find_release(header);
    if (release >= 0 && release != ROM_RELEASE) {
        plat_snprintf(sRomProblem, sizeof(sRomProblem), "%s is the %s release.", path, sReleases[release].name);
        return PORT_ROM_WRONG_VERSION;
    }
    if (release < 0 && (header[0x3E] != ROM_COUNTRY || (header[0x3F] & 0xF) != ROM_REVISION)) {
        plat_snprintf(sRomProblem, sizeof(sRomProblem), "%s is a release of the game this build can't use%s.", path,
                      header[0x3E] == 'E' ? " (US)" : header[0x3E] == 'P' ? " (PAL)" : header[0x3E] == 'J' ? " (JP)" : "");
        return PORT_ROM_WRONG_VERSION;
    }
    if (release < 0) {
        port_log("%s: header checksums %08X %08X match no release (modified ROM?)", path,
                 (unsigned) port_read_be32(header + 0x10), (unsigned) port_read_be32(header + 0x14));
    }
    return PORT_ROM_OK;
}

s32 port_rom_load(const char *path) {
    unsigned int size;
    u32 count, lutStart, lutEnd;
    u8 *data;
    s32 headerResult = check_header(path);

    if (headerResult != PORT_ROM_OK) {
        return headerResult;
    }
    data = plat_load_file(path, &size);
    if (data == NULL) {
        plat_snprintf(sRomProblem, sizeof(sRomProblem), "%s could not be read (not enough memory?).", path);
        return PORT_ROM_DAMAGED;
    }
    sRomOrder = data[0] == 0x37 ? 1 : data[0] == 0x40 ? 2 : 0; // (before it is put in .z64 order)
    if (!normalise_rom_byte_order(data, size)) {
        plat_free(data);
        plat_snprintf(sRomProblem, sizeof(sRomProblem), "%s is not an N64 ROM.", path);
        return PORT_ROM_NOT_N64;
    }
    // The table starts with the number of sections and is followed by (count + 1) offsets. If it isn't where this
    // release keeps it, or doesn't fit in the file, the ROM was changed or cut short.
    lutStart = ASSETS_LUT_ROM_OFFSET;
    count = (lutStart + 4 <= size) ? port_read_be32(data + lutStart) : 0;
    lutEnd = lutStart + (count + 2) * 4;
    if (count < 40 || count > 64 || lutEnd > size || port_read_be32(data + lutEnd - 4) > size - lutEnd) {
        plat_free(data);
        plat_snprintf(sRomProblem, sizeof(sRomProblem),
                      "%s is Diddy Kong Racing, but looks modified or damaged (%u KB).", path, size / 1024);
        return PORT_ROM_DAMAGED;
    }
    sRomData = data;
    plat_heap_name(data, "ROM");
    sRomSize = size;
    sAssetsLutStart = lutStart;
    sAssetsLutEnd = lutEnd;
    // P88 (DKR_ROM_TRIM): where the data ends, the file for dropped bytes, and the lock from now on.
    for (sDataEnd = size; sDataEnd > 0 && data[sDataEnd - 1] == 0xFF; sDataEnd--) {
    }
    plat_snprintf(sRomPath, sizeof(sRomPath), "%s", path);
    // DKR_O3DS_HEAP_ROOM 2 (plat/heap_room.h) makes trim 2 the Old 3DS default.
    if (plat_switch("DKR_ROM_TRIM", heap_room_rom_trim(plat_old_3ds(), plat_switch("DKR_O3DS_HEAP_ROOM", 1))) > 0) {
        sTrimLocking = TRUE;
        sTrimCheck = plat_switch("DKR_ROM_TRIM_CHECK", 0);
        sRomLock = plat_sem_create(1);
        sFileKeep = plat_switch("DKR_ROM_FILE_KEEP", 1) != 0;
        sFileWindow = sFileKeep ? plat_switch("DKR_ROM_FILE_WINDOW", 4) : 0;
        sFileWindow = sFileWindow < 0 ? 0 : sFileWindow > ROM_WINDOWS_MAX ? ROM_WINDOWS_MAX : sFileWindow;
        if (sFileKeep) {
            sFileBuffer = (u8 *) plat_malloc(ROM_FILE_CHUNK + 8);
            sFileKeep = sFileBuffer != NULL;
            sFileWindow = sFileKeep ? sFileWindow : 0; // (The windows are taken at their first use)
            sFileLock = sFileKeep ? plat_sem_create(1) : NULL;
        }
    }
    return PORT_ROM_OK;
}

const u8 *port_rom_data(void) {
    return sRomData;
}

u32 port_rom_size(void) {
    return sRomSize;
}

u32 port_assets_lut_start(void) {
    return sAssetsLutStart;
}

u32 port_assets_lut_end(void) {
    return sAssetsLutEnd;
}

/*
 * P88 ROM trim (DKR_ROM_TRIM, default 0; 1 drops the padding after the last data byte, 2 also the two sample banks'
 * wave data once the DSP voices have decoded every sample, port_voices_all_decoded). The ROM's copy is the C heap's
 * biggest block (12 MB of the Old 3DS's 23.5 MB). Of it, 1.24 MB is 0xFF padding nothing reads, and 3.6 MB is wave
 * data that only the start-up decode (voices.c) reads. The kept parts are "pieces": the first stays where it is (the
 * block is shrunk in place), the others are copied out. A read of the padding gives 0xFF, as the file has; a read of a
 * dropped bank comes from the SD card (counted: none are expected). From the trim on, every read and pointer use
 * holds the ROM lock (port_rom_lock), so no reader sees a piece move. DKR_ROM_TRIM_CHECK=1 reads every byte served
 * after the trim from the SD card as well and counts differences; =2 is its K6 break (one piece mapped 16 bytes off).
 */
void port_rom_lock(void) {
    if (sTrimLocking && sRomHeld++ == 0) {
        plat_sem_wait(sRomLock);
    }
}

void port_rom_unlock(void) {
    if (sTrimLocking && --sRomHeld == 0) {
        plat_sem_post(sRomLock);
    }
}

/* Swaps one aligned span of file bytes into the .z64 order the copy has. */
static void rom_order(u8 *buffer, u32 span) {
    u32 i;
    u8 t;
    for (i = 0; sRomOrder != 0 && i < span; i += 4) {
        if (sRomOrder == 1) {
            t = buffer[i], buffer[i] = buffer[i + 1], buffer[i + 1] = t;
            t = buffer[i + 2], buffer[i + 2] = buffer[i + 3], buffer[i + 3] = t;
        } else {
            t = buffer[i], buffer[i] = buffer[i + 3], buffer[i + 3] = t;
            t = buffer[i + 1], buffer[i + 1] = buffer[i + 2], buffer[i + 2] = t;
        }
    }
}

/* DKR_ROM_FILE_WINDOW: n bytes of the file at romOffset (in the .z64 order) from the window, which is moved to the
   16 KB-aligned span holding romOffset first if needed; n stops at the window's end. Hold sFileLock. Returns n, or 0
   if the file couldn't be read there. */
/* The windows, at their first use (none taken when nothing is read from the file). Hold sFileLock. */
static void window_alloc(void) {
    if (sFileWindow > 0 && sWinData == NULL) {
        sWinData = (u8 *) plat_malloc((u32) sFileWindow * ROM_FILE_CHUNK);
        if (sWinData == NULL) {
            sFileWindow = 0; // No room: one read per ROM read, as build 11
        }
    }
}

static u32 window_take(u32 romOffset, const u8 **bytes, u32 size) {
    u32 start = romOffset & ~(u32) (ROM_FILE_CHUNK - 1), n;
    s32 i, w = -1;
    u8 *data;

    for (i = 0; i < sFileWindow; i++) {
#ifdef ROM_WINDOW_BREAK
        if (sWinLength[i] != 0) // Rule K6: any full window taken, wherever it is (reads from the wrong place)
#else
        if (sWinLength[i] != 0 && sWinStart[i] == start)
#endif
        {
            w = i;
            break;
        }
    }
    if (w < 0) {
        int got;
        for (w = 0, i = 1; i < sFileWindow; i++) { // The least recently used one (an empty one was never used: 0)
            if (sWinUsed[i] < sWinUsed[w]) {
                w = i;
            }
        }
        sWinLength[w] = 0;
        data = sWinData + (u32) w * ROM_FILE_CHUNK;
        got = plat_file_read_at(sRomFile, start, data, ROM_FILE_CHUNK);
        sFileReads++;
        if (got <= 0) {
            return 0;
        }
        sWinStart[w] = start;
        sWinLength[w] = (u32) got & ~3U;
        rom_order(data, sWinLength[w]);
    }
    sWinUsed[w] = ++sWinClock;
    if (romOffset - sWinStart[w] >= sWinLength[w]) {
        return 0;
    }
    n = sWinLength[w] - (romOffset - sWinStart[w]);
    *bytes = sWinData + (u32) w * ROM_FILE_CHUNK + (romOffset - sWinStart[w]);
    return n < size ? n : size;
}

/* DKR_ROM_FILE_KEEP: the same, through the kept file and 16 KB pieces. */
static void rom_read_kept(u32 romOffset, u8 *dst, u32 size) {
    plat_sem_wait(sFileLock);
    if (sRomFile == NULL) {
        sRomFile = plat_file_open_read(sRomPath);
    }
    window_alloc();
    while (sFileWindow && size > 0) {
        const u8 *bytes;
        u32 n = window_take(romOffset, &bytes, size);
        if (n == 0) {
            bzero(dst, size); // Past the file's end, as the old way's failed read
            break;
        }
        bcopy(bytes, dst, n);
        romOffset += n;
        dst += n;
        size -= n;
    }
    while (!sFileWindow && size > 0) {
        u32 from = romOffset & ~3U, skip = romOffset - from;
        u32 n = size < ROM_FILE_CHUNK - skip ? size : ROM_FILE_CHUNK - skip;
        u32 span = (skip + n + 3) & ~3U;
        if (plat_file_read_at(sRomFile, from, sFileBuffer, span) != (int) span) {
            bzero(sFileBuffer, span);
        }
        sFileReads++;
        rom_order(sFileBuffer, span);
        bcopy(sFileBuffer + skip, dst, n);
        romOffset += n;
        dst += n;
        size -= n;
    }
    plat_sem_post(sFileLock);
}

/* Reads bytes of the ROM from its file, in the .z64 order the copy has. */
static void rom_read_file(u32 romOffset, u8 *dst, u32 size) {
    u8 buffer[520];
    if (sFileKeep) {
        rom_read_kept(romOffset, dst, size);
        return;
    }
    while (size > 0) {
        u32 from = romOffset & ~3U, skip = romOffset - from, n = size < 512 - skip ? size : 512 - skip;
        u32 span = (skip + n + 3) & ~3U, i;
        u8 t;
        if (plat_load_file_part(sRomPath, from, buffer, span) != (int) span) {
            bzero(buffer, span);
        }
        for (i = 0; sRomOrder != 0 && i < span; i += 4) {
            if (sRomOrder == 1) {
                t = buffer[i], buffer[i] = buffer[i + 1], buffer[i + 1] = t;
                t = buffer[i + 2], buffer[i + 2] = buffer[i + 3], buffer[i + 3] = t;
            } else {
                t = buffer[i], buffer[i] = buffer[i + 3], buffer[i + 3] = t;
                t = buffer[i + 1], buffer[i + 1] = buffer[i + 2], buffer[i + 2] = t;
            }
        }
        bcopy(buffer + skip, dst, n);
        romOffset += n;
        dst += n;
        size -= n;
    }
}

/* Copies [romOffset, romOffset + size) out of the pieces; the gaps from the padding (0xFF) or the file. */
static void rom_copy(u32 romOffset, u8 *dst, u32 size) {
    while (size > 0) {
        s32 i;
        u32 take = size, next = sRomSize;
        for (i = 0; i < sPieceCount; i++) {
            const RomPiece *p = &sPieces[i];
            if (romOffset >= p->start && romOffset < p->end) {
                take = p->end - romOffset < size ? p->end - romOffset : size;
                bcopy(p->data + (romOffset - p->start), dst, take);
                break;
            }
            if (p->start > romOffset && p->start < next) {
                next = p->start;
            }
        }
        if (i == sPieceCount) { // In a gap, up to the next piece
            take = next - romOffset < size ? next - romOffset : size;
            if (romOffset >= sDataEnd) {
                u32 k;
                for (k = 0; k < take; k++) {
                    dst[k] = 0xFF;
                }
            } else {
                rom_read_file(romOffset, dst, take);
                sSdReads++;
                sSdBytes += take;
            }
        }
        romOffset += take;
        dst += take;
        size -= take;
    }
}

/* DKR_ROM_TRIM_CHECK: the same bytes from the file, the slow way. */
static void rom_check(u32 romOffset, const u8 *got, u32 size) {
    u8 buffer[512];
    while (sBlockHash != NULL && size > 0) { // DKR_ROM_CHECK_MEM
        u32 block = romOffset / ROM_BLOCK, start = block * ROM_BLOCK, span, skip = romOffset - start, n, i;
        if (block >= sBlockCount) {
            break; // (Past the ROM: served as zeroes, nothing to check)
        }
        span = sRomSize - start < ROM_BLOCK ? sRomSize - start : ROM_BLOCK;
        n = span - skip < size ? span - skip : size;
        port_rom_lock();
        rom_copy(start, sBlockBuffer, span);
        port_rom_unlock();
#ifndef ROM_CHECK_MEM_BREAK
        if (!(sBlockSeen[block >> 3] & (1 << (block & 7)))) {
            if (block_hash(sBlockBuffer, span) != sBlockHash[block]) {
                if (sCheckWrong++ == 0) {
                    plat_log("ROM trim check: WRONG block at ROM offset %lu (it doesn't match the ROM before the trim)",
                             (unsigned long) start);
                }
            } else {
                sBlockSeen[block >> 3] |= 1 << (block & 7);
                sBlocksHashed++;
            }
        }
#endif // (Rule K6: ROM_CHECK_MEM_BREAK skips the hash, so a piece mapped 16 bytes off goes unseen)
        for (i = 0; i < n; i++) {
            if (sBlockBuffer[skip + i] != got[i]) {
                if (sCheckWrong++ == 0) {
                    plat_log("ROM trim check: WRONG byte at ROM offset %lu (%02X, the block has %02X)",
                             (unsigned long) (romOffset + i), got[i], sBlockBuffer[skip + i]);
                }
                break;
            }
        }
        sCheckBytes += n;
        romOffset += n;
        got += n;
        size -= n;
    }
    if (sBlockHash != NULL) {
        return;
    }
    if (sFileKeep) { // 16 KB pieces of the kept file, compared where they land
        plat_sem_wait(sFileLock);
        if (sRomFile == NULL) {
            sRomFile = plat_file_open_read(sRomPath);
        }
        window_alloc();
        while (sFileWindow && size > 0) {
            const u8 *bytes;
            u32 n = window_take(romOffset, &bytes, size), i;
            if (n == 0) {
                if (sCheckWrong++ == 0) {
                    plat_log("ROM trim check: WRONG, the file can't be read at ROM offset %lu",
                             (unsigned long) romOffset);
                }
                break;
            }
            for (i = 0; i < n; i++) {
                if (bytes[i] != got[i]) {
                    if (sCheckWrong++ == 0) {
                        plat_log("ROM trim check: WRONG byte at ROM offset %lu (%02X, the file has %02X)",
                                 (unsigned long) (romOffset + i), got[i], bytes[i]);
                    }
                    break;
                }
            }
            sCheckBytes += n;
            romOffset += n;
            got += n;
            size -= n;
        }
        while (!sFileWindow && size > 0) {
            u32 from = romOffset & ~3U, skip = romOffset - from, i;
            u32 n = size < ROM_FILE_CHUNK - skip ? size : ROM_FILE_CHUNK - skip;
            u32 span = (skip + n + 3) & ~3U;
            if (plat_file_read_at(sRomFile, from, sFileBuffer, span) != (int) span) {
                bzero(sFileBuffer, span);
            }
            sFileReads++;
            rom_order(sFileBuffer, span);
            for (i = 0; i < n; i++) {
                if (sFileBuffer[skip + i] != got[i]) {
                    if (sCheckWrong++ == 0) {
                        plat_log("ROM trim check: WRONG byte at ROM offset %lu (%02X, the file has %02X)",
                                 (unsigned long) (romOffset + i), got[i], sFileBuffer[skip + i]);
                    }
                    break;
                }
            }
            sCheckBytes += n;
            romOffset += n;
            got += n;
            size -= n;
        }
        plat_sem_post(sFileLock);
        return;
    }
    while (size > 0) {
        u32 n = size < sizeof(buffer) ? size : sizeof(buffer), i;
        rom_read_file(romOffset, buffer, n);
        for (i = 0; i < n; i++) {
            if (buffer[i] != got[i]) {
                if (sCheckWrong++ == 0) { // Logged at once: a wrong read may crash the game before the load line
                    plat_log("ROM trim check: WRONG byte at ROM offset %lu (%02X, the file has %02X)",
                             (unsigned long) (romOffset + i), got[i], buffer[i]);
                }
                break;
            }
        }
        sCheckBytes += n;
        romOffset += n;
        got += n;
        size -= n;
    }
}

void port_rom_read(u32 romOffset, void *dst, u32 size) {
    // Cartridge addresses may come in as physical bus addresses.
    romOffset &= 0x0FFFFFFF;
    if (romOffset >= sRomSize) {
        bzero(dst, size);
        return;
    }
    // Compared without adding, which could wrap round for a huge size and skip the clamp.
    if (size > sRomSize - romOffset) {
        bzero((u8 *) dst + (sRomSize - romOffset), size - (sRomSize - romOffset));
        size = sRomSize - romOffset;
    }
    if (sTrimLevel == 0) {
        if (!sTrimLocking) {
            bcopy(sRomData + romOffset, dst, size);
            return;
        }
        port_rom_lock();
        if (sTrimLevel == 0) {
            bcopy(sRomData + romOffset, dst, size);
            port_rom_unlock();
            return;
        }
        port_rom_unlock();
    }
    port_rom_lock();
    rom_copy(romOffset, (u8 *) dst, size);
    port_rom_unlock();
    if (sTrimCheck) {
        rom_check(romOffset, (const u8 *) dst, size);
    }
}

/* A pointer to [romOffset, romOffset + size) when it is all in memory in one piece, else NULL. Hold port_rom_lock
 * while the pointer is used. */
const u8 *port_rom_ptr(u32 romOffset, u32 size) {
    s32 i;
    romOffset &= 0x0FFFFFFF;
    if (romOffset >= sRomSize || size > sRomSize - romOffset) {
        return NULL;
    }
    if (sTrimLevel == 0) {
        return sRomData + romOffset;
    }
    for (i = 0; i < sPieceCount; i++) {
        if (romOffset >= sPieces[i].start && romOffset + size <= sPieces[i].end) {
            return sPieces[i].data + (romOffset - sPieces[i].start);
        }
    }
    return NULL;
}

/* Copies [start, end) out into a piece of its own. */
static s32 piece_copy(u32 start, u32 end) {
    u8 *data;
    if (end <= start || sPieceCount >= ROM_PIECES) {
        return end <= start;
    }
    data = (u8 *) plat_malloc(end - start);
    if (data == NULL) {
        return FALSE;
    }
    bcopy(sRomData + start, data, end - start);
    sPieces[sPieceCount].start = start;
    sPieces[sPieceCount].end = end;
    sPieces[sPieceCount].data = data;
    sPieceCount++;
    return TRUE;
}

s32 port_voices_all_decoded(void);

/* The two sample banks' wave data (src/audio.c: the sequence bank's after ASSET_AUDIO_0, the sound bank's after
 * ASSET_AUDIO_2), as ROM offsets, from the audio table. FALSE if the table doesn't look as expected. */
static s32 wave_spans(u32 *musicStart, u32 *musicEnd, u32 *sfxStart, u32 *sfxEnd) {
    u32 lut = sAssetsLutStart, base = sAssetsLutEnd, audio, table, a[4];
    s32 i;
    audio = base + port_read_be32(sRomData + lut + 4 + ASSET_AUDIO * 4);
    table = base + port_read_be32(sRomData + lut + 4 + ASSET_AUDIO_TABLE * 4);
    for (i = 0; i < 4; i++) {
        a[i] = port_read_be32(sRomData + table + i * 4);
    }
    if (!(a[0] < a[1] && a[1] < a[2] && a[2] < a[3]) || audio + a[3] > sDataEnd) {
        return FALSE;
    }
    *musicStart = audio + a[0];
    *musicEnd = audio + a[1];
    *sfxStart = audio + a[2];
    *sfxEnd = audio + a[3];
    return TRUE;
}

/* Called at each level load's end (port_loadtime.c), on the game thread. Does the trim once, when it can. */
void port_rom_trim(void) {
    static s32 sDone;
    s32 level, force;
    u32 keep, ms, me, ss, se;
    if (sDone || !sTrimLocking) {
        return;
    }
    level = plat_switch("DKR_ROM_TRIM", heap_room_rom_trim(plat_old_3ds(), plat_switch("DKR_O3DS_HEAP_ROOM", 1)));
    force = plat_switch("DKR_ROM_TRIM_FORCE", 0); // Host tests: wave data dropped without the DSP voices
    if (level >= 2 && !port_voices_all_decoded() && !force) {
        return; // Not yet (or never: the CPU mixer reads the samples while it plays), try at the next load
    }
    sDone = TRUE;
    port_rom_lock();
    if (sTrimCheck && plat_switch("DKR_ROM_CHECK_MEM", 1) != 0) {
        // DKR_ROM_CHECK_MEM: each block's hash while the whole ROM is still here (freed only if the check is off)
        u32 b;
        sBlockCount = (sRomSize + ROM_BLOCK - 1) / ROM_BLOCK;
        sBlockHash = (u32 *) plat_malloc(sBlockCount * sizeof(u32));
        sBlockSeen = (u8 *) plat_malloc((sBlockCount + 7) / 8);
        sBlockBuffer = (u8 *) plat_malloc(ROM_BLOCK);
        if (sBlockHash != NULL && sBlockSeen != NULL && sBlockBuffer != NULL) {
            bzero(sBlockSeen, (sBlockCount + 7) / 8);
            for (b = 0; b < sBlockCount; b++) {
                u32 start = b * ROM_BLOCK;
                u32 span = sRomSize - start < ROM_BLOCK ? sRomSize - start : ROM_BLOCK;
                sBlockHash[b] = block_hash(sRomData + start, span);
            }
        } else {
            plat_free(sBlockHash);
            plat_free(sBlockSeen);
            plat_free(sBlockBuffer);
            sBlockHash = NULL; // No room: checked against the file
        }
    }
    sPieceCount = 0;
    keep = (sDataEnd + 15) & ~15U;
    if (level >= 2 && wave_spans(&ms, &me, &ss, &se)) {
        // Pieces: [0, music wave data) stays, [music end, sound start) and [sound end, data end) are copied out.
        if (piece_copy(me, ss) && piece_copy(se, sDataEnd)) {
            keep = ms;
            sTrimLevel = 2;
        } else {
            while (sPieceCount > 0) {
                plat_free(sPieces[--sPieceCount].data);
            }
        }
    }
    if (sTrimLevel == 0) {
        sTrimLevel = 1;
    }
    if (keep < sRomSize) {
        u8 *same = (u8 *) plat_realloc(sRomData, keep); // Shrinks in place: the kept start doesn't move
        if (same != sRomData && same != NULL) {
            sRomData = same; // (newlib and glibc shrink in place; kept for safety)
        }
    }
    // The first piece (any other is copied); with DKR_ROM_TRIM_CHECK=2 the last one is mapped 16 bytes off (K6).
    {
        s32 k;
        for (k = sPieceCount; k > 0; k--) {
            sPieces[k] = sPieces[k - 1];
        }
    }
    sPieces[0].start = 0;
    sPieces[0].end = keep < sRomSize ? keep : sRomSize;
    sPieces[0].data = sRomData;
    sPieceCount++;
    if (sTrimCheck == 2 && sPieceCount > 1) {
        sPieces[sPieceCount - 1].start += 16;
        sPieces[sPieceCount - 1].end += 16;
    }
    port_rom_unlock();
    plat_log("ROM trim (DKR_ROM_TRIM %d): %u KB of the ROM's %u KB kept in %d pieces (padding from %u%s)", (int) level,
             (unsigned) ((sPieces[0].end + (sPieceCount > 1 ? sPieces[1].end - sPieces[1].start : 0) +
                          (sPieceCount > 2 ? sPieces[2].end - sPieces[2].start : 0)) / 1024),
             (unsigned) (sRomSize / 1024), (int) sPieceCount, (unsigned) sDataEnd,
             sTrimLevel == 2 ? ", wave data from the SD card if read" : "");
}

/* For the load line and the heap census. */
void port_rom_trim_stats(u32 *keptBytes, u32 *sdReads, u32 *sdBytes, u32 *checkWrong, u32 *checkBytes,
                         u32 *fileReads) {
    s32 i;
    u32 kept = 0;
    for (i = 0; i < sPieceCount; i++) {
        kept += sPieces[i].end - sPieces[i].start;
    }
    *keptBytes = sPieceCount > 0 ? kept : sRomSize;
    *sdReads = sSdReads;
    *sdBytes = sSdBytes;
    *checkWrong = sCheckWrong;
    *checkBytes = sCheckBytes;
    *fileReads = sFileReads;
}

/* How much of the ROM's start is in memory in one piece. */
u32 port_rom_prefix(void) {
    return sTrimLevel != 0 ? sPieces[0].end : sRomSize;
}

s32 port_rom_trim_level(void) {
    return sTrimLevel;
}

/* Native ROM reads (DKR_NATIVE_ROM_READS): asset_loading.c copies straight from the ROM image. */
int port_native_rom_reads_on(void) {
    static s32 sOn = -1;
    if (sOn < 0) {
        sOn = plat_switch("DKR_NATIVE_ROM_READS", 1) != 0;
    }
    return sOn;
}

/******************************** libultra API ********************************/

OSPiHandle *__osPiTable = NULL;
static OSPiHandle sCartHandle;

void osCreatePiManager(OSPri pri, OSMesgQueue *cmdQ, OSMesg *cmdBuf, s32 cmdMsgCnt) {
    (void) pri;
    (void) cmdQ;
    (void) cmdBuf;
    (void) cmdMsgCnt;
}

s32 osPiStartDma(OSIoMesg *mb, s32 priority, s32 direction, u32 devAddr, void *vAddr, u32 nbytes,
                 OSMesgQueue *mq) {
    (void) priority;
    if (direction == OS_READ) {
        port_rom_read(devAddr, vAddr, nbytes);
    }
    mb->hdr.retQueue = mq;
    mb->dramAddr = vAddr;
    mb->devAddr = devAddr;
    mb->size = nbytes;
    port_post_mesg(mq, mb);
    port_lockstep_dma(nbytes);
    return 0;
}

s32 osEPiStartDma(OSPiHandle *pihandle, OSIoMesg *mb, s32 direction) {
    (void) pihandle;
    return osPiStartDma(mb, mb->hdr.pri, direction, mb->devAddr, mb->dramAddr, mb->size, mb->hdr.retQueue);
}

s32 osPiRawStartDma(s32 direction, u32 devAddr, void *dramAddr, u32 size) {
    if (direction == OS_READ) {
        port_rom_read(devAddr, dramAddr, size);
    }
    return 0;
}

s32 osPiReadIo(u32 devAddr, u32 *data) {
    u8 word[4];
    port_rom_read(devAddr, word, 4); // P88: through the pieces once trimmed
    *data = port_read_be32(word);
    return 0;
}

OSPiHandle *osCartRomInit(void) {
    sCartHandle.type = DEVICE_TYPE_CART;
    sCartHandle.baseAddress = PHYS_TO_K1(PI_DOM1_ADDR2);
    return &sCartHandle;
}

u32 osPiGetStatus(void) {
    return 0;
}
