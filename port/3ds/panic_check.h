/*
 * Test run > Crash report check (debug builds): a full GPU queue on purpose, so that libctru panics and
 * DKR_PANIC_REPORT (bugreport_3ds.c __wrap_svcBreak) must save crash.txt and close the game. The next start judges the
 * file with panic_check_judge and says PASS or FAIL. Plain C, tested on the PC by port/tools/panic_check_test.c.
 */
#ifndef PANIC_CHECK_H
#define PANIC_CHECK_H

#include <stdio.h>
#include <string.h>

/* What the button wrote down before the panic, and what the start after it finds. */
typedef struct PanicCheck {
    const char *armedBuild; /* The build that ran the check, and the frame it had reached. */
    int armedFrame;
    const char *build;        /* The build judging it (the caller's address only means something in the same one). */
    unsigned long addLo, addHi; /* Where libctru's gxCmdQueueAdd is: the panic must have come from it. */
    long recSize, recWanted;  /* crash_rec.bin's size, and a whole recording's. */
} PanicCheck;

/* NULL if crash.txt's text holds all it should, else what is wrong (short: one line of the bottom screen). The
 * caller, stage and frame found go to the out parameters as far as they were read. */
static inline const char *panic_check_judge(const PanicCheck *check, const char *text, unsigned long *caller,
                                            char stage[40], int *frame) {
    const char *line;
    unsigned long lr = 0;
    *caller = 0;
    *frame = -1;
    stage[0] = '\0';
    if (text == NULL) {
        return "crash.txt was not saved";
    }
    if (text[0] == '\0') {
        return "crash.txt is empty";
    }
    if (strncmp(text, "libctru panic (svcBreak) in thread ", 35) != 0) {
        return "crash.txt is from another crash";
    }
    if ((line = strstr(text, "\npc ")) == NULL || sscanf(line, "\npc %lx lr %lx", caller, &lr) != 2) {
        return "no caller in crash.txt";
    }
    if ((line = strstr(text, "\nrenderer: ")) == NULL || sscanf(line, "\nrenderer: %39[^,], frame %d", stage, frame) != 2) {
        return "no stage or frame in crash.txt";
    }
    if (strcmp(check->armedBuild, check->build) != 0) {
        return "another build: run the check again";
    }
#ifndef PANIC_CHECK_BREAK /* Rule K6: the test must notice the comparison left out. */
    if (*caller < check->addLo || *caller >= check->addHi) {
        return "wrong caller in crash.txt";
    }
#endif
    if (strcmp(stage, "drawing") != 0) {
        return "wrong stage in crash.txt";
    }
    if (*frame < check->armedFrame) {
        return "wrong frame in crash.txt";
    }
    if ((line = strstr(text, "\nrecent log:\n")) == NULL || line[13] == '\0') {
        return "no log in crash.txt";
    }
    if (check->recSize != check->recWanted) {
        return "crash_rec.bin is not whole";
    }
    return NULL;
}

#endif
