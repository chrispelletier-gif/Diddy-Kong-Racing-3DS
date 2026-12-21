/*
 * The Crash report check's verdict (port/3ds/panic_check.h) on good and bad crash files:
 *   gcc -Wall -Werror -std=gnu99 -Iport/3ds -o /tmp/t port/tools/panic_check_test.c && /tmp/t
 * Rule K6: with -DPANIC_CHECK_BREAK (the caller not compared) it must fail.
 */
#include "panic_check.h"

#define GOOD_PC "pc 00100a10 lr 00100a10 far 00000000 fsr 00000000\nbuild b20\n"
#define HEAD "libctru panic (svcBreak) in thread renderer\n"

static int sWrong;

static void expect(const char *name, PanicCheck check, const char *text, const char *wanted) {
    unsigned long caller;
    char stage[40];
    int frame;
    const char *got = panic_check_judge(&check, text, &caller, stage, &frame);
    int ok = got == NULL ? wanted == NULL : wanted != NULL && strcmp(got, wanted) == 0;
    if (!ok) {
        printf("WRONG %s: \"%s\", wanted \"%s\"\n", name, got ? got : "pass", wanted ? wanted : "pass");
        sWrong++;
    }
    if (got == NULL && (caller != 0x100a10 || strcmp(stage, "drawing") != 0 || frame != 500)) {
        printf("WRONG %s: read %lx, %s, %d\n", name, caller, stage, frame);
        sWrong++;
    }
}

int main(void) {
    PanicCheck c = { "b20", 490, "b20", 0x100a00, 0x100b00, 1000, 1000 }, other = c, rec = c;
    other.armedBuild = "b19";
    rec.recSize = 0;
    expect("good", c, HEAD GOOD_PC "renderer: drawing, frame 500\n\nrecent log:\nx\n", NULL);
    expect("missing", c, NULL, "crash.txt was not saved");
    expect("empty", c, "", "crash.txt is empty");
    expect("other crash", c, "data abort in thread main\n", "crash.txt is from another crash");
    expect("cut short", c, HEAD, "no caller in crash.txt");
    expect("no stage", c, HEAD GOOD_PC, "no stage or frame in crash.txt");
    expect("other build", other, HEAD GOOD_PC "renderer: drawing, frame 500\n\nrecent log:\nx\n",
           "another build: run the check again");
    expect("caller", c, HEAD "pc 00200000 lr 00200000 far 0 fsr 0\nrenderer: drawing, frame 500\n\nrecent log:\nx\n",
           "wrong caller in crash.txt");
    expect("stage", c, HEAD GOOD_PC "renderer: -, frame 500\n\nrecent log:\nx\n", "wrong stage in crash.txt");
    expect("frame", c, HEAD GOOD_PC "renderer: drawing, frame 5\n\nrecent log:\nx\n", "wrong frame in crash.txt");
    expect("no log", c, HEAD GOOD_PC "renderer: drawing, frame 500\n\nrecent log:\n", "no log in crash.txt");
    expect("recording", rec, HEAD GOOD_PC "renderer: drawing, frame 500\n\nrecent log:\nx\n",
           "crash_rec.bin is not whole");
    printf("panic check: %d wrong\n", sWrong);
    return sWrong != 0;
}
