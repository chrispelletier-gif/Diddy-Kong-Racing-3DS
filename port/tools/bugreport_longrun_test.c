/*
 * Host test of a long run's results send (port/src/plat/bugreport.c) in the heap an Old 3DS has after it, with a
 * stand-in libcurl (stub_curl/). Old 3DS run 9 (200 races, c34973f, issue #686): the issue was made, then every file
 * over 50 KB was lost with "out of memory" at its first part, before any network request, while the small ones went;
 * Bench 20 and 26 (#677, #680) lost theirs the same way inside libcurl.
 *
 * The heap here is modelled on that: once the issue is made, no allocation of 64 KB or more succeeds (the old way
 * grew each comment's text and its JSON copy past that, doubling as it went). Linked with -Wl,--wrap for malloc,
 * realloc and calloc.
 *   1) A run-9-sized set (five results files, 4.5 MB, at the full 56000-character part size) goes whole: every file comes back intact the way
 *      port/tools/bugreport_fetch.py joins it, and nothing is left listed to send again (DKR_NET_FIXED).
 *   2) Two files whose comments are refused (the network gone for them) are listed on the SD card with the issue;
 *      the "next start" (bugreport_send_pending) sends them to that issue, whole, and removes the list; a listed
 *      file written again since (a new run) is not sent to the old issue (DKR_NET_RESEND_BOOT).
 *   3) Build 4 (e21d71f, 2026-12-09) and run 100 (af62432): no issue at all, as the report's text (one malloc of
 *      60000 bytes) failed after the run. With no block of 32 KB or more, the text still gets its 60000 bytes (kept
 *      from start-up), a second text at the same time a smaller block; and a send that stops before any network work
 *      lists every file, which the "next start" sends to a new issue, whole (DKR_SEND_BODY_KEEP).
 * Rule K6: built with -DBUGREPORT_BREAK_FIXED (each part's buffers taken the old way) part 1 must fail; with
 * -DBUGREPORT_BREAK_PENDING (the list not kept) parts 2 and 3 must fail; with -DBUGREPORT_BREAK_BODY (the text's one
 * malloc, as before) part 3 must fail.
 *   gcc -Iport/tools/stub_curl -Iport/src/plat -o t port/tools/bugreport_longrun_test.c port/src/plat/bugreport.c -lz \
 *       -Wl,--wrap=malloc,--wrap=realloc,--wrap=calloc
 */
#include "bugreport.h"

#include <curl/curl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <zlib.h>

/* The heap after a long run: from the issue on, nothing of LIMIT bytes or more. */
#define LIMIT (64 * 1024)
static int sArmed;
static size_t sLimit = LIMIT; /* Part 3: 32 KB */
static unsigned long sRefused;
void *__real_malloc(size_t size);
void *__real_realloc(void *p, size_t size);
void *__real_calloc(size_t n, size_t size);
void *__wrap_malloc(size_t size) {
    if (sArmed && size >= sLimit) {
        sRefused++;
        return NULL;
    }
    return __real_malloc(size);
}
void *__wrap_realloc(void *p, size_t size) {
    if (sArmed && size >= sLimit) {
        sRefused++;
        return NULL;
    }
    return __real_realloc(p, size);
}
void *__wrap_calloc(size_t n, size_t size) {
    if (sArmed && n * size >= sLimit) {
        sRefused++;
        return NULL;
    }
    return __real_calloc(n, size);
}

int plat_switch(const char *name, int fallback) {
    (void) name;
    return fallback;
}

unsigned long long plat_time_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (unsigned long long) ts.tv_sec * 1000000000ULL + (unsigned long long) ts.tv_nsec;
}

void plat_sleep_ns(unsigned long long ns) {
    (void) ns;
}

/* The files of a run 9 report over 50 KB (their sizes as sent). */
#define FILES 5
static const char *const sNames[FILES] = { "autorun_results.csv", "switch_bench_results.csv", "autorun_drawmix.csv",
                                           "autorun_cores.txt", "autorun_hitches.txt" };
static const unsigned int sSizes[FILES] = { 469272, 665852, 596990, 2424258, 382740 };
static char sPaths[FILES][64];

#define MAX_PARTS 256
typedef struct Arrived {
    char *parts[MAX_PARTS];
    int count, declared;
    char issue[16]; /* The issue its comments went to */
} Arrived;
static Arrived sArrived[FILES];
static char sUrl[256];
static const char *sRefuse[2]; /* Files whose comments GitHub "refuses" (502) */

void bugreport_test_url(const char *url) {
    snprintf(sUrl, sizeof(sUrl), "%s", url);
}

static int file_index(const char *name) {
    int i;
    for (i = 0; i < FILES; i++) {
        if (strcmp(name, sNames[i]) == 0) {
            return i;
        }
    }
    return -1;
}

long bugreport_test_request(const char *body) {
    const char *marker = strstr(body, "dkr-attachment name="), *start, *end, *issue;
    char name[64];
    int part, parts, which;
    size_t n = 0;
    char *text;

    if (strstr(sUrl, "/comments") == NULL && marker == NULL) {
        sArmed = 1; // The issue: from here on the heap is the post-run one
        return 201;
    }
    if (marker == NULL) {
        return 201;
    }
    sscanf(marker, "dkr-attachment name=%63s part=%d parts=%d", name, &part, &parts);
    which = file_index(name);
    if (which < 0 || part < 1 || part > MAX_PARTS) {
        return 201;
    }
    if ((sRefuse[0] != NULL && strcmp(name, sRefuse[0]) == 0) || (sRefuse[1] != NULL && strcmp(name, sRefuse[1]) == 0)) {
        return 502;
    }
    start = strstr(marker, "```\\n") + 5;
    end = strstr(start, "```");
    text = __real_malloc((size_t) (end - start) + 1);
    for (; start < end; start++) {
        if (start[0] == '\\' && start[1] == 'n') {
            start++;
            continue;
        }
        text[n++] = *start;
    }
    text[n] = '\0';
    free(sArrived[which].parts[part - 1]);
    sArrived[which].parts[part - 1] = text;
    sArrived[which].count++;
    sArrived[which].declared = parts;
    issue = strstr(sUrl, "/issues/");
    snprintf(sArrived[which].issue, sizeof(sArrived[which].issue), "%s", issue != NULL ? issue + 8 : "?");
    sArrived[which].issue[strcspn(sArrived[which].issue, "/")] = '\0';
    return 201;
}

static void forget_arrivals(void) {
    int i, j;
    for (i = 0; i < FILES; i++) {
        for (j = 0; j < MAX_PARTS; j++) {
            free(sArrived[i].parts[j]);
        }
    }
    memset(sArrived, 0, sizeof(sArrived));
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

/* Joins a file's parts as bugreport_fetch.py does and compares them with the file. Returns 0 if intact. */
static int check(int which, const char *issue) {
    static char joined[4 << 20];
    static unsigned char packed[3 << 20], unpacked[4 << 20], original[4 << 20];
    Arrived *a = &sArrived[which];
    size_t length = 0;
    int i, packedSize;
    z_stream z;
    FILE *f;

    if (a->declared == 0 || a->count != a->declared) {
        printf("  %s: %d parts arrived, %d declared\n", sNames[which], a->count, a->declared);
        return 1;
    }
    for (i = 0; i < a->declared; i++) {
        size_t n;
        if (a->parts[i] == NULL) {
            printf("  %s: part %d missing\n", sNames[which], i + 1);
            return 1;
        }
        n = strlen(a->parts[i]);
        memcpy(joined + length, a->parts[i], n);
        length += n;
    }
    if (strcmp(a->issue, issue) != 0) {
        printf("  %s: went to issue %s, not %s\n", sNames[which], a->issue, issue);
        return 1;
    }
    packedSize = decode_base64(joined, length, packed);
    f = fopen(sPaths[which], "rb");
    if (f == NULL || fread(original, 1, sSizes[which], f) != sSizes[which]) {
        printf("  %s: could not read the original\n", sNames[which]);
        if (f != NULL) {
            fclose(f);
        }
        return 1;
    }
    fclose(f);
    memset(&z, 0, sizeof(z));
    inflateInit2(&z, 15 + 16);
    z.next_in = packed;
    z.avail_in = (uInt) packedSize;
    z.next_out = unpacked;
    z.avail_out = sizeof(unpacked);
    if (inflate(&z, Z_FINISH) != Z_STREAM_END || z.total_out != sSizes[which] ||
        memcmp(unpacked, original, sSizes[which]) != 0) {
        printf("  %s: %lu bytes back of %u, not the same\n", sNames[which], z.total_out, sSizes[which]);
        inflateEnd(&z);
        return 1;
    }
    inflateEnd(&z);
    printf("  %s: %u bytes in %d parts to issue %s, back intact\n", sNames[which], sSizes[which], a->declared, issue);
    return 0;
}

/* Results-like text: rows of numbers, compressing about as the real files do (a few parts each). */
static void make_files(void) {
    unsigned int seed = 7, i, k;
    for (k = 0; k < FILES; k++) {
        FILE *f;
        snprintf(sPaths[k], sizeof(sPaths[k]), "longrun_%u.tmp", k);
        f = fopen(sPaths[k], "wb");
        for (i = 0; i < sSizes[k]; i++) {
            seed = seed * 1103515245u + 12345u;
            fputc((i % 97 == 96) ? '\n' : (i % 7 == 6) ? ',' : (int) ('0' + ((seed >> 16) % 10)), f);
        }
        fclose(f);
    }
}

static long file_size(const char *path) {
    FILE *f = fopen(path, "rb");
    long n;
    if (f == NULL) {
        return -1;
    }
    fseek(f, 0, SEEK_END);
    n = ftell(f);
    fclose(f);
    return n;
}

int main(void) {
    const char *pending = "longrun_pending.tmp", *errors = "longrun_errors.tmp";
    BugReportConfig config = { "token", "o/r", "https://api.example", "label", NULL, NULL, "test", NULL, NULL, NULL,
                               NULL, 32000 };
    BugReportFile files[FILES];
    char result[400], text[2048];
    int i, status, failed = 0, part2 = 0, part3 = 0;
    FILE *f;

    make_files();
    remove(pending);
    remove(errors);
    config.pendingPath = pending;
    config.errorLogPath = errors;
    memset(files, 0, sizeof(files));
    for (i = 0; i < FILES; i++) {
        files[i].name = sNames[i];
        files[i].path = sPaths[i];
        files[i].size = sSizes[i];
    }
    // As the Old 3DS does at start-up (DKR_NET_FIXED, DKR_SEND_BODY_KEEP), before the heap fills.
    bugreport_reserve_buffers();
    bugreport_reserve_body();

    // 1) The long run's files in the post-run heap.
    // At the full part size (56000 characters, as before DKR_NET_PART_KB and still on a New 3DS).
    printf("1) a 200-race results set, no allocation of %d KB or more once the issue is made:\n", LIMIT / 1024);
    config.partBytes = 0;
    sArmed = 0;
    sRefused = 0;
    status = bugreport_send_to(&config, NULL, "run 9", "body", files, FILES, 8u << 20, NULL, result, sizeof(result));
    sArmed = 0;
    if (status != 0) {
        printf("  the send returned %d: %s\n", status, result);
        failed = 1;
    }
    for (i = 0; i < FILES; i++) {
        failed |= check(i, "7");
    }
    if (file_size(pending) >= 0) {
        printf("  a whole send left files listed to send again\n");
        failed = 1;
    }
    printf("  (%lu allocations of %d KB or more refused)\n", sRefused, LIMIT / 1024);
    printf("%s\n", failed ? "long run send: FAILED" : "long run send: ok");

    // 2) Two files lost to the network, sent at the "next start".
    forget_arrivals();
    remove(errors);
    printf("2) two files refused, then sent again at the next start:\n");
    config.partBytes = 32000; // The Old 3DS's DKR_NET_PART_KB
    sRefuse[0] = sNames[1];
    sRefuse[1] = sNames[3];
    status = bugreport_send_to(&config, NULL, "run 9", "body", files, FILES, 8u << 20, NULL, result, sizeof(result));
    sArmed = 0;
    sRefuse[0] = sRefuse[1] = NULL;
    text[0] = '\0';
    f = fopen(pending, "rb");
    if (f != NULL) {
        text[fread(text, 1, sizeof(text) - 1, f)] = '\0';
        fclose(f);
    }
    if (status != 1 || strstr(text, "issue=7") == NULL || strstr(text, sNames[1]) == NULL ||
        strstr(text, sNames[3]) == NULL || strstr(text, sNames[0]) != NULL) {
        printf("  expected partly sent and both lost files listed for issue 7: %d %s\n  list: %s\n", status, result,
               text[0] != '\0' ? text : "(none)");
        part2 = 1;
    }
    forget_arrivals();
    status = bugreport_send_pending(&config, NULL, "Sent again at the start", 8u << 20, NULL, result, sizeof(result));
    sArmed = 0;
    if (status != 0) {
        printf("  the next start's send returned %d: %s\n", status, result);
        part2 = 1;
    }
    part2 |= check(1, "7") | check(3, "7");
    if (sArrived[0].count != 0 || sArrived[2].count != 0 || sArrived[4].count != 0) {
        printf("  the next start sent files that had gone already\n");
        part2 = 1;
    }
    if (file_size(pending) >= 0) {
        printf("  the list is still there after every file went\n");
        part2 = 1;
    }
    // A listed file written again since (a new run) is not sent to the old issue.
    forget_arrivals();
    sRefuse[0] = sNames[4];
    bugreport_send_to(&config, NULL, "run 10", "body", files, FILES, 8u << 20, NULL, result, sizeof(result));
    sArmed = 0;
    sRefuse[0] = NULL;
    f = fopen(sPaths[4], "r+b");
    if (f != NULL) {
        fseek(f, -10, SEEK_END);
        fputs("rewritten!", f);
        fclose(f);
    }
    forget_arrivals();
    status = bugreport_send_pending(&config, NULL, "Sent again at the start", 8u << 20, NULL, result, sizeof(result));
    if (status != 2 || sArrived[4].count != 0 || file_size(pending) >= 0) {
        printf("  a file changed since was sent to the old issue or kept listed: %d, %d parts\n", status,
               sArrived[4].count);
        part2 = 1;
    }
    printf("%s\n", part2 ? "resend at the next start: FAILED" : "resend at the next start: ok");

    // 3) The report's text in the post-run heap, and a send that made no issue.
    printf("3) the report's text with no block of 32 KB or more, then a send that made no issue:\n");
    make_files(); // As written by the run (part 2 changed one)
    forget_arrivals();
    remove(pending);
    {
        size_t first = 60000, second = 60000;
        char *body, *body2;
        sLimit = 32 * 1024;
        sArmed = 1;
        body = bugreport_body_take(&first);
        body2 = bugreport_body_take(&second); // While the first is in use
        sArmed = 0;
        sLimit = LIMIT;
        if (body == NULL || first != 60000) {
            printf("  the text got %s (%lu bytes), not its 60000\n", body != NULL ? "a block" : "nothing",
                   (unsigned long) first);
            part3 = 1;
        } else {
            memset(body, 'x', first); // All of it is the caller's
        }
        if (body2 == NULL || second < 7500 || second >= 32 * 1024) {
            printf("  a second text at the same time got %s (%lu bytes)\n", body2 != NULL ? "a block" : "nothing",
                   (unsigned long) second);
            part3 = 1;
        }
        bugreport_body_give(body2);
        bugreport_body_give(body);
        first = 60000;
        body = bugreport_body_take(&first); // Given back, so kept again
        if (body == NULL || first != 60000) {
            printf("  the kept text buffer was not there for the next report\n");
            part3 = 1;
        }
        bugreport_body_give(body);
    }
    bugreport_keep_pending(&config, files, FILES);
    status = bugreport_send_pending(&config, "run 101", "Sent again at the start", 8u << 20, NULL, result,
                                    sizeof(result));
    sArmed = 0;
    if (status != 0) {
        printf("  the next start's send returned %d: %s\n", status, result);
        part3 = 1;
    }
    for (i = 0; i < FILES; i++) {
        part3 |= check(i, "7");
    }
    if (file_size(pending) >= 0) {
        printf("  the list is still there after every file went\n");
        part3 = 1;
    }
    printf("%s\n", part3 ? "report text and no-issue resend: FAILED" : "report text and no-issue resend: ok");

    forget_arrivals();
    for (i = 0; i < FILES; i++) {
        remove(sPaths[i]);
    }
    remove(pending);
    remove(errors);
    return failed | part2 | part3;
}
