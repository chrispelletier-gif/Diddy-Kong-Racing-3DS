/*
 * DKR_LOG_TAIL: host test of the rules for log_tail.txt (port/src/plat/log_tail.h, used by plat_3ds.c). A run of the
 * game is played as seconds of the watchdog: menus, a load, a 3-lap race, the results, a pause, the HOME menu, with
 * log lines at their usual rates. Checks:
 *   - no write in a second in which a race frame ran (never mid-race on a timer);
 *   - no write when nothing was logged since the last one;
 *   - every quiet second with new lines writes, and the file then holds exactly the last LOG_TAIL_LINES whole lines;
 *   - a log with fewer lines, or one cut mid-line at its start, gives whole lines only.
 * It also times the real write (open, write, close) of a 50-line tail on this PC.
 * Rule K6: --break-race (race frames ignored), --break-changed (rewrites unchanged) and --break-cut (one line short)
 * must each report. Exit status 0 when it comes out as it should.
 *   gcc -Wall -Werror -std=gnu99 -Iport/src -o /tmp/t port/tools/log_tail_test.c && /tmp/t
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "plat/log_tail.h"

static int sBreakRace, sBreakChanged, sBreakCut;
static char sLog[1 << 20];
static int sLogLength, sLineNo;

static void log_line(const char *what) {
    sLogLength += snprintf(sLog + sLogLength, sizeof(sLog) - sLogLength, "line %d: %s\n", ++sLineNo, what);
}

static int tail_start(const char *text, int length) {
    return log_tail_start(text, length, sBreakCut ? LOG_TAIL_LINES - 1 : LOG_TAIL_LINES);
}

static int idle_due(LogTailGate *gate, unsigned int total, unsigned int raceFrames) {
    if (sBreakRace) {
        gate->looked = 1;
        gate->raceFrames = raceFrames;
        return log_tail_changed(gate, total);
    }
    if (sBreakChanged) {
        int due = log_tail_idle_due(gate, total, raceFrames);
        return due || (gate->looked && raceFrames == gate->raceFrames);
    }
    return log_tail_idle_due(gate, total, raceFrames);
}

static int count_lines(const char *text, int length) {
    int i, lines = 0;
    for (i = 0; i < length; i++) {
        lines += text[i] == '\n';
    }
    return lines;
}

int main(int argc, char **argv) {
    static const struct {
        const char *what;
        int seconds, racing, linesPerSecond;
    } sPlan[] = {
        {"title", 8, 0, 2},  {"menus", 6, 0, 1},   {"menus, nothing logged", 4, 0, 0},
        {"load", 2, 0, 30},  {"race", 120, 1, 1}, {"results", 6, 0, 2},
        {"menus", 3, 0, 1},  {"load", 2, 0, 30},  {"race", 30, 1, 3},
        {"pause", 5, 0, 0},  {"race", 30, 1, 0},  {"HOME menu", 10, 0, 1},
    };
    LogTailGate gate = {0, 0, 0};
    unsigned int raceFrames = 0;
    int i, s, f, writes = 0, raceWrites = 0, unchangedWrites = 0, missed = 0, wrongTails = 0;
    char line[64];

    for (i = 1; i < argc; i++) {
        sBreakRace |= strcmp(argv[i], "--break-race") == 0;
        sBreakChanged |= strcmp(argv[i], "--break-changed") == 0;
        sBreakCut |= strcmp(argv[i], "--break-cut") == 0;
    }
    for (i = 0; i < 60; i++) {
        log_line("boot");
    }
    for (i = 0; i < (int) (sizeof(sPlan) / sizeof(sPlan[0])); i++) {
        for (s = 0; s < sPlan[i].seconds; s++) {
            int ranRace = 0, due, changed;
            // A second of the game: 30 frames, lines spread through it.
            for (f = 0; f < 30; f++) {
                if (sPlan[i].racing) {
                    raceFrames++;
                    ranRace = 1;
                }
                if (sPlan[i].linesPerSecond > 0 && f % (30 / (sPlan[i].linesPerSecond < 30 ? sPlan[i].linesPerSecond : 30)) == 0) {
                    snprintf(line, sizeof(line), "%s second %d", sPlan[i].what, s);
                    log_line(line);
                }
            }
            changed = log_tail_changed(&gate, (unsigned int) sLogLength);
            due = idle_due(&gate, (unsigned int) sLogLength, raceFrames);
            if (due) {
                int start = tail_start(sLog, sLogLength);
                writes++;
                raceWrites += ranRace;
                unchangedWrites += !changed;
                if (count_lines(sLog + start, sLogLength - start) != LOG_TAIL_LINES || (start > 0 && sLog[start - 1] != '\n')) {
                    wrongTails++;
                }
                gate.written = (unsigned int) sLogLength;
            } else if (!ranRace && changed && s > 0) {
                missed++; // A quiet second with new lines (after the first, which follows race frames) must write.
            }
        }
    }
    {
        // Short logs and a log whose start is cut mid-line (plat_log_recent starts at a whole line, but check anyway).
        const char *shortLog = "a\nb\nc\n";
        const char *cutLog = "tail of a line\nx\ny\n";
        int start = log_tail_start(shortLog, strlen(shortLog), LOG_TAIL_LINES);
        if (start != 0) {
            wrongTails++;
        }
        start = log_tail_start(cutLog, strlen(cutLog), 2);
        if (strcmp(cutLog + start, "x\ny\n") != 0) {
            wrongTails++;
        }
        if (log_tail_start("", 0, LOG_TAIL_LINES) != 0) {
            wrongTails++;
        }
    }
    {
        // The write itself on this PC: open, 50 lines, close, the way plat_3ds.c does it.
        struct timespec a, b;
        int start = log_tail_start(sLog, sLogLength, LOG_TAIL_LINES);
        long best = -1, worst = 0;
        const char *path = "/tmp/log_tail_test.txt";
        for (i = 0; i < 20; i++) {
            FILE *file;
            long ns;
            clock_gettime(CLOCK_MONOTONIC, &a);
            file = fopen(path, "w");
            if (file == NULL) {
                printf("log tail: could not open %s\n", path);
                return 1;
            }
            fwrite(sLog + start, 1, sLogLength - start, file);
            fclose(file);
            clock_gettime(CLOCK_MONOTONIC, &b);
            ns = (b.tv_sec - a.tv_sec) * 1000000000L + (b.tv_nsec - a.tv_nsec);
            best = best < 0 || ns < best ? ns : best;
            worst = ns > worst ? ns : worst;
        }
        remove(path);
        printf("log tail: write of %d lines (%d bytes) on this PC: best %ld us, worst %ld us (20 writes)\n",
               LOG_TAIL_LINES, sLogLength - start, best / 1000, worst / 1000);
    }
    printf("log tail: %d writes, %d in a second with race frames, %d with nothing new, %d quiet seconds missed, "
           "%d wrong tails\n", writes, raceWrites, unchangedWrites, missed, wrongTails);
    if (sBreakRace || sBreakChanged || sBreakCut) {
        printf("the break reported %d problem(s)\n", raceWrites + unchangedWrites + missed + wrongTails);
        return 0;
    }
    if (raceWrites || unchangedWrites || missed || wrongTails || writes == 0) {
        printf("FAIL\n");
        return 1;
    }
    printf("ok\n");
    return 0;
}
