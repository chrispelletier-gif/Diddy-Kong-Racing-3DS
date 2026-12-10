/*
 * Host test of the bug report's attachments (port/src/plat/bugreport.c), with a stand-in libcurl (stub_curl/). A file
 * is sent from memory and the same file by its path (DKR_NET_STREAM, read and compressed a piece at a time); each is
 * put back together the way port/tools/bugreport_fetch.py does (the parts' base64 joined, then gunzipped) and must
 * match the original. The streamed file also grows while it is sent, as log.txt can: only its first bytes count.
 * Then the breadcrumbs (plan part E): a send whose second attachment comment fails appends a line to the error log
 * and leaves no trace file, and a later good send keeps that line. Rule K6: built with -DBUGREPORT_BREAK_ERRLOG
 * (bugreport.c skips the append) the test must fail.
 *   gcc -Iport/tools/stub_curl -Iport/src/plat -o t port/tools/bugreport_stream_test.c port/src/plat/bugreport.c -lz
 */
#include "bugreport.h"

#include <curl/curl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>

#include <time.h>

int plat_switch(const char *name, int fallback) {
    (void) name;
    return fallback;
}

unsigned long long plat_time_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (unsigned long long) ts.tv_sec * 1000000000ULL + (unsigned long long) ts.tv_nsec;
}

static int sSleeps;
void plat_sleep_ns(unsigned long long ns) {
    (void) ns;
    sSleeps++; // DKR_NET_YIELD's pauses
}

/* P88 heap census (plat.h): nothing to walk here. */
void plat_heap_census(const char *when) {
    (void) when;
}

void plat_heap_name(const void *block, const char *name) {
    (void) block;
    (void) name;
}

static int sFailAt; // Breadcrumb test: the request number (from 1) that fails, 0 none
static int sRequests;
static int sOomFrom, sOomCount, sBadAt, sSecondParts; // Retry test (DKR_NET_RETRY, DKR_NET_KEEP_GOING)

#define MAX_PARTS 64
static char *sParts[2][MAX_PARTS]; // Each file's parts' base64, by part number
static int sPartCount[2], sDeclared[2];
static const char *sGrowPath;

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

/* Every request of the report: the issue, then the attachment comments ({"body":"...```\n<base64 lines>```..."}). */
long bugreport_test_request(const char *body) {
    const char *marker = strstr(body, "dkr-attachment name=");
    char name[64];
    int part, parts, which;
    const char *start, *end;
    char *text;
    size_t n = 0;

    if (sOomFrom != 0) {
        // Retry test: requests sOomFrom.. fail in libcurl as out of memory (sOomCount of them), sBadAt as GitHub 502.
        sRequests++;
        if (sRequests >= sOomFrom && sRequests < sOomFrom + sOomCount) {
            return -CURLE_OUT_OF_MEMORY;
        }
        if (marker != NULL && strncmp(marker + 20, "second.csv ", 11) == 0) {
            sSecondParts++;
        }
        return sRequests == sBadAt ? 502 : 201;
    }
    if (sFailAt != 0) {
        // Breadcrumb test: only count, and fail the chosen request as GitHub would.
        return ++sRequests == sFailAt ? 502 : 201;
    }
    if (marker == NULL) {
        return 201;
    }
    if (sGrowPath != NULL) {
        // The streamed file grows between its two passes and between its parts.
        FILE *f = fopen(sGrowPath, "ab");
        fputs("grown meanwhile\n", f);
        fclose(f);
    }
    sscanf(marker, "dkr-attachment name=%63s part=%d parts=%d", name, &part, &parts);
    which = strcmp(name, "memory.txt") == 0 ? 0 : 1;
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
    sParts[which][part - 1] = text;
    sPartCount[which]++;
    sDeclared[which] = parts;
    return 201;
}

static int check(int which, const unsigned char *original, unsigned int size) {
    static char joined[4 << 20];
    static unsigned char packed[3 << 20], unpacked[4 << 20];
    size_t length = 0;
    int i, packedSize;
    z_stream z;

    if (sPartCount[which] != sDeclared[which] || sDeclared[which] == 0) {
        printf("file %d: %d parts arrived, %d declared\n", which, sPartCount[which], sDeclared[which]);
        return 1;
    }
    for (i = 0; i < sDeclared[which]; i++) {
        size_t n = strlen(sParts[which][i]);
        memcpy(joined + length, sParts[which][i], n);
        length += n;
    }
    packedSize = decode_base64(joined, length, packed);
    memset(&z, 0, sizeof(z));
    inflateInit2(&z, 15 + 16);
    z.next_in = packed;
    z.avail_in = (uInt) packedSize;
    z.next_out = unpacked;
    z.avail_out = sizeof(unpacked);
    if (inflate(&z, Z_FINISH) != Z_STREAM_END || z.total_out != size || memcmp(unpacked, original, size) != 0) {
        printf("file %d: %lu bytes back, %u sent, %s\n", which, z.total_out, size,
               z.total_out == size ? "bytes differ" : "sizes differ");
        inflateEnd(&z);
        return 1;
    }
    inflateEnd(&z);
    printf("file %d: %u bytes in %d parts, back intact\n", which, size, sDeclared[which]);
    return 0;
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

/* Plan part E: the error log keeps every failure across later good sends, and the trace is gone once a send ends. */
static int breadcrumbs(const unsigned char *data, unsigned int size) {
    const char *trace = "bugreport_trace_test.tmp", *errors = "bugreport_errors_test.tmp";
    const char *path = "bugreport_crumbs_test.tmp";
    BugReportConfig config = { "token", "o/r", "https://api.example", "label", NULL, NULL, "test", NULL, NULL, NULL };
    BugReportFile file;
    char result[300], text[2048];
    long afterFail, afterGood;
    int status, failed = 0;
    FILE *f;

    remove(errors);
    f = fopen(path, "wb");
    fwrite(data, 1, size, f);
    fclose(f);
    memset(&file, 0, sizeof(file));
    file.name = "results.csv";
    file.path = path;
    file.size = size;
    config.tracePath = trace;
    config.errorLogPath = errors;
    sGrowPath = NULL;
    // 1 the issue, 2 the first part, 3 the second part fails
    sFailAt = 3;
    sRequests = 0;
    status = bugreport_send_to(&config, NULL, "crumbs", "body", &file, 1, 900 * 1024, NULL, result, sizeof(result));
    afterFail = file_size(errors);
    if (status != 1) {
        printf("breadcrumbs: the failed send returned %d, expected 1 (partly sent): %s\n", status, result);
        failed = 1;
    }
    if (file_size(trace) >= 0) {
        printf("breadcrumbs: the trace file is still there after the send ended\n");
        failed = 1;
    }
    if (afterFail <= 0) {
        printf("breadcrumbs: the failed send left nothing in the error log\n");
        failed = 1;
    } else {
        f = fopen(errors, "rb");
        text[fread(text, 1, sizeof(text) - 1, f)] = '\0';
        fclose(f);
        if (strstr(text, "partly sent crumbs") == NULL || strstr(text, "part 2 of") == NULL) {
            printf("breadcrumbs: the error line lacks what failed and where: %s\n", text);
            failed = 1;
        }
    }
    sFailAt = 1000000; // Nothing fails
    sRequests = 0;
    status = bugreport_send_to(&config, NULL, "good", "body", &file, 1, 900 * 1024, NULL, result, sizeof(result));
    afterGood = file_size(errors);
    if (status != 0 || afterGood != afterFail) {
        printf("breadcrumbs: good send %d, error log %ld bytes after it (%ld before): it must be kept as it was\n",
               status, afterGood, afterFail);
        failed = 1;
    }
    sFailAt = 0;
    remove(path);
    remove(errors);
    remove(trace);
    printf("%s\n", failed ? "bug report breadcrumbs: FAILED" : "bug report breadcrumbs: ok");
    return failed;
}

static long text_of(const char *path, char *text, size_t size) {
    FILE *f = fopen(path, "rb");
    size_t n;
    text[0] = '\0';
    if (f == NULL) {
        return -1;
    }
    n = fread(text, 1, size - 1, f);
    text[n] = '\0';
    fclose(f);
    return (long) n;
}

/*
 * DKR_NET_RETRY / DKR_NET_KEEP_GOING (Old 3DS Bench 26 and 20, c92e9ab: one "Out of memory" lost every attachment):
 * 1) the first attachment's request fails twice in libcurl as out of memory: the send must still finish whole, with
 * two retry lines and a "sent after 2 retries" line in the error log; 2) the first file's first part fails for good
 * (GitHub 502): the second file must still go, the send ends partly sent and names the first file as not sent.
 * Rule K6: built with -DBUGREPORT_BREAK_RETRY (no retry) part 1 must fail.
 */
static int retries(const unsigned char *data, unsigned int size) {
    const char *errors = "bugreport_retry_errors.tmp", *path = "bugreport_retry_test.tmp";
    BugReportConfig config = { "token", "o/r", "https://api.example", "label", NULL, NULL, "test", NULL, NULL, NULL };
    BugReportFile files[2];
    char result[300], text[4096];
    int status, failed = 0;
    FILE *f;

    remove(errors);
    f = fopen(path, "wb");
    fwrite(data, 1, size, f);
    fclose(f);
    memset(files, 0, sizeof(files));
    files[0].name = "first.csv";
    files[0].path = path;
    files[0].size = size;
    files[1].name = "second.csv";
    files[1].path = path;
    files[1].size = size;
    config.errorLogPath = errors;
    sGrowPath = NULL;

    // 1) request 1 the issue, 2 and 3 out of memory, the 4th (the same comment again) goes
    sOomFrom = 2;
    sOomCount = 2;
    sBadAt = 0;
    sRequests = sSecondParts = 0;
    status = bugreport_send_to(&config, NULL, "retry", "body", files, 2, 2 << 20, NULL, result, sizeof(result));
    text_of(errors, text, sizeof(text));
    if (status != 0) {
        printf("retries: two out-of-memory failures lost the send: %d %s\n", status, result);
        failed = 1;
    }
    if (strstr(text, "retry 1 of 3 after: Out of memory") == NULL || strstr(text, "retry 2 of 3") == NULL ||
        strstr(text, "sent retry after 2 retries") == NULL) {
        printf("retries: the error log lacks the retries: %s\n", text);
        failed = 1;
    }

    // 2) the first file's first part fails for good (502, not retried): the second file still goes
    remove(errors);
    sOomFrom = 1000000;
    sOomCount = 0;
    sBadAt = 2;
    sRequests = sSecondParts = 0;
    status = bugreport_send_to(&config, NULL, "keep", "body", files, 2, 2 << 20, NULL, result, sizeof(result));
    text_of(errors, text, sizeof(text));
    if (status != 1 || strstr(result, "not sent: first.csv") == NULL) {
        printf("keep going: expected partly sent naming first.csv, got %d %s\n", status, result);
        failed = 1;
    }
    if (sSecondParts < 2) {
        printf("keep going: the second file sent %d parts after the first one failed\n", sSecondParts);
        failed = 1;
    }
    if (strstr(text, "not sent first.csv") == NULL) {
        printf("keep going: the error log lacks the lost file: %s\n", text);
        failed = 1;
    }
    sOomFrom = sOomCount = sBadAt = 0;
    remove(errors);
    remove(path);
    printf("%s\n", failed ? "bug report retries: FAILED" : "bug report retries: ok");
    return failed;
}

int main(void) {
    const char *path = "bugreport_stream_test.tmp";
    unsigned int size = 300000, i, seed = 1;
    unsigned char *data = malloc(size);
    BugReportConfig config = { "token", "o/r", "https://api.example", "label", NULL, NULL, "test", NULL, NULL, NULL };
    BugReportFile files[2];
    char result[300];
    FILE *f;
    int status, failed;

    // Text that compresses to several comments (as the results files do): lines of numbers with some noise.
    for (i = 0; i < size; i++) {
        seed = seed * 1103515245u + 12345u;
        data[i] = (i % 61 == 60) ? '\n' : (unsigned char) ('0' + ((seed >> 16) % 10)) ;
    }
    f = fopen(path, "wb");
    fwrite(data, 1, size, f);
    fclose(f);
    memset(files, 0, sizeof(files));
    files[0].name = "memory.txt";
    files[0].data = data;
    files[0].size = size;
    files[1].name = "streamed.txt";
    files[1].path = path;
    files[1].size = size;
    sGrowPath = path;
    status = bugreport_send_to(&config, NULL, "title", "body", files, 2, 900 * 1024, NULL, result, sizeof(result));
    remove(path);
    if (status != 0) {
        printf("send failed: %d %s\n", status, result);
        return 1;
    }
    failed = check(0, data, size) | check(1, data, size);
    if (sDeclared[1] < 2) {
        printf("streamed file fit one part; the test needs several\n");
        failed = 1;
    }
    printf("%s\n", failed ? "bug report attachments: FAILED" : "bug report attachments: ok");
    if (sSleeps < 4) {
        // 300 KB read twice: at least 4 pauses of DKR_NET_YIELD (one per 64 KB)
        printf("the deflate yielded %d times; expected at least 4\n", sSleeps);
        failed = 1;
    }
    failed |= breadcrumbs(data, size);
    failed |= retries(data, size);
    return failed;
}
