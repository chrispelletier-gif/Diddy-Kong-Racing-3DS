/*
 * DKR_LOG_TAIL (plat_3ds.c, debug builds): the rules for log_tail.txt, the last LOG_TAIL_LINES log lines kept on the
 * SD card for the next start's "did not exit normally" report. No 3DS calls here, so the host test
 * (port/tools/log_tail_test.c) checks the same code the console runs.
 */
#ifndef LOG_TAIL_H
#define LOG_TAIL_H

#define LOG_TAIL_LINES 50

/* Where the last `lines` whole lines of text[0..length) begin (0 when it holds fewer). A newline at the very end does
 * not begin a line. */
static inline int log_tail_start(const char *text, int length, int lines) {
    int i = length, seen = 0;
    if (i > 0 && text[i - 1] == '\n') {
        i--;
    }
    for (; i > 0; i--) {
        if (text[i - 1] == '\n' && ++seen == lines) {
            return i;
        }
    }
    return 0;
}

typedef struct LogTailGate {
    unsigned int written;    // The log's byte total when the file was last written (plat_log_total).
    unsigned int raceFrames; // gPortRaceFrames at the watchdog's last look.
    int looked;              // raceFrames holds a value.
} LogTailGate;

/* Whether lines were logged since the last write. Every write needs this: the file is never rewritten unchanged. */
static inline int log_tail_changed(const LogTailGate *gate, unsigned int total) {
    return total != gate->written;
}

/* The watchdog's once-a-second look: due only when lines changed and no race frame ran since its last look (menus,
 * loads, results, pause, the HOME menu), so a race never writes on a timer. */
static inline int log_tail_idle_due(LogTailGate *gate, unsigned int total, unsigned int raceFrames) {
    int raced = !gate->looked || raceFrames != gate->raceFrames;
    gate->raceFrames = raceFrames;
    gate->looked = 1;
    return !raced && log_tail_changed(gate, total);
}

#endif
