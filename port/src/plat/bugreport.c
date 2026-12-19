/* Bug reports as GitHub issues (see bugreport.h). Platform independent apart from the caller's network setup. */
#include "bugreport.h"
#include "curl_common.h"
#include "plat.h"
#include "strbuf.h"

#include <curl/curl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>

/* GitHub refuses bodies over 65536 characters; this leaves room for the wrapper text. */
#define BASE64_PER_COMMENT 56000
#define BASE64_LINE 76

/* DKR_NET_PART_KB (config->partBytes): the base64 text per comment, at most BASE64_PER_COMMENT; a whole number of
 * 4-character groups, so the parts' base64 joins up. The packed bytes per comment are three quarters of it. */
static unsigned int sPartText = BASE64_PER_COMMENT, sPartPacked = BASE64_PER_COMMENT / 4 * 3;
#define PART_GAP_NS 800000000ULL
static unsigned long long sLastPart;

/* Appends text as the inside of a JSON string. */
static void sb_add_json(StrBuf *sb, const char *text) {
    const unsigned char *p;
    for (p = (const unsigned char *) text; *p; p++) {
        char escaped[8];
        switch (*p) {
            case '"':
                sb_add(sb, "\\\"");
                break;
            case '\\':
                sb_add(sb, "\\\\");
                break;
            case '\n':
                sb_add(sb, "\\n");
                break;
            case '\r':
                sb_add(sb, "\\r");
                break;
            case '\t':
                sb_add(sb, "\\t");
                break;
            default:
                if (*p < 0x20) {
                    snprintf(escaped, sizeof(escaped), "\\u%04x", *p);
                    sb_add(sb, escaped);
                } else {
                    sb_add_n(sb, (const char *) p, 1);
                }
                break;
        }
    }
}

static size_t write_response(char *data, size_t size, size_t count, void *user) {
    StrBuf *sb = (StrBuf *) user;
    // Only the start of a response is looked at; the rest is dropped to save memory.
    if (sb->length < 16384) {
        sb_add_n(sb, data, size * count);
    }
    return size * count;
}

/*
 * DKR_NET_REUSE (default 1): one libcurl handle serves every request of a report, so the connection to api.github.com
 * and its TLS session are kept between them. A report is an issue plus a comment per 56 KB of attachment (twenty or
 * more for a full one), and each new connection cost a TCP connect and a TLS handshake: a second or more on the 3DS,
 * several on an Old 3DS. With 0 each request makes its own connection, as before. The updater already reuses its
 * handle (update_3ds.c http_get).
 */
static CURL *sCurl;
static int sReuse;

static CURL *curl_take(void) {
    if (!sReuse) {
        return curl_easy_init();
    }
    if (sCurl == NULL) {
        sCurl = curl_easy_init();
    } else {
        curl_easy_reset(sCurl); // Keeps the open connection and the TLS session.
    }
    return sCurl;
}

static void curl_give_back(CURL *curl) {
    if (!sReuse) {
        curl_easy_cleanup(curl);
    }
}

static void curl_done(void) {
    if (sCurl != NULL) {
        curl_easy_cleanup(sCurl);
        sCurl = NULL;
    }
}

/*
 * Breadcrumbs (always on when the caller gives the paths): before each request the trace file says what is being sent,
 * so a send that freezes the console leaves its last step on the SD card (the next start reports it). Every failed
 * send is appended to the error log, which a later good send does not clear (results_unsent.txt was, so no failed
 * send ever said why).
 */
#define ERROR_LOG_CAP (16 * 1024)
#define SEND_LIMIT_NS (600ULL * 1000000000ULL) /* DKR_NET_LIMIT: the longest one report may take */
static const char *sStep = "start", *sStepFile = "";
static int sStepPart, sStepParts;
static unsigned long long sSendStart;
static int sLimit;

static void trace_step(const char *step, const char *file, int part, int parts) {
    sStep = step;
    sStepFile = file != NULL ? file : "";
    sStepPart = part;
    sStepParts = parts;
}

static void trace_line(const BugReportConfig *config, char *line, size_t size) {
    char extra[360];
    extra[0] = '\0';
    if (config->traceExtra != NULL) {
        config->traceExtra(extra, sizeof(extra));
    }
    snprintf(line, size, "step %s, file %s, part %d of %d, %s%s%llu ms since the send began", sStep,
             sStepFile[0] != '\0' ? sStepFile : "-", sStepPart, sStepParts, extra, extra[0] != '\0' ? ", " : "",
             (plat_time_ns() - sSendStart) / 1000000ULL);
}

static void trace_write(const BugReportConfig *config) {
    char line[640];
    FILE *file;
    if (config->tracePath == NULL) {
        return;
    }
    trace_line(config, line, sizeof(line));
    file = fopen(config->tracePath, "w");
    if (file != NULL) {
        fprintf(file, "%s\n", line);
        fclose(file);
    }
}

/* Appends text (one line) to the error log; past ERROR_LOG_CAP only its newer half is kept. */
static void error_log_append(const char *path, const char *text) {
    FILE *file;
    long size = 0;
    if (path == NULL) {
        return;
    }
#ifdef BUGREPORT_BREAK_ERRLOG
    // Rule K6: the append left out on purpose; bugreport_stream_test must report it.
    (void) file;
    (void) size;
    (void) text;
    return;
#else
    file = fopen(path, "rb");
    if (file != NULL) {
        fseek(file, 0, SEEK_END);
        size = ftell(file);
        if (size + (long) strlen(text) + 2 > ERROR_LOG_CAP) {
            static char sKeep[ERROR_LOG_CAP / 2];
            size_t n;
            const char *start;
            fseek(file, size - (long) sizeof(sKeep) + 1, SEEK_SET);
            n = fread(sKeep, 1, sizeof(sKeep) - 1, file);
            sKeep[n] = '\0';
            fclose(file);
            start = strchr(sKeep, '\n'); // From a whole line
            file = fopen(path, "wb");
            if (file != NULL) {
                fputs("(older lines dropped)\n", file);
                fputs(start != NULL ? start + 1 : sKeep, file);
                fclose(file);
            }
        } else {
            fclose(file);
        }
    }
    file = fopen(path, "ab");
    if (file != NULL) {
        fprintf(file, "%s\n", text);
        fclose(file);
    }
#endif
}

/* Sends JSON to apiUrl + path with method (NULL: POST). Returns the HTTP status (0 if the request failed), with the
 * response in response. */
static long send_json_once(const BugReportConfig *config, const char *method, const char *path, const char *json,
                           StrBuf *response, char *error, size_t errorSize, int *retryable) {
    CURL *curl = curl_take();
    struct curl_slist *headers = NULL;
    char url[512], auth[512], curlError[CURL_ERROR_SIZE];
    long status = 0;
    CURLcode code;

    *retryable = 0;
    if (curl == NULL) {
        snprintf(error, errorSize, "out of memory (curl)");
        *retryable = 1;
        return 0;
    }
    if (sLimit && plat_time_ns() - sSendStart > SEND_LIMIT_NS) {
        // DKR_NET_LIMIT: the files not sent stay on the SD card for "Send test results again".
        curl_give_back(curl);
        snprintf(error, errorSize, "gave up after 10 minutes");
        return 0;
    }
    trace_write(config);
    snprintf(url, sizeof(url), "%s%s", config->apiUrl, path);
    snprintf(auth, sizeof(auth), "Authorization: Bearer %s", config->token);
    headers = curl_slist_append(headers, auth);
    headers = curl_slist_append(headers, "Accept: application/vnd.github+json");
    headers = curl_slist_append(headers, "Content-Type: application/json");
    headers = curl_slist_append(headers, "X-GitHub-Api-Version: 2022-11-28");
    curlError[0] = '\0';
    curl_common_setup(curl, url, headers, config->userAgent != NULL ? config->userAgent : "dkr-bugreport",
                      write_response, response, curlError, config->caFile, config->caPem);
    if (method != NULL) {
        curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, method);
    }
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, json);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, (long) strlen(json));
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 120L);
    if (sLimit) {
        // DKR_NET_LIMIT: a request that moves nothing for 30 s ends then, not at the 120 s timeout.
        curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 1L);
        curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, 30L);
    }
    code = curl_easy_perform(curl);
    if (code != CURLE_OK) {
        snprintf(error, errorSize, "%s", curlError[0] != '\0' ? curlError : curl_easy_strerror(code));
        // Failures where GitHub can't have taken the request (so a second try can't post a comment twice).
        *retryable = code == CURLE_OUT_OF_MEMORY || code == CURLE_COULDNT_RESOLVE_HOST ||
                     code == CURLE_COULDNT_CONNECT || code == CURLE_SSL_CONNECT_ERROR || code == CURLE_SEND_ERROR;
    } else {
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
    }
    curl_slist_free_all(headers);
    curl_give_back(curl);
    return status;
}

/*
 * DKR_NET_RETRY (default 3, 0 = the old way): a request that fails before GitHub could have taken it (out of memory,
 * no connection, the TLS handshake or the upload cut short) is tried again, up to this many times, after 2, 4 and
 * 8 s, on a new connection (the old one and its TLS state freed first). Old 3DS Bench 26 and Bench 20 (c92e9ab,
 * 2026-12-01): the issue went up, then the first attachment's request failed with "Out of memory" while the heap had
 * 1.9 MB free in one block a moment later: something else held the memory for a few seconds, and every file was lost
 * because the send stopped at the first failure. Each retry is written to the error log with the heap at that moment
 * (send_errors.txt), so what held the memory can be found.
 */
static int sRetries, sRetryCount, sKeepGoing;
static void error_log_append(const char *path, const char *text);
static void trace_line(const BugReportConfig *config, char *line, size_t size);

static void retry_log(const BugReportConfig *config, int attempt, const char *error) {
    char where[640], line[1000];
    trace_line(config, where, sizeof(where));
    snprintf(line, sizeof(line), "retry %d of %d after: %s (at %s)", attempt + 1, sRetries, error, where);
    error_log_append(config->errorLogPath, line);
    sRetryCount++;
}

static long send_json(const BugReportConfig *config, const char *method, const char *path, const char *json,
                      StrBuf *response, char *error, size_t errorSize) {
    int attempt, retryable;
    long status;
    for (attempt = 0;; attempt++) {
        status = send_json_once(config, method, path, json, response, error, errorSize, &retryable);
#ifdef BUGREPORT_BREAK_RETRY
        retryable = 0; // Rule K6: no retry; bugreport_stream_test must report the lost attachment
#endif
        if (status != 0 || !retryable || attempt >= sRetries ||
            (sLimit && plat_time_ns() - sSendStart > SEND_LIMIT_NS)) {
            return status;
        }
        retry_log(config, attempt, error);
        sb_free(response); // A partial answer of the failed try is not kept
        curl_done(); // Its connection and TLS state go; the next try makes new ones
        plat_sleep_ns(2000000000ULL << attempt);
    }
}

/* Copies the string value of "key" in a JSON response (the first one, which for an issue is the issue's own). */
static int json_find_string(const char *json, const char *key, char *out, size_t outSize) {
    char pattern[64];
    const char *p, *end;
    snprintf(pattern, sizeof(pattern), "\"%s\"", key);
    p = (json != NULL) ? strstr(json, pattern) : NULL;
    if (p == NULL) {
        return 0;
    }
    p = strchr(p + strlen(pattern), '"');
    if (p == NULL) {
        return 0;
    }
    p++;
    end = strchr(p, '"');
    if (end == NULL || (size_t) (end - p) >= outSize) {
        return 0;
    }
    memcpy(out, p, end - p);
    out[end - p] = '\0';
    return 1;
}

static void describe_failure(long status, const StrBuf *response, const char *curlError, char *result,
                             size_t resultSize) {
    char message[160];
    if (status == 0) {
        snprintf(result, resultSize, "could not reach GitHub: %s", curlError);
    } else if (json_find_string(response->data, "message", message, sizeof(message))) {
        snprintf(result, resultSize, "GitHub said %ld: %s", status, message);
    } else {
        snprintf(result, resultSize, "GitHub said %ld", status);
    }
}

/* gzip compresses data. Returns a malloc'd buffer, or NULL. */
static unsigned char *gzip(const unsigned char *data, unsigned int size, unsigned int *outSize) {
    z_stream stream;
    uLong bound;
    unsigned char *out;

    memset(&stream, 0, sizeof(stream));
    if (deflateInit2(&stream, 6, Z_DEFLATED, 15 + 16, 8, Z_DEFAULT_STRATEGY) != Z_OK) {
        return NULL;
    }
    bound = deflateBound(&stream, size) + 32;
    out = malloc(bound);
    if (out == NULL) {
        deflateEnd(&stream);
        return NULL;
    }
    stream.next_in = (Bytef *) data;
    stream.avail_in = size;
    stream.next_out = out;
    stream.avail_out = bound;
    if (deflate(&stream, Z_FINISH) != Z_STREAM_END) {
        deflateEnd(&stream);
        free(out);
        return NULL;
    }
    *outSize = stream.total_out;
    deflateEnd(&stream);
    return out;
}

static char *base64(const unsigned char *data, unsigned int size, size_t *outLength) {
    static const char sDigits[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t length = ((size + 2) / 3) * 4;
    char *out = malloc(length + 1);
    unsigned int i;
    char *p = out;

    if (out == NULL) {
        return NULL;
    }
    for (i = 0; i + 2 < size; i += 3) {
        unsigned int v = (data[i] << 16) | (data[i + 1] << 8) | data[i + 2];
        *p++ = sDigits[v >> 18];
        *p++ = sDigits[(v >> 12) & 63];
        *p++ = sDigits[(v >> 6) & 63];
        *p++ = sDigits[v & 63];
    }
    if (i < size) {
        unsigned int v = data[i] << 16;
        if (i + 1 < size) {
            v |= data[i + 1] << 8;
        }
        *p++ = sDigits[v >> 18];
        *p++ = sDigits[(v >> 12) & 63];
        *p++ = (i + 1 < size) ? sDigits[(v >> 6) & 63] : '=';
        *p++ = '=';
    }
    *p = '\0';
    *outLength = length;
    return out;
}

static void out_of_memory(char *result, size_t resultSize, const char *what, size_t bytes);
static int json_fixed(StrBuf *sb, const char *text);

static long post_comment(const BugReportConfig *config, const char *commentsPath, const char *text, char *result,
                         size_t resultSize) {
    StrBuf json = { 0 }, response = { 0 };
    char curlError[CURL_ERROR_SIZE];
    long status;
    int fixed = json_fixed(&json, text);

    for (;;) {
        sb_add(&json, "{\"body\":\"");
        sb_add_json(&json, text);
        sb_add(&json, "\"}");
        if (!json.failed || !fixed) {
            break;
        }
        memset(&json, 0, sizeof(json)); // Too big for the kept buffers: the old way
        fixed = 0;
    }
    if (json.failed) {
        out_of_memory(result, resultSize, "comment JSON", json.capacity * 2);
        sb_free(&json);
        return 0;
    }
    curlError[0] = '\0';
    status = send_json(config, NULL, commentsPath, json.data, &response, curlError, sizeof(curlError));
    if (status != 201) {
        describe_failure(status, &response, curlError, result, resultSize);
    }
    sb_free(&json);
    sb_free(&response);
    return status;
}

/*
 * The moment an allocation of the send fails, what it was and the heap right then (config->traceExtra), before
 * anything is freed: send_errors.txt said "out of memory" with 2.3 MB free in one block a moment later (run 9,
 * c34973f), which said nothing about the failure itself. The text goes into the failure's result.
 */
static const BugReportConfig *sConfig;
static char sOomText[480];

static void out_of_memory(char *result, size_t resultSize, const char *what, size_t bytes) {
    char extra[360];
    extra[0] = '\0';
    if (sConfig != NULL && sConfig->traceExtra != NULL) {
        sConfig->traceExtra(extra, sizeof(extra));
    }
    snprintf(sOomText, sizeof(sOomText), "out of memory (%s, %lu bytes%s%s)", what, (unsigned long) bytes,
             extra[0] != '\0' ? "; at that moment " : "", extra);
    snprintf(result, resultSize, "%s", sOomText);
    plat_heap_census("at a send's out of memory"); /* P88: log.txt gets what held the heap */
}

/*
 * DKR_NET_FIXED (default 1, 0 = the old way): every attachment comment is made in one set of buffers, taken once (at
 * start-up on an Old 3DS, bugreport_reserve_buffers, else at the first send) and kept: the compressor and its zlib
 * state, the packed bytes, and the request's JSON, written in place. The old way took about 450 KB in pieces for each
 * comment (the packed bytes, their base64, the comment text and its JSON copy, each grown by doubling), and after a
 * long Old 3DS run those failed: run 9 (200 races, c34973f) made its issue and then lost every file over 50 KB with
 * "out of memory" at its first part, before any network request, while the small files went (#686); Bench 20 and 26
 * (#677, #680) lost theirs the same way inside libcurl. With the buffers kept, a part allocates nothing of its own.
 */
#define ZMEM_SIZE (80 * 1024) /* zlib's state for windowBits 13, memLevel 6: 71.5 KB with 64-bit pointers, less on the 3DS */
#define JSON_MAX (BASE64_PER_COMMENT + (BASE64_PER_COMMENT / BASE64_LINE + 2) * 2 + 1024)
#define STREAM_IN 16384

typedef struct Packer {
    z_stream z;
    FILE *file;
    unsigned int left; /* Bytes of the file still to read. */
    unsigned int sinceYield; /* DKR_NET_YIELD: bytes read since the last pause */
    int done;
    unsigned char in[STREAM_IN];
} Packer;

typedef struct SendBuffers {
    Packer packer;
    unsigned char packed[BASE64_PER_COMMENT / 4 * 3];
    char json[JSON_MAX];
    size_t zUsed;
    unsigned char zmem[ZMEM_SIZE] __attribute__((aligned(16)));
} SendBuffers;

static SendBuffers *sFixed; /* Kept once made */
static int sUseFixed;

/*
 * DKR_SEND_JSON_FIXED (default 1, 0 = the old way; 2026-12-11): the JSON of the issue (its title and the whole report
 * text) and of the comments that are not attachment parts is written in the kept send buffers (DKR_NET_FIXED; about
 * 194 KB, idle until the attachments start), not in a string grown by doubling in the heap. With a full report text
 * (up to 60000 bytes, more once escaped) that string needed one block of 64-128 KB, which the Old 3DS heap no longer
 * has after a run: every end-of-run results send since run 100 (2026-12-07) stopped at "creating the issue" with
 * "out of memory (issue JSON ...)" before any network request, while the start-up and button sends (short texts,
 * or a fresh heap) went. A JSON too big for the buffers falls back to the old way.
 */
static int json_fixed(StrBuf *sb, const char *text) {
#ifdef BUGREPORT_BREAK_ISSUE_JSON
    (void) sb;
    (void) text;
    return 0; // Rule K6: grown in the heap, as before; bugreport_longrun_test part 5 must fail
#else
    if (sFixed == NULL || plat_switch("DKR_SEND_JSON_FIXED", 1) == 0) {
        return 0;
    }
    if (text >= (const char *) sFixed && text < (const char *) sFixed + sizeof(SendBuffers)) {
        return 0; // The text itself is in the buffers (never today): it would be written over
    }
    sb_fixed(sb, (char *) sFixed, sizeof(SendBuffers));
    return 1;
#endif
}

int bugreport_reserve_buffers(void) {
    if (sFixed == NULL) {
        sFixed = malloc(sizeof(SendBuffers));
        plat_heap_name(sFixed, "send buffers");
    }
    return sFixed != NULL ? (int) (sizeof(SendBuffers) / 1024) : 0;
}

/*
 * DKR_SEND_BODY_KEEP (default 1; build 4, 2026-12-09): the report's text (its issue body, up to 60000 bytes) is
 * written in a buffer kept from start-up on an Old 3DS (bugreport_reserve_body), and failing that in the largest
 * block of 60000, 30000, 15000 or 7500 bytes that malloc gives. Old 3DS run 100 (af62432, Bench 32, 2026-12-07) and
 * build 4's Confirm bench and Bench 31 (e21d71f, 2026-12-09) made no issue at all: the text's one malloc of 60000
 * failed the moment the results went (the game still running, before the send held it), so bugreport_3ds.c returned
 * before any network work, and with nothing in send_errors.txt (until DKR_SEND_ERROR_FIX) and no resend list. One
 * buffer is kept; a second report at the same time takes the malloc way.
 */
#define BODY_KEEP_BYTES 60000
static char *sBodyKeep;
static volatile int sBodyKeepBusy;

int bugreport_reserve_body(void) {
    if (sBodyKeep == NULL) {
        sBodyKeep = malloc(BODY_KEEP_BYTES);
        plat_heap_name(sBodyKeep, "report text");
    }
    return sBodyKeep != NULL ? BODY_KEEP_BYTES / 1024 : 0;
}

char *bugreport_body_take(size_t *capacity) {
    size_t want = *capacity, size;
    char *body;
#ifndef BUGREPORT_BREAK_BODY
    if (sBodyKeep != NULL && want <= BODY_KEEP_BYTES && !__sync_lock_test_and_set(&sBodyKeepBusy, 1)) {
        return sBodyKeep;
    }
    for (size = want; size >= 7500; size /= 2) {
#else
    for (size = want; size >= want; size /= 2) { // Rule K6: one try of the full size, as before
#endif
        if ((body = malloc(size)) != NULL) {
            *capacity = size;
            return body;
        }
    }
    return NULL;
}

void bugreport_body_give(char *body) {
    if (body != NULL && body == sBodyKeep) {
        __sync_lock_release(&sBodyKeepBusy);
    } else {
        free(body);
    }
}

/* zlib's memory, from the kept buffers: one compressor at a time, so each deflateInit2 starts it again. */
static voidpf zmem_alloc(voidpf opaque, uInt items, uInt size) {
    SendBuffers *b = (SendBuffers *) opaque;
    size_t n = ((size_t) items * size + 15) & ~(size_t) 15;
    voidpf p;
    if (b->zUsed + n > ZMEM_SIZE) {
        return Z_NULL;
    }
    p = b->zmem + b->zUsed;
    b->zUsed += n;
    return p;
}

static void zmem_free(voidpf opaque, voidpf address) {
    (void) opaque;
    (void) address;
}

/* Appends text to the fixed JSON buffer as the inside of a JSON string. Returns 0, or -1 if it does not fit. */
static int fixed_add_json(size_t *at, const char *text, size_t n) {
    char *json = sFixed->json;
    size_t i;
    for (i = 0; i < n; i++) {
        unsigned char c = (unsigned char) text[i];
        if (*at + 7 >= JSON_MAX) {
            return -1;
        }
        if (c == '"' || c == '\\') {
            json[(*at)++] = '\\';
            json[(*at)++] = (char) c;
        } else if (c == '\n') {
            json[(*at)++] = '\\';
            json[(*at)++] = 'n';
        } else if (c < 0x20) {
            *at += (size_t) snprintf(json + *at, 7, "\\u%04x", c);
        } else {
            json[(*at)++] = (char) c;
        }
    }
    json[*at] = '\0';
    return 0;
}

/* The comment's text as post_part makes it (header, base64 lines, end), written straight into the fixed buffer as
 * the request's JSON. Returns 0, or -1 if it does not fit. */
static int fixed_part_json(const char *header, const char *text, size_t length) {
    size_t at = 0, offset;
    memcpy(sFixed->json, "{\"body\":\"", 9);
    at = 9;
    if (fixed_add_json(&at, header, strlen(header)) != 0) {
        return -1;
    }
    for (offset = 0; offset < length; offset += BASE64_LINE) {
        size_t n = (length - offset < BASE64_LINE) ? length - offset : BASE64_LINE;
        if (text >= sFixed->json && text < sFixed->json + JSON_MAX && sFixed->json + at + 2 > text + offset) {
            return -1; // The JSON would catch up with the base64 it is made from (it can't at these sizes)
        }
        if (fixed_add_json(&at, text + offset, n) != 0 || fixed_add_json(&at, "\n", 1) != 0) {
            return -1;
        }
    }
    if (fixed_add_json(&at, "```\n\n</details>\n", 17) != 0 || at + 3 >= JSON_MAX) {
        return -1;
    }
    memcpy(sFixed->json + at, "\"}", 3);
    return 0;
}

/* Base64 of data into out (room for ((size + 2) / 3) * 4 + 1). Returns the length. */
static size_t base64_into(const unsigned char *data, unsigned int size, char *out) {
    static const char sDigits[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    unsigned int i;
    char *p = out;
    for (i = 0; i + 2 < size; i += 3) {
        unsigned int v = (data[i] << 16) | (data[i + 1] << 8) | data[i + 2];
        *p++ = sDigits[v >> 18];
        *p++ = sDigits[(v >> 12) & 63];
        *p++ = sDigits[(v >> 6) & 63];
        *p++ = sDigits[v & 63];
    }
    if (i < size) {
        unsigned int v = data[i] << 16;
        if (i + 1 < size) {
            v |= data[i + 1] << 8;
        }
        *p++ = sDigits[v >> 18];
        *p++ = sDigits[(v >> 12) & 63];
        *p++ = (i + 1 < size) ? sDigits[(v >> 6) & 63] : '=';
        *p++ = '=';
    }
    *p = '\0';
    return (size_t) (p - out);
}

/* Posts one comment of a file's attachment: text is that part's base64 (a whole number of 4-character groups but the
 * last). Returns 0, or -1 with result saying why (-2: out of memory before the request, which a retry may get past). */
static int post_part(const BugReportConfig *config, const char *commentsPath, const BugReportFile *file, int part,
                     int parts, const char *text, size_t length, BugReportProgress progress, char *result,
                     size_t resultSize) {
    StrBuf comment = { 0 };
    char line[256];
    size_t offset;

    if (progress != NULL) {
        snprintf(line, sizeof(line), "Sending %s (%d of %d)", file->name, part + 1, parts);
        progress(line);
    }
    trace_step("attachment", file->name, part + 1, parts);
    if (sPartText < BASE64_PER_COMMENT) {
        // Smaller parts mean more comments: at most one each PART_GAP_NS, inside GitHub's 80 a minute for content.
        unsigned long long now = plat_time_ns();
        if (sLastPart != 0 && now - sLastPart < PART_GAP_NS) {
            plat_sleep_ns(PART_GAP_NS - (now - sLastPart));
        }
        sLastPart = plat_time_ns();
    }
    snprintf(line, sizeof(line),
             "<details><summary>Attachment %s, part %d of %d</summary>\n\n"
             "<!-- dkr-attachment name=%s part=%d parts=%d size=%u encoding=gzip+base64 -->\n\n```\n",
             file->name, part + 1, parts, file->name, part + 1, parts, file->size);
    if (sUseFixed) {
        // DKR_NET_FIXED: the JSON made in place; nothing allocated here.
        StrBuf response = { 0 };
        char curlError[CURL_ERROR_SIZE];
        long status;
        if (fixed_part_json(line, text, length) != 0) {
            snprintf(result, resultSize, "a part of %s did not fit its buffer", file->name);
            return -1;
        }
        curlError[0] = '\0';
        status = send_json(config, NULL, commentsPath, sFixed->json, &response, curlError, sizeof(curlError));
        if (status != 201) {
            describe_failure(status, &response, curlError, result, resultSize);
        }
        sb_free(&response);
        return status == 201 ? 0 : -1;
    }
    sb_add(&comment, line);
    for (offset = 0; offset < length; offset += BASE64_LINE) {
        size_t n = (length - offset < BASE64_LINE) ? length - offset : BASE64_LINE;
        sb_add_n(&comment, text + offset, n);
        sb_add(&comment, "\n");
    }
    sb_add(&comment, "```\n\n</details>\n");
    if (comment.failed) {
        out_of_memory(result, resultSize, "comment text", comment.capacity * 2);
        sb_free(&comment);
        return -2;
    }
    if (post_comment(config, commentsPath, comment.data, result, resultSize) != 201) {
        sb_free(&comment);
        return strncmp(result, "out of memory", 13) == 0 ? -2 : -1;
    }
    sb_free(&comment);
    return 0;
}

/* post_part, and a part lost to out of memory before its request tried again as DKR_NET_RETRY does libcurl's
 * failures (2, 4, 8 s, after freeing the connection). */
static void retry_log(const BugReportConfig *config, int attempt, const char *error);

static int post_part_retried(const BugReportConfig *config, const char *commentsPath, const BugReportFile *file,
                             int part, int parts, const char *text, size_t length, BugReportProgress progress,
                             char *result, size_t resultSize) {
    int attempt, outcome;
    for (attempt = 0;; attempt++) {
        outcome = post_part(config, commentsPath, file, part, parts, text, length, progress, result, resultSize);
#ifdef BUGREPORT_BREAK_RETRY
        if (outcome == -2) {
            outcome = -1; // Rule K6: no retry
        }
#endif
        if (outcome != -2 || attempt >= sRetries || (sLimit && plat_time_ns() - sSendStart > SEND_LIMIT_NS)) {
            return outcome == -2 ? -1 : outcome;
        }
        retry_log(config, attempt, result);
        curl_done();
        plat_sleep_ns(2000000000ULL << attempt);
    }
}

/*
 * DKR_NET_STREAM (default 1): a file attached by its path is read from the SD card and compressed a piece at a time,
 * so a report never holds a whole file, its gzip copy and its base64 copy at once. On an Old 3DS after a long switch
 * bench the heap has about 2 MB free in pieces: the results files (350-550 KB each) could not be loaded, and the
 * network's own buffer (net_3ds_begin, 256 KB to 1 MB) did not fit after them, so the whole report failed (runs 52
 * and 54). The file is compressed twice: once to count its parts (each comment's header says how many), then again
 * to send them. zlib gives the same bytes both times; only the first size bytes are read, so a log that grows
 * meanwhile still matches. A smaller window (8 KB, about 50 KB of zlib state instead of about 260 KB) costs a little
 * compression.
 */
#define YIELD_EVERY 65536
static int sYield;
static unsigned int sLastPacked; /* stream_file: the compressed size its last count found (DKR_NET_TAIL) */

/* Reads file->size bytes of file->path from byte from (DKR_NET_TAIL: a tail's start; 0 otherwise). */
static int packer_open(Packer *p, const BugReportFile *file, unsigned int from) {
    memset(&p->z, 0, sizeof(p->z));
    if (sUseFixed) {
        sFixed->zUsed = 0;
        p->z.zalloc = zmem_alloc;
        p->z.zfree = zmem_free;
        p->z.opaque = sFixed;
    }
    p->left = file->size;
    p->sinceYield = 0;
    p->done = 0;
    p->file = fopen(file->path, "rb");
    if (p->file == NULL) {
        return -1;
    }
    if (from > 0 && fseek(p->file, (long) from, SEEK_SET) != 0) {
        fclose(p->file);
        p->file = NULL;
        return -1;
    }
    if (deflateInit2(&p->z, 6, Z_DEFLATED, 13 + 16, 6, Z_DEFAULT_STRATEGY) != Z_OK) {
        fclose(p->file);
        p->file = NULL;
        return -1;
    }
    return 0;
}

static void packer_close(Packer *p) {
    if (p->file != NULL) {
        deflateEnd(&p->z);
        fclose(p->file);
        p->file = NULL;
    }
}

/* Fills out with the next compressed bytes (fewer only at the end); *got is how many. -1 if the file can't be read. */
static int packer_read(Packer *p, unsigned char *out, unsigned int outSize, unsigned int *got) {
    p->z.next_out = out;
    p->z.avail_out = outSize;
    while (p->z.avail_out > 0 && !p->done) {
        int status;
        if (p->z.avail_in == 0 && p->left > 0) {
            size_t want = p->left < STREAM_IN ? p->left : STREAM_IN;
            if (fread(p->in, 1, want, p->file) != want) {
                return -1; // The file got shorter
            }
            p->left -= (unsigned int) want;
            p->sinceYield += (unsigned int) want;
            if (p->sinceYield >= YIELD_EVERY && sYield) {
                // DKR_NET_YIELD (default 1): 1 ms off the core every 64 KB read, so the threads of the sender's
                // priority and below (the GSP events, the watchdog, the bottom screen) get to run during the deflate.
                p->sinceYield = 0;
                plat_sleep_ns(1000000ULL);
            }
            p->z.next_in = p->in;
            p->z.avail_in = (uInt) want;
        }
        status = deflate(&p->z, p->left == 0 && p->z.avail_in == 0 ? Z_FINISH : Z_NO_FLUSH);
        if (status == Z_STREAM_END) {
            p->done = 1;
        } else if (status != Z_OK && status != Z_BUF_ERROR) {
            return -1;
        }
    }
    *got = outSize - p->z.avail_out;
    return 0;
}

/* Returns as post_file does. Sends file->size bytes from byte from of the file. */
static int stream_file(const BugReportConfig *config, const char *commentsPath, const BugReportFile *file,
                       unsigned int from, unsigned int *budget, BugReportProgress progress, char *result,
                       size_t resultSize) {
    Packer *packer;
    unsigned char *packed;
    unsigned int packedSize = 0, got = 0, sent = 0;
    int parts, part, outcome = 0;

    if (sUseFixed) {
        packer = &sFixed->packer;
        packed = sFixed->packed;
    } else {
        packer = malloc(sizeof(Packer));
        packed = malloc(sPartPacked);
        if (packer == NULL || packed == NULL) {
            free(packer);
            free(packed);
            out_of_memory(result, resultSize, packer == NULL ? "compressor" : "packed part",
                          packer == NULL ? sizeof(Packer) : sPartPacked);
            return -1;
        }
    }
    // First pass: the compressed size, for the budget and the number of parts.
    trace_step("compressing (counting parts)", file->name, 0, 0);
    trace_write(config);
    if (packer_open(packer, file, from) != 0) {
        outcome = 1;
        goto out;
    }
    do {
        if (packer_read(packer, packed, sPartPacked, &got) != 0) {
            packer_close(packer);
            outcome = 1;
            goto out;
        }
        packedSize += got;
    } while (got == sPartPacked);
    packer_close(packer);
    sLastPacked = packedSize;
    if (packedSize > *budget) {
        outcome = 1;
        goto out;
    }
    *budget -= packedSize;
    parts = (int) ((packedSize + sPartPacked - 1) / sPartPacked);
    if (parts == 0) {
        parts = 1;
    }
    // Second pass: each comment's share, compressed again and sent.
    if (packer_open(packer, file, from) != 0) {
        snprintf(result, resultSize, "could not open %s again", file->name);
        outcome = -1;
        goto out;
    }
    for (part = 0; part < parts; part++) {
        size_t textLength = 0;
        char *text;
        if (packer_read(packer, packed, sPartPacked, &got) != 0 || (part + 1 < parts && got != sPartPacked)) {
            snprintf(result, resultSize, "%s changed while it was sent", file->name);
            outcome = -1;
            break;
        }
        sent += got;
        if (sUseFixed) {
            // The base64 goes at the end of the JSON buffer, past where the JSON written from it can reach.
            text = sFixed->json + JSON_MAX - (BASE64_PER_COMMENT + 1);
            textLength = base64_into(packed, got, text);
            outcome = post_part_retried(config, commentsPath, file, part, parts, text, textLength, progress, result,
                                        resultSize);
        } else {
            text = base64(packed, got, &textLength);
            if (text == NULL) {
                out_of_memory(result, resultSize, "base64 part", ((size_t) got + 2) / 3 * 4 + 1);
                outcome = -1;
                break;
            }
            outcome = post_part_retried(config, commentsPath, file, part, parts, text, textLength, progress, result,
                                        resultSize);
            free(text);
        }
        if (outcome != 0) {
            break;
        }
    }
    if (outcome == 0 && sent != packedSize) {
        snprintf(result, resultSize, "%s changed while it was sent", file->name);
        outcome = -1;
    }
    packer_close(packer);
out:
    if (!sUseFixed) {
        free(packer);
        free(packed);
    }
    return outcome;
}

/*
 * DKR_NET_TAIL (default 1, 2026-12-18): a file by its path too big for what is left of the report's budget sends its
 * last bytes instead of nothing, as "<name>.tail" (its own name, so bugreport_fetch.py writes it beside the others).
 * #745: autorun_cores.txt (3,806,957 bytes after a 10.5 h lean run) was over the 900 KB cap and stayed on the SD card;
 * its end (the last races) is the part a long run's report is read for. The tail's size is the budget scaled by the
 * whole file's compression, less an eighth, halved (up to 3 times) while it still does not fit; under TAIL_MIN it is
 * not worth a comment. The tail starts mid-line. sTailSent: the tail's bytes, for the "too big" list.
 * Rule K6: -DBUGREPORT_BREAK_TAIL (no tail) fails port/tools/bugreport_tail_test.c.
 */
#define TAIL_MIN 16384
static int sTail;
static unsigned int sTailSent;

/* As post_file, and 2 when only the file's tail was sent (sTailSent bytes). */
static int post_file_streamed(const BugReportConfig *config, const char *commentsPath, const BugReportFile *file,
                              unsigned int *budget, BugReportProgress progress, char *result, size_t resultSize) {
    unsigned int startBudget = *budget;
    int outcome = stream_file(config, commentsPath, file, 0, budget, progress, result, resultSize), tries;
    unsigned long long tail;
    char tailName[80];
    BugReportFile tailFile;
#ifdef BUGREPORT_BREAK_TAIL
    return outcome;
#endif
    if (outcome != 1 || !sTail || sLastPacked == 0 || startBudget == 0) {
        return outcome;
    }
    tail = (unsigned long long) startBudget * file->size / sLastPacked;
    tail -= tail / 8;
    snprintf(tailName, sizeof(tailName), "%s.tail", file->name);
    tailFile = *file;
    tailFile.name = tailName;
    for (tries = 0; tries < 4 && tail >= TAIL_MIN && tail < file->size; tries++, tail /= 2) {
        tailFile.size = (unsigned int) tail;
        *budget = startBudget;
        outcome = stream_file(config, commentsPath, &tailFile, file->size - tailFile.size, budget, progress, result,
                              resultSize);
        if (outcome != 1) {
            sTailSent = outcome == 0 ? tailFile.size : 0;
            return outcome == 0 ? 2 : outcome;
        }
    }
    *budget = startBudget;
    return 1;
}

/* Posts one file as comments. Returns 0 on success, 1 if it was too big, 2 if only its tail was sent (DKR_NET_TAIL),
   -1 if posting failed (result says why). */
static int post_file(const BugReportConfig *config, const char *commentsPath, const BugReportFile *file,
                     unsigned int *budget, BugReportProgress progress, char *result, size_t resultSize) {
    unsigned int packedSize = 0;
    unsigned char *packed;
    size_t textLength = 0, offset;
    char *text;
    int parts, part;

    if (file->data == NULL) {
        return post_file_streamed(config, commentsPath, file, budget, progress, result, resultSize);
    }
    packed = gzip(file->data, file->size, &packedSize);
    if (packed == NULL) {
        return 1;
    }
    if (packedSize > *budget) {
        free(packed);
        return 1;
    }
    *budget -= packedSize;
    text = base64(packed, packedSize, &textLength);
    free(packed);
    if (text == NULL) {
        return 1;
    }
    parts = (int) ((textLength + sPartText - 1) / sPartText);
    if (parts == 0) {
        parts = 1;
    }
    for (part = 0, offset = 0; part < parts; part++) {
        size_t end = offset + sPartText;
        if (end > textLength) {
            end = textLength;
        }
        if (post_part_retried(config, commentsPath, file, part, parts, text + offset, end - offset, progress, result,
                              resultSize) != 0) {
            free(text);
            return -1;
        }
        offset = end;
    }
    free(text);
    return 0;
}

/*
 * DKR_NET_RESEND_BOOT (config->pendingPath, the results sends): the files a send could not attach are listed on the SD
 * card (send_pending.txt: the issue, then each file's name and size), and the next start sends them to that issue
 * (bugreport_send_pending), before the game has used the heap. A send that could not make its issue lists every file
 * with no issue, and the next start makes it. Each start counts a try; after PENDING_TRIES the list is dropped (the
 * files stay on the card for Send test results again). A file whose size changed since (a new run wrote it) is not
 * sent to the old issue.
 */
#define PENDING_TRIES 3
static char sIssueNumber[32]; /* The issue this send made or added to ("" if none yet) */
static int sPendingTries;     /* The tries of the pending list being sent (bugreport_send_pending) */
#define LOST_MAX 20 /* MAX_FILES of a 3DS report is 20 */
static unsigned char sLost[LOST_MAX]; /* send_report: the files not sent */

/*
 * DKR_NET_PENDING_QUEUE (default 1; 0 = the one list above, as builds 3-5): send_pending.txt holds one entry per send
 * that lost files, oldest first, each with its own issue (or none yet), title, report text (up to PENDING_BODY_MAX)
 * and files; a later send adds its entry and never removes or rewrites another's. bugreport_send_pending sends every
 * entry, oldest first, each to its own issue (or a new one with its own title and text), each file at its size now:
 * a results file only grows between runs, so its size when listed was only the end of that run. Old 3DS issue #700
 * (2026-12-09): the one list still held run 101's sizes, a later run's (run 103's) title and summary came from
 * results_unsent.txt, and the files went cut at run 101's last race; run 102's send (build 4, the report's text not
 * made) listed nothing, and its results went nowhere. A list in the old form is read as one entry with no title.
 */
#define PENDING_MAX 8          /* Entries kept; the oldest is dropped (and logged) past it */
#define PENDING_BODY_MAX 12000 /* The report text kept per entry */
typedef struct PendingEntry {
    char issue[32];
    int tries;
    char title[200];
    char *body; /* malloc'd, or NULL */
    int count;
    unsigned int sizes[LOST_MAX];
    unsigned long crcs[LOST_MAX];
    char names[LOST_MAX][64], paths[LOST_MAX][160];
} PendingEntry;
static int sInQueue; /* bugreport_send_pending is sending an entry: bugreport_send_to leaves the list to it */
static unsigned long tail_crc(const char *path, unsigned int size);
static void pending_keep(const BugReportConfig *config, const char *title, const char *body,
                         const BugReportFile *files, int fileCount, const unsigned char *lost);

/* CRC-32 of the last 64 KB of a file's first size bytes: a file written again by a new run won't match. */
static unsigned long tail_crc(const char *path, unsigned int size) {
    unsigned char buf[1024];
    unsigned int from = size > 65536 ? size - 65536 : 0, left = size - from;
    unsigned long crc = crc32(0L, Z_NULL, 0);
    FILE *f = fopen(path, "rb");
    if (f == NULL || fseek(f, (long) from, SEEK_SET) != 0) {
        if (f != NULL) {
            fclose(f);
        }
        return 0;
    }
    while (left > 0) {
        size_t n = fread(buf, 1, left < sizeof(buf) ? left : sizeof(buf), f);
        if (n == 0) {
            crc = 0;
            break;
        }
        crc = crc32(crc, buf, (uInt) n);
        left -= (unsigned int) n;
    }
    fclose(f);
    return crc;
}

static void pending_write(const BugReportConfig *config, const BugReportFile *files, int fileCount,
                          const unsigned char *lost) {
    FILE *f;
    int i, any = 0;
    if (config->pendingPath == NULL) {
        return;
    }
    for (i = 0; i < fileCount && i < LOST_MAX; i++) {
        any |= lost[i] && files[i].path != NULL;
    }
#ifdef BUGREPORT_BREAK_PENDING
    any = 0; // Rule K6: the list is not kept; bugreport_longrun_test must report the files never arriving
#endif
    if (!any) {
        remove(config->pendingPath);
        return;
    }
    f = fopen(config->pendingPath, "w");
    if (f == NULL) {
        return;
    }
    fprintf(f, "issue=%s\ntries=%d\n", sIssueNumber, sPendingTries);
    for (i = 0; i < fileCount && i < LOST_MAX; i++) {
        if (lost[i] && files[i].path != NULL) {
            // Only files on the card can be sent again: size, check, name, path.
            fprintf(f, "file=%u %08lx %s %s\n", files[i].size, tail_crc(files[i].path, files[i].size), files[i].name,
                    files[i].path);
        }
    }
    fclose(f);
}

static int send_report(const BugReportConfig *config, const char *issue, const char *title, const char *body,
                       const BugReportFile *files, int fileCount, unsigned int maxAttachmentBytes,
                       BugReportProgress progress, char *result, size_t resultSize) {
    StrBuf json = { 0 }, response = { 0 }, skipped = { 0 }, notSent = { 0 };
    char path[256], number[32], url[256], curlError[CURL_ERROR_SIZE], firstReason[512];
    unsigned int budget = maxAttachmentBytes;
    int failedInRow = 0;
    long status;
    int i;

    if (issue != NULL && issue[0] != '\0') {
        // An issue made earlier (a long test run's progress): the body becomes a comment on it, and the title replaces
        // its title.
        snprintf(number, sizeof(number), "%s", issue);
        snprintf(sIssueNumber, sizeof(sIssueNumber), "%s", number);
        snprintf(url, sizeof(url), "https://github.com/%s/issues/%s", config->repo, number);
        snprintf(path, sizeof(path), "/repos/%s/issues/%s/comments", config->repo, number);
        if (progress != NULL) {
            progress("Adding to the issue");
        }
        trace_step("comment on the issue", NULL, 0, 0);
        if (post_comment(config, path, body, result, resultSize) != 201) {
            return -1;
        }
        if (title != NULL) {
            char issuePath[256];
            sb_add(&json, "{\"title\":\"");
            sb_add_json(&json, title);
            sb_add(&json, "\"}");
            snprintf(issuePath, sizeof(issuePath), "/repos/%s/issues/%s", config->repo, number);
            if (!json.failed) {
                send_json(config, "PATCH", issuePath, json.data, &response, curlError, sizeof(curlError));
            }
            sb_free(&json);
            sb_free(&response);
        }
        goto attach;
    }
    if (progress != NULL) {
        progress("Creating the issue");
    }
    trace_step("creating the issue", NULL, 0, 0);
    {
        int fixed = json_fixed(&json, body);
        for (;;) {
            sb_add(&json, "{\"title\":\"");
            sb_add_json(&json, title);
            sb_add(&json, "\",\"body\":\"");
            sb_add_json(&json, body);
            sb_add(&json, "\",\"labels\":[\"");
            sb_add_json(&json, config->label);
            sb_add(&json, "\"]}");
            if (!json.failed || !fixed) {
                break;
            }
            memset(&json, 0, sizeof(json)); // Too big for the kept buffers: the old way
            fixed = 0;
        }
    }
    if (json.failed) {
        out_of_memory(result, resultSize, "issue JSON", json.capacity * 2);
        sb_free(&json);
        return -1;
    }
    snprintf(path, sizeof(path), "/repos/%s/issues", config->repo);
    curlError[0] = '\0';
    status = send_json(config, NULL, path, json.data, &response, curlError, sizeof(curlError));
    sb_free(&json);
    if (status != 201) {
        describe_failure(status, &response, curlError, result, resultSize);
        sb_free(&response);
        return -1;
    }
    // "number" is not a string; take the issue number from the end of its web address instead.
    if (!json_find_string(response.data, "html_url", url, sizeof(url)) || strrchr(url, '/') == NULL) {
        sb_free(&response);
        snprintf(result, resultSize, "GitHub's answer had no issue address");
        return -1;
    }
    sb_free(&response);
    snprintf(number, sizeof(number), "%s", strrchr(url, '/') + 1);
    snprintf(sIssueNumber, sizeof(sIssueNumber), "%s", number);
    snprintf(path, sizeof(path), "/repos/%s/issues/%s/comments", config->repo, number);

attach:
    for (i = 0; i < fileCount; i++) {
        int outcome;
        if (files[i].data == NULL && files[i].path == NULL) {
            continue;
        }
        if (sKeepGoing && notSent.length > 0 && failedInRow >= 2) {
            // Two files in a row lost even after their retries: the network is gone, not one file's bad luck.
            if (i < LOST_MAX) {
                sLost[i] = 1;
            }
            sb_add(&notSent, ", ");
            sb_add(&notSent, files[i].name);
            continue;
        }
        outcome = post_file(config, path, &files[i], &budget, progress, result, resultSize);
        if (outcome < 0) {
            // The issue exists; say where, and what did not make it.
            char reason[512];
            int j;
            snprintf(reason, sizeof(reason), "%s", result);
            for (j = i; j < (sKeepGoing ? i + 1 : fileCount) && j < LOST_MAX; j++) {
                sLost[j] = 1;
            }
            if (!sKeepGoing) {
                snprintf(result, resultSize, "%s (sending %s: %s)", url, files[i].name, reason);
                sb_free(&skipped);
                return 1;
            }
            // DKR_NET_KEEP_GOING (default 1): the files after it are still sent; this one is listed as not sent.
            {
                char where[640], line[1300];
                trace_line(config, where, sizeof(where));
                snprintf(line, sizeof(line), "not sent %s: %s (at %s)", files[i].name, reason, where);
                error_log_append(config->errorLogPath, line);
            }
            if (notSent.length == 0) {
                snprintf(firstReason, sizeof(firstReason), "%s", reason);
            } else {
                sb_add(&notSent, ", ");
            }
            sb_add(&notSent, files[i].name);
            failedInRow++;
            continue;
        }
        failedInRow = 0;
        if (outcome > 0) {
            char line[256];
            if (outcome == 2) {
                snprintf(line, sizeof(line), "- %s (%u bytes): its last %u bytes are attached as %s.tail\n",
                         files[i].name, files[i].size, sTailSent, files[i].name);
            } else {
                snprintf(line, sizeof(line), "- %s (%u bytes)\n", files[i].name, files[i].size);
            }
            sb_add(&skipped, line);
        }
    }
    if (skipped.length > 0) {
        StrBuf text = { 0 };
        char cap[200];
        snprintf(cap, sizeof(cap),
                 "These files were too big to attach (a report's attachments may take %u KB compressed) and are "
                 "still on the SD card in `sdmc:/3ds/dkr/`:\n\n",
                 maxAttachmentBytes / 1024);
        sb_add(&text, cap);
        sb_add(&text, skipped.data);
        trace_step("list of files too big", NULL, 0, 0);
        if (!text.failed) {
            post_comment(config, path, text.data, curlError, sizeof(curlError));
        }
        sb_free(&text);
    }
    sb_free(&skipped);
    if (notSent.length > 0) {
        StrBuf text = { 0 };
        sb_add(&text, "These files could not be sent (");
        sb_add(&text, firstReason);
        sb_add(&text, config->pendingPath != NULL
                          ? ") and are still on the SD card in `sdmc:/3ds/dkr/`; the next start sends them to this issue "
                            "(DKR_NET_RESEND_BOOT), and Test run > Send test results again sends them too: "
                          : ") and are still on the SD card in `sdmc:/3ds/dkr/`; Test run > Send test results again "
                            "sends them: ");
        sb_add(&text, notSent.data);
        sb_add(&text, "\n");
        trace_step("list of files not sent", NULL, 0, 0);
        if (!text.failed) {
            post_comment(config, path, text.data, curlError, sizeof(curlError));
        }
        sb_free(&text);
        snprintf(result, resultSize, "%s (not sent: %s: %s)", url, notSent.data != NULL ? notSent.data : "?",
                 firstReason);
        sb_free(&notSent);
        return 1;
    }
    snprintf(result, resultSize, "%s", url);
    return 0;
}

int bugreport_send_to(const BugReportConfig *config, const char *issue, const char *title, const char *body,
                      const BugReportFile *files, int fileCount, unsigned int maxAttachmentBytes,
                      BugReportProgress progress, char *result, size_t resultSize) {
    unsigned int part = config->partBytes != 0 ? config->partBytes : BASE64_PER_COMMENT;
    int status, fixed;
    sReuse = plat_switch("DKR_NET_REUSE", 1) != 0;
    sYield = plat_switch("DKR_NET_YIELD", 1) != 0;
    sTail = plat_switch("DKR_NET_TAIL", 1) != 0;
    sLimit = plat_switch("DKR_NET_LIMIT", 1) != 0;
    sRetries = plat_switch("DKR_NET_RETRY", 3);
    sRetries = sRetries < 0 ? 0 : sRetries > 5 ? 5 : sRetries;
    sRetryCount = 0;
    sKeepGoing = plat_switch("DKR_NET_KEEP_GOING", 1) != 0;
    sSendStart = plat_time_ns();
    sConfig = config;
    sOomText[0] = '\0';
    part = part > BASE64_PER_COMMENT ? BASE64_PER_COMMENT : part < 4096 ? 4096 : part;
    sPartText = part / 4 * 4;
    sPartPacked = sPartText / 4 * 3;
    fixed = plat_switch("DKR_NET_FIXED", 1) != 0;
    sUseFixed = fixed && bugreport_reserve_buffers() > 0;
#ifdef BUGREPORT_BREAK_FIXED
    sUseFixed = 0; // Rule K6: each part's buffers taken the old way; bugreport_longrun_test must report lost files
#endif
    if (fixed && !sUseFixed) {
        char line[160];
        snprintf(line, sizeof(line), "DKR_NET_FIXED: its %lu KB of buffers did not fit; sent the old way",
                 (unsigned long) (sizeof(SendBuffers) / 1024));
        error_log_append(config->errorLogPath, line);
    }
    snprintf(sIssueNumber, sizeof(sIssueNumber), "%s", issue != NULL ? issue : "");
    memset(sLost, 0, sizeof(sLost));
    trace_step("start", NULL, 0, 0);
    trace_write(config);
    status = send_report(config, issue, title, body, files, fileCount, maxAttachmentBytes, progress, result, resultSize);
    curl_done();
    if (status < 0) {
        memset(sLost, 1, sizeof(sLost)); // Nothing attached
    }
    if (config->pendingPath != NULL) {
        pending_keep(config, title, body, files, fileCount, sLost);
    }
    if (status == 0 && sRetryCount > 0) {
        char line[300];
        snprintf(line, sizeof(line), "sent %s after %d retries (DKR_NET_RETRY)", title != NULL ? title : "(comment)",
                 sRetryCount);
        error_log_append(config->errorLogPath, line);
    }
    if (status != 0) {
        char line[1200], where[640];
        trace_line(config, where, sizeof(where));
        snprintf(line, sizeof(line), "%s %s: %s (at %s)", status > 0 ? "partly sent" : "not sent",
                 title != NULL ? title : "(comment)", result, where);
        error_log_append(config->errorLogPath, line);
    }
    if (config->tracePath != NULL) {
        remove(config->tracePath); // Ended, so not a freeze
    }
    return status;
}

static int queue_on(void) {
    return plat_switch("DKR_NET_PENDING_QUEUE", 1) != 0;
}

/*
 * DKR_NET_ARENA_KB: the list (about 44 KB in one piece) comes from the network arena when the platform gives one
 * (bugreport_set_list_memory; the 3DS: net_3ds.c), as the heap after a bench may have no piece that big.
 */
static void *(*sListAlloc)(size_t size);
static void (*sListFree)(void *p);

void bugreport_set_list_memory(void *(*alloc)(size_t size), void (*release)(void *p)) {
    sListAlloc = alloc;
    sListFree = release;
}

static PendingEntry *queue_alloc(void) {
    size_t size = (PENDING_MAX + 1) * sizeof(PendingEntry);
    PendingEntry *entries = sListAlloc != NULL ? sListAlloc(size) : NULL;
    if (entries == NULL) {
        entries = malloc(size);
    }
    if (entries != NULL) {
        memset(entries, 0, size);
    }
    return entries;
}

static void queue_release(PendingEntry *entries) {
    if (sListFree != NULL) {
        sListFree(entries); // Takes malloc's blocks too
    } else {
        free(entries);
    }
}

static void queue_free(PendingEntry *entries, int count) {
    int i;
    for (i = 0; i < count; i++) {
        free(entries[i].body);
    }
    queue_release(entries);
}

/* Reads the list: up to PENDING_MAX + 1 entries (one spare for an entry being added). NULL if none or no memory. */
static PendingEntry *queue_load(const char *path, int *count) {
    char line[400];
    PendingEntry *entries, *e = NULL;
    FILE *f = fopen(path, "rb");
    *count = 0;
    if (f == NULL) {
        return NULL;
    }
    entries = queue_alloc();
    if (entries == NULL) {
        fclose(f);
        return NULL;
    }
    while (fgets(line, sizeof(line), f) != NULL) {
        unsigned int size, length;
        unsigned long crc;
        line[strcspn(line, "\r\n")] = '\0';
        if (strcmp(line, "entry") == 0 || (e == NULL && line[0] != '\0')) {
            // A new entry; a list in the old form (no "entry" line) is one entry with no title or text
            if (*count == PENDING_MAX + 1) {
                break;
            }
            e = &entries[(*count)++];
            if (strcmp(line, "entry") == 0) {
                continue;
            }
        }
        if (e == NULL) {
            continue;
        }
        if (strncmp(line, "issue=", 6) == 0) {
            snprintf(e->issue, sizeof(e->issue), "%s", line + 6);
        } else if (strncmp(line, "tries=", 6) == 0) {
            e->tries = atoi(line + 6);
        } else if (strncmp(line, "title=", 6) == 0) {
            snprintf(e->title, sizeof(e->title), "%s", line + 6);
        } else if (e->count < LOST_MAX &&
                   sscanf(line, "file=%u %lx %63s %159s", &size, &crc, e->names[e->count], e->paths[e->count]) == 4) {
            e->sizes[e->count] = size;
            e->crcs[e->count] = crc;
            e->count++;
        } else if (sscanf(line, "body=%u", &length) == 1 && length <= PENDING_BODY_MAX && e->body == NULL) {
            e->body = malloc(length + 1);
            if (e->body != NULL) {
                size_t n = fread(e->body, 1, length, f);
                e->body[n] = '\0';
            } else {
                fseek(f, (long) length, SEEK_CUR);
            }
        }
    }
    fclose(f);
    if (*count == 0) {
        queue_release(entries);
        return NULL;
    }
    return entries;
}

/* Writes the list (the entries with files left), or removes it if none. */
static void queue_save(const char *path, const PendingEntry *entries, int count) {
    FILE *f;
    int i, k, any = 0;
    for (i = 0; i < count; i++) {
        any |= entries[i].count > 0;
    }
    if (!any) {
        remove(path);
        return;
    }
    f = fopen(path, "wb");
    if (f == NULL) {
        return;
    }
    for (i = 0; i < count; i++) {
        const PendingEntry *e = &entries[i];
        if (e->count == 0) {
            continue;
        }
        fprintf(f, "entry\nissue=%s\ntries=%d\n", e->issue, e->tries);
        if (e->title[0] != '\0') {
            fprintf(f, "title=%s\n", e->title);
        }
        for (k = 0; k < e->count; k++) {
            fprintf(f, "file=%u %08lx %s %s\n", e->sizes[k], e->crcs[k], e->names[k], e->paths[k]);
        }
        if (e->body != NULL) {
            fprintf(f, "body=%u\n", (unsigned int) strlen(e->body));
            fputs(e->body, f);
            fputs("\n", f);
        }
    }
    fclose(f);
}

/* DKR_NET_PENDING_QUEUE: a send's lost files (on the card) become a new entry at the end of the list. */
static void queue_add(const BugReportConfig *config, const char *title, const char *body, const BugReportFile *files,
                      int fileCount, const unsigned char *lost) {
    PendingEntry *entries, *e;
    int count, i;
#ifdef BUGREPORT_BREAK_QUEUE
    remove(config->pendingPath); // Rule K6: one list, the newest send's only, as before
#endif
    entries = queue_load(config->pendingPath, &count);
    if (entries == NULL) {
        count = 0;
        entries = queue_alloc();
        if (entries == NULL) {
            return;
        }
    }
    if (count > PENDING_MAX) {
        count = PENDING_MAX + 1; // (queue_load stops there)
    }
    if (count == PENDING_MAX + 1 || count == PENDING_MAX) {
        char note[300];
        snprintf(note, sizeof(note), "send list full: dropped the oldest entry (issue %s, %s)",
                 entries[0].issue[0] != '\0' ? entries[0].issue : "none", entries[0].title);
        error_log_append(config->errorLogPath, note);
        free(entries[0].body);
        memmove(&entries[0], &entries[1], (size_t) (count - 1) * sizeof(PendingEntry));
        memset(&entries[count - 1], 0, sizeof(PendingEntry));
        count--;
    }
    e = &entries[count];
    snprintf(e->issue, sizeof(e->issue), "%s", sIssueNumber);
    snprintf(e->title, sizeof(e->title), "%s", title != NULL ? title : "");
    for (i = 0; e->title[i] != '\0'; i++) {
        if (e->title[i] == '\n' || e->title[i] == '\r') {
            e->title[i] = ' ';
        }
    }
    if (body != NULL && sIssueNumber[0] == '\0') {
        // Only an entry with no issue yet needs its text (the issue's body, made at the next start)
        size_t n = strlen(body);
        static const char cut[] = "\n\n(cut here: the report's text was longer)\n";
        size_t keep = n > PENDING_BODY_MAX ? PENDING_BODY_MAX - sizeof(cut) : n;
        e->body = malloc(keep + sizeof(cut));
        if (e->body != NULL) {
            memcpy(e->body, body, keep);
            strcpy(e->body + keep, n > keep ? cut : "");
        }
    }
    for (i = 0; i < fileCount && i < LOST_MAX; i++) {
        if (lost[i] && files[i].path != NULL && e->count < LOST_MAX) {
            snprintf(e->names[e->count], sizeof(e->names[0]), "%s", files[i].name);
            snprintf(e->paths[e->count], sizeof(e->paths[0]), "%s", files[i].path);
            e->sizes[e->count] = files[i].size;
            e->crcs[e->count] = tail_crc(files[i].path, files[i].size);
            e->count++;
        }
    }
    count += e->count > 0;
    queue_save(config->pendingPath, entries, count);
    queue_free(entries, count + (e->count == 0));
}

/* The size of the file now, or 0. */
static unsigned int file_size_now(const char *path) {
    long size;
    FILE *f = fopen(path, "rb");
    if (f == NULL) {
        return 0;
    }
    size = fseek(f, 0, SEEK_END) == 0 ? ftell(f) : 0;
    fclose(f);
    return size > 0 ? (unsigned int) size : 0;
}

/* Where a send records the files it lost: an entry of the list (queue) or the one list (old way). */
static void pending_keep(const BugReportConfig *config, const char *title, const char *body,
                         const BugReportFile *files, int fileCount, const unsigned char *lost) {
    if (config->pendingPath == NULL || sInQueue) {
        return; // bugreport_send_pending updates its own entry
    }
#ifdef BUGREPORT_BREAK_PENDING
    return; // Rule K6: the list is not kept; bugreport_longrun_test must report the files never arriving
#endif
    if (!queue_on()) {
        pending_write(config, files, fileCount, lost);
        return;
    }
    queue_add(config, title, body, files, fileCount, lost);
}

void bugreport_keep_pending(const BugReportConfig *config, const char *title, const char *body,
                            const BugReportFile *files, int fileCount) {
    unsigned char lost[LOST_MAX];
    memset(lost, 1, sizeof(lost));
    sIssueNumber[0] = '\0'; // No issue was made: the next start makes one
    pending_keep(config, title, body, files, fileCount, lost);
}

/* DKR_NET_PENDING_QUEUE: every entry, oldest first, each to its own issue, each file at its size now. */
static int send_queue(const BugReportConfig *config, const char *title, const char *body,
                      unsigned int maxAttachmentBytes, BugReportProgress progress, char *result, size_t resultSize) {
    BugReportFile files[LOST_MAX];
    char note[400];
    PendingEntry *entries;
    int count, i, k, worst = 2, sent = 0;

    entries = queue_load(config->pendingPath, &count);
    if (entries == NULL) {
        FILE *f = fopen(config->pendingPath, "rb");
        if (f != NULL) {
            fclose(f);
            snprintf(result, resultSize, "out of memory (the list of files to send again)");
            return -1;
        }
        snprintf(result, resultSize, "nothing to send again");
        return 2;
    }
    for (i = 0; i < count; i++) {
        PendingEntry *e = &entries[i];
        unsigned char keep[LOST_MAX];
        int n = 0, status;
        const char *who = e->issue[0] != '\0' ? e->issue : "(none yet)";
        // Each file at its size now, if it still holds what was listed (a results file only grows)
        for (k = 0; k < e->count; k++) {
            unsigned int now = file_size_now(e->paths[k]);
            keep[k] = 0;
            if (e->crcs[k] == 0 || now < e->sizes[k] || tail_crc(e->paths[k], e->sizes[k]) != e->crcs[k]) {
                snprintf(note, sizeof(note), "resend: %s written again since, not sent to issue %s", e->names[k], who);
                error_log_append(config->errorLogPath, note);
                continue;
            }
#ifdef BUGREPORT_BREAK_SIZE_NOW
            now = e->sizes[k]; // Rule K6: the size when listed, as before
#endif
            files[n].name = e->names[k];
            files[n].path = e->paths[k];
            files[n].data = NULL;
            files[n].size = now;
            keep[k] = 1;
            n++;
        }
        // Only the files still sendable stay listed
        for (k = 0, n = 0; k < e->count; k++) {
            if (keep[k]) {
                if (n != k) {
                    memcpy(e->names[n], e->names[k], sizeof(e->names[0]));
                    memcpy(e->paths[n], e->paths[k], sizeof(e->paths[0]));
                }
                e->sizes[n] = files[n].size;
                e->crcs[n] = tail_crc(e->paths[n], files[n].size);
                files[n].name = e->names[n]; // (moved)
                files[n].path = e->paths[n];
                n++;
            }
        }
        e->count = n;
        if (n == 0) {
            queue_save(config->pendingPath, entries, count);
            continue;
        }
        if (++e->tries > PENDING_TRIES) {
            snprintf(note, sizeof(note), "resend: gave up after %d tries (issue %s, %s)", PENDING_TRIES, who, e->title);
            error_log_append(config->errorLogPath, note);
            e->count = 0;
            queue_save(config->pendingPath, entries, count);
            if (worst == 2 || worst == 0) {
                worst = -1;
            }
            continue;
        }
        // The try is counted before the send, so one that freezes the console still counts.
        queue_save(config->pendingPath, entries, count);
        sPendingTries = e->tries;
        sInQueue = 1;
        status = bugreport_send_to(config, e->issue[0] != '\0' ? e->issue : NULL,
                                   e->issue[0] != '\0' ? NULL : (e->title[0] != '\0' ? e->title : title),
                                   e->issue[0] != '\0' ? (body != NULL ? body : "Sent again.")
                                                        : (e->body != NULL ? e->body : body),
                                   files, n, maxAttachmentBytes, progress, result, resultSize);
        sInQueue = 0;
        sPendingTries = 0;
        sent++;
        // The entry keeps its issue (now made, if it was not) and only the files lost again
        snprintf(e->issue, sizeof(e->issue), "%s", sIssueNumber);
        for (k = 0, n = 0; k < e->count; k++) {
            if (k < LOST_MAX && sLost[k]) {
                if (n != k) {
                    memcpy(e->names[n], e->names[k], sizeof(e->names[0]));
                    memcpy(e->paths[n], e->paths[k], sizeof(e->paths[0]));
                    e->sizes[n] = e->sizes[k];
                    e->crcs[n] = e->crcs[k];
                }
                n++;
            }
        }
        e->count = n;
        if (e->issue[0] != '\0') {
            free(e->body); // The issue is made: its text is no longer needed
            e->body = NULL;
        }
        queue_save(config->pendingPath, entries, count);
        if (status < 0) {
            worst = -1;
            break; // Nothing went: the network is gone; the later entries wait for the next try
        }
        if (status > 0 && worst != -1) {
            worst = 1;
        } else if (status == 0 && worst == 2) {
            worst = 0;
        }
    }
    queue_free(entries, count);
    if (sent == 0 && worst == 2) {
        snprintf(result, resultSize, "nothing to send again");
    }
    return worst;
}

int bugreport_send_pending(const BugReportConfig *config, const char *title, const char *body,
                           unsigned int maxAttachmentBytes, BugReportProgress progress, char *result,
                           size_t resultSize) {
    // Taken for the send only (at start-up the heap is nearly empty), not kept in .bss.
    struct PendingFiles {
        char names[LOST_MAX][64], paths[LOST_MAX][160];
        BugReportFile files[LOST_MAX];
    } *pending;
    char line[300], issue[32], note[200];
    int tries = 0, count = 0, status, i;
    FILE *f;

    if (config->pendingPath == NULL) {
        return 2;
    }
    if (queue_on()) {
        return send_queue(config, title, body, maxAttachmentBytes, progress, result, resultSize);
    }
    if ((f = fopen(config->pendingPath, "r")) == NULL) {
        return 2;
    }
    pending = calloc(1, sizeof(*pending));
    if (pending == NULL) {
        fclose(f);
        snprintf(result, resultSize, "out of memory (the list of files to send again)");
        return -1;
    }
    issue[0] = '\0';
    while (fgets(line, sizeof(line), f) != NULL) {
        unsigned int size;
        unsigned long crc;
        line[strcspn(line, "\r\n")] = '\0';
        if (strncmp(line, "issue=", 6) == 0) {
            snprintf(issue, sizeof(issue), "%s", line + 6);
        } else if (strncmp(line, "tries=", 6) == 0) {
            tries = atoi(line + 6);
        } else if (count < LOST_MAX &&
                   sscanf(line, "file=%u %lx %63s %159s", &size, &crc, pending->names[count], pending->paths[count]) == 4) {
            if (crc != 0 && tail_crc(pending->paths[count], size) == crc) {
                pending->files[count].name = pending->names[count];
                pending->files[count].path = pending->paths[count];
                pending->files[count].data = NULL;
                pending->files[count].size = size;
                count++;
            } else {
                snprintf(note, sizeof(note), "resend at start: %s changed since, not sent to issue %s", pending->names[count],
                         issue[0] != '\0' ? issue : "(none)");
                error_log_append(config->errorLogPath, note);
            }
        }
    }
    fclose(f);
    tries++;
    if (count == 0 || tries > PENDING_TRIES) {
        if (count > 0) {
            snprintf(note, sizeof(note), "resend at start: gave up after %d starts (issue %s)", PENDING_TRIES,
                     issue[0] != '\0' ? issue : "(none)");
            error_log_append(config->errorLogPath, note);
        }
        remove(config->pendingPath);
        snprintf(result, resultSize, "%s", count == 0 ? "nothing to send again" : "gave up");
        free(pending);
        return count == 0 ? 2 : -1;
    }
    // The try is counted before the send, so one that freezes the console still counts.
    f = fopen(config->pendingPath, "w");
    if (f != NULL) {
        fprintf(f, "issue=%s\ntries=%d\n", issue, tries);
        for (i = 0; i < count; i++) {
            fprintf(f, "file=%u %08lx %s %s\n", pending->files[i].size, tail_crc(pending->files[i].path, pending->files[i].size),
                    pending->files[i].name, pending->files[i].path);
        }
        fclose(f);
    }
    sPendingTries = tries;
    status = bugreport_send_to(config, issue[0] != '\0' ? issue : NULL, issue[0] != '\0' ? NULL : title, body, pending->files,
                               count, maxAttachmentBytes, progress, result, resultSize);
    sPendingTries = 0;
    free(pending);
    return status;
}
