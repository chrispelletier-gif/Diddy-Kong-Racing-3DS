#ifndef PORT_BUGREPORT_H
#define PORT_BUGREPORT_H

/*
 * Sends a bug report as a GitHub issue. The issue body is the readable part (what happened, the recent log); each
 * file is gzip compressed, base64 encoded and posted as one or more comments on the issue, which
 * port/tools/bugreport_fetch.py turns back into files. Uses libcurl; the caller sets up networking first.
 */

#include <stddef.h>

typedef struct BugReportFile {
    const char *name;
    const unsigned char *data; /* The file's bytes, or NULL to read the first size bytes of path as it is sent. */
    unsigned int size;
    const char *path; /* DKR_NET_STREAM: the file on the SD card, read and compressed a piece at a time. */
} BugReportFile;

typedef struct BugReportConfig {
    const char *token;  /* GitHub token that may create issues on the repository. */
    const char *repo;   /* "owner/name". */
    const char *apiUrl; /* "https://api.github.com", or a test server. */
    const char *label;  /* Label put on the issue. */
    const char *caPem;  /* Root certificates (PEM), or NULL for libcurl's default. */
    const char *caFile; /* A certificate file to use instead of caPem, or NULL. */
    const char *userAgent;
    /* Breadcrumbs (NULL: none). tracePath is overwritten before each request with one line: the step, the file, its
     * part, traceExtra's text (the 3DS: heap free and its largest block) and the ms since the send began; it is
     * removed when the send ends, so one left behind says where a send froze. Each failed send appends a line to
     * errorLogPath, which is never emptied (only its oldest half dropped past 16 KB). */
    const char *tracePath;
    const char *errorLogPath;
    void (*traceExtra)(char *out, size_t size);
    /* DKR_NET_RESEND_BOOT: where the files a send could not attach are listed for bugreport_send_pending (NULL:
     * nowhere; only the results sends keep one). */
    const char *pendingPath;
    /* DKR_NET_PART_KB: base64 characters per attachment comment (0: 56000, the most GitHub takes with room to spare). */
    unsigned int partBytes;
} BugReportConfig;

/* Shown while the report is being sent ("Creating the issue", "Sending log.txt (2 of 3)"). */
typedef void (*BugReportProgress)(const char *text);

/*
 * Creates the issue and posts the files. Returns 0 on success, with the issue's web address in result; otherwise
 * nonzero, with what went wrong in result. Files that do not fit in maxAttachmentBytes (compressed) are left out and
 * listed in a final comment. With issue set (its number, as text) the body is posted as a comment on that issue
 * instead, the title (if not NULL) replaces the issue's, and the files follow as comments. issue NULL or empty: a new
 * issue.
 */
int bugreport_send_to(const BugReportConfig *config, const char *issue, const char *title, const char *body,
                      const BugReportFile *files, int fileCount, unsigned int maxAttachmentBytes,
                      BugReportProgress progress, char *result, size_t resultSize);

/*
 * DKR_NET_FIXED: makes the buffers every attachment comment is built in (about 200 KB) and keeps them, so a send
 * allocates nothing of its own per part. Called at start-up on an Old 3DS, before the game fills the heap; otherwise
 * the first send makes them. Returns their size in KB, 0 if they did not fit.
 */
int bugreport_reserve_buffers(void);

/* DKR_NET_ARENA_KB: where the resend list's one big block comes from (NULL: malloc). release must also take blocks
 * that came from malloc (the fallback when alloc gives NULL). */
void bugreport_set_list_memory(void *(*alloc)(size_t size), void (*release)(void *p));

/*
 * DKR_SEND_BODY_KEEP: the report's text buffer. bugreport_reserve_body keeps one of 60000 bytes (Old 3DS start-up;
 * returns its KB, 0 if it did not fit). bugreport_body_take gives the kept one if free, else the largest of *capacity,
 * half, a quarter or an eighth that malloc gives, with *capacity set to its size (NULL if none). bugreport_body_give
 * returns it.
 */
int bugreport_reserve_body(void);
char *bugreport_body_take(size_t *capacity);
void bugreport_body_give(char *body);

/* DKR_NET_RESEND_BOOT: lists every file on the card for the next start, as a send that made no issue at all does
 * (bugreport_3ds.c: a report whose text or network could not be set up), with the title and text its issue gets then
 * (DKR_NET_PENDING_QUEUE: as a new entry, after any older ones). Nothing if config->pendingPath is NULL. */
void bugreport_keep_pending(const BugReportConfig *config, const char *title, const char *body,
                            const BugReportFile *files, int fileCount);

/*
 * DKR_NET_RESEND_BOOT: sends the files listed at config->pendingPath (by an earlier send that lost them) to the issue
 * named there, with body as its comment; if the earlier send made no issue, a new one with title and body.
 * DKR_NET_PENDING_QUEUE (default 1): every entry, oldest first, each to its own issue, or a new one with the entry's
 * own title and text (title and body only for an entry in the old form, which has none), each file at its size now;
 * returns 0 if all went, 1 if some were partly sent, -1 if one failed (later entries wait), 2 if nothing was listed. Returns 2
 * if nothing was listed (or every listed file changed since), else as bugreport_send_to; the list is removed once
 * every file went, kept with the rest otherwise, and dropped after 3 tries.
 */
int bugreport_send_pending(const BugReportConfig *config, const char *title, const char *body,
                           unsigned int maxAttachmentBytes, BugReportProgress progress, char *result,
                           size_t resultSize);

#endif
