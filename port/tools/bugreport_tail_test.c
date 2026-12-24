/*
 * Host test of DKR_NET_TAIL (port/src/plat/bugreport.c): a file by its path too big for the report's attachment cap
 * sends its last bytes, as "<name>.tail", instead of nothing (#745: autorun_cores.txt, 3.8 MB, stayed on the SD card).
 *   1) A 3.8 MB results-like file after a 200 KB one, cap 900 KB (the 3DS's MAX_ATTACHMENT_BYTES): the small file
 *      arrives whole; "big.txt.tail" arrives, at least 64 KB, and unpacks to exactly the file's last bytes; the "too
 *      big" comment names the cap and the tail's size; the whole report's attachments stay under the cap.
 *   2) The same with DKR_NET_TAIL=0: no tail, the file only listed (the old way).
 *   3) A cap the small file nearly fills (210 KB): the big file is listed, with a tail sized to what is left or none,
 *      never a tail under 16 KB, and nothing else breaks.
 * Rule K6: built with -DBUGREPORT_BREAK_TAIL (no tail sent) part 1 must fail.
 *   gcc -Wall -Werror -Iport/tools/stub_curl -Iport/src/plat -o t port/tools/bugreport_tail_test.c \
 *       port/src/plat/bugreport.c -lz && ./t
 */
#include "bugreport.h"

#include <curl/curl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <zlib.h>

static int sTailOff;

int plat_switch(const char *name, int fallback) {
    return strcmp(name, "DKR_NET_TAIL") == 0 && sTailOff ? 0 : fallback;
}

unsigned long long plat_time_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (unsigned long long) ts.tv_sec * 1000000000ULL + (unsigned long long) ts.tv_nsec;
}

void plat_sleep_ns(unsigned long long ns) {
    (void) ns;
}

void plat_heap_census(const char *when) {
    (void) when;
}

void plat_heap_name(const void *block, const char *name) {
    (void) block;
    (void) name;
}

#define MAX_PARTS 64
typedef struct Arrived {
    char name[64];
    char *parts[MAX_PARTS];
    int count, declared;
    unsigned int size;
    size_t base64;
} Arrived;
static Arrived sFiles[4];
static int sFileCount;
static char sTooBig[2048]; /* The "too big" comment's text */
static int sFailed;

static void check(int ok, const char *what) {
    if (!ok) {
        printf("  FAIL: %s\n", what);
        sFailed++;
    }
}

static int decode_base64(const char *in, size_t length, unsigned char *out) {
    static const char sDigits[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    unsigned int value = 0;
    int bits = 0, n = 0;
    size_t i;
    for (i = 0; i < length; i++) {
        const char *d = strchr(sDigits, in[i]);
        if (in[i] == '=' || d == NULL || in[i] == '\0') {
            continue;
        }
        value = (value << 6) | (unsigned int) (d - sDigits);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out[n++] = (unsigned char) (value >> bits);
        }
    }
    return n;
}

long bugreport_test_request(const char *body) {
    const char *marker = strstr(body, "dkr-attachment name=");
    char name[64];
    int part, parts, i;
    unsigned int size;
    const char *start, *end;
    char *text;
    size_t n = 0;
    Arrived *a = NULL;
    if (marker == NULL) {
        if (strstr(body, "too big to attach") != NULL) {
            snprintf(sTooBig, sizeof(sTooBig), "%s", body);
        }
        return 201;
    }
    sscanf(marker, "dkr-attachment name=%63s part=%d parts=%d size=%u", name, &part, &parts, &size);
    for (i = 0; i < sFileCount; i++) {
        if (strcmp(sFiles[i].name, name) == 0) {
            a = &sFiles[i];
        }
    }
    if (a == NULL) {
        a = &sFiles[sFileCount++];
        snprintf(a->name, sizeof(a->name), "%s", name);
    }
    start = strstr(marker, "```\\n") + 5;
    end = strstr(start, "```");
    text = malloc((size_t) (end - start) + 1);
    for (; start < end; start++) {
        if (start[0] == '\\' && start[1] == 'n') {
            start++;
            continue;
        }
        text[n++] = *start;
    }
    text[n] = '\0';
    a->parts[part - 1] = text;
    a->count++;
    a->declared = parts;
    a->size = size;
    a->base64 += n;
    return 201;
}

static Arrived *arrived(const char *name) {
    int i;
    for (i = 0; i < sFileCount; i++) {
        if (strcmp(sFiles[i].name, name) == 0) {
            return &sFiles[i];
        }
    }
    return NULL;
}

/* Unpacks an arrived file; its length, or -1. */
static long unpack(const Arrived *a, unsigned char *out, size_t outSize) {
    static char joined[4 << 20];
    static unsigned char packed[3 << 20];
    size_t length = 0;
    int i, packedSize;
    z_stream z;
    long total;
    if (a->count != a->declared) {
        return -1;
    }
    for (i = 0; i < a->declared; i++) {
        size_t k = strlen(a->parts[i]);
        memcpy(joined + length, a->parts[i], k);
        length += k;
    }
    packedSize = decode_base64(joined, length, packed);
    memset(&z, 0, sizeof(z));
    inflateInit2(&z, 15 + 16);
    z.next_in = packed;
    z.avail_in = (uInt) packedSize;
    z.next_out = out;
    z.avail_out = (uInt) outSize;
    total = inflate(&z, Z_FINISH) == Z_STREAM_END ? (long) z.total_out : -1;
    inflateEnd(&z);
    return total;
}

static void reset(void) {
    int i, k;
    for (i = 0; i < sFileCount; i++) {
        for (k = 0; k < MAX_PARTS; k++) {
            free(sFiles[i].parts[k]);
        }
    }
    memset(sFiles, 0, sizeof(sFiles));
    sFileCount = 0;
    sTooBig[0] = '\0';
}

static int send(BugReportFile *files, unsigned int cap) {
    BugReportConfig config = { "token", "o/r", "https://api.example", "label", NULL, NULL, "test", NULL, NULL, NULL };
    char result[300];
    int status;
    reset();
    status = bugreport_send_to(&config, NULL, "title", "body", files, 2, cap, NULL, result, sizeof(result));
    if (status != 0) {
        printf("  send: %d %s\n", status, result);
    }
    return status;
}

int main(void) {
    const char *smallPath = "bugreport_tail_small.tmp", *bigPath = "bugreport_tail_big.tmp";
    unsigned int smallSize = 200000, bigSize = 3806957, i, seed = 7;
    unsigned char *big = malloc(bigSize), *back = malloc(4 << 20);
    BugReportFile files[2];
    FILE *f;
    Arrived *a;
    long n;
    char want[160];

    // Lines of numbers, as autorun_cores.txt: compresses about 2:1, so 3.8 MB is ~1.7 MB packed, over the cap.
    for (i = 0; i < bigSize; i++) {
        seed = seed * 1103515245u + 12345u;
        big[i] = (i % 61 == 60) ? '\n' : (unsigned char) ('0' + ((seed >> 16) % 10));
    }
    f = fopen(bigPath, "wb");
    fwrite(big, 1, bigSize, f);
    fclose(f);
    f = fopen(smallPath, "wb");
    fwrite(big, 1, smallSize, f);
    fclose(f);
    memset(files, 0, sizeof(files));
    files[0].name = "small.txt";
    files[0].path = smallPath;
    files[0].size = smallSize;
    files[1].name = "big.txt";
    files[1].path = bigPath;
    files[1].size = bigSize;

    printf("1) 3.8 MB file, cap 900 KB\n");
    check(send(files, 900 * 1024) == 0, "the send failed");
    a = arrived("small.txt");
    check(a != NULL && unpack(a, back, 4 << 20) == (long) smallSize && memcmp(back, big, smallSize) == 0,
          "small.txt did not arrive whole");
    check(arrived("big.txt") == NULL, "big.txt was sent whole over the cap");
    a = arrived("big.txt.tail");
    check(a != NULL, "no big.txt.tail arrived");
    if (a != NULL) {
        size_t packedTotal = a->base64 / 4 * 3 + (arrived("small.txt") ? arrived("small.txt")->base64 / 4 * 3 : 0);
        n = unpack(a, back, 4 << 20);
        printf("  big.txt.tail: %ld bytes (of %u), %d parts; attachments %lu KB packed of 900\n", n, bigSize,
               a->declared, (unsigned long) (packedTotal / 1024));
        check(n >= 65536 && n == (long) a->size, "the tail is under 64 KB or not its declared size");
        check(n > 0 && memcmp(back, big + bigSize - (unsigned int) n, (size_t) n) == 0,
              "the tail is not the file's last bytes");
        check(packedTotal <= 900 * 1024, "the attachments went over the cap");
        snprintf(want, sizeof(want), "its last %ld bytes are attached as big.txt.tail", n);
        check(strstr(sTooBig, want) != NULL, "the too-big comment does not give the tail's size");
    }
    check(strstr(sTooBig, "900 KB") != NULL, "the too-big comment does not give the cap");

    printf("2) DKR_NET_TAIL=0\n");
    sTailOff = 1;
    check(send(files, 900 * 1024) == 0, "the send failed");
    check(arrived("big.txt.tail") == NULL && arrived("big.txt") == NULL, "something of big.txt was sent");
    check(strstr(sTooBig, "- big.txt (3806957 bytes)\\n") != NULL, "big.txt is not listed as too big");
    sTailOff = 0;

    printf("3) cap 210 KB, the small file takes nearly all\n");
    check(send(files, 210 * 1024) == 0, "the send failed");
    check(arrived("small.txt") != NULL, "small.txt did not arrive");
    check(arrived("big.txt.tail") == NULL || arrived("big.txt.tail")->size >= 16384, "a tail under 16 KB was sent");
    check(strstr(sTooBig, "big.txt (3806957 bytes)") != NULL, "big.txt is not listed as too big");
    printf("  %s\n", arrived("big.txt.tail") ? "a tail fit what was left" : "no tail fit what was left");

    remove(smallPath);
    remove(bigPath);
    reset();
    printf("bug report tail test: %s\n", sFailed ? "FAILED" : "all parts ok");
    return sFailed != 0;
}
