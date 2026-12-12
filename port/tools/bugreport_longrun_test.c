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
 *   4) Issue #700 (build 5, 2026-12-09): runs 101, 102 and 103 each lose their send before the issue (101 and 103
 *      at the issue's request, 102 with no report text); the files grow by each run's rows in between. The "next start"
 *      makes three issues, oldest first, each with its own run's title and text, and sends every file whole at its
 *      size now to each; nothing is left listed (DKR_NET_PENDING_QUEUE).
 *   5) Builds 4-9 (2026-12-05 on): no end-of-run results issue at all. A full report text (59000 bytes, quotes and
 *      line breaks escaped) with no block of 32 KB or more from the first request: the issue's JSON (about 64 KB,
 *      grown by doubling) was the one buffer no kept memory covered, so the send stopped with "out of memory (issue
 *      JSON, 45056 bytes)" before any request. Now it is made in the kept send buffers (DKR_SEND_JSON_FIXED): the
 *      issue is made and every file arrives whole.
 * Rule K6: built with -DBUGREPORT_BREAK_ISSUE_JSON (the JSON grown in the heap, as before) part 5 must fail.
 * Rule K6: built with -DBUGREPORT_BREAK_QUEUE (one list, the newest send's) or -DBUGREPORT_BREAK_SIZE_NOW (the files
 * at their listed size) part 4 must fail.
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

/* P88 heap census (plat.h): nothing to walk here. */
void plat_heap_census(const char *when) {
    (void) when;
}

void plat_heap_name(const void *block, const char *name) {
    (void) block;
    (void) name;
}

/* The files of a run 9 report over 50 KB (their sizes as sent). */
#define FILES 5
static const char *const sNames[FILES] = { "autorun_results.csv", "switch_bench_results.csv", "autorun_drawmix.csv",
                                           "autorun_cores.txt", "autorun_hitches.txt" };
static unsigned int sSizes[FILES] = { 469272, 665852, 596990, 2424258, 382740 };
static char sPaths[FILES][64];

#define MAX_PARTS 256
typedef struct Arrived {
    char *parts[MAX_PARTS];
    int count, declared;
    char issue[16]; /* The issue its comments went to */
} Arrived;
static Arrived sArrived[FILES];
/* Part 4: each of the next start's issues (201-203) by itself, their titles and bodies in the order made */
#define RUNS 3
static Arrived sArrivedBy[RUNS][FILES];
static int sFailIssue, sNextIssue;
static char sMadeTitles[RUNS][64], sMadeBodies[RUNS][64];
static int sMade;
static char sAnswerText[128];
static char sUrl[256];
static const char *sRefuse[2]; /* Files whose comments GitHub "refuses" (502) */

void bugreport_test_url(const char *url) {
    snprintf(sUrl, sizeof(sUrl), "%s", url);
}

const char *bugreport_test_answer(void) {
    return sAnswerText[0] != '\0' ? sAnswerText : NULL;
}

/* A JSON string's value after key, to its closing quote (no escapes expected here). */
static void json_value(const char *json, const char *key, char *out, size_t size) {
    const char *at = strstr(json, key);
    size_t n = 0;
    out[0] = '\0';
    if (at == NULL) {
        return;
    }
    at += strlen(key);
    while (at[n] != '\0' && at[n] != '"' && n + 1 < size) {
        n++;
    }
    memcpy(out, at, n);
    out[n] = '\0';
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

    sAnswerText[0] = '\0';
    if (strstr(sUrl, "/comments") == NULL && marker == NULL) {
        if (sFailIssue) {
            return 502; // Part 4: the run's send lost before its issue
        }
        sArmed = 1; // The issue: from here on the heap is the post-run one
        if (sNextIssue > 0 && sMade < RUNS) {
            json_value(body, "\"title\":\"", sMadeTitles[sMade], sizeof(sMadeTitles[0]));
            json_value(body, "\"body\":\"", sMadeBodies[sMade], sizeof(sMadeBodies[0]));
            snprintf(sAnswerText, sizeof(sAnswerText), "{\"html_url\":\"https://github.com/o/r/issues/%d\"}",
                     sNextIssue + sMade);
            sMade++;
        }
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
    issue = strstr(sUrl, "/issues/");
    {
        Arrived *a = &sArrived[which];
        int number = issue != NULL ? atoi(issue + 8) : 0;
        if (sNextIssue > 0 && number >= sNextIssue && number < sNextIssue + RUNS) {
            a = &sArrivedBy[number - sNextIssue][which];
        }
        free(a->parts[part - 1]);
        a->parts[part - 1] = text;
        a->count++;
        a->declared = parts;
        snprintf(a->issue, sizeof(a->issue), "%s", issue != NULL ? issue + 8 : "?");
        a->issue[strcspn(a->issue, "/")] = '\0';
    }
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
static int check_arrived(Arrived *a, int which, const char *issue) {
    static char joined[4 << 20];
    static unsigned char packed[3 << 20], unpacked[4 << 20], original[4 << 20];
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

static int check(int which, const char *issue) {
    return check_arrived(&sArrived[which], which, issue);
}

/* Part 4: a run's rows added to the end of every results file (they only grow between runs). */
static void add_run_rows(int run) {
    unsigned int k, i, extra = 20000u + (unsigned int) run * 37u;
    for (k = 0; k < FILES; k++) {
        FILE *f = fopen(sPaths[k], "ab");
        for (i = 0; i < extra; i++) {
            fputc(i % 50 == 49 ? '\n' : '0' + (int) ((i * 7u + (unsigned int) run + k) % 10u), f);
        }
        fclose(f);
        sSizes[k] += extra;
    }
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
    int i, status, failed = 0, part2 = 0, part3 = 0, part4 = 0, part5 = 0;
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
    bugreport_keep_pending(&config, "run 101", "body", files, FILES);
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

    // 4) Runs 101, 102 and 103 lost in a row, then the next start (issue #700).
    printf("4) runs 101, 102 and 103 each lost before their issue, then the next start:\n");
    forget_arrivals();
    remove(pending);
    {
        static const char *const titles[RUNS] = { "run 101", "run 102", "run 103" };
        static const char *const bodies[RUNS] = { "body of run 101", "body of run 102", "body of run 103" };
        int r, k;
        for (r = 0; r < RUNS; r++) {
            add_run_rows(101 + r);
            for (i = 0; i < FILES; i++) {
                files[i].size = sSizes[i];
            }
            if (r == 1) {
                bugreport_keep_pending(&config, titles[r], bodies[r], files, FILES); // Build 4: no report text
            } else {
                sFailIssue = 1;
                status = bugreport_send_to(&config, NULL, titles[r], bodies[r], files, FILES, 8u << 20, NULL, result,
                                           sizeof(result));
                sFailIssue = 0;
                sArmed = 0;
                if (status >= 0) {
                    printf("  run %d's send should have failed before its issue: %d\n", 101 + r, status);
                    part4 = 1;
                }
            }
        }
        sNextIssue = 201;
        sMade = 0;
        status = bugreport_send_pending(&config, "plain title", "plain body", 8u << 20, NULL, result, sizeof(result));
        sArmed = 0;
        if (status != 0) {
            printf("  the next start's send returned %d: %s\n", status, result);
            part4 = 1;
        }
        if (sMade != RUNS) {
            printf("  %d issues made, not %d\n", sMade, RUNS);
            part4 = 1;
        }
        for (r = 0; r < RUNS && r < sMade; r++) {
            char number[8];
            if (strcmp(sMadeTitles[r], titles[r]) != 0 || strncmp(sMadeBodies[r], bodies[r], strlen(bodies[r])) != 0) {
                printf("  issue %d: title \"%s\", text \"%s\", not run %d's\n", 201 + r, sMadeTitles[r],
                       sMadeBodies[r], 101 + r);
                part4 = 1;
            }
            snprintf(number, sizeof(number), "%d", 201 + r);
            for (k = 0; k < FILES; k++) {
                part4 |= check_arrived(&sArrivedBy[r][k], k, number);
            }
        }
        if (file_size(pending) >= 0) {
            printf("  the list is still there after every run went\n");
            part4 = 1;
        }
        for (r = 0; r < RUNS; r++) {
            for (k = 0; k < FILES; k++) {
                for (i = 0; i < MAX_PARTS; i++) {
                    free(sArrivedBy[r][k].parts[i]);
                    sArrivedBy[r][k].parts[i] = NULL;
                }
            }
        }
        sNextIssue = 0;
    }
    printf("%s\n", part4 ? "runs 101-103 sent at the next start: FAILED" : "runs 101-103 sent at the next start: ok");

    // 5) A run's own send in the post-run heap from its first request (builds 4-9: no end-of-run results issue since
    //    run 100; the boot and button sends, with small texts, went). The issue's text is a full one (the summary and
    //    the log's end: 59000 bytes in lines), and no block of 32 KB or more is free while the issue is made.
    printf("5) the issue made with a full report text, no block of 32 KB or more from the start:\n");
    forget_arrivals();
    memset(sArrivedBy, 0, sizeof(sArrivedBy)); // (part 4 freed their parts)
    remove(pending);
    make_files();
    for (i = 0; i < FILES; i++) {
        files[i].size = sSizes[i];
    }
    {
        size_t length = 59000, k;
        char *body = bugreport_body_take(&length);
        if (body == NULL) {
            printf("  no kept text buffer\n");
            part5 = 1;
        } else {
            for (k = 0; k + 1 < length; k++) {
                body[k] = k % 80 == 79 ? '\n' : (k % 80 == 3 ? '"' : (char) ('a' + k % 26)); // Lines, quotes
            }
            body[length - 1] = '\0';
            sRefused = 0;
            sLimit = 32 * 1024;
            sArmed = 1;
            sMade = 0;
            sNextIssue = 301;
            status = bugreport_send_to(&config, NULL, "run 104", body, files, FILES, 8u << 20, NULL, result,
                                       sizeof(result));
            sArmed = 0;
            sLimit = LIMIT;
            if (status != 0 || sMade != 1) {
                printf("  the send returned %d (%d issues made): %s\n", status, sMade, result);
                part5 = 1;
            }
            for (i = 0; i < FILES && sMade == 1; i++) {
                part5 |= check_arrived(&sArrivedBy[0][i], i, "301");
            }
            printf("  (%lu allocations of 32 KB or more refused)\n", sRefused);
            bugreport_body_give(body);
        }
        sNextIssue = 0;
        sMade = 0;
    }
    printf("full report text in the post-run heap: %s\n", part5 ? "FAILED" : "ok");

    forget_arrivals();
    for (i = 0; i < FILES; i++) {
        remove(sPaths[i]);
    }
    remove(pending);
    remove(errors);
    return failed | part2 | part3 | part4 | part5;
}
