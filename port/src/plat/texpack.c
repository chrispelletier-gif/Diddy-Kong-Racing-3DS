/* Texture packs from the SD card (texpack.h). Cold code: it runs when textures are decoded, mostly in level loads. */
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "plat.h"
#include "settings.h"
#include "texpack.h"

#define STB_IMAGE_IMPLEMENTATION
#define STB_IMAGE_STATIC
#define STBI_ONLY_PNG
#define STBI_ONLY_JPEG
#define STBI_NO_STDIO
#define STBI_NO_LINEAR
#define STBI_NO_HDR
#define STBI_MAX_DIMENSIONS 2048
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wall"
#pragma GCC diagnostic ignored "-Wextra"
#pragma GCC diagnostic ignored "-Wunused-but-set-variable"
#include "third_party/stb_image.h"
#pragma GCC diagnostic pop

typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int u32;

/******************************** Rice checksums ********************************/

static inline u32 be32(const u8 *p) {
    return ((u32) p[0] << 24) | ((u32) p[1] << 16) | ((u32) p[2] << 8) | p[3];
}

/*
 * As GLideN64's TxUtil::RiceCRC32 (Rice Video's, in C): emulators keep N64 memory as host words, so the words they
 * read are the N64's big-endian ones. A row narrower than a word reads none and only adds its row number.
 */
unsigned int texpack_rice_crc(const unsigned char *src, int width, int height, int siz, int rowStride) {
    int bytesPerWidth = ((width << siz) + 1) >> 1, y, pos;
    u32 crc = 0, wordHash = 0;
    for (y = height - 1; y >= 0; y--) {
        for (pos = bytesPerWidth - 4; pos >= 0; pos -= 4) {
            wordHash = (u32) pos ^ be32(src + pos);
            crc = ((crc << 4) | (crc >> 28)) + wordHash;
        }
        crc += (u32) y ^ wordHash;
        src += rowStride;
    }
    return crc;
}

int texpack_ci_max(const unsigned char *src, int width, int height, int siz, int rowStride) {
    int bytesPerWidth = ((width << siz) + 1) >> 1, y, pos, k, max = 0;
    for (y = 0; y < height; y++) {
        for (pos = bytesPerWidth - 4; pos >= 0; pos -= 4) {
            for (k = 0; k < 4; k++) {
                int b = src[pos + k];
                if (siz == 0) {
                    if ((b >> 4) > max) {
                        max = b >> 4;
                    }
                    b &= 15;
                }
                if (b > max) {
                    max = b;
                }
            }
        }
        src += rowStride;
    }
    return max;
}

/******************************** The packs on the card ********************************/

static char sPacks[TEXPACK_MAX_PACKS][TEXPACK_NAME_MAX];
static int sPackCount = -1;
static volatile int sDirty = 1; // The setting changed, or the packs were listed again: texpack_frame looks
static volatile int sReindex;    // The menu picked a pack: its index is made again from its files

static void textures_dir(char *out, size_t size, const char *sub) {
    snprintf(out, size, "%s/%s", plat_data_dir(), sub);
}

static int cmp_names(const void *a, const void *b) {
    return strcmp((const char *) a, (const char *) b);
}

void texpack_rescan(void) {
    char dir[256], path[320];
    char names[TEXPACK_MAX_PACKS * 2][TEXPACK_NAME_MAX];
    int n, i, count = 0;
    struct stat st;
    textures_dir(dir, sizeof(dir), "textures");
    n = plat_list_dir(dir, names[0], TEXPACK_NAME_MAX, TEXPACK_MAX_PACKS * 2);
    qsort(names, n, TEXPACK_NAME_MAX, cmp_names);
    for (i = 0; i < n && count < TEXPACK_MAX_PACKS; i++) {
        snprintf(path, sizeof(path), "%s/%s", dir, names[i]);
        if (stat(path, &st) == 0 && S_ISDIR(st.st_mode)) {
            strcpy(sPacks[count++], names[i]);
        }
    }
    sPackCount = count;
    sDirty = 1;
}

int texpack_count(void) {
    if (sPackCount < 0) {
        texpack_rescan();
    }
    return sPackCount;
}

const char *texpack_name(int index) {
    return index >= 0 && index < texpack_count() ? sPacks[index] : "";
}

/* The setting's value for a pack: a hash of its name, never 0 (off). */
static int name_hash(const char *name) {
    u32 h = 2166136261u;
    for (; *name != '\0'; name++) {
        h = (h ^ (u8) *name) * 16777619u;
    }
    h &= 0x7FFFFFFF;
    return h != 0 ? (int) h : 1;
}

int texpack_setting(void) {
    int want = settings_get("texpack", 0), i;
    for (i = 0; want != 0 && i < texpack_count(); i++) {
        if (name_hash(sPacks[i]) == want) {
            return i;
        }
    }
    return -1;
}

void texpack_set_setting(int index) {
    settings_set("texpack", index >= 0 && index < texpack_count() ? name_hash(sPacks[index]) : 0);
    sReindex = 1;
    sDirty = 1;
}

/******************************** A pack's index ********************************/

enum { FILE_ALL, FILE_RGB, FILE_A, FILE_KINDS };

typedef struct Entry {
    u32 crc, palCrc;
    u8 fmt, siz, hasPal, cacheBinary;
    u32 file[FILE_KINDS]; // Offsets of the files' paths (from the pack's folder) in the pool; 0: none
    u32 cacheAt;          // Where its shrunk picture's texels start in the cache file; 0: not there
    u16 cacheW, cacheH, origW, origH;
} Entry;

#define INDEX_MAGIC 0x49544B44u /* "DKTI" */
#define INDEX_VERSION 2u
#define CACHE_MAGIC 0x43544B44u /* "DKTC" */
#define MAX_FILES 16384

typedef struct CacheRecord { // dkr3ds-cache-*.idx, one a picture; its texels in the .bin
    u32 magic, crc, palCrc;
    u8 fmt, siz, hasPal, binary;
    u16 w, h, origW, origH;
    u32 at;
} CacheRecord;

static int sOpen = -1; // The pack that is open (the renderer's thread only, as everything below)
static char sDir[256];
static Entry *sEntries;
static u32 sEntryCount, sEntryCap;
static char *sPool;
static u32 sPoolSize, sPoolCap;
static FILE *sCacheRead, *sCacheWrite, *sCacheIdx;
static u32 sCacheEnd;
static int sCacheUnflushed;
static int sMaxDim, sMaxScale, sUse16, sCheck;
static u32 sBudget;
static TexPackStats sStats;
/*
 * The budget is for the pictures in use at once. A level's are decoded before the last level's are freed (the renderer
 * keeps those until the load's end), so during a load some of what is charged is about to go: as much as the load
 * before freed (sExpectFree, less what this one has freed already) is not held against the new level's pictures. A
 * guess, put right a load later; the backend still refuses a picture when the GPU's memory itself runs short
 * (gfx_c3d.c, GfxTexture.hdFailed).
 */
static u32 sExpectFree, sFreedThisLoad;
/*
 * A whole level at 4x never fits a 3DS (about 440 textures, 19 MB), a partial pack does. So pictures come at the
 * largest size allowed until two thirds of the budget are used, at 2x from there on, and not at all past the budget;
 * and once a load has had to shrink or leave out pictures, later loads take every picture at half that size (sLoadScale).
 */
static int sLoadScale;
static u32 sLoadOver;
static unsigned long long sLoadNs;

static int cmp_entries(const void *pa, const void *pb) {
    const Entry *a = (const Entry *) pa, *b = (const Entry *) pb;
    if (a->crc != b->crc) {
        return a->crc < b->crc ? -1 : 1;
    }
    if (a->fmt != b->fmt) {
        return (int) a->fmt - (int) b->fmt;
    }
    if (a->siz != b->siz) {
        return (int) a->siz - (int) b->siz;
    }
    if (a->hasPal != b->hasPal) {
        return (int) a->hasPal - (int) b->hasPal;
    }
    return a->palCrc == b->palCrc ? 0 : a->palCrc < b->palCrc ? -1 : 1;
}

static int hex8(const char *s, u32 *out) {
    u32 v = 0;
    int i;
    for (i = 0; i < 8; i++) {
        char c = s[i];
        int d = (c >= '0' && c <= '9') ? c - '0' : (c >= 'a' && c <= 'f') ? c - 'a' + 10
                : (c >= 'A' && c <= 'F') ? c - 'A' + 10 : -1;
        if (d < 0) {
            return 0;
        }
        v = (v << 4) | (u32) d;
    }
    *out = v;
    return 1;
}

static int ends_with(const char *s, size_t length, const char *tail) {
    size_t n = strlen(tail), i;
    if (length < n) {
        return 0;
    }
    for (i = 0; i < n; i++) {
        char c = s[length - n + i];
        if (c >= 'A' && c <= 'Z') {
            c += 'a' - 'A';
        }
        if (c != tail[i]) {
            return 0;
        }
    }
    return 1;
}

/* A file's key and kind from its Rice name: ...#CRC#fmt#siz[#PALCRC]_kind.ext. Returns 0 for any other name. */
static int parse_name(const char *name, Entry *e, int *kind) {
    const char *p = strchr(name, '#'), *us;
    size_t length = strlen(name), stem;
    memset(e, 0, sizeof(*e));
    if (p == NULL || strlen(p) < 13 || !hex8(p + 1, &e->crc) || p[9] != '#' || p[10] < '0' || p[10] > '4' ||
        p[11] != '#' || p[12] < '0' || p[12] > '3') {
        return 0;
    }
    e->fmt = (u8) (p[10] - '0');
    e->siz = (u8) (p[12] - '0');
    p += 13;
    if (p[0] == '#' && strlen(p) >= 9 && hex8(p + 1, &e->palCrc)) {
        e->hasPal = 1;
        p += 9;
    }
    us = p;
    if (ends_with(name, length, ".png")) {
        stem = length - 4;
    } else if (ends_with(name, length, ".jpg")) {
        stem = length - 4;
    } else if (ends_with(name, length, ".jpeg")) {
        stem = length - 5;
    } else {
        return 0;
    }
    if (ends_with(name, stem, "_all") || ends_with(name, stem, "_cibyrgba") || ends_with(name, stem, "_allcibyrgba")) {
        *kind = FILE_ALL;
    } else if (ends_with(name, stem, "_rgb")) {
        *kind = FILE_RGB;
    } else if (ends_with(name, stem, "_a")) {
        *kind = FILE_A;
    } else {
        return 0;
    }
    return us[0] == '_';
}

static u32 pool_add(const char *path) {
    u32 n = (u32) strlen(path) + 1, at;
    if (sPoolSize + n > sPoolCap) {
        u32 cap = sPoolCap ? sPoolCap * 2 : 16384;
        char *pool = realloc(sPool, cap);
        if (pool == NULL) {
            return 0;
        }
        sPool = pool;
        sPoolCap = cap;
        if (sPoolSize == 0) {
            sPool[0] = '\0'; // Offset 0 means none
            sPoolSize = 1;
        }
    }
    at = sPoolSize;
    memcpy(sPool + at, path, n);
    sPoolSize += n;
    return at;
}

/* Lists a folder of the pack (sub: its path from the pack's own, "" at first) into the entries, folders in it too. */
static void scan_dir(const char *sub, int depth) {
    char path[512];
    DIR *d;
    struct dirent *de;
    snprintf(path, sizeof(path), "%s%s%s", sDir, sub[0] ? "/" : "", sub);
    d = opendir(path);
    if (d == NULL) {
        return;
    }
    while ((de = readdir(d)) != NULL && sEntryCount < MAX_FILES) {
        Entry e;
        int kind;
        char rel[384];
        if (de->d_name[0] == '.') {
            continue;
        }
        if (snprintf(rel, sizeof(rel), "%s%s%s", sub, sub[0] ? "/" : "", de->d_name) >= (int) sizeof(rel)) {
            continue;
        }
        if (!parse_name(de->d_name, &e, &kind)) {
            // Packs sort their files into folders (by level, by kind). Names with a dot are files of some other kind.
            if (depth < 4 && strchr(de->d_name, '.') == NULL && strchr(de->d_name, '#') == NULL) {
                scan_dir(rel, depth + 1);
            }
            continue;
        }
        if (sEntryCount == sEntryCap) {
            u32 cap = sEntryCap ? sEntryCap * 2 : 1024;
            Entry *list = realloc(sEntries, cap * sizeof(Entry));
            if (list == NULL) {
                break;
            }
            sEntries = list;
            sEntryCap = cap;
        }
        e.file[kind] = pool_add(rel);
        if (e.file[kind] != 0) {
            sEntries[sEntryCount++] = e;
        }
    }
    closedir(d);
}

static void index_free(void) {
    free(sEntries);
    free(sPool);
    sEntries = NULL;
    sPool = NULL;
    sEntryCount = sEntryCap = sPoolSize = sPoolCap = 0;
}

/* Makes the index from the pack's files: sorted by key, a key's files (an _rgb and its _a, or doubles) as one. */
static void index_build(void) {
    u32 i, n = 0;
    int k;
    index_free();
    scan_dir("", 0);
    if (sEntryCount > 1) {
        qsort(sEntries, sEntryCount, sizeof(Entry), cmp_entries);
    }
    for (i = 0; i < sEntryCount; i++) {
        if (n > 0 && cmp_entries(&sEntries[n - 1], &sEntries[i]) == 0) {
            for (k = 0; k < FILE_KINDS; k++) {
                if (sEntries[n - 1].file[k] == 0) {
                    sEntries[n - 1].file[k] = sEntries[i].file[k];
                }
            }
        } else {
            sEntries[n++] = sEntries[i];
        }
    }
    sEntryCount = n;
}

static void index_path(char *out, size_t size) {
    snprintf(out, size, "%s/dkr3ds-index.bin", sDir);
}

static void index_save(void) {
    char path[320];
    u32 head[4] = { INDEX_MAGIC, INDEX_VERSION, sEntryCount, sPoolSize };
    u32 size = sizeof(head) + sEntryCount * sizeof(Entry) + sPoolSize;
    u8 *data = malloc(size);
    if (data == NULL) {
        return;
    }
    memcpy(data, head, sizeof(head));
    memcpy(data + sizeof(head), sEntries, sEntryCount * sizeof(Entry));
    if (sPoolSize > 0) {
        memcpy(data + sizeof(head) + sEntryCount * sizeof(Entry), sPool, sPoolSize);
    }
    index_path(path, sizeof(path));
    plat_save_file(path, data, size);
    free(data);
}

static int index_load(void) {
    char path[320];
    unsigned int size = 0;
    u32 head[4];
    u8 *data;
    index_path(path, sizeof(path));
    data = plat_load_file(path, &size);
    if (data == NULL) {
        return 0;
    }
    if (size >= sizeof(head)) {
        memcpy(head, data, sizeof(head));
    }
    if (size < sizeof(head) || head[0] != INDEX_MAGIC || head[1] != INDEX_VERSION || head[2] > MAX_FILES ||
        size != sizeof(head) + head[2] * sizeof(Entry) + head[3] || (head[3] > 0 && data[size - 1] != '\0')) {
        free(data);
        return 0;
    }
    index_free();
    sEntries = malloc((head[2] ? head[2] : 1) * sizeof(Entry));
    sPool = malloc(head[3] ? head[3] : 1);
    if (sEntries == NULL || sPool == NULL) {
        index_free();
        free(data);
        return 0;
    }
    memcpy(sEntries, data + sizeof(head), head[2] * sizeof(Entry));
    memcpy(sPool, data + sizeof(head) + head[2] * sizeof(Entry), head[3]);
    sEntryCount = sEntryCap = head[2];
    sPoolSize = sPoolCap = head[3];
    free(data);
    return 1;
}

static Entry *index_find(const TexPackKey *key) {
    int lo = 0, hi = (int) sEntryCount - 1;
    Entry want, *noPal = NULL;
    memset(&want, 0, sizeof(want));
    want.crc = key->crc;
    want.fmt = key->fmt;
    want.siz = key->siz;
    // The first entry of this checksum, format and size: one without a palette checksum sorts first.
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (cmp_entries(&sEntries[mid], &want) < 0) {
            lo = mid + 1;
        } else {
            hi = mid - 1;
        }
    }
    for (; lo < (int) sEntryCount && sEntries[lo].crc == key->crc && sEntries[lo].fmt == key->fmt &&
           sEntries[lo].siz == key->siz;
         lo++) {
        Entry *e = &sEntries[lo];
        if (e->file[FILE_ALL] == 0 && e->file[FILE_RGB] == 0) {
            continue; // An _a by itself
        }
        if (!e->hasPal) {
            noPal = e; // Rice also takes a name without the palette's checksum for a colour-indexed texture
        } else if (key->hasPal && e->palCrc == key->palCrc) {
            return e;
        }
    }
    return noPal;
}

/******************************** The cache file ********************************/

static void cache_paths(char *bin, char *idx, size_t size) {
    snprintf(bin, size, "%s/dkr3ds-cache-s%dm%d.bin", sDir, sMaxScale, sMaxDim);
    snprintf(idx, size, "%s/dkr3ds-cache-s%dm%d.idx", sDir, sMaxScale, sMaxDim);
}

static void cache_close(void) {
    if (sCacheRead != NULL) {
        fclose(sCacheRead);
    }
    if (sCacheWrite != NULL) {
        fclose(sCacheWrite);
    }
    if (sCacheIdx != NULL) {
        fclose(sCacheIdx);
    }
    sCacheRead = sCacheWrite = sCacheIdx = NULL;
}

static Entry *index_find_exact(const CacheRecord *r) {
    Entry want, *e;
    memset(&want, 0, sizeof(want));
    want.crc = r->crc;
    want.palCrc = r->palCrc;
    want.fmt = r->fmt;
    want.siz = r->siz;
    want.hasPal = r->hasPal;
    e = sEntryCount ? bsearch(&want, sEntries, sEntryCount, sizeof(Entry), cmp_entries) : NULL;
    return e;
}

/* Opens the cache for the limits in force, noting in the index which pictures it holds. fresh: start it empty. */
static void cache_open(int fresh) {
    char bin[320], idx[320];
    unsigned int size = 0;
    CacheRecord *records;
    u32 i, n, end = 4;
    FILE *f;
    cache_paths(bin, idx, sizeof(bin));
    for (i = 0; i < sEntryCount; i++) {
        sEntries[i].cacheAt = 0;
    }
    records = fresh ? NULL : plat_load_file(idx, &size);
    n = records != NULL ? size / sizeof(CacheRecord) : 0;
    f = n > 0 ? fopen(bin, "rb") : NULL;
    if (f != NULL) {
        long length;
        fseek(f, 0, SEEK_END);
        length = ftell(f);
        fclose(f);
        for (i = 0; i < n; i++) {
            CacheRecord *r = &records[i];
            Entry *e;
            u32 bytes = (u32) r->w * r->h * 4;
            // A record whose texels the file doesn't hold (the power went mid-write) ends the list.
            if (r->magic != CACHE_MAGIC || r->at < end || bytes == 0 || (long) (r->at + bytes) > length) {
                break;
            }
            end = r->at + bytes;
            e = index_find_exact(r);
            if (e != NULL) {
                e->cacheAt = r->at;
                e->cacheW = r->w;
                e->cacheH = r->h;
                e->origW = r->origW;
                e->origH = r->origH;
                e->cacheBinary = r->binary;
            }
        }
        if (i < n) {
            plat_save_file(idx, records, i * sizeof(CacheRecord)); // Whole, usable records only
        }
        n = i;
        end = (u32) length; // New texels go to the file's end, past any a broken record left
    } else {
        n = 0;
    }
    if (n == 0) {
        // Empty, missing or not matching: both files start again (the .bin's first word keeps offset 0 unused).
        u32 magic = CACHE_MAGIC;
        plat_save_file(bin, &magic, 4);
        plat_save_file(idx, "", 0);
        end = 4;
    }
    free(records);
    sCacheEnd = end;
    sCacheRead = fopen(bin, "rb");
    sCacheWrite = fopen(bin, "ab");
    sCacheIdx = fopen(idx, "ab");
    sCacheUnflushed = 0;
    if (sCacheRead == NULL || sCacheWrite == NULL || sCacheIdx == NULL) {
        cache_close(); // Without a cache every picture comes from its own file
        for (i = 0; i < sEntryCount; i++) {
            sEntries[i].cacheAt = 0;
        }
    }
}

static void cache_flush(void) {
    if (sCacheUnflushed && sCacheWrite != NULL) {
        fflush(sCacheWrite);
        fflush(sCacheIdx);
        sCacheUnflushed = 0;
    }
}

static void cache_add(Entry *e, const u32 *pixels, u32 w, u32 h, u32 origW, u32 origH, int binary) {
    CacheRecord r;
    u32 bytes = w * h * 4;
    if (sCacheWrite == NULL || e->cacheAt != 0 || w > 0xFFFF || h > 0xFFFF) {
        return;
    }
    memset(&r, 0, sizeof(r));
    r.magic = CACHE_MAGIC;
    r.crc = e->crc;
    r.palCrc = e->palCrc;
    r.fmt = e->fmt;
    r.siz = e->siz;
    r.hasPal = e->hasPal;
    r.binary = (u8) binary;
    r.w = (u16) w;
    r.h = (u16) h;
    r.origW = (u16) origW;
    r.origH = (u16) origH;
    r.at = sCacheEnd;
    if (fwrite(pixels, 1, bytes, sCacheWrite) != bytes || fwrite(&r, sizeof(r), 1, sCacheIdx) != 1) {
        cache_close(); // The card is full or gone: no more caching this session
        return;
    }
    sCacheUnflushed = 1;
    e->cacheAt = r.at;
    e->cacheW = r.w;
    e->cacheH = r.h;
    e->origW = r.origW;
    e->origH = r.origH;
    e->cacheBinary = r.binary;
    sCacheEnd += bytes;
}

static u32 *cache_read(const Entry *e) {
    u32 bytes = (u32) e->cacheW * e->cacheH * 4;
    u32 *pixels;
    if (sCacheRead == NULL) {
        return NULL;
    }
    cache_flush();
    pixels = plat_malloc(bytes);
    if (pixels == NULL) {
        return NULL;
    }
    if (fseek(sCacheRead, (long) e->cacheAt, SEEK_SET) != 0 || fread(pixels, 1, bytes, sCacheRead) != bytes) {
        plat_free(pixels);
        return NULL;
    }
    return pixels;
}

/******************************** Pictures ********************************/

static u32 *decode_file(u32 pathAt, int *w, int *h) {
    char path[640];
    unsigned int size = 0;
    u8 *data;
    u32 *pixels;
    int n;
    snprintf(path, sizeof(path), "%s/%s", sDir, sPool + pathAt);
    data = plat_load_file(path, &size);
    if (data == NULL) {
        return NULL;
    }
    pixels = (u32 *) stbi_load_from_memory(data, (int) size, w, h, &n, 4);
    free(data);
    return pixels;
}

/* The entry's picture as its files give it (stb's malloc), the _a file's red as the _rgb file's alpha. */
static u32 *decode_entry(const Entry *e, int *w, int *h) {
    u32 *pixels, *alpha;
    int aw, ah, x, y;
    if (e->file[FILE_ALL] != 0) {
        return decode_file(e->file[FILE_ALL], w, h);
    }
    pixels = decode_file(e->file[FILE_RGB], w, h);
    if (pixels == NULL) {
        return NULL;
    }
    alpha = e->file[FILE_A] != 0 ? decode_file(e->file[FILE_A], &aw, &ah) : NULL;
    for (y = 0; y < *h; y++) {
        for (x = 0; x < *w; x++) {
            u32 a = alpha != NULL ? alpha[(y * ah / *h) * aw + x * aw / *w] & 0xFF : 0xFF;
            pixels[y * *w + x] = (pixels[y * *w + x] & 0x00FFFFFF) | (a << 24);
        }
    }
    stbi_image_free(alpha);
    return pixels;
}

/* Shrinks (or, for a picture smaller than asked, stretches) by averaging the source texels under each new one,
 * colours weighted by alpha so that see-through texels' colour doesn't bleed into edges. */
static u32 *resample(const u32 *src, int sw, int sh, int dw, int dh) {
    u32 *dst = plat_malloc((size_t) dw * dh * 4);
    int x, y, sx, sy, k;
    if (dst == NULL) {
        return NULL;
    }
    for (y = 0; y < dh; y++) {
        int y0 = y * sh / dh, y1 = ((y + 1) * sh + dh - 1) / dh;
        if (y1 <= y0) {
            y1 = y0 + 1;
        }
        for (x = 0; x < dw; x++) {
            int x0 = x * sw / dw, x1 = ((x + 1) * sw + dw - 1) / dw;
            u32 sum[3] = { 0, 0, 0 }, plain[3] = { 0, 0, 0 }, alpha = 0, count, out;
            if (x1 <= x0) {
                x1 = x0 + 1;
            }
            count = (u32) ((x1 - x0) * (y1 - y0));
            for (sy = y0; sy < y1; sy++) {
                for (sx = x0; sx < x1; sx++) {
                    u32 c = src[sy * sw + sx], a = c >> 24;
                    alpha += a;
                    for (k = 0; k < 3; k++) {
                        u32 v = (c >> (8 * k)) & 0xFF;
                        sum[k] += v * a;
                        plain[k] += v;
                    }
                }
            }
            out = ((alpha + count / 2) / count) << 24;
            for (k = 0; k < 3; k++) {
                u32 v = alpha != 0 ? (sum[k] + alpha / 2) / alpha : (plain[k] + count / 2) / count;
                out |= (v > 255 ? 255 : v) << (8 * k);
            }
            dst[y * dw + x] = out;
        }
    }
    return dst;
}

static int all_binary_alpha(const u32 *pixels, u32 count) {
    u32 i;
    for (i = 0; i < count; i++) {
        u32 a = pixels[i] >> 24;
        if (a != 0 && a != 255) {
            return 0;
        }
    }
    return 1;
}

static u32 next_pot(u32 v) {
    u32 p = 8;
    while (p < v) {
        p *= 2;
    }
    return p;
}

/* What the GPU copy takes: power of two sides, 16 or 32 bits a texel, and a third more for the smaller levels. */
static u32 gpu_bytes(u32 w, u32 h, int binary) {
    u32 bytes = next_pot(w) * next_pot(h) * ((binary && sUse16) ? 2u : 4u);
    return bytes + bytes / 3;
}

/* The entry's picture from its files at the size the limits allow for a texture of origW x origH. */
static u32 *picture_from_files(const Entry *e, u32 origW, u32 origH, u32 *w, u32 *h) {
    int sw, sh;
    u32 scale = 1, *src, *out;
    src = decode_entry(e, &sw, &sh);
    if (src == NULL) {
        return NULL;
    }
    // The largest whole power of two times the original that the limits allow and the picture has the texels for.
    while (scale * 2 <= (u32) sMaxScale && origW * scale * 2 <= (u32) sMaxDim && origH * scale * 2 <= (u32) sMaxDim &&
           origW * scale * 2 <= (u32) sw && origH * scale * 2 <= (u32) sh) {
        scale *= 2;
    }
    *w = origW * scale;
    *h = origH * scale;
    out = resample(src, sw, sh, (int) *w, (int) *h);
    stbi_image_free(src);
    return out;
}

unsigned int *texpack_load(const TexPackKey *key, unsigned int origW, unsigned int origH, unsigned int *w,
                           unsigned int *h, int *binaryAlpha, unsigned int *gpuBytes) {
    unsigned long long start;
    Entry *e;
    u32 *pixels = NULL, bytes;
    int binary = 0, cached = 0;
    if (sOpen < 0 || origW == 0 || origH == 0) {
        return NULL;
    }
    sStats.asked++;
    e = index_find(key);
    if (e == NULL) {
        return NULL;
    }
    start = plat_time_ns();
    if (e->cacheAt != 0 && e->origW == origW && e->origH == origH) {
        pixels = cache_read(e);
        if (pixels != NULL) {
            *w = e->cacheW;
            *h = e->cacheH;
            binary = e->cacheBinary;
            cached = 1;
            if (sCheck) {
                // DKR_TEX_PACK_CHECK: the cache's picture against the one made again from the pack's files.
                u32 fw = 0, fh = 0, *fresh = picture_from_files(e, origW, origH, &fw, &fh);
                int wrong = fresh == NULL || fw != *w || fh != *h ||
                            memcmp(fresh, pixels, (size_t) fw * fh * 4) != 0 || all_binary_alpha(pixels, fw * fh) != binary;
                sStats.checked++;
                if (wrong) {
                    sStats.differ++;
                    plat_log("texture pack check: %08X#%d#%d differs from its files", e->crc, e->fmt, e->siz);
                }
                plat_free(fresh);
            }
        }
    }
    if (pixels == NULL) {
        pixels = picture_from_files(e, origW, origH, w, h);
        if (pixels == NULL) {
            sStats.failed++;
            sLoadNs += plat_time_ns() - start;
            return NULL;
        }
        binary = all_binary_alpha(pixels, *w * *h);
        cache_add(e, pixels, *w, *h, origW, origH, binary);
    }
    // The budget (see sLoadScale): halved while it is over this load's scale, or 2x past two thirds of the budget, or
    // doesn't fit; never below the original's size, where the game's own texels serve as well.
    bytes = gpu_bytes(*w, *h, binary);
    for (;;) {
        u32 used = sStats.gpuBytes - sExpectFree, scale = *w / origW, *half;
        int over = used + bytes > sBudget;
        if (!over && scale <= (u32) sLoadScale && (scale <= 2 || used + bytes <= sBudget / 3 * 2)) {
            break;
        }
        if (over || scale <= (u32) sLoadScale) {
            sLoadOver++; // The budget's doing, not the scale a past load settled on
        }
        if (*w < origW * 2 || *h < origH * 2 || (*w / 2) * 2 != *w || (*h / 2) * 2 != *h ||
            (over && scale <= 1)) {
            if (!over) {
                break; // Can't be halved, and fits: as it is
            }
            sStats.overBudget++;
            plat_free(pixels);
            sLoadNs += plat_time_ns() - start;
            return NULL;
        }
        half = resample(pixels, (int) *w, (int) *h, (int) (*w / 2), (int) (*h / 2));
        plat_free(pixels);
        pixels = half;
        if (pixels == NULL) {
            sStats.failed++;
            sLoadNs += plat_time_ns() - start;
            return NULL;
        }
        *w /= 2;
        *h /= 2;
        bytes = gpu_bytes(*w, *h, binary);
    }
    sStats.gpuBytes += bytes;
    sStats.replaced++;
    sStats.fromCache += (u32) cached;
    *binaryAlpha = binary && sUse16;
    *gpuBytes = bytes;
    sLoadNs += plat_time_ns() - start;
    return pixels;
}

void texpack_release(unsigned int gpuBytes) {
    sStats.gpuBytes = sStats.gpuBytes >= gpuBytes ? sStats.gpuBytes - gpuBytes : 0;
    sExpectFree = sExpectFree >= gpuBytes ? sExpectFree - gpuBytes : 0;
    sFreedThisLoad += gpuBytes;
}

/******************************** Opening and closing ********************************/

static void pack_close(void) {
    if (sOpen >= 0) {
        cache_flush();
        cache_close();
        index_free();
        plat_log("texture pack: %s closed", sPacks[sOpen]);
    }
    sOpen = -1;
}

static void pack_open(int index, int reindex) {
    unsigned long long start = plat_time_ns();
    int fromFile;
    u32 charged = sStats.gpuBytes;
    pack_close();
    snprintf(sDir, sizeof(sDir), "%s/textures/%s", plat_data_dir(), sPacks[index]);
    // The limits, by console: an Old 3DS has a third of the memory to spare (and is only allowed a pack by the switch).
    sMaxScale = plat_switch("DKR_TEX_PACK_SCALE", plat_old_3ds() ? 2 : 4);
    sMaxDim = plat_switch("DKR_TEX_PACK_MAX", plat_old_3ds() ? 128 : 256);
    sBudget = (u32) plat_switch("DKR_TEX_PACK_KB", plat_old_3ds() ? 2048 : 6144) * 1024u;
    sUse16 = plat_switch("DKR_TEX_PACK_16", 1);
    sCheck = PLAT_DEBUG_TOOLS ? plat_switch("DKR_TEX_PACK_CHECK", 0) : 0;
    if (sMaxScale < 1) {
        sMaxScale = 1;
    }
    if (sMaxDim < 8) {
        sMaxDim = 8;
    }
    fromFile = !reindex && index_load();
    if (!fromFile) {
        index_build();
        index_save();
    }
    memset(&sStats, 0, sizeof(sStats));
    sStats.gpuBytes = charged; // Textures of the pack open before are still drawn until they are freed
    sLoadScale = sMaxScale;
    sLoadOver = 0;
    sExpectFree = sFreedThisLoad = 0;
    sStats.files = sEntryCount;
    sOpen = index;
    cache_open(!fromFile); // A new index: the files may have changed, so their shrunk copies are made again
    plat_log("texture pack: %s, %u pictures (%s, %u ms), up to %dx and %d texels a side, %u KB", sPacks[index],
             sEntryCount, fromFile ? "index read" : "files listed", (unsigned) ((plat_time_ns() - start) / 1000000),
             sMaxScale, sMaxDim, sBudget / 1024);
}

static int sDumpOn = -1;
static int sSeenEpoch = -1;

void texpack_frame(void) {
    int mode, want, reindex;
    if (!sDirty && sSeenEpoch == gPlatSwitchEpoch) {
        return;
    }
    sDirty = 0;
    sSeenEpoch = gPlatSwitchEpoch;
    if (sDumpOn < 0 || plat_getenv("DKR_TEX_DUMP") != NULL) {
        sDumpOn = plat_switch("DKR_TEX_DUMP", 0) != 0;
    }
    sCheck = PLAT_DEBUG_TOOLS ? plat_switch("DKR_TEX_PACK_CHECK", 0) : 0; // (a bench row may change it between races)
    mode = plat_switch("DKR_TEX_PACK", -1);
    if (sCheck > 0) {
        mode = 1; // the check rows race with a pack whatever the bench pinned (they have no usual race of their own)
    }
    want = mode == 0 ? -1 : texpack_setting();
    if (mode > 0 && want < 0 && texpack_count() > 0) {
        want = 0; // A bench row with no pack picked: the first on the card
    }
    if (want >= 0 && plat_old_3ds() && mode <= 0 && !plat_switch("DKR_TEX_PACK_OLD3DS", 0)) {
        want = -1; // Old 3DS: only by the switch until its memory is known to hold a pack (P88)
    }
    reindex = sReindex;
    sReindex = 0;
    if (want != sOpen || (want >= 0 && reindex)) {
        if (want >= 0) {
            pack_open(want, reindex);
        } else {
            pack_close();
        }
    }
}

int texpack_active(void) {
    return sOpen >= 0;
}

/*
 * DKR_TEX_PACK_CHECK (debug builds; the Texture pack test's rows): at a load's end, up to 128 of the pictures in the
 * cache file, spread over it, are read back and made again from the pack's own files; each must be the same texel for
 * texel. =2 is the check broken on purpose (K6): one texel of the first picture read is changed, so it must report
 * one wrong. The totals wait for texpack_check_take (the test run's "chk" cell). Pictures read from the cache during
 * the load are checked the same way as they are used (the log's "check n, m differ").
 */
static volatile int sSweepRan, sSweepWrong;

static void check_sweep(void) {
    u32 i, cached = 0, step, seen = 0;
    int checked = 0, wrong = 0;
    for (i = 0; i < sEntryCount; i++) {
        cached += sEntries[i].cacheAt != 0;
    }
    step = cached > 128 ? cached / 128 : 1;
    for (i = 0; i < sEntryCount; i++) {
        Entry *e = &sEntries[i];
        u32 *fromCache, *fresh, fw = 0, fh = 0;
        if (e->cacheAt == 0 || seen++ % step != 0) {
            continue;
        }
        fromCache = cache_read(e);
        fresh = picture_from_files(e, e->origW, e->origH, &fw, &fh);
        if (fromCache != NULL && sCheck == 2 && checked == 0) {
            fromCache[0] ^= 0x00010000; // K6
        }
        checked++;
        if (fromCache == NULL || fresh == NULL || fw != e->cacheW || fh != e->cacheH ||
            memcmp(fromCache, fresh, (size_t) fw * fh * 4) != 0) {
            wrong++;
            plat_log("texture pack check: %08X#%d#%d in the cache file differs from its files", e->crc, e->fmt, e->siz);
        }
        plat_free(fromCache);
        plat_free(fresh);
    }
    sStats.checked += (u32) checked;
    sStats.differ += (u32) wrong;
    __atomic_add_fetch(&sSweepWrong, wrong, __ATOMIC_RELAXED);
    __atomic_add_fetch(&sSweepRan, checked, __ATOMIC_RELAXED);
}

int texpack_check_take(int *wrong) {
    int ran = __atomic_exchange_n(&sSweepRan, 0, __ATOMIC_RELAXED);
    *wrong = __atomic_exchange_n(&sSweepWrong, 0, __ATOMIC_RELAXED);
    return ran;
}

void texpack_load_begin(void) {
    sExpectFree = sFreedThisLoad < sStats.gpuBytes ? sFreedThisLoad : sStats.gpuBytes;
    sFreedThisLoad = 0;
}

void texpack_load_end(void) {
    if (sOpen < 0) {
        return;
    }
    cache_flush();
    if (sCheck) {
        check_sweep();
    }
    sStats.loadUs = (u32) (sLoadNs / 1000);
    if (sLoadOver > 0 && sLoadScale > 2) {
        sLoadScale /= 2;
        plat_log("texture pack: %u pictures shrunk or left out for the budget; %dx at most from the next load", sLoadOver,
                 sLoadScale);
    }
    sLoadOver = 0;
    if (sStats.loadUs != 0) {
        plat_log("texture pack: %u of %u textures replaced (%u from the cache file), %u KB of %u, %u over budget, "
                 "%u unreadable, %u ms; check %u, %u differ",
                 sStats.replaced, sStats.asked, sStats.fromCache, sStats.gpuBytes / 1024, sBudget / 1024,
                 sStats.overBudget, sStats.failed, sStats.loadUs / 1000, sStats.checked, sStats.differ);
    }
    sLoadNs = 0;
}

void texpack_stats(TexPackStats *out) {
    *out = sStats;
    out->loadUs = (u32) (sLoadNs / 1000);
}

/******************************** The dumper ********************************/

#define DUMP_SLOTS 8192
static u32 *sDumped; // Keys written (crc ^ palCrc * 31 ^ fmt, siz; 0 = free slot)

int texpack_dumping(void) {
    return sDumpOn > 0;
}

void texpack_set_dumping(int on) {
    sDumpOn = on != 0;
}

static u32 crc_table[256];

static u32 png_crc(u32 crc, const u8 *p, u32 n) {
    u32 i, k;
    if (crc_table[1] == 0) {
        for (i = 0; i < 256; i++) {
            u32 c = i;
            for (k = 0; k < 8; k++) {
                c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            }
            crc_table[i] = c;
        }
    }
    crc = ~crc;
    for (i = 0; i < n; i++) {
        crc = crc_table[(crc ^ p[i]) & 0xFF] ^ (crc >> 8);
    }
    return ~crc;
}

static u8 *put32(u8 *p, u32 v) {
    p[0] = (u8) (v >> 24);
    p[1] = (u8) (v >> 16);
    p[2] = (u8) (v >> 8);
    p[3] = (u8) v;
    return p + 4;
}

/* An RGBA PNG with stored (uncompressed) deflate blocks, a row a block. */
static u8 *png_make(const u32 *pixels, u32 w, u32 h, u32 *outSize) {
    u32 row = 1 + w * 4, idat = 2 + h * (5 + row) + 4, size = 8 + 25 + 12 + idat + 12, y, a = 1, b = 0, i;
    u8 *png = malloc(size), *p, *chunk;
    if (png == NULL || row > 65535) {
        free(png);
        return NULL;
    }
    memcpy(png, "\x89PNG\r\n\x1a\n", 8);
    p = put32(png + 8, 13);
    chunk = p;
    memcpy(p, "IHDR", 4);
    p = put32(put32(p + 4, w), h);
    *p++ = 8;
    *p++ = 6;
    *p++ = 0;
    *p++ = 0;
    *p++ = 0;
    p = put32(p, png_crc(0, chunk, 17));
    p = put32(p, idat);
    chunk = p;
    memcpy(p, "IDAT", 4);
    p += 4;
    *p++ = 0x78;
    *p++ = 0x01;
    for (y = 0; y < h; y++) {
        const u8 *src = (const u8 *) &pixels[y * w];
        *p++ = (y == h - 1);
        *p++ = (u8) row;
        *p++ = (u8) (row >> 8);
        *p++ = (u8) ~row;
        *p++ = (u8) (~row >> 8);
        *p++ = 0; // Filter: none
        b = (b + a) % 65521;
        memcpy(p, src, w * 4);
        for (i = 0; i < w * 4; i++) {
            a = (a + src[i]) % 65521;
            b = (b + a) % 65521;
        }
        p += w * 4;
    }
    p = put32(p, (b << 16) | a);
    p = put32(p, png_crc(0, chunk, (u32) (p - chunk)));
    p = put32(p, 0);
    memcpy(p, "IEND", 4);
    p = put32(p + 4, png_crc(0, p, 4));
    *outSize = (u32) (p - png);
    return png;
}

void texpack_dump(const TexPackKey *key, const unsigned int *pixels, unsigned int w, unsigned int h) {
    static int sMade;
    char dir[256], path[384];
    u32 id = (key->crc ^ (key->palCrc * 31u) ^ ((u32) key->fmt << 3) ^ key->siz) | 1u, slot, size = 0, i;
    u8 *png;
    if (sDumped == NULL && (sDumped = calloc(DUMP_SLOTS, sizeof(u32))) == NULL) {
        return;
    }
    slot = (id * 2654435761u) % DUMP_SLOTS;
    for (i = 0; i < 64; i++, slot = (slot + 1) % DUMP_SLOTS) {
        if (sDumped[slot] == id) {
            return;
        }
        if (sDumped[slot] == 0) {
            break;
        }
    }
    if (i == 64) {
        return;
    }
    sDumped[slot] = id;
    textures_dir(dir, sizeof(dir), "textures-dump");
    if (!sMade) {
        sMade = 1;
        mkdir(dir, 0777);
        plat_log("texture dump: writing decoded textures to %s", dir);
    }
    if (key->hasPal) {
        snprintf(path, sizeof(path), "%s/DIDDY KONG RACING#%08X#%d#%d#%08X_ciByRGBA.png", dir, key->crc, key->fmt,
                 key->siz, key->palCrc);
    } else {
        snprintf(path, sizeof(path), "%s/DIDDY KONG RACING#%08X#%d#%d_all.png", dir, key->crc, key->fmt, key->siz);
    }
    png = png_make(pixels, w, h, &size);
    if (png != NULL) {
        plat_save_file_later(path, png, size);
    }
}
