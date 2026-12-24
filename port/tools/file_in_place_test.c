/*
 * DKR_STATE_IN_PLACE (file_in_place.h): the bench's state file written over in place at a fixed size.
 *   1) The first save of a missing file is not done in place (the caller saves it the safe way).
 *   2) Once the file is FILE_IN_PLACE_SIZE bytes, each save is in place: same size, and reading it back gives exactly
 *      the new text, then only line breaks, even after a longer text (no tail of the old one left).
 *   3) A file of another size (an older build's 129 bytes) is left to the safe way, unchanged.
 *   4) An empty text (a file emptied for a new run) is never padded.
 * Rule K6: built with -DFILE_IN_PLACE_BREAK_PAD (the padding not written) part 2 must fail.
 *   gcc -Wall -Werror -std=gnu99 -Iport/src -o t port/tools/file_in_place_test.c && ./t
 */
#include "plat/file_in_place.h"

#include <stdlib.h>

static const char *sPath = "file_in_place_test.tmp";
static int sFailed;

static void check(int ok, const char *what) {
    if (!ok) {
        printf("FAIL: %s\n", what);
        sFailed++;
    }
}

/* The safe way's stand-in: the file written whole. */
static void save_whole(const void *data, unsigned int size) {
    FILE *f = fopen(sPath, "wb");
    fwrite(data, 1, size, f);
    fclose(f);
}

/* Saves as plat_save_small_file does. Returns what file_overwrite_in_place returned. */
static int save_small(const char *text) {
    char padded[FILE_IN_PLACE_SIZE];
    unsigned int length = strlen(text);
    int done;
    if (!file_in_place_fits(length)) {
        save_whole(text, length);
        return 0;
    }
    file_in_place_pad(padded, text, length);
    done = file_overwrite_in_place(sPath, padded, FILE_IN_PLACE_SIZE);
    if (done == 0) {
        save_whole(padded, FILE_IN_PLACE_SIZE);
    }
    return done;
}

/* Whether the file is text then line breaks only, FILE_IN_PLACE_SIZE bytes in all. */
static int reads_back(const char *text) {
    char data[FILE_IN_PLACE_SIZE * 2];
    unsigned int length = strlen(text), i;
    FILE *f = fopen(sPath, "rb");
    size_t got = fread(data, 1, sizeof(data), f);
    fclose(f);
    if (got != FILE_IN_PLACE_SIZE || memcmp(data, text, length) != 0) {
        return 0;
    }
    for (i = length; i < got; i++) {
        if (data[i] != '\n') {
            return 0;
        }
    }
    return 1;
}

int main(void) {
    static const char longer[] = "active=1\nconfig=0123abcd\nrun=108\nnext=12\nrunning=12\nrecorded=1\nfinished=12\n"
                                 "problems=0\nshort=0\nreported=-1\nlean=0\nbatch=33\nladder=0\n";
    static const char shorter[] = "active=0\nrun=108\n";
    char old[129];

    remove(sPath);
    printf("1) first save of a missing file:\n");
    check(save_small(longer) == 0 && reads_back(longer), "first save");

    printf("2) later saves in place, a shorter text after a longer one:\n");
    {
        int before = sFailed;
        check(save_small(longer) == 1 && reads_back(longer), "same text in place");
        check(save_small(shorter) == 1 && reads_back(shorter), "shorter text in place (no old tail)");
        check(save_small(longer) == 1 && reads_back(longer), "longer text in place again");
        printf("  %s\n", sFailed != before ? "FAILED" : "ok");
    }

    printf("3) an older build's 129-byte file goes the safe way:\n");
    {
        int before = sFailed;
        memset(old, 'x', sizeof(old));
        save_whole(old, sizeof(old));
        check(file_overwrite_in_place(sPath, longer, FILE_IN_PLACE_SIZE) == 0, "another size not written in place");
        {
            FILE *f = fopen(sPath, "rb");
            char data[200];
            size_t got = fread(data, 1, sizeof(data), f);
            fclose(f);
            check(got == sizeof(old) && memcmp(data, old, sizeof(old)) == 0, "another size left unchanged");
        }
        check(save_small(longer) == 0 && reads_back(longer), "then saved whole at the fixed size");
        printf("  %s\n", sFailed != before ? "FAILED" : "ok");
    }

    printf("4) an empty text is not padded:\n");
    check(!file_in_place_fits(0) && !file_in_place_fits(FILE_IN_PLACE_SIZE), "fits");

    remove(sPath);
    printf("file in place test: %s\n", sFailed ? "FAILED" : "all parts ok");
    return sFailed;
}
