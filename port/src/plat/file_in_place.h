/*
 * DKR_STATE_IN_PLACE (default 1, 2026-12-13; runs 108-110 on 04fc361): a small file that is replaced often (the
 * bench's switch_bench_state.txt, 129 bytes) is kept at a fixed size and written over in place.
 *
 * plat_save_file writes a temporary file and renames it in (so power loss leaves the old or the new file). On the
 * SD card's FAT that is a create, a cluster taken, a close, a rename that fails (the old file is there), a remove and
 * a rename: some seven sector writes. On the Old 3DS each write waits on the card, and the 129-byte state write took
 * 774-970 ms in run 108 (#713) while a read of the same file took 83 ms. It sat inside the results-to-menu load.
 *
 * Written in place at the same size, the file keeps its cluster and directory entry: open, one data write, close.
 * A console lock does not cut the card's power (the write is done by the system, not the game), so the file is never
 * left cut off by a freeze; the first write, and any file of another size, still goes the safe way.
 *
 * Kept apart (header only, no 3DS calls) so port/tools/file_in_place_test.c tests the same code on the PC.
 */
#ifndef FILE_IN_PLACE_H
#define FILE_IN_PLACE_H

#include <stdio.h>
#include <string.h>

#define FILE_IN_PLACE_SIZE 256 /* Texts shorter than this are padded to it with line breaks */

/* Whether text (length bytes) is written at the fixed size: not empty (an empty text empties the file). */
static inline int file_in_place_fits(unsigned int length) {
    return length > 0 && length < FILE_IN_PLACE_SIZE;
}

/* The text, then line breaks up to FILE_IN_PLACE_SIZE (readers stop at the keys; blank lines are skipped). */
static inline void file_in_place_pad(char *out, const char *text, unsigned int length) {
    memcpy(out, text, length);
#ifdef FILE_IN_PLACE_BREAK_PAD
    (void) out; // Rule K6: the rest left as it was, so a shorter text keeps the old one's tail
#else
    memset(out + length, '\n', FILE_IN_PLACE_SIZE - length);
#endif
}

/* Writes size bytes over the start of path if it exists at exactly that size. Returns 1 when written in place, 0 when
   the file is missing or another size (the caller saves it the usual way), -1 when a write failed. */
static inline int file_overwrite_in_place(const char *path, const void *data, unsigned int size) {
    FILE *f = fopen(path, "r+b");
    long now;
    int ok;

    if (f == NULL) {
        return 0;
    }
    if (fseek(f, 0, SEEK_END) != 0 || (now = ftell(f)) < 0 || (unsigned long) now != size ||
        fseek(f, 0, SEEK_SET) != 0) {
        fclose(f);
        return 0;
    }
    ok = fwrite(data, 1, size, f) == size;
    ok = fflush(f) == 0 && ok;
    ok = fclose(f) == 0 && ok;
    return ok ? 1 : -1;
}

#endif
