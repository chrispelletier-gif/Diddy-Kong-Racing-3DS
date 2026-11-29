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

#endif
