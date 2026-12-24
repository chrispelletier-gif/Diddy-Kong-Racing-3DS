/*
 * Texture packs from the SD card (roadmap G8): <data dir>/textures/<pack>/, a folder of PNG or JPEG files under the
 * names N64 emulators give replacement textures ("Rice" names, also read by Glide64, GLideN64, Mupen64Plus-Next and
 * DKR-R):
 *
 *     <anything>#<CRC32>#<fmt>#<siz>_all.png                      every channel in one file
 *     <anything>#<CRC32>#<fmt>#<siz>_rgb.png  +  ..._a.png        colour, and alpha in the second file's red
 *     <anything>#<CRC32>#<fmt>#<siz>#<palette CRC32>_ciByRGBA.png colour-indexed textures
 *
 * CRC32 is Rice Video's checksum of the texture's bytes in N64 memory (texpack_rice_crc), fmt and siz the tile's
 * G_IM_FMT_* and G_IM_SIZ_*, and the palette checksum covers the entries up to the highest index the texture uses.
 * The renderer works the same key out when it decodes a texture (gfx_rdp.c) and asks texpack_load for the picture.
 *
 * Pictures are shrunk on the console to what it can hold (a whole power of two times the original, DKR_TEX_PACK_SCALE
 * at most, DKR_TEX_PACK_MAX texels a side at most, and DKR_TEX_PACK_KB of GPU memory in all), and kept shrunk in one
 * file a pack (dkr3ds-cache-*.bin, beside the pack's dkr3ds-index.bin), as opening a PNG a texture takes the SD card
 * about a tenth of a second each. Off unless a pack is picked (Settings > Picture > Texture pack; the bench's rows
 * through DKR_TEX_PACK).
 */
#ifndef TEXPACK_H
#define TEXPACK_H

#define TEXPACK_NAME_MAX 32
#define TEXPACK_MAX_PACKS 16

typedef struct TexPackKey {
    unsigned int crc;    // Rice CRC32 of the texture's bytes
    unsigned int palCrc; // of its palette (hasPal)
    unsigned char fmt, siz, hasPal;
} TexPackKey;

/* Rice Video's CRC32: rows first to last (counted down), each row's 32-bit big-endian words last to first. */
unsigned int texpack_rice_crc(const unsigned char *src, int width, int height, int siz, int rowStride);
/* The highest colour index of a CI4 (siz 0) or CI8 (siz 1) texture over the bytes texpack_rice_crc reads. */
int texpack_ci_max(const unsigned char *src, int width, int height, int siz, int rowStride);

/* The packs on the card (folders of <data dir>/textures), listed once; texpack_rescan lists them again. */
int texpack_count(void);
const char *texpack_name(int index);
void texpack_rescan(void);
/* The Settings row: the pack picked (-1: off), by the "texpack" setting, which holds a hash of the folder's name. */
int texpack_setting(void);
void texpack_set_setting(int index);

/*
 * The renderer's side (one thread: the walk's). texpack_frame is called at the start of a frame and of a level's
 * texture loads: it follows the setting and DKR_TEX_PACK (-1 the setting, 0 off, 1 the setting's pack or the first
 * found) and opens or closes the pack. A change shows on textures decoded from then on.
 */
void texpack_frame(void);
int texpack_active(void);
/* Whether decoded textures are written out (DKR_TEX_DUMP=1, or the Tools row), to <data dir>/textures-dump. */
int texpack_dumping(void);
void texpack_set_dumping(int on);
/*
 * The pack's picture for a texture of origW x origH texels: RGBA8888 (R in the lowest byte) from plat_malloc, *w x *h,
 * *binaryAlpha set when every alpha is 0 or 255, *gpuBytes what it is charged against the budget (give it back with
 * texpack_release when the texture is freed). NULL: the pack has none, or it doesn't fit.
 */
unsigned int *texpack_load(const TexPackKey *key, unsigned int origW, unsigned int origH, unsigned int *w,
                           unsigned int *h, int *binaryAlpha, unsigned int *gpuBytes);
void texpack_release(unsigned int gpuBytes);
/* Writes a decoded texture under its Rice name, once a key. */
void texpack_dump(const TexPackKey *key, const unsigned int *pixels, unsigned int w, unsigned int h);
/* A level's loads begin: what is charged now is the last level's, freed at this load's end (the budget is a level's). */
void texpack_load_begin(void);
/* A level's loads are over: the cache file's new pictures reach the card, and the log gets the totals. */
void texpack_load_end(void);

/* Any thread: DKR_TEX_PACK_CHECK's pictures checked at loads' ends since the last call (returned), and how many were
 * wrong. */
int texpack_check_take(int *wrong);

typedef struct TexPackStats {
    unsigned int files;      // pictures the pack's index holds (an _rgb + _a pair is one)
    unsigned int asked;      // textures looked up since the pack was opened
    unsigned int replaced;   // of them, given a picture
    unsigned int fromCache;  // of those, read from the cache file
    unsigned int overBudget; // found, but left out or shrunk further for the budget
    unsigned int failed;     // found, but the file couldn't be read or decoded
    unsigned int checked, differ; // DKR_TEX_PACK_CHECK: cache pictures made again from their files, and how many differ
    unsigned int gpuBytes;   // charged now
    unsigned int loadUs;     // time in texpack_load since the last texpack_load_end
} TexPackStats;
void texpack_stats(TexPackStats *out);

#endif
